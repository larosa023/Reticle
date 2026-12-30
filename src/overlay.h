// Reticle - the overlay and crosshair windows.
//
// Both are separate top-level windows: transparent (per-pixel alpha via UpdateLayeredWindow),
// click-through (WS_EX_TRANSPARENT), always on top, never activated and never in Alt-Tab. They're
// drawn with Direct2D into a small bitmap only when something changed, so a frame costs well under a
// millisecond of CPU and nothing at all on the GPU. Windows composes them over borderless and windowed
// games; an exclusive-fullscreen game owns the screen and hides them.
#pragma once
#include "common.h"
#include "config.h"
#include "bench.h"
#include <functional>

namespace overlay {

bool Init(HINSTANCE inst);
void Shutdown();

// stats panel: `ref` is the game's client rect (screen pixels), `dpi` its monitor DPI
void Show(const RECT& ref, UINT dpi);
void Hide();
bool Visible();
bool ToastActive();
void Redraw();                        // re-render from g_app with the current style
void SetStyle(const OverlayStyle& s); // the style to draw (the game's preset or the default)
void Toast(const std::wstring& text, int ms = 1600); // a short line at the top of the panel
void SetHintOnly(bool on);            // draw only the toast/notes, no stats (the overlay is off for this app)
void ShowResult(const bench::Run& run, const std::vector<float>& frameMs);   // 10-second summary card

// The card shown when a game closes: its own small window at the bottom right of the game's screen.
// Click it to dismiss; it goes by itself after 20 seconds. The window exists only while it shows.
struct SessionCard {
    std::wstring game;
    double played = 0;                 // seconds
    frames::Summary fps;               // fps.frames == 0: no frame data
    float cpuTempMax = -1, gpuTempMax = -1;
    int stutters = -1;                 // -1: not counted
};
void ShowSessionCard(const SessionCard& card, HMONITOR monitor);
void HideSessionCard();

// move mode: the panel takes the mouse; dragging moves it and snaps to corners
void BeginMove(std::function<void(Anchor, float, float, const std::wstring&)> done);   // monitor "" = the game's screen
std::wstring MonitorLabel(const std::wstring& device);   // "Display 2" for \\.\DISPLAY2
bool Moving();
void EndMove();

// crosshair
void ShowCrosshair(const RECT& ref, UINT dpi);
void HideCrosshair();
void CrosshairChanged();
bool CrosshairVisible();

// Nothing on screen: free the crosshair's bitmap and render target too (made again when it shows).
// False if something of the overlay is still showing.
bool FreeIdle();

} // namespace overlay
