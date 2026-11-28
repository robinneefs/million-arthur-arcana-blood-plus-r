// ===========================================================================
// Build 57: our own on-screen overlay (included into mod.cpp after lobby.inc)
// ===========================================================================
// Drawn with Dear ImGui (MIT licence, third_party/imgui) on top of the game's
// picture. The game renders with Direct3D 9; its renderer object is at
// [0x04DCDB14] and the device at renderer+0x214 (found from the
// Direct3DCreate9 call at 0x62F180 and the CreateDevice call at 0x62F305).
// We replace two entries of the device's function table: Present (draw the
// overlay right before the picture is shown) and Reset (the overlay's
// textures must be let go and made again when the display changes).
//
// Input: keyboard and mouse come from the game window's messages; the
// controller comes from the game's own pad table (raw buttons, same bits as
// an Xbox controller for every pad: see the device read at 0x522D00). While
// the overlay has focus, the game's menus get no input: its "held" and
// "pressed" flags and the key-repeat table are cleared right after the game
// works them out, and keyboard/mouse messages don't reach the game window.
//
// Threads: drawing happens on whatever thread calls Present; the session
// (connect, lobby rules, sending) on the game thread. The overlay only
// writes wishes under g_lobbyLock / atomics; UiGameThreadTick() acts on them.
// ===========================================================================
#include "imgui.h"
#include "imgui_internal.h"
#include "ui_theme.h"
#ifndef UI_HARNESS
#include <wincodec.h>
#endif
#ifndef UI_HARNESS     // (UI_HARNESS: the screens alone, drawn to a picture for checking the layout)
#include <d3d9.h>
#include <dwmapi.h>             // build 123: monitor refresh rate
#include "backends/imgui_impl_dx9.h"
#include "backends/imgui_impl_win32.h"
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
#endif

static const uint32_t G_RENDERER = 0x04DCDB14;   // renderer object; +0x214 = IDirect3DDevice9*
static const uint32_t VT_TITLE = 0x008D2CBC;     // CMLTitle

// Pad raw bits (all pads use the Xbox layout, test: 0x522D00)
enum : uint32_t { PB_UP = 0x1, PB_DOWN = 0x2, PB_LEFT = 0x4, PB_RIGHT = 0x8, PB_START = 0x10, PB_BACK = 0x20,
                  PB_LB = 0x100, PB_RB = 0x200, PB_A = 0x1000, PB_B = 0x2000, PB_X = 0x4000, PB_Y = 0x8000 };

static struct Ui {
    std::atomic<bool> visible{false};
    std::atomic<bool> capture{false};     // the overlay takes the input this frame (set on the game thread)
    std::atomic<bool> drain{false};       // overlay just closed: keep the game's input off until the buttons held then are up
    bool drainArmed = false;              // (build 58) drain only waits for the buttons held when the overlay closed
    uint32_t drainHeld[10] = {};
    int drainFrames = 0;
    bool autoOpened = false;
    int titleStep = 0;                    // build 58: 0 title screen, 1 button down there, 2 released (counting), 3 opened
    int titleWait = 0;
    uint32_t anyRaw = 0;                  // every pad and the keyboard slots, this frame
    char name[32] = "";                   // fallback player name (no Steam name)
    int controller = -1;                  // [ui] controller: -1 = automatic (build 114: the pad used in the menus, follows a switch), else pad 0-9
    // pads (game thread writes, overlay reads)
    uint32_t padRaw[10] = {};
    uint32_t navBits = 0;
    uint32_t screenVt = 0;
    bool netOn = false, netHello = false;
    std::atomic<int> pgReq{0};            // build 91: 3 open our main menu (button on the overlay's first screen)
} U;

static ImFont *g_fBody = nullptr, *g_fTitle = nullptr, *g_fSmall = nullptr;
static void PgSetOpen(bool on);       // our menu open / closed (canvas.inc)
static bool PgIsOpen();
namespace snd { static void Tick(bool menuOpen); static bool BankReady(); static void SetLog(bool on); }   // build 92 (sound.inc)

#ifndef UI_HARNESS
// ---- settings --------------------------------------------------------------
static void UiLoadSettings() {
    wchar_t ini[MAX_PATH];
    _snwprintf(ini, MAX_PATH, L"%lsrollback.ini", util::ModDir());
    wchar_t w[64];
    GetPrivateProfileStringW(L"ui", L"name", L"", w, 64, ini);
    snprintf(U.name, sizeof U.name, "%ls", w);
    if (!U.name[0]) {
        DWORD n = sizeof U.name;
        if (!GetComputerNameA(U.name, &n)) snprintf(U.name, sizeof U.name, "player");
    }
    snprintf(g_uiName, sizeof g_uiName, "%s", U.name);
    GetPrivateProfileStringW(L"ui", L"controller", L"auto", w, 64, ini);
    U.controller = _wcsicmp(w, L"auto") == 0 ? -1 : _wtoi(w);
    if (U.controller < -1 || U.controller > 9) U.controller = -1;
}
// Called by NetBecomeOn (game thread) when a session starts.
static int g_lastMenuPad = -1;   // build 114: the controller that last pressed a button in our menus
static void UiSessionStarted() {
    g_padFollow = U.controller < 0;
    const char* how = "the game's player 1 controller";
    if (U.controller >= 0) { N.localDev = (uint32_t)U.controller; how = "set in rollback.ini"; }
    else if (g_lastMenuPad >= 0) { N.localDev = (uint32_t)g_lastMenuPad; how = "the one used in the menus"; }
    Log("ui: connected; this PC's player uses controller slot %u (%s)", N.localDev, how);
}

// ---- game thread ---------------------------------------------------------------
static bool KeyPressed(int vk);
[[maybe_unused]] static bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
// Build 58 diagnostics: which fields of the title screen object change when the
// "press start" picture turns into the main menu (so a later build can tell the two
// apart exactly). Fields that keep changing (timers) are only logged a few times.
[[maybe_unused]] static void UiTitleWatch(uint32_t vt, uint32_t ptr) {
    static uint32_t lastPtr = 0, prev[0xC0];
    static uint8_t changes[0xC0];
    static int lines = 0;
    static bool readable = false;
    if (vt != VT_TITLE || !ptr || lines >= 160) return;
    if (ptr != lastPtr) {
        lastPtr = ptr;
        MEMORY_BASIC_INFORMATION mi{};
        readable = VirtualQuery((void*)ptr, &mi, sizeof mi) && mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
                   (uintptr_t)mi.BaseAddress + mi.RegionSize >= ptr + sizeof prev;
        if (readable) memcpy(prev, (void*)ptr, sizeof prev);
        memset(changes, 0, sizeof changes);
        Log("ui: title screen object at 0x%08X (%s)", ptr, readable ? "watching its fields" : "not readable");
        return;
    }
    if (!readable) return;
    const uint32_t* cur = reinterpret_cast<const uint32_t*>(ptr);
    for (int i = 1; i < 0xC0 && lines < 160; i++) {          // (0 = vtable)
        uint32_t v = cur[i];
        if (v == prev[i]) continue;
        if (changes[i] < 255) changes[i]++;
        if (changes[i] <= 3) { Log("ui: title +0x%03X: %08X -> %08X (pads %08X)", i * 4, prev[i], v, U.anyRaw); lines++; }
        prev[i] = v;
    }
}
// Build 108: connection trouble. Game thread: DcOnEnd (from NetEnd) opens the pop-up and,
// in a fight or on the loading screen, holds that screen (H_ChildUpdate) until OK; then
// g_dcExit ends the fight (boot.inc) and the game goes back to the title = our main menu.
static struct DcState {
    std::atomic<bool> show{false};
    uint8_t why = 0;
    bool inMatch = false;
    char name[32] = "";
    double openT = -1;
    uint32_t prevNav = 0;
} DC;
static std::atomic<bool> g_dcFreeze{false}, g_dcExit{false}, g_dcSound{false};
static std::atomic<uint32_t> g_dcWaitMs{0}, g_dcAwayMs{0};   // in step with the other game: ms since its last packet
static bool g_uiBlock = false;                 // drawing thread: menus get no input under the pop-up
static bool BootInMatch();
static bool RoomMatchQuietEnd();   // build 112 (roommatch.inc)
static bool RoomMatchOn();
static void RoomMatchTick(uint32_t vt);
static void PcTick(uint32_t vt, bool focused);   // build 124
namespace snd { static void PlayAlert(); }
static void DcOnEnd(const char* why) {
    static const struct { const char* s; uint8_t c; } kMap[] = {
        {"the other player left", 0}, {"the other player closed the game", 1}, {"the other game restarted", 1},
        {"no packets from the other game for a while", 2},
        {"the other player has a different mod build", 3}, {"the other player's game version is different", 6},
        {"the other player has a newer version of the mod: you need to update", 3},
        {"the other player has an older version of the mod: they need to update", 3},
        {"the two games went to different screens", 4}, {"the saved data did not get across", 4},
        {"the two games' saved data have different sizes", 4}, {"the other player switched away for too long", 5}};
    int c = -1;
    for (auto& m : kMap) if (!strcmp(m.s, why)) c = m.c;
    if (c < 0) return;                                  // we ended it ourselves
    bool version = c == 3 || c == 6;                    // build 119: always said (test with Ditn: 12 silent tries)
    if (!version && RoomMatchQuietEnd()) { Log("ui: room match ended before / after the fight (%s): no pop-up", why); return; }   // build 112
    if (N.st != NS_ON && !version) return;              // never got connected
    char nm[32] = "";
    EnterCriticalSection(&g_lobbyLock);
    if (LB.haveThem && LB.them.name[0]) snprintf(nm, sizeof nm, "%s", LB.them.name);
    LeaveCriticalSection(&g_lobbyLock);
    snprintf(DC.name, sizeof DC.name, "%s", nm[0] ? nm : "The other player");
    DC.why = (uint8_t)c;
    DC.inMatch = BootInMatch();
    uint32_t vt, ptr;
    CurScreen(&vt, &ptr);
    bool hold = DC.inMatch && (vt == SCENE_BTL || vt == 0x008D2604 /*Loading*/);
    g_dcFreeze = hold;
    g_dcExit = false;
    DC.openT = -1;
    DC.show = true;
    g_dcSound = true;
    Log("ui: connection lost pop-up (%s; name \"%s\", in a match %s, %s held)", why, DC.name, DC.inMatch ? "yes" : "no",
        hold ? addr::SceneName(vt) : "no screen");
}

// Every frame on the game thread (from PollHotkeys), also when the window is in the background.
static uint32_t g_presents = 0;
static volatile bool g_holdTitle = false;   // build 101: our main menu covers the title screen; keep it on hold
static volatile int g_drawLog = 0;   // build 62: log the next pictures after F1 opens the overlay
static void UiHookWatch();
static void BorderlessTick(bool focused);
static int MmScreen();   // menu.inc
static void UiGameThreadTick(bool focused) {
    UiHookWatch();
    BorderlessTick(focused);   // build 110
    uint32_t vt, ptr;
    CurScreen(&vt, &ptr);
    U.screenVt = vt;
    U.netOn = N.st == NS_ON;
    U.netHello = N.st == NS_HELLO;
    bool inSynced = NetOn() && N.syncedType;
    // F1, or Back + Start on a controller, opens / closes our main menu; not during fights or tests
    static bool comboWas = false;
    bool combo = (U.navBits & (PB_BACK | PB_START)) == (PB_BACK | PB_START);
    bool toggle = (KeyPressed(VK_F1) && focused) || (combo && !comboWas);
    comboWas = combo;
    // build 135: F1 / Back + Start only work on a main menu: ours (its first screen, not rooms,
    // settings, help or My setup) to switch to the normal game, or the game's own title / main
    // menu to come back to ours. Anywhere else in the normal game they do nothing.
    if (toggle && !(PgIsOpen() ? MmScreen() == 0 : vt == VT_TITLE)) {
        static int ignored = 0;
        if (ignored++ < 5) Log("ui: F1 / Back + Start ignored (only on a main menu)");
        toggle = false;
    }
    {
        int req = U.pgReq.exchange(0);
        bool f3 = toggle;
        bool wantMm = req == 3 || f3;
        bool can = !inSynced && g_mode == Mode::Idle && !g_auto;
        // build 101: our main menu is the game's front end. It opens by itself on the game's
        // title screen (from its first picture, so the intro never shows) and every time the
        // game comes back to it; closing it by hand (F1) keeps it shut until the next visit.
        static bool mmShut = false;
        // build 135c: closed by hand = the player picked the normal game; it stays that way when the
        // game comes back to its title screen, until F1 / Back + Start there (user test 135b)
        if (PgIsOpen() && (toggle || !can || f3)) {
            if (can) { mmShut = true; Log("ui: main menu closed by hand (F1 opens it again)"); }
            PgSetOpen(false); toggle = false;
        }
        else if (!PgIsOpen() && wantMm && can) { PgSetOpen(true); mmShut = false; }
        else if (!PgIsOpen() && can && (!NetOn() || RoomMatchOn()) && !mmShut && vt == VT_TITLE) {   // build 112: also right after a room match
            PgSetOpen(true);
            if (!U.visible) U.visible = true;
            U.autoOpened = true;
            Log("ui: main menu opened on the game's title screen (pictures so far %u)", g_presents);
        }
        // the game's title screen stays on hold while our main menu covers it (boot.inc)
        // (build 112: not while a match boots from the title screen: the game's own path runs as it did before build 101)
        g_holdTitle = PgIsOpen() && U.visible.load() && !BootInMatch();
    }
    // build 92: our main menu plays its own music and sounds through the game's sound engine
    // (and logs the sounds the game plays outside fights)
    {
        static bool hookTried = false;
        snd::SetLog(!inSynced && g_mode == Mode::Idle && !g_auto && !NetOn());
        if (!hookTried && snd::BankReady()) { hookTried = true; HookSoundBank(); }
        snd::Tick(PgIsOpen());
        if (g_dcSound.exchange(false)) snd::PlayAlert();   // build 108
        net::RoomTick((int)NET_BUILD);   // build 100: Steam rooms (lobbies)
        RoomMatchTick(vt);               // build 112: matches from the room's tables
        PcTick(vt, focused);             // build 124: Performance check
    }
    // (build 58-100: opened by itself after a press on the "press start" picture; build 101
    // opens our main menu straight away instead, above)
    // the game's own synced screens (old menu path) and tests: overlay steps aside
    if (U.visible && (inSynced || g_mode != Mode::Idle || g_auto)) { U.visible = false; U.drain = true; Log("ui: overlay hidden (game screen in step / test running)"); }
    U.capture = (U.visible.load() && focused && !inSynced && g_mode == Mode::Idle && !g_auto) ||
                (g_postOn.load() && focused) ||  // build 107: the after-match screen over the fight
                (DC.show.load() && focused);     // build 108: connection lost pop-up
    g_dcWaitMs = (N.st == NS_ON && N.syncedType) ? GetTickCount() - N.lastRecv : 0;
    g_dcAwayMs = (N.st == NS_ON && N.peerAwaySince) ? GetTickCount() - N.peerAwaySince : 0;   // build 111
    if (g_closeReq.load() && N.st != NS_OFF) { g_byeClosing = true; NetEnd("you closed the game"); }   // build 111: asked by the window thread
    if (NetOn()) {
        if (U.controller >= 0) N.localDev = (uint32_t)U.controller;
        // build 122: the guest no longer takes player 1's input delay (each player has their own)
    }
}

// From H_Input, after the game read its controllers (only when it reads
// them itself, not when the session feeds it input).
static void UiAfterGameInput() {
    uint32_t nav = 0, any = 0;
    for (uint32_t i = 0; i < addr::PAD_COUNT; i++) {
        uint32_t r = PadU32(i, addr::PAD_RAW0);
        U.padRaw[i] = r;
        any |= r;
        if (i < 8) nav |= r;                  // keyboard (8, 9) drives the overlay through window messages instead
        static uint32_t prev[8];
        if (i < 8) { if (r & ~prev[i]) g_lastMenuPad = (int)i; prev[i] = r; }   // build 114
    }
    U.navBits = nav;
    U.anyRaw = any;
    bool block = U.capture.load();
    if (!block && U.drain.load()) {
        // Build 58 (test 57: the controller stayed blocked after F1): wait only for the
        // buttons that were held when the overlay closed, and never longer than 3/4 s,
        // so a pad that always reports a button (stick drift, a trigger) can't keep it shut.
        if (!U.drainArmed) {
            U.drainArmed = true;
            U.drainFrames = 0;
            for (uint32_t i = 0; i < addr::PAD_COUNT && i < 10; i++) U.drainHeld[i] = U.padRaw[i];
        }
        uint32_t held = 0;
        for (uint32_t i = 0; i < addr::PAD_COUNT && i < 10; i++) { U.drainHeld[i] &= U.padRaw[i]; held |= U.drainHeld[i]; }
        if (!held || ++U.drainFrames > 45) {
            if (held) {
                char b[160]; int n = 0;
                for (uint32_t i = 0; i < addr::PAD_COUNT && i < 10 && n < 140; i++)
                    if (U.drainHeld[i]) n += snprintf(b + n, sizeof b - n, " slot %u=%08X", i, U.drainHeld[i]);
                b[n] = 0;
                Log("ui: game input back (buttons still held:%s)", b);
            } else Log("ui: game input back");
            U.drain = false;
            U.drainArmed = false;
        } else block = true;
    }
    if (block) {
        ClearMenuInputState();
        for (uint32_t i = 0; i < addr::PAD_COUNT; i++) {     // some game code reads the raw buttons (test 53)
            PadU32(i, addr::PAD_RAW0) = 0;
            PadU32(i, addr::PAD_RAW1) = 0;
        }
    }
}

// ---- Direct3D 9 hooks ------------------------------------------------------------
typedef HRESULT(WINAPI* Present_t)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
typedef HRESULT(WINAPI* Reset_t)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
static Present_t o_Present = nullptr;
static Reset_t o_Reset = nullptr;
static IDirect3DDevice9* g_dev = nullptr;
static bool g_imgui = false, g_imguiFailed = false;
static volatile bool g_resetImgui = false;   // build 63: the game moved to a new device
static int g_presentDepth = 0;              // build 63: re-entry guard (another hook calling ours)
static Present_t g_firstPresent = nullptr;  // the device's own Present
static HWND g_uiHwnd = nullptr;
static WNDPROC g_origWndProc = nullptr;
static float g_uiScale = 1.0f;
static DWORD g_presentTid = 0;

// Build 58 (test 57: no mouse pointer): the game hides the Windows pointer. While the
// overlay has the input we show it again (on the window's own thread, where the
// pointer's show count lives) and put it back as it was when the overlay lets go.
// Build 59 (test 58: the pointer vanished after closing and opening a few times):
// - checked on every window message, not only once, since the game hides it again;
// - an empty pointer (the game's "no pointer" shape) is replaced by the arrow;
// - (build 63: the pointer is no longer locked inside the game window; the user plays
//   windowed and wants it free. Only a clip left over from build 59-62 is undone.)
// - the overlay's own pointer is only drawn while the Windows one is really hidden.
static int g_cursorBumps = 0;
static bool g_clipped = false;
static RECT g_oldClip{};
static std::atomic<bool> g_softCursor{false};    // ImGui draws the pointer itself (set by UiFrame)
static void UiCursorOnWindowThread(HWND h, bool cap) {
    if (cap) {
        CURSORINFO ci{};
        ci.cbSize = sizeof ci;
        if (GetCursorInfo(&ci)) {
            if (!(ci.flags & CURSOR_SHOWING))
                for (int i = 0; i < 20 && g_cursorBumps < 40; i++) { g_cursorBumps++; if (ShowCursor(TRUE) >= 0) break; }
            if (!ci.hCursor && !g_softCursor.load()) SetCursor(LoadCursor(nullptr, IDC_ARROW));
        }
    } else {
        while (g_cursorBumps > 0) { ShowCursor(FALSE); g_cursorBumps--; }
        if (g_clipped) {
            g_clipped = false;
            ClipCursor(g_oldClip.right > g_oldClip.left ? &g_oldClip : nullptr);
        }
    }
}

// Build 110: borderless full screen. The game runs windowed (its own option); we take the
// frame off its window and stretch it over the whole monitor (D3D9 scales the picture to
// the window). Done on the window's own thread (posted message), checked once a second.
static const UINT WM_MOD_BORDERLESS = WM_APP + 0x51;
static struct { bool on = false; LONG_PTR style = 0, exStyle = 0; RECT rect{}; } g_bl;
static void BorderlessApply(HWND h, bool want) {
    if (want) {
        HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof mi;
        if (!GetMonitorInfoW(mon, &mi)) return;
        const RECT& m = mi.rcMonitor;
        LONG_PTR st = GetWindowLongPtrW(h, GWL_STYLE);
        RECT wr{};
        GetWindowRect(h, &wr);
        bool frameless = !(st & (WS_CAPTION | WS_THICKFRAME));
        bool covers = wr.left == m.left && wr.top == m.top && wr.right == m.right && wr.bottom == m.bottom;
        if (g_bl.on && frameless && covers) return;
        if (!g_bl.on) { g_bl.style = st; g_bl.exStyle = GetWindowLongPtrW(h, GWL_EXSTYLE); g_bl.rect = wr; }
        SetWindowLongPtrW(h, GWL_STYLE, (st & ~(LONG_PTR)(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_BORDER | WS_DLGFRAME)) | WS_POPUP);
        SetWindowLongPtrW(h, GWL_EXSTYLE, GetWindowLongPtrW(h, GWL_EXSTYLE) & ~(LONG_PTR)(WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_WINDOWEDGE));
        SetWindowPos(h, nullptr, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER);
        Log("ui: borderless: window %s %ldx%ld at %ld,%ld (was %ldx%ld%s)", g_bl.on ? "put back over" : "now covers", m.right - m.left, m.bottom - m.top,
            m.left, m.top, wr.right - wr.left, wr.bottom - wr.top, frameless ? "" : ", with a frame");
        g_bl.on = true;
    } else if (g_bl.on) {
        g_bl.on = false;
        SetWindowLongPtrW(h, GWL_STYLE, g_bl.style);
        SetWindowLongPtrW(h, GWL_EXSTYLE, g_bl.exStyle);
        SetWindowPos(h, nullptr, g_bl.rect.left, g_bl.rect.top, g_bl.rect.right - g_bl.rect.left, g_bl.rect.bottom - g_bl.rect.top,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER);
        Log("ui: borderless off: window frame and size put back (%ldx%ld)", g_bl.rect.right - g_bl.rect.left, g_bl.rect.bottom - g_bl.rect.top);
    }
}

static LRESULT CALLBACK UiWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOD_BORDERLESS) { BorderlessApply(h, wp != 0); return 0; }
    if (msg == WM_ACTIVATEAPP || msg == WM_SIZE) {   // build 110: alt-tab check
        static int logs = 0;
        if (logs++ < 60) Log("ui: window %s (%u x %u)", msg == WM_SIZE ? (wp == SIZE_MINIMIZED ? "minimised" : "resized") : wp ? "in front again" : "in the background",
                             (unsigned)LOWORD(lp), (unsigned)HIWORD(lp));
    }
    // build 108: closing the game tells the other player so (instead of an 8 s time-out there)
    if (msg == WM_CLOSE && N.st != NS_OFF) {
        if (OnGameThread()) { g_byeClosing = true; NetEnd("you closed the game"); }
        else {   // build 111: the game thread says goodbye (UiGameThreadTick); wait for it a moment
            g_closeReq = true;
            for (int i = 0; i < 60 && N.st != NS_OFF; i++) Sleep(5);
            Log("net: window closing: goodbye %s", N.st == NS_OFF ? "sent" : "not sent in time (the other player will see a time-out)");
        }
    }
    if (g_imgui) {
        bool cap = U.capture.load();
        UiCursorOnWindowThread(h, cap);
        if (cap || msg == WM_KEYUP || msg == WM_LBUTTONUP || msg == WM_RBUTTONUP) ImGui_ImplWin32_WndProcHandler(h, msg, wp, lp);
        if (cap) {
            switch (msg) {
            case WM_KEYDOWN: case WM_KEYUP: case WM_CHAR:
            case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
            case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
            case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MOUSEWHEEL:
                if (msg == WM_KEYDOWN && wp >= VK_F1 && wp <= VK_F12) break;   // our hotkeys still reach the game window
                return 0;
            case WM_SETCURSOR:
                if (LOWORD(lp) == HTCLIENT) return TRUE;
                break;
            default: break;
            }
        }
    }
    return CallWindowProcW(g_origWndProc, h, msg, wp, lp);
}

static void UiLoadFonts(float scale);   // (after canvas.inc: it uses its font lookup)

// Build 90: one scale for the whole overlay: the canvas is 1920x1080, fitted into the picture.
static float UiScaleFor(float w, float h) {
    float s = w / 1920.0f < h / 1080.0f ? w / 1920.0f : h / 1080.0f;
    return s < 0.5f ? 0.5f : s;
}
// Build 90: pictures for the game's own sprites (gameart.inc). Managed pool: they
// survive a display reset; a new device drops them (art::FreeAll).
static void* UiMakeTex(const uint32_t* bgra, int w, int h) {
    IDirect3DTexture9* t = nullptr;
    if (!g_dev || FAILED(g_dev->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr)) || !t) return nullptr;
    D3DLOCKED_RECT lr;
    if (FAILED(t->LockRect(0, &lr, nullptr, 0))) { t->Release(); return nullptr; }
    for (int y = 0; y < h; y++) memcpy((uint8_t*)lr.pBits + (size_t)y * lr.Pitch, bgra + (size_t)y * w, (size_t)w * 4);
    t->UnlockRect(0);
    return t;
}
static void UiFreeTex(void* t) { if (t) static_cast<IDirect3DTexture9*>(t)->Release(); }
// build 94: read a picture file of the mod (PNG etc.) with Windows' own image decoder (WIC)
static bool UiLoadImage(const wchar_t* path, std::vector<uint32_t>& px, int& w, int& h) {
    static const GUID CLSID_WicFactory = {0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
    static const GUID IID_WicFactory = {0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
    static const GUID FMT_BGRA = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f}};
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return false;
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* f = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    IWICFormatConverter* cv = nullptr;
    bool ok = false;
    HRESULT hr = CoCreateInstance(CLSID_WicFactory, nullptr, CLSCTX_INPROC_SERVER, IID_WicFactory, (void**)&f);
    if (SUCCEEDED(hr)) hr = f->CreateDecoderFromFilename(path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
    if (SUCCEEDED(hr)) hr = dec->GetFrame(0, &fr);
    if (SUCCEEDED(hr)) hr = f->CreateFormatConverter(&cv);
    if (SUCCEEDED(hr)) hr = cv->Initialize(fr, FMT_BGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    UINT uw = 0, uh = 0;
    if (SUCCEEDED(hr)) hr = cv->GetSize(&uw, &uh);
    if (SUCCEEDED(hr) && uw && uh && uw <= 4096 && uh <= 4096) {
        px.resize((size_t)uw * uh);
        hr = cv->CopyPixels(nullptr, uw * 4, (UINT)(px.size() * 4), (BYTE*)px.data());
        ok = SUCCEEDED(hr);
        w = (int)uw; h = (int)uh;
    }
    if (cv) cv->Release();
    if (fr) fr->Release();
    if (dec) dec->Release();
    if (f) f->Release();
    if (SUCCEEDED(co)) CoUninitialize();
    char n[MAX_PATH];
    snprintf(n, sizeof n, "%ls", wcsrchr(path, L'\\') ? wcsrchr(path, L'\\') + 1 : path);
    if (ok) Log("ui: picture %s read (%dx%d)", n, w, h);
    else Log("ui: picture %s could not be read (0x%08lX)", n, hr);
    return ok;
}

static bool UiInit(IDirect3DDevice9* dev) {
    HWND hwnd = *reinterpret_cast<HWND*>(addr::G_HWND);
    if (!hwnd) return false;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    D3DVIEWPORT9 vp;
    dev->GetViewport(&vp);
    IDirect3DSurface9* bb = nullptr;
    float h = 720.0f;
    if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        D3DSURFACE_DESC d;
        if (SUCCEEDED(bb->GetDesc(&d))) h = (float)d.Height;
        bb->Release();
    }
    {
        float w = 1920.0f;
        IDirect3DSurface9* b2 = nullptr;
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &b2)) && b2) {
            D3DSURFACE_DESC d;
            if (SUCCEEDED(b2->GetDesc(&d))) w = (float)d.Width;
            b2->Release();
        }
        g_uiScale = UiScaleFor(w, h);
    }
    UiLoadFonts(g_uiScale);
    theme::Apply(g_uiScale);
    art::MakeTex = UiMakeTex;
    art::FreeTex = UiFreeTex;
    art::LoadImageFile = UiLoadImage;
    if (!ImGui_ImplWin32_Init(hwnd) || !ImGui_ImplDX9_Init(dev)) {
        Log("ui: overlay could not start (ImGui init failed)");
        return false;
    }
    g_uiHwnd = hwnd;
    g_origWndProc = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)UiWndProc);
    Log("ui: overlay ready (picture %.0f pixels high, scale %.2f, drawing thread %lu, game thread %lu)", h, g_uiScale,
        GetCurrentThreadId(), g_gameTid);
    return true;
}

#endif // UI_HARNESS

// (build 116: the old F1 panel - connect screen, old lobby, controls page, status line - is gone;
// everything runs from our main menu now)

#include "canvas.inc"   // build 106: was playground.inc
#include "menu.inc"
static int MmScreen() { return MM.screen; }
#include "postui.inc"   // build 107: after-match screen
#include "dcui.inc"     // build 108: connection lost pop-up + waiting banner
#include "hudui.inc"    // build 109: info bar + player names in fights
#include "roommatch.inc" // build 112: matches from the room's tables
#ifndef UI_HARNESS
#include "sound.inc"
#endif
static bool PgIsOpen() { return PG.open.load(); }

#ifndef UI_HARNESS
// Our fonts (mod fonts folder first, then Windows' fonts) at the canvas scale.
static void UiLoadFonts(float scale) {
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    static const ImWchar latin[] = {0x0020, 0x00FF, 0};
    auto load = [&](const char* file, float px) -> ImFont* {
        char path[MAX_PATH];
        if (PgFontPath(file, path, sizeof path)) {
            ImFontConfig c;
            c.OversampleH = 2;
            ImFont* f = io.Fonts->AddFontFromFileTTF(path, px * scale, &c, latin);
            if (f) return f;
            Log("ui: font %s could not be read; using the built-in one", file);
        }
        ImFontConfig c;
        c.SizePixels = px * scale;
        return io.Fonts->AddFontDefault(&c);
    };
    const theme::Look& t = theme::T();
    g_fBody = load(t.fontBody, t.bodyPx);
    g_fTitle = load(t.fontTitle, t.titlePx);
    g_fSmall = load(t.fontBody, t.smallPx);
    g_fMenu = load("Michroma-Regular.ttf", MM_MENU_PX);                 // build 91: main menu preview
    g_fUi = load("SairaSemiCondensed-Regular.ttf", MM_UI_PX);
    g_fUiBold = load("SairaSemiCondensed-Bold.ttf", MM_UI_PX);
    for (int i = 0; i < MM_TIERS; i++) {   // build 120b: smaller copies for small text (MmSharp)
        g_tMenu[i] = load("Michroma-Regular.ttf", MM_TIER_PX[i] * MM_MENU_PX / MM_UI_PX);
        g_tUi[i] = load("SairaSemiCondensed-Regular.ttf", MM_TIER_PX[i]);
        g_tUiBold[i] = load("SairaSemiCondensed-Bold.ttf", MM_TIER_PX[i]);
    }
    io.Fonts->Build();
}

// Build 108: the waiting banner and the connection lost pop-up (drawing thread)
// Build 110 (game thread): borderless request (the window thread does it) + how the game runs in the background
static void BorderlessTick(bool focused) {
        static bool bootWindowed = false, haveBoot = false;
        static uint32_t lastPost = 0, bgSince = 0, bgFrames = 0, bgLast = 0;
        static bool wasFocused = true;
        if (!haveBoot) { haveBoot = true; MmLoadPrefs(); bootWindowed = *reinterpret_cast<int*>(0x04DCAD00 + 0x40) != 0;
                         Log("ui: started %s; borderless %s", bootWindowed ? "windowed" : "full screen", g_borderless.load() ? "on" : "off"); }
        HWND hw = *reinterpret_cast<HWND*>(addr::G_HWND);
        uint32_t now = GetTickCount();
        if (g_borderlessFirst.load() && U.screenVt == VT_TITLE) {   // build 111: first start: Borderless by default
            static uint32_t titleSince = 0;
            if (!titleSince) titleSince = now;
            if (now - titleSince > 2000) {
                g_borderlessFirst = false;
                if (!*reinterpret_cast<uint8_t*>(0x051CD27C)) {
                    gcfg::State st;
                    gcfg::Read(st);
                    gcfg::SetWindowed(st, true);
                    Log("ui: first start with Borderless as the default: the game switches from full screen to a window");
                }
            }
        }
        gcfg::ApplyDisplayNow();               // build 110b: Settings > Display changes right away
        bool winNow = *reinterpret_cast<uint8_t*>(0x051CD27C) != 0;   // the mode the game runs in now
        static bool lastWin = winNow;
        if (winNow != lastWin) { lastWin = winNow; lastPost = 0; }
        if (hw && now - lastPost >= (g_bl.on || !winNow ? 1000u : 250u)) {
            lastPost = now;
            bool want = winNow && g_borderless.load();
            if (want || g_bl.on) PostMessageW(hw, WM_MOD_BORDERLESS, want ? 1 : 0, 0);
        }
        if (!focused) {
            if (wasFocused) { bgSince = now; bgFrames = 0; bgLast = now; Log("ui: game in the background (online %s)", NetOn() ? "yes" : "no"); }
            bgFrames++;
            if (now - bgLast >= 5000) { Log("ui: in the background for %u s: %u game frames ran", (now - bgSince) / 1000, bgFrames); bgLast = now; }
        } else if (!wasFocused) {
            Log("ui: game in front again after %u ms; %u game frames ran meanwhile (%.0f per second); online %s", now - bgSince, bgFrames,
                now > bgSince ? bgFrames * 1000.0 / (now - bgSince) : 0.0, NetOn() ? "yes" : "no");
        }
        wasFocused = focused;
    }

// Build 109: info bar + names over our online fights (drawing thread)
static int PcSecondsLeft();
static void HudFrame() {
    if (!U.netOn || U.screenVt != SCENE_BTL) return;
    if (PcActive()) {                                 // build 124: the Performance check runs
        const MmPal& P = MmP();
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        char t[96];
        snprintf(t, sizeof t, "PERFORMANCE CHECK  -  hands off, it plays by itself  -  %d s", PcSecondsLeft());
        float w = HudTextW(g_fUiBold, 18, t) + 60;
        dl->AddRectFilled(CP(960 - w / 2, 4), CP(960 + w / 2, 34), MmC(P.bgBot, 0.88f), CV(6));
        MmLine(dl, 960 - w / 2, 34, w, 1, MmC(P.gold, 0.5f));
        MmText(dl, g_fUiBold, 18, 960, 19, MmC(P.gold), t, 1);
        return;
    }
    char nm[2][32];
    EnterCriticalSection(&g_lobbyLock);
    int my = N.side == 1 ? 1 : 0;
    snprintf(nm[my], 32, "%s", LB.me.name[0] ? LB.me.name : "You");
    snprintf(nm[1 - my], 32, "%s", LB.haveThem && LB.them.name[0] ? LB.them.name : "Opponent");
    LeaveCriticalSection(&g_lobbyLock);
    HudName(0, nm[0]);
    HudName(1, nm[1]);
    if (!MmNetInfoOn()) return;                       // Settings > Online > Connection info
    HudInfo h{};
    h.ping = (int)N.rtt;
    h.delay = (int)ScreenDelay();
    h.rollback = (int)HudRollbackShown();
    h.stutters = (int)g_hud.stutters.load();
    h.desyncs = (int)N.desyncs;
    int s5 = HudRecentStutters(5000), s10 = HudRecentStutters(10000);
    h.quality = (h.ping > 180 || s10 >= 3) ? 2 : (h.ping >= 100 || s5 >= 1) ? 1 : 0;
    HudBar(h, 17);
}

static void DcFrame() {
    double now = ImGui::GetTime();
    if (DC.show.load()) {
        if (DC.openT < 0) { DC.openT = now; DC.prevNav = 0xFFFFFFFFu; }   // buttons held from the fight don't count
        float t = (float)(now - DC.openT);
        DcPopup(DC.name, DC.why, DC.inMatch, t);
        uint32_t nb = U.capture.load() ? U.navBits : 0, fresh = nb & ~DC.prevNav;
        DC.prevNav = nb;
        ImGuiIO& io = ImGui::GetIO();
        ImVec2 m = io.MousePos, a = CP(DC_OK_X0, DC_OK_Y0), b = CP(DC_OK_X1, DC_OK_Y1);
        bool click = ImGui::IsMouseClicked(0) && m.x >= a.x && m.x < b.x && m.y >= a.y && m.y < b.y;
        bool ok = (fresh & PB_A) || ImGui::IsKeyPressed(io.KeyMap[ImGuiKey_Enter]) || ImGui::IsKeyPressed(io.KeyMap[ImGuiKey_Space]) || click;
        if (ok && t > 0.6f) {
            bool held = g_dcFreeze.exchange(false);
            if (held) g_dcExit = true;
            DC.show = false;
            MM.prevNav = 0xFFFFFFFFu;   // build 108b: the OK press must not also pick a main menu entry
            Log("ui: connection lost pop-up: OK (%s)", held ? "ending the fight, back to the main menu" : "nothing held");
        }
        return;
    }
    uint32_t w = g_dcWaitMs.load(), lim = (uint32_t)g_ncfg.timeoutMs, away = g_dcAwayMs.load();
    static double since = -1;
    const char* why = "The connection is not responding";
    if (away > 0) { w = away; lim = NET_AWAY_MS; why = "Switched away from the game"; }   // build 111
    if (w < 1000 || w >= lim) { since = -1; return; }
    if (since < 0) since = now;
    static char nm[32];
    EnterCriticalSection(&g_lobbyLock);
    snprintf(nm, sizeof nm, "%s", LB.haveThem && LB.them.name[0] ? LB.them.name : "the other player");
    LeaveCriticalSection(&g_lobbyLock);
    DcBanner(nm, (int)((lim - w + 999) / 1000), (float)(now - since), why);
}

static void UiFrame(IDirect3DDevice9* dev) {
    ImGuiIO& io = ImGui::GetIO();
    // the mouse pointer is only ours while the overlay has the input
    if (U.capture.load() && !g_softCursor.load()) io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    else io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    // build 90: one scale for the whole overlay (canvas 1920x1080 fitted into the picture);
    // fonts are made again at the new size when the resolution changes, so text stays sharp
    {
        IDirect3DSurface9* b0 = nullptr;
        D3DSURFACE_DESC d0{};
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &b0)) && b0) { b0->GetDesc(&d0); b0->Release(); }
        if (d0.Width && d0.Height) {
            float sc = UiScaleFor((float)d0.Width, (float)d0.Height);
            if (sc > g_uiScale * 1.004f || sc < g_uiScale * 0.996f || g_fontsDirty) {
                if (!g_fontsDirty) Log("ui: picture is now %ux%u, overlay scale %.2f -> %.2f", d0.Width, d0.Height, g_uiScale, sc);
                g_uiScale = sc;
                g_fontsDirty = false;
                UiLoadFonts(sc);
                ImGui_ImplDX9_InvalidateDeviceObjects();     // the font picture is made again by NewFrame
            }
            g_disp = ImVec2((float)d0.Width, (float)d0.Height);
            g_cv = g_uiScale;
            g_cvO = ImVec2((d0.Width - 1920.0f * g_cv) * 0.5f, (d0.Height - 1080.0f * g_cv) * 0.5f);
        }
        theme::Apply(g_uiScale);
        art::NewFrame();
        if (PG.freeArt.exchange(false)) { art::FreeAll(true); Log("ui: game pictures let go"); }
        else art::TrimFiles(PG.open.load() ? 5 : 0);   // build 101: keep the menu's pictures loaded across screens
    }
    ImGui_ImplDX9_NewFrame();
    ImGui_ImplWin32_NewFrame();
    // the picture may be bigger or smaller than the window: draw in back-buffer pixels
    IDirect3DSurface9* bb = nullptr;
    if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        D3DSURFACE_DESC d;
        if (SUCCEEDED(bb->GetDesc(&d)) && io.DisplaySize.x > 0 && io.DisplaySize.y > 0) {
            float sx = d.Width / io.DisplaySize.x, sy = d.Height / io.DisplaySize.y;
            if (io.MousePos.x > -FLT_MAX / 2) { io.MousePos.x *= sx; io.MousePos.y *= sy; }
            io.DisplaySize = ImVec2((float)d.Width, (float)d.Height);
        }
        bb->Release();
    }
    bool show = U.visible.load();
    bool cap = U.capture.load();
    // the Windows pointer (see UiCursorOnWindowThread); while it is hidden for more than
    // a sixth of a second, ImGui draws one itself (back off once Windows shows it again)
    {
        static int hidden = 0, shown = 0, logs = 0;
        static bool wasCap = false;
        CURSORINFO ci{};
        ci.cbSize = sizeof ci;
        bool hw = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor;
        if (cap && !wasCap && logs < 12) {
            logs++;
            RECT cr{}, clip{};
            GetClientRect(g_uiHwnd, &cr);
            GetClipCursor(&clip);
            POINT p = ci.ptScreenPos;
            ScreenToClient(g_uiHwnd, &p);
            Log("ui: mouse: pointer %s (flags %lX, shape %p), at %ld,%ld in a %ldx%ld window, clip %ld,%ld-%ld,%ld, foreground %s, own pointer %s",
                hw ? "visible" : "hidden", ci.flags, (void*)ci.hCursor, p.x, p.y, cr.right, cr.bottom, clip.left, clip.top, clip.right, clip.bottom,
                GetForegroundWindow() == g_uiHwnd ? "yes" : "no", g_softCursor.load() ? "on" : "off");
        }
        wasCap = cap;
        if (!cap) { hidden = shown = 0; g_softCursor = false; }
        else if (!g_softCursor.load()) {
            shown = 0;
            if (!hw && ++hidden > 10) { g_softCursor = true; if (logs < 40) { logs++; Log("ui: mouse: the Windows pointer is hidden; the overlay draws its own"); } }
            if (hw) hidden = 0;
        } else {
            // our own pointer makes ImGui ask Windows for "no pointer", so only the show count tells
            hidden = 0;
            if ((ci.flags & CURSOR_SHOWING) && ++shown > 60) g_softCursor = false;
            if (!(ci.flags & CURSOR_SHOWING)) shown = 0;
        }
        if (g_softCursor.load()) io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;   // don't fight over the shape
    }
    bool post = g_postOn.load();   // build 107
    if (!post) PM.wasOn = false;
    bool dc = DC.show.load();      // build 108
    g_uiBlock = dc;
    io.MouseDrawCursor = (show || post || dc) && cap && g_softCursor.load();
    if (cap) {
        uint32_t b = U.navBits;
        io.NavInputs[ImGuiNavInput_Activate] = (b & PB_A) ? 1.0f : 0.0f;
        io.NavInputs[ImGuiNavInput_Cancel] = (b & PB_B) ? 1.0f : 0.0f;
        io.NavInputs[ImGuiNavInput_Input] = (b & PB_Y) ? 1.0f : 0.0f;
        io.NavInputs[ImGuiNavInput_DpadLeft] = (b & PB_LEFT) ? 1.0f : 0.0f;
        io.NavInputs[ImGuiNavInput_DpadRight] = (b & PB_RIGHT) ? 1.0f : 0.0f;
        io.NavInputs[ImGuiNavInput_DpadUp] = (b & PB_UP) ? 1.0f : 0.0f;
        io.NavInputs[ImGuiNavInput_DpadDown] = (b & PB_DOWN) ? 1.0f : 0.0f;
        io.NavInputs[ImGuiNavInput_FocusPrev] = (b & PB_LB) ? 1.0f : 0.0f;
        io.NavInputs[ImGuiNavInput_FocusNext] = (b & PB_RB) ? 1.0f : 0.0f;
    } else {
        // nothing reaches the overlay while it doesn't have the input
        io.MousePos = ImVec2(-FLT_MAX, -FLT_MAX);
        for (bool& m : io.MouseDown) m = false;
        for (bool& k : io.KeysDown) k = false;
        io.KeyCtrl = io.KeyShift = io.KeyAlt = false;
    }
    ImGui::NewFrame();
    ImGui::PushFont(g_fBody);
    if (!(show && PG.open.load())) MM.wasOpen = false;   // intro plays again next time
    if (post) PmFrame();
    else if (show && PG.open.load()) MmFrame();
    if (!post && !dc) HudFrame();
    DcFrame();
    ImGui::PopFont();
    ImGui::EndFrame();
}

static HRESULT WINAPI H_PresentInner(IDirect3DDevice9* dev, const RECT* a, const RECT* b, HWND c, const RGNDATA* d);
static HRESULT WINAPI H_Present(IDirect3DDevice9* dev, const RECT* a, const RECT* b, HWND c, const RGNDATA* d) {
    if (g_presentDepth > 0 && g_firstPresent) return g_firstPresent(dev, a, b, c, d);   // called again through another hook
    g_presentDepth++;
    HRESULT r = H_PresentInner(dev, a, b, c, d);
    g_presentDepth--;
    return r;
}
// Build 123 (issue #5): what the game really draws with, for the logs and the Performance check:
// graphics cards Windows offers, the one the game uses, v-sync, refresh rate, overlays loaded.
static char g_gpuName[128] = "";
static bool g_gpuIntegratedOnly = false, g_gpuOtherFaster = false;
static int g_refreshHz = 0;
static double g_dwmHz = 0;
static char g_overlays[160] = "";
static bool IsIntegratedName(const char* d, unsigned vendor) {
    if (vendor == 0x8086)   // Intel: built-in unless a discrete Arc (A/B series, "Arc(TM) A770")
        return !(strstr(d, "Arc(TM) A") || strstr(d, "Arc(TM) B") || strstr(d, "Arc A") || strstr(d, "Arc B"));
    if (vendor == 0x1002)   // AMD: "Radeon(TM) Graphics", "Radeon 780M Graphics", "Vega 8 Graphics" are built-in
        return strstr(d, "Graphics") && !strstr(d, "RX") && !strstr(d, "Pro");
    return false;           // NVIDIA and others: a real card
}
static void DisplayInfoLog(IDirect3DDevice9* dev, const char* when) {
    D3DDEVICE_CREATION_PARAMETERS cp{};
    dev->GetCreationParameters(&cp);
    IDirect3D9* d3d = nullptr;
    if (SUCCEEDED(dev->GetDirect3D(&d3d)) && d3d) {
        UINT n = d3d->GetAdapterCount();
        bool usedIgp = false, otherDiscrete = false;
        for (UINT i = 0; i < n && i < 8; i++) {
            D3DADAPTER_IDENTIFIER9 id{};
            if (FAILED(d3d->GetAdapterIdentifier(i, 0, &id))) continue;
            bool igp = IsIntegratedName(id.Description, id.VendorId);
            if (i == cp.AdapterOrdinal) { snprintf(g_gpuName, sizeof g_gpuName, "%s", id.Description); usedIgp = igp; }
            else if (!igp && (id.VendorId == 0x10DE || id.VendorId == 0x1002 || id.VendorId == 0x8086)) otherDiscrete = true;
            Log("display (%s): graphics adapter %u%s: %s (vendor %04lX, device %04lX, driver %u.%u.%u.%u)%s", when, i, i == cp.AdapterOrdinal ? " [the game's]" : "",
                id.Description, id.VendorId, id.DeviceId, HIWORD(id.DriverVersion.HighPart), LOWORD(id.DriverVersion.HighPart),
                HIWORD(id.DriverVersion.LowPart), LOWORD(id.DriverVersion.LowPart), igp ? " - built-in graphics" : "");
        }
        g_gpuIntegratedOnly = usedIgp;
        g_gpuOtherFaster = usedIgp && otherDiscrete;
        if (usedIgp)
            Log("display: the game runs on BUILT-IN graphics%s", otherDiscrete ? " while a faster card is listed (monitor on the wrong port?)" :
                " (on a laptop with a second graphics card, Windows or the driver chose the built-in one)");
        d3d->Release();
    }
    IDirect3DSwapChain9* sc = nullptr;
    D3DPRESENT_PARAMETERS pp{};
    if (SUCCEEDED(dev->GetSwapChain(0, &sc)) && sc) { sc->GetPresentParameters(&pp); sc->Release(); }
    pace::vsync = pp.PresentationInterval != D3DPRESENT_INTERVAL_IMMEDIATE;
    HWND hwnd = *reinterpret_cast<HWND*>(addr::G_HWND);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof mi;
    DEVMODEW dm{};
    dm.dmSize = sizeof dm;
    g_refreshHz = 0;
    if (hwnd && GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
        g_refreshHz = (int)dm.dmDisplayFrequency;
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof ti;
    g_dwmHz = SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.rateRefresh.uiDenominator ? (double)ti.rateRefresh.uiNumerator / ti.rateRefresh.uiDenominator : 0;
    int monitors = GetSystemMetrics(SM_CMONITORS);
    Log("display (%s): %ux%u %s, v-sync %s, monitor %d Hz (exactly %.3f Hz), %d monitor%s%s", when, pp.BackBufferWidth, pp.BackBufferHeight,
        pp.Windowed ? "windowed" : "fullscreen", pace::vsync ? "ON" : "off", g_refreshHz, g_dwmHz, monitors, monitors == 1 ? "" : "s",
        pace::vsync && g_refreshHz && (g_refreshHz < 59 || g_refreshHz > 61) ? " - v-sync on a monitor that is not 60 Hz: uneven frames" : "");
    // overlays and wrappers that sit on the same picture call as ours
    static const struct { const wchar_t* dll; const char* name; } kOv[] = {
        {L"GameOverlayRenderer.dll", "Steam overlay"}, {L"DiscordHook.dll", "Discord overlay"}, {L"RTSSHooks.dll", "RivaTuner"},
        {L"graphics-hook32.dll", "OBS game capture"}, {L"ReShade32.dll", "ReShade"}, {L"nvspcap.dll", "NVIDIA ShadowPlay"},
        {L"igo32.dll", "EA overlay"}, {L"overlay.dll", "an overlay"}, {L"XSplitGameHook32.dll", "XSplit"}};
    int k = 0;
    g_overlays[0] = 0;
    for (auto& o : kOv)
        if (GetModuleHandleW(o.dll)) k += snprintf(g_overlays + k, sizeof g_overlays - k, "%s%s", k ? ", " : "", o.name);
    wchar_t d3dPath[MAX_PATH] = L"", sys[MAX_PATH] = L"";
    GetModuleFileNameW(GetModuleHandleW(L"d3d9.dll"), d3dPath, MAX_PATH);
    GetSystemWindowsDirectoryW(sys, MAX_PATH);
    bool d3dWrapped = d3dPath[0] && _wcsnicmp(d3dPath, sys, wcslen(sys)) != 0;
    Log("display: overlays loaded: %s%s%ls", k ? g_overlays : "none found", d3dWrapped ? "; d3d9.dll is NOT Windows' own: " : "", d3dWrapped ? d3dPath : L"");
}
static HRESULT WINAPI H_PresentInner(IDirect3DDevice9* dev, const RECT* a, const RECT* b, HWND c, const RGNDATA* d) {
    static bool infoDone = false;
    if (dev == g_dev && !infoDone) { infoDone = true; DisplayInfoLog(dev, "start"); }
    if (g_resetImgui && dev == g_dev && g_imgui) {
        g_resetImgui = false;
        art::FreeAll(false);                     // build 90: game pictures belong to the old device
        ImGui_ImplDX9_Shutdown();
        bool ok = ImGui_ImplDX9_Init(dev);
        Log("ui: overlay moved to the new device (%s)", ok ? "ok" : "FAILED");
        if (!ok) g_imguiFailed = true;
    }
    if (dev == g_dev && !g_imguiFailed) {
        if (g_presents++ == 0) { g_presentTid = GetCurrentThreadId(); Log("ui: first picture presented (thread %lu)", g_presentTid); }
        if (!g_imgui) {
            g_imgui = UiInit(dev);
            if (!g_imgui && *reinterpret_cast<HWND*>(addr::G_HWND)) g_imguiFailed = true;
        }
        HRESULT coop = g_imgui ? dev->TestCooperativeLevel() : E_FAIL;
        if (g_imgui && coop != D3D_OK && g_drawLog > 0) { g_drawLog--; Log("ui: draw check: device not ready (%08lX), nothing drawn", (unsigned long)coop); }
        if (g_imgui && coop == D3D_OK) {
            UiFrame(dev);
            ImGui::Render();
            ImDrawData* dd = ImGui::GetDrawData();
            if (g_drawLog > 0) {
                g_drawLog--;
                IDirect3DSurface9* rt = nullptr;
                D3DSURFACE_DESC rd{};
                if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &rt)) && rt) { rt->GetDesc(&rd); rt->Release(); }
                DWORD cw = 0, st = 0, sc = 0;
                dev->GetRenderState(D3DRS_COLORWRITEENABLE, &cw);
                dev->GetRenderState(D3DRS_STENCILENABLE, &st);
                dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &sc);
                Log("ui: draw check: picture %u, %d draw lists, %d vertices, display %.0fx%.0f, back buffer %ux%u, game states before ours: colour write %lX, stencil %lu, scissor %lu",
                    g_presents, dd ? dd->CmdListsCount : -1, dd ? dd->TotalVtxCount : -1, dd ? dd->DisplaySize.x : 0.f, dd ? dd->DisplaySize.y : 0.f,
                    rd.Width, rd.Height, cw, st, sc);
            }
            if (g_drawLog > 0) {
                IDirect3DSurface9* ds = nullptr;
                D3DSURFACE_DESC dsd{};
                if (SUCCEEDED(dev->GetDepthStencilSurface(&ds)) && ds) { ds->GetDesc(&dsd); ds->Release(); }
                Log("ui: draw check: game depth surface %ux%u", dsd.Width, dsd.Height);
            }
            if (dd && dd->CmdListsCount > 0) {
                IDirect3DSurface9 *oldRt = nullptr, *bb = nullptr;
                dev->GetRenderTarget(0, &oldRt);
                if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) dev->SetRenderTarget(0, bb);
                // build 62: no depth surface while we draw (a smaller one left set by the
                // game makes drawing to the full-size back buffer fail)
                IDirect3DSurface9* oldDs = nullptr;
                dev->GetDepthStencilSurface(&oldDs);
                if (oldDs) dev->SetDepthStencilSurface(nullptr);
                if (SUCCEEDED(dev->BeginScene())) {
                    ImGui_ImplDX9_RenderDrawData(dd);
                    dev->EndScene();
                }
                if (oldDs) { dev->SetDepthStencilSurface(oldDs); oldDs->Release(); }
                if (oldRt) { dev->SetRenderTarget(0, oldRt); oldRt->Release(); }
                if (bb) bb->Release();
            }
        }
    }
    else if (g_drawLog > 0) { g_drawLog--; Log("ui: draw check: picture presented by another device (%p, ours %p) or the overlay is off (%d)", (void*)dev, (void*)g_dev, (int)g_imguiFailed); }
    return o_Present(dev, a, b, c, d);
}
static HRESULT WINAPI H_Reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
    if (g_imgui && dev == g_dev) ImGui_ImplDX9_InvalidateDeviceObjects();
    HRESULT r = o_Reset(dev, pp);
    if (g_imgui && dev == g_dev && SUCCEEDED(r)) ImGui_ImplDX9_CreateDeviceObjects();
    Log("ui: display reset (%s)", SUCCEEDED(r) ? "ok" : "failed");
    if (dev == g_dev && SUCCEEDED(r)) DisplayInfoLog(dev, "after reset");   // build 123
    return r;
}

// Waits for the game's Direct3D device, then puts our two functions in its table.
static DWORD WINAPI UiHookThread(LPVOID) {
    for (int i = 0; i < 6000; i++) {          // up to 10 minutes
        uint32_t r = *reinterpret_cast<volatile uint32_t*>(G_RENDERER);
        IDirect3DDevice9* dev = r ? *reinterpret_cast<IDirect3DDevice9* volatile*>(r + 0x214) : nullptr;
        if (dev) {
            Sleep(500);                       // let the game finish setting it up
            void** vt = *reinterpret_cast<void***>(dev);
            DWORD old;
            if (!VirtualProtect(&vt[16], 2 * sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
                Log("ui: could not hook the renderer (VirtualProtect failed, error %lu); no overlay", GetLastError());
                return 0;
            }
            g_dev = dev;
            o_Reset = (Reset_t)vt[16];
            o_Present = (Present_t)vt[17];
            g_firstPresent = o_Present;
            vt[16] = (void*)H_Reset;
            vt[17] = (void*)H_Present;
            VirtualProtect(&vt[16], 2 * sizeof(void*), old, &old);
            FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
            Log("ui: renderer found (device %p), overlay hooks in place", (void*)dev);
            Sleep(5000);
            if (!g_presents) Log("ui: WARNING: no picture presented through the hook in 5 s; the overlay may not show");
            return 0;
        }
        Sleep(100);
    }
    Log("ui: the game's renderer never appeared; no overlay");
    return 0;
}

// Build 63 (test 61/62): during the fight the game stopped presenting through our
// hook, so the overlay was invisible afterwards. Every game frame: if no picture went
// through the hook for half a second, say what the device table holds now and put
// our two functions back (chaining to whatever is there now).
static void UiHookWatch() {
    static uint32_t lastPresents = 0, still = 0;
    static int logs = 0;
    if (!o_Present || g_imguiFailed) return;
    if (g_presents != lastPresents) { lastPresents = g_presents; still = 0; return; }
    if (++still != 30) return;
    uint32_t r = *reinterpret_cast<volatile uint32_t*>(G_RENDERER);
    IDirect3DDevice9* dev = r ? *reinterpret_cast<IDirect3DDevice9* volatile*>(r + 0x214) : nullptr;
    if (!dev) { if (logs < 20) { logs++; Log("ui: hook watch: no pictures for half a second, and no device right now"); } return; }
    void** vt = *reinterpret_cast<void***>(dev);
    auto modName = [](void* a, char* out, size_t n) {
        HMODULE m = nullptr;
        out[0] = 0;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) && m) {
            char path[MAX_PATH];
            if (GetModuleFileNameA(m, path, MAX_PATH)) { const char* b = strrchr(path, '\\'); snprintf(out, n, "%s", b ? b + 1 : path); }
        }
        if (!out[0]) snprintf(out, n, "no module");
    };
    char mp[64], mr[64], mt[64];
    modName(vt[17], mp, sizeof mp);
    modName(vt[16], mr, sizeof mr);
    modName(vt, mt, sizeof mt);
    if (logs < 20) {
        logs++;
        Log("ui: hook watch: no pictures through our hook for half a second (%u so far). Device %p (ours %p), table %p (%s), Present %p (%s, ours %p), Reset %p (%s)",
            g_presents, (void*)dev, (void*)g_dev, (void*)vt, mt, vt[17], mp, (void*)H_Present, vt[16], mr);
    }
    if (dev != g_dev) {
        // a new device: ImGui's textures belong to the old one, so start ImGui over on the new one
        if (logs < 20) { logs++; Log("ui: hook watch: the game uses a new device; the overlay moves to it"); }
        g_resetImgui = true;
        g_dev = dev;
    }
    DWORD old;
    if (vt[17] != (void*)H_Present || vt[16] != (void*)H_Reset) {
        if (VirtualProtect(&vt[16], 2 * sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
            if (vt[16] != (void*)H_Reset) { o_Reset = (Reset_t)vt[16]; vt[16] = (void*)H_Reset; }
            if (vt[17] != (void*)H_Present) { o_Present = (Present_t)vt[17]; vt[17] = (void*)H_Present; }
            VirtualProtect(&vt[16], 2 * sizeof(void*), old, &old);
            FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
            if (logs < 20) { logs++; Log("ui: hook watch: our hook put back in the device table"); }
        } else if (logs < 20) { logs++; Log("ui: hook watch: could not put the hook back (error %lu)", GetLastError()); }
    }
}
static void UiStart() {
    InitializeCriticalSection(&g_lobbyLock);
    UiLoadSettings();
    CreateThread(nullptr, 0, UiHookThread, nullptr, 0, nullptr);
}
#endif // UI_HARNESS

#include "perfcheck.inc" // build 124: Performance check (needs the display info above)
