// Reticle - frame capture test (runs in CI on a Windows runner).
//
//   frametest.exe            starts Reticle's ETW capture, launches renderers (D3D11, D3D9) as child processes
//                            and checks that frames::Snapshot reports their frame rate
//   frametest.exe --d3d11    a window presenting with DXGI (flip model) as fast as ~150 fps
//   frametest.exe --d3d9     a window presenting with D3D9
//
// Built with -DFAKEGAME it is fakegame.exe instead: a windowed "game" for the CI checks. With --preview
// it draws a made-up evening landscape at a steady ~144 fps with a hitch every few seconds, in a
// borderless 960x540 window: the scene behind the README's preview clip (sample data, no real game).
#include "../src/frames.h"
#include "../src/gpubusy.h"
#include "../src/util.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3d9.h>
#ifdef FAKEGAME
#include <d2d1.h>
#include <mmsystem.h>
#include <cmath>
#endif
#include <cstdio>
#include <string>

static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

static HWND MakeWindow(const wchar_t* title) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"frametest";
    RegisterClassW(&wc);
    HWND h = CreateWindowW(L"frametest", title, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 800, 600, nullptr, nullptr, wc.hInstance, nullptr);
    return h;
}

static void Front(HWND h) {
    // make sure the "game" is the foreground window (CI desktops can be picky)
    DWORD fg = GetWindowThreadProcessId(GetForegroundWindow(), nullptr), me = GetCurrentThreadId();
    AttachThreadInput(fg, me, TRUE);
    ShowWindow(h, SW_SHOWNORMAL);
    SetForegroundWindow(h);
    BringWindowToTop(h);
    AttachThreadInput(fg, me, FALSE);
}

static void Pump() {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
}

static int RenderD3D11(int seconds) {
    HWND hwnd = MakeWindow(L"frametest d3d11");
    Front(hwnd);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* sc = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) { printf("d3d11: create failed 0x%08lx\n", hr); return 3; }
    ID3D11Texture2D* bb = nullptr;
    sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
    ID3D11RenderTargetView* rtv = nullptr;
    dev->CreateRenderTargetView(bb, nullptr, &rtv);
    bb->Release();
    ULONGLONG end = GetTickCount64() + seconds * 1000ull;
    int n = 0;
    while (GetTickCount64() < end) {
        Pump();
        float c[4] = {0.1f, (n % 100) / 100.0f, 0.3f, 1};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->ClearRenderTargetView(rtv, c);
        sc->Present(0, 0);
        ++n;
        Sleep(5);
    }
    printf("d3d11: presented %d frames\n", n);
    return 0;
}

static int RenderD3D9(int seconds) {
    HWND hwnd = MakeWindow(L"frametest d3d9");
    IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) { printf("d3d9: no Direct3D 9\n"); return 3; }
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = hwnd;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
    if (FAILED(hr)) { printf("d3d9: CreateDevice failed 0x%08lx\n", hr); return 3; }
    ULONGLONG end = GetTickCount64() + seconds * 1000ull;
    int n = 0;
    while (GetTickCount64() < end) {
        Pump();
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(n % 255, 40, 90), 1, 0);
        dev->Present(nullptr, nullptr, nullptr, nullptr);
        ++n;
        Sleep(5);
    }
    printf("d3d9: presented %d frames\n", n);
    return 0;
}

static bool Measure(const wchar_t* arg, const char* name, bool required) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" " + arg;
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) { printf("%s: couldn't start\n", name); return !required; }
    frames::SetTarget(pi.dwProcessId);
    Sleep(4000);
    frames::Live live;
    frames::Snapshot(live, 240);
    double rate = frames::PresentRate(pi.dwProcessId);
    printf("%s: valid=%d fps=%.1f frameMs=%.2f low1=%.1f low01=%.1f api=%ls rate=%.1f graph=%zu\n", name, live.valid, live.fps, live.frameMs,
           live.low1, live.low01, live.api, rate, live.recent.size());
    // GPU busy: samples a second apart (the first only primes the counters; a fallback to the whole GPU
    // primes again)
    gpubusy::Reset();
    gpubusy::Reading gb;
    gpubusy::Sample(pi.dwProcessId, nullptr, live, gb);
    for (int i = 0; i < 3 && !gb.valid; ++i) {
        Sleep(1000);
        frames::Snapshot(live, 240);
        gpubusy::Sample(pi.dwProcessId, nullptr, live, gb);
    }
    std::wstring diag = gpubusy::Diag();
    printf("%s: gpu busy valid=%d wholeGpu=%d busy=%.1f%% busyMs=%.3f limit=%ls latency=%.1f ms\n", name, gb.valid, gb.wholeGpu, gb.busyPct,
           gb.busyMs, gpubusy::LimitText(gb.limit), gb.latencyMs);
    printf("%s: gpu busy diag %ls\n", name, diag.c_str());
    // a machine with no GPU engines Windows can count (a VM with only a software renderer) can't test it
    bool noEngines = diag.find(L" used=0 ") != std::wstring::npos;
    if (noEngines) printf("%s: no GPU engines on this machine; GPU busy not checked\n", name);
    // benchmark path
    frames::BenchStart();
    Sleep(1500);
    std::vector<float> b = frames::BenchStop();
    frames::Summary s = frames::Summarize(b);
    printf("%s: bench frames=%zu avg=%.1f low1=%.1f\n", name, s.frames, s.avgFps, s.low1);
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    bool ok = live.valid && live.fps > 20 && rate > 20 && s.frames > 20 && (noEngines || (gb.valid && gb.latencyMs > 0));
    if (code == 3) { printf("%s: renderer unavailable on this machine\n", name); return !required; }
    printf("%s: %s\n", name, ok ? "PASS" : "FAIL");
    return ok || !required;
}

#ifndef FAKEGAME
// the latency/limit estimate on its own (no GPU needed)
static bool EstimateTest() {
    bool ok = true;
    auto check = [&](const char* what, bool cond) { printf("estimate: %s %s\n", what, cond ? "ok" : "WRONG"); ok = ok && cond; };
    gpubusy::Reading r;
    gpubusy::Estimate(0.98, 100, 144, false, gpubusy::Limit::None, r);   // GPU flat out at 100 fps on a 144 Hz screen
    check("GPU-bound", r.limit == gpubusy::Limit::Gpu && r.busyMs > 9.7f && r.busyMs < 9.9f);
    check("GPU-bound latency ~33 ms", r.latencyMs > 32 && r.latencyMs < 34);   // 10 + 10 queued + 9.8 + 3.5
    gpubusy::Estimate(0.40, 100, 144, false, gpubusy::Limit::None, r);   // GPU idle 60% of the time, uneven frames
    check("CPU-bound", r.limit == gpubusy::Limit::Cpu && r.latencyMs > 17 && r.latencyMs < 18);
    gpubusy::Estimate(0.40, 143.5, 144, false, gpubusy::Limit::None, r); // at the refresh rate: V-sync
    check("capped at refresh", r.limit == gpubusy::Limit::Cap);
    gpubusy::Estimate(0.87, 100, 144, false, gpubusy::Limit::Gpu, r);    // hysteresis keeps GPU-bound
    check("hysteresis", r.limit == gpubusy::Limit::Gpu);
    std::vector<float> steady(100, 8.33f), uneven;
    for (int i = 0; i < 100; ++i) uneven.push_back(10.0f + (i % 7) * 1.5f);
    check("steady frames", gpubusy::Steady(steady) && !gpubusy::Steady(uneven));
    return ok;
}

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && !wcscmp(argv[1], L"--d3d11")) return RenderD3D11(argc > 2 ? _wtoi(argv[2]) : 8);
    if (argc > 1 && !wcscmp(argv[1], L"--d3d9")) return RenderD3D9(8);
    LogInit();
    if (!frames::Start()) {
        printf("frame capture didn't start: status=%d error=%lu\n", (int)frames::GetStatus(), frames::LastError());
        return 2;
    }
    printf("frame capture running\n");
    bool ok = EstimateTest();
    ok = Measure(L"--d3d11", "d3d11", true) && ok;
    ok = Measure(L"--d3d9", "d3d9", false) && ok;
    frames::Stop();
    printf(ok ? "ALL PASS\n" : "FAILED\n");
    return ok ? 0 : 1;
}

#endif
#ifdef FAKEGAME
// --preview: a borderless 960x540 "game" drawing a simple scene with Direct2D on its DXGI swapchain
static int RenderPreview(int seconds) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"previewgame";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, L"previewgame", L"Preview Game", WS_POPUP | WS_VISIBLE, 32, 32, 960, 540, nullptr, nullptr, wc.hInstance, nullptr);
    Front(hwnd);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* sc = nullptr;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
    if (FAILED(hr)) return 3;
    ID2D1Factory* f = nullptr;
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &f);
    IDXGISurface* surf = nullptr;
    sc->GetBuffer(0, __uuidof(IDXGISurface), (void**)&surf);
    ID2D1RenderTarget* rt = nullptr;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96, 96);
    if (!f || !surf || FAILED(f->CreateDxgiSurfaceRenderTarget(surf, &props, &rt))) return 3;
    const float W = 960, H = 540;
    // sky: night blue to a warm horizon
    D2D1_GRADIENT_STOP skyStopsArr[3] = {{0.0f, D2D1::ColorF(0x0B1026)}, {0.62f, D2D1::ColorF(0x3B2A5A)}, {1.0f, D2D1::ColorF(0xF08A4B)}};
    ID2D1SolidColorBrush* br = nullptr;
    rt->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF), &br);
    // three layers of hills, drawn as wide ridgelines that scroll at different speeds
    auto ridge = [&](float base, float amp, float freq, float off, float phase) {
        ID2D1PathGeometry* g = nullptr;
        f->CreatePathGeometry(&g);
        ID2D1GeometrySink* k = nullptr;
        g->Open(&k);
        k->BeginFigure(D2D1::Point2F(0, H), D2D1_FIGURE_BEGIN_FILLED);
        for (int x = 0; x <= (int)W; x += 8) {
            float t = (x + off) * freq;
            float y = base - amp * (0.6f * sinf(t + phase) + 0.3f * sinf(t * 2.3f + phase * 1.7f) + 0.1f * sinf(t * 5.1f));
            k->AddLine(D2D1::Point2F((float)x, y));
        }
        k->AddLine(D2D1::Point2F(W, H));
        k->EndFigure(D2D1_FIGURE_END_CLOSED);
        k->Close();
        k->Release();
        return g;
    };
    // the sky, stars and sun don't move: drawn once into a bitmap, so the frames stay cheap on a
    // machine with no GPU (CI) and the recording doesn't slow the "game" down
    ID2D1BitmapRenderTarget* bg = nullptr;
    ID2D1Bitmap* sky = nullptr;
    if (FAILED(rt->CreateCompatibleRenderTarget(D2D1::SizeF(W, H), &bg))) return 3;
    {
        ID2D1SolidColorBrush* b = nullptr;
        bg->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF), &b);
        ID2D1LinearGradientBrush* gb = nullptr;
        ID2D1GradientStopCollection* st = nullptr;
        bg->CreateGradientStopCollection(skyStopsArr, 3, &st);
        bg->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, H * 0.72f)), st, &gb);
        bg->BeginDraw();
        bg->FillRectangle(D2D1::RectF(0, 0, W, H), gb);
        for (int i = 0; i < 70; ++i) {
            float sx = (float)((i * 137) % 960), sy = (float)((i * 59) % 260);
            b->SetColor(D2D1::ColorF(1, 1, 1, 0.35f + 0.3f * sinf((float)i)));
            bg->FillRectangle(D2D1::RectF(sx, sy, sx + 2, sy + 2), b);
        }
        b->SetColor(D2D1::ColorF(0xFFD08A, 0.18f));
        bg->FillEllipse(D2D1::Ellipse(D2D1::Point2F(650, 372), 80, 80), b);
        b->SetColor(D2D1::ColorF(0xFFD08A, 0.95f));
        bg->FillEllipse(D2D1::Ellipse(D2D1::Point2F(650, 372), 46, 46), b);
        bg->EndDraw();
        bg->GetBitmap(&sky);
        b->Release(); gb->Release(); st->Release();
    }
    timeBeginPeriod(1);
    LARGE_INTEGER qf, t0, last;
    QueryPerformanceFrequency(&qf);
    QueryPerformanceCounter(&t0);
    last = t0;
    ULONGLONG end = GetTickCount64() + seconds * 1000ull;
    int n = 0;
    while (GetTickCount64() < end) {
        Pump();
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        float t = (float)((now.QuadPart - t0.QuadPart) / (double)qf.QuadPart);
        rt->BeginDraw();
        rt->DrawBitmap(sky, D2D1::RectF(0, 0, W, H), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        struct { float base, amp, freq, speed; UINT32 color; } layers[3] = {
            {390, 60, 0.006f, 12, 0x5B3E6E}, {440, 45, 0.009f, 30, 0x2E2147}, {500, 35, 0.013f, 70, 0x140F24}};
        for (int l = 0; l < 3; ++l) {
            ID2D1PathGeometry* g = ridge(layers[l].base, layers[l].amp, layers[l].freq, t * layers[l].speed, (float)l * 2.1f);
            br->SetColor(D2D1::ColorF(layers[l].color));
            rt->FillGeometry(g, br);
            g->Release();
        }
        rt->EndDraw();
        sc->Present(0, 0);
        ++n;
        // pace to ~144 fps, with a little jitter and a hitch about every 2.7 seconds
        double target = 6.94 + 0.35 * sin(t * 0.9) + ((n % 389) == 0 ? 38.0 : 0.0);
        for (;;) {
            LARGE_INTEGER c;
            QueryPerformanceCounter(&c);
            double el = (c.QuadPart - last.QuadPart) * 1000.0 / qf.QuadPart;
            if (el >= target) { last = c; break; }
            if (target - el > 1.5) Sleep(1);
        }
    }
    timeEndPeriod(1);
    return 0;
}

// fakegame.exe: a windowed "game" with no console, rendering with D3D11 for 70 seconds
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR cmd, int) {
    if (cmd && wcsstr(cmd, L"--preview")) return RenderPreview(60);
    return RenderD3D11(70);
}
#endif
