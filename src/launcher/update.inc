// Build 120: the launcher's update check and updater (included into launcher.cpp).
// Build 141: shared by the Windows and the Linux launcher; what differs lives in plat_*.inc.
//
// Check: GitHub's release list for this repository; the newest release that is newer than
// this version wins. Its "-files.tar" asset holds the files as they go into our folder, and
// GitHub lists the SHA-256 of every asset ("digest"). Update: download the tar, check the
// SHA-256, copy the old files to update-backup, unpack the new ones over them (rollback.ini
// is kept), and start the new launcher. If anything fails, the old files go back.
// Nothing downloaded is ever run except the launcher that replaced this one.
//
// rollback.ini [update]: check=0 turns it off; repo=owner/name and test_version=x.y.z are for testing;
// build 144: api_url=<address of a release list> (for tests with a local fake release).
//
// Build 144, Linux: the release asset is the AppImage itself (plat::kUpdateAsset). The updater
// downloads it, checks the SHA-256 and puts it in place of the running AppImage
// (plat::InstallSelf); the new launcher copies its mod files into the mod folder when it starts.

#include <map>

namespace upd {

using plat::Say;

// ---- a small JSON reader (enough for GitHub's release list) ----
struct J {
    enum T { NUL, BOOL, NUM, STR, ARR, OBJ } t = NUL;
    bool b = false;
    std::string s;
    std::vector<J> a;
    std::map<std::string, J> o;
    const J& operator[](const char* k) const { static J none; auto i = o.find(k); return i == o.end() ? none : i->second; }
};
struct JP {
    const char* p; const char* e; int depth = 0;
    void ws() { while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++; }
    bool str(std::string& out) {
        if (p >= e || *p != '"') return false;
        p++;
        while (p < e && *p != '"') {
            if (*p == '\\' && p + 1 < e) {
                p++;
                char c = *p++;
                if (c == 'n') out += '\n'; else if (c == 't') out += '\t'; else if (c == 'r') {}
                else if (c == 'u' && e - p >= 4) {
                    unsigned v = (unsigned)strtoul(std::string(p, 4).c_str(), nullptr, 16); p += 4;
                    if (v < 0x80) out += (char)v;
                    else if (v < 0x800) { out += (char)(0xC0 | (v >> 6)); out += (char)(0x80 | (v & 63)); }
                    else { out += (char)(0xE0 | (v >> 12)); out += (char)(0x80 | ((v >> 6) & 63)); out += (char)(0x80 | (v & 63)); }
                } else out += c;
            } else out += *p++;
        }
        if (p >= e) return false;
        p++;
        return true;
    }
    bool val(J& j) {
        ws();
        if (p >= e || ++depth > 64) return false;
        bool ok = true;
        if (*p == '"') { j.t = J::STR; ok = str(j.s); }
        else if (*p == '{') {
            j.t = J::OBJ; p++; ws();
            if (p < e && *p == '}') p++;
            else for (;;) {
                ws(); std::string k;
                if (!str(k)) { ok = false; break; }
                ws(); if (p >= e || *p != ':') { ok = false; break; } p++;
                if (!val(j.o[k])) { ok = false; break; }
                ws(); if (p < e && *p == ',') { p++; continue; }
                if (p < e && *p == '}') { p++; break; }
                ok = false; break;
            }
        } else if (*p == '[') {
            j.t = J::ARR; p++; ws();
            if (p < e && *p == ']') p++;
            else for (;;) {
                j.a.emplace_back();
                if (!val(j.a.back())) { ok = false; break; }
                ws(); if (p < e && *p == ',') { p++; continue; }
                if (p < e && *p == ']') { p++; break; }
                ok = false; break;
            }
        } else if (!strncmp(p, "true", 4)) { j.t = J::BOOL; j.b = true; p += 4; }
        else if (!strncmp(p, "false", 5)) { j.t = J::BOOL; p += 5; }
        else if (!strncmp(p, "null", 4)) p += 4;
        else { j.t = J::NUM; const char* q = p; while (p < e && (isdigit((unsigned char)*p) || strchr("+-.eE", *p))) p++; j.s.assign(q, p); ok = p > q; }
        depth--;
        return ok;
    }
};

// ---- versions: "v0.2.0-beta" -> {0,2,0} + "beta"; a final release is newer than its betas ----
struct Ver { int n[3] = {0, 0, 0}; std::string pre; bool ok = false; };
static Ver ParseVer(std::string s) {
    Ver v;
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.erase(0, 1);
    size_t dash = s.find('-');
    if (dash != std::string::npos) { v.pre = s.substr(dash + 1); s.resize(dash); }
    v.ok = sscanf(s.c_str(), "%d.%d.%d", &v.n[0], &v.n[1], &v.n[2]) >= 2;
    return v;
}
static int Cmp(const Ver& a, const Ver& b) {
    for (int i = 0; i < 3; i++) if (a.n[i] != b.n[i]) return a.n[i] < b.n[i] ? -1 : 1;
    if (a.pre == b.pre) return 0;
    if (a.pre.empty()) return 1;
    if (b.pre.empty()) return -1;
    return a.pre < b.pre ? -1 : 1;      // beta < beta2 < rc ...
}
// "0.2.0-beta" -> "v0.2.0 beta" for the screen
static std::string Pretty(std::string tag) {
    if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
    for (auto& c : tag) if (c == '-') c = ' ';
    return "v" + tag;
}
static bool EqNoCase(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    return true;
}
static bool EndsNoCase(const std::string& s, const char* end) {
    size_t n = strlen(end);
    return s.size() > n && EqNoCase(s.substr(s.size() - n), end);
}

// ---- tar (ustar, no compression): the release's "-files.tar" ----
struct TarFile { std::string name; size_t off, size; };
static bool ReadTar(const std::string& t, std::vector<TarFile>& out) {
    size_t p = 0;
    while (p + 512 <= t.size()) {
        const char* h = t.data() + p;
        if (!h[0]) break;                                   // the two empty blocks at the end
        char name[101] = "", prefix[156] = "", sz[13] = "";
        memcpy(name, h, 100); memcpy(sz, h + 124, 12);
        if (!memcmp(h + 257, "ustar", 5)) memcpy(prefix, h + 345, 155);
        size_t size = (size_t)strtoull(sz, nullptr, 8);
        char type = h[156];
        std::string n = prefix[0] ? std::string(prefix) + "/" + name : std::string(name);
        while (n.size() > 2 && n[0] == '.' && n[1] == '/') n.erase(0, 2);
        if (p + 512 + size > t.size()) return false;
        if ((type == '0' || type == 0) && !n.empty()) {
            if (n.find("..") != std::string::npos || n[0] == '/' || n.find(':') != std::string::npos || n.find('\\') != std::string::npos) return false;   // nothing outside our folder
            out.push_back({n, p + 512, size});
        }
        p += 512 + ((size + 511) / 512) * 512;
    }
    return !out.empty();
}

static void MakeDirsFor(const std::string& root, const std::string& rel) {
    for (size_t i = rel.find(plat::kSep); i != std::string::npos; i = rel.find(plat::kSep, i + 1)) plat::MakeDir(root + rel.substr(0, i));
}

// ---- what the window shows (written by the worker threads, read by the window) ----
enum State { S_CHECKING, S_UPTODATE, S_OFFLINE, S_AVAILABLE, S_UPDATING, S_UPDATED, S_FAILED };
struct Release { std::string tag, pretty, tarUrl, sha; std::vector<std::string> notes; uint64_t size = 0; Ver v; };
static std::atomic<int> g_state{S_CHECKING};
static std::atomic<int> g_step{0};                    // updating: 0 download, 1 check, 2 put in place
static std::atomic<uint64_t> g_got{0}, g_total{0};
static plat::Mutex g_lock;
static Release g_rel;                                 // the newer release (S_AVAILABLE and later)
static std::string g_failWhy;
static bool g_canUpdate = false;                      // the release has a tar with a checksum
static std::string g_dir, g_repo;                     // our folder (with a separator at the end), owner/name

static void OnProgress(uint64_t got, uint64_t total) { g_got = got; if (total) g_total = total; }

static void CheckThread() {
    std::string ini = g_dir + "rollback.ini";
    if (!plat::IniInt(ini, "update", "check", 1)) { Say("Update check off (check=0)."); g_state = S_UPTODATE; return; }
    std::string tv = plat::IniStr(ini, "update", "test_version", "");
    Ver mine = ParseVer(!tv.empty() ? tv : std::string(MOD_VERSION));
    Say("Checking for a newer version...");
    std::string body;
    std::string api = plat::IniStr(ini, "update", "api_url", "");
    if (api.empty()) api = "https://api.github.com/repos/" + g_repo + "/releases?per_page=20";
    else Say("  (test release list: %s)", api.c_str());
    if (!plat::HttpGet(api, body, 6000, "application/vnd.github+json", nullptr)) {
        Say("  Could not reach GitHub.");
        g_state = S_OFFLINE;
        return;
    }
    J list;
    JP jp{body.data(), body.data() + body.size()};
    if (!jp.val(list) || list.t != J::ARR) { Say("  Could not read the release list."); g_state = S_OFFLINE; return; }
    Release best;
    for (const J& r : list.a) {
        if (r["draft"].b) continue;
        Release c;
        c.tag = r["tag_name"].s;
        c.v = ParseVer(c.tag);
        if (!c.v.ok || (best.v.ok && Cmp(c.v, best.v) <= 0)) continue;
        c.pretty = Pretty(c.tag);
        for (const J& a : r["assets"].a) {
            const std::string& n = a["name"].s;
            if (EndsNoCase(n, plat::kUpdateAsset)) {   // Windows: "-files.tar"; Linux: the AppImage
                c.tarUrl = a["browser_download_url"].s;
                c.size = strtoull(a["size"].s.c_str(), nullptr, 10);
                const std::string& d = a["digest"].s;          // "sha256:<hex>"
                if (!d.compare(0, 7, "sha256:")) c.sha = d.substr(7);
            }
        }
        // what's new: the first lines of the release notes, without list marks and headings
        std::string notes = r["body"].s;
        size_t i = 0;
        while (i < notes.size() && c.notes.size() < 3) {
            size_t e = notes.find('\n', i);
            std::string l = notes.substr(i, e == std::string::npos ? std::string::npos : e - i);
            i = e == std::string::npos ? notes.size() : e + 1;
            while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
            size_t k = l.find_first_not_of(" \t-*#>");
            if (k == std::string::npos) continue;
            l = l.substr(k);
            std::string clean;
            for (char ch : l) if (ch != '*' && ch != '`') clean += ch;
            if (clean.size() > 90) clean = clean.substr(0, 87) + "...";
            if (!clean.empty() && l[0] != '|') c.notes.push_back(clean);
        }
        best = c;
    }
    if (!best.v.ok || Cmp(best.v, mine) <= 0) { Say("  You have the newest version."); g_state = S_UPTODATE; return; }
    Say("  %s is available.", best.pretty.c_str());
    g_lock.lock();
    g_rel = best;
    g_canUpdate = !best.tarUrl.empty() && best.sha.size() == 64 && plat::CanUpdateHere();   // build 144: Linux only from the AppImage
    g_lock.unlock();
    g_state = S_AVAILABLE;
}

static void Fail(const char* why) {
    Say("  Update failed: %s", why);
    g_lock.lock();
    g_failWhy = why;
    g_lock.unlock();
    g_state = S_FAILED;
}

// The new launcher to start once the files are in place ("" = none, still running the old one)
static std::string g_restart;

static void UpdateThread() {
    g_lock.lock();
    Release rel = g_rel;
    g_lock.unlock();
    g_step = 0; g_got = 0; g_total = rel.size;
    Say("Updating to %s...", rel.pretty.c_str());
    std::string tar;
    if (!plat::HttpGet(rel.tarUrl, tar, 30000, nullptr, OnProgress)) { Fail("The download stopped before it was complete."); return; }
    g_step = 1;
    if (!EqNoCase(plat::Sha256Hex(tar), rel.sha)) { Fail("The downloaded file is damaged (its checksum does not match)."); return; }
    if (plat::kSelfUpdate) {   // build 144, Linux: the download is the new AppImage
        std::string why, self = plat::InstallSelf(tar, why);
        if (self.empty()) { Fail(why.c_str()); return; }
        Say("  Updated to %s.", rel.pretty.c_str());
        g_lock.lock();
        g_restart = self;
        g_lock.unlock();
        g_state = S_UPDATED;
        return;
    }
    std::vector<TarFile> files;
    if (!ReadTar(tar, files)) { Fail("The download does not hold the mod's files."); return; }
    bool hasLauncher = false;
    for (auto& f : files) hasLauncher |= plat::SameText(f.name, plat::kLauncherFile);
    Say("  Download checked (SHA-256 matches), %u files.", (unsigned)files.size());
    g_step = 2;

    // old files to update-backup first; the running launcher can be renamed but not overwritten
    std::string bak = g_dir + "update-backup" + plat::kSep;
    plat::RemoveTree(bak.substr(0, bak.size() - 1));
    plat::MakeDir(bak);
    std::string self = g_dir + plat::kLauncherFile;
    plat::Remove(self + ".old");
    std::vector<std::string> done;
    bool ok = true;
    for (auto& f : files) {
        std::string rel8 = f.name;
        for (auto& ch : rel8) if (ch == '/') ch = plat::kSep;
        if (plat::SameText(rel8, "rollback.ini") && plat::Exists(g_dir + rel8)) continue;   // settings stay
        MakeDirsFor(g_dir, rel8);
        MakeDirsFor(bak, rel8);
        std::string dst = g_dir + rel8;
        if (plat::Exists(dst)) {
            if (!plat::Copy(dst, bak + rel8)) { ok = false; break; }
            if (plat::SameText(rel8, plat::kLauncherFile) && !plat::Move(dst, dst + ".old")) { ok = false; break; }
        }
        done.push_back(rel8);
        if (!plat::WriteAll(dst, tar.data() + f.off, f.size)) { ok = false; break; }
    }
    if (!ok) {
        for (auto& rel8 : done) {
            if (plat::Exists(bak + rel8)) plat::Copy(bak + rel8, g_dir + rel8);
            else plat::Remove(g_dir + rel8);
        }
        if (!plat::Exists(self)) plat::MoveNew(self + ".old", self);
        Fail("A file could not be replaced (is the game still open?). The old files were put back.");
        return;
    }
    Say("  Updated to %s (old files in update-backup).", rel.pretty.c_str());
    if (hasLauncher) {
        g_lock.lock();
        g_restart = self;
        g_lock.unlock();
    }
    g_state = S_UPDATED;
}

}  // namespace upd
