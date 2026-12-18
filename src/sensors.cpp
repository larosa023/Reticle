// Reticle - hardware readings (see sensors.h)
#include "sensors.h"
#include "util.h"
#include <intrin.h>
#include <shlobj.h>
#include <algorithm>
#include <cstddef>
#include <cstdlib>

namespace sensors {

// ---------------------------------------------------------------- CPU usage
static ULONGLONG s_idle = 0, s_kernel = 0, s_user = 0;
static ULONGLONG Ft(const FILETIME& f) { return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime; }

static float CpuUsage() {
    FILETIME i, k, u;
    if (!GetSystemTimes(&i, &k, &u)) return -1;
    ULONGLONG idle = Ft(i), kernel = Ft(k), user = Ft(u);
    float pct = -1;
    if (s_kernel) {
        ULONGLONG di = idle - s_idle, dk = kernel - s_kernel, du = user - s_user;
        ULONGLONG total = dk + du;   // kernel time includes idle
        if (total > 0) pct = (float)(100.0 * (double)(total - di) / (double)total);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
    }
    s_idle = idle; s_kernel = kernel; s_user = user;
    return pct;
}

// ---------------------------------------------------------------- PawnIO (CPU temperature)
static HANDLE s_pawn = INVALID_HANDLE_VALUE;
static enum { VendorUnknown, VendorAmd, VendorIntel } s_vendor = VendorUnknown;
static int s_family = 0;
static CpuTempState s_tempState = CpuTempState::Unknown;
static float s_tjMax = 100;
static std::wstring s_cpuName;

constexpr DWORD kPawnDeviceType = 41394u << 16;
constexpr DWORD kIoctlLoad = kPawnDeviceType | (0x821 << 2);
constexpr DWORD kIoctlExecute = kPawnDeviceType | (0x841 << 2);

static bool IsElevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    bool r = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
    CloseHandle(tok);
    return r;
}

bool PawnIoInstalled() {
    HKEY k;
    const wchar_t* path = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\PawnIO";
    for (REGSAM view : {KEY_WOW64_64KEY, KEY_WOW64_32KEY}) {
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ | view, &k) == ERROR_SUCCESS) { RegCloseKey(k); return true; }
    }
    return false;
}

static bool PawnExecute(const char* fn, const int64_t* in, int nIn, int64_t* out, int nOut) {
    if (s_pawn == INVALID_HANDLE_VALUE) return false;
    unsigned char buf[32 + 8 * 4] = {};
    strncpy((char*)buf, fn, 31);
    memcpy(buf + 32, in, sizeof(int64_t) * nIn);
    DWORD read = 0;
    if (!DeviceIoControl(s_pawn, kIoctlExecute, buf, 32 + 8 * nIn, out, 8 * nOut, &read, nullptr)) return false;
    return read >= (DWORD)(8 * nOut);
}

static void DetectCpu() {
    int r[4] = {};
    __cpuid(r, 0);
    char vendor[13] = {};
    memcpy(vendor, &r[1], 4); memcpy(vendor + 4, &r[3], 4); memcpy(vendor + 8, &r[2], 4);
    if (!strcmp(vendor, "AuthenticAMD")) s_vendor = VendorAmd;
    else if (!strcmp(vendor, "GenuineIntel")) s_vendor = VendorIntel;
    __cpuid(r, 1);
    int base = (r[0] >> 8) & 0xF;
    s_family = base == 0xF ? base + ((r[0] >> 20) & 0xFF) : base;
    wchar_t name[256] = {};
    DWORD size = sizeof(name);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString",
                     RRF_RT_REG_SZ, nullptr, name, &size) == ERROR_SUCCESS) s_cpuName = Trim(name);
}

static void OpenPawn() {
    bool supported = (s_vendor == VendorAmd && s_family >= 0x17) || s_vendor == VendorIntel;
    if (!supported) { s_tempState = CpuTempState::Unsupported; return; }
    if (!PawnIoInstalled()) { s_tempState = CpuTempState::NeedsDriver; return; }
    if (!IsElevated()) { s_tempState = CpuTempState::NeedsAdmin; return; }
    s_pawn = CreateFileW(L"\\\\?\\GLOBALROOT\\Device\\PawnIO", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (s_pawn == INVALID_HANDLE_VALUE) {
        Log(L"PawnIO: couldn't open the driver (%lu)", GetLastError());
        s_tempState = GetLastError() == ERROR_ACCESS_DENIED ? CpuTempState::NeedsAdmin : CpuTempState::NeedsDriver;
        return;
    }
    // the signed module for this CPU, embedded as a resource (200: AMD family 17h+, 201: Intel MSR)
    int id = s_vendor == VendorAmd ? 200 : 201;
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10) /*RT_RCDATA*/);
    HGLOBAL h = res ? LoadResource(nullptr, res) : nullptr;
    void* data = h ? LockResource(h) : nullptr;
    DWORD size = res ? SizeofResource(nullptr, res) : 0;
    DWORD ret = 0;
    if (!data || !DeviceIoControl(s_pawn, kIoctlLoad, data, size, nullptr, 0, &ret, nullptr)) {
        Log(L"PawnIO: module load failed (%lu)", GetLastError());
        CloseHandle(s_pawn);
        s_pawn = INVALID_HANDLE_VALUE;
        s_tempState = CpuTempState::Unsupported;
        return;
    }
    if (s_vendor == VendorIntel) {
        int64_t in = 0x1A2, out = 0;   // IA32_TEMPERATURE_TARGET
        if (PawnExecute("ioctl_read_msr", &in, 1, &out, 1)) {
            float tj = (float)((out >> 16) & 0xFF);
            if (tj >= 60 && tj <= 130) s_tjMax = tj;
        }
    }
    s_tempState = CpuTempState::Ok;
    Log(L"PawnIO: CPU temperature available (%ls)", s_vendor == VendorAmd ? L"AMD" : L"Intel");
}

static float ReadCpuTemp() {
    if (s_tempState != CpuTempState::Ok) return -1;
    if (s_vendor == VendorAmd) {
        int64_t in = 0x00059800, out = 0;   // THM_TCON_CUR_TMP
        if (!PawnExecute("ioctl_read_smn", &in, 1, &out, 1)) return -1;
        uint32_t v = (uint32_t)out;
        bool offset49 = (v & 0x80000) != 0 || (v & 0x30000) == 0x30000;
        float t = (float)((v >> 21) * 125) * 0.001f;
        if (offset49) t -= 49.0f;
        // Tctl offsets of early Zen parts (k10temp)
        if (s_cpuName.find(L"1600X") != std::wstring::npos || s_cpuName.find(L"1700X") != std::wstring::npos ||
            s_cpuName.find(L"1800X") != std::wstring::npos) t -= 20;
        else if (s_cpuName.find(L"2700X") != std::wstring::npos) t -= 10;
        else if (s_cpuName.find(L"Threadripper 19") != std::wstring::npos || s_cpuName.find(L"Threadripper 29") != std::wstring::npos) t -= 27;
        return t > 0 && t < 150 ? t : -1;
    }
    int64_t in = 0x1B1, out = 0;   // IA32_PACKAGE_THERM_STATUS
    if (!PawnExecute("ioctl_read_msr", &in, 1, &out, 1)) return -1;
    uint32_t eax = (uint32_t)out;
    if (!(eax & 0x80000000u)) return -1;
    return s_tjMax - (float)((eax >> 16) & 0x7F);
}

// ---------------------------------------------------------------- NVML
typedef int (*NvInit)();
typedef int (*NvShutdown)();
typedef int (*NvCount)(unsigned*);
typedef int (*NvHandle)(unsigned, void**);
struct NvUtil { unsigned gpu, memory; };
struct NvMem { unsigned long long total, free, used; };
typedef int (*NvUtilFn)(void*, NvUtil*);
typedef int (*NvTempFn)(void*, int, unsigned*);
typedef int (*NvClockFn)(void*, int, unsigned*);
typedef int (*NvPowerFn)(void*, unsigned*);
typedef int (*NvMemFn)(void*, NvMem*);
typedef int (*NvNameFn)(void*, char*, unsigned);

static HMODULE s_nvml = nullptr;
static void* s_dev = nullptr;
static NvUtilFn s_util; static NvTempFn s_temp; static NvClockFn s_clock; static NvPowerFn s_power; static NvMemFn s_mem;
static NvShutdown s_nvShutdown;
static std::wstring s_gpuName;

static void InitNvml() {
    s_nvml = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!s_nvml) {
        std::wstring p = ExpandEnv(L"%ProgramFiles%\\NVIDIA Corporation\\NVSMI\\nvml.dll");
        s_nvml = LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (!s_nvml) return;
    auto init = (NvInit)GetProcAddress(s_nvml, "nvmlInit_v2");
    auto count = (NvCount)GetProcAddress(s_nvml, "nvmlDeviceGetCount_v2");
    auto handle = (NvHandle)GetProcAddress(s_nvml, "nvmlDeviceGetHandleByIndex_v2");
    s_util = (NvUtilFn)GetProcAddress(s_nvml, "nvmlDeviceGetUtilizationRates");
    s_temp = (NvTempFn)GetProcAddress(s_nvml, "nvmlDeviceGetTemperature");
    s_clock = (NvClockFn)GetProcAddress(s_nvml, "nvmlDeviceGetClockInfo");
    s_power = (NvPowerFn)GetProcAddress(s_nvml, "nvmlDeviceGetPowerUsage");
    s_mem = (NvMemFn)GetProcAddress(s_nvml, "nvmlDeviceGetMemoryInfo");
    s_nvShutdown = (NvShutdown)GetProcAddress(s_nvml, "nvmlShutdown");
    auto name = (NvNameFn)GetProcAddress(s_nvml, "nvmlDeviceGetName");
    if (!init || !count || !handle || init() != 0) { FreeLibrary(s_nvml); s_nvml = nullptr; return; }
    unsigned n = 0;
    count(&n);
    // the card with the most memory is the one games use
    unsigned long long bestMem = 0;
    for (unsigned i = 0; i < n; ++i) {
        void* d = nullptr;
        if (handle(i, &d) != 0) continue;
        NvMem m{};
        unsigned long long total = (s_mem && s_mem(d, &m) == 0) ? m.total : 1;
        if (!s_dev || total > bestMem) { s_dev = d; bestMem = total; }
    }
    if (s_dev && name) {
        char buf[96] = {};
        if (name(s_dev, buf, sizeof(buf)) == 0) s_gpuName = Utf8ToWide(buf);
    }
    Log(L"NVML: %u GPU(s)%ls%ls", n, s_gpuName.empty() ? L"" : L", using ", s_gpuName.c_str());
}

// ---------------------------------------------------------------- any GPU: Windows' own GPU counters (D3DKMT)
// The same counters Task Manager reads, straight from the graphics kernel (gdi32 exports them, nothing extra to
// load): engine running time for usage, segment residency for VRAM, and the driver's perf data for temperature
// and core clock (WDDM 2.4+, where the driver reports them). Used when NVML isn't there: AMD, Intel, anything.
typedef LONG(APIENTRY* KmtFn)(void*);
struct KmtAdapterInfo { UINT hAdapter; LUID luid; ULONG sources; BOOL precise; };
struct KmtEnum2 { ULONG count; KmtAdapterInfo* adapters; };
struct KmtOpenLuid { LUID luid; UINT hAdapter; };
struct KmtQai { UINT hAdapter; UINT type; void* data; UINT size; };
struct KmtStats {                          // D3DKMT_QUERYSTATISTICS, only the parts read here
    UINT type; LUID luid; HANDLE process;
    union { BYTE raw[776]; ULONGLONG align; } r;
    ULONG queryId; ULONG pad;
};
static_assert(sizeof(KmtStats) == 808 && offsetof(KmtStats, r) == 24 && offsetof(KmtStats, queryId) == 800, "D3DKMT_QUERYSTATISTICS layout");
struct KmtSegSize { ULONGLONG dedicatedVideo, dedicatedSystem, sharedSystem; };
struct KmtAddress { UINT bus, device, function; };
struct KmtDeviceIds { UINT index; UINT vendor, device, subVendor, subSystem, revision, busType; };
struct KmtAdapterPerf { UINT32 index; ULONGLONG memFreq, memFreqMax, memFreqMaxOc, memBandwidth, pcieBandwidth; ULONG fanRpm, power, temperature; UCHAR override; };
struct KmtNodePerf { UINT32 node, index; ULONGLONG freq, freqMax, freqMaxOc; ULONG volt, voltMax, voltMaxOc; ULONGLONG latency; };
enum { KmtQaiRegistryInfo = 8, KmtQaiAdapterType = 15, KmtQaiSegmentSize = 3, KmtQaiAddress = 6, KmtQaiDeviceIds = 31,
       KmtQaiNodePerf = 61, KmtQaiAdapterPerf = 62 };
enum { KmtStatsAdapter = 0, KmtStatsSegment = 3, KmtStatsNode = 5 };

static KmtFn s_kmtQueryStats, s_kmtQueryInfo, s_kmtClose;
static UINT s_kmtAdapter = 0;              // open handle to the GPU games use (0: none)
static LUID s_kmtLuid{};
static UINT s_kmtVendor = 0, s_kmtBus = ~0u;
static bool s_kmtIntegrated = false, s_kmtPerf = true;
static ULONGLONG s_kmtTotal = 0;           // bytes: dedicated VRAM, or shared memory on an integrated GPU
static std::vector<LONGLONG> s_kmtRun;     // per-engine running time at the last sample (100 ns)
static std::vector<UINT> s_kmtSegs;        // the segments that count as this GPU's memory
static LONGLONG s_kmtLastQpc = 0;
static float s_kmtLastUse = -1;

static bool KmtInfo(UINT type, void* data, UINT size) {
    KmtQai q{s_kmtAdapter, type, data, size};
    return s_kmtQueryInfo(&q) >= 0;
}

static bool KmtStat(UINT type, ULONG id, KmtStats& st) {
    memset(&st, 0, sizeof(st));
    st.type = type;
    st.luid = s_kmtLuid;
    st.queryId = id;
    return s_kmtQueryStats(&st) >= 0;
}

static void InitKmt() {
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi) return;
    auto enum2 = (KmtFn)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
    s_kmtQueryStats = (KmtFn)GetProcAddress(gdi, "D3DKMTQueryStatistics");
    s_kmtQueryInfo = (KmtFn)GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
    s_kmtClose = (KmtFn)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    if (!enum2 || !s_kmtQueryStats || !s_kmtQueryInfo || !s_kmtClose) return;
    KmtEnum2 e{};
    if (enum2(&e) < 0 || !e.count) return;
    std::vector<KmtAdapterInfo> list(e.count);
    e.adapters = list.data();
    if (enum2(&e) < 0) return;
    // the card with the most dedicated memory is the one games use; skip Microsoft's software renderer
    ULONGLONG best = 0;
    for (ULONG i = 0; i < e.count; ++i) {
        s_kmtAdapter = list[i].hAdapter;
        UINT type = 0;
        KmtDeviceIds ids{};
        KmtSegSize seg{};
        bool software = KmtInfo(KmtQaiAdapterType, &type, sizeof(type)) && ((type & 4) || !(type & 1));   // SoftwareDevice, !RenderSupported
        if (KmtInfo(KmtQaiDeviceIds, &ids, sizeof(ids)) && ids.vendor == 0x1414) software = true;
        KmtInfo(KmtQaiSegmentSize, &seg, sizeof(seg));
        ULONGLONG score = seg.dedicatedVideo + 1;
        if (!software && score > best) { best = score; s_kmtLuid = list[i].luid; s_kmtVendor = ids.vendor; }
    }
    s_kmtAdapter = 0;
    for (ULONG i = 0; i < e.count; ++i) {
        if (best && !s_kmtAdapter && list[i].luid.LowPart == s_kmtLuid.LowPart && list[i].luid.HighPart == s_kmtLuid.HighPart) {
            s_kmtAdapter = list[i].hAdapter;
            continue;
        }
        UINT h = list[i].hAdapter;
        s_kmtClose(&h);
    }
    if (!s_kmtAdapter) return;

    KmtSegSize seg{};
    KmtInfo(KmtQaiSegmentSize, &seg, sizeof(seg));
    s_kmtIntegrated = seg.dedicatedVideo < 512ull * 1024 * 1024;   // an iGPU keeps its textures in shared memory
    s_kmtTotal = s_kmtIntegrated ? seg.sharedSystem : seg.dedicatedVideo;
    KmtAddress addr{};
    if (KmtInfo(KmtQaiAddress, &addr, sizeof(addr))) s_kmtBus = addr.bus;
    struct { WCHAR adapter[260], bios[260], dac[260], chip[260]; } reg{};
    if (KmtInfo(KmtQaiRegistryInfo, &reg, sizeof(reg))) s_gpuName = Trim(reg.adapter);
    if (!s_kmtVendor && (IContains(s_gpuName, L"Radeon") || IContains(s_gpuName, L"AMD"))) s_kmtVendor = 0x1002;

    KmtStats st;
    ULONG segments = 0, nodes = 0;
    if (KmtStat(KmtStatsAdapter, 0, st)) { memcpy(&segments, st.r.raw, 4); memcpy(&nodes, st.r.raw + 4, 4); }
    ULONGLONG limit = 0;
    for (ULONG i = 0; i < segments && i < 64; ++i) {
        if (!KmtStat(KmtStatsSegment, i, st)) continue;
        ULONG aperture = 0;
        ULONGLONG commitLimit = 0;
        memcpy(&commitLimit, st.r.raw, 8);
        memcpy(&aperture, st.r.raw + 40, 4);
        if ((aperture != 0) == s_kmtIntegrated) { s_kmtSegs.push_back(i); limit += commitLimit; }
    }
    if (!s_kmtTotal) s_kmtTotal = limit;
    s_kmtRun.assign(std::min<ULONG>(nodes, 64), -1);
    Log(L"GPU counters: %ls (vendor %04X, %lu engines, %ls %.1f GB)", s_gpuName.c_str(), s_kmtVendor, nodes,
        s_kmtIntegrated ? L"shared" : L"VRAM", s_kmtTotal / 1073741824.0);
}

static void SampleKmt(Reading& r, bool needTempClock) {
    if (!s_kmtAdapter) return;
    KmtStats st;
    // usage: the busiest engine over the last interval, as Task Manager shows it
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    double dt100ns = s_kmtLastQpc ? (double)(now.QuadPart - s_kmtLastQpc) * 1e7 / (double)freq.QuadPart : 0;
    if (s_kmtLastQpc && dt100ns < 2.5e6) r.gpuUse = s_kmtLastUse;   // sampled again within 250 ms: keep the last value
    else {
        double busiest = 0;
        bool any = false;
        for (size_t n = 0; n < s_kmtRun.size(); ++n) {
            if (!KmtStat(KmtStatsNode, (ULONG)n, st)) continue;
            LONGLONG run = 0;
            memcpy(&run, st.r.raw, 8);
            if (s_kmtRun[n] >= 0 && dt100ns > 0 && run >= s_kmtRun[n]) { busiest = std::max(busiest, (double)(run - s_kmtRun[n]) / dt100ns); any = true; }
            s_kmtRun[n] = run;
        }
        s_kmtLastQpc = now.QuadPart;
        s_kmtLastUse = any ? (float)std::min(100.0, busiest * 100.0) : -1;
        r.gpuUse = s_kmtLastUse;
    }
    // memory
    ULONGLONG used = 0;
    for (UINT i : s_kmtSegs) {
        if (!KmtStat(KmtStatsSegment, i, st)) continue;
        ULONGLONG resident = 0;
        memcpy(&resident, st.r.raw + 16, 8);
        used += resident;
    }
    if (s_kmtTotal) {
        r.vramTotal = (float)(s_kmtTotal / (1024.0 * 1024.0));
        r.vramUsed = (float)(used / (1024.0 * 1024.0));
    }
    // temperature and core clock from the driver's perf data (stops asking once the driver says it has none)
    if (needTempClock && s_kmtPerf) {
        KmtAdapterPerf ap{};
        KmtNodePerf np{};
        bool a = KmtInfo(KmtQaiAdapterPerf, &ap, sizeof(ap));
        bool b = KmtInfo(KmtQaiNodePerf, &np, sizeof(np));   // node 0: the 3D engine
        if (a && ap.temperature > 0 && ap.temperature < 1500) r.gpuTemp = ap.temperature / 10.0f;
        if (b && np.freq > 0) r.gpuClock = (float)(np.freq / 1000000.0);
        if (!a && !b) s_kmtPerf = false;
    }
}

static void ShutdownKmt() {
    if (s_kmtAdapter && s_kmtClose) { UINT h = s_kmtAdapter; s_kmtClose(&h); }
    s_kmtAdapter = 0;
}

// ---------------------------------------------------------------- AMD: ADL (atiadlxx.dll, installed with every Radeon driver)
// Adds what the Windows counters can't give: board power in watts, plus the driver's own temperature and clock.
// Performance Metrics Log, RX 5000 and newer; older Radeons stay on the Windows counters.
struct AdlAdapterInfo {
    int size, index; char udid[256]; int bus, device, function, vendor; char name[256], display[256];
    int present, exist; char driverPath[256], driverPathExt[256], pnp[256]; int osDisplayIndex;
};
static_assert(sizeof(AdlAdapterInfo) == 1572 && offsetof(AdlAdapterInfo, vendor) == 276, "ADL AdapterInfo layout");
struct AdlSensor { int supported, value; };
struct AdlPmLog { int size; AdlSensor sensors[256]; };
enum { AdlGfxClock = 1, AdlTempEdge = 8, AdlActivityGfx = 19, AdlAsicPower = 23, AdlTempHotspot = 27, AdlTempGfx = 28, AdlBoardPower = 73 };
typedef void*(__stdcall* AdlMalloc)(int);
typedef int (*AdlCreate)(AdlMalloc, int, void**);
typedef int (*AdlDestroy)(void*);
typedef int (*AdlCount)(void*, int*);
typedef int (*AdlInfoFn)(void*, AdlAdapterInfo*, int);
typedef int (*AdlPmLogFn)(void*, int, AdlPmLog*);

static HMODULE s_adl = nullptr;
static void* s_adlCtx = nullptr;
static int s_adlIndex = -1;
static AdlPmLogFn s_adlPmLog;
static AdlDestroy s_adlDestroy;
static void* __stdcall AdlAlloc(int n) { return malloc(n > 0 ? (size_t)n : 1); }

static void InitAdl() {
    s_adl = LoadLibraryExW(L"atiadlxx.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!s_adl) return;
    auto create = (AdlCreate)GetProcAddress(s_adl, "ADL2_Main_Control_Create");
    auto count = (AdlCount)GetProcAddress(s_adl, "ADL2_Adapter_NumberOfAdapters_Get");
    auto info = (AdlInfoFn)GetProcAddress(s_adl, "ADL2_Adapter_AdapterInfo_Get");
    s_adlDestroy = (AdlDestroy)GetProcAddress(s_adl, "ADL2_Main_Control_Destroy");
    s_adlPmLog = (AdlPmLogFn)GetProcAddress(s_adl, "ADL2_New_QueryPMLogData_Get");
    int n = 0;
    if (create && count && info && s_adlDestroy && s_adlPmLog && create(AdlAlloc, 1, &s_adlCtx) == 0 && s_adlCtx &&
        count(s_adlCtx, &n) == 0 && n > 0 && n < 256) {
        std::vector<AdlAdapterInfo> list(n);
        for (auto& a : list) a.size = sizeof(AdlAdapterInfo);
        if (info(s_adlCtx, list.data(), (int)(sizeof(AdlAdapterInfo) * n)) == 0) {
            // ADL lists one entry per output; the first on the same PCI bus that answers is the card
            for (int pass = 0; pass < 2 && s_adlIndex < 0; ++pass) {
                for (auto& a : list) {
                    if (a.vendor != 0x1002 || (pass == 0 && s_kmtBus != ~0u && (UINT)a.bus != s_kmtBus)) continue;
                    AdlPmLog pm{};
                    pm.size = sizeof(pm);
                    if (s_adlPmLog(s_adlCtx, a.index, &pm) == 0) { s_adlIndex = a.index; break; }
                }
                if (s_kmtBus == ~0u) break;   // no bus to match on: the first answer was the only pass
            }
        }
    }
    if (s_adlIndex < 0) {
        if (s_adlCtx && s_adlDestroy) s_adlDestroy(s_adlCtx);
        s_adlCtx = nullptr;
        FreeLibrary(s_adl);
        s_adl = nullptr;
        Log(L"ADL: no performance metrics for this Radeon (Windows counters only)");
        return;
    }
    Log(L"ADL: Radeon performance metrics on adapter %d", s_adlIndex);
}

// fills temperature, clock and power; true when temperature and clock both came from ADL
static bool SampleAdl(Reading& r) {
    if (!s_adlCtx) return false;
    AdlPmLog pm{};
    pm.size = sizeof(pm);
    if (s_adlPmLog(s_adlCtx, s_adlIndex, &pm) != 0) return false;
    auto get = [&](int i) { return pm.sensors[i].supported ? (float)pm.sensors[i].value : -1.0f; };
    float t = get(AdlTempEdge);
    if (t <= 0) t = get(AdlTempGfx);
    if (t <= 0) t = get(AdlTempHotspot);
    if (t > 0 && t < 150) r.gpuTemp = t;
    float c = get(AdlGfxClock);
    if (c > 0) r.gpuClock = c;
    float p = get(AdlBoardPower);
    if (p <= 0) p = get(AdlAsicPower);
    if (p > 0) r.gpuPower = p;
    return r.gpuTemp >= 0 && r.gpuClock >= 0;
}

static void ShutdownAdl() {
    if (s_adlCtx && s_adlDestroy) s_adlDestroy(s_adlCtx);
    s_adlCtx = nullptr;
    if (s_adl) FreeLibrary(s_adl);
    s_adl = nullptr;
}

// ---------------------------------------------------------------- public
// The GPU libraries (NVML, ADL) and the D3DKMT adapter handle are opened on first use and released again when
// Reticle goes back to the tray, so an idle Reticle holds none of them. CPU detection and PawnIO stay open.
static bool s_gpuOpen = false;

static void OpenGpu() {
    if (s_gpuOpen) return;
    s_gpuOpen = true;
    InitNvml();
    if (!s_dev) {   // not NVIDIA: Windows' own GPU counters, and AMD's library for watts on a Radeon
        InitKmt();
        if (s_kmtVendor == 0x1002) InitAdl();
    }
}

void Init() {
    DetectCpu();
    OpenPawn();
    CpuUsage();   // prime the delta
}

void ReleaseGpu() {
    if (!s_gpuOpen) return;
    s_gpuOpen = false;
    if (s_nvml) {
        if (s_nvShutdown) s_nvShutdown();
        FreeLibrary(s_nvml);
        s_nvml = nullptr;
    }
    s_dev = nullptr;
    ShutdownAdl();
    s_adlIndex = -1;
    ShutdownKmt();
    s_kmtLuid = LUID{};
    s_kmtVendor = 0; s_kmtBus = ~0u; s_kmtIntegrated = false; s_kmtPerf = true; s_kmtTotal = 0;
    std::vector<LONGLONG>().swap(s_kmtRun);
    std::vector<UINT>().swap(s_kmtSegs);
    s_kmtLastQpc = 0; s_kmtLastUse = -1;
}

void Shutdown() {
    if (s_pawn != INVALID_HANDLE_VALUE) CloseHandle(s_pawn);
    s_pawn = INVALID_HANDLE_VALUE;
    ReleaseGpu();
}

void Sample(Reading& r) {
    OpenGpu();
    r = Reading{};
    r.cpuUse = CpuUsage();
    r.cpuTemp = ReadCpuTemp();
    MEMORYSTATUSEX ms{sizeof(ms)};
    if (GlobalMemoryStatusEx(&ms)) {
        r.ramTotal = (float)(ms.ullTotalPhys / (1024.0 * 1024.0));
        r.ramUsed = (float)((ms.ullTotalPhys - ms.ullAvailPhys) / (1024.0 * 1024.0));
    }
    if (s_dev) {
        NvUtil u{};
        if (s_util && s_util(s_dev, &u) == 0) r.gpuUse = (float)u.gpu;
        unsigned v = 0;
        if (s_temp && s_temp(s_dev, 0 /*NVML_TEMPERATURE_GPU*/, &v) == 0) r.gpuTemp = (float)v;
        if (s_clock && s_clock(s_dev, 0 /*NVML_CLOCK_GRAPHICS*/, &v) == 0) r.gpuClock = (float)v;
        if (s_power && s_power(s_dev, &v) == 0) r.gpuPower = v / 1000.0f;
        NvMem m{};
        if (s_mem && s_mem(s_dev, &m) == 0) {
            r.vramTotal = (float)(m.total / (1024.0 * 1024.0));
            r.vramUsed = (float)(m.used / (1024.0 * 1024.0));
        }
    } else if (s_kmtAdapter) {
        bool adl = SampleAdl(r);
        SampleKmt(r, !adl);
    }
}

CpuTempState CpuTemp() { return s_tempState; }
bool HasNvidia() { OpenGpu(); return s_dev != nullptr; }
bool HasGpu() { OpenGpu(); return s_dev != nullptr || s_kmtAdapter != 0; }
bool HasGpuPower() { OpenGpu(); return s_dev != nullptr || s_adlCtx != nullptr; }
std::wstring GpuSource() {
    OpenGpu();
    if (s_dev) return L"NVIDIA's NVML";
    if (s_adlCtx) return L"AMD's ADL and Windows' GPU counters";
    if (s_kmtAdapter) return L"Windows' GPU counters";
    return L"";
}
std::wstring GpuName() { OpenGpu(); return s_gpuName; }
std::wstring CpuName() { return s_cpuName; }

} // namespace sensors
