// Build 141: everything in the launcher that only Linux has (included into launcher_linux.cpp).
// Same functions as plat_win.inc, so the shared screens, updater and game-folder code work
// unchanged. Paths are UTF-8 with '/'.
//
// Nothing here needs a library at build time beyond SDL2 and OpenGL: downloads use the
// system's libcurl, opened at run time (it is on practically every Linux, SteamOS included).

#include <unistd.h>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace plat {

static const char kSep = '/';
static const char* kLauncherFile = "Arcana Blood +R.AppImage";   // part 4: the AppImage replaces itself
static const bool kNeedSteamForPlay = true;                      // Linux: the game is started through Steam
static const char* kUpdateAsset = "-x86_64.AppImage";            // build 144: the release asset the updater takes
static const bool kSelfUpdate = true;                            // build 144: the download replaces the AppImage

// ---- log ----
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
static void OpenLog(const std::string& path) { g_log = fopen(path.c_str(), "wb"); }
static void CloseLog() { if (g_log) fclose(g_log); g_log = nullptr; }

// ---- threads ----
struct Mutex {
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    void lock() { pthread_mutex_lock(&m); }
    void unlock() { pthread_mutex_unlock(&m); }
};
static void* ThreadStart(void* p) { ((void (*)())p)(); return nullptr; }
static void RunThread(void (*fn)()) {
    pthread_t t;
    if (pthread_create(&t, nullptr, ThreadStart, (void*)fn) == 0) pthread_detach(t);
}

// ---- files ----
static bool Exists(const std::string& p) { struct stat s; return stat(p.c_str(), &s) == 0 && S_ISREG(s.st_mode); }
static bool IsDir(const std::string& p) { struct stat s; return stat(p.c_str(), &s) == 0 && S_ISDIR(s.st_mode); }
static std::string ReadAll(const std::string& p) {
    FILE* f = fopen(p.c_str(), "rb");
    std::string s;
    if (!f) return s;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}
static bool WriteAll(const std::string& p, const char* d, size_t n) {
    FILE* f = fopen(p.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(d, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}
static bool Copy(const std::string& from, const std::string& to) {
    struct stat s;
    if (stat(from.c_str(), &s) != 0) return false;
    std::string d = ReadAll(from);
    if (d.size() != (size_t)s.st_size) return false;
    std::string tmp = to + ".plusr-tmp";
    if (!WriteAll(tmp, d.data(), d.size())) { unlink(tmp.c_str()); return false; }
    chmod(tmp.c_str(), s.st_mode & 0777);
    return rename(tmp.c_str(), to.c_str()) == 0;
}
static bool Move(const std::string& from, const std::string& to) { return rename(from.c_str(), to.c_str()) == 0; }
static bool MoveNew(const std::string& from, const std::string& to) {
    if (access(to.c_str(), F_OK) == 0) return false;
    return rename(from.c_str(), to.c_str()) == 0;
}
static bool Remove(const std::string& p) { return unlink(p.c_str()) == 0; }
static void MakeDir(const std::string& p) {
    std::string q = p;
    while (q.size() > 1 && q.back() == '/') q.pop_back();
    mkdir(q.c_str(), 0755);
}
static void MakeDirs(const std::string& p) {
    for (size_t i = 1; i <= p.size(); i++)
        if (i == p.size() || p[i] == '/') mkdir(p.substr(0, i).c_str(), 0755);
}
static void RemoveTree(const std::string& d) {
    if (DIR* dir = opendir(d.c_str())) {
        while (dirent* e = readdir(dir)) {
            std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            std::string p = d + "/" + n;
            struct stat s;
            if (lstat(p.c_str(), &s) == 0 && S_ISDIR(s.st_mode)) RemoveTree(p);
            else unlink(p.c_str());
        }
        closedir(dir);
    }
    rmdir(d.c_str());
}
static bool SameText(const std::string& a, const std::string& b) { return a == b; }   // Linux file names keep their case

// ---- rollback.ini (the same format Windows reads with GetPrivateProfile*) ----
static bool IniFind(const std::string& ini, const char* sec, const char* key, std::string& out) {
    std::string t = ReadAll(ini), cur;
    size_t i = 0;
    auto eq = [](const std::string& a, const char* b) {
        size_t n = strlen(b);
        if (a.size() != n) return false;
        for (size_t k = 0; k < n; k++) if (tolower((unsigned char)a[k]) != tolower((unsigned char)b[k])) return false;
        return true;
    };
    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    if (t.size() >= 3 && (unsigned char)t[0] == 0xEF && (unsigned char)t[1] == 0xBB && (unsigned char)t[2] == 0xBF) i = 3;
    while (i < t.size()) {
        size_t e = t.find('\n', i);
        std::string l = trim(t.substr(i, e == std::string::npos ? std::string::npos : e - i));
        i = e == std::string::npos ? t.size() : e + 1;
        if (l.empty() || l[0] == ';' || l[0] == '#') continue;
        if (l[0] == '[') { size_t r = l.find(']'); cur = trim(l.substr(1, r == std::string::npos ? std::string::npos : r - 1)); continue; }
        size_t q = l.find('=');
        if (q == std::string::npos || !eq(cur, sec) || !eq(trim(l.substr(0, q)), key)) continue;
        out = trim(l.substr(q + 1));
        if (out.size() >= 2 && out.front() == '"' && out.back() == '"') out = out.substr(1, out.size() - 2);
        return true;
    }
    return false;
}
static int IniInt(const std::string& ini, const char* sec, const char* key, int def) {
    std::string v;
    return IniFind(ini, sec, key, v) && !v.empty() ? atoi(v.c_str()) : def;
}
static std::string IniStr(const std::string& ini, const char* sec, const char* key, const char* def) {
    std::string v;
    return IniFind(ini, sec, key, v) ? v : std::string(def);
}

// ---- HTTPS GET through the system's libcurl (opened at run time) ----
typedef void CURL;
struct curl_slist;
static struct {
    bool tried = false, ok = false;
    CURL* (*init)();
    int (*setopt)(CURL*, int, ...);
    int (*perform)(CURL*);
    int (*getinfo)(CURL*, int, ...);
    void (*cleanup)(CURL*);
    curl_slist* (*slist_append)(curl_slist*, const char*);
    void (*slist_free_all)(curl_slist*);
} g_curl;
static Mutex g_curlLock;
static bool CurlLoad() {
    g_curlLock.lock();
    if (!g_curl.tried) {
        g_curl.tried = true;
        void* h = dlopen("libcurl.so.4", RTLD_NOW);
        if (!h) h = dlopen("libcurl-gnutls.so.4", RTLD_NOW);
        if (!h) h = dlopen("libcurl.so", RTLD_NOW);
        if (h) {
            *(void**)&g_curl.init = dlsym(h, "curl_easy_init");
            *(void**)&g_curl.setopt = dlsym(h, "curl_easy_setopt");
            *(void**)&g_curl.perform = dlsym(h, "curl_easy_perform");
            *(void**)&g_curl.getinfo = dlsym(h, "curl_easy_getinfo");
            *(void**)&g_curl.cleanup = dlsym(h, "curl_easy_cleanup");
            *(void**)&g_curl.slist_append = dlsym(h, "curl_slist_append");
            *(void**)&g_curl.slist_free_all = dlsym(h, "curl_slist_free_all");
            g_curl.ok = g_curl.init && g_curl.setopt && g_curl.perform && g_curl.getinfo && g_curl.cleanup && g_curl.slist_append && g_curl.slist_free_all;
        }
        if (!g_curl.ok) Say("libcurl not found: no update check.");
    }
    g_curlLock.unlock();
    return g_curl.ok;
}
struct CurlJob { std::string* out; void (*progress)(uint64_t, uint64_t); CURL* c; };
static size_t CurlWrite(char* p, size_t sz, size_t n, void* u) {
    CurlJob* j = (CurlJob*)u;
    j->out->append(p, sz * n);
    if (j->progress) {
        double total = 0;
        g_curl.getinfo(j->c, 0x300000 + 15, &total);   // CURLINFO_CONTENT_LENGTH_DOWNLOAD (double)
        j->progress(j->out->size(), total > 0 ? (uint64_t)total : 0);
    }
    return sz * n;
}
static bool HttpGet(const std::string& url, std::string& out, int timeoutMs, const char* accept,
                    void (*progress)(uint64_t, uint64_t)) {
    out.clear();
    if (!CurlLoad()) return false;
    CURL* c = g_curl.init();
    if (!c) return false;
    // CURLOPT numbers from curl.h (stable ABI): object 10000+, long 0+, function 20000+
    CurlJob job{&out, progress, c};
    curl_slist* hdr = nullptr;
    if (accept) hdr = g_curl.slist_append(hdr, (std::string("Accept: ") + accept).c_str());
    g_curl.setopt(c, 10002, url.c_str());                   // CURLOPT_URL
    g_curl.setopt(c, 10018, "ArcanaBloodPlusR-launcher");   // CURLOPT_USERAGENT
    g_curl.setopt(c, 52, 1L);                               // CURLOPT_FOLLOWLOCATION (GitHub downloads redirect)
    g_curl.setopt(c, 45, 1L);                               // CURLOPT_FAILONERROR
    g_curl.setopt(c, 78, (long)(timeoutMs / 1000 + 1));     // CURLOPT_CONNECTTIMEOUT
    g_curl.setopt(c, 99, 1L);                               // CURLOPT_NOSIGNAL (threads)
    g_curl.setopt(c, 20011, (void*)CurlWrite);              // CURLOPT_WRITEFUNCTION
    g_curl.setopt(c, 10001, (void*)&job);                   // CURLOPT_WRITEDATA
    if (hdr) g_curl.setopt(c, 10023, hdr);                  // CURLOPT_HTTPHEADER
    int r = g_curl.perform(c);
    long code = 0;
    g_curl.getinfo(c, 0x200000 + 2, &code);                 // CURLINFO_RESPONSE_CODE
    g_curl.cleanup(c);
    if (hdr) g_curl.slist_free_all(hdr);
    if (r != 0 || code != 200) { Say("  (download failed: curl %d, http %ld)", r, code); return false; }
    return true;
}

// ---- SHA-256 (FIPS 180-4) ----
static std::string Sha256Hex(const std::string& data) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
        0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
    std::string m = data;
    uint64_t bits = (uint64_t)data.size() * 8;
    m += (char)0x80;
    while (m.size() % 64 != 56) m += (char)0;
    for (int i = 7; i >= 0; i--) m += (char)(bits >> (i * 8));
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[64];
        const unsigned char* p = (const unsigned char*)m.data() + off;
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25), ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22), mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    char hex[65];
    for (int i = 0; i < 8; i++) snprintf(hex + i * 8, 9, "%08x", h[i]);
    return std::string(hex, 64);
}

// run a program without waiting for it and without a shell (no quoting problems)
static bool Spawn(const std::vector<std::string>& args) {
    pid_t p = fork();
    if (p < 0) return false;
    if (p == 0) {
        if (fork() == 0) {                       // grandchild: never becomes our zombie
            setsid();
            std::vector<char*> av;
            for (auto& a : args) av.push_back((char*)a.c_str());
            av.push_back(nullptr);
            execvp(av[0], av.data());
            _exit(127);
        }
        _exit(0);
    }
    int st = 0;
    waitpid(p, &st, 0);
    return true;
}
static void OpenUrl(const std::string& url) { Spawn({"xdg-open", url}); }

// ---- Steam and the game ----
static std::string Home() { const char* h = getenv("HOME"); return h ? h : ""; }
static std::string RealPath(const std::string& p) {
    char buf[4096];
    return realpath(p.c_str(), buf) ? std::string(buf) : std::string();
}
static bool g_flatpakSteam = false;   // the Steam found is the Flatpak one
// Steam's own folder(s): the normal install (~/.steam/steam links to it), and Flatpak Steam
static std::vector<std::string> SteamRoots() {
    std::vector<std::string> out;
    std::string h = Home();
    const char* cands[] = {"/.steam/steam", "/.local/share/Steam", "/.steam/root", "/.var/app/com.valvesoftware.Steam/.local/share/Steam"};
    for (const char* c : cands) {
        std::string r = RealPath(h + c);
        if (r.empty() || !IsDir(r + "/steamapps")) continue;
        bool seen = false;
        for (auto& o : out) seen |= o == r;
        if (!seen) out.push_back(r);
    }
    return out;
}
// the process number Steam writes while it runs, if that process is still there
static bool PidAlive(const std::string& pidFile) {
    std::string s = ReadAll(pidFile);
    int pid = atoi(s.c_str());
    if (pid <= 0) return false;
    std::string comm = ReadAll("/proc/" + std::to_string(pid) + "/comm");
    return comm.find("steam") != std::string::npos;
}
static bool SteamRunning() {
    std::string h = Home();
    if (PidAlive(h + "/.steam/steam.pid")) { g_flatpakSteam = false; return true; }
    if (PidAlive(h + "/.var/app/com.valvesoftware.Steam/.steam/steam.pid")) { g_flatpakSteam = true; return true; }
    return false;
}
static double g_seenGameAt = 0;
// the game runs under Proton: a process whose command line names its exe
static bool GameRunning() {
    bool found = false;
    if (DIR* d = opendir("/proc")) {
        while (dirent* e = readdir(d)) {
            if (!isdigit((unsigned char)e->d_name[0])) continue;
            std::string cl = ReadAll(std::string("/proc/") + e->d_name + "/cmdline");
            if (cl.find("Million Arthur.exe") != std::string::npos) { found = true; break; }
        }
        closedir(d);
    }
    return found;
}
// Linux can't see the game's window (Wayland), so: the game has been running for 4 seconds
static bool GameWindowUp() {
    if (!GameRunning()) { g_seenGameAt = 0; return false; }
    double now = (double)SDL_GetTicks() / 1000.0;
    if (g_seenGameAt == 0) g_seenGameAt = now;
    return now - g_seenGameAt > 4.0;
}
// is this dinput8.dll one of ours? (its file details say "Arcana Blood +R", stored as UTF-16)
static bool IsOurLoader(const std::string& p) {
    static const char kName[] = "A\0r\0c\0a\0n\0a\0 \0B\0l\0o\0o\0d\0 \0+\0R\0";
    std::string d = ReadAll(p);
    return d.find(std::string(kName, sizeof kName - 1)) != std::string::npos;
}

// ---- build 142: Play on Linux ----
static const double kStartWaitS = 60;   // Steam + Proton take longer than Windows to open the game
static double Now() { return (double)SDL_GetTicks() / 1000.0; }
static bool OnPath(const char* prog) {
    const char* p = getenv("PATH");
    std::string path = p ? p : "/usr/local/bin:/usr/bin:/bin";
    size_t i = 0;
    while (i <= path.size()) {
        size_t e = path.find(':', i);
        std::string d = path.substr(i, e == std::string::npos ? std::string::npos : e - i);
        if (!d.empty() && access((d + "/" + prog).c_str(), X_OK) == 0) return true;
        if (e == std::string::npos) break;
        i = e + 1;
    }
    return false;
}
static bool FlatpakOnly() { return !OnPath("steam") && IsDir(Home() + "/.var/app/com.valvesoftware.Steam"); }
// the Start Steam button (at most once in 10 s)
static void StartSteam() {
    static double last = -100;
    if (Now() - last < 10) return;
    last = Now();
    if (FlatpakOnly()) { Say("Starting Steam (Flatpak)."); Spawn({"flatpak", "run", "com.valvesoftware.Steam"}); }
    else if (OnPath("steam")) { Say("Starting Steam."); Spawn({"steam"}); }
    else { Say("Starting Steam through steam://."); Spawn({"xdg-open", "steam://open/main"}); }
}
// a steam:// address for the running Steam (the Flatpak one gets it through flatpak)
static void SteamUrl(const std::string& url) {
    if (g_flatpakSteam || FlatpakOnly()) Spawn({"flatpak", "run", "com.valvesoftware.Steam", url});
    else if (OnPath("steam")) Spawn({"steam", url});
    else Spawn({"xdg-open", url});
}

// the game's Proton folder: <library>/steamapps/compatdata/989550 (the library the game is in)
static std::string ProtonPrefix(const std::string& gameDir) {
    size_t c = gameDir.rfind("/common/");
    if (c != std::string::npos) {
        std::string p = gameDir.substr(0, c) + "/compatdata/989550/pfx";
        if (IsDir(p)) return p;
    }
    for (auto& r : SteamRoots()) {
        std::string p = r + "/steamapps/compatdata/989550/pfx";
        if (IsDir(p)) return p;
    }
    return "";
}
// Wine writes its registry files when its wineserver stops, a few seconds after the game:
// is the game's wineserver still there?
static bool PrefixBusy(const std::string& prefix) {
    bool busy = false;
    if (DIR* d = opendir("/proc")) {
        while (dirent* e = readdir(d)) {
            if (!isdigit((unsigned char)e->d_name[0])) continue;
            std::string base = std::string("/proc/") + e->d_name;
            if (ReadAll(base + "/comm").find("wineserver") == std::string::npos) continue;
            std::string env = ReadAll(base + "/environ");
            if (env.find(prefix) != std::string::npos || env.find("compatdata/989550") != std::string::npos) { busy = true; break; }
        }
        closedir(d);
    }
    return busy;
}
// Proton loads its own dinput8.dll unless told otherwise. Tell it, once, for the game's exe
// only: [Software\\Wine\\AppDefaults\\Million Arthur.exe\\DllOverrides] "dinput8"="native,builtin"
// in the game's user.reg (its Wine registry), while the game and its wineserver are closed.
static const char* kRegKey = "[Software\\\\Wine\\\\AppDefaults\\\\Million Arthur.exe\\\\DllOverrides]";
static bool WineSettingSet(const std::string& reg) {
    std::string t = ReadAll(reg);
    size_t k = t.find(kRegKey);
    if (k == std::string::npos) return false;
    size_t end = t.find("\n[", k + 1);
    std::string sec = t.substr(k, end == std::string::npos ? std::string::npos : end - k);
    return sec.find("\"dinput8\"=\"native,builtin\"") != std::string::npos || sec.find("\"dinput8\"=\"n,b\"") != std::string::npos;
}
static bool SetWineSetting(const std::string& gameDir, std::string& why) {
    std::string pfx = ProtonPrefix(gameDir);
    if (pfx.empty()) {
        why = "Start the game once from Steam first (without the mod), so Proton can set it up. Close it again, then press Play.";
        Say("Proton folder not found (compatdata/989550/pfx).");
        return false;
    }
    std::string reg = pfx + "/user.reg";
    if (WineSettingSet(reg)) return true;
    if (PrefixBusy(pfx)) { why = "The game is still closing. Wait a few seconds, then press Play again."; return false; }
    std::string t = ReadAll(reg);
    if (t.empty()) { why = "Could not read the game's Wine settings (user.reg). See launcher_log.txt."; Say("Could not read %s", reg.c_str()); return false; }
    if (!Exists(reg + ".before-plusr")) Copy(reg, reg + ".before-plusr");
    size_t k = t.find(kRegKey);
    std::string line = "\"dinput8\"=\"native,builtin\"\n";
    if (k != std::string::npos) {                       // the key is there: add our value under its header lines
        size_t p = t.find('\n', k);
        p = p == std::string::npos ? t.size() : p + 1;
        if (!t.compare(p, 6, "#time=")) { size_t q = t.find('\n', p); p = q == std::string::npos ? t.size() : q + 1; }
        t.insert(p, line);
    } else {
        long long now = (long long)time(nullptr);
        char hdr[256];
        snprintf(hdr, sizeof hdr, "\n%s %lld\n#time=%llx\n", kRegKey, now, (unsigned long long)(now + 11644473600LL) * 10000000ULL);
        if (!t.empty() && t.back() != '\n') t += '\n';
        t += hdr + line;
    }
    std::string tmp = reg + ".plusr-tmp";
    if (!WriteAll(tmp, t.data(), t.size()) || rename(tmp.c_str(), reg.c_str()) != 0) {
        unlink(tmp.c_str());
        why = "Could not save the game's Wine setting (user.reg). See launcher_log.txt.";
        Say("Could not write %s (%s)", reg.c_str(), strerror(errno));
        return false;
    }
    Say("Wine setting saved: dinput8 = native,builtin for Million Arthur.exe (%s; old file kept as user.reg.before-plusr).", reg.c_str());
    return true;
}

static void BeforePlay(const std::string&, const std::string&) {}
// after dinput8.dll is in place: the Wine setting
static bool AfterPrepare(const std::string& gameDir, std::string& why) { return SetWineSetting(gameDir, why); }
// the launch note (first line: our folder as Proton sees it, Z: = the Linux root), then Steam
// starts the game; our dinput8.dll loads the mod when the note is fresh (under 2 minutes)
static bool StartGame(const std::string& gameDir, const std::string& ourDir, std::string& why) {
    std::string win = "Z:" + ourDir;
    for (auto& ch : win) if (ch == '/') ch = '\\';
    std::string note = win + "\n";
    std::string path = gameDir + "/plusr_launch.txt";
    if (!WriteAll(path, note.data(), note.size())) {
        why = "Could not write the launch note into the game folder. See launcher_log.txt.";
        Say("Could not write %s (%s)", path.c_str(), strerror(errno));
        return false;
    }
    Say("Launch note written (%s); asking Steam to start the game.", win.c_str());
    SteamUrl("steam://rungameid/989550");
    return true;
}

// ---- build 144: updates replace the AppImage (the runtime tells us its path in $APPIMAGE) ----
static std::string AppImagePath() { const char* a = getenv("APPIMAGE"); return a && *a ? std::string(a) : std::string(); }
static bool CanUpdateHere() { return !AppImagePath().empty(); }
// the new AppImage next to the old one, then renamed over it (Linux lets a running program's
// file be replaced; this launcher keeps running from the old one until it restarts).
// The old one stays as <name>.old until the next start. Returns the path to start, "" + why.
static std::string InstallSelf(const std::string& data, std::string& why) {
    std::string self = AppImagePath();
    if (self.empty()) { why = "Updates install only into the AppImage. Get the new one from the GitHub page instead."; return ""; }
    if (data.size() < 4 || data.compare(0, 4, "\x7f" "ELF") != 0) { why = "The download is not an AppImage."; return ""; }
    std::string tmp = self + ".new";
    if (!WriteAll(tmp, data.data(), data.size())) {
        unlink(tmp.c_str());
        why = "Could not save the new version next to the old one (is its folder writable?).";
        Say("  Could not write %s (%s)", tmp.c_str(), strerror(errno));
        return "";
    }
    chmod(tmp.c_str(), 0755);
    Copy(self, self + ".old");
    if (rename(tmp.c_str(), self.c_str()) != 0) {
        unlink(tmp.c_str());
        why = "Could not put the new version in place of the old one.";
        Say("  Could not replace %s (%s)", self.c_str(), strerror(errno));
        return "";
    }
    Say("  New AppImage in place: %s (the old one kept as .old until the next start).", self.c_str());
    return self;
}

// the mod's files come with the launcher (the AppImage's mod/ folder): put them into our
// folder when they are missing or different; rollback.ini (the player's settings) only once
static void SyncMod(const std::string& from, const std::string& to, const std::string& rel = "") {
    DIR* d = opendir((from + rel).c_str());
    if (!d) { if (rel.empty()) Say("No mod files next to the launcher (%s).", from.c_str()); return; }
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n == "." || n == "..") continue;
        std::string r = rel + n;
        if (IsDir(from + r)) { MakeDir(to + r); SyncMod(from, to, r + "/"); continue; }
        if (r == "rollback.ini" && Exists(to + r)) continue;
        if (Exists(to + r) && ReadAll(to + r) == ReadAll(from + r)) continue;
        if (Copy(from + r, to + r)) Say("Mod file put in place: %s", r.c_str());
        else Say("Could not copy %s", r.c_str());
    }
    closedir(d);
}

// ---- the window (set by main) ----
static SDL_Window* g_win = nullptr;
static void Minimize() { if (g_win) SDL_MinimizeWindow(g_win); }

// ---- controller: SDL game controller events, gathered by the main loop ----
static const unsigned PAD_A = 1, PAD_B = 2, PAD_X = 4;
static unsigned g_padPressed = 0;
static unsigned PadPressed() {
    unsigned p = g_padPressed;
    g_padPressed = 0;
    if (g_win && !(SDL_GetWindowFlags(g_win) & SDL_WINDOW_INPUT_FOCUS)) return 0;
    return p;
}

}  // namespace plat
