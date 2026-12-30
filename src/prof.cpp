// Reticle - optional timing for the CI footprint check (see prof.h)
#include "prof.h"
#ifdef RETICLE_PROFILE
#include "util.h"

namespace prof {

static std::atomic<int64_t> s_n[kSlots], s_t[kSlots];
static const wchar_t* kNames[kSlots] = {L"tick", L"snapshot", L"panel", L"draw", L"present", L"sensors", L"gpubusy", L"etw", L"unchanged", L"draw: rows (flushed)", L"draw: graph (flushed)", L"draw: end"};

int64_t Now() { LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart; }
void Add(Slot s, int64_t t) { s_n[s].fetch_add(1, std::memory_order_relaxed); s_t[s].fetch_add(t, std::memory_order_relaxed); }

static ULONGLONG Cpu100ns() {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    return (((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime);
}

void MaybeReport() {
    static ULONGLONG at = 0, cpuAt = 0;
    ULONGLONG now = GetTickCount64();
    if (!at) { at = now; cpuAt = Cpu100ns(); for (int i = 0; i < kSlots; ++i) { s_n[i] = 0; s_t[i] = 0; } return; }
    if (now - at < 10000) return;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    double secs = (now - at) / 1000.0;
    ULONGLONG cpu = Cpu100ns();
    std::wstring line;
    wchar_t b[96];
    swprintf(b, 96, L"profile: %.1f s, cpu %.2f ms/s |", secs, (cpu - cpuAt) / 1e4 / secs);
    line = b;
    for (int i = 0; i < kSlots; ++i) {
        int64_t n = s_n[i].exchange(0), t = s_t[i].exchange(0);
        if (!n) continue;
        swprintf(b, 96, L" %ls %lld x %.1f us = %.2f ms/s |", kNames[i], (long long)n, t * 1e6 / f.QuadPart / n, t * 1e3 / f.QuadPart / secs);
        line += b;
    }
    Log(L"%ls", line.c_str());
    at = now;
    cpuAt = cpu;
}

} // namespace prof
#endif
