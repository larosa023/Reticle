// Reticle - frame timing from ETW, the same events PresentMon reads.
//
// Nothing is injected into games and no graphics API is hooked. A real-time ETW session listens to
// the present events that Windows' graphics stack already emits:
//   Microsoft-Windows-DXGI     Present_Start / PresentMultiplaneOverlay_Start   (D3D10/11/12, and Vulkan/GL on DXGI swapchains)
//   Microsoft-Windows-D3D9     Present_Start                                    (D3D9)
//   Microsoft-Windows-DxgKrnl  PresentHistory_Start / PresentHistoryDetailed_Start (everything else: Vulkan, OpenGL)
// Per process, the highest-level source that's active wins, so a frame is never counted twice.
//
// Windows only lets administrators (and members of "Performance Log Users") start a trace session.
#pragma once
#include "common.h"

namespace frames {

enum class Status { Off, Running, NoPermission, Failed };

bool Start();                       // starts the session (idempotent); false if it couldn't
void Stop();
Status GetStatus();
DWORD LastError();
int Allowed();                      // 1: a session started before, 0: Windows refused (access denied), -1: not tried yet

void SetTarget(DWORD pid);          // the process whose frames feed the overlay and benchmarks
DWORD Target();

struct Live {
    bool valid = false;             // frames arrived in the last second
    double fps = 0, frameMs = 0;
    double low1 = 0, low01 = 0;     // average FPS of the slowest 1% / 0.1% of frames (last 30 s)
    const wchar_t* api = L"";       // "DXGI", "D3D9", "Vulkan/OpenGL"
    std::vector<float> recent;      // the last 4 seconds of frame times (ms, slowest per column), oldest first
};
void Snapshot(Live& out, size_t graphPoints);   // graph: the last 4 seconds in graphPoints columns

double PresentRate(DWORD pid);
std::vector<std::pair<DWORD, double>> ActiveProcesses();   // every process presenting right now, with its rate      // presents per second over the last ~second, any process (game detection)

// Benchmarks: every frame time of the target from Start to Stop.
void BenchStart();
std::vector<float> BenchStop();     // frame times in ms
bool Benching();
double BenchElapsed();              // seconds

// Statistics helpers shared with benchmark results
struct Summary {
    double avgFps = 0, low1 = 0, low01 = 0, minFps = 0, maxFps = 0, seconds = 0;
    size_t frames = 0;
    int stutters = -1;              // hitches (runs of spiking frames); -1 = not known (runs saved before 0.3)
    double worstMs = 0;             // the slowest single frame
};
Summary Summarize(const std::vector<float>& frameMs);

// Stutter: a frame at least 2.5x, and 6 ms, slower than the frames just before it (a moving average of
// the last 32, which a spike can't drag up), so a hitch counts even when the average FPS looks fine.
// A run of spiking frames in a row is one stutter. O(n), no allocation unless flags is given.
// flags (optional) gets one byte per frame: 1 where the frame is part of a stutter.
// seed: the typical frame time to start from (0 = the median of the first 64 frames).
int CountStutters(const float* ms, size_t n, std::vector<uint8_t>* flags = nullptr, float seed = 0);
inline int CountStutters(const std::vector<float>& ms, std::vector<uint8_t>* flags = nullptr, float seed = 0) {
    return CountStutters(ms.data(), ms.size(), flags, seed);
}

// The whole game session (for the summary card when the game closes): every frame of the target while
// collecting, kept as a fixed-size histogram (framehist.h), so a long session costs no extra memory.
void SessionReset();                // a new game session began
void SessionCollect(bool on);       // on while the game is in front
Summary SessionSummary();           // avg FPS, 1% / 0.1% lows, min/max, stutters, worst frame over the session so far

} // namespace frames
