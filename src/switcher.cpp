// frame-switcher — Frame Home's environment switcher: a SteamVR dashboard panel listing every environment (on the
// Steam Frame ~/frame-home/envs; on a PC, Frame Studio's My Environments: home_platform.h) — Frame environments .fenv,
// home APKs, and footprint + vista pairs from pairs.txt — with thumbnails. Point and click one: `current` changes and
// Frame Home switches to it live. A bundle of environments (.fbundle) put there is unpacked into its .fenv files,
// which the panel then lists one by one. Its Import card lists the environments in Downloads, on the desktop and on
// USB drives, and copies the one tapped into envs.
//
//   frame-switcher                 the dashboard panel (SteamVR starts it: see --install)
//   frame-switcher --spatial-preview   opt into the experimental standalone workspace
//   frame-switcher --show-shell    reopen and recenter an already-running spatial preview
//   frame-switcher --install       register with SteamVR and start it with SteamVR from now on
//   frame-switcher --uninstall     the other way round (a PC's uninstaller)
//   frame-switcher --list          the environments, the current one marked with *
//   frame-switcher --set NAME      switch (NAME: the file name, or a number from --list)
//   frame-switcher --thumbs        render missing thumbnails (frame-home --snapshot, from the spawn)
//   frame-switcher --delete NAME   delete an environment (like the panel's delete button; NAME as for --set)
//   frame-switcher --unpack-bundles   unpack the bundles (.fbundle) in envs now (the panel does it by itself)
//   frame-switcher --diagnostics   save Diagnostics' zip (logs, reports, settings) in ~/Downloads; prints its path
//   frame-switcher --check-update  is there a newer Frame Home on GitHub? (exit 10: yes)
//   frame-switcher --update        download it and install it now (the panel's Update Frame Home)
//   frame-switcher --test-delete DIR   self-check of deleting, in a fake root made in DIR (must not exist yet)
//   frame-switcher --test-import DIR   self-check of importing (Downloads, a USB drive and envs faked in DIR, new)
#include "fenv.h"
#include "fenv_bundle.h"
#include "scene_bake.h"
#include "overlay_texture.h"
#include "overlays.h"
#include "perf_settings.h"
#include "home_platform.h"
#include "dashboard_icon.h"
#include "steam_library.h"
#include "shell_link.h"
#include "logo_png.h"
#include "world_apps.h"
#include "schedule.h"
#include "file_hash.h"
#include "background_calm.h"

#include <openvr.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
extern "C" int stbi_info_from_memory(const unsigned char* buffer, int len, int* x, int* y, int* comp);

#include <cerrno>
#include <csignal>
#include <utility>
#ifndef _WIN32
#include <sys/wait.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern "C" unsigned char* stbi_load_from_memory(const unsigned char* buffer, int len, int* x, int* y, int* comp, int req_comp);
extern "C" void stbi_image_free(void* retval_from_stbi_load);

#ifndef FRAME_VERSION_BASE
#define FRAME_VERSION_BASE "?"   // (CMakeLists.txt sets it from VERSION)
#endif

#define LOG(...) do { std::fprintf(stderr, "[frame-switcher] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)

namespace fs = std::filesystem;

namespace {

constexpr const char* kAppKey = "framehome.switcher";
constexpr int W = 1280, H = 800;

fs::path rootDir() { return homeos::root(); }   // (home_platform.h: ~/frame-home, or a PC's)

std::string readText(const fs::path& p) {
    std::ifstream f(p);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

struct Image { std::vector<uint8_t> rgba; int w = 0, h = 0; };

Image loadImage(const fs::path& p) {
    Image img;
    std::ifstream f(p, std::ios::binary);
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (b.size() > 16 && b[0] == 'P' && b[1] == '6') {       // frame-home --snapshot writes binary PPM
        std::istringstream hdr(std::string(b.begin(), b.begin() + std::min<size_t>(b.size(), 64)));
        std::string magic;
        int w = 0, h = 0, maxv = 0;
        hdr >> magic >> w >> h >> maxv;
        const size_t off = static_cast<size_t>(hdr.tellg()) + 1;
        if (w > 0 && h > 0 && off + static_cast<size_t>(w) * h * 3 <= b.size()) {
            img.w = w; img.h = h;
            img.rgba.resize(static_cast<size_t>(w) * h * 4);
            for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
                img.rgba[i * 4] = b[off + i * 3]; img.rgba[i * 4 + 1] = b[off + i * 3 + 1]; img.rgba[i * 4 + 2] = b[off + i * 3 + 2]; img.rgba[i * 4 + 3] = 255;
            }
        }
        return img;
    }
    if (b.empty()) return img;
    int w = 0, h = 0, c = 0;
    if (unsigned char* px = stbi_load_from_memory(b.data(), static_cast<int>(b.size()), &w, &h, &c, 4)) {
        img.w = w; img.h = h;
        img.rgba.assign(px, px + static_cast<size_t>(w) * h * 4);
        stbi_image_free(px);
    }
    return img;
}

Image decodeBytes(const std::vector<uint8_t>& b) {
    Image img;
    int w = 0, h = 0, c = 0;
    // (pictures from files and from GitHub: one that says it's 20000 pixels across is never unpacked; 1.6 GB)
    if (!b.empty() && b.size() < (1u << 30) && stbi_info_from_memory(b.data(), static_cast<int>(b.size()), &w, &h, &c) && w > 0 && h > 0 && w <= 4096 && h <= 4096)
        if (unsigned char* px = stbi_load_from_memory(b.data(), static_cast<int>(b.size()), &w, &h, &c, 4)) {
            img.w = w; img.h = h;
            img.rgba.assign(px, px + static_cast<size_t>(w) * h * 4);
            stbi_image_free(px);
        }
    return img;
}

// ── The environments ──

// Whether this Frame Home can open a Frame environment: not when it asks for something this one doesn't have.
bool tooNew(const FenvManifest& m) { return !fenvMissingFeatures(m).empty() || m.sceneVersion > kSceneBakeVersion; }

// "v0.2.3" as shown (no " (local)")
std::string shortVersion(const std::string& v) { return v.substr(0, v.find(' ')); }

struct Env {
    std::string name, kind;             // shown
    bool tooNew = false;                // this Frame Home can't open it
    std::string madeWith;               // the version that made it ("v0.2.3"; "?" when it didn't say); "" for an APK
    std::string release;                // its own version ("1.2"; "" none given)
    std::vector<std::string> files;     // what goes into `current` (names in envs/)
    std::string key;                    // `current` contents, one file per line
    Image thumb;
    Image fitted;                       // thumb scaled to the card (made when first drawn)
};

std::string pretty(std::string stem) {
    // Meta's shell homes: "shell-env-vista-calming-quest3s-buck_206.0.0.0.70_974701191" -> "calming"
    if (stem.rfind("shell-env-", 0) == 0) {
        stem = stem.substr(10);
        for (const char* role : {"footprint-", "vista-"})
            if (stem.rfind(role, 0) == 0) stem = stem.substr(std::strlen(role));
        if (const size_t q = stem.find("-quest"); q != std::string::npos && q > 0) stem = stem.substr(0, q);
    }
    // package names: "com.oculus.environment.prod.courtyard" -> "courtyard"
    if (stem.rfind("com.", 0) == 0 && stem.find_last_of('.') + 1 < stem.size()) stem = stem.substr(stem.find_last_of('.') + 1);
    // trailing version numbers: "_206.0.0.0.70_974701191"
    for (size_t u; (u = stem.find_last_of('_')) != std::string::npos && u > 0 && u + 1 < stem.size() &&
                   stem.find_first_not_of("0123456789.", u + 1) == std::string::npos;)
        stem.erase(u);
    for (char& c : stem) if (c == '_' || c == '-') c = ' ';
    if (!stem.empty()) stem[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(stem[0])));
    return stem;
}

fs::path thumbPath(const std::string& key) {
    std::string n = key;
    for (char& c : n) if (c == '\n' || c == '/') c = '+';
    return homeos::thumbs() / (n + ".ppm");
}

std::vector<Env> scanEnvs() {
    const fs::path envs = homeos::envs();
    std::vector<Env> out;
    std::error_code ec;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(envs, ec)) {
        const std::string ext = e.path().extension().string();
        if (e.is_regular_file(ec) && (ext == ".fenv" || ext == ".apk")) files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    // Footprint + vista pairs the user (or Frame Studio) listed: "haven2025.apk calming.apk" per line.
    std::istringstream pairs(readText(rootDir() / "pairs.txt"));
    std::string line;
    while (std::getline(pairs, line)) {
        std::istringstream l(line);
        std::string a, b;
        if (!(l >> a >> b) || !fs::exists(envs / a, ec) || !fs::exists(envs / b, ec)) continue;
        Env e;
        e.name = pretty(fs::path(a).stem().string()) + " + " + pretty(fs::path(b).stem().string());
        e.kind = "Footprint + Vista";
        e.files = {a, b};
        out.push_back(e);
    }
    for (const fs::path& p : files) {
        Env e;
        e.files = {p.filename().string()};
        if (p.extension() == ".fenv") {
            FenvManifest m;
            std::vector<uint8_t> thumb;
            if (!fenvReadManifest(p.string(), m, &thumb)) continue;
            e.name = m.name.empty() ? pretty(p.stem().string()) : m.name;
            e.madeWith = m.studioVersion.empty() ? "?" : shortVersion(m.studioVersion);
            e.release = fenvReleaseClean(m.release);
            e.tooNew = tooNew(m);
            e.kind = m.sources.size() > 1 ? "Frame environment, footprint + vista" : "Frame environment";
            e.thumb = decodeBytes(thumb);
        } else {
            e.name = pretty(p.stem().string());
            const std::string fn = p.filename().string();
            e.kind = fn.find("-vista-") != std::string::npos ? "Meta home, vista only" : fn.find("-footprint-") != std::string::npos ? "Meta home, footprint only" : "Meta home";
        }
        out.push_back(e);
    }
    for (Env& e : out) {
        for (const auto& f : e.files) e.key += f + "\n";
        if (e.thumb.rgba.empty()) e.thumb = loadImage(thumbPath(e.key));
    }
    return out;
}

std::string currentKey() {
    std::istringstream lines(readText(rootDir() / "current"));
    std::string key, n;
    while (std::getline(lines, n)) if (!n.empty()) key += n + "\n";
    return key;
}

// Environments whose unpacked copy was cleared from the Diagnostics page (cache-cleared.txt, a file name a line): not
// unpacked again ahead of time until they're chosen (Frame Home unpacks one as it loads it).
fs::path clearedFile() { return rootDir() / "cache-cleared.txt"; }
std::set<std::string> readCleared() {
    std::set<std::string> c;
    std::istringstream in(readText(clearedFile()));
    for (std::string l; std::getline(in, l);) if (!l.empty()) c.insert(l);
    return c;
}
void writeCleared(const std::set<std::string>& c) {
    std::error_code ec;
    if (c.empty()) { fs::remove(clearedFile(), ec); return; }
    std::string t;
    for (const auto& f : c) t += f + "\n";
    const fs::path tmp = clearedFile().string() + ".tmp";
    { std::ofstream(tmp, std::ios::binary | std::ios::trunc) << t; }
    fs::rename(tmp, clearedFile(), ec);
}

bool setCurrent(const Env& e) {
    {   // chosen: unpacked ahead of time again from now on
        std::set<std::string> c = readCleared();
        size_t n = c.size();
        for (const auto& f : e.files) c.erase(f);
        if (c.size() != n) writeCleared(c);
    }
    const fs::path tmp = rootDir() / "current.part";
    {
        std::ofstream f(tmp);
        for (const auto& n : e.files) f << n << "\n";
        f.close();                                   // (a full disk shows at the flush: never renamed in half written)
        if (!f) { std::error_code ec; fs::remove(tmp, ec); return false; }
    }
    std::error_code ec;
    fs::rename(tmp, rootDir() / "current", ec);     // atomic: Frame Home never reads half a file
    if (ec) return false;
    LOG("switched to %s", e.name.c_str());
    return true;
}

// ── Deleting an environment ──
// Removes the card's files from envs/ (both of a footprint + vista pair), their Frame Studio companions
// (<file>.world.json, <file>.edits.json), the thumbnails naming them, the pairs.txt lines naming them and, for a .fenv,
// its unpack folders in the cache. Never touches anything but plain environment file names directly in envs/. When
// `current` names a deleted file it is moved to another environment first (or emptied when none is left).

// A name in envs/ that may be deleted: a plain .fenv / .apk file name, no path parts.
bool deletableName(const std::string& n) {
    if (n.empty() || n.size() > 255 || n[0] == '.' || n.find_first_of("/\\\n\r") != std::string::npos || n.find("..") != std::string::npos) return false;
    const std::string ext = fs::path(n).extension().string();
    return ext == ".fenv" || ext == ".apk";
}

// Writes `current` (atomically, like setCurrent); an empty list empties it.
bool writeCurrent(const std::vector<std::string>& files) {
    const fs::path tmp = rootDir() / "current.part";
    {
        std::ofstream f(tmp);
        for (const auto& n : files) f << n << "\n";
        f.close();                                   // (as setCurrent: checked after the flush)
        if (!f) { std::error_code ec; fs::remove(tmp, ec); return false; }
    }
    std::error_code ec;
    fs::rename(tmp, rootDir() / "current", ec);
    return !ec;
}

// Environments that didn't work: problem-worlds.tsv, "file<TAB>kind<TAB>why" a line, by the environment's first file.
// kind "crash": Frame Home kept stopping with it (it isn't started with it again until it's chosen again);
// "load": it couldn't be loaded (Frame Home shows Aurora instead). Cleared when it's chosen again, or shows fine.
struct Problem { std::string kind, why; };
fs::path problemsFile() { return rootDir() / "problem-worlds.tsv"; }
std::map<std::string, Problem> readProblems() {
    std::map<std::string, Problem> m;
    std::istringstream in(readText(problemsFile()));
    for (std::string l; std::getline(in, l);) {
        const size_t a = l.find('\t'), b = a == std::string::npos ? a : l.find('\t', a + 1);
        if (b != std::string::npos && a > 0) m[l.substr(0, a)] = {l.substr(a + 1, b - a - 1), l.substr(b + 1)};
    }
    return m;
}
void writeProblems(const std::map<std::string, Problem>& m) {
    std::string t;
    for (const auto& [f, p] : m) t += f + "\t" + p.kind + "\t" + p.why + "\n";
    std::error_code ec;
    if (m.empty()) { fs::remove(problemsFile(), ec); return; }
    const fs::path tmp = problemsFile().string() + ".tmp";
    { std::ofstream(tmp, std::ios::binary | std::ios::trunc) << t; }
    fs::rename(tmp, problemsFile(), ec);
}
void setProblem(const std::string& file, const std::string& kind, std::string why) {
    if (file.empty()) return;
    for (char& c : why) if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    std::map<std::string, Problem> m = readProblems();
    m[file] = {kind, why};
    writeProblems(m);
}
void clearProblem(const std::string& file) {
    std::map<std::string, Problem> m = readProblems();
    if (m.erase(file)) writeProblems(m);
}
std::string firstLine(const std::string& key) { return key.substr(0, key.find('\n')); }

// Room on the disk holding `where` for `bytes` more, with 1 GB still free after (the headset's storage is the games'
// too). False with what to say ("Not enough space: needs 3.2 GB, 1.1 GB free").
std::string gigabytes(uintmax_t b) {
    char t[32];
    std::snprintf(t, sizeof t, b >= (1ull << 30) ? "%.1f GB" : "%.0f MB", b >= (1ull << 30) ? b / double(1ull << 30) : b / double(1ull << 20));
    return t;
}
bool roomFor(const fs::path& where, uintmax_t bytes, std::string& error) {
    std::error_code ec;
    fs::path p = where;
    while (!p.empty() && !fs::exists(p, ec)) p = p.parent_path();   // (the folder may not be made yet)
    const fs::space_info sp = fs::space(p.empty() ? fs::path(".") : p, ec);
    if (ec) return true;                                            // (can't tell: not stopped for it)
    const uintmax_t need = bytes + (1ull << 30);
    if (sp.available >= need) return true;
    error = "Not enough space: needs " + gigabytes(need) + ", " + gigabytes(sp.available) + " free";
    return false;
}

// Diagnostics: Frame Home's logs (the last 4 MB of each), its reports, settings and state, and a summary (versions,
// the environments, free space) in one zip in ~/Downloads, to attach to an issue. Nothing else of the headset's: no
// environment files, no pictures. Returns the zip's path ("" and `error` when it couldn't be written).
std::string writeDiagnostics(const std::string& summary, std::string& error) {
    const char* home = std::getenv("HOME");
    fs::path outDir = fs::path(home && *home ? home : "/home/steamos") / "Downloads";
    std::error_code ec;
    fs::create_directories(outDir, ec);
    if (ec) outDir = rootDir() / "logs";
    char stamp[64];
    const std::time_t t = std::time(nullptr);
    std::strftime(stamp, sizeof stamp, "frame-home-diagnostics-%Y%m%d-%H%M%S.zip", std::localtime(&t));
    const fs::path out = outDir / stamp, tmp = out.string() + ".part";
    mz_zip_archive zip{};
    if (!mz_zip_writer_init_file(&zip, tmp.string().c_str(), 0)) { error = "can't write " + out.string(); return ""; }
    bool ok = mz_zip_writer_add_mem(&zip, "summary.txt", summary.data(), summary.size(), MZ_DEFAULT_COMPRESSION);
    auto add = [&](const fs::path& p, const std::string& as) {
        std::ifstream f(p, std::ios::binary | std::ios::ate);
        if (!f) return;
        const std::streamoff size = f.tellg(), keep = std::min<std::streamoff>(size, 4 << 20);
        std::string data(static_cast<size_t>(keep), '\0');
        f.seekg(size - keep);
        if (keep && !f.read(data.data(), keep)) return;
        ok &= mz_zip_writer_add_mem(&zip, as.c_str(), data.data(), data.size(), MZ_DEFAULT_COMPRESSION) != 0;
    };
    for (const char* n : {"settings.json", "debug.json", "stats.json", "report.json", "schedule.txt", "schedule-state", "current", "pairs.txt",
                          "problem-worlds.tsv", "home-failed", "phase", "env-sources.tsv", "cache-cleared.txt"})
        add(rootDir() / n, n);
    for (const auto& e : fs::directory_iterator(rootDir() / "logs", ec)) {
        const std::string ext = e.path().extension().string(), n = e.path().filename().u8string();
        if ((ext == ".log" || ext == ".txt" || ext == ".json") && e.is_regular_file(ec)) add(e.path(), "logs/" + n);
    }
    add(fs::path(home && *home ? home : "/home/steamos") / "frame-home" / "layer" / "layer.log", "layer/layer.log");
    ok &= mz_zip_writer_finalize_archive(&zip) != 0;
    mz_zip_writer_end(&zip);
    if (ok) fs::rename(tmp, out, ec);
    if (!ok || ec) { fs::remove(tmp, ec); error = "couldn't write the zip"; return ""; }
    return out.string();
}

// The .fenv cache entries of one envs/ file: "<stem>-<path tag>-<size>-<time>" folders and "<stem>-<path tag>.lock".
// The tag hashes the full path, so the name must be computed while the file still exists.
struct CacheDoomed { fs::path root; std::string key; };
CacheDoomed cacheEntriesOf(const fs::path& file) {
    return {fs::u8path(fenvCacheDir()), file.stem().u8string() + "-" + fenv_detail::pathTag(file)};
}
int removeCacheEntries(const CacheDoomed& c) {
    if (c.key.size() < 10) return 0;
    const auto digits = [](std::string t) {
        if (!t.empty() && t[0] == '-') t.erase(0, 1);
        return !t.empty() && t.find_first_not_of("0123456789") == std::string::npos;
    };
    std::error_code ec;
    int n = 0;
    {
        // An unpack of this file running right now (the background preparer, Frame Home) finishes first.
        const fenv_detail::ExtractLock lock(c.root / (c.key + ".lock"));
        std::vector<fs::path> doomed;
        for (const auto& e : fs::directory_iterator(c.root, ec)) {
            const std::string fn = e.path().filename().u8string();
            if (fn.size() <= c.key.size() + 1 || fn.compare(0, c.key.size() + 1, c.key + "-") != 0) continue;
            const std::string rest = fn.substr(c.key.size() + 1);       // exactly "<size>-<time>"
            const size_t dash = rest.find('-');
            if (dash == std::string::npos || !digits(rest.substr(0, dash)) || !digits(rest.substr(dash + 1))) continue;
            if (!e.is_directory(ec) || e.is_symlink(ec)) continue;
            doomed.push_back(e.path());
        }
        for (const fs::path& d : doomed) if (fs::remove_all(d, ec) > 0 && !ec) ++n;
    }
    // (the .lock file stays: removed, a waiter would hold a lock on the gone file while the next opener made a new
    // one, and both would think they had it to themselves)
    return n;
}
// Bytes the unpacked copies of one envs/ file take in the cache.
uintmax_t cacheBytes(const CacheDoomed& c) {
    if (c.key.size() < 10) return 0;
    std::error_code ec;
    uintmax_t total = 0;
    for (const auto& e : fs::directory_iterator(c.root, ec)) {
        const std::string fn = e.path().filename().u8string();
        if (fn.size() <= c.key.size() + 1 || fn.compare(0, c.key.size() + 1, c.key + "-") != 0 || !e.is_directory(ec) || e.is_symlink(ec)) continue;
        for (auto it = fs::recursive_directory_iterator(e.path(), fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
            if (it->is_regular_file(ec)) total += it->file_size(ec);
    }
    return total;
}

struct DeleteResult {
    bool ok = false;
    std::string error;
    std::vector<std::string> removed;           // what went, relative to ~/frame-home (cache folders: "cache/<name>")
    bool currentChanged = false;
    std::string newCurrent;                     // the environment shown now ("" when none is left)
};

// `all` is the list the card came from (where a new current one is picked from). cacheInBackground: the cache
// folders go in a thread of their own (they can be big, and an unpack in progress is waited for).
DeleteResult deleteEnv(const Env& e, const std::vector<Env>& all, bool cacheInBackground) {
    DeleteResult r;
    const fs::path envs = homeos::envs();
    std::error_code ec;
    if (e.files.empty()) { r.error = "nothing to delete"; return r; }
    for (const auto& f : e.files) {
        if (!deletableName(f) || (envs / f).parent_path() != envs) { r.error = "refusing to delete \"" + f + "\""; return r; }
        const fs::file_status st = fs::symlink_status(envs / f, ec);
        if (!fs::is_regular_file(st) && !fs::is_symlink(st)) { r.error = f + " is not there"; return r; }
    }
    auto doomed = [&](const std::string& f) { return std::find(e.files.begin(), e.files.end(), f) != e.files.end(); };

    // 1. Move `current` off it first, so Frame Home never points at a missing file.
    std::vector<std::string> cur;
    {
        std::istringstream lines(readText(rootDir() / "current"));
        for (std::string n; std::getline(lines, n);) if (!n.empty()) cur.push_back(n);
    }
    if (std::any_of(cur.begin(), cur.end(), doomed)) {
        const Env* next = nullptr;
        for (const Env& o : all)
            if (std::none_of(o.files.begin(), o.files.end(), doomed) &&
                std::all_of(o.files.begin(), o.files.end(), [&](const std::string& f) { return fs::exists(envs / f, ec); })) { next = &o; break; }
        if (!(next ? setCurrent(*next) : writeCurrent({}))) { r.error = "can't change ~/frame-home/current"; return r; }
        r.currentChanged = true;
        r.newCurrent = next ? next->name : "";
    }

    // 2. The files (cache names first: they hash the path of the file as it exists).
    std::vector<CacheDoomed> caches;
    for (const auto& f : e.files) if (fs::path(f).extension() == ".fenv") caches.push_back(cacheEntriesOf(envs / f));
    // One that won't go doesn't stop the rest: half a pair left behind would still be named in pairs.txt.
    for (const auto& f : e.files) {
        if (!fs::remove(envs / f, ec) || ec) {
            if (r.error.empty()) r.error = "couldn't delete " + f + (ec ? ": " + ec.message() : "");
            continue;
        }
        r.removed.push_back("envs/" + f);
        for (const char* comp : {".world.json", ".edits.json"})
            if (fs::remove(envs / (f + comp), ec)) r.removed.push_back("envs/" + f + comp);
    }

    // 3. pairs.txt: lines naming a deleted file go (rewritten whole, renamed into place).
    std::vector<std::string> pairKeys;          // the thumbnails of those pairs go too
    {
        const std::string text = readText(rootDir() / "pairs.txt");
        std::istringstream lines(text);
        std::string kept, line;
        bool changed = false;
        while (std::getline(lines, line)) {
            std::istringstream l(line);
            std::string a, b;
            if ((l >> a >> b) && (doomed(a) || doomed(b))) { pairKeys.push_back(a + "\n" + b + "\n"); changed = true; continue; }
            kept += line + "\n";
        }
        if (changed) {
            const fs::path tmp = rootDir() / "pairs.txt.part";
            bool ok;
            { std::ofstream o(tmp); o << kept; o.close(); ok = !o.fail(); }
            if (ok) fs::rename(tmp, rootDir() / "pairs.txt", ec);
            if (!ok || ec) LOG("couldn't update pairs.txt");
            else r.removed.push_back("pairs.txt (" + std::to_string(pairKeys.size()) + (pairKeys.size() == 1 ? " line)" : " lines)"));
        }
    }

    // 4. Thumbnails: the card's, each file's own, each pair's that named one.
    std::vector<std::string> keys = {e.key};
    for (const auto& f : e.files) keys.push_back(f + "\n");
    keys.insert(keys.end(), pairKeys.begin(), pairKeys.end());
    for (const auto& k : keys) {
        const fs::path t = thumbPath(k);
        if (t.parent_path() == homeos::thumbs() && fs::remove(t, ec)) r.removed.push_back("thumbnail " + t.filename().string());
    }

    // 5. The unpacked copies (they'd be cleaned up eventually anyway).
    if (!caches.empty()) {
        if (cacheInBackground) std::thread([caches] { for (const auto& c : caches) removeCacheEntries(c); }).detach();
        else for (const auto& c : caches) for (int i = removeCacheEntries(c); i > 0; --i) r.removed.push_back("cache/" + c.key + "-*");
    }
    LOG("deleted %s (%zu files)%s", e.name.c_str(), r.removed.size(), r.error.empty() ? "" : (": " + r.error).c_str());
    r.ok = r.error.empty();
    return r;
}

// ── Importing an environment ──
// The environments lying in the usual places files arrive (Downloads, the desktop, USB drives), listed so one can be
// copied into envs/ from the panel. It's copied to envs/.importing first and renamed into envs/ once whole, so the
// panel and Frame Home never see half a file. A bundle (.fbundle) arrives as one and is unpacked by unpackBundles.
struct ImportFile {
    fs::path path;
    std::string name, where;            // the file's name; the place it's in, shown ("Downloads", "USB drive SANDISK")
    uintmax_t size = 0;
    bool present = false;               // envs/ has one of the same name and size
};

bool importable(const fs::path& p) {
    std::string ext = p.extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".fenv" || ext == ".fbundle" || ext == ".apk";
}

// Whether a file really is a Frame environment, not some other zip or APK given the right name (a game, an app): a
// .fenv with its fenv.json, a .fbundle with its bundle.json, or a Meta Quest home APK, which keeps its world in
// assets/scene.zip (HSL, Clay .opa and .ovrscene homes alike; a game or an app has none). Checked when it's imported;
// only the zip's table of contents is read, so a big file costs nothing. Why not, in `why`.
bool realEnvironment(const fs::path& p, std::string& why) {
    std::error_code ec;
    if (!fs::is_regular_file(p, ec) || !std::ifstream(p, std::ios::binary)) { why = "can't read it"; return false; }
    std::string ext = p.extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".fenv") {
        FenvManifest m;
        if (fenvReadManifest(p.string(), m)) return true;
        why = "it isn't a Frame environment (no fenv.json)";
        return false;
    }
    if (ext == ".fbundle") {
        fenv_bundle_detail::OpenBundle b;
        std::string err;
        if (b.load(p.string(), err)) return true;
        why = "it isn't a bundle of Frame environments" + (err.empty() ? std::string() : " (" + err + ")");
        return false;
    }
    if (ext == ".apk") {
        mz_zip_archive z{};
        bool home = false;
        if (mz_zip_reader_init_file(&z, p.string().c_str(), 0)) {
            home = mz_zip_reader_locate_file(&z, "assets/scene.zip", nullptr, 0) >= 0;
            mz_zip_reader_end(&z);
        }
        if (home) return true;
        why = "it's an app or a game, not a Quest home (no assets/scene.zip)";
        return false;
    }
    why = "it isn't an environment file";
    return false;
}

// Where to look, with the name shown for each and how many folders down. FRAME_HOME_IMPORT_FROM (folders split by
// ';'): those instead (tests).
struct ImportPlace { fs::path dir; std::string label; int depth; };
std::vector<ImportPlace> importPlaces() {
    std::vector<ImportPlace> out;
    if (const char* from = std::getenv("FRAME_HOME_IMPORT_FROM")) {
        std::istringstream in(from);
        for (std::string d; std::getline(in, d, ';');)
            if (!d.empty()) out.push_back({fs::u8path(d), fs::u8path(d).filename().u8string(), 2});
        return out;
    }
#ifdef _WIN32
    out.push_back({homeos::knownFolder(FOLDERID_Downloads), "Downloads", 2});
    out.push_back({homeos::knownFolder(FOLDERID_Desktop), "Desktop", 1});
    const DWORD drives = GetLogicalDrives();
    for (int d = 0; d < 26; ++d) {
        if (!(drives & (1u << d))) continue;
        const wchar_t root[4] = {static_cast<wchar_t>(L'A' + d), L':', L'\\', 0};
        if (GetDriveTypeW(root) == DRIVE_REMOVABLE) out.push_back({fs::path(root), std::string("USB drive ") + static_cast<char>('A' + d) + ":", 3});
    }
#else
    const char* home = std::getenv("HOME");
    const fs::path h = home && *home ? home : "/home/steamos";
    out.push_back({h / "Downloads", "Downloads", 2});
    out.push_back({h / "Desktop", "Desktop", 1});
    const char* user = std::getenv("USER");
    std::error_code ec;
    for (const fs::path media : {fs::path("/run/media"), fs::path("/media")}) {   // each mounted drive
        const fs::path mine = user && *user ? media / user : media;
        for (const auto& e : fs::directory_iterator(mine, ec))
            if (e.is_directory(ec)) out.push_back({e.path(), "USB drive " + e.path().filename().string(), 3});
    }
#endif
    return out;
}

// Whether envs/ has it already: a file of its name and size, or of "<name> 2" (3, ...), as a second import named it.
bool alreadyImported(const fs::path& envs, const fs::path& name, uintmax_t size) {
    std::error_code ec;
    for (int n = 1; n <= 20; ++n) {
        const fs::path p = envs / (n == 1 ? name : fs::u8path(name.stem().u8string() + " " + std::to_string(n) + name.extension().u8string()));
        if (!fs::is_regular_file(p, ec)) { if (n > 1) break; continue; }
        if (fs::file_size(p, ec) == size) return true;
    }
    return false;
}

// The environments in those places (hidden folders skipped; a few hundred at most), newest first.
std::vector<ImportFile> scanImports() {
    std::vector<ImportFile> out;
    std::vector<std::pair<fs::file_time_type, size_t>> order;
    std::set<std::string> seen;
    const fs::path envs = homeos::envs();
    std::error_code ec;
    for (const ImportPlace& place : importPlaces()) {
        fs::recursive_directory_iterator it(place.dir, fs::directory_options::skip_permission_denied, ec), end;
        for (; !ec && it != end && out.size() < 300; it.increment(ec)) {
            const fs::path& p = it->path();
            const std::string n = p.filename().string();
            if (it->is_directory(ec)) {
                if ((!n.empty() && n[0] == '.') || it.depth() + 1 >= place.depth) it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(ec) || !importable(p) || !seen.insert(fs::weakly_canonical(p, ec).string()).second) continue;
            ImportFile f;
            f.path = p;
            f.name = p.filename().u8string();
            f.size = it->file_size(ec);
            const fs::path rel = p.parent_path().lexically_relative(place.dir);
            f.where = place.label + (rel.empty() || rel == "." ? "" : " / " + rel.generic_u8string());
            f.present = alreadyImported(envs, p.filename(), f.size);
            order.push_back({it->last_write_time(ec), out.size()});
            out.push_back(std::move(f));
        }
        ec.clear();
    }
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<ImportFile> sorted;
    for (const auto& o : order) sorted.push_back(std::move(out[o.second]));
    return sorted;
}

// The name it gets in envs/: its own, or "<name> 2.<ext>" (3, ...) while another file has that name.
fs::path importTarget(const fs::path& envs, const fs::path& name) {
    std::error_code ec;
    fs::path to = envs / name;
    for (int n = 2; fs::exists(to, ec); ++n) to = envs / (name.stem().u8string() + " " + std::to_string(n) + name.extension().u8string());
    return to;
}

// Copies f into envs/ (copied: bytes so far, for the progress). Its name in envs/ in `name`; "" and `error` when it failed.
bool importFile(const ImportFile& f, std::atomic<uintmax_t>& copied, std::string& name, std::string& error) {
    std::error_code ec;
    if (!realEnvironment(f.path, error)) { name.clear(); return false; }   // not an environment: refused
    const fs::path envs = homeos::envs(), staging = envs / ".importing";
    fs::create_directories(staging, ec);
    const fs::path part = staging / (f.path.filename().u8string() + ".part");
    bool ok = true;
    {
        std::ifstream in(f.path, std::ios::binary);
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        if (!in) { error = "can't read it"; ok = false; }
        else if (!out) { error = "can't write to " + envs.u8string(); ok = false; }
        std::vector<char> buf(4 << 20);
        while (ok && in) {
            in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            const std::streamsize n = in.gcount();
            if (n > 0 && !out.write(buf.data(), n)) { error = "the headset is full, or " + envs.u8string() + " can't be written"; ok = false; }
            copied += static_cast<uintmax_t>(std::max<std::streamsize>(n, 0));
        }
        if (ok && in.bad()) { error = "reading it failed (the drive taken out?)"; ok = false; }
        if (ok) { out.flush(); if (!out) { error = "writing it failed"; ok = false; } }
    }
    if (ok && fs::file_size(part, ec) != f.size) { error = "it changed while it was copied"; ok = false; }
    const fs::path to = ok ? importTarget(envs, f.path.filename()) : fs::path();
    // An import into an empty library waits for selection. Append mode also preserves a concurrent selection.
    const fs::path selection = rootDir() / "current";
    if (ok && !fs::exists(selection, ec) && scanEnvs().empty()) {
        std::ofstream current(selection, std::ios::app);
        if (!current) { error = "can't save the environment selection"; ok = false; }
    }
    if (ok) { fs::rename(part, to, ec); if (ec) { error = ec.message(); ok = false; } }
    if (!ok) fs::remove(part, ec);
    fs::remove(staging, ec);                            // (only when empty)
    name = ok ? to.filename().u8string() : std::string();
    return ok;
}

// ── Drawing (software, into the overlay's RGBA buffer) ──

constexpr float kPi = 3.14159265f;

uint32_t mix(uint32_t a, uint32_t b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    auto ch = [&](int s) { const float x = (a >> s & 255), y = (b >> s & 255); return static_cast<uint32_t>(x + (y - x) * t + 0.5f) << s; };
    return ch(16) | ch(8) | ch(0);
}

struct Canvas {
    std::vector<uint8_t> px = std::vector<uint8_t>(static_cast<size_t>(W) * H * 4);
    int cx0 = 0, cy0 = 0, cx1 = W, cy1 = H;     // clip rectangle (exclusive max)
    void clip(float x0, float y0, float x1, float y1) {
        cx0 = std::clamp(static_cast<int>(x0), 0, W); cy0 = std::clamp(static_cast<int>(y0), 0, H);
        cx1 = std::clamp(static_cast<int>(std::ceil(x1)), 0, W); cy1 = std::clamp(static_cast<int>(std::ceil(y1)), 0, H);
    }
    void noClip() { cx0 = 0; cy0 = 0; cx1 = W; cy1 = H; }
    void blend(int x, int y, uint32_t rgb, float a) {
        if (x < cx0 || y < cy0 || x >= cx1 || y >= cy1 || a <= 0.002f) return;
        uint8_t* p = &px[(static_cast<size_t>(y) * W + x) * 4];
        if (a >= 0.998f) { p[0] = rgb >> 16; p[1] = rgb >> 8; p[2] = rgb; p[3] = 255; return; }
        const float r = (rgb >> 16 & 255), g = (rgb >> 8 & 255), b = (rgb & 255);
        p[0] = static_cast<uint8_t>(p[0] + (r - p[0]) * a + 0.5f);
        p[1] = static_cast<uint8_t>(p[1] + (g - p[1]) * a + 0.5f);
        p[2] = static_cast<uint8_t>(p[2] + (b - p[2]) * a + 0.5f);
        p[3] = 255;
    }
    // A row of pixels [xa, xb) at y, already inside the clip.
    void span(int xa, int xb, int y, uint32_t rgb, float a) {
        if (xb <= xa) return;
        uint8_t* p = &px[(static_cast<size_t>(y) * W + xa) * 4];
        if (a >= 0.998f) {
            const uint8_t r = rgb >> 16, g = rgb >> 8, b = rgb;
            for (int x = xa; x < xb; ++x, p += 4) { p[0] = r; p[1] = g; p[2] = b; p[3] = 255; }
            return;
        }
        const uint32_t ai = static_cast<uint32_t>(std::clamp(a, 0.0f, 1.0f) * 256.0f), ni = 256 - ai;
        const uint32_t r = (rgb >> 16 & 255) * ai, g = (rgb >> 8 & 255) * ai, b = (rgb & 255) * ai;
        for (int x = xa; x < xb; ++x, p += 4) {
            p[0] = static_cast<uint8_t>((p[0] * ni + r) >> 8); p[1] = static_cast<uint8_t>((p[1] * ni + g) >> 8); p[2] = static_cast<uint8_t>((p[2] * ni + b) >> 8); p[3] = 255;
        }
    }
    void clear(uint32_t rgb) {
        for (size_t i = 0; i < px.size(); i += 4) { px[i] = rgb >> 16; px[i + 1] = rgb >> 8; px[i + 2] = rgb; px[i + 3] = 255; }
    }
    // Coverage of a rounded rectangle at pixel centre (px, py): rt the top corners' radius, rb the bottom ones'.
    static float cover(float px, float py, float x0, float y0, float x1, float y1, float rt, float rb) {
        const float r = py < (y0 + y1) * 0.5f ? rt : rb;
        const float dx = std::max({x0 + r - px, px - (x1 - r), 0.0f}), dy = std::max({y0 + r - py, py - (y1 - r), 0.0f});
        float d;
        if (dx > 0 && dy > 0) d = std::sqrt(dx * dx + dy * dy) - r;
        else {   // straight edges: distance to the nearest side
            d = std::max({x0 - px, px - x1, y0 - py, py - y1});
        }
        return std::clamp(0.5f - d, 0.0f, 1.0f);
    }
    void rect(float x0, float y0, float x1, float y1, float r, uint32_t rgb, float a = 1.0f, float rb = -1) {
        if (rb < 0) rb = r;
        const int ya = std::max(static_cast<int>(std::floor(y0)), cy0), yb = std::min(static_cast<int>(std::ceil(y1)), cy1);
        const int xa = std::max(static_cast<int>(std::floor(x0)), cx0), xb = std::min(static_cast<int>(std::ceil(x1)), cx1);
        const float rmax = std::max(r, rb);
        for (int y = ya; y < yb; ++y) {
            // pixels surely inside skip the distance maths
            const bool innerRow = y >= y0 + 1 && y + 1 <= y1 - 1;
            const bool midRow = y >= y0 + rmax + 1 && y + 1 <= y1 - rmax - 1;
            const float in0 = midRow ? x0 + 1 : x0 + rmax + 1, in1 = midRow ? x1 - 1 : x1 - rmax - 1;
            int sa = xb, sb = xb;   // the solid span [sa, sb)
            if (innerRow) { sa = std::clamp(static_cast<int>(std::ceil(in0)), xa, xb); sb = std::clamp(static_cast<int>(std::floor(in1)), sa, xb); }
            for (int x = xa; x < sa; ++x) blend(x, y, rgb, a * cover(x + 0.5f, y + 0.5f, x0, y0, x1, y1, r, rb));
            span(sa, sb, y, rgb, a);
            for (int x = sb; x < xb; ++x) blend(x, y, rgb, a * cover(x + 0.5f, y + 0.5f, x0, y0, x1, y1, r, rb));
        }
    }
    // An outline `t` thick inside the rounded rectangle's edge.
    void ring(float x0, float y0, float x1, float y1, float r, float t, uint32_t rgb, float a = 1.0f) {
        const int ya = std::max(static_cast<int>(std::floor(y0)), cy0), yb = std::min(static_cast<int>(std::ceil(y1)), cy1);
        const int xa = std::max(static_cast<int>(std::floor(x0)), cx0), xb = std::min(static_cast<int>(std::ceil(x1)), cx1);
        const float ri = std::max(0.0f, r - t);
        for (int y = ya; y < yb; ++y) {
            const bool straightRow = y >= y0 + r + 1 && y + 1 <= y1 - r - 1;     // left / right edges only
            const bool hollowRow = y >= y0 + t + 1 && y + 1 <= y1 - t - 1;
            for (int x = xa; x < xb; ++x) {
                if ((straightRow && x >= x0 + t + 1 && x + 1 <= x1 - t - 1) || (hollowRow && x >= x0 + r + 1 && x + 1 <= x1 - r - 1)) {
                    x = std::max(x, static_cast<int>(straightRow ? x1 - t - 1 : x1 - r - 1) - 1);   // skip the hollow middle
                    continue;
                }
                const float c = cover(x + 0.5f, y + 0.5f, x0, y0, x1, y1, r, r) - cover(x + 0.5f, y + 0.5f, x0 + t, y0 + t, x1 - t, y1 - t, ri, ri);
                blend(x, y, rgb, a * c);
            }
        }
    }
    // Vertical fade of one colour, alpha a0 at y0 to a1 at y1.
    void fade(float x0, float y0, float x1, float y1, uint32_t rgb, float a0, float a1) {
        for (int y = std::max(static_cast<int>(y0), cy0); y < std::min(static_cast<int>(std::ceil(y1)), cy1); ++y) {
            const float t = (y + 0.5f - y0) / std::max(1.0f, y1 - y0), a = a0 + (a1 - a0) * t;
            if (a > 0.002f) span(std::max(static_cast<int>(x0), cx0), std::min(static_cast<int>(std::ceil(x1)), cx1), y, rgb, a);
        }
    }
    // An image already sized to the box (see fit), with rounded corners; dim < 1 darkens it.
    void blit(const Image& img, float x0, float y0, float rt, float rb, float dim = 1.0f) {
        if (img.rgba.empty()) return;
        const float x1 = x0 + img.w, y1 = y0 + img.h, rmax = std::max(rt, rb);
        const int ix0 = static_cast<int>(x0), iy0 = static_cast<int>(y0);
        const uint32_t d256 = static_cast<uint32_t>(std::clamp(dim, 0.0f, 1.0f) * 256.0f);
        for (int y = std::max(iy0, cy0); y < std::min(iy0 + img.h, cy1); ++y) {
            const bool cornerRow = y < y0 + rmax + 1 || y > y1 - rmax - 1;
            const uint8_t* row = &img.rgba[static_cast<size_t>(y - iy0) * img.w * 4];
            uint8_t* dst = &px[(static_cast<size_t>(y) * W) * 4];
            for (int x = std::max(ix0, cx0); x < std::min(ix0 + img.w, cx1); ++x) {
                const uint8_t* s = row + (x - ix0) * 4;
                const float c = cornerRow ? cover(x + 0.5f, y + 0.5f, x0, y0, x1, y1, rt, rb) : 1.0f;
                if (c >= 0.998f) {
                    uint8_t* p = dst + x * 4;
                    p[0] = static_cast<uint8_t>((s[0] * d256) >> 8); p[1] = static_cast<uint8_t>((s[1] * d256) >> 8); p[2] = static_cast<uint8_t>((s[2] * d256) >> 8); p[3] = 255;
                } else {
                    blend(x, y, static_cast<uint32_t>(s[0] * dim) << 16 | static_cast<uint32_t>(s[1] * dim) << 8 | static_cast<uint32_t>(s[2] * dim), c);
                }
            }
        }
    }
    void circle(float cx, float cy, float r, uint32_t rgb, float a = 1.0f) { rect(cx - r, cy - r, cx + r, cy + r, r, rgb, a); }
    // A spinner: an arc `span` radians long whose head is at angle `head`, fading out toward its tail.
    void arc(float cx, float cy, float r, float t, float head, float span, uint32_t rgb, float a = 1.0f) {
        for (int y = static_cast<int>(cy - r - t); y <= static_cast<int>(cy + r + t); ++y)
            for (int x = static_cast<int>(cx - r - t); x <= static_cast<int>(cx + r + t); ++x) {
                const float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d = std::sqrt(dx * dx + dy * dy);
                const float radial = std::clamp(t * 0.5f + 0.5f - std::abs(d - r), 0.0f, 1.0f);
                if (radial <= 0) continue;
                float rel = std::fmod(head - std::atan2(dy, dx), 2 * kPi);
                if (rel < 0) rel += 2 * kPi;
                const float along = rel < span ? 1.0f - rel / span : 0.0f;
                blend(x, y, rgb, a * radial * (0.12f + 0.88f * along));
            }
    }
};

// `img` scaled to w x h, cropped to that aspect ("cover"), bilinear.
Image fit(const Image& img, int w, int h) {
    Image out;
    if (img.rgba.empty() || w <= 0 || h <= 0) return out;
    out.w = w; out.h = h;
    out.rgba.resize(static_cast<size_t>(w) * h * 4);
    const float ba = static_cast<float>(w) / h, ia = static_cast<float>(img.w) / img.h;
    float sx0 = 0, sy0 = 0, sw = static_cast<float>(img.w), sh = static_cast<float>(img.h);
    if (ia > ba) { sw = img.h * ba; sx0 = (img.w - sw) * 0.5f; } else { sh = img.w / ba; sy0 = (img.h - sh) * 0.5f; }
    for (int y = 0; y < h; ++y) {
        const float fy = std::clamp(sy0 + (y + 0.5f) / h * sh - 0.5f, 0.0f, img.h - 1.0f);
        const int y0 = static_cast<int>(fy), y1 = std::min(y0 + 1, img.h - 1);
        const float ty = fy - y0;
        for (int x = 0; x < w; ++x) {
            const float fx = std::clamp(sx0 + (x + 0.5f) / w * sw - 0.5f, 0.0f, img.w - 1.0f);
            const int x0 = static_cast<int>(fx), x1 = std::min(x0 + 1, img.w - 1);
            const float tx = fx - x0;
            for (int c = 0; c < 4; ++c) {
                auto at = [&](int xx, int yy) { return static_cast<float>(img.rgba[(static_cast<size_t>(yy) * img.w + xx) * 4 + c]); };
                const float v = (at(x0, y0) * (1 - tx) + at(x1, y0) * tx) * (1 - ty) + (at(x0, y1) * (1 - tx) + at(x1, y1) * tx) * ty;
                out.rgba[(static_cast<size_t>(y) * w + x) * 4 + c] = static_cast<uint8_t>(v + 0.5f);
            }
        }
    }
    return out;
}

struct Font {
    std::vector<uint8_t> ttf;
    stbtt_fontinfo info{};
    float scale = 1, size = 0;
    int ascent = 0;
    bool ok = false;
    struct Glyph { int w = 0, h = 0, xo = 0, yo = 0; float adv = 0; std::vector<uint8_t> bm; };
    mutable std::map<int, Glyph> glyphs;     // rasterised once
    bool load(const char* path, float px) {
        std::ifstream f(path, std::ios::binary);
        ttf.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (ttf.empty() || !stbtt_InitFont(&info, ttf.data(), 0)) return false;
        size = px;
        scale = stbtt_ScaleForPixelHeight(&info, px);
        int d, g;
        stbtt_GetFontVMetrics(&info, &ascent, &d, &g);
        ascent = static_cast<int>(ascent * scale);
        glyphs.clear();
        return ok = true;
    }
    // Loads the first of `paths` that exists.
    bool load(std::initializer_list<const char*> paths, float px) {
        for (const char* p : paths) if (load(p, px)) return true;
        return false;
    }
    bool load(const std::vector<std::string>& paths, float px) {
        for (const std::string& p : paths) if (load(p.c_str(), px)) return true;
        return false;
    }
    const Glyph& glyph(int c) const {
        auto it = glyphs.find(c);
        if (it != glyphs.end()) return it->second;
        Glyph g;
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&info, c, &adv, &lsb);
        g.adv = adv * scale;
        if (unsigned char* bm = stbtt_GetCodepointBitmap(&info, scale, scale, c, &g.w, &g.h, &g.xo, &g.yo)) {
            g.bm.assign(bm, bm + static_cast<size_t>(g.w) * g.h);
            stbtt_FreeBitmap(bm, nullptr);
        }
        return glyphs.emplace(c, std::move(g)).first->second;
    }
    // UTF-8 decode (enough for names: ASCII, Latin-1, the middle dot, the ellipsis)
    static std::vector<int> codes(const std::string& s) {
        std::vector<int> out;
        for (size_t i = 0; i < s.size();) {
            const unsigned char c = s[i];
            if (c < 0x80) { out.push_back(c); ++i; }
            else if ((c >> 5) == 6 && i + 1 < s.size()) { out.push_back((c & 31) << 6 | (s[i + 1] & 63)); i += 2; }
            else if ((c >> 4) == 14 && i + 2 < s.size()) { out.push_back((c & 15) << 12 | (s[i + 1] & 63) << 6 | (s[i + 2] & 63)); i += 3; }
            else ++i;
        }
        return out;
    }
    float width(const std::vector<int>& cs) const {
        if (!ok) return 0;
        float w = 0;
        for (size_t i = 0; i < cs.size(); ++i) {
            w += glyph(cs[i]).adv;
            if (i + 1 < cs.size()) w += stbtt_GetCodepointKernAdvance(&info, cs[i], cs[i + 1]) * scale;
        }
        return w;
    }
    float width(const std::string& s) const { return width(codes(s)); }
    // Draws `s` with its top at y; cut at maxX with an ellipsis.
    void draw(Canvas& cv, float x, float y, const std::string& s, uint32_t rgb, float maxX = 1e9f, float alpha = 1.0f) const {
        if (!ok) return;
        std::vector<int> cs = codes(s);
        if (x + width(cs) > maxX) {
            const float ell = glyph(0x2026).adv;
            std::vector<int> cut;
            float w = 0;
            for (int c : cs) {
                if (x + w + glyph(c).adv + ell > maxX) break;
                w += glyph(c).adv;
                cut.push_back(c);
            }
            while (!cut.empty() && cut.back() == ' ') cut.pop_back();
            cut.push_back(0x2026);
            cs = cut;
        }
        float pen = x;
        const int base = static_cast<int>(std::lround(y)) + ascent;
        for (size_t i = 0; i < cs.size(); ++i) {
            const Glyph& g = glyph(cs[i]);
            const int gx = static_cast<int>(std::lround(pen)) + g.xo;
            for (int yy = 0; yy < g.h; ++yy)
                for (int xx = 0; xx < g.w; ++xx)
                    if (const uint8_t v = g.bm[static_cast<size_t>(yy) * g.w + xx]) cv.blend(gx + xx, base + g.yo + yy, rgb, alpha * v / 255.0f);
            pen += g.adv;
            if (i + 1 < cs.size()) pen += stbtt_GetCodepointKernAdvance(&info, cs[i], cs[i + 1]) * scale;
        }
    }
    // Vertically centred on cy (on the capital letters).
    void drawMid(Canvas& cv, float x, float cy, const std::string& s, uint32_t rgb, float maxX = 1e9f, float alpha = 1.0f) const {
        draw(cv, x, cy - ascent + size * 0.36f, s, rgb, maxX, alpha);
    }
    // One symbol (a codepoint) with the centre of its ink, the coverage-weighted middle of what it actually draws, exactly
    // on (cx, cy): not its advance box or the font's line, which put symbols like + and - off centre in a button.
    // Placed to the subpixel (drawn with a fractional shift), so it doesn't land up to half a pixel off.
    void drawCentred(Canvas& cv, float cx, float cy, int c, uint32_t rgb, float alpha = 1.0f) const {
        if (!ok) return;
        int w = 0, h = 0, xo = 0, yo = 0;
        unsigned char* bm = stbtt_GetCodepointBitmap(&info, scale, scale, c, &w, &h, &xo, &yo);
        if (!bm) return;
        double sum = 0, sx = 0, sy = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                if (const int v = bm[y * w + x]) { sum += v; sx += v * (x + 0.5); sy += v * (y + 0.5); }
        stbtt_FreeBitmap(bm, nullptr);
        if (sum <= 0) return;
        const float ox = cx - static_cast<float>(xo + sx / sum), oy = cy - static_cast<float>(yo + sy / sum);   // the glyph's origin
        const float ix = std::floor(ox), iy = std::floor(oy);
        bm = stbtt_GetCodepointBitmapSubpixel(&info, scale, scale, ox - ix, oy - iy, c, &w, &h, &xo, &yo);
        if (!bm) return;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                if (const uint8_t v = bm[y * w + x]) cv.blend(static_cast<int>(ix) + xo + x, static_cast<int>(iy) + yo + y, rgb, alpha * v / 255.0f);
        stbtt_FreeBitmap(bm, nullptr);
    }
    // Word wrap to maxW.
    std::vector<std::string> wrap(const std::string& s, float maxW) const {
        std::vector<std::string> lines;
        std::istringstream in(s);
        std::string word, line;
        while (in >> word) {
            const std::string t = line.empty() ? word : line + " " + word;
            if (!line.empty() && width(t) > maxW) { lines.push_back(line); line = word; }
            else line = t;
        }
        if (!line.empty()) lines.push_back(line);
        return lines;
    }
};

// ── The panel ──

// Colours (sRGB): a calm dark theme with one warm accent.
// Neutral greys; the accent is only ever the one primary action (Start Frame Home when it isn't running). What's
// selected or showing is marked in the text colour, not the accent.
// The logo's colours: its near-black tile, its off-white roof, Steam's blue headset; greys between them.
constexpr uint32_t kBg = 0x151515, kSurface = 0x1e1e20, kSurfaceHi = 0x29292c, kSunken = 0x0f0f10, kLine = 0x2e2e32,
                   kText = 0xf7f4ff, kMuted = 0xa09eaa, kFaint = 0x6d6b75, kAccent = 0x1a9fff, kAccentHi = 0x4db4ff, kOnAccent = 0xffffff, kError = 0xd9534f;
constexpr float kR = 5;                 // corner radius: cards, buttons, controls

// What the Debug page shows: Frame Home's stats.json (every 2 s) and report.json (after each load), as lines.
struct DebugInfo {
    std::vector<std::string> now;                       // how it's running
    std::vector<std::string> costly;                    // GPU cost view: the costliest meshes
    std::string home;                                   // the report's summary
    std::vector<std::pair<int, std::string>> problems;  // (level, what), worst first
    bool operator==(const DebugInfo& o) const { return now == o.now && costly == o.costly && home == o.home && problems == o.problems; }
};

DebugInfo readDebugInfo() {
    DebugInfo d;
    char b[256];
    try {
        const tinyjson::Value st = tinyjson::parse(readText(rootDir() / "stats.json"));
        if (st.isObject() && st.has("budgetMs")) {
            const float budget = st["budgetMs"].asFloat();
            if (st.has("gpuMs")) {
                std::snprintf(b, sizeof b, "GPU %.1f ms of %.1f a frame%s", st["gpuMs"].asFloat(), budget, st["gpuMs"].asFloat() > budget * 1.03f ? " (too slow)" : "");
                std::string line = b;
                if (st.has("cpuMs")) {   // (a Frame Home from before the Debug page doesn't say)
                    std::snprintf(b, sizeof b, "  ·  CPU %.1f ms  ·  %.0f frames a second", st["cpuMs"].asFloat(), st["fps"].asFloat());
                    line += b;
                }
                d.now.push_back(line);
            }
            if (st.has("draws")) {
                std::snprintf(b, sizeof b, "%d draws, %.2f M triangles  ·  %d of %d meshes in view  ·  %d x %d per eye (%.0f%%)",
                              static_cast<int>(st["draws"].asFloat()), st["triangles"].asFloat() / 1e6, static_cast<int>(st["drawn"].asFloat()),
                              static_cast<int>(st["meshes"].asFloat()), static_cast<int>(st["width"].asFloat()), static_cast<int>(st["height"].asFloat()),
                              st["scale"].asFloat() * 100);
                d.now.push_back(b);
                static const char* fovNames[4] = {"off", "gentle", "medium", "strong"};
                const int fl = std::clamp(static_cast<int>(st["foveationLevel"].asFloat()), 0, 3);
                std::snprintf(b, sizeof b, "Memory %.0f MB  ·  %d textures still loading  ·  foveation %s%s%s", st["ramMB"].asFloat(),
                              static_cast<int>(st["texturesLoading"].asFloat()), st.has("foveationLevel") ? fovNames[fl] : "?",
                              st["loading"].boolVal ? "  ·  loading an environment" : "", st["dashboard"].boolVal ? "  ·  Steam menu open" : "");
                d.now.push_back(b);
            }
            if (st.has("costly"))
                for (size_t i = 0; i < st["costly"].size(); ++i) {
                    std::snprintf(b, sizeof b, "%6.3f ms  ", st["costly"][i]["ms"].asFloat());
                    d.costly.push_back(b + st["costly"][i]["name"].asString());
                }
        }
    } catch (...) {}
    try {
        const tinyjson::Value r = tinyjson::parse(readText(rootDir() / "report.json"));
        if (r.isObject() && r.has("meshes")) {
            std::snprintf(b, sizeof b, "%s  ·  %d meshes, %.2f M triangles, %d see-through  ·  %.0f MB of textures  ·  loaded in %.1f s",
                          r["format"].asString().c_str(), static_cast<int>(r["meshes"].asFloat()), r["triangles"].asFloat() / 1e6,
                          static_cast<int>(r["seeThrough"].asFloat()), r["textureMB"].asFloat() + r["decodedMB"].asFloat(), r["loadSec"].asFloat());
            d.home = r["name"].asString() + "\n" + b;
            for (size_t i = 0; i < r["problems"].size(); ++i)
                d.problems.push_back({static_cast<int>(r["problems"][i]["level"].asFloat()), r["problems"][i]["what"].asString()});
        }
    } catch (...) {}
    return d;
}

// ── Updates (the Steam Frame only) ──
// Frame Home updates from GitHub. The shared "latest" release carries latest.json, whose "home" is a hash of the
// headset programs (frame-home, frame-switcher, fenv-tool and the compositor layer, worked out by CI). When
// it isn't the hash of what's installed here, the header offers Update Frame Home: that downloads
// FrameHome-installer.zip and runs its install.sh, which puts the new programs in place and restarts Frame Home and
// this panel. Checked a minute after the panel starts, then every 6 hours (30 minutes after a failed check).
#if defined(__linux__) && defined(__aarch64__)
constexpr bool kSelfUpdate = true;
#else
constexpr bool kSelfUpdate = false;   // a PC gets Frame Home from Frame Studio
#endif
constexpr const char* kReleaseUrl = "https://github.com/Toastconcern/FrameStudio/releases/download/latest/";
// Where latest.json and the installer are (FH_UPDATE_URL: another place, ending in "/", for testing an update).
std::string releaseUrl() {
    const char* u = std::getenv("FH_UPDATE_URL");
    return u && *u ? std::string(u) : std::string(kReleaseUrl);
}


struct Updates {
    enum class State { Idle, Available, Updating, Failed };
    std::mutex m;
    State state = State::Idle;
    std::string error;                  // Failed: why (shown once as a toast)
    std::atomic<bool> busy{false};      // a check or the update running
    std::chrono::steady_clock::time_point next = std::chrono::steady_clock::now() + std::chrono::minutes(1);

    State get() { std::lock_guard<std::mutex> l(m); return state; }
    void set(State s, const std::string& e = {}) { std::lock_guard<std::mutex> l(m); state = s; error = e; }
    void checkAgainIn(std::chrono::minutes d) { std::lock_guard<std::mutex> l(m); next = std::chrono::steady_clock::now() + d; }
    bool due() { std::lock_guard<std::mutex> l(m); return std::chrono::steady_clock::now() >= next; }

    // A shell line's output and exit code.
    static std::string sh(const std::string& cmd, int& rc) {
        std::string out;
        rc = -1;
#ifndef _WIN32
        if (FILE* p = popen(cmd.c_str(), "r")) {
            char buf[4096];
            for (size_t n; (n = std::fread(buf, 1, sizeof buf, p)) > 0;) out.append(buf, n);
            const int st = pclose(p);
            rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        }
#endif
        return out;
    }
    // A path for a shell line, quoted so nothing in it is read by the shell (a ' in it closed the quotes before).
    static std::string quoted(const fs::path& p) {
        std::string q = "'";
        for (char c : p.string()) { if (c == '\'') q += "'\\''"; else q += c; }
        return q + "'";
    }
    // curl with an argument list, no shell (names and URLs from GitHub, chosen by whoever made a repo, are never
    // read as commands); https only, redirects too. stdout returned, the exit code in rc (22: an HTTP error).
    static std::string curl(const std::vector<std::string>& args, int& rc) {
        std::vector<std::string> a = {"curl", "-fsSL", "--proto", "=https", "--proto-redir", "=https"};
        a.insert(a.end(), args.begin(), args.end());
        return run(a, rc);
    }
    // A program (looked up on PATH) with an argument list, no shell: its stdout, the exit code in rc (127: not found).
    static std::string run(std::vector<std::string> a, int& rc) {
        std::string out;
        rc = -1;
#ifndef _WIN32
        std::vector<char*> argv;
        for (std::string& x : a) argv.push_back(x.data());
        argv.push_back(nullptr);
        int fd[2];
        if (pipe(fd) != 0) return out;
        const pid_t pid = fork();
        if (pid == 0) {
            dup2(fd[1], 1);
            ::close(fd[0]); ::close(fd[1]);
            if (const int null = ::open("/dev/null", O_RDWR); null >= 0) { dup2(null, 0); dup2(null, 2); }
            execvp(argv[0], argv.data());
            _exit(127);
        }
        ::close(fd[1]);
        if (pid < 0) { ::close(fd[0]); return out; }
        char buf[4096];
        for (ssize_t n; (n = ::read(fd[0], buf, sizeof buf)) != 0;) {
            if (n < 0) { if (errno == EINTR) continue; break; }
            out.append(buf, static_cast<size_t>(n));
        }
        ::close(fd[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
        return out;
    }

    // What's installed, hashed as CI hashes frame/payload.
    static std::string installedHash() {
        int rc = 0;
        // (the pipeline's exit code is the last cut's: a file sha256sum couldn't read would still give a hash)
        std::error_code ec;
        for (const char* f : {"bin/frame-home", "bin/frame-switcher", "bin/fenv-tool", "layer/libframe_home_layer.so", "layer/env_ps.spv"})
            if (!fs::is_regular_file(rootDir() / f, ec)) return {};
        std::string h = sh("cd " + quoted(rootDir()) + " && sha256sum bin/frame-home bin/frame-switcher bin/fenv-tool "
                           "layer/libframe_home_layer.so layer/env_ps.spv | cut -c1-64 | sha256sum | cut -c1-64", rc);
        while (!h.empty() && (h.back() == '\n' || h.back() == '\r')) h.pop_back();
        return rc == 0 && h.size() == 64 ? h : std::string();
    }

    // What GitHub has against what's installed. `why` is set when it couldn't be told.
    struct Check {
        std::string latest, mine, why;
        bool hasInstaller = false;
        bool newer() const { return why.empty() && latest != mine && hasInstaller; }
    };
    static Check checkNow() {
        Check c;
        int rc = 0;
        const std::string json = sh("curl -fsSL --max-time 30 '" + releaseUrl() + "latest.json'", rc);
        try {
            const tinyjson::Value v = tinyjson::parse(json);
            if (v.isObject() && v.has("home")) c.latest = v["home"].asString();
            if (v.isObject() && v.has("files"))
                for (size_t i = 0; i < v["files"].size(); ++i) c.hasInstaller |= v["files"][i].asString() == "FrameHome-installer.zip";
        } catch (...) {}
        c.mine = installedHash();
        if (rc != 0) c.why = "GitHub not reached";
        else if (c.latest.empty()) c.why = "no latest.json in the release";
        else if (c.mine.empty()) c.why = "the installed files weren't found";
        return c;
    }

    // Downloads the installer and runs its install.sh. That stops this panel (SteamVR starts the new one), so it
    // returns only when something failed (the reason) or SteamVR isn't running (""; updated for its next start).
    static std::string installNow() {
        const fs::path dir = rootDir() / ".update";
        const fs::path log = rootDir() / "logs" / "update.log";
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        fs::create_directories(log.parent_path(), ec);
        LOG("updating Frame Home from %s", releaseUrl().c_str());
        int rc = 0;
        // The installer's SHA-256 as the release lists it (latest.json "sha256-FrameHome-installer.zip", as Frame
        // Studio checks its own downloads): a download cut short, damaged, or from a release other than the one
        // latest.json describes is never installed.
        std::string want;
        try {
            const tinyjson::Value v = tinyjson::parse(sh("curl -fsSL --max-time 30 '" + releaseUrl() + "latest.json'", rc));
            if (rc == 0 && v.isObject()) want = v["sha256-FrameHome-installer.zip"].asString();
        } catch (...) {}
        if (rc != 0) return "The update didn't download. Check the headset's Wi-Fi and try again.";
        // (a release that doesn't list it can't be checked: not installed)
        if (want.size() != 64) return "The update can't be checked (the release lists no SHA-256 for it). Try again later.";
        const fs::path zip = dir / "FrameHome-installer.zip";
        sh("curl -fsSL --retry 2 --max-time 1800 -o " + quoted(zip) + " '" + releaseUrl() + "FrameHome-installer.zip' > " + quoted(log) + " 2>&1", rc);
        if (rc != 0) return "The update didn't download. Check the headset's Wi-Fi and try again.";
        {
            std::string got = sh("sha256sum " + quoted(zip) + " | cut -c1-64", rc);
            while (!got.empty() && (got.back() == '\n' || got.back() == '\r')) got.pop_back();
            if (rc != 0 || got != want) {
                LOG("update: the installer's SHA-256 is %s, the release says %s", got.c_str(), want.c_str());
                fs::remove_all(dir, ec);
                return "The update download was damaged or changed while downloading. Try again in a few minutes.";
            }
        }
        sh("unzip -q -o " + quoted(zip) + " -d " + quoted(dir) + " >> " + quoted(log) + " 2>&1", rc);
        fs::remove(zip, ec);                             // (unpacked: not kept on the headset's disk)
        const fs::path script = dir / "FrameHome-installer" / "payload" / "install.sh";
        if (rc != 0 || !fs::exists(script, ec)) return "The update couldn't be unpacked.";
        // The new panel says it's updated: marked only now, so a download or unpack that failed never claims it.
        { std::ofstream(dir / "started") << "1\n"; }
        // Its own session: install.sh stops this panel, and must carry on without it.
        sh("setsid sh " + quoted(script) + " >> " + quoted(log) + " 2>&1", rc);
        fs::remove(dir / "started", ec);                 // still running: install.sh failed, or SteamVR isn't up
        if (rc == 0) return {};
        std::string tail = sh("tail -n 1 " + quoted(log), rc);
        tail = tail.substr(0, tail.find('\n'));
        return "The update failed: " + (tail.empty() ? std::string("see logs/update.log") : tail);
    }

    // Called from the panel's loop: starts a check in the background when one is due.
    void tick() {
        if (!kSelfUpdate || busy || !due()) return;
        const State s = get();
        if (s == State::Available || s == State::Updating) return;
        busy = true;
        std::thread([this] {
            const Check c = checkNow();
            if (!c.why.empty()) {
                LOG("update check: %s", c.why.c_str());
                checkAgainIn(std::chrono::minutes(30));
            } else {
                LOG("update check: installed %.12s, latest %.12s%s", c.mine.c_str(), c.latest.c_str(), c.hasInstaller ? "" : " (no installer in it)");
                if (c.newer()) set(State::Available);
                checkAgainIn(std::chrono::hours(6));
            }
            busy = false;
        }).detach();
    }

    // The header's Update Frame Home.
    // False when it can't start now (a check still running, or nothing to install).
    bool install() {
        if (!kSelfUpdate || busy || get() != State::Available) return false;
        busy = true;
        set(State::Updating);
        std::thread([this] {
            const std::string err = installNow();
            if (err.empty()) { set(State::Idle); checkAgainIn(std::chrono::hours(6)); }
            else set(State::Failed, err);
            busy = false;
        }).detach();
        return true;
    }
};
Updates g_updates;

// ── Environments on GitHub ──
// The .fenv and .fbundle files in GitHub repos: kDefaultSource always, and any added in the panel (saved one owner/repo
// a line in ~/frame-home/sources.txt, # for notes). A repo shares them either way (docs/environment-repos.md):
//   - attached to a release (each release's files; the newest copy of a name wins), or
//   - committed to the repo itself, in any folder (its default branch).
// Each is checked before it's listed: only the end of the file is fetched (a zip keeps its table of contents there),
// and it must hold fenv.json (an environment) or bundle.json (a bundle of them). Its own thumbnail is fetched out of it
// too. A download is checked again whole before it's added.
constexpr const char* kDefaultSource = "Toastconcern/FrameEnvironments";
struct OnlineEnv {
    std::string name, repo, where, url;    // where: the release it's attached to, or the repo folder it's in
    std::string sha256, gitSha;         // GitHub's hash of it: a release file's SHA-256, a repo file's git blob id ("" none)
    uintmax_t treeSize = 0;             // the repo's size of it (a Git LFS file: its pointer's, not the file's)
    uintmax_t size = 0;
    int downloads = 0;
    bool bundle = false, present = false;
    std::string release;                // its own version, read from its fenv.json ("" none given)
    std::string title;                  // its name: the repo's environment.json, else its fenv.json / bundle.json ("": the file name)
    std::string description, author;    // from the repo's environment.json ("" none)
    bool described = false;             // the repo gave its info (environment.json): its picture and words win over the file's
    std::string installedRelease;       // present: the version of the copy in Frame Home
    bool update = false;                // present, and this one is newer: offered as an update
    Image thumb;                        // its own thumb.png (fitted to the row), if it has one
    Image big;                          // ...and larger, for its page: decoded only when its file is bigger than this
    std::shared_ptr<const std::vector<uint8_t>> picture;   // its picture as stored (PNG / JPEG): decoded when its page opens
                                        // (every item's 640x360 picture held decoded was ~0.9 MB each, all the time)
    std::time_t published = 0;          // when its release came out (or environment.json's "date"); 0 not known
    int stars = -1;                     // its repo's GitHub stars; -1 not known
};

// An online item's pictures from its picture file: the row's thumbnail now; the page's big one kept as the file when
// that's smaller than decoded (almost always), else decoded and fitted.
void setOnlinePicture(OnlineEnv& e, const std::vector<uint8_t>& file, const Image& img) {
    e.thumb = fit(img, 192, 108);
    if (file.size() < static_cast<size_t>(640) * 360 * 4) { e.picture = std::make_shared<const std::vector<uint8_t>>(file); e.big = Image(); }
    else { e.big = fit(img, 640, 360); e.picture.reset(); }
}

// "2026-12-10T12:00:00Z" or "2026-12-10" (UTC) -> seconds since 1970; 0 when it isn't one.
std::time_t isoTime(const std::string& s) {
    std::tm t{};
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    const int n = std::sscanf(s.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &se);
    if (n < 3 || y < 2000 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d;
    if (n == 6) { t.tm_hour = h; t.tm_min = mi; t.tm_sec = se; }
#ifdef _WIN32
    return _mkgmtime(&t);
#else
    return timegm(&t);
#endif
}

bool safeRepo(const std::string& r) {   // owner/repo, nothing a shell would read
    const size_t slash = r.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= r.size() || r.find('/', slash + 1) != std::string::npos || r.size() > 140) return false;
    for (char c : r) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '/')) return false;
    return true;
}
bool safeUrl(const std::string& u) {
    if (u.rfind("https://github.com/", 0) != 0 || u.size() > 900) return false;
    for (char c : u) if (c == '\'' || c == '\\' || c == '`' || c == '$' || c == ' ' || static_cast<unsigned char>(c) < 0x20) return false;
    return true;
}
// A file name from GitHub fit to be saved and shown: letters, digits, space . _ - ( ) + only, a .fenv or .fbundle,
// not hidden. (Anything else is left out of the list: a name is whatever the repo's maker chose.)
bool safeEnvFileName(const std::string& n) {
    if (n.empty() || n.size() > 120 || n[0] == '.' || n[0] == '-' || n[0] == ' ') return false;
    for (char c : n)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '.' || c == '_' || c == '-' || c == '(' || c == ')' || c == '+')) return false;
    std::string low = n;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto ends = [&](const char* x) { const size_t k = std::strlen(x); return low.size() > k && low.compare(low.size() - k, k, x) == 0; };
    return ends(".fenv") || ends(".fbundle");
}
// Which repo each environment downloaded from GitHub came from (env-sources.tsv: "file<TAB>owner/repo" a line):
// updates to it are offered only from that repo, so another repo can't replace it by using the same file name.
fs::path envSourcesFile() { return rootDir() / "env-sources.tsv"; }
std::map<std::string, std::string> readEnvSources() {
    std::map<std::string, std::string> m;
    std::ifstream in(envSourcesFile());
    for (std::string l; std::getline(in, l);)
        if (const size_t t = l.find('\t'); t != std::string::npos && t > 0) m[l.substr(0, t)] = l.substr(t + 1);
    return m;
}
void recordEnvSource(const std::string& file, const std::string& repo) {
    if (file.empty() || repo.empty() || file.find_first_of("\t\n") != std::string::npos) return;
    std::map<std::string, std::string> m = readEnvSources();
    m[file] = repo;
    std::string t;
    for (const auto& [f, r] : m) t += f + "\t" + r + "\n";
    const fs::path tmp = envSourcesFile().string() + ".tmp";
    { std::ofstream(tmp, std::ios::binary | std::ios::trunc) << t; }
    std::error_code ec;
    fs::rename(tmp, envSourcesFile(), ec);
}
// owner/repo out of what someone typed or pasted: "https://github.com/owner/repo", "github.com/owner/repo/releases",
// "owner/repo.git", "owner/repo"; "" when it isn't one.
std::string githubRepoOf(std::string l) {
    l.erase(0, l.find_first_not_of(" \t\r\n"));
    l.erase(l.find_last_not_of(" \t\r\n") + 1);
    for (const char* pre : {"https://", "http://", "www."}) if (l.rfind(pre, 0) == 0) l.erase(0, std::strlen(pre));
    std::string low = l;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (low.rfind("github.com/", 0) == 0) l.erase(0, 11);
    else if (low.find('.') != std::string::npos && low.find('.') < low.find('/')) return "";   // another site
    const size_t a = l.find('/');
    if (a == std::string::npos) return "";
    const size_t b = l.find_first_of("/?#", a + 1);
    std::string r = l.substr(0, b);
    if (r.size() > 4 && r.compare(r.size() - 4, 4, ".git") == 0) r.erase(r.size() - 4);
    return safeRepo(r) ? r : "";
}
static bool sameRepo(const std::string& a, const std::string& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
}
// The ones added in the panel, in the order they were added (not the default).
std::vector<std::string> addedSources() {
    std::vector<std::string> out;
    std::istringstream in(readText(rootDir() / "sources.txt"));
    for (std::string l; std::getline(in, l);) {
        if (const size_t h = l.find('#'); h != std::string::npos) l.erase(h);
        const std::string r = githubRepoOf(l);
        if (r.empty() || sameRepo(r, kDefaultSource)) continue;
        if (std::none_of(out.begin(), out.end(), [&](const std::string& o) { return sameRepo(o, r); })) out.push_back(r);
    }
    return out;
}
std::vector<std::string> onlineSources() {
    std::vector<std::string> out{kDefaultSource};
    for (const std::string& r : addedSources()) out.push_back(r);
    return out;
}
bool saveSources(const std::vector<std::string>& added) {
    std::string t = "# GitHub repos Frame Home lists environments from (besides " + std::string(kDefaultSource) + "), one owner/repo a line\n";
    for (const std::string& r : added) t += r + "\n";
    std::error_code ec;
    fs::create_directories(rootDir(), ec);
    const fs::path p = rootDir() / "sources.txt", tmp = rootDir() / "sources.txt.new";
    { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); if (!(f << t)) return false; }
    fs::rename(tmp, p, ec);
    return !ec;
}
// Adds a link typed in the panel. Its owner/repo in `repo`; why not in `error`.
bool addSource(const std::string& link, std::string& repo, std::string& error) {
    repo = githubRepoOf(link);
    if (repo.empty()) { error = "That isn't a GitHub repo link (like github.com/name/repo)"; return false; }
    std::vector<std::string> added = addedSources();
    if (sameRepo(repo, kDefaultSource) || std::any_of(added.begin(), added.end(), [&](const std::string& o) { return sameRepo(o, repo); })) {
        error = repo + " is listed already";
        return false;
    }
    added.push_back(repo);
    if (!saveSources(added)) { error = "Couldn't save the list in " + rootDir().u8string(); return false; }
    return true;
}
bool removeSource(const std::string& repo) {
    std::vector<std::string> added = addedSources();
    added.erase(std::remove_if(added.begin(), added.end(), [&](const std::string& o) { return sameRepo(o, repo); }), added.end());
    return saveSources(added);
}
// A path in a URL: each part percent-encoded (spaces and all), the slashes kept.
std::string urlPath(const std::string& p) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : p) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') out += static_cast<char>(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}
// Bytes [from, to] of a URL (to < 0: the last -to bytes).
std::vector<uint8_t> fetchRange(const std::string& url, long long from, long long to, const fs::path& tmp) {
    std::vector<uint8_t> b;
    const std::string range = to < 0 ? "-" + std::to_string(-to) : std::to_string(from) + "-" + std::to_string(to);
    int rc = 0;
    std::error_code ec;
    fs::create_directories(tmp.parent_path(), ec);
    Updates::curl({"--max-time", "30", "-r", range, "-o", tmp.string(), "--", url}, rc);
    if (rc == 0) {
        std::ifstream f(tmp, std::ios::binary);
        b.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    fs::remove(tmp, ec);
    return b;
}
// A URL's true size (following redirects: a file kept with Git LFS lands on its real bytes), 0 when it can't be had.
uintmax_t remoteSize(const std::string& url) {
    int rc = 0;
    const std::string h = Updates::curl({"--max-time", "20", "-r", "0-0", "-D", "-", "-o", "/dev/null", "--", url}, rc);
    if (rc != 0) return 0;
    uintmax_t size = 0;
    std::istringstream in(h);
    for (std::string l; std::getline(in, l);) {
        std::string low = l;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (low.rfind("content-range:", 0) == 0) {
            const size_t slash = l.rfind('/');
            if (slash != std::string::npos) size = std::strtoull(l.c_str() + slash + 1, nullptr, 10);   // the last hop's
        }
    }
    return size;
}
static uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }
static uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
// Whether the zip at url (size bytes) is a Frame environment or bundle; its thumbnail into thumb when it has one.
bool checkOnline(OnlineEnv& e, const fs::path& tmp) {
    const long long tail = static_cast<long long>(std::min<uintmax_t>(e.size, 256 * 1024));
    const std::vector<uint8_t> t = fetchRange(e.url, 0, -tail, tmp);
    if (t.size() < 22) return false;
    const long long base = static_cast<long long>(e.size) - static_cast<long long>(t.size());   // the tail's offset in the file
    bool manifest = false;
    std::string thumbName;
    struct Member { uint32_t comp = 0, uncomp = 0, local = 0; uint16_t method = 0; };
    std::map<std::string, Member> members;
    for (size_t i = 0; i + 46 <= t.size(); ++i) {
        if (le32(&t[i]) != 0x02014b50u) continue;                            // a central directory entry
        const uint16_t n = le16(&t[i + 28]), x = le16(&t[i + 30]), c = le16(&t[i + 32]);
        if (i + 46 + n > t.size()) break;
        const std::string name(reinterpret_cast<const char*>(&t[i + 46]), n);
        members[name] = {le32(&t[i + 20]), le32(&t[i + 24]), le32(&t[i + 42]), le16(&t[i + 10])};
        if (name == (e.bundle ? "bundle.json" : "fenv.json")) manifest = true;
        i += 45 + n + x + c;
    }
    if (!manifest) return false;
    // A member's bytes (stored or deflated, small ones only): from the tail when it's there, else fetched alone.
    // A member's data inflated: never more than the size the zip gives it (a small zip that unpacks to gigabytes stops there).
    auto unpack = [](const Member& m, const std::vector<uint8_t>& lh, size_t data) {
        std::vector<uint8_t> out;
        if (m.method == 0) out.assign(lh.begin() + data, lh.begin() + data + m.comp);
        else if (m.method == 8) {
            out.resize(m.uncomp);
            const size_t n = tinfl_decompress_mem_to_mem(out.data(), out.size(), &lh[data], m.comp, 0);
            if (n == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED) out.clear(); else out.resize(n);
        }
        return out;
    };
    // (the part of the file already fetched holds it: the member starts inside it)
    auto inTail = [&](const Member& m) { return static_cast<long long>(m.local) >= base && static_cast<size_t>(m.local - base) < t.size(); };
    auto memberBytes = [&](const std::string& n) -> std::vector<uint8_t> {
        std::vector<uint8_t> out;
        if (!members.count(n)) return out;
        const Member m = members[n];
        if (m.comp == 0xffffffffu || m.local == 0xffffffffu || m.comp > (4u << 20) || m.uncomp > (8u << 20)) return out;
        std::vector<uint8_t> lh;
        if (inTail(m)) lh.assign(t.begin() + (m.local - base), t.end());
        else lh = fetchRange(e.url, m.local, static_cast<long long>(m.local) + 30 + 512 + m.comp, tmp);
        if (lh.size() < 30 || le32(lh.data()) != 0x04034b50u) return out;
        const size_t data = 30 + le16(&lh[26]) + le16(&lh[28]);
        if (data + m.comp > lh.size()) return out;
        return unpack(m, lh, data);
    };
    if (!e.bundle) {   // its name and version
        const std::vector<uint8_t> j = memberBytes("fenv.json");
        FenvManifest fm;
        if (!j.empty() && fenvParseManifest(std::string(j.begin(), j.end()), fm)) { e.release = fenvReleaseClean(fm.release); e.title = fm.name.substr(0, 80); }
    } else {
        const std::vector<uint8_t> j = memberBytes("bundle.json");
        FenvBundleManifest bm;
        if (!j.empty() && fenv_bundle_detail::parseManifest(std::string(j.begin(), j.end()), bm)) e.title = bm.name.substr(0, 80);
    }
    // Its picture: a .fenv's thumb.png (fenv.json says so; that name by default), fetched alone and inflated.
    for (const char* tn : {"thumb.png", "thumbnail.png", "thumb.jpg"})
        if (members.count(tn)) { thumbName = tn; break; }
    if (thumbName.empty()) return true;
    const Member m = members[thumbName];
    if (m.comp == 0xffffffffu || m.local == 0xffffffffu || m.comp > (4u << 20) || m.uncomp > (8u << 20)) return true;
    std::vector<uint8_t> lh;
    const long long want = static_cast<long long>(m.local) + 30 + 512 + m.comp;
    if (inTail(m)) lh.assign(t.begin() + (m.local - base), t.end());   // already in the tail
    else lh = fetchRange(e.url, m.local, want, tmp);
    if (lh.size() < 30 || le32(lh.data()) != 0x04034b50u) return true;
    const size_t data = 30 + le16(&lh[26]) + le16(&lh[28]);
    if (data + m.comp > lh.size()) return true;
    const std::vector<uint8_t> png = unpack(m, lh, data);
    const Image img = decodeBytes(png);
    if (!img.rgba.empty()) setOnlinePicture(e, png, img);
    return true;
}
std::vector<OnlineEnv> scanOnline(std::string& error) {
    std::vector<OnlineEnv> out;
    std::error_code ec;
    const fs::path tmpDir = rootDir() / ".cache";
    fs::create_directories(tmpDir, ec);
    const fs::path tmp = tmpDir / "github-part";
    std::set<std::string> have;
    std::map<std::string, std::string> haveRelease;   // file name in envs/ -> its version
    for (const Env& e : scanEnvs()) for (const std::string& f : e.files) { have.insert(f); haveRelease[f] = e.release; }
    const std::map<std::string, std::string> from = readEnvSources();
    auto markPresent = [&](OnlineEnv& e) {
        e.present = have.count(e.name) > 0;
        if (e.present) {
            e.installedRelease = haveRelease[e.name];
            // An update only from where it came from (not known: Frame Home's own repo), never a look-alike elsewhere.
            const auto src = from.find(e.name);
            const bool sameSource = src != from.end() ? sameRepo(src->second, e.repo) : sameRepo(e.repo, kDefaultSource);
            e.update = sameSource && !e.bundle && !e.release.empty() && fenvCompareReleases(e.release, e.installedRelease) > 0;
        }
    };
    int skipped = 0;
    std::map<std::string, int> stars;   // each repo's GitHub stars: how liked its environments are
    for (const std::string& repo : onlineSources()) {
        int rc = 0;
        {
            const std::string info = Updates::curl({"--max-time", "15", "-H", "Accept: application/vnd.github+json", "--",
                                                    "https://api.github.com/repos/" + repo}, rc);
            try { if (rc == 0) { const tinyjson::Value I = tinyjson::parse(info); if (I.has("stargazers_count")) stars[repo] = static_cast<int>(I["stargazers_count"].asInt()); } }
            catch (...) {}
        }
        const std::string json = Updates::curl({"--max-time", "20", "-H", "Accept: application/vnd.github+json", "--",
                                                "https://api.github.com/repos/" + repo + "/releases?per_page=50"}, rc);
        if (rc == 22) { error = "github.com/" + repo + " wasn't found (a repo has to be public)"; continue; }   // (curl -f: an HTTP error)
        if (rc != 0) { error = "Couldn't reach GitHub for " + repo + " (is the headset online?)"; continue; }
        try {
            const tinyjson::Value rel = tinyjson::parse(json);
            for (size_t r = 0; r < rel.size(); ++r) {
                const tinyjson::Value& R = rel[r];
                if (!R.has("assets")) continue;
                const std::string release = R.has("name") && !R["name"].asString().empty() ? R["name"].asString() : R["tag_name"].asString();
                const std::time_t published = isoTime(R.has("published_at") ? R["published_at"].asString() : R["created_at"].asString());
                for (size_t a = 0; a < R["assets"].size(); ++a) {
                    const tinyjson::Value& A = R["assets"][a];
                    OnlineEnv e;
                    e.name = A["name"].asString();
                    if (!safeEnvFileName(e.name)) { ++skipped; continue; }
                    std::string ext = fs::u8path(e.name).extension().string();
                    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (ext != ".fenv" && ext != ".fbundle") continue;
                    e.bundle = ext == ".fbundle";
                    e.url = A["browser_download_url"].asString();
                    e.size = static_cast<uintmax_t>(std::max<int64_t>(0, A["size"].asInt()));
                    e.downloads = static_cast<int>(A["download_count"].asInt());
                    e.repo = repo;
                    e.where = release;
                    if (const std::string d = A.has("digest") ? A["digest"].asString() : ""; d.rfind("sha256:", 0) == 0) e.sha256 = d.substr(7);
                    e.published = published;
                    if (!safeUrl(e.url) || e.size < 64) { ++skipped; continue; }
                    bool dup = false;
                    for (const OnlineEnv& o : out) dup |= o.name == e.name && o.repo == e.repo;
                    if (dup) continue;                                   // (the newest release's copy is listed)
                    if (!checkOnline(e, tmp)) { ++skipped; continue; }   // not an environment: not listed
                    markPresent(e);
                    out.push_back(std::move(e));
                }
            }
        } catch (...) {
            error = "GitHub's answer for " + repo + " didn't read";
        }
        // Its files (docs/environment-repos.md): a folder with an environment.json is one environment as the repo
        // describes it (name, version, description, author, picture, which file); any other .fenv / .fbundle in it
        // is listed with what the file itself says.
        const std::string tree = Updates::curl({"--max-time", "20", "-H", "Accept: application/vnd.github+json", "--",
                                                "https://api.github.com/repos/" + repo + "/git/trees/HEAD?recursive=1"}, rc);
        if (rc != 0) continue;                                               // (an empty repo has no tree)
        try {
            const tinyjson::Value T = tinyjson::parse(tree)["tree"];
            std::set<std::string> blobs;
            std::map<std::string, std::pair<std::string, uintmax_t>> blobIds;   // path -> its git blob id, size
            std::vector<std::string> infos;
            for (size_t i = 0; i < T.size(); ++i) {
                if (T[i]["type"].asString() != "blob") continue;
                const std::string path = T[i]["path"].asString();
                blobs.insert(path);
                blobIds[path] = {T[i]["sha"].asString(), static_cast<uintmax_t>(std::max<int64_t>(0, T[i]["size"].asInt()))};
                if (fs::u8path(path).filename() == "environment.json") infos.push_back(path);
            }
            auto rawUrl = [&](const std::string& path) { return "https://github.com/" + repo + "/raw/HEAD/" + urlPath(path); };
            auto extOf = [](const std::string& n) {
                std::string x = fs::u8path(n).extension().string();
                for (char& c : x) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                return x;
            };
            std::set<std::string> claimed;                                   // files an environment.json speaks for
            auto addFile = [&](const std::string& path, OnlineEnv e) {
                e.name = fs::u8path(path).filename().u8string();
                if (!safeEnvFileName(e.name)) { ++skipped; return; }
                const std::string ext = extOf(e.name);
                e.bundle = ext == ".fbundle";
                if (e.url.empty()) e.url = rawUrl(path);
                if (const auto b = blobIds.find(path); b != blobIds.end()) { e.gitSha = b->second.first; e.treeSize = b->second.second; }
                e.repo = repo;
                if (e.where.empty()) {
                    const std::string folder = fs::u8path(path).parent_path().generic_u8string();
                    e.where = folder.empty() ? "in the repo" : folder;
                }
                e.downloads = -1;                                            // (GitHub doesn't count these)
                if (std::any_of(out.begin(), out.end(), [&](const OnlineEnv& o) { return o.name == e.name && o.repo == e.repo; })) return;
                if (!safeUrl(e.url)) { ++skipped; return; }
                e.size = remoteSize(e.url);                                  // (the tree's size is the LFS pointer's, for one kept in LFS)
                if (e.size < 64) { ++skipped; return; }
                const Image picture = std::move(e.thumb), bigPicture = std::move(e.big);
                auto pictureFile = std::move(e.picture);
                const std::string title = e.title, release = e.release;
                if (!checkOnline(e, tmp)) { ++skipped; return; }             // not an environment: not listed, whatever its info says
                if (!picture.rgba.empty()) { e.thumb = picture; e.big = bigPicture; e.picture = pictureFile; }   // the repo's picture and words over the file's
                if (!title.empty()) e.title = title;
                if (!release.empty()) e.release = release;
                markPresent(e);
                out.push_back(std::move(e));
            };
            for (const std::string& info : infos) {
                if (out.size() >= 400) break;
                const std::string dir = fs::u8path(info).parent_path().generic_u8string(), pre = dir.empty() ? "" : dir + "/";
                int jrc = 0;
                const std::string url = rawUrl(info);
                if (!safeUrl(url)) continue;
                const std::string js = Updates::curl({"--max-time", "15", "--max-filesize", "65536", "--", url}, jrc);
                if (jrc != 0) { LOG("github: %s/%s didn't download", repo.c_str(), info.c_str()); continue; }
                tinyjson::Value J;
                try { J = tinyjson::parse(js); } catch (...) { LOG("github: %s/%s isn't JSON", repo.c_str(), info.c_str()); continue; }
                if (!J.isObject()) continue;
                // A member path of this folder ("x.fenv", "sub/x.png"; never ".." or absolute).
                auto inFolder = [&](const std::string& rel) -> std::string {
                    if (rel.empty() || rel[0] == '/' || rel.find("..") != std::string::npos || rel.find('\\') != std::string::npos) return "";
                    return blobs.count(pre + rel) ? pre + rel : "";
                };
                std::string file = inFolder(J["file"].asString());
                if (file.empty())                                            // none named: the folder's one environment file
                    for (const std::string& b : blobs)
                        if (b.rfind(pre, 0) == 0 && b.find('/', pre.size()) == std::string::npos && (extOf(b) == ".fenv" || extOf(b) == ".fbundle")) { file = b; break; }
                if (file.empty()) { LOG("github: %s/%s names no .fenv in its folder", repo.c_str(), info.c_str()); continue; }
                claimed.insert(file);
                OnlineEnv e;
                e.described = true;
                e.title = J["name"].asString().substr(0, 80);
                e.release = fenvReleaseClean(J["version"].asString());
                e.description = J["description"].asString().substr(0, 400);
                e.author = J["author"].asString().substr(0, 60);
                e.published = isoTime(J["date"].asString());
                e.where = dir.empty() ? "in the repo" : dir;
                std::string pic = inFolder(J["image"].asString());
                for (const char* d : {"preview.jpg", "preview.png", "preview.jpeg", "image.jpg", "image.png", "thumb.png", "thumb.jpg"})
                    if (pic.empty()) pic = inFolder(d);
                if (!pic.empty() && safeUrl(rawUrl(pic))) {
                    const fs::path ip = tmp.parent_path() / "github-picture";
                    int irc = 0;
                    Updates::curl({"--max-time", "20", "--max-filesize", "8388608", "-o", ip.string(), "--", rawUrl(pic)}, irc);
                    std::ifstream f(ip, std::ios::binary);
                    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                    std::error_code ec;
                    fs::remove(ip, ec);
                    int w = 0, h = 0, c = 0;   // (a giant picture isn't decoded: 4096 a side at most)
                    if (irc == 0 && !bytes.empty() && stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &c) && w <= 4096 && h <= 4096) {
                        const Image img = decodeBytes(bytes);
                        if (!img.rgba.empty()) setOnlinePicture(e, bytes, img);
                    }
                }
                addFile(file, std::move(e));
            }
            for (const std::string& path : blobs) {
                if (out.size() >= 400) break;
                const std::string ext = extOf(path);
                if ((ext != ".fenv" && ext != ".fbundle") || claimed.count(path)) continue;
                addFile(path, OnlineEnv());
            }
        } catch (...) {
            error = "GitHub's file list for " + repo + " didn't read";
        }
    }
    if (skipped) LOG("github: %d file(s) left out: not Frame environments", skipped);
    for (OnlineEnv& e : out) if (const auto it = stars.find(e.repo); it != stars.end()) e.stars = it->second;
    return out;
}
// ── A download checked against GitHub's hash ──
// GitHub lists a hash for every file: a release file's SHA-256 ("digest"), a repo file's git blob id (its tree), and
// for a file kept in Git LFS its pointer names the real file's SHA-256. A download that doesn't match isn't added
// (changed or damaged on the way). One GitHub gives no hash for (an old release) is added as before.
bool hexId(const std::string& h, size_t n) { return h.size() == n && h.find_first_not_of("0123456789abcdef") == std::string::npos; }
bool hashOk(const OnlineEnv& e, const fs::path& part, bool& checked, std::string& error) {
    checked = false;
    std::string want, got;
    if (hexId(e.sha256, 64)) {
        want = e.sha256;
        got = filehash::sha256(part);
    } else if (hexId(e.gitSha, 40)) {
        std::error_code ec;
        const uintmax_t size = fs::file_size(part, ec);
        if (!ec && size == e.treeSize) {   // the file itself is in the repo: its git blob id
            want = e.gitSha;
            got = filehash::gitBlob(part);
        } else {                           // in Git LFS: the repo holds a pointer naming the real file's SHA-256 and size
            int rc = 0;
            const std::string ptr = Updates::curl({"--max-time", "20", "--max-filesize", "2048", "-H", "Accept: application/vnd.github.raw", "--",
                                                   "https://api.github.com/repos/" + e.repo + "/git/blobs/" + e.gitSha}, rc);
            const size_t oid = ptr.find("oid sha256:"), sz = ptr.find("\nsize ");
            if (rc == 0 && oid != std::string::npos && hexId(ptr.substr(oid + 11, 64), 64)) {
                want = ptr.substr(oid + 11, 64);
                if (sz != std::string::npos && std::strtoull(ptr.c_str() + sz + 6, nullptr, 10) != size) {
                    error = "it isn't the size GitHub lists (damaged on the way)";
                    return false;
                }
                got = filehash::sha256(part);
            }
        }
    }
    if (want.empty()) { LOG("github: %s: no hash from GitHub to check it against", e.name.c_str()); return true; }
    if (got != want) {
        LOG("github: %s: hash %s, GitHub lists %s: not added", e.name.c_str(), got.c_str(), want.c_str());
        error = "it doesn't match the file GitHub lists (changed or damaged on the way)";
        return false;
    }
    LOG("github: %s: matches GitHub's hash", e.name.c_str());
    checked = true;
    return true;
}

// The largest environment or bundle downloaded (bytes): a bigger one stops instead of filling the disk.
const std::string kMaxDownload = std::to_string(8ull << 30);
// Downloads one, checks it whole (it must open as an environment or a bundle), then adds it like an import.
bool downloadOnline(const OnlineEnv& e, const fs::path& part, std::string& name, std::string& error, bool& hashChecked) {
    hashChecked = false;
    if (e.update) {   // a newer version of one in Frame Home: checked, then put in its place (same name: still chosen, edits kept)
        std::error_code ec;
        fs::create_directories(part.parent_path(), ec);
        int rc = 0;
        Updates::curl({"--retry", "2", "--max-time", "3600", "--max-filesize", kMaxDownload, "-o", part.string(), "--", e.url}, rc);
        if (rc != 0) { error = "the download failed"; fs::remove(part, ec); return false; }
        if (!hashOk(e, part, hashChecked, error)) { fs::remove(part, ec); return false; }
        FenvManifest m;
        if (!fenvReadManifest(part.string(), m)) { error = "it isn't a Frame environment"; fs::remove(part, ec); return false; }
        const fs::path envs = homeos::envs(), staging = envs / ".importing", to = envs / e.name;
        fs::create_directories(staging, ec);
        const fs::path in = staging / (e.name + ".part");
        fs::copy_file(part, in, fs::copy_options::overwrite_existing, ec);
        fs::remove(part, ec);
        if (ec) { error = ec.message(); fs::remove(in, ec); return false; }
        fs::rename(in, to, ec);
        if (ec) { error = ec.message(); fs::remove(in, ec); return false; }
        fs::remove(staging, ec);
        name = e.name;
        recordEnvSource(name, e.repo);
        return true;
    }
    std::error_code ec;
    fs::create_directories(part.parent_path(), ec);
    int rc = 0;
    Updates::curl({"--retry", "2", "--max-time", "3600", "--max-filesize", kMaxDownload, "-o", part.string(), "--", e.url}, rc);
    if (rc != 0) { error = "the download failed"; fs::remove(part, ec); return false; }
    if (!hashOk(e, part, hashChecked, error)) { fs::remove(part, ec); return false; }
    bool real = false;
    if (e.bundle) { fenv_bundle_detail::OpenBundle b; std::string why; real = b.load(part.string(), why); }
    else { FenvManifest m; real = fenvReadManifest(part.string(), m); }
    if (!real) { error = "it isn't a Frame environment"; fs::remove(part, ec); return false; }
    ImportFile f;
    f.path = part.parent_path() / e.name;
    fs::rename(part, f.path, ec);
    if (ec) { error = ec.message(); fs::remove(part, ec); return false; }
    f.name = e.name;
    f.size = fs::file_size(f.path, ec);
    std::atomic<uintmax_t> copied{0};
    const bool ok = importFile(f, copied, name, error);
    fs::remove(f.path, ec);
    if (ok && !e.bundle) recordEnvSource(name, e.repo);
    return ok;
}

struct Panel {
    Canvas cv;
    Font title, head, body, label, small, tiny, glyphFont;
    std::vector<Env> envs;
    std::string current;
    std::string toast;
    bool toastError = false;
    double toastUntil = 0;
    int page = 0;
    static constexpr int kAppsPage = 4, kAppRowId = 200000;
    bool shell = false;
    std::vector<steamlibrary::App> apps;
    PerfSettings perf;
    std::string stats;                  // a line from Frame Home's stats.json
    std::future<std::string> buildHash; // the installed files' hash (Updates::installedHash), for the Settings page's
    std::string buildId;                // last line "Frame Home v0.2 · build 1a2b3c4"; empty: not known
    bool buildHashDone = false;
    DebugSettings dbg;                  // debug.json: the Debug page's views
    DebugInfo info;                     // ...and what it shows of stats.json and report.json
    static constexpr int kShotId = 9200, kDebugOffId = 9201, kDiagSaveId = 9202, kClearCacheId = 400000;
    // Diagnostics > Storage: each environment's unpacked copy in the cache (bytes, by envs index), worked out when the
    // page opens and after a clear (a walk of the cache: not every frame)
    std::vector<uintmax_t> cacheSize;
    void refreshStorage() {
        cacheSize.assign(envs.size(), 0);
        for (size_t i = 0; i < envs.size(); ++i)
            for (const auto& f : envs[i].files)
                if (fs::u8path(f).extension() == ".fenv") cacheSize[i] += cacheBytes(cacheEntriesOf(homeos::envs() / fs::u8path(f)));
    }
    void saveDiagnostics() {
        std::ostringstream o;
        const std::time_t t = std::time(nullptr);
        char when[64];
        std::strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", std::localtime(&t));
        o << "Frame Home " << FRAME_VERSION_BASE << (buildId.empty() ? "" : "  (" + buildId + ")") << "\nSaved " << when << "\n";
        { std::ifstream v("/proc/version"); std::string l; std::getline(v, l); if (!l.empty()) o << "Kernel: " << l << "\n"; }
        const char* states[] = {"running", "not running", "turned off (the layer's crash guard)", "restarting", "SteamVR's own environment", "kept stopping: Aurora shown"};
        o << "Frame Home: " << states[static_cast<int>(home)] << (systemEnvironment ? " (system environment)" : " (SteamVR home app)") << "\n";
        o << "SteamVR environment mode: " << (steamVrMode == 0 ? "Image Reprojection" : "Aurora") << "\n";
        std::error_code ec;
        for (const auto& [what, p] : {std::pair<const char*, fs::path>{"Free space (frame-home)", rootDir()}, {"Free space (cache)", fs::u8path(fenvCacheDir())}})
            if (const fs::space_info sp = fs::space(p, ec); !ec) o << what << ": " << gigabytes(sp.available) << " of " << gigabytes(sp.capacity) << "\n";
        o << "\nChosen: " << (current.empty() ? "(none)" : firstLine(current)) << "\n\nEnvironments (" << envs.size() << "):\n";
        for (size_t i = 0; i < envs.size(); ++i) {
            const Env& e = envs[i];
            o << "  " << e.name << "  [" << e.kind << "]";
            for (const auto& f : e.files) o << "  " << f << " " << gigabytes(fs::file_size(homeos::envs() / fs::u8path(f), ec));
            if (!e.madeWith.empty()) o << "  made with " << e.madeWith;
            if (!e.files.empty()) if (const auto it = problems.find(e.files.front()); it != problems.end()) o << "  PROBLEM (" << it->second.kind << "): " << it->second.why;
            o << "\n";
        }
        std::string error;
        const std::string path = writeDiagnostics(o.str(), error);
        if (path.empty()) { say("Couldn't save diagnostics: " + error, true, 5); return; }
        LOG("diagnostics saved: %s", path.c_str());
        std::printf("%s\n", path.c_str());
        const bool inDownloads = fs::u8path(path).parent_path().filename() == "Downloads";
        say("Saved " + fs::u8path(path).filename().u8string() + (inDownloads ? " in Downloads" : " in ~/frame-home/logs"), false, 6);
    }
    void clearCache(size_t i) {
        if (i >= envs.size()) return;
        const Env& e = envs[i];
        if (e.key == current && (home == Home::Running || home == Home::Restarting)) { say(e.name + " is showing: its unpacked copy is in use"); return; }
        const uintmax_t before = i < cacheSize.size() ? cacheSize[i] : 0;
        std::set<std::string> cleared = readCleared();
        for (const auto& f : e.files) {
            if (fs::u8path(f).extension() != ".fenv") continue;
            removeCacheEntries(cacheEntriesOf(homeos::envs() / fs::u8path(f)));
            cleared.insert(f);
        }
        writeCleared(cleared);
        refreshStorage();
        const uintmax_t after = i < cacheSize.size() ? cacheSize[i] : 0;
        LOG("cleared the unpacked copy of %s (%s)", e.name.c_str(), gigabytes(before > after ? before - after : 0).c_str());
        say("Cleared " + e.name + ": " + gigabytes(before > after ? before - after : 0) + " freed", false, 4);
    }
    // Frame Home (frame-home --system), as the panel's loop sees it; the header's button restarts or starts it.
    enum class Home { Running, Stopped, TurnedOff, Restarting, SteamVR, Failed };   // Failed: kept crashing, Aurora shown
    Home home = Home::Running;
    bool restartAsked = false;          // the button was clicked: the loop restarts or starts it
    bool systemEnvironment = false;
    // SteamVR's own environment, chosen here (issue #5): steamVrAsked -1 none, else SteamVR's environmentMode asked for
    // (1 Aurora, 0 Image Reprojection); steamVrMode: the one SteamVR has now
    int steamVrAsked = -1, steamVrMode = 1;
    static constexpr int kHomeId = 9100, kUpdateId = 9102, kSteamVrId = 9103, kCloseWindowId = 9104, kSteamVrImageId = 9105;
    bool closeWindowAsked = false;
    std::string homeFailedSeen;         // home-failed as last read (Frame Home couldn't show the chosen environment)
    std::map<std::string, Problem> problems;   // environments that didn't work (problem-worlds.tsv), by first file
    bool retryAsked = false;            // a problem environment that's already chosen, picked again: try it again
    // The schedule's last switch: what was showing before it, and when (a scheduled environment that fails goes back)
    std::string schedPrevKey;
    double schedAt = -1e9;
    // A scheduled environment that didn't work: back to the one before it (true when it went back).
    bool scheduleBack(const std::string& failedFile) {
        if (now - schedAt > 300 || schedPrevKey.empty() || firstLine(current) != failedFile) return false;
        for (const Env& v : envs)
            if (v.key == schedPrevKey && setCurrent(v)) {
                current = currentKey();
                LOG("schedule: %s didn't work: back to %s", failedFile.c_str(), v.name.c_str());
                say("The scheduled environment didn't work: back to " + v.name, true, 8);
                schedPrevKey.clear();
                return true;
            }
        return false;
    }
    // Import (page 3): its card on the Environments page, Back, Look Again, and its rows kImportRowId + index.
    static constexpr int kImportCardId = 9300, kImportBackId = 9301, kImportAgainId = 9302, kImportRowId = 100000;
    std::vector<ImportFile> imports;    // what was found
    std::future<std::vector<ImportFile>> importScan;   // looking (off the panel's thread: a USB drive can be slow)
    struct ImportJob {                  // the one being copied (off the panel's thread)
        ImportFile file;
        std::atomic<uintmax_t> copied{0};
        std::atomic<bool> done{false};
        bool ok = false;
        std::string name, error;        // its name in envs/; why it failed
    };
    std::shared_ptr<ImportJob> importing;
    // GitHub (page kGitHubPage): what's listed, the look being made, the one downloading.
    static constexpr int kGitHubPage = 5, kGhRowId = 300000, kGhAgainId = 9303, kGhAddId = 9304, kGhRemoveId = 310000;
    bool wantKeyboard = false;          // "Add a GitHub link" or Search pressed: the main loop opens SteamVR's keyboard
    bool keyboardSearch = false;        // ...for a search (else a link)
    std::string ghQuery;                // the search ("" everything)
    int ghSort = 0;                     // 0 newest, 1 most popular, 2 A to Z
    int ghOpen = -1;                    // the environment whose page is open (index into online; -1 the list)
    uint64_t onlineGen = 0, ghViewGen = ~0ull;   // (ghView's cache: the list it was made from, the search, the order)
    std::vector<size_t> ghViewCache;
    std::string ghViewQuery;
    int ghViewSort = -1;
    size_t ghViewSize = 0;
    uintmax_t ghGot = 0;                // (getButton: the download's size so far, looked at 4 times a second)
    double ghGotAt = -1;
    static constexpr int kGhSearchId = 9305, kGhClearId = 9306, kGhBackId = 9307, kGhSortId = 9320, kGhGetId = 320000;
    std::vector<std::string> sources;   // the repos listed from: kDefaultSource, then the added ones
    std::vector<OnlineEnv> online;
    // The newest version on GitHub of each environment in Frame Home that has a newer one (file name -> version),
    // from the last look (made when the panel starts, and on each Refresh).
    std::map<std::string, std::string> updatesFor() const {
        std::map<std::string, std::string> u;
        for (const OnlineEnv& o : online) if (o.update && (!u.count(o.name) || fenvCompareReleases(o.release, u[o.name]) > 0)) u[o.name] = o.release;
        return u;
    }
    std::string onlineError;
    bool onlineLooked = false;
    std::future<std::pair<std::vector<OnlineEnv>, std::string>> onlineScan;
    struct GhJob { OnlineEnv env; fs::path part; std::atomic<bool> done{false}; bool ok = false, hashChecked = false; std::string name, error; };
    std::shared_ptr<GhJob> ghJob;
    Image logo;                         // the Frame Home logo, sized for the sidebar

    // Layout
    // A desktop app's window: a sidebar (kSide wide) to the left, a title bar (kTop high) over the page.
    static constexpr int kSide = 284, kCX = kSide + 36, kCXR = W - 36;
    // Spacing, the same everywhere: kGapS between things in one group (buttons, chips, list rows), kGapLabel between a
    // label and what it names, kGap between sections and cards.
    static constexpr int kGapS = 8, kGapLabel = 16;
    // Sizes, the same everywhere: every control (buttons, chips, fields, switches, sidebar items) kCtlH tall with
    // kBtnPad each side of its text; simple list rows kListH; content kPad in from a card's edge.
    static constexpr int kCtlH = 48, kBtnPad = 24, kListH = 72, kPad = 28, kThumbSW = 88, kThumbSH = 50;
    static constexpr int kCols = 3, kTop = 112, kGap = 22, kThumbH = 176, kInfoH = 84, kCardH = kThumbH + kInfoH;
    static int cardW() { return (kCXR - kCX - (kCols - 1) * kGap) / kCols; }

    // Clickable things, collected as they're drawn. ids: tabs 9000 + page, settings options row * 100 + option,
    // environment cards kCardId + index, and on a card its delete button (kTrashId), and while it asks "Delete?"
    // its Delete (kDelId) and Cancel (kCancelId) buttons.
    static constexpr int kCardId = 10000, kTrashId = 30000, kDelId = 50000, kCancelId = 70000, kIdSpan = 20000;
    static int cardOf(int id) { return id >= kCardId && id < kCancelId + kIdSpan ? (id - kCardId) % kIdSpan : -1; }
    struct Hot { float x0, y0, x1, y1; int id; };
    std::vector<Hot> hots;
    int hotHover = -1;
    int hotAt(float x, float y) const {
        for (const Hot& h : hots) if (x >= h.x0 && x < h.x1 && y >= h.y0 && y < h.y1) return h.id;
        return -1;
    }
    void addHot(float x0, float y0, float x1, float y1, int id, bool inContent) {
        if (inContent) { y0 = std::max(y0, static_cast<float>(kTop)); y1 = std::min(y1, static_cast<float>(H)); }
        if (y1 > y0) hots.push_back({x0, y0, x1, y1, id});
    }

    // The pointer, pressing, dragging and the scroll of each page (pixels, eased toward target).
    float mx = -1, my = -1;
    bool pointerIn = false, pressed = false, dragging = false;
    float pressX = 0, pressY = 0, dragFrom = 0;
    int pressHot = -1;
    std::vector<std::pair<double, float>> dragTrail;   // (time, y) of the last moves: the fling speed
    struct Scroll { float pos = 0, target = 0, vel = 0, content = 0; double active = -10; };
    // Fling after a drag: speed gain, top speed (px/s) and how fast it slows (1/s; lower coasts further).
    // FH_SCROLL_FLING_GAIN / _MAX / _DECAY override.
    float kFlingGain = 1.0f, kFlingMax = 12000.0f, kFlingDecay = 2.2f;
    Scroll sc[8];
    double nextJobDraw = 0;     // (tick: when a background job's progress is next drawn)
    float viewH() const { return static_cast<float>(H - kTop); }
    float maxScroll(int p) const { return std::max(0.0f, sc[p].content - viewH()); }
    std::vector<float> hoverT;          // per card, 0..1, eased
    std::string confirmKey;             // the card asking "Delete?" (its key; "" none)
    double confirmStart = 0;
    std::string switchingKey;           // the card clicked: a spinner on it until switchUntil
    double switchStart = 0, switchUntil = 0;
    double now = 0;                     // seconds, steady clock
    bool needRedraw = false;            // set by render when what's under the pointer changed

    // ── Small animations ──
    // A value drawn eased toward where it should be: render says where (to), tick moves it there. The first time it's
    // asked for it's already there, so nothing slides in from 0 when a page first shows.
    struct Ease {
        float cur = 0, target = 0;
        bool set = false;
        float to(float t) { target = t; if (!set) { cur = t; set = true; } return cur; }
        bool step(float dt, float rate) {   // true while it moves
            const float d = target - cur;
            if (d == 0) return false;
            if (std::abs(d) < 0.02f) cur = target; else cur += d * (1 - std::exp(-dt * rate));
            return true;
        }
    };
    std::map<int, Ease> segX0, segX1;   // per settings row: the chosen option's pill (screen x of its sides), sliding
    std::map<int, Ease> knobAt;         // per slider row: its knob (percent), gliding to a +/- or a click on the track
    Ease navY;                          // the sidebar's highlight (its top y), sliding between pages
    std::map<int, Ease> hoverE;         // per button id: how hovered (0..1), so hover fades rather than blinks
    // How hovered button `id` is, eased; drawn this frame, so it fades out after the pointer leaves.
    float hv(int id) {
        Ease& e = hoverE[id];
        e.set = true;
        if (hotHover == id) e.target = 1;
        return e.cur;
    }
    // Changing page (or a settings category, a GitHub environment's page, a schedule entry): the new one fades in and
    // rises the last few pixels into place.
    int64_t viewKey = -1;
    double viewAt = -10;
    static constexpr double kViewIn = 0.22;   // seconds
    float viewT() const { return static_cast<float>(std::clamp((now - viewAt) / kViewIn, 0.0, 1.0)); }
    int64_t currentView() const {
        const int sub = page == 1 ? settingsCat : page == kGitHubPage ? ghOpen : page == kSchedulePage ? schedPick : 0;
        return static_cast<int64_t>(page) << 32 | static_cast<uint32_t>(sub + 1);
    }
    // Everything where it's going (a still picture: --render).
    void settle() {
        for (auto* m : {&segX0, &segX1, &knobAt, &hoverE}) for (auto& [k, e] : *m) e.cur = e.target;
        navY.cur = navY.target;
        viewAt = -10;
    }

    static double clockNow() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

    // ── Input ──
    bool onMove(float x, float y) {
        mx = x; my = y; pointerIn = true;
        if (sliderDrag >= 0) { dragSliderTo(x); return true; }
        if (pressed && !dragging && std::abs(y - pressY) > 10 && pressY >= kTop && pressX >= kSide) {   // a drag, not a click
            dragging = true;
            pressHot = -1;
            pressY = y;
            dragFrom = sc[page].pos;
        }
        if (dragging) {
            Scroll& s = sc[page];
            float v = dragFrom - (y - pressY);
            const float m = maxScroll(page);
            if (v < 0) v *= 0.35f; else if (v > m) v = m + (v - m) * 0.35f;   // rubber band past the ends
            s.pos = s.target = v;
            s.vel = 0;
            s.active = now;
            dragTrail.push_back({clockNow(), y});   // the real time of the move (several can arrive in one poll)
            while (dragTrail.size() > 2 && dragTrail.back().first - dragTrail.front().first > 0.1) dragTrail.erase(dragTrail.begin());
            hotHover = -1;
            return true;
        }
        const int h = hotAt(x, y);
        if (h != hotHover) { hotHover = h; return true; }
        return false;
    }
    bool onDown(float x, float y) {
        mx = x; my = y; pointerIn = true;
        pressed = true; dragging = false;
        pressX = x; pressY = y;
        pressHot = hotAt(x, y);
        if (page == 1 && pressHot >= 0 && pressHot % 100 == 2 && pressHot / 100 < kRowCount && sliderRow(pressHot / 100)) {
            sliderDrag = pressHot / 100;   // a slider's track: it follows the pointer (not a scroll)
            sliderBefore = perf;
            sliderSavedAt = now;
            dragSliderTo(x);
            return true;
        }
        dragTrail.assign(1, {clockNow(), y});
        Scroll& s = sc[page];
        if (s.vel != 0) { s.vel = 0; s.target = std::clamp(s.pos, 0.0f, maxScroll(page)); }   // a press catches a fling
        return true;
    }
    // Returns the id clicked (press and release on the same thing, no drag), else -1.
    int onUp(float x, float y) {
        if (sliderDrag >= 0) {   // let go of a slider: where it is now, saved
            dragSliderTo(x);
            if (!(perf == sliderBefore)) saveSettings(sliderBefore);
            sliderDrag = -1;
            pressed = dragging = false;
            pressHot = -1;
            return -1;
        }
        const bool wasDrag = dragging;
        pressed = dragging = false;
        if (wasDrag) {
            Scroll& s = sc[page];
            if (dragTrail.size() >= 2) {
                const auto& a = dragTrail.front();
                const auto& b = dragTrail.back();
                const double dt = b.first - a.first;
                if (dt > 0.008 && clockNow() - b.first < 0.1) s.vel = std::clamp(static_cast<float>(-(b.second - a.second) / dt) * kFlingGain, -kFlingMax, kFlingMax);
            }
            if (std::abs(s.vel) < 60) s.vel = 0;
            s.active = now;
            hotHover = hotAt(x, y);
            return -1;
        }
        const int id = hotAt(x, y);
        const int was = pressHot;
        pressHot = -1;
        if (id < 0 && was < 0) confirmKey.clear();   // a click on nothing: the "Delete?" question goes away
        return id >= 0 && id == was ? id : -1;
    }
    void onLeave() {
        pointerIn = false;
        if (sliderDrag >= 0) { if (!(perf == sliderBefore)) saveSettings(sliderBefore); sliderDrag = -1; }
        if (dragging) { dragging = false; sc[page].active = now; }
        pressed = false;
        pressHot = hotHover = -1;
    }
    void onScroll(float dy) {   // pixels, positive = further down the list
        if (dragging) return;
        Scroll& s = sc[page];
        s.vel = 0;
        s.target = std::clamp(s.target + dy, 0.0f, maxScroll(page));
        s.active = now;
    }

    // Advances the animations by dt; true while anything still moves (another frame wanted).
    bool tick(double dt) {
        bool moving = false;
        const float fdt = static_cast<float>(std::min(dt, 0.1));
        for (int p = 0; p < static_cast<int>(std::size(sc)); ++p) {
            Scroll& s = sc[p];
            const float m = maxScroll(p);
            if (!(dragging && p == page)) {
                if (s.vel != 0) {   // a fling: coast and slow down
                    s.target += s.vel * fdt;
                    s.vel *= std::exp(-fdt * kFlingDecay);
                    if (std::abs(s.vel) < 20) s.vel = 0;
                    if (s.target < 0 || s.target > m) { s.target = std::clamp(s.target, 0.0f, m); s.vel = 0; }
                    s.pos = s.target;
                    moving = true;
                } else if (s.target < 0 || s.target > m) {
                    s.target = std::clamp(s.target, 0.0f, m);
                }
                const float d = s.target - s.pos;
                if (std::abs(d) > 0.25f) { s.pos += d * (1 - std::exp(-fdt * 32.0f)); moving = true; }   // catches up in ~30 ms
                else if (d != 0) { s.pos = s.target; moving = true; }
            }
            if (now - s.active < 1.2) moving = true;    // the scroll bar fades out
        }
        for (auto* m : {&segX0, &segX1}) for (auto& [k, e] : *m) moving |= e.step(fdt, 22.0f);    // ~140 ms
        for (auto& [k, e] : knobAt) moving |= e.step(fdt, sliderDrag == k ? 60.0f : 22.0f);         // (dragged: follows the hand)
        moving |= navY.step(fdt, 22.0f);
        for (auto it = hoverE.begin(); it != hoverE.end();) {
            moving |= it->second.step(fdt, 18.0f);
            if (it->second.cur == 0 && it->second.target == 0) it = hoverE.erase(it); else ++it;
        }
        if (now - viewAt < kViewIn) moving = true;
        hoverT.resize(envs.size(), 0.0f);
        for (size_t i = 0; i < hoverT.size(); ++i) {
            const float want = page == 0 && cardOf(hotHover) == static_cast<int>(i) ? 1.0f : 0.0f, d = want - hoverT[i];
            if (std::abs(d) > 0.01f) { hoverT[i] += d * (1 - std::exp(-fdt * 20.0f)); moving = true; }
            else if (d != 0) { hoverT[i] = want; moving = true; }
        }
        if (!switchingKey.empty()) { moving = true; if (now >= switchUntil) switchingKey.clear(); }
        if (!toast.empty()) { moving = true; if (now >= toastUntil) toast.clear(); }
        if (buildHash.valid()) moving = true;     // the build's hash is being worked out: draw it when it's in
        if (!confirmKey.empty() && now - confirmStart < 0.3) moving = true;   // the question fades in
        // A job in the background (a look on GitHub, a download, an import: minutes, sometimes): what it shows
        // ("Looking", a percentage) is drawn 4 times a second, and once when it ends; not every frame.
        bool jobRunning = false;
        if (onlineScan.valid()) {
            jobRunning = true;
            if (onlineScan.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                auto r = onlineScan.get();
                setOnline(std::move(r.first));
                onlineError = std::move(r.second);
                onlineLooked = true;
                moving = true;
                if (lookAfterScan) { lookAfterScan = false; lookOnline(); }
            }
        }
        if (ghJob) {
            jobRunning = true;
            if (ghJob->done) {
                moving = true;
                const std::shared_ptr<GhJob> j = std::move(ghJob);
                if (!j->ok) say("Couldn't get " + j->env.name + " (" + j->error + ")", true, 5);
                else {
                    if (j->env.update) say("Updated " + j->name + " to v" + j->env.release + (j->hashChecked ? "  ·  matches GitHub" : ""), false, 4);
                    else say((j->env.bundle ? "Got " + j->env.name + ": unpacking its environments" : "Got " + j->name + ". Select it in Environments to apply.") +
                             std::string(j->hashChecked ? "  ·  matches GitHub" : ""), false, 4);
                    for (OnlineEnv& o : online)
                        if (o.name == j->env.name) { o.present = true; o.update = fenvCompareReleases(o.release, j->env.release) > 0; o.installedRelease = j->env.release; }
                }
            }
        }
        if (importScan.valid()) {
            jobRunning = true;
            if (importScan.wait_for(std::chrono::seconds(0)) == std::future_status::ready) { imports = importScan.get(); moving = true; }
        }
        if (importing) {
            jobRunning = true;                  // its progress
            if (importing->done) {
                moving = true;
                const std::shared_ptr<ImportJob> j = std::move(importing);
                if (!j->ok) say("Couldn't import " + j->file.name + " (" + j->error + ")", true, 4);
                else say("Imported " + j->name + (isFenvBundlePath(j->name) ? ": unpacking its environments" : ". Select it in Environments to apply."), false, 4);
                if (j->ok) for (ImportFile& f : imports) if (f.path == j->file.path) f.present = true;
            }
        }
        if (jobRunning && now >= nextJobDraw) { moving = true; nextJobDraw = now + 0.25; }
        return moving;
    }

    void say(const std::string& s, bool error = false, double seconds = 2.5) {
        toast = s; toastError = error; toastUntil = now + seconds;
    }

    // ── Settings ──
    // Rows 0-4 graphics, 5-9 and 10-11 movement, 12-14 the home, 15-19 the Debug page.
    // 22-24: eye height, windows staying in the world, which windows. 28: the home's sound during a game.
    // 29: walls hiding windows. 30: switching the sticks between a 2D game and walking.
    static constexpr int kRowCount = 31;
    static constexpr const char* kRows[kRowCount] = {"Resolution", "Anti-aliasing", "Texture filtering", "Foveated rendering", "Foveation strength",
                                                     "Walking", "Teleport", "Turning", "Snap turn angle", "Walking speed",
                                                     "Comfort vignette", "Seat markers", "Volume", "Animations", "Behind the Steam menu",
                                                     "View", "World layer", "See-through surfaces", "Cut-out surfaces", "Sky", "Frame rate", "Keep cool",
                                                     "Eye height", "Windows stay in the world", "App windows", "Quality", "Texture detail",
                                                     "Smooth shading", "During games", "Walls hide windows (experimental)", "Game controls"};
    static constexpr const char* kHelp[kRowCount] = {
        "Auto keeps every frame on time and sharpens whenever the home is light enough.",
        "Smooths jagged edges. 4x looks best; lower is faster.",
        "Keeps floors and walls sharp at an angle. Higher looks better.",
        "Full detail where you look, coarser toward the edges: frees the GPU for more resolution.",
        "How quickly detail falls off away from where you look.",
        "Left stick: walk smoothly in the direction you push it.",
        "Right stick forward, aim, let go. Instant blinks you there; Slide glides.",
        "Right stick left and right.",
        "How far each snap turn goes.",
        "How fast smooth walking moves you.",
        "Darkens the edges of view while the stick moves or turns you. Helps if smooth walking makes you queasy.",
        "Markers on the seats near you. Hidden, pointing at a seat still finds it.",
        "All of the environment's sound.",
        "Hold still stops the environment's moving parts; animated environments then cost less.",
        "With the menu open the environment is only its backdrop. Half rate leaves the GPU to the menu and its apps.",
        "Wireframe: every triangle edge. Meshes: each in its own colour. GPU cost: green is cheap, red is costly. Overdraw: bright where surfaces pile up.",
        "Where you can walk (green), surfaces and colliders, spawns, seats and gravity zones.",
        "Glass, water, glow and fog. Leave them out to see whether they're what's slow.",
        "Leaves, grass and fences. Leave them out to see whether they're what's slow.",
        "The sky around the environment.",
        "Half draws the environment every other frame and turns it with your head in between, as Meta's home does: each frame gets twice the GPU time.",
        "Above this temperature the edges of view give up a little detail at a time until the headset cools (where you look stays sharp). A hot headset slows its GPU.",
        "How tall you are in the home. Room floor puts the home's floor on SteamVR's floor (the one Room Setup and the Chaperone use). Auto does too, and stands you up only if there's clearly no floor set. A height is set from where your head is, so choose it standing; recentering sets it again.",
        "Floated windows stay where you put them while you walk and turn. Off: they move with you, as in SteamVR.",
        "SteamVR's windows have its footer, docking and resizing. Frame Home's are the older ones drawn by the home. Switching restarts Frame Home.",
        "Sets everything below at once. Battery runs cool and long; Ultra is the sharpest. Change any one after to make your own.",
        "Keeps textures crisp further away. Sharpest can shimmer a little on fine patterns in the distance.",
        "Shades every anti-aliasing sample on its own: no shimmer on shiny or finely detailed surfaces. Costs GPU time; needs anti-aliasing on.",
        "How loud the environment's sound is while a game in a window is playing, so you hear the game over it. Muted pauses it.",
        "Experimental. Walls and furniture in front of a floated window hide that part of it, as if it were really there. Off (the default): windows always show in full.",
        "How the sticks switch between a 2D game and walking you. Look: looking at the game's screen plays it, looking away walks. Click + look: click both sticks while looking at the game to play it; looking away walks. Click: click both sticks to play and again to walk. Off: the sticks walk you and the game gets them too."};
    std::vector<std::string> options(int row) const {
        switch (row) {
            case 0: return {"Auto", "80%", "100%", "120%", "140%", "160%", "180%"};
            case 1: return {"Off", "2x", "4x"};
            case 2: return {"4x", "8x", "16x"};
            case 3: return {"Off", "Fixed", "Eye tracked"};
            case 4: return {"Gentle", "Medium", "Strong"};
            case 5: return {"Off", "Smooth"};
            case 6: return {"Off", "Instant", "Slide"};
            case 7: return {"Snap", "Smooth"};
            case 8: return {"30°", "45°", "90°"};
            case 9: return {"Slow", "Normal", "Fast"};
            case 10: return {"Off", "Gentle", "Strong"};
            case 11: return {"Shown", "Hidden"};
            case 12: return {"Off", "25%", "50%", "75%", "100%"};
            case 13: return {"Play", "Hold still"};
            case 14: return {"Half rate", "Full rate"};
            case 15: return {"Normal", "Wireframe", "Meshes", "GPU cost", "Overdraw"};
            case 16: return {"Hidden", "Shown"};
            case 20: return {"Full", "Half"};
            case 21: return {"Off", "80°", "86°", "90°"};
            case 22: return {"Auto", "Room floor", "1.5 m", "1.65 m", "1.8 m"};
            case 23: return {"On", "Off"};
            case 24: return {"SteamVR", "Frame Home"};
            case 29: return {"On", "Off"};
            case 30: return {"Look", "Click + look", "Click", "Off"};
            case 25: return {"Battery", "Balanced", "High", "Ultra"};
            case 26: return {"Normal", "Sharp", "Sharpest"};
            case 27: return {"Off", "On"};
            default: return {"Shown", "Left out"};
        }
    }
    int selected(int row) const {
        switch (row) {
            case 0: if (perf.autoResolution) return 0;
                return perf.resolution < 0.9f ? 1 : perf.resolution < 1.1f ? 2 : perf.resolution < 1.3f ? 3 : perf.resolution < 1.5f ? 4 : perf.resolution < 1.7f ? 5 : 6;
            case 1: return perf.msaa >= 4 ? 2 : perf.msaa >= 2 ? 1 : 0;
            case 2: return perf.anisotropy >= 16 ? 2 : perf.anisotropy >= 8 ? 1 : 0;
            case 3: return perf.foveation;
            case 4: return perf.foveationLevel - 1;
            case 5: return perf.walk;
            case 6: return perf.teleport;
            case 7: return perf.turn;
            case 8: return perf.snapAngle >= 90 ? 2 : perf.snapAngle >= 45 ? 1 : 0;
            case 9: return perf.moveSpeed < 1.7f ? 0 : perf.moveSpeed < 2.5f ? 1 : 2;
            case 10: return perf.vignette;
            case 11: return perf.seatMarkers ? 0 : 1;
            case 12: return static_cast<int>(std::lround(perf.volume * 4));
            case 13: return perf.animations ? 0 : 1;
            case 14: return perf.menuRate;
            case 15: return dbg.view;
            case 16: return dbg.world;
            case 17: return dbg.hideSeeThrough;
            case 18: return dbg.hideCutout;
            case 20: return perf.frameRate;
            case 21: return perf.tempLimit <= 0 ? 0 : perf.tempLimit <= 82 ? 1 : perf.tempLimit <= 88 ? 2 : 3;
            case 22: return perf.eyeHeight;
            case 23: return perf.worldWindows ? 0 : 1;
            case 29: return perf.hideWindows ? 0 : 1;
            case 30: return perf.gameControls;
            case 24: return perf.appWindows;
            case 25: return perf.presetOf();               // (-1: their own mix, none lit)
            case 26: return perf.textureDetail;
            case 27: return perf.sampleShading;
            default: return dbg.hideSky;
        }
    }
    void choose(int row, int opt) {
        switch (row) {
            case 0: perf.autoResolution = opt == 0; if (opt > 0) perf.resolution = 0.6f + 0.2f * opt; break;
            case 1: perf.msaa = opt == 2 ? 4 : opt == 1 ? 2 : 1; break;
            case 2: perf.anisotropy = opt == 2 ? 16 : opt == 1 ? 8 : 4; break;
            case 3: perf.foveation = opt; break;
            case 4: perf.foveationLevel = opt + 1; break;
            case 5: perf.walk = opt; break;
            case 6: perf.teleport = opt; break;
            case 7: perf.turn = opt; break;
            case 8: perf.snapAngle = opt == 2 ? 90 : opt == 1 ? 45 : 30; break;
            case 9: perf.moveSpeed = opt == 0 ? 1.4f : opt == 1 ? 2.0f : 3.0f; break;
            case 10: perf.vignette = opt; break;
            case 11: perf.seatMarkers = opt == 0 ? 1 : 0; break;
            case 12: perf.volume = opt / 100.0f; break;   // (a slider: opt is the percentage)
            case 13: perf.animations = opt == 0 ? 1 : 0; break;
            case 14: perf.menuRate = opt; break;
            case 15: dbg.view = opt; break;
            case 16: dbg.world = opt; break;
            case 17: dbg.hideSeeThrough = opt; break;
            case 18: dbg.hideCutout = opt; break;
            case 20: perf.frameRate = opt; break;
            case 21: perf.tempLimit = opt == 0 ? 0 : opt == 1 ? 80 : opt == 2 ? 86 : 90; break;
            case 22: perf.eyeHeight = opt; break;
            case 23: perf.worldWindows = opt == 0 ? 1 : 0; break;
            case 29: perf.hideWindows = opt == 0 ? 1 : 0; break;
            case 30: perf.gameControls = opt; break;
            case 24: perf.appWindows = opt; break;
            case 25: perf.applyPreset(opt); break;
            case 26: perf.textureDetail = opt; break;
            case 27: perf.sampleShading = opt; break;
            default: dbg.hideSky = opt; break;
        }
        perf.clamp();
    }
    // Rows set by a slider (any whole percentage, 0-100) instead of buttons: Volume and During games. Its parts' ids:
    // row*100 + 0 the minus button, + 1 plus (5% steps), + 2 the track (press and drag).
    static bool sliderRow(int row) { return row == 12 || row == 28; }
    int percentOf(int row) const { return static_cast<int>(std::lround((row == 12 ? perf.volume : perf.gameVolume) * 100)); }
    void setPercent(int row, int pct) {
        (row == 12 ? perf.volume : perf.gameVolume) = std::clamp(pct, 0, 100) / 100.0f;
        perf.clamp();
    }
    float trackX0[kRowCount] = {}, trackX1[kRowCount] = {};   // each slider's track on screen, as last drawn
    int sliderDrag = -1;                                      // the slider row being dragged (-1 none)
    PerfSettings sliderBefore;                                // (the settings when the drag began)
    double sliderSavedAt = 0;
    void dragSliderTo(float x) {
        const int row = sliderDrag;
        const float t = std::clamp((x - trackX0[row]) / std::max(1.0f, trackX1[row] - trackX0[row]), 0.0f, 1.0f);
        setPercent(row, static_cast<int>(std::lround(t * 100)));
        // saved a few times a second while dragging, so the sound follows your hand
        if (now - sliderSavedAt > 0.25 && !(perf == sliderBefore)) { saveSettings(sliderBefore); sliderBefore = perf; sliderSavedAt = now; }
    }
    static constexpr float kSliderW = 96 + 56 + 12 + 300 + 12 + 56 + 8;   // value, minus, track, plus
    bool dimmed(int row) const {
        return ((row == 4 || row == 21) && perf.foveation == 0) || (row == 8 && perf.turn == 1) || (row == 9 && perf.walk == 0) ||
               (row == 10 && perf.walk == 0 && perf.turn == 0 && perf.teleport != 2) || (row == 27 && perf.msaa <= 1);
    }
    // The segmented control's option widths.
    std::vector<float> segWidths(const std::vector<std::string>& opts) const {
        std::vector<float> w;
        for (const auto& o : opts) w.push_back(std::max(label.width(o) + 36.0f, 84.0f));
        return w;
    }
    // One settings row at content y (screen y = y - scroll); returns its height.
    float settingsRow(int row, float x0, float x1, float y, bool draw) {
        const std::vector<std::string> opts = sliderRow(row) ? std::vector<std::string>{} : options(row);
        const std::vector<float> ws = segWidths(opts);
        float segW = 8;
        for (float w : ws) segW += w;
        if (sliderRow(row)) segW = kSliderW;
        const float textMax = x1 - kPad - segW - kGap - (x0 + kPad);
        const std::vector<std::string> help = small.wrap(kHelp[row], textMax);
        const float h = std::max(96.0f, 30.0f + 30 + help.size() * 26.0f + 18);
        if (!draw) return h;
        const float sy = kTop + y - sc[page].pos;
        if (sy > H || sy + h < kTop) return h;
        const bool dim = dimmed(row);
        body.draw(cv, x0 + kPad, sy + 22, kRows[row], dim ? kMuted : kText, x0 + kPad + textMax);
        for (size_t i = 0; i < help.size(); ++i) small.draw(cv, x0 + kPad, sy + 58 + i * 26.0f, help[i], dim ? kFaint : kMuted);
        const float cy = sy + h * 0.5f, segX = x1 - kPad - segW;
        if (sliderRow(row)) {   // value, minus, track, plus
            const int pct = percentOf(row);
            const std::string v = pct == 0 ? (row == 12 ? "Off" : "Muted") : std::to_string(pct) + "%";
            label.drawMid(cv, segX + 96 - 14 - label.width(v), cy, v, kText);
            float bx = segX + 96;
            auto step = [&](int id, int symbol) {   // (the symbol's ink centred on the button's centre)
                const float hov = hv(id), press = pressed && pressHot == id ? 1.5f : 0.0f;   // (pressed: sinks a little)
                cv.rect(bx + press, cy - kCtlH * 0.5f + press, bx + 56 - press, cy + kCtlH * 0.5f - press, kR, mix(kSunken, kSurfaceHi, hov));
                label.drawCentred(cv, bx + 28, cy, symbol, mix(kMuted, kText, hov));
                addHot(bx, cy - 24, bx + 56, cy + 24, id, true);
            };
            step(row * 100 + 0, 0x2212);   // minus sign
            const float tx0 = bx + 56 + 12 + 14, tx1 = bx + 56 + 12 + 300 - 14;   // (room for the knob at both ends)
            trackX0[row] = tx0;
            trackX1[row] = tx1;
            const float kx = tx0 + (tx1 - tx0) * knobAt[row].to(static_cast<float>(pct)) / 100.0f;   // (glides)
            const float active = std::max(sliderDrag == row ? 1.0f : 0.0f, hv(row * 100 + 2));
            cv.rect(tx0, cy - 4, tx1, cy + 4, 4, kSunken);
            cv.rect(tx0, cy - 4, std::max(tx0 + 8, kx), cy + 4, 4, dim ? 0x3a3a3e : kAccent);
            const float kr = 13 + active;   // (a touch bigger under the pointer)
            cv.rect(kx - kr, cy - kr, kx + kr, cy + kr, kr, mix(0xdcdde0, 0xffffff, active));
            addHot(tx0 - 20, cy - 26, tx1 + 20, cy + 26, row * 100 + 2, true);
            bx += 56 + 12 + 300 + 12;
            step(row * 100 + 1, '+');
            return h;
        }
        // segmented control, right-aligned and centred in the row
        cv.rect(segX, cy - kCtlH * 0.5f, segX + segW, cy + kCtlH * 0.5f, kR, kSunken);
        const int sel = selected(row);
        // The chosen option's pill, where it is now (it slides from the last choice; its sides kept relative to the
        // control, so scrolling doesn't make it trail).
        float selA = 0, selB = 0;
        for (size_t o = 0, xo = 4; o < opts.size(); xo += static_cast<size_t>(ws[o]), ++o)
            if (static_cast<int>(o) == sel) { selA = static_cast<float>(xo); selB = selA + ws[o]; }
        const bool hasSel = sel >= 0 && sel < static_cast<int>(opts.size());
        const float pa = segX + (hasSel ? segX0[row].to(selA) : 0), pb = segX + (hasSel ? segX1[row].to(selB) : 0);
        float x = segX + 4;
        for (size_t o = 0; o < opts.size(); ++o) {   // hover under the pill
            const int id = row * 100 + static_cast<int>(o);
            const float hov = static_cast<int>(o) == sel ? 0.0f : hv(id);
            if (hov > 0) cv.rect(x, cy - kCtlH * 0.5f + 4, x + ws[o], cy + kCtlH * 0.5f - 4, kR - 2, kSurfaceHi, hov);
            x += ws[o];
        }
        if (hasSel) cv.rect(pa, cy - kCtlH * 0.5f + 4, pb, cy + kCtlH * 0.5f - 4, kR - 2, dim ? 0x3a3a3e : kAccent);
        x = segX + 4;
        for (size_t o = 0; o < opts.size(); ++o) {
            const int id = row * 100 + static_cast<int>(o);
            // (the text turns light as much as the pill is over it)
            const float over = std::clamp((std::min(pb, x + ws[o]) - std::max(pa, x)) / ws[o], 0.0f, 1.0f);
            const float hov = static_cast<int>(o) == sel ? 0.0f : hoverE.count(id) ? hoverE[id].cur : 0.0f;
            label.drawMid(cv, x + (ws[o] - label.width(opts[o])) * 0.5f, cy, opts[o], mix(mix(kMuted, kText, hov), kOnAccent, over));
            addHot(x, cy - 24, x + ws[o], cy + 24, id, true);
            x += ws[o];
        }
        return h;
    }
    // A titled group of rows in one rounded card; returns the content y after it.
    float settingsGroup(const char* name, const std::string& sub, const std::vector<int>& rows, float y) {
        const float x0 = kCX, x1 = kCXR;
        const float sy = kTop + y - sc[page].pos;
        head.draw(cv, x0 + 4, sy, name, kText);
        if (!sub.empty()) small.draw(cv, x0 + 4 + head.width(name) + kGapLabel, sy + 8, sub, kFaint, x1);
        y += 34 + kGapLabel;   // (the heading's line, then its card)
        float total = 0;
        for (int r : rows) total += settingsRow(r, x0, x1, 0, false);
        const float cy0 = kTop + y - sc[page].pos;
        cv.rect(x0, cy0, x1, cy0 + total, kR, kSurface);
        float ry = y;
        for (size_t i = 0; i < rows.size(); ++i) {
            if (i) { const float ly = kTop + ry - sc[page].pos; cv.rect(x0 + kPad, ly, x1 - kPad, ly + 1, 0, kLine); }
            ry += settingsRow(rows[i], x0, x1, ry, true);
        }
        return y + total;
    }
    // Settings > the category picked in the sidebar.
    int settingsCat = 0;
    static constexpr int kCatCount = 5;
    static constexpr const char* kCatNames[kCatCount] = {"Movement", "Comfort", "Windows", "Graphics", "Sound & Home"};
    static constexpr const char* kCatSubs[kCatCount] = {"Walking, turning and teleporting", "Height, vignette and seats",
                                                        "SteamVR's floating windows in the home", "Performance and quality",
                                                        "The environment's sound and motion"};
    void renderSettings() {
        float y = 12;
        switch (settingsCat) {
            case 0: {
                y = settingsGroup("Moving around", "Applies right away", {5, 6, 7, 8, 9, 30}, y);
                y += kGapLabel;
                const std::vector<std::string> note = small.wrap("Game controls: how the sticks switch between a 2D game and walking you. With Click + look or Click, click both sticks in at once while looking at the front of the game to play it; a buzz says it switched.", kCXR - kCX - 8);
                for (const auto& l : note) { small.draw(cv, kCX + 4, kTop + y - sc[1].pos, l, kFaint); y += 26; }
                break;
            }
            case 1: y = settingsGroup("Height and view", "Applies right away", {22, 10, 11}, y); break;
            case 2: y = settingsGroup("Floating windows", "Applies right away", {23, 29}, y); break;
            case 3: {
                y = settingsGroup("Preset", stats.empty() ? "Performance and quality" : stats, {25}, y);
                y += 2 * kGap;
                y = settingsGroup("Picture", "", {0, 1, 2, 26, 27}, y);
                y += 2 * kGap;
                y = settingsGroup("Speed and heat", "", {20, 3, 4, 21}, y);
                y += kGapLabel;
                const std::vector<std::string> note = small.wrap("Anti-aliasing, texture filtering, texture detail, smooth shading and turning foveation on or off restart Frame Home (a few seconds).", kCXR - kCX - 8);
                for (const auto& l : note) { small.draw(cv, kCX + 4, kTop + y - sc[1].pos, l, kFaint); y += 26; }
                break;
            }
            default: y = settingsGroup("The environment", "Applies right away", {12, 28, 13, 14}, y); break;
        }
        // At the bottom: which Frame Home this is (the build: the installed files' hash, as updates compare them).
        // (the hash reads every program: worked out once, off the panel's thread; the version alone until then)
        if (!buildHash.valid() && !buildHashDone) buildHash = std::async(std::launch::async, [] { return Updates::installedHash(); });
        if (buildHash.valid() && buildHash.wait_for(std::chrono::seconds(0)) == std::future_status::ready) { buildId = buildHash.get(); buildHashDone = true; }
        const std::string version = std::string("Frame Home v") + FRAME_VERSION_BASE + (buildId.size() >= 7 ? "  ·  build " + buildId.substr(0, 7) : "");
        y += 24;
        small.draw(cv, kCX + 4, kTop + y - sc[1].pos, version, kFaint);
        y += 26;
        sc[1].content = y + 40;
    }

    // ── Debug ──
    // A titled card of text lines (colour, text), wrapped; returns the content y after it.
    float infoCard(const char* name, const std::string& sub, const std::vector<std::pair<uint32_t, std::string>>& lines, float y) {
        const float x0 = kCX, x1 = kCXR, tx0 = x0 + kPad, tx1 = x1 - kPad;
        const float sy = kTop + y - sc[page].pos;
        head.draw(cv, x0 + 4, sy, name, kText);
        if (!sub.empty()) small.draw(cv, x0 + 4 + head.width(name) + 16, sy + 8, sub, kFaint, x1);
        y += 50;
        std::vector<std::pair<uint32_t, std::string>> wrapped;
        for (const auto& l : lines)
            for (const auto& w : small.wrap(l.second, tx1 - tx0)) wrapped.push_back({l.first, w});
        const float h = 24 + wrapped.size() * 30.0f + 14;
        const float cy0 = kTop + y - sc[page].pos;
        cv.rect(x0, cy0, x1, cy0 + h, kR, kSurface);
        for (size_t i = 0; i < wrapped.size(); ++i) small.draw(cv, tx0, cy0 + 22 + i * 30.0f, wrapped[i].second, wrapped[i].first, tx1);
        return y + h;
    }
    // A neutral button at content y (left x0); shown dimmed and not clickable when !enabled. Returns its width.
    float button(float x0, float y, const char* text, int id, bool enabled) {
        const float sy = kTop + y - sc[page].pos, bw = label.width(text) + 2 * kBtnPad;
        const float hov = enabled ? hv(id) : 0.0f;
        cv.rect(x0, sy, x0 + bw, sy + kCtlH, kR, !enabled ? kSurface : mix(kSurfaceHi, 0x34363b, hov));
        label.drawMid(cv, x0 + kBtnPad, sy + kCtlH * 0.5f, text, enabled ? kText : kFaint);
        if (enabled) addHot(x0, sy, x0 + bw, sy + kCtlH, id, true);
        return bw;
    }
    // Storage: each environment's unpacked copy, its size and a Clear button. Returns the content y after it.
    float storageGroup(float y) {
        if (cacheSize.size() != envs.size()) refreshStorage();
        const float x0 = kCX, x1 = kCXR;
        uintmax_t total = 0;
        for (uintmax_t b : cacheSize) total += b;
        const float hy = kTop + y - sc[page].pos;
        head.draw(cv, x0 + 4, hy, "Storage", kText);
        small.draw(cv, x0 + 4 + head.width("Storage") + kGapLabel, hy + 8, "Unpacked environments: " + gigabytes(total), kFaint, x1);
        y += 34 + kGapLabel;
        std::vector<size_t> rows;
        for (size_t i = 0; i < envs.size(); ++i)
            if (std::any_of(envs[i].files.begin(), envs[i].files.end(), [](const std::string& f) { return fs::u8path(f).extension() == ".fenv"; })) rows.push_back(i);
        const float rowH = kListH, cy0 = kTop + y - sc[page].pos;
        cv.rect(x0, cy0, x1, cy0 + std::max<size_t>(rows.size(), 1) * rowH, kR, kSurface);
        if (rows.empty()) small.drawMid(cv, x0 + kPad, cy0 + rowH * 0.5f, "No .fenv environments installed.", kFaint);
        for (size_t r = 0; r < rows.size(); ++r) {
            const size_t i = rows[r];
            const float ry = y + r * rowH, sy = kTop + ry - sc[page].pos, cy = sy + rowH * 0.5f;
            if (r) cv.rect(x0 + kPad, sy, x1 - kPad, sy + 1, 0, kLine);
            const bool inUse = envs[i].key == current && (home == Home::Running || home == Home::Restarting);
            const uintmax_t b = cacheSize[i];
            const char* text = inUse ? "In Use" : "Clear";
            const float bw = label.width(text) + 2 * kBtnPad;
            body.drawMid(cv, x0 + kPad, cy - 12, envs[i].name, kText, x1 - kPad - bw - 200);
            small.drawMid(cv, x0 + kPad, cy + 16, b ? gigabytes(b) + " unpacked" : "Not unpacked (unpacks when chosen)", kMuted, x1 - kPad - bw - 20);
            button(x1 - kPad - bw, ry + (rowH - kCtlH) * 0.5f, text, kClearCacheId + static_cast<int>(i), b > 0 && !inUse);
        }
        y += std::max<size_t>(rows.size(), 1) * rowH + 14;
        for (const auto& l : small.wrap("Clearing frees an environment's unpacked copy. It's unpacked again, which takes a few seconds, the next time it's chosen.", x1 - x0 - 8)) {
            small.draw(cv, x0 + 4, kTop + y - sc[page].pos, l, kFaint);
            y += 26;
        }
        return y;
    }
    void renderDebug() {
        float y = 12;
        y = settingsGroup("Views", "Applies right away; off again when Frame Home restarts", {15, 16}, y);
        y += 2 * kGap;
        y = settingsGroup("Leave out", "To find the part of an environment that's slow", {17, 18, 19}, y);
        y += 2 * kGap;
        {
            std::vector<std::pair<uint32_t, std::string>> l;
            for (const auto& n : info.now) l.push_back({kMuted, n});
            if (l.empty()) l.push_back({kFaint, "Frame Home hasn't reported yet."});
            y = infoCard("Now", "Every 2 seconds", l, y);
        }
        if (dbg.view == 3) {
            y += 2 * kGap;
            std::vector<std::pair<uint32_t, std::string>> l;
            for (const auto& c : info.costly) l.push_back({kMuted, c});
            if (l.empty()) l.push_back({kFaint, "Measuring…"});
            y = infoCard("Costliest meshes", "GPU time each, both eyes", l, y);
        }
        y += 2 * kGap;
        {
            std::vector<std::pair<uint32_t, std::string>> l;
            if (info.home.empty()) l.push_back({kFaint, "No report yet: it's written when an environment loads."});
            else {
                const size_t nl = info.home.find('\n');
                l.push_back({kText, info.home.substr(0, nl)});
                if (nl != std::string::npos) l.push_back({kMuted, info.home.substr(nl + 1)});
                if (info.problems.empty()) l.push_back({kMuted, "Nothing wrong found."});
                for (const auto& pr : info.problems)
                    l.push_back({pr.first >= 2 ? kError : pr.first == 1 ? kText : kMuted, std::string(pr.first >= 2 ? "Broken: " : pr.first == 1 ? "" : "Note: ") + pr.second});
            }
            y = infoCard("This environment", "Its report (logs/report.txt on the headset)", l, y);
        }
        y += 2 * kGap;
        y = storageGroup(y);
        y += 28;
        float x = kCX;
        x += button(x, y, "Save Diagnostics", kDiagSaveId, true) + 16;
        x += button(x, y, "Save a Picture", kShotId, true) + 16;
        button(x, y, "Turn Debug Views Off", kDebugOffId, dbg.any());
        y += 48 + 14;
        for (const auto& l : small.wrap("Save Diagnostics puts Frame Home's logs, reports and settings in one zip in ~/Downloads, to attach to a GitHub issue. "
                                        "Pictures go to ~/frame-home/logs on the headset. GPU cost times every draw, which makes the GPU a little slower while it's on.", kCXR - kCX - 8)) {
            small.draw(cv, kCX + 4, kTop + y - sc[page].pos, l, kFaint);
            y += 26;
        }
        sc[2].content = y + 40;
    }

    // ── Environments ──
    float environmentTop() const { return systemEnvironment ? 72.0f : 8.0f; }
    float envContent() const {   // (the cards, and the Import card after them)
        const int rows = (static_cast<int>(envs.size()) + 1 + kCols - 1) / kCols;
        return environmentTop() + rows * (kCardH + kGap) - kGap + 40;
    }
    void card(size_t i) {
        Env& e = envs[i];
        const int cw = cardW();
        const float x0 = static_cast<float>(kCX + (i % kCols) * (cw + kGap));
        const float y0 = kTop + environmentTop() + static_cast<float>(i / kCols) * (kCardH + kGap) - sc[0].pos;
        const float x1 = x0 + cw, y1 = y0 + kCardH, imgB = y0 + kThumbH;
        if (y0 > H + 4 || y1 < kTop - 4) return;
        const bool cur = e.key == current && home != Home::SteamVR, switching = e.key == switchingKey;
        const float hv = i < hoverT.size() ? hoverT[i] : 0.0f;
        const bool pressing = pressed && pressHot == 10000 + static_cast<int>(i);
        cv.rect(x0, y0, x1, y1, kR, mix(kSurface, kSurfaceHi, hv));
        if (!e.thumb.rgba.empty()) {
            if (e.fitted.w != cw || e.fitted.h != kThumbH) e.fitted = fit(e.thumb, cw, kThumbH);
            cv.blit(e.fitted, x0, y0, kR, 0, pressing ? 0.85f : 1.0f);
        } else {   // no picture yet: a plain panel with the name's first letter
            cv.rect(x0, y0, x1, imgB, kR, kSunken, 1.0f, 0);
            const std::vector<int> cs = Font::codes(e.name);
            std::string letter = cs.empty() ? "?" : std::string(1, static_cast<char>(cs[0] < 0x80 ? std::toupper(cs[0]) : '?'));
            glyphFont.draw(cv, (x0 + x1) * 0.5f - glyphFont.width(letter) * 0.5f, (y0 + imgB) * 0.5f - glyphFont.size * 0.5f, letter, kFaint);
        }
        const auto prob = e.files.empty() ? problems.end() : problems.find(e.files.front());
        const bool problem = prob != problems.end();
        float ly = y0 + 14;
        const auto tag = [&](const std::string& text, uint32_t fill, uint32_t ink, float alpha) {   // top left of the picture
            const float lx = x0 + 14, h = 34;
            cv.rect(lx, ly, lx + small.width(text) + 24, ly + h, 6, fill, alpha);
            small.drawMid(cv, lx + 12, ly + h * 0.5f, text, ink, x1 - 14);
            ly += h + 6;
        };
        if (problem) tag(prob->second.kind == "crash" ? "Problem: stopped Frame Home" : "Problem: couldn't load", kError, 0xffffff, 0.95f);
        if (!e.madeWith.empty()) {   // what version made it
            if (e.tooNew) tag("Needs a newer Frame Home", kError, 0xffffff, 0.95f);
            const std::string made = e.madeWith == "?" ? "Made with an unknown version" : "Made with " + e.madeWith;
            tag(e.release.empty() ? made : "v" + e.release + "  \u00b7  " + made, 0x0c0d0e, kText, 0.78f);
            if (!e.files.empty()) {
                const auto u = updatesFor();
                if (const auto it = u.find(e.files.front()); it != u.end()) tag("Update: v" + it->second + " on GitHub", kAccent, 0xffffff, 0.95f);
            }
        }
        if (switching) {   // switching: darken the picture, spin
            cv.rect(x0, y0, x1, imgB, kR, 0x000000, 0.55f, 0);
            cv.arc((x0 + x1) * 0.5f, (y0 + imgB) * 0.5f, 22, 4, static_cast<float>((now - switchStart) * 2 * kPi), 4.2f, kText);
        }
        body.draw(cv, x0 + 20, imgB + 14, e.name, kText, x1 - 18);
        if (switching) small.draw(cv, x0 + 20, imgB + 50, "Switching…", kText, x1 - 18);
        else if (problem) small.draw(cv, x0 + 20, imgB + 50, "Select it to try again", kError, x1 - 18);
        else if (cur) small.draw(cv, x0 + 20, imgB + 50, "Showing now", kText, x1 - 18);
        else small.draw(cv, x0 + 20, imgB + 50, e.kind, kMuted, x1 - 18);
        const int ii = static_cast<int>(i);
        if (!confirmKey.empty() && e.key == confirmKey) {   // "Delete <name>?" over the card, Delete / Cancel
            const float a = static_cast<float>(std::clamp((now - confirmStart) / 0.15, 0.0, 1.0));
            cv.rect(x0, y0, x1, y1, kR, kSurface, a);
            const float tx0 = x0 + 24, tx1 = x1 - 24;
            const std::vector<std::string> q = body.wrap("Delete " + e.name + "?", tx1 - tx0);
            float ty = y0 + 30;
            for (size_t l = 0; l < q.size() && l < 2; ++l, ty += 34) body.draw(cv, tx0, ty, q[l], kText, tx1, a);
            std::string what = e.files.size() > 1 ? "Removes both files of the pair from the headset." : "This removes it from the headset.";
            if (cur) what += " Another environment will show instead.";
            for (const auto& l : small.wrap(what, tx1 - tx0)) { small.draw(cv, tx0, ty + 6, l, kMuted, tx1, a); ty += 26; }
            const float by1 = y1 - 22, by0 = by1 - 54, mid = (x0 + x1) * 0.5f;
            const bool hc = hotHover == kCancelId + ii, hd = hotHover == kDelId + ii;
            cv.rect(tx0, by0, mid - 6, by1, kR, hc ? 0x34363b : kSurfaceHi, a);
            label.drawMid(cv, (tx0 + mid - 6) * 0.5f - label.width("Cancel") * 0.5f, (by0 + by1) * 0.5f, "Cancel", kText, 1e9f, a);
            cv.rect(mid + 6, by0, tx1, by1, kR, hd ? 0xe46a66 : kError, a);
            label.drawMid(cv, (mid + 6 + tx1) * 0.5f - label.width("Delete") * 0.5f, (by0 + by1) * 0.5f, "Delete", 0xffffff, 1e9f, a);
            addHot(tx0, by0, mid - 6, by1, kCancelId + ii, true);
            addHot(mid + 6, by0, tx1, by1, kDelId + ii, true);
            cv.ring(x0, y0, x1, y1, kR, 2, kError, a);
        } else {
            if (cur) cv.ring(x0 - 3, y0 - 3, x1 + 3, y1 + 3, kR + 3, 2, kText);
            else if (hv > 0.01f) cv.ring(x0, y0, x1, y1, kR, 1, 0x5c5e63, hv);
            else cv.ring(x0, y0, x1, y1, kR, 1, kLine);
            if (hv > 0.01f && !switching) {   // the delete button, top right of the picture, while pointed at
                const float bx = x1 - 34, by = y0 + 34;
                const bool ht = hotHover == kTrashId + ii;
                cv.rect(bx - 22, by - 22, bx + 22, by + 22, kR, ht ? kError : 0x0c0d0e, (ht ? 1.0f : 0.7f) * hv);
                const uint32_t ic = 0xffffff;
                const float ia = (ht ? 1.0f : 0.85f) * hv;
                cv.rect(bx - 3, by - 12, bx + 3, by - 9, 1, ic, ia);           // handle
                cv.rect(bx - 10, by - 9, bx + 10, by - 6.5f, 1, ic, ia);       // lid
                cv.rect(bx - 7.5f, by - 4.5f, bx + 7.5f, by + 11, 2.5f, ic, ia);   // can
                for (float sx : {-3.5f, 0.0f, 3.5f})                           // its ribs
                    cv.rect(bx + sx - 0.8f, by - 2, bx + sx + 0.8f, by + 8.5f, 0, ht ? kError : 0x2c2e33, ia);
                addHot(bx - 26, by - 26, bx + 26, by + 26, kTrashId + ii, true);
            }
        }
        addHot(x0, y0, x1, y1, kCardId + ii, true);
    }
    void renderEnvs() {
        sc[0].content = envContent();
        if (systemEnvironment) {   // SteamVR's own two: Frame Home comes back with the header's button or any card
            const float bw = button(kCX, 8, "Use SteamVR Aurora", kSteamVrId, !(home == Home::SteamVR && steamVrMode == 1));
            button(kCX + bw + 12, 8, "Use Image Reprojection", kSteamVrImageId, !(home == Home::SteamVR && steamVrMode == 0));
        }
        for (size_t i = 0; i < envs.size(); ++i) card(i);
        importCard(envs.size());
        if (envs.empty()) {   // under the Import card
            const float cy = kTop + environmentTop() + kCardH + 110;
            const std::string a = "No environments yet", b = "Import one, or send one from Frame Studio: Headset > Install on Steam Frame.";
            head.draw(cv, (kCX + kCXR - head.width(a)) * 0.5f, cy - 40, a, kText);
            small.draw(cv, (kCX + kCXR - small.width(b)) * 0.5f, cy + 8, b, kMuted);
        }
    }
    // The card after the environments: Import (opens the Import page).
    void importCard(size_t slot) {
        const int cw = cardW();
        const float x0 = static_cast<float>(kCX + (slot % kCols) * (cw + kGap));
        const float y0 = kTop + environmentTop() + static_cast<float>(slot / kCols) * (kCardH + kGap) - sc[0].pos;
        const float x1 = x0 + cw, y1 = y0 + kCardH, imgB = y0 + kThumbH;
        if (y0 > H + 4 || y1 < kTop - 4) return;
        const bool hov = hotHover == kImportCardId;
        cv.rect(x0, y0, x1, y1, kR, hov ? kSurfaceHi : kSurface);
        const float cx = (x0 + x1) * 0.5f, cy = (y0 + imgB) * 0.5f;   // a plus
        cv.rect(cx - 26, cy - 3, cx + 26, cy + 3, 2, hov ? kText : kMuted);
        cv.rect(cx - 3, cy - 26, cx + 3, cy + 26, 2, hov ? kText : kMuted);
        body.draw(cv, x0 + 20, imgB + 14, "Import", kText, x1 - 18);
        small.draw(cv, x0 + 20, imgB + 50, "From Downloads or a USB drive", kMuted, x1 - 18);
        cv.ring(x0, y0, x1, y1, kR, 1, hov ? 0x5c5e63 : kLine);
        addHot(x0, y0, x1, y1, kImportCardId, true);
    }

    // ── Import ──
    static std::string sizeText(uintmax_t bytes) {
        char b[32];
        if (bytes >= (1ull << 30)) std::snprintf(b, sizeof b, "%.1f GB", static_cast<double>(bytes) / (1ull << 30));
        else if (bytes >= (1ull << 20)) std::snprintf(b, sizeof b, "%.0f MB", static_cast<double>(bytes) / (1ull << 20));
        else std::snprintf(b, sizeof b, "%.0f KB", std::max(1.0, static_cast<double>(bytes) / 1024));
        return b;
    }
    void openImport() {
        page = 3;
        hotHover = -1;
        sc[3] = Scroll();
        sc[3].active = now - 10;
        lookForImports();
    }
    void lookForImports() { if (!importScan.valid()) importScan = std::async(std::launch::async, scanImports); }
    void startImport(size_t i) {
        if (i >= imports.size()) return;
        const ImportFile& f = imports[i];
        if (importing) { say("Still importing " + importing->file.name); return; }
        if (f.present) { say(f.name + " is in Frame Home already"); return; }
        // (its copy in Frame Home, then unpacked: about as big again)
        if (std::string why; !roomFor(homeos::envs(), f.size * 2, why)) { say(why, true, 6); return; }
        auto job = std::make_shared<ImportJob>();
        job->file = f;
        std::thread([job] { job->ok = importFile(job->file, job->copied, job->name, job->error); job->done = true; }).detach();
        importing = job;
    }
    void renderImport() {
        const float x0 = kCX, x1 = kCXR;
        float y = 12;
        const float bw = button(x0, y, "Back", kImportBackId, true);
        head.drawMid(cv, x0 + bw + 24, kTop + y + 24 - sc[3].pos, "Import an environment", kText);
        const char* again = importScan.valid() ? "Looking\u2026" : "Look Again";
        button(x1 - label.width(again) - 40, y, again, kImportAgainId, !importScan.valid());
        y += 48 + 22;
        small.draw(cv, x0 + 4, kTop + y - sc[3].pos, "Frame environments (.fenv, .fbundle) and home APKs in Downloads, on the desktop and on USB drives.", kFaint, x1);
        y += 46;
        if (imports.empty()) {
            const float cy0 = kTop + y - sc[3].pos;
            cv.rect(x0, cy0, x1, cy0 + 116, kR, kSurface);
            body.draw(cv, x0 + kPad, cy0 + 22, importScan.valid() ? "Looking\u2026" : "Nothing to import", kText, x1 - kPad);
            if (!importScan.valid())
                small.draw(cv, x0 + kPad, cy0 + 64, "Put one in Downloads or on a USB drive, then Look Again.", kMuted, x1 - kPad);
            sc[3].content = y + 116 + 40;
            return;
        }
        constexpr float kRowH = 96;
        const float cy0 = kTop + y - sc[3].pos;
        cv.rect(x0, cy0, x1, cy0 + kRowH * imports.size(), kR, kSurface);
        for (size_t i = 0; i < imports.size(); ++i) {
            const ImportFile& f = imports[i];
            const float ry = kTop + y + kRowH * i - sc[3].pos;
            if (ry > H || ry + kRowH < kTop) continue;
            const int id = kImportRowId + static_cast<int>(i);
            const bool busy = importing && importing->file.path == f.path, hov = hotHover == id && !f.present && !importing;
            if (i) cv.rect(x0 + kPad, ry, x1 - kPad, ry + 1, 0, kLine);
            if (hov) cv.rect(x0 + 4, ry + 4, x1 - 4, ry + kRowH - 4, kR - 2, kSurfaceHi);
            const float right = x1 - kPad - 260;
            body.draw(cv, x0 + kPad, ry + 18, f.name, f.present ? kMuted : kText, right - 16);
            small.draw(cv, x0 + kPad, ry + 56, sizeText(f.size) + "  \u00b7  " + f.where, kFaint, right - 16);
            const float cy = ry + kRowH * 0.5f;
            if (busy) {   // how far the copy is
                const float t = f.size ? static_cast<float>(static_cast<double>(importing->copied.load()) / static_cast<double>(f.size)) : 0.0f;
                small.drawMid(cv, right, cy - 16, "Importing\u2026 " + std::to_string(static_cast<int>(std::clamp(t, 0.0f, 1.0f) * 100)) + "%", kText);
                cv.rect(right, cy + 10, x1 - kPad, cy + 16, 3, kSunken);
                cv.rect(right, cy + 10, right + (x1 - kPad - right) * std::clamp(t, 0.0f, 1.0f), cy + 16, 3, kText);
            } else if (f.present) {
                small.drawMid(cv, x1 - kPad - small.width("In Frame Home already"), cy, "In Frame Home already", kFaint);
            } else {
                const float iw = label.width("Import") + 2 * kBtnPad;
                cv.rect(x1 - kPad - iw, cy - kCtlH * 0.5f, x1 - kPad, cy + kCtlH * 0.5f, kR, hov ? 0x34363b : kSurfaceHi);
                label.drawMid(cv, x1 - kPad - iw + kBtnPad, cy, "Import", importing ? kFaint : kText);
            }
            if (!f.present) addHot(x0, ry, x1, ry + kRowH, id, true);
        }
        sc[3].content = y + kRowH * imports.size() + 40;
    }

    // ── GitHub ──
    void lookOnline() {
        sources = onlineSources();
        if (onlineScan.valid()) return;
        onlineScan = std::async(std::launch::async, [] { std::string err; auto v = scanOnline(err); return std::make_pair(std::move(v), err); });
    }
    // What was typed into the keyboard: added, and looked through.
    void addLink(const std::string& text) {
        std::string repo, err;
        if (!addSource(text, repo, err)) { say(err, true, 4); return; }
        say("Added " + repo + ": looking for its environments");
        lookAfterScan = onlineScan.valid();
        lookOnline();
    }
    bool lookAfterScan = false;          // a link was added while a look was running: look again when it's done
    void getOnline(size_t i) {
        if (i >= online.size()) return;
        if (ghJob) { say("Still getting " + ghJob->env.name); return; }
        if (online[i].present && !online[i].update) { say(online[i].name + " is in Frame Home already"); return; }
        // (downloaded, copied into Frame Home, then unpacked: about three times its size at the most)
        if (std::string why; !roomFor(rootDir(), online[i].size * 3, why)) { say(why, true, 6); return; }
        auto job = std::make_shared<GhJob>();
        job->env = online[i];
        job->part = rootDir() / ".cache" / "github-download" / (online[i].name + ".part");
        std::thread([job] { job->ok = downloadOnline(job->env, job->part, job->name, job->error, job->hashChecked); job->done = true; }).detach();
        ghJob = job;
    }
    void renderGitHub() {
        if (ghOpen >= 0 && static_cast<size_t>(ghOpen) < online.size()) { renderGitHubItem(); return; }
        ghOpen = -1;
        const float x0 = kCX, x1 = kCXR;
        float y = 12;
        if (sources.empty()) sources = onlineSources();
        // Where they come from: the default first (always there), then the ones added here, each with Remove.
        small.drawMid(cv, x0 + 2, kTop + y + 24 - sc[kGitHubPage].pos, "Looking in these GitHub repos", kMuted, x1 - 400);
        const char* again = onlineScan.valid() ? "Looking\u2026" : "Refresh";
        const float aw = label.width(again) + 2 * kBtnPad;
        button(x1 - aw, y, again, kGhAgainId, !onlineScan.valid());
        button(x1 - aw - kGapS - (label.width("Add a GitHub link") + 2 * kBtnPad), y, "Add a GitHub link", kGhAddId, true);
        y += 48 + kGapS;
        {
            constexpr float kSrcH = kListH;
            const float cy0 = kTop + y - sc[kGitHubPage].pos;
            cv.rect(x0, cy0, x1, cy0 + kSrcH * sources.size(), kR, kSurface);
            for (size_t i = 0; i < sources.size(); ++i) {
                const float ry = cy0 + kSrcH * i, cy = ry + kSrcH * 0.5f;
                if (i) cv.rect(x0 + kPad, ry, x1 - kPad, ry + 1, 0, kLine);
                label.drawMid(cv, x0 + kPad, cy, "github.com/" + sources[i], kText, x1 - 260);
                if (i == 0) {
                    small.drawMid(cv, x1 - kPad - small.width("Frame Studio's own"), cy, "Frame Studio's own", kFaint);
                } else {
                    const int id = kGhRemoveId + static_cast<int>(i);
                    const float bw = label.width("Remove") + 2 * kBtnPad, bx1 = x1 - (kListH - kCtlH) * 0.5f;
                    const bool hov = hotHover == id;
                    cv.rect(bx1 - bw, cy - kCtlH * 0.5f, bx1, cy + kCtlH * 0.5f, kR, hov ? 0x34363b : kSurfaceHi);
                    label.drawMid(cv, bx1 - bw + kBtnPad, cy, "Remove", hov ? kText : kMuted);
                    addHot(bx1 - bw, cy - kCtlH * 0.5f, bx1, cy + kCtlH * 0.5f, id, true);
                }
            }
            y += kSrcH * sources.size() + kGap;
        }
        if (online.empty()) {
            const float cy0 = kTop + y - sc[kGitHubPage].pos;
            cv.rect(x0, cy0, x1, cy0 + 116, kR, kSurface);
            const std::string head1 = onlineScan.valid() ? "Looking on GitHub\u2026" : !onlineError.empty() ? onlineError : "No environments found";
            body.draw(cv, x0 + kPad, cy0 + 22, head1, kText, x1 - kPad);
            if (!onlineScan.valid() && onlineError.empty())
                small.draw(cv, x0 + kPad, cy0 + 64, "A repo's .fenv and .fbundle files are listed (in its releases or its folders), and only real environments.", kMuted, x1 - kPad);
            sc[kGitHubPage].content = y + 116 + 40;
            return;
        }
        // Search and order.
        {
            const float sy = kTop + y - sc[kGitHubPage].pos, h = kCtlH;
            const bool hov = hotHover == kGhSearchId;
            const float sx1 = x0 + 420;
            cv.rect(x0, sy, sx1, sy + h, kR, hov ? 0x34363b : kSurfaceHi);
            const std::string q = ghQuery.empty() ? std::string("Search") : ghQuery;
            label.drawMid(cv, x0 + kBtnPad, sy + h * 0.5f, q, ghQuery.empty() ? kMuted : kText, sx1 - (ghQuery.empty() ? kBtnPad : kCtlH + kGapS));
            addHot(x0, sy, ghQuery.empty() ? sx1 : sx1 - kCtlH, sy + h, kGhSearchId, true);
            if (!ghQuery.empty()) {   // clear: a square button at the field's end
                const bool ch = hotHover == kGhClearId;
                cv.rect(sx1 - kCtlH, sy, sx1, sy + h, kR, ch ? 0x4c3840 : 0x34363b);
                label.drawMid(cv, sx1 - kCtlH * 0.5f - label.width("×") * 0.5f, sy + h * 0.5f, "×", ch ? kText : kMuted);
                addHot(sx1 - kCtlH, sy, sx1, sy + h, kGhClearId, true);
            }
            static const char* kSorts[3] = {"Newest", "Most popular", "A to Z"};
            float bx = x1;
            for (int k = 2; k >= 0; --k) bx -= chipWidth(kSorts[k]) + (k < 2 ? kGapS : 0);
            small.drawMid(cv, bx - kGapLabel - small.width("Order"), sy + h * 0.5f, "Order", kFaint);
            for (int k = 0; k < 3; ++k) bx += chip(bx, sy, kSorts[k], kGhSortId + k, ghSort == k) + kGapS;
            y += h + kGap;
        }
        const std::vector<size_t>& view = ghView();
        if (view.empty()) {
            body.draw(cv, x0 + 4, kTop + y - sc[kGitHubPage].pos, "Nothing matches “" + ghQuery + "”", kMuted);
            sc[kGitHubPage].content = y + 80;
            return;
        }
        constexpr float kRowH = 168;
        const float cy0 = kTop + y - sc[kGitHubPage].pos;
        cv.rect(x0, cy0, x1, cy0 + kRowH * view.size(), kR, kSurface);
        for (size_t vi = 0; vi < view.size(); ++vi) {
            const size_t i = view[vi];
            OnlineEnv& e = online[i];
            const float ry = kTop + y + kRowH * vi - sc[kGitHubPage].pos;
            if (ry > H || ry + kRowH < kTop) continue;
            const int id = kGhRowId + static_cast<int>(i), gid = kGhGetId + static_cast<int>(i);
            const bool getable = !e.present || e.update;
            const bool busy = ghJob && ghJob->env.url == e.url;
            if (hotHover == id || hotHover == gid) cv.rect(x0, ry, x1, ry + kRowH, kR, kSurfaceHi);
            if (vi) cv.rect(x0 + kPad, ry, x1 - kPad, ry + 1, 0, kLine);
            const float tx = x0 + kPad, ty = ry + (kRowH - 108) * 0.5f;
            if (!e.thumb.rgba.empty()) cv.blit(e.thumb, tx, ty, kR, kR);
            else { cv.rect(tx, ty, tx + 192, ty + 108, kR, kSunken); small.drawMid(cv, tx + 96 - small.width(e.bundle ? "Bundle" : "No picture") * 0.5f, ty + 54, e.bundle ? "Bundle" : "No picture", kFaint); }
            const float left = tx + 192 + kGap, right = x1 - kPad - 230;
            float tl = left;
            if (isNew(e)) tl += badge(left, ry + 18, "New") + kGapS;
            body.draw(cv, tl, ry + 18, ghTitle(e) + (e.release.empty() ? "" : "  v" + e.release), getable ? kText : kMuted, right - 16);
            small.draw(cv, left, ry + 52, ghMeta(e), kMuted, right - 16);
            {   // its description, two lines at most
                std::vector<std::string> d = e.description.empty() ? std::vector<std::string>() : small.wrap(e.description, right - 16 - left);
                if (d.size() > 2) { d.resize(2); d[1] += "…"; }
                for (size_t k = 0; k < d.size(); ++k) small.draw(cv, left, ry + 80 + 26 * k, d[k], kText, right - 16);
            }
            small.draw(cv, left, ry + 136, e.update ? "You have " + (e.installedRelease.empty() ? std::string("an older one") : "v" + e.installedRelease) + "  ·  " + e.repo
                                                    : e.repo + "  ·  " + e.where, e.update ? kAccentHi : kFaint, right - 16);
            addHot(x0, ry, x1, ry + kRowH, id, true);              // the row: its page
            getButton(e, i, right, x1 - kPad, ry + kRowH * 0.5f);    // (after: its button wins over the row)
        }
        sc[kGitHubPage].content = y + kRowH * view.size() + 40;
    }
    // ── GitHub: the list's helpers and an environment's own page ──
    static constexpr double kNewDays = 7;
    bool isNew(const OnlineEnv& e) const { return e.published > 0 && std::difftime(std::time(nullptr), e.published) < kNewDays * 86400; }
    std::string ghTitle(const OnlineEnv& e) const { return e.title.empty() ? pretty(e.name.substr(0, e.name.find_last_of('.'))) : e.title; }
    std::string ghMeta(const OnlineEnv& e) const {
        std::string meta = (e.author.empty() ? std::string() : "by " + e.author + "  ·  ") + sizeText(e.size) + (e.bundle ? "  ·  bundle" : "");
        if (e.downloads >= 0) meta += "  ·  " + std::to_string(e.downloads) + (e.downloads == 1 ? " download" : " downloads");
        if (e.stars > 0) meta += "  ·  " + std::to_string(e.stars) + (e.stars == 1 ? " star" : " stars");
        return meta;
    }
    static std::string lower(std::string t) { for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return t; }
    // A new list from GitHub: an open item's page stays on the same environment (or goes back to the list when
    // it's gone), and the list's order is worked out again.
    void setOnline(std::vector<OnlineEnv> list) {
        const std::string openUrl = ghOpen >= 0 && static_cast<size_t>(ghOpen) < online.size() ? online[static_cast<size_t>(ghOpen)].url : std::string();
        online = std::move(list);
        ++onlineGen;
        ghOpen = -1;
        if (!openUrl.empty())
            for (size_t i = 0; i < online.size(); ++i) if (online[i].url == openUrl) { ghOpen = static_cast<int>(i); break; }
        hotHover = -1;                  // (the buttons drawn last are for the old list)
    }
    // What the list shows: what matches the search, in the order picked. Worked out again only when the list,
    // the search or the order changed.
    const std::vector<size_t>& ghView() {
        if (ghViewGen == onlineGen && ghViewSort == ghSort && ghViewQuery == ghQuery && ghViewSize == online.size()) return ghViewCache;
        ghViewGen = onlineGen; ghViewSort = ghSort; ghViewQuery = ghQuery; ghViewSize = online.size();
        std::vector<size_t>& v = ghViewCache;
        v.clear();
        const std::string q = lower(ghQuery);
        for (size_t i = 0; i < online.size(); ++i) {
            const OnlineEnv& e = online[i];
            if (!q.empty() && lower(ghTitle(e) + " " + e.name + " " + e.author + " " + e.description + " " + e.where + " " + e.repo).find(q) == std::string::npos) continue;
            v.push_back(i);
        }
        auto popularity = [](const OnlineEnv& e) { return static_cast<long long>(std::max(0, e.downloads)) + 10LL * std::max(0, e.stars); };
        std::vector<std::string> titles(online.size());
        for (size_t i : v) titles[i] = lower(ghTitle(online[i]));
        std::stable_sort(v.begin(), v.end(), [&](size_t a, size_t b) {
            const OnlineEnv& A = online[a]; const OnlineEnv& B = online[b];
            if (ghSort == 0 && A.published != B.published) return A.published > B.published;
            if (ghSort == 1 && popularity(A) != popularity(B)) return popularity(A) > popularity(B);
            return titles[a] < titles[b];
        });
        return v;
    }
    // A small coloured label ("New"); returns its width.
    float badge(float x, float y, const char* text) {
        const float w = tiny.width(text) + 18;
        cv.rect(x, y + 2, x + w, y + 28, 8, kAccent);
        tiny.drawMid(cv, x + 9, y + 15, text, kOnAccent);
        return w;
    }
    // Get / Update, the download's progress, or "In Frame Home already", between x0 and x1 around cy.
    void getButton(const OnlineEnv& e, size_t i, float x0, float x1, float cy) {
        const bool getable = !e.present || e.update, busy = ghJob && ghJob->env.url == e.url;
        if (busy) {
            if (now - ghGotAt >= 0.25 || now < ghGotAt) {
                std::error_code ec;
                const uintmax_t sz = fs::file_size(ghJob->part, ec);
                ghGot = !ec ? sz : ghJob->done ? e.size : 0;
                ghGotAt = now;
            }
            const uintmax_t got = ghGot;
            const float t = e.size ? std::clamp(static_cast<float>(static_cast<double>(got) / static_cast<double>(e.size)), 0.0f, 1.0f) : 0.0f;
            small.drawMid(cv, x0, cy - 16, t < 1 ? "Downloading… " + std::to_string(static_cast<int>(t * 100)) + "%" : "Checking and adding…", kText);
            cv.rect(x0, cy + 10, x1, cy + 16, 3, kSunken);
            cv.rect(x0, cy + 10, x0 + (x1 - x0) * t, cy + 16, 3, kAccent);
        } else if (!getable) {
            small.drawMid(cv, x1 - small.width("In Frame Home already"), cy, "In Frame Home already", kFaint);
        } else {
            const int gid = kGhGetId + static_cast<int>(i);
            const char* what = e.update ? "Update" : "Get";
            const float iw = label.width(what) + 2 * kBtnPad, hh = kCtlH * 0.5f;
            const bool hov = hotHover == gid && !ghJob;
            cv.rect(x1 - iw, cy - hh, x1, cy + hh, kR, ghJob ? kSurfaceHi : hov ? kAccentHi : kAccent);
            label.drawMid(cv, x1 - iw + kBtnPad, cy, what, ghJob ? kFaint : kOnAccent);
            if (!ghJob) addHot(x1 - iw, cy - hh, x1, cy + hh, gid, true);
        }
    }
    void renderGitHubItem() {
        const OnlineEnv& e = online[static_cast<size_t>(ghOpen)];
        Scroll& s = sc[kGitHubPage];
        const float x0 = kCX, x1 = kCXR;
        float y = 12;
        button(x0, y, "Back", kGhBackId, true);
        y += kCtlH + kGap;
        const float sy = kTop + y - s.pos;
        // the picture, big
        const float pw = 560, ph = 315;
        if (!e.big.rgba.empty() || e.picture) {
            const std::string k = e.url;
            if (ghBigKey != k) {   // (one page's picture decoded at a time)
                ghBigKey = k;
                ghBig = fit(e.big.rgba.empty() ? decodeBytes(*e.picture) : e.big, static_cast<int>(pw), static_cast<int>(ph));
            }
            cv.blit(ghBig, x0, sy, kR, kR);
        } else {
            cv.rect(x0, sy, x0 + pw, sy + ph, kR, kSunken);
            small.drawMid(cv, x0 + pw * 0.5f - small.width("No picture") * 0.5f, sy + ph * 0.5f, "No picture", kFaint);
        }
        // beside it: name, who, numbers, Get
        const float rx = x0 + pw + kGap * 2;
        float ty = sy + 4;
        if (isNew(e)) { badge(rx, ty, "New"); ty += 40; }
        head.draw(cv, rx, ty, ghTitle(e), kText, x1);
        ty += 48;
        if (!e.release.empty()) { small.draw(cv, rx, ty, "Version " + e.release, kMuted, x1); ty += 30; }
        if (!e.author.empty()) { small.draw(cv, rx, ty, "by " + e.author, kMuted, x1); ty += 30; }
        std::string nums = sizeText(e.size) + "  ·  " + (e.bundle ? "bundle" : "environment");
        if (e.downloads >= 0) nums += "  ·  " + std::to_string(e.downloads) + (e.downloads == 1 ? " download" : " downloads");
        small.draw(cv, rx, ty, nums, kMuted, x1); ty += 30;
        if (e.stars >= 0) { small.draw(cv, rx, ty, std::to_string(e.stars) + (e.stars == 1 ? " star" : " stars") + " on GitHub", kMuted, x1); ty += 30; }
        if (e.published > 0) {
            std::tm t{};
            localtime_r(&e.published, &t);
            char d[64];
            std::strftime(d, sizeof d, "%B %e, %Y", &t);
            small.draw(cv, rx, ty, std::string("Added ") + d, kMuted, x1); ty += 30;
        }
        {   // Get, at the left under the facts (its width: the button's own)
            const char* what = e.update ? "Update" : "Get";
            const bool busy = ghJob && ghJob->env.url == e.url, getable = !e.present || e.update;
            const float bw = busy ? 300 : getable ? label.width(what) + 2 * kBtnPad : small.width("In Frame Home already");
            getButton(e, static_cast<size_t>(ghOpen), rx, std::min(x1, rx + bw), sy + ph - kCtlH * 0.5f);
        }
        y += ph + kGap;
        // the whole description, and where it's from
        if (!e.description.empty()) {
            for (const auto& l : body.wrap(e.description, x1 - x0 - 8)) { body.draw(cv, x0 + 4, kTop + y - s.pos, l, kText); y += 36; }
            y += kGapLabel;
        }
        small.draw(cv, x0 + 4, kTop + y - s.pos, "github.com/" + e.repo + "  ·  " + e.where + "  ·  " + e.name, kFaint, x1);
        y += 30;
        if (e.update)
            small.draw(cv, x0 + 4, kTop + y - s.pos, "You have " + (e.installedRelease.empty() ? std::string("an older version") : "v" + e.installedRelease), kAccentHi);
        s.content = y + 60;
    }
    Image ghBig;                        // the open environment's picture, sized for its page
    float ghListPos = 0;                // where the list was scrolled to, for Back
    std::string ghBigKey;

    // ── Schedule (page kSchedulePage): environments changed at set times by the headset's clock (schedule.h) ──
    // ids: its switch, Add a time, the picker's Back; per row kSchedId + row * 32 + part (0/1 hour -/+, 2/3 minutes
    // -/+, 4..10 the days, 11 the environment, 12 delete); the picker's rows kSchedPickId + environment.
    static constexpr int kSchedulePage = 6, kLastPage = 7;
    static constexpr int kSchedOnId = 9310, kSchedAddId = 9311, kSchedBackId = 9312, kSchedId = 400000, kSchedPickId = 450000;
    sched::Schedule schedule;
    std::time_t schedDone = 0;          // when the last scheduled time came that was used (schedule-state)
    int schedPick = -1;                 // the row choosing its environment (-1: none)
    std::map<std::string, Image> schedThumbs;   // environment thumbnails, sized for the rows
    void loadSchedule() {
        schedule = sched::parse(readText(rootDir() / "schedule.txt"));
        schedDone = static_cast<std::time_t>(std::atoll(readText(rootDir() / "schedule-state").c_str()));
    }
    static bool writeAtomic(const fs::path& p, const std::string& text) {
        const fs::path tmp = p.string() + ".part";
        {
            std::ofstream f(tmp, std::ios::binary);
            f << text;
            f.close();
            if (!f) { std::error_code ec; fs::remove(tmp, ec); return false; }
        }
        std::error_code ec;
        fs::rename(tmp, p, ec);
        return !ec;
    }
    // Saves the schedule. An edit never switches by itself: the time in effect now counts as used, so the next
    // change is at the next time on the list.
    void saveSchedule() {
        const std::pair<int, std::time_t> e = sched::inEffect(schedule, std::time(nullptr));
        if (e.first >= 0) schedDone = std::max(schedDone, e.second);
        if (!writeAtomic(rootDir() / "schedule.txt", sched::text(schedule)) ||
            !writeAtomic(rootDir() / "schedule-state", std::to_string(static_cast<long long>(schedDone)) + "\n"))
            say("Couldn't save the schedule (is ~/frame-home writable?)", true, 3);
    }
    // The environment named by a schedule entry, as listed (nullptr when it isn't in Frame Home any more).
    const Env* schedEnv(const sched::Entry& e) const {
        std::string key;
        for (const auto& f : e.files) key += f + "\n";
        for (const Env& v : envs) if (v.key == key) return &v;
        return nullptr;
    }
    std::string schedName(const sched::Entry& e) const {
        if (const Env* v = schedEnv(e)) return v->name;
        return e.files.empty() ? std::string("?") : pretty(fs::u8path(e.files[0]).stem().u8string()) + " (deleted)";
    }
    // Called every half second from the panel's loop: when a scheduled time has come, shows its environment.
    // True when it switched (the panel redraws).
    bool scheduleTick() {
        if (!schedule.on || schedule.entries.empty()) return false;
        const std::pair<int, std::time_t> e = sched::inEffect(schedule, std::time(nullptr));
        if (e.first < 0 || e.second <= schedDone) return false;
        schedDone = e.second;
        if (!writeAtomic(rootDir() / "schedule-state", std::to_string(static_cast<long long>(schedDone)) + "\n"))
            LOG("schedule: couldn't write schedule-state (this switch may happen again after a restart)");
        const sched::Entry& entry = schedule.entries[e.first];
        const Env* v = schedEnv(entry);
        if (!v) { LOG("schedule: %s isn't in envs/ any more", sched::joinFiles(entry.files).c_str()); return false; }
        if (v->key == currentKey()) return false;
        if (!v->files.empty() && problems.count(v->files.front())) {   // didn't work last time: left out (the one showing stays)
            LOG("schedule: skipped %s (it didn't work last time)", v->name.c_str());
            say("Skipped " + v->name + " on the schedule: it didn't work last time", true, 6);
            return false;
        }
        schedPrevKey = currentKey();
        schedAt = now;
        if (!setCurrent(*v)) return false;
        current = currentKey();
        LOG("schedule: %s at %s", v->name.c_str(), sched::clock12(entry.minute).c_str());
        say("Scheduled: now showing " + v->name, false, 4);
        return true;
    }
    // A small button (a chip) at screen y; returns its width.
    // A button that can be on (a choice, a day) at screen y, kCtlH tall; returns its width. One letter or symbol: a
    // kCtlH square.
    float chip(float x0, float sy, const std::string& text, int id, bool on) {
        const float h = kCtlH, bw = chipWidth(text);
        const float hov = hv(id);
        cv.rect(x0, sy, x0 + bw, sy + h, kR, on ? mix(kAccent, kAccentHi, hov) : mix(kSurfaceHi, 0x34363b, hov));
        label.drawMid(cv, x0 + (bw - label.width(text)) * 0.5f, sy + h * 0.5f, text, on ? kOnAccent : kText);
        addHot(x0, sy, x0 + bw, sy + h, id, true);
        return bw;
    }
    float chipWidth(const std::string& text) const {
        return label.width(text) <= kCtlH - kBtnPad ? static_cast<float>(kCtlH) : label.width(text) + 2 * kBtnPad;
    }
    void renderSchedule() {
        Scroll& s = sc[kSchedulePage];
        const float x0 = kCX, x1 = kCXR;
        float y = 12;
        if (schedPick >= 0 && static_cast<size_t>(schedPick) < schedule.entries.size()) {   // choosing a row's environment
            button(x0, y, "Back", kSchedBackId, true);
            label.drawMid(cv, x0 + label.width("Back") + 2 * kBtnPad + kGapLabel, kTop + y + 24 - s.pos,
                       "Show at " + sched::clock12(schedule.entries[schedPick].minute) + ":", kMuted);
            y += kCtlH + kGap;
            constexpr float rowH = kListH;
            for (size_t i = 0; i < envs.size(); ++i, y += rowH + kGapS) {
                const float sy = kTop + y - s.pos;
                if (sy + rowH < kTop || sy > H) continue;
                const int id = kSchedPickId + static_cast<int>(i);
                cv.rect(x0, sy, x1, sy + rowH, kR, hotHover == id ? kSurfaceHi : kSurface);
                const float pad = (rowH - kThumbSH) * 0.5f;
                schedThumb(envs[i], x0 + pad, sy + pad, kThumbSW, kThumbSH);
                label.drawMid(cv, x0 + pad + kThumbSW + kGapLabel, sy + rowH * 0.5f, envs[i].name, kText, x1 - kPad);
                addHot(x0, sy, x1, sy + rowH, id, true);
            }
            if (envs.empty()) body.draw(cv, x0 + 4, kTop + y - s.pos, "No environments yet", kMuted);
            s.content = y + 40;
            return;
        }
        schedPick = -1;
        // The switch, and what's next.
        {
            const float sy = kTop + y - s.pos, h = 104;
            cv.rect(x0, sy, x1, sy + h, kR, kSurface);
            body.draw(cv, x0 + kPad, sy + 22, "Change the environment at set times", kText, x1 - 200);
            const std::time_t now = std::time(nullptr);
            std::tm t{};
            localtime_r(&now, &t);
            std::string sub = "The headset's clock says " + sched::clock12(t.tm_hour * 60 + t.tm_min);
            if (schedule.on) {
                const std::pair<int, std::time_t> n = sched::upNext(schedule, now);
                if (n.first >= 0) {
                    std::tm nt{};
                    localtime_r(&n.second, &nt);
                    const bool today = nt.tm_yday == t.tm_yday;
                    std::tm tomorrow = t;
                    tomorrow.tm_mday += 1;
                    tomorrow.tm_isdst = -1;
                    std::mktime(&tomorrow);
                    const bool nextDay = nt.tm_yday == tomorrow.tm_yday;
                    static const char* kDay[7] = {"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
                    sub += std::string("  ·  next: ") + schedName(schedule.entries[n.first]) + " at " + sched::clock12(schedule.entries[n.first].minute) +
                           (today ? std::string() : nextDay ? std::string(" tomorrow") : std::string(" on ") + kDay[sched::weekday(nt)]);
                }
            } else sub += "  ·  off";
            small.draw(cv, x0 + kPad, sy + 62, sub, kMuted, x1 - 200);
            // the switch
            const float sh = kCtlH, sw = kCtlH * 1.8f, sx1 = x1 - kPad, sx0 = sx1 - sw, scy = sy + h * 0.5f;
            const bool hov = hotHover == kSchedOnId;
            cv.rect(sx0, scy - sh / 2, sx1, scy + sh / 2, sh / 2, schedule.on ? (hov ? kAccentHi : kAccent) : hov ? 0x3a3a3e : 0x34343a);
            cv.circle(schedule.on ? sx1 - sh / 2 : sx0 + sh / 2, scy, sh / 2 - 5, 0xffffff);
            addHot(sx0 - 10, sy, sx1 + 10, sy + h, kSchedOnId, true);
            y += h + kGap;
        }
        // The times.
        static const char* kDays[7] = {"M", "T", "W", "T", "F", "S", "S"};
        // A row: kPad round it, the time and its environment (kListH), kGapLabel, its buttons (kCtlH).
        constexpr float rowH = kPad + kListH + kGapLabel + kCtlH + kPad;
        for (size_t i = 0; i < schedule.entries.size(); ++i, y += rowH + kGapS) {
            const sched::Entry& e = schedule.entries[i];
            const float sy = kTop + y - s.pos;
            if (sy + rowH < kTop || sy > H) continue;
            const int base = kSchedId + static_cast<int>(i) * 32;
            cv.rect(x0, sy, x1, sy + rowH, kR, kSurface, schedule.on ? 1.0f : 0.6f);
            const float ty0 = sy + kPad, ty1 = ty0 + kListH, tcy = (ty0 + ty1) * 0.5f;
            // top: the time and which days; the environment (click: choose another); delete
            const std::string when = sched::clock12(e.minute);
            head.drawMid(cv, x0 + kPad, tcy, when, schedule.on ? kText : kMuted);
            small.drawMid(cv, x0 + kPad + head.width(when) + kGapLabel, tcy,
                          e.days == 0x7f ? "Every day" : e.days == 0x1f ? "Weekdays" : e.days == 0x60 ? "Weekends" : e.days == 0 ? "Never" : "Some days", kFaint);
            const float ex0 = x0 + 360, ex1 = x1 - kPad - kCtlH - kGapS;
            const int eid = base + 11;
            cv.rect(ex0, ty0, ex1, ty1, kR, hotHover == eid ? 0x34363b : kSurfaceHi);
            const Env* v = schedEnv(e);
            const float tp = (kListH - kThumbSH) * 0.5f;
            if (v) schedThumb(*v, ex0 + tp, ty0 + tp, kThumbSW, kThumbSH);
            else cv.rect(ex0 + tp, ty0 + tp, ex0 + tp + kThumbSW, ty0 + tp + kThumbSH, 6, kSunken);
            label.drawMid(cv, ex0 + tp + kThumbSW + kGapLabel, tcy, schedName(e), v ? kText : kError, ex1 - 120);
            small.drawMid(cv, ex1 - kPad - small.width("Change"), tcy, "Change", kMuted);
            addHot(ex0, ty0, ex1, ty1, eid, true);
            const int did = base + 12;
            const float dx1 = x1 - kPad, dx0 = dx1 - kCtlH;
            cv.rect(dx0, tcy - kCtlH * 0.5f, dx1, tcy + kCtlH * 0.5f, kR, hotHover == did ? 0x4c3840 : kSurfaceHi);
            label.drawMid(cv, dx0 + (kCtlH - label.width("×")) * 0.5f, tcy, "×", hotHover == did ? kText : kMuted);
            addHot(dx0, tcy - kCtlH * 0.5f, dx1, tcy + kCtlH * 0.5f, did, true);
            // bottom: the time's - / + buttons, then the days
            float bx = x0 + kPad;
            const float by = ty1 + kGapLabel;
            bx += chip(bx, by, "−1 h", base + 0, false) + kGapS;
            bx += chip(bx, by, "+1 h", base + 1, false) + kGapS;
            bx += chip(bx, by, "−5 m", base + 2, false) + kGapS;
            bx += chip(bx, by, "+5 m", base + 3, false) + kGap;
            for (int d = 0; d < 7; ++d) bx += chip(bx, by, kDays[d], base + 4 + d, e.days >> d & 1) + kGapS;
        }
        button(x0, y, "Add a time", kSchedAddId, !envs.empty());
        y += kCtlH + kGap;
        for (const auto& l : small.wrap("At each time the headset shows that environment, until the next time or until you pick "
                                        "another. A time that passes while the headset is off shows when it's back on.", x1 - x0 - 8)) {
            small.draw(cv, x0 + 4, kTop + y - s.pos, l, kFaint);
            y += 26;
        }
        s.content = y + 40;
    }
    void schedThumb(const Env& v, float x, float y, int w, int h) {
        const std::string k = v.key + "@" + std::to_string(w);
        auto it = schedThumbs.find(k);
        if (it == schedThumbs.end()) it = schedThumbs.emplace(k, v.thumb.rgba.empty() ? Image() : fit(v.thumb, w, h)).first;
        if (it->second.rgba.empty()) cv.rect(x, y, x + w, y + h, 6, kSunken);
        else cv.blit(it->second, x, y, 6, 6);
    }
    void scheduleClick(int id) {
        if (id == kSchedOnId) {
            schedule.on = !schedule.on;
            saveSchedule();
            say(schedule.on ? "Schedule on" : "Schedule off");
            return;
        }
        if (id == kSchedBackId) { schedPick = -1; hotHover = -1; return; }
        if (id == kSchedAddId) {
            if (envs.empty()) return;
            sched::Entry e;
            const std::time_t now = std::time(nullptr);
            std::tm t{};
            localtime_r(&now, &t);
            e.minute = (t.tm_hour + 1) % 24 * 60;   // the next full hour
            const Env* cur = nullptr;
            for (const Env& v : envs) if (v.key == current) cur = &v;
            e.files = (cur ? *cur : envs[0]).files;
            schedule.entries.push_back(e);
            saveSchedule();
            return;
        }
        if (id >= kSchedPickId) {
            const size_t i = static_cast<size_t>(id - kSchedPickId);
            if (schedPick >= 0 && static_cast<size_t>(schedPick) < schedule.entries.size() && i < envs.size()) {
                schedule.entries[schedPick].files = envs[i].files;
                saveSchedule();
            }
            schedPick = -1;
            hotHover = -1;
            return;
        }
        const int row = (id - kSchedId) / 32, part = (id - kSchedId) % 32;
        if (row < 0 || static_cast<size_t>(row) >= schedule.entries.size()) return;
        sched::Entry& e = schedule.entries[row];
        switch (part) {
            case 0: e.minute = (e.minute + 1440 - 60) % 1440; break;
            case 1: e.minute = (e.minute + 60) % 1440; break;
            case 2: e.minute = (e.minute + 1440 - 5) / 5 * 5 % 1440; break;
            case 3: e.minute = (e.minute / 5 * 5 + 5) % 1440; break;
            case 11: schedPick = row; hotHover = -1; sc[kSchedulePage].pos = sc[kSchedulePage].target = 0; return;
            case 12: schedule.entries.erase(schedule.entries.begin() + row); break;
            default:
                if (part >= 4 && part <= 10) e.days ^= static_cast<uint8_t>(1 << (part - 4));
                break;
        }
        saveSchedule();
    }

    // ── Layouts (page kLayoutsPage): the windows you have in the world, saved and opened again ──────────────────
    // SteamVR's dashboard does the windows (anchor_driver/patch_dashboard.py), talked to through SteamVR's settings,
    // section "framehome": it writes "windows" (each window in the world: overlay key, name, middle, turn, height);
    // opening a layout writes "apply" ("nonce|[...]"): it floats each window it finds there, sizes and places it, and
    // waits a minute and a half for the ones still opening. Steam games not open are started here, a few seconds
    // apart. A layout: <root>/layouts/<n>.txt, its name on the first line, the dashboard's list on the second.
    // ids: Save current; per row kLayId + row * 8 + part (0 open, 1 rename, 2 delete).
    static constexpr int kLayoutsPage = 7;
    static constexpr int kLayCaptureId = 9330, kLayId = 470000;
    struct Layout {
        fs::path file;
        std::string name, json;
        std::vector<std::pair<std::string, std::string>> windows;   // overlay key, name
    };
    std::vector<Layout> layouts;
    std::string liveWindows;            // the dashboard's "windows", as last read
    size_t liveCount = 0;
    int keyboardLayout = -1;            // the keyboard is naming this layout (-1: it isn't)
    struct Launch { uint32_t app; std::string name; std::chrono::steady_clock::time_point at; };
    std::vector<Launch> launches;       // a layout's games still to start
    static std::vector<std::pair<std::string, std::string>> layoutWindows(const std::string& json) {
        std::vector<std::pair<std::string, std::string>> out;
        try {
            const tinyjson::Value v = tinyjson::parse(json);
            for (size_t i = 0; i < v.size(); ++i)
                if (v[i].isObject() && v[i].has("k")) out.push_back({v[i]["k"].asString(), v[i].has("n") ? v[i]["n"].asString() : std::string()});
        } catch (...) {}
        return out;
    }
    void loadLayouts() {
        layouts.clear();
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(rootDir() / "layouts", ec)) {
            if (e.path().extension() != ".txt") continue;
            const std::string text = readText(e.path());
            const size_t nl = text.find('\n');
            if (nl == std::string::npos) continue;
            Layout l;
            l.file = e.path();
            l.name = text.substr(0, nl);
            l.json = text.substr(nl + 1);
            while (!l.json.empty() && (l.json.back() == '\n' || l.json.back() == '\r')) l.json.pop_back();
            l.windows = layoutWindows(l.json);
            if (!l.name.empty()) layouts.push_back(std::move(l));
        }
        std::sort(layouts.begin(), layouts.end(), [](const Layout& a, const Layout& b) { return a.file.filename() < b.file.filename(); });
    }
    bool saveLayout(const Layout& l) {
        std::error_code ec;
        fs::create_directories(l.file.parent_path(), ec);
        return writeAtomic(l.file, l.name + "\n" + l.json + "\n");
    }
    static std::string vrSetting(const char* key) {
        if (const char* fake = std::getenv("FH_RENDER_WINDOWS"); fake && std::string(key) == "windows") return fake;   // (--render)
        vr::IVRSettings* st = vr::VRSettings();
        if (!st) return {};
        static std::vector<char> b(65536);   // (asked twice a second: one buffer)
        b[0] = 0;
        vr::EVRSettingsError err = vr::VRSettingsError_None;
        st->GetString("framehome", key, b.data(), static_cast<uint32_t>(b.size()), &err);
        return err == vr::VRSettingsError_None ? std::string(b.data()) : std::string();
    }
    // Every half second: the windows the dashboard says are out, and the next game a layout starts.
    bool layoutTick() {
        bool changed = false;
        if (const std::string w = vrSetting("windows"); w != liveWindows) {
            liveWindows = w;
            liveCount = layoutWindows(w).size();
            changed = page == kLayoutsPage;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!launches.empty() && now >= launches.front().at) {
            const Launch l = launches.front();
            launches.erase(launches.begin());
            // (opened by hand since: not started twice)
            const std::string key = "valve.steam.desktopgame." + std::to_string(l.app);
            vr::VROverlayHandle_t h = vr::k_ulOverlayHandleInvalid;
            if (vr::VROverlay() && vr::VROverlay()->FindOverlay(key.c_str(), &h) == vr::VROverlayError_None) return changed;
            steamlibrary::App app;
            app.id = l.app;
            app.name = l.name;
            if (!steamlibrary::launch(app)) LOG("layout: couldn't start %s (%u)", l.name.c_str(), l.app);
        }
        return changed;
    }
    std::string layoutSummary(const Layout& l) const {
        if (l.windows.empty()) return "No windows";
        std::string s = std::to_string(l.windows.size()) + (l.windows.size() == 1 ? " window: " : " windows: ");
        for (size_t i = 0; i < l.windows.size(); ++i) {
            if (i) s += ", ";
            s += l.windows[i].second.empty() ? l.windows[i].first : l.windows[i].second;
        }
        return s;
    }
    void captureLayout() {
        if (liveCount == 0) { say("No windows are out in the world: float some first", true, 3); return; }
        int n = 1;
        for (;; ++n) {
            const std::string want = "Layout " + std::to_string(n);
            if (std::none_of(layouts.begin(), layouts.end(), [&](const Layout& l) { return l.name == want; })) break;
        }
        Layout l;
        l.name = "Layout " + std::to_string(n);
        l.json = liveWindows;
        l.windows = layoutWindows(l.json);
        // (named by the time; a second one saved in the same second gets the next free name, never the first's)
        for (long long t = static_cast<long long>(std::time(nullptr));; ++t) {
            l.file = rootDir() / "layouts" / (std::to_string(t) + ".txt");
            std::error_code ec;
            if (!fs::exists(l.file, ec)) break;
        }
        if (!saveLayout(l)) { say("Couldn't save the layout (is ~/frame-home writable?)", true, 3); return; }
        loadLayouts();
        say("Saved as " + l.name);
    }
    void openLayout(const Layout& l) {
        vr::IVRSettings* st = vr::VRSettings();
        if (!st) { say("SteamVR isn't running", true); return; }
        // Steam games not open yet: started here (the dashboard waits for their windows); anything else you open
        launches.clear();
        auto at = std::chrono::steady_clock::now();
        int notOpen = 0;
        const std::string game = "valve.steam.desktopgame.";
        for (const auto& [key, name] : l.windows) {
            vr::VROverlayHandle_t h = vr::k_ulOverlayHandleInvalid;
            if (vr::VROverlay() && vr::VROverlay()->FindOverlay(key.c_str(), &h) == vr::VROverlayError_None) continue;
            if (key.rfind(game, 0) == 0) {
                const unsigned long id = std::strtoul(key.c_str() + game.size(), nullptr, 10);
                if (id > 0) { launches.push_back({static_cast<uint32_t>(id), name, at}); at += std::chrono::seconds(7); continue; }
            }
            ++notOpen;
        }
        const std::string request = std::to_string(static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::system_clock::now().time_since_epoch()).count())) + "|" + l.json;
        vr::EVRSettingsError err = vr::VRSettingsError_None;
        st->SetString("framehome", "apply", request.c_str(), &err);
        if (err != vr::VRSettingsError_None) { say("SteamVR didn't take the layout", true); return; }
        LOG("layout: %s (%zu windows, %zu to start)", l.name.c_str(), l.windows.size(), launches.size());
        say(notOpen ? "Opening " + l.name + ". Open the other " + std::to_string(notOpen) + " yourself: they go to their places" :
                      "Opening " + l.name + ": the windows go to their places", false, 4);
    }
    void renderLayouts() {
        Scroll& s = sc[kLayoutsPage];
        const float x0 = kCX, x1 = kCXR;
        float y = 12;
        {   // what's out now, and Save
            const float sy = kTop + y - s.pos, h = 104;
            cv.rect(x0, sy, x1, sy + h, kR, kSurface);
            body.draw(cv, x0 + kPad, sy + 22, "Save the windows you have out", kText, x1 - 320);
            small.draw(cv, x0 + kPad, sy + 62, liveCount == 0 ? std::string("No windows in the world right now") :
                       std::to_string(liveCount) + (liveCount == 1 ? " window in the world right now" : " windows in the world right now"), kMuted, x1 - 320);
            const std::string b = "Save Current";
            button(x1 - kPad - (label.width(b) + 2 * kBtnPad), y + (h - kCtlH) * 0.5f, b.c_str(), kLayCaptureId, liveCount > 0);
            y += h + kGap;
        }
        constexpr float rowH = kPad + kListH + kPad;
        for (size_t i = 0; i < layouts.size(); ++i, y += rowH + kGapS) {
            const Layout& l = layouts[i];
            const float sy = kTop + y - s.pos;
            if (sy + rowH < kTop || sy > H) continue;
            const int base = kLayId + static_cast<int>(i) * 8;
            cv.rect(x0, sy, x1, sy + rowH, kR, kSurface);
            const float cy = sy + rowH * 0.5f;
            // right to left: delete, Rename, Open
            const float dx1 = x1 - kPad, dx0 = dx1 - kCtlH;
            cv.rect(dx0, cy - kCtlH * 0.5f, dx1, cy + kCtlH * 0.5f, kR, hotHover == base + 2 ? 0x4c3840 : kSurfaceHi);
            label.drawMid(cv, dx0 + (kCtlH - label.width("×")) * 0.5f, cy, "×", hotHover == base + 2 ? kText : kMuted);
            addHot(dx0, cy - kCtlH * 0.5f, dx1, cy + kCtlH * 0.5f, base + 2, true);
            const float rw = label.width("Rename") + 2 * kBtnPad, ow = label.width("Open") + 2 * kBtnPad;
            const float rx0 = dx0 - kGapS - rw, ox0 = rx0 - kGapS - ow;
            button(rx0, cy - kCtlH * 0.5f + s.pos - kTop, "Rename", base + 1, true);
            button(ox0, cy - kCtlH * 0.5f + s.pos - kTop, "Open", base + 0, !l.windows.empty());
            body.drawMid(cv, x0 + kPad, cy - 14, l.name, kText, ox0 - kGap);
            small.drawMid(cv, x0 + kPad, cy + 18, layoutSummary(l), kMuted, ox0 - kGap);
        }
        if (layouts.empty()) { body.draw(cv, x0 + 4, kTop + y + 4 - s.pos, "No layouts yet", kMuted); y += 40; }
        y += kGap - kGapS;
        for (const auto& t : small.wrap("Float windows from SteamVR's dashboard and put them where you like (on app spots too), then "
                                        "Save Current. Open puts them back: windows already open move to their places, Steam games "
                                        "that aren't open are started, and anything else goes to its place once you open it.", x1 - x0 - 8)) {
            small.draw(cv, x0 + 4, kTop + y - s.pos, t, kFaint);
            y += 26;
        }
        s.content = y + 40;
    }
    void layoutsClick(int id) {
        if (id == kLayCaptureId) { captureLayout(); return; }
        const int row = (id - kLayId) / 8, part = (id - kLayId) % 8;
        if (row < 0 || static_cast<size_t>(row) >= layouts.size()) return;
        switch (part) {
            case 0: openLayout(layouts[row]); break;
            case 1: keyboardLayout = row; keyboardSearch = false; wantKeyboard = true; break;
            case 2: {
                std::error_code ec;
                const std::string name = layouts[row].name;
                if (!fs::remove(layouts[row].file, ec) || ec) { say("Couldn't delete " + name, true); break; }
                loadLayouts();
                say("Deleted " + name);
                break;
            }
            default: break;
        }
    }
    void renameLayout(int row, const std::string& name) {
        if (row < 0 || static_cast<size_t>(row) >= layouts.size() || name.empty()) return;
        Layout l = layouts[row];
        l.name = name.substr(0, 80);
        for (char& ch : l.name) if (ch == '\n' || ch == '\r') ch = ' ';
        if (!saveLayout(l)) { say("Couldn't rename the layout", true); return; }   // (the list keeps what's on disk)
        layouts[row] = std::move(l);
    }

    void renderApps() {
        constexpr float rowHeight = 62;
        const float x0 = kCX, x1 = kCXR;
        float y = kTop + 12 - sc[kAppsPage].pos;
        if (apps.empty()) body.draw(cv, x0, y + 12, "No installed Steam apps found", kMuted);
        for (size_t i = 0; i < apps.size(); ++i, y += rowHeight + kGapS) {
            if (y + rowHeight < kTop || y > H) continue;
            const int id = kAppRowId + static_cast<int>(i);
            const bool hover = id == hotHover;
            cv.rect(x0, y, x1, y + rowHeight, kR, hover ? kSurfaceHi : kSurface);
            body.drawMid(cv, x0 + 22, y + rowHeight * 0.5f, apps[i].name, kText, x1 - 116);
            label.drawMid(cv, x1 - 26 - label.width("Open"), y + rowHeight * 0.5f, "Open", hover ? kText : kMuted);
            addHot(x0, y, x1, y + rowHeight, id, true);
        }
        sc[kAppsPage].content = 38 + apps.size() * (rowHeight + kGapS);
    }

    // ── The whole panel ──
    // The sidebar: where you are and what else there is, like a desktop app's. ids kNavId + item.
    static constexpr int kNavId = 9500;
    struct NavItem { const char* name; int page, cat, icon; const char* section; };
    std::vector<NavItem> navItems() const {
        std::vector<NavItem> v;
        v.push_back({"Environments", 0, -1, 0, nullptr});
        v.push_back({"Schedule", kSchedulePage, -1, 10, nullptr});
        v.push_back({"Layouts", kLayoutsPage, -1, 11, nullptr});
        if (shell) v.push_back({"Apps", kAppsPage, -1, 1, nullptr});
        for (int c = 0; c < kCatCount; ++c) v.push_back({kCatNames[c], 1, c, 2 + c, c == 0 ? "SETTINGS" : nullptr});
        {
            const size_t ups = updatesFor().size();
            static std::string ghLabel;
            ghLabel = ups ? "Get from GitHub (" + std::to_string(ups) + (ups == 1 ? " update)" : " updates)") : std::string("Get from GitHub");
            v.push_back({ghLabel.c_str(), kGitHubPage, -1, 9, "MORE ENVIRONMENTS"});
        }
        v.push_back({"Import", 3, -1, 8, nullptr});
        v.push_back({"Diagnostics", 2, -1, 7, "TOOLS"});
        return v;
    }
    bool navOn(const NavItem& n) const { return page == n.page && (n.page != 1 || n.cat == settingsCat); }
    void navTo(const NavItem& n) {
        if (navOn(n)) return;
        hotHover = -1;
        if (n.page == 3) { openImport(); return; }
        if (n.page == kGitHubPage && !onlineLooked) lookOnline();
        if (n.page == kGitHubPage) ghOpen = -1;
        if (n.page == kAppsPage) apps = steamlibrary::installed();
        if (n.page == 2) { info = readDebugInfo(); refreshStorage(); }
        if (n.page == kSchedulePage) schedPick = -1;
        if (n.page == 1) { settingsCat = n.cat; sc[1] = Scroll(); }
        page = n.page;
        sc[page].active = now - 10;
    }
    void sidebar() {
        constexpr uint32_t kSidebar = 0x101010;
        cv.rect(0, 0, kSide, H, 0, kSidebar);
        cv.rect(kSide - 1, 0, kSide, H, 0, kLine);
        // The app: its logo, name and how Frame Home is doing.
        if (logo.rgba.empty()) logo = fit(decodeBytes(std::vector<uint8_t>(kLogoPng, kLogoPng + kLogoPngSize)), 44, 44);
        cv.blit(logo, 24, 26, 10, 10);
        head.drawMid(cv, 84, 40, "Frame Home", kText, kSide - 16);
        const char* state = "";
        uint32_t dot = kFaint;
        switch (home) {
            case Home::Running: state = "Running"; dot = 0x5cc26a; break;
            case Home::Stopped: state = "Not running"; dot = kError; break;
            case Home::TurnedOff: state = "Turned off"; dot = kError; break;
            case Home::Failed: state = "Showing Aurora"; dot = kError; break;
            case Home::Restarting: state = "Restarting…"; dot = kAccent; break;
            case Home::SteamVR: state = "SteamVR's environment"; dot = 0x6aa6e8; break;
        }
        cv.rect(84, 61, 92, 69, 4, dot);
        small.drawMid(cv, 100, 65, state, kMuted, kSide - 16);
        // The pages.
        const std::vector<NavItem> items = navItems();
        std::vector<float> top(items.size());
        float y = 104, onY = -1;
        for (size_t i = 0; i < items.size(); ++i) {   // (where each item is, and the one that's on)
            if (items[i].section) y += kGapLabel + 20 + kGapS;
            top[i] = y;
            if (navOn(items[i])) onY = y;
            y += kCtlH;
        }
        // The highlight slides to the page that's on (none on: none shown, and it slides from where it was last).
        const float hy = onY >= 0 ? navY.to(onY) : -1000;
        for (size_t i = 0; i < items.size(); ++i) {   // hover first: the highlight slides over it
            const int id = kNavId + static_cast<int>(i);
            if (const float hov = navOn(items[i]) ? 0.0f : hv(id); hov > 0) cv.rect(14, top[i], kSide - 14, top[i] + kCtlH, kR, kSurface, hov);
        }
        if (onY >= 0) { cv.rect(14, hy, kSide - 14, hy + kCtlH, kR, kSurfaceHi); cv.rect(14, hy + 10, 17, hy + kCtlH - 10, 1.5f, kAccent); }
        for (size_t i = 0; i < items.size(); ++i) {
            const NavItem& n = items[i];
            if (n.section) tiny.drawMid(cv, 28, top[i] - 20 - kGapS + 10, n.section, kFaint);
            const int id = kNavId + static_cast<int>(i);
            const float y0 = top[i], y1 = y0 + kCtlH;
            const float on = std::clamp(1 - std::abs(hy - y0) / kCtlH, 0.0f, 1.0f);   // (lit as the highlight reaches it)
            const float hov = hoverE.count(id) ? hoverE[id].cur : 0.0f;
            label.drawMid(cv, 32, (y0 + y1) * 0.5f, n.name, mix(mix(kMuted, 0xdcd9e4, hov), kText, on), kSide - 20);
            addHot(14, y0, kSide - 14, y1, id, false);
        }
        const std::string version = std::string("Version ") + FRAME_VERSION_BASE;
        tiny.drawMid(cv, 28, H - 30, version, kFaint);
    }
    void titleBar() {
        std::string t, sub;
        switch (page) {
            case 0: t = "Environments"; sub = envs.empty() ? "Nothing installed yet" : std::to_string(envs.size()) + (envs.size() == 1 ? " environment" : " environments"); break;
            case 1: t = kCatNames[settingsCat]; sub = kCatSubs[settingsCat]; break;
            case 2: t = "Diagnostics"; sub = "What Frame Home is doing, and views for finding what's slow"; break;
            case 3: t = "Import"; sub = "From Downloads, the desktop or a USB drive"; break;
            case kGitHubPage: {
                t = "Get from GitHub";
                const size_t ups = updatesFor().size();
                sub = online.empty() ? "Environments shared in GitHub repos"
                    : std::to_string(online.size()) + " found, each checked to be a real environment" +
                      (ups ? "  \u00b7  " + std::to_string(ups) + (ups == 1 ? " update" : " updates") : std::string());
                break;
            }
            case kSchedulePage: t = "Schedule"; sub = "A different environment for different times of day"; break;
            case kLayoutsPage: t = "Layouts"; sub = "Your windows, saved where you put them"; break;
            default: t = "Apps"; sub = "Your installed Steam apps"; break;
        }
        const float vt = viewT(), ve = 1 - (1 - vt) * (1 - vt) * (1 - vt);   // (a new page's name fades in with it)
        title.drawMid(cv, kCX, 46 + (1 - ve) * 6, t, kText, kCXR - 420, ve);
        small.drawMid(cv, kCX + 2, 84 + (1 - ve) * 6, sub, kFaint, kCXR - 420, ve);
        float right = kCXR;
        if (shell) {   // the window's close button
            const float cx0 = right - kCtlH;
            cv.rect(cx0, 56 - kCtlH * 0.5f, right, 56 + kCtlH * 0.5f, kR, hotHover == kCloseWindowId ? 0x4c3840 : kSurfaceHi);
            label.drawMid(cv, cx0 + (kCtlH - label.width("×")) * 0.5f, 56, "×", kText);
            addHot(cx0, 56 - kCtlH * 0.5f, right, 56 + kCtlH * 0.5f, kCloseWindowId, false);
            right = cx0 - kGapS;
        }
        homeControl(right, 56);
        cv.rect(kSide, kTop - 1, W, kTop, 0, kLine, sc[page].pos > 1 ? 1.0f : 0.0f);
    }
    void render() {
        hots.clear();
        cv.noClip();
        cv.clear(kBg);
        for (auto& [k, e] : hoverE) e.target = 0;   // (hv: drawn and hovered this frame sets it back to 1)
        if (const int64_t v = currentView(); v != viewKey) {   // a new page: it comes in (not the first one shown)
            if (viewKey != -1) viewAt = now;
            viewKey = v;
        }
        const float vt = viewT(), ve = 1 - (1 - vt) * (1 - vt) * (1 - vt);   // (ease out)
        // The page, scrolled, under the title bar and beside the sidebar; a new one drawn a little low at first.
        cv.clip(kSide, kTop, W, H);
        const float rise = (1 - ve) * 14, scrolled = sc[page].pos;
        sc[page].pos -= rise;
        if (page == 0) renderEnvs(); else if (page == 1) renderSettings(); else if (page == 2) renderDebug(); else if (page == kAppsPage) renderApps();
        else if (page == kGitHubPage) renderGitHub(); else if (page == kSchedulePage) renderSchedule();
        else if (page == kLayoutsPage) renderLayouts(); else renderImport();
        sc[page].pos = scrolled + (sc[page].pos - (scrolled - rise));   // (kept anything the page did to its scroll)
        if (ve < 1) cv.rect(kSide, kTop, W, H, 0, kBg, 1 - ve);       // ...and faded in
        cv.fade(kSide, H - 28, W, H, kBg, 0.0f, maxScroll(page) - sc[page].pos > 2 ? 0.9f : 0.0f);   // more below
        cv.fade(kSide, kTop, W, kTop + 22, 0x000000, sc[page].pos > 1 ? 0.35f : 0.0f, 0.0f);      // shadow under the title bar
        scrollbar();
        cv.noClip();
        sidebar();
        titleBar();
        drawToast();
        // What's under the pointer may have moved (scrolling): hover follows on the next frame.
        const int h = pointerIn && !dragging ? hotAt(mx, my) : -1;
        needRedraw = h != hotHover;
        hotHover = h;
    }
    // Frame Home's state and its button, right-aligned at x1. Running: a neutral Restart (it reloads the home from
    // its file). Not running, or turned off by the layer's crash guard: Start / Turn On, the page's one primary
    // action. Restarting: shown, not clickable.
    void homeControl(float x1, float cy) {
        const char* text = "";
        const char* button = "";
        bool enabled = true, primary = false;
        switch (home) {
            case Home::SteamVR: text = steamVrMode == 0 ? "Using SteamVR's Image Reprojection" : "Using SteamVR's Aurora"; button = "Use Frame Home"; primary = true; break;
            case Home::Running: text = "Frame Home is running"; button = "Restart Frame Home"; break;
            case Home::Stopped: text = "Frame Home isn't running"; button = "Start Frame Home"; primary = true; break;
            case Home::Restarting: text = ""; button = "Restarting…"; enabled = false; break;
            case Home::TurnedOff: text = "Off: it failed to start twice"; button = "Turn Frame Home On"; primary = true; break;
            case Home::Failed: text = "Frame Home kept stopping: showing Aurora"; button = "Try Frame Home Again"; primary = true; break;
        }
        const float bw = label.width(button) + 2 * kBtnPad, bx0 = x1 - bw, by0 = cy - kCtlH * 0.5f, by1 = cy + kCtlH * 0.5f;
        const float hov = enabled ? hv(kHomeId) : 0.0f;
        const uint32_t fill = !enabled ? kSurface : primary ? mix(kAccent, kAccentHi, hov) : mix(kSurfaceHi, 0x34363b, hov);
        cv.rect(bx0, by0, x1, by1, kR, fill);
        label.drawMid(cv, bx0 + kBtnPad, cy, button, !enabled ? kFaint : primary ? kOnAccent : kText);
        if (enabled) addHot(bx0, by0, x1, by1, kHomeId, false);
        const Updates::State us = g_updates.get();
        if (us == Updates::State::Available || us == Updates::State::Updating) {   // in place of the state's text
            const bool can = us == Updates::State::Available;
            const float uh = can ? hv(kUpdateId) : 0.0f;
            const char* ub = can ? "Update Frame Home" : "Updating…";
            const float ux1 = bx0 - kGapS, ux0 = ux1 - label.width(ub) - 2 * kBtnPad;
            cv.rect(ux0, by0, ux1, by1, kR, !can ? kSurface : mix(kSurfaceHi, 0x34363b, uh));
            label.drawMid(cv, ux0 + kBtnPad, cy, ub, can ? kText : kFaint);
            if (can) {
                cv.rect(ux1 - 14, by0 + 10, ux1 - 8, by0 + 16, 3, kAccent);   // a dot: something new
                addHot(ux0, by0, ux1, by1, kUpdateId, false);
            }
            return;
        }
        (void)text;   // (the sidebar says how Frame Home is doing)
    }
    void scrollbar() {
        const Scroll& s = sc[page];
        const float m = maxScroll(page);
        if (m <= 0) return;
        const float trackY0 = kTop + 10, trackY1 = H - 10, track = trackY1 - trackY0;
        const float len = std::max(56.0f, track * viewH() / s.content);
        const float t = std::clamp(s.pos / m, 0.0f, 1.0f);
        // past the ends (rubber band) the thumb shrinks
        const float over = s.pos < 0 ? -s.pos : s.pos > m ? s.pos - m : 0.0f;
        const float l = std::max(24.0f, len - over * 0.5f);
        const float y0 = trackY0 + (track - l) * t;
        const double since = now - s.active;
        const bool hot = since < 0.8 || dragging;
        const float a = hot ? 0.55f : since < 1.2 ? 0.55f - static_cast<float>(since - 0.8) / 0.4f * 0.3f : 0.25f;
        const float x1 = W - 10, x0 = x1 - (hot ? 8 : 6);
        cv.rect(x0, trackY0, x1, trackY1, 4, 0xffffff, 0.05f);
        cv.rect(x0, y0, x1, y0 + l, 4, 0xffffff, a);
    }
    void drawToast() {
        if (toast.empty()) return;
        const float a = static_cast<float>(std::clamp(std::min((toastUntil - now) / 0.25, 1.0), 0.0, 1.0));
        const float tw = body.width(toast) + 56, y1 = H - 24, y0 = y1 - 52;
        const float mid = (kSide + W) * 0.5f;
        cv.rect(mid - tw * 0.5f, y0, mid + tw * 0.5f, y1, kR, toastError ? kError : 0x2c2e33, 0.97f * a);
        body.drawMid(cv, mid - tw * 0.5f + 28, (y0 + y1) * 0.5f, toast, kText, 1e9f, a);
    }

    // ── Actions ──
    void loadFonts() {
        // The Frame's fonts (SteamOS) first, then Windows' own (Segoe UI, Arial) so the panel has real text on a PC —
        // without them nothing drew. Each weight tries its best match, then lighter/heavier stand-ins.
        std::string win = "C:\\Windows\\Fonts\\";
        if (const char* r = std::getenv("SystemRoot"); r && *r) win = std::string(r) + "\\Fonts\\";
        const std::string lb = "/usr/share/fonts/noto/NotoSans-Bold.ttf", ls = "/usr/share/fonts/noto/NotoSans-SemiBold.ttf",
                          lm = "/usr/share/fonts/noto/NotoSans-Medium.ttf", lr = "/usr/share/fonts/noto/NotoSans-Regular.ttf",
                          ldB = "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf", ld = "/usr/share/fonts/TTF/DejaVuSans.ttf";
        const std::string wb = win + "segoeuib.ttf", wsb = win + "segoeuisb.ttf", wr = win + "segoeui.ttf",
                          wab = win + "arialbd.ttf", wa = win + "arial.ttf";
        // (and Fedora's Noto, for --render on a Linux PC)
        const std::string fb = "/usr/share/fonts/google-noto/NotoSans-Bold.ttf", fs = "/usr/share/fonts/google-noto/NotoSans-SemiBold.ttf",
                          fm = "/usr/share/fonts/google-noto/NotoSans-Medium.ttf", fr = "/usr/share/fonts/google-noto/NotoSans-Regular.ttf";
        const std::vector<std::string> bold{lb, fb, ldB, wb, wab, ld, wa}, semi{ls, fs, lb, wsb, wb, ldB, wab},
            medium{lm, fm, ls, lb, wr, wsb, ld, wa}, regular{lr, fr, wr, ld, wa}, heavy{lb, fb, ldB, wb, wab, ld, wa};
        title.load(bold, 44);
        head.load(semi, 30);
        body.load(medium, 26);
        label.load(medium, 22);
        small.load(regular, 20);
        tiny.load(semi, 17);
        glyphFont.load(heavy, 96);
    }
    // Saves the settings like Frame Home expects (whole file, renamed into place: it applies them live).
    void saveSettings(const PerfSettings& before) {
        bool ok;
        {
            std::ofstream out(rootDir() / "settings.json.part");
            out << perf.toJson();
            out.close();
            ok = !out.fail();
        }
        std::error_code ec;
        if (ok) fs::rename(rootDir() / "settings.json.part", rootDir() / "settings.json", ec);
        if (!ok || ec) { perf = before; say("Couldn't save (is ~/frame-home writable?)", true, 3); }
        else say(perf.needsRestart(before) ? "Saved · Frame Home restarts with it" : "Saved");
    }
    // debug.json, the same way (Frame Home applies it within a second).
    bool saveDebug(const DebugSettings& before, const char* done) {
        bool ok;
        {
            std::ofstream out(rootDir() / "debug.json.part");
            out << dbg.toJson();
            out.close();
            ok = !out.fail();
        }
        std::error_code ec;
        if (ok) fs::rename(rootDir() / "debug.json.part", rootDir() / "debug.json", ec);
        if (!ok || ec) { dbg = before; say("Couldn't save (is ~/frame-home writable?)", true, 3); return false; }
        say(done);
        return true;
    }
    // Deletes card i (after "Delete?" was answered), then shows what's left.
    void removeEnv(size_t i) {
        const Env e = envs[i];
        const DeleteResult r = deleteEnv(e, envs, true);
        confirmKey.clear();                    // (or the same name sent again later would come back asking "Delete?")
        if (!r.ok && r.removed.empty()) { say("Couldn't delete " + e.name + (r.error.empty() ? "" : " (" + r.error + ")"), true, 4); return; }
        envs = scanEnvs();
        current = currentKey();
        hoverT.assign(envs.size(), 0.0f);
        if (switchingKey == e.key) switchingKey.clear();
        sc[0].content = envContent();
        sc[0].target = std::clamp(sc[0].target, 0.0f, maxScroll(0));
        hotHover = -1;
        if (!r.ok) { say("Partly deleted " + e.name + " (" + r.error + ")", true, 4); return; }
        say("Deleted " + e.name + (r.currentChanged && !r.newCurrent.empty() ? "  ·  now showing " + r.newCurrent : ""), false, 3);
    }
    void click(int id) {
        if (!confirmKey.empty()) {   // asking "Delete?": its buttons answer; a click on the card itself does nothing
            const int c = cardOf(id);
            const bool same = c >= 0 && static_cast<size_t>(c) < envs.size() && envs[c].key == confirmKey;
            if (same && id >= kDelId && id < kDelId + kIdSpan) { removeEnv(static_cast<size_t>(c)); return; }
            confirmKey.clear();
            if (same) return;        // Cancel, or the card
        }
        if (id == kCloseWindowId) { closeWindowAsked = true; return; }
        if (id >= kClearCacheId && id < kClearCacheId + 10000) { if (page == 2) clearCache(static_cast<size_t>(id - kClearCacheId)); return; }
        if (id == kDiagSaveId) { saveDiagnostics(); return; }
        if (id == kSteamVrId) { steamVrAsked = 1; return; }
        if (id == kSteamVrImageId) { steamVrAsked = 0; return; }
        if (id == kHomeId) {
            if (home != Home::Restarting) restartAsked = true;
            return;
        }
        if (id == kUpdateId) {
            if (g_updates.install()) say("Updating Frame Home: it restarts in a moment", false, 6);
            else say("Still checking for updates: try again in a moment", false, 3);
            return;
        }
        if (id >= kNavId && id < kNavId + 32) {
            const std::vector<NavItem> items = navItems();
            if (static_cast<size_t>(id - kNavId) < items.size()) navTo(items[id - kNavId]);
            return;
        }
        if (page == kLayoutsPage && (id == kLayCaptureId || (id >= kLayId && id < kLayId + 10000))) {
            layoutsClick(id);
            return;
        }
        if (page == kSchedulePage && (id == kSchedOnId || id == kSchedAddId || id == kSchedBackId || (id >= kSchedId && id < kSchedPickId + 100000))) {
            scheduleClick(id);
            return;
        }
        if (id == kImportCardId) { openImport(); return; }
        if (id == kImportBackId) { page = 0; hotHover = -1; return; }
        if (id == kImportAgainId) { lookForImports(); return; }
        if (id == kGhAgainId) { lookOnline(); return; }
        if (id == kGhAddId) { wantKeyboard = true; keyboardSearch = false; keyboardLayout = -1; return; }
        if (id == kGhSearchId) { wantKeyboard = true; keyboardSearch = true; keyboardLayout = -1; return; }
        if (id == kGhClearId) { ghQuery.clear(); sc[kGitHubPage].pos = sc[kGitHubPage].target = 0; return; }
        if (id == kGhBackId) { ghOpen = -1; hotHover = -1; sc[kGitHubPage].pos = sc[kGitHubPage].target = ghListPos; return; }
        if (id >= kGhSortId && id < kGhSortId + 3) { ghSort = id - kGhSortId; return; }
        if (id >= kGhGetId && id < kGhGetId + 20000) { if (page == kGitHubPage) getOnline(static_cast<size_t>(id - kGhGetId)); return; }
        if (id >= kGhRemoveId) {
            const size_t i = static_cast<size_t>(id - kGhRemoveId);
            if (page == kGitHubPage && i > 0 && i < sources.size()) {
                const std::string r = sources[i];
                if (removeSource(r)) {
                    sources = onlineSources();
                    std::vector<OnlineEnv> kept = online;
                    kept.erase(std::remove_if(kept.begin(), kept.end(), [&](const OnlineEnv& e) { return sameRepo(e.repo, r); }), kept.end());
                    setOnline(std::move(kept));
                    say("Removed " + r);
                } else say("Couldn't save the list", true);
            }
            return;
        }
        if (id >= kGhRowId) {   // an environment's row: its own page
            if (page == kGitHubPage && static_cast<size_t>(id - kGhRowId) < online.size()) {
                ghListPos = sc[kGitHubPage].pos;
                ghOpen = id - kGhRowId;
                hotHover = -1;
                sc[kGitHubPage].pos = sc[kGitHubPage].target = 0;
            }
            return;
        }
        if (id >= kAppRowId) {
            const size_t index = static_cast<size_t>(id - kAppRowId);
            if (shell && page == kAppsPage && index < apps.size()) {
                const auto& app = apps[index];
                if (steamlibrary::launch(app)) { say("Opening " + app.name); closeWindowAsked = true; }
                else say("Couldn't open " + app.name, true);
            }
            return;
        }
        if (id == 9003 && shell) {
            apps = steamlibrary::installed();
            page = kAppsPage;
            hotHover = -1;
            return;
        }
        if (id >= kImportRowId) { if (page == 3) startImport(static_cast<size_t>(id - kImportRowId)); return; }
        if (id >= 9000 && id < 9003) {
            if (page != id - 9000) { page = id - 9000; hotHover = -1; sc[page].active = now - 10; if (page == 2) info = readDebugInfo(); }
            return;
        }
        if (id >= kTrashId && id < kTrashId + kIdSpan) {
            const size_t i = static_cast<size_t>(id - kTrashId);
            if (page != 0 || i >= envs.size()) return;
            confirmKey = envs[i].key;
            confirmStart = now;
            return;
        }
        if (id >= kCardId && id < kCardId + kIdSpan) {
            const size_t i = static_cast<size_t>(id - kCardId);
            if (page != 0 || i >= envs.size()) return;
            const Env& e = envs[i];
            if (e.tooNew) {   // (it wouldn't load)
                say("Made with " + (e.madeWith == "?" ? std::string("an unknown version") : e.madeWith) + ": update Frame Home to open it", true, 5);
                return;
            }
            if (!switchingKey.empty() && switchingKey == e.key) return;
            if (!e.files.empty() && problems.count(e.files.front())) {   // didn't work last time: chosen again, tried again
                clearProblem(e.files.front());
                problems.erase(e.files.front());
                LOG("%s chosen again: trying it", e.name.c_str());
                if (e.key == current) {
                    retryAsked = true;
                    // (Frame Home skips a home that failed until its file changes: a restart forgets that)
                    if (home != Home::Restarting) restartAsked = true;
                    switchingKey = e.key; switchStart = now; switchUntil = now + 3.2;
                    say("Trying " + e.name + " again");
                    return;
                }
            }
            if (e.key == current && switchingKey.empty() && home != Home::SteamVR) { say("Already showing " + e.name); return; }
            if (!setCurrent(e)) { say("Couldn't switch (is ~/frame-home writable?)", true, 3); return; }
            current = currentKey();
            if (home == Home::SteamVR) restartAsked = true;
            // Frame Home fades out, loads and fades in: a few seconds.
            switchingKey = e.key;
            switchStart = now;
            switchUntil = now + 3.2;
            return;
        }
        if (id == kShotId) {
            const DebugSettings before = dbg;
            dbg.shot = static_cast<int>(std::time(nullptr));   // a request newer than Frame Home's start
            saveDebug(before, "Saving a picture to ~/frame-home/logs");
            return;
        }
        if (id == kDebugOffId) {
            const DebugSettings before = dbg;
            dbg = DebugSettings();
            dbg.shot = before.shot;
            if (!(dbg == before)) saveDebug(before, "Debug views off");
            return;
        }
        const int row = id / 100;
        const bool debugRow = row >= 15 && row <= 19;
        if (page == 1 && id >= 0 && row < kRowCount && !debugRow) {
            const PerfSettings before = perf;
            if (sliderRow(row)) {   // minus / plus: to the next 5% down / up (the track is dragged: onDown)
                const int p = percentOf(row), part = id % 100;
                if (part == 0) setPercent(row, (p - 1) / 5 * 5);
                else if (part == 1) setPercent(row, p / 5 * 5 + 5);
            } else {
                choose(id / 100, id % 100);
            }
            if (!(perf == before)) saveSettings(before);
            if (row == 24 && perf.appWindows == 0) { std::error_code ec; fs::remove(rootDir() / "frame-windows", ec); }
        }
        if (page == 2 && id >= 0 && debugRow) {
            const DebugSettings before = dbg;
            choose(id / 100, id % 100);
            if (!(dbg == before)) saveDebug(before, "Applied");
        }
    }
};

// What Frame Home reports in stats.json (GPU time against the frame budget, the resolution it settled on), as a
// line for the Settings page; empty while it hasn't reported.
std::string statsLine() {
    try {
        const tinyjson::Value st = tinyjson::parse(readText(rootDir() / "stats.json"));
        if (!st.isObject() || !st.has("gpuMs")) return {};
        char line[240];
        const float gpu = st["gpuMs"].asFloat(), budget = st["budgetMs"].asFloat();
        // Over the frame's time, frames come late and the home stutters: say so, and what helps.
        std::snprintf(line, sizeof line, "%s%.1f of %.1f ms a frame, %d x %d per eye (%.0f%%), eye tracking %s", gpu > budget * 1.03f ? "Too slow, lower Resolution: " : "",
                      gpu, budget, static_cast<int>(st["width"].asFloat()), static_cast<int>(st["height"].asFloat()), st["scale"].asFloat() * 100,
                      !st["foveation"].boolVal ? "not used" : st["eyeTracking"].boolVal ? "on" : "waiting for your eyes");
        return line;
    } catch (...) {
        return {};
    }
}

volatile sig_atomic_t g_quit = 0;

// Bundles (.fbundle, fenv_bundle.h) in envs/ become the environments they carry: each is unpacked beside them as
// its own .fenv (an environment already there is kept: the same one is skipped, a different one of the same name
// makes this one "<name> 2.fenv"), then the bundle is deleted, as everything it holds is in envs/ now. One that
// can't be unpacked (damaged, or still being copied in) stays and is tried again once its size or time changes.
void unpackBundles() {
    static std::set<std::string> failed;                // "<file>|<size>|<time>" of bundles that didn't unpack
    std::error_code ec;
    const fs::path envs = homeos::envs();
    for (const auto& e : fs::directory_iterator(envs, ec)) {
        if (!e.is_regular_file(ec) || !isFenvBundlePath(e.path().string())) continue;
        const std::string state = e.path().filename().string() + "|" + std::to_string(e.file_size(ec)) + "|" +
                                  std::to_string(static_cast<long long>(e.last_write_time(ec).time_since_epoch().count()));
        if (failed.count(state)) continue;
        std::vector<std::string> unpacked;
        std::string err;
        const auto t0 = std::chrono::steady_clock::now();
        if (!fenvBundleExtract(e.path().string(), envs.string(), unpacked, err)) {
            LOG("can't unpack the bundle %s: %s", e.path().filename().string().c_str(), err.c_str());
            failed.insert(state);
            continue;
        }
        fs::remove(e.path(), ec);
        LOG("unpacked the bundle %s into %zu environments (%.1f s)", e.path().filename().string().c_str(), unpacked.size(),
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }
}

// New environments are unpacked into the .fenv cache in the background as soon as they appear (a big one takes
// ~10 s on the Frame), so switching to one is as quick as switching back to it. Bundles are opened up first.
void prepareEnvironments() {
    static std::atomic<bool> busy{false}, again{false};
    again = true;                                       // files added while a run is going get a run of their own
    if (busy.exchange(true)) return;
    std::thread([] {
        homeos::lowerPriority(15);
        for (;;) {
        while (again.exchange(false)) try {
        unpackBundles();
        std::error_code ec;
        const std::set<std::string> cleared = readCleared();
        for (const auto& e : fs::directory_iterator(homeos::envs(), ec)) {
            if (e.path().extension() != ".fenv") continue;
            if (cleared.count(e.path().filename().u8string())) continue;   // (its unpacked copy was cleared: on demand only)
            if (std::string why; !roomFor(fenvCacheDir(), e.file_size(ec) * 2, why)) {
                static std::set<std::string> said;
                if (said.insert(e.path().filename().u8string()).second) LOG("not unpacking %s ahead of time: %s", e.path().filename().string().c_str(), why.c_str());
                continue;
            }
            FenvManifest m;
            std::vector<std::string> sources, models;
            std::string edits, err;
            const auto t0 = std::chrono::steady_clock::now();
            if (!fenvExtract(e.path().string(), fenvCacheDir(), m, sources, models, edits, err)) { LOG("can't unpack %s: %s", e.path().filename().string().c_str(), err.c_str()); continue; }
            const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (sec > 0.5) LOG("unpacked %s ahead of time (%.1f s)", e.path().filename().string().c_str(), sec);
        }
        } catch (const std::exception& ex) { LOG("unpacking ahead of time stopped: %s", ex.what()); }   // a damaged file must not kill the panel
        busy = false;
        if (!again || busy.exchange(true)) break;   // asked again just as this run ended: go round once more
        }
    }).detach();
}

// The Steam Frame shell uses ordinary world-space overlays. SteamVR still composites them,
// but its dashboard does not host any part of this interface.
class SpatialShell {
public:
    static constexpr int kBarHeight = 106, kLauncherWidth = 256, kLauncherHeight = 86;

    bool open() {
        vr_ = vr::VROverlay();
        if (!vr_) return false;
        if (!make(window_, "framehome.shell.window", "Frame Shell window", W, H, 2.45f) ||
            !make(bar_, "framehome.shell.taskbar", "Frame Shell taskbar", W, kBarHeight, 2.12f) ||
            !make(launcher_, "framehome.shell.launcher", "Open Frame Shell", kLauncherWidth, kLauncherHeight, 0.30f) ||
            !link_.create()) {
            close();
            return false;
        }
        const vr::HmdMatrix34_t launcherPose = {{{1, 0, 0, -0.44f}, {0, 1, 0, -0.35f}, {0, 0, 1, -1.05f}}};
        vr_->SetOverlayTransformTrackedDeviceRelative(launcher_, vr::k_unTrackedDeviceIndex_Hmd, &launcherPose);
        return true;
    }

    void close() {
        if (!vr_) return;
        link_.capture(false);
        for (const auto overlay : {window_, bar_, launcher_})
            if (overlay) vr_->DestroyOverlay(overlay);
        window_ = bar_ = launcher_ = 0;
    }

    vr::VROverlayHandle_t window() const { return window_; }

    void requestOpen() {
        placeRequested_ = true;
        windowOpen_ = true;
    }

    bool windowEvent(const vr::VREvent_t& event) {
        if (event.eventType == vr::VREvent_MouseButtonDown && event.data.mouse.button == vr::VRMouseButton_Left &&
            std::abs(event.data.mouse.x - W * 0.5f) < 88 && H - event.data.mouse.y < 74) {
            auto device = event.trackedDeviceIndex;
            if (device == vr::k_unTrackedDeviceIndexInvalid || device == vr::k_unTrackedDeviceIndex_Hmd)
                device = vr::VROverlay()->GetPrimaryDashboardDevice();
            if (device == vr::k_unTrackedDeviceIndexInvalid || device == vr::k_unTrackedDeviceIndex_Hmd)
                device = vr::VRSystem()->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_RightHand);
            if (controllerWorld(device, dragStart_)) {
                dragDevice_ = device;
                dragAnchor_ = windowAnchor_;
                return true;
            }
        }
        switch (event.eventType) {
            case vr::VREvent_MouseButtonUp:
                if (dragDevice_ != vr::k_unTrackedDeviceIndexInvalid) {
                    dragDevice_ = vr::k_unTrackedDeviceIndexInvalid;
                    return true;
                }
                break;
            case vr::VREvent_FocusLeave:
            case vr::VREvent_OverlayHidden:
                dragDevice_ = vr::k_unTrackedDeviceIndexInvalid;
                break;
        }
        return dragDevice_ != vr::k_unTrackedDeviceIndexInvalid && event.eventType == vr::VREvent_MouseMove;
    }

    bool tick(Panel& panel, bool dashboard, bool vrGame) {
        link_.read(view_);
        if (link_.takeOpenRequest()) requestOpen();
        if (world_ != view_.world) {
            world_ = view_.world;
            placeRequested_ = true;
        }
        if (panel.closeWindowAsked) {
            panel.closeWindowAsked = false;
            windowOpen_ = false;
        }
        const bool allowed = windowOpen_ && !dashboard && !vrGame && view_.game == 0;
        if (allowed && placeRequested_) placeRequested_ = !anchorInFront();
        if (allowed && anchored_) {
            updateDrag();
            updateTransforms();
        } else {
            dragDevice_ = vr::k_unTrackedDeviceIndexInvalid;
        }
        if (!launcherPainted_) {
            surface_.clear(0x1c2b38);
            surface_.ring(2, 2, kLauncherWidth - 2, kLauncherHeight - 2, 8, 2, 0x627d92);
            panel.body.drawMid(surface_, 24, kLauncherHeight / 2, "Frame Shell", 0xe6f1fa, kLauncherWidth - 20);
            std::array<uint8_t, kLauncherWidth * kLauncherHeight * 4> packed{};
            for (int row = 0; row < kLauncherHeight; ++row)
                std::copy_n(surface_.px.begin() + row * W * 4, kLauncherWidth * 4, packed.begin() + row * kLauncherWidth * 4);
            launcherPainted_ = vr_->SetOverlayRaw(launcher_, packed.data(), kLauncherWidth, kLauncherHeight, 4) == vr::VROverlayError_None;
        }

        const bool wantBar = anchored_ && allowed;
        const bool wantWindow = wantBar && windowOpen_;
        if (wantBar && (barPage_ != panel.page || !barPainted_)) drawTaskbar(panel);
        show(bar_, wantBar, barShown_);
        show(launcher_, allowed && launcherPainted_, launcherShown_);
        if (!wantWindow) show(window_, false, windowShown_);
        const bool changed = wantWindow != wantsWindow_;
        wantsWindow_ = wantWindow;
        if (!wantBar) barPressed_ = -1;
        if (!launcherShown_) launcherPressed_ = false;
        readTaskbar(panel, wantBar);
        readLauncher(launcherShown_);
        updateLaser(allowed);
        link_.capture(laserOverlay_ != vr::k_ulOverlayHandleInvalid);
        return changed;
    }

    bool wantsWindow() const { return wantsWindow_; }

    void publishedWindow() {
        show(window_, wantsWindow_, windowShown_);
    }

private:
    enum Task { Apps, Worlds, Settings, Diagnostics, Recenter, System, TaskCount };
    vr::IVROverlay* vr_ = nullptr;
    vr::VROverlayHandle_t window_ = 0, bar_ = 0, launcher_ = 0;
    Canvas surface_;
    frameshell::Link link_;
    frameshell::View view_;
    vr::HmdMatrix34_t windowAnchor_{}, barAnchor_{}, dragAnchor_{};
    std::array<float, 3> dragStart_{};
    vr::TrackedDeviceIndex_t dragDevice_ = vr::k_unTrackedDeviceIndexInvalid;
    std::array<float, 16> previousRig_{};
    bool windowMoved_ = true;
    uint32_t world_ = 0;
    bool anchored_ = false, placeRequested_ = true, windowOpen_ = true, wantsWindow_ = false;
    bool windowShown_ = false, launcherShown_ = false, barShown_ = false;
    bool launcherPainted_ = false, barPainted_ = false;
    bool launcherPressed_ = false;
    int barPressed_ = -1, barHover_ = -1, barPage_ = -1;
    struct ControllerTip {
        vr::TrackedDeviceIndex_t device = vr::k_unTrackedDeviceIndexInvalid;
        vr::HmdMatrix34_t relative = {{{1,0,0,0}, {0,1,0,0}, {0,0,1,0}}};
        std::chrono::steady_clock::time_point retry{};
    };
    ControllerTip tips_[2];
    vr::VROverlayHandle_t laserOverlay_ = vr::k_ulOverlayHandleInvalid;
    std::chrono::steady_clock::time_point nextAimCheck_{}, keepLaserUntil_{};

    bool make(vr::VROverlayHandle_t& id, const char* key, const char* title, int w, int h, float meters) {
        if (vr_->CreateOverlay(key, title, &id) != vr::VROverlayError_None) return false;
        vr_->SetOverlayWidthInMeters(id, meters);
        vr_->SetOverlayInputMethod(id, vr::VROverlayInputMethod_Mouse);
        const vr::HmdVector2_t scale{{static_cast<float>(w), static_cast<float>(h)}};
        vr_->SetOverlayMouseScale(id, &scale);
        return true;
    }

    void show(vr::VROverlayHandle_t id, bool want, bool& shown) {
        if (want == shown) return;
        if (want) shown = vr_->ShowOverlay(id) == vr::VROverlayError_None;
        else { vr_->HideOverlay(id); shown = false; }
    }

    bool anchorInFront() {
        vr::TrackedDevicePose_t head{};
        vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, &head, 1);
        if (!head.bPoseIsValid) return false;
        const auto& m = head.mDeviceToAbsoluteTracking.m;
        float bx = m[0][2], bz = m[2][2];
        const float length = std::hypot(bx, bz);
        if (!std::isfinite(length) || length < 0.02f ||
            !std::isfinite(m[0][3]) || !std::isfinite(m[1][3]) || !std::isfinite(m[2][3])) return false;
        bx /= length; bz /= length;
        const vr::HmdMatrix34_t front = {{{bz, 0, bx, m[0][3] - 2.4f * bx},
                                        {0, 1, 0, m[1][3] - 0.04f},
                                        {-bx, 0, bz, m[2][3] - 2.4f * bz}}};
        windowAnchor_ = worldapps::transform(view_.rig.data(), front);
        barAnchor_ = windowAnchor_;
        for (int row = 0; row < 3; ++row) barAnchor_.m[row][3] -= 0.90f * windowAnchor_.m[row][1];
        windowMoved_ = true;
        previousRig_ = {};
        return anchored_ = true;
    }

    vr::HmdMatrix34_t aimPose(int hand, vr::TrackedDeviceIndex_t device, const vr::HmdMatrix34_t& tracking,
                              std::chrono::steady_clock::time_point now) {
        auto& tip = tips_[hand];
        if (tip.device != device) {
            tip = {};
            tip.device = device;
        }
        if (now >= tip.retry) {
            tip.retry = now + std::chrono::seconds(2);
            auto* models = vr::VRRenderModels();
            auto* input = vr::VRInput();
            char model[vr::k_unMaxPropertyStringSize]{};
            vr::VRInputValueHandle_t path = vr::k_ulInvalidInputValueHandle;
            const vr::RenderModel_ControllerMode_State_t mode{};
            vr::RenderModel_ComponentState_t component{};
            if (models && input &&
                input->GetInputSourceHandle(hand == 0 ? "/user/hand/left" : "/user/hand/right", &path) == vr::VRInputError_None &&
                vr::VRSystem()->GetStringTrackedDeviceProperty(device, vr::Prop_RenderModelName_String, model, sizeof model) > 1 &&
                models->GetComponentStateForDevicePath(model, vr::k_pch_Controller_Component_Tip, path, &mode, &component))
                tip.relative = component.mTrackingToComponentLocal;
        }
        auto standing = frameshell::identity;
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 4; ++c)
                standing[c * 4 + r] = tracking.m[r][c];
        return worldapps::transform(standing.data(), tip.relative);
    }

    void updateLaser(bool allowed) {
        const auto now = std::chrono::steady_clock::now();
        if (allowed && now < nextAimCheck_) return;
        nextAimCheck_ = now + std::chrono::milliseconds(12);
        vr::VROverlayHandle_t wanted = vr::k_ulOverlayHandleInvalid;
        if (allowed && dragDevice_ != vr::k_unTrackedDeviceIndexInvalid && windowShown_) {
            wanted = window_;
        } else if (allowed) {
            vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
            vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, poses, vr::k_unMaxTrackedDeviceCount);
            float nearest = 8.0f;
            const vr::VROverlayHandle_t targets[] = {windowShown_ ? window_ : 0, barShown_ ? bar_ : 0, launcherShown_ ? launcher_ : 0};
            for (int hand = 0; hand < 2; ++hand) {
                const auto device = vr::VRSystem()->GetTrackedDeviceIndexForControllerRole(
                    hand == 0 ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
                if (device >= vr::k_unMaxTrackedDeviceCount || !poses[device].bPoseIsValid) continue;
                const auto tip = aimPose(hand, device, poses[device].mDeviceToAbsoluteTracking, now);
                vr::VROverlayIntersectionParams_t ray{};
                ray.eOrigin = vr::TrackingUniverseStanding;
                for (int i = 0; i < 3; ++i) {
                    ray.vSource.v[i] = tip.m[i][3];
                    ray.vDirection.v[i] = -tip.m[i][2];
                }
                for (const auto target : targets) {
                    if (!target) continue;
                    vr::VROverlayIntersectionResults_t hit{};
                    if (vr_->ComputeOverlayIntersection(target, &ray, &hit) && hit.fDistance < nearest) {
                        nearest = hit.fDistance;
                        wanted = target;
                    }
                }
            }
        }
        if (wanted) keepLaserUntil_ = now + std::chrono::milliseconds(100);
        else if (allowed && now < keepLaserUntil_) return;
        if (wanted == laserOverlay_) return;
        if (laserOverlay_) vr_->SetOverlayFlag(laserOverlay_, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible, false);
        laserOverlay_ = 0;
        if (wanted && vr_->SetOverlayFlag(wanted, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible, true) == vr::VROverlayError_None)
            laserOverlay_ = wanted;
    }

    bool controllerWorld(vr::TrackedDeviceIndex_t device, std::array<float, 3>& position) const {
        if (device == vr::k_unTrackedDeviceIndex_Hmd || device >= vr::k_unMaxTrackedDeviceCount) return false;
        vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
        vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, poses, device + 1);
        if (!poses[device].bPoseIsValid) return false;
        const auto worldPose = worldapps::transform(view_.rig.data(), poses[device].mDeviceToAbsoluteTracking);
        for (int i = 0; i < 3; ++i) {
            if (!std::isfinite(worldPose.m[i][3])) return false;
            position[i] = worldPose.m[i][3];
        }
        return true;
    }

    void updateDrag() {
        if (dragDevice_ == vr::k_unTrackedDeviceIndexInvalid) return;
        std::array<float, 3> hand{};
        if (!controllerWorld(dragDevice_, hand)) return;
        for (int i = 0; i < 3; ++i) {
            const float next = dragAnchor_.m[i][3] + hand[i] - dragStart_[i];
            if (std::abs(next - windowAnchor_.m[i][3]) < 0.001f) continue;
            windowAnchor_.m[i][3] = next;
            windowMoved_ = true;
        }
    }

    void updateTransforms() {
        const bool rigMoved = previousRig_ != view_.rig;
        if (!rigMoved && !windowMoved_) return;
        previousRig_ = view_.rig;
        auto inverse = frameshell::identity;
        for (int col = 0; col < 3; ++col)
            for (int row = 0; row < 3; ++row)
                inverse[col * 4 + row] = view_.rig[row * 4 + col];
        for (int row = 0; row < 3; ++row)
            inverse[12 + row] = -(inverse[row] * view_.rig[12] + inverse[4 + row] * view_.rig[13] + inverse[8 + row] * view_.rig[14]);
        const auto windowPose = worldapps::transform(inverse.data(), windowAnchor_);
        vr_->SetOverlayTransformAbsolute(window_, vr::TrackingUniverseStanding, &windowPose);
        if (rigMoved) {
            const auto barPose = worldapps::transform(inverse.data(), barAnchor_);
            vr_->SetOverlayTransformAbsolute(bar_, vr::TrackingUniverseStanding, &barPose);
        }
        windowMoved_ = false;
    }

    void drawTaskbar(const Panel& panel) {
        constexpr const char* names[] = {"Apps", "Worlds", "Settings", "Debug", "Recenter", "SteamVR"};
        constexpr int pages[] = {Panel::kAppsPage, 0, 1, 2};
        surface_.clear(0x151d26);
        surface_.rect(0, 0, W, kBarHeight, 0, 0x1c2834);
        surface_.rect(0, 0, W, 2, 0, 0x597084);
        for (int id = 0; id < TaskCount; ++id) {
            const int x0 = id * W / TaskCount + 9, x1 = (id + 1) * W / TaskCount - 9;
            const bool selected = id <= Diagnostics && windowOpen_ && pages[id] == panel.page;
            surface_.rect(x0, 13, x1, kBarHeight - 13, 8, barHover_ == id ? 0x405569 : selected ? 0x314858 : 0x253341);
            if (selected) surface_.rect(x0 + 14, kBarHeight - 19, x1 - 14, kBarHeight - 16, 1, 0x9bcaf2);
            panel.body.drawMid(surface_, (x0 + x1 - panel.body.width(names[id])) * 0.5f, kBarHeight * 0.5f,
                               names[id], selected || barHover_ == id ? 0xf0f7fd : 0xbdcfdf);
        }
        barPainted_ = vr_->SetOverlayRaw(bar_, surface_.px.data(), W, kBarHeight, 4) == vr::VROverlayError_None;
        barPage_ = panel.page;
    }

    void readTaskbar(Panel& panel, bool visible) {
        vr::VREvent_t event{};
        bool redraw = false;
        while (vr_->PollNextOverlayEvent(bar_, &event, sizeof event)) {
            if (!visible) continue;
            if (event.eventType == vr::VREvent_FocusLeave || event.eventType == vr::VREvent_OverlayHidden) {
                barHover_ = barPressed_ = -1;
                redraw = true;
            } else if (event.eventType == vr::VREvent_MouseMove || event.eventType == vr::VREvent_MouseButtonDown ||
                       event.eventType == vr::VREvent_MouseButtonUp) {
                const float x = event.data.mouse.x;
                const int hit = x >= 0 && x < W ? static_cast<int>(x * TaskCount / W) : -1;
                if (barHover_ != hit) { barHover_ = hit; redraw = true; }
                if (event.eventType == vr::VREvent_MouseButtonDown && event.data.mouse.button == vr::VRMouseButton_Left) barPressed_ = hit;
                if (event.eventType != vr::VREvent_MouseButtonUp || event.data.mouse.button != vr::VRMouseButton_Left) continue;
                const int clicked = std::exchange(barPressed_, -1);
                if (clicked != hit || hit < 0) continue;
                if (hit == System) vr_->ShowDashboard("");
                else if (hit == Recenter) requestOpen();
                else {
                    constexpr int pages[] = {Panel::kAppsPage, 0, 1, 2};
                    if (hit == Apps) panel.apps = steamlibrary::installed();
                    if (hit == Diagnostics) panel.info = readDebugInfo();
                    panel.onLeave();
                    panel.page = pages[hit];
                    windowOpen_ = true;
                }
                redraw = true;
            }
        }
        if (redraw) drawTaskbar(panel);
    }

    void readLauncher(bool visible) {
        vr::VREvent_t event{};
        while (vr_->PollNextOverlayEvent(launcher_, &event, sizeof event)) {
            if (!visible) continue;
            switch (event.eventType) {
                case vr::VREvent_FocusLeave:
                case vr::VREvent_OverlayHidden: launcherPressed_ = false; break;
                case vr::VREvent_MouseButtonDown:
                    if (event.data.mouse.button == vr::VRMouseButton_Left) launcherPressed_ = true;
                    break;
                case vr::VREvent_MouseButtonUp:
                    if (event.data.mouse.button == vr::VRMouseButton_Left && std::exchange(launcherPressed_, false)) requestOpen();
                    break;
            }
        }
    }
};

int runPanel(bool spatialPreview) {
    if (!homeos::stderrIsTerminal()) {   // started by SteamVR: messages go to logs/frame-switcher.log
        std::error_code ec;
        fs::create_directories(rootDir() / "logs", ec);
        if (homeos::reopenStderr(rootDir() / "logs" / "frame-switcher.log", "w")) setvbuf(stderr, nullptr, _IOLBF, 0);
    }
    signal(SIGINT, [](int) { g_quit = 1; });
    signal(SIGTERM, [](int) { g_quit = 1; });
    vr::EVRInitError ierr = vr::VRInitError_None;
    vr::VR_Init(&ierr, vr::VRApplication_Overlay);
    if (ierr != vr::VRInitError_None) { LOG("VR_Init: %s", vr::VR_GetVRInitErrorAsEnglishDescription(ierr)); return 1; }
#ifdef __linux__
    calm::start([](int n) { LOG("Steam background work: %d thread(s) moved behind VR", n); });
#endif
    vr::VROverlayHandle_t ov = vr::k_ulOverlayHandleInvalid, icon = vr::k_ulOverlayHandleInvalid;
    SpatialShell spatial;
    Panel panel;
#ifdef __linux__
    panel.shell = spatialPreview && std::getenv("GAMESCOPE_WAYLAND_DISPLAY") && spatial.open();
#endif
    if (panel.shell) {
        ov = spatial.window();
        panel.apps = steamlibrary::installed();
        panel.page = Panel::kAppsPage;
        LOG("Frame Shell: independent window, taskbar and launcher overlays");
    } else {
        const auto error = vr::VROverlay()->CreateDashboardOverlay(kAppKey, "Environments", &ov, &icon);
        if (error != vr::VROverlayError_None) {
            LOG("CreateDashboardOverlay: %s", vr::VROverlay()->GetOverlayErrorNameFromEnum(error));
            vr::VR_Shutdown();
            return 1;
        }
        vr::VROverlay()->SetOverlayWidthInMeters(ov, 2.4f);
        vr::VROverlay()->SetOverlayInputMethod(ov, vr::VROverlayInputMethod_Mouse);
        const vr::HmdVector2_t mouseScale = {{static_cast<float>(W), static_cast<float>(H)}};
        vr::VROverlay()->SetOverlayMouseScale(ov, &mouseScale);
        std::vector<uint8_t> ic(kDashIcon, kDashIcon + sizeof kDashIcon);
        vr::VROverlay()->SetOverlayRaw(icon, ic.data(), kDashIconSize, kDashIconSize, 4);
    }
    panel.loadFonts();
    std::string lastScan;
    auto rescan = [&]() {
        std::error_code ec;
        std::string sig;
        for (const auto& e : fs::directory_iterator(homeos::envs(), ec)) sig += e.path().filename().string() + std::to_string(static_cast<long long>(fs::last_write_time(e.path(), ec).time_since_epoch().count()));
        for (const auto& e : fs::directory_iterator(homeos::thumbs(), ec)) sig += e.path().filename().string() + std::to_string(static_cast<long long>(fs::last_write_time(e.path(), ec).time_since_epoch().count()));
        sig += readText(rootDir() / "pairs.txt") + "|" + currentKey();
        if (sig == lastScan) return false;
        lastScan = sig;
        prepareEnvironments();
        panel.envs = scanEnvs();
        panel.current = currentKey();
        return true;
    };
    rescan();
    panel.loadSchedule();
    panel.loadLayouts();
    panel.perf.fromJson(readText(rootDir() / "settings.json"));
    panel.dbg.fromJson(readText(rootDir() / "debug.json"));
    // With the Steam menu open its controllers are the menu's. Earlier versions took the sticks through SteamVR's
    // overlay input override, which stopped the pointer clicking the dock: turn it back off.
    {
        vr::EVRSettingsError se = vr::VRSettingsError_None;
        if (vr::VRSettings()->GetBool(vr::k_pch_SteamVR_Section, "globalActionSetPriority", &se)) {
            vr::VRSettings()->SetBool(vr::k_pch_SteamVR_Section, "globalActionSetPriority", false, &se);
            LOG("turned SteamVR's overlay input override (globalActionSetPriority) back off");
        }
    }
    // Two ways Frame Home takes SteamVR's environment:
    //  - the system environment (the Steam Frame, and a Linux PC with the compositor layer installed: ~/frame-home/
    //    layer): the layer (layer/frame_home_layer.cpp) draws it in Aurora's place and frame-home --system renders it.
    //    This panel starts with SteamVR, so it keeps that process running and makes sure SteamVR's home app is off.
    //  - SteamVR's home app (a Windows PC, whose compositor isn't Vulkan): SteamVR runs Frame Home itself whenever no
    //    game is open. Here the panel makes sure that's on, and that the moments before Frame Home draws (SteamVR
    //    starting, a game quitting) show the home too: SteamVR's background is a 360-degree picture of it
    //    (keepBackground), with the classic environment instead of Aurora.
    // The compositor layer is installed (the Frame always; a PC once Frame Home is installed there): its folder
    // (rootDir()/layer) is the marker. The layer draws the home in Aurora's place and frame-home --system renders it.
    const bool systemEnv = fs::exists(rootDir() / "layer");
    panel.systemEnvironment = systemEnv;
    const fs::path steamVrEnvironment = rootDir() / "layer" / "steamvr";
    {   // which of SteamVR's own it has (shown on the panel's two buttons)
        vr::EVRSettingsError se = vr::VRSettingsError_None;
        const int mode = vr::VRSettings()->GetInt32(vr::k_pch_SteamVR_Section, "environmentMode", &se);
        if (se == vr::VRSettingsError_None) panel.steamVrMode = mode == 0 ? 0 : 1;
    }
    // (Frame Home uninstalled from a PC: its manifest is gone, and SteamVR's settings are left as the uninstall put them)
    const bool homeInstalled = systemEnv || fs::exists(rootDir() / "frame-home.vrmanifest");
    if (!systemEnv && homeInstalled) {
        vr::EVRSettingsError se = vr::VRSettingsError_None;
        if (!vr::VRSettings()->GetBool(vr::k_pch_SteamVR_Section, "enableHomeApp", &se)) {
            vr::VRSettings()->SetBool(vr::k_pch_SteamVR_Section, "enableHomeApp", true, &se);
            LOG("Frame Home is SteamVR's home app: turned it on");
        }
        if (vr::VRSettings()->GetInt32(vr::k_pch_SteamVR_Section, "environmentMode", &se) != 0)
            vr::VRSettings()->SetInt32(vr::k_pch_SteamVR_Section, "environmentMode", 0, &se);   // the background, not Aurora
    } else if (systemEnv && !fs::exists(steamVrEnvironment)) {
        vr::EVRSettingsError se = vr::VRSettingsError_None;
        if (vr::VRSettings()->GetBool(vr::k_pch_SteamVR_Section, "enableHomeApp", &se)) {
            vr::VRSettings()->SetBool(vr::k_pch_SteamVR_Section, "enableHomeApp", false, &se);
            LOG("Frame Home is the system environment now: SteamVR's home app turned off");
        }
        if (vr::VRSettings()->GetInt32(vr::k_pch_SteamVR_Section, "environmentMode", &se) != 1) {
            vr::VRSettings()->SetInt32(vr::k_pch_SteamVR_Section, "environmentMode", 1, &se);   // Aurora's pipelines are what the layer replaces
        }
    }
    if (systemEnv) {   // its own SteamVR identity (hidden: no list, no dock), so its controller bindings are its own
        const fs::path m = rootDir() / "frame-environment.vrmanifest";
        const std::string lin = (rootDir() / "bin" / "frame-home").string();
        std::string win = (rootDir() / "bin" / "frame-home.exe").string();
        for (size_t i = 0; (i = win.find('\\', i)) != std::string::npos; i += 2) win.replace(i, 1, "\\\\");   // JSON-escape the backslashes
        std::ofstream(m) << "{\n  \"source\": \"builtin\",\n  \"applications\": [ {\n    \"app_key\": \"framehome.environment\",\n"
                            "    \"launch_type\": \"binary\",\n    \"binary_path_linux\": \"" << lin << "\",\n"
                            "    \"binary_path_linux_arm\": \"" << lin << "\",\n    \"binary_path_windows\": \"" << win << "\",\n    \"arguments\": \"--system\",\n"
                            "    \"is_dashboard_overlay\": true,\n    \"is_hidden\": true,\n"
                            "    \"strings\": { \"en_us\": { \"name\": \"Frame Home\", \"description\": \"The environment\" } }\n  } ]\n}\n";
        const vr::EVRApplicationError ae = vr::VRApplications()->AddApplicationManifest(fs::absolute(m).u8string().c_str(), false);
        if (ae != vr::VRApplicationError_None) LOG("registering the environment: %s", vr::VRApplications()->GetApplicationsErrorNameFromEnum(ae));
    }
    homeos::Pid systemPid = 0;
    bool adopted = false;                            // systemPid isn't our child (a panel before this one started it)
    auto lastSpawn = std::chrono::steady_clock::now() - std::chrono::minutes(1);
    // Frame Home crashing again and again (a damaged environment, a GPU reset each time it's drawn): after 3 in 3
    // minutes it isn't started again, and SteamVR's Aurora, the default, stays. Tried again from the panel's button
    // or by choosing another environment.
    std::vector<std::chrono::steady_clock::time_point> crashes;
    bool gaveUp = false;
    std::string gaveUpOn;                  // the environment chosen when it gave up
    // A crash, said with what Frame Home was doing (its phase file: loading or showing which environment) and how it
    // ended (gpuReset: exit 75, the GPU was reset).
    auto crashed = [&](std::chrono::steady_clock::time_point now, bool gpuReset) {
        const std::string phase = readText(rootDir() / "phase");
        const size_t tab = phase.find('\t');
        const std::string doing = tab == std::string::npos ? "" : phase.substr(0, tab);
        std::string file = tab == std::string::npos ? "" : phase.substr(tab + 1);
        while (!file.empty() && (file.back() == '\n' || file.back() == '\r')) file.pop_back();
        if (file.empty()) file = firstLine(panel.current);
        std::string name = file;
        for (const Env& v : panel.envs) if (!v.files.empty() && v.files.front() == file) name = v.name;
        const std::string what = (gpuReset ? "The GPU was reset" : "Frame Home stopped") +
                                 (doing == "loading" ? " while loading " + name : !name.empty() ? " while showing " + name : std::string());
        crashes.push_back(now);
        crashes.erase(std::remove_if(crashes.begin(), crashes.end(), [&](auto t) { return now - t > std::chrono::minutes(3); }), crashes.end());
        panel.now = Panel::clockNow();
        if (crashes.size() >= 3 && !gaveUp) {
            gaveUp = true;
            gaveUpOn = panel.current;
            LOG("frame-home --system stopped %zu times in 3 minutes (%s): not starting it again (SteamVR's Aurora shows)", crashes.size(), what.c_str());
            setProblem(file, "crash", what);
            panel.problems = readProblems();
            if (!panel.scheduleBack(file)) panel.say(what + " 3 times, so SteamVR's Aurora is showing", true, 10);
        } else {
            panel.say(what + ": starting it again", true, 6);
        }
    };
    // Frame Home stopped again and again with the chosen environment last time: not started with it again (Aurora)
    // until it's chosen again, or another one is.
    panel.problems = readProblems();
    if (const auto it = panel.problems.find(firstLine(panel.current)); systemEnv && it != panel.problems.end() && it->second.kind == "crash") {
        gaveUp = true;
        gaveUpOn = panel.current;
        LOG("%s stopped Frame Home last time: SteamVR's Aurora until it's chosen again", it->first.c_str());
    }
    auto tryAgain = [&](const char* why) {
        if (!gaveUp) return;
        gaveUp = false;
        crashes.clear();
        LOG("trying Frame Home again (%s)", why);
    };
    auto keepSystem = [&](std::chrono::steady_clock::time_point now) {
        if (!systemEnv) {   // SteamVR's home app: SteamVR starts it, but not again after it stopped on its own (a crash):
                            // when nothing else is in VR, have it started (at most every 5 s)
            if (!homeInstalled || now - lastSpawn < std::chrono::seconds(5) || !homeos::runningCopies("frame-home").empty()) return;
            if (vr::VRApplications()->GetSceneApplicationState() != vr::EVRSceneApplicationState_None) return;   // a game, or one starting / quitting
            lastSpawn = now;
            const vr::EVRApplicationError le = vr::VRApplications()->LaunchApplication("openvr.tool.steamvr_environments");
            LOG("Frame Home wasn't running: started it (%s)", vr::VRApplications()->GetApplicationsErrorNameFromEnum(le));
            return;
        }
#ifndef _WIN32
        if (systemPid > 0 && adopted) {
            if (kill(systemPid, 0) == 0) return;
            LOG("frame-home --system (pid %d) stopped: restarting it", static_cast<int>(systemPid));
            systemPid = -1;
            adopted = false;
        } else if (systemPid > 0) {
            int st = 0;
            if (waitpid(systemPid, &st, WNOHANG) != systemPid) return;
            LOG("frame-home --system stopped (%s %d): restarting it", WIFSIGNALED(st) ? "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
            systemPid = -1;
            // A crash: a signal we didn't send (SIGTERM / SIGKILL are ours: restarts, switching to SteamVR's), or an
            // exit that wasn't clean (75: the GPU was reset)
            if ((WIFSIGNALED(st) && WTERMSIG(st) != SIGTERM && WTERMSIG(st) != SIGKILL) || (WIFEXITED(st) && WEXITSTATUS(st) != 0))
                crashed(now, WIFEXITED(st) && WEXITSTATUS(st) == 75);
        }
        if (gaveUp) return;
        std::error_code ec;
        if (fs::exists(steamVrEnvironment, ec) || fs::exists(rootDir() / "layer" / "off", ec)) return;               // the layer is off: Aurora
        if (now - lastSpawn < std::chrono::seconds(5)) return;                // a crash loop doesn't spin
        lastSpawn = now;
        // Still running from a panel before this one (the panel restarted): keep it, never a second renderer.
        if (const std::vector<pid_t> running = homeos::runningWith("frame-home", "--system"); !running.empty()) {
            systemPid = running.front();
            adopted = true;
            LOG("frame-home --system already running (pid %d): keeping it", static_cast<int>(systemPid));
            return;
        }
        const std::string bin = (rootDir() / "bin" / "frame-home").string();
        // Its environment made here, before fork: between fork and exec only async-signal-safe calls (setenv
        // allocates, and another thread may hold the allocator's lock).
        std::vector<std::string> env = {"STEAMVR_APPKEY=framehome.environment"};   // its own app to SteamVR, not ours (our input is legacy)
        for (char** e = environ; e && *e; ++e) if (std::strncmp(*e, "STEAMVR_APPKEY=", 15) != 0) env.push_back(*e);
        std::vector<char*> envp;
        for (std::string& e : env) envp.push_back(e.data());
        envp.push_back(nullptr);
        char* const argv[] = {const_cast<char*>(bin.c_str()), const_cast<char*>("--system"), nullptr};
        const pid_t pid = fork();
        if (pid == 0) {
            setsid();
            execve(bin.c_str(), argv, envp.data());
            _exit(127);
        }
        if (pid > 0) { systemPid = pid; LOG("started frame-home --system (pid %d)", static_cast<int>(pid)); }
#else
        // Windows: the panel starts frame-home --system itself and keeps it alive. A pid file (written by the
        // renderer, one at a time behind a named mutex) lets a restarted panel find the one already running.
        std::error_code ec;
        if (systemPid > 0 && homeos::alive(systemPid)) return;
        if (fs::exists(rootDir() / "layer" / "off", ec)) return;
        {
            std::ifstream in(rootDir() / "layer" / "system.pid");
            long p = 0;
            if (in >> p && p > 0 && homeos::alive(static_cast<homeos::Pid>(p))) { systemPid = static_cast<homeos::Pid>(p); adopted = true; return; }
        }
        if (now - lastSpawn < std::chrono::seconds(5)) return;   // a crash loop doesn't spin
        lastSpawn = now;
        systemPid = homeos::spawn({(rootDir() / "bin" / "frame-home.exe").string(), "--system"}, "framehome.environment");
        if (systemPid > 0) LOG("started frame-home --system (pid %lu)", static_cast<unsigned long>(systemPid));
#endif
    };
    // The panel's pixels go to SteamVR in Vulkan images of our own (overlay_texture.h): SetOverlayRaw recreated the
    // texture on every redraw and the panel flickered. SetOverlayRaw stays as the fallback.
    OverlayTexture tex;
    bool useTex = false;
    {
        std::string err;
        useTex = tex.init(W, H, err);
        if (useTex) LOG("panel texture: Vulkan, %d images (%s)", OverlayTexture::kSlots, OverlayTexture::format() == VK_FORMAT_R8G8B8A8_SRGB ? "sRGB" : "UNORM");
        else LOG("panel texture: Vulkan unavailable (%s), using SetOverlayRaw", err.c_str());
    }
    // Thumbstick / trackpad scrolling while pointing at the panel. Smooth events are preferred; discrete ones only
    // count while no smooth ones arrive (SteamVR may send both).
    vr::VROverlay()->SetOverlayFlag(ov, vr::VROverlayFlags_SendVRSmoothScrollEvents, true);
    vr::VROverlay()->SetOverlayFlag(ov, vr::VROverlayFlags_SendVRDiscreteScrollEvents, true);
    auto envFloat = [](const char* name, float def) { const char* v = std::getenv(name); return v && *v ? static_cast<float>(std::atof(v)) : def; };
    // Phone-like speed: smooth deltas x420 (was 120) with a generous per-event cap; a discrete notch is one card row.
    const float kSmoothPx = envFloat("FH_SCROLL_SMOOTH", 200.0f), kSmoothCap = envFloat("FH_SCROLL_CAP", 300.0f),
                kDiscretePx = envFloat("FH_SCROLL_DISCRETE", static_cast<float>(Panel::kCardH + Panel::kGap) * 0.5f);
    panel.kFlingGain = envFloat("FH_SCROLL_FLING_GAIN", panel.kFlingGain);
    panel.kFlingMax = envFloat("FH_SCROLL_FLING_MAX", panel.kFlingMax);
    panel.kFlingDecay = std::max(0.3f, envFloat("FH_SCROLL_FLING_DECAY", panel.kFlingDecay));
    LOG("scrolling: smooth x%.0f (cap %.0f px), discrete %.0f px a notch, fling gain %.2f max %.0f decay %.2f", kSmoothPx, kSmoothCap, kDiscretePx,
        panel.kFlingGain, panel.kFlingMax, panel.kFlingDecay);
    // The header's button: Restart stops frame-home --system (keepSystem starts a new one as soon as it's gone);
    // Start / Turn On clears the layer's off switch (the layer checks it every second) and starts it now.
    homeos::Pid restartingPid = 0;
    std::chrono::steady_clock::time_point restartAt{}, killAt{};
    bool restarting = false;
    auto homeRunning = [&] { return systemEnv ? systemPid > 0 && homeos::alive(systemPid) : !homeos::runningCopies("frame-home").empty(); };
    auto homeTick = [&](std::chrono::steady_clock::time_point now) {
        std::error_code ec;
        if (panel.steamVrAsked >= 0) {
            const int mode = panel.steamVrAsked;   // SteamVR's environmentMode: 1 Aurora, 0 Image Reprojection
            panel.steamVrAsked = -1;
            if (std::ofstream marker(steamVrEnvironment); marker) {
                restarting = false;
                if (systemPid > 0 && homeos::alive(systemPid)) homeos::stop(systemPid, false);
                vr::EVRSettingsError se = vr::VRSettingsError_None;
                const int was = vr::VRSettings()->GetInt32(vr::k_pch_SteamVR_Section, "environmentMode", &se);
                if (was != mode) vr::VRSettings()->SetInt32(vr::k_pch_SteamVR_Section, "environmentMode", mode, &se);
                panel.steamVrMode = mode;
                LOG("SteamVR's own environment from the panel: %s%s", mode == 1 ? "Aurora" : "Image Reprojection",
                    se == vr::VRSettingsError_None ? "" : " (the setting was refused)");
                // (the layer steps aside within a second; SteamVR may only change its own mode when it restarts)
                panel.say(mode == 1 ? "Using SteamVR's Aurora" : was != mode ? "Image Reprojection: restart SteamVR if Aurora still shows"
                                                                             : "Using Image Reprojection", false, 5);
            } else {
                panel.say("Couldn't switch environments", true);
            }
        }
        if (gaveUp && panel.current != gaveUpOn) tryAgain("another environment chosen");
        if (panel.retryAsked) { panel.retryAsked = false; tryAgain("chosen again"); }
        if (panel.restartAsked) {
            panel.restartAsked = false;
            tryAgain("asked from the panel");
            if (systemEnv && fs::exists(steamVrEnvironment, ec)) {
                vr::EVRSettingsError modeError = vr::VRSettingsError_None, appError = vr::VRSettingsError_None;
                vr::VRSettings()->SetInt32(vr::k_pch_SteamVR_Section, "environmentMode", 1, &modeError);
                vr::VRSettings()->SetBool(vr::k_pch_SteamVR_Section, "enableHomeApp", false, &appError);
                if (modeError != vr::VRSettingsError_None || appError != vr::VRSettingsError_None ||
                    !fs::remove(steamVrEnvironment, ec)) {
                    panel.say("Couldn't enable Frame Home", true);
                    return true;
                }
            }
            restarting = true;
            restartAt = now;
            restartingPid = systemPid;
            if (!systemEnv) {   // SteamVR's home app: end it and have SteamVR start it again
                LOG("restarting Frame Home (SteamVR's home app) from the panel");
                homeos::stopCopies("frame-home");
                const vr::EVRApplicationError le = vr::VRApplications()->LaunchApplication("openvr.tool.steamvr_environments");
                if (le != vr::VRApplicationError_None) LOG("start: %s", vr::VRApplications()->GetApplicationsErrorNameFromEnum(le));
                lastSpawn = now;
            } else {
                if (fs::exists(rootDir() / "layer" / "off", ec)) {
                    fs::remove(rootDir() / "layer" / "off", ec);
                    fs::remove(rootDir() / "layer" / "crashes", ec);
                    LOG("Frame Home turned back on from the panel");
                    // The layer makes its pipelines as the compositor starts; one that started off has none to draw
                    // with until SteamVR (the compositor) starts again.
                    panel.say("Turned on: it shows after SteamVR restarts", false, 6);
                }
                if (systemPid > 0 && homeos::alive(systemPid)) {
                    LOG("restarting frame-home --system (pid %d) from the panel", static_cast<int>(systemPid));
                    homeos::stop(systemPid, false);
                    killAt = now + std::chrono::seconds(4);
                }
                lastSpawn = now - std::chrono::minutes(1);   // no 5 s wait: a new one as soon as the old one is gone
                keepSystem(now);
            }
        }
        if (systemEnv && restarting && restartingPid > 0 && systemPid == restartingPid && now > killAt && homeos::alive(restartingPid)) {
            LOG("frame-home --system (pid %d) didn't stop: killing it", static_cast<int>(restartingPid));
            homeos::stop(restartingPid, true);
            killAt = now + std::chrono::seconds(10);
        }
        // Restarting until a new process has been up a moment (it loads the home and fades in), 20 s at most.
        if (restarting && (now - restartAt > std::chrono::seconds(20) ||
                           (systemEnv ? systemPid > 0 && systemPid != restartingPid && now - lastSpawn > std::chrono::seconds(2)
                                      : homeRunning() && now - lastSpawn > std::chrono::seconds(2))))
            restarting = false;
        const bool alive = homeRunning();
        const Panel::Home h = systemEnv && fs::exists(steamVrEnvironment, ec) ? Panel::Home::SteamVR
                            : restarting ? Panel::Home::Restarting : systemEnv && fs::exists(rootDir() / "layer" / "off", ec) ? Panel::Home::TurnedOff
                            : systemEnv && gaveUp ? Panel::Home::Failed
                            : alive ? Panel::Home::Running : Panel::Home::Stopped;
        if (h != panel.home) { panel.home = h; return true; }
        return false;
    };
    // SteamVR's background, when Frame Home is its home app (a Windows PC): a 360-degree picture of the current home
    // from its spawn, so the moments before Frame Home draws (SteamVR starting, a game quitting) show the home and
    // not Aurora. Made by frame-home --panorama off the frame loop, at low priority, whenever the home changes; set
    // here once it's written (a new file each time: SteamVR reloads a background when its path changes).
    std::string backgroundFor;                       // the home key + file times the background shows
    std::thread backgroundJob;
    std::atomic<bool> backgroundDone{false};
    std::string backgroundPng;                       // (the job's result, read once backgroundDone)
    auto keepBackground = [&] {
        if (systemEnv || !homeInstalled) return;
        if (backgroundDone.exchange(false)) {
            if (backgroundJob.joinable()) backgroundJob.join();
            float eye = 1.6f, dome = 0;
            const std::string j = readText(backgroundPng + ".json");
            try { const tinyjson::Value d = tinyjson::parse(j); eye = d["eyeHeight"].asFloat(); dome = d["domeRadius"].asFloat(); } catch (...) {}
            vr::EVRSettingsError se = vr::VRSettingsError_None;
            vr::VRSettings()->SetString(vr::k_pch_SteamVR_Section, "background", fs::u8path(backgroundPng).u8string().c_str(), &se);
            vr::VRSettings()->SetBool(vr::k_pch_SteamVR_Section, "backgroundUseDomeProjection", true, &se);
            vr::VRSettings()->SetFloat(vr::k_pch_SteamVR_Section, "backgroundCameraHeight", eye, &se);
            vr::VRSettings()->SetFloat(vr::k_pch_SteamVR_Section, "backgroundDomeRadius", dome, &se);
            LOG("SteamVR's background: %s (eyes %.2f m, dome %.1f m)%s", fs::u8path(backgroundPng).filename().string().c_str(), eye, dome,
                se == vr::VRSettingsError_None ? "" : " (a setting was refused)");
            std::error_code ec;   // the earlier pictures go
            std::vector<fs::path> old;
            for (const auto& e : fs::directory_iterator(rootDir() / "background", ec))
                if (e.path() != fs::path(backgroundPng) && e.path() != fs::path(backgroundPng + ".json")) old.push_back(e.path());
            for (const fs::path& o : old) fs::remove(o, ec);
        }
        if (backgroundJob.joinable()) return;        // one at a time
        const std::vector<Env>& envs = panel.envs;   // (kept up to date by rescan: not read again twice a second)
        if (envs.empty()) return;
        const std::string cur = currentKey();
        std::error_code selectionError;
        if (cur.empty() && fs::file_size(rootDir() / "current", selectionError) == 0 && !selectionError) return;
        const Env* e = &envs.front();
        for (const Env& x : envs) if (x.key == cur) e = &x;
        std::string want = e->key;
        std::error_code ec;
        for (const auto& f : e->files) want += std::to_string(static_cast<long long>(fs::last_write_time(homeos::envs() / f, ec).time_since_epoch().count()));
        if (want == backgroundFor) return;
        backgroundFor = want;
        fs::create_directories(rootDir() / "background", ec);
        static int n = 0;
        backgroundPng = (rootDir() / "background" / ("home-" + std::to_string(static_cast<long long>(std::time(nullptr))) + "-" + std::to_string(++n) + ".png")).string();
        std::vector<std::string> args = {(rootDir() / "bin" / homeos::exeName("frame-home")).string(), "--panorama", backgroundPng, "--size", "4096", "--spawn"};
        for (const auto& f : e->files) args.push_back((homeos::envs() / f).string());
        LOG("making SteamVR's background from %s", e->name.c_str());
        backgroundJob = std::thread([&, args] {
            const int rc = homeos::run(args, 15, true);
            if (rc != 0) LOG("the background picture failed (%d)", rc);
            else backgroundDone = true;
        });
    };
    // Thumbnails for environments that have none of their own (frame-switcher --thumbs: one at a time, low priority,
    // only while nobody is looking at Frame Home), once a run.
    {
        bool missing = false;
        for (const Env& e : scanEnvs()) missing |= e.thumb.rgba.empty();
        if (missing) homeos::run({homeos::selfPath().string(), "--thumbs"}, 19, false);
    }
    Updates::State shownUpdate = Updates::State::Idle;
    {   // started by an update (install.sh restarted the panel): say so
        std::error_code ec;
        if (fs::remove(rootDir() / ".update" / "started", ec)) { panel.now = Panel::clockNow(); panel.say("Frame Home is updated", false, 5); }
    }
    double lastSmooth = -10;
    int scrollLogs = 0;
    int texBusy = 0;                    // panel pictures in a row the GPU was too busy to take (100: give up on it)
    bool keyboardOpen = false;          // SteamVR's keyboard is up for "Add a GitHub link"
    auto nextUpdateLook = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    bool dirty = true, wasVisible = false;
    auto lastPoll = std::chrono::steady_clock::now(), lastHomeCheck = lastPoll;
    double lastTick = Panel::clockNow(), lastUpload = 0;
    bool vrGame = false;
    auto scenePoll = std::chrono::steady_clock::time_point{};
    while (!g_quit) {
        if (const auto t = std::chrono::steady_clock::now(); t - lastHomeCheck > std::chrono::milliseconds(500) || panel.restartAsked || panel.steamVrAsked >= 0) {
            lastHomeCheck = t;
            if (!panel.restartAsked && panel.steamVrAsked < 0) keepSystem(t);
            dirty |= homeTick(t);
            dirty |= panel.scheduleTick();
            dirty |= panel.layoutTick();
            keepBackground();
            if (!panel.shell) g_updates.tick();
            const Updates::State us = g_updates.get();
            if (us == Updates::State::Failed) {   // said once; the button stays for another try
                std::string err;
                { std::lock_guard<std::mutex> l(g_updates.m); err = g_updates.error; }
                LOG("update: %s", err.c_str());
                panel.say(err, true, 8);
                g_updates.set(Updates::State::Available);
            }
            if (us != shownUpdate) { shownUpdate = us; dirty = true; }
        }
        panel.now = Panel::clockNow();
        vr::VREvent_t ev;
        while (vr::VROverlay()->PollNextOverlayEvent(ov, &ev, sizeof ev)) {
            if (panel.shell && spatial.windowEvent(ev)) continue;
            const float mx = ev.data.mouse.x, my = H - ev.data.mouse.y;   // GL space: bottom left is 0,0
            switch (ev.eventType) {
                case vr::VREvent_MouseMove: dirty |= panel.onMove(mx, my); break;
                case vr::VREvent_MouseButtonDown:
                    if (ev.data.mouse.button == vr::VRMouseButton_Left) dirty |= panel.onDown(mx, my);
                    break;
                case vr::VREvent_MouseButtonUp:
                    if (ev.data.mouse.button == vr::VRMouseButton_Left) {
                        if (const int id = panel.onUp(mx, my); id >= 0) panel.click(id);
                        dirty = true;
                    }
                    break;
                case vr::VREvent_FocusLeave: panel.onLeave(); dirty = true; break;
                case vr::VREvent_ScrollSmooth:
                case vr::VREvent_ScrollDiscrete: {
                    const bool smooth = ev.eventType == vr::VREvent_ScrollSmooth;
                    if (smooth) lastSmooth = panel.now;
                    else if (panel.now - lastSmooth < 0.5) break;
                    if (scrollLogs < 12) { ++scrollLogs; LOG("scroll %s: dy %.4f (viewport %.3f)", smooth ? "smooth" : "discrete", ev.data.scroll.ydelta, ev.data.scroll.viewportscale); }
                    // ydelta > 0 scrolls up (toward the top of the list)
                    const float px = smooth ? std::clamp(-ev.data.scroll.ydelta * kSmoothPx, -kSmoothCap, kSmoothCap) : -ev.data.scroll.ydelta * kDiscretePx;
                    panel.onScroll(px);
                    dirty = true;
                    break;
                }
                case vr::VREvent_KeyboardDone:                         // "Add a GitHub link": the link typed
                    if (keyboardOpen) {
                        keyboardOpen = false;
                        char text[1024] = {};
                        vr::VROverlay()->GetKeyboardText(text, sizeof text);
                        if (panel.keyboardLayout >= 0) { panel.renameLayout(panel.keyboardLayout, text); panel.keyboardLayout = -1; }
                        else if (panel.keyboardSearch) { panel.ghQuery = text; panel.sc[Panel::kGitHubPage].pos = panel.sc[Panel::kGitHubPage].target = 0; }
                        else if (text[0]) panel.addLink(text);
                        dirty = true;
                    }
                    break;
                case vr::VREvent_KeyboardClosed: keyboardOpen = false; break;
                case vr::VREvent_Quit: g_quit = 1; break;
                default: break;
            }
        }
        if (panel.wantKeyboard) {
            panel.wantKeyboard = false;
            const std::string layoutName = panel.keyboardLayout >= 0 && static_cast<size_t>(panel.keyboardLayout) < panel.layouts.size()
                ? panel.layouts[panel.keyboardLayout].name : std::string();
            const vr::EVROverlayError ke = panel.keyboardLayout >= 0
                ? vr::VROverlay()->ShowKeyboardForOverlay(ov, vr::k_EGamepadTextInputModeNormal, vr::k_EGamepadTextInputLineModeSingleLine,
                                                          vr::KeyboardFlag_Modal, "Name this layout", 80, layoutName.c_str(), 0)
                : panel.keyboardSearch
                ? vr::VROverlay()->ShowKeyboardForOverlay(ov, vr::k_EGamepadTextInputModeNormal, vr::k_EGamepadTextInputLineModeSingleLine,
                                                          vr::KeyboardFlag_Modal, "Search environments", 80, panel.ghQuery.c_str(), 0)
                : vr::VROverlay()->ShowKeyboardForOverlay(ov, vr::k_EGamepadTextInputModeNormal, vr::k_EGamepadTextInputLineModeSingleLine,
                                                          vr::KeyboardFlag_Modal, "A GitHub link with environments (github.com/name/repo)", 300, "github.com/", 0);
            if (ke == vr::VROverlayError_None) keyboardOpen = true;
            else { LOG("keyboard: %s", vr::VROverlay()->GetOverlayErrorNameFromEnum(ke)); panel.say("SteamVR's keyboard didn't open", true); dirty = true; }
        }
        // Process-wide events (SteamVR asking us to quit).
        while (vr::VRSystem()->PollNextEvent(&ev, sizeof ev)) {
            if (ev.eventType == vr::VREvent_Quit) g_quit = 1;
            if (ev.eventType == vr::VREvent_SceneApplicationStateChanged || ev.eventType == vr::VREvent_SceneApplicationChanged)
                scenePoll = {};
        }
        const auto now = std::chrono::steady_clock::now();
        // Updates to environments on GitHub: looked for 30 s after starting, then every 6 hours (the Environments
        // cards and the GitHub page show them).
        if (now >= nextUpdateLook) {
            nextUpdateLook = now + std::chrono::hours(6);
            panel.lookOnline();
        }
        if (now - lastPoll > std::chrono::seconds(wasVisible ? 2 : 10)) {   // (hidden: the lists can wait)
            lastPoll = now;
            // (a new list: the cards' click targets from the last drawing belong to the old one until it's redrawn)
            if (rescan()) { dirty = true; panel.schedThumbs.clear(); panel.sc[0].content = panel.envContent(); panel.hots.clear(); panel.hotHover = panel.pressHot = -1; }
            PerfSettings ps;
            if (ps.fromJson(readText(rootDir() / "settings.json")) && !(ps == panel.perf)) { panel.perf = ps; if (panel.page == 1) dirty = true; }
            {   // the chosen environment couldn't be shown: Frame Home shows SteamVR's Aurora instead; said once
                std::string hf = readText(rootDir() / "home-failed");
                if (hf != panel.homeFailedSeen) {
                    panel.homeFailedSeen = hf;
                    if (const size_t tab = hf.find('\t'); tab != std::string::npos) {
                        panel.now = Panel::clockNow();
                        const std::string file = hf.substr(0, tab);
                        std::string why = hf.substr(tab + 1);
                        while (!why.empty() && (why.back() == '\n' || why.back() == '\r')) why.pop_back();
                        setProblem(file, "load", "Couldn't load it: " + why);
                        panel.problems = readProblems();
                        if (!panel.scheduleBack(file)) panel.say("Couldn't show " + file + ", so SteamVR's Aurora is showing", true, 8);
                        dirty = true;
                    }
                }
            }
            {   // environments that didn't work: shown fine now (a fixed file, an update) clears it
                std::map<std::string, Problem> pr = readProblems();
                const std::string phase = readText(rootDir() / "phase");
                std::error_code tec;   // (only a "showing" written after the problem was: not the one left from the crash)
                const auto phaseAt = fs::last_write_time(rootDir() / "phase", tec);
                const bool fresh = !tec && phaseAt > fs::last_write_time(problemsFile(), tec) && !tec;
                if (fresh && phase.rfind("showing\t", 0) == 0) {
                    std::string f = phase.substr(8);
                    while (!f.empty() && (f.back() == '\n' || f.back() == '\r')) f.pop_back();
                    if (pr.erase(f)) { writeProblems(pr); LOG("%s shows fine now: no longer a problem", f.c_str()); }
                }
                if (pr.size() != panel.problems.size() || !std::equal(pr.begin(), pr.end(), panel.problems.begin(),
                        [](const auto& a, const auto& b) { return a.first == b.first && a.second.kind == b.second.kind; })) {
                    panel.problems = std::move(pr);
                    dirty = true;
                }
            }
            const std::string line = statsLine();
            if (panel.stats != line) { panel.stats = line; if (panel.page == 1) dirty = true; }
            DebugSettings ds;   // (Frame Studio may change it too; Frame Home clears it when it starts)
            const std::string dj = readText(rootDir() / "debug.json");
            if (dj.empty()) ds = DebugSettings(), ds.shot = panel.dbg.shot;
            if ((dj.empty() || ds.fromJson(dj)) && !(ds == panel.dbg)) { panel.dbg = ds; if (panel.page == 2) dirty = true; }
            if (panel.page == 2) {
                DebugInfo di = readDebugInfo();
                if (!(di == panel.info)) { panel.info = std::move(di); dirty = true; }
            }
        }
        const bool dashboard = vr::VROverlay()->IsDashboardVisible();
        if (now - scenePoll > std::chrono::milliseconds(250)) {
            scenePoll = now;
            vrGame = vr::VRApplications() && vr::VRApplications()->GetSceneApplicationState() != vr::EVRSceneApplicationState_None;
        }
        if (panel.shell) {
            const int beforePage = panel.page;
            dirty |= spatial.tick(panel, dashboard, vrGame);
            dirty |= beforePage != panel.page;
        }
        const bool visible = panel.shell ? spatial.wantsWindow() : dashboard;
        if (visible && !wasVisible) dirty = true;   // the texture is kept, but show what changed while hidden
        wasVisible = visible;
        panel.now = Panel::clockNow();
        const bool moving = panel.tick(panel.now - lastTick);
        lastTick = panel.now;
        // Redraw only when something visible changed; up to the display's 120 a second, so scrolling keeps up with the hand.
        if (visible && (dirty || moving) && panel.now - lastUpload >= 1.0 / 125) {
            lastUpload = panel.now;
            panel.render();
            std::string err;
            bool shownNow = true;
            if (useTex && !tex.upload(ov, panel.cv.px.data(), err)) {
                if (tex.busy() && ++texBusy < 100) {           // the GPU slow this once: the last picture stays, tried again
                    if (texBusy == 1 || texBusy % 20 == 0) LOG("panel texture: %s (the GPU is busy): trying again", err.c_str());
                    shownNow = false;
                } else {
                    LOG("panel texture: %s; using SetOverlayRaw from now on", err.c_str());
                    useTex = false;
                }
            }
            if (useTex && shownNow) texBusy = 0;
            if (!useTex) vr::VROverlay()->SetOverlayRaw(ov, panel.cv.px.data(), W, H, 4);
            if (panel.shell && shownNow) spatial.publishedWindow();
            dirty = panel.needRedraw || !shownNow;
        }
        // Shown: a click seen within 3 ms. Hidden: a look 50 times a second for the menu opening (5 with a VR game
        // running: its CPU, not ours). Each look is two SteamVR calls, nothing drawn.
        std::this_thread::sleep_for(std::chrono::milliseconds(!visible ? (vrGame ? 200 : 20) : moving || dirty ? 1 : 3));
    }
    if (systemEnv && systemPid > 0) homeos::stop(systemPid, false);   // SteamVR is going: so is the environment
    if (backgroundJob.joinable()) backgroundJob.join();
    if (panel.shell) spatial.close();
    vr::VR_Shutdown();
    tex.destroy();   // after VR_Shutdown: vrclient holds the images until then
    return 0;
}

int runInstall() {
    std::string self = homeos::selfPath().string();
    if (self.empty()) return 1;
    std::error_code ec;   // the installed copy is what SteamVR runs (see frame-home --install)
    const fs::path installed = rootDir() / "bin" / homeos::exeName("frame-switcher");
    if (fs::exists(installed, ec)) self = installed.string();
    for (size_t at = 0; (at = self.find('\\', at)) != std::string::npos; at += 2) self.insert(at, 1, '\\');   // (JSON)
    const fs::path manifest = rootDir() / "frame-switcher.vrmanifest";
    std::ofstream(manifest) << "{\n  \"source\": \"builtin\",\n  \"applications\": [ {\n    \"app_key\": \"" << kAppKey
                            << "\",\n    \"launch_type\": \"binary\",\n    \"binary_path_linux\": \"" << self
                            << "\",\n    \"binary_path_windows\": \"" << self
                            << "\",\n    \"binary_path_linux_arm\": \"" << self
                            << "\",\n    \"arguments\": \"\",\n    \"is_dashboard_overlay\": true,\n"
                               "    \"strings\": { \"en_us\": { \"name\": \"Frame Home\",\n"
                               "      \"description\": \"Switch SteamVR's environment (Frame Home)\" } }\n  } ]\n}\n";
    if (!homeos::steamVrRunning()) { LOG("SteamVR isn't running: the installer registers the panel in its config files"); return 3; }
    vr::EVRInitError ierr = vr::VRInitError_None;
    vr::VR_Init(&ierr, vr::VRApplication_Utility);
    // 3: SteamVR not running — the installer registers the manifest in SteamVR's config files instead.
    if (ierr != vr::VRInitError_None) { LOG("VR_Init: %s (SteamVR not running)", vr::VR_GetVRInitErrorAsEnglishDescription(ierr)); return 3; }
    vr::EVRApplicationError ae = vr::VRApplications()->AddApplicationManifest(fs::absolute(manifest).u8string().c_str(), false);
    LOG("AddApplicationManifest: %s", vr::VRApplications()->GetApplicationsErrorNameFromEnum(ae));
    vr::EVRApplicationError al = vr::VRApplications()->SetApplicationAutoLaunch(kAppKey, true);
    LOG("auto-launch with SteamVR: %s", vr::VRApplications()->GetApplicationsErrorNameFromEnum(al));
    // A running (older) panel is replaced by this binary.
    homeos::stopCopies("frame-switcher");
    const vr::EVRApplicationError le = vr::VRApplications()->LaunchApplication(kAppKey);
    LOG("start: %s", vr::VRApplications()->GetApplicationsErrorNameFromEnum(le));
    vr::VR_Shutdown();
    return ae == vr::VRApplicationError_None ? 0 : 1;
}

// The panel off SteamVR: no longer started with it, its manifest gone, a running one closed.
int runUninstall() {
    const fs::path manifest = rootDir() / "frame-switcher.vrmanifest";
    if (!homeos::steamVrRunning()) return 3;          // (connecting would start it: the uninstaller edits its files)
    vr::EVRInitError ierr = vr::VRInitError_None;
    vr::VR_Init(&ierr, vr::VRApplication_Utility);
    if (ierr != vr::VRInitError_None) { LOG("VR_Init: %s (SteamVR not running)", vr::VR_GetVRInitErrorAsEnglishDescription(ierr)); return 3; }
    vr::IVRApplications* apps = vr::VRApplications();
    bool ok = true;
    std::error_code ec;
    auto removeManifest = [&](const fs::path& file, const char* key) {
        if (!fs::exists(file) || !apps->IsApplicationInstalled(key)) return;
        const vr::EVRApplicationError result = apps->RemoveApplicationManifest(fs::absolute(file).u8string().c_str());
        if (result != vr::VRApplicationError_None) {
            LOG("couldn't remove %s: %s", key, apps->GetApplicationsErrorNameFromEnum(result));
            ok = false;
        }
    };
    if (apps->IsApplicationInstalled(kAppKey)) {
        const vr::EVRApplicationError result = apps->SetApplicationAutoLaunch(kAppKey, false);
        if (result != vr::VRApplicationError_None) {
            LOG("couldn't disable auto-launch: %s", apps->GetApplicationsErrorNameFromEnum(result));
            ok = false;
        }
    }
    homeos::stopCopies("frame-switcher");
    if (fs::exists(rootDir() / "layer", ec)) {
        removeManifest(rootDir() / "frame-environment.vrmanifest", "framehome.environment");
        removeManifest(rootDir() / "frame-home.vrmanifest", "openvr.tool.steamvr_environments");
        const fs::path file = rootDir() / "steamvr-environment-before.json";
        try {
            const auto before = fs::exists(file, ec) ? tinyjson::parse(readText(file)) : tinyjson::Value(tinyjson::Type::Object);
            vr::IVRSettings* settings = vr::VRSettings();
            for (const char* key : {"enableHomeApp", "environmentMode", "globalActionSetPriority"}) {
                vr::EVRSettingsError error = vr::VRSettingsError_None;
                const auto& value = before[key];
                if (value.isBool()) settings->SetBool(vr::k_pch_SteamVR_Section, key, value.boolVal, &error);
                else if (value.isInt()) settings->SetInt32(vr::k_pch_SteamVR_Section, key, static_cast<int32_t>(value.asInt()), &error);
                else settings->RemoveKeyInSection(vr::k_pch_SteamVR_Section, key, &error);
                if (error != vr::VRSettingsError_None && error != vr::VRSettingsError_UnsetSettingHasNoDefault) {
                    LOG("couldn't restore SteamVR setting %s (%d)", key, static_cast<int>(error));
                    ok = false;
                }
            }
        } catch (const std::exception& error) {
            LOG("couldn't read original SteamVR settings: %s", error.what());
            ok = false;
        }
    }
    {   // Frame Home's own section (app spots, the dashboard's carried window and layouts: issue #4, nothing left behind)
        vr::EVRSettingsError error = vr::VRSettingsError_None;
        vr::VRSettings()->RemoveSection("framehome", &error);
        if (error != vr::VRSettingsError_None) LOG("couldn't remove SteamVR's framehome settings (%d)", static_cast<int>(error));
    }
    removeManifest(manifest, kAppKey);
    if (ok) fs::remove(manifest, ec);
    vr::VR_Shutdown();
    if (ok) LOG("the Environments panel is off SteamVR");
    return ok && !ec ? 0 : 1;
}

// Is somebody looking at Frame Home? It draws at the display's rate then, and a frame a second when nobody is (the
// headset is off, or a game runs). A stats.json older than 10 s: Frame Home isn't running.
bool frameHomeShowing() {
    std::error_code ec;
    const fs::path statsPath = rootDir() / "stats.json";
    const auto written = fs::last_write_time(statsPath, ec);
    if (ec || fs::file_time_type::clock::now() - written > std::chrono::seconds(10)) return false;
    try {
        return tinyjson::parse(readText(statsPath))["fps"].asFloat() > 5;
    } catch (...) {
        return false;
    }
}

// Renders a thumbnail for every environment that has none (Frame Home's headless snapshot, low priority). Each one
// loads and draws a whole home on the GPU, which nice can't hold back: they're made only while nobody is looking at
// Frame Home, so they never stutter the home you're in (29 at once took 7 minutes of stutter, 2026-10-21).
int runThumbs() {
    std::error_code ec;
    fs::create_directories(homeos::thumbs(), ec);
#ifndef _WIN32
    // One at a time (the panel and install.sh both start it): a second one finds the lock held and leaves it be.
    const int lockFd = ::open((homeos::thumbs() / ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lockFd >= 0 && flock(lockFd, LOCK_EX | LOCK_NB) != 0) { LOG("thumbnails: another --thumbs is making them"); return 0; }
#endif
    const std::string bin = (rootDir() / "bin" / homeos::exeName("frame-home")).string();
    int made = 0;
    for (const Env& e : scanEnvs()) {
        if (!e.thumb.rgba.empty()) continue;
        bool waited = false;
        while (frameHomeShowing()) {
            if (!waited) LOG("thumbnails wait while Frame Home is being looked at");
            waited = true;
            std::this_thread::sleep_for(std::chrono::seconds(10));
        }
        const fs::path out = thumbPath(e.key);
        // From where Frame Home starts you: the first spawn, eyes 1.6 m up, facing its way, 5 degrees down.
        std::vector<std::string> args = {bin, "--snapshot", out.string(), "--size", "384", "--spawn", "--cam", "0,1.6,0,0,-5"};
        for (const auto& f : e.files) args.push_back((homeos::envs() / f).string());
        LOG("thumbnail: %s", e.name.c_str());
        if (homeos::run(args, 19, true) == 0) ++made;
    }
    LOG("%d thumbnails made", made);
    return 0;
}

// Self-check of importing (scanImports, importFile) in a made-up Frame Home, Downloads and USB drive under `dir`.
int runTestImport(const fs::path& dirIn) {
    std::error_code ec;
    if (fs::exists(dirIn, ec)) { std::fprintf(stderr, "test-import: %s exists; give a new folder\n", dirIn.string().c_str()); return 2; }
    fs::create_directories(dirIn, ec);
    const fs::path dir = fs::canonical(dirIn, ec), envs = dir / "frame-home" / "envs", dl = dir / "Downloads", usb = dir / "usb";
    homeos::setEnv("FRAME_HOME_ROOT", (dir / "frame-home").u8string().c_str());
    homeos::setEnv("FRAME_HOME_ENVS", envs.u8string().c_str());
    homeos::setEnv("FRAME_HOME_IMPORT_FROM", (dl.u8string() + ";" + usb.u8string()).c_str());
    for (const fs::path& d : {envs, dl / "sub" / "deeper", dl / ".hidden", usb}) fs::create_directories(d, ec);
    auto put = [](const fs::path& p, const std::string& s) { std::ofstream(p, std::ios::binary) << s; };
    auto text = [](const fs::path& p) { std::ifstream in(p, std::ios::binary); return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()); };
    auto zipWith = [](const fs::path& p, const char* member, const std::string& body) {
        std::error_code e;
        fs::remove(p, e);
        return mz_zip_add_mem_to_archive_file_in_place(p.string().c_str(), member, body.data(), body.size(), nullptr, 0, MZ_NO_COMPRESSION);
    };
    zipWith(dl / "alpha.fenv", "fenv.json", R"({"format":"fenv","name":"Alpha","sources":[{"file":"apks/a.apk"}]})");
    zipWith(dl / "game.apk", "classes.dex", "a game, not a home");
    put(dl / "sub" / "pack.fbundle", "a bundle");
    put(dl / "sub" / "deeper" / "deep.apk", "too deep");
    put(dl / ".hidden" / "hidden.fenv", "hidden");
    put(dl / "notes.txt", "not an environment");
    put(usb / "HOME.APK", "an apk from a drive");
    put(dl / "same.fenv", "the same"); put(envs / "same.fenv", "the same");
    zipWith(dl / "clash.fenv", "fenv.json", R"({"format":"fenv","name":"Clash","sources":[{"file":"apks/c.apk"}]})"); put(envs / "clash.fenv", "the old one, longer");
    int fails = 0, checks = 0;
    auto check = [&](bool ok, const std::string& what) { ++checks; if (!ok) ++fails; std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str()); };
    auto find = [](const std::vector<ImportFile>& v, const std::string& n) -> const ImportFile* {
        for (const ImportFile& f : v) if (f.name == n) return &f;
        return nullptr;
    };

    std::vector<ImportFile> found = scanImports();
    std::string names;
    for (const ImportFile& f : found) names += " " + f.name;
    check(found.size() == 6 && find(found, "alpha.fenv") && find(found, "pack.fbundle") && find(found, "HOME.APK") && find(found, "same.fenv") &&
              find(found, "clash.fenv") && find(found, "game.apk"), "scan: the six files (" + std::to_string(found.size()) + ":" + names + ")");
    check(!find(found, "deep.apk") && !find(found, "hidden.fenv") && !find(found, "notes.txt"), "scan: not too deep, hidden or other files");
    check(find(found, "same.fenv") && find(found, "same.fenv")->present && !find(found, "clash.fenv")->present && !find(found, "alpha.fenv")->present,
          "scan: the one already there is marked, a different one of the same name isn't");
    check(find(found, "pack.fbundle") && find(found, "pack.fbundle")->where == "Downloads / sub", "scan: where it is (" + (find(found, "pack.fbundle") ? find(found, "pack.fbundle")->where : "") + ")");

    std::atomic<uintmax_t> copied{0};
    std::string name, err;
    const bool a = importFile(*find(found, "alpha.fenv"), copied, name, err);
    check(a && name == "alpha.fenv" && text(envs / "alpha.fenv") == text(dl / "alpha.fenv") && copied == fs::file_size(dl / "alpha.fenv", ec),
          "imports alpha.fenv (" + name + err + ")");
    check(!fs::exists(envs / ".importing", ec), "nothing left half-copied");
    copied = 0;
    const bool c = importFile(*find(found, "clash.fenv"), copied, name, err);
    check(c && name == "clash 2.fenv" && text(envs / "clash 2.fenv") == text(dl / "clash.fenv") && text(envs / "clash.fenv") == "the old one, longer",
          "a different one of the same name comes in as \"clash 2.fenv\" (" + name + ")");
    check(find(scanImports(), "alpha.fenv") && find(scanImports(), "alpha.fenv")->present, "scan again: alpha.fenv is there now");
    check(find(scanImports(), "clash.fenv") && find(scanImports(), "clash.fenv")->present, "...and clash.fenv, as \"clash 2.fenv\"");
    err.clear();
    const bool gm = importFile(*find(found, "game.apk"), copied, name, err);
    check(!gm && !err.empty() && name.empty() && !fs::exists(envs / "game.apk", ec), "a game's APK is refused (" + err + ")");
    err.clear();
    const bool fk = importFile(*find(found, "pack.fbundle"), copied, name, err);
    check(!fk && !err.empty() && !fs::exists(envs / "pack.fbundle", ec), "a file that only has the name is refused (" + err + ")");
    ImportFile gone = *find(found, "HOME.APK");
    fs::remove(gone.path, ec);
    err.clear();
    const bool g = importFile(gone, copied, name, err);
    check(!g && !err.empty() && name.empty() && !fs::exists(envs / "HOME.APK", ec) && !fs::exists(envs / ".importing", ec),
          "a file that went away fails cleanly (" + err + ")");
    std::printf("%d of %d checks passed\n", checks - fails, checks);
    return fails ? 1 : 0;
}

// Self-check of deleteEnv in a made-up ~/frame-home under `dir` (HOME and the .fenv cache are pointed there).
int runTestDelete(const fs::path& dirIn) {
    std::error_code ec;
    if (fs::exists(dirIn, ec)) { std::fprintf(stderr, "test-delete: %s exists; give a new folder\n", dirIn.c_str()); return 2; }
    fs::create_directories(dirIn, ec);
    const fs::path dir = fs::canonical(dirIn, ec);
    homeos::setEnv("HOME", dir.string().c_str());
    homeos::setEnv("FRAME_FENV_CACHE", (dir / "cache").string().c_str());
    const fs::path root = rootDir(), envs = root / "envs", th = envs / ".thumbs", cache = dir / "cache";
    if (root != dir / "frame-home") return 2;
    fs::create_directories(th, ec);
    fs::create_directories(cache, ec);
    auto put = [](const fs::path& p, const std::string& s = "x") { std::ofstream(p, std::ios::binary) << s; };
    for (const char* f : {"alpha.apk", "foot.apk", "vista.apk", "beta.apk", "gamma.fenv", "gammax.fenv"}) put(envs / f);
    put(envs / "alpha.apk.world.json"); put(envs / "alpha.apk.edits.json"); put(envs / "foot.apk.world.json");
    put(th / "alpha.apk+.ppm"); put(th / "foot.apk+vista.apk+.ppm"); put(th / "foot.apk+.ppm"); put(th / "beta.apk+.ppm");
    put(root / "pairs.txt", "foot.apk vista.apk\nbeta.apk missing.apk\n");
    put(root / "current", "alpha.apk\n");
    put(root / "keep.txt"); put(dir / "outside.apk");
    const std::string gkey = cacheEntriesOf(envs / "gamma.fenv").key, xkey = cacheEntriesOf(envs / "gammax.fenv").key;
    fs::create_directories(cache / (gkey + "-123-456") / "sub", ec); put(cache / (gkey + "-123-456") / "sub" / "scene.bin");
    fs::create_directories(cache / (gkey + "-1--4645286059281504627"), ec); put(cache / (gkey + ".lock"), "");
    fs::create_directories(cache / (xkey + "-9-9"), ec); fs::create_directories(cache / (gkey + "-junk"), ec);
    fs::create_directories(cache / "gamma-deadbeef-1-2", ec);
    int fails = 0, checks = 0;
    auto check = [&](bool ok, const std::string& what) { ++checks; if (!ok) ++fails; std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str()); };
    auto mk = [](std::vector<std::string> files, const std::string& name) { Env e; e.files = std::move(files); e.name = name; for (auto& f : e.files) e.key += f + "\n"; return e; };
    auto has = [&](const fs::path& p) { return fs::exists(fs::symlink_status(p, ec)); };

    // Refusals: nothing outside envs/, no path parts, environment files only, must exist.
    for (const std::string bad : {"../outside.apk", "../keep.txt", "..", "a/b.apk", "/etc/passwd", "keep.txt", ".thumbs", "alpha.apk.world.json", "nope.apk", ""}) {
        const DeleteResult r = deleteEnv(mk({bad}, bad), {}, false);
        check(!r.ok, "refuses \"" + bad + "\" (" + r.error + ")");
    }
    check(has(dir / "outside.apk") && has(root / "keep.txt") && has(envs / "alpha.apk.world.json"), "refusals left everything alone");
    std::vector<Env> all = scanEnvs();
    check(all.size() == 5, "scan: 1 pair + 4 APKs (" + std::to_string(all.size()) + ")");   // .fenv fakes don't parse: made by hand below

    // The current one: current moves to another first.
    {
        const Env* a = nullptr;
        for (const Env& e : all) if (e.key == "alpha.apk\n") a = &e;
        check(a != nullptr, "found alpha");
        if (a) {
            const DeleteResult r = deleteEnv(*a, all, false);
            check(r.ok, "deletes alpha " + r.error);
            check(r.currentChanged && !currentKey().empty() && currentKey().find("alpha") == std::string::npos, "current moved off alpha to \"" + r.newCurrent + "\" (" + currentKey().substr(0, currentKey().size() - 1) + ")");
            check(!has(envs / "alpha.apk") && !has(envs / "alpha.apk.world.json") && !has(envs / "alpha.apk.edits.json") && !has(th / "alpha.apk+.ppm"), "alpha's file, world, edits and thumbnail gone");
            check(!has(root / "current.part"), "no current.part left over");
        }
    }
    // A footprint + vista pair: both files, the pairs.txt line, the thumbnails.
    {
        all = scanEnvs();
        const Env* p = nullptr;
        for (const Env& e : all) if (e.files.size() == 2) p = &e;
        check(p != nullptr, "found the pair card");
        if (p) {
            put(root / "current", p->key);
            const DeleteResult r = deleteEnv(*p, all, false);
            check(r.ok, "deletes the pair " + r.error);
            check(!has(envs / "foot.apk") && !has(envs / "vista.apk") && !has(envs / "foot.apk.world.json"), "both files of the pair (and the world) gone");
            check(!has(th / "foot.apk+vista.apk+.ppm") && !has(th / "foot.apk+.ppm"), "the pair's thumbnails gone");
            const std::string pairs = readText(root / "pairs.txt");
            check(pairs == "beta.apk missing.apk\n", "pairs.txt keeps the other line only: \"" + pairs + "\"");
            check(currentKey() != p->key && !currentKey().empty(), "current moved off the pair");
        }
    }
    // A single file named in a pairs.txt line: the line goes too.
    {
        const DeleteResult r = deleteEnv(mk({"beta.apk"}, "Beta"), scanEnvs(), false);
        check(r.ok && !has(envs / "beta.apk") && !has(th / "beta.apk+.ppm"), "deletes beta and its thumbnail");
        check(readText(root / "pairs.txt").empty(), "the pair line naming beta went");
    }
    // A .fenv: its cache folders (only its own) go.
    {
        put(root / "current", "gamma.fenv\n");
        const DeleteResult r = deleteEnv(mk({"gamma.fenv"}, "Gamma"), {mk({"gamma.fenv"}, "Gamma"), mk({"gammax.fenv"}, "Gammax")}, false);
        check(r.ok && !has(envs / "gamma.fenv"), "deletes gamma.fenv");
        check(!has(cache / (gkey + "-123-456")) && !has(cache / (gkey + "-1--4645286059281504627")) && !has(cache / (gkey + ".lock")), "its cache folders and lock gone");
        check(has(cache / (xkey + "-9-9")) && has(cache / (gkey + "-junk")) && has(cache / "gamma-deadbeef-1-2"), "other cache folders kept");
        check(currentKey() == "gammax.fenv\n", "current moved to gammax");
    }
    // The last one: current is emptied.
    {
        const DeleteResult r = deleteEnv(mk({"gammax.fenv"}, "Gammax"), {mk({"gammax.fenv"}, "Gammax")}, false);
        check(r.ok && r.currentChanged && r.newCurrent.empty() && currentKey().empty() && has(root / "current"), "the last one: current emptied");
    }
    check(has(dir / "outside.apk") && has(root / "keep.txt") && has(root / "pairs.txt") && has(th), "nothing outside envs/ touched");
    std::printf("%d of %d checks passed\n", checks - fails, checks);
    return fails ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string a = argc > 1 ? argv[1] : "";
    if (a == "--install") return runInstall();
#ifndef _WIN32
    if (a == "--show-shell") {
        frameshell::Link link;
        if (link.requestOpen()) return 0;
        std::fprintf(stderr, "Frame Shell is not running.\n");
        return 1;
    }
#endif
    if (a == "--thumbs") return runThumbs();
    if (a == "--uninstall") return runUninstall();
    if (a == "--unpack-bundles") { unpackBundles(); return 0; }
    if (a == "--diagnostics") {   // the Diagnostics page's Save Diagnostics, from a shell (Frame Studio over ssh): prints the zip's path
        Panel panel;
        panel.envs = scanEnvs();
        panel.current = currentKey();
        panel.problems = readProblems();
        panel.systemEnvironment = fs::exists(rootDir() / "layer");
#ifndef _WIN32
        panel.home = homeos::runningWith("frame-home", "--system").empty() && homeos::runningCopies("frame-home").empty() ? Panel::Home::Stopped : Panel::Home::Running;
#endif
        panel.saveDiagnostics();
        if (panel.toast.rfind("Saved ", 0) != 0) { std::fprintf(stderr, "%s\n", panel.toast.c_str()); return 1; }
        return 0;
    }
    if (a == "--check-update") {   // what the panel's update check finds. Exit 0: up to date, 10: an update, 1: unknown
        const Updates::Check c = Updates::checkNow();
        if (!c.why.empty()) { std::printf("couldn't check: %s\n", c.why.c_str()); return 1; }
        std::printf("installed %s\nlatest    %s\n%s\n", c.mine.c_str(), c.latest.c_str(),
                    c.newer() ? "an update is available" : c.latest == c.mine ? "up to date" : "different, but the release has no installer");
        return c.newer() ? 10 : 0;
    }
    if (a == "--update") {         // what the panel's Update Frame Home does (whether or not the check found one)
        const std::string err = Updates::installNow();
        if (!err.empty()) { std::fprintf(stderr, "%s\n", err.c_str()); return 1; }
        std::printf("updated (SteamVR isn't running: it takes over when SteamVR starts)\n");
        return 0;
    }
    if (a == "--test-delete" && argc > 2) return runTestDelete(argv[2]);
    if (a == "--test-import" && argc > 2) return runTestImport(argv[2]);
    if (a == "--test-links") {   // frame-switcher --test-links: what "Add a GitHub link" makes of what's typed
        int fails = 0;
        const std::pair<const char*, const char*> cases[] = {
            {"https://github.com/Name/Repo", "Name/Repo"}, {"github.com/Name/Repo/releases", "Name/Repo"},
            {"  http://www.github.com/a-b/c.d.git  ", "a-b/c.d"}, {"Name/Repo", "Name/Repo"},
            {"github.com/Name/Repo/tree/main/envs", "Name/Repo"}, {"https://gitlab.com/a/b", ""}, {"github.com/", ""},
            {"github.com/a/b;rm -rf ~", ""}, {"just words", ""}, {"github.com/a'/b", ""}};
        for (const auto& c : cases) {
            const std::string got = githubRepoOf(c.first);
            if (got != c.second) ++fails;
            std::printf("%s  \"%s\" -> \"%s\"\n", got == c.second ? "ok  " : "FAIL", c.first, got.c_str());
        }
        std::printf("%s\n", urlPath("Some Folder/Desert Terrance.fenv").c_str());
        if (argc > 2) std::printf("size of %s: %ju\n", argv[2], remoteSize(argv[2]));
        return fails ? 1 : 0;
    }
    if (a == "--check-env-url" && argc > 3) {   // frame-switcher --check-env-url URL SIZE: what the GitHub page's check says
        OnlineEnv e;
        e.url = argv[2];
        e.size = std::strtoull(argv[3], nullptr, 10);
        e.bundle = e.url.size() > 8 && e.url.substr(e.url.size() - 8) == ".fbundle";
        const bool ok = checkOnline(e, rootDir() / ".cache" / "check-part");
        std::printf("%s (thumbnail %dx%d, release %s)\n", ok ? "an environment" : "not an environment", e.thumb.w, e.thumb.h, e.release.empty() ? "none" : e.release.c_str());
        return ok ? 0 : 1;
    }
    if (a == "--render" && argc > 2) {   // the panel as it looks now, to a PPM (no SteamVR needed)
        // frame-switcher --render out.ppm [hover] [page] [scroll px] [switching card]
        //   (FH_RENDER_CONFIRM=n: card n asks "Delete?"; FH_RENDER_TOAST=text: a toast; FH_RENDER_UPDATE=1|2: an update
        //   available | being installed)
        Panel panel;
        panel.loadFonts();
        panel.envs = scanEnvs();
        panel.current = currentKey();
        panel.now = Panel::clockNow();
        const int hover = argc > 3 ? std::atoi(argv[3]) : -1;
        if (argc > 4) panel.page = std::clamp(std::atoi(argv[4]), 0, Panel::kLastPage);
        panel.loadSchedule();
        panel.loadLayouts();
        panel.layoutTick();
        if (const char* p = std::getenv("FH_RENDER_PICK"); p && *p) panel.schedPick = std::atoi(p);
        if (const char* q = std::getenv("FH_RENDER_QUERY")) panel.ghQuery = q;
        if (const char* q = std::getenv("FH_RENDER_SORT"); q && *q) panel.ghSort = std::clamp(std::atoi(q), 0, 2);
        if (const char* q = std::getenv("FH_RENDER_CAT"); q && *q) panel.settingsCat = std::clamp(std::atoi(q), 0, Panel::kCatCount - 1);   // (Settings' category)
        if (const char* q = std::getenv("FH_RENDER_OPEN"); q && *q) panel.ghOpen = std::atoi(q);
        if (panel.page == Panel::kGitHubPage) {
            if (const char* f = std::getenv("FH_RENDER_ONLINE"); f && *f) {   // a preview from local files: "a.fenv;b.fenv" (no network)
                std::istringstream in(f);
                const char* folders[] = {"Nature", "Space", "Interiors", "in the repo"};
                int n = 0;
                for (std::string path; std::getline(in, path, ';');) {
                    OnlineEnv e;
                    e.name = fs::u8path(path).filename().u8string();
                    e.url = "file://" + urlPath(path);
                    std::error_code ec;
                    e.size = fs::file_size(fs::u8path(path), ec);
                    e.bundle = fs::u8path(path).extension() == ".fbundle";
                    e.repo = kDefaultSource;
                    e.where = folders[n % 4];
                    e.downloads = n == 0 ? 12 : -1;
                    if (!checkOnline(e, rootDir() / ".cache" / "render-part")) continue;
                    if (n == 0) { e.author = "Toastconcern"; e.description = "A quiet loft above the clouds at night: stars all round, soft lamps and a couch by the window."; }
                    if (n == 1) { e.present = true; e.update = true; e.installedRelease = "1.0"; if (e.release.empty()) e.release = "1.1";
                                  e.author = "Toastconcern"; e.description = "Snowed-in lodge with a fireplace. 1.2: warmer light and the porch opened up."; }
                    if (n == 2) e.present = true;
                    e.published = std::time(nullptr) - (n == 0 ? 2 : 30 + n) * 86400;
                    e.stars = 14;
                    if (e.big.rgba.empty() && !e.thumb.rgba.empty()) e.big = e.thumb;
                    panel.online.push_back(std::move(e));
                    ++n;
                }
            } else panel.online = scanOnline(panel.onlineError);
            panel.onlineLooked = true;
        }
        if (panel.page == Panel::kAppsPage) {
            panel.shell = true;
            panel.apps = steamlibrary::installed();
        }
        if (panel.page == 3) panel.imports = scanImports();
        panel.perf.fromJson(readText(rootDir() / "settings.json"));
        panel.dbg.fromJson(readText(rootDir() / "debug.json"));
        panel.info = readDebugInfo();
        panel.stats = statsLine();
        panel.hoverT.assign(panel.envs.size(), 0.0f);
        panel.problems = readProblems();
        if (const char* u = std::getenv("FH_RENDER_UPDATE"); u && *u) g_updates.set(*u == '2' ? Updates::State::Updating : Updates::State::Available);
        // page 0: hover is a card number, or a raw id (>= 10000: e.g. 30000 + n is card n's delete button)
        const int hoverId = panel.page == 0 && hover >= 0 ? (hover >= Panel::kCardId ? hover : Panel::kCardId + hover) : -1;
        if (const int c = Panel::cardOf(hoverId); c >= 0 && c < static_cast<int>(panel.envs.size())) { panel.hotHover = hoverId; panel.hoverT[c] = 1; }
        if (const char* c = std::getenv("FH_RENDER_CONFIRM"); c && *c && std::atoi(c) >= 0 && std::atoi(c) < static_cast<int>(panel.envs.size())) {
            panel.confirmKey = panel.envs[std::atoi(c)].key;   // card c asking "Delete?"
            panel.confirmStart = panel.now - 1;
        }
        if (const char* t = std::getenv("FH_RENDER_TOAST"); t && *t) panel.say(t);
        if (const char* c = std::getenv("FH_RENDER_CAT"); c && *c) panel.settingsCat = std::clamp(std::atoi(c), 0, Panel::kCatCount - 1);
        if (const char* h = std::getenv("FH_RENDER_HOME"); h && *h) panel.home = static_cast<Panel::Home>(std::clamp(std::atoi(h), 0, 5));
        if (argc > 6 && std::atoi(argv[6]) >= 0 && std::atoi(argv[6]) < static_cast<int>(panel.envs.size())) {
            panel.switchingKey = panel.current = panel.envs[std::atoi(argv[6])].key;
            panel.switchStart = panel.now - 0.3;
        }
        panel.render();                       // once to lay out (content height), then as it shows
        if (argc > 5) {
            Panel::Scroll& s = panel.sc[panel.page];
            s.pos = s.target = std::clamp(static_cast<float>(std::atof(argv[5])), 0.0f, panel.maxScroll(panel.page));
            s.active = panel.now;
        }
        if (const char* n = std::getenv("FH_RENDER_BENCH")) {   // time the drawing alone
            const auto t0 = std::chrono::steady_clock::now();
            const int reps = std::max(1, std::atoi(n));
            for (int i = 0; i < reps; ++i) panel.render();
            std::fprintf(stderr, "render: %.2f ms\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / reps);
        }
        if (panel.page != 0 && hover >= 0) panel.hotHover = hover;   // settings: hover an option id (row * 100 + option)
        else if (panel.page == 0 && hover >= 0) panel.hotHover = hoverId;
        panel.render();                       // (draws with that hover; no pointer, so it's cleared after)
        panel.settle();                       // (a still picture: everything where it's going)
        if (panel.page != 0 && hover >= 0) panel.hotHover = hover;
        else if (panel.page == 0 && hover >= 0) panel.hotHover = hoverId;
        panel.render();
        FILE* f = std::fopen(argv[2], "wb");
        if (!f) return 1;
        std::fprintf(f, "P6\n%d %d\n255\n", W, H);
        for (size_t q = 0; q + 3 < panel.cv.px.size(); q += 4) std::fwrite(&panel.cv.px[q], 1, 3, f);
        std::fclose(f);
        return 0;
    }
    if (a == "--list" || a == "--set" || a == "--delete") {
        const std::vector<Env> envs = scanEnvs();
        const std::string cur = currentKey();
        if (a == "--list") {
            for (size_t i = 0; i < envs.size(); ++i)
                std::printf("%c %2zu  %-40s %-28s %-26s %s\n", envs[i].key == cur ? '*' : ' ', i + 1, envs[i].name.c_str(), envs[i].kind.c_str(),
                            (envs[i].madeWith.empty() ? std::string() : "[made with " + envs[i].madeWith + (envs[i].tooNew ? ", needs a newer Frame Home]" : "]")).c_str(),
                            [&] { std::string f; for (const auto& x : envs[i].files) f += (f.empty() ? "" : " + ") + x; return f; }().c_str());
            return 0;
        }
        if (argc < 3) { std::fprintf(stderr, "usage: frame-switcher %s NAME|NUMBER\n", a.c_str()); return 2; }
        const std::string want = argv[2];
        for (size_t i = 0; i < envs.size(); ++i) {
            std::string files;
            for (const auto& x : envs[i].files) files += (files.empty() ? "" : "+") + x;
            if (want == std::to_string(i + 1) || want == envs[i].files.front() || want == files || want == envs[i].name) {
                if (a == "--set") return setCurrent(envs[i]) ? 0 : 1;
                const DeleteResult r = deleteEnv(envs[i], envs, false);
                if (!r.ok) { std::fprintf(stderr, "frame-switcher: %s\n", r.error.c_str()); return 1; }
                for (const auto& x : r.removed) std::printf("removed %s\n", x.c_str());
                if (r.currentChanged) std::printf("now showing: %s\n", r.newCurrent.empty() ? "(nothing left)" : r.newCurrent.c_str());
                return 0;
            }
        }
        std::fprintf(stderr, "frame-switcher: no environment \"%s\" (see --list)\n", want.c_str());
        return 1;
    }
    return runPanel(a == "--spatial-preview");
}
