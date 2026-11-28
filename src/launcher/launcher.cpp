// Arcana Blood +R launcher (build 120), Windows.
//
// A small window in the mod's crimson style (Dear ImGui on Direct3D 9, the mod's fonts and
// logo). It checks GitHub for a newer version (update.inc) and can install it, and Play
// starts the game with the mod (game.inc): it makes sure our small dinput8.dll is in the game
// folder, then starts the game with ARCANA_PLUSR_DIR set, which tells that DLL to load the mod
// from this folder. The game started from Steam directly stays the plain game. Nothing is
// injected into the game, and nothing downloaded is run except the updated launcher itself.
//
// Build 141: the screens (ui.inc), the updater (update.inc) and the game folder (game.inc) are
// shared with the Linux launcher (launcher_linux.cpp); what only Windows has is in plat_win.inc.
// This file is the Windows window: Win32 + Direct3D 9.
//
// Usage:
//   Arcana Blood +R.exe             the window (build 120i: was arcana_launcher.exe)
//   Arcana Blood +R.exe --play      skip the window: put the DLL in place and start the game
//   (--updated v0.2.0 beta: started by the updater; shows "updated to")
//
// Screens (the mock-up): checking, up to date, update available, updating, updated, update did
// not work, plus starting the game / its problems. Controls: mouse, Enter = the gold button,
// Esc = close, controller A = the gold button, X = the other button, B = close.

#include <windows.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <d3d9.h>
#include <cstdio>
#include <cstdint>
#include <cstdarg>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <atomic>
#include "../mod/version.h"
#include "imgui.h"
#include "backends/imgui_impl_dx9.h"
#include "backends/imgui_impl_win32.h"
#include <wincodec.h>

#include "plat_win.inc"
#include "update.inc"
#include "game.inc"
#include "ui.inc"

using plat::Say;
using plat::W;
using plat::U8;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

// ---- window + Direct3D ----
static IDirect3D9* g_d3d = nullptr;
static IDirect3DDevice9* g_dev = nullptr;
static D3DPRESENT_PARAMETERS g_pp{};
static IDirect3DTexture9* g_logoTex = nullptr;

static LRESULT WINAPI WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (ImGui_ImplWin32_WndProcHandler(h, m, w, l)) return 1;
    switch (m) {
    case WM_NCHITTEST: {   // drag the window by its title bar (not by its two buttons)
        POINT pt{(short)LOWORD(l), (short)HIWORD(l)};
        ScreenToClient(h, &pt);
        if (pt.y >= 0 && pt.y < 34 * g_s && pt.x < (WW - 80) * g_s) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_SIZE:
        if (g_dev && w != SIZE_MINIMIZED) {
            g_pp.BackBufferWidth = LOWORD(l);
            g_pp.BackBufferHeight = HIWORD(l);
        }
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static bool LoadLogo(const std::wstring& path) {
    static const GUID FMT_BGRA = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f}};
    IWICImagingFactory* f = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    IWICFormatConverter* cv = nullptr;
    bool ok = false;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    if (SUCCEEDED(hr)) hr = f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
    if (SUCCEEDED(hr)) hr = dec->GetFrame(0, &fr);
    if (SUCCEEDED(hr)) hr = f->CreateFormatConverter(&cv);
    if (SUCCEEDED(hr)) hr = cv->Initialize(fr, FMT_BGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    UINT w = 0, h = 0;
    if (SUCCEEDED(hr)) hr = cv->GetSize(&w, &h);
    if (SUCCEEDED(hr) && w && h && w <= 4096 && h <= 4096) {
        std::vector<uint32_t> px((size_t)w * h);
        if (SUCCEEDED(cv->CopyPixels(nullptr, w * 4, (UINT)(px.size() * 4), (BYTE*)px.data())) &&
            SUCCEEDED(g_dev->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_logoTex, nullptr))) {
            D3DLOCKED_RECT lr;
            if (SUCCEEDED(g_logoTex->LockRect(0, &lr, nullptr, 0))) {
                for (UINT y = 0; y < h; y++) memcpy((uint8_t*)lr.pBits + (size_t)y * lr.Pitch, px.data() + (size_t)y * w, (size_t)w * 4);
                g_logoTex->UnlockRect(0);
                g_logoW = (float)w; g_logoH = (float)h;
                g_logo = (ImTextureID)g_logoTex;
                ok = true;
            }
        }
    }
    if (cv) cv->Release();
    if (fr) fr->Release();
    if (dec) dec->Release();
    if (f) f->Release();
    return ok;
}

static bool MakeDevice() {
    g_d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!g_d3d) return false;
    g_pp.Windowed = TRUE;
    g_pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    g_pp.BackBufferFormat = D3DFMT_UNKNOWN;
    g_pp.EnableAutoDepthStencil = FALSE;
    g_pp.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    if (FAILED(g_d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, plat::g_hwnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &g_pp, &g_dev)) &&
        FAILED(g_d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_REF, plat::g_hwnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &g_pp, &g_dev)))
        return false;
    return true;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring ourDirW = self;
    ourDirW = ourDirW.substr(0, ourDirW.find_last_of(L'\\') + 1);
    g_ourDir = U8(ourDirW);
    {   // build 121: keep the last 5 runs (launcher_log.txt, _previous.txt, _previous2..4.txt), like the mod's log
        std::string b = g_ourDir + "launcher_log";
        for (int i = 4; i >= 1; i--) {
            std::string from = i == 1 ? b + ".txt" : i == 2 ? b + "_previous.txt" : b + "_previous" + std::to_string(i - 1) + ".txt";
            std::string to = i == 1 ? b + "_previous.txt" : b + "_previous" + std::to_string(i) + ".txt";
            plat::Move(from, to);
        }
    }
    plat::OpenLog(g_ourDir + "launcher_log.txt");
    Say("Arcana Blood +R launcher %s (build %d)", MOD_VERSION, MOD_BUILD);
    plat::Remove(g_ourDir + plat::kLauncherFile + ".old");   // left from the last update
    plat::Remove(g_ourDir + "arcana_launcher.exe");          // build 120i: the launcher's old name (test copies)
    plat::Remove(g_ourDir + "arcana_launcher.exe.old");
    upd::g_dir = g_ourDir;
    upd::g_repo = plat::IniStr(g_ourDir + "rollback.ini", "update", "repo", "robinneefs/million-arthur-arcana-blood-plus-r");
    bool quick = false;
    for (int i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"--play")) quick = true;
        else if (!_wcsicmp(argv[i], L"--updated")) {    // the v0.1.0 updater passes no version
            std::string a;
            if (i + 1 < argc && argv[i + 1][0] != L'-') a = U8(argv[++i]);
            g_updatedTo = !a.empty() ? a : upd::Pretty(MOD_VERSION);
        }
    }
    g_gameDir = game::FindGameDir();
    if (!g_gameDir.empty()) ShortPath(g_gameDir);
    else g_gameDirShown = "Game not found in Steam";
    Say("Game folder: %s", g_gameDir.empty() ? "(not found)" : g_gameDir.c_str());

    SetProcessDPIAware();
    HDC sdc = GetDC(nullptr);
    g_s = GetDeviceCaps(sdc, LOGPIXELSX) / 96.0f;
    ReleaseDC(nullptr, sdc);
    if (g_s < 1) g_s = 1;
    g_s *= 1.2f;   // build 120g: the whole window (and all its text) a size bigger, easier to read
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSEXW wc{sizeof wc, CS_CLASSDC, WndProc, 0, 0, inst, LoadIconW(inst, MAKEINTRESOURCEW(1)), LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, L"ArcanaBloodPlusRLauncher", nullptr};
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);
    int w = (int)(WW * g_s), h = (int)(WH * g_s);
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    plat::g_hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"Arcana Blood +R", WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU,
                                   wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
    HWND hwnd = plat::g_hwnd;
    if (!hwnd || !MakeDevice()) {
        Say("No window or Direct3D: starting the game straight away.");
        quick = true;
    }
    if (quick) {   // no window: just put the DLL in place and start
        g_gameDir = game::FindGameDir();
        bool ok = false;
        std::string why = "Steam doesn't have the game installed.";
        if (!g_gameDir.empty()) {
            plat::BeforePlay(g_gameDir, g_ourDir);
            int p = game::PrepareGameFolder(g_gameDir, g_ourDir, false);
            if (p == game::P_OK) { if (plat::AfterPrepare(g_gameDir, why)) ok = plat::StartGame(g_gameDir, g_ourDir, why); }
            else why = p == game::P_FOREIGN ? "Another mod's dinput8.dll is in the game folder: open the launcher without --play to replace it."
                                            : "Could not put dinput8.dll into the game folder (see launcher_log.txt).";
        }
        if (!ok) MessageBoxA(nullptr, why.c_str(), "Arcana Blood +R", MB_OK | MB_ICONWARNING);
        plat::CloseLog();
        return ok ? 0 : 1;
    }
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x2190, 0x2193, 0x25CF, 0x25CF, 0};
    std::string fd = g_ourDir + "fonts\\";
    ImFontConfig c;
    c.OversampleH = 3;
    c.OversampleV = 1;
    // the sizes the screens use (after Bump), each made at its real pixel size
    static const int titlePx[] = {11, 12, 13, 14, 16, 18, 20, 26};
    static const int textPx[] = {15, 16, 17};
    auto load = [&](Family& fam, const int* px, int n) {
        std::string path = fd + fam.file;
        if (!plat::Exists(path)) return;
        for (int i = 0; i < n; i++) {
            int sz = (int)(px[i] * g_s + 0.5f);
            if (ImFont* f = io.Fonts->AddFontFromFileTTF(path.c_str(), (float)sz, &c, ranges)) fam.sizes.push_back({sz, f});
        }
    };
    load(g_famTitle, titlePx, 8);
    load(g_famText, textPx, 3);
    load(g_famBold, textPx, 3);
    if (!g_famTitle.sizes.empty()) g_fTitle = g_famTitle.sizes.back().f;
    if (!g_famText.sizes.empty()) g_fText = g_famText.sizes.back().f;
    if (!g_famBold.sizes.empty()) g_fBold = g_famBold.sizes.back().f;
    ImFont* def = io.Fonts->AddFontDefault();
    if (!g_fTitle) g_fTitle = def;
    if (!g_fText) g_fText = def;
    if (!g_fBold) g_fBold = g_fText;
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX9_Init(g_dev);
    if (!LoadLogo(ourDirW + L"rollback_logo.png")) Say("rollback_logo.png could not be read");

    plat::RunThread(upd::CheckThread);
    LARGE_INTEGER fq, t0, tp;
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&t0);
    tp = t0;
    MSG msg{};
    while (!g_quit) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) g_quit = true;
        }
        if (g_quit) break;
        // the updater replaced this launcher: hand over to the new one
        if (upd::g_state == upd::S_UPDATED) {
            upd::g_lock.lock();
            std::string next = upd::g_restart;
            std::string ver = upd::g_rel.pretty;
            upd::g_lock.unlock();
            if (!next.empty()) {
                std::wstring nextW = W(next);
                std::wstring cmd = L"\"" + nextW + L"\" --updated \"" + W(ver) + L"\"";
                STARTUPINFOW si{sizeof si};
                PROCESS_INFORMATION pi{};
                if (CreateProcessW(nextW.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, ourDirW.c_str(), &si, &pi)) {
                    Say("Started the new launcher.");
                    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
                    break;
                }
                Say("Could not start the new launcher (error %lu); this one goes on.", GetLastError());
                upd::g_lock.lock();
                upd::g_restart.clear();
                upd::g_lock.unlock();
            }
        }
        QueryPerformanceCounter(&tp);
        static LARGE_INTEGER last = t0;
        float dt = (float)(tp.QuadPart - last.QuadPart) / fq.QuadPart;
        last = tp;
        float t = (float)(tp.QuadPart - t0.QuadPart) / fq.QuadPart;
        if (IsIconic(hwnd)) { Sleep(30); continue; }

        ImGui_ImplDX9_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        Frame(t, dt > 0.1f ? 0.1f : dt);
        ImGui::EndFrame();
        g_dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        g_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        g_dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        g_dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(8, 1, 2), 1.0f, 0);
        if (g_dev->BeginScene() >= 0) {
            ImGui::Render();
            ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
            g_dev->EndScene();
        }
        HRESULT r = g_dev->Present(nullptr, nullptr, nullptr, nullptr);
        if (r == D3DERR_DEVICELOST && g_dev->TestCooperativeLevel() == D3DERR_DEVICENOTRESET) {
            ImGui_ImplDX9_InvalidateDeviceObjects();
            if (g_dev->Reset(&g_pp) >= 0) ImGui_ImplDX9_CreateDeviceObjects();
        }
    }
    ImGui_ImplDX9_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    if (g_logoTex) g_logoTex->Release();
    if (g_dev) g_dev->Release();
    if (g_d3d) g_d3d->Release();
    DestroyWindow(hwnd);
    Say("Launcher closed.");
    plat::CloseLog();
    return 0;
}
