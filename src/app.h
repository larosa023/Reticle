// Reticle - shared state of the running app (owned by app.cpp, read by the overlay and Settings)
#pragma once
#include "common.h"
#include "games.h"
#include "frames.h"
#include "gpubusy.h"
#include "sensors.h"
#include "updater.h"
#include "bench.h"
#include "gfx.h"

struct AppState {
    HINSTANCE inst = nullptr;
    HWND ctl = nullptr;                 // hidden controller window (tray, hotkeys, timers)
    // the game
    bool gameForeground = false;        // a game is the foreground window right now
    games::Window game;                 // last detected game window
    std::wstring gameName;
    DWORD gamePid = 0;
    ULONGLONG sessionStart = 0;         // GetTickCount64 when this game session began
    float sessCpuTempMax = -1, sessGpuTempMax = -1;   // peaks this session, while the game was in front
    bool exclusiveFullscreen = false;
    // readings
    frames::Live live;
    gpubusy::Reading perf;              // GPU busy, what limits the game, estimated latency
    sensors::Reading sens;
    // benchmark
    bool benching = false;
    std::wstring benchExe, benchGame;
    double cpuSum = 0, gpuSum = 0; int cpuN = 0, gpuN = 0; float cpuTempMax = -1, gpuTempMax = -1;
    double busySum = 0, latencySum = 0; int busyN = 0, latencyN = 0, limitN = 0, gpuBoundN = 0;
    // updates
    SelfUpdateState upd;
    bool updateDeferredForGame = false;
    // theme accent for the overlay
    D2D1_COLOR_F accent = gfx::Rgb(0x7AA2FF);
    std::vector<std::wstring> hotkeyErrors;   // shortcuts another app already uses
};
extern AppState g_app;

namespace app {
HWND Create(HINSTANCE inst, bool openSettings, const updater::AfterUpdate& after, bool handedOver);
void SetStartPage(const wchar_t* page);   // the page Settings opens on at start (--page)
void FixPermissions(bool userAsked);    // one UAC prompt: admin startup task + Performance Log Users, then switch to the admin copy
void OpenSettings(const wchar_t* page = nullptr);
void ApplyHotkeys();                    // re-register after Settings changes them
void ThemeChanged();                    // recompute the overlay accent
void OverlayChanged();                  // style/stats changed: redraw now
void TickRateChanged();                 // refreshMs changed
void TrimIfIdle();                      // nothing of Reticle on screen and no game in front: give memory back
void CrosshairChanged();
void StartBenchmark();
void StopBenchmark(bool save);
void CheckUpdates(bool force);
void InstallUpdateNow();
void RefreshCapture();                  // try to (re)start frame capture
void PreviewOverlay(bool on);           // show the overlay over the desktop while Settings edits it
bool PreviewingOverlay();
void BeginMoveOverlay();
std::wstring CurrentGameExe();          // "" when no game is running
bool GameRunning();
void Quit();
}
