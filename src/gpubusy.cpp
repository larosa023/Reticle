// Reticle - GPU busy and an estimate of latency (see gpubusy.h)
#include "gpubusy.h"
#include "util.h"
#include <pdh.h>
#include <pdhmsg.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace gpubusy {

// ---------------------------------------------------------------- D3DKMT (gdi32.dll)
// The pieces used here, declared locally: MinGW and Zig don't ship d3dkmthk.h.
struct KmtAdapterInfo { UINT hAdapter; LUID luid; ULONG numSources; BOOL precisePresentRegions; };   // D3DKMT_ADAPTERINFO
struct KmtEnumAdapters2 { ULONG numAdapters; KmtAdapterInfo* adapters; };                            // D3DKMT_ENUMADAPTERS2
struct KmtCloseAdapter { UINT hAdapter; };                                                          // D3DKMT_CLOSEADAPTER
// D3DKMT_QUERYSTATISTICS: Type, AdapterLuid, hProcess, a result union (about 0x300 bytes), then the query
// union whose first field is the node id for node queries. Only the head and the first fields of the
// result are read here. The buffer is far larger than any version of the struct, and every 4-byte slot
// after the head holds the node id, so the query field reads right wherever the SDK puts it (the result
// area is output only and is overwritten by Windows).
struct alignas(8) KmtStats {
    ULONG type;
    LUID luid;
    HANDLE process;
    unsigned char rest[4096 - 24];
};
static_assert(offsetof(KmtStats, luid) == 4 && offsetof(KmtStats, process) == 16 && offsetof(KmtStats, rest) == 24, "D3DKMT_QUERYSTATISTICS head");
static_assert(sizeof(KmtAdapterInfo) == 20, "D3DKMT_ADAPTERINFO");
enum : ULONG { kStatsAdapter = 0, kStatsNode = 5, kStatsProcessNode = 6 };   // D3DKMT_QUERYSTATISTICS_TYPE

typedef LONG(APIENTRY* KmtFn)(void*);
static KmtFn s_query = nullptr, s_enum = nullptr, s_close = nullptr;
static bool s_loaded = false;
static LONG s_status[7] = {};             // last NTSTATUS per query type (for Diag)
static LONG s_enumStatus = 0;
static ULONG s_listed = 0;

static bool Load() {
    if (s_loaded) return s_query != nullptr;
    s_loaded = true;
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi) gdi = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!gdi) return false;
    s_query = (KmtFn)GetProcAddress(gdi, "D3DKMTQueryStatistics");
    s_enum = (KmtFn)GetProcAddress(gdi, "D3DKMTEnumAdapters2");   // Windows 8+
    s_close = (KmtFn)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    if (!s_query || !s_enum) s_query = nullptr;
    return s_query != nullptr;
}

// One statistics query. Returns the start of the result (nullptr if Windows refused).
static const unsigned char* Query(ULONG type, const LUID& luid, HANDLE process, ULONG node) {
    static KmtStats q;   // 4 KB, reused: only the once-a-second sample calls this
    memset(&q, 0, sizeof(q));
    q.type = type;
    q.luid = luid;
    q.process = process;
    if (node) for (size_t i = 0; i + sizeof(ULONG) <= sizeof(q.rest); i += sizeof(ULONG)) memcpy(q.rest + i, &node, sizeof(ULONG));
    LONG st = s_query(&q);
    if (type < 7) s_status[type] = st;
    if (st < 0) return nullptr;
    return q.rest;
}

// The running time (100 ns units) of one engine: the process's own, or everyone's
static bool RunningTime(const LUID& luid, HANDLE process, ULONG node, int64_t& out) {
    // PROCESS_NODE_INFORMATION and NODE_INFORMATION.GlobalInformation both start with RunningTime
    const unsigned char* r = Query(process ? kStatsProcessNode : kStatsNode, luid, process, node);
    if (!r) return false;
    memcpy(&out, r, sizeof(out));
    return out >= 0;
}

struct Adapter { LUID luid; ULONG nodes; };
static std::vector<Adapter> s_adapters;
static bool s_enumerated = false;

static void Enumerate() {
    s_enumerated = true;
    s_adapters.clear();
    if (!Load()) { Log(L"gpu busy: not available on this Windows"); return; }
    KmtEnumAdapters2 e{};
    s_enumStatus = s_enum(&e);
    if (s_enumStatus < 0 || !e.numAdapters) { Log(L"gpu busy: no GPUs listed (%08lx)", (unsigned long)s_enumStatus); return; }
    std::vector<KmtAdapterInfo> info(e.numAdapters + 4);
    e.numAdapters = (ULONG)info.size();
    e.adapters = info.data();
    s_enumStatus = s_enum(&e);
    if (s_enumStatus < 0) { Log(L"gpu busy: no GPUs listed (%08lx)", (unsigned long)s_enumStatus); return; }
    s_listed = e.numAdapters;
    std::wstring summary;
    for (ULONG i = 0; i < e.numAdapters && i < info.size(); ++i) {
        Adapter a{info[i].luid, 0};
        // ADAPTER_INFORMATION starts NbSegments, NodeCount
        if (const unsigned char* r = Query(kStatsAdapter, a.luid, nullptr, 0)) {
            ULONG n = 0;
            memcpy(&n, r + sizeof(ULONG), sizeof(n));
            if (n >= 1 && n <= 64) a.nodes = n;
        }
        if (!a.nodes) {   // count the engines that answer instead
            int64_t t;
            while (a.nodes < 64 && RunningTime(a.luid, nullptr, a.nodes, t)) ++a.nodes;
        }
        if (s_close) { KmtCloseAdapter c{info[i].hAdapter}; s_close(&c); }
        if (a.nodes) s_adapters.push_back(a);
        summary += (summary.empty() ? L"" : L", ") + std::to_wstring(a.nodes);
    }
    Log(L"gpu busy: %zu GPU(s), engines %ls", s_adapters.size(), summary.c_str());
}

// ---------------------------------------------------------------- Task Manager's counters (fallback)
// When the statistics query above gets no answer (some drivers, or a game whose process can't be opened),
// the "GPU Engine" performance counters give the same per-process engine time. pdh.dll is loaded only then.
typedef LONG(WINAPI* PdhOpenFn)(LPCWSTR, DWORD_PTR, PDH_HQUERY*);
typedef LONG(WINAPI* PdhAddFn)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER*);
typedef LONG(WINAPI* PdhCollectFn)(PDH_HQUERY);
typedef LONG(WINAPI* PdhArrayFn)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_W);
typedef LONG(WINAPI* PdhCloseFn)(PDH_HQUERY);
static PdhOpenFn s_pdhOpen;
static PdhAddFn s_pdhAdd;
static PdhCollectFn s_pdhCollect;
static PdhArrayFn s_pdhArray;
static PdhCloseFn s_pdhClose;
static HMODULE s_pdhDll = nullptr;
static PDH_HQUERY s_pdhQuery = nullptr;
static PDH_HCOUNTER s_pdhCounter = nullptr;
static std::vector<unsigned char> s_pdhBuf;
static LONG s_pdhStatus = 0;

static void PdhStop() {
    if (s_pdhQuery) s_pdhClose(s_pdhQuery);
    s_pdhQuery = nullptr;
    s_pdhCounter = nullptr;
}

static bool PdhStart(DWORD pid) {
    PdhStop();
    if (!s_pdhOpen) {
        HMODULE dll = s_pdhDll ? s_pdhDll : LoadLibraryExW(L"pdh.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) return false;
        s_pdhDll = dll;
        s_pdhOpen = (PdhOpenFn)GetProcAddress(dll, "PdhOpenQueryW");
        s_pdhAdd = (PdhAddFn)GetProcAddress(dll, "PdhAddEnglishCounterW");
        s_pdhCollect = (PdhCollectFn)GetProcAddress(dll, "PdhCollectQueryData");
        s_pdhArray = (PdhArrayFn)GetProcAddress(dll, "PdhGetFormattedCounterArrayW");
        s_pdhClose = (PdhCloseFn)GetProcAddress(dll, "PdhCloseQuery");
        if (!s_pdhOpen || !s_pdhAdd || !s_pdhCollect || !s_pdhArray || !s_pdhClose) { s_pdhOpen = nullptr; return false; }
    }
    wchar_t path[96];
    swprintf(path, 96, L"\\GPU Engine(pid_%lu_*)\\Utilization Percentage", pid);
    s_pdhStatus = s_pdhOpen(nullptr, 0, &s_pdhQuery);
    if (s_pdhStatus != 0) { s_pdhQuery = nullptr; return false; }
    s_pdhStatus = s_pdhAdd(s_pdhQuery, path, 0, &s_pdhCounter);
    if (s_pdhStatus != 0) { PdhStop(); return false; }
    s_pdhCollect(s_pdhQuery);   // the first collection only primes the percentages
    return true;
}

// The busiest engine's share of the time since the last call (0..1), or -1 if there's nothing to read
static double PdhBusy() {
    if (!s_pdhQuery) return -1;
    s_pdhStatus = s_pdhCollect(s_pdhQuery);
    if (s_pdhStatus != 0) return -1;
    DWORD size = (DWORD)s_pdhBuf.size(), count = 0;
    s_pdhStatus = s_pdhArray(s_pdhCounter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count,
                             s_pdhBuf.empty() ? nullptr : (PPDH_FMT_COUNTERVALUE_ITEM_W)s_pdhBuf.data());
    if ((ULONG)s_pdhStatus == (ULONG)PDH_MORE_DATA) {
        s_pdhBuf.resize(size + 1024);
        size = (DWORD)s_pdhBuf.size();
        s_pdhStatus = s_pdhArray(s_pdhCounter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count, (PPDH_FMT_COUNTERVALUE_ITEM_W)s_pdhBuf.data());
    }
    if (s_pdhStatus != 0 || !count) return -1;
    auto* items = (PPDH_FMT_COUNTERVALUE_ITEM_W)s_pdhBuf.data();
    double best = -1;
    for (DWORD i = 0; i < count; ++i) {
        const PDH_FMT_COUNTERVALUE& v = items[i].FmtValue;
        if (v.CStatus == PDH_CSTATUS_VALID_DATA || v.CStatus == PDH_CSTATUS_NEW_DATA) best = std::max(best, v.doubleValue / 100.0);
    }
    return best < 0 ? -1 : std::min(1.0, best);
}

// ---------------------------------------------------------------- per game
enum class Source { Process, Counters, Whole };   // the game's engine time, the same from the counters, the whole GPU's
static DWORD s_pid = 0;
static HANDLE s_proc = nullptr;
static Source s_source = Source::Process;
static std::vector<int64_t> s_last;       // per engine, running time at the last sample (-1: none)
static int64_t s_lastQpc = 0;
static double s_busy = -1, s_latency = -1;
static Limit s_limit = Limit::None;
static HMONITOR s_mon = nullptr;
static double s_hz = 0;
static ULONGLONG s_hzAt = 0;

void Reset() {
    if (s_proc) CloseHandle(s_proc);
    s_proc = nullptr;
    PdhStop();
    s_pid = 0;
    s_source = Source::Process;
    s_last.clear();
    s_lastQpc = 0;
    s_busy = s_latency = -1;
    s_limit = Limit::None;
}

void Unload() {
    Reset();
    std::vector<unsigned char>().swap(s_pdhBuf);
    if (!s_pdhDll) return;
    FreeLibrary(s_pdhDll);
    s_pdhDll = nullptr;
    s_pdhOpen = nullptr;
    s_pdhAdd = nullptr; s_pdhCollect = nullptr; s_pdhArray = nullptr; s_pdhClose = nullptr;
}

// Moves on to the next way of reading GPU busy; the next sample primes it
static void Fallback(DWORD pid, const wchar_t* why) {
    s_lastQpc = 0;
    s_last.clear();
    if (s_source == Source::Process && PdhStart(pid)) {
        s_source = Source::Counters;
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        s_lastQpc = t.QuadPart;   // PdhStart just collected once: the next sample a second from now reads
        Log(L"gpu busy: %ls for pid %lu; using the GPU Engine counters", why, pid);
        return;
    }
    if (s_source != Source::Whole) Log(L"gpu busy: %ls for pid %lu (counters %08lx); using the whole GPU", why, pid, (unsigned long)s_pdhStatus);
    PdhStop();
    s_source = Source::Whole;
}

static double RefreshHz(HWND w) {
    HMONITOR m = MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY);
    ULONGLONG now = GetTickCount64();
    if (m == s_mon && now - s_hzAt < 5000) return s_hz;
    s_mon = m;
    s_hzAt = now;
    s_hz = 0;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (m && GetMonitorInfoW(m, &mi)) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) s_hz = dm.dmDisplayFrequency;
    }
    return s_hz;
}

void Sample(DWORD pid, HWND window, const frames::Live& live, Reading& out) {
    if (!pid) { Reset(); out = Reading{}; return; }
    if (pid != s_pid) {
        Reset();
        out = Reading{};
        s_pid = pid;
        if (!s_enumerated) Enumerate();
        s_proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!s_proc || s_adapters.empty()) Fallback(pid, s_proc ? L"no GPU statistics" : L"can't open the game");
    }
    if (s_source == Source::Whole && s_adapters.empty()) { out = Reading{}; return; }
    LARGE_INTEGER now, qpf;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&qpf);
    double since = s_lastQpc ? (double)(now.QuadPart - s_lastQpc) / qpf.QuadPart : 0;
    if (s_lastQpc && since < 0.3) return;            // called again right away: keep the last reading
    bool prime = !s_lastQpc || since > 3.0;          // first sample, or a long pause (not watched meanwhile)

    double frac = -1;
    if (s_source == Source::Counters) {
        frac = PdhBusy();                              // percentages since the last collection
        s_lastQpc = now.QuadPart;
        if (frac < 0) { out = Reading{}; return; }   // the counters keep their own time, so no priming here
    } else {
        size_t total = 0;
        for (auto& a : s_adapters) total += a.nodes;
        if (s_last.size() != total) { s_last.assign(total, -1); prime = true; }
        int64_t busiest = 0;
        int answered = 0;
        size_t k = 0;
        for (auto& a : s_adapters) {
            for (ULONG n = 0; n < a.nodes; ++n, ++k) {
                int64_t t;
                if (!RunningTime(a.luid, s_source == Source::Whole ? nullptr : s_proc, n, t)) { s_last[k] = -1; continue; }
                ++answered;
                if (!prime && s_last[k] >= 0 && t >= s_last[k]) busiest = std::max(busiest, t - s_last[k]);
                s_last[k] = t;
            }
        }
        s_lastQpc = now.QuadPart;
        if (!answered) {
            if (s_source == Source::Process) Fallback(pid, L"no per-process GPU statistics");
            out = Reading{};
            return;
        }
        if (prime) { out = Reading{}; out.wholeGpu = s_source == Source::Whole; return; }
        frac = std::min(1.0, (double)busiest / (since * 1e7));
    }

    s_busy = s_busy < 0 ? frac : s_busy * 0.4 + frac * 0.6;   // a little smoothing: sampled once a second
    Reading r;
    r.valid = true;
    r.wholeGpu = s_source == Source::Whole;
    r.busyPct = (float)(s_busy * 100);
    if (live.valid && live.fps > 0) {
        Estimate(s_busy, live.fps, RefreshHz(window), Steady(live.recent), s_limit, r);
        s_latency = s_latency < 0 ? r.latencyMs : s_latency * 0.4 + r.latencyMs * 0.6;
        r.latencyMs = (float)s_latency;
    } else {
        s_latency = -1;
    }
    s_limit = r.limit;
    out = r;
}

std::wstring Diag() {
    wchar_t b[240];
    swprintf(b, 240, L"loaded=%d listed=%lu used=%zu enum=%08lx adapter=%08lx node=%08lx process=%08lx source=%d counters=%08lx", (int)(s_query != nullptr),
             s_listed, s_adapters.size(), (unsigned long)s_enumStatus, (unsigned long)s_status[kStatsAdapter], (unsigned long)s_status[kStatsNode],
             (unsigned long)s_status[kStatsProcessNode], (int)s_source, (unsigned long)s_pdhStatus);
    std::wstring d = b;
    for (auto& a : s_adapters) d += L" nodes=" + std::to_wstring(a.nodes);
    return d;
}

// ---------------------------------------------------------------- the estimate
bool Steady(const std::vector<float>& recent) {
    if (recent.size() < 20) return false;
    std::vector<float> v(recent);
    size_t mid = v.size() / 2, hi = v.size() * 9 / 10;
    std::nth_element(v.begin(), v.begin() + mid, v.end());
    float median = v[mid];
    std::nth_element(v.begin(), v.begin() + hi, v.end());
    return median > 0 && v[hi] <= median * 1.04f;
}

void Estimate(double busy, double fps, double hz, bool steady, Limit prev, Reading& out) {
    out.limit = Limit::None;
    out.busyMs = out.latencyMs = -1;
    if (fps <= 0) return;
    busy = std::min(1.0, std::max(0.0, busy));
    double frame = 1000.0 / fps, gpu = busy * frame;
    out.busyMs = (float)gpu;
    bool atRefresh = hz > 0 && std::fabs(fps - hz) <= hz * 0.03;
    if (busy >= (prev == Limit::Gpu ? 0.85 : 0.90)) out.limit = Limit::Gpu;
    else if (atRefresh || steady) out.limit = Limit::Cap;
    else out.limit = Limit::Cpu;
    // Input is read when the CPU starts a frame; the GPU draws it once the CPU is done; then it waits on
    // average half a refresh to reach the screen. When the GPU is the limit (or V-sync holds frames back)
    // the CPU runs a frame ahead, so each frame also waits about a frame in the queue.
    double scan = hz > 0 ? 500.0 / hz : 0;
    bool queued = out.limit == Limit::Gpu || (out.limit == Limit::Cap && atRefresh);
    out.latencyMs = (float)(frame + (queued ? frame : 0) + gpu + scan);
}

const wchar_t* LimitWord(Limit l) {
    switch (l) {
        case Limit::Gpu: return L"GPU";
        case Limit::Cpu: return L"CPU";
        case Limit::Cap: return L"Cap";
        default: return L"";
    }
}

const wchar_t* LimitText(Limit l) {
    switch (l) {
        case Limit::Gpu: return L"GPU-bound";
        case Limit::Cpu: return L"CPU-bound";
        case Limit::Cap: return L"Capped";
        default: return L"";
    }
}

} // namespace gpubusy
