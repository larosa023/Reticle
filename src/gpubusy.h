// Reticle - GPU busy and an estimate of latency, for any GPU (NVIDIA, AMD, Intel).
//
// GPU busy is how much of the last second the game kept its busiest GPU engine working. Windows keeps
// that count for every process (D3DKMTQueryStatistics, the numbers behind Task Manager's GPU column), so
// it's read once a second with a few cheap calls: nothing is injected and no extra trace events are
// turned on. Compared with the frame time it shows what holds the game back:
//   GPU busy close to 100%   the GPU is the limit
//   GPU busy well below      the CPU is (or an FPS cap / V-sync, when frames come at a steady pace)
// Latency is an estimate built from the same numbers (input read at the start of a frame, CPU work, a
// queued frame when the GPU is the limit, GPU work, half a refresh until the frame is on screen). Mouse
// and monitor delay aren't included, and it isn't measured per frame like NVIDIA Reflex or PresentMon.
#pragma once
#include "common.h"
#include "frames.h"

namespace gpubusy {

enum class Limit { None = 0, Gpu, Cpu, Cap };

struct Reading {
    bool valid = false;
    bool wholeGpu = false;      // the game's own GPU time couldn't be read; this is the whole GPU's
    float busyPct = -1;         // % of the last second the game's busiest GPU engine was working
    float busyMs = -1;          // GPU time per frame (busy share of the average frame time)
    float latencyMs = -1;       // estimated time from input to the frame on screen
    Limit limit = Limit::None;
};

// Once a second while a game is in front. `window` is the game window (for its monitor's refresh rate).
void Sample(DWORD pid, HWND window, const frames::Live& live, Reading& out);
void Reset();                                        // forget the game (closes its handle)
void Unload();                                       // Reset, and unload pdh.dll if the counters were used
std::wstring Diag();                                 // what Windows answered, for logs and tests

// The estimate itself (no Windows calls): busy share 0..1 of the busiest engine, the frame rate, the
// monitor's refresh rate (0 if unknown), whether frames came at a steady pace, and the previous limit
// (for a little hysteresis). Fills limit, busyMs and latencyMs.
void Estimate(double busyFrac, double fps, double refreshHz, bool steady, Limit prev, Reading& out);
bool Steady(const std::vector<float>& recent);       // frame times with almost no spread (a cap or V-sync)

const wchar_t* LimitWord(Limit l);                   // "GPU", "CPU", "Cap", ""
const wchar_t* LimitText(Limit l);                   // "GPU-bound", "CPU-bound", "Capped", ""

} // namespace gpubusy
