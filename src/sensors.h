// Reticle - hardware readings, read the way Ember reads them (without LibreHardwareMonitor's weight):
//   CPU usage        GetSystemTimes
//   CPU temperature  the PawnIO driver (the same signed driver and modules Ember/LibreHardwareMonitor use):
//                    AMD Zen: SMN THM_TCON_CUR_TMP · Intel: IA32_PACKAGE_THERM_STATUS. Needs admin.
//   GPU              NVIDIA: NVML (nvml.dll, installed with every GeForce driver)
//                    AMD, Intel, any other: Windows' own GPU counters (D3DKMT, as Task Manager), plus AMD's ADL
//                    (atiadlxx.dll) on a Radeon for board power. Every library is loaded at runtime, so a missing
//                    driver only means "—". They load on the first reading and unload again when Reticle is idle.
//   RAM              GlobalMemoryStatusEx
#pragma once
#include "common.h"

namespace sensors {

struct Reading {
    float cpuUse = -1, cpuTemp = -1;
    float gpuUse = -1, gpuTemp = -1, gpuClock = -1, gpuPower = -1;   // %, °C, MHz, W
    float vramUsed = -1, vramTotal = -1;                             // MB
    float ramUsed = -1, ramTotal = -1;                               // MB
};

enum class CpuTempState { Ok, NeedsAdmin, NeedsDriver, Unsupported, Unknown };

void Init();
void Shutdown();
void ReleaseGpu();                      // unload the GPU libraries until the next reading (back in the tray)
void Sample(Reading& r);                 // ~once a second
CpuTempState CpuTemp();
bool HasNvidia();
bool HasGpu();                           // any GPU readings at all
bool HasGpuPower();                      // watts (NVIDIA, and AMD through ADL)
std::wstring GpuSource();                // "NVIDIA's NVML", "Windows' GPU counters", ...
std::wstring GpuName();
std::wstring CpuName();
bool PawnIoInstalled();

} // namespace sensors
