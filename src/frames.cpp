// Reticle - frame timing from ETW (see frames.h)
#include "frames.h"
#include "util.h"
#include "framehist.h"
#include "prof.h"
#include <evntrace.h>
#include <evntcons.h>
#include <mutex>
#include <thread>
#include <atomic>
#include <deque>
#include <unordered_map>
#include <algorithm>
#include <cstddef>
#include <cstring>

#ifndef EVENT_TRACE_USE_MS_FLUSH_TIMER
#define EVENT_TRACE_USE_MS_FLUSH_TIMER 0x00000010
#endif
#ifndef EVENT_FILTER_TYPE_EVENT_ID
#define EVENT_FILTER_TYPE_EVENT_ID 0x80000200
#endif
#ifndef EVENT_ENABLE_PROPERTY_IGNORE_KEYWORD_0
#define EVENT_ENABLE_PROPERTY_IGNORE_KEYWORD_0 0x00000010
#endif

namespace frames {

// Provider GUIDs and event ids (from PresentMon's ETW headers)
static const GUID kDxgi = {0xCA11C036, 0x0102, 0x4A2D, {0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9}};
static const GUID kD3d9 = {0x783ACA0A, 0x790E, 0x4D7F, {0x84, 0x51, 0xAA, 0x85, 0x05, 0x11, 0xC6, 0xB9}};
static const GUID kDxgKrnl = {0x802EC45A, 0x1E99, 0x4B83, {0x99, 0x20, 0x87, 0xC9, 0x82, 0x77, 0xBA, 0x9D}};
constexpr USHORT kDxgiPresentStart = 0x2a, kDxgiPresentMpoStart = 0x37;
constexpr USHORT kD3d9PresentStart = 0x01;
constexpr USHORT kKrnlPresentHistoryStart = 0xab, kKrnlPresentHistoryDetailedStart = 0xd7;

static const wchar_t* kSessionName = L"Reticle Frame Capture";

struct SessionProps {
    EVENT_TRACE_PROPERTIES p;
    wchar_t name[128];
};

// The EVENT_FILTER_EVENT_ID layout, declared here so older SDK headers don't matter.
struct EventIdFilter {
    BOOLEAN FilterIn;
    UCHAR Reserved;
    USHORT Count;
    USHORT Events[4];
};

// Sources, best first. Within a process the best source seen recently wins.
enum Source : int { SrcNone = 0, SrcKrnlDetailed = 1, SrcKrnl = 2, SrcD3d9 = 3, SrcDxgi = 4 };

struct Frame { int64_t qpc; float ms; };

static std::mutex s_lock;
static std::atomic<Status> s_status{Status::Off};
static std::atomic<DWORD> s_error{0};
static std::atomic<int> s_allowed{-1};
static TRACEHANDLE s_session = 0;
static TRACEHANDLE s_trace = INVALID_PROCESSTRACE_HANDLE;
static std::thread s_thread;
static GUID s_sessionGuid{};
static int64_t s_qpf = 1;

// target (guarded by s_lock)
static DWORD s_target = 0;
static int64_t s_lastQpc = 0;                  // last accepted present of the target
static int64_t s_srcSeen[5] = {};              // last time each source was seen for the target
static int s_srcUsed = SrcNone;
static std::deque<Frame> s_frames;             // last ~30 s
static bool s_bench = false;
static int64_t s_benchStart = 0;
static std::vector<float> s_benchFrames;
// CountStutters fed one frame at a time, for the session (whose frames aren't kept): the first 64 frames
// are held to find the typical frame time, then each frame updates the same 32-frame moving average.
struct StutterStream {
    float head[64], ring[32];
    size_t n = 0, pos = 0;
    double sum = 0;
    bool inSpike = false;
    int count = 0;
    void Clear() { n = pos = 0; sum = 0; inSpike = false; count = 0; }
    void Step(float f) {
        float ref = (float)(sum / 32), add = std::min(f, ref * 2.5f);
        bool spike = f >= ref * 2.5f && f - ref >= 6.0f;
        if (spike && !inSpike) ++count;
        inSpike = spike;
        sum += add - ring[pos];
        ring[pos] = add;
        pos = (pos + 1) % 32;
    }
    void Add(float f) {
        if (n < 64) {
            head[n++] = f;
            if (n < 64) return;
            float sorted[64];
            memcpy(sorted, head, sizeof(sorted));
            std::nth_element(sorted, sorted + 32, sorted + 64);
            for (float& r : ring) r = sorted[32];
            sum = (double)sorted[32] * 32;
            for (float h : head) Step(h);
            return;
        }
        Step(f);
    }
    int Count() const { return n < 64 ? CountStutters(head, n) : count; }
};

static FrameHist s_game;                      // the game session (guarded by s_lock)
static StutterStream s_gameStutters;
static bool s_sessionOn = false;
static int64_t s_sessionFrom = 0;              // presents before this (alt-tab back) don't count

// presents per second for every process (game detection). Runtime (DXGI/D3D9) and kernel presents
// are counted separately so one frame isn't counted twice; the higher rate wins.
struct Counter { int64_t windowStart = 0; int count = 0; double rate = 0; int64_t last = 0; };
struct Rate { Counter c[2]; int64_t last = 0, krnl = 0; };
static std::unordered_map<DWORD, Rate> s_rates;

Status GetStatus() { return s_status; }
DWORD LastError() { return s_error; }
int Allowed() { return s_allowed; }

static void OnPresent(DWORD pid, int src, int64_t qpc) {
    std::lock_guard<std::mutex> g(s_lock);
    Rate& r = s_rates[pid];
    if (src == SrcKrnl) r.krnl = qpc;
    bool countIt = !(src == SrcKrnlDetailed && r.krnl && qpc - r.krnl < s_qpf);
    if (countIt) {
    Counter& c = r.c[src >= SrcD3d9 ? 0 : 1];
    if (!c.windowStart) c.windowStart = qpc;
    ++c.count;
    double el = (double)(qpc - c.windowStart) / s_qpf;
    if (el >= 1.0) { c.rate = c.count / el; c.count = 0; c.windowStart = qpc; }
    c.last = r.last = qpc;
    }
    if (s_rates.size() > 512) {
        // forget processes that stopped presenting
        for (auto it = s_rates.begin(); it != s_rates.end();) {
            if (qpc - it->second.last > s_qpf * 5) it = s_rates.erase(it); else ++it;
        }
    }

    if (pid != s_target || !s_target) return;
    s_srcSeen[src] = qpc;
    // the best source seen in the last second decides
    int best = SrcNone;
    for (int k = SrcDxgi; k > SrcNone; --k) if (s_srcSeen[k] && qpc - s_srcSeen[k] < s_qpf) { best = k; break; }
    if (src != best) return;
    if (best != s_srcUsed) { s_srcUsed = best; s_lastQpc = 0; }
    if (s_lastQpc && qpc > s_lastQpc) {
        float ms = (float)((qpc - s_lastQpc) * 1000.0 / s_qpf);
        if (ms < 5000) {
            s_frames.push_back({qpc, ms});
            if (s_bench) s_benchFrames.push_back(ms);
            if (s_sessionOn && s_lastQpc >= s_sessionFrom) { s_game.Add(ms); s_gameStutters.Add(ms); }
        }
        while (!s_frames.empty() && (qpc - s_frames.front().qpc > s_qpf * 30 || s_frames.size() > 120000)) s_frames.pop_front();
    }
    s_lastQpc = qpc;
}

static void WINAPI OnEvent(PEVENT_RECORD rec) {
    PROF(Etw);
    const EVENT_HEADER& h = rec->EventHeader;
    USHORT id = h.EventDescriptor.Id;
    int src = SrcNone;
    if (IsEqualGUID(h.ProviderId, kDxgi)) { if (id == kDxgiPresentStart || id == kDxgiPresentMpoStart) src = SrcDxgi; }
    else if (IsEqualGUID(h.ProviderId, kD3d9)) { if (id == kD3d9PresentStart) src = SrcD3d9; }
    else if (IsEqualGUID(h.ProviderId, kDxgKrnl)) {
        if (id == kKrnlPresentHistoryStart) src = SrcKrnl;
        else if (id == kKrnlPresentHistoryDetailedStart) src = SrcKrnlDetailed;
    }
    if (src == SrcNone || h.ProcessId == 0 || h.ProcessId == GetCurrentProcessId()) return;
    OnPresent(h.ProcessId, src, h.TimeStamp.QuadPart);
}

static bool IsWin11() {
    using Fn = LONG(WINAPI*)(OSVERSIONINFOW*);
    auto fn = (Fn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW vi{sizeof(vi)};
    return fn && fn(&vi) == 0 && vi.dwBuildNumber >= 22000;
}

static ULONG Enable(const GUID& provider, UCHAR level, ULONGLONG any, ULONGLONG all, std::initializer_list<USHORT> ids) {
    EventIdFilter f{};
    f.FilterIn = TRUE;
    for (USHORT id : ids) f.Events[f.Count++] = id;
    EVENT_FILTER_DESCRIPTOR desc{};
    desc.Ptr = (ULONGLONG)(ULONG_PTR)&f;
    desc.Size = (ULONG)(offsetof(EventIdFilter, Events) + sizeof(USHORT) * f.Count);
    desc.Type = EVENT_FILTER_TYPE_EVENT_ID;
    ENABLE_TRACE_PARAMETERS params{};
    params.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
    params.EnableProperty = EVENT_ENABLE_PROPERTY_IGNORE_KEYWORD_0;
    params.SourceId = s_sessionGuid;
    params.EnableFilterDesc = &desc;
    params.FilterDescCount = 1;
    ULONG st = EnableTraceEx2(s_session, &provider, EVENT_CONTROL_CODE_ENABLE_PROVIDER, level, any, all, 0, &params);
    if (st != ERROR_SUCCESS) {
        // very old builds without event-id filtering: enable unfiltered (the callback filters anyway)
        st = EnableTraceEx2(s_session, &provider, EVENT_CONTROL_CODE_ENABLE_PROVIDER, level, any, all, 0, nullptr);
    }
    return st;
}

static void StopSessionByName() {
    SessionProps sp{};
    sp.p.Wnode.BufferSize = sizeof(sp);
    sp.p.LoggerNameOffset = offsetof(SessionProps, name);
    ControlTraceW(0, kSessionName, &sp.p, EVENT_TRACE_CONTROL_STOP);
}

bool Start() {
    if (s_status == Status::Running) return true;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    s_qpf = f.QuadPart ? f.QuadPart : 1;

    auto props = [](SessionProps& sp) {
        sp = SessionProps{};
        sp.p.Wnode.BufferSize = sizeof(sp);
        sp.p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        sp.p.Wnode.ClientContext = 1;           // QPC timestamps
        sp.p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE | EVENT_TRACE_USE_MS_FLUSH_TIMER;
        sp.p.FlushTimer = 100;                  // deliver events within 100 ms
        sp.p.BufferSize = 16;                   // KB; a 240 fps game fills about one buffer per 100 ms flush
        sp.p.MinimumBuffers = 4;                // kernel memory held while capturing (more are added only under load)
        sp.p.MaximumBuffers = 64;
        sp.p.LoggerNameOffset = offsetof(SessionProps, name);
    };
    SessionProps sp;
    props(sp);
    ULONG st = StartTraceW(&s_session, kSessionName, &sp.p);
    if (st == ERROR_ALREADY_EXISTS) {
        // left over from a Reticle that didn't exit cleanly
        StopSessionByName();
        props(sp);
        st = StartTraceW(&s_session, kSessionName, &sp.p);
    }
    if (st == ERROR_INVALID_PARAMETER) {
        // Windows 7/8.0 don't know the millisecond flush timer
        sp.p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        sp.p.FlushTimer = 1;
        st = StartTraceW(&s_session, kSessionName, &sp.p);
    }
    if (st != ERROR_SUCCESS) {
        s_session = 0;
        s_error = st;
        s_status = st == ERROR_ACCESS_DENIED ? Status::NoPermission : Status::Failed;
        if (st == ERROR_ACCESS_DENIED) s_allowed = 0;
        Log(L"frame capture: StartTrace failed (%lu)", st);
        return false;
    }
    s_sessionGuid = sp.p.Wnode.Guid;

    // keywords as PresentMon uses them; the DxgKrnl "Present" keyword only exists on Windows 11
    ULONGLONG krnl = IsWin11() ? 0x8000001ull : 0x1ull;
    ULONG e1 = Enable(kDxgi, TRACE_LEVEL_INFORMATION, 0x8000000000000002ull, 0x8000000000000002ull, {kDxgiPresentStart, kDxgiPresentMpoStart});
    ULONG e2 = Enable(kD3d9, TRACE_LEVEL_INFORMATION, 0x8000000000000002ull, 0x8000000000000002ull, {kD3d9PresentStart});
    ULONG e3 = Enable(kDxgKrnl, TRACE_LEVEL_INFORMATION, krnl, krnl, {kKrnlPresentHistoryStart, kKrnlPresentHistoryDetailedStart});
    if (e1 || e2 || e3) Log(L"frame capture: enable results dxgi=%lu d3d9=%lu dxgkrnl=%lu", e1, e2, e3);

    EVENT_TRACE_LOGFILEW lf{};
    lf.LoggerName = (LPWSTR)kSessionName;
    lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    lf.EventRecordCallback = OnEvent;
    s_trace = OpenTraceW(&lf);
    if (s_trace == INVALID_PROCESSTRACE_HANDLE) {
        DWORD e = GetLastError();
        Log(L"frame capture: OpenTrace failed (%lu)", e);
        SessionProps stop{};
        stop.p.Wnode.BufferSize = sizeof(stop);
        stop.p.LoggerNameOffset = offsetof(SessionProps, name);
        ControlTraceW(s_session, nullptr, &stop.p, EVENT_TRACE_CONTROL_STOP);
        s_session = 0;
        s_error = e;
        s_status = Status::Failed;
        return false;
    }
    TRACEHANDLE th = s_trace;
    s_thread = std::thread([th] {
        TRACEHANDLE h = th;
        ProcessTrace(&h, 1, nullptr, nullptr);   // returns once the trace is closed
    });
    s_status = Status::Running;
    s_error = 0;
    s_allowed = 1;
    Log(L"frame capture: started");
    return true;
}

void Stop() {
    if (s_status != Status::Running) {
        if (s_status != Status::Off) s_status = Status::Off;
        return;
    }
    SessionProps sp{};
    sp.p.Wnode.BufferSize = sizeof(sp);
    sp.p.LoggerNameOffset = offsetof(SessionProps, name);
    ControlTraceW(s_session, nullptr, &sp.p, EVENT_TRACE_CONTROL_STOP);
    if (s_trace != INVALID_PROCESSTRACE_HANDLE) CloseTrace(s_trace);
    if (s_thread.joinable()) s_thread.join();
    s_trace = INVALID_PROCESSTRACE_HANDLE;
    s_session = 0;
    s_status = Status::Off;
    std::lock_guard<std::mutex> g(s_lock);
    std::unordered_map<DWORD, Rate>().swap(s_rates);
    Log(L"frame capture: stopped");
}

void SetTarget(DWORD pid) {
    std::lock_guard<std::mutex> g(s_lock);
    if (pid == s_target) return;
    s_target = pid;
    s_lastQpc = 0;
    s_srcUsed = SrcNone;
    for (auto& t : s_srcSeen) t = 0;
    std::deque<Frame>().swap(s_frames);   // gives the memory back, not just the entries
}

DWORD Target() {
    std::lock_guard<std::mutex> g(s_lock);
    return s_target;
}

static int64_t Now() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}

double PresentRate(DWORD pid) {
    std::lock_guard<std::mutex> g(s_lock);
    auto it = s_rates.find(pid);
    if (it == s_rates.end()) return 0;
    int64_t now = Now();
    double best = 0;
    for (const Counter& c : it->second.c) {
        if (!c.last || now - c.last > s_qpf * 3 / 2) continue;    // stopped presenting
        double r = c.rate;
        if (r <= 0) {
            double el = (double)(now - c.windowStart) / s_qpf;
            r = el > 0.25 ? c.count / el : 0;
        }
        best = std::max(best, r);
    }
    return best;
}

std::vector<std::pair<DWORD, double>> ActiveProcesses() {
    std::vector<DWORD> pids;
    {
        std::lock_guard<std::mutex> g(s_lock);
        for (auto& kv : s_rates) pids.push_back(kv.first);
    }
    std::vector<std::pair<DWORD, double>> out;
    for (DWORD p : pids) {
        double r = PresentRate(p);
        if (r > 0) out.push_back({p, r});
    }
    return out;
}

// Average FPS of the slowest 1% and 0.1% of frames, in O(n) (no full sort): partition the worst 1% to
// the front, then the worst 0.1% within it.
static void Lows(std::vector<float>& v, double& low1, double& low01) {
    low1 = low01 = 0;
    if (v.empty()) return;
    size_t k1 = std::max<size_t>(1, v.size() / 100), k01 = std::max<size_t>(1, v.size() / 1000);
    std::nth_element(v.begin(), v.begin() + (k1 - 1), v.end(), std::greater<float>());
    std::nth_element(v.begin(), v.begin() + (k01 - 1), v.begin() + k1, std::greater<float>());
    double s1 = 0, s01 = 0;
    for (size_t i = 0; i < k1; ++i) { s1 += v[i]; if (i < k01) s01 += v[i]; }
    low1 = s1 > 0 ? 1000.0 * k1 / s1 : 0;
    low01 = s01 > 0 ? 1000.0 * k01 / s01 : 0;
}

int CountStutters(const float* ms, size_t n, std::vector<uint8_t>* flags, float seed) {
    if (flags) flags->assign(n, 0);
    if (!n) return 0;
    if (seed <= 0) {
        float head[64];
        size_t k = std::min<size_t>(64, n);
        memcpy(head, ms, k * sizeof(float));
        std::nth_element(head, head + k / 2, head + k);
        seed = head[k / 2];
    }
    const size_t W = 32;
    float ring[W];
    for (float& r : ring) r = seed;
    double sum = (double)seed * W;
    size_t pos = 0;
    int count = 0;
    bool inSpike = false;
    for (size_t i = 0; i < n; ++i) {
        float ref = (float)(sum / W), f = ms[i];
        bool spike = f >= ref * 2.5f && f - ref >= 6.0f;
        if (spike) {
            if (!inSpike) ++count;
            if (flags) (*flags)[i] = 1;
        }
        inSpike = spike;
        // a spike enters the average capped at the threshold, so one hitch doesn't hide the next,
        // while a lasting drop in frame rate still becomes the new normal within a few frames
        float add = std::min(f, ref * 2.5f);
        sum += add - ring[pos];
        ring[pos] = add;
        pos = (pos + 1) % W;
    }
    return count;
}

Summary Summarize(const std::vector<float>& frameMs) {
    Summary s;
    if (frameMs.empty()) return s;
    double total = 0;
    float mn = frameMs[0], mx = frameMs[0];
    for (float f : frameMs) { total += f; mn = std::min(mn, f); mx = std::max(mx, f); }
    s.frames = frameMs.size();
    s.seconds = total / 1000.0;
    s.avgFps = total > 0 ? frameMs.size() * 1000.0 / total : 0;
    std::vector<float> work = frameMs;
    Lows(work, s.low1, s.low01);
    s.minFps = mx > 0 ? 1000.0 / mx : 0;
    s.maxFps = mn > 0 ? 1000.0 / mn : 0;
    s.worstMs = mx;
    s.stutters = CountStutters(frameMs);
    return s;
}

void Snapshot(Live& out, size_t graphPoints) {
    static std::vector<float> window;
    static int64_t lowsAt = 0;
    static double low1 = 0, low01 = 0;
    static std::vector<std::pair<int64_t, float>> graph;
    out.recent.clear();
    int64_t now = Now();
    bool needLows = false;
    {
        std::lock_guard<std::mutex> g(s_lock);
        out.api = s_srcUsed == SrcDxgi ? L"DXGI" : s_srcUsed == SrcD3d9 ? L"D3D9" : s_srcUsed ? L"Vulkan/OpenGL" : L"";
        if (s_frames.empty() || now - s_frames.back().qpc > s_qpf) {
            out.valid = false;
            out.fps = out.frameMs = 0;
            if (s_frames.empty()) { low1 = low01 = 0; std::vector<float>().swap(window); }
            out.low1 = low1;
            out.low01 = low01;
            return;
        }
        out.valid = true;
        // FPS over the last second; frame time over the last half second
        double sum = 0, half = 0;
        int n = 0, nh = 0;
        graph.clear();
        for (auto it = s_frames.rbegin(); it != s_frames.rend(); ++it) {
            int64_t age = now - it->qpc;
            if (age > s_qpf * 4) break;
            graph.push_back({it->qpc, it->ms});           // the graph shows the last 4 seconds
            if (age > s_qpf) continue;
            sum += it->ms;
            ++n;
            if (age <= s_qpf / 2) { half += it->ms; ++nh; }
        }
        out.fps = sum > 0 ? n * 1000.0 / sum : 0;
        out.frameMs = nh ? half / nh : (n ? sum / n : 0);
        // the lows (last 30 s) are recomputed at most once a second, outside the lock
        if (now - lowsAt > s_qpf) {
            lowsAt = now;
            needLows = true;
            window.clear();
            window.reserve(s_frames.size());
            for (auto& f : s_frames) window.push_back(f.ms);
        }
    }
    if (needLows) Lows(window, low1, low01);
    out.low1 = low1;
    out.low01 = low01;
    // 4 seconds of frames as `graphPoints` columns, each keeping its slowest frame so stutter stays visible
    if (graph.empty() || graphPoints < 2) return;
    int64_t start = now - s_qpf * 4;
    out.recent.assign(graphPoints, 0.0f);
    std::vector<char> has(graphPoints, 0);
    for (auto& p : graph) {
        size_t b = (size_t)std::min<int64_t>((int64_t)graphPoints - 1, std::max<int64_t>(0, (p.first - start) * (int64_t)graphPoints / (s_qpf * 4)));
        out.recent[b] = std::max(out.recent[b], p.second);
        has[b] = 1;
    }
    // columns with no frame (low FPS) carry the previous value; drop the empty lead-in
    size_t first = 0;
    while (first < graphPoints && !has[first]) ++first;
    for (size_t i = first + 1; i < graphPoints; ++i) if (!has[i]) out.recent[i] = out.recent[i - 1];
    out.recent.erase(out.recent.begin(), out.recent.begin() + first);
}

void SessionReset() {
    std::lock_guard<std::mutex> g(s_lock);
    s_game.Clear();
    s_gameStutters.Clear();
}

void SessionCollect(bool on) {
    std::lock_guard<std::mutex> g(s_lock);
    // the first frame after coming back spans the time away (or the capture restart): not the game's
    if (on && !s_sessionOn) s_sessionFrom = Now();
    s_sessionOn = on;
}

Summary SessionSummary() {
    std::lock_guard<std::mutex> g(s_lock);
    Summary s;
    s.frames = (size_t)s_game.frames;
    if (!s.frames) return s;
    s.seconds = s_game.totalMs / 1000.0;
    s.avgFps = s_game.AvgFps();
    s.low1 = s_game.Low(0.01);
    s.low01 = s_game.Low(0.001);
    s.minFps = s_game.maxMs > 0 ? 1000.0 / s_game.maxMs : 0;
    s.maxFps = s_game.minMs > 0 ? 1000.0 / s_game.minMs : 0;
    s.stutters = s_gameStutters.Count();
    s.worstMs = s_game.maxMs;
    return s;
}

void BenchStart() {
    std::lock_guard<std::mutex> g(s_lock);
    s_bench = true;
    s_benchStart = Now();
    s_benchFrames.clear();
    s_benchFrames.reserve(60 * 400);
}

std::vector<float> BenchStop() {
    std::lock_guard<std::mutex> g(s_lock);
    s_bench = false;
    std::vector<float> out;
    out.swap(s_benchFrames);
    return out;
}

bool Benching() {
    std::lock_guard<std::mutex> g(s_lock);
    return s_bench;
}

double BenchElapsed() {
    std::lock_guard<std::mutex> g(s_lock);
    return s_bench ? (double)(Now() - s_benchStart) / s_qpf : 0;
}

} // namespace frames
