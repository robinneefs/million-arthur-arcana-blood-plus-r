// Arcana Blood +R launcher, Linux (build 141; Play since build 142).
//
// The same launcher as on Windows (the screens in ui.inc, the updater in update.inc, the game
// folder in game.inc), in an SDL2 window drawn with OpenGL. What only Linux does is in
// plat_linux.inc. Play (part 3, step 3) writes a launch note into the game folder and asks
// Steam to start the game; our dinput8.dll there loads the mod when it finds a fresh note.
//
// Folders: the launcher's fonts and logo sit next to it (inside the AppImage later, part 3
// step 4). The mod folder (DLLs, rollback.ini, logs) is ~/.local/share/ArcanaPlusR/, a real
// folder the game can read; ARCANA_PLUSR_HOME points it somewhere else for tests.
//
// Build: tools/build-linux-launcher.sh (needs g++ and the SDL2 development files).

#include <SDL.h>
#include <SDL_opengl.h>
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
#include "backends/imgui_impl_sdl.h"
#include "backends/imgui_impl_opengl2.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"

#include "plat_linux.inc"
#include "update.inc"
#include "game.inc"
#include "ui.inc"

using plat::Say;

static GLuint g_logoTex = 0;
static bool LoadLogo(const std::string& path) {
    int w = 0, h = 0, n = 0;
    unsigned char* px = stbi_load(path.c_str(), &w, &h, &n, 4);
    if (!px) return false;
    glGenTextures(1, &g_logoTex);
    glBindTexture(GL_TEXTURE_2D, g_logoTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    stbi_image_free(px);
    g_logo = (ImTextureID)(intptr_t)g_logoTex;
    g_logoW = (float)w; g_logoH = (float)h;
    return true;
}

// drag the borderless window by its title bar (not by its two buttons)
static SDL_HitTestResult HitTest(SDL_Window*, const SDL_Point* pt, void*) {
    if (pt->y >= 0 && pt->y < 34 * g_s && pt->x < (WW - 80) * g_s) return SDL_HITTEST_DRAGGABLE;
    return SDL_HITTEST_NORMAL;
}

// the folder this program is in (fonts, logo), with a '/' at the end
static std::string ExeDir() {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return "./";
    buf[n] = 0;
    std::string s = buf;
    return s.substr(0, s.rfind('/') + 1);
}

int main(int argc, char** argv) {
    std::string resDir = ExeDir();
    const char* home = getenv("ARCANA_PLUSR_HOME");
    g_ourDir = home && *home ? std::string(home) : plat::Home() + "/.local/share/ArcanaPlusR";
    if (g_ourDir.back() != '/') g_ourDir += '/';
    plat::MakeDirs(g_ourDir);
    {   // keep the last 5 runs of the log, like on Windows
        std::string b = g_ourDir + "launcher_log";
        for (int i = 4; i >= 1; i--) {
            std::string from = i == 1 ? b + ".txt" : i == 2 ? b + "_previous.txt" : b + "_previous" + std::to_string(i - 1) + ".txt";
            std::string to = i == 1 ? b + "_previous.txt" : b + "_previous" + std::to_string(i) + ".txt";
            plat::Move(from, to);
        }
    }
    plat::OpenLog(g_ourDir + "launcher_log.txt");
    Say("Arcana Blood +R launcher %s (build %d), Linux", MOD_VERSION, MOD_BUILD);
    Say("Mod folder: %s", g_ourDir.c_str());
    plat::SyncMod(resDir + "mod/", g_ourDir);   // build 142: the mod's DLLs and files into the mod folder
    if (!plat::AppImagePath().empty()) {   // build 144: started from the AppImage (updates work); the last update's old copy goes
        Say("AppImage: %s", plat::AppImagePath().c_str());
        plat::Remove(plat::AppImagePath() + ".old");
    }
    upd::g_dir = g_ourDir;
    upd::g_repo = plat::IniStr(g_ourDir + "rollback.ini", "update", "repo", "robinneefs/million-arthur-arcana-blood-plus-r");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--updated")) {
            std::string a;
            if (i + 1 < argc && argv[i + 1][0] != '-') a = argv[++i];
            g_updatedTo = !a.empty() ? a : upd::Pretty(MOD_VERSION);
        }
    }
    g_gameDir = game::FindGameDir();
    if (!g_gameDir.empty()) ShortPath(g_gameDir);
    else g_gameDirShown = "Game not found in Steam";
    Say("Game folder: %s", g_gameDir.empty() ? "(not found)" : g_gameDir.c_str());
    for (auto& r : plat::SteamRoots()) Say("Steam folder: %s", r.c_str());

    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    setenv("SDL_VIDEO_X11_WMCLASS", "arcana-plusr", 0);    // build 147: matches the AppImage's arcana-plusr.desktop (its icon)
    setenv("SDL_VIDEO_WAYLAND_WMCLASS", "arcana-plusr", 0);
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER | SDL_INIT_GAMECONTROLLER) != 0) {
        Say("SDL could not start: %s", SDL_GetError());
        fprintf(stderr, "Arcana Blood +R: SDL could not start: %s\n", SDL_GetError());
        plat::CloseLog();
        return 1;
    }
    // size: the Windows launcher is its design size x 1.2 at 96 dpi; here, x 1.2 for a
    // 1080-line screen, bigger on bigger screens (Linux does not report DPI reliably)
    SDL_DisplayMode dm{};
    g_s = 1.2f;
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.h > 1300) g_s = 1.2f * dm.h / 1080.0f;
    if (dm.w && WW * g_s > dm.w * 0.95f) g_s = dm.w * 0.95f / WW;
    if (dm.h && WH * g_s > dm.h * 0.95f) g_s = dm.h * 0.95f / WH;

    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    plat::g_win = SDL_CreateWindow("Arcana Blood +R", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, (int)(WW * g_s), (int)(WH * g_s),
                                   SDL_WINDOW_OPENGL | SDL_WINDOW_BORDERLESS);
    if (!plat::g_win) { Say("No window: %s", SDL_GetError()); plat::CloseLog(); return 1; }
    SDL_SetWindowHitTest(plat::g_win, HitTest, nullptr);
    SDL_GLContext gl = SDL_GL_CreateContext(plat::g_win);
    if (!gl) { Say("No OpenGL: %s", SDL_GetError()); plat::CloseLog(); return 1; }
    SDL_GL_MakeCurrent(plat::g_win, gl);
    SDL_GL_SetSwapInterval(1);
    {   // build 147: the same icon as the Windows launcher (taskbar, window switcher)
        int iw = 0, ih = 0, in = 0;
        if (unsigned char* px = stbi_load((resDir + "arcana_plusr-256.png").c_str(), &iw, &ih, &in, 4)) {
            if (SDL_Surface* icon = SDL_CreateRGBSurfaceFrom(px, iw, ih, 32, iw * 4, 0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000)) {
                SDL_SetWindowIcon(plat::g_win, icon);
                SDL_FreeSurface(icon);
            }
            stbi_image_free(px);
        }
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x2190, 0x2193, 0x25CF, 0x25CF, 0};
    std::string fd = resDir + "fonts/";
    ImFontConfig c;
    c.OversampleH = 3;
    c.OversampleV = 1;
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
    ImGui_ImplSDL2_InitForOpenGL(plat::g_win, gl);
    ImGui_ImplOpenGL2_Init();
    if (!LoadLogo(resDir + "rollback_logo.png")) Say("rollback_logo.png could not be read");

    plat::RunThread(upd::CheckThread);
    std::vector<SDL_GameController*> pads;
    Uint64 fq = SDL_GetPerformanceFrequency(), t0 = SDL_GetPerformanceCounter(), last = t0;
    while (!g_quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL2_ProcessEvent(&e);
            if (e.type == SDL_QUIT) g_quit = true;
            else if (e.type == SDL_CONTROLLERDEVICEADDED) {
                if (SDL_GameController* p = SDL_GameControllerOpen(e.cdevice.which)) pads.push_back(p);
            } else if (e.type == SDL_CONTROLLERBUTTONDOWN) {
                if (e.cbutton.button == SDL_CONTROLLER_BUTTON_A) plat::g_padPressed |= plat::PAD_A;
                else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_B) plat::g_padPressed |= plat::PAD_B;
                else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_X) plat::g_padPressed |= plat::PAD_X;
            }
        }
        if (g_quit) break;
        // the updater replaced this launcher: hand over to the new one (part 4)
        if (upd::g_state == upd::S_UPDATED) {
            upd::g_lock.lock();
            std::string next = upd::g_restart, ver = upd::g_rel.pretty;
            upd::g_restart.clear();
            upd::g_lock.unlock();
            if (!next.empty() && plat::Spawn({next, "--updated", ver})) { Say("Started the new launcher."); break; }
        }
        Uint64 now = SDL_GetPerformanceCounter();
        float dt = (float)(now - last) / fq, t = (float)(now - t0) / fq;
        last = now;
        if (SDL_GetWindowFlags(plat::g_win) & SDL_WINDOW_MINIMIZED) { SDL_Delay(30); continue; }

        ImGui_ImplOpenGL2_NewFrame();
        ImGui_ImplSDL2_NewFrame(plat::g_win);
        ImGui::NewFrame();
        Frame(t, dt > 0.1f ? 0.1f : dt);
        ImGui::Render();
        int fw = 0, fh = 0;
        SDL_GL_GetDrawableSize(plat::g_win, &fw, &fh);
        glViewport(0, 0, fw, fh);
        glClearColor(8 / 255.0f, 1 / 255.0f, 2 / 255.0f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL2_RenderDrawData(ImGui::GetDrawData());
        SDL_GL_SwapWindow(plat::g_win);
    }
    ImGui_ImplOpenGL2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    if (g_logoTex) glDeleteTextures(1, &g_logoTex);
    for (auto* p : pads) SDL_GameControllerClose(p);
    SDL_GL_DeleteContext(gl);
    SDL_DestroyWindow(plat::g_win);
    SDL_Quit();
    Say("Launcher closed.");
    plat::CloseLog();
    return 0;
}
