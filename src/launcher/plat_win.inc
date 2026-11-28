// Build 141: everything in the launcher that only Windows has (included into launcher.cpp).
// The shared parts (update.inc, game.inc, ui.inc) call these through namespace plat, with
// UTF-8 paths; the Linux launcher has the same functions in plat_linux.inc.

#include <winhttp.h>
#include <bcrypt.h>

namespace plat {

static const char kSep = '\\';
static const char* kLauncherFile = "Arcana Blood +R.exe";   // build 120i: the launcher's file name (updater)
static const bool kNeedSteamForPlay = false;                  // Windows: the game itself asks for Steam
static const char* kUpdateAsset = "-files.tar";               // the release asset the updater takes
static const bool kSelfUpdate = false;                        // Windows: the tar is unpacked over our folder
static bool CanUpdateHere() { return true; }
static std::string InstallSelf(const std::string&, std::string& why) { why = "Not used on Windows."; return ""; }

static std::wstring W(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::string U8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

// ---- log: launcher_log.txt next to the launcher ----
static FILE* g_log = nullptr;
static void Say(const char* fmt, ...) {
    if (!g_log) return;
    char line[2048];
    va_list ap; va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(g_log, "%s\n", line);
    fflush(g_log);
}
static void OpenLog(const std::string& path) { g_log = _wfopen(W(path).c_str(), L"wb"); }
static void CloseLog() { if (g_log) fclose(g_log); g_log = nullptr; }

// ---- threads ----
struct Mutex {
    CRITICAL_SECTION cs;
    Mutex() { InitializeCriticalSection(&cs); }
    void lock() { EnterCriticalSection(&cs); }
    void unlock() { LeaveCriticalSection(&cs); }
};
static DWORD WINAPI ThreadStart(LPVOID p) { ((void (*)())p)(); return 0; }
static void RunThread(void (*fn)()) {
    HANDLE h = CreateThread(nullptr, 0, ThreadStart, (LPVOID)fn, 0, nullptr);
    if (h) CloseHandle(h);
}

// ---- files (UTF-8 paths) ----
static bool Exists(const std::string& p) {
    DWORD a = GetFileAttributesW(W(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static bool IsDir(const std::string& p) {
    DWORD a = GetFileAttributesW(W(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static std::string ReadAll(const std::string& p) {
    FILE* f = _wfopen(W(p).c_str(), L"rb");
    std::string s;
    if (!f) return s;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}
static bool WriteAll(const std::string& p, const char* d, size_t n) {
    FILE* f = _wfopen(W(p).c_str(), L"wb");
    if (!f) return false;
    bool ok = fwrite(d, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}
static bool Copy(const std::string& from, const std::string& to) { return CopyFileW(W(from).c_str(), W(to).c_str(), FALSE) != 0; }
static bool Move(const std::string& from, const std::string& to) { return MoveFileExW(W(from).c_str(), W(to).c_str(), MOVEFILE_REPLACE_EXISTING) != 0; }
static bool MoveNew(const std::string& from, const std::string& to) { return MoveFileExW(W(from).c_str(), W(to).c_str(), 0) != 0; }
static bool Remove(const std::string& p) { return DeleteFileW(W(p).c_str()) != 0; }
static void MakeDir(const std::string& p) { CreateDirectoryW(W(p).c_str(), nullptr); }
static void RemoveTree(const std::string& d) {
    WIN32_FIND_DATAW f;
    std::wstring wd = W(d);
    HANDLE h = FindFirstFileW((wd + L"\\*").c_str(), &f);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = f.cFileName;
            if (n == L"." || n == L"..") continue;
            std::wstring p = wd + L"\\" + n;
            if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTree(U8(p));
            else { SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW(p.c_str()); }
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }
    RemoveDirectoryW(wd.c_str());
}
static bool SameText(const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) == 0; }   // file names: Windows ignores case

// ---- rollback.ini ----
static int IniInt(const std::string& ini, const char* sec, const char* key, int def) {
    return GetPrivateProfileIntW(W(sec).c_str(), W(key).c_str(), def, W(ini).c_str());
}
static std::string IniStr(const std::string& ini, const char* sec, const char* key, const char* def) {
    wchar_t v[512];
    GetPrivateProfileStringW(W(sec).c_str(), W(key).c_str(), W(def).c_str(), v, 512, W(ini).c_str());
    return U8(v);
}

// ---- HTTPS GET; progress(got, total) is called while it reads ----
static bool HttpGet(const std::string& url8, std::string& out, int timeoutMs, const char* accept8,
                    void (*progress)(uint64_t, uint64_t)) {
    out.clear();
    std::wstring url = W(url8);
    URL_COMPONENTS u{sizeof u};
    wchar_t host[256] = L"", path[2048] = L"";
    u.lpszHostName = host; u.dwHostNameLength = 256;
    u.lpszUrlPath = path; u.dwUrlPathLength = 2048;
    u.dwSchemeLength = (DWORD)-1; u.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u)) return false;
    std::wstring p = path;
    if (u.lpszExtraInfo && u.dwExtraInfoLength) p.append(u.lpszExtraInfo, u.dwExtraInfoLength);
    HINTERNET s = WinHttpOpen(L"ArcanaBloodPlusR-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) s = WinHttpOpen(L"ArcanaBloodPlusR-launcher", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);   // older Windows
    if (!s) return false;
    WinHttpSetTimeouts(s, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
    bool ok = false;
    HINTERNET c = WinHttpConnect(s, host, u.nPort, 0);
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", p.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    if (r) {
        std::wstring hdr = accept8 ? std::wstring(L"Accept: ") + W(accept8) + L"\r\n" : L"";
        if (WinHttpSendRequest(r, hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(), (DWORD)-1, nullptr, 0, 0, 0) &&
            WinHttpReceiveResponse(r, nullptr)) {
            DWORD code = 0, sz = sizeof code;
            WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &sz, nullptr);
            wchar_t len[32] = L"";
            DWORD ls = sizeof len;
            uint64_t total = 0;
            if (WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH, nullptr, len, &ls, nullptr)) total = _wcstoui64(len, nullptr, 10);
            DWORD n = 0;
            static char buf[65536];
            ok = code == 200;
            while (ok && WinHttpReadData(r, buf, sizeof buf, &n) && n) {
                out.append(buf, n);
                if (progress) progress(out.size(), total);
            }
            if (!ok) Say("  (the server answered %lu)", code);
        }
        WinHttpCloseHandle(r);
    }
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return ok;
}

static std::string Sha256Hex(const std::string& data) {
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE h = nullptr;
    unsigned char d[32];
    std::string hex;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return hex;
    if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0 &&
        BCryptHashData(h, (PUCHAR)data.data(), (ULONG)data.size(), 0) == 0 &&
        BCryptFinishHash(h, d, 32, 0) == 0) {
        char t[3];
        for (int i = 0; i < 32; i++) { snprintf(t, 3, "%02x", d[i]); hex += t; }
    }
    if (h) BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    return hex;
}

static void OpenUrl(const std::string& url) { ShellExecuteW(nullptr, L"open", W(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

// ---- Steam and the game ----
static const wchar_t* kExeNameW = L"Million Arthur.exe";
static bool SteamRunning() { return FindWindowW(L"vguiPopupWindow", nullptr) || FindWindowW(L"SDL_app", L"Steam"); }
// Steam's own folder(s); the game is looked for in their library folders
static std::vector<std::string> SteamRoots() {
    wchar_t steam[MAX_PATH] = L"";
    DWORD sz = sizeof steam;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, steam, &sz) != ERROR_SUCCESS) {
        sz = sizeof steam;
        RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath", RRF_RT_REG_SZ, nullptr, steam, &sz);
    }
    if (!steam[0]) return {};
    for (wchar_t* c = steam; *c; c++) if (*c == L'/') *c = L'\\';
    return {U8(steam)};
}
static DWORD FindGamePid() {
    DWORD pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W e{sizeof e};
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
        if (_wcsicmp(e.szExeFile, kExeNameW) == 0) { pid = e.th32ProcessID; break; }
    CloseHandle(snap);
    return pid;
}
static bool GameRunning() { return FindGamePid() != 0; }
// the game is up once it has a visible window of its own
static bool GameWindowUp() {
    DWORD pid = FindGamePid();
    if (!pid) return false;
    for (HWND h = FindWindowW(nullptr, nullptr); h; h = GetWindow(h, GW_HWNDNEXT)) {
        DWORD p = 0;
        GetWindowThreadProcessId(h, &p);
        if (p == pid && IsWindowVisible(h) && !GetWindow(h, GW_OWNER)) return true;
    }
    return false;
}
// is this dinput8.dll one of ours? (its file details say "Arcana Blood +R")
static bool IsOurLoader(const std::string& p8) {
    std::wstring p = W(p8);
    DWORD h = 0, n = GetFileVersionInfoSizeW(p.c_str(), &h);
    if (!n) return false;
    std::vector<char> buf(n);
    if (!GetFileVersionInfoW(p.c_str(), 0, n, buf.data())) return false;
    wchar_t* v = nullptr;
    UINT len = 0;
    return VerQueryValueW(buf.data(), L"\\StringFileInfo\\040904B0\\ProductName", (void**)&v, &len) && v && !wcscmp(v, L"Arcana Blood +R");
}

// Build 119 put the whole mod in <game>\ArcanaPlusR\: take its settings over once, then tidy it away
static void MoveFrom119(const std::string& gameDir, const std::string& ourDir) {
    std::string old = gameDir + "\\ArcanaPlusR";
    if (!IsDir(old)) return;
    std::string ini = ourDir + "rollback.ini", oldIni = old + "\\rollback.ini";
    if (Exists(oldIni) && ReadAll(ini).find("[setup]") == std::string::npos) {
        Copy(oldIni, ini);
        Say("Settings and My setup taken over from the game folder (build 119).");
    }
    RemoveTree(old);
    Say("Removed the old ArcanaPlusR folder from the game folder.");
}

// Build 123 (issue #5): on laptops with two graphics chips, Windows or the driver often runs the
// game on the weak built-in one (the game never asks for the fast card). Set Windows' own per-app
// graphics choice for the game's exe to "High performance" (Settings > System > Display >
// Graphics; per user, nothing in the game folder). A choice the player made themselves is left
// alone; ours is removed again when [display] fast_gpu=0.
static void PreferFastGpu(const std::wstring& exe, const std::wstring& ourDir) {
    std::wstring ini = ourDir + L"rollback.ini";
    bool on = GetPrivateProfileIntW(L"display", L"fast_gpu", 1, ini.c_str()) != 0;
    bool ours = GetPrivateProfileIntW(L"display", L"fast_gpu_set_by_us", 0, ini.c_str()) != 0;
    static const wchar_t* kKey = L"Software\\Microsoft\\DirectX\\UserGpuPreferences";
    static const wchar_t* kHigh = L"GpuPreference=2;";
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kKey, 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) {
        Say("Graphics card choice: could not open the Windows setting.");
        return;
    }
    wchar_t cur[128] = L"";
    DWORD type = 0, len = sizeof cur - sizeof(wchar_t);
    bool has = RegQueryValueExW(k, exe.c_str(), nullptr, &type, (BYTE*)cur, &len) == ERROR_SUCCESS && type == REG_SZ;
    if (on) {
        if (!has) {
            if (RegSetValueExW(k, exe.c_str(), 0, REG_SZ, (const BYTE*)kHigh, (DWORD)((wcslen(kHigh) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS) {
                WritePrivateProfileStringW(L"display", L"fast_gpu_set_by_us", L"1", ini.c_str());
                Say("Graphics card: Windows now runs the game on the fast graphics card (High performance).");
            }
        } else if (!wcsstr(cur, L"GpuPreference=2;") && !ours) {
            Say("Graphics card: you chose \"%s\" for the game in Windows' graphics settings; left as it is.", U8(cur).c_str());
        }
    } else if (ours && has && !wcscmp(cur, kHigh)) {
        RegDeleteValueW(k, exe.c_str());
        WritePrivateProfileStringW(L"display", L"fast_gpu_set_by_us", nullptr, ini.c_str());
        Say("Graphics card: Windows' choice for the game removed again (fast_gpu=0).");
    }
    RegCloseKey(k);
}

static const double kStartWaitS = 20;   // the starting screen closes after this at the latest
// Linux only (Windows never shows the Start Steam button)
static void StartSteam() { OpenUrl("steam://open/main"); }
// before the game folder is checked: tidy up after build 119
static void BeforePlay(const std::string& gameDir, const std::string& ourDir) { MoveFrom119(gameDir, ourDir); }
// after dinput8.dll is in place: remember the game folder (the uninstaller removes dinput8.dll there)
static bool AfterPrepare(const std::string& gameDir, std::string&) {
    std::wstring g = W(gameDir);
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\ArcanaBloodPlusR", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, L"GameDir", 0, REG_SZ, (const BYTE*)g.c_str(), (DWORD)((g.size() + 1) * 2));
        RegCloseKey(k);
    }
    return true;
}

// start the game with the mod; false + why when it could not start
static bool StartGame(const std::string& gameDir8, const std::string& ourDir8, std::string& why) {
    std::wstring gameDir = W(gameDir8), ourDir = W(ourDir8);
    std::wstring exe = gameDir + L"\\" + kExeNameW;
    PreferFastGpu(exe, ourDir);       // build 123
    // Tell the Steam layer which game this is, so it runs without being relaunched by Steam
    // (Steam itself must be running), and tell our dinput8.dll where the mod is.
    SetEnvironmentVariableW(L"SteamAppId", L"989550");
    SetEnvironmentVariableW(L"SteamGameId", L"989550");
    SetEnvironmentVariableW(L"ARCANA_PLUSR_DIR", ourDir.c_str());
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\"";
    BOOL ok = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, gameDir.c_str(), &si, &pi);
    SetEnvironmentVariableW(L"ARCANA_PLUSR_DIR", nullptr);
    if (!ok) { why = "Windows could not start the game."; Say("Could not start the game (error %lu).", GetLastError()); return false; }
    Say("Game started (pid %lu).", pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// ---- the window (set by wWinMain) ----
static HWND g_hwnd = nullptr;
static void Minimize() { ShowWindow(g_hwnd, SW_MINIMIZE); }

// ---- controller (XInput, loaded by hand: no extra DLL needed when there is none) ----
static const unsigned PAD_A = 1, PAD_B = 2, PAD_X = 4;
struct XState { DWORD packet; WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
typedef DWORD(WINAPI* XInputGetState_t)(DWORD, XState*);
static XInputGetState_t g_xget = nullptr;
static WORD g_padPrev = 0;
// buttons pressed since the last frame (PAD_A / PAD_B / PAD_X)
static unsigned PadPressed() {
    if (!g_xget) {
        static bool tried = false;
        if (tried) return 0;
        tried = true;
        HMODULE x = LoadLibraryW(L"xinput1_4.dll");
        if (!x) x = LoadLibraryW(L"xinput1_3.dll");
        if (!x) x = LoadLibraryW(L"xinput9_1_0.dll");
        if (x) g_xget = (XInputGetState_t)GetProcAddress(x, "XInputGetState");
        if (!g_xget) return 0;
    }
    WORD now = 0;
    for (DWORD i = 0; i < 4; i++) { XState s{}; if (g_xget(i, &s) == 0) now |= s.buttons; }
    WORD pressed = now & ~g_padPrev;
    g_padPrev = now;
    if (GetForegroundWindow() != g_hwnd) return 0;
    return (pressed & 0x1000 ? PAD_A : 0) | (pressed & 0x2000 ? PAD_B : 0) | (pressed & 0x4000 ? PAD_X : 0);
}

}  // namespace plat
