// Build 120: finding the game, keeping our dinput8.dll in its folder (included into launcher.cpp).
// Build 141: shared by the Windows and the Linux launcher; starting the game, Steam's own
// folder and "is it ours" live in plat_*.inc.
//
// The game folder only ever gets dinput8.dll (src/loader). It loads the mod only when the
// game was started from our launcher, so a start from Steam is the plain game. Each Play
// checks the file again, so a reinstalled or moved game gets it back.

namespace game {

using plat::Say;
static const char* kExeName = "Million Arthur.exe";
static const char* kAppId = "989550";

// every quoted "path" in libraryfolders.vdf
static std::vector<std::string> SteamLibraries(const std::string& steamDir) {
    std::vector<std::string> libs{steamDir};
    std::string vdf = plat::ReadAll(steamDir + plat::kSep + "steamapps" + plat::kSep + "libraryfolders.vdf");
    size_t pos = 0;
    while ((pos = vdf.find("\"path\"", pos)) != std::string::npos) {
        size_t a = vdf.find('"', pos + 6);
        if (a == std::string::npos) break;
        size_t b = vdf.find('"', a + 1);
        if (b == std::string::npos) break;
        std::string p = vdf.substr(a + 1, b - a - 1), clean;
        for (size_t i = 0; i < p.size(); i++) {      // vdf escapes backslashes
            if (p[i] == '\\' && i + 1 < p.size() && p[i + 1] == '\\') i++;
            clean += p[i];
        }
        bool seen = false;
        for (auto& l : libs) seen |= l == clean;
        if (!seen) libs.push_back(clean);
        pos = b + 1;
    }
    return libs;
}
// the game's folder (no separator at the end), "" if Steam doesn't have it
static std::string FindGameDir() {
    const char S = plat::kSep;
    for (auto& root : plat::SteamRoots()) {
        for (auto& lib : SteamLibraries(root)) {
            std::string acf = plat::ReadAll(lib + S + "steamapps" + S + "appmanifest_" + kAppId + ".acf");
            std::string dir = "Million Arthur Arcana Blood";
            size_t p = acf.find("\"installdir\"");
            if (p != std::string::npos) {
                size_t a = acf.find('"', p + 12), b = a == std::string::npos ? a : acf.find('"', a + 1);
                if (a != std::string::npos && b != std::string::npos) dir = acf.substr(a + 1, b - a - 1);
            }
            std::string d = lib + S + "steamapps" + S + "common" + S + dir;
            if (plat::Exists(d + S + kExeName)) return d;
        }
    }
    return "";
}

enum Prep { P_OK, P_NO_GAME, P_FOREIGN, P_LOCKED, P_NO_SOURCE, P_RUNNING };
// make sure the game folder holds our current dinput8.dll; replaceForeign: the player said yes
static Prep PrepareGameFolder(const std::string& gameDir, const std::string& ourDir, bool replaceForeign) {
    if (gameDir.empty()) return P_NO_GAME;
    std::string src = ourDir + "dinput8.dll", dst = gameDir + plat::kSep + "dinput8.dll";
    if (!plat::Exists(src)) return P_NO_SOURCE;
    if (plat::Exists(dst)) {
        if (!plat::IsOurLoader(dst)) {
            if (!replaceForeign) return P_FOREIGN;
            std::string keep = gameDir + plat::kSep + "dinput8.dll.before-plusr";
            if (!plat::Exists(keep) && !plat::MoveNew(dst, keep)) return P_LOCKED;
            Say("Another dinput8.dll was in the game folder: kept as dinput8.dll.before-plusr");
        } else if (plat::ReadAll(dst) == plat::ReadAll(src)) return P_OK;        // already the right one
    }
    if (plat::GameRunning()) return P_RUNNING;
    if (!plat::Copy(src, dst)) { Say("Could not copy dinput8.dll into the game folder."); return P_LOCKED; }
    Say("dinput8.dll put into the game folder.");
    return P_OK;
}

}  // namespace game
