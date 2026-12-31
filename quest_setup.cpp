// Replaces the PC port's setup screen: the start screen in the headset, where the player chooses the disc image, a texture
// pack and mods (quest_xr.cpp draws it), and the preparing of those. The converted game code (files/module.so) and the disc
// image were put on the headset by the player.
#include "setup/setup.h"

#include "port/crash_handler.h"
#include "port/dol.h"
#include "port/mods.h"
#include "port/settings.h"
#include "port/zip.h"
#include "quest_7z.h"
#include "quest_convert.h"
#include "quest_xr.h"
#include "recomp/mods.h"
#include "recomp/texture_packs.h"
#include "setup/disc.h"
#include "setup/hm_overlay.h"
#include "setup/mods_build.h"

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/pipeline_cache.h>

#include <SDL3/SDL_system.h>
#include <jni.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <atomic>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>

namespace setup {
namespace {
namespace fs = std::filesystem;
namespace pm = port::mods;
using port::mods::lower;
constexpr auto kUsa = port::GameVersion::USA;

struct Image {
    fs::path file;
    std::string name, note;
    bool good = false;
};
struct State {
    fs::path ext;
    std::vector<Image> discs;
    size_t disc = 0;
    std::vector<std::string> packs;  // folders in texture_packs
    std::string pack;                // the chosen one
    std::vector<std::string> news;   // what happened with new files
    bool code = false;               // there is game code: one of these
    bool fromPc = false, made = false;  // module.so; the headset's own (quest_convert.cpp)
    bool extras = false;             // the European disc's Hidden Mansion is there
} st;

// files/start.ini
struct Ini {
    std::string disc;
    bool european = true;  // its Hidden Mansion is used
    bool always = true;  // the screen at every start
    bool once = false;   // asked for from the VR options
    bool here = false;   // the game code made on the headset is used
    bool trying = false; // the last start has not got going (yet)
    bool shown = false;  // the page with the controls
} ini;
fs::path iniPath() { return st.ext / "start.ini"; }
void loadIni() {
    ini = {};
    std::ifstream in(iniPath());
    for (std::string line; std::getline(in, line);) {
        const auto eq = line.find('=');
        if (eq == line.npos) continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "disc") ini.disc = value;
        else if (key == "european") ini.european = value != "0";
        else if (key == "always") ini.always = value != "0";
        else if (key == "here") ini.here = value == "1";
        else if (key == "once") ini.once = value == "1";
        else if (key == "shown") ini.shown = value == "1";
        else if (key == "trying") ini.trying = value == "1";
    }
}
void saveIni() {
    std::ofstream out(iniPath(), std::ios::binary);
    out << "disc=" << ini.disc << "\neuropean=" << ini.european << "\nalways=" << ini.always << "\nhere=" << ini.here << "\nonce=" << ini.once << "\nshown=" << ini.shown << "\ntrying=" << ini.trying << "\n";
}

bool ends(const std::string& s, const char* with) {
    const size_t n = std::strlen(with);
    return s.size() >= n && s.compare(s.size() - n, n, with) == 0;
}
std::string baseName(const std::string& path) { return path.substr(path.find_last_of('/') + 1); }

// ---- the screen ---------------------------------------------------------------------------------
void busy(const std::string& title, const std::string& text) {
    QuestStartPage p;
    p.title = title;
    p.notes = {text, "Please wait"};
    p.foot = "";
    questStart(p, 0);
}
void busyPart(const std::string& title, const std::string& text, float part) {
    static int last = -1;
    const int now = int(part * 100);
    if (now == last) return;
    last = now;
    busy(title, text + "  " + std::to_string(now) + "%");
}

fs::path inside() { return std::getenv("LQ_INTERNAL"); }
std::string firstLine(const fs::path& p) {
    std::ifstream in(p);
    std::string s;
    std::getline(in, s);
    return s;
}
bool useMade() { return st.made && (ini.here || !st.fromPc); }

// Saves.java: copies of the saves in the headset's Download folder, which stay there when the app is removed.
void savesDo(const char* what) {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    const jclass c = env->GetObjectClass(activity);
    if (const jmethodID m = env->GetMethodID(c, "saves", "(Ljava/lang/String;)V")) {
        const jstring s = env->NewStringUTF(what);
        env->CallVoidMethod(activity, m, s);
        env->DeleteLocalRef(s);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(c);
    env->DeleteLocalRef(activity);
}
std::mutex savesMutex;
std::string savesSaid;            // what came of it
std::atomic<bool> savesNew{false};

// ---- files the player copied next to the game -----------------------------------------------------
bool textureName(const std::string& base) {
    return base.rfind("tex1_", 0) == 0 && (ends(base, ".dds") || ends(base, ".png"));
}
// Name.mat.dds and the like: Ishiiruka's extra maps, which nothing here uses.
bool extraMap(const std::string& base) { return std::count(base.begin(), base.end(), '.') > 1; }

fs::path freeName(const fs::path& dir, const std::string& name) {
    std::error_code ec;
    fs::path p = dir / name;
    for (int i = 2; fs::exists(p, ec) && i < 100; i++) p = dir / (name + " " + std::to_string(i));
    return p;
}

// Reads the files `wanted` says yes to, one after the other.
template <class E>
using ReadAll = std::function<void(const std::function<bool(const E&)>& wanted, const std::function<void(const E&, const std::vector<std::uint8_t>&)>& file)>;
// A zip or 7z with a texture pack: only its textures, all into one folder of their own. The zip is removed after that.
template <class E>
void unpackTextures(const fs::path& zip, const std::vector<E>& entries, const ReadAll<E>& read) {
    const std::string name = zip.stem().string();
    std::set<const E*> all;
    std::set<std::string> dds;
    std::uint64_t bytes = 0;
    for (const auto& e : entries)
        if (const std::string base = lower(baseName(e.name)); textureName(base) && !extraMap(base) && ends(base, ".dds")) dds.insert(base.substr(0, base.size() - 4));
    std::set<std::string> taken;
    for (const auto& e : entries) {
        const std::string base = lower(baseName(e.name)), path = "/" + lower(e.name);
        if (!textureName(base) || !e.size || extraMap(base) || path.find("/glmp01/") != path.npos || path.find("/glmj01/") != path.npos) continue;
        if (ends(base, ".png") && dds.count(base.substr(0, base.size() - 4))) continue;  // both kinds: the one the graphics chip reads itself
        if (!taken.insert(base).second) continue;
        all.insert(&e);
        bytes += e.size;
    }
    std::error_code ec;
    const fs::path packs = recomp::texpacks::folder(), tmp = packs / ".unpacking";
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);
    if (const auto space = fs::space(packs, ec); !ec && space.available < bytes + (500u << 20))
        throw std::runtime_error("there is not enough free space on the headset");
    size_t n = 0;
    busy("New texture pack", "Unpacking " + name);
    read([&](const E& e) { return all.count(&e) != 0; }, [&](const E& e, const std::vector<std::uint8_t>& data) {
        busyPart("New texture pack", "Unpacking " + name, float(n++) / float(all.size()));
        std::ofstream out(tmp / baseName(e.name), std::ios::binary);
        out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
        out.close();
        if (!out) throw std::runtime_error("the headset could not write its files");
    });
    if (n != all.size()) throw std::runtime_error("this file is damaged: download it again");
    const fs::path to = freeName(packs, name);
    fs::rename(tmp, to);
    fs::remove(zip, ec);
    st.pack = to.filename().string();  // what is new is chosen
    st.news.push_back("New texture pack: " + st.pack + " (" + std::to_string(all.size()) + " textures)");
}

// What the PC's setup made of the USA and the European disc together (its folder hidden_mansion, zipped): the place of its map
// in the zip, up to the folder's name; false if this is something else.
bool isExtras(port::zip::Archive& a, std::string& top) {
    static const std::string map = "map/map2u.szp";
    for (const auto& e : a.entries())
        if (const std::string low = "/" + lower(e.name); ends(low, ("/" + map).c_str())) {
            top = e.name.substr(0, e.name.size() - map.size());
            return true;
        }
    return false;
}
void unpackExtras(const fs::path& zip, port::zip::Archive& a, const std::string& top) {
    const fs::path to = port::hiddenMansionOverlayDir();
    fs::path tmp = to;
    tmp += ".new";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    size_t n = 0;
    for (const auto& e : a.entries()) {
        busyPart("European extras", "Unpacking", float(n++) / float(a.entries().size()));
        if (e.name.rfind(top, 0) != 0) continue;
        const fs::path file = tmp / e.name.substr(top.size());
        fs::create_directories(file.parent_path());
        const auto data = a.read(e);
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
        out.close();
        if (!out) throw std::runtime_error("the headset could not write its files");
    }
    if (!fs::exists(tmp / "manifest.txt") || !fs::exists(tmp / "usa" / "manifest.txt")) throw std::runtime_error("these extras are not complete");
    fs::remove_all(to, ec);
    fs::rename(tmp, to);
    fs::remove(zip, ec);
    ini.european = true;
    st.news.push_back("New: the European Hidden Mansion");
}

std::string wholeFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
// For the log: is this the same as what the PC's setup made?
void compareExtras(const fs::path& mine, const fs::path& theirs) {
    int same = 0, other = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(mine, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        if (!it->is_regular_file(e)) continue;
        const fs::path rel = it->path().lexically_relative(mine);
        if (rel.extension() == ".key") continue;
        if (wholeFile(it->path()) == wholeFile(theirs / rel)) same++;
        else other++, std::printf("[start] European extras: %s is not as before\n", rel.string().c_str());
    }
    std::printf("[start] European extras: %d files as before, %d not\n", same, other);
}
// Both discs are here: what the PC's setup makes of them together (setup/hm_overlay.cpp), made once.
void makeExtras(const fs::path& usa, const fs::path& european) {
    Disc us, pal;
    std::string error;
    if (!us.open(usa.string(), error) || !pal.open(european.string(), error)) return;
    const std::string key = "quest extras 1 " + us.dolSha1() + " " + pal.dolSha1();
    const fs::path to = port::hiddenMansionOverlayDir();
    if (firstLine(to / "quest.key") == key) return;
    busy("European extras", "Making them from your two discs");
    const auto start = std::chrono::steady_clock::now();
    fs::path tmp = to;
    tmp += ".new";
    std::error_code ec;
    if (!buildHiddenMansionOverlay(us, pal, tmp, error) || !buildVersionsOverlay({&us, &pal}, tmp / "versions", error)) {
        fs::remove_all(tmp, ec);
        std::printf("[start] %s\n", error.c_str());
        st.news.push_back("The European extras could not be made. The log says why");
        return;
    }
    std::ofstream(tmp / "quest.key", std::ios::binary) << key << "\n";
    if (firstLine(tmp / "quest.key") != key) {  // (written last: no room left)
        fs::remove_all(tmp, ec);
        st.news.push_back("The European extras could not be written. Is the headset full?");
        return;
    }
    const bool had = fs::exists(to / "manifest.txt", ec);
    if (had) compareExtras(tmp, to);
    fs::remove_all(to, ec);
    ec.clear();
    fs::rename(tmp, to, ec);
    if (ec) {
        std::printf("[start] European extras: %s\n", ec.message().c_str());
        st.news.push_back("The European extras could not be put in their place");
        return;
    }
    if (!had) ini.european = true;
    std::printf("[start] European extras made in %.1f s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    st.news.push_back("New: the European extras, made from your two discs");
}

bool holdsTextures(const fs::path& dir) {
    std::error_code ec;
    int seen = 0;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end && seen < 5000; it.increment(ec), seen++)
        if (textureName(lower(it->path().filename().string()))) return true;
    return false;
}

void takeNewFiles() {
    std::error_code ec;
    std::vector<fs::path> files, dirs;
    for (fs::directory_iterator it(st.ext, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        (it->is_directory(e) ? dirs : files).push_back(it->path());
    }
    const auto toMods = [&](const fs::path& p) {
        fs::create_directories(pm::dir());
        const fs::path to = pm::dir() / p.filename();
        if (fs::exists(to)) fs::remove_all(to);  // a newer copy of the same mod
        fs::rename(p, to);
        st.news.push_back("New mod: " + p.filename().string() + ". Switch it on under Mods");
    };
    for (const fs::path& p : files) {
        const std::string name = p.filename().string(), low = lower(name);
        try {
            if ((low.rfind("lmquest-saves", 0) == 0 || low.rfind("luigiquest-saves", 0) == 0) && ends(low, ".zip")) {  // a backup, copied here by hand
                {
                    std::lock_guard lk(savesMutex);
                    savesSaid.clear();
                }
                savesNew = false;
                savesDo(("file:" + p.string()).c_str());
                for (int i = 0; i < 1000 && !savesNew; i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                std::lock_guard lk(savesMutex);
                st.news.push_back(savesSaid.empty() ? name + ": could not be read" : savesSaid);
            } else if (ends(low, ".zip")) {
                size_t textures = 0;
                bool extras = false;
                {
                    port::zip::Archive a(p);
                    std::string top;
                    extras = isExtras(a, top);
                    if (extras) unpackExtras(p, a, top);
                    else for (const auto& e : a.entries()) textures += textureName(lower(baseName(e.name)));
                    if (textures)
                        unpackTextures<port::zip::Entry>(p, a.entries(), [&](const auto& wanted, const auto& file) {
                            for (const auto& e : a.entries())
                                if (wanted(e)) file(e, a.read(e));
                        });
                }
                if (!textures && !extras) toMods(p);
            } else if (ends(low, ".xdelta") || ends(low, ".xdelta3") || ends(low, ".vcdiff")) {
                toMods(p);
            } else if (ends(low, ".7z")) {
                Quest7z a(p);
                if (std::any_of(a.entries().begin(), a.entries().end(), [](const auto& e) { return textureName(lower(baseName(e.name))); }))
                    unpackTextures<Quest7z::Entry>(p, a.entries(), [&](const auto& wanted, const auto& file) { a.read(wanted, file); });
                else st.news.push_back(name + ": no textures in it. A mod has to be a .zip or .xdelta");
            } else if (ends(low, ".rar")) {
                st.news.push_back(name + ": please unpack it on the PC and copy the folder");
            }
        } catch (const std::exception& e) {
            std::printf("[start] %s: %s\n", name.c_str(), e.what());
            st.news.push_back(name + ": " + e.what());
        }
    }
    const fs::path own = port::dataDir();
    for (const fs::path& p : dirs) {
        const std::string name = p.filename().string();
        if (name.empty() || name[0] == '.' || fs::equivalent(p, own, ec)) continue;
        try {
            if (holdsTextures(p)) {
                fs::create_directories(recomp::texpacks::folder());
                const fs::path to = freeName(recomp::texpacks::folder(), name);
                fs::rename(p, to);
                st.pack = to.filename().string();
                st.news.push_back("New texture pack: " + st.pack);
            } else if (fs::exists(p / "mod.ini", ec) || fs::is_directory(p / "files", ec)) {
                toMods(p);
            }
        } catch (const std::exception& e) {
            st.news.push_back(name + ": " + e.what());
        }
    }
}

void look() {  // everything again
    st.news.clear();
    busy("LMQuest", "Looking for discs, texture packs and mods");
    try {
        takeNewFiles();
    } catch (const std::exception& e) {
        st.news.push_back(e.what());
    }
    std::error_code ec;
    st.fromPc = fs::is_regular_file(st.ext / "module.so", ec);
    st.made = fs::is_regular_file(inside() / "made.so", ec) && !firstLine(inside() / "made.key").empty();
    st.code = st.fromPc || st.made;
    const std::string before = st.disc < st.discs.size() ? st.discs[st.disc].name : ini.disc;
    st.discs.clear();
    fs::path european;
    for (fs::directory_iterator it(st.ext, ec), end; !ec && it != end; it.increment(ec)) {
        Image d;
        d.file = it->path();
        d.name = d.file.filename().string();
        const std::string low = lower(d.name);
        if (ends(low, ".gcz") || ends(low, ".wia")) {
            d.note = "Packed: it must be made into a plain .iso on the PC first";
        } else if (ends(low, ".iso") || ends(low, ".gcm") || ends(low, ".ciso") || ends(low, ".rvz")) {
            Disc disc;
            if (disc.open(d.file.string(), d.note)) {
                d.good = disc.version() == kUsa;
                d.note = d.good ? "USA version" : disc.version() == port::GameVersion::PAL ? "European version: LMQuest takes its extras, but plays the USA one" : "Japanese version: LMQuest cannot play it yet";
                if (disc.version() == port::GameVersion::PAL) european = d.file;
            }
        } else continue;
        std::printf("[start] disc %s: %s\n", d.name.c_str(), d.note.c_str());
        st.discs.push_back(std::move(d));
    }
    std::sort(st.discs.begin(), st.discs.end(), [](const Image& a, const Image& b) { return a.good != b.good ? a.good : lower(a.name) < lower(b.name); });
    st.disc = 0;
    for (size_t i = 0; i < st.discs.size(); i++)
        if (st.discs[i].name == before) st.disc = i;
    if (!european.empty() && !st.discs.empty()) {
        const Image& usa = st.discs[st.disc].good ? st.discs[st.disc] : st.discs[0];  // (the playable ones come first)
        try {
            if (usa.good) makeExtras(usa.file, european);
        } catch (const std::exception& e) {
            st.news.push_back(std::string("European extras: ") + e.what());
        }
    }
    ec.clear();
    const fs::path extras = port::hiddenMansionOverlayDir();
    st.extras = fs::exists(extras / "manifest.txt", ec) && fs::exists(extras / "usa" / "manifest.txt", ec);
    st.packs.clear();
    ec.clear();
    for (fs::directory_iterator it(recomp::texpacks::folder(), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        const std::string name = it->path().filename().string();
        if (it->is_directory(e) && !name.empty() && name[0] != '.') st.packs.push_back(name);
    }
    std::sort(st.packs.begin(), st.packs.end());
    if (std::find(st.packs.begin(), st.packs.end(), st.pack) == st.packs.end()) st.pack.clear();
    pm::scan();
}

bool playable() { return st.code && st.disc < st.discs.size() && st.discs[st.disc].good; }

enum Row { kPlay, kDisc, kEuropean, kPack, kMods, kFeel, kCode, kConvert, kAgain, kControls, kSaves, kAlways, kAbout };
QuestStartPage controlsPage(bool first) {
    const bool lefty = questLefty();
    QuestStartPage p;
    p.title = "Controls in first person";
    p.rows = {{first ? "Got it, start the game" : "Back", "", ""}};
    p.notes = {
        lefty ? "Left hand: points the flashlight and the vacuum" : "Right hand: points the flashlight and the vacuum",
        lefty ? "Left trigger: vacuum      Right trigger: blow, fire, water, ice" : "Right trigger: vacuum      Left trigger: blow, fire, water, ice",
        "Left stick: walk      Right stick: turn",
        "A: search, open, talk      Hold B: flashlight off",
        "",
        lefty ? "The Game Boy Horror is in your right hand" : "The Game Boy Horror is in your left hand",
        "X: look through it      Y: map",
        "Right stick click: treasures      Left menu button: pause",
        "",
        "VR options: X while paused, or left grip and X at any time",
        "First person or the big 3D screen: left grip and A",
        "Left-handed? VR options, Hands and controls",
    };
    p.foot = "A or B: go on";
    return p;
}
QuestStartPage savesPage() {
    QuestStartPage p;
    p.title = "Saves";
    p.rows = {
        {"Back up now", "", "Copies your saves to the Download folder"},
        {"Restore a backup", "", "Opens the headset's file window. Choose an LMQuest-saves or LuigiQuest-saves file"},
        {"Back", "", ""},
    };
    {
        std::lock_guard lk(savesMutex);
        if (!savesSaid.empty()) p.notes = {savesSaid, ""};
    }
    p.notes.push_back("LMQuest also backs up by itself, once a day when it starts");
    p.notes.push_back("The backups are in the folder Download/LMQuest on the headset");
    p.notes.push_back("and stay there if you remove the app. The newest five are kept");
    p.notes.push_back("");
    p.notes.push_back("If the file window does not open: copy the backup to");
    p.notes.push_back("Android/data/com.luigiquest/files and choose Look for new files");
    return p;
}
QuestStartPage aboutPage() {
    QuestStartPage p;
    p.title = "About LMQuest";
    p.rows = {{"Back", "", ""}};
    p.notes = {
        "Version 0.72, free. If you paid for it, ask for your money back",
        "",
        "A VR version of Luigi's Mansion Recompiled by rob646464,",
        "shared with his permission. Thank you!",
        "github.com/rob646464/luigis-mansion-recompiled",
        "",
        "Also built on Aurora (Luke Street), lm-decomp (SomeJakeGuy),",
        "Dusklight (TwilitRealm), WakerQuest (Pulpparty, depende3000)",
        "and 7-Zip (Igor Pavlov).",
        "Much of the headset code was written with Claude, an AI",
        "bHaptics SDK: Copyright bHaptics Inc. All rights reserved.",
        "",
        "Nintendo made Luigi's Mansion and has nothing to do with this app.",
        "Nothing of the game is in here: you need your own disc",
        "",
        "All licences: the assets/licenses folder in the app's file",
    };
    p.foot = "A or B: back";
    return p;
}
QuestStartPage mainPage() {
    const int on = int(std::count_if(pm::list().begin(), pm::list().end(), [](const pm::Mod& m) { return m.active(kUsa); }));
    const bool has = st.disc < st.discs.size();
    QuestStartPage p;
    p.title = "LMQuest";
    const std::string count = st.discs.size() > 1 ? ".  Left and right choose (" + std::to_string(st.disc + 1) + " of " + std::to_string(st.discs.size()) + ")" : "";
    p.rows = {
        {"Play", "", playable() ? "Start Luigi's Mansion" : "", playable()},
        {"Game disc", has ? st.discs[st.disc].name : "None found", has ? st.discs[st.disc].note + count : "Copy your .iso or .rvz to the headset", !st.discs.empty()},
        {"European extras", !st.extras ? "None found" : ini.european ? "On" : "Off", !st.extras ? "Optional: copy a European disc image to the headset too" : "Its Hidden Mansion too: E. Gadd's lab asks which one, once you have finished the game", st.extras},
        {"Texture pack", st.packs.empty() ? "None found" : st.pack.empty() ? "Off" : st.pack, "Sharper pictures on walls, furniture and ghosts", !st.packs.empty()},
        {"Mods", pm::list().empty() ? "None found" : std::to_string(on) + " of " + std::to_string(pm::list().size()) + " on", "Press A for the list", !pm::list().empty()},
        {"Haptics", "", "Vibration, and what bHaptics gear is connected", true, 1},
        {"Game code", useMade() ? "Made on the headset" : st.fromPc ? "Made on the PC" : "None yet", "Left and right choose, if there are both", st.fromPc && st.made},
        {"Make the game code here", "", !questCanConvert() ? "This app was built without the compiler" : "Press A. It takes some minutes: keep the headset on", questCanConvert() && has && st.discs[st.disc].good},
        {"Look for new files", "", "After you have copied something to the headset"},
        {"Controls", "", "What the buttons do in first person"},
        {"Saves", "", "Back them up, or bring a backup back"},
        {"Show this screen", ini.always ? "At every start" : "Only when I ask", "VR options in the game also has a way back to it"},
        {"About", "", "Who made this, and the licences"},
    };
    if (!st.code) p.notes.push_back("There is no game code yet: \"Make the game code here\" makes it from your disc");
    for (const auto& s : st.news) p.notes.push_back(s);
    if (ini.trying) p.notes.push_back("The last start did not get far. If it crashed, try without textures and mods");
    p.notes.push_back("To add something, copy it to this folder on the headset:");
    p.notes.push_back("Android/data/com.luigiquest/files");
    p.notes.push_back("A game: .iso or .rvz    Textures: .7z or .zip    Mods: .zip or .xdelta");
    return p;
}
QuestStartPage modsPage() {
    QuestStartPage p;
    p.title = "Mods";
    for (const pm::Mod& m : pm::list()) {
        if (p.rows.size() >= 11) break;
        const bool can = m.usable() && m.fits(kUsa);
        const std::string why = !m.problem.empty() ? m.problem : !m.fits(kUsa) ? "Made for another version of the game" : !m.error.empty() ? m.error : m.description;
        p.rows.push_back({m.name, !can ? "Can't be used" : m.on ? "On" : "Off", why});
    }
    p.rows.push_back({"Back", "", ""});
    p.notes = {"The upper one wins where two change the same thing"};
    return p;
}

bool waitEvent(QuestStartEvent& e) {  // false: the app closes
    while (!questStartNext(e)) {
        for (const AuroraEvent* ev = aurora_update(); ev && ev->type != AURORA_NONE; ++ev)
            if (ev->type == AURORA_EXIT) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    return true;
}

bool saves() {
    int row = 0;
    {
        std::lock_guard lk(savesMutex);
        savesSaid.clear();
    }
    for (;;) {
        savesNew = false;
        questStart(savesPage(), row);
        QuestStartEvent e;
        bool got = false;
        while (!(got = questStartNext(e)) && !savesNew) {
            for (const AuroraEvent* ev = aurora_update(); ev && ev->type != AURORA_NONE; ++ev)
                if (ev->type == AURORA_EXIT) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        if (!got) continue;  // something came of it: shown
        row = e.row;
        if (e.back || (row == 2 && e.pressed)) return true;
        if (!e.pressed) continue;
        {
            std::lock_guard lk(savesMutex);
            savesSaid = row == 0 ? "Copying..." : "Waiting for the file window";
        }
        savesDo(row == 0 ? "backup" : "restore");
    }
}

bool showPage(const QuestStartPage& page) {
    for (;;) {
        questStart(page, 0);
        QuestStartEvent e;
        if (!waitEvent(e)) return false;
        if (e.pressed || e.back) return true;
    }
}

bool modsMenu() {
    int row = 0;
    for (;;) {
        questStart(modsPage(), row);
        QuestStartEvent e;
        if (!waitEvent(e)) return false;
        row = e.row;
        if (e.back || size_t(row) + 1 >= modsPage().rows.size()) {
            if (e.back || e.pressed) return true;
            continue;
        }
        pm::Mod& m = pm::list()[size_t(row)];
        if (!m.usable() || !m.fits(kUsa)) continue;
        m.on = !m.on;
        m.error.clear();
        pm::save();
    }
}

bool convert() {  // false: the app closes
    Disc disc;
    std::string error;
    st.news.clear();
    if (!disc.open(st.discs[st.disc].file.string(), error)) {
        st.news.push_back(error);
        return true;
    }
    struct {
        std::mutex m;
        std::string text = "Starting";
        float part = 0;
    } now;
    std::atomic<bool> stop{false}, done{false};
    bool good = false;
    const auto start = std::chrono::steady_clock::now();
    std::thread work([&] {
        try {
            good = questConvert(disc, inside(), [&](const std::string& t, float f) {
                std::lock_guard lk(now.m);
                now.text = t, now.part = f;
            }, stop, error);
        } catch (const std::exception& e) {
            error = e.what();
        }
        done = true;
    });
    const auto took = [&] {
        const int s = int(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        return std::to_string(s / 60) + " min " + std::to_string(s % 60) + " s";
    };
    bool closes = false;
    for (int last = -1; !done;) {
        const int s = int(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        if (s / 5 != last) {
            last = s / 5;
            QuestStartPage p;
            p.title = "Making the game code";
            {
                std::lock_guard lk(now.m);
                p.notes = {now.text + "  " + std::to_string(int(now.part * 100)) + "%", took() + " so far", "Keep the headset on. This is needed only once"};
            }
            p.foot = "";
            questStart(p, 0);
        }
        for (const AuroraEvent* ev = aurora_update(); ev && ev->type != AURORA_NONE; ++ev)
            if (ev->type == AURORA_EXIT) stop = closes = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    work.join();
    if (closes) return false;
    if (good) {
        ini.here = st.made = st.code = true;
        saveIni();
        st.news.push_back("The game code was made on the headset in " + took());
    } else {
        std::printf("[convert] FAILED after %s: %s\n", took().c_str(), error.c_str());
        st.news.push_back("It did not work after " + took() + ". The log says why:");
        st.news.push_back(error.substr(0, std::min<size_t>(error.find('\n'), 90)));
    }
    std::fflush(stdout);
    return true;
}

bool screen() {  // until Play
    int row = playable() ? kPlay : kAgain;
    for (;;) {
        questStart(mainPage(), row);
        QuestStartEvent e;
        if (!waitEvent(e)) return false;
        row = e.row;
        const int by = e.by ? e.by : 1;
        switch (row) {
        case kPlay:
            if (e.pressed && playable()) {
                if (!ini.shown) {
                    ini.shown = true;
                    saveIni();
                    if (!showPage(controlsPage(true))) return false;
                }
                return true;
            }
            break;
        case kDisc: st.disc = (st.disc + st.discs.size() + size_t(by + int(st.discs.size()))) % st.discs.size(); break;
        case kEuropean: ini.european = !ini.european, saveIni(); break;
        case kPack: {
            const int n = int(st.packs.size()) + 1;  // 0: off
            const auto at = std::find(st.packs.begin(), st.packs.end(), st.pack);
            const int i = ((st.pack.empty() ? 0 : int(at - st.packs.begin()) + 1) + by + n) % n;
            st.pack = i ? st.packs[size_t(i - 1)] : "";
            break;
        }
        case kMods:
            if (e.pressed && !modsMenu()) return false;
            break;
        case kCode:
            ini.here = !useMade();
            saveIni();
            break;
        case kConvert:
            if (e.pressed && !convert()) return false;
            if (e.pressed && useMade()) row = kPlay;
            break;
        case kAgain:
            if (e.pressed) {
                look();
                if (st.news.empty()) st.news.push_back("Nothing new found");
            }
            break;
        case kAlways:
            ini.always = !ini.always;
            saveIni();
            break;
        case kAbout:
            if (e.pressed && !showPage(aboutPage())) return false;
            break;
        case kControls:
            if (e.pressed && !showPage(controlsPage(false))) return false;
            break;
        case kSaves:
            if (e.pressed && !saves()) return false;
            break;
        default: break;
        }
    }
}

// ---- mods -----------------------------------------------------------------------------------------
std::vector<pm::Mod> wanted() {
    std::vector<pm::Mod> v;
    for (const auto& m : pm::list())
        if (m.active(kUsa)) v.push_back(m);
    return v;
}
std::string sha(const std::string& s) {
    const auto d = port::dol::sha1(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
    return hex(d.data(), d.size());
}
std::string modsKey(const Disc& disc, const std::vector<pm::Mod>& mods) {
    std::string text = "quest mods 1\n" + disc.dolSha1() + " " + std::to_string(disc.imageSize()) + "\n";
    for (const auto& m : mods) text += m.fingerprint + (m.accentsOffered && m.accents ? " accents\n" : "\n");
    return sha(text);
}
// The files of the game with the mods in them; those that do not work are switched off with the reason. True if any is used.
bool prepareMods(const fs::path& image, bool& failed) {
    std::string error;
    recomp::mods::unload();
    for (;;) {
        auto mods = wanted();
        if (mods.empty()) return false;
        Disc disc;
        if (!disc.open(image.string(), error)) return false;
        if (recomp::mods::load(modsKey(disc, mods))) return true;
        const fs::path dir = recomp::mods::overlayDir();
        std::error_code ec;
        fs::remove(dir / "overlay.key", ec);
        ModsResult result;
        std::atomic<bool> cancel{false};
        busy("Mods", "Preparing the mods");
        const bool built = buildMods(disc, mods, dir, cancel, [](float f) { busyPart("Mods", "Preparing the mods", f); }, result, error);
        if (!built) result.failures = {};
        for (auto& m : pm::list()) {
            for (const auto& f : result.failures)
                if (f.id == m.id) m.on = false, m.error = f.message, failed = true;
            if (!built && m.active(kUsa)) m.on = false, m.error = error, failed = true;
        }
        pm::save();
        if (!built) return false;
        if (!result.failures.empty()) continue;  // again without those
        std::ifstream in(dir / "manifest.txt", std::ios::binary);
        const std::string manifest(std::istreambuf_iterator<char>(in), {});
        std::ofstream(dir / "overlay.key", std::ios::binary) << modsKey(disc, mods) << "\n" << sha(manifest) << "\n";
        if (recomp::mods::load(modsKey(disc, mods))) return true;
        std::printf("[start] the prepared mods could not be read back\n");
        return false;
    }
}

bool placeCode(const fs::path& from, const fs::path& in, const fs::path& to) {
    // Android does not run code from shared storage: load a copy in the app's private folder.
    // The copy is read-only (Android wants that for code), so an old one cannot be written over: make a new
    // file next to it and put that in its place.
    std::error_code ec;
    const fs::path fresh = in / "module.new";
    fs::remove(fresh, ec);
    ec.clear();
    fs::copy_file(from, fresh, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::permissions(fresh, fs::perms::owner_read | fs::perms::owner_exec, ec);
    if (!ec) fs::rename(fresh, to, ec);
    if (!ec) return true;
    std::printf("[quest] could not copy module.so: %s\n", ec.message().c_str());
    std::error_code e1, e2;
    const auto a = fs::file_size(from, e1), b = fs::file_size(to, e2);
    if (e1 || e2 || a != b) return false;
    std::printf("[quest] using the copy from an earlier start\n");
    return true;
}
}  // namespace

bool run(const Options&, LaunchInfo& launch) {
    const fs::path in = std::getenv("LQ_INTERNAL");
    st.ext = std::getenv("LQ_EXTERNAL");
    port::setPhase(nullptr);  // waits for the player on purpose
    loadIni();
    st.pack = recomp::texpacks::chosen();
    look();
    const bool inHeadset = questXrOn();
    bool ask = inHeadset && (ini.always || ini.once || ini.trying || !playable() || !st.news.empty());
    fs::path image;
    bool mods = false;
    for (;;) {
        if (ask && !screen()) return false;
        if (!playable()) {
            std::printf("[quest] MISSING: no playable disc image or no module.so in %s\n", st.ext.c_str());
            return false;
        }
        image = st.discs[st.disc].file;
        bool failed = false;
        mods = prepareMods(image, failed);
        if (!failed || !inHeadset) break;
        ask = true;
        st.news = {"A mod could not be used and was switched off. Mods says why"};
    }
    questStartOver();
    recomp::texpacks::choose(st.pack);
    ini.disc = image.filename().string();
    ini.once = false;
    ini.trying = true;
    saveIni();
    std::thread([] {  // it got going
        std::this_thread::sleep_for(std::chrono::seconds(60));
        ini.trying = false;
        saveIni();
    }).detach();
    const bool made = useMade();
    if (made) {  // for another disc than this one?
        Disc disc;
        std::string error;
        if (disc.open(image.string(), error) && firstLine(in / "made.key") != questConvertKey(disc)) std::printf("[quest] the headset's game code was made from another disc or by an older version\n");
    }
    std::printf("[quest] game code: made on the %s\n", made ? "headset" : "PC");
    if (!placeCode(made ? in / "made.so" : st.ext / "module.so", in, in / "module.so")) return false;
    if (inHeadset) {  // the headset's screen: 16:9, 960 lines, whatever the hidden window's size is
        auto& v = port::settings().video;
        v.aspect = port::AspectMode::Wide16x9;
        v.resolutionScale = 2;
        v.msaa = 1;
        port::settings().ui.startHint = false;  // "Press F1"
    }
    port::saveSettings();
    auto& inst = port::install();
    inst.base = inst.running = kUsa;
    inst.usDisc = image.string();
    inst.usReady = true;
    inst.modsActive = mods;
    // The European disc's data on the USA game (recomp/hidden_mansion.h).
    inst.palReady = inst.hmOverlayReady = st.extras && ini.european;
    aurora_pipeline_cache_set_mirrored(inst.hmOverlayReady);  // its house is mirrored: made ready now, not when first seen
    launch.version = kUsa;
    launch.disc = image.string();
    launch.module = in / "module.so";
    std::printf("[quest] starting %s; texture pack: %s; mods: %s; European extras: %s\n", ini.disc.c_str(), st.pack.empty() ? "none" : st.pack.c_str(), mods ? "on" : "none", inst.hmOverlayReady ? "on" : "none");
    return true;
}

void askAgain() {
    ini.once = true;
    ini.trying = false;
    saveIni();
}

}  // namespace setup

void questAskStart() { setup::askAgain(); }
extern "C" JNIEXPORT void JNICALL Java_com_luigiquest_Saves_nativeSaid(JNIEnv* env, jclass, jstring text) {
    const char* c = text ? env->GetStringUTFChars(text, nullptr) : nullptr;
    if (!c) return;
    std::printf("[saves] %s\n", c);
    {
        std::lock_guard lk(setup::savesMutex);
        setup::savesSaid = c;
    }
    env->ReleaseStringUTFChars(text, c);
    setup::savesNew = true;
}
