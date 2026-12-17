// Frame Studio — the desktop side of Frame Home (Windows, Linux, macOS).
// Opens a Meta home, renders it with the home's own shaders (the same renderer the Frame runs),
// lets you move / rotate / scale / hide / delete its objects, and sends it to the Frame over SSH.
//
//   Viewport   MMB orbit · Shift+MMB pan · Ctrl+MMB or wheel zoom · Alt+LMB orbit
//              RMB + WASD/QE fly (wheel = speed) · LMB select
//   Keys       G/R/S move/rotate/scale tool · X/Del delete · H hide · Alt+H unhide all
//              F frame selected · Home frame all · Numpad 0 / P player view
//              Ctrl+Z undo · Ctrl+Shift+Z / Ctrl+Y redo · Ctrl+O open · Ctrl+S save edits
#include "home_edits.h"
#include "perf_settings.h"
#include "hsl_renderer.h"
#include "home_report.h"
#include "core/audio.h"
#include "core/fsb5_vorbis.h"
#include "loaders/rendtxtr_parser.h"
#include "loaders/rendmesh_parser.h"
#include "hsl_scene.h"
#include "world_gen.h"
#include "spawn_pick.h"
#include "navmesh.h"
#include "blender_export.h"
#include "surface_mesh.h"
#include "fenv.h"
#include "fenv_bundle.h"
#include "scene_bake.h"
#include "anim_bake.h"
#include "visibility_bake.h"
#include "schedule.h"
#include "model_import.h"
#include "video_screens.h"
#include "video_convert.h"                // (before stb_image_write's implementation, below)
#include "world_runtime.h"
#include "frame_pacer.h"
#include "platform.h"
#include "updater.h"

#ifndef FRAME_VERSION
#define FRAME_VERSION "(local)"   // (cmake/frame_version.cmake sets it: "v0.2.123", as the release is named)
#endif
static constexpr const char* kDiscordUrl = "https://discord.gg/yJDn59ErgK";   // the Frame Studio Discord server
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"
extern "C" unsigned char* stbi_load_from_memory(const unsigned char* buffer, int len, int* x, int* y, int* comp, int req_comp);
extern "C" void stbi_image_free(void* retval_from_stbi_load);
extern "C" int stbi_info_from_memory(const unsigned char* buffer, int len, int* x, int* y, int* comp);

#include <imgui.h>
#include <imgui_internal.h>              // the self-test reads ImGui's ID-conflict detector
#include <ImGuizmo.h>                   // needs imgui.h first
#include "mesh_edit.h"                   // (after ImGuizmo and the world)
#include <backends/imgui_impl_vulkan.h>
#ifdef _WIN32
#include <backends/imgui_impl_win32.h>
#include <windows.h>                    // the window itself (the rest of the system is behind platform.h)
#include <dwmapi.h>
#include <shellapi.h>
#else
#ifndef GLFW_INCLUDE_NONE   // (CMake defines it too)
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>
#include <dlfcn.h>
#include <backends/imgui_impl_glfw.h>
#endif

#include <algorithm>
#include <cstdarg>
#include <deque>
#include <functional>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <map>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#ifdef _WIN32
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
#endif

namespace fs = std::filesystem;

std::atomic<bool> g_audioMuted{false};   // core/audio.h: the timeline's mute

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kNear = 0.05f;
constexpr float kFovY = 60.0f * kPi / 180.0f;
constexpr const char* kFrameHost = "frame";             // default headset: ~/.ssh/config alias (Install window edits it)
constexpr const char* kFrameEnvDir = "frame-home/envs";  // relative to the Frame user's home

// ── Strings / files ─────────────────────────────────────────────────────────────────────────────

using platform::widen;
using platform::narrow;

// Name a home gets on the Frame: lowercase, spaces -> '-', only [a-z0-9._-].
std::string frameName(const std::string& path) {
    std::string base = narrow(fs::path(widen(path)).filename().wstring()), out;
    bool dropped = false;
    for (char c : base) {
        if (static_cast<unsigned char>(c) & 0x80) { dropped = true; continue; }   // non-ASCII (UTF-8 bytes)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-') out += c;
        else if (c == ' ' && !out.empty() && out.back() != '-') out += '-';
    }
    if (dropped) {   // "日本.fenv" and "中国.fenv" must not both become ".fenv": a short hash of the real name keeps them apart
        uint32_t h = 2166136261u;
        for (char c : base) h = (h ^ static_cast<unsigned char>(c)) * 16777619u;
        const size_t dot = out.rfind('.');
        std::string stem = dot == std::string::npos ? out : out.substr(0, dot), ext = dot == std::string::npos ? "" : out.substr(dot);
        while (!stem.empty() && (stem.back() == '-' || stem.back() == '.')) stem.pop_back();
        char tag[16];
        std::snprintf(tag, sizeof tag, "%06x", h & 0xffffff);
        out = (stem.empty() ? std::string("home") : stem) + "-" + tag + ext;
    }
    return out.empty() ? "home.apk" : out;
}

// A home is a footprint (the room) plus a vista (the world outside: its lighting, sky and view); the footprint loads
// first. Meta names them "Shell Env Footprint …" and "Shell Env Vista …".
bool nameHas(const std::string& p, const char* word) {
    std::string n = narrow(fs::path(widen(p)).filename().wstring());
    for (char& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return n.find(word) != std::string::npos;
}
bool isFootprintApk(const std::string& p) { return nameHas(p, "footprint"); }
bool isVistaApk(const std::string& p) { return nameHas(p, "vista") && !nameHas(p, "footprint"); }
std::vector<std::string> footprintFirst(std::vector<std::string> apks) {
    std::stable_partition(apks.begin(), apks.end(), isFootprintApk);
    return apks;
}
// The vistas beside a footprint (its folder), to pair it with.
std::vector<std::string> vistasBeside(const std::string& footprint) {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(fs::path(widen(footprint)).parent_path(), ec)) {
        const std::string f = narrow(e.path().wstring());
        if (e.is_regular_file(ec) && e.path().extension() == L".apk" && isVistaApk(f)) out.push_back(f);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// "Shell Env Footprint Haven2025 Quest3s-buck_206.0.0.0.70_974700778.apk" -> "Haven2025"
std::string prettyHome(const std::string& apk) {
    std::string n = narrow(fs::path(widen(apk)).stem().wstring());
    const size_t us = n.find('_');
    if (us != std::string::npos) n = n.substr(0, us);
    for (const char* pre : {"Shell Env Footprint ", "Shell Env Vista ", "Shell Env "})
        if (n.rfind(pre, 0) == 0) n = n.substr(std::strlen(pre));
    for (const char* suf : {" Quest3s-buck", " Quest3s", " Quest3", "-buck"}) {
        const size_t p = n.find(suf);
        if (p != std::string::npos) n = n.substr(0, p);
    }
    return n.empty() ? narrow(fs::path(widen(apk)).stem().wstring()) : n;
}

// A panorama sky's copy ("dusk-1a2b3c4d.sky.hdr") as the picture was called: "dusk".
std::string skyPanoramaName(const std::string& path) {
    std::string n = narrow(fs::path(widen(path)).filename().wstring());
    const size_t cut = n.rfind(".sky.");
    if (cut != std::string::npos) n.resize(cut);
    if (n.size() > 9 && n[n.size() - 9] == '-' && n.find_first_not_of("0123456789abcdef", n.size() - 8) == std::string::npos) n.resize(n.size() - 9);
    return n;
}

// (a panorama sky isn't part of the name, unless it's all there is)
std::string displayName(const std::vector<std::string>& apks) {
    std::string n;
    for (const auto& p : apks) if (!isSkyPanoramaPath(p)) n += (n.empty() ? "" : " + ") + prettyHome(p);
    return n.empty() && !apks.empty() ? skyPanoramaName(apks[0]) : n;
}

// The folder Frame Studio runs from (the Frame payload ships beside the exe, in frame/).
fs::path exeDir() { return platform::exeDir(); }

// Studio's own files (settings, edits, recent homes, auto-saves): %APPDATA%\FrameStudio, ~/.local/share/FrameStudio,
// ~/Library/Application Support/FrameStudio.
fs::path dataDir() {
    // Made once (asked for every frame by some panels: creating the folders each time was a millisecond a frame)
    static const fs::path p = [] {
        fs::path d = platform::userDataDir() / L"FrameStudio";
        std::error_code ec;
        fs::create_directories(d / L"edits", ec);
        return d;
    }();
    return p;
}

bool g_selfTestRun = false;              // --selftest: saves go to a scratch library, never into My Environments

// My Environments: Documents/Frame Studio/Environments, where what you make is saved (File > Save). A self-test
// saves into <dataDir>/selftest/library instead (it saves its test home several times a run).
fs::path libraryDir() {
    const fs::path p = g_selfTestRun ? dataDir() / L"selftest" / L"library" : platform::documentsDir() / L"Frame Studio" / L"Environments";
    std::error_code ec;
    fs::create_directories(p, ec);
    return p;
}

// Runs a command line with no console window; stdout + stderr land in `out`. Returns the exit code.
// (Studio builds its command lines as wide strings: these pass them on as UTF-8.)
int run(const std::wstring& cmdline, const std::wstring& cwd, std::string& out) { return platform::run(narrow(cmdline), fs::path(cwd), out); }

// ssh / scp, quoted, with a trailing space, ready to prefix options.
std::wstring sshTool(const wchar_t* name) { return widen(platform::sshTool(narrow(name).c_str())); }

// For a command line: nothing in it a shell could read into.
std::string base64(const std::string& in) {
    static const char* b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string enc;
    for (size_t i = 0; i < in.size(); i += 3) {
        const uint32_t n = (static_cast<uint8_t>(in[i]) << 16) | (i + 1 < in.size() ? static_cast<uint8_t>(in[i + 1]) << 8 : 0) |
                           (i + 2 < in.size() ? static_cast<uint8_t>(in[i + 2]) : 0);
        enc += b64[(n >> 18) & 63]; enc += b64[(n >> 12) & 63];
        enc += i + 1 < in.size() ? b64[(n >> 6) & 63] : '='; enc += i + 2 < in.size() ? b64[n & 63] : '=';
    }
    return enc;
}

std::string lastLine(const std::string& s) {
    size_t e = s.find_last_not_of("\r\n ");
    if (e == std::string::npos) return {};
    size_t b = s.find_last_of('\n', e);
    return s.substr(b == std::string::npos ? 0 : b + 1, e + 1 - (b == std::string::npos ? 0 : b + 1));
}

// ── Column-major 4x4 math ───────────────────────────────────────────────────────────────────────

void identity(float* m) { std::memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }

void mul(const float* a, const float* b, float* o) {
    float r[16];
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row)
            r[c * 4 + row] = a[row] * b[c * 4] + a[4 + row] * b[c * 4 + 1] + a[8 + row] * b[c * 4 + 2] + a[12 + row] * b[c * 4 + 3];
    std::memcpy(o, r, 64);
}

void translation(float* m, float x, float y, float z) { identity(m); m[12] = x; m[13] = y; m[14] = z; }

bool invert(const float* m, float* out) {
    float inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (std::fabs(det) < 1e-20f) return false;
    for (int i = 0; i < 16; ++i) out[i] = inv[i] / det;
    return true;
}

void point(const float* m, const float* p, float* o) {
    float r[3];
    for (int k = 0; k < 3; ++k) r[k] = m[k] * p[0] + m[4 + k] * p[1] + m[8 + k] * p[2] + m[12 + k];
    std::memcpy(o, r, 12);
}

void direction(const float* m, const float* d, float* o) {
    float r[3];
    for (int k = 0; k < 3; ++k) r[k] = m[k] * d[0] + m[4 + k] * d[1] + m[8 + k] * d[2];
    std::memcpy(o, r, 12);
}

// Reversed-Z, infinite-far Vulkan projection (y-down) from view-space tangents — what the renderer expects.
Mat4 rendererProjection(float tx, float ty) {
    Mat4 m = {};
    m.m[0] = 1.0f / tx;
    m.m[5] = -1.0f / ty;
    m.m[14] = kNear;
    m.m[11] = -1.0f;
    return m;
}

// OpenGL-style projection for ImGuizmo and screen-space overlays.
// A gizmo result worth keeping: ImGuizmo can hand back NaNs (a rotate ring dragged edge-on, a view squashed to
// nothing mid-drag), and one would wreck what it moved (and be saved like that).
static bool finiteMatrix(const float* m) {
    for (int k = 0; k < 16; ++k) if (!std::isfinite(m[k])) return false;
    return true;
}

void glProjection(float tx, float ty, float* m) {
    const float f = 2000.0f;
    std::memset(m, 0, 64);
    m[0] = 1.0f / tx;
    m[5] = 1.0f / ty;
    m[10] = -(f + kNear) / (f - kNear);
    m[11] = -1.0f;
    m[14] = -2.0f * f * kNear / (f - kNear);
}

// ── Camera ──────────────────────────────────────────────────────────────────────────────────────

struct Camera {
    float pivot[3] = {0, 1.6f, -2.0f};
    float yaw = 0, pitch = 0, dist = 2.0f;

    void forward(float* f) const {
        f[0] = -std::sin(yaw) * std::cos(pitch);
        f[1] = std::sin(pitch);
        f[2] = -std::cos(yaw) * std::cos(pitch);
    }
    void eye(float* e) const {
        float f[3];
        forward(f);
        for (int k = 0; k < 3; ++k) e[k] = pivot[k] - f[k] * dist;
    }
    // camera-to-world (looks down -Z at yaw = pitch = 0)
    void pose(float* m) const {
        const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        m[0] = cy;       m[1] = 0;   m[2] = -sy;      m[3] = 0;
        m[4] = sy * sp;  m[5] = cp;  m[6] = cy * sp;  m[7] = 0;
        m[8] = sy * cp;  m[9] = -sp; m[10] = cy * cp; m[11] = 0;
        eye(&m[12]);
        m[15] = 1;
    }
    void playerView() {
        yaw = pitch = 0;
        dist = 2.0f;
        pivot[0] = 0; pivot[1] = 1.6f; pivot[2] = -dist;
    }
};

// ── Objects (one per uploaded mesh) ─────────────────────────────────────────────────────────────

bool byFileLayout = true;               // the Explorer's folders: the file's own layout (else Studio's groups by kind)

struct Object {
    size_t mesh = 0;                    // renderer mesh index
    int scene = -1;                     // HslScene::meshes index
    std::string name, surface;
    bool hidden = false, deleted = false, skybox = false;
    float pivot[16], pivot0[16];        // gizmo frame (now / as loaded); world = pivot * offset
    float offset[16];
    float lmin[3] = {0, 0, 0}, lmax[3] = {0, 0, 0};
    size_t triangles = 0;
    int source = 0;                     // HslScene::apkPaths index: 0 footprint, 1 vista
    int category = 0;                   // Category (outliner group)
    std::string label;                  // display name (name minus the cook's Root_Xform_/SM_/LBG_ prefixes)
    std::vector<std::string> folders;   // where it sits in its file (MeshData::path), outermost first
    int showFrom = -1, showTo = -1;     // shown only between these minutes of the day (-1: always)
    bool grab = false;                  // grab-able in the headset: the creator turned it on (never automatic)
    float mass = 1, bounce = 0.3f;      // ...its weight (kg) and bounce
    bool timed() const { return showFrom >= 0 && showTo >= 0 && showFrom != showTo; }
};

// A Gaussian splat object (HslScene::splats, the same index): Studio's side of it. It moves as a whole, from a gizmo
// frame at its middle, like an Object; the scene's worldFromModel follows (pivot * offset).
struct SplatItem {
    bool hidden = false, deleted = false;
    float pivot[16], pivot0[16];        // gizmo frame (now / as loaded)
    float offset[16];
    float lmin[3] = {0, 0, 0}, lmax[3] = {0, 0, 0};   // its splats' centres, in its own frame
    size_t count = 0;
};

// An object copied (Copy, or carried across a reload once pasted): its mesh as it stands (world matrix in it; its
// textures shared with the original's), its shader (for a home that hasn't it), and its Studio side.
struct ClipMesh {
    std::shared_ptr<const MeshData> md;
    std::shared_ptr<const ShaderProgramSrc> prog;
    Object meta;
};

// Outliner groups, in display order.
enum Category { kArchitecture, kProps, kPlants, kLights, kTerrain, kSky, kCategoryCount };
const char* kCategoryNames[kCategoryCount] = {"Architecture", "Furniture & Props", "Plants", "Lights & Glow", "Terrain & Water", "Sky"};

bool anyOf(const std::string& s, std::initializer_list<const char*> words) {
    for (const char* w : words) if (s.find(w) != std::string::npos) return true;
    return false;
}

int categorize(const std::string& name, const std::string& surface, bool skybox) {
    if (skybox) return kSky;
    std::string n = name + " " + surface;
    for (char& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (anyOf(n, {"emiss", "light", "lamp", "glow", "candle", "sconce", "globe", "lantern", "neon"})) return kLights;
    // plants by their words (the Draw tool brushes through them: "street" isn't a tree, "ravine" no vine; walkgrid.h),
    // but not ground with grass on it ("GrassGround": the brush lands on that)
    if (walkNameIsPlant(walkNameWords(name + " " + surface)) && !walkNameIsGround(name)) return kPlants;
    if (anyOf(n, {"terrain", "ground", "rock", "boulder", "cliff", "mountain", "water", "lake", "river", "waterfall", "sand",
                  "island", "ocean", "sea", "fog", "cloud", "hill", "dirt", "gravel", "shore"})) return kTerrain;
    if (anyOf(n, {"wall", "floor", "ceiling", "cieling", "beam", "trim", "window", "door", "platform", "moat", "blocker", "blkt",
                  "stair", "column", "pillar", "roof", "slat", "panel", "arch", "frame_", "baseboard", "tray", "portal"})) return kArchitecture;
    return kProps;
}

std::string cleanName(std::string n) {
    // Clay (.opa) meshes are named "<export>.fbx.<material>[_pbr...]": keep the material part.
    for (const char* ext : {".fbx.", ".FBX.", ".gltf.", ".glb."}) {
        const size_t f = n.rfind(ext);
        if (f != std::string::npos && f + std::strlen(ext) < n.size()) { n = n.substr(f + std::strlen(ext)); break; }
    }
    for (const char* pre : {"M_", "m_", "MI_", "mi_"})
        if (n.rfind(pre, 0) == 0 && n.size() > std::strlen(pre)) { n = n.substr(std::strlen(pre)); break; }
    for (const char* suf : {".mat.asset", ".mat", "_pbr"})
        if (n.size() > std::strlen(suf) && n.compare(n.size() - std::strlen(suf), std::strlen(suf), suf) == 0)
            n.erase(n.size() - std::strlen(suf));
    for (bool again = true; again;) {
        again = false;
        for (const char* pre : {"Root_Xform_", "root_xform_", "SM_", "sm_", "LBG_", "lbg_", "Geo_", "geo_"})
            if (n.rfind(pre, 0) == 0 && n.size() > std::strlen(pre)) { n = n.substr(std::strlen(pre)); again = true; }
    }
    return n;
}

// The environment's background sound in Studio: its settings (HomeSound: also how loud the home's own ambience
// plays) and the chosen file's bytes, shared so undo steps hold them without copies.
struct SoundState {
    HomeSound s;
    std::shared_ptr<const std::vector<uint8_t>> bytes;
    std::string name;                   // the file it came from, as shown
};

struct UndoStep {
    size_t object;
    float pivot[16];
    bool hidden, deleted;
    int group = 0;                      // steps sharing a non-zero group undo / redo together (one click, one Ctrl+Z)
    std::shared_ptr<HomeWorld> world;   // a world-layer edit: the whole layer as it was (object fields unused)
    std::shared_ptr<std::vector<AppSpot>> spots;   // ...and the app spots as they were
    std::shared_ptr<SoundState> sound;  // a sound edit: the sound as it was (object fields unused)
    int splat = -1;                     // a splat object's edit (pivot, hidden, deleted are its; object unused)
};

// The world layer's kinds of things (Studio's world editor).
enum WorldKind { kSpawn, kSeat, kHotspot, kCollider, kGravity, kAppSpot, kWorldKinds };
const char* kWorldNames[kWorldKinds] = {"Spawns", "Seats", "Teleport Hotspots", "Walls & Surfaces", "Gravity Zones", "App Spots"};

// What the viewport can show, each with its own switch (View > Show, the explorer's World headers).
enum ShowCat { kShowSpawns, kShowSeats, kShowHotspots, kShowFloors, kShowWalls, kShowSolidMeshes, kShowTriggers, kShowGravity, kShowWalkArea, kShowUnreached, kShowSteps, kShowAppSpots, kShowCats };
const char* kShowNames[kShowCats] = {"Spawn points", "Seats", "Teleport hotspots", "Drawn floors", "Surface shapes", "Surface & collider meshes", "Triggers", "Gravity zones", "Navmesh", "Floors out of reach",
                                     "Steps & ledges", "App spots"};
const uint32_t kShowColors[kShowCats] = {0x3fd2ff, 0x5fe07a, 0xffd84a, 0x4cd964, 0xff7a2e, 0xffa033, 0x9a9a9a, 0xc07aff, 0x2ec756, 0x808080, 0xff3fa4, 0xa0a0a6};

// A gravity zone's kind (WorldGravity::Kind), as Studio names and explains it.
const char* kGravityNames[3] = {"Direction", "Planet", "Walk on any surface"};
const char* kGravityHelp[3] = {
    "Inside the box, down is the box's -Y: rotate the zone to choose which way is down (a wall or the ceiling as the floor).",
    "Down points at the centre within the pull radius: walk all the way round it (made by older versions of Frame Studio).",
    "Inside the box, the surface under your feet is the floor: walk off the floor up a wall and across the ceiling."};

// A collider's role, as Studio names and explains it. There's one kind of surface: you walk on it where it's flat
// enough, and where it's too steep to walk up it's a wall (WorldCollider::Solid). A thing that isn't a floor (a vase,
// a sofa, a lamp) gets a Collider: it stops you, you never stand on it (Object). Or you walk through it (Trigger).
// (Older files' Floor and Wall roles are read as Solid: core/world.h.)
// The key held with a drag for more of a thing (Draw Seats: a row). Cmd on a Mac, where ImGui reads Cmd as Ctrl and
// makes Ctrl+click a right-click.
#ifdef __APPLE__
#define FS_MOD_KEY "Cmd"
#else
#define FS_MOD_KEY "Ctrl"
#endif

const char* kRoleHelp[7] = {
    "Walk on it where it's flat enough; where it's too steep to walk up, it's a wall.",
    "Walk on it where it's flat enough; where it's too steep to walk up, it's a wall.",
    "Walk on it where it's flat enough; where it's too steep to walk up, it's a wall.",
    "Doesn't block or carry you (Meta's trigger volumes).",
    "Stops you: you don't walk through it, and never stand on it.",
    "A floor drawn on a thing (Draw Floor): you can always stand on it, even on furniture.",
    "A piece of the navmesh (where you walk). A home with pieces is walked on them alone, exactly on their faces. Tab edits its corners."};
const uint32_t kRoleColors[7] = {0xffa033, 0x4cd964, 0xff7a2e, 0x9a9a9a, 0xb07aff, 0x4cd964, 0x2ec756};

// What an object is for the player: a Surface (one linked Solid collider of all its triangles: walkable where it's
// flat enough, a wall where it's too steep to walk up), walked through, or left to the walkable area (Auto).
enum SurfaceMode { kSurfNone, kSurfSolid, kSurfObject, kSurfTrigger, kSurfModes };
const char* kSurfNames[kSurfModes] = {"Auto", "Surface", "Collider", "Walk through"};
const char* kSurfHelp[kSurfModes] = {
    "Automatic: the navmesh decides from its shape (floors you can reach and stand under headroom; anything in the way blocks).",
    "Collision on, and you can stand on it: walk on it where it's flat enough; where it's too steep to walk up, it's a wall.",
    "Collision on: it stops you (you don't walk through it), and you never stand on it.",
    "No collision: you walk straight through it (leaves, curtains, light shafts). A trigger volume."};
constexpr float kFloorCos = 0.766f;        // cos 40 deg: steeper than this is wall, never floor
constexpr uint32_t kFloorTint = 0x4cd964, kWallTint = 0xff7a2e;
const char* kAutoPrefix = "Auto ";
const char* kMakeNavmeshTip = "Edit the navmesh's corners (Tab): it's made into pieces first, one for each area you can walk apart (Meta's\n"
                              "navmesh where the home has one), and from then on the home is walked on them alone, exactly on their\n"
                              "faces. Click corners, move them with the gizmo; X deletes, E extrudes, F fills. Tab when done.";
const char* kResetWalkTip = "Deletes the navmesh (one undo step): its pieces, what Auto-generate made, the painted floor and the saved\n"
                            "area go. Nothing is walkable then, and it isn't made again by itself: Auto-generate or Add Navmesh does.\n"
                            "What you placed or drew yourself (walls, seats, spawns, floors) stays.";        // surfaces World > Auto-generate made (a re-run replaces them)

enum class Tool { Move, Rotate, Scale, DrawFloor };

// ── Theme ───────────────────────────────────────────────────────────────────────────────────────

ImVec4 hex(uint32_t rgb, float a = 1.0f) {
    return ImVec4(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, a);
}

// Frame Studio's palette, laid out the way Blender works: areas on a near-black gutter, each with a header strip,
// panels on lighter boxes. The values are a theme's (see ThemeDef / applyThemeDef below) — the themes and their
// colours come from MetaDB (toastconcern.github.io). Runtime, not constexpr, so a theme can be switched live;
// everything drawn reads these, so changing them re-colours the whole editor.
uint32_t kPanel = 0x1c1c1c, kList = 0x191919, kListAlt = 0x1e1e1e, kBar = 0x151515, kWidget = 0x2b2b2b;
uint32_t kWidgetHover = 0x373737, kWidgetActive = 0x3d3d3d;
uint32_t kBlue = 0x1677c9, kBlueHover = 0x1a8fe8, kBlueActive = 0x135f9f, kSelect = 0x1f3a52;
uint32_t kAccent = 0x1a9fff, kText = 0xe6e6e6, kDim = 0x9a9a9a, kHeading = 0xc3c3c3;
uint32_t kLine = 0x2f2f2f, kSplit = 0x0e0e0e;                       // hairlines between things, and the gutter between areas
uint32_t kHeader = 0x1a1a1a, kPanelBox = 0x242424;                   // an area's header strip; a Properties panel's body
uint32_t kPanelHead = 0x2a2a2a;                                      // ...and its header row (a little lighter, as Blender's)
uint32_t kViewBg = 0x2c2c2c;                                         // the 3D viewport behind the home
uint32_t kToolBg = 0x191919, kToolHover = 0x202020;                 // the viewport's toolbar and navigation buttons
uint32_t kDanger = 0x4a2420, kDangerHover = 0xd4463a;               // Delete, Remove, Cancel the load
uint32_t kGo = 0x245c33, kGoHover = 0x74c98c;                       // Draw Floor, the chosen walk preset
uint32_t kPopup = 0x181818, kFieldActive = 0x151515;                // a dropdown's background; a field being typed in
uint32_t kScroll = 0x4a4a4a, kScrollHover = 0x5c5c5c, kScrollActive = 0x6d6d6d, kRowAlt = 0x242424;

ImU32 col(uint32_t rgb, float a = 1.0f) { return ImGui::ColorConvertFloat4ToU32(hex(rgb, a)); }

// Readable text whatever the theme: the WCAG contrast of two colours, and the text (white or near-black) that reads
// best on a background.
float luminance(uint32_t rgb) {
    auto ch = [&](int sh) { const float c = ((rgb >> sh) & 0xFF) / 255.0f; return c <= 0.03928f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); };
    return 0.2126f * ch(16) + 0.7152f * ch(8) + 0.0722f * ch(0);
}
float contrast(uint32_t a, uint32_t b) {
    const float la = luminance(a), lb = luminance(b);
    return (std::max(la, lb) + 0.05f) / (std::min(la, lb) + 0.05f);
}
uint32_t readableOn(uint32_t bg) { return contrast(0xffffff, bg) >= contrast(0x111111, bg) ? 0xffffff : 0x111111; }
bool g_lightTheme = false;      // the theme's background is light (Light, Paper): highlights are tints, text stays dark
uint32_t kStrong = 0xffffff;    // emphasised text (a selected row, the open tab): white on dark themes, the darkest on light
uint32_t kOnBlue = 0xffffff;    // text on a solid kBlue fill (primary buttons, the chosen segment, the time marker)

// Blend two packed RGB colours (t: 0 = a, 1 = b). Used to derive the editor's many greys from a theme's few tokens.
uint32_t mix(uint32_t a, uint32_t b, float t) {
    auto ch = [&](int sh) { const int x = (a >> sh) & 0xFF, y = (b >> sh) & 0xFF; return static_cast<uint32_t>(std::lround(x + (y - x) * t)) & 0xFF; };
    return (ch(16) << 16) | (ch(8) << 8) | ch(0);
}

// A theme, as MetaDB (toastconcern.github.io) defines it: a handful of tokens the whole editor is derived from.
struct ThemeDef {
    const char* name;
    uint32_t bg, panel, field, border, line, hover, text, muted, link, blue, blueHi, green, red, warn, warnHi;
};
// The MetaDB themes (css/style.css :root[data-theme]). Dark first (the default): the logo's colours, Steam blue
// (#1A9FFF, a deeper shade under white text) on its #151515.
const ThemeDef kThemes[] = {
    {"Dark",        0x151515, 0x1c1c1c, 0x1c1c1c, 0x3d3d3d, 0x2f2f2f, 0x202020, 0xe6e6e6, 0x9a9a9a, 0x1a9fff, 0x1677c9, 0x1a8fe8, 0x74c98c, 0xef8078, 0xc2352a, 0xd4463a},
    {"Midnight",    0x0e1626, 0x152034, 0x152034, 0x3d5177, 0x243350, 0x1b2840, 0xb8c2d4, 0x8794ab, 0x8fbcf5, 0x2f6fe0, 0x4886ef, 0x7fd396, 0xf08b83, 0xc2352a, 0xd4463a},
    {"Forest",      0x102a1c, 0x17351f, 0x17351f, 0x4f8a63, 0x2e5138, 0x1e4128, 0xdcefdd, 0x9dc0a4, 0x93dfa9, 0x2e7d4a, 0x25683c, 0x8ade9f, 0xf79184, 0xb3382a, 0x962c20},
    {"Forest Deep", 0x0e1611, 0x151f18, 0x151f18, 0x4d7a5c, 0x2b3a31, 0x1b271e, 0xd7e3d8, 0x94a998, 0x8ccfa2, 0x2c7548, 0x23603a, 0x85d398, 0xef8a80, 0xb3382a, 0x962c20},
    {"Ember",       0x2e1f16, 0x3a2820, 0x3a2820, 0x96795e, 0x573c2a, 0x452f24, 0xf4e2cf, 0xc0a48b, 0xf2ad60, 0xa35516, 0x8a4611, 0x93d193, 0xf79184, 0xb3382a, 0x962c20},
    {"Terminal",    0x030a05, 0x0a1a0e, 0x0a1a0e, 0x3f7a4c, 0x17361f, 0x102616, 0x6fe887, 0x4fb567, 0x8dfba6, 0x186b2f, 0x125223, 0x79e089, 0xff8f80, 0xa8291d, 0x8a2018},
    {"Contrast",    0x000000, 0x121212, 0x121212, 0x8a8a8a, 0x606060, 0x1e1e1e, 0xffffff, 0xd4d4d4, 0x9ecbff, 0x1d5fd6, 0x174fb4, 0x8ae8a3, 0xff9b93, 0xc2352a, 0xa02219},
    {"Paper",       0xf2e7d3, 0xfdf6e8, 0xfdf6e8, 0x8a785f, 0xcdb99a, 0xe6d7ba, 0x2b2620, 0x665b4c, 0x1f5591, 0x2f5d96, 0x24507f, 0x2b6136, 0xa3291a, 0xa3291a, 0x872015},
    {"Light",       0xffffff, 0xfafafa, 0xffffff, 0xc4c4c4, 0xe0e0e0, 0xf6f6f6, 0x1a1a1a, 0x6b6b6b, 0x1a4f9c, 0x1a5fd0, 0x144ba8, 0x1f6b34, 0xa32218, 0xa32218, 0x8a1d14},
    {"Blender",     0x1d1d1d, 0x303030, 0x282828, 0x6a6a6a, 0x262626, 0x3d3d3d, 0xe6e6e6, 0x9d9d9d, 0x71a8ff, 0x4772b3, 0x5680c2, 0x74c98c, 0xef8078, 0xc2352a, 0xd4463a},
};
constexpr int kThemeCount = static_cast<int>(sizeof(kThemes) / sizeof(kThemes[0]));
int g_theme = 0;   // the chosen theme (index into kThemes), saved in studio-settings.txt

// Derives the whole palette above from a theme's tokens, so a few colours colour the whole editor.
void applyThemeColors(const ThemeDef& t) {
    kBar = t.bg;
    kSplit = mix(t.bg, 0x000000, 0.18f);
    kPanel = t.panel;
    kList = mix(t.bg, t.panel, 0.55f);
    kListAlt = mix(t.panel, t.hover, 0.6f);
    kHeader = mix(t.bg, t.panel, 0.5f);
    kPanelBox = mix(t.panel, t.hover, 0.7f);
    kPanelHead = mix(kPanelBox, t.border, 0.12f);
    kWidget = mix(t.panel, t.border, 0.30f);
    kWidgetHover = mix(t.panel, t.border, 0.50f);
    kWidgetActive = mix(t.panel, t.border, 0.68f);
    kViewBg = mix(t.bg, t.border, 0.45f);
    kToolBg = mix(t.bg, t.panel, 0.7f);
    kToolHover = t.hover;
    kLine = t.line;
    kText = t.text;
    kHeading = mix(t.muted, t.text, 0.55f);
    kDim = t.muted;
    kBlue = t.blue;
    kBlueHover = t.blueHi;
    kBlueActive = mix(t.blue, t.bg, 0.30f);
    kSelect = mix(t.panel, t.blue, 0.40f);
    kDanger = mix(t.panel, t.warn, 0.55f);
    kDangerHover = t.warnHi;
    kGo = mix(t.blue, t.bg, 0.35f);     // (one accent: what's on is the theme's blue, as everything else)
    kGoHover = t.blueHi;
    kPopup = mix(t.bg, t.panel, 0.7f);
    kFieldActive = mix(t.bg, t.panel, 0.35f);
    kScroll = mix(t.panel, t.muted, 0.35f);
    kScrollHover = mix(t.panel, t.muted, 0.52f);
    kScrollActive = mix(t.panel, t.muted, 0.68f);
    kRowAlt = mix(t.panel, t.text, 0.05f);
    kAccent = t.link;     // the title's underline, the selected object's outline: the theme's brightest blue
    g_lightTheme = luminance(t.bg) > 0.5f;
    if (g_lightTheme) {     // a pale blue tint, so the dark text on it stays readable
        kGo = mix(t.panel, t.blue, 0.30f);
        kGoHover = mix(t.panel, t.blue, 0.42f);
    }
    kStrong = g_lightTheme ? t.text : 0xffffff;
    kOnBlue = readableOn(t.blue);
}

#include "inter_regular.h"           // Inter (SIL OFL 1.1: third_party/inter/LICENSE.txt), Blender's interface font
#include "inter_semibold.h"

// Fonts beside the body text (main loads them; null when the Windows font is missing, then the body font is used).
ImFont* g_fontBold = nullptr;           // section headers, the brand
ImFont* g_fontTitle = nullptr;          // the start screen's title
ImFont* fontOr(ImFont* f) { return f ? f : ImGui::GetFont(); }

// A primary (accent) button: the one thing a panel or screen is for, its text readable on the blue. Pop with
// ImGui::PopStyleColor(4).
void pushPrimary() {
    ImGui::PushStyleColor(ImGuiCol_Button, hex(kBlue));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hex(kBlueHover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, hex(kBlueActive));
    ImGui::PushStyleColor(ImGuiCol_Text, hex(kOnBlue));
}
// A button that throws something away. Pop with ImGui::PopStyleColor(3).
void pushDanger() {
    ImGui::PushStyleColor(ImGuiCol_Button, hex(kDanger));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hex(kDangerHover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, hex(kDanger));
}

void applyTheme(float scale) {
    applyThemeColors(kThemes[std::clamp(g_theme, 0, kThemeCount - 1)]);   // the chosen theme's colours into the palette
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 6;               // areas and floating windows: Blender's rounded corners
    s.ChildRounding = 4;
    s.FrameRounding = 4;
    s.PopupRounding = 5;
    s.GrabRounding = 3;
    s.TabRounding = 4;
    s.ScrollbarRounding = 4;
    s.WindowBorderSize = 0;
    s.ChildBorderSize = 0;
    s.PopupBorderSize = 1;
    s.FrameBorderSize = 0;
    s.DockingSeparatorSize = 3;         // the gutter between areas
    s.WindowTitleAlign = ImVec2(0.0f, 0.5f);
    s.WindowMenuButtonPosition = ImGuiDir_None;
    s.FramePadding = ImVec2(7, 3);      // a widget 20 px high: Blender's unit
    s.ItemSpacing = ImVec2(4, 3);
    s.ItemInnerSpacing = ImVec2(4, 4);
    s.WindowPadding = ImVec2(10, 8);
    s.CellPadding = ImVec2(5, 2);
    s.ScrollbarSize = 8;
    s.GrabMinSize = 8;
    s.IndentSpacing = 14;
    s.TabBarBorderSize = 0;
    s.TabBarOverlineSize = 2;
    s.SeparatorTextBorderSize = 1;
    s.SeparatorTextPadding = ImVec2(0, 4);
    s.SeparatorTextAlign = ImVec2(0.0f, 0.5f);
    s.DisabledAlpha = 0.45f;
    s.ScaleAllSizes(scale);
    ImVec4* c = s.Colors;
    c[ImGuiCol_Text] = hex(kText);
    c[ImGuiCol_TextDisabled] = hex(kDim);
    c[ImGuiCol_WindowBg] = hex(kPanel);
    c[ImGuiCol_ChildBg] = hex(0, 0);
    c[ImGuiCol_PopupBg] = hex(kPopup, 0.98f);
    c[ImGuiCol_Border] = hex(kLine);
    c[ImGuiCol_BorderShadow] = hex(0, 0);
    c[ImGuiCol_FrameBg] = hex(kWidget);
    c[ImGuiCol_FrameBgHovered] = hex(kWidgetHover);
    c[ImGuiCol_FrameBgActive] = hex(kFieldActive);      // a field being typed in: dark
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_TitleBgCollapsed] = hex(kHeader);
    c[ImGuiCol_MenuBarBg] = hex(kBar);
    c[ImGuiCol_ScrollbarBg] = hex(0, 0);
    c[ImGuiCol_ScrollbarGrab] = hex(kScroll);
    c[ImGuiCol_ScrollbarGrabHovered] = hex(kScrollHover);
    c[ImGuiCol_ScrollbarGrabActive] = hex(kScrollActive);
    c[ImGuiCol_CheckMark] = hex(kText);
    c[ImGuiCol_SliderGrab] = hex(kBlue);
    c[ImGuiCol_SliderGrabActive] = hex(kBlueHover);
    c[ImGuiCol_Button] = hex(kWidget);
    c[ImGuiCol_ButtonHovered] = hex(kWidgetHover);
    c[ImGuiCol_ButtonActive] = g_lightTheme ? hex(mix(kPanel, kBlue, 0.32f)) : hex(kBlue);
    c[ImGuiCol_Header] = hex(kSelect);
    // menu items light up blue: solid on dark themes (light text reads on it), a light tint on light themes (dark text)
    c[ImGuiCol_HeaderHovered] = g_lightTheme ? hex(mix(kPanel, kBlue, 0.22f)) : hex(kBlue, 0.85f);
    c[ImGuiCol_HeaderActive] = g_lightTheme ? hex(mix(kPanel, kBlue, 0.32f)) : hex(kBlue);
    c[ImGuiCol_Separator] = c[ImGuiCol_SeparatorHovered] = hex(kLine);
    c[ImGuiCol_SeparatorActive] = hex(kBlue);
    c[ImGuiCol_ResizeGrip] = hex(0, 0);
    c[ImGuiCol_ResizeGripHovered] = hex(kBlue, 0.6f);
    c[ImGuiCol_ResizeGripActive] = hex(kBlue);
    c[ImGuiCol_Tab] = hex(kBar);
    c[ImGuiCol_TabHovered] = hex(kWidgetHover);
    c[ImGuiCol_TabSelected] = hex(kHeader);
    c[ImGuiCol_TabSelectedOverline] = hex(kBlue);           // which of an area's tabs is open, at a glance
    c[ImGuiCol_TabDimmed] = hex(kBar);
    c[ImGuiCol_TabDimmedSelected] = hex(kHeader);
    c[ImGuiCol_TabDimmedSelectedOverline] = hex(kBlue, 0.5f);
    c[ImGuiCol_DockingPreview] = hex(kBlue, 0.55f);
    c[ImGuiCol_DockingEmptyBg] = hex(kSplit);
    c[ImGuiCol_TableHeaderBg] = hex(kHeader);
    c[ImGuiCol_TableBorderStrong] = c[ImGuiCol_TableBorderLight] = hex(kLine);
    c[ImGuiCol_TableRowBg] = hex(0, 0);
    c[ImGuiCol_TableRowBgAlt] = hex(kRowAlt);
    c[ImGuiCol_PlotHistogram] = hex(kBlue);
    c[ImGuiCol_PlotHistogramHovered] = hex(kBlueHover);
    c[ImGuiCol_TextSelectedBg] = hex(kBlue, g_lightTheme ? 0.28f : 0.45f);
    c[ImGuiCol_DragDropTarget] = hex(kAccent);
    c[ImGuiCol_NavHighlight] = hex(kBlue);
    c[ImGuiCol_ModalWindowDimBg] = hex(0x000000, 0.55f);
}

// ── The app ─────────────────────────────────────────────────────────────────────────────────────

struct Studio {
    // The window it's shown in, as the window code (Win32 or GLFW) provides it.
    struct WindowHooks {
        std::function<void(const std::string&)> setTitle;
        std::function<void()> requestClose;                  // as if its close box was clicked (asks to save first)
        // The window's picture as shown (UI included), RGBA, top row first; false when it can't be read back.
        std::function<bool(std::vector<u8>& rgba, int& width, int& height)> capture;
    } window;
    float scale = 1.0f;
    // The spaces between things, one set everywhere: tight (an icon or swatch and its words, the default between
    // items), a gap (between buttons and fields on a row), a group (between groups); and a dialog's buttons' width.
    float gapTight() const { return 4 * scale; }
    float gap() const { return 8 * scale; }
    float gapGroup() const { return 16 * scale; }
    float dialogButtonW() const { return 150 * scale; }
    HslRenderer renderer;
    VkSampler viewSampler = VK_NULL_HANDLE;
    VkDescriptorSet viewTex = VK_NULL_HANDLE;
    uint32_t viewW = 0, viewH = 0;          // renderer size
    ImVec2 viewPos, viewSize;               // viewport rect (screen pixels) from the last UI frame
    bool rendered = false;                  // the renderer image holds a frame this tick
    bool viewDrawn = false;                 // the UI drew that image this frame (the 3D view is rendered after it)
    bool viewHasFrame = false;              // the renderer's image has been rendered since it was made (so it's in
                                            // TRANSFER_SRC): a resize makes a new one, UNDEFINED until rendered
    float renderMs = 0;                     // status bar: smoothed 3D frame time

    // Home
    std::unique_ptr<HslScene> scene;
    // Animation timeline (bottom of the viewport): the clock every animation reads, and the home's ambience.
    float animTime = 0, animLength = 0;
    bool animPlaying = true;
    std::chrono::steady_clock::time_point animTick = std::chrono::steady_clock::now();
    AudioPlayer ambience;
    AudioPlayer addedSound;                 // the background sound added to the environment (soundPanel)
    SoundState sound;
    std::vector<std::string> homePaths;     // footprint [+ vista]
    std::string homeName;
    std::vector<Object> objects;
    int selected = -1;
    // More objects selected with it (Ctrl+click or Shift+click in the view or the Outliner). `selected` stays the one
    // the gizmo and the Object tab show.
    std::vector<int> alsoSelected;
    bool isSelected(int i) const { return i == selected || std::find(alsoSelected.begin(), alsoSelected.end(), i) != alsoSelected.end(); }
    // Every object selected, the gizmo's first; deleted ones left out.
    std::vector<int> selectedObjects() const {
        std::vector<int> out;
        if (selected >= 0 && selected < static_cast<int>(objects.size()) && !objects[selected].deleted) out.push_back(selected);
        for (int i : alsoSelected)
            if (i >= 0 && i < static_cast<int>(objects.size()) && !objects[i].deleted && i != selected) out.push_back(i);
        return out;
    }
    // Shift+click on an object: in the selection, or out of it if it was.
    void toggleSelected(int i) {
        if (i == selected) {
            selected = -1;
            if (!alsoSelected.empty()) { selected = alsoSelected.back(); alsoSelected.pop_back(); }
        } else if (auto it = std::find(alsoSelected.begin(), alsoSelected.end(), i); it != alsoSelected.end()) {
            alsoSelected.erase(it);
        } else {
            if (selected >= 0) alsoSelected.push_back(selected);
            selected = i;
        }
        splatSel = -1;
        wKind = wIndex = -1;
    }
    std::vector<SplatItem> splatItems;      // per HslScene::splats entry
    int splatSel = -1;                      // the selected splat object (selected and wKind are -1 then)
    bool dirty = false;
    std::vector<UndoStep> undo, redo;
    int undoGroup = 0, nextUndoGroup = 1;   // pushUndo tags steps with undoGroup while a batch is open
    std::vector<std::vector<std::string>> recent;   // File > Open Recent: each entry footprint [+ vista]
    bool showControls = false;              // Help > Controls
    updater::Updater updates;               // Frame Studio's own updates (studio/updater.h)
    bool showUpdate = false;                // the update window (Help > Check for Updates, or the top bar's button)
    bool restartAfterClose = false;         // "Restart": start the updated copy once this one has closed
    std::chrono::steady_clock::time_point nextUpdateCheck = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool testing = false;                   // --selftest: leave the recent list and edits alone
    struct TestEye { ImVec2 at; std::vector<size_t> members; };
    std::vector<TestEye> testEyes;          // --selftest: the explorer's eye buttons this frame (folders and rows)
    float animBase = 0;                     // completed timeline loops: HSL shaders read one continuous clock
    // World editor: the selected world item (kind -1 = none), what is drawn, and whether the layer was edited.
    int wKind = -1, wIndex = -1;
    bool showWorld = true;
    // What the viewport shows. View only: the per-item eyes (hidden) are kept with the world layer.
    bool showCat[kShowCats] = {true, true, true, true, true, false, false, true, true, false, true, true};   // (floors out of reach: never shown)
    bool showMeshes = true;                 // the home's own objects
    bool isolating = false;                 // View > Show Only Selected (I)
    int isoObject = -1, isoKind = -1, isoIndex = -1, isoSplat = -1;
    bool gizmoHot = false;                  // the mouse was over the gizmo last frame (see viewport())
    HomeWorld dragBase;                     // the world layer as a gizmo drag began: scaling resizes from it
    std::shared_ptr<HomeWorld> fieldBefore; // properties: the world layer as the active field was clicked
    bool fieldPushed = false;               // ...and whether its undo step is already in
    bool worldEdited = false;
    // Save Environment runs in the background (baking a big home takes seconds).
    std::thread saver;
    std::atomic<bool> saving{false};
    std::string saveStatus;
    std::string savedEnvironment;           // the last .fenv written (recent list, Send to Frame)
    std::atomic<bool> saveFailed{false};    // the last Save didn't make it: still unsaved
    bool fastPack = true;                   // File > Faster Saving: parallel LZMA chunks (~1% bigger; fast-pack.txt), on unless turned off
    // World > Trim What Can't Be Seen (visibility_bake.h). The pass runs in the background on a copy of the home as it
    // is; what it finds is applied to the open home (index lists shrink, solid meshes get cullBack: their backs aren't
    // drawn) and saved with it. Put Back undoes it. Show what was trimmed: the triangles it took out, red. Saving trims
    // the file the same way (Trim when saving) unless the home is trimmed as it is already.
    struct TrimJob {
        std::atomic<bool> done{false};
        uint64_t sig = 0;                   // walkSignature() when it started: anything else when it ends, and it's stale
        VisibilityResult vis;
        bool ran = false;
        std::string error;                  // why it didn't run
    };
    struct UntrimmedMesh { int scene; std::vector<u32> indices; std::vector<float> normals; bool cullBack; };
    std::shared_ptr<TrimJob> trimJob;       // detached: closing the home or Studio never waits for it
    uint64_t trimmedSig = 0;                // walkSignature() of the home the last trim was of
    bool trimOnSave = true;                 // World > Trim when saving (trim-on-save.txt), on unless turned off
    bool trimWanted = false;                // (FS_TRIM: run once the home is up)
    std::vector<UntrimmedMesh> untrimmed;   // the meshes trimming changed, as they were before it
    std::vector<GuideVertex> trimmedGuide;  // what it took out
    bool showTrimmed = false;
    std::string trimStatus;
    // Edit > Settings: this PC's (studio-settings.txt) and the headset's (frame-home/settings.json over ssh).
    struct StudioPerf { float viewScale = 1.0f; int msaa = 4; int textureCap = 2048; int anisotropy = 8; };
    StudioPerf studioPerf, studioPerfAtStart;
    bool showSettings = false;
    PerfSettings headsetPerf;
    std::string headsetStats, headsetStatus = "Not read from the headset yet";   // statusMutex
    std::atomic<bool> headsetLoaded{false};
    PerfSettings headsetPerfOnHeadset;      // what the headset has, as last read or written
    std::atomic<bool> headsetBusy{false};
    std::thread headsetThread;
    // Debug menu: the 3D view's debug views, the home report, and the headset's debug tools (frame-home/debug.json).
    int debugView = HslRenderer::kViewNormal;
    unsigned debugHide = 0;
    bool showReport = false;
    std::unique_ptr<HomeReport> report;     // for reportScene
    const HslScene* reportScene = nullptr;
    uint64_t reportGen = 0;                 // ...and the loadGen it was made for
    bool showHeadsetDebug = false;
    DebugSettings headsetDebug;             // statusMutex
    std::string headsetDebugStatus = "Not read from the headset yet", headsetReport;   // statusMutex
    long headsetClock = 0;                  // the headset's clock minus this PC's, seconds (picture requests use its time)
    std::atomic<bool> headsetDebugBusy{false}, headsetDebugLoaded{false};
    std::thread headsetDebugThread;

    // Background load
    std::thread loader;
    std::atomic<int> loadState{0};          // 0 idle, 1 loading, 2 ready, 3 failed
    bool uploading = false;                 // meshes still streaming to the GPU (a few per frame)
    bool texLoading = false;                // then every texture, before the home is shown
    int benchFrames = 0;                    // FS_BENCH_PICK: frames to wait (viewport sized) before the click benchmark
    std::unique_ptr<HslScene> loaded;
    std::vector<std::string> loadingPaths;
    std::string loadError;
    // A load that takes too long can be stopped. The loader can't be interrupted mid-parse, so a stopped one is
    // let go (detached) and whatever it finishes with is thrown away: each load has a generation number, and
    // only the current generation publishes its result.
    std::atomic<uint64_t> loadGen{0};
    std::mutex loadMutex;
    std::chrono::steady_clock::time_point loadStarted{};
    float loadPromptAfter = 45;             // seconds of loading before asking whether to keep waiting
    bool loadPromptOpen = false;
    bool loadAbandoned = false;             // a stopped loader may still be running: exit without destructors

    // Send to Frame
    std::thread sender;
    std::atomic<bool> sending{false};
    std::mutex statusMutex;
    std::string frameStatus = "Not sent yet";
    char frameHost[128] = {};               // ssh target for the headset (frame-host.txt; default kFrameHost)

    // Headset > Install on Steam Frame: Frame Home + environments, as the headset's environment
    std::thread installer;
    std::atomic<bool> installing{false};
    std::string installStatus = "Not installed from this PC yet";   // statusMutex
    std::vector<std::string> installEnvs;   // .fenv files to send
    bool installOpenHome = true;

    // View
    Camera cam;
    Tool tool = Tool::Move;
    bool localSpace = false;
    float flySpeed = 2.0f;
    int drag = -1;                          // mouse button dragging the camera (0 alt-orbit, 1 fly, 2 MMB)
    bool flying = false;
    ImVec2 clickPos;
    bool clickArmed = false;
    bool gizmoWasUsing = false;
    std::vector<float> clip;                // selection wire: clip-space vertices of the selected mesh
    char filter[128] = {};
    std::set<int> collapsed;                // outliner groups the user folded
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    // ── Home lifecycle ──

    void setStatus(const std::string& s) { std::lock_guard<std::mutex> l(statusMutex); frameStatus = s; }
    void setInstallStatus(const std::string& s) { std::lock_guard<std::mutex> l(statusMutex); installStatus = s; }
    std::string getInstallStatus() { std::lock_guard<std::mutex> l(statusMutex); return installStatus; }

    void loadSettings() {
        loadHost();
        if (FILE* f = platform::openFile((dataDir() / L"trim-on-save.txt").c_str(), "rb")) { trimOnSave = std::fgetc(f) != '0'; std::fclose(f); }
        if (FILE* f = platform::openFile((dataDir() / L"studio-settings.txt").c_str(), "rb")) {
            char line[128];
            while (std::fgets(line, sizeof line, f)) {
                float v = 0;
                char key[64] = {};
                if (std::sscanf(line, "%63[^=]=%f", key, &v) != 2) continue;
                const std::string k = key;
                if (k == "viewScale") studioPerf.viewScale = std::clamp(v, 0.25f, 1.0f);
                else if (k == "msaa") studioPerf.msaa = static_cast<int>(v);
                else if (k == "textureCap") studioPerf.textureCap = static_cast<int>(v);
                else if (k == "anisotropy") studioPerf.anisotropy = static_cast<int>(v);
                else if (k == "theme") g_theme = std::clamp(static_cast<int>(v), 0, kThemeCount - 1);
            }
            std::fclose(f);
        }
        studioPerfAtStart = studioPerf;
        setTextureCap(static_cast<uint32_t>(studioPerf.textureCap));
        if (FILE* f = platform::openFile((dataDir() / L"fast-pack.txt").c_str(), "rb")) { fastPack = std::fgetc(f) == '1'; std::fclose(f); }
    }

    void saveStudioPerf() {
        if (FILE* f = platform::openFile((dataDir() / L"studio-settings.txt").c_str(), "wb")) {
            std::fprintf(f, "viewScale=%.2f\nmsaa=%d\ntextureCap=%d\nanisotropy=%d\ntheme=%d\n", studioPerf.viewScale, studioPerf.msaa, studioPerf.textureCap, studioPerf.anisotropy, g_theme);
            std::fclose(f);
        }
        setTextureCap(static_cast<uint32_t>(studioPerf.textureCap));
    }

    // The headset's settings and stats, read (or written, when `write`) over ssh on a worker thread.
    void headsetSettings(bool write) {
        if (headsetBusy.exchange(true)) return;
        if (headsetThread.joinable()) headsetThread.join();
        const std::string host8 = hostArg(), json = headsetPerf.toJson();
        headsetThread = std::thread([this, write, host8, json] {
            const std::wstring ssh = sshTool(L"ssh") + L"-o BatchMode=yes -o ConnectTimeout=8 " + widen(host8) + L" ";
            std::string out;
            if (write) {   // base64: nothing in the command line for a shell to read into
                const std::string enc = base64(json);
                const int rc = run(ssh + L"\"echo " + widen(enc) + L" | base64 -d > frame-home/settings.json.part && mv -f frame-home/settings.json.part frame-home/settings.json\"", L"", out);
                std::lock_guard<std::mutex> l(statusMutex);
                if (rc == 0) { headsetStatus = "Saved on the headset: Frame Home applies it now"; headsetPerf.fromJson(json); headsetPerfOnHeadset = headsetPerf; }
                else { headsetStatus = "Couldn't save: " + lastLine(out); headsetPerf = headsetPerfOnHeadset; }   // show what it still has
                headsetBusy = false;
                return;
            }
            // Markers around each file: ssh's own messages share the output, and a missing file is just empty.
            const int rc = run(ssh + L"\"echo @@settings; cat frame-home/settings.json 2>/dev/null; echo; echo @@stats; cat frame-home/stats.json 2>/dev/null; true\"", L"", out);
            std::lock_guard<std::mutex> l(statusMutex);
            const size_t a = out.find("@@settings\n"), sep = out.find("@@stats");
            if (rc != 0 || a == std::string::npos || sep == std::string::npos || sep < a) {
                headsetStatus = "Can't reach the headset (" + host8 + "): " + lastLine(out); headsetBusy = false; return; }
            PerfSettings p;
            if (p.fromJson(out.substr(a + 11, sep - a - 11))) { headsetPerf = p; headsetPerfOnHeadset = p; headsetLoaded = true; }
            headsetStats.clear();
            try {
                const tinyjson::Value st = tinyjson::parse(out.substr(sep + 7));
                if (!st.isObject() || !st.has("gpuMs")) throw std::runtime_error("no stats");
                char line[200];
                std::snprintf(line, sizeof line, "%.1f of %.1f ms a frame  \u00b7  %d x %d per eye (%.0f%%)  \u00b7  foveation %s",
                              st["gpuMs"].asFloat(), st["budgetMs"].asFloat(), static_cast<int>(st["width"].asFloat()), static_cast<int>(st["height"].asFloat()),
                              st["scale"].asFloat() * 100, !st["foveation"].boolVal ? "off" : st["eyeTracking"].boolVal ? "following your eyes" : "on (eyes not tracked right now)");
                headsetStats = line;
            } catch (...) {}
            headsetStatus = headsetLoaded ? "Read from the headset" : "The headset has no settings yet (install Frame Home first)";
            headsetBusy = false;
        });
    }

    void settingsWindow() {
        if (!showSettings) return;
        ImGui::SetNextWindowSize(ImVec2(560 * scale, 0), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (!ImGui::Begin("Settings", &showSettings, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) { ImGui::End(); return; }
        const float lw = 170 * scale;
        auto choice = [&](const char* label, const char* const* opts, int n, int cur, const char* tip) -> int {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(label, ImGui::FindRenderedTextEnd(label));   // not the "##id" part
            if (tip && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
            ImGui::SameLine(lw);
            int picked = -1;
            ImGui::PushID(label);
            for (int i = 0; i < n; ++i) {
                if (i) ImGui::SameLine();
                const bool on = i == cur;
                if (on) ImGui::PushStyleColor(ImGuiCol_Button, hex(kBlue));
                if (ImGui::Button(opts[i])) picked = i;
                if (on) ImGui::PopStyleColor();
            }
            ImGui::PopID();
            return picked;
        };
        // A percentage, any whole number 0-100 (drag, or Ctrl+click and type one): returns it once you let go (-1
        // meanwhile), so the headset gets one change, not one per pixel dragged. zero: what 0 is called.
        auto percentSetting = [&](const char* label, const char* id, float value, const char* zero, const char* tip) -> int {
            static std::map<std::string, int> editing;   // (a slider being dragged: its value until let go)
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(label);
            if (tip && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
            ImGui::SameLine(lw);
            const auto it = editing.find(id);
            int p = it != editing.end() ? it->second : static_cast<int>(std::lround(value * 100));
            ImGui::SetNextItemWidth(240 * scale);
            ImGui::SliderInt(id, &p, 0, 100, p == 0 ? zero : "%d%%", ImGuiSliderFlags_AlwaysClamp);
            if (ImGui::IsItemDeactivatedAfterEdit()) { editing.erase(id); return std::clamp(p, 0, 100); }
            if (ImGui::IsItemActive()) editing[id] = p;
            else editing.erase(id);
            return -1;
        };
        ImGui::SeparatorText("This PC (Frame Studio)");
        {
            static const char* scales[] = {"50%", "75%", "100%"};
            int cur = studioPerf.viewScale < 0.6f ? 0 : studioPerf.viewScale < 0.9f ? 1 : 2;
            if (int p = choice("Viewport resolution", scales, 3, cur, "Draws the 3D view at a share of its size: lower is faster on big homes."); p >= 0) {
                studioPerf.viewScale = p == 0 ? 0.5f : p == 1 ? 0.75f : 1.0f; saveStudioPerf(); }
            static const char* aa[] = {"Off", "2x", "4x"};
            cur = studioPerf.msaa >= 4 ? 2 : studioPerf.msaa >= 2 ? 1 : 0;
            if (int p = choice("Anti-aliasing", aa, 3, cur, "Smooths jagged edges in the 3D view."); p >= 0) { studioPerf.msaa = p == 2 ? 4 : p == 1 ? 2 : 1; saveStudioPerf(); }
            static const char* caps[] = {"1024", "2048", "4096", "Full"};
            cur = studioPerf.textureCap == 1024 ? 0 : studioPerf.textureCap == 2048 ? 1 : studioPerf.textureCap == 4096 ? 2 : 3;
            if (int p = choice("Texture limit", caps, 4, cur, "Largest texture size kept on this PC's graphics card. Lower uses less video memory."); p >= 0) {
                studioPerf.textureCap = p == 0 ? 1024 : p == 1 ? 2048 : p == 2 ? 4096 : 0; saveStudioPerf(); }
            static const char* af[] = {"4x", "8x", "16x"};
            cur = studioPerf.anisotropy >= 16 ? 2 : studioPerf.anisotropy >= 8 ? 1 : 0;
            if (int p = choice("Texture filtering", af, 3, cur, "Keeps floors and walls sharp at an angle."); p >= 0) { studioPerf.anisotropy = p == 2 ? 16 : p == 1 ? 8 : 4; saveStudioPerf(); }
            const bool restartNeeded = studioPerf.msaa != studioPerfAtStart.msaa || studioPerf.anisotropy != studioPerfAtStart.anisotropy;
            ImGui::TextDisabled("%s", restartNeeded ? "Anti-aliasing and texture filtering apply the next time Frame Studio starts."
                                                    : "The texture limit applies to homes opened from now on.");
        }
        ImGui::Spacing();
        ImGui::SeparatorText("Steam Frame (Frame Home)");
        {
            std::string status, stats;
            bool loaded;
            PerfSettings hp;
            {
                std::lock_guard<std::mutex> l(statusMutex);
                status = headsetStatus; stats = headsetStats; loaded = headsetLoaded; hp = headsetPerf;
            }
            ImGui::BeginDisabled(headsetBusy || !loaded);
            bool changed = false;
            static const char* res[] = {"Auto", "80%", "100%", "120%", "140%"};
            int cur = hp.autoResolution ? 0 : hp.resolution < 0.9f ? 1 : hp.resolution < 1.1f ? 2 : hp.resolution < 1.3f ? 3 : 4;
            if (int p = choice("Resolution", res, 5, cur, "Auto keeps every frame on time and sharpens whenever the home is light enough (70-150%)."); p >= 0) {
                hp.autoResolution = p == 0; if (p > 0) hp.resolution = 0.6f + 0.2f * p; changed = true; }
            static const char* fr[] = {"Full", "Half"};
            if (int p = choice("Frame rate", fr, 2, hp.frameRate, "Half draws the environment every other frame and turns it with your head in between, as Meta's home does: "
                               "each frame gets twice the GPU time."); p >= 0) { hp.frameRate = p; changed = true; }
            static const char* aa[] = {"Off", "2x", "4x"};
            cur = hp.msaa >= 4 ? 2 : hp.msaa >= 2 ? 1 : 0;
            if (int p = choice("Anti-aliasing##hs", aa, 3, cur, nullptr); p >= 0) { hp.msaa = p == 2 ? 4 : p == 1 ? 2 : 1; changed = true; }
            static const char* af[] = {"4x", "8x", "16x"};
            cur = hp.anisotropy >= 16 ? 2 : hp.anisotropy >= 8 ? 1 : 0;
            if (int p = choice("Texture filtering##hs", af, 3, cur, nullptr); p >= 0) { hp.anisotropy = p == 2 ? 16 : p == 1 ? 8 : 4; changed = true; }
            static const char* fov[] = {"Off", "Fixed", "Eye tracked"};
            if (int p = choice("Foveated rendering", fov, 3, hp.foveation, "Full detail where you look, coarser toward the edges, using the Steam Frame's eye tracking. "
                               "The time it frees goes to resolution (with Auto)."); p >= 0) { hp.foveation = p; changed = true; }
            static const char* lv[] = {"Gentle", "Medium", "Strong"};
            ImGui::BeginDisabled(hp.foveation == 0);
            if (int p = choice("Foveation strength", lv, 3, hp.foveationLevel - 1, nullptr); p >= 0) { hp.foveationLevel = p + 1; changed = true; }
            static const char* tl[] = {"Off", "80\u00b0", "86\u00b0", "90\u00b0"};
            cur = hp.tempLimit <= 0 ? 0 : hp.tempLimit <= 82 ? 1 : hp.tempLimit <= 88 ? 2 : 3;
            if (int p = choice("Keep cool", tl, 4, cur, "Above this temperature the edges of view give up a little detail at a time until the headset cools "
                               "(where you look stays sharp). A hot Steam Frame slows its GPU to a third."); p >= 0) {
                hp.tempLimit = p == 0 ? 0 : p == 1 ? 80 : p == 2 ? 86 : 90; changed = true; }
            ImGui::EndDisabled();
            ImGui::Spacing();
            ImGui::TextDisabled("Moving around");
            static const char* walk[] = {"Off", "Smooth"};
            if (int p = choice("Walking##hs", walk, 2, hp.walk, "Left stick: walk where you look. Off for teleport only."); p >= 0) { hp.walk = p; changed = true; }
            static const char* tp[] = {"Off", "Instant", "Slide"};
            if (int p = choice("Teleport##hs", tp, 3, hp.teleport, "Right stick forward aims, let go to go there: in a blink, or gliding there."); p >= 0) { hp.teleport = p; changed = true; }
            static const char* tn[] = {"Snap", "Smooth"};
            if (int p = choice("Turning##hs", tn, 2, hp.turn, "Right stick left / right."); p >= 0) { hp.turn = p; changed = true; }
            static const char* sa[] = {"30\u00b0", "45\u00b0", "90\u00b0"};
            ImGui::BeginDisabled(hp.turn != 0);
            if (int p = choice("Snap angle##hs", sa, 3, hp.snapAngle >= 90 ? 2 : hp.snapAngle >= 45 ? 1 : 0, nullptr); p >= 0) { hp.snapAngle = p == 2 ? 90 : p == 1 ? 45 : 30; changed = true; }
            ImGui::EndDisabled();
            static const char* sp[] = {"Slow", "Normal", "Fast"};
            if (int p = choice("Walking speed##hs", sp, 3, hp.moveSpeed < 1.7f ? 0 : hp.moveSpeed < 2.5f ? 1 : 2, nullptr); p >= 0) {
                hp.moveSpeed = p == 0 ? 1.4f : p == 1 ? 2.0f : 3.0f; changed = true; }
            static const char* vg[] = {"Off", "Gentle", "Strong"};
            if (int p = choice("Comfort vignette", vg, 3, hp.vignette, "Darkens the edges of view while the stick moves or turns you. Helps if smooth walking makes you queasy.");
                p >= 0) { hp.vignette = p; changed = true; }
            static const char* sm[] = {"Shown", "Hidden"};
            if (int p = choice("Seat markers", sm, 2, hp.seatMarkers ? 0 : 1, "Markers on the seats near you. Hidden, pointing at a seat still finds it."); p >= 0) {
                hp.seatMarkers = p == 0 ? 1 : 0; changed = true; }
            ImGui::Spacing();
            ImGui::TextDisabled("The environment");
            static const char* vol[] = {"Off", "25%", "50%", "75%", "100%"};
            (void)vol;
            if (int p = percentSetting("Volume", "##hsvolume", hp.volume, "Off", "All of the environment's sound."); p >= 0) {
                hp.volume = p / 100.0f; changed = true; }
            if (int p = percentSetting("During games", "##hsgamevolume", hp.gameVolume, "Muted",
                                       "How loud the environment's sound is while a game in a window is playing, so you hear the game over it. Muted pauses it.");
                p >= 0) { hp.gameVolume = p / 100.0f; changed = true; }
            static const char* an[] = {"Play", "Hold still"};
            if (int p = choice("Animations", an, 2, hp.animations ? 0 : 1, "Hold still stops the environment's moving parts; animated environments then cost less."); p >= 0) {
                hp.animations = p == 0 ? 1 : 0; changed = true; }
            static const char* mr[] = {"Half rate", "Full rate"};
            if (int p = choice("Behind the Steam menu", mr, 2, hp.menuRate, "With the menu open the environment is only its backdrop. Half rate leaves the GPU to the menu and its apps.");
                p >= 0) { hp.menuRate = p; changed = true; }
            ImGui::EndDisabled();
            if (changed) {
                { std::lock_guard<std::mutex> l(statusMutex); headsetPerf = hp; headsetStatus = "Saving\u2026"; }
                headsetSettings(true);
            }
            if (!stats.empty()) ImGui::TextDisabled("Now on the headset: %s", stats.c_str());
            ImGui::BeginDisabled(headsetBusy);
            if (ImGui::Button(headsetBusy ? "Working\u2026" : "Read from Headset")) headsetSettings(false);
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextWrapped("%s", status.c_str());
            ImGui::TextDisabled("Anti-aliasing, filtering and foveation on / off restart Frame Home (a few seconds).");
        }
        ImGui::End();
    }

    // ── Debug ──

    // The object showing scene mesh si, selected and framed (the report's lists point at meshes).
    void selectSceneMesh(int si) {
        for (size_t i = 0; i < objects.size(); ++i)
            if (objects[i].scene == si && !objects[i].deleted) { selected = static_cast<int>(i); wKind = wIndex = -1; frameSelected(); return; }
    }

    // Debug > Home Report: what the open home is made of, what it costs and what's wrong with it. Rows that name a mesh
    // select it.
    void reportWindow() {
        if (!showReport) return;
        if (!scene) { showReport = false; return; }
        // (the load as well as the address: a home opened after closing one can be given the same address)
        if (!report || reportScene != scene.get() || reportGen != loadGen) {
            report = std::make_unique<HomeReport>(makeHomeReport(*scene, scene->world.walkGridCache ? &scene->world : nullptr));
            reportScene = scene.get();
            reportGen = loadGen;
        }
        ImGui::SetNextWindowSize(ImVec2(640 * scale, 560 * scale), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (!ImGui::Begin("Home Report", &showReport, ImGuiWindowFlags_NoCollapse)) { ImGui::End(); return; }
        const HomeReport& r = *report;
        ImGui::TextUnformatted(r.name.c_str());
        if (!r.format.empty()) { ImGui::SameLine(); ImGui::TextDisabled("%s", r.format.c_str()); }
        ImGui::TextWrapped("%zu meshes, %.2f M triangles (%zu see-through, %zu cut-out, %zu animated), %zu shaders", r.meshes, r.triangles / 1e6, r.seeThrough,
                           r.cutout, r.animated, r.programs);
        ImGui::TextWrapped("%zu textures: %.0f MB compressed, %.0f MB decoded; geometry %.0f MB", r.textures, r.textureMB, r.decodedMB, r.geometryMB);
        if (r.walkArea >= 0) ImGui::TextWrapped("%.0f m² to walk on; %zu spawns, %zu seats, %zu surfaces", r.walkArea, r.spawns, r.seats, r.colliders);
        else ImGui::TextWrapped("%zu spawns, %zu seats, %zu surfaces", r.spawns, r.seats, r.colliders);
        if (ImGui::Button("Check Again")) report.reset();
        ImGui::SameLine();
        if (ImGui::Button("Copy as Text")) ImGui::SetClipboardText(r.text().c_str());
        ImGui::BeginChild("##report", ImVec2(0, 0), ImGuiChildFlags_None);
        auto row = [&](const std::string& text, int mesh, uint32_t color, int id) {
            ImGui::PushID(id);
            ImGui::PushStyleColor(ImGuiCol_Text, hex(color));
            if (ImGui::Selectable(text.c_str(), mesh >= 0 && selected >= 0 && objects[selected].scene == mesh) && mesh >= 0) selectSceneMesh(mesh);
            ImGui::PopStyleColor();
            if (mesh >= 0 && ImGui::IsItemHovered()) ImGui::SetTooltip("Select %s", r.meshName(mesh).c_str());
            ImGui::PopID();
        };
        ImGui::SeparatorText("Problems");
        if (r.problems.empty()) ImGui::TextDisabled("Nothing wrong found.");
        for (size_t i = 0; i < r.problems.size(); ++i) {
            const HomeProblem& pr = r.problems[i];
            row(std::string(pr.level >= 2 ? "Broken: " : pr.level == 1 ? "" : "Note: ") + pr.what, pr.mesh, pr.level >= 2 ? 0xe06c66 : pr.level == 1 ? kText : kDim,
                static_cast<int>(i));
        }
        if (debugView == HslRenderer::kViewCost) {
            ImGui::SeparatorText("Costliest right now (this PC's GPU, both eyes' share)");
            const auto top = renderer.costliest(10);
            if (top.empty()) ImGui::TextDisabled("Measuring…");
            for (size_t i = 0; i < top.size(); ++i) {
                char b[64];
                std::snprintf(b, sizeof b, "%7.3f ms  ", top[i].first);
                row(b + (top[i].second >= 0 && static_cast<size_t>(top[i].second) < scene->meshes.size() ? scene->meshes[top[i].second].name : std::string("?")),
                    top[i].second, kText, 1000 + static_cast<int>(i));
            }
        }
        ImGui::SeparatorText("Most triangles");
        for (size_t i = 0; i < r.biggestMeshes.size(); ++i) {
            char b[64];
            std::snprintf(b, sizeof b, "%9zu  ", r.biggestMeshes[i].tris);
            row(b + r.meshName(r.biggestMeshes[i].mesh), r.biggestMeshes[i].mesh, kText, 2000 + static_cast<int>(i));
        }
        ImGui::SeparatorText("Biggest textures");
        for (size_t i = 0; i < r.biggestTextures.size(); ++i) {
            const HomeReport::Tex& t = r.biggestTextures[i];
            char b[128];
            std::snprintf(b, sizeof b, "%6.1f MB  %ux%u, %u mip%s, %zu mesh%s  ", t.mb, t.w, t.h, t.mips, t.mips == 1 ? "" : "s", t.users, t.users == 1 ? "" : "es");
            row(b + r.meshName(t.mesh), t.mesh, kText, 3000 + static_cast<int>(i));
        }
        ImGui::EndChild();
        ImGui::End();
    }

    // The headset's debug tools over ssh (on a worker thread): 0 read debug.json and the report, 1 write debug.json,
    // 2 ask for a picture and bring it here (opened when it arrives).
    void headsetDebugCall(int action) {
        if (headsetDebugBusy.exchange(true)) return;
        if (headsetDebugThread.joinable()) headsetDebugThread.join();
        DebugSettings d;
        {
            std::lock_guard<std::mutex> l(statusMutex);
            d = headsetDebug;
            headsetDebugStatus = action == 0 ? "Reading…" : action == 1 ? "Saving…" : "Asking for a picture…";
        }
        if (action == 2) d.shot = static_cast<int>(std::time(nullptr) + headsetClock);   // in the headset's time
        const std::string host8 = hostArg();
        headsetDebugThread = std::thread([this, action, d, host8] {
            const std::wstring ssh = sshTool(L"ssh") + L"-o BatchMode=yes -o ConnectTimeout=8 " + widen(host8) + L" ";
            auto done = [&](const std::string& st) { std::lock_guard<std::mutex> l(statusMutex); headsetDebugStatus = st; headsetDebugBusy = false; };
            std::string out;
            if (action == 0) {
                const int rc = run(ssh + L"\"echo @@debug; cat frame-home/debug.json 2>/dev/null; echo; echo @@time; date +%s; echo @@report; cat frame-home/logs/report.txt 2>/dev/null; true\"", L"", out);
                const size_t a = out.find("@@debug\n"), t = out.find("@@time\n"), rp = out.find("@@report\n");
                if (rc != 0 || a == std::string::npos || t == std::string::npos || rp == std::string::npos) return done("Can't reach the headset (" + host8 + "): " + lastLine(out));
                DebugSettings got;
                if (!got.fromJson(out.substr(a + 8, t - a - 8))) got = DebugSettings();   // none: everything off
                const long headsetNow = std::atol(out.c_str() + t + 7);
                std::lock_guard<std::mutex> l(statusMutex);
                headsetDebug = got;
                if (headsetNow > 0) headsetClock = headsetNow - static_cast<long>(std::time(nullptr));
                headsetReport = out.substr(rp + 9);
                headsetDebugLoaded = true;
                headsetDebugStatus = "Read from the headset";
                headsetDebugBusy = false;
                return;
            }
            const int rc = run(ssh + L"\"echo " + widen(base64(d.toJson())) + L" | base64 -d > frame-home/debug.json.part && mv -f frame-home/debug.json.part frame-home/debug.json\"", L"", out);
            if (rc != 0) return done("Couldn't save: " + lastLine(out));
            { std::lock_guard<std::mutex> l(statusMutex); headsetDebug = d; }
            if (action == 1) return done("Saved: Frame Home shows it within a second");
            // The picture: Frame Home takes it on its next frame; then the newest one comes here.
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            out.clear();
            if (run(ssh + L"\"ls -t frame-home/logs/frame-*.png 2>/dev/null | head -1\"", L"", out) != 0) return done("Couldn't look for the picture: " + lastLine(out));
            std::string remote = lastLine(out);
            if (remote.find("frame-") == std::string::npos || remote.find(".png") == std::string::npos) return done("No picture yet: is the environment showing?");
            for (char c : remote) if (!std::isalnum(static_cast<unsigned char>(c)) && !std::strchr("/-_.", c)) return done("Unexpected picture name: " + remote);
            const fs::path dir = dataDir() / L"pictures";
            std::error_code ec;
            fs::create_directories(dir, ec);
            const std::string name = remote.substr(remote.find_last_of('/') + 1);
            out.clear();
            const std::wstring scp = sshTool(L"scp") + L"-q -o BatchMode=yes -o ConnectTimeout=8 ";
            if (run(scp + widen(host8) + L":" + widen(remote) + L" \"" + widen(name) + L"\"", dir.wstring(), out) != 0) return done("Couldn't copy the picture: " + lastLine(out));
            platform::openPath(narrow(fs::path((dir / widen(name)).c_str()).wstring()));
            done("Picture saved: " + narrow((dir / widen(name)).wstring()));
        });
    }

    // Debug > Headset Debug: the Environments panel's Debug page, from here.
    void headsetDebugWindow() {
        if (!showHeadsetDebug) return;
        ImGui::SetNextWindowSize(ImVec2(600 * scale, 0), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (!ImGui::Begin("Headset Debug", &showHeadsetDebug, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) { ImGui::End(); return; }
        DebugSettings d;
        std::string status, rep;
        {
            std::lock_guard<std::mutex> l(statusMutex);
            d = headsetDebug; status = headsetDebugStatus; rep = headsetReport;
        }
        const float lw = 170 * scale;
        auto choice = [&](const char* label, const char* const* opts, int n, int cur, const char* tip) -> int {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(label, ImGui::FindRenderedTextEnd(label));
            if (tip && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
            ImGui::SameLine(lw);
            int picked = -1;
            ImGui::PushID(label);
            for (int i = 0; i < n; ++i) {
                if (i) ImGui::SameLine();
                const bool on = i == cur;
                if (on) ImGui::PushStyleColor(ImGuiCol_Button, hex(kBlue));
                if (ImGui::Button(opts[i])) picked = i;
                if (on) ImGui::PopStyleColor();
            }
            ImGui::PopID();
            return picked;
        };
        ImGui::BeginDisabled(headsetDebugBusy || !headsetDebugLoaded);
        bool changed = false;
        static const char* views[] = {"Normal", "Wireframe", "Meshes", "GPU cost", "Overdraw"};
        if (int p = choice("View##hd", views, 5, d.view, "What Frame Home draws: the environment, or how it's made and what it costs."); p >= 0) { d.view = p; changed = true; }
        static const char* wl[] = {"Hidden", "Shown"};
        if (int p = choice("World layer##hd", wl, 2, d.world, "Where you can walk (green), surfaces and colliders, spawns, seats and gravity zones."); p >= 0) {
            d.world = p; changed = true; }
        static const char* lo[] = {"Shown", "Left out"};
        if (int p = choice("See-through##hd", lo, 2, d.hideSeeThrough, "Glass, water, glow and fog."); p >= 0) { d.hideSeeThrough = p; changed = true; }
        if (int p = choice("Cut-out##hd", lo, 2, d.hideCutout, "Leaves, grass and fences."); p >= 0) { d.hideCutout = p; changed = true; }
        if (int p = choice("Sky##hd", lo, 2, d.hideSky, nullptr); p >= 0) { d.hideSky = p; changed = true; }
        ImGui::EndDisabled();
        if (changed) {
            { std::lock_guard<std::mutex> l(statusMutex); headsetDebug = d; }
            headsetDebugCall(1);
        }
        ImGui::BeginDisabled(headsetDebugBusy || !headsetDebugLoaded);
        if (ImGui::Button("Take a Picture")) headsetDebugCall(2);
        ImGui::SameLine();
        ImGui::BeginDisabled(!d.any());
        if (ImGui::Button("Turn Debug Views Off")) { { std::lock_guard<std::mutex> l(statusMutex); const int shot = headsetDebug.shot; headsetDebug = DebugSettings(); headsetDebug.shot = shot; } headsetDebugCall(1); }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(headsetDebugBusy);
        if (ImGui::Button(headsetDebugBusy ? "Working…" : "Read from Headset##hd")) headsetDebugCall(0);
        ImGui::EndDisabled();
        ImGui::TextWrapped("%s", status.c_str());
        if (!rep.empty()) {
            ImGui::SeparatorText("The environment showing on the headset");
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 560 * scale);
            ImGui::TextUnformatted(rep.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::TextDisabled("Debug views are off again whenever Frame Home restarts.");
        ImGui::End();
    }

    void loadHost() {
        std::snprintf(frameHost, sizeof frameHost, "%s", kFrameHost);
        if (FILE* f = platform::openFile((dataDir() / L"frame-host.txt").c_str(), "rb")) {
            char line[128] = {};
            if (std::fgets(line, sizeof line, f)) {
                std::string h = line;
                while (!h.empty() && std::isspace(static_cast<unsigned char>(h.back()))) h.pop_back();
                if (!h.empty()) std::snprintf(frameHost, sizeof frameHost, "%s", h.c_str());
            }
            std::fclose(f);
        }
    }
    void saveHost() {
        if (FILE* f = platform::openFile((dataDir() / L"frame-host.txt").c_str(), "wb")) { std::fprintf(f, "%s\n", frameHost); std::fclose(f); }
    }
    // The ssh target, safe for a command line (an alias or user@host: nothing a shell could act on).
    std::string hostArg() const {
        std::string h;
        for (const char* c = frameHost; *c; ++c)
            if (std::isalnum(static_cast<unsigned char>(*c)) || std::strchr("@.-_:", *c)) h += *c;
        return h.empty() ? kFrameHost : h;
    }
    std::string status() { std::lock_guard<std::mutex> l(statusMutex); return frameStatus; }

    // File > Open Recent, kept in recent.txt (one home per line, its APKs separated by '|').
    void loadRecent() {
        recent.clear();
        FILE* f = platform::openFile((dataDir() / L"recent.txt").c_str(), "rb");
        if (!f) return;
        char line[8192];
        while (std::fgets(line, sizeof line, f) && recent.size() < 8) {
            std::string l = line;
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
            std::vector<std::string> paths;
            for (size_t a = 0, b; a < l.size(); a = b + 1) {
                b = l.find('|', a);
                if (b == std::string::npos) b = l.size();
                if (b > a) paths.push_back(l.substr(a, b - a));
            }
            if (!paths.empty()) recent.push_back(paths);
        }
        std::fclose(f);
    }

    void addRecent(const std::vector<std::string>& paths) {
        if (testing) return;
        recent.erase(std::remove(recent.begin(), recent.end(), paths), recent.end());
        recent.insert(recent.begin(), paths);
        if (recent.size() > 8) recent.resize(8);
        FILE* f = platform::openFile((dataDir() / L"recent.txt").c_str(), "wb");
        if (!f) return;
        for (const auto& r : recent) {
            std::string l;
            for (const auto& p : r) l += (l.empty() ? "" : "|") + p;
            std::fprintf(f, "%s\n", l.c_str());
        }
        std::fclose(f);
    }

    // One line per APK: "Vista · HSL · v210.0.0.0.502".
    std::string sourceLine(size_t i) const {
        if (!scene || i >= scene->sources.size()) return {};
        const HslSourceInfo& s = scene->sources[i];
        return s.role + " \u00b7 " + s.format + (s.version.empty() ? "" : " \u00b7 " + std::string(std::isdigit(static_cast<unsigned char>(s.version[0])) ? "v" : "") + s.version);
    }

    fs::path worldFile() const { return dataDir() / L"edits" / widen(frameName(homePaths.front()) + ".world.json"); }

    fs::path editsFile() const { return dataDir() / L"edits" / widen(frameName(homePaths.front()) + ".edits.json"); }

    void updateTitle() {
        std::wstring t = L"Frame Studio";
        if (!homeName.empty()) t = widen(shownName()) + (dirty ? L"*" : L"") + L" \u2014 Frame Studio";
        if (window.setTitle) window.setTitle(narrow(t));
    }

    bool confirmDiscard() {
        if (!dirty) return true;
        const platform::Answer r = platform::ask("Frame Studio", "Save your changes to " + shownName() + " first?", true);
        if (r == platform::Answer::Cancel) return false;
        if (r == platform::Answer::Yes) {
            if (saving && saver.joinable()) saver.join();             // an auto-save under way: this Save after it, not queued (closing doesn't wait for a queue)
            saveToLibrary();                                           // (the environment saves from its own copies)
            if (dirty) return false;                                   // it couldn't even start: stay, the changes are still here
        }
        return true;
    }

    // A footprint opened on its own is paired with a vista (it's only the room: the lighting, sky and world outside
    // ship in a vista): the one it was last opened with, else the one beside it, else you pick one of those beside it.
    std::string vistaFootprint;                 // waiting for its vista to be picked
    std::vector<std::string> vistaChoices;
    bool pairVista(std::vector<std::string>& paths) {
        if (paths.size() != 1 || !isFootprintApk(paths[0])) return true;
        for (const auto& r : recent)
            if (r.size() == 2 && r[0] == paths[0] && fs::exists(fs::path(widen(r[1])))) { paths.push_back(r[1]); return true; }
        const std::vector<std::string> v = vistasBeside(paths[0]);
        if (v.size() == 1) { paths.push_back(v[0]); return true; }
        if (v.empty()) return true;                                    // none: the room alone (the banner offers Add Vista)
        vistaFootprint = paths[0];
        vistaChoices = v;
        return false;
    }
    void vistaPicker() {
        if (vistaChoices.empty()) return;
        if (!ImGui::IsPopupOpen("Pick a vista")) ImGui::OpenPopup("Pick a vista");
        ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (!ImGui::BeginPopupModal("Pick a vista", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
        ImGui::Text("%s is a footprint: the room.", prettyHome(vistaFootprint).c_str());
        ImGui::TextDisabled("Its lighting, sky and the world outside come from a vista. They become one home (one file on the Frame).");
        ImGui::Spacing();
        std::vector<std::string> pick;
        for (const auto& v : vistaChoices)
            if (ImGui::Button((prettyHome(v) + "##" + v).c_str(), ImVec2(260 * scale, 0))) pick = {vistaFootprint, v};
        ImGui::Spacing();
        if (ImGui::Button("The room alone", ImVec2(260 * scale, 0))) pick = {vistaFootprint};
        if (!pick.empty()) { vistaChoices.clear(); vistaFootprint.clear(); ImGui::CloseCurrentPopup(); }
        ImGui::EndPopup();
        if (pick.size() == 2) open(pick);
        else if (pick.size() == 1) open(pick, false);
    }

    void open(std::vector<std::string> paths, bool pair = true) {
        if (paths.size() == 1 && isFenvBundlePath(paths[0])) { openBundle(paths[0]); return; }   // a bundle: its environments, listed
        if (paths.empty() || loadState == 1 || saving) return;
        if (blenderBusy) { note("Wait for the Blender export to finish"); return; }   // (it reads this home's meshes)
        if (pair) carry = Carry();                                     // another environment: nothing carries over
        if (pair && !pairVista(paths)) return;                         // asked which vista: opens from the picker
        if (!confirmDiscard()) return;
        if (loader.joinable()) loader.join();
        paths = footprintFirst(paths);
        loadingPaths = paths;
        loadError.clear();
        loadState = 1;
        loadStarted = std::chrono::steady_clock::now();
        loadPromptAfter = 45;
        const uint64_t gen = ++loadGen;
        loader = std::thread([this, paths, gen] {
            auto s = std::make_unique<HslScene>();
            std::string err;
            bool ok = false;
            try { ok = loadHslScene(paths, *s, err); }
            catch (const std::exception&) { ok = false; err = "not enough memory to open it"; }   // (not an end to Studio)
            std::lock_guard<std::mutex> l(loadMutex);
            if (gen != loadGen) return;                   // stopped meanwhile: drop it
            if (ok) { loaded = std::move(s); loadState = 2; }
            else { loadError = err.empty() ? "could not load the home" : err; loadState = 3; }
        });
    }

    // Stops a load in progress: the background parse (let go, its result dropped) or the GPU upload after it.
    // Whatever home was open before the load stays closed (opening one already replaced it).
    void stopLoading() {
        bool parsing;
        {
            std::lock_guard<std::mutex> l(loadMutex);
            parsing = loadState == 1;
            ++loadGen;
            if (loadState == 1 && loader.joinable()) { loader.detach(); loadAbandoned = true; }
            else if (loader.joinable()) loader.join();
            loadState = 0;
            loaded.reset();
        }
        if (parsing && carry.any && scene && !uploading && !texLoading) {
            // the same environment being reloaded (Add Vista, Import Models): still the one open, with your changes
            carry = Carry();
            dirty = true;
            updateTitle();
        } else if (uploading || texLoading || scene) {
            vkDeviceWaitIdle(renderer.device());
            screens.stop();
            renderer.unload();
            resetTrim();
            ambience.stop();
            addedSound.stop();
            sound = SoundState();
            dropWalkJob();
            scene.reset();
            objects.clear();
            splatItems.clear();
            splatSel = -1;
            undo.clear();
            redo.clear();
            homePaths.clear();
            homeName.clear();
            selected = -1;
            wKind = wIndex = -1;
            dirty = worldEdited = false;
            uploading = texLoading = false;
            updateTitle();
        }
        loadPromptOpen = false;
        std::fprintf(stderr, "[studio] loading stopped by the user\n");
    }

    bool isLoading() const { return loadState == 1 || uploading || texLoading; }
    // Whether the window's picture can change without any input: the frame pacer stops drawing when it can't.
    bool viewChangesByItself() const { return isLoading() || saving || flying || walking || (scene && animPlaying) || walkJob; }   // (a walk bake: shown when done)

    // After loadPromptAfter seconds: keep waiting (asked again a minute later), stop loading, or close Studio now.
    void loadPrompt() {
        if (!isLoading()) {   // the load finished (or failed) with the question up: take it down
            if (loadPromptOpen && ImGui::BeginPopupModal("Still loading", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) { ImGui::CloseCurrentPopup(); ImGui::EndPopup(); }
            loadPromptOpen = false;
            return;
        }
        const float secs = std::chrono::duration<float>(std::chrono::steady_clock::now() - loadStarted).count();
        if (!loadPromptOpen && secs > loadPromptAfter) { loadPromptOpen = true; ImGui::OpenPopup("Still loading"); }
        ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (!ImGui::BeginPopupModal("Still loading", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) return;
        ImGui::PushTextWrapPos(440 * scale);
        const std::string what = loadingPaths.empty() ? std::string("this home") : displayName(loadingPaths);
        ImGui::TextWrapped("%s has been loading for %.0f seconds (%s).", what.c_str(), secs,
                           loadState == 1 ? "reading and converting it" : uploading ? "uploading it to the graphics card" : "loading its textures");
        ImGui::TextDisabled("Big homes with a vista can take a while on the first open.");
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (ImGui::Button("Keep Waiting", ImVec2(dialogButtonW(), 0))) { loadPromptAfter = secs + 60; loadPromptOpen = false; ImGui::CloseCurrentPopup(); }
        ImGui::SameLine();
        if (ImGui::Button("Stop Loading", ImVec2(dialogButtonW(), 0))) { ImGui::CloseCurrentPopup(); ImGui::EndPopup(); stopLoading(); return; }
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, hex(kDanger));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hex(kDangerHover));
        if (ImGui::Button("Close Frame Studio", ImVec2(dialogButtonW(), 0))) {
            // Now, not after the load: nothing of a home still loading can be lost, and waiting is what stalled.
            std::fprintf(stderr, "[studio] closed by the user while loading\n");
            std::fflush(stderr);
            std::_Exit(0);
        }
        ImGui::PopStyleColor(2);
        ImGui::EndPopup();
    }

    // A footprint (the room) gets its baked lighting, sky and outside world from a vista: add one to it.
    void addVistaDialog() {
        if (homePaths.empty() || loadState == 1 || saving) return;    // (open() would refuse the reload: the changes must stay unsaved)
        const std::vector<std::string> picked = platform::openFiles("Add a vista (e.g. Shell Env Vista Calming)", {{"Meta vista", {"*.apk"}}}, false);
        if (picked.empty()) return;
        carryAcrossReload();                                           // the same environment, with a vista now
        dirty = false;
        open({homePaths.front(), picked.front()}, false);
    }

    bool footprintAlone() const {
        if (homePaths.size() != 1) return false;
        std::string n = homePaths.front();
        for (char& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return n.find("footprint") != std::string::npos;
    }

    // Pick the footprint, or the footprint and its vista together (Ctrl-click both).
    void openDialog() {
        const std::vector<std::string> picked = platform::openFiles("Open a home (footprint + vista together), an environment (.fenv), a bundle or models",
            {{"Homes, environments and models", {"*.apk", "*.fenv", "*.fbundle", "*.glb", "*.gltf", "*.fbx", "*.obj", "*.stl", "*.ply", "*.splat", "*.spz"}}, {"Meta home", {"*.apk"}},
             {"Frame environment", {"*.fenv"}}, {"Environment bundle", {"*.fbundle"}}, {"Model (Blender, Unity, 3D print, scan)", {"*.glb", "*.gltf", "*.fbx", "*.obj", "*.stl", "*.ply"}},
             {"Gaussian splats (Polycam, Luma, Scaniverse, Postshot...)", {"*.ply", "*.splat", "*.spz"}}}, true);
        if (picked.empty()) return;
        open(picked);
    }

    // Main thread: upload the finished load and build the object list.
    // Diagnostics (FS_BENCH_PICK=1): click a 6x4 grid over the viewport without touching the mouse, timing the
    // pick and the selection highlight each click builds.
    void benchPick() {
        double worstPick = 0, worstSel = 0;
        for (int gy = 0; gy < 4; ++gy)
            for (int gx = 0; gx < 6; ++gx) {
                const float x = viewPos.x + viewSize.x * (gx + 0.5f) / 6, y = viewPos.y + viewSize.y * (gy + 0.5f) / 4;
                const auto a = std::chrono::steady_clock::now();
                const int hit = pick(x, y);
                const auto b = std::chrono::steady_clock::now();
                renderer.setSelection(hit >= 0 ? static_cast<int>(objects[hit].mesh) : -1);
                const auto c = std::chrono::steady_clock::now();
                const double pm = std::chrono::duration<double, std::milli>(b - a).count(), sm = std::chrono::duration<double, std::milli>(c - b).count();
                worstPick = std::max(worstPick, pm);
                worstSel = std::max(worstSel, sm);
                std::fprintf(stderr, "[bench] click (%d,%d) -> %s [%s]: pick %.1f ms, highlight %.1f ms\n", gx, gy,
                             hit >= 0 ? objects[hit].name.c_str() : "nothing",
                             hit >= 0 ? scene->meshes[objects[hit].scene].shaderPath.c_str() : "", pm, sm);
            }
        // Leave the biggest hit selected (highlight drawn every frame from now on) to exercise the overlay draw.
        int best = -1;
        size_t bestTris = 0;
        for (int gy = 0; gy < 4; ++gy)
            for (int gx = 0; gx < 6; ++gx) {
                const int hit = pick(viewPos.x + viewSize.x * (gx + 0.5f) / 6, viewPos.y + viewSize.y * (gy + 0.5f) / 4);
                if (hit < 0) continue;
                const size_t t = scene->meshes[objects[hit].scene].indices.size();
                if (t > bestTris) { bestTris = t; best = hit; }
            }
        selected = best;
        std::fprintf(stderr, "[bench] leaving '%s' selected (%zu indices)\n", best >= 0 ? objects[best].label.c_str() : "nothing", bestTris);
        std::fprintf(stderr, "[bench] worst pick %.1f ms, worst highlight %.1f ms\n", worstPick, worstSel);
    }

    void finishLoad() {
        if (benchFrames > 0 && --benchFrames == 0) benchPick();
        finishBlenderExport();
        // a rectangle's or polygon's corners go when its tool does (another tool, Draw Wall or Seats, another shape)
        if (!shapeCorners.empty() && !(tool == Tool::DrawFloor && drawWhat == DrawWhat::Floor &&
                                       (floorShape == FloorShape::Rect || floorShape == FloorShape::Polygon)))
            shapeCorners.clear();
        if (!saving && saver.joinable()) {
            saver.join();
            if (!savedEnvironment.empty()) { recentInfo.erase(savedEnvironment + "|"); addRecent({savedEnvironment}); savedEnvironment.clear(); }
            if (saveFailed.exchange(false)) { dirty = true; updateTitle(); }
        }
        if (!saving && saveQueued && scene && !uploading) { saveQueued = false; saveToLibrary(); }   // a Save asked for mid auto-save
        if (!bundleBusy && bundler.joinable()) { bundler.join(); bundleFinished(); }
        if (scene && dirty && !saving && !uploading && loadState == 0 && std::chrono::steady_clock::now() - autosavedAt > std::chrono::minutes(5)) {
            autosaveVersion();
            autosavedAt = std::chrono::steady_clock::now();
        }
        if (loadState == 3) {
            if (loader.joinable()) loader.join();
            loadState = 0;
            if (carry.any && scene) { dirty = true; updateTitle(); }   // a reload that failed: the one open keeps its changes, unsaved
            carry = Carry();
            platform::message("Couldn't open this home", loadError, platform::Icon::Warning);
            return;
        }
        if (uploading) {                                  // a few milliseconds of GPU upload per frame
            if (!renderer.loadStep(12.0)) return;
            uploading = false;
            buildObjects();
            renderer.requestAllTextures();                // everything at once: nothing streams in while moving
            texLoading = renderer.texturesPending() > 0;
            if (!texLoading && std::getenv("FS_BENCH_PICK")) benchFrames = 30;
            return;
        }
        if (texLoading) {
            if (renderer.texturesPending() == 0) {
                texLoading = false;
                if (std::getenv("FS_BENCH_PICK")) benchFrames = 30;
            }
            return;
        }
        if (loadState != 2) return;
        if (loader.joinable()) loader.join();
        loadState = 0;
        screens.stop();
        renderer.unload();
        resetTrim();
        dropWalkJob();
        scene = std::move(loaded);
        windSign = 2;                       // read again off this home's floor
        walkShown.reset(); walkReport = WalkReport{}; walkSig = 0; walkPending = walkSaveNext = false; walkGuideDirty = true;
        walkAsStored = !carry.any;          // a home just opened shows its saved area as it is (a reload carries edits: baked again)
        objects.clear();
        splatItems.clear();
        splatSel = -1;
        undo.clear();
        redo.clear();
        selected = -1;
        wKind = wIndex = -1;
        isolating = false;
        dropViewActions();
        worldEdited = false;
        dirty = false;
        homePaths = loadingPaths;
        homeName = displayName(homePaths);
        // Save keeps everything in My Environments: an environment that lives there saves back into itself; anything
        // else (a home or models, a .fenv from Downloads or a bundle, an auto-saved version) is a new one there, named
        // on its first save. Export writes a copy anywhere.
        if (!carry.any) envFile = homePaths.size() == 1 && isFenvPath(homePaths[0]) && inLibrary(homePaths[0]) ? homePaths[0] : std::string();
        autosavedAt = std::chrono::steady_clock::now();
        addRecent(homePaths);
        takeCarriedPastes();                          // (a reload: what was pasted in comes along)
        renderer.setDynamicMeshes(scene->animatedMeshes);
        screens.stop();
        renderer.beginLoad(*scene);
        animTime = animBase = 0;
        animPlaying = true;
        animLength = scene->animDuration > 0 ? scene->animDuration : 60.0f;   // no authored loop: a minute of shader time
        sound = SoundState();                         // (the saved one comes back with the edits)
        restartSounds();
        uploading = true;
        cam.playerView();
        updateTitle();
    }

    // Once every mesh is on the GPU: the editable object list, saved edits, and the view.
    void buildObjects() {
        if (renderer.meshCount() == 0 && scene->splats.empty())
            platform::message("Frame Studio", "Nothing in this home could be drawn with its shaders.", platform::Icon::Warning);
        for (size_t i = 0; i < renderer.meshCount(); ++i) {
            const MeshData& md = scene->meshes[renderer.meshSceneIndex(i)];
            Object o;
            o.mesh = i;
            o.scene = renderer.meshSceneIndex(i);
            o.source = scene->meshSource[o.scene];
            o.name = md.name.empty() ? "mesh " + std::to_string(o.scene) : md.name;
            const std::string& prog = renderer.meshProgram(i);
            size_t s = prog.find(".surface");
            size_t b = s == std::string::npos ? std::string::npos : prog.rfind('/', s);
            o.surface = s == std::string::npos ? prog : prog.substr(b == std::string::npos ? 0 : b + 1, s - (b == std::string::npos ? 0 : b + 1));
            o.skybox = md.isSkybox;
            o.triangles = md.indices.size() / 3;
            o.label = cleanName(o.name);
            o.category = categorize(o.label, o.surface, o.skybox);   // (its own name: not its file's, "treehouse_world.fbx.Sky_mat")
            if (o.category != kPlants && o.category != kSky && (md.useBlend || md.alphaTest)) {   // (grass, ferns, flowers by their look: cut away, leafy, low)
                float f[16];
                if (md.hasWorldMatrix) std::memcpy(f, md.worldMatrix, sizeof f); else trsToMat4(md.transform, f);
                if (meshLook(md, f).grass && !walkNameIsStructure(o.label)) o.category = kPlants;
            }
            o.folders.clear();
            for (size_t a = 0; a <= md.path.size();) {                 // a template instance and its root often share
                const size_t b = std::min(md.path.find('/', a), md.path.size());   // a name: one folder, not two
                const std::string seg = md.path.substr(a, b - a);
                if (!seg.empty() && (o.folders.empty() || o.folders.back() != seg)) o.folders.push_back(seg);
                a = b + 1;
            }
            for (int k = 0; k < 3; ++k) { o.lmin[k] = 1e30f; o.lmax[k] = -1e30f; }
            for (size_t v = 0; v + 2 < md.positions.size(); v += 3)
                for (int k = 0; k < 3; ++k) {
                    o.lmin[k] = std::min(o.lmin[k], md.positions[v + k]);
                    o.lmax[k] = std::max(o.lmax[k], md.positions[v + k]);
                }
            // Gizmo frame at the object's visual centre (many homes bake world positions into the vertices).
            const float* w = renderer.meshWorld(i);
            float c[3] = {(o.lmin[0] + o.lmax[0]) * 0.5f, (o.lmin[1] + o.lmax[1]) * 0.5f, (o.lmin[2] + o.lmax[2]) * 0.5f}, wc[3];
            point(w, c, wc);
            translation(o.pivot0, wc[0], wc[1], wc[2]);
            std::memcpy(o.pivot, o.pivot0, 64);
            float inv[16];
            translation(inv, -wc[0], -wc[1], -wc[2]);
            mul(inv, w, o.offset);
            objects.push_back(o);
        }
        buildSplats();
        loadEdits();
        if (objects.empty() && !splatItems.empty()) frameAll();   // splats alone: the view on them, wherever they were captured
        updateTitle();
    }

    // What an environment is comes from its file alone: a .fenv's world layer, edits, sound, name and picture; a
    // Meta home or models opened fresh, as they ship. Nothing is kept on the side between opens. The one exception is
    // a reload of the open home (Add Vista, Add Models): its unsaved changes are carried across it.
    struct Carry { bool any = false; std::vector<ObjectEdit> objects; std::vector<TimeKey> timeOfDay; std::vector<AppSpot> appSpots; std::vector<std::pair<std::string, SplatItem>> splats; std::string world, title, image, release;
                   SoundState sound; WorldSettings settings;
                   std::vector<ClipMesh> pastedMeshes; std::vector<HslSplatObject> pastedSplats; } carry;   // (carryPastes)
    // Time of day (Scene tab) and app spots (World layer), saved in the environment's edits.
    std::vector<TimeKey> timeOfDay;
    std::vector<AppSpot> appSpots;
    bool timePreview = false;           // the view as the headset shows it at previewMinute (Scene > Time of Day)
    int previewMinute = 12 * 60;
    std::vector<ObjectEdit> currentObjectEdits() const {
        std::vector<ObjectEdit> v;
        for (const Object& o : objects) {
            const MeshData* md = scene && o.scene >= 0 && static_cast<size_t>(o.scene) < scene->meshes.size() ? &scene->meshes[o.scene] : nullptr;
            const bool video = md && !md->video.empty();
            if (!o.deleted && !video && !o.timed() && !o.grab && std::memcmp(o.pivot, o.pivot0, 64) == 0) continue;
            ObjectEdit x;
            x.index = o.scene; x.name = o.name; x.deleted = o.deleted;
            if (o.timed()) { x.showFrom = o.showFrom; x.showTo = o.showTo; }
            x.grab = o.grab; x.mass = o.mass; x.bounce = o.bounce;
            std::memcpy(x.pivot, o.pivot, 64);
            mul(o.pivot, o.offset, x.world);
            if (video) { x.hasVideo = true; x.video[0] = md->videoNear; x.video[1] = md->videoFar; x.video[2] = md->videoVolume; }
            v.push_back(x);
        }
        return v;
    }
    void carryAcrossReload() {
        if (!scene) return;
        carry.any = true;
        carry.objects = currentObjectEdits();
        carry.timeOfDay = timeOfDay;
        carry.appSpots = appSpots;
        carry.splats.clear();
        for (size_t i = 0; i < splatItems.size(); ++i) carry.splats.push_back({scene->splats[i].name, splatItems[i]});
        carry.world = worldToJson(scene->world);
        carry.title = envTitle; carry.image = envImage; carry.release = envRelease;
        carry.sound = sound;
        carry.settings = worldSettings;
        carryPastes();
    }

    void loadEdits() {
        std::vector<ObjectEdit> objs;
        if (carry.any) {                                               // the same environment, reloaded: as it was
            HomeWorld w;
            if (worldFromJson(carry.world, w)) { scene->world = std::move(w); worldEdited = true; }
            prepareWorld();
            objs = carry.objects;
            timeOfDay = carry.timeOfDay;
            appSpots = carry.appSpots;
            restoreSplats(carry.splats);
            envTitle = carry.title; envImage = carry.image; envRelease = carry.release;
            worldSettings = carry.settings;
            sound = carry.sound;
            restartSounds();
            carry = Carry();
            dirty = true;
        } else {
            prepareWorld();                                            // the file's own world layer (or the home's)
            HomeEdits fe;
            const bool own = !scene->fenvEdits.empty() && loadHomeEdits(scene->fenvEdits, fe);
            loadSound(own ? fe.sound : HomeSound(), own ? scene->fenvEdits : std::string());
            envTitle = own ? fe.title : std::string();
            timeOfDay = own ? fe.timeOfDay : std::vector<TimeKey>();
            appSpots = own ? fe.appSpots : std::vector<AppSpot>();
            envImage.clear();
            worldSettings = WorldSettings();
            FenvManifest m;
            std::vector<uint8_t> thumb;
            envMadeWith.clear();
            envRelease.clear();
            if (openHomeIsFenv() && fenvReadManifest(homePaths[0], m, &thumb)) {
                envMadeWith = fenvMadeWith(m);
                envRelease = m.release;
                worldSettings = m.settings;
                if (envTitle.empty() && m.name != homeName) envTitle = m.name;
                // (the name comes from the file, which may be someone else's: only a plain file name, never a path)
                if (own && safeImageName(fe.image) && !thumb.empty()) {    // its picture: the thumbnail it carries
                    std::error_code ec;
                    fs::create_directories(dataDir() / L"edits", ec);
                    std::ofstream out(dataDir() / L"edits" / fs::u8path(fe.image), std::ios::binary);
                    out.write(reinterpret_cast<const char*>(thumb.data()), static_cast<std::streamsize>(thumb.size()));
                    if (out) envImage = fe.image;
                }
            }
            if (own) objs = fe.objects;
        }
        for (const ObjectEdit& x : objs)
            for (Object& o : objects)
                if (o.scene == x.index && o.name == x.name) {
                    std::memcpy(o.pivot, x.pivot, 64);
                    o.deleted = x.deleted;
                    o.showFrom = x.showFrom; o.showTo = x.showTo;
                    o.grab = x.grab; o.mass = x.mass; o.bounce = x.bounce;
                    apply(o);
                    if (x.hasVideo && o.scene >= 0 && static_cast<size_t>(o.scene) < scene->meshes.size()) {
                        MeshData& md = scene->meshes[o.scene];
                        md.videoNear = x.video[0]; md.videoFar = x.video[1]; md.videoVolume = x.video[2];
                    }
                }
        unifySurfaces();
    }

    // Older saves split an object into a Floor part and a Wall part, and copied every triangle of the mesh: one
    // simplified Surface now (the roles already read as Solid). An already simplified surface is left as it is.
    void unifySurfaces() {
        bool any = false;
        for (const Object& o : objects) {
            const std::vector<int> parts = surfaceParts(o);
            if (parts.empty()) continue;
            const bool split = parts.size() > 1 && surfaceMode(o) != kSurfTrigger;
            const bool full = parts.size() == 1 && scene->world.colliders[parts[0]].indices.size() == scene->meshes[o.scene].indices.size() &&
                              scene->meshes[o.scene].indices.size() > 3000;
            if (!split && !full) continue;
            const std::string name = scene->world.colliders[parts[0]].name;
            makeSurface(o, surfaceMode(o), autoMade(o));
            if (!split) for (int p : surfaceParts(o)) scene->world.colliders[p].name = name;   // (kept as you named it)
            any = true;
        }
        if (any) worldEdited = true;
    }

    // Saving is saving the environment (File > Save): there's no other copy of its edits.
    bool saveEdits() { saveToLibrary(); return true; }

    // ── The background sound (soundPanel): any sound file, looped behind the home, here and in Frame Home ──
    // It's saved beside the edits as "<home>.sound-<hash>.<ext>" (Send to Frame copies it beside the home, a .fenv
    // packs it beside its edits.json), and the edits name it with its volume and the home's own ambience's.

    void restartSounds() {
        ambience.stop();
        addedSound.stop();
        if (!scene) return;
        if (sound.s.homeVolume > 0 && !scene->ambientOgg.empty()) ambience.start(scene->ambientOgg.data(), scene->ambientOgg.size(), sound.s.homeVolume);
        if (sound.bytes && !sound.bytes->empty()) addedSound.start(sound.bytes->data(), sound.bytes->size(), sound.s.volume, false);
    }

    void loadSound(const HomeSound& s, const std::string& editsPath) {
        sound = SoundState();
        sound.s = s;
        const std::string path = soundPathFor(editsPath, s);
        sound.s.file.clear();
        if (!path.empty()) {
            std::ifstream f(fs::path(widen(path)), std::ios::binary);
            auto b = std::make_shared<std::vector<uint8_t>>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (b->empty()) std::fprintf(stderr, "[studio] the background sound %s is missing\n", path.c_str());
            else { sound.bytes = std::move(b); sound.s.file = s.file; sound.name = s.name.empty() ? s.file : s.name; }
        }
        restartSounds();
    }

    // Writes the sound beside Studio's edits (once: its name carries its hash) and clears out this home's old ones.
    bool saveSoundFile() {
        const fs::path dir = editsFile().parent_path();
        const std::wstring prefix = widen(frameName(homePaths.front()) + ".sound-");
        std::error_code ec;
        for (const auto& f : fs::directory_iterator(dir, ec)) {
            const std::wstring n = f.path().filename().wstring();
            if (n.rfind(prefix, 0) == 0 && n != widen(sound.s.file)) fs::remove(f.path(), ec);
        }
        if (!sound.bytes) return true;
        const fs::path out = dir / widen(sound.s.file);
        if (fs::exists(out, ec) && fs::file_size(out, ec) == sound.bytes->size()) return true;
        std::ofstream f(out, std::ios::binary);
        f.write(reinterpret_cast<const char*>(sound.bytes->data()), static_cast<std::streamsize>(sound.bytes->size()));
        return static_cast<bool>(f);
    }

    SoundState soundFieldBefore;            // a volume slider being dragged: the sound before it (its undo step)
    bool soundFieldPushed = false;
    void pushSoundUndo(const SoundState& before) {
        UndoStep u = {};
        u.group = undoGroup;
        u.sound = std::make_shared<SoundState>(before);
        undo.push_back(u);
        redo.clear();
        dirty = true;
        updateTitle();
    }

    // A sound file chosen (or dropped on the window) becomes the background sound.
    void addSoundFile(const std::string& path) {
        if (!scene) return;
        const fs::path fp = fs::path(widen(path));
        std::error_code ec;
        const auto size = fs::file_size(fp, ec);
        if (ec || size == 0 || size > (512ull << 20)) {
            platform::message("Frame Studio", "Couldn't read " + narrow(fp.filename().wstring()) + (size > (512ull << 20) ? " (over 512 MB)." : "."), platform::Icon::Warning);
            return;
        }
        std::ifstream f(fp, std::ios::binary);
        auto bytes = std::make_shared<std::vector<uint8_t>>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::vector<short> pcm;
        int chs = 0, sr = 0;
        const char* fmt = "sound";
        if (bytes->empty() || !AudioPlayer::decode(bytes->data(), bytes->size(), pcm, chs, sr, &fmt)) {
            platform::message("Frame Studio", narrow(fp.filename().wstring()) + " isn't a sound Frame Studio can play.\n\nIt takes Ogg (Vorbis or Opus), WAV, MP3 and FLAC files.",
                              platform::Icon::Warning);
            return;
        }
        uint32_t h = 2166136261u;                       // FNV-1a: a new file gets a new name (the Frame sees it change)
        for (uint8_t b : *bytes) h = (h ^ b) * 16777619u;
        std::string ext = narrow(fp.extension().wstring());
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        char hex[16];
        std::snprintf(hex, sizeof hex, "%08x", h);
        const SoundState before = sound;
        sound.bytes = std::move(bytes);
        sound.name = narrow(fp.filename().wstring());
        sound.s.name = sound.name;
        sound.s.file = frameName(homePaths.front()) + ".sound-" + hex + ext;
        pushSoundUndo(before);
        addedSound.stop();
        addedSound.gain = sound.s.volume;
        addedSound.startPCM(pcm.data(), pcm.size() / chs, chs, sr, false);
        const int secs = static_cast<int>(pcm.size() / chs / std::max(1, sr));
        char msg[300];
        std::snprintf(msg, sizeof msg, "Background sound: %s (%s, %d:%02d)", sound.name.c_str(), fmt, secs / 60, secs % 60);
        setStatus(msg);
    }

    void chooseSound() {
        const std::vector<std::string> picked = platform::openFiles("Background sound for this environment",
            {{"Sounds", {"*.mp3", "*.ogg", "*.oga", "*.opus", "*.wav", "*.flac"}}}, false);
        if (!picked.empty()) addSoundFile(picked.front());
    }

    // Scene > Sound: how loud the home's own ambience plays, a background sound of your own, and saving either.
    void soundPanel() {
        const SoundState before = sound;
        auto percent = [&](const char* label, const char* id, float& v, const char* tipText, AudioPlayer& p) {
            fieldLabel(label);
            int pc = static_cast<int>(std::lround(v * 100));
            const bool changed = ImGui::SliderInt(id, &pc, 0, 100, pc ? "%d%%" : "Off");
            // a drag is one undo step, taken when the value first changes (a click alone isn't an edit)
            if (ImGui::IsItemActivated()) { soundFieldBefore = before; soundFieldPushed = false; }
            if (changed && !soundFieldPushed) { pushSoundUndo(soundFieldBefore); soundFieldPushed = true; }
            tip(tipText);
            if (!changed) return;
            const bool wasOff = v <= 0;
            v = pc / 100.0f;
            if (wasOff && v > 0 && !p.ok) restartSounds();      // switched back on: decode it again
            else p.gain = v;
            dirty = true;
            updateTitle();
        };
        const bool own = !scene->ambientOgg.empty();
        if (own)
            percent("Home's sound", "##homevolume", sound.s.homeVolume,
                    "How loud the home's own ambience (an Ogg loop) plays, in Frame Home too. Off: only your background sound.", ambience);
        else {
            fieldLabel("Home's sound");
            ImGui::TextUnformatted(scene->ambientSource.empty() ? "None of its own" : "FMOD bank (ambience bed)");
        }
        fieldLabel("Background");
        if (sound.bytes) {
            ImGui::TextUnformatted(sound.name.c_str());
            tip(addedSound.ok ? nullptr : "It isn't playing here (no audio device?): see studio.log");
            percent("Volume", "##soundvolume", sound.s.volume, "How loud your background sound plays, here and in Frame Home.", addedSound);
        } else ImGui::TextDisabled("None");
        buttonRow(sound.bytes ? 2 : 1);
        if (rowButton(sound.bytes ? "Replace…" : "Add Sound…", "A sound that loops behind the home, on the Frame too: Ogg, Opus, WAV, MP3 or FLAC\n"
                                                                "(or drop one on the window)"))
            chooseSound();
        if (sound.bytes && rowButton("Remove", nullptr, true, Look::Danger)) {
            pushSoundUndo(before);
            sound.bytes.reset();
            sound.s.file.clear();
            sound.s.name.clear();
            sound.name.clear();
            addedSound.stop();
            setStatus("Background sound removed");
        }
        // the sounds it uses, to keep: the home's own ambience (an Ogg file) and the one added to it
        const int saves = (own ? 1 : 0) + (sound.bytes ? 1 : 0);
        if (saves) {
            buttonRow(saves);
            if (own && rowButton("Save Home's Sound…", "The home's own ambience as it plays (Ogg Vorbis)"))
                saveSoundAs(scene->ambientOgg, (scene->ambientName.empty() ? shownName() + " ambience" : scene->ambientName) + ".ogg");
            if (sound.bytes && rowButton("Save Added Sound…", "Your background sound as you added it"))
                saveSoundAs(*sound.bytes, sound.name.empty() ? sound.s.file : sound.name);
        }
    }

    // Trimming belongs to the home it was done on: another home opened (or this one closed, or reloaded from its files)
    // leaves none of it behind — not the red view of what went, not the meshes as they were before (Put Back would write
    // them into the new home's meshes), and not a pass still running on a copy of the old one (its result is dropped).
    void resetTrim() {
        trimJob.reset();
        untrimmed.clear();
        trimmedGuide.clear();
        trimStatus.clear();
        trimmedSig = 0;
        walkGuideDirty = true;
    }

    void closeHome() {
        // Not mid-load: the upload steps in finishLoad still use the scene.
        if (!scene || saving || uploading || texLoading || loadState == 1 || blenderBusy || !confirmDiscard()) return;
        if (loader.joinable() && loadState != 1) loader.join();
        vkDeviceWaitIdle(renderer.device());
        screens.stop();
        renderer.unload();
        ambience.stop();
        addedSound.stop();
        sound = SoundState();
        dropWalkJob();
        scene.reset();
        dropViewActions();
        walkShown.reset(); walkReport = WalkReport{}; walkSig = 0; walkPending = walkSaveNext = walkAsStored = false;
        renderer.setStaticGuide({}); walkGuideOn = false;
        resetTrim();
        objects.clear();
        splatItems.clear();
        splatSel = -1;
        undo.clear();
        redo.clear();
        homePaths.clear();
        homeName.clear();
        selected = -1;
        wKind = wIndex = -1;
        dirty = worldEdited = false;
        updateTitle();
    }

    // The start screen (nothing open): open a home, an environment or models, or pick up a recent one.
    struct RecentInfo { std::string title, kind; std::chrono::steady_clock::time_point at; };
    std::map<std::string, RecentInfo> recentInfo;
    const RecentInfo& recentDetails(const std::vector<std::string>& paths) {
        std::string key;
        for (const auto& p : paths) key += p + "|";
        auto it = recentInfo.find(key);
        // (read again now and then: a file comes back, is re-saved under another name, or goes missing)
        if (it != recentInfo.end() && std::chrono::steady_clock::now() - it->second.at < std::chrono::seconds(10)) return it->second;
        RecentInfo info;
        info.at = std::chrono::steady_clock::now();
        info.title = displayName(paths);
        if (paths.size() == 1 && isFenvPath(paths[0])) {
            FenvManifest m;
            if (fenvReadManifest(paths[0], m)) {
                info.title = m.name.empty() ? info.title : m.name;
                info.kind = "Frame environment" + std::string(m.scene.empty() ? "" : " \u00b7 baked") + (m.world.empty() ? "" : " \u00b7 world layer") +
                            (m.models.empty() ? "" : " \u00b7 " + std::to_string(m.models.size()) + " models") +
                            (m.splats.empty() ? "" : " \u00b7 splats") + " \u00b7 " + (m.studioVersion.empty() ? "made before v0.2" : "Studio " + m.studioVersion);
            } else info.kind = "Frame environment (missing)";
        } else {
            size_t models = 0;
            for (const auto& p : paths) models += isModelPath(p);
            info.kind = models == paths.size() ? "Models" : paths.size() - models > 1 ? "Footprint + vista" : "Home APK";
            if (models && models < paths.size()) info.kind += " + " + std::to_string(models) + " models";
        }
        std::error_code ec;
        for (const auto& p : paths) if (!fs::exists(fs::path(widen(p)), ec)) { info.kind += " \u00b7 file missing"; break; }
        return recentInfo[key] = info;
    }

    // A row on the start screen: a tile with the kind's initial, the name, and what it is. True when clicked.
    bool startCard(ImDrawList* dl, const char* id, const ImVec2& a, float w, float h, const RecentInfo& info) {
        const ImVec2 b(a.x + w, a.y + h);
        ImGui::SetCursorScreenPos(a);
        const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
        const bool hov = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
        const float round = 9 * scale;
        dl->AddRectFilled(a, b, col(held ? kWidgetActive : hov ? kWidgetHover : kPanel), round);
        dl->AddRect(a, b, col(hov ? kBlue : kLine, hov ? 0.9f : 1.0f), round, 0, (hov ? 1.5f : 1.0f) * scale);
        // The tile: a solid chip with the kind's initial: Steam blue for a Frame environment (Frame Studio's own kind),
        // greys for a Meta home and models, faint when a file is gone. Fixed so the chip reads on any theme.
        const bool missing = info.kind.find("missing") != std::string::npos;
        const bool env = info.kind.rfind("Frame environment", 0) == 0, models = info.kind.rfind("Models", 0) == 0;
        const uint32_t tint = env ? 0x1677c9 : models ? 0x5a5a5a : 0x464646;
        const char* letter = env ? "E" : models ? "M" : "H";
        const float t = h - 16 * scale;
        const ImVec2 t0(a.x + 10 * scale, a.y + 8 * scale), t1(t0.x + t, t0.y + t);
        dl->AddRectFilled(t0, t1, missing ? col(kDim, 0.22f) : col(tint, 0.95f), 7 * scale);
        ImFont* bf = fontOr(g_fontBold);
        const ImVec2 ls = bf->CalcTextSizeA(bf->FontSize, FLT_MAX, 0, letter);
        dl->AddText(bf, bf->FontSize, ImVec2((t0.x + t1.x - ls.x) * 0.5f, (t0.y + t1.y - ls.y) * 0.5f), missing ? col(kText, 0.45f) : col(0xffffff, 0.95f), letter);
        const float tx = t1.x + 14 * scale, lh = ImGui::GetTextLineHeight();
        const float ty = a.y + (h - 2 * lh - 2 * scale) * 0.5f;
        dl->PushClipRect(a, ImVec2(b.x - 28 * scale, b.y), true);
        dl->AddText(ImVec2(tx, ty), col(missing ? kDim : kText), info.title.c_str());
        dl->AddText(ImVec2(tx, ty + lh + 2 * scale), col(kDim), info.kind.c_str());
        dl->PopClipRect();
        if (hov) dl->AddText(ImVec2(b.x - 22 * scale, a.y + (h - lh) * 0.5f), col(kBlue), "\u203a");
        return clicked;
    }

    void startScreen() {
        // A quieter backdrop than the 3D view's grey, so the cards read as the screen's content (themed: the base
        // background, with the cards a step lighter on top of it).
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(viewPos, ImVec2(viewPos.x + viewSize.x, viewPos.y + viewSize.y), col(kBar));
        const float w = std::min(viewSize.x - 80 * scale, 720 * scale), x0 = viewPos.x + (viewSize.x - w) * 0.5f;
        float y = viewPos.y + std::max(36 * scale, viewSize.y * 0.10f);
        ImFont* tf = fontOr(g_fontTitle);
        const float titleSize = g_fontTitle ? tf->FontSize : ImGui::GetFontSize() * 2.0f;
        dl->AddText(tf, titleSize, ImVec2(x0, y), col(kText), "Frame Studio");
        {   // the brand mark: a small orange bar under the title
            const float tw = tf->CalcTextSizeA(titleSize, FLT_MAX, 0, "Frame Studio").x;
            dl->AddRectFilled(ImVec2(x0 + 1 * scale, y + titleSize * 1.12f), ImVec2(x0 + std::min(tw, 44 * scale), y + titleSize * 1.12f + 3 * scale), col(kAccent), 2 * scale);
        }
        y += titleSize * 1.12f + 14 * scale;
        dl->AddText(ImVec2(x0, y), col(kDim), "Open a Meta home (HSL, Clay or glTF), a Frame environment, or models from Blender / Unity.");
        y += ImGui::GetTextLineHeight() + 22 * scale;
        ImGui::SetCursorScreenPos(ImVec2(x0, y));
        const float bigH = ImGui::GetFrameHeight() * 1.7f;
        const ImVec2 big(w * 0.62f, bigH), side((w - big.x - 20 * scale) * 0.5f, bigH);
        pushPrimary();
        if (ImGui::Button("Open Home, Environment or Model\u2026", big)) openDialog();
        ImGui::PopStyleColor(4);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Ctrl+O \u00b7 or drop files on the window");
        ImGui::SameLine(0, gap());
        if (ImGui::Button("Controls (F1)", side)) showControls = true;
        ImGui::SameLine(0, gap());
        if (ImGui::Button("Discord", side)) platform::openPath(kDiscordUrl);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Join the Frame Studio Discord: help, bug reports, feature requests\n%s", kDiscordUrl);
        y += big.y + 30 * scale;
        const float rowH = ImGui::GetTextLineHeight() * 2.0f + 22 * scale;
        auto listTitle = [&](const char* t) {
            ImGui::SetCursorScreenPos(ImVec2(x0, y));
            caption(t);
        };
        {   // My Environments: what you've made, newest first
            listTitle("MY ENVIRONMENTS");
            const char* folder = "Show the Folder";
            ImGui::SetCursorScreenPos(ImVec2(x0 + w - ImGui::CalcTextSize(folder).x - ImGui::GetStyle().FramePadding.x * 2, y - 1 * scale));
            if (ImGui::SmallButton(folder)) platform::openPath(narrow(fs::path(libraryDir().c_str()).wstring()));
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", narrow(libraryDir().wstring()).c_str());
            y += ImGui::GetTextLineHeight() + 10 * scale;
            static std::vector<std::string> mine;
            static auto listed = std::chrono::steady_clock::time_point();
            if (std::chrono::steady_clock::now() - listed > std::chrono::seconds(2)) { mine = libraryEnvs(); listed = std::chrono::steady_clock::now(); }
            if (mine.empty()) {
                dl->AddText(ImVec2(x0, y), col(kDim), "Nothing yet. Open a home, make it yours, and Save (Ctrl+S): it's kept here.");
                y += ImGui::GetTextLineHeight() + 22 * scale;
            }
            for (size_t r = 0; r < mine.size() && r < 6; ++r) {
                const RecentInfo& info = recentDetails({mine[r]});
                ImGui::PushID(static_cast<int>(r) + 7000);
                const bool clicked = startCard(dl, "##mine", ImVec2(x0, y), w, rowH, info);
                const bool hov = ImGui::IsItemHovered();
                ImGui::PopID();
                if (hov) ImGui::SetTooltip("%s", mine[r].c_str());
                if (clicked) { open({mine[r]}); return; }
                y += rowH + 6 * scale;
            }
            y += 18 * scale;
        }
        listTitle("RECENT");
        y += ImGui::GetTextLineHeight() + 10 * scale;
        if (recent.empty()) {
            dl->AddText(ImVec2(x0, y), col(kDim), "Nothing yet. Homes and environments you open show up here.");
            return;
        }
        for (size_t r = 0; r < recent.size(); ++r) {
            const RecentInfo& info = recentDetails(recent[r]);
            ImGui::PushID(static_cast<int>(r) + 9000);
            const bool clicked = startCard(dl, "##recent", ImVec2(x0, y), w, rowH, info);
            const bool hov = ImGui::IsItemHovered();
            ImGui::PopID();
            if (hov) {
                std::string tip;
                for (const auto& p : recent[r]) tip += (tip.empty() ? "" : "\n") + p;
                ImGui::SetTooltip("%s", tip.c_str());
            }
            if (clicked) { const auto paths = recent[r]; open(paths); }
            y += rowH + 6 * scale;
            if (y > viewPos.y + viewSize.y - rowH) break;
        }
    }

    // Adds Blender / Unity models to the open home (it reloads with them; edits are kept by index).
    void importModelDialog(bool splats = false) {
        if (!scene || loadState == 1 || saving) return;               // (open() would refuse the reload: the changes must stay unsaved)
        if (homePaths.size() == 1 && isFenvPath(homePaths[0])) {
            platform::message("Frame Studio", "This environment is a saved .fenv. Open its original home to add models or splats, or add them to a new environment.");
            return;
        }
        const std::vector<std::string> picked = splats
            ? platform::openFiles("Add Gaussian splats (a capture from Polycam, Luma, Scaniverse, Postshot...)", {{"Gaussian splats", {"*.ply", "*.splat", "*.spz"}}}, true)
            : platform::openFiles("Add models (Blender, Unity, 3D print, scan)", {{"Models", {"*.glb", "*.gltf", "*.fbx", "*.obj", "*.stl", "*.ply"}}}, true);
        importFiles(picked);
    }
    // Models or splats added to the open home: it loads again with them, its changes carried across.
    void importFiles(const std::vector<std::string>& picked) {
        if (picked.empty() || !scene || loadState == 1 || saving) return;
        if (homePaths.size() == 1 && isFenvPath(homePaths[0])) {
            platform::message("Frame Studio", "This environment is a saved .fenv. Open its original home to add models or splats, or add them to a new environment.");
            return;
        }
        std::vector<std::string> paths, sky;
        for (const std::string& p : homePaths) (isSkyPanoramaPath(p) ? sky : paths).push_back(p);
        paths.insert(paths.end(), picked.begin(), picked.end());
        paths.insert(paths.end(), sky.begin(), sky.end());             // a panorama sky stays last (edits go by mesh index)
        carryAcrossReload();
        dirty = false;                                                 // (carried: nothing to ask about)
        open(paths, false);
    }

    // ── Video screens: File > Import > Video or Moving Picture. The video is made into a .fvid (studio/video_convert.h)
    //    in Studio's data folder on a worker, then put in the home as a screen (a mesh pasted in: one undo step) on the
    //    wall the view looks at, or standing in front of the view. It plays in the view as in Frame Home, its sound
    //    heard from where the camera is (src/video_screens.h); its audio area is the object panel's to set. ──
    struct VideoJob {
        std::thread thread;
        videoconvert::Progress progress;
        std::atomic<bool> done{false};
        bool ok = false;
        std::string source, out, error;
        // a sound put on a screen's clip (Add a Sound): that screen's mesh and the clip it had (-1: an import)
        int soundMesh = -1;
        std::string soundClip;
    };
    std::unique_ptr<VideoJob> videoJob;
    VideoScreens screens;
    std::string videoStatus;                // how the last import (or sound) went: shown for a few seconds
    std::chrono::steady_clock::time_point videoStatusAt;

    void importVideoDialog() {
        if (!scene || uploading || videoJob) return;
        const std::vector<std::string> picked = platform::openFiles("Add a video or moving picture (it plays on a screen in the home)",
                                                                    {{"Videos and moving pictures", videoconvert::videoPatterns()}}, false);
        if (!picked.empty()) importVideo(picked[0]);
    }
    void importVideo(const std::string& path) {
        if (!scene || videoJob) return;
        std::error_code ec;
        const fs::path dir = dataDir() / L"videos";
        fs::create_directories(dir, ec);
        // named by the file and when it was made into one: two imports of one file are two clips (each its own member)
        const auto stamp = static_cast<unsigned long long>(std::chrono::system_clock::now().time_since_epoch().count() & 0xffffffffffull);
        char tag[24];
        std::snprintf(tag, sizeof tag, "-%010llx", stamp);
        std::string stem = fs::u8path(path).stem().u8string();
        for (char& c : stem) if (c == ' ' || c == '/' || c == '\\' || c == ':') c = '_';
        auto job = std::make_unique<VideoJob>();
        job->source = path;
        job->out = (dir / fs::u8path(stem + tag + ".fvid")).u8string();
        VideoJob* j = job.get();
        job->thread = std::thread([j] {
            try { j->ok = videoconvert::convert(j->source, j->out, j->progress, j->error); }
            catch (const std::exception& e) { j->ok = false; j->error = e.what(); }
            j->done = true;
        });
        videoJob = std::move(job);
        videoStatus.clear();
    }
    // Each frame: a finished import put in the home; the player kept to the screens there are; their sound heard from
    // the camera.
    void updateVideos() {
        if (videoJob && videoJob->done.load()) {
            videoJob->thread.join();
            std::unique_ptr<VideoJob> j = std::move(videoJob);
            const std::string name = fs::u8path(j->source).filename().u8string();
            if (j->soundMesh >= 0) {                     // a screen's new sound: its clip from now (if it's still that screen)
                const bool same = scene && static_cast<size_t>(j->soundMesh) < scene->meshes.size() && scene->meshes[j->soundMesh].video == j->soundClip;
                if (!j->ok) videoStatus = "Couldn't add the sound: " + j->error;
                else if (!same) videoStatus = "Couldn't add the sound: the screen changed meanwhile";
                else { scene->meshes[j->soundMesh].video = j->out; dirty = true; updateTitle(); videoStatus = "The screen plays " + name + " now"; }
            } else
            if (!j->ok) videoStatus = j->error == "stopped" ? "" : "Couldn't add " + name + ": " + j->error;
            else if (!scene || uploading) videoStatus = "Couldn't add " + name + ": the home changed meanwhile";
            else if (!placeVideoScreen(j->out)) videoStatus = "Couldn't add " + name + ": " + videoStatus;
            else videoStatus = "Added " + name + " on a screen";
            videoStatusAt = std::chrono::steady_clock::now();
        }
        if (!scene || uploading) return;
        screens.sync(renderer, *scene);                // (a hidden or deleted screen isn't played at all)
        if (!screens.any()) return;
        float pose[16];
        cam.pose(pose);
        screens.update(renderer, &pose[12], &pose[0], 1.0f, g_audioMuted.load());
    }
    // A screen for clip `fvid`: on the wall the middle of the view is on (a little out from it, facing out), else
    // standing 2.5 m in front of the view at eye height, facing it. One undo step; selected.
    bool placeVideoScreen(const std::string& fvid) {
        std::vector<MeshData> made;
        std::vector<std::string> files;
        if (!importModel(fvid, made, files, videoStatus) || made.empty()) return false;
        dropWalkJob();
        MeshData& md = made.front();
        md.shaderPath = addModelPrograms(*scene);
        md.hasWorldMatrix = true;
        float identity[16];
        translation(identity, 0, 0, 0);
        std::memcpy(md.worldMatrix, identity, 64);
        float place[16];
        screenPlacement(place);
        ClipMesh cm;
        cm.md = std::make_shared<MeshData>(md);
        Object& meta = cm.meta;
        meta.name = md.name;
        meta.surface = "video";
        meta.label = cleanName(md.name);
        meta.category = kProps;
        meta.triangles = md.indices.size() / 3;
        std::memcpy(meta.pivot, identity, 64);
        std::memcpy(meta.pivot0, identity, 64);
        std::memcpy(meta.offset, identity, 64);
        for (int k = 0; k < 3; ++k) { meta.lmin[k] = 1e30f; meta.lmax[k] = -1e30f; }
        for (size_t v = 0; v + 2 < md.positions.size(); v += 3)
            for (int k = 0; k < 3; ++k) { meta.lmin[k] = std::min(meta.lmin[k], md.positions[v + k]); meta.lmax[k] = std::max(meta.lmax[k], md.positions[v + k]); }
        const int i = pasteMesh(cm, place);
        if (i < 0) { videoStatus = "it couldn't be drawn"; return false; }
        selected = i;
        splatSel = -1; wKind = wIndex = -1;
        dirty = true;
        updateTitle();
        return true;
    }
    void screenPlacement(float* m) {
        float pose[16];
        cam.pose(pose);
        const float* eye = &pose[12];
        float fwd[3] = {-pose[8], -pose[9], -pose[10]};
        float at[3], facing[3];
        bool onWall = false;
        {   // the surface the middle of the view is on, and which way it faces there
            const float px = viewPos.x + viewSize.x * 0.5f, py = viewPos.y + viewSize.y * 0.5f;
            float t;
            long tri = -1;
            const int oi = pickRay(px, py, -1, &t, &tri);
            if (oi >= 0 && tri >= 0 && t < 30) {
                const Object& o = objects[static_cast<size_t>(oi)];
                const MeshData& sm = scene->meshes[o.scene];
                const size_t t3 = static_cast<size_t>(tri);
                if (t3 + 2 < sm.indices.size()) {
                    float w[16], p[3][3];
                    mul(o.pivot, o.offset, w);
                    for (int c = 0; c < 3; ++c) point(w, &sm.positions[sm.indices[t3 + c] * 3], p[c]);
                    const float e1[3] = {p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2]}, e2[3] = {p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2]};
                    float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                    const float L = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    if (L > 1e-9f) {
                        for (float& c : n) c /= L;
                        if (n[0] * fwd[0] + n[1] * fwd[1] + n[2] * fwd[2] > 0) for (float& c : n) c = -c;   // (towards the view)
                        if (std::fabs(n[1]) < 0.5f) {                   // a wall: on it
                            const float h = std::sqrt(n[0] * n[0] + n[2] * n[2]);
                            facing[0] = n[0] / h; facing[1] = 0; facing[2] = n[2] / h;
                            for (int k = 0; k < 3; ++k) at[k] = eye[k] + fwd[k] * t + facing[k] * 0.02f;
                            onWall = true;
                        }
                    }
                }
            }
        }
        if (!onWall) {
            const float h = std::max(1e-4f, std::sqrt(fwd[0] * fwd[0] + fwd[2] * fwd[2]));
            const float fx = fwd[0] / h, fz = fwd[2] / h;
            at[0] = eye[0] + fx * 2.5f; at[1] = eye[1]; at[2] = eye[2] + fz * 2.5f;
            facing[0] = -fx; facing[1] = 0; facing[2] = -fz;
        }
        // columns: x across (up x facing), y up, z the way it faces
        const float x[3] = {facing[2], 0, -facing[0]};
        const float frame[16] = {x[0], x[1], x[2], 0,  0, 1, 0, 0,  facing[0], facing[1], facing[2], 0,  at[0], at[1], at[2], 1};
        std::memcpy(m, frame, 64);
    }
    // A sound put on the selected screen's clip (a GIF has none), or in place of its own: a new clip, the screen's from now.
    void chooseScreenSound(int objectIndex) {
        if (objectIndex < 0 || static_cast<size_t>(objectIndex) >= objects.size()) return;
        MeshData& md = scene->meshes[objects[static_cast<size_t>(objectIndex)].scene];
        const std::vector<std::string> picked = platform::openFiles("A sound for the screen (it loops with the picture)",
                                                                    {{"Sounds", {"*.ogg", "*.opus", "*.wav", "*.mp3", "*.flac"}}}, false);
        if (picked.empty()) return;
        if (videoJob) return;
        const std::string out = md.video.substr(0, md.video.size() - 5) + "-sound-" + std::to_string(std::time(nullptr) & 0xffffff) + ".fvid";
        std::error_code ec;
        fs::create_directories(dataDir() / L"videos", ec);
        // on a worker, as an import is (a long clip's every picture is copied into the new one)
        auto job = std::make_unique<VideoJob>();
        job->source = picked[0];
        job->out = (dataDir() / L"videos" / fs::u8path(out).filename()).u8string();
        job->soundMesh = objects[static_cast<size_t>(objectIndex)].scene;
        job->soundClip = md.video;
        VideoJob* j = job.get();
        job->thread = std::thread([j] {
            try {
                j->ok = videoconvert::withSound(j->soundClip, j->source, j->out, [](const std::vector<u8>& b, std::vector<short>& pcm, int& ch, int& sr) {
                    return AudioPlayer::decode(b.data(), b.size(), pcm, ch, sr);
                }, j->error);
            } catch (const std::exception& e) { j->ok = false; j->error = e.what(); }
            j->done = true;
        });
        videoJob = std::move(job);
        videoStatus = "Adding the sound\u2026";
    }

    // The sky: an equirectangular panorama (.hdr, .jpg, .png) in place of the home's own. Copied (named by its
    // content) into Studio's data folder as "<name>-<hash>.sky.<ext>", which loads as a model does: the six faces of
    // a sky cube (model_import.h). Saved into the .fenv's baked scene, so Frame Home shows it as it is.
    std::string skyPanorama() const {
        for (const std::string& p : homePaths) if (isSkyPanoramaPath(p)) return p;
        return {};
    }
    void setSkyPanorama(const std::string& copy) {                     // "" = the home's own sky again
        if (!scene || loadState == 1 || saving) return;
        if (homePaths.size() == 1 && isFenvPath(homePaths[0])) {
            platform::message("Frame Studio", "This environment is a saved .fenv. Open its original home to change its sky, or add the sky to a new environment.");
            return;
        }
        std::vector<std::string> paths;
        for (const std::string& p : homePaths) if (!isSkyPanoramaPath(p)) paths.push_back(p);
        if (!copy.empty()) paths.push_back(copy);
        if (paths == homePaths) return;
        carryAcrossReload();
        dirty = false;                                                 // (carried; the reload marks it changed)
        open(paths, false);
    }
    void chooseSkyPanorama() {
        if (!scene || loadState == 1 || saving) return;
        const std::vector<std::string> picked = platform::openFiles("A 360° panorama for the sky (equirectangular, twice as wide as it is tall)",
            {{"Panoramas", {"*.hdr", "*.jpg", "*.jpeg", "*.png"}}}, false);
        if (picked.empty()) return;
        std::string why;
        const std::string copy = copySkyPanorama(fs::path(widen(picked.front())), why);
        if (copy.empty()) { platform::message("Frame Studio", why, platform::Icon::Warning); return; }
        setSkyPanorama(copy);
    }
    // The panorama checked (readable, 2:1) and copied into Studio's folder: the copy's path, or "" and why not.
    std::string copySkyPanorama(const fs::path& src, std::string& why) {
        std::ifstream in(src, std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        int w = 0, h = 0, c = 0;
        if (bytes.empty() || !stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &c)) {
            why = "That isn't a picture Frame Studio can read (.hdr, .jpg or .png): " + narrow(src.filename().wstring());
            return {};
        }
        if (h <= 0 || w < h * 19 / 10 || w > h * 21 / 10) {
            char msg[256];
            std::snprintf(msg, sizeof msg, "That picture is %d × %d. A 360° panorama is twice as wide as it is tall (for example 4096 × 2048).", w, h);
            why = msg;
            return {};
        }
        uint32_t hsh = 2166136261u;
        for (u8 b : bytes) hsh = (hsh ^ b) * 16777619u;
        char hx[16];
        std::snprintf(hx, sizeof hx, "%08x", hsh);
        std::string ext = narrow(src.extension().wstring());
        for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        std::wstring stem = src.stem().wstring();
        for (wchar_t& ch : stem) if (std::wcschr(L"<>:\"/\\|?*.", ch) || ch < 32) ch = L'-';
        const fs::path dir = dataDir() / L"skies", dst = dir / (stem + L"-" + widen(hx) + L".sky" + widen(ext));
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (!fs::exists(dst, ec)) {
            std::ofstream out(dst, std::ios::binary);
            out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            if (!out) { why = "Couldn't copy the panorama into Frame Studio's folder."; return {}; }
        }
        return narrow(dst.wstring());
    }

    // File > Save (Ctrl+S): the whole environment (its homes or baked scene, edits, world layer, models, sound, sky
    // and picture) as one .fenv in My Environments (Documents\Frame Studio\Environments): back into its own file
    // there, or a new one under its name the first time. File > Export writes the same anywhere else.
    std::string envFile;                    // the .fenv in My Environments it saves to ("" = new: named on its first save)
    // The file in My Environments an environment called `name` saves to: "<name>.fenv", or "<name> 2.fenv"... when
    // another environment has that name already. keep: its own file now, which it may keep.
    static fs::path libraryFileFor(const std::string& name, const fs::path& keep) {
        const std::wstring stem = fileStem(name);
        std::error_code ec;
        fs::path p = libraryDir() / (stem + L".fenv");
        for (int n = 2; fs::exists(p, ec) && !(!keep.empty() && fs::equivalent(p, keep, ec)); ++n)
            p = libraryDir() / (stem + L" " + std::to_wstring(n) + L".fenv");
        return p;
    }
    // The name is the file's: an environment renamed since it was saved has its file in My Environments renamed to
    // match before it's saved again (its old name leaves Open Recent).
    void renameToName() {
        const fs::path now(widen(envFile));
        const fs::path want = libraryFileFor(shownName(), now);
        std::error_code ec;
        if (want == now || fs::equivalent(want, now, ec)) return;
        if (fs::exists(now, ec)) {
            fs::rename(now, want, ec);
            if (ec) { setStatus("Couldn't rename " + narrow(now.filename().wstring()) + " to " + narrow(want.filename().wstring()) + ": " + ec.message()); return; }
        }
        recent.erase(std::remove(recent.begin(), recent.end(), std::vector<std::string>{envFile}), recent.end());
        envFile = narrow(want.wstring());
        if (homePaths.size() == 1 && isFenvPath(homePaths[0]) && fs::path(widen(homePaths[0])) == now) homePaths[0] = envFile;
    }
    // A file right in My Environments (not its Versions, nor anywhere else).
    static bool inLibrary(const std::string& path) {
        std::error_code ec;
        const fs::path dir = fs::path(widen(path)).parent_path();
        return fs::equivalent(dir, libraryDir(), ec);
    }
    void saveToLibrary() {
        if (saving) { saveQueued = true; return; }                     // after the one under way (an auto-save)
        if (!scene || uploading || !splatBudgetOk("Save")) return;
        if (envFile.empty()) envFile = narrow(libraryFileFor(shownName(), {}).wstring());
        else renameToName();
        if (!saveEnvironment(envFile)) return;                         // (didn't start: still unsaved)
        dirty = false;                                                 // (back on if the save fails)
        updateTitle();
    }
    // Auto-save: every 5 minutes with unsaved changes, a version of it in My Environments\Versions\<name>\, the last
    // 10 kept. The environment's own file only changes when you save it.
    bool saveQueued = false;
    std::chrono::steady_clock::time_point autosavedAt;
    fs::path versionsDir() const { return libraryDir() / L"Versions" / fileStem(shownName()); }
    // A name (typed, or from a file someone else made) as one file or folder name: what Windows won't take becomes "-",
    // trailing dots and spaces go, and a name that's nothing else (".", "..": the folder above), or one of Windows'
    // device names (CON, NUL, COM1...), is changed. As a folder ".." made Versions\.. My Environments itself, and the
    // auto-save's "keep the last 10" deleted the environments there.
    static std::wstring fileStem(const std::string& shown) {
        std::wstring name = widen(shown);
        for (wchar_t& c : name) if (std::wcschr(L"<>:\"/\\|?*", c) || c < 32) c = L'-';
        while (!name.empty() && (name.back() == L'.' || name.back() == L' ')) name.pop_back();
        while (!name.empty() && name.front() == L' ') name.erase(name.begin());
        if (name.empty()) return L"Environment";
        std::wstring upper = name.substr(0, name.find(L'.'));
        for (wchar_t& c : upper) if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
        static const wchar_t* kDevices[] = {L"CON", L"PRN", L"AUX", L"NUL", L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6", L"COM7", L"COM8", L"COM9",
                                            L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9"};
        for (const wchar_t* d : kDevices) if (upper == d) { const size_t dot = name.find(L'.'); name.insert(dot == std::wstring::npos ? name.size() : dot, L"-"); return name; }
        return name;
    }
    std::vector<fs::path> versions() const {
        std::vector<fs::path> v;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(versionsDir(), ec))
            if (e.is_regular_file(ec) && e.path().extension() == L".fenv") v.push_back(e.path());
        std::sort(v.rbegin(), v.rend());                               // (named by time: newest first)
        return v;
    }
    void autosaveVersion() {
        std::error_code ec;
        fs::create_directories(versionsDir(), ec);
        const std::time_t t = std::time(nullptr);
        const std::tm tm = platform::localTime(t);
        wchar_t stamp[64];
        std::wcsftime(stamp, 64, L"%Y-%m-%d %H-%M-%S", &tm);
        saveEnvironment(narrow((versionsDir() / (std::wstring(stamp) + L".fenv")).wstring()), false, false);
        const std::vector<fs::path> v = versions();
        for (size_t i = 10; i < v.size(); ++i)   // (not one opened and saved as the environment itself: that's yours now)
            if (envFile.empty() || !fs::equivalent(v[i], fs::path(widen(envFile)), ec)) fs::remove(v[i], ec);
    }

    // The environments in My Environments, newest first.
    std::vector<std::string> libraryEnvs() const {
        std::vector<std::pair<fs::file_time_type, std::string>> v;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(libraryDir(), ec))
            if (e.is_regular_file(ec) && e.path().extension() == L".fenv") v.push_back({e.last_write_time(ec), narrow(e.path().wstring())});
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::vector<std::string> out;
        for (auto& x : v) out.push_back(std::move(x.second));
        return out;
    }

    // A name as a save dialog's suggested file: what Windows won't take in a file name (the dialog fails to open with
    // it), and quotes (the Linux / macOS dialogs refuse a default path with one), become "-".
    static std::string suggestedFileName(std::string name) {
        for (char& c : name) if (static_cast<unsigned char>(c) < 32 || std::strchr("<>:\"/\\|?*'+", c)) c = '-';
        return name;
    }

    // File > Export for Blender: the environment as glTF (.glb: each object with its textures, the sky) and, beside it,
    // "<name>_navmesh.glb": the walkable area alone, with the colliders and the spawns, seats and hotspots (one file to
    // delete or edit apart). Written on a worker; the meshes aren't changed meanwhile (animation waits, nothing pastes).
    std::thread blenderJob;
    std::atomic<bool> blenderBusy{false};
    std::atomic<float> blenderProgress{0};
    std::mutex blenderMutex;
    std::string blenderResult;                 // (set by the worker when done: shown in the status bar)
    void exportBlenderDialog() {
        if (!scene || saving || uploading || blenderBusy) return;
        const std::string path = platform::saveFile("Export for Blender", suggestedFileName(shownName()) + ".glb",
                                                    {{"glTF binary (Blender, other 3D tools)", {"*.glb"}}}, "glb");
        if (path.empty()) return;
        std::vector<blender::ExportObject> out;
        for (const Object& o : objects) {
            if (o.deleted || o.hidden || o.scene < 0 || o.scene >= static_cast<int>(scene->meshes.size())) continue;
            blender::ExportObject e;
            e.mesh = o.scene;
            mul(o.pivot, o.offset, e.world);
            e.name = o.label.empty() ? o.name : o.label;
            e.folders = o.folders;
            out.push_back(std::move(e));
        }
        if (blenderJob.joinable()) blenderJob.join();
        blenderBusy = true;
        blenderProgress = 0;
        note("Exporting for Blender\u2026");
        const std::shared_ptr<const WalkGrid> walk = walkShown;
        const HomeWorld world = scene->world;
        const HslScene* sc = scene.get();
        blenderJob = std::thread([this, sc, out = std::move(out), walk, world, path] {
            blender::ExportOptions opt;
            opt.progress = [this](float f, const char*) { blenderProgress = f; };
            blender::ExportStats stats;
            std::string err;
            const std::string nav = blender::navmeshPathFor(path);
            const bool ok = exportBlender(*sc, out, walk.get(), world, path, nav, err, opt, &stats);
            std::lock_guard<std::mutex> l(blenderMutex);
            blenderResult = ok ? "Exported for Blender: " + narrow(fs::path(widen(path)).filename().wstring()) + " and " +
                                     narrow(fs::path(widen(nav)).filename().wstring()) + " (the navmesh, colliders and spawns: its own file)"
                               : "Couldn't export for Blender: " + err;
            blenderBusy = false;
        });
    }
    void finishBlenderExport() {   // (each frame: the worker's result into the status bar)
        if (blenderBusy) { char b[64]; std::snprintf(b, sizeof b, "Exporting for Blender\u2026 %.0f%%", blenderProgress * 100); note(b); return; }
        if (!blenderJob.joinable()) return;
        blenderJob.join();
        std::lock_guard<std::mutex> l(blenderMutex);
        note(blenderResult);
    }

    // File > Export (Ctrl+Shift+S): the whole environment, as Save writes it, as a .fenv anywhere: a copy to share or
    // keep elsewhere. Save still goes to My Environments, and what's unsaved there stays unsaved.
    void exportEnvironmentDialog() {
        if (!scene || saving || uploading || !splatBudgetOk("Export")) return;
        const std::string name = suggestedFileName(shownName());
        const std::string path = platform::saveFile("Export the environment", name + ".fenv", {{"Frame environment", {"*.fenv"}}}, "fenv");
        if (path.empty()) return;
        if (!envFile.empty()) {
            std::error_code ec;
            if (fs::equivalent(fs::path(widen(path)), fs::path(widen(envFile)), ec)) { saveToLibrary(); return; }   // (that's Save)
        }
        saveEnvironment(path, false);
    }

    // remember: list it under Open Recent (not for the installer's own copies). False when it couldn't start.
    // trim: what nobody can see is left out of the file (when Trim When Saving is on; the home open stays as it is).
    // Not for the autosaved versions, nor in the self-test (a minute or more each).
    bool saveEnvironment(const std::string& out, bool remember = true, bool trim = true) {
        // Everything the file needs is gathered and baked here, on the UI thread: the worker only packs and writes,
        // from its own copies, so editing, loading another home or closing this one meanwhile can't pull the scene
        // out from under it. Baking is a memory copy (well under a second); packing is the slow part.
        HomeEdits e;
        e.home = narrow(fs::path(widen(out)).filename().wstring());
        e.objects = currentObjectEdits();
        e.image = envImage;
        e.sound = sound.s;                               // the background sound rides with the edits
        e.title = envTitle;
        e.timeOfDay = timeOfDay;
        e.appSpots = appSpots;
        const fs::path tmpEdits = dataDir() / L"edits" / L"_fenv_edits.json";
        const bool hasEdits = !e.empty() && saveHomeEdits(narrow(tmpEdits.wstring()), e);
        if (!e.empty() && !hasEdits) {   // never report "Saved" for a file missing its edits
            std::lock_guard<std::mutex> l(statusMutex);
            saveStatus = "Couldn't save: the object edits couldn't be written to " + narrow(tmpEdits.wstring());
            return false;
        }
        std::vector<u8> thumb = imageThumb();             // the picture chosen for it, else the view from where you start
        if (thumb.empty()) thumb = spawnThumb();
        if (saver.joinable()) saver.join();
        saving = true;
        { std::lock_guard<std::mutex> l(statusMutex); saveStatus = "Saving " + narrow(fs::path(widen(out)).filename().wstring()) + "\u2026"; }
        const std::string name = shownName(), worldJson = worldToJson(scene->world), editsPath = hasEdits ? narrow(tmpEdits.wstring()) : std::string();
        const WorldSettings settings = worldSettings;
        const std::string release = fenvReleaseClean(envRelease);
        const FenvPacking packing = fastPack ? FenvPacking::Fast : FenvPacking::Smallest;
        std::string bakeErr;
        std::vector<u8> blob;
        // Trimming takes a while: it runs on the worker, on a copy of the scene taken now, which it bakes. Not when the
        // World panel's Trim has trimmed the home as it is now (nothing more to find): that's baked here, as it stands.
        std::shared_ptr<HslScene> toTrim;
        std::vector<ObjectEdit> objectEdits = e.objects;
        bool baked = false;
        const bool trimmedAsIs = !untrimmed.empty() && trimmedSig == walkSignature();
        // A deleted video screen isn't saved as one (its clip isn't packed, and the scene stays readable by Frame Homes
        // from before screens): its video is set aside for the bake and put back after it.
        std::vector<std::pair<int, std::string>> screensOff;
        for (const Object& o : objects)
            if (o.deleted && o.scene >= 0 && static_cast<size_t>(o.scene) < scene->meshes.size() && !scene->meshes[o.scene].video.empty()) {
                screensOff.push_back({o.scene, scene->meshes[o.scene].video});
                scene->meshes[o.scene].video.clear();
            }
        if (trim && trimOnSave && !trimmedAsIs && !g_selfTestRun) {
            toTrim = std::make_shared<HslScene>(*scene);
            if (scene->saveAnimation) {   // a Clay / glTF home's animation: read here (this thread plays it); the copy plays nothing
                std::vector<u8> anim;
                scene->saveAnimation(anim);
                toTrim->saveAnimation = [anim = std::move(anim)](std::vector<u8>& out) { out = anim; };
                toTrim->animate = nullptr;
            }
            baked = true;
        } else {
            baked = bakeScene(*scene, blob, bakeErr);
        }
        std::vector<std::string> apkPaths = scene->apkPaths;
        std::vector<HslSourceInfo> sources = scene->sources;
        std::vector<std::vector<std::string>> sourceFiles = scene->sourceFiles;
        std::shared_ptr<const std::vector<uint8_t>> soundBytes = sound.bytes;
        const std::string soundFile = sound.s.file;
        std::set<std::string> videoFiles;                              // video screens' clips: members of their own (a baked scene names them)
        for (const MeshData& md : scene->meshes) if (!md.video.empty()) videoFiles.insert(md.video);
        for (const auto& [m, v] : screensOff) scene->meshes[m].video = v;   // (baked, or copied for the trim: back as it was)
        std::vector<HslSplatObject> splatObjs;                         // (their splats shared, not copied: written out on the worker)
        for (size_t i = 0; i < splatItems.size() && i < scene->splats.size(); ++i) if (!splatItems[i].deleted) splatObjs.push_back(scene->splats[i]);
        if (toTrim) toTrim->splats = splatObjs;                        // (what it bakes says whether it needs splats: only kept ones count)
        saver = std::thread([this, out, name, release, worldJson, editsPath, settings, thumb, packing, remember, baked, soundBytes, soundFile, blob = std::move(blob),
                             splatObjs = std::move(splatObjs), videoFiles = std::move(videoFiles),
                             apkPaths = std::move(apkPaths), sources = std::move(sources), sourceFiles = std::move(sourceFiles), toTrim,
                             objectEdits = std::move(objectEdits)]() mutable {
          // (out of memory baking or packing a big home: a failed save, said so, never an exception that ends Studio
          // with the changes unsaved)
          try {
            if (toTrim) {
                { std::lock_guard<std::mutex> l(statusMutex); saveStatus = "Saving: trimming what can't be seen from anywhere you can be\u2026"; }
                VisibilityResult vis;
                BakeOptions opt;
                VisibilityOptions pass;
                pass.threads = std::max(1, static_cast<int>(std::thread::hardware_concurrency()) - 1);   // (the shared pool stays free)
                animbake::toStart(*toTrim);   // its animated meshes as a load has them (the pass reads the vertices)
                const bool trimmed = optimizeForBake(*toTrim, objectEdits.empty() ? nullptr : &objectEdits, vis, opt, &pass);
                std::string err;
                if (!bakeScene(*toTrim, blob, err, trimmed ? &opt : nullptr)) baked = false;
                toTrim.reset();
                if (trimmed)
                    std::fprintf(stderr, "save: trimmed %zu of %zu triangles nobody can see, %zu meshes drawn one side only (%.1f s)\n",
                                 vis.trisBefore - vis.trisAfter, vis.trisBefore, vis.meshesCulled, vis.ms / 1000);
            }
            FenvManifest m;
            m.name = name;
            m.release = release;
            m.settings = settings;
            m.studioVersion = FRAME_VERSION;
            std::vector<FenvMember> members;
            std::string err;
            if (baked) { FenvMember b; b.name = m.scene = "scene.bin"; b.bytes = std::move(blob); b.lzma = true; b.packing = packing; members.push_back(std::move(b)); }
            // Member names taken so far: two of the same file name (a footprint and a vista both pulled as base.apk,
            // two models called chair) each get their own, "2-base.apk", as fenv-tool pack names them.
            std::set<std::string> taken;
            const auto unique = [&](const std::string& folder, const std::string& n0) {
                std::string n = folder + n0;
                for (int k = 2; !taken.insert(n).second; ++k) n = folder + std::to_string(k) + "-" + n0;
                return n;
            };
            for (size_t i = 0; i < apkPaths.size(); ++i) {
                const HslSourceInfo info = i < sources.size() ? sources[i] : HslSourceInfo{};
                const std::string& path = apkPaths[i];
                if (info.role == "Splats") continue;                   // as splat members, below
                if (info.role == "Model") {
                    if (baked) continue;
                    const std::string dir = unique("models/", fs::u8path(path).stem().u8string()) + "/";
                    const std::vector<std::string> files = i < sourceFiles.size() && !sourceFiles[i].empty() ? sourceFiles[i] : std::vector<std::string>{path};
                    // Kept as laid out on disk, from the folder all its files share (a texture in ../textures stays where
                    // the model's own path to it points); files with nothing in common (another drive) go by their name.
                    fs::path base = fs::u8path(path).parent_path();
                    for (const std::string& f : files) {
                        const fs::path p = fs::u8path(f).parent_path();
                        for (;;) {
                            const std::string r = p.lexically_relative(base).u8string();   // ("" for another drive)
                            if (base.empty() || base == base.root_path() || (!r.empty() && r.rfind("..", 0) != 0)) break;
                            base = base.parent_path();
                        }
                    }
                    for (const std::string& f : files) {
                        std::error_code ec;
                        fs::path rel = fs::u8path(f).lexically_relative(base);
                        if (rel.empty() || rel.u8string().rfind("..", 0) == 0 || rel.is_absolute()) rel = fs::u8path(f).filename();
                        FenvMember mm; mm.name = dir + rel.generic_u8string(); mm.file = f;
                        mm.store = isVideoClipPath(f);                // (JPEG and Opus inside: packing gains nothing)
                        if (fs::equivalent(fs::u8path(f), fs::u8path(path), ec)) m.models.push_back(mm.name);
                        members.push_back(mm);
                    }
                    continue;
                }
                FenvSource src;
                src.file = unique("apks/", fs::u8path(path).filename().u8string());
                src.role = info.role; src.format = info.format; src.package = info.package; src.version = info.version;
                m.sources.push_back(src);
                if (!baked) { FenvMember a; a.name = src.file; a.file = path; a.store = true; members.push_back(a); }
            }
            if (!baked) {   // a baked scene carries the world layer itself (in binary): no second, text copy
                FenvMember wj; wj.name = m.world = "world.json"; wj.bytes.assign(worldJson.begin(), worldJson.end()); members.push_back(std::move(wj));
            }
            if (baked)
                for (const std::string& v : videoFiles) {
                    FenvMember vm; vm.name = videoMemberName(v); vm.file = v; vm.store = true;
                    if (taken.insert(vm.name).second) members.push_back(std::move(vm));
                }
            if (!splatObjs.empty()) {
                { std::lock_guard<std::mutex> l(statusMutex); saveStatus = "Saving: packing the splats\u2026"; }
                addSplatMembers(splatObjs, m, members);
            }
            if (!editsPath.empty()) { FenvMember ed; ed.name = m.edits = "edits.json"; ed.file = editsPath; members.push_back(ed); }
            if (soundBytes && !soundFile.empty()) {   // beside edits.json, which names it
                FenvMember snd;
                snd.name = soundFile;
                snd.bytes = *soundBytes;
                snd.store = soundFile.size() < 4 || soundFile.compare(soundFile.size() - 4, 4, ".wav") != 0;   // already compressed
                members.push_back(std::move(snd));
            }
            if (!thumb.empty()) { FenvMember t; t.name = m.thumbnail = "thumb.png"; t.bytes = thumb; t.store = true; members.push_back(std::move(t)); }
            const std::string file = fs::u8path(out).filename().u8string();
            std::atomic<int> shown{-1};          // called from the packing threads
            const bool ok = fenvWrite(out, m, members, err, [&](size_t done, size_t total) {
                const int pct = total ? static_cast<int>(done * 100 / total) : 0;
                if (shown.exchange(pct) == pct) return;
                std::lock_guard<std::mutex> l(statusMutex);
                saveStatus = "Saving " + file + "\u2026 " + std::to_string(pct) + "%";
            });
            std::error_code ec;
            const double mb = ok ? fs::file_size(fs::u8path(out), ec) / 1048576.0 : 0;
            char msg[512];
            if (ok) std::snprintf(msg, sizeof msg, "Saved %s (%.0f MB, %s)", fs::u8path(out).filename().u8string().c_str(), mb, baked ? "baked: opens fast" : "with its homes");
            else std::snprintf(msg, sizeof msg, "Couldn't save: %s", err.c_str());
            if (!ok) std::fprintf(stderr, "[studio] %s (%s)\n", msg, out.c_str());
            { std::lock_guard<std::mutex> l(statusMutex); saveStatus = msg; }
            if (ok && remember) savedEnvironment = out;
            if (!ok && remember) saveFailed = true;
            saving = false;
          } catch (const std::exception& ex) {
            std::fprintf(stderr, "[studio] save of %s failed: %s\n", out.c_str(), ex.what());
            { std::lock_guard<std::mutex> l(statusMutex); saveStatus = "Couldn't save: not enough memory to write " + fs::u8path(out).filename().u8string(); }
            if (remember) saveFailed = true;
            saving = false;
          }
        });
        return true;
    }

    // Headset > Send to Frame: the environment as it is now (saved or not), as one file, becomes the headset's current one.
    void sendToFrame() {
        if (!scene || sending || uploading || !splatBudgetOk("Send")) return;
        sendAsOneFile();
    }

    // Bytes (a sound, a file of the home), saved to a file of your choice under `name`.
    void saveSoundAs(const std::vector<uint8_t>& bytes, std::string name) {
        name = suggestedFileName(name);
        const std::string ext = narrow(fs::path(widen(name)).extension().wstring());   // ".ogg"
        std::vector<platform::FileFilter> filters;
        if (ext.size() > 1) filters.push_back({ext.substr(1) + " file", {"*" + ext}});
        const std::string path = platform::saveFile("Save as", name, filters, ext.size() > 1 ? ext.substr(1) : std::string());
        if (path.empty()) return;
        std::ofstream f(fs::path(widen(path)), std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        setStatus(f ? "Saved " + narrow(fs::path(widen(path)).filename().wstring()) : "Couldn't save the sound");
    }

    // ── Its name and picture: what the headset's Environments panel shows for it (a .fenv's name and thumbnail). The
    //    picture is copied beside the edits as "<home>.image-<hash>.<ext>", like the background sound. ──
    // ── Its own settings on the headset (world_settings.h), carried in the .fenv: by hand, or Calculate Best Settings
    //    (the world sent to the headset, walked there at candidate settings by `fenv-tool tune`, the best kept here). ──
    WorldSettings worldSettings;
    std::thread tuner;
    std::atomic<bool> tuning{false}, stopTune{false};
    std::string tuneStatus;                 // (statusMutex)
    void setTuneStatus(const std::string& s) { std::lock_guard<std::mutex> l(statusMutex); tuneStatus = s; }
    void calculateBestSettings() {
        if (!scene || tuning || saving) return;
        if (tuner.joinable()) tuner.join();
        tuneGen = loadGen;                                             // the home it measures (another opened meanwhile doesn't get its result)
        std::error_code ec;
        fs::create_directories(dataDir() / L"install", ec);
        const std::string fenv = narrow((dataDir() / L"install" / L"_tune.fenv").wstring());
        fs::remove(fs::path(widen(fenv)), ec);
        const WorldSettings keep = worldSettings;
        worldSettings = WorldSettings();                               // measured as the headset's settings alone
        saveEnvironment(fenv, false);
        worldSettings = keep;
        tuning = true;
        const std::string host8 = hostArg();
        const u32 needs = trimOnSave ? std::max(kSceneBakeVersionCullBack, sceneBakeVersionFor(*scene)) : sceneBakeVersionFor(*scene);   // (a trimmed save draws meshes one side only: 16)
        tuner = std::thread([this, fenv, host8, needs] {
            const std::wstring ssh = sshTool(L"ssh") + L"-o BatchMode=yes -o ConnectTimeout=8 " + widen(host8) + L" ";
            const std::wstring scp = sshTool(L"scp") + L"-q -o BatchMode=yes -o ConnectTimeout=8 ";
            setTuneStatus("Baking the world to measure…");
            while (saving) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const fs::path f = fs::path(widen(fenv));
            std::error_code ec;
            if (!fs::exists(f, ec)) { setTuneStatus("Couldn't bake the world to measure it"); tuning = false; return; }
            std::string out;
            setTuneStatus("Copying it to the headset\u2026");
            int rc = run(ssh + L"\"mkdir -p /tmp/frame-tune && rm -f /tmp/frame-tune/log\"", L"", out);
            if (rc != 0) { setTuneStatus("Can't reach the headset (" + host8 + "): " + lastLine(out)); tuning = false; return; }
            if (const std::string why = headsetCantOpen(host8, needs); !why.empty()) { fs::remove(f, ec); setTuneStatus("Not measured. " + why); tuning = false; return; }
            out.clear();
            rc = run(scp + L"\"" + f.filename().wstring() + L"\" " + widen(host8) + L":/tmp/frame-tune/tune.fenv", f.parent_path().wstring(), out);
            fs::remove(f, ec);
            if (rc != 0) { setTuneStatus("Copy failed: " + lastLine(out)); tuning = false; return; }
            // Measured on the headset (a few minutes: each try is a walk through the world, the headset cooled first),
            // in the background there, its last line read every few seconds.
            out.clear();
            rc = run(ssh + L"\"nohup sh -c 'frame-home/bin/fenv-tool tune --dry-run /tmp/frame-tune/tune.fenv > /tmp/frame-tune/log 2>&1; echo @@done >> /tmp/frame-tune/log' > /dev/null 2>&1 &\"", L"", out);
            if (rc != 0) { setTuneStatus("Couldn't start measuring: " + lastLine(out)); tuning = false; return; }
            std::string log;
            for (int i = 0; i < 600 && !stopTune; ++i) {   // (30 minutes at most)
                std::this_thread::sleep_for(std::chrono::seconds(3));
                log.clear();
                if (run(ssh + L"\"cat /tmp/frame-tune/log\"", L"", log) != 0) continue;
                if (log.find("@@done") != std::string::npos) break;
                const size_t t = log.rfind("tune: ");
                if (t != std::string::npos) setTuneStatus("On the headset: " + log.substr(t + 6, log.find('\n', t) - t - 6));
            }
            out.clear();
            run(ssh + L"\"rm -rf /tmp/frame-tune\"", L"", out);
            const size_t j = log.rfind("{\"settings\":");
            WorldSettings w;
            bool ok = false;
            if (j != std::string::npos) {
                try {
                    const tinyjson::Value v = tinyjson::parse(log.substr(j, log.find('\n', j) - j));
                    ok = w.fromValue(v["settings"]);
                } catch (...) {}
            }
            if (!ok) {
                setTuneStatus(log.find("usage:") != std::string::npos ? "The headset's Frame Home is too old to measure: install it again (Install on Steam Frame)"
                                                                      : "Measuring didn't finish: " + lastLine(log));
                tuning = false;
                return;
            }
            {
                std::lock_guard<std::mutex> l(statusMutex);
                tunedResult = w;
                tunedReady = true;
                tuneStatus = "Best on the headset: " + w.describe() + (w.tuned.empty() ? "" : "  \u00b7  " + w.tuned);
            }
            tuning = false;
        });
    }
    WorldSettings tunedResult;              // (statusMutex) taken up by the UI thread
    bool tunedReady = false;
    uint64_t tuneGen = 0;                   // loadGen of the home being measured

    std::string envTitle;                   // "" = the home's own name
    std::string envRelease;                 // its own version ("1.2"), saved in the .fenv: Frame Home offers newer ones as updates
    std::string envMadeWith;                // an opened .fenv's maker (fenvMadeWith); "" for a home or models
    std::string envImage;                   // file name in the edits folder ("" = a view of it, taken when saved)
    std::string shownName() const { return envTitle.empty() ? homeName : envTitle; }
    void chooseImage() {
        const std::vector<std::string> picked = platform::openFiles("A picture for this environment",
            {{"Pictures", {"*.png", "*.jpg", "*.jpeg", "*.bmp", "*.tga", "*.gif", "*.psd"}}}, false);
        if (picked.empty()) return;
        const fs::path src(widen(picked.front()));
        std::ifstream in(src, std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        int w = 0, h = 0, c = 0;
        unsigned char* px = bytes.empty() ? nullptr : stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &c, 4);
        if (!px) { platform::message("Frame Studio", "That isn't a picture Frame Studio can read: " + narrow(src.filename().wstring()), platform::Icon::Warning); return; }
        stbi_image_free(px);
        std::string ext = narrow(src.extension().wstring());
        for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (!setEnvImage(bytes, ext)) platform::message("Frame Studio", "Couldn't copy the picture beside the edits.", platform::Icon::Warning);
    }
    // A picture's bytes (a file of type ext, ".png") as the environment's picture: copied beside the edits as
    // "<home>.image-<hash><ext>", which Save puts in the .fenv. False: it couldn't be written.
    bool setEnvImage(const std::vector<u8>& bytes, const std::string& ext) {
        uint32_t hsh = 2166136261u;
        for (u8 b : bytes) hsh = (hsh ^ b) * 16777619u;
        char hx[16];
        std::snprintf(hx, sizeof hx, "%08x", hsh);
        const std::string name = frameName(homePaths.front()) + ".image-" + hx + ext;
        std::error_code ec;
        fs::create_directories(editsFile().parent_path(), ec);
        std::ofstream out(editsFile().parent_path() / fs::u8path(name), std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out) return false;
        envImage = name;
        dirty = true;
        updateTitle();
        return true;
    }

    // ── The picture taken from the view (Environment > Picture > Take from View, F12): the viewport shows the
    //    picture's 16:9 frame with nothing of the editor in it (no markers, walkable area, selection); Enter or
    //    Take Picture renders exactly that frame at 1920 x 1080 at the start of the next frame and makes it the
    //    environment's picture (the headset's Environments panel shows pictures 16:9). ──
    static constexpr float kPictureAspect = 16.0f / 9.0f;
    static constexpr uint32_t kPictureWidth = 1920, kPictureHeight = 1080;
    bool framingPicture = false;            // the viewport shows the picture's frame
    bool pictureWanted = false;             // take it at the start of the next frame (before the UI draws the view)
    // The picture's share of the viewport across and down: the biggest 16:9 rectangle in its middle.
    void pictureShare(float& across, float& down) const {
        const float va = viewSize.y > 1 ? viewSize.x / viewSize.y : kPictureAspect;
        across = down = 1;
        if (va > kPictureAspect) across = kPictureAspect / va;
        else down = va / kPictureAspect;
    }
    void framePicture(bool on) {
        framingPicture = on && scene;
        walkGuideDirty = true;
    }
    // Frame loop, before sizeViewport: renders the frame asked for at the picture's size, reads it back, and puts
    // the renderer back to the viewport's size (sizeViewport makes the view's texture again).
    void takeRequestedPicture() {
        if (!pictureWanted) return;
        pictureWanted = false;
        if (!scene || viewSize.x < 8 || viewSize.y < 8) return;
        float across, down;
        pictureShare(across, down);
        const float tyView = std::tan(kFovY * 0.5f), txView = tyView * viewSize.x / viewSize.y;
        renderer.resize(kPictureWidth, kPictureHeight);
        viewW = viewH = 0;                                  // (sizeViewport: back to the view's size, its texture again)
        renderer.setSelection(-1);
        if (walkGuideOn) { renderer.setStaticGuide({}); walkGuideOn = false; }
        walkGuideDirty = true;
        const int keptView = renderer.debugView();
        if (keptView != HslRenderer::kViewNormal) renderer.setDebugView(HslRenderer::kViewNormal);
        float pose[16], view[16];
        cam.pose(pose);
        invert(pose, view);
        EyeView eye;
        eye.proj = rendererProjection(txView * across, tyView * down);
        std::memcpy(eye.view.m, view, 64);
        std::memcpy(eye.position, &pose[12], 12);
        EyeView eyes[2] = {eye, eye};
        const float noTint[4] = {0, 0, 0, 0};
        renderer.setScreenTint(noTint);                // (a picture is the home as it is, whatever the preview's time)
        renderer.render(eyes, scene->animate ? animTime : animBase + animTime);
        std::vector<u8> rgba;
        const bool read = renderer.readback(0, rgba) && rgba.size() >= static_cast<size_t>(kPictureWidth) * kPictureHeight * 4;
        if (keptView != HslRenderer::kViewNormal) renderer.setDebugView(keptView);
        rendered = false;
        if (!read) { setStatus("Couldn't read the picture back from the GPU."); return; }
        for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
        std::vector<u8> png;
        stbi_write_png_to_func([](void* ctx, void* data, int size) {
            auto* v = static_cast<std::vector<u8>*>(ctx);
            v->insert(v->end(), static_cast<u8*>(data), static_cast<u8*>(data) + size);
        }, &png, kPictureWidth, kPictureHeight, 4, rgba.data(), kPictureWidth * 4);
        if (png.empty() || !setEnvImage(png, ".png")) { setStatus("Couldn't save the picture beside the edits."); return; }
        framingPicture = false;
        setStatus("Picture taken: it's this environment's picture now (saved with it).");
    }
    // ── Walk mode (V): the home as someone walking round it sees it. W A S D walk on the walkable area the way Frame
    //    Home's stick does (sliding along its edges, up and down stairs, never off it), eyes 1.6 m over the floor; drag
    //    to look round, Shift to run. Nothing of the editor is drawn over it. V or Esc puts the editor's view back. ──
    bool walking = false;
    Camera walkKeptCam;                     // the editor's view while walking, back when walking stops
    float walkFeet[3] = {0, 0, 0};          // where the walker stands, on the floor
    float walkEyeY = 0;                     // the eyes' height, following the floor smoothly (no jolt on a stair)
    static constexpr float kWalkSpeed = 1.4f, kRunSpeed = 3.2f;   // m/s
    bool cleanView() const { return framingPicture || walking; }   // the view without the editor's markers over it
    // Starts on the floor the view looks at (when it's walkable), else at the first spawn, else where a spawn would go.
    void startWalking() {
        if (!scene || walking) return;
        float at[3] = {0, 0, 0}, yaw = cam.yaw;
        bool found = false;
        float hit[3];
        if (walkShown && pickSurface(viewPos.x + viewSize.x * 0.5f, viewPos.y + viewSize.y * 0.5f, hit)) {
            float h;
            if (walkShown->floorAt(hit[0], hit[2], hit[1] + 0.3f, 0.4f, 0.6f, h) && walkShown->walkable(hit[0], hit[2], h)) {
                at[0] = hit[0]; at[1] = h; at[2] = hit[2];
                found = true;
            }
        }
        if (!found && !scene->world.spawns.empty()) {
            const WorldPoint& sp = scene->world.spawns[0];
            std::copy_n(sp.pos, 3, at);
            yaw = sp.yaw;
            float h;
            if (walkShown && walkShown->floorAt(at[0], at[2], at[1] + 0.5f, 0.6f, 3.0f, h)) at[1] = h;
            found = true;
        }
        if (!found && walkShown) found = spawnpick::pick(*walkShown, at, yaw);
        if (!found) {                                       // no floor known: under the camera, a standing height down
            float e[3];
            cam.eye(e);
            at[0] = e[0]; at[1] = e[1] - spawnpick::kEyeHeight; at[2] = e[2];
        }
        walkKeptCam = cam;
        walking = true;
        drag = -1;
        std::copy_n(at, 3, walkFeet);
        walkEyeY = at[1] + spawnpick::kEyeHeight;
        cam.yaw = yaw;
        cam.pitch = 0;
        placeWalkCamera();
        walkGuideDirty = true;
    }
    void stopWalking() {
        if (!walking) return;
        walking = false;
        cam = walkKeptCam;
        walkGuideDirty = true;
    }
    // What's under way in the view that belongs to the home it started in: a stroke, a shape's corners, walking, the
    // picture's frame. Dropped when another home opens or this one closes (none of it carries to another).
    void dropViewActions() {
        painting = false;
        strokePath.clear();
        shapeCorners.clear();
        shapeEndSet = false;
        walking = false;                    // (not back to the kept camera: that was the other home's)
        framingPicture = pictureWanted = false;
        alsoSelected.clear();
    }
    void placeWalkCamera() {
        cam.dist = 0.05f;
        float f[3];
        cam.forward(f);
        const float eye[3] = {walkFeet[0], walkEyeY, walkFeet[2]};
        for (int k = 0; k < 3; ++k) cam.pivot[k] = eye[k] + f[k] * cam.dist;
    }
    // One frame of walking: look (a drag, or the arrow keys), then the step, along the walkable area.
    void walkStep(bool hovered) {
        ImGuiIO& io = ImGui::GetIO();
        const float dt = std::min(0.1f, io.DeltaTime);
        const bool dragging = hovered && (ImGui::IsMouseDown(ImGuiMouseButton_Left) || ImGui::IsMouseDown(ImGuiMouseButton_Right) || ImGui::IsMouseDown(ImGuiMouseButton_Middle));
        if (dragging) {
            cam.yaw -= io.MouseDelta.x * 0.004f;
            cam.pitch = std::clamp(cam.pitch - io.MouseDelta.y * 0.004f, -1.45f, 1.45f);
        }
        if (!io.WantTextInput) {
            if (ImGui::IsKeyDown(ImGuiKey_LeftArrow)) cam.yaw += 1.8f * dt;
            if (ImGui::IsKeyDown(ImGuiKey_RightArrow)) cam.yaw -= 1.8f * dt;
            if (ImGui::IsKeyDown(ImGuiKey_UpArrow)) cam.pitch = std::min(1.45f, cam.pitch + 1.2f * dt);
            if (ImGui::IsKeyDown(ImGuiKey_DownArrow)) cam.pitch = std::max(-1.45f, cam.pitch - 1.2f * dt);
        }
        float ahead = 0, aside = 0;
        if (!io.WantTextInput) {
            ahead += ImGui::IsKeyDown(ImGuiKey_W) ? 1.0f : 0.0f;
            ahead -= ImGui::IsKeyDown(ImGuiKey_S) ? 1.0f : 0.0f;
            aside += ImGui::IsKeyDown(ImGuiKey_D) ? 1.0f : 0.0f;
            aside -= ImGui::IsKeyDown(ImGuiKey_A) ? 1.0f : 0.0f;
        }
        const float len = std::hypot(ahead, aside);
        if (len > 0) {
            const float speed = (io.KeyShift ? kRunSpeed : kWalkSpeed) * dt / len;
            const float sy = std::sin(cam.yaw), cy = std::cos(cam.yaw);   // ahead: (-sin, -cos); right: (cos, -sin)
            const float dx = (-sy * ahead + cy * aside) * speed, dz = (-cy * ahead - sy * aside) * speed;
            if (walkShown) {
                walkShown->move(walkFeet[0], walkFeet[2], walkFeet[1], dx, dz);
                float h;
                if (walkShown->floorAt(walkFeet[0], walkFeet[2], walkFeet[1], walkShown->p.step, walkShown->p.step + 0.3f, h)) walkFeet[1] = h;
            } else {
                walkFeet[0] += dx;
                walkFeet[2] += dz;
            }
        }
        walkEyeY += (walkFeet[1] + spawnpick::kEyeHeight - walkEyeY) * std::min(1.0f, dt * 12);
        placeWalkCamera();
    }
    void drawWalkHint(ImDrawList* dl) {
        const char* hint = "Walking  \u00b7  W A S D to walk, drag to look, Shift to run  \u00b7  F12: picture  \u00b7  V or Esc: back to editing";
        const ImVec2 ts = ImGui::CalcTextSize(hint);
        const ImVec2 tp(viewPos.x + (viewSize.x - ts.x) * 0.5f, viewPos.y + 14 * scale);
        dl->AddRectFilled(ImVec2(tp.x - 10 * scale, tp.y - 6 * scale), ImVec2(tp.x + ts.x + 10 * scale, tp.y + ts.y + 6 * scale), IM_COL32(20, 20, 20, 200), 3 * scale);
        dl->AddText(tp, IM_COL32(235, 235, 235, 255), hint);
        if (!walkShown) {
            const char* why = "No navmesh yet: walking freely at this height";
            const ImVec2 ws = ImGui::CalcTextSize(why);
            dl->AddText(ImVec2(viewPos.x + (viewSize.x - ws.x) * 0.5f, tp.y + ts.y + 14 * scale), IM_COL32(255, 200, 120, 255), why);
        }
    }

    // While framing: the area outside the picture dimmed, its frame with thirds, and how to take it.
    void drawPictureFrame(ImDrawList* dl) {
        if (!framingPicture) return;
        float across, down;
        pictureShare(across, down);
        const ImVec2 size(viewSize.x * across, viewSize.y * down);
        const ImVec2 a(viewPos.x + (viewSize.x - size.x) * 0.5f, viewPos.y + (viewSize.y - size.y) * 0.5f), b(a.x + size.x, a.y + size.y);
        const ImVec2 v0 = viewPos, v1(viewPos.x + viewSize.x, viewPos.y + viewSize.y);
        const ImU32 shade = IM_COL32(0, 0, 0, 150);
        dl->AddRectFilled(v0, ImVec2(v1.x, a.y), shade);
        dl->AddRectFilled(ImVec2(v0.x, b.y), v1, shade);
        dl->AddRectFilled(ImVec2(v0.x, a.y), ImVec2(a.x, b.y), shade);
        dl->AddRectFilled(ImVec2(b.x, a.y), ImVec2(v1.x, b.y), shade);
        dl->AddRect(a, b, IM_COL32(255, 255, 255, 200), 0, 0, 1.5f * scale);
        for (int k = 1; k <= 2; ++k) {
            const float x = a.x + size.x * k / 3, y = a.y + size.y * k / 3;
            dl->AddLine(ImVec2(x, a.y), ImVec2(x, b.y), IM_COL32(255, 255, 255, 45), 1);
            dl->AddLine(ImVec2(a.x, y), ImVec2(b.x, y), IM_COL32(255, 255, 255, 45), 1);
        }
        const char* hint = "Line up the picture (fly: hold right mouse + W A S D  \u00b7  walk: V)    Enter: Take Picture    Esc: Cancel";
        const ImVec2 ts = ImGui::CalcTextSize(hint);
        const ImVec2 tp(viewPos.x + (viewSize.x - ts.x) * 0.5f, b.y - ts.y - 12 * scale);
        dl->AddRectFilled(ImVec2(tp.x - 10 * scale, tp.y - 6 * scale), ImVec2(tp.x + ts.x + 10 * scale, tp.y + ts.y + 6 * scale), IM_COL32(20, 20, 20, 210), 3 * scale);
        dl->AddText(tp, IM_COL32(235, 235, 235, 255), hint);
    }
    // A .fenv's thumbnail when it has no picture of its own: the home as you first see it in Frame Home, from the first
    // spawn (standing on the floor under it, eyes 1.6 m up, facing its way, a little down). One frame drawn from there
    // without the selection or the walkable area, read back at 512 px wide as PNG; the view is put back after. No
    // spawn: the view as it is.
    std::vector<u8> spawnThumb() {
        std::vector<u8> png;
        const Camera kept = cam;
        if (scene && !scene->world.spawns.empty()) {
            const WorldPoint& sp = scene->world.spawns[0];
            float floor = sp.pos[1];
            float f;
            if (floorUnder(sp.pos[0], sp.pos[2], sp.pos[1] + 0.5f, f)) floor = f;
            cam.yaw = sp.yaw;
            cam.pitch = -5.0f * kPi / 180.0f;
            cam.dist = 0.5f;
            float fwd[3];
            cam.forward(fwd);
            const float eye[3] = {sp.pos[0], floor + 1.6f, sp.pos[2]};
            for (int k = 0; k < 3; ++k) cam.pivot[k] = eye[k] + fwd[k] * cam.dist;
            renderer.setSelection(-1);
            if (walkGuideOn) { renderer.setStaticGuide({}); walkGuideOn = false; walkGuideDirty = true; }   // (back next frame)
            // Mid-UI (a Save from a menu or a key): at the size the frame began with. Resizing here would free the 3D
            // view's picture (its image view and ImGui texture) that this frame's draw list has already drawn.
            renderViewport(!viewTex);
        }
        std::vector<u8> rgba;
        const uint32_t w = renderer.width(), h = renderer.height();
        if (rendered && w > 8 && h > 8 && renderer.readback(0, rgba) && rgba.size() >= static_cast<size_t>(w) * h * 4) {
            const uint32_t tw = 512, th = std::max<uint32_t>(1, h * tw / w);
            std::vector<u8> scaled(static_cast<size_t>(tw) * th * 4);
            for (uint32_t y = 0; y < th; ++y)
                for (uint32_t x = 0; x < tw; ++x) {
                    const u8* src = &rgba[(static_cast<size_t>(y * h / th) * w + x * w / tw) * 4];
                    u8* dst = &scaled[(static_cast<size_t>(y) * tw + x) * 4];
                    dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 255;
                }
            stbi_write_png_to_func([](void* ctx, void* data, int size) {
                auto* v = static_cast<std::vector<u8>*>(ctx);
                v->insert(v->end(), static_cast<u8*>(data), static_cast<u8*>(data) + size);
            }, &png, tw, th, 4, scaled.data(), tw * 4);
        }
        cam = kept;
        return png;
    }

    // One frame from eyes at `eye` looking along yaw / pitch, without the selection or the walkable area, read back as
    // RGBA (w x h, top row first); the view is put back after. Empty: nothing was drawn.
    std::vector<u8> viewPicture(const float eye[3], float yaw, float pitch, uint32_t& w, uint32_t& h) {
        const Camera kept = cam;
        cam.yaw = yaw;
        cam.pitch = pitch;
        cam.dist = 0.5f;
        float fwd[3];
        cam.forward(fwd);
        for (int k = 0; k < 3; ++k) cam.pivot[k] = eye[k] + fwd[k] * cam.dist;
        renderer.setSelection(-1);
        if (walkGuideOn) { renderer.setStaticGuide({}); walkGuideOn = false; walkGuideDirty = true; }   // (back next frame)
        renderViewport(!viewTex);
        std::vector<u8> rgba;
        w = renderer.width();
        h = renderer.height();
        if (!rendered || w <= 8 || h <= 8 || !renderer.readback(0, rgba) || rgba.size() < static_cast<size_t>(w) * h * 4) rgba.clear();
        cam = kept;
        return rgba;
    }

    // The picture as the .fenv's thumbnail: 512 px wide, PNG (empty: none chosen, or it doesn't read).
    // A picture's name in the edits folder as a file may give it: one plain file name (no folders, "..", drive or root).
    static bool safeImageName(const std::string& name) {
        if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos) return false;
        const fs::path p = fs::u8path(name);
        return p.filename() == p && !p.has_root_path();
    }
    std::vector<u8> imageThumb() const {
        std::vector<u8> png;
        if (!safeImageName(envImage)) return png;
        std::ifstream in(editsFile().parent_path() / fs::u8path(envImage), std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        int w = 0, h = 0, c = 0;
        unsigned char* px = bytes.empty() || bytes.size() > 0x7fffffff ? nullptr : stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &c, 4);
        if (!px) return png;
        const int tw = std::min(512, w), th = static_cast<int>(std::max<int64_t>(1, static_cast<int64_t>(h) * tw / std::max(1, w)));
        std::vector<u8> scaled(static_cast<size_t>(tw) * th * 4);
        for (int y = 0; y < th; ++y)
            for (int x = 0; x < tw; ++x) {   // box filter over the source pixels each covers
                const int x0 = x * w / tw, x1 = std::max(x0 + 1, (x + 1) * w / tw), y0 = y * h / th, y1 = std::max(y0 + 1, (y + 1) * h / th);
                uint32_t acc[4] = {}, n = 0;
                for (int yy = y0; yy < y1; ++yy)
                    for (int xx = x0; xx < x1; ++xx, ++n)
                        for (int k = 0; k < 4; ++k) acc[k] += px[(static_cast<size_t>(yy) * w + xx) * 4 + k];
                for (int k = 0; k < 4; ++k) scaled[(static_cast<size_t>(y) * tw + x) * 4 + k] = static_cast<u8>(k == 3 ? 255 : acc[k] / n);
            }
        stbi_image_free(px);
        stbi_write_png_to_func([](void* ctx, void* data, int size) {
            auto* v = static_cast<std::vector<u8>*>(ctx);
            v->insert(v->end(), static_cast<u8*>(data), static_cast<u8*>(data) + size);
        }, &png, tw, th, 4, scaled.data(), tw * 4);
        return png;
    }

    // Why the headset's Frame Home can't open what this Studio saves, or "" when it can: its fenv-tool names the newest
    // baked scene it opens ("scene N"; a build from before that question prints its usage instead).
    std::string headsetCantOpen(const std::string& host8, u32 needs) {
        std::string out;
        const int rc = run(sshTool(L"ssh") + L"-o BatchMode=yes -o ConnectTimeout=8 " + widen(host8) + L" \"frame-home/bin/fenv-tool version\"", L"", out);
        if (rc == 127 || out.find("not found") != std::string::npos)
            return "Frame Home isn't installed on the headset: Headset > Install on Steam Frame first.";
        const size_t at = out.find("scene ");
        const long reads = at == std::string::npos ? 0 : std::strtol(out.c_str() + at + 6, nullptr, 10);
        if (reads >= static_cast<long>(needs)) return {};
        return "The headset's Frame Home is older than this Frame Studio and can't open what it saves: "
               "Headset > Install on Steam Frame updates it.";
    }

    // A footprint with its vista goes to the Frame as one home in one file: the pair baked into a .fenv with the
    // edits, world layer and background sound (what Save Environment writes). The pair's separate copies an earlier
    // Send left there go, so the headset lists it once.
    void sendAsOneFile() {
        if (saving) { setStatus("Wait for the environment being saved to finish, then send."); return; }
        if (installing) { setStatus("Wait for Frame Home's install to finish, then send."); return; }   // (it ships the same copy of this home)
        if (sender.joinable()) sender.join();
        std::error_code ec;
        fs::create_directories(dataDir() / L"install", ec);
        const std::string fenv = narrow((dataDir() / L"install" / widen(frameName(homeName + ".fenv"))).wstring());
        fs::remove(fs::path(widen(fenv)), ec);                         // a failed save must not send the last one
        saveEnvironment(fenv, false);
        sending = true;
        std::vector<std::string> old;                                  // the pair as separately sent before
        for (const auto& p : homePaths) old.push_back(frameName(p));
        const std::string editsName = frameName(homePaths.front()), host8 = hostArg();
        const u32 needs = trimOnSave ? std::max(kSceneBakeVersionCullBack, sceneBakeVersionFor(*scene)) : sceneBakeVersionFor(*scene);   // (a trimmed save draws meshes one side only: 16)
        sender = std::thread([this, fenv, old, editsName, host8, needs] {
            const std::wstring ssh = sshTool(L"ssh") + L"-o BatchMode=yes -o ConnectTimeout=8 ";
            const std::wstring scp = sshTool(L"scp") + L"-q -o BatchMode=yes -o ConnectTimeout=8 ";
            const std::wstring host = widen(host8), dir = widen(kFrameEnvDir);
            setStatus("Baking the home and its vista into one file\u2026");
            while (saving) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const fs::path f = fs::path(widen(fenv));
            if (!fs::exists(f)) { setStatus("Not sent: the home couldn't be saved as one file"); sending = false; return; }
            const std::string name = frameName(fenv);
            const std::wstring wname = widen(name);
            std::string out;
            setStatus("Connecting to the Frame\u2026");
            int rc = run(ssh + host + L" \"mkdir -p " + dir + L"\"", L"", out);
            if (rc != 0) { setStatus("Can't reach the Frame: " + lastLine(out)); sending = false; return; }
            if (const std::string why = headsetCantOpen(host8, needs); !why.empty()) { setStatus("Not sent. " + why); sending = false; return; }
            std::error_code ec2;
            char msg[200];
            std::snprintf(msg, sizeof msg, "Copying %s (%.0f MB)\u2026", name.c_str(), fs::file_size(f, ec2) / 1048576.0);
            setStatus(msg);
            out.clear();
            rc = run(scp + L"\"" + f.filename().wstring() + L"\" " + host + L":" + dir + L"/" + wname + L".part", f.parent_path().wstring(), out);
            if (rc == 0) rc = run(ssh + host + L" \"mv -f " + dir + L"/" + wname + L".part " + dir + L"/" + wname + L"\"", L"", out);
            if (rc != 0) { setStatus("Copy failed: " + lastLine(out)); sending = false; return; }
            std::wstring rm = L"rm -f";
            for (const auto& o : old) if (o != name) rm += L" " + dir + L"/'" + widen(o) + L"'";
            rm += L" " + dir + L"/'" + widen(editsName) + L".edits.json' " + dir + L"/'" + widen(editsName) + L".world.json' " + dir + L"/'" + widen(editsName) + L"'.sound-*";
            out.clear();
            run(ssh + host + L" \"" + rm + L"\"", L"", out);
            out.clear();
            rc = run(ssh + host + L" \"printf '" + wname + L"\\n' > frame-home/current\"", L"", out);
            if (rc != 0) { setStatus("Couldn't set the current home: " + lastLine(out)); sending = false; return; }
            setStatus("On the Frame: " + name + (old.size() > 1 ? " (the room and its vista, one file)" : " (one file)"));
            sending = false;
        });
    }

    // ── Editing ──

    void apply(Object& o) {
        float w[16];
        mul(o.pivot, o.offset, w);
        renderer.setMeshWorld(o.mesh, w);
        renderer.setMeshVisible(o.mesh, objectShown(o));
        followSurface(o);
    }

    bool objectShown(const Object& o) const {
        if (o.hidden || o.deleted) return false;
        if (timePreview && o.timed() && !shownAtMinute(o.showFrom, o.showTo, static_cast<float>(previewMinute))) return false;
        if (isolating) return static_cast<int>(&o - objects.data()) == isoObject;
        return showMeshes;
    }

    void refreshVisibility() {
        for (const Object& o : objects) renderer.setMeshVisible(o.mesh, objectShown(o));
        refreshSplats();
    }

    // View > Show Only Selected: the selected object or world item alone, until pressed again.
    void toggleIsolate() {
        if (isolating) isolating = false;
        else if (selected >= 0) { isolating = true; isoObject = selected; isoKind = isoIndex = isoSplat = -1; }
        else if (wKind >= 0 && wIndex >= 0) { isolating = true; isoObject = isoSplat = -1; isoKind = wKind; isoIndex = wIndex; }
        else if (splatSel >= 0) { isolating = true; isoObject = isoKind = isoIndex = -1; isoSplat = splatSel; }
        refreshVisibility();
    }

    // ── Surfaces made from the home's objects (floors, walls, wall + floor) ──
    // A mesh surface keeps the object's own triangles (the ones its role uses) in the object's frame, so it
    // follows the object when moved.

    static std::string objectKey(const Object& o) { return std::to_string(o.scene) + ":" + o.name; }

    std::vector<int> surfaceParts(const Object& o) const {
        std::vector<int> v;
        if (!scene) return v;
        const std::string key = objectKey(o);
        const auto& cs = scene->world.colliders;
        for (size_t i = 0; i < cs.size(); ++i)
            if (cs[i].kind == WorldCollider::Mesh && cs[i].mesh == key) v.push_back(static_cast<int>(i));
        return v;
    }

    int surfaceIndex(const Object& o) const { const std::vector<int> v = surfaceParts(o); return v.empty() ? -1 : v[0]; }

    // Grass: grass, ferns, flowers, weeds, moss, leaves on the ground (low things that grow, and that you walk through),
    // by its look (low, upright, cut out round leafy green: hsl_scene's meshLook) or by its name, low and standing up.
    // Not a lawn lying flat (ground), not a bush, a hedge or a tree, not a fence (whatever its texture).
    bool isGrassObject(const Object& o) const {
        if (!canHaveCollision(o)) return false;
        const MeshData& md = scene->meshes[o.scene];
        float f[16];
        mul(o.pivot, o.offset, f);
        const MeshLook look = meshLook(md, f);
        if (look.flat || walkNameIsStructure(o.label)) return false;
        if (look.grass) return true;
        static const char* const kGrass[] = {"grass", "fern", "flower", "weed", "clover", "moss", "reed", "petal", "bracken", "frond", "leaf", "leaves",
                                             "seaweed", "kelp", "daisy", "tulip", "lily", "lilies", "dandelion", "tuft"};
        bool named = false;
        for (const std::string& t : walkNameWords(o.label))
            for (const char* r : kGrass) {
                const size_t n = std::strlen(r);
                if (t.size() >= n && (t.compare(0, n, r) == 0 || t.compare(t.size() - n, n, r) == 0 || (t.size() > n && t.back() == 's' && t.compare(t.size() - n - 1, n, r) == 0)))
                    named = true;
            }
        return named && look.pieceHeight > 0 && look.pieceHeight <= 1.2f && look.up < 0.6f;
    }

    // The object's SurfaceMode, read off the roles of its parts.
    int surfaceMode(const Object& o) const {
        const std::vector<int> parts = surfaceParts(o);
        if (parts.empty()) return kSurfNone;
        for (int i : parts) if (scene->world.colliders[i].role == WorldCollider::Trigger) return kSurfTrigger;
        for (int i : parts) if (scene->world.colliders[i].role == WorldCollider::Object) return kSurfObject;
        return kSurfSolid;
    }

    bool autoMade(const Object& o) const {
        for (int i : surfaceParts(o)) if (scene->world.colliders[i].name.rfind(kAutoPrefix, 0) == 0) return true;
        return false;
    }

    // Opaque, solid, not a distant backdrop or the sky.
    // Whether you can give an object collision yourself (its Collision buttons, the right-click menu): any mesh but
    // the sky and far backdrops, see-through and glowing ones too (a glass wall, a hedge of cut-out leaves).
    bool canHaveCollision(const Object& o) const {
        if (!scene || o.deleted || o.skybox || o.scene < 0 || o.scene >= static_cast<int>(scene->meshes.size())) return false;
        const MeshData& md = scene->meshes[o.scene];
        if (md.indices.empty() || md.positions.empty()) return false;
        float mn[3], mx[3];
        worldBounds(o, mn, mx);
        return mx[0] - mn[0] < 200 && mx[1] - mn[1] < 200 && mx[2] - mn[2] < 200;
    }
    // Whether the automatic passes (Auto-generate, World > All Meshes) treat it as solid: not see-through or glowing.
    bool canBeSurface(const Object& o) const {
        if (!scene || o.deleted || o.skybox || o.scene < 0 || o.scene >= static_cast<int>(scene->meshes.size())) return false;
        const MeshData& md = scene->meshes[o.scene];
        if (md.useBlend || md.additive || md.overlayKind || md.indices.empty() || md.positions.empty()) return false;
        float mn[3], mx[3];
        worldBounds(o, mn, mx);
        return mx[0] - mn[0] < 200 && mx[1] - mn[1] < 200 && mx[2] - mn[2] < 200;
    }

    // Each triangle of an object in world space: f(offset into its index list, a, b, c, unit front normal, area).
    template <typename F> void worldTris(const Object& o, F&& f) const {
        const MeshData& md = scene->meshes[o.scene];
        float m[16];
        mul(o.pivot, o.offset, m);
        const float det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[4] * (m[1] * m[10] - m[2] * m[9]) + m[8] * (m[1] * m[6] - m[2] * m[5]);
        const float flip = det < 0 ? -1.0f : 1.0f;      // a mirrored object winds the other way round
        const size_t nv = md.positions.size() / 3;
        for (size_t t = 0; t + 2 < md.indices.size(); t += 3) {
            const u32 ia = md.indices[t], ib = md.indices[t + 1], ic = md.indices[t + 2];
            if (ia >= nv || ib >= nv || ic >= nv) continue;
            float a[3], b[3], c[3];
            point(m, &md.positions[ia * 3], a); point(m, &md.positions[ib * 3], b); point(m, &md.positions[ic * 3], c);
            const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
            float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
            const float L = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            if (L < 1e-12f) continue;
            for (float& v : n) v *= flip / L;
            f(t, a, b, c, n, 0.5f * L);
        }
    }

    // Which way the home's triangles wind (Studio draws both sides, so nothing else says): +1 when (b-a)x(c-a)
    // points out of a face's front, -1 the other way, 0 unknown (up and down faces then count alike). Read once per
    // home off its main floor, the lowest big level surface: it is only ever seen from above. (The biggest one can
    // be the ceiling, seen from below.)
    int windSign = 2;                       // 2: not read yet
    int windingSign() {
        if (windSign != 2) return windSign;
        if (!scene || objects.empty()) return 0;
        std::map<int, std::pair<double, double>> levels;   // 10 cm bins: area facing up, down
        for (const Object& o : objects) {
            if (o.hidden || !canBeSurface(o) || o.category == kPlants) continue;
            worldTris(o, [&](size_t, const float* a, const float* b, const float* c, const float* n, float area) {
                if (std::fabs(n[1]) < 0.95f) return;
                auto& l = levels[static_cast<int>(std::floor((a[1] + b[1] + c[1]) / 3 / 0.1f))];
                (n[1] > 0 ? l.first : l.second) += area;
            });
        }
        double big = 0;
        for (const auto& kv : levels) big = std::max(big, kv.second.first + kv.second.second);
        windSign = 0;
        for (const auto& kv : levels)
            if (kv.second.first + kv.second.second >= big * 0.25) {
                if (kv.second.first > 2 * kv.second.second) windSign = 1;
                else if (kv.second.second > 2 * kv.second.first) windSign = -1;
                break;
            }
        return windSign;
    }

    // Floor (1), wall (2) or neither (0, facing down) for a world-space front normal.
    static int faceClass(const float* n, int sign) {
        const float up = sign ? n[1] * sign : std::fabs(n[1]);
        if (up > kFloorCos) return 1;
        return std::fabs(n[1]) < kFloorCos ? 2 : 0;
    }

    void classifyObject(const Object& o, std::vector<u32>& floor, std::vector<u32>& wall) {
        const int sign = windingSign();
        worldTris(o, [&](size_t t, const float*, const float*, const float*, const float* n, float) {
            const int k = faceClass(n, sign);
            if (k == 1) floor.push_back(static_cast<u32>(t)); else if (k == 2) wall.push_back(static_cast<u32>(t));
        });
    }

    // A linked mesh surface of some of an object's triangles (offsets into its index list), vertices compacted.
    WorldCollider surfacePart(const Object& o, const std::vector<u32>& tris, int role, const std::string& name, bool simplify = true) const {
        const MeshData& md = scene->meshes[o.scene];
        WorldCollider c;
        c.name = name;
        c.kind = WorldCollider::Mesh;
        c.role = role;
        c.mesh = objectKey(o);
        mul(o.pivot, o.offset, c.world);
        std::vector<u32> remap(md.positions.size() / 3, UINT32_MAX);
        c.indices.reserve(tris.size() * 3);
        const size_t nv = md.positions.size() / 3;
        for (u32 t : tris) {
            if (static_cast<size_t>(t) + 2 >= md.indices.size() || md.indices[t] >= nv || md.indices[t + 1] >= nv || md.indices[t + 2] >= nv) continue;
            for (int k = 0; k < 3; ++k) {
                const u32 v = md.indices[t + k];
                if (remap[v] == UINT32_MAX) { remap[v] = static_cast<u32>(c.positions.size() / 3); c.positions.insert(c.positions.end(), &md.positions[v * 3], &md.positions[v * 3] + 3); }
                c.indices.push_back(remap[v]);
            }
        }
        if (simplify) simplifySurfaceMesh(c.positions, c.indices, surfaceCellFor(c.world));   // for walking on, not for looking at
        return c;
    }

    std::string partName(const Object& o, bool autoName, bool collider = false) const {
        return autoName ? std::string(kAutoPrefix) + (collider ? "collider · " : "surface · ") + o.label : o.label;
    }

    // Gives an object its surface for `mode`, in place of any it had (kept at its place in the list). No undo step:
    // callers take one for the whole batch.
    void makeSurface(const Object& o, int mode, bool autoName = false) {
        HomeWorld& w = scene->world;
        const std::vector<int> old = surfaceParts(o);
        bool hidden = false;
        for (int i : old) hidden |= w.colliders[i].hidden;
        const size_t at = old.empty() ? w.colliders.size() : static_cast<size_t>(old[0]);
        for (auto it = old.rbegin(); it != old.rend(); ++it) w.colliders.erase(w.colliders.begin() + *it);
        if (mode == kSurfNone) return;
        std::vector<WorldCollider> parts;
        std::vector<u32> all;
        for (size_t t = 0; t + 2 < scene->meshes[o.scene].indices.size(); t += 3) all.push_back(static_cast<u32>(t));
        const int role = mode == kSurfTrigger ? WorldCollider::Trigger : mode == kSurfObject ? WorldCollider::Object : WorldCollider::Solid;
        parts.push_back(surfacePart(o, all, role, mode == kSurfTrigger ? o.label : partName(o, autoName, mode == kSurfObject)));
        for (WorldCollider& c : parts) c.hidden = hidden;
        w.colliders.insert(w.colliders.begin() + static_cast<std::ptrdiff_t>(std::min(at, w.colliders.size())), parts.begin(), parts.end());
    }

    void setSurfaces(const std::vector<size_t>& objs, int mode) {
        if (!scene) return;
        pushWorldUndo();
        const int count = wKind >= 0 ? worldCount(wKind) : 0;
        for (size_t i : objs)
            if (mode == kSurfNone || canHaveCollision(objects[i])) makeSurface(objects[i], mode);
        if (wKind >= 0 && worldCount(wKind) != count) wKind = wIndex = -1;   // (surfaces made or removed: the selected index moved)
        worldReplaced();
    }

    // Every visible object that can be one (World > All Meshes).
    std::vector<size_t> surfaceCandidates() const {
        std::vector<size_t> v;
        for (size_t i = 0; i < objects.size(); ++i)
            if (!objects[i].hidden && canBeSurface(objects[i])) v.push_back(i);
        return v;
    }

    void followSurface(const Object& o) {
        if (!scene) return;
        for (int at : surfaceParts(o)) mul(o.pivot, o.offset, scene->world.colliders[at].world);
        if (const int f = drawnFloorIndex(o); f >= 0) mul(o.pivot, o.offset, scene->world.colliders[f].world);
    }

    // ── Draw Floor: a floor drawn on an object's faces, by hand (the brush) or all its flat faces at once. It's its own
    //    collider (Walkable, linked as "<object>#floor"): always floor, even on a table; the object still blocks. ──
    float floorBrush = 0.3f;                // the brush's radius (m)
    // Draw Floor's shapes: the round or the square brush (dragged: dabs), a rectangle (dragged corner to corner) or a
    // polygon (clicked corner by corner: a click on the first corner, Enter or a double-click closes it; Backspace
    // takes the last corner back, Esc drops it). Shift: it erases. The square and the rectangle line up with the
    // view, and with the world's axes when the view is within 8 degrees of them.
    enum class FloorShape { Round, Square, Rect, Polygon, kCount };
    FloorShape floorShape = FloorShape::Round;
    static const char* floorShapeName(FloorShape f) {
        return f == FloorShape::Square ? "Square" : f == FloorShape::Rect ? "Rectangle" : f == FloorShape::Polygon ? "Polygon" : "Round";
    }
    std::vector<std::array<float, 3>> shapeCorners;   // a rectangle's pressed corner / a polygon's corners so far
    ImVec2 toScreen(const float* p, const float* vp) const {   // a world point on the viewport (behind the camera: far off)
        float c[4];
        for (int k = 0; k < 4; ++k) c[k] = vp[k] * p[0] + vp[4 + k] * p[1] + vp[8 + k] * p[2] + vp[12 + k];
        if (c[3] < kNear) return ImVec2(-1e9f, -1e9f);
        return ImVec2(viewPos.x + (c[0] / c[3] * 0.5f + 0.5f) * viewSize.x, viewPos.y + (0.5f - c[1] / c[3] * 0.5f) * viewSize.y);
    }
    float shapeEnd[3] = {};                 // a rectangle's other corner (on the first one's level)
    bool shapeEndSet = false;
    float viewYaw() const {                 // the view's turn for the square and the rectangle (WalkStroke::yaw)
        float f[3];
        cam.forward(f);
        float y = std::atan2(-f[0], -f[2]);
        const float q = kPi * 0.5f, off = std::remainder(y, q);
        if (std::fabs(off) < 8.0f * kPi / 180) y -= off;
        return y;
    }
    // A rectangle from one corner to the opposite one, turned by yaw (WalkStroke's frame: local x = (cos, -sin))
    static WalkStroke rectStroke(const float* a, const float* b, float yaw) {
        WalkStroke k;
        k.shape = WalkStroke::Rect;
        std::copy_n(a, 3, k.pos);
        k.yaw = yaw;
        const float c = std::cos(yaw), sn = std::sin(yaw);
        auto local = [&](const float* q, float& lx, float& lz) { lx = q[0] * c - q[2] * sn; lz = q[0] * sn + q[2] * c; };
        float ax, az, bx, bz;
        local(a, ax, az); local(b, bx, bz);
        const float mx = (ax + bx) * 0.5f, mz = (az + bz) * 0.5f;
        k.centre[0] = mx * c + mz * sn; k.centre[1] = -mx * sn + mz * c;
        k.half[0] = std::fabs(bx - ax) * 0.5f; k.half[1] = std::fabs(bz - az) * 0.5f;
        return k;
    }
    // A stroke's outline, flat at its level (a round one: 32 points round it)
    static std::vector<std::array<float, 3>> strokeOutline(const WalkStroke& k) {
        std::vector<std::array<float, 3>> o;
        const float y = k.pos[1] + 0.01f;
        if (k.shape == WalkStroke::Polygon) {
            for (size_t i = 0; i + 1 < k.outline.size(); i += 2) o.push_back({k.outline[i], y, k.outline[i + 1]});
        } else if (k.shape == WalkStroke::Square || k.shape == WalkStroke::Rect) {
            const float cx = k.shape == WalkStroke::Rect ? k.centre[0] : k.pos[0], cz = k.shape == WalkStroke::Rect ? k.centre[1] : k.pos[2];
            const float hx = k.shape == WalkStroke::Rect ? k.half[0] : k.radius, hz = k.shape == WalkStroke::Rect ? k.half[1] : k.radius;
            const float c = std::cos(k.yaw), sn = std::sin(k.yaw);
            static const float corner[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
            for (const auto& q : corner) { const float lx = q[0] * hx, lz = q[1] * hz; o.push_back({cx + lx * c + lz * sn, y, cz - lx * sn + lz * c}); }
        } else {
            for (int i = 0; i < 32; ++i) { const float a = i * 2 * kPi / 32; o.push_back({k.pos[0] + k.radius * std::cos(a), y, k.pos[2] + k.radius * std::sin(a)}); }
        }
        return o;
    }
    bool painting = false;                  // a stroke is going (one undo step)
    bool brushShown = false;
    float brushAt[3] = {};
    int drawnFloorIndex(const Object& o) const {
        if (!scene) return -1;
        const std::string key = objectKey(o) + "#floor";
        for (size_t i = 0; i < scene->world.colliders.size(); ++i) if (scene->world.colliders[i].mesh == key) return static_cast<int>(i);
        return -1;
    }
    // Which of the object's triangles its drawn floor has (matched by their centres in the object's own frame).
    std::vector<char> drawnFloorTris(const Object& o) const {
        const MeshData& md = scene->meshes[o.scene];
        std::vector<char> on(md.indices.size() / 3, 0);
        const int f = drawnFloorIndex(o);
        if (f < 0) return on;
        auto key = [](const float* a, const float* b, const float* c) {
            uint64_t k = 1469598103934665603ull;
            for (int i = 0; i < 3; ++i) { k ^= static_cast<uint64_t>(std::llround((a[i] + b[i] + c[i]) / 3 * 10000.0)); k *= 1099511628211ull; }
            return k;
        };
        std::unordered_map<uint64_t, size_t> of;
        const size_t nv = md.positions.size() / 3;
        for (size_t t = 0; t + 2 < md.indices.size(); t += 3) {
            if (md.indices[t] >= nv || md.indices[t + 1] >= nv || md.indices[t + 2] >= nv) continue;
            of.emplace(key(&md.positions[md.indices[t] * 3], &md.positions[md.indices[t + 1] * 3], &md.positions[md.indices[t + 2] * 3]), t / 3);
        }
        const WorldCollider& c = scene->world.colliders[f];
        const size_t cv = c.positions.size() / 3;
        for (size_t t = 0; t + 2 < c.indices.size(); t += 3) {
            if (c.indices[t] >= cv || c.indices[t + 1] >= cv || c.indices[t + 2] >= cv) continue;
            auto it = of.find(key(&c.positions[c.indices[t] * 3], &c.positions[c.indices[t + 1] * 3], &c.positions[c.indices[t + 2] * 3]));
            if (it != of.end()) on[it->second] = 1;
        }
        return on;
    }
    void writeDrawnFloor(const Object& o, const std::vector<char>& on) {
        auto& cs = scene->world.colliders;
        std::vector<u32> tris;
        for (size_t t = 0; t < on.size(); ++t) if (on[t]) tris.push_back(static_cast<u32>(t * 3));
        const int f = drawnFloorIndex(o);
        if (tris.empty()) { if (f >= 0) cs.erase(cs.begin() + f); }
        else {
            WorldCollider c = surfacePart(o, tris, WorldCollider::Walkable, o.label + " \u00b7 drawn floor", false);
            c.mesh = objectKey(o) + "#floor";
            if (f >= 0) { c.hidden = cs[f].hidden; cs[f] = std::move(c); } else cs.push_back(std::move(c));
        }
        walkPending = true;
        dirty = worldEdited = true;
    }
    // The brush on the walkable area itself: a dab where it touches any surface, painting floor onto it or (erase)
    // taking floor off it, whatever the bake would say there (HomeWorld::walkPaint; src/walkgrid.h applies them). A
    // drag lays dabs a fraction of the brush apart; the area re-bakes a moment after the mouse rests.
    size_t strokeFrom = 0;                  // the dabs of the stroke going (drawn until the area has caught up)
    // What the Draw tool draws: floor (the brush), a wall along the line dragged, or seats (a click: one; a line
    // dragged along a sofa or a bench: a row of them, facing the view's side of it).
    enum class DrawWhat { Floor, Wall, Seat };
    DrawWhat drawWhat = DrawWhat::Floor;
    float drawnWallHeight = 2.5f;           // (m)
    static constexpr float kSeatSpacing = 0.6f;   // a drawn row's seats apart (m): about one person
    // Draw Seats: pressed where the seat goes, dragged the way it faces (a click: it faces you); Ctrl+drag: a row
    static constexpr float kSeatAimMin = 0.15f;   // a drag shorter than this is a click (m)
    bool seatRow = false, seatAimed = false;
    float seatAim[3] = {};                  // where the drag is, on the seat's level
    std::vector<std::array<float, 3>> strokePath;   // a wall / seat stroke's points on the surfaces, so far
    bool drawing() const { return tool == Tool::DrawFloor; }   // the Draw mode: nothing moves in it (Arrange mode moves)
    static const char* drawWhatName(DrawWhat d) { return d == DrawWhat::Wall ? "Draw Wall" : d == DrawWhat::Seat ? "Draw Seats" : "Draw Floor"; }
    bool seatAiming() const { return tool == Tool::DrawFloor && drawWhat == DrawWhat::Seat && painting && !seatRow && !strokePath.empty(); }
    void extendStroke(const float* at) {
        if (!strokePath.empty()) {
            const auto& b = strokePath.back();
            if (std::hypot(b[0] - at[0], b[2] - at[2]) < 0.05f) return;
        }
        strokePath.push_back({at[0], at[1], at[2]});
    }
    // The line dragged, its corners kept and its wobble dropped (Douglas-Peucker, 10 cm).
    static std::vector<std::array<float, 3>> simplifyPath(const std::vector<std::array<float, 3>>& in, float tol = 0.1f) {
        if (in.size() < 3) return in;
        std::vector<char> keep(in.size(), 0);
        keep.front() = keep.back() = 1;
        std::vector<std::pair<size_t, size_t>> todo{{0, in.size() - 1}};
        while (!todo.empty()) {
            const auto [a, b] = todo.back();
            todo.pop_back();
            const float dx = in[b][0] - in[a][0], dz = in[b][2] - in[a][2], L = std::hypot(dx, dz);
            float worst = -1;
            size_t at = a;
            for (size_t i = a + 1; i < b; ++i) {
                const float px = in[i][0] - in[a][0], pz = in[i][2] - in[a][2];
                const float d = L > 1e-5f ? std::fabs(px * dz - pz * dx) / L : std::hypot(px, pz);
                if (d > worst) { worst = d; at = i; }
            }
            if (worst > tol) { keep[at] = 1; todo.push_back({a, at}); todo.push_back({at, b}); }
        }
        std::vector<std::array<float, 3>> out;
        for (size_t i = 0; i < in.size(); ++i) if (keep[i]) out.push_back(in[i]);
        return out;
    }
    // The runs a wall stroke means: its corners kept and its wobble dropped (simplifyPath), a run within 4 degrees of a
    // multiple of 45 made exactly that, and each end that stops on open floor carried on to the solid thing it was
    // drawn up to (a wall, a rail, a sofa: up to half a metre on), so there's no gap to slip through.
    std::vector<std::array<float, 3>> wallRuns(const std::vector<std::array<float, 3>>& stroke) const {
        std::vector<std::array<float, 3>> path = simplifyPath(stroke);
        if (path.size() < 2) return path;
        for (size_t i = 1; i < path.size(); ++i) {
            const float dx = path[i][0] - path[i - 1][0], dz = path[i][2] - path[i - 1][2], L = std::hypot(dx, dz);
            if (L < 0.05f) continue;
            const float a = std::atan2(dz, dx), step = kPi / 4, snapped = std::round(a / step) * step;
            if (std::fabs(a - snapped) > 4 * kPi / 180) continue;
            const float mx = path[i - 1][0] + std::cos(snapped) * L - path[i][0], mz = path[i - 1][2] + std::sin(snapped) * L - path[i][2];
            for (size_t j = i; j < path.size(); ++j) { path[j][0] += mx; path[j][2] += mz; }   // (the rest of the line comes along)
        }
        if (const WalkGrid* g = walkShown.get()) {
            auto reach = [&](std::array<float, 3>& end, const std::array<float, 3>& from) {
                const float dx = end[0] - from[0], dz = end[2] - from[2], L = std::hypot(dx, dz);
                if (L < 0.05f) return;
                const float ux = dx / L, uz = dz / L;
                float h;
                if (!g->floorAt(end[0], end[2], end[1] + 0.3f, 0.4f, 1.0f, h) || g->field(end[0], end[2], h) < 0) return;   // (it ends at something already)
                for (float d = 0.05f; d <= 0.5f; d += 0.05f)
                    if (g->field(end[0] + ux * d, end[2] + uz * d, h) < 0) {   // the area's edge: the thing is a body's width on
                        end[0] += ux * (d + 0.15f);
                        end[2] += uz * (d + 0.15f);
                        return;
                    }
            };
            reach(path.front(), path[1]);
            reach(path.back(), path[path.size() - 2]);
        }
        return path;
    }
    // A wall along the stroke: an invisible wall (World > Add > Invisible Wall's kind) per straight run (wallRuns),
    // standing on the floor under it, a little longer than the run so the corners close. Returns how many.
    int commitDrawnWall() {
        const std::vector<std::array<float, 3>> path = wallRuns(strokePath);
        if (path.size() < 2) return 0;
        HomeWorld& w = scene->world;
        int n = 1, made = 0;
        for (const WorldCollider& o : w.colliders) n += isInvisibleWall(o);
        constexpr float kThick = 0.05f;   // half
        for (size_t i = 0; i + 1 < path.size(); ++i) {
            const auto& a = path[i];
            const auto& b = path[i + 1];
            const float dx = b[0] - a[0], dz = b[2] - a[2], L = std::hypot(dx, dz);
            if (L < 0.05f) continue;
            const float ux = dx / L, uz = dz / L;
            float base = std::min(a[1], b[1]);
            if (const WalkGrid* g = walkShown.get())               // the floor under it, along its length
                for (float t = 0; t <= 1.0f; t += 0.25f) {
                    float h;
                    if (g->floorAt(a[0] + dx * t, a[2] + dz * t, a[1] + (b[1] - a[1]) * t + 0.3f, 0.4f, 1.0f, h)) base = std::min(base, h);
                }
            base -= 0.05f;                                          // (into the floor a bit: no gap under it)
            WorldCollider c;
            c.name = "Drawn wall " + std::to_string(n++);
            c.kind = WorldCollider::Box;
            c.role = WorldCollider::Object;
            c.placed = true;
            c.half[0] = L * 0.5f + kThick; c.half[1] = (drawnWallHeight + 0.05f) * 0.5f; c.half[2] = kThick;
            const float m[16] = {ux, 0, uz, 0,  0, 1, 0, 0,  -uz, 0, ux, 0,  (a[0] + b[0]) * 0.5f, base + c.half[1], (a[2] + b[2]) * 0.5f, 1};
            std::copy_n(m, 16, c.world);
            w.colliders.push_back(c);
            ++made;
        }
        if (made) { wKind = kCollider; wIndex = static_cast<int>(w.colliders.size()) - 1; selected = -1; walkPending = true; }
        return made;
    }
    // Seats exactly where they're drawn: one where it was pressed, facing the way it was dragged (a click: facing the
    // camera); a row (seatRow), one every kSeatSpacing along the line facing the camera's side of it. Each stands up
    // somewhere walkable round it. Returns how many.
    int commitDrawnSeats() {
        if (strokePath.empty()) return 0;
        float fwd[3];
        cam.forward(fwd);
        HomeWorld& w = scene->world;
        std::vector<std::array<float, 4>> put;   // x, y, z, yaw
        auto yawFacing = [](float fx, float fz) { return std::atan2(-fx, -fz); };   // (yaw 0 faces -Z)
        double len = 0;
        for (size_t i = 1; i < strokePath.size(); ++i) len += std::hypot(strokePath[i][0] - strokePath[i - 1][0], strokePath[i][2] - strokePath[i - 1][2]);
        if (!seatRow || len < kSeatSpacing * 0.5) {
            const auto& p = strokePath.front();
            const float ax = seatAim[0] - p[0], az = seatAim[2] - p[2];
            const bool aimed = !seatRow && seatAimed && std::hypot(ax, az) >= kSeatAimMin;
            put.push_back({p[0], p[1], p[2], aimed ? yawFacing(ax, az) : yawFacing(-fwd[0], -fwd[2])});
        } else {
            const int count = std::max(1, static_cast<int>(std::floor(len / kSeatSpacing + 0.5)));
            const double gap = len / count;
            double want = gap * 0.5, walked = 0;
            for (size_t i = 1; i < strokePath.size() && static_cast<int>(put.size()) < count; ++i) {
                const auto& a = strokePath[i - 1];
                const auto& b = strokePath[i];
                const float dx = b[0] - a[0], dz = b[2] - a[2], L = std::hypot(dx, dz);
                if (L < 1e-5f) continue;
                while (want <= walked + L && static_cast<int>(put.size()) < count) {
                    const float t = static_cast<float>((want - walked) / L);
                    // across the line, the way towards the camera
                    float nx = -dz / L, nz = dx / L;
                    if (nx * -fwd[0] + nz * -fwd[2] < 0) { nx = -nx; nz = -nz; }
                    put.push_back({a[0] + dx * t, a[1] + (b[1] - a[1]) * t, a[2] + dz * t, yawFacing(nx, nz)});
                    want += gap;
                }
                walked += L;
            }
        }
        for (const auto& q : put) {
            WorldPoint p;
            p.name = "Seat " + std::to_string(w.seats.size() + 1);
            p.pos[0] = q[0]; p.pos[1] = q[1]; p.pos[2] = q[2];
            p.yaw = q[3];
            p.exit[2] = -0.5f;
            autoStandUp(p);
            w.seats.push_back(p);
        }
        if (!put.empty()) { wKind = kSeat; wIndex = worldCount(kSeat) - 1; selected = -1; walkPending = true; dirty = worldEdited = true; updateTitle(); }
        return static_cast<int>(put.size());
    }
    bool paintDab(const float* at, float radius, bool erase, bool square = false) {
        std::vector<WalkStroke>& p = scene->world.walkPaint;
        const int shape = square ? WalkStroke::Square : WalkStroke::Round;
        const float yaw = square ? viewYaw() : 0.0f;
        if (p.size() > strokeFrom) {
            const WalkStroke& last = p.back();
            const float d = std::hypot(last.pos[0] - at[0], last.pos[2] - at[2]);
            if (last.erase == erase && last.shape == shape && std::fabs(last.yaw - yaw) < 1e-4f && std::fabs(last.radius - radius) < 1e-4f && d < radius * 0.3f &&
                std::fabs(last.pos[1] - at[1]) < 0.1f) return false;
        }
        WalkStroke k;
        std::copy_n(at, 3, k.pos);
        k.radius = radius;
        k.erase = erase;
        k.shape = shape;
        k.yaw = yaw;
        p.push_back(k);
        walkPending = true;
        dirty = worldEdited = true;
        return true;
    }
    // A rectangle or a polygon drawn: one stroke, one undo step (pushed by the caller). False: too small to be one.
    bool addShape(WalkStroke k, bool erase) {
        k.erase = erase;
        if (!k.valid() || (k.shape == WalkStroke::Rect && (k.half[0] < 0.05f || k.half[1] < 0.05f))) return false;
        if (k.shape == WalkStroke::Polygon) {
            double area = 0;
            const size_t n = k.outline.size() / 2;
            for (size_t i = 0, j = n - 1; i < n; j = i++) area += k.outline[j * 2] * k.outline[i * 2 + 1] - k.outline[i * 2] * k.outline[j * 2 + 1];
            if (std::fabs(area) * 0.5 < 0.01) return false;
        }
        scene->world.walkPaint.push_back(std::move(k));
        walkPending = true;
        dirty = worldEdited = true;
        updateTitle();
        return true;
    }
    bool closePolygon(bool erase) {
        if (shapeCorners.size() < 3) return false;
        WalkStroke k;
        k.shape = WalkStroke::Polygon;
        std::copy_n(shapeCorners.front().data(), 3, k.pos);
        for (const auto& c : shapeCorners) { k.outline.push_back(c[0]); k.outline.push_back(c[2]); }
        pushWorldUndo();
        strokeFrom = scene->world.walkPaint.size();
        const bool made = addShape(std::move(k), erase);
        if (!made && !undo.empty()) undo.pop_back();
        shapeCorners.clear();
        return made;
    }
    // World > Delete Navmesh (the walkable area and the navmesh are one): its pieces, what Auto-generate made (its
    // colliders, spawn, seats and hotspots), the painted floor and the saved area go, and the settings are Standard
    // again. Nothing is walkable then, and nothing makes it again by itself (HomeWorld::walkNone): Auto-generate or Add
    // Navmesh does. What you placed or drew yourself (walls, seats, spawns, floors) and the objects' own Collision
    // settings stay. One undo step.
    void resetWalk() {
        if (!scene) return;
        pushWorldUndo();
        HomeWorld& w = scene->world;
        int removed = 0;
        auto drop = [&](auto& v, auto pred) {
            const size_t n = v.size();
            v.erase(std::remove_if(v.begin(), v.end(), pred), v.end());
            removed += static_cast<int>(n - v.size());
        };
        meshEdit.end();
        wAlso.clear();
        drop(w.colliders, [](const WorldCollider& c) { return isAuto(c.name) || c.role == WorldCollider::Navmesh; });
        drop(w.spawns, [](const WorldPoint& q) { return q.name == "Auto spawn"; });
        drop(w.seats, [](const WorldPoint& q) { return isAuto(q.name); });
        drop(w.hotspots, [](const WorldPoint& q) { return isAuto(q.name); });
        const bool painted = !w.walkPaint.empty();
        w.walkPaint.clear();
        strokeFrom = 0;
        w.walkGrid.clear();
        w.walkGridCache.reset();
        w.walkNone = true;
        walkEdit = WalkParams{};
        walkAreaPicked = false;
        walkSaveNext = false;
        wKind = wIndex = -1;
        worldReplaced();
        walkPending = true;
        walkChanged = std::chrono::steady_clock::now();
        note("Navmesh deleted" + std::string(removed ? ": " + std::to_string(removed) + " piece" + (removed == 1 ? "" : "s") + " and auto-generated item" + (removed == 1 ? "" : "s") + " removed" : "") +
             (painted ? ", painted floor cleared" : "") + ". Nothing is walkable until you Auto-generate it or Add Navmesh. Ctrl+Z puts it back.");
    }
    // ── Navmeshes (WorldCollider::Navmesh, src/navmesh.h): the walkable area as meshes you edit ──
    // World > Make Navmesh from Walkable Area: the area as it is now, a navmesh for each area walkable apart, in place of
    // the navmeshes there. One undo step.
    void makeNavmesh() {
        if (!scene || !walkShown) { note("The navmesh isn't ready yet"); return; }
        const std::vector<NavmeshPiece> pieces = navmeshFromWalkGrid(*walkShown);
        if (pieces.empty()) { note("There's no navmesh to edit: Auto-generate it or Add Navmesh"); return; }
        pushWorldUndo();
        meshEdit.end();
        wAlso.clear();
        std::vector<WorldCollider>& cs = scene->world.colliders;
        cs.erase(std::remove_if(cs.begin(), cs.end(), [](const WorldCollider& c) { return c.role == WorldCollider::Navmesh; }), cs.end());
        const int first = static_cast<int>(cs.size());
        size_t tris = 0;
        for (size_t i = 0; i < pieces.size(); ++i) {
            WorldCollider c;
            c.name = "Navmesh " + std::to_string(i + 1);
            c.kind = WorldCollider::Mesh;
            c.role = WorldCollider::Navmesh;
            c.positions = pieces[i].pos;
            c.indices = pieces[i].idx;
            tris += c.indices.size() / 3;
            cs.push_back(std::move(c));
        }
        selected = splatSel = -1;
        wKind = kCollider;
        wIndex = first;
        showWorld = true;
        showCat[kShowWalkArea] = true;
        worldReplaced();
        walkSettingsChanged();
        note("Made " + std::to_string(pieces.size()) + " navmesh" + (pieces.size() == 1 ? "" : "es") + " (" + std::to_string(tris) +
             " triangles): the home is walked on them now. Tab edits the selected one's corners; Ctrl+Z takes them back.");
    }
    // Edit Navmesh: straight into edit mode on it. Not in pieces yet: made into pieces first (one per area you can walk
    // apart, from Meta's navmesh where the home has one); in pieces: the selected one, else the biggest.
    void editNavmesh() {
        if (!scene) return;
        if (scene->world.walkNone && !scene->world.hasNavmesh()) { note("There's no navmesh: Auto-generate it, Use Meta's Navmesh or Add Navmesh first"); return; }
        if (!scene->world.hasNavmesh()) {
            makeNavmesh();
            if (!scene->world.hasNavmesh()) return;
        }
        const auto& cs = scene->world.colliders;
        const bool onPiece = wKind == kCollider && wIndex >= 0 && wIndex < static_cast<int>(cs.size()) && cs[wIndex].role == WorldCollider::Navmesh;
        if (!onPiece) {
            int best = -1;
            for (size_t i = 0; i < cs.size(); ++i)
                if (cs[i].role == WorldCollider::Navmesh && (best < 0 || cs[i].indices.size() > cs[best].indices.size())) best = static_cast<int>(i);
            if (best < 0) return;
            selected = splatSel = -1;
            walkAreaPicked = false;
            wAlso.clear();
            wKind = kCollider;
            wIndex = best;
        }
        if (!meshEdit.active()) toggleMeshEdit();
        if (meshEdit.active()) note("Editing the navmesh: click corners (Shift: more, drag: a box), move them with the gizmo; X deletes, E extrudes, F fills. Tab when done.");
    }
    // Use Meta's Navmesh: back to the navmesh the home's makers shipped (its own navmesh meshes, else its collision:
    // Meta's floor), in place of Studio's: its pieces, what Auto-generate made, the painted floor and the saved area go,
    // and Meta's floor is used again. One undo step.
    void useMetaNavmesh() {
        if (!scene) return;
        if (!hasMetaNavmesh(*scene, scene->world)) { note("This home has no navmesh of Meta's (no navmesh mesh, no collision): its navmesh is worked out from its meshes"); return; }
        pushWorldUndo();
        meshEdit.end();
        wAlso.clear();
        HomeWorld& w = scene->world;
        w.colliders.erase(std::remove_if(w.colliders.begin(), w.colliders.end(), [](const WorldCollider& c) { return isAuto(c.name) || c.role == WorldCollider::Navmesh; }), w.colliders.end());
        w.spawns.erase(std::remove_if(w.spawns.begin(), w.spawns.end(), [](const WorldPoint& q) { return q.name == "Auto spawn"; }), w.spawns.end());
        auto autoPoint = [](const WorldPoint& q) { return isAuto(q.name); };
        w.seats.erase(std::remove_if(w.seats.begin(), w.seats.end(), autoPoint), w.seats.end());
        w.hotspots.erase(std::remove_if(w.hotspots.begin(), w.hotspots.end(), autoPoint), w.hotspots.end());
        w.walkPaint.clear();
        strokeFrom = 0;
        w.walkGrid.clear();
        w.walkGridCache.reset();
        w.walkNone = false;
        w.useHomeCollision = true;
        walkEdit = WalkParams{};
        walkSaveNext = false;
        wKind = wIndex = -1;
        worldReplaced();
        walkPending = true;
        walkChanged = std::chrono::steady_clock::now();
        note("Back to Meta's navmesh. Ctrl+Z puts yours back.");
    }
    // ── Draw Navmesh: a piece drawn corner by corner on the floor (each where it's clicked, at its height) ──
    bool navDrawing = false;
    std::vector<std::array<float, 3>> navPoints;
    void startNavDraw() {
        if (!scene) return;
        meshEdit.end();
        if (tool == Tool::DrawFloor) tool = Tool::Move;
        navDrawing = true;
        navPoints.clear();
        showWorld = true;
        showCat[kShowWalkArea] = true;
        showInspectorTab(InspectorTab::Navmesh);
    }
    void stopNavDraw() { navDrawing = false; navPoints.clear(); }
    // The navmesh kept whole when a piece is added to one that isn't in pieces yet (worked out, or Meta's): made into
    // pieces first, so the new piece adds to it rather than standing for all of it.
    void navmeshIntoPieces() {
        if (scene && !scene->world.hasNavmesh() && !scene->world.walkNone && walkShown && walkShown->any()) makeNavmesh();
    }
    void finishNavDraw() {
        if (!scene || navPoints.size() < 3) return;
        std::vector<float> pos;
        std::vector<uint32_t> idx;
        if (!navmeshFromPolygon(navPoints, pos, idx)) { note("That shape crosses itself: take the last points back (Backspace) and go round"); return; }
        for (size_t v = 1; v < pos.size(); v += 3) pos[v] += 0.01f;   // (a centimetre over what it was drawn on)
        navmeshIntoPieces();
        pushWorldUndo();
        WorldCollider c;
        int n = 1;
        for (const WorldCollider& o : scene->world.colliders) n += o.role == WorldCollider::Navmesh;
        c.name = "Navmesh " + std::to_string(n);
        c.kind = WorldCollider::Mesh;
        c.role = WorldCollider::Navmesh;
        c.positions = std::move(pos);
        c.indices = std::move(idx);
        scene->world.colliders.push_back(std::move(c));
        selected = splatSel = -1;
        walkAreaPicked = false;
        wAlso.clear();
        wKind = kCollider;
        wIndex = static_cast<int>(scene->world.colliders.size()) - 1;
        navPoints.clear();
        worldReplaced();
        walkSettingsChanged();
        note("Navmesh piece made. Draw another, Esc to stop; Tab edits its corners.");
    }
    // One frame in the view while drawing: the points so far, the line on to the pointer, a click adds or closes.
    void navDrawFrame(ImDrawList* dl, const float* viewProj, bool hovered) {
        ImGuiIO& io = ImGui::GetIO();
        float at[3];
        const bool on = hovered && !io.KeyAlt && pickSurface(io.MousePos.x, io.MousePos.y, at, true);
        const ImU32 c = col(kRoleColors[WorldCollider::Navmesh]), fill = col(kRoleColors[WorldCollider::Navmesh], 0.18f);
        std::vector<ImVec2> s;
        for (const auto& p : navPoints) s.push_back(toScreen(p.data(), viewProj));
        if (s.size() >= 3) dl->AddConvexPolyFilled(s.data(), static_cast<int>(s.size()), fill);   // (a rough fill: the made piece is exact)
        for (size_t i = 0; i + 1 < s.size(); ++i) dl->AddLine(s[i], s[i + 1], c, 2.5f * scale);
        bool overFirst = false;
        if (!s.empty()) overFirst = s.size() >= 3 && std::hypot(io.MousePos.x - s[0].x, io.MousePos.y - s[0].y) < 12 * scale;
        if (on && !s.empty()) {
            const ImVec2 m = toScreen(at, viewProj);
            dl->AddLine(s.back(), overFirst ? s[0] : m, col(kRoleColors[WorldCollider::Navmesh], 0.7f), 1.5f * scale);
            if (s.size() >= 2 && !overFirst) dl->AddLine(m, s[0], col(kRoleColors[WorldCollider::Navmesh], 0.3f), 1.0f * scale);
        }
        for (size_t i = 0; i < s.size(); ++i) {
            const float r = (i == 0 && overFirst ? 7.0f : 4.5f) * scale;
            dl->AddRectFilled(ImVec2(s[i].x - r, s[i].y - r), ImVec2(s[i].x + r, s[i].y + r), i == 0 ? c : col(0x111111));
            dl->AddRect(ImVec2(s[i].x - r, s[i].y - r), ImVec2(s[i].x + r, s[i].y + r), c);
        }
        if (on) { const ImVec2 m = toScreen(at, viewProj); dl->AddCircle(m, 5 * scale, c, 12, 2 * scale); }
        if (hovered && !io.KeyAlt && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            if (overFirst || (navPoints.size() >= 3 && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))) finishNavDraw();
            else if (on) navPoints.push_back({at[0], at[1], at[2]});
        }
        const char* t = navPoints.empty() ? "Draw Navmesh \u00b7 click on the floor for the first corner \u00b7 Esc stops"
                                          : "Draw Navmesh \u00b7 click the next corner \u00b7 the first one (or Enter) closes it \u00b7 Backspace: back one \u00b7 Esc stops";
        const ImVec2 ts = ImGui::CalcTextSize(t);
        const ImVec2 hp(viewPos.x + (viewSize.x - ts.x) * 0.5f, viewPos.y + 10 * scale);
        dl->AddRectFilled(ImVec2(hp.x - 10 * scale, hp.y - 5 * scale), ImVec2(hp.x + ts.x + 10 * scale, hp.y + ts.y + 5 * scale), col(kBar, 0.9f), 4 * scale);
        dl->AddText(hp, c, t);
    }

    // World > Add Navmesh: a 2 m square of it on the floor under the view's pivot, selected, ready to edit.
    void addNavmesh() {
        if (!scene) return;
        navmeshIntoPieces();
        pushWorldUndo();
        meshEdit.end();
        wAlso.clear();
        const float x = cam.pivot[0], z = cam.pivot[2];
        float y = cam.pivot[1] - 1.6f;
        { float f; if (floorUnder(x, z, cam.pivot[1], f)) y = f; }
        WorldCollider c;
        int n = 1;
        for (const WorldCollider& o : scene->world.colliders) n += o.role == WorldCollider::Navmesh;
        c.name = "Navmesh " + std::to_string(n);
        c.kind = WorldCollider::Mesh;
        c.role = WorldCollider::Navmesh;
        c.positions = {x - 1, y + 0.01f, z - 1, x + 1, y + 0.01f, z - 1, x + 1, y + 0.01f, z + 1, x - 1, y + 0.01f, z + 1};
        c.indices = {0, 2, 1, 0, 3, 2};   // (facing up)
        scene->world.colliders.push_back(std::move(c));
        selected = splatSel = -1;
        wKind = kCollider;
        wIndex = static_cast<int>(scene->world.colliders.size()) - 1;
        showWorld = true;
        showCat[kShowWalkArea] = true;
        worldReplaced();
        walkSettingsChanged();
        note(std::string(scene->world.hasNavmesh() && n > 1 ? "" : "The home is walked on its navmeshes now. ") + "Tab edits its corners: E extrudes an edge, F fills a face.");
    }

    // ── Edit mode (Tab): a mesh collider's corners (studio/mesh_edit.h) ──
    MeshEditor meshEdit;
    void toggleMeshEdit() {
        if (meshEdit.active()) { meshEdit.end(); return; }
        if (!scene || wKind != kCollider || wIndex < 0 || wIndex >= worldCount(kCollider)) { note("Select a navmesh or a mesh surface to edit its corners"); return; }
        const WorldCollider& c = scene->world.colliders[wIndex];
        if (c.kind != WorldCollider::Mesh) { note("A box, ball or capsule: Convert to Mesh (Properties › Data) to edit its corners"); return; }
        wAlso.clear();
        meshEdit.begin(wIndex, c);
        showWorld = true;
        showCat[worldCat(kCollider, wIndex)] = true;
        if (tool == Tool::DrawFloor) tool = Tool::Move;
    }
    // Edit mode ends when what it edits isn't selected, isn't a mesh, or went (an undo, a delete).
    void keepMeshEdit() {
        if (!meshEdit.active()) return;
        if (!scene || wKind != kCollider || wIndex != meshEdit.collider() || wIndex >= worldCount(kCollider) ||
            scene->world.colliders[wIndex].kind != WorldCollider::Mesh || drawing() || walking)
            meshEdit.end();
    }
    void meshEdited() {
        dirty = worldEdited = true;
        scene->world.origin = "studio";
        updateTitle();
        walkPending = true;
        walkChanged = std::chrono::steady_clock::now();
        if (walkSaved() || scene->world.hasNavmesh()) walkSaveNext = true;
    }
    // Edit mode's keys (instead of the editor's while it's on).
    void meshEditKeys(bool alt) {
        WorldCollider& c = scene->world.colliders[meshEdit.collider()];
        auto op = [&](bool ready, auto&& fn) { if (!ready) return; pushWorldUndo(); if (fn()) meshEdited(); else if (!undo.empty()) undo.pop_back(); };
        const size_t sel = meshEdit.selectedCount();
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) { meshEdit.end(); return; }
        if (ImGui::IsKeyPressed(ImGuiKey_A, false)) { if (alt) meshEdit.selectAll(false); else meshEdit.toggleAll(); }
        if (ImGui::IsKeyPressed(ImGuiKey_L, false)) meshEdit.selectLinked(c);
        if (ImGui::IsKeyPressed(ImGuiKey_X, false) || ImGui::IsKeyPressed(ImGuiKey_Delete, false)) op(sel > 0, [&] { return meshEdit.deleteSelected(c); });
        if (ImGui::IsKeyPressed(ImGuiKey_F, false)) op(sel >= 3, [&] { return meshEdit.fill(c); });
        if (ImGui::IsKeyPressed(ImGuiKey_E, false)) op(sel > 0, [&] { return meshEdit.extrude(c); });
        if (ImGui::IsKeyPressed(ImGuiKey_M, false)) op(sel >= 2, [&] { return meshEdit.merge(c); });
        if (ImGui::IsKeyPressed(ImGuiKey_G, false)) tool = Tool::Move;
        if (ImGui::IsKeyPressed(ImGuiKey_R, false)) tool = Tool::Rotate;
        if (ImGui::IsKeyPressed(ImGuiKey_S, false)) tool = Tool::Scale;
        if (ImGui::IsKeyPressed(ImGuiKey_W, false)) showWorld = !showWorld;
        if (c.indices.empty()) {   // (every face deleted: the collider goes)
            meshEdit.end();
            deleteWorld();
        }
    }
    // A box, ball or capsule made a mesh (Data > Convert to Mesh), so its corners can be edited.
    void convertToMesh(WorldCollider& c) {
        pushWorldUndo();
        std::vector<float> pos;
        std::vector<uint32_t> idx;
        walkShapeMesh(c, pos, idx);   // (in the world)
        c.kind = WorldCollider::Mesh;
        c.positions = std::move(pos);
        c.indices = std::move(idx);
        c.boxes.clear();
        c.placed = false;
        identity(c.world);
        meshEdited();
    }
    // Tool > Edit Mesh: edit mode's operations on the selected corners (each one undo step; the keys do the same).
    void editMeshPanel(WorldCollider& c) {
        if (!section("EDIT MESH")) return;
        const size_t sel = meshEdit.selectedCount();
        fieldLabel("Selected");
        ImGui::Text("%zu of %zu corners", sel, meshEdit.cornerCount());
        tip("Click a corner to select it, Shift+click for more, drag a box round several. Move, turn or scale them with the\n"
            "gizmo (G, R, S). Alt+drag orbits. Esc or Tab when done.");
        auto op = [&](const char* label, const char* tipText, bool ready, auto&& fn) {
            if (rowButton(label, tipText, ready)) { pushWorldUndo(); if (fn()) meshEdited(); else if (!undo.empty()) undo.pop_back(); }
        };
        buttonRow(3);
        if (rowButton("All (A)", "Select every corner, or none")) meshEdit.toggleAll();
        if (rowButton("Linked (L)", "Select every corner joined to the selected ones")) meshEdit.selectLinked(c);
        op("Delete (X)", "The selected corners go, and every face on one of them", sel > 0, [&] { return meshEdit.deleteSelected(c); });
        buttonRow(3);
        op("Fill (F)", "A face across the selected corners (three or more)", sel >= 3, [&] { return meshEdit.fill(c); });
        op("Extrude (E)", "New faces out of the selected corners' open edges: move them with the gizmo", sel > 0, [&] { return meshEdit.extrude(c); });
        op("Merge (M)", "The selected corners made one, at their middle", sel >= 2, [&] { return meshEdit.merge(c); });
    }
    void drawMeshEditHint(ImDrawList* dl) {
        const char* t = "Edit mode \u00b7 click corners (Shift: more, drag: a box) \u00b7 G R S gizmo \u00b7 X delete \u00b7 F fill \u00b7 E extrude \u00b7 M merge \u00b7 L joined \u00b7 A all \u00b7 Tab done";
        const ImVec2 ts = ImGui::CalcTextSize(t);
        const ImVec2 at(viewPos.x + (viewSize.x - ts.x) * 0.5f, viewPos.y + 10 * scale);
        dl->AddRectFilled(ImVec2(at.x - 10 * scale, at.y - 5 * scale), ImVec2(at.x + ts.x + 10 * scale, at.y + ts.y + 5 * scale), col(kBar, 0.9f), 4 * scale);
        dl->AddText(at, col(kRoleColors[WorldCollider::Navmesh]), t);
    }

    // ── More than one world item selected (Ctrl or Shift+click in the Outliner): moved and deleted together ──
    std::vector<std::pair<int, int>> wAlso;   // besides wKind / wIndex
    int wAlsoKind = -1, wAlsoIndex = -1;      // (the item they were selected with: another selected some other way drops them)
    bool worldAlsoSelected(int k, int i) const { return std::find(wAlso.begin(), wAlso.end(), std::make_pair(k, i)) != wAlso.end(); }
    void toggleWorldSelected(int k, int i) {
        if (k == wKind && i == wIndex) {   // (the main one: the next becomes it)
            if (wAlso.empty()) { wKind = wIndex = -1; return; }
            wKind = wAlso.back().first; wIndex = wAlso.back().second; wAlso.pop_back();
        } else if (worldAlsoSelected(k, i)) wAlso.erase(std::find(wAlso.begin(), wAlso.end(), std::make_pair(k, i)));
        else wAlso.emplace_back(k, i);
        wAlsoKind = wKind; wAlsoIndex = wIndex;
        meshEdit.end();
    }
    // Each frame: the others go when the main one changed some other way; ones that went are dropped.
    void keepWorldSelection() {
        if (wAlso.empty()) return;
        if (wKind != wAlsoKind || wIndex != wAlsoIndex || wKind < 0) { wAlso.clear(); return; }
        wAlso.erase(std::remove_if(wAlso.begin(), wAlso.end(), [&](const std::pair<int, int>& e) { return e.second < 0 || e.second >= worldCount(e.first); }), wAlso.end());
    }
    // The gizmo moved the main one from `was` to `now`: the others the same way.
    void moveAlsoSelected(const float* was, const float* now) {
        if (wAlso.empty()) return;
        float inv[16], delta[16];
        if (!invert(was, inv)) return;
        mul(now, inv, delta);
        for (const auto& [k, i] : wAlso) {
            float m[16], moved[16];
            if (!worldMatrix(k, i, m)) continue;
            mul(delta, m, moved);
            if (finiteMatrix(moved)) setWorldMatrix(k, i, moved);
        }
    }
    void deleteWorldSelection() {
        std::vector<std::pair<int, int>> all = wAlso;
        all.emplace_back(wKind, wIndex);
        std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first < b.first : a.second > b.second; });   // (last first: the indices stay good)
        pushWorldUndo();
        HomeWorld& w = scene->world;
        const bool hadNavmesh = w.hasNavmesh();
        for (const auto& [k, i] : all) {
            if (i < 0 || i >= worldCount(k)) continue;
            switch (k) {
                case kSpawn: w.spawns.erase(w.spawns.begin() + i); break;
                case kSeat: w.seats.erase(w.seats.begin() + i); break;
                case kHotspot: w.hotspots.erase(w.hotspots.begin() + i); break;
                case kCollider: w.colliders.erase(w.colliders.begin() + i); break;
                case kGravity: w.gravity.erase(w.gravity.begin() + i); break;
                case kAppSpot: if (i < static_cast<int>(appSpots.size())) appSpots.erase(appSpots.begin() + i); break;
            }
        }
        if (hadNavmesh && !w.hasNavmesh()) w.walkNone = true;   // (the last navmesh piece: no navmesh)
        wAlso.clear();
        wKind = wIndex = -1;
        meshEdit.end();
        if (isolating) { isolating = false; refreshVisibility(); }
        worldReplaced();
        note("Deleted " + std::to_string(all.size()) + " items");
    }

    void clearPaint() {
        if (!scene || scene->world.walkPaint.empty()) return;
        pushWorldUndo();
        scene->world.walkPaint.clear();
        strokeFrom = 0;
        walkPending = true;
    }
    // Where a viewport pixel's ray crosses the level y (in front of the camera, within 200 m).
    bool pickLevel(float px, float py, float y, float* hit) {
        const float ty = std::tan(kFovY * 0.5f), tx = ty * viewSize.x / viewSize.y;
        const float u = (px - viewPos.x) / viewSize.x, v = (py - viewPos.y) / viewSize.y;
        float pose[16];
        cam.pose(pose);
        const float dc[3] = {(2 * u - 1) * tx, (1 - 2 * v) * ty, -1};
        float dir[3];
        direction(pose, dc, dir);
        if (std::fabs(dir[1]) < 1e-5f) return false;
        const float t = (y - pose[13]) / dir[1];
        if (t <= 0 || t > 200) return false;
        for (int i = 0; i < 3; ++i) hit[i] = pose[12 + i] + dir[i] * t;
        hit[1] = y;
        return true;
    }
    float brushLevel = 0;                   // the height the floor brush last painted or touched at (painting over nothing keeps it)
    bool brushLevelKnown = false;
    // The surface under a viewport pixel (any shown object), world point.
    // throughPlants: plants left as Auto or Walk through aren't hit (the Draw tools reach the ground under grass)
    bool pickSurface(float px, float py, float* hit, bool throughPlants = false) {
        float t;
        if (pickRay(px, py, -1, &t, nullptr, throughPlants) < 0) return false;
        const float ty = std::tan(kFovY * 0.5f), tx = ty * viewSize.x / viewSize.y;
        const float u = (px - viewPos.x) / viewSize.x, v = (py - viewPos.y) / viewSize.y;
        float pose[16];
        cam.pose(pose);
        const float dc[3] = {(2 * u - 1) * tx, (1 - 2 * v) * ty, -1};
        float dir[3];
        direction(pose, dc, dir);
        for (int i = 0; i < 3; ++i) hit[i] = pose[12 + i] + dir[i] * t;
        return true;
    }

    // All of it at once: every face flat enough to stand on (or none).
    void fillDrawnFloor(size_t i, bool fill) {
        const Object& o = objects[i];
        std::vector<char> on(scene->meshes[o.scene].indices.size() / 3, 0);
        if (fill) worldTris(o, [&](size_t t, const float*, const float*, const float*, const float* n, float) { on[t / 3] = std::fabs(n[1]) >= 0.866f; });
        pushWorldUndo();
        writeDrawnFloor(o, on);
    }

    // After a move / rotate / scale of an object: its surface keeps every triangle and follows it (followSurface);
    // which parts are flat enough to walk on is the walkable area's to work out, so nothing changes here.
    void transformDone(size_t) {}

    // Floor and wall area of an object's surfaces (m²), for its panel and the viewport legend. Cached per object
    // and layer state: a big mesh is a few hundred thousand triangles.
    struct AreaCache { int obj = -1; size_t colliders = 0, tris = 0; float m[16] = {}; double floor = 0, wall = 0; } areaCache;
    void surfaceAreas(size_t i, double& floor, double& wall) {
        const std::vector<int> parts = surfaceParts(objects[i]);
        size_t tris = 0;
        for (int p : parts) tris += scene->world.colliders[p].indices.size();
        AreaCache& ac = areaCache;
        if (ac.obj == static_cast<int>(i) && ac.colliders == scene->world.colliders.size() && ac.tris == tris &&
            (parts.empty() || std::memcmp(ac.m, scene->world.colliders[parts[0]].world, 64) == 0)) { floor = ac.floor; wall = ac.wall; return; }
        ac = AreaCache{};
        ac.obj = static_cast<int>(i); ac.colliders = scene->world.colliders.size(); ac.tris = tris;
        if (!parts.empty()) std::memcpy(ac.m, scene->world.colliders[parts[0]].world, 64);
        for (int p : parts) {
            const WorldCollider& c = scene->world.colliders[p];
            const std::vector<float> wp = worldMeshPositions(c);
            const size_t nv = wp.size() / 3;
            for (size_t t = 0; t + 2 < c.indices.size(); t += 3) {
                const u32 ia = c.indices[t], ib = c.indices[t + 1], ic = c.indices[t + 2];
                if (ia >= nv || ib >= nv || ic >= nv) continue;
                const float* a = &wp[ia * 3]; const float* b = &wp[ib * 3]; const float* d = &wp[ic * 3];
                const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {d[0] - a[0], d[1] - a[1], d[2] - a[2]};
                const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                const float L = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                if (L < 1e-12f) continue;
                // what Frame Home makes of it (WorldRuntime: floor parts above ~60 deg up, walls below ~45)
                const float up = std::fabs(n[1]) / L;
                const bool isFloor = c.role == WorldCollider::Floor ? up > 0.5f : c.role == WorldCollider::Solid && up > 0.7f;
                const bool isWall = (c.role == WorldCollider::Wall || c.role == WorldCollider::Solid) && up < 0.7f;
                if (isFloor) ac.floor += 0.5 * L; else if (isWall) ac.wall += 0.5 * L;
            }
        }
        floor = ac.floor; wall = ac.wall;
    }

    // ── The walkable area (src/walkgrid.h) ──
    // Frame Home walks one baked area: floors you can reach, furniture and walls in the way, seams bridged, the body's
    // radius kept from every edge. The viewport shows it (green: walkable; blue: seams it bridged; orange: its edges;
    // grey: floors you can't get to) and it follows every edit: objects moved or deleted, surfaces set, spawns placed.
    // Until World > Auto-generate Walkable Area (or a change to its settings) saves it with the home, Studio shows what
    // Frame Home bakes by itself when it loads the home; once saved (world.json) it's re-baked here after each edit,
    // so Frame Home walks exactly what you see.
    WalkParams walkEdit;                    // the settings: the saved area's, else the defaults Frame Home uses
    std::shared_ptr<const WalkGrid> walkShown;
    WalkReport walkReport;
    uint64_t walkSig = 0;
    std::chrono::steady_clock::time_point walkChanged;
    bool walkPending = false, walkSaveNext = false, walkSliding = false, walkGuideDirty = true, walkGuideOn = false;
    int walkGuideMix = 0;                   // what the guide holds: 1 the walkable area, 2 what trimming took out
    bool walkAsStored = false;              // the next bake is the one on opening the home: a saved area is shown as saved
    float walkBakeMs = 0;
    size_t walkGuideVerts = 0;              // --selftest: what the viewport draws of it
    // A bake after an edit runs on its own thread (a big home's takes most of a second: the window froze for it).
    // It reads the scene's meshes (left alone meanwhile: CPU animation waits for it, and a new or closed home joins it
    // first) and its own copies of the world layer and of where the objects are now.
    struct WalkJob {
        std::thread thread;
        std::atomic<bool> done{false};
        bool save = false, saveNext = false, asStored = false;
        uint64_t sig = 0;                   // walkSignature() when it started: anything else when it ends, and it's stale
        WalkParams params;
        HomeWorld world;
        std::vector<std::array<float, 16>> mats;
        std::vector<const float*> mw;
        std::vector<char> removed;
        std::shared_ptr<const WalkGrid> grid;
        WalkReport report;
        float ms = 0;
        // ...and what used to follow it on the UI thread: the saved area read back (just opened), the new one written
        // out for saving, and the viewport's picture of it (with the guide's categories as they were when it started)
        std::shared_ptr<const WalkGrid> stored;
        std::string encoded;
        bool encodedSet = false, guideWalk = false, guideGrey = false, guideSteps = false, guideBuilt = false;
        std::vector<GuideVertex> guide;
        const WalkGrid* guideOf = nullptr;  // (grid or stored)
        ~WalkJob() { if (thread.joinable()) thread.join(); }
    };
    std::unique_ptr<WalkJob> walkJob;
    std::shared_ptr<const WalkGrid> walkGuideGrid;   // a guide built on the bake thread: for this area...
    bool walkGuideWalk = false, walkGuideGrey = false, walkGuideSteps = false;   // ...these categories
    std::vector<GuideVertex> walkGuideReady;
    // Waits for a bake in progress and drops it (an edit it was saving is saved by the next one).
    void dropWalkJob() {
        if (!walkJob) return;
        if (walkJob->saveNext) walkSaveNext = true;
        if (walkJob->asStored) walkAsStored = true;   // (the next bake shows the saved area as it is instead, unless edited)
        walkJob.reset();
    }

    bool walkSaved() const { return scene && !scene->world.walkGrid.empty(); }

    // Bakes the area from the objects as they are now (moved, deleted) and the world layer's surfaces and spawns.
    // The home's drawn meshes as they stand now (moved, deleted), for World > Auto-generate's walls and seats.
    std::vector<WalkSource> drawnNow() const {
        std::vector<const float*> mw(scene->meshes.size(), nullptr);
        std::vector<char> removed(scene->meshes.size(), 0);
        std::vector<std::array<float, 16>> mats(objects.size());
        for (size_t i = 0; i < objects.size(); ++i) {
            const Object& o = objects[i];
            if (o.scene < 0 || o.scene >= static_cast<int>(scene->meshes.size())) continue;
            mul(o.pivot, o.offset, mats[i].data());
            mw[o.scene] = mats[i].data();
            removed[o.scene] = o.deleted;
        }
        return drawnWalkSources(*scene, scene->world, &mw, &removed, false);   // (the matrices are copied in)
    }

    std::shared_ptr<const WalkGrid> bakeWalk(const WalkParams& p, WalkReport* rep) {
        std::vector<const float*> mw(scene->meshes.size(), nullptr);
        std::vector<char> removed(scene->meshes.size(), 0);
        std::vector<std::array<float, 16>> mats(objects.size());
        for (size_t i = 0; i < objects.size(); ++i) {
            const Object& o = objects[i];
            if (o.scene < 0 || o.scene >= static_cast<int>(scene->meshes.size())) continue;
            mul(o.pivot, o.offset, mats[i].data());
            mw[o.scene] = mats[i].data();
            removed[o.scene] = o.deleted;
        }
        const auto t0 = std::chrono::steady_clock::now();
        std::shared_ptr<const WalkGrid> g = bakeWalkGrid(*scene, scene->world, p, rep, &mw, &removed);
        walkBakeMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return g;
    }

    // Everything the area is made from: when it changes, the area is baked again.
    uint64_t walkSignature() const {
        uint64_t h = 1469598103934665603ull;
        auto mix = [&](const void* p, size_t n) { const uint8_t* b = static_cast<const uint8_t*>(p); for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull; };
        for (const Object& o : objects) { mix(o.pivot, 64); mix(&o.deleted, 1); }
        const HomeWorld& w = scene->world;
        for (const WorldCollider& c : w.colliders) {
            mix(&c.kind, 4); mix(&c.role, 4); mix(c.world, 64); mix(c.half, 12); mix(&c.radius, 4); mix(&c.length, 4);
            const size_t n[2] = {c.positions.size(), c.indices.size()};
            mix(n, sizeof n); mix(c.mesh.data(), c.mesh.size());
        }
        for (const auto* v : {&w.spawns, &w.seats, &w.hotspots}) for (const WorldPoint& p : *v) { mix(p.pos, 12); mix(&p.yaw, 4); mix(p.exit, 12); }
        mix(&w.useHomeCollision, 1);
        for (const WalkStroke& k : w.walkPaint) {
            mix(k.pos, 12); mix(&k.radius, 4); mix(&k.erase, 1); mix(&k.shape, 4); mix(&k.yaw, 4); mix(k.centre, 8); mix(k.half, 8);
            if (!k.outline.empty()) mix(k.outline.data(), k.outline.size() * 4);
        }
        const bool saved = !w.walkGrid.empty();
        mix(&saved, 1);
        mix(&walkEdit, sizeof walkEdit);
        return h;
    }

    // Each frame: keep the area current (a moment after the last edit, never mid-drag) and in the viewport.
    Tool walkToolWas = Tool::Move;
    void updateWalk() {
        if (tool == Tool::DrawFloor && walkToolWas != Tool::DrawFloor) { showWorld = true; showCat[kShowWalkArea] = true; }   // (painting it: see it)
        walkToolWas = tool;
        if (!scene || objects.empty() || uploading) {
            if (walkGuideOn) { renderer.setStaticGuide({}); walkGuideOn = false; }
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!walkSliding && !walkSaveNext) {   // the settings follow the world: an undo can bring back a saved area, or none
            WalkParams want;
            if (walkSaved()) {
                if (!scene->world.walkGridCache) scene->world.walkGridCache = decodeWalkGrid(scene->world.walkGrid);
                if (scene->world.walkGridCache) want = scene->world.walkGridCache->p;
            }
            if (std::memcmp(&want, &walkEdit, sizeof want) != 0) walkEdit = want;
        }
        const uint64_t sig = walkSignature();
        if (sig != walkSig) { walkSig = sig; walkPending = true; walkChanged = now; }
        finishWalkBake();
        if (walkPending && !walkJob && !walkSliding && !ImGuizmo::IsUsingAny() && (!walkShown || now - walkChanged > std::chrono::milliseconds(250))) {
            if (g_selfTestRun) rebakeWalk();   // (the self-test checks the area the frame after an edit)
            else startWalkBake();
        }
        const bool walkOn = walkShown && showWorld && !cleanView() && (showCat[kShowWalkArea] || showCat[kShowUnreached]) && !(isolating && isoObject < 0 && isoKind >= 0);
        const bool trimmedOn = showTrimmed && showWorld && !cleanView() && !trimmedGuide.empty();
        const bool on = walkOn || trimmedOn;
        const int mix = (walkOn ? 1 : 0) | (trimmedOn ? 2 : 0) |   // what's in it: a change rebuilds it
                        (walkOn ? (showCat[kShowWalkArea] ? 4 : 0) | (showCat[kShowUnreached] ? 8 : 0) | (showCat[kShowSteps] ? 16 : 0) : 0);
        if (on != walkGuideOn || mix != walkGuideMix || (on && walkGuideDirty)) {
            walkGuideMix = mix;
            std::vector<GuideVertex> v;
            if (walkOn && walkGuideGrid == walkShown && walkGuideWalk == showCat[kShowWalkArea] && walkGuideGrey == showCat[kShowUnreached] &&
                walkGuideSteps == showCat[kShowSteps])
                v.swap(walkGuideReady);
            else if (walkOn) v = walkGuide();
            walkGuideGrid.reset();
            walkGuideReady.clear();
            const size_t xray = v.size();   // (the walkable area shows faintly through things; what was trimmed only where it's in the open)
            if (trimmedOn) v.insert(v.end(), trimmedGuide.begin(), trimmedGuide.end());
            walkGuideVerts = v.size();
            renderer.setStaticGuide(v, xray);   // it changes only with the walk area: uploaded once, not every frame
            walkGuideOn = on;
            walkGuideDirty = false;
        }
    }

    // World > Trim What Can't Be Seen: the pass started on a copy of the home as it is now. maxSpots: fewer eye spots (the
    // self-test's quick one), else as many as the walkable area needs.
    void startTrim(size_t maxSpots = 0) {
        if (!scene || trimJob || uploading || loadState == 1) return;
        auto job = std::make_shared<TrimJob>();
        job->sig = walkSignature();
        auto copy = std::make_shared<HslScene>(*scene);
        if (scene->saveAnimation) {   // a Clay / glTF home's animation: read here (this thread plays it); the copy plays nothing
            std::vector<u8> anim;
            scene->saveAnimation(anim);
            copy->saveAnimation = [anim = std::move(anim)](std::vector<u8>& out) { out = anim; };
            copy->animate = nullptr;
        }
        VisibilityOptions pass;
        pass.threads = std::max(1, static_cast<int>(std::thread::hardware_concurrency()) - 1);   // (one core left for Studio)
        if (maxSpots) pass.maxSpots = maxSpots;
        std::thread([job, copy, edits = currentObjectEdits(), pass] {
            try {
                animbake::toStart(*copy);   // its animated meshes as a load has them (the pass reads the vertices)
                BakeOptions opt;
                job->ran = optimizeForBake(*copy, edits.empty() ? nullptr : &edits, job->vis, opt, &pass);
                if (!job->ran) job->error = job->vis.skipped.empty() ? "the home can't be checked" : job->vis.skipped;
            } catch (const std::exception& e) {
                job->error = e.what();
            }
            job->done = true;
        }).detach();
        trimJob = std::move(job);
        trimStatus.clear();
    }
    // Each frame: a finished pass applied to the open home (unless it changed meanwhile).
    void updateTrim() {
        if (trimWanted && scene && !uploading && !texLoading && loadState == 0 && !objects.empty()) { trimWanted = false; showTrimmed = true; startTrim(); }
        if (!trimJob || !trimJob->done.load()) return;
        std::shared_ptr<TrimJob> j = std::move(trimJob);
        if (!scene) return;
        if (!j->ran) { trimStatus = "Nothing trimmed: " + j->error; return; }
        if (walkSignature() != j->sig) { trimStatus = "Nothing trimmed: the home changed while it was being checked. Trim again."; return; }
        applyTrim(j->vis);
        trimmedSig = j->sig;
    }
    void applyTrim(const VisibilityResult& vis) {
        const std::vector<GuideVertex> took = trimmedGuideOf(*scene, vis);   // (from the meshes as they still are)
        trimmedGuide.insert(trimmedGuide.end(), took.begin(), took.end());
        std::vector<int> changed;
        for (size_t m = 0; m < scene->meshes.size() && m < vis.changed.size(); ++m) {
            MeshData& md = scene->meshes[m];
            const bool cull = m < vis.cullBack.size() && vis.cullBack[m];
            if (!vis.changed[m] && cull == md.cullBack) continue;
            const bool known = std::any_of(untrimmed.begin(), untrimmed.end(), [&](const UntrimmedMesh& u) { return u.scene == static_cast<int>(m); });
            if (!known) untrimmed.push_back({static_cast<int>(m), md.indices, md.normals, md.cullBack});   // (the first trim's "before" is the original)
            if (vis.changed[m]) {
                md.indices = vis.indices[m];
                md.nIdx = static_cast<u32>(md.indices.size());
                if (m < vis.normals.size() && !vis.normals[m].empty()) md.normals = vis.normals[m];   // (shaded as before)
            }
            md.cullBack = cull;
            changed.push_back(static_cast<int>(m));
        }
        meshesChanged(changed);
        char b[200];
        std::snprintf(b, sizeof b, "Trimmed: %zu of %zu triangles can't be seen from anywhere you can be, %zu meshes drawn one side only",
                      vis.trisBefore - vis.trisAfter, vis.trisBefore, vis.meshesCulled);
        trimStatus = b;
        std::fprintf(stderr, "trim: %s (%.1f s)\n", b, vis.ms / 1000);
    }
    // World > Put Back.
    void putBackTrimmed() {
        std::vector<int> changed;
        for (UntrimmedMesh& u : untrimmed) {
            if (u.scene < 0 || static_cast<size_t>(u.scene) >= scene->meshes.size()) continue;
            MeshData& md = scene->meshes[u.scene];
            md.indices = std::move(u.indices);
            md.normals = std::move(u.normals);
            md.nIdx = static_cast<u32>(md.indices.size());
            md.cullBack = u.cullBack;
            changed.push_back(u.scene);
        }
        untrimmed.clear();
        trimmedGuide.clear();
        meshesChanged(changed);
        trimStatus = "Everything trimming took out is back";
    }
    // Meshes whose index lists changed: to the GPU, their objects' counts, the guide; the home is edited.
    void meshesChanged(const std::vector<int>& changed) {
        if (changed.empty()) return;
        renderer.setSelection(-1);   // (built from the old triangles: made again next frame)
        renderer.updateMeshIndices(changed);
        for (Object& o : objects)
            if (o.scene >= 0 && static_cast<size_t>(o.scene) < scene->meshes.size()) o.triangles = scene->meshes[o.scene].indices.size() / 3;
        walkGuideDirty = true;
        dirty = true;
        updateTitle();
    }
    // The triangles a pass takes out, red where they are (shown with the guides; nothing of the home is there any more).
    static std::vector<GuideVertex> trimmedGuideOf(const HslScene& sc, const VisibilityResult& vis) {
        static const float red[4] = {1.0f, 0.08f, 0.05f, 0.6f};
        std::vector<GuideVertex> v;
        for (size_t m = 0; m < sc.meshes.size() && m < vis.changed.size(); ++m) {
            if (m >= vis.removed.size() || vis.removed[m].empty()) continue;
            const MeshData& md = sc.meshes[m];
            float wm[16];
            if (md.hasWorldMatrix) std::memcpy(wm, md.worldMatrix, sizeof wm); else trsToMat4(md.transform, wm);
            const std::vector<u32>& removed = vis.removed[m];
            for (size_t t = 0; t + 2 < removed.size(); t += 3) {
                const u32* tri = &removed[t];
                float p[3][3];
                bool ok = true;
                for (int c = 0; c < 3 && ok; ++c) {
                    const size_t o = static_cast<size_t>(tri[c]) * 3;
                    if (o + 2 >= md.positions.size()) { ok = false; break; }
                    const float* q = &md.positions[o];
                    for (int j = 0; j < 3; ++j) p[c][j] = wm[j] * q[0] + wm[4 + j] * q[1] + wm[8 + j] * q[2] + wm[12 + j];
                }
                if (!ok) continue;
                for (int c = 0; c < 3; ++c) {
                    GuideVertex g;
                    std::memcpy(g.pos, p[c], sizeof g.pos);
                    std::memcpy(g.rgba, red, sizeof red);
                    v.push_back(g);
                }
            }
        }
        return v;
    }

    void rebakeWalk() {
        dropWalkJob();
        walkPending = false;
        const bool save = walkSaved() || walkSaveNext;
        WalkReport rep;
        std::shared_ptr<const WalkGrid> g = bakeWalk(save ? walkEdit : WalkParams{}, &rep);
        // Just opened, nothing edited yet: the saved area is what Frame Home walks, so the view shows exactly that and
        // it stays as saved (a bake here can differ by a few bytes: rewriting it would call an untouched home edited).
        const bool asStored = walkAsStored && save && !walkSaveNext && !dirty;   // (an edit made while it loaded: baked)
        walkAsStored = false;
        applyWalkBake(std::move(g), rep, save, asStored);
    }

    // rebakeWalk() on the bake thread: started here, its result taken by finishWalkBake() a few frames later.
    void startWalkBake() {
        walkPending = false;
        auto job = std::make_unique<WalkJob>();
        job->save = walkSaved() || walkSaveNext;
        job->saveNext = walkSaveNext;
        job->asStored = walkAsStored && job->save && !walkSaveNext && !dirty;
        walkAsStored = false;
        job->params = job->save ? walkEdit : WalkParams{};
        job->world = scene->world;
        job->mw.assign(scene->meshes.size(), nullptr);
        job->removed.assign(scene->meshes.size(), 0);
        job->mats.resize(objects.size());
        for (size_t i = 0; i < objects.size(); ++i) {
            const Object& o = objects[i];
            if (o.scene < 0 || o.scene >= static_cast<int>(scene->meshes.size())) continue;
            mul(o.pivot, o.offset, job->mats[i].data());
            job->mw[o.scene] = job->mats[i].data();
            job->removed[o.scene] = o.deleted;
        }
        job->sig = walkSignature();
        job->guideWalk = showCat[kShowWalkArea];
        job->guideGrey = showCat[kShowUnreached];
        job->guideSteps = showCat[kShowSteps];
        WalkJob* j = job.get();
        const HslScene* sc = scene.get();
        job->thread = std::thread([j, sc] {
            const auto t0 = std::chrono::steady_clock::now();
            j->grid = bakeWalkGrid(*sc, j->world, j->params, &j->report, &j->mw, &j->removed);
            j->ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (j->asStored) j->stored = j->world.walkGridCache ? j->world.walkGridCache : decodeWalkGrid(j->world.walkGrid);
            if (j->save && j->grid && !j->asStored) { j->encoded = encodeWalkGrid(*j->grid); j->encodedSet = true; }
            const WalkGrid* shown = j->asStored && j->stored ? j->stored.get() : j->grid.get();
            if (shown && (j->guideWalk || j->guideGrey)) { j->guide = walkGuideOf(*shown, j->guideWalk, j->guideGrey, j->guideSteps); j->guideOf = shown; j->guideBuilt = true; }
            j->done = true;
        });
        walkJob = std::move(job);
    }
    void finishWalkBake() {
        if (!walkJob || !walkJob->done) return;
        std::unique_ptr<WalkJob> j = std::move(walkJob);
        j->thread.join();
        if (walkSignature() != j->sig) {   // edited while it baked: bake again (this one's save goes with that one)
            if (j->saveNext) walkSaveNext = true;
            // ...and so does "show the saved area as it is" (the next start checks again that nothing was edited):
            // dropped, the next bake would rewrite the area and call a home that was only opened changed
            if (j->asStored) walkAsStored = true;
            walkPending = true;
            return;
        }
        walkBakeMs = j->ms;
        applyWalkBake(std::move(j->grid), j->report, j->save, j->asStored, j->encodedSet ? &j->encoded : nullptr, j->stored);
        if (j->guideBuilt && walkShown.get() == j->guideOf) {
            walkGuideGrid = walkShown;
            walkGuideWalk = j->guideWalk;
            walkGuideGrey = j->guideGrey;
            walkGuideSteps = j->guideSteps;
            walkGuideReady = std::move(j->guide);
        }
    }

    // (encoded / stored: done on the bake thread already)
    void applyWalkBake(std::shared_ptr<const WalkGrid> g, const WalkReport& rep, bool save, bool asStored, const std::string* encoded = nullptr,
                       std::shared_ptr<const WalkGrid> stored = nullptr) {
        if (asStored) {
            if (!scene->world.walkGridCache) scene->world.walkGridCache = stored ? stored : decodeWalkGrid(scene->world.walkGrid);
            if (scene->world.walkGridCache) g = scene->world.walkGridCache;
        }
        walkReport = rep;
        walkShown = g;
        walkGuideDirty = true;
        if (g && moveSeatExitsOntoArea(*g) && !asStored) dirty = worldEdited = true;
        if (g && g->any() && scene->world.spawns.empty()) addAutoSpawn(*g);   // (where you start: shown, and saved with it)
        if (save && g && !asStored) {
            std::string enc = encoded ? *encoded : encodeWalkGrid(*g);
            if (enc != scene->world.walkGrid) {
                scene->world.walkGrid = std::move(enc);
                dirty = worldEdited = true;
                scene->world.origin = "studio";
                updateTitle();
            }
            scene->world.walkGridCache = g;
        }
        walkSaveNext = false;
        walkSig = walkSignature();
    }

    // Every seat stands you up somewhere you can walk: a stand-up spot the area doesn't cover (the area changed, the seat
    // or the things round it moved, the spot was dragged off it) is moved to the nearest good one round the seat
    // (WalkGrid::seatExit). Spots on the area stay where they are. True: one moved.
    bool moveSeatExitsOntoArea(const WalkGrid& g) {
        if (!scene) return false;
        bool moved = false;
        for (WorldPoint& st : scene->world.seats) {
            float spot[3];
            bool own = false;
            if (!g.seatExit(st, spot, &own) || own) continue;
            const float c = std::cos(st.yaw), sn = std::sin(st.yaw), dx = spot[0] - st.pos[0], dz = spot[2] - st.pos[2];
            st.exit[0] = c * dx - sn * dz;
            st.exit[1] = 0;
            st.exit[2] = sn * dx + c * dz;
            moved = true;
        }
        return moved;
    }

    // Changes to the settings save the area with the home (one undo step per change).
    void walkSettingsChanged() { walkSaveNext = true; walkPending = true; walkChanged = std::chrono::steady_clock::now(); }

    // A Frame Home walker on the area as shown (placing things on the floor, the self-test).
    // The floor under (x, z) from height y down (up to 0.5 m above it): the walkable area's, else the home's own
    // surfaces there (a spot beyond the area: past a home's invisible walls, or out of reach).
    bool floorUnder(float x, float z, float y, float& out) {
        WorldRuntime rt;
        walkRuntime(rt);
        if (rt.floorAt(x, z, y, 0.5f, 5.0f, out)) return true;
        if (!walkShown) return false;                    // (that was the surfaces already)
        HomeWorld w = scene->world;
        w.walkGrid.clear();
        w.walkGridCache.reset();
        WorldRuntime surfaces;
        surfaces.build(w);
        return surfaces.floorAt(x, z, y, 0.5f, 5.0f, out);
    }

    void walkRuntime(WorldRuntime& rt) {
        HomeWorld w = scene->world;
        w.walkGridCache = walkShown;
        if (!walkShown) w = walkWorld(*scene);
        rt.build(w);
    }

    // The viewport's picture of it (the renderer's guide pass: depth-tested, a quarter strength behind things).
    std::vector<GuideVertex> walkGuide() const { return walkGuideOf(*walkShown, showCat[kShowWalkArea], showCat[kShowUnreached], showCat[kShowSteps]); }
    static std::vector<GuideVertex> walkGuideOf(const WalkGrid& g, bool showWalk, bool showGrey, bool steps) {   // (the bake thread's too)
        std::vector<GuideVertex> v;
        const float cs = g.p.cell, lift = 0.025f;
        auto vert = [&](float x, float y, float z, const float* c) { GuideVertex q; q.pos[0] = x; q.pos[1] = y; q.pos[2] = z; std::memcpy(q.rgba, c, 16); v.push_back(q); };
        auto quad = [&](const float* a, const float* b, const float* c, const float* d, const float* col) {
            vert(a[0], a[1], a[2], col); vert(b[0], b[1], b[2], col); vert(c[0], c[1], c[2], col);
            vert(a[0], a[1], a[2], col); vert(c[0], c[1], c[2], col); vert(d[0], d[1], d[2], col);
        };
        static const float kCol[3][4] = {{0.10f, 0.78f, 0.30f, 0.40f}, {0.10f, 0.55f, 1.00f, 0.60f}, {0.50f, 0.50f, 0.50f, 0.22f}};
        static const float kEdge[4] = {1.00f, 0.45f, 0.08f, 0.95f};
        // the walkable area as it's walked: its smooth outline (WalkGrid::outline), with the edge as a strip on the
        // floor and a low kerb (seen from above and from the side)
        if (showWalk)
            g.outline([&](const float* a, const float* b, const float* c, bool bridged) {
                          const float* col = kCol[bridged ? 1 : 0];
                          vert(a[0], a[1] + lift, a[2], col); vert(b[0], b[1] + lift, b[2], col); vert(c[0], c[1] + lift, c[2], col);
                      },
                      [&](const float* a, const float* b) {
                          float nx = -(b[2] - a[2]), nz = b[0] - a[0];
                          const float L = std::sqrt(nx * nx + nz * nz);
                          if (L < 1e-5f) return;
                          nx /= L; nz /= L;
                          const float mx = (a[0] + b[0]) * 0.5f, mz = (a[2] + b[2]) * 0.5f, my = (a[1] + b[1]) * 0.5f;
                          if (g.field(mx + nx * 0.02f, mz + nz * 0.02f, my) < g.field(mx - nx * 0.02f, mz - nz * 0.02f, my)) { nx = -nx; nz = -nz; }
                          const float w = 0.035f, y0 = a[1] + lift + 0.003f, y1 = b[1] + lift + 0.003f;
                          const float e0[3] = {a[0], y0, a[2]}, e1[3] = {b[0], y1, b[2]};
                          const float i0[3] = {a[0] + nx * w, y0, a[2] + nz * w}, i1[3] = {b[0] + nx * w, y1, b[2] + nz * w};
                          quad(e0, e1, i1, i0, kEdge);
                          const float t0[3] = {e0[0], y0 + 0.06f, e0[2]}, t1[3] = {e1[0], y1 + 0.06f, e1[2]};
                          quad(e0, e1, t1, t0, kEdge);
                      });
        // Steps & ledges: where you go up a step onto other floor (a stair, a kerb, a raised platform's edge), in one
        // colour of its own: the riser, and a band along the top of it. Not a ramp: each side is level a cell back.
        if (showWalk && steps) {
            static const float kRiser[4] = {1.0f, 0.25f, 0.64f, 0.75f}, kLip[4] = {1.0f, 0.25f, 0.64f, 0.95f};
            constexpr float kMinStep = 0.06f, kLevel = 0.03f, kLipWidth = 0.08f;
            auto levelAt = [&](int x, int z, float y) {
                if (!g.inside(x, z)) return false;
                for (const WalkSpan* s = g.begin(x, z); s != g.end(x, z); ++s)
                    if ((s->flags & kWalkOk) && std::fabs(s->hi - y) <= kLevel) return true;
                return false;
            };
            for (int z = 0; z < g.nz; ++z)
                for (int x = 0; x < g.nx; ++x)
                    for (const WalkSpan* a = g.begin(x, z); a != g.end(x, z); ++a) {
                        if (!(a->flags & kWalkOk)) continue;
                        for (int dir = 0; dir < 2; ++dir) {
                            const int dx = dir == 0, dz = dir == 1, bx = x + dx, bz = z + dz;
                            if (!g.inside(bx, bz)) continue;
                            for (const WalkSpan* b = g.begin(bx, bz); b != g.end(bx, bz); ++b) {
                                const float dh = b->hi - a->hi;
                                if (!(b->flags & kWalkOk) || std::fabs(dh) < kMinStep || std::fabs(dh) > g.p.step + 0.02f) continue;
                                if (!levelAt(x - dx, z - dz, a->hi) || !levelAt(bx + dx, bz + dz, b->hi)) continue;
                                const float lo = std::min(a->hi, b->hi) + lift, hi = std::max(a->hi, b->hi) + lift;
                                const float up = dh > 0 ? 1.0f : -1.0f;   // which way the higher floor is (+x / +z: 1)
                                if (dir == 0) {                           // the border between them, along z
                                    const float xb = g.ox + (x + 1) * cs, z0 = g.oz + z * cs, z1 = z0 + cs;
                                    const float r0[3] = {xb, lo, z0}, r1[3] = {xb, lo, z1}, r2[3] = {xb, hi, z1}, r3[3] = {xb, hi, z0};
                                    quad(r0, r1, r2, r3, kRiser);
                                    const float l0[3] = {xb, hi + 0.003f, z0}, l1[3] = {xb, hi + 0.003f, z1};
                                    const float l2[3] = {xb + up * kLipWidth, hi + 0.003f, z1}, l3[3] = {xb + up * kLipWidth, hi + 0.003f, z0};
                                    quad(l0, l1, l2, l3, kLip);
                                } else {                                  // along x
                                    const float zb = g.oz + (z + 1) * cs, x0 = g.ox + x * cs, x1 = x0 + cs;
                                    const float r0[3] = {x0, lo, zb}, r1[3] = {x1, lo, zb}, r2[3] = {x1, hi, zb}, r3[3] = {x0, hi, zb};
                                    quad(r0, r1, r2, r3, kRiser);
                                    const float l0[3] = {x0, hi + 0.003f, zb}, l1[3] = {x1, hi + 0.003f, zb};
                                    const float l2[3] = {x1, hi + 0.003f, zb + up * kLipWidth}, l3[3] = {x0, hi + 0.003f, zb + up * kLipWidth};
                                    quad(l0, l1, l2, l3, kLip);
                                }
                            }
                        }
                    }
        }
        // floors left out (can't be reached): runs along x of cells at one height
        if (!showGrey) return v;
        struct Run { int x0, x1; float h; };
        std::vector<Run> open, next;
        for (int z = 0; z < g.nz; ++z) {
            const float za = g.oz + z * cs, zb = za + cs;
            open.clear();
            auto flush = [&](const Run& r) {
                const float x0 = g.ox + r.x0 * cs, x1 = g.ox + (r.x1 + 1) * cs, y = r.h + lift;
                const float a[3] = {x0, y, za}, b[3] = {x1, y, za}, c[3] = {x1, y, zb}, d[3] = {x0, y, zb};
                quad(a, b, c, d, kCol[2]);
            };
            for (int x = 0; x < g.nx; ++x) {
                next.clear();
                for (const WalkSpan* s = g.begin(x, z); s != g.end(x, z); ++s) {
                    if (!(s->flags & kWalkUnreached)) continue;
                    bool joined = false;
                    for (Run& r : open)
                        if (r.x1 == x - 1 && std::fabs(r.h - s->hi) < 0.03f) { r.x1 = x; next.push_back(r); r.x1 = -100; joined = true; break; }
                    if (!joined) next.push_back({x, x, s->hi});
                }
                for (const Run& r : open) if (r.x1 != -100 && r.x1 == x - 1) flush(r);
                open.swap(next);
            }
            for (const Run& r : open) flush(r);
        }
        return v;
    }

    // ── World > Auto-generate Walkable Area ──
    // Bakes the area with the current settings and saves it with the home, replacing what the old Floors and Walls
    // generator made ("Auto floor / wall" surfaces). A home with no spawn gets one in the middle of its biggest
    // floor. Surfaces you set on objects (Floor, Wall, Walk through) override what it decides. One undo step.
    struct AutoReport {
        bool ok = false;
        int replaced = 0, kept = 0;
        bool spawnAdded = false;
        int walls = 0, objects = 0, colliders = 0, seats = 0, hotspots = 0;   // world items made
        int grass = 0;                      // grass set to Walk through (the navmesh leaves it out)
        int grounds = 0, plants = 0;        // of the objects: named as ground (always a surface); plants left to walk through
        int homeColliders = 0;              // the home's own collision it used (none: made from its meshes)
        WalkReport walk;
        float ms = 0;
    } autoReport;
    bool autoSummaryOpen = false;           // open the summary next frame
    ImVec2 autoUndoAt{-1, -1}, autoDoneAt{-1, -1};   // --selftest: where the summary's buttons are

    static bool isAuto(const std::string& name) { return name.rfind(kAutoPrefix, 0) == 0; }

    // The middle of a walkable area's main floor: the walkable spot nearest the centre of its biggest level.
    static bool walkMiddle(const WalkGrid& g, float out[3]) {
        std::map<int, double> levels;
        for (const WalkSpan& s : g.spans) if (s.flags & kWalkOk) levels[static_cast<int>(std::floor(s.hi / 0.1f))] += 1;
        if (levels.empty()) return false;
        int main = levels.begin()->first;
        for (const auto& kv : levels) if (kv.second > levels[main]) main = kv.first;
        double sx = 0, sz = 0, n = 0;
        for (int z = 0; z < g.nz; ++z)
            for (int x = 0; x < g.nx; ++x)
                for (const WalkSpan* s = g.begin(x, z); s != g.end(x, z); ++s)
                    if ((s->flags & kWalkOk) && static_cast<int>(std::floor(s->hi / 0.1f)) == main) { sx += g.centerX(x); sz += g.centerZ(z); n += 1; }
        const float cx = static_cast<float>(sx / n), cz = static_cast<float>(sz / n);
        float best = 1e30f;
        for (int z = 0; z < g.nz; ++z)
            for (int x = 0; x < g.nx; ++x)
                for (const WalkSpan* s = g.begin(x, z); s != g.end(x, z); ++s) {
                    if (!(s->flags & kWalkOk) || static_cast<int>(std::floor(s->hi / 0.1f)) != main) continue;
                    // away from edges: all 8 neighbours walkable too
                    bool inner = true;
                    for (int k = 0; k < 9 && inner; ++k) inner = g.walkNear(x + k % 3 - 1, z + k / 3 - 1, s->hi, 0.05f) != nullptr;
                    const float d = std::hypot(g.centerX(x) - cx, g.centerZ(z) - cz) + (inner ? 0 : 5);
                    if (d < best) { best = d; out[0] = g.centerX(x); out[1] = s->hi; out[2] = g.centerZ(z); }
                }
        return true;
    }

    // A home with no spawn gets one ("Auto spawn": Auto-generate places it again): where Frame Home would put you
    // (src/spawn_pick.h: level open floor with room round it, the origin when that's on the area), facing the widest
    // view; else the middle of the main floor. True: one was added.
    bool addAutoSpawn(const WalkGrid& g) {
        if (!scene || !scene->world.spawns.empty()) return false;
        WorldPoint p;
        p.name = "Auto spawn";
        if (!spawnpick::pick(g, p.pos, p.yaw)) {
            if (!walkMiddle(g, p.pos)) return false;
            p.yaw = spawnpick::bestFacing(g, p.pos[0], p.pos[1], p.pos[2]);
        }
        scene->world.spawns.push_back(p);
        return true;
    }

    void autoGenerate() {
        if (!scene) return;
        AutoReport r;
        pushWorldUndo();
        HomeWorld& w = scene->world;
        w.walkNone = false;   // (the navmesh, deleted: made again)
        const size_t n0 = w.colliders.size();
        w.colliders.erase(std::remove_if(w.colliders.begin(), w.colliders.end(), [](const WorldCollider& c) { return isAuto(c.name); }), w.colliders.end());
        r.replaced = static_cast<int>(n0 - w.colliders.size());
        w.spawns.erase(std::remove_if(w.spawns.begin(), w.spawns.end(), [](const WorldPoint& p) { return p.name == "Auto spawn"; }), w.spawns.end());
        // the walls, seats and hotspots it made last time go too (yours stay)
        auto autoPoint = [](const WorldPoint& p) { return isAuto(p.name); };
        w.seats.erase(std::remove_if(w.seats.begin(), w.seats.end(), autoPoint), w.seats.end());
        w.hotspots.erase(std::remove_if(w.hotspots.begin(), w.hotspots.end(), autoPoint), w.hotspots.end());
        // First what's grass: labelled Walk through (its Collision in the Object tab, as by hand), so the navmesh made
        // next leaves it out. Not one you gave a Collision yourself.
        for (const Object& o : objects)
            if (!o.deleted && surfaceMode(o) == kSurfNone && isGrassObject(o)) { makeSurface(o, kSurfTrigger); ++r.grass; }
        for (const Object& o : objects) if (!o.deleted && surfaceIndex(o) >= 0) ++r.kept;
        const auto t0 = std::chrono::steady_clock::now();
        {   // Everything that can be a floor is one: a mesh you stand on somewhere (the floor, stairs, a rug, a deck,
            // terrain) is a Surface, walkable where it's flat enough. Everything else (furniture, vases, plants in
            // pots, lamps: the random objects) gets a Collider, so you don't walk through it and never stand on it.
            // Not the ones you gave a surface, a vista's (scenery), or see-through and cut-out ones (glass, foliage:
            // the bake keeps them blocking but never floor already).
            // (grass, ferns, flowers and bushes drawn solid are cut-out to the bake, as plants: walked through when low,
            // never floor, so they're left alone here too; the home's own ground, terrain and floors are surfaces)
            // (a home with its own collision, Meta's colliders, is walked on that: nothing's added to its objects; what
            // it drew without collision is walked through)
            const bool homeCollision = w.hasHomeCollision();
            r.homeColliders = 0;
            if (homeCollision) for (const WorldCollider& c : w.colliders) r.homeColliders += c.home && c.role != WorldCollider::Trigger;
            std::vector<char> plain(scene->meshes.size(), 0), plant(scene->meshes.size(), 0);
            for (const WalkSource& src : drawnNow())
                if (src.tag >= 0 && static_cast<size_t>(src.tag) < plain.size()) {
                    plain[src.tag] = !src.noFloor && !src.cutout;
                    plant[src.tag] = src.cutout && !scene->meshes[src.tag].alphaTest && !scene->meshes[src.tag].useBlend;
                }
            for (const Object& o : objects) if (!o.deleted && !o.hidden && o.scene >= 0 && plant[o.scene]) ++r.plants;
            // A mesh is a floor where its faces that face up lie on the floors the area has (in reach or not), at
            // least 0.1 m² of them: by shape, not by which mesh the bake credits (a home's own collision mesh often
            // lies exactly on its drawn floor).
            WalkReport fr;
            const std::shared_ptr<const WalkGrid> g0 = bakeWalk(walkEdit, &fr);
            auto onFloor = [&](const float* p) {
                int cx, cz;
                if (!g0 || !g0->cellOf(p[0], p[2], cx, cz)) return false;
                for (const WalkSpan* q = g0->begin(cx, cz); q != g0->end(cx, cz); ++q)
                    if ((q->flags & (kWalkOk | kWalkNear | kWalkUnreached)) && std::fabs(q->hi - p[1]) <= 0.08f) return true;
                return false;
            };
            for (const Object& o : objects) {
                if (homeCollision || o.deleted || o.hidden || surfaceIndex(o) >= 0 || !canBeSurface(o) || !plain[o.scene]) continue;
                std::vector<u32> all;
                for (size_t t = 0; t + 2 < scene->meshes[o.scene].indices.size(); t += 3) all.push_back(static_cast<u32>(t));
                double floorArea = 0;
                worldTris(o, [&](size_t, const float* a, const float* b, const float* c, const float* n, float area) {
                    if (floorArea >= 0.1 || std::fabs(n[1]) < 0.866f) return;
                    const float m[3] = {(a[0] + b[0] + c[0]) / 3, (a[1] + b[1] + c[1]) / 3, (a[2] + b[2] + c[2]) / 3};
                    if (onFloor(m)) floorArea += area;
                    else if (area > 0.05f) {                           // a big face: where its corners are, too
                        int on = 0;
                        for (const float* v : {a, b, c}) {
                            const float q[3] = {v[0] * 0.8f + m[0] * 0.2f, v[1] * 0.8f + m[1] * 0.2f, v[2] * 0.8f + m[2] * 0.2f};
                            on += onFloor(q);
                        }
                        floorArea += area * on / 3;
                    }
                });
                const bool named = walkNameIsGround(o.label);          // (Meta's floor is a floor, reached or not)
                const bool floor = floorArea >= 0.1 || named;
                r.grounds += named;
                w.colliders.push_back(surfacePart(o, all, floor ? WorldCollider::Solid : WorldCollider::Object,
                                                  std::string(kAutoPrefix) + (floor ? "surface · " : "collider · ") + o.label));
                ++(floor ? r.objects : r.colliders);
            }
        }
        if (w.spawns.empty()) {                                        // a start with room round it, facing the view
            WalkReport rep;
            std::shared_ptr<const WalkGrid> g = bakeWalk(walkEdit, &rep);
            r.spawnAdded = g && addAutoSpawn(*g);
        }
        walkSaveNext = true;
        rebakeWalk();
        r.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
        r.walk = walkReport;
        r.ok = walkShown && walkShown->any();
        if (!r.ok) {                                                   // nothing to stand on: change nothing
            scene->world = *undo.back().world;
            undo.pop_back();
            walkPending = true;
        }
        autoReport = r;
        autoSummaryOpen = true;
        worldReplaced();
        wKind = wIndex = -1;
    }

    // What stops you at the area's edges, by kind of object (the summary and the panel).
    struct WalkBlame { int objects[kCategoryCount + 1] = {}; std::string names[kCategoryCount + 1]; int homeShapes = 0; float ledges = 0; };
    WalkBlame walkBlame(const WalkReport& rep) const {
        WalkBlame b;
        std::vector<int> objOf(scene->meshes.size(), -1);
        for (size_t i = 0; i < objects.size(); ++i) if (objects[i].scene >= 0 && objects[i].scene < static_cast<int>(objOf.size())) objOf[objects[i].scene] = static_cast<int>(i);
        std::set<int> seen;
        for (const auto& bl : rep.blockers) {
            int obj = -1;
            const int t = bl.first;
            if (t < static_cast<int>(scene->meshes.size())) obj = objOf[t];
            else if (t - scene->meshes.size() < scene->world.colliders.size()) {
                const WorldCollider& c = scene->world.colliders[t - scene->meshes.size()];
                for (size_t i = 0; i < objects.size() && obj < 0; ++i) if (!c.mesh.empty() && objectKey(objects[i]) == c.mesh) obj = static_cast<int>(i);
                if (obj < 0) { ++b.homeShapes; continue; }
            }
            if (obj < 0 || !seen.insert(obj).second) continue;
            const int cat = std::clamp(objects[obj].category, 0, kCategoryCount - 1);
            if (b.objects[cat]++ < 3) b.names[cat] += (b.names[cat].empty() ? "" : ", ") + objects[obj].label;
        }
        b.ledges = rep.ledgeCells * (walkShown ? walkShown->p.cell : 0.1f);
        return b;
    }

    // The result, with its own Undo (the whole run is one step).
    void autoSummaryWindow() {
        const char* title = "Navmesh";
        if (autoSummaryOpen) { ImGui::OpenPopup(title); autoSummaryOpen = false; }
        autoUndoAt = autoDoneAt = ImVec2(-1, -1);
        const ImGuiIO& io = ImGui::GetIO();
        // Centred every frame, not only as it appears: its report settles its height over the first frames, and a popup
        // placed before that grew past the bottom of a short window (Done and Undo out of reach).
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) return;
        const AutoReport& r = autoReport;
        auto swatch = [&](uint32_t c) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float s = ImGui::GetTextLineHeight();
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, p.y + s * 0.15f), ImVec2(p.x + s * 0.7f, p.y + s * 0.85f), col(c), 2 * scale);
            ImGui::Dummy(ImVec2(s * 0.7f, s));
            ImGui::SameLine();
        };
        if (!r.ok) {
            ImGui::TextUnformatted("No walkable floor found: nothing level with headroom over it near the start.");
            ImGui::TextDisabled("Nothing was changed. Mark the floor's objects with Surface › Floor, or add a spawn point on it.");
            if (ImGui::Button("OK", ImVec2(dialogButtonW(), 0))) ImGui::CloseCurrentPopup();
            autoDoneAt = ImVec2((ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f, (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f);
            ImGui::EndPopup();
            return;
        }
        const WalkReport& w = r.walk;
        // The report scrolls inside the window when the window is short; Done and Undo stay below it, always in view.
        const ImGuiStyle& style = ImGui::GetStyle();
        const float buttonsH = ImGui::GetFrameHeightWithSpacing() + style.ItemSpacing.y * 2;
        const float titleH = ImGui::GetFontSize() + style.FramePadding.y * 2;
        // never more than about two thirds of the window high or nine tenths wide (a small window, a big UI scale):
        // past that the report scrolls
        const float maxReportH = std::max(120.0f * scale, std::min(io.DisplaySize.y * 0.65f, io.DisplaySize.y - titleH - buttonsH - style.WindowPadding.y * 2 - 40 * scale));
        const float reportW = std::max(240.0f * scale, std::min(490.0f * scale, io.DisplaySize.x * 0.9f - style.WindowPadding.x * 2));
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, maxReportH));
        ImGui::BeginChild("report", ImVec2(reportW, 0), ImGuiChildFlags_AutoResizeY);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + reportW - 20 * scale);
        swatch(0x2ec756);
        ImGui::Text("You can walk on %.0f m²%s", w.walkArea, w.areas > 1 ? ("  (" + std::to_string(w.areas) + " separate areas)").c_str() : "");
        if (w.bridgedArea > 0.05) { swatch(0x1a8cff); ImGui::Text("%.1f m² of seams and small gaps bridged (up to %.0f cm across)", w.bridgedArea, walkEdit.gap * 100); }
        swatch(0xff7314);
        ImGui::TextUnformatted("Edges: you stop a body's width from these");
        const WalkBlame b = walkBlame(w);
        ImGui::Indent(22 * scale);
        static const char* kCatHow[kCategoryCount] = {"walls & architecture", "furniture & props", "plants", "lights & glow", "terrain & water", "sky"};
        for (int c = 0; c < kCategoryCount; ++c)
            if (b.objects[c]) ImGui::Text("%d %s%s", b.objects[c], kCatHow[c], b.names[c].empty() ? "" : ("  ·  " + b.names[c] + (b.objects[c] > 3 ? "…" : "")).c_str());
        if (b.homeShapes) ImGui::Text("%d of the home's own collision shapes", b.homeShapes);
        if (b.ledges > 0.5f) ImGui::Text("%.0f m of ledges and drops (higher than a %.0f cm step)", b.ledges, walkEdit.step * 100);
        ImGui::Unindent(22 * scale);
        if (r.spawnAdded) { swatch(kShowColors[kShowSpawns]); ImGui::TextUnformatted("A spawn point on open floor, facing the widest view"); }
        if (r.walls) { swatch(kShowColors[kShowWalls]); ImGui::Text("%d wall%s on the room's walls and round its open edges", r.walls, r.walls == 1 ? "" : "s"); }
        if (r.objects) { swatch(kShowColors[kShowSolidMeshes]); ImGui::Text("%d floor mesh%s made surfaces: walkable where flat, blocking where too steep", r.objects, r.objects == 1 ? "" : "es"); }
        if (r.colliders) { swatch(kRoleColors[WorldCollider::Object]); ImGui::Text("%d object%s given a collider: you don't walk through %s", r.colliders, r.colliders == 1 ? "" : "s", r.colliders == 1 ? "it" : "them"); }
        if (r.homeColliders) ImGui::Text("Walked on the home's own collision (%d colliders its makers set up): objects without any are walked through", r.homeColliders);
        if (r.grounds) ImGui::TextDisabled("   (%d of the surfaces named as ground, terrain or floor by the home's makers: kept as floor)", r.grounds);
        if (r.grass) { swatch(kShowColors[kShowTriggers]); ImGui::Text("%d grass object%s labelled Walk through: the navmesh leaves %s out", r.grass, r.grass == 1 ? "" : "s", r.grass == 1 ? "it" : "them"); }
        if (r.plants) ImGui::TextDisabled("   %d plant%s (grass, ferns, flowers, bushes) left as plants: walked through up to 1 m tall, never floor", r.plants, r.plants == 1 ? "" : "s");
        if (r.seats) { swatch(kShowColors[kShowSeats]); ImGui::Text("%d seat%s on the chairs, sofas and stools it found", r.seats, r.seats == 1 ? "" : "s"); }
        if (r.hotspots) { swatch(kShowColors[kShowHotspots]); ImGui::Text("%d teleport hotspot%s spread over the floor", r.hotspots, r.hotspots == 1 ? "" : "s"); }
        if (r.walls + r.objects + r.colliders + r.seats + r.hotspots) ImGui::TextDisabled("They're all named \"Auto …\" in the World list: edit or delete any; running it again replaces them.");
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, hex(kDim));
        if (r.kept) ImGui::Text(r.kept == 1 ? "1 object keeps the surface you gave it (Surface or Walk through)" : "%d objects keep the surfaces you gave them (Surface or Walk through)", r.kept);
        if (r.replaced) ImGui::Text("Replaced %d surfaces from the last run", r.replaced);
        ImGui::Text("Step %.0f cm · headroom %.2f m · body radius %.0f cm · baked in %.0f ms", walkEdit.step * 100, walkEdit.headroom, walkEdit.radius * 100, r.ms);
        ImGui::PopStyleColor();
        ImGui::Spacing();
        ImGui::TextDisabled("Saved with the home: Frame Home walks exactly this. It updates as you edit; fix any object with its Surface buttons (or right-click it).");
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
        ImGui::Spacing();
        if (ImGui::Button("Done", ImVec2(dialogButtonW(), 0))) ImGui::CloseCurrentPopup();
        autoDoneAt = ImVec2((ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f, (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f);
        ImGui::SameLine();
        if (ImGui::Button("Undo", ImVec2(dialogButtonW(), 0))) { step(undo, redo); ImGui::CloseCurrentPopup(); }
        autoUndoAt = ImVec2((ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f, (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f);
        ImGui::EndPopup();
    }

    // Navmesh: what Frame Home walks. Where it comes from and how big, the buttons that make and change it, its
    // pieces, which of it the view shows, and how it's worked out from the home.
    void navmeshTab() {
        if (!scene) { hint("Open a home to start."); return; }
        const WalkReport& w = walkReport;
        HomeWorld& world = scene->world;
        int pieces = 0;
        for (const WorldCollider& c : world.colliders) pieces += c.role == WorldCollider::Navmesh;
        const bool none = world.walkNone && !pieces;
        const bool meta = !pieces && (world.hasHomeCollision() || (world.useHomeCollision && !metaNavmeshMeshes(*scene).empty()));
        if (section("NAVMESH")) {
            fieldLabel("Source");
            ImGui::TextColored(hex(kRoleColors[WorldCollider::Navmesh]), "%s", none ? "None" : pieces ? "Your pieces" : meta ? "Meta's" : "Worked out");
            tip(walkSaved() ? "Saved with the home: Frame Home walks exactly this" : "Frame Home works out the same from the home when it loads it");
            ImGui::SameLine();
            if (none) ImGui::TextDisabled("nothing is walkable");
            else if (!walkShown) ImGui::TextDisabled("working it out…");
            else ImGui::TextDisabled("%.0f m²%s", w.walkArea, w.areas > 1 ? (" in " + std::to_string(w.areas) + " areas").c_str() : "");
            const bool editingNav = meshEdit.active() && meshEdit.collider() >= 0 && meshEdit.collider() < static_cast<int>(world.colliders.size()) &&
                                    world.colliders[meshEdit.collider()].role == WorldCollider::Navmesh;
            buttonRow(3);
            if (rowButton("Draw", "Draw a piece by its corners on the floor (settings in the Tool tab); again to stop", true, navDrawing ? Look::On : Look::Plain,
                          static_cast<int>(ToolIcon::DrawFloor))) {
                if (navDrawing) stopNavDraw(); else startNavDraw();
            }
            if (rowButton("Edit", kMakeNavmeshTip, !none, editingNav ? Look::On : Look::Plain, static_cast<int>(ToolIcon::MeshData))) {
                if (meshEdit.active()) meshEdit.end(); else editNavmesh();
            }
            if (rowButton("Add Square", "A new 2 m square piece on the floor where you're looking, to edit or extrude (E)")) addNavmesh();
            buttonRow(3);
            if (rowButton("Auto-generate", "Labels the grass Walk through, then works the navmesh out from everything solid in the home and saves it (one\n"
                                           "undo step): floors you can reach with headroom; furniture, railings and walls block; steps up to the step height connect."))
                autoGenerate();
            if (rowButton("Use Meta's", hasMetaNavmesh(*scene, world) ? "Back to the navmesh this home's makers shipped, in place of yours (one undo step)"
                                                                      : "This home has no navmesh of Meta's: its navmesh is worked out from its meshes",
                          hasMetaNavmesh(*scene, world)))
                useMetaNavmesh();
            if (rowButton("Delete", kResetWalkTip, !none, Look::Danger)) resetWalk();
        }
        if (pieces && section("PIECES")) {
            auto xf = [](const float* m, float x, float y, float z, float* o) { for (int k = 0; k < 3; ++k) o[k] = m[k] * x + m[4 + k] * y + m[8 + k] * z + m[12 + k]; };
            const float bw = ImGui::GetFrameHeight(), gap = 2 * scale;
            for (size_t i = 0; i < world.colliders.size(); ++i) {
                const WorldCollider& c = world.colliders[i];
                if (c.role != WorldCollider::Navmesh) continue;
                ImGui::PushID(static_cast<int>(i));
                const bool sel = wKind == kCollider && wIndex == static_cast<int>(i);
                double area = 0;
                for (size_t t = 0; t + 2 < c.indices.size(); t += 3) {
                    float pa[3], pb[3], pc[3];
                    xf(c.world, c.positions[c.indices[t] * 3], c.positions[c.indices[t] * 3 + 1], c.positions[c.indices[t] * 3 + 2], pa);
                    xf(c.world, c.positions[c.indices[t + 1] * 3], c.positions[c.indices[t + 1] * 3 + 1], c.positions[c.indices[t + 1] * 3 + 2], pb);
                    xf(c.world, c.positions[c.indices[t + 2] * 3], c.positions[c.indices[t + 2] * 3 + 1], c.positions[c.indices[t + 2] * 3 + 2], pc);
                    area += 0.5 * std::fabs((pb[0] - pa[0]) * (pc[2] - pa[2]) - (pb[2] - pa[2]) * (pc[0] - pa[0]));
                }
                char label[160];
                std::snprintf(label, sizeof label, "%s  ·  %.1f m², %zu faces", c.name.empty() ? "Navmesh" : c.name.c_str(), area, c.indices.size() / 3);
                const float rowW = std::max(1.0f, ImGui::GetContentRegionAvail().x - bw - gap);
                ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
                const bool picked = ImGui::Selectable(label, sel, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(rowW, bw));
                ImGui::PopStyleVar();
                if (picked) {
                    selected = splatSel = -1; walkAreaPicked = false; wAlso.clear(); wKind = kCollider; wIndex = static_cast<int>(i);
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) { meshEdit.end(); toggleMeshEdit(); }
                }
                tip("Click to select it, double-click to edit its corners (Tab)");
                ImGui::SameLine(0, gap);
                if (listButton("x", "✕", "Delete this piece (the last one: no navmesh)")) {
                    meshEdit.end(); wAlso.clear(); wKind = kCollider; wIndex = static_cast<int>(i); deleteWorld(); ImGui::PopID(); break;
                }
                ImGui::PopID();
            }
        }
        if (section("VIEWPORT DISPLAY", false, &showWorld, "The world layer over the view (W)")) {
            static const int kCats[3] = {kShowWalkArea, kShowSteps, kShowUnreached};
            static const char* kTips[3] = {"Where you can walk, green", "Steps you walk up and ledges you can't", "Floors nobody can get to, grey"};
            for (int k = 0; k < 3; ++k) {
                bool v = showCat[kCats[k]];
                if (fieldCheck(kShowNames[kCats[k]], &v, kTips[k])) { showCat[kCats[k]] = v; if (v) showWorld = true; }
            }
        }
        if (section("SETTINGS", false)) {
            if (pieces) hint("Only Auto-generate uses these: your pieces are walked as they are.");
            int homeColliders = 0;
            for (const WorldCollider& c : world.colliders) homeColliders += c.home && c.role != WorldCollider::Trigger;
            if (homeColliders) {
                bool use = world.useHomeCollision;
                char t[400];
                std::snprintf(t, sizeof t, "On: you walk on the floors and walls this home's makers set up (%d colliders, their invisible walls too);\n"
                                           "what they drew without any (a vase, leaves, a lamp) is walked through.\n"
                                           "Off: those are removed, and the navmesh is made from the home's meshes instead.", homeColliders);
                if (fieldCheck("Use Meta's Floor", &use, t)) {
                    pushWorldUndo();
                    world.useHomeCollision = use;
                    dirty = worldEdited = true;
                    updateTitle();
                    walkSettingsChanged();
                }
            }
            struct Preset { const char* name; const char* tip; WalkParams p; };
            static const Preset presets[3] = {
                {"Open", "Walk close to things, up higher steps and over wider gaps: small rooms, cluttered homes.", [] { WalkParams p; p.radius = 0.05f; p.gap = 0.35f; p.step = 0.45f; p.headroom = 1.4f; return p; }()},
                {"Standard", "Frame Home's defaults.", WalkParams{}},
                {"Careful", "Keep well clear of edges, low steps only, only bridge seams.", [] { WalkParams p; p.radius = 0.25f; p.gap = 0.15f; p.step = 0.2f; p.headroom = 1.8f; return p; }()}};
            static const char* names[3] = {presets[0].name, presets[1].name, presets[2].name};
            static const char* tips[3] = {presets[0].tip, presets[1].tip, presets[2].tip};
            int on = -1;
            for (int i = 0; i < 3; ++i) {
                const WalkParams& pr = presets[i].p;
                if (std::fabs(pr.step - walkEdit.step) < 1e-4f && std::fabs(pr.radius - walkEdit.radius) < 1e-4f && std::fabs(pr.gap - walkEdit.gap) < 1e-4f &&
                    std::fabs(pr.headroom - walkEdit.headroom) < 1e-4f)
                    on = i;
            }
            fieldLabel("Preset");
            if (const int k = segmented("##preset", names, 3, on, tips); k >= 0 && k != on) { pushWorldUndo(); walkEdit = presets[k].p; walkSettingsChanged(); }
            walkSliding = false;
            auto slider = [&](const char* name, float* v, float lo, float hi, float unit, const char* fmt, const char* tipText) {
                fieldLabel(name);
                float shown = *v * unit;
                const bool changed = ImGui::SliderFloat((std::string("##walk") + name).c_str(), &shown, lo * unit, hi * unit, fmt);
                if (ImGui::IsItemActivated()) pushWorldUndo();
                tip(tipText);
                walkSliding |= ImGui::IsItemActive();
                if (changed) { *v = shown / unit; walkSettingsChanged(); }
            };
            slider("Step up", &walkEdit.step, 0.05f, 0.6f, 100, "%.0f cm", "The highest step you walk up or down. Higher is a ledge: you can't climb it or walk off it.");
            slider("Headroom", &walkEdit.headroom, 1.0f, 2.4f, 1, "%.2f m", "The clear height a floor needs. Lower than this under something (a table, a shelf, a low beam): not walkable.");
            // (Meta's floor is walked as it is: no body radius taken off it, no seams bridged, walkgrid.h homeFloor)
            const bool metaFloor = world.hasHomeCollision();
            const char* offTip = "Off while Use Meta's Floor is on: its floor is walked exactly as it is";
            ImGui::BeginDisabled(metaFloor);
            slider("Body radius", &walkEdit.radius, 0.0f, 0.5f, 100, "%.0f cm", metaFloor ? offTip : "How close you get to walls, furniture and ledges.");
            slider("Bridge gaps", &walkEdit.gap, 0.0f, 0.6f, 100, "%.0f cm", metaFloor ? offTip
                                                                                       : "Seams and holes in the floor up to this wide are walked over (at the floor's height), so you never drop into a crack.");
            ImGui::EndDisabled();
        }
    }

    // Scene > What Nobody Can See: the Trim button, what it did, Put Back, the red view, trimming when saving.
    void trimPanel() {
        const bool canPutBack = !untrimmed.empty() && !trimJob;
        buttonRow(canPutBack ? 2 : 1);
        if (rowButton(trimJob ? "Trimming…" : "Trim What Can't Be Seen",
                      "Takes out the parts nobody can see from anywhere they can walk, sit or teleport to (the backs of walls, under\n"
                      "floors, the insides of things) and the back of anything only ever seen from the front. It looks the same from\n"
                      "everywhere you can be, and the headset draws less. A minute or two; saved with the home.",
                      !trimJob && !uploading))
            startTrim();
        if (canPutBack && rowButton("Put Back", "Everything trimming took out comes back")) putBackTrimmed();
        if (trimJob || !trimStatus.empty()) hint(trimJob ? "Finding what can't be seen from anywhere you can be…" : trimStatus.c_str());
        if (fieldCheck("Show Trimmed", &showTrimmed, "Red, where it was. None of it shows from anywhere you can stand: fly behind walls, under floors\n"
                                                     "or outside the home to see it."))
            walkGuideDirty = true;
        if (fieldCheck("Trim When Saving", &trimOnSave, "Each save leaves out what nobody can see, the same way (the home open here stays as it is).\n"
                                                        "Saving takes a minute or two longer. Autosaved versions aren't trimmed."))
            if (FILE* f = platform::openFile((dataDir() / L"trim-on-save.txt").c_str(), "wb")) { std::fputs(trimOnSave ? "1\n" : "0\n", f); std::fclose(f); }
    }

    // Mesh surfaces get their pivot at their centre (Meta's and geometry ones come in world space, which put the
    // gizmo at the world origin). The triangles stay exactly where they were.
    static void recenterMesh(WorldCollider& c) {
        if (c.kind != WorldCollider::Mesh || !c.mesh.empty() || c.positions.size() < 3) return;
        static const float I[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        if (std::memcmp(c.world, I, 64) != 0) return;   // already in its own frame (Meta's colliders: the mesh's vertices as-is)
        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
        for (size_t v = 0; v + 2 < c.positions.size(); v += 3)
            for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], c.positions[v + k]); hi[k] = std::max(hi[k], c.positions[v + k]); }
        const float ctr[3] = {(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f};
        if (std::fabs(ctr[0]) + std::fabs(ctr[1]) + std::fabs(ctr[2]) < 1e-4f) return;
        for (size_t v = 0; v + 2 < c.positions.size(); v += 3)
            for (int k = 0; k < 3; ++k) c.positions[v + k] -= ctr[k];
        float t[16], nw[16];
        translation(t, ctr[0], ctr[1], ctr[2]);
        mul(c.world, t, nw);
        std::memcpy(c.world, nw, 64);
    }

    void prepareWorld() {
        if (!scene) return;
        for (WorldCollider& c : scene->world.colliders) recenterMesh(c);
    }

    float fieldPivot[16] = {};              // an Object field being dragged: the pivot before it (its undo step)
    bool fieldPivotPushed = false;
    void pushUndo(size_t i, const float* pivotBefore = nullptr) {
        UndoStep u;
        u.object = i;
        std::memcpy(u.pivot, pivotBefore ? pivotBefore : objects[i].pivot, 64);
        u.hidden = objects[i].hidden;
        u.deleted = objects[i].deleted;
        u.group = undoGroup;
        undo.push_back(u);
        redo.clear();
        dirty = true;
        updateTitle();
    }

    // ── World layer (spawns, seats, hotspots, walls, walkable areas) ──

    int worldCount(int kind) const {
        if (!scene) return 0;
        const HomeWorld& w = scene->world;
        switch (kind) {
            case kSpawn: return static_cast<int>(w.spawns.size());
            case kSeat: return static_cast<int>(w.seats.size());
            case kHotspot: return static_cast<int>(w.hotspots.size());
            case kCollider: return static_cast<int>(w.colliders.size());
            case kGravity: return static_cast<int>(w.gravity.size());
            case kAppSpot: return static_cast<int>(appSpots.size());
            default: return 0;
        }
    }

    int worldCat(int kind, int i) const {
        switch (kind) {
            case kSpawn: return kShowSpawns;
            case kSeat: return kShowSeats;
            case kHotspot: return kShowHotspots;
            case kGravity: return kShowGravity;
            case kAppSpot: return kShowAppSpots;
            default: {
                const WorldCollider& c = scene->world.colliders[i];
                if (c.role == WorldCollider::Navmesh) return kShowWalkArea;
                if (c.role == WorldCollider::Trigger) return kShowTriggers;
                if (c.role == WorldCollider::Floor || c.role == WorldCollider::Walkable) return kShowFloors;
                if ((c.role == WorldCollider::Solid || c.role == WorldCollider::Object) && c.kind == WorldCollider::Mesh) return kShowSolidMeshes;
                return kShowWalls;
            }
        }
    }

    bool* worldHidden(int kind, int i) {
        if (WorldPoint* p = worldPoint(kind, i)) return &p->hidden;
        if (kind == kCollider) return &scene->world.colliders[i].hidden;
        if (kind == kGravity) return &scene->world.gravity[i].hidden;
        if (kind == kAppSpot) return &appSpots[i].hidden;
        return nullptr;
    }

    // Drawn and clickable in the viewport.
    bool worldShown(int kind, int i) {
        if (!showWorld) return false;
        if (isolating) return kind == isoKind && i == isoIndex;
        const bool* h = worldHidden(kind, i);
        return showCat[worldCat(kind, i)] && !(h && *h);
    }

    WorldPoint* worldPoint(int kind, int i) {
        HomeWorld& w = scene->world;
        std::vector<WorldPoint>* v = kind == kSpawn ? &w.spawns : kind == kSeat ? &w.seats : kind == kHotspot ? &w.hotspots : nullptr;
        return v && i >= 0 && i < static_cast<int>(v->size()) ? &(*v)[i] : nullptr;
    }

    std::string worldName(int kind, int i) {
        if (WorldPoint* p = worldPoint(kind, i)) return p->name.empty() ? std::string(kWorldNames[kind]) + " " + std::to_string(i + 1) : p->name;
        if (kind == kCollider) {
            const WorldCollider& c = scene->world.colliders[i];
            static const char* shape[] = {"box", "sphere", "capsule", "mesh"};
            return (c.name.empty() ? std::string("surface ") + std::to_string(i + 1) : c.name) + " (" + shape[std::clamp(c.kind, 0, 3)] + ")";
        }
        if (kind == kGravity) {
            const WorldGravity& g = scene->world.gravity[i];
            return (g.name.empty() ? "gravity " + std::to_string(i + 1) : g.name) + " (" + kGravityNames[std::clamp(g.kind, 0, 2)] + ")";
        }
        if (kind == kAppSpot) {
            const AppSpot& a = appSpots[i];
            return (a.name.empty() ? "App spot " + std::to_string(i + 1) : a.name) + (a.snap ? " (snap zone)" : "");
        }
        return {};
    }

    // An item's frame for the gizmo (points: position + yaw; shapes: their own matrix). False: not movable.
    bool worldMatrix(int kind, int i, float* m) {
        if (WorldPoint* p = worldPoint(kind, i)) {
            const float c = std::cos(p->yaw), sn = std::sin(p->yaw);
            const float r[16] = {c, 0, -sn, 0, 0, 1, 0, 0, sn, 0, c, 0, p->pos[0], p->pos[1], p->pos[2], 1};
            std::memcpy(m, r, 64);
            return true;
        }
        if (kind == kCollider) {
            WorldCollider& c = scene->world.colliders[i];
            if (!c.mesh.empty()) return false;   // follows its object: move the object
            recenterMesh(c);
            std::memcpy(m, c.world, 64);
            return true;
        }
        if (kind == kGravity) { std::memcpy(m, scene->world.gravity[i].world, 64); return true; }
        if (kind == kAppSpot) { std::memcpy(m, appSpots[i].world, 64); return true; }
        return false;
    }

    // Splits a frame into its rotation + translation (out) and per-axis scale.
    static void unscale(const float* in, float* out, float* sc) {
        std::memcpy(out, in, 64);
        for (int k = 0; k < 3; ++k) {
            sc[k] = std::sqrt(in[k * 4] * in[k * 4] + in[k * 4 + 1] * in[k * 4 + 1] + in[k * 4 + 2] * in[k * 4 + 2]);
            if (sc[k] > 1e-6f) for (int r = 0; r < 3; ++r) out[k * 4 + r] /= sc[k];
        }
    }

    // From the gizmo. Shapes stay unscaled frames: scaling resizes them (box size, radius, panel size) from their
    // size when the drag began, so the gizmo's running scale never compounds. Meshes keep the scale in their frame.
    void setWorldMatrix(int kind, int i, const float* m) {
        if (WorldPoint* p = worldPoint(kind, i)) {
            p->pos[0] = m[12]; p->pos[1] = m[13]; p->pos[2] = m[14];
            p->yaw = std::atan2(m[8], m[10]);
        } else if (kind == kCollider) {
            WorldCollider& c = scene->world.colliders[i];
            if (c.kind == WorldCollider::Mesh) { std::memcpy(c.world, m, 64); return; }
            const WorldCollider& b = i < static_cast<int>(dragBase.colliders.size()) ? dragBase.colliders[i] : c;
            float sc[3];
            unscale(m, c.world, sc);
            if (c.kind == WorldCollider::Box) for (int k = 0; k < 3; ++k) c.half[k] = std::max(0.01f, b.half[k] * sc[k]);
            else if (c.kind == WorldCollider::Sphere) c.radius = std::max(0.01f, b.radius * (sc[0] + sc[1] + sc[2]) / 3);
            else { c.radius = std::max(0.01f, b.radius * (sc[0] + sc[2]) * 0.5f); c.length = std::max(0.0f, b.length * sc[1]); }
        } else if (kind == kGravity) {   // scaling resizes the region (box) or the pull (planet)
            WorldGravity& g = scene->world.gravity[i];
            const WorldGravity& b = i < static_cast<int>(dragBase.gravity.size()) ? dragBase.gravity[i] : g;
            float sc[3];
            unscale(m, g.world, sc);
            if (g.kind == WorldGravity::Planet) g.radius = std::max(0.5f, b.radius * (sc[0] + sc[1] + sc[2]) / 3);
            else for (int k = 0; k < 3; ++k) g.half[k] = std::max(0.1f, b.half[k] * sc[k]);
        } else if (kind == kAppSpot) {   // scaling resizes it (width, height), from its size when the drag began
            AppSpot& a = appSpots[i];
            const AppSpot& b = i < static_cast<int>(dragSpots.size()) ? dragSpots[i] : a;
            float sc[3];
            unscale(m, a.world, sc);
            for (int k = 0; k < 2; ++k) a.size[k] = std::clamp(b.size[k] * sc[k], 0.2f, 8.0f);
            worldEdited = dirty = true;
        }
    }
    std::vector<AppSpot> dragSpots;     // the app spots when a gizmo drag began (scaling resizes from these)
    bool spotFieldPushed = false;       // the Size field's undo step is taken (once per drag of it)

    // World > Add > App Spot: on the wall or surface in the middle of the view, facing out of it (on a table: lying
    // on it, its top away from you); with nothing there, 2 m ahead facing you. A window-sized 1.6 x 0.9 m.
    void addAppSpot(bool snapZone) {
        if (!scene) return;
        pushWorldUndo();
        float pose[16];
        cam.pose(pose);
        const float* eye = &pose[12];
        const float fwd[3] = {-pose[8], -pose[9], -pose[10]};
        float X[3], Y[3], Z[3], at[3];
        bool placed = false;
        {
            const float px = viewPos.x + viewSize.x * 0.5f, py = viewPos.y + viewSize.y * 0.5f;
            float t;
            long tri = -1;
            const int oi = pickRay(px, py, -1, &t, &tri);
            if (oi >= 0 && tri >= 0 && t < 30) {
                const Object& o = objects[static_cast<size_t>(oi)];
                const MeshData& sm = scene->meshes[o.scene];
                const size_t t3 = static_cast<size_t>(tri);
                if (t3 + 2 < sm.indices.size()) {
                    float w[16], p[3][3];
                    mul(o.pivot, o.offset, w);
                    for (int c = 0; c < 3; ++c) point(w, &sm.positions[sm.indices[t3 + c] * 3], p[c]);
                    const float e1[3] = {p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2]}, e2[3] = {p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2]};
                    float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                    const float L = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    if (L > 1e-9f) {
                        for (float& c : n) c /= L;
                        if (n[0] * fwd[0] + n[1] * fwd[1] + n[2] * fwd[2] > 0) for (float& c : n) c = -c;   // (towards the view)
                        std::copy_n(n, 3, Z);
                        if (std::fabs(n[1]) < 0.5f) {                   // a wall: upright on it
                            const float up[3] = {0, 1, 0};
                            X[0] = up[1] * Z[2] - up[2] * Z[1]; X[1] = up[2] * Z[0] - up[0] * Z[2]; X[2] = up[0] * Z[1] - up[1] * Z[0];
                        } else {                                         // a table or floor: lying on it, its top away from you
                            float f[3] = {fwd[0], 0, fwd[2]};
                            const float fl = std::hypot(f[0], f[2]);
                            if (fl < 1e-4f) { f[0] = 0; f[2] = -1; } else { f[0] /= fl; f[2] /= fl; }
                            X[0] = f[1] * Z[2] - f[2] * Z[1]; X[1] = f[2] * Z[0] - f[0] * Z[2]; X[2] = f[0] * Z[1] - f[1] * Z[0];
                        }
                        const float xl = std::sqrt(X[0] * X[0] + X[1] * X[1] + X[2] * X[2]);
                        for (float& c : X) c /= xl;
                        Y[0] = Z[1] * X[2] - Z[2] * X[1]; Y[1] = Z[2] * X[0] - Z[0] * X[2]; Y[2] = Z[0] * X[1] - Z[1] * X[0];
                        for (int k = 0; k < 3; ++k) at[k] = eye[k] + fwd[k] * t + Z[k] * 0.01f;
                        placed = true;
                    }
                }
            }
        }
        if (!placed) {   // in the air ahead, facing you
            float f[3] = {fwd[0], 0, fwd[2]};
            const float fl = std::hypot(f[0], f[2]);
            if (fl < 1e-4f) { f[0] = 0; f[2] = -1; } else { f[0] /= fl; f[2] /= fl; }
            Z[0] = -f[0]; Z[1] = 0; Z[2] = -f[2];
            Y[0] = 0; Y[1] = 1; Y[2] = 0;
            X[0] = Y[1] * Z[2] - Y[2] * Z[1]; X[1] = Y[2] * Z[0] - Y[0] * Z[2]; X[2] = Y[0] * Z[1] - Y[1] * Z[0];
            for (int k = 0; k < 3; ++k) at[k] = eye[k] + f[k] * 2.0f;
        }
        AppSpot a;
        a.snap = snapZone;
        a.name = std::string(snapZone ? "Snap zone " : "App spot ") + std::to_string(appSpots.size() + 1);
        const float m[16] = {X[0], X[1], X[2], 0, Y[0], Y[1], Y[2], 0, Z[0], Z[1], Z[2], 0, at[0], at[1], at[2], 1};
        std::copy_n(m, 16, a.world);
        appSpots.push_back(a);
        wKind = kAppSpot;
        wIndex = static_cast<int>(appSpots.size()) - 1;
        selected = -1;
        showWorld = true;
        showCat[kShowAppSpots] = true;
    }

    // A gravity zone around the view's centre.
    void addGravity(int kind) {
        if (!scene) return;
        pushWorldUndo();
        WorldGravity g;
        g.kind = kind;
        g.name = std::string(kind == WorldGravity::Planet ? "Planet gravity " : kind == WorldGravity::Surface ? "Surface walking " : "Gravity ") +
                 std::to_string(scene->world.gravity.size() + 1);
        translation(g.world, cam.pivot[0], cam.pivot[1], cam.pivot[2]);
        g.priority = static_cast<int>(scene->world.gravity.size());   // a newer zone wins where they overlap
        scene->world.gravity.push_back(g);
        wKind = kGravity;
        wIndex = worldCount(kGravity) - 1;
        selected = -1;
    }

    // World > Add > Invisible Wall: 2 m wide and 2.5 m tall, standing on the floor where the camera looks, across
    // the view. Frame Home never draws it; it stops you (Object), and the walkable area it stands in is taken away
    // (the walk grid never stands anyone in a wall's columns).
    void addInvisibleWall() {
        if (!scene) return;
        pushWorldUndo();
        HomeWorld& w = scene->world;
        const float x = cam.pivot[0], z = cam.pivot[2];
        float y = cam.pivot[1] - 1.6f;
        {   // on the floor under the pivot when there is one
            float f;
            if (floorUnder(x, z, cam.pivot[1], f)) y = f;
        }
        float fwd[3];
        cam.forward(fwd);
        float fx = fwd[0], fz = fwd[2];
        const float fl = std::sqrt(fx * fx + fz * fz);
        if (fl < 1e-4f) { fx = 0; fz = 1; } else { fx /= fl; fz /= fl; }
        WorldCollider c;
        int n = 1;
        for (const WorldCollider& o : w.colliders) n += isInvisibleWall(o);
        c.name = "Invisible wall " + std::to_string(n);
        c.kind = WorldCollider::Box;
        c.role = WorldCollider::Object;
        c.placed = true;
        c.half[0] = 1.0f; c.half[1] = 1.25f; c.half[2] = 0.05f;
        const float m[16] = {fz, 0, -fx, 0,  0, 1, 0, 0,  fx, 0, fz, 0,  x, y + c.half[1], z, 1};   // local X across the view
        std::copy_n(m, 16, c.world);
        w.colliders.push_back(c);
        wKind = kCollider;
        wIndex = static_cast<int>(w.colliders.size()) - 1;
        selected = -1;
        walkPending = true;
    }
    static bool isInvisibleWall(const WorldCollider& c) { return c.kind != WorldCollider::Mesh && c.role == WorldCollider::Object; }

    // New items go where the camera looks, on the floor below it.
    void addWorld(int kind) {
        if (!scene) return;
        pushWorldUndo();
        HomeWorld& w = scene->world;
        const float x = cam.pivot[0], z = cam.pivot[2];
        float y = cam.pivot[1] - 1.6f;
        {   // drop onto the floor under the pivot when there is one
            float f;
            if (floorUnder(x, z, cam.pivot[1], f)) y = f;
        }
        WorldPoint p;
        p.pos[0] = x; p.pos[1] = y; p.pos[2] = z;
        p.yaw = cam.yaw;
        if (kind == kSpawn) { p.name = "Spawn " + std::to_string(w.spawns.size() + 1); w.spawns.push_back(p); }
        else if (kind == kSeat) { p.name = "Seat " + std::to_string(w.seats.size() + 1); p.pos[1] = y + 0.45f; p.exit[2] = -0.5f; autoStandUp(p); w.seats.push_back(p); }   // (stand up in front: seat-local -Z, the way its arrow points)
        else if (kind == kHotspot) { p.name = "Hotspot " + std::to_string(w.hotspots.size() + 1); w.hotspots.push_back(p); }
        else if (kind == kCollider) {
            WorldCollider c;
            int n = 1;
            for (const WorldCollider& o : w.colliders) n += o.kind != WorldCollider::Mesh && o.role == WorldCollider::Solid;
            c.name = "Surface " + std::to_string(n);
            c.kind = WorldCollider::Box;
            c.role = WorldCollider::Solid;                            // walk on its top; its sides are too steep: walls
            c.placed = true;
            c.half[0] = 1.0f; c.half[1] = 0.1f; c.half[2] = 1.0f;
            translation(c.world, x, y - 0.08f, z);
            w.colliders.push_back(c);
            wKind = kCollider;
            wIndex = combineTouching(static_cast<int>(w.colliders.size()) - 1);
            selected = -1;
            return;
        }
        wKind = kind;
        wIndex = worldCount(kind) - 1;
        selected = -1;
    }

    // Points the camera at a world item (double-click in the explorer, F).
    void frameWorld(int kind, int i) {
        float mn[3], mx[3];
        if (WorldPoint* p = worldPoint(kind, i)) {
            for (int k = 0; k < 3; ++k) { mn[k] = p->pos[k] - 1; mx[k] = p->pos[k] + 1; }
        } else if (kind == kCollider) {
            const WorldCollider& c = scene->world.colliders[i];
            for (int k = 0; k < 3; ++k) { mn[k] = 1e30f; mx[k] = -1e30f; }
            if (c.kind == WorldCollider::Mesh) {
                const std::vector<float> wp = worldMeshPositions(c);
                for (size_t v = 0; v + 2 < wp.size(); v += 3)
                    for (int k = 0; k < 3; ++k) { mn[k] = std::min(mn[k], wp[v + k]); mx[k] = std::max(mx[k], wp[v + k]); }
                if (wp.empty()) for (int k = 0; k < 3; ++k) mn[k] = mx[k] = c.world[12 + k];
            } else {
                const float r = c.kind == WorldCollider::Box ? std::max({c.half[0], c.half[1], c.half[2]}) : c.radius + c.length * 0.5f;
                for (int k = 0; k < 3; ++k) { mn[k] = c.world[12 + k] - r; mx[k] = c.world[12 + k] + r; }
            }
        } else if (kind == kGravity) {
            const WorldGravity& g = scene->world.gravity[i];
            const float r = g.kind == WorldGravity::Planet ? g.radius : std::max({g.half[0], g.half[1], g.half[2]});
            for (int k = 0; k < 3; ++k) { mn[k] = g.world[12 + k] - r; mx[k] = g.world[12 + k] + r; }
        } else if (kind == kAppSpot) {
            const AppSpot& a = appSpots[i];
            const float r = std::max(a.size[0], a.size[1]) * 0.6f;
            for (int k = 0; k < 3; ++k) { mn[k] = a.world[12 + k] - r; mx[k] = a.world[12 + k] + r; }
        } else return;
        frameBounds(mn, mx);
    }

    // Frame Home walks on the home's own geometry while no surface blocks (see walkWorld).
    bool geometryStandsIn() const {
        for (const WorldCollider& c : scene->world.colliders)
            if (c.role == WorldCollider::Solid || c.role == WorldCollider::Wall) return false;
        return true;
    }

    void deleteWorld() {
        if (!scene || wKind < 0 || wIndex < 0 || wIndex >= worldCount(wKind)) return;
        if (!wAlso.empty()) { deleteWorldSelection(); return; }
        pushWorldUndo();
        const bool hadNavmesh = scene->world.hasNavmesh();
        struct NoneIfLast {   // (the last navmesh piece deleted: no navmesh, as Delete Navmesh leaves it)
            HomeWorld& w; bool had;
            ~NoneIfLast() { if (had && !w.hasNavmesh()) w.walkNone = true; }
        } noneIfLast{scene->world, hadNavmesh};
        HomeWorld& w = scene->world;
        switch (wKind) {
            case kSpawn: w.spawns.erase(w.spawns.begin() + wIndex); break;
            case kSeat: w.seats.erase(w.seats.begin() + wIndex); break;
            case kHotspot: w.hotspots.erase(w.hotspots.begin() + wIndex); break;
            case kCollider: w.colliders.erase(w.colliders.begin() + wIndex); break;
            case kGravity: w.gravity.erase(w.gravity.begin() + wIndex); break;
            case kAppSpot: appSpots.erase(appSpots.begin() + wIndex); break;
        }
        if (isolating && isoKind == wKind) {   // keep Show Only Selected on the same item (or end it with it)
            if (isoIndex == wIndex) { isolating = false; refreshVisibility(); }
            else if (isoIndex > wIndex) --isoIndex;
        }
        wKind = wIndex = -1;
    }

    // The world layer was replaced wholesale (undo, clear, bulk surface changes): indices into it no longer
    // name the same items.
    // A surface you placed that now overlaps another one you placed becomes one with it (boxes put together into a
    // room are one surface; the faces buried inside each other go). Surfaces made from the home's objects follow their
    // object, and the home's own colliders are its: neither is combined. Returns the index the surface ends up at.
    static bool combinable(const WorldCollider& c) {
        return c.placed && c.mesh.empty() && c.role == WorldCollider::Solid && (c.kind == WorldCollider::Box || c.kind == WorldCollider::Mesh);
    }
    int combineTouching(int i) {
        auto& cs = scene->world.colliders;
        if (i < 0 || i >= static_cast<int>(cs.size()) || !combinable(cs[i])) return i;
        for (bool again = true; again;) {
            again = false;
            const std::vector<float> ti = colliderTriangles(cs[i]);
            for (int j = 0; j < static_cast<int>(cs.size()); ++j) {
                if (j == i || !combinable(cs[j]) || !surfacesTouch(ti, colliderTriangles(cs[j]))) continue;
                const int lo = std::min(i, j), hi = std::max(i, j);
                WorldCollider m = combineSurfaces(cs[lo], cs[hi]);   // named after the one placed first
                cs[lo] = std::move(m);
                cs.erase(cs.begin() + hi);
                i = lo;
                again = true;
                walkPending = true;
                break;
            }
        }
        return i;
    }

    void worldReplaced() {
        if (isolating && isoKind >= 0) { isolating = false; refreshVisibility(); }
        if (wKind >= 0 && wIndex >= worldCount(wKind)) wKind = wIndex = -1;
    }

    void pushWorldUndo() {
        if (!scene) return;
        UndoStep u = {};
        u.group = undoGroup;
        u.world = std::make_shared<HomeWorld>(scene->world);
        u.spots = std::make_shared<std::vector<AppSpot>>(appSpots);
        undo.push_back(u);
        redo.clear();
        dirty = worldEdited = true;
        scene->world.origin = "studio";
        updateTitle();
    }

    // A batch of edits (hide a folder, unhide all, revert) that undoes in one step.
    void beginBatch() { undoGroup = nextUndoGroup++; }
    void endBatch() { undoGroup = 0; }

    void step(std::vector<UndoStep>& from, std::vector<UndoStep>& to) {
        if (from.empty()) return;
        const int group = from.back().group;
        do {
            UndoStep u = from.back();
            from.pop_back();
            if (u.sound) {                                   // a sound edit: the sound as it was
                UndoStep back = {};
                back.group = group;
                back.sound = std::make_shared<SoundState>(sound);
                to.push_back(back);
                const bool same = sound.bytes == u.sound->bytes && (sound.s.homeVolume > 0) == (u.sound->s.homeVolume > 0);
                sound = *u.sound;
                if (same) { ambience.gain = sound.s.homeVolume; addedSound.gain = sound.s.volume; }   // only volumes
                else restartSounds();
                continue;
            }
            if (u.world) {                                   // a world-layer edit: swap the whole layer back
                UndoStep back = {};
                back.group = group;
                back.world = std::make_shared<HomeWorld>(scene->world);
                back.spots = std::make_shared<std::vector<AppSpot>>(appSpots);
                to.push_back(back);
                const int count = wKind >= 0 ? worldCount(wKind) : 0;
                scene->world = *u.world;
                if (u.spots) appSpots = *u.spots;
                worldEdited = true;
                // items came or went: the selected index may be another item now (Delete would delete that one)
                if (wKind >= 0 && worldCount(wKind) != count) wKind = wIndex = -1;
                worldReplaced();
                continue;
            }
            if (u.splat >= 0) { stepSplat(u, to, group); continue; }
            Object& o = objects[u.object];
            UndoStep back = {u.object, {}, o.hidden, o.deleted, group};
            std::memcpy(back.pivot, o.pivot, 64);
            to.push_back(back);
            std::memcpy(o.pivot, u.pivot, 64);
            o.hidden = u.hidden;
            o.deleted = u.deleted;
            apply(o);
            if (o.deleted && selected == static_cast<int>(u.object)) selected = -1;
        } while (group != 0 && !from.empty() && from.back().group == group);
        dirty = true;
        updateTitle();
    }

    void deleteSelected() {
        if (splatSel >= 0) { deleteSplat(static_cast<size_t>(splatSel)); return; }
        if (selected < 0) return;
        beginBatch();
        const bool floor = drawnFloorIndex(objects[selected]) >= 0;
        if (surfaceIndex(objects[selected]) >= 0 || floor) {
            pushWorldUndo();
            makeSurface(objects[selected], kSurfNone);
            if (floor) scene->world.colliders.erase(scene->world.colliders.begin() + drawnFloorIndex(objects[selected]));
        }
        pushUndo(selected);
        objects[selected].deleted = true;
        apply(objects[selected]);
        endBatch();
        selected = -1;
    }

    void toggleHidden(size_t i) {
        pushUndo(i);
        objects[i].hidden = !objects[i].hidden;
        apply(objects[i]);
    }

    // Every object back to how the home shipped (undoable).
    void revertAll() {
        beginBatch();
        for (size_t i = 0; i < objects.size(); ++i) {
            Object& o = objects[i];
            const bool gone = isPasted(o);                         // (a pasted one wasn't in the home: it goes)
            if (o.deleted == gone && !o.hidden && std::memcmp(o.pivot, o.pivot0, 64) == 0) continue;
            pushUndo(i);
            std::memcpy(o.pivot, o.pivot0, 64);
            o.deleted = gone;
            o.hidden = false;
            apply(o);
        }
        for (size_t i = 0; i < splatItems.size(); ++i) {
            SplatItem& sp = splatItems[i];
            const bool gone = i >= fileSplats;
            if (sp.deleted == gone && !sp.hidden && std::memcmp(sp.pivot, sp.pivot0, 64) == 0) continue;
            pushSplatUndo(i);
            std::memcpy(sp.pivot, sp.pivot0, 64);
            sp.deleted = gone;
            sp.hidden = false;
            applySplat(i);
        }
        endBatch();
    }

    // ── Copy and paste (Ctrl+C / Ctrl+X / Ctrl+V, Ctrl+D duplicates): whatever is selected — an object, a splat
    // object, a spawn, seat, hotspot, surface, wall or gravity zone. The copy is held here (an object's mesh with its
    // textures shared, a splat object's splats shared), and the system clipboard gets a text form of it under a
    // header of its own: world items paste from that text into another Frame Studio too, and text that isn't one is
    // ignored. Paste puts the copy where the view looks (on the floor there as the original stood on its own),
    // beside the original when that is where the view looks; Duplicate puts it beside the original. One undo step.
    static constexpr const char* kClipHeader = "Frame Studio clipboard v1 ";
    struct Clip {
        uint64_t token = 0;                 // the system clipboard's text says this while it's this copy
        std::vector<ClipMesh> meshes;
        std::vector<std::pair<HslSplatObject, SplatItem>> splats;
        HomeWorld world;                    // world items
        float centre[3] = {0, 0, 0};        // the copied thing's middle,
        float base = 0;                     // ...its bottom,
        float lift = 0;                     // ...how far that was over the floor under it,
        bool hasLift = false;               // ...(when there was one)
        float width = 1;                    // ...and how wide it is (m)
        std::string what;                   // its name, for the status bar
        bool cut = false;                   // cut (its original is gone): pasted where the view is on it, it goes back there
        bool empty() const { return meshes.empty() && splats.empty() && world.spawns.empty() && world.seats.empty() && world.hotspots.empty() &&
                                    world.colliders.empty() && world.gravity.empty(); }
    } clipboard;
    std::string testClipboard;              // the self-test's system clipboard (a test never touches yours)
    std::string clipNote;                   // "Copied Seat 2", shown in the status bar for a few seconds
    std::chrono::steady_clock::time_point clipNoteAt;
    size_t fileMeshes = 0, fileSplats = 0;  // the meshes and splat objects the home's files have (past them: pasted)
    bool isPasted(const Object& o) const { return o.scene >= static_cast<int>(fileMeshes); }

    void note(const std::string& s) { clipNote = s; clipNoteAt = std::chrono::steady_clock::now(); }
    void setClipText(const std::string& s) { if (g_selfTestRun) testClipboard = s; else ImGui::SetClipboardText(s.c_str()); }
    std::string clipText() const {
        if (g_selfTestRun) return testClipboard;
        const char* t = ImGui::GetClipboardText();
        return t ? t : "";
    }
    bool canCopy() const {
        return scene && !uploading && loadState != 1 && ((selected >= 0 && selected < static_cast<int>(objects.size())) || (wKind >= 0 && wIndex >= 0) ||
                                                         (splatSel >= 0 && static_cast<size_t>(splatSel) < splatItems.size()));
    }
    bool canPaste() const { return scene && !uploading && loadState != 1 && !saving && !blenderBusy; }   // (an export reads the meshes)

    // Not the sky, and not animated (skinned, vertex-animated, moved by the home's animation): its copy would stand
    // still in a pose, or not draw at all.
    bool objectCopyable(const Object& o) const {
        if (!scene || o.deleted || o.scene < 0 || o.scene >= static_cast<int>(scene->meshes.size())) return false;
        const MeshData& md = scene->meshes[o.scene];
        const bool animated = std::find(scene->animatedMeshes.begin(), scene->animatedMeshes.end(), o.scene) != scene->animatedMeshes.end();
        return !(o.skybox || md.isSkybox || md.hasVat || !md.skinJoints.empty() || animated || renderer.meshDynamic(o.mesh));
    }
    // A copy of what's selected (false, and why in the status bar, when it can't be copied).
    bool clipOfSelection(Clip& c) {
        if (!canCopy()) return false;
        float mn[3], mx[3];
        auto box = [&](const float* lo, const float* hi) {
            for (int k = 0; k < 3; ++k) c.centre[k] = (lo[k] + hi[k]) * 0.5f;
            c.base = lo[1];
            c.width = std::max(0.2f, std::max(hi[0] - lo[0], hi[2] - lo[2]));
        };
        if (wKind >= 0) {
            if (wIndex >= worldCount(wKind)) return false;
            c.what = worldName(wKind, wIndex);
            if (WorldPoint* p = worldPoint(wKind, wIndex)) {
                (wKind == kSpawn ? c.world.spawns : wKind == kSeat ? c.world.seats : c.world.hotspots).push_back(*p);
                for (int k = 0; k < 3; ++k) { mn[k] = p->pos[k] - 0.3f; mx[k] = p->pos[k] + 0.3f; }
                box(mn, mx);
                c.base = p->pos[1];
            } else if (wKind == kCollider) {
                const WorldCollider& wc = scene->world.colliders[wIndex];
                if (!wc.mesh.empty()) { note("That surface is its object's: copy the object"); return false; }
                c.world.colliders.push_back(wc);
                if (wc.kind == WorldCollider::Mesh) {
                    const std::vector<float> wp = worldMeshPositions(wc);
                    for (int k = 0; k < 3; ++k) { mn[k] = 1e30f; mx[k] = -1e30f; }
                    for (size_t v = 0; v + 2 < wp.size(); v += 3)
                        for (int k = 0; k < 3; ++k) { mn[k] = std::min(mn[k], wp[v + k]); mx[k] = std::max(mx[k], wp[v + k]); }
                    if (wp.empty()) for (int k = 0; k < 3; ++k) mn[k] = mx[k] = wc.world[12 + k];
                } else {
                    const float r = wc.kind == WorldCollider::Box ? std::max({wc.half[0], wc.half[1], wc.half[2]}) : wc.radius + wc.length * 0.5f;
                    for (int k = 0; k < 3; ++k) { mn[k] = wc.world[12 + k] - r; mx[k] = wc.world[12 + k] + r; }
                    if (wc.kind == WorldCollider::Box) { mn[1] = wc.world[13] - wc.half[1]; mx[1] = wc.world[13] + wc.half[1]; }
                }
                box(mn, mx);
            } else if (wKind == kGravity) {
                const WorldGravity& g = scene->world.gravity[wIndex];
                c.world.gravity.push_back(g);
                const float r = g.kind == WorldGravity::Planet ? g.radius : std::max(g.half[0], g.half[2]);
                for (int k = 0; k < 3; ++k) { mn[k] = g.world[12 + k] - r; mx[k] = g.world[12 + k] + r; }
                box(mn, mx);
            } else return false;
        } else if (splatSel >= 0) {
            const size_t i = static_cast<size_t>(splatSel);
            if (i >= scene->splats.size() || splatItems[i].deleted) return false;
            HslSplatObject so = scene->splats[i];             // (its splats shared, not copied)
            mul(splatItems[i].pivot, splatItems[i].offset, so.worldFromModel);
            c.splats.push_back({so, splatItems[i]});
            c.what = so.name;
            splatWorldBounds(i, mn, mx);
            box(mn, mx);
        } else {
            const Object& o = objects[selected];
            if (o.deleted || o.scene < 0 || o.scene >= static_cast<int>(scene->meshes.size())) return false;
            const MeshData& md = scene->meshes[o.scene];
            if (!objectCopyable(o)) {
                note(o.skybox || md.isSkybox ? "The sky can't be copied" : "Animated objects can't be copied yet");
                return false;
            }
            ClipMesh cm;
            auto m = std::make_shared<MeshData>(md);           // (its textures are shared; the geometry is its own)
            m->hasWorldMatrix = true;
            mul(o.pivot, o.offset, m->worldMatrix);
            static const float kId[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            std::memcpy(m->animXform, kId, 64);
            cm.md = std::move(m);
            if (const ShaderProgramSrc* p = findProgram(*scene, md.shaderPath)) cm.prog = std::make_shared<ShaderProgramSrc>(*p);   // (for another home)
            cm.meta = o;
            c.meshes.push_back(std::move(cm));
            c.what = o.label;
            worldBounds(o, mn, mx);
            box(mn, mx);
        }
        float f;
        c.hasLift = floorUnder(c.centre[0], c.centre[2], c.base + 0.3f, f);
        c.lift = c.hasLift ? c.base - f : 0;
        return true;
    }

    // The text form on the system clipboard: the header and this copy's token, what it is, then its world items.
    std::string clipToText(const Clip& c) const {
        char b[512];
        std::snprintf(b, sizeof b, "%s%016llx\n{\"what\":\"%s\",\"centre\":[%.5g,%.5g,%.5g],\"base\":%.5g,\"lift\":%.5g,\"hasLift\":%s,\"width\":%.5g,\"objects\":%zu,\"splats\":%zu}\n",
                      kClipHeader, static_cast<unsigned long long>(c.token), "", c.centre[0], c.centre[1], c.centre[2], c.base, c.lift, c.hasLift ? "true" : "false",
                      c.width, c.meshes.size(), c.splats.size());
        std::string s = b;
        {   // the name, escaped as JSON (it may be anyone's)
            std::string q;
            for (char ch : c.what) { if (ch == '"' || ch == '\\') q += '\\'; if (static_cast<unsigned char>(ch) >= 0x20) q += ch; }
            const size_t at = s.find("\"what\":\"") + 8;
            s.insert(at, q);
        }
        return s + worldToJson(c.world);
    }
    // The clipboard's text as a copy: this one (its token), else the world items another Studio copied. False: it
    // isn't Frame Studio's (anything else on the clipboard), or it's unreadable.
    bool clipFromText(const std::string& text, Clip& c) const {
        if (text.compare(0, std::strlen(kClipHeader), kClipHeader) != 0) return false;
        const size_t l1 = text.find('\n');
        const size_t l2 = l1 == std::string::npos ? std::string::npos : text.find('\n', l1 + 1);
        if (l2 == std::string::npos) return false;
        const unsigned long long token = std::strtoull(text.substr(std::strlen(kClipHeader), l1 - std::strlen(kClipHeader)).c_str(), nullptr, 16);
        if (token != 0 && token == clipboard.token && !clipboard.empty()) { c = clipboard; return true; }
        try {
            const tinyjson::Value v = tinyjson::parse(text.substr(l1 + 1, l2 - l1 - 1));
            if (!v.isObject()) return false;
            c = Clip();
            c.what = v["what"].asString();
            for (size_t k = 0; k < 3; ++k) c.centre[k] = static_cast<float>(v["centre"][k].asFloat());
            c.base = static_cast<float>(v["base"].asFloat());
            c.lift = static_cast<float>(v["lift"].asFloat());
            c.hasLift = v["hasLift"].boolVal;
            c.width = std::clamp(static_cast<float>(v["width"].asFloat()), 0.2f, 1000.0f);
            if (!worldFromJson(text.substr(l2 + 1), c.world)) return false;
            c.world.walkGrid.clear();
            for (float x : {c.centre[0], c.centre[1], c.centre[2], c.base, c.lift})
                if (!std::isfinite(x) || std::fabs(x) > 1e6f) return false;
            if (c.empty() && (v["objects"].asFloat() > 0 || v["splats"].asFloat() > 0)) {
                c.what = "objects from another Frame Studio window";   // (their meshes stay in that one)
            }
            return true;
        } catch (...) {
            return false;
        }
    }

    // Edit > Copy / Cut.
    bool copySelection(bool cut = false) {
        Clip c;
        if (!clipOfSelection(c)) return false;
        static uint64_t serial = 0;
        c.token = (static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) * 2654435761u) ^ ++serial;
        if (c.token == 0) c.token = 1;
        c.cut = cut;
        clipboard = std::move(c);
        setClipText(clipToText(clipboard));
        if (cut) {
            if (wKind >= 0) deleteWorld(); else deleteSelected();
            note("Cut " + clipboard.what);
        } else {
            note("Copied " + clipboard.what);
        }
        return true;
    }
    // Edit > Paste: the clipboard's copy, where the view looks.
    bool pasteClipboard() {
        if (!canPaste()) return false;
        Clip c;
        if (!clipFromText(clipText(), c)) { note("Nothing Frame Studio can paste is on the clipboard"); return false; }
        if (c.empty()) { note("Only world items paste between Frame Studio windows; copy " + c.what + " in this one"); return false; }
        float to[3] = {cam.pivot[0], c.centre[1], cam.pivot[2]};
        if (std::hypot(to[0] - c.centre[0], to[2] - c.centre[2]) < std::max(0.3f, c.width * 0.5f)) {
            if (c.cut) { std::copy_n(c.centre, 3, to); return pasteClip(c, false, to); }   // (cut from here: back where it was)
            return pasteClip(c, true);                                                    // (on the original: beside it)
        }
        return pasteClip(c, false, to);
    }
    // Edit > Duplicate: the selection again, exactly where it is (selected: drag it, or change it, from there); beside:
    // along the view's right, its width over. The clipboard is left as it was.
    bool duplicateSelection(bool beside = false) {
        if (!canPaste()) return false;
        Clip c;
        if (!clipOfSelection(c)) return false;
        if (beside) return pasteClip(c, true);
        const float at[3] = {c.centre[0], c.centre[1], c.centre[2]};
        if (!pasteClip(c, false, at)) return false;
        note("Duplicated " + c.what + " in place: it's selected, on top of the original");
        return true;
    }

    // A name not yet used: its own when that's free (cut and pasted back, from another window), else "Chair copy",
    // "Chair copy 2"...
    static std::string copyName(const std::string& name, const std::function<bool(const std::string&)>& taken) {
        if (!name.empty() && !taken(name)) return name;
        std::string base = name;
        const size_t at = base.rfind(" copy");
        if (at != std::string::npos && (at + 5 == base.size() || std::all_of(base.begin() + at + 5, base.end(), [](char ch) { return ch == ' ' || std::isdigit(static_cast<unsigned char>(ch)); })))
            base.erase(at);
        std::string n = base + " copy";
        for (int k = 2; taken(n); ++k) n = base + " copy " + std::to_string(k);
        return n;
    }

    // Puts a copy in: beside its original (along the view's right, its width over), or with its middle at `to`'s x,
    // z, standing as high over the floor there as it stood over its own. Selected, one undo step.
    bool pasteClip(const Clip& c, bool beside, const float* to = nullptr) {
        if (!canPaste() || c.empty()) return false;
        float d[3] = {0, 0, 0};
        if (beside || !to) {
            const float sy = std::sin(cam.yaw), cy = std::cos(cam.yaw);   // the view's right, on the floor
            d[0] = cy * (c.width + 0.25f); d[2] = -sy * (c.width + 0.25f);
        } else {
            d[0] = to[0] - c.centre[0]; d[2] = to[2] - c.centre[2];
            float f;
            if (c.hasLift && floorUnder(to[0], to[2], c.base + 0.3f, f)) d[1] = f + c.lift - c.base;
        }
        float t[16];
        translation(t, d[0], d[1], d[2]);
        beginBatch();
        int lastObj = -1, lastSplat = -1, lastKind = -1, lastIndex = -1;
        for (const ClipMesh& cm : c.meshes) { const int i = pasteMesh(cm, t); if (i >= 0) lastObj = i; }
        for (const auto& sp : c.splats) { const int i = pasteSplat(sp.first, t); if (i >= 0) lastSplat = i; }
        const HomeWorld& w = c.world;
        if (!w.spawns.empty() || !w.seats.empty() || !w.hotspots.empty() || !w.colliders.empty() || !w.gravity.empty()) {
            pushWorldUndo();
            HomeWorld& hw = scene->world;
            auto points = [&](const std::vector<WorldPoint>& from, std::vector<WorldPoint>& into, int kind) {
                for (WorldPoint p : from) {
                    for (int k = 0; k < 3; ++k) p.pos[k] += d[k];
                    p.name = copyName(p.name, [&](const std::string& n) { return std::any_of(into.begin(), into.end(), [&](const WorldPoint& q) { return q.name == n; }); });
                    p.hidden = false;
                    into.push_back(p);
                    lastKind = kind; lastIndex = static_cast<int>(into.size()) - 1;
                }
            };
            points(w.spawns, hw.spawns, kSpawn);
            points(w.seats, hw.seats, kSeat);
            points(w.hotspots, hw.hotspots, kHotspot);
            for (WorldCollider wc : w.colliders) {
                if (!wc.mesh.empty()) continue;                  // (an object's own surface follows that object)
                for (int k = 0; k < 3; ++k) wc.world[12 + k] += d[k];
                wc.name = copyName(wc.name, [&](const std::string& n) { return std::any_of(hw.colliders.begin(), hw.colliders.end(), [&](const WorldCollider& q) { return q.name == n; }); });
                wc.hidden = false;
                hw.colliders.push_back(std::move(wc));
                lastKind = kCollider;
                lastIndex = combineTouching(static_cast<int>(hw.colliders.size()) - 1);
            }
            for (WorldGravity g : w.gravity) {
                for (int k = 0; k < 3; ++k) g.world[12 + k] += d[k];
                g.name = copyName(g.name, [&](const std::string& n) { return std::any_of(hw.gravity.begin(), hw.gravity.end(), [&](const WorldGravity& q) { return q.name == n; }); });
                g.priority = static_cast<int>(hw.gravity.size());   // a newer zone wins where they overlap
                g.hidden = false;
                hw.gravity.push_back(g);
                lastKind = kGravity; lastIndex = static_cast<int>(hw.gravity.size()) - 1;
            }
            walkPending = true;
        }
        endBatch();
        selected = splatSel = -1; wKind = wIndex = -1;
        if (lastKind >= 0) { wKind = lastKind; wIndex = lastIndex; }
        else if (lastSplat >= 0) splatSel = lastSplat;
        else if (lastObj >= 0) selected = lastObj;
        else { note("Couldn't paste " + c.what); return false; }
        dirty = true;
        updateTitle();
        note("Pasted " + c.what);
        return true;
    }

    // An object's copy: its mesh appended to the home and drawn (moved by t). Its index, or -1.
    int pasteMesh(const ClipMesh& cm, const float t[16]) {
        if (!cm.md) return -1;
        dropWalkJob();                                       // (a bake on its thread reads the meshes)
        MeshData md = *cm.md;
        mul(t, cm.md->worldMatrix, md.worldMatrix);
        md.name = copyName(cm.meta.name, [&](const std::string& n) { return std::any_of(objects.begin(), objects.end(), [&](const Object& o) { return o.name == n; }); });
        if (cm.prog && !findProgram(*scene, md.shaderPath)) scene->programs[md.shaderPath.empty() ? cm.prog->path : md.shaderPath] = *cm.prog;   // (from another home)
        const bool sources = scene->meshSource.size() == scene->meshes.size();
        const int si = static_cast<int>(scene->meshes.size());
        scene->meshes.push_back(std::move(md));
        if (sources) scene->meshSource.push_back(std::clamp(cm.meta.source, 0, std::max(0, static_cast<int>(scene->apkPaths.size()) - 1)));
        const int ri = renderer.addMesh(si);
        if (ri < 0) {
            scene->meshes.pop_back();
            if (sources) scene->meshSource.pop_back();
            return -1;
        }
        Object o = cm.meta;
        o.mesh = static_cast<size_t>(ri);
        o.scene = si;
        o.name = scene->meshes[si].name;
        o.label = cleanName(o.name);
        o.hidden = false;
        o.deleted = true;                                    // (as it was before the paste: the undo step's state)
        float p[16];
        mul(t, cm.meta.pivot, p);
        std::memcpy(o.pivot, p, 64);
        std::memcpy(o.pivot0, p, 64);
        objects.push_back(o);
        const size_t i = objects.size() - 1;
        pushUndo(i);
        objects[i].deleted = false;
        apply(objects[i]);
        return static_cast<int>(i);
    }

    // A splat object's copy (its splats shared), moved by t. Its index, or -1.
    int pasteSplat(const HslSplatObject& from, const float t[16]) {
        if (!from.splats || from.splats->empty()) return -1;
        HslSplatObject so = from;
        mul(t, from.worldFromModel, so.worldFromModel);
        so.name = copyName(from.name, [&](const std::string& n) { return std::any_of(scene->splats.begin(), scene->splats.end(), [&](const HslSplatObject& q) { return q.name == n; }); });
        so.hidden = false;
        so.source = -1;
        scene->splats.push_back(so);
        splatItems.push_back(splatItemFor(so));
        renderer.reloadSplats();
        const size_t i = splatItems.size() - 1;
        splatItems[i].deleted = true;                        // (the undo step's state: not there)
        pushSplatUndo(i);
        splatItems[i].deleted = false;
        applySplat(i);
        return static_cast<int>(i);
    }
    // A splat object's Studio side (its box, and its gizmo frame at its middle), as buildSplats makes it.
    static SplatItem splatItemFor(const HslSplatObject& so) {
        SplatItem it;
        for (int k = 0; k < 3; ++k) { it.lmin[k] = 1e30f; it.lmax[k] = -1e30f; }
        if (so.splats)
            for (const Splat& s : *so.splats)
                for (int k = 0; k < 3; ++k) { it.lmin[k] = std::min(it.lmin[k], s.pos[k]); it.lmax[k] = std::max(it.lmax[k], s.pos[k]); }
        it.count = so.splats ? so.splats->size() : 0;
        if (!it.count) for (int k = 0; k < 3; ++k) it.lmin[k] = it.lmax[k] = 0;
        const float c[3] = {(it.lmin[0] + it.lmax[0]) * 0.5f, (it.lmin[1] + it.lmax[1]) * 0.5f, (it.lmin[2] + it.lmax[2]) * 0.5f};
        float wc[3], inv[16];
        point(so.worldFromModel, c, wc);
        translation(it.pivot0, wc[0], wc[1], wc[2]);
        std::memcpy(it.pivot, it.pivot0, 64);
        translation(inv, -wc[0], -wc[1], -wc[2]);
        mul(inv, so.worldFromModel, it.offset);
        return it;
    }

    // Reloading the home (Add Models, Add Vista, a sky): what was pasted into it comes along, as it is now.
    void carryPastes() {
        carry.pastedMeshes.clear();
        carry.pastedSplats.clear();
        carry.objects.erase(std::remove_if(carry.objects.begin(), carry.objects.end(), [&](const ObjectEdit& x) { return x.index >= static_cast<int>(fileMeshes); }),
                            carry.objects.end());
        for (const Object& o : objects) {
            if (!isPasted(o) || o.deleted || o.scene >= static_cast<int>(scene->meshes.size())) continue;
            ClipMesh cm;
            auto m = std::make_shared<MeshData>(scene->meshes[o.scene]);
            mul(o.pivot, o.offset, m->worldMatrix);
            m->hasWorldMatrix = true;
            if (const ShaderProgramSrc* p = findProgram(*scene, m->shaderPath)) cm.prog = std::make_shared<ShaderProgramSrc>(*p);
            cm.md = std::move(m);
            cm.meta = o;
            carry.pastedMeshes.push_back(std::move(cm));
        }
        for (size_t i = fileSplats; i < splatItems.size() && i < scene->splats.size(); ++i) {
            if (splatItems[i].deleted) continue;
            HslSplatObject so = scene->splats[i];
            mul(splatItems[i].pivot0, splatItems[i].offset, so.worldFromModel);   // (as pasted: carry.splats puts its move back)
            carry.pastedSplats.push_back(so);
        }
    }
    // The home just loaded: how much of it its files gave, then (a reload) what was pasted into it before.
    void takeCarriedPastes() {
        fileMeshes = scene->meshes.size();
        fileSplats = scene->splats.size();
        if (!carry.any) return;
        for (const ClipMesh& cm : carry.pastedMeshes) {
            if (!cm.md) continue;
            if (cm.prog && !findProgram(*scene, cm.md->shaderPath)) scene->programs[cm.md->shaderPath.empty() ? cm.prog->path : cm.md->shaderPath] = *cm.prog;
            const bool sources = scene->meshSource.size() == scene->meshes.size();
            scene->meshes.push_back(*cm.md);
            if (sources) scene->meshSource.push_back(std::clamp(cm.meta.source, 0, std::max(0, static_cast<int>(scene->apkPaths.size()) - 1)));
        }
        for (const HslSplatObject& so : carry.pastedSplats) scene->splats.push_back(so);
    }

    void unhideAll() {
        beginBatch();
        for (size_t i = 0; i < objects.size(); ++i)
            if (objects[i].hidden && !objects[i].deleted) { pushUndo(i); objects[i].hidden = false; apply(objects[i]); }
        for (size_t i = 0; i < splatItems.size(); ++i)
            if (splatItems[i].hidden && !splatItems[i].deleted) toggleSplatHidden(i);
        endBatch();
    }

    void worldBounds(const Object& o, float* mn, float* mx) const {
        float w[16];
        mul(o.pivot, o.offset, w);
        for (int k = 0; k < 3; ++k) { mn[k] = 1e30f; mx[k] = -1e30f; }
        for (int c = 0; c < 8; ++c) {
            float p[3] = {c & 1 ? o.lmax[0] : o.lmin[0], c & 2 ? o.lmax[1] : o.lmin[1], c & 4 ? o.lmax[2] : o.lmin[2]}, q[3];
            point(w, p, q);
            for (int k = 0; k < 3; ++k) { mn[k] = std::min(mn[k], q[k]); mx[k] = std::max(mx[k], q[k]); }
        }
    }

    void frameBounds(const float* mn, const float* mx) {
        for (int k = 0; k < 3; ++k) cam.pivot[k] = (mn[k] + mx[k]) * 0.5f;
        float r = 0.5f * std::sqrt((mx[0] - mn[0]) * (mx[0] - mn[0]) + (mx[1] - mn[1]) * (mx[1] - mn[1]) + (mx[2] - mn[2]) * (mx[2] - mn[2]));
        cam.dist = std::max(0.5f, r / std::tan(kFovY * 0.5f) * 1.1f);
    }

    void frameSelected() {
        if (splatSel >= 0) { float mn[3], mx[3]; splatWorldBounds(static_cast<size_t>(splatSel), mn, mx); frameBounds(mn, mx); return; }
        if (selected < 0) return;
        float mn[3], mx[3];
        worldBounds(objects[selected], mn, mx);
        frameBounds(mn, mx);
    }

    void frameAll() {
        float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
        bool any = false;
        for (const Object& o : objects) {
            if (o.deleted || o.hidden || o.skybox) continue;
            float a[3], b[3];
            worldBounds(o, a, b);
            if (b[0] - a[0] > 500 || b[1] - a[1] > 500 || b[2] - a[2] > 500) continue;   // distant backdrops
            for (int k = 0; k < 3; ++k) { mn[k] = std::min(mn[k], a[k]); mx[k] = std::max(mx[k], b[k]); }
            any = true;
        }
        for (size_t i = 0; i < splatItems.size(); ++i) {
            if (splatItems[i].deleted || splatItems[i].hidden || !splatItems[i].count) continue;
            float a[3], b[3];
            splatWorldBounds(i, a, b);
            for (int k = 0; k < 3; ++k) { mn[k] = std::min(mn[k], a[k]); mx[k] = std::max(mx[k], b[k]); }
            any = true;
        }
        if (any) frameBounds(mn, mx);
    }

    // The ray under a viewport pixel (world space; d not unit).
    void mouseRay(float px, float py, float o[3], float d[3]) const {
        const float ty = std::tan(kFovY * 0.5f), tx = ty * viewSize.x / std::max(1.0f, viewSize.y);
        const float u = (px - viewPos.x) / std::max(1.0f, viewSize.x), v = (py - viewPos.y) / std::max(1.0f, viewSize.y);
        float pose[16];
        cam.pose(pose);
        const float dc[3] = {(2 * u - 1) * tx, (1 - 2 * v) * ty, -1};
        direction(pose, dc, d);
        for (int i = 0; i < 3; ++i) o[i] = pose[12 + i];
    }
    // Where that ray meets the level plane at height y (false: it doesn't, in front).
    bool mouseOnLevel(float px, float py, float y, float out[3]) const {
        float o[3], d[3];
        mouseRay(px, py, o, d);
        if (std::fabs(d[1]) < 1e-6f) return false;
        const float t = (y - o[1]) / d[1];
        if (t <= 0 || t > 1e4f) return false;
        for (int i = 0; i < 3; ++i) out[i] = o[i] + d[i] * t;
        return true;
    }
    // Where you stand up from a seat (Frame Home: its exit, turned by its yaw; half a metre in front when it has none),
    // on the floor below it.
    // A seat's stand-up spot found round it on the walkable area (WalkGrid::standUpSpot: in front if you can stand there,
    // else the nearest good spot to the side, behind last), set as its own (exit, in the seat's frame). False: no area
    // yet, or no spot (it keeps the one it has).
    bool autoStandUp(WorldPoint& st) const {
        if (!walkShown) return false;
        float spot[3];
        if (!walkShown->standUpSpot(st.pos, st.yaw, spot)) return false;
        const float c = std::cos(st.yaw), sn = std::sin(st.yaw), dx = spot[0] - st.pos[0], dz = spot[2] - st.pos[2];
        st.exit[0] = c * dx - sn * dz;
        st.exit[1] = 0;
        st.exit[2] = sn * dx + c * dz;
        return true;
    }
    void seatExitWorld(const WorldPoint& st, float out[3]) const {
        const float c = std::cos(st.yaw), s = std::sin(st.yaw);
        float ex = st.exit[0], ez = st.exit[2];
        if (std::hypot(ex, ez) < 0.05f) { ex = 0; ez = -0.5f; }
        out[0] = st.pos[0] + c * ex + s * ez;
        out[2] = st.pos[2] - s * ex + c * ez;
        out[1] = st.pos[1] - 0.45f;
        if (walkShown) { float f; if (walkShown->floorAt(out[0], out[2], st.pos[1], 0.3f, 2.0f, f)) out[1] = f; }
    }
    // Dragging things in the view: press on a world item (a wall, a seat, a spawn...), a home object, or a seat's
    // stand-up spot, and move the mouse: it slides over its own level, one undo step.
    enum DragKind { kDragNone, kDragWorld, kDragObject, kDragExit };
    int itemDrag = kDragNone, dragIndex = -1, dragKindW = -1;
    bool dragMoved = false;
    float dragY = 0, dragGrab[2] = {0, 0};
    ImVec2 dragFrom;

    // Where on object `only` the viewport pixel is (world point and its triangle), if it's on it.
    bool pickOn(int only, float px, float py, float* hit, long* tri = nullptr) {
        float t;
        long k;
        if (pickRay(px, py, only, &t, &k) != only) return false;
        const float ty = std::tan(kFovY * 0.5f), tx = ty * viewSize.x / viewSize.y;
        const float u = (px - viewPos.x) / viewSize.x, v = (py - viewPos.y) / viewSize.y;
        float pose[16];
        cam.pose(pose);
        const float dc[3] = {(2 * u - 1) * tx, (1 - 2 * v) * ty, -1};
        float dir[3];
        direction(pose, dc, dir);
        for (int i = 0; i < 3; ++i) hit[i] = pose[12 + i] + dir[i] * t;
        if (tri) *tri = k;
        return true;
    }

    // Nearest visible object under a viewport pixel (ray against its triangles, in object space).
    int pick(float px, float py) { return pickRay(px, py, -1, nullptr, nullptr); }
    // The same, against one object only (only >= 0); outT: the distance along the (world) ray, outTri its triangle.
    int pickRay(float px, float py, int only, float* outT, long* outTri, bool throughPlants = false) {
        if (!scene || viewSize.x < 1 || viewSize.y < 1) return -1;
        const float ty = std::tan(kFovY * 0.5f), tx = ty * viewSize.x / viewSize.y;
        const float u = (px - viewPos.x) / viewSize.x, v = (py - viewPos.y) / viewSize.y;
        float pose[16];
        cam.pose(pose);
        const float dc[3] = {(2 * u - 1) * tx, (1 - 2 * v) * ty, -1};
        float origin[3] = {pose[12], pose[13], pose[14]}, dir[3];
        direction(pose, dc, dir);
        int best = -1;
        float bestT = 1e30f;
        long bestTri = -1;
        for (size_t i = 0; i < objects.size(); ++i) {
            const Object& o = objects[i];
            if (o.deleted || o.hidden || o.skybox || (only >= 0 && static_cast<int>(i) != only)) continue;
            if (throughPlants && o.category == kPlants && surfaceMode(o) != kSurfSolid && surfaceMode(o) != kSurfObject) continue;
            float w[16], inv[16];
            mul(o.pivot, o.offset, w);
            if (!invert(w, inv)) continue;
            float lo[3], ld[3];
            point(inv, origin, lo);
            direction(inv, dir, ld);
            // slab test against the local bounds
            float t0 = 0, t1 = bestT;
            bool miss = false;
            for (int k = 0; k < 3 && !miss; ++k) {
                if (std::fabs(ld[k]) < 1e-12f) { miss = lo[k] < o.lmin[k] || lo[k] > o.lmax[k]; continue; }
                float a = (o.lmin[k] - lo[k]) / ld[k], b = (o.lmax[k] - lo[k]) / ld[k];
                if (a > b) std::swap(a, b);
                t0 = std::max(t0, a);
                t1 = std::min(t1, b);
                miss = t0 > t1;
            }
            if (miss) continue;
            const MeshData& md = scene->meshes[o.scene];
            const float* P = md.positions.data();
            const size_t nv = md.positions.size() / 3;
            for (size_t t = 0; t + 2 < md.indices.size(); t += 3) {
                const u32 ia = md.indices[t], ib = md.indices[t + 1], ic = md.indices[t + 2];
                if (ia >= nv || ib >= nv || ic >= nv) continue;
                const float* a = P + ia * 3; const float* b = P + ib * 3; const float* c = P + ic * 3;
                float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
                float pv[3] = {ld[1] * e2[2] - ld[2] * e2[1], ld[2] * e2[0] - ld[0] * e2[2], ld[0] * e2[1] - ld[1] * e2[0]};
                float det = e1[0] * pv[0] + e1[1] * pv[1] + e1[2] * pv[2];
                if (std::fabs(det) < 1e-12f) continue;
                float id = 1.0f / det;
                float tv[3] = {lo[0] - a[0], lo[1] - a[1], lo[2] - a[2]};
                float bu = (tv[0] * pv[0] + tv[1] * pv[1] + tv[2] * pv[2]) * id;
                if (bu < 0 || bu > 1) continue;
                float qv[3] = {tv[1] * e1[2] - tv[2] * e1[1], tv[2] * e1[0] - tv[0] * e1[2], tv[0] * e1[1] - tv[1] * e1[0]};
                float bv = (ld[0] * qv[0] + ld[1] * qv[1] + ld[2] * qv[2]) * id;
                if (bv < 0 || bu + bv > 1) continue;
                float t_ = (e2[0] * qv[0] + e2[1] * qv[1] + e2[2] * qv[2]) * id;
                if (t_ > 1e-4f && t_ < bestT) { bestT = t_; best = static_cast<int>(i); bestTri = static_cast<long>(t / 3); }
            }
        }
        if (outT) *outT = bestT;
        if (outTri) *outTri = bestTri;
        return best;
    }

    // ── Gaussian splat objects (HslScene::splats): moved, hidden, deleted and picked whole ──
    // The renderer reads each one's placement and visibility from the scene every frame; Studio keeps the rest here.

    // What the headset draws smoothly (each splat a blended quad in both eyes): up to kSplatsSmooth at full frame rate,
    // kSplatsMost at all.
    static constexpr size_t kSplatsSmooth = 400000, kSplatsMost = 1000000;
    static std::string withCommas(size_t n) {
        std::string d = std::to_string(n), out;
        for (size_t k = 0; k < d.size(); ++k) { if (k && (d.size() - k) % 3 == 0) out += ','; out += d[k]; }
        return out;
    }
    size_t splatTotal() const {                     // the splats the environment keeps (not the deleted ones)
        size_t n = 0;
        for (const SplatItem& sp : splatItems) if (!sp.deleted) n += sp.count;
        return n;
    }
    bool splatShown(size_t i) const {
        const SplatItem& sp = splatItems[i];
        if (sp.hidden || sp.deleted) return false;
        if (isolating) return static_cast<int>(i) == isoSplat;
        return showMeshes;
    }
    void applySplat(size_t i) {
        mul(splatItems[i].pivot, splatItems[i].offset, scene->splats[i].worldFromModel);
        scene->splats[i].hidden = !splatShown(i);
    }
    void refreshSplats() {
        if (!scene || scene->splats.size() != splatItems.size()) return;
        for (size_t i = 0; i < splatItems.size(); ++i) scene->splats[i].hidden = !splatShown(i);
    }
    // Once the home is up: each splat object's box, and its gizmo frame at its middle (as an object's).
    void buildSplats() {
        splatItems.clear();
        splatSel = -1;
        for (const HslSplatObject& so : scene->splats) {
            SplatItem it;
            for (int k = 0; k < 3; ++k) { it.lmin[k] = 1e30f; it.lmax[k] = -1e30f; }
            if (so.splats)
                for (const Splat& s : *so.splats)
                    for (int k = 0; k < 3; ++k) { it.lmin[k] = std::min(it.lmin[k], s.pos[k]); it.lmax[k] = std::max(it.lmax[k], s.pos[k]); }
            it.count = so.splats ? so.splats->size() : 0;
            if (!it.count) for (int k = 0; k < 3; ++k) it.lmin[k] = it.lmax[k] = 0;
            const float c[3] = {(it.lmin[0] + it.lmax[0]) * 0.5f, (it.lmin[1] + it.lmax[1]) * 0.5f, (it.lmin[2] + it.lmax[2]) * 0.5f};
            float wc[3], inv[16];
            point(so.worldFromModel, c, wc);
            translation(it.pivot0, wc[0], wc[1], wc[2]);
            std::memcpy(it.pivot, it.pivot0, 64);
            translation(inv, -wc[0], -wc[1], -wc[2]);
            mul(inv, so.worldFromModel, it.offset);
            splatItems.push_back(it);
        }
    }
    // A reload of the same environment (Import Models, Add Vista): each splat object as it was, by name.
    void restoreSplats(const std::vector<std::pair<std::string, SplatItem>>& carried) {
        std::vector<char> taken(splatItems.size(), 0);
        for (const auto& [name, was] : carried)
            for (size_t i = 0; i < splatItems.size(); ++i) {
                if (taken[i] || scene->splats[i].name != name) continue;
                taken[i] = 1;
                std::memcpy(splatItems[i].pivot, was.pivot, 64);
                splatItems[i].hidden = was.hidden;
                splatItems[i].deleted = was.deleted;
                applySplat(i);
                break;
            }
    }
    void pushSplatUndo(size_t i, const float* pivotBefore = nullptr) {
        UndoStep u = {};
        u.splat = static_cast<int>(i);
        std::memcpy(u.pivot, pivotBefore ? pivotBefore : splatItems[i].pivot, 64);
        u.hidden = splatItems[i].hidden;
        u.deleted = splatItems[i].deleted;
        u.group = undoGroup;
        undo.push_back(u);
        redo.clear();
        dirty = true;
        updateTitle();
    }
    // step() for a splat object's edit: back as the step has it, and the way it is now onto `to`.
    void stepSplat(const UndoStep& u, std::vector<UndoStep>& to, int group) {
        if (static_cast<size_t>(u.splat) >= splatItems.size()) return;
        SplatItem& sp = splatItems[u.splat];
        UndoStep back = {};
        back.splat = u.splat;
        back.group = group;
        back.hidden = sp.hidden;
        back.deleted = sp.deleted;
        std::memcpy(back.pivot, sp.pivot, 64);
        to.push_back(back);
        std::memcpy(sp.pivot, u.pivot, 64);
        sp.hidden = u.hidden;
        sp.deleted = u.deleted;
        applySplat(static_cast<size_t>(u.splat));
        if (sp.deleted && splatSel == u.splat) splatSel = -1;
    }
    void toggleSplatHidden(size_t i) {
        pushSplatUndo(i);
        splatItems[i].hidden = !splatItems[i].hidden;
        applySplat(i);
    }
    void deleteSplat(size_t i) {
        pushSplatUndo(i);
        splatItems[i].deleted = true;
        applySplat(i);
        if (splatSel == static_cast<int>(i)) splatSel = -1;
    }
    void splatWorldBounds(size_t i, float* mn, float* mx) const {
        const SplatItem& sp = splatItems[i];
        for (int k = 0; k < 3; ++k) { mn[k] = 1e30f; mx[k] = -1e30f; }
        for (int c = 0; c < 8; ++c) {
            const float p[3] = {c & 1 ? sp.lmax[0] : sp.lmin[0], c & 2 ? sp.lmax[1] : sp.lmin[1], c & 4 ? sp.lmax[2] : sp.lmin[2]};
            float q[3];
            point(scene->splats[i].worldFromModel, p, q);
            for (int k = 0; k < 3; ++k) { mn[k] = std::min(mn[k], q[k]); mx[k] = std::max(mx[k], q[k]); }
        }
    }
    // The nearest splat object shown whose box the ray under a viewport pixel goes through, and how far along the ray
    // (pickRay's measure). From inside a box (a captured room around you): where the ray leaves it, so what's in it
    // can still be clicked.
    int pickSplat(float px, float py, float& outT) const {
        outT = 1e30f;
        if (!scene || viewSize.x < 1 || viewSize.y < 1 || scene->splats.size() != splatItems.size()) return -1;
        float origin[3], dir[3];
        mouseRay(px, py, origin, dir);
        int best = -1;
        for (size_t i = 0; i < splatItems.size(); ++i) {
            const SplatItem& sp = splatItems[i];
            float inv[16];
            if (!sp.count || !splatShown(i) || !invert(scene->splats[i].worldFromModel, inv)) continue;
            float lo[3], ld[3];
            point(inv, origin, lo);
            direction(inv, dir, ld);
            float t0 = -1e30f, t1 = 1e30f;
            bool miss = false;
            for (int k = 0; k < 3 && !miss; ++k) {
                if (std::fabs(ld[k]) < 1e-12f) { miss = lo[k] < sp.lmin[k] || lo[k] > sp.lmax[k]; continue; }
                float a = (sp.lmin[k] - lo[k]) / ld[k], b = (sp.lmax[k] - lo[k]) / ld[k];
                if (a > b) std::swap(a, b);
                t0 = std::max(t0, a);
                t1 = std::min(t1, b);
                miss = t0 > t1;
            }
            if (miss || t1 <= 0) continue;
            const float t = t0 > 0 ? t0 : t1;
            if (t < outT) { outT = t; best = static_cast<int>(i); }
        }
        return best;
    }
    // A click in the view: the nearest home object or splat object under it is the selection (nothing: none).
    void pickSelect(float px, float py) {
        float tm = 1e30f, ts = 1e30f;
        const int m = pickRay(px, py, -1, &tm, nullptr), sp = pickSplat(px, py, ts);
        const bool more = ImGui::GetIO().KeyShift || ImGui::GetIO().KeyCtrl;   // (Ctrl or Shift: one more, or one less)
        if (more && m >= 0 && !(sp >= 0 && ts < tm)) { toggleSelected(m); return; }
        if (more && m < 0) return;                                             // (a missed Ctrl/Shift click keeps the selection)
        alsoSelected.clear();
        selected = sp >= 0 && (m < 0 || ts < tm) ? -1 : m;
        splatSel = selected < 0 ? sp : -1;
    }
    // The selected splat object's gizmo (the viewport's, as an object's): one undo step per drag.
    void splatGizmo(ImDrawList* dl, const float* view, const float* proj, bool allowed, bool& shown, bool& over) {
        const size_t i = static_cast<size_t>(splatSel);
        SplatItem& sp = splatItems[i];
        ImGuizmo::SetOrthographic(false);
        ImGuizmo::SetGizmoSizeClipSpace(0.14f);
        ImGuizmo::SetDrawlist(dl);
        ImGuizmo::SetRect(viewPos.x, viewPos.y, viewSize.x, viewSize.y);
        const ImGuizmo::OPERATION op = tool == Tool::Move ? ImGuizmo::TRANSLATE : tool == Tool::Rotate ? ImGuizmo::ROTATE : ImGuizmo::SCALE;
        float before[16];
        std::memcpy(before, sp.pivot, 64);
        const float v = tool == Tool::Rotate ? 15.0f : tool == Tool::Scale ? 0.1f : 0.25f, snapValues[3] = {v, v, v};
        ImGuizmo::Enable(allowed || ImGuizmo::IsUsing());
        shown = true;
        if (ImGuizmo::Manipulate(view, proj, op, localSpace ? ImGuizmo::LOCAL : ImGuizmo::WORLD, sp.pivot, nullptr, ImGui::GetIO().KeyCtrl ? snapValues : nullptr)) {
            if (finiteMatrix(sp.pivot)) applySplat(i); else std::memcpy(sp.pivot, before, 64);
        }
        const bool using_ = ImGuizmo::IsUsing();
        if (using_ && !gizmoWasUsing) pushSplatUndo(i, before);
        gizmoWasUsing = using_;
        over = ImGuizmo::IsOver() || using_;
    }
    // The selected splat object's box in the view (a mesh's highlight is its triangles; a splat object has none).
    void drawSplatBox(ImDrawList* dl, size_t i) {
        if (i >= splatItems.size() || !splatShown(i) || !splatItems[i].count) return;
        const SplatItem& sp = splatItems[i];
        ImVec2 c[8];
        bool in[8];
        for (int k = 0; k < 8; ++k) {
            const float p[3] = {k & 1 ? sp.lmax[0] : sp.lmin[0], k & 2 ? sp.lmax[1] : sp.lmin[1], k & 4 ? sp.lmax[2] : sp.lmin[2]};
            float q[3];
            point(scene->splats[i].worldFromModel, p, q);
            in[k] = screenOf(q, c[k]);
        }
        for (int a = 0; a < 8; ++a)
            for (int bit : {1, 2, 4})
                if (!(a & bit) && in[a] && in[a | bit]) dl->AddLine(c[a], c[a | bit], col(kAccent, 0.9f), 1.5f * scale);
    }
    // The Outliner's splat objects: a group of their own, each row its name, its splat count and its eye.
    void splatRows(const std::string& f, float h) {
        ImGui::PushID("splats");
        const float w = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const uint32_t tint = 0x3fb8a6;
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col(mix(kList, tint, 0.16f)));
        dl->AddRectFilled(p, ImVec2(p.x + 2 * scale, p.y + h), col(tint, 0.8f));
        const bool open = !f.empty() || !collapsed.count(2600);
        if (ImGui::Selectable("##splathdr", false, ImGuiSelectableFlags_AllowOverlap, ImVec2(w, h)) && f.empty()) { if (open) collapsed.insert(2600); else collapsed.erase(2600); }
        const float ty = p.y + (h - ImGui::GetTextLineHeight()) * 0.5f;
        dl->AddText(ImVec2(p.x + 8 * scale, ty), col(tint), (std::string(open ? "▾  " : "▸  ") + "Gaussian Splats").c_str());
        const std::string total = withCommas(splatTotal());
        dl->AddText(ImVec2(p.x + w - ImGui::CalcTextSize(total.c_str()).x - 10 * scale, ty), col(kDim), total.c_str());
        for (size_t i = 0; open && i < splatItems.size(); ++i) {
            const SplatItem& sp = splatItems[i];
            std::string n = scene->splats[i].name;
            for (char& ch : n) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (sp.deleted || (!f.empty() && n.find(f) == std::string::npos)) continue;
            ImGui::PushID(static_cast<int>(i));
            const ImVec2 rp = ImGui::GetCursorScreenPos();
            const bool sel = splatSel == static_cast<int>(i);
            if (ImGui::Selectable("##splatrow", sel, ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_AllowDoubleClick, ImVec2(w, h))) {
                splatSel = static_cast<int>(i);
                selected = -1;
                wKind = wIndex = -1;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) frameSelected();
            }
            const float ix = rp.x + 24 * scale, iy = rp.y + h * 0.5f, r = h * 0.09f;   // its icon: a little cloud of dots
            for (const ImVec2& d : {ImVec2(-1.2f, 0.6f), ImVec2(0.0f, -0.9f), ImVec2(1.2f, 0.4f), ImVec2(0.1f, 0.9f)})
                dl->AddCircleFilled(ImVec2(ix + d.x * r * 1.6f, iy + d.y * r * 1.6f), r, col(sp.hidden ? kDim : tint));
            const std::string cnt = withCommas(sp.count);
            const float cw = ImGui::CalcTextSize(cnt.c_str()).x;
            dl->PushClipRect(rp, ImVec2(rp.x + w - h - cw - 16 * scale, rp.y + h), true);
            dl->AddText(ImVec2(ix + 12 * scale, rp.y + (h - ImGui::GetTextLineHeight()) * 0.5f), col(sp.hidden ? kDim : sel ? kStrong : kText),
                        scene->splats[i].name.c_str());
            dl->PopClipRect();
            dl->AddText(ImVec2(rp.x + w - h - cw - 10 * scale, rp.y + (h - ImGui::GetTextLineHeight()) * 0.5f), col(kDim), cnt.c_str());
            ImGui::SetCursorScreenPos(ImVec2(rp.x + w - h - 4 * scale, rp.y + h * 0.1f));
            if (eyeButton("eye", !sp.hidden)) toggleSplatHidden(i);
            ImGui::SetCursorScreenPos(ImVec2(rp.x, rp.y + h));
            ImGui::PopID();
        }
        ImGui::PopID();
    }
    // Properties > Object for a splat object: its name and size, where it is, and what the headset makes of the splats.
    void splatPanel() {
        const size_t i = static_cast<size_t>(splatSel);
        SplatItem& sp = splatItems[i];
        bool reset = false, isolate = false, remove = false;
        if (section("OBJECT")) {
            fieldLabel("Name");
            ImGui::TextUnformatted(scene->splats[i].name.c_str());
            fieldLabel("Splats");
            ImGui::Text("%s Gaussian splats", withCommas(sp.count).c_str());
            // The headset's budget, for all the splats the environment keeps
            const size_t total = splatTotal();
            const uint32_t c = total > kSplatsMost ? 0xff5a4a : total > kSplatsSmooth ? 0xffd84a : 0x4cd964;
            fieldLabel("Headset");
            const ImVec2 dp = ImGui::GetCursorScreenPos();
            const float sz = ImGui::GetTextLineHeight();
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(dp.x + sz * 0.35f, dp.y + ImGui::GetFrameHeight() * 0.5f), sz * 0.3f, col(c));
            ImGui::Dummy(ImVec2(sz * 0.7f, ImGui::GetFrameHeight()));
            ImGui::SameLine(0, gapTight());
            ImGui::TextColored(hex(c), "%s", total > kSplatsMost ? "Too many to draw smoothly" : total > kSplatsSmooth ? "May need Half frame rate" : "Fine at full frame rate");
            const std::string t = withCommas(total) + " splats in all. Up to 400,000 keep the Steam Frame at its full frame rate; more may need\n"
                                  "Scene › Rendering › Frame rate: Half; over a million won't stay smooth. Delete or hide what you don't need,\nor crop the capture.";
            tip(t.c_str());
            bool visible = !sp.hidden;
            if (fieldCheck("Visible", &visible)) toggleSplatHidden(i);
            buttonRow(3);
            reset = rowButton("Reset", "Back where, how turned and how big it was loaded");
            isolate = rowButton(isolating ? "Show All" : "Only This", "Show only what's selected (I), or everything again");
            remove = rowButton("Delete", nullptr, true, Look::Danger);
        }
        if (section("TRANSFORM")) {
            float t[3], r[3], sc[3];
            ImGuizmo::DecomposeMatrixToComponents(sp.pivot, t, r, sc);
            bool changed = false;
            auto pivotField = [&](bool edited) {        // one undo step per field, the first time it really changes
                if (ImGui::IsItemActivated()) { std::memcpy(fieldPivot, sp.pivot, 64); fieldPivotPushed = false; }
                if (edited && !fieldPivotPushed) { pushSplatUndo(i, fieldPivot); fieldPivotPushed = true; }
                changed |= edited;
            };
            ImGui::BeginDisabled(drawing());   // (moving is Arrange mode's: not while drawing)
            fieldLabel("Location");
            pivotField(ImGui::DragFloat3("##sloc", t, 0.01f, 0, 0, "%.3f m"));
            fieldLabel("Rotation");
            tidyZero(r, 0.001f);
            pivotField(ImGui::DragFloat3("##srot", r, 0.5f, 0, 0, "%.1f°"));
            fieldLabel("Scale");
            pivotField(ImGui::DragFloat3("##sscl", sc, 0.01f, 0.001f, 1000.0f, "%.3f"));
            ImGui::EndDisabled();
            if (changed) {
                float was[16];
                std::memcpy(was, sp.pivot, 64);
                ImGuizmo::RecomposeMatrixFromComponents(t, r, sc, sp.pivot);
                if (finiteMatrix(sp.pivot)) applySplat(i); else std::memcpy(sp.pivot, was, 64);   // (typed "1e39" or "nan")
            }
        }
        if (reset) { pushSplatUndo(i); std::memcpy(sp.pivot, sp.pivot0, 64); applySplat(i); }
        if (isolate) toggleIsolate();
        if (remove) deleteSplat(i);
    }
    // Save or Send with more splats than the headset draws smoothly: asked first (true: go on).
    bool splatBudgetOk(const char* what) {
        const size_t total = splatTotal();
        if (total <= kSplatsMost || testing) return true;
        return platform::ask("Frame Studio", withCommas(total) + " splats are more than the Steam Frame draws smoothly (a million at most, 400,000 at its full "
                             "frame rate).\n\n" + what + " it anyway?", false, platform::Icon::Warning) == platform::Answer::Yes;
    }

    // ── Per frame ──

    // The 3D view's image at the viewport's size (Settings: its resolution). Done before the UI, which draws it.
    bool sizeViewport() {
        const uint32_t w = static_cast<uint32_t>(std::max(0.0f, viewSize.x * studioPerf.viewScale)),
                       h = static_cast<uint32_t>(std::max(0.0f, viewSize.y * studioPerf.viewScale));
        if (!scene || w < 8 || h < 8) return false;
        if (w != viewW || h != viewH) {
            renderer.resize(w, h);
            viewHasFrame = false;
            if (viewTex) ImGui_ImplVulkan_RemoveTexture(viewTex);
            viewTex = ImGui_ImplVulkan_AddTexture(viewSampler, renderer.layerView(0), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            viewW = w;
            viewH = h;
        }
        return true;
    }

    // The frame loop calls it after the UI (resize false: the UI has drawn the image as sized), so the camera and
    // gizmo moves the UI just made show this frame, not the next one.
    void renderViewport(bool resize = true) {
        rendered = false;
        if (resize ? !sizeViewport() : (!scene || viewW < 8 || viewH < 8 || !viewTex)) return;
        const uint32_t w = viewW, h = viewH;
        const float ty = std::tan(kFovY * 0.5f), tx = ty * w / h;
        float pose[16], view[16];
        cam.pose(pose);
        invert(pose, view);
        EyeView eye;
        eye.proj = rendererProjection(tx, ty);
        std::memcpy(eye.view.m, view, 64);
        std::memcpy(eye.position, &pose[12], 12);
        EyeView eyes[2] = {eye, eye};
        const auto r0 = std::chrono::steady_clock::now();
        {   // the timeline clock drives every animation: Clay / glTF on the CPU, HSL rigs + shaders on the GPU
            const auto now = std::chrono::steady_clock::now();
            const float dt = std::min(0.1f, std::chrono::duration<float>(now - animTick).count());
            animTick = now;
            if (animPlaying) {
                animTime += dt;
                if (animLength > 0 && animTime >= animLength) {
                    animBase += animLength * std::floor(animTime / animLength);
                    animTime = std::fmod(animTime, animLength);
                }
            }
            if (scene->animate && !scene->animatedMeshes.empty() && !walkJob && !blenderBusy) scene->animate(animTime, scene->meshes);   // (a walk bake reads the meshes)
        }
        // Clay / glTF loops are baked on the CPU above. HSL shaders (water, flipbooks, VAT, sway) and rigs read the
        // clock the way the headset does, never wrapping: wrapping it made every shader animation jump each loop.
        {   // Scene > Time of Day > Preview: the headset's tint at that time
            float tint[4] = {0, 0, 0, 0};
            if (timePreview) timeOfDayAt(timeOfDay, static_cast<float>(previewMinute), tint);
            renderer.setScreenTint(tint);
        }
        renderer.render(eyes, scene->animate ? animTime : animBase + animTime);
        // Smoothed cost of the 3D frame (includes waiting for the previous one on the GPU).
        renderMs = renderMs * 0.9f + 0.1f * std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - r0).count();
        rendered = true;
        viewHasFrame = true;
    }

    void shortcuts() {
        ImGuiIO& io = ImGui::GetIO();
        if (io.WantTextInput || flying) return;
        const bool ctrl = io.KeyCtrl, shift = io.KeyShift, alt = io.KeyAlt;
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_O, false)) openDialog();
        if (ctrl && shift && ImGui::IsKeyPressed(ImGuiKey_S, false)) exportEnvironmentDialog();
        else if (ctrl && !shift && ImGui::IsKeyPressed(ImGuiKey_E, false)) exportEnvironmentDialog();
        else if (ctrl && ImGui::IsKeyPressed(ImGuiKey_S, false)) saveToLibrary();
        if (ImGui::IsKeyPressed(ImGuiKey_F1, false)) showControls = !showControls;
        if (scene && ImGui::IsKeyPressed(ImGuiKey_F12, false)) { if (framingPicture) pictureWanted = true; else framePicture(true); }
        if (framingPicture && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))) pictureWanted = true;
        if (framingPicture && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) { framePicture(false); return; }
        if (walking) {                                 // (W A S D walk: none of them are the editor's keys now)
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (!ctrl && ImGui::IsKeyPressed(ImGuiKey_V, false))) stopWalking();
            return;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_F3, false)) openSearch();
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Space, false)) viewMaximized = !viewMaximized;
        // Mid gizmo drag or field edit: no undo / redo, delete or selection changes (Ctrl is also the snap key, and a
        // selection change mid-drag left ImGuizmo dragging the next item).
        if (ImGuizmo::IsUsingAny() || gizmoWasUsing || ImGui::IsAnyItemActive()) return;
        if (ctrl && !shift && ImGui::IsKeyPressed(ImGuiKey_Z)) step(undo, redo);
        if ((ctrl && shift && ImGui::IsKeyPressed(ImGuiKey_Z)) || (ctrl && ImGui::IsKeyPressed(ImGuiKey_Y))) step(redo, undo);
        // Copy, cut, paste, duplicate (never while typing: a text field has the keys then, see above)
        if (ctrl && !shift && !alt && ImGui::IsKeyPressed(ImGuiKey_C, false)) copySelection(false);
        if (ctrl && !shift && !alt && ImGui::IsKeyPressed(ImGuiKey_X, false)) copySelection(true);
        if (ctrl && !shift && !alt && ImGui::IsKeyPressed(ImGuiKey_V, false)) pasteClipboard();
        if (ctrl && !alt && ImGui::IsKeyPressed(ImGuiKey_D, false)) duplicateSelection(shift);
        // Blender's numpad views (Ctrl: from the opposite side)
        if (scene && ImGui::IsKeyPressed(ImGuiKey_Keypad1, false)) viewFrom(ctrl ? kPi : 0, 0);
        if (scene && ImGui::IsKeyPressed(ImGuiKey_Keypad3, false)) viewFrom(ctrl ? -kPi * 0.5f : kPi * 0.5f, 0);
        if (scene && ImGui::IsKeyPressed(ImGuiKey_Keypad7, false)) viewFrom(0, ctrl ? -kPi * 0.5f + 0.001f : kPi * 0.5f - 0.001f);
        if (ctrl) return;
        if (ImGui::IsKeyPressed(ImGuiKey_N, false)) showSidebar = !showSidebar;
        if (scene && !shift && !alt && ImGui::IsKeyPressed(ImGuiKey_V, false)) { startWalking(); return; }
        if (ImGui::IsKeyPressed(ImGuiKey_T, false)) showToolbar = !showToolbar;
        if (!scene) return;
        if (navDrawing) {
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) stopNavDraw();
            if (ImGui::IsKeyPressed(ImGuiKey_Backspace) && !navPoints.empty()) navPoints.pop_back();
            if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) finishNavDraw();
            return;
        }
        const bool navPicked = walkAreaPicked && selected < 0 && wKind < 0 && splatSel < 0;
        if (!shift && !alt && ImGui::IsKeyPressed(ImGuiKey_Tab, false) && navPicked) { editNavmesh(); return; }
        if (!shift && !alt && ImGui::IsKeyPressed(ImGuiKey_Tab, false) && (meshEdit.active() || wKind == kCollider)) { toggleMeshEdit(); return; }
        if (meshEdit.active()) { meshEditKeys(alt); return; }
        if (shift && ImGui::IsKeyPressed(ImGuiKey_A, false)) { ImGui::OpenPopup("##addAtMouse"); return; }
        if (alt && ImGui::IsKeyPressed(ImGuiKey_A, false)) { selected = splatSel = -1; wKind = wIndex = -1; alsoSelected.clear(); }
        if (ImGui::IsKeyPressed(ImGuiKey_Space, false)) animPlaying = !animPlaying;
        if (shift && ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false)) { animTime = 0; animTick = std::chrono::steady_clock::now(); }
        if (shift && ImGui::IsKeyPressed(ImGuiKey_RightArrow, false)) { animTime = animLength; animTick = std::chrono::steady_clock::now(); }
        if (ImGui::IsKeyPressed(ImGuiKey_G, false)) tool = Tool::Move;
        if (ImGui::IsKeyPressed(ImGuiKey_R, false)) tool = Tool::Rotate;
        if (ImGui::IsKeyPressed(ImGuiKey_S, false)) tool = Tool::Scale;
        if (ImGui::IsKeyPressed(ImGuiKey_B, false)) {   // Draw; again: floor, wall, seat in turn
            if (tool == Tool::DrawFloor && !painting) drawWhat = static_cast<DrawWhat>((static_cast<int>(drawWhat) + 1) % 3);
            tool = Tool::DrawFloor;
        }
        if (tool == Tool::DrawFloor && drawWhat == DrawWhat::Floor && !shapeCorners.empty() && floorShape == FloorShape::Polygon) {
            if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) closePolygon(shift);
            if (ImGui::IsKeyPressed(ImGuiKey_Backspace)) shapeCorners.pop_back();
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) { shapeCorners.clear(); return; }
        }
        if (tool == Tool::DrawFloor && drawWhat == DrawWhat::Floor && !painting && !flying && ImGui::IsKeyPressed(ImGuiKey_Q, false)) {
            floorShape = static_cast<FloorShape>((static_cast<int>(floorShape) + 1) % static_cast<int>(FloorShape::kCount));
            shapeCorners.clear();
        }
        if (tool == Tool::DrawFloor && ImGui::IsKeyPressed(ImGuiKey_LeftBracket)) floorBrush = std::max(0.05f, floorBrush / 1.25f);
        if (tool == Tool::DrawFloor && ImGui::IsKeyPressed(ImGuiKey_RightBracket)) floorBrush = std::min(5.0f, floorBrush * 1.25f);
        // X asks first (Blender's "OK? Delete"); Delete deletes
        if (ImGui::IsKeyPressed(ImGuiKey_X, false) && (selected >= 0 || wKind >= 0 || splatSel >= 0 || navPicked)) ImGui::OpenPopup("##deleteAsk");
        if (ImGui::IsKeyPressed(ImGuiKey_Delete, false)) { if (navPicked) resetWalk(); else if (wKind >= 0) deleteWorld(); else deleteSelected(); }
        if (ImGui::IsKeyPressed(ImGuiKey_W, false)) showWorld = !showWorld;
        if (ImGui::IsKeyPressed(ImGuiKey_I, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadDivide, false)) toggleIsolate();
        if (ImGui::IsKeyPressed(ImGuiKey_H, false)) { if (alt) unhideAll(); else if (selected >= 0) toggleHidden(selected); else if (splatSel >= 0) toggleSplatHidden(splatSel); }
        if (ImGui::IsKeyPressed(ImGuiKey_F, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadDecimal, false)) { if (wKind >= 0) frameWorld(wKind, wIndex); else frameSelected(); }
        if (ImGui::IsKeyPressed(ImGuiKey_Home, false)) frameAll();
        if (ImGui::IsKeyPressed(ImGuiKey_Keypad0, false) || ImGui::IsKeyPressed(ImGuiKey_P, false)) cam.playerView();
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            if (isolating) toggleIsolate();
            selected = splatSel = -1; wKind = wIndex = -1;
        }
    }

    // Eye toggle drawn like Blender's outliner restriction column.
    bool eyeButton(const char* id, bool open) {
        const float sz = ImGui::GetFrameHeight();
        ImVec2 p = ImGui::GetCursorScreenPos();
        bool clicked = ImGui::InvisibleButton(id, ImVec2(sz, sz * 0.8f));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 c(p.x + sz * 0.5f, p.y + sz * 0.4f);
        ImU32 color = col(ImGui::IsItemHovered() ? 0xffffff : open ? 0xc8c8c8 : 0x6a6a6a);
        if (open) {
            dl->AddEllipse(c, ImVec2(sz * 0.30f, sz * 0.17f), color, 0, 0, 1.4f * scale);
            dl->AddCircleFilled(c, sz * 0.09f, color);
        } else {
            dl->PathArcTo(ImVec2(c.x, c.y - sz * 0.12f), sz * 0.30f, 0.25f * kPi, 0.75f * kPi, 12);
            dl->PathStroke(color, 0, 1.4f * scale);
        }
        return clicked;
    }

    // The name a set of repeated objects shares: trailing numbers, "(n)", "INST", "LOD", "copy" and a "_v" version
    // prefix are dropped ("LightFixtureB3" -> "LightFixtureB", "plant BB10 13 INST(1)" -> "plant BB").
    static std::string familyOf(std::string n) {
        auto strip = [&](void) -> bool {
            const size_t len = n.size();
            while (!n.empty() && (n.back() == ' ' || n.back() == '_' || n.back() == '-' || n.back() == '.')) n.pop_back();
            if (!n.empty() && n.back() == ')') { const size_t o = n.rfind('('); if (o != std::string::npos) n.erase(o); }
            while (!n.empty() && std::isdigit(static_cast<unsigned char>(n.back()))) n.pop_back();
            for (const char* suf : {"inst", "INST", "Inst", "lod", "LOD", "copy", "Copy"}) {
                const size_t sl = std::strlen(suf);
                if (n.size() > sl && n.compare(n.size() - sl, sl, suf) == 0) { n.erase(n.size() - sl); break; }
            }
            if (n.size() > 2 && (n.back() == 'v' || n.back() == 'V') && !std::isalpha(static_cast<unsigned char>(n[n.size() - 2]))) n.pop_back();
            return n.size() != len;
        };
        const std::string orig = n;
        while (strip()) {}
        return n.size() >= 3 ? n : orig;
    }

    // ── Icons: the viewport toolbar's tools, the editors, the Properties tabs, navigation and playback ──
    enum class ToolIcon {
        Move, Rotate, Scale, DrawFloor, Global, Local, PlayerView, FrameAll,
        Viewport, Outliner, Properties, Timeline,                  // the editors (an area's editor button)
        Object, Walk, Scene, Bundle, Headset,                      // the Properties tabs
        ActiveTool, Physics, MeshData, Output,
        Zoom, Pan, Play, Pause, SkipStart, SkipEnd, Sound, Muted   // navigation, playback
    };

    // A small line icon in a square of side `size` centred on `c`.
    void drawToolIcon(ImDrawList* dl, ToolIcon icon, ImVec2 c, float size, ImU32 color) {
        const float r = size * 0.5f, t = std::max(1.0f, 1.6f * scale);
        auto arrowHead = [&](ImVec2 tip, ImVec2 dir) {   // dir: unit vector the arrow points along
            const float l = r * 0.32f;
            const ImVec2 back(tip.x - dir.x * l, tip.y - dir.y * l), side(-dir.y * l * 0.7f, dir.x * l * 0.7f);
            dl->AddTriangleFilled(tip, ImVec2(back.x + side.x, back.y + side.y), ImVec2(back.x - side.x, back.y - side.y), color);
        };
        switch (icon) {
            case ToolIcon::Move: {
                dl->AddLine(ImVec2(c.x - r * 0.8f, c.y), ImVec2(c.x + r * 0.8f, c.y), color, t);
                dl->AddLine(ImVec2(c.x, c.y - r * 0.8f), ImVec2(c.x, c.y + r * 0.8f), color, t);
                arrowHead(ImVec2(c.x + r, c.y), ImVec2(1, 0)); arrowHead(ImVec2(c.x - r, c.y), ImVec2(-1, 0));
                arrowHead(ImVec2(c.x, c.y - r), ImVec2(0, -1)); arrowHead(ImVec2(c.x, c.y + r), ImVec2(0, 1));
                break;
            }
            case ToolIcon::Rotate: {
                dl->PathArcTo(c, r * 0.72f, -1.2f, 3.9f, 24);
                dl->PathStroke(color, 0, t);
                arrowHead(ImVec2(c.x + std::cos(-1.2f) * r * 0.72f, c.y + std::sin(-1.2f) * r * 0.72f), ImVec2(0.93f, 0.36f));
                break;
            }
            case ToolIcon::Scale: {
                dl->AddRect(ImVec2(c.x - r * 0.8f, c.y - r * 0.1f), ImVec2(c.x + r * 0.1f, c.y + r * 0.8f), color, 1.5f * scale, 0, t);
                dl->AddLine(ImVec2(c.x - r * 0.1f, c.y + r * 0.1f), ImVec2(c.x + r * 0.7f, c.y - r * 0.7f), color, t);
                arrowHead(ImVec2(c.x + r * 0.85f, c.y - r * 0.85f), ImVec2(0.707f, -0.707f));
                break;
            }
            case ToolIcon::DrawFloor: {
                dl->AddLine(ImVec2(c.x + r * 0.75f, c.y - r * 0.75f), ImVec2(c.x - r * 0.15f, c.y + r * 0.15f), color, t * 1.6f);
                dl->AddCircleFilled(ImVec2(c.x - r * 0.4f, c.y + r * 0.4f), r * 0.32f, color);
                dl->AddLine(ImVec2(c.x - r * 0.95f, c.y + r * 0.9f), ImVec2(c.x + r * 0.2f, c.y + r * 0.9f), color, t);
                break;
            }
            case ToolIcon::Global: {
                dl->AddCircle(c, r * 0.8f, color, 24, t);
                dl->AddEllipse(c, ImVec2(r * 0.35f, r * 0.8f), color, 0, 20, t);
                dl->AddLine(ImVec2(c.x - r * 0.8f, c.y), ImVec2(c.x + r * 0.8f, c.y), color, t);
                break;
            }
            case ToolIcon::Local: {   // a little cube: its own axes
                const float a = r * 0.55f, d = r * 0.3f;
                dl->AddRect(ImVec2(c.x - a, c.y - a + d), ImVec2(c.x + a - d, c.y + a), color, 0, 0, t);
                dl->AddLine(ImVec2(c.x - a, c.y - a + d), ImVec2(c.x - a + d, c.y - a), color, t);
                dl->AddLine(ImVec2(c.x + a - d, c.y - a + d), ImVec2(c.x + a, c.y - a), color, t);
                dl->AddLine(ImVec2(c.x + a - d, c.y + a), ImVec2(c.x + a, c.y + a - d), color, t);
                dl->AddLine(ImVec2(c.x - a + d, c.y - a), ImVec2(c.x + a, c.y - a), color, t);
                dl->AddLine(ImVec2(c.x + a, c.y - a), ImVec2(c.x + a, c.y + a - d), color, t);
                break;
            }
            case ToolIcon::PlayerView: {   // a head and shoulders
                dl->AddCircle(ImVec2(c.x, c.y - r * 0.35f), r * 0.3f, color, 16, t);
                dl->PathArcTo(ImVec2(c.x, c.y + r * 0.85f), r * 0.65f, 3.4f, 6.02f, 16);
                dl->PathStroke(color, 0, t);
                break;
            }
            case ToolIcon::Viewport: {   // a cube in perspective
                const float a = r * 0.55f, d = r * 0.32f;
                const ImVec2 f0(c.x - a, c.y - a + d), f1(c.x + a - d, c.y + a);
                dl->AddRect(f0, f1, color, 0, 0, t);
                dl->AddLine(f0, ImVec2(f0.x + d, f0.y - d), color, t);
                dl->AddLine(ImVec2(f1.x, f0.y), ImVec2(f1.x + d, f0.y - d), color, t);
                dl->AddLine(ImVec2(f1.x, f1.y), ImVec2(f1.x + d, f1.y - d), color, t);
                dl->AddLine(ImVec2(f0.x + d, f0.y - d), ImVec2(f1.x + d, f0.y - d), color, t);
                dl->AddLine(ImVec2(f1.x + d, f0.y - d), ImVec2(f1.x + d, f1.y - d), color, t);
                break;
            }
            case ToolIcon::Outliner: {   // an indented list
                for (int k = 0; k < 3; ++k) {
                    const float y = c.y + (k - 1) * r * 0.6f, x0 = c.x - r * 0.75f + (k ? r * 0.35f : 0);
                    dl->AddRectFilled(ImVec2(x0, y - r * 0.12f), ImVec2(x0 + r * 0.24f, y + r * 0.12f), color, 1.0f);
                    dl->AddLine(ImVec2(x0 + r * 0.4f, y), ImVec2(c.x + r * 0.8f, y), color, t);
                }
                break;
            }
            case ToolIcon::Properties: {   // a wrench
                dl->AddLine(ImVec2(c.x - r * 0.6f, c.y + r * 0.6f), ImVec2(c.x + r * 0.15f, c.y - r * 0.15f), color, t * 1.8f);
                dl->PathArcTo(ImVec2(c.x + r * 0.35f, c.y - r * 0.35f), r * 0.38f, 2.4f, 2.4f + 4.7f, 16);
                dl->PathStroke(color, 0, t * 1.4f);
                break;
            }
            case ToolIcon::Timeline: {   // a clock
                dl->AddCircle(c, r * 0.78f, color, 24, t);
                dl->AddLine(c, ImVec2(c.x, c.y - r * 0.5f), color, t);
                dl->AddLine(c, ImVec2(c.x + r * 0.38f, c.y), color, t);
                break;
            }
            case ToolIcon::Object: {   // a small cube in Frame Studio's blue
                const float a = r * 0.5f, d = r * 0.28f;
                const ImU32 o = col(kAccent);
                dl->AddRectFilled(ImVec2(c.x - a, c.y - a + d), ImVec2(c.x + a - d, c.y + a), o, 1.5f * scale);
                dl->AddQuadFilled(ImVec2(c.x - a, c.y - a + d), ImVec2(c.x - a + d, c.y - a), ImVec2(c.x + a, c.y - a), ImVec2(c.x + a - d, c.y - a + d), col(mix(kAccent, 0xffffff, 0.45f)));
                dl->AddQuadFilled(ImVec2(c.x + a - d, c.y - a + d), ImVec2(c.x + a, c.y - a), ImVec2(c.x + a, c.y + a - d), ImVec2(c.x + a - d, c.y + a), col(mix(kAccent, 0x000000, 0.4f)));
                break;
            }
            case ToolIcon::Walk: {   // two footprints
                for (int k = -1; k <= 1; k += 2) {
                    const ImVec2 f(c.x + k * r * 0.32f, c.y + k * r * 0.22f);
                    dl->AddEllipseFilled(f, ImVec2(r * 0.22f, r * 0.4f), col(kAccent));
                    dl->AddCircleFilled(ImVec2(f.x, f.y - r * 0.55f), r * 0.14f, col(kAccent));
                }
                break;
            }
            case ToolIcon::Scene: {   // a framed landscape: the environment's picture
                const ImVec2 a(c.x - r * 0.8f, c.y - r * 0.6f), b(c.x + r * 0.8f, c.y + r * 0.6f);
                dl->AddRectFilled(a, b, col(mix(kAccent, 0x000000, 0.55f)), 2.0f * scale);
                dl->AddTriangleFilled(ImVec2(a.x + r * 0.1f, b.y - r * 0.1f), ImVec2(c.x - r * 0.2f, c.y - r * 0.15f), ImVec2(c.x + r * 0.35f, b.y - r * 0.1f), col(mix(kAccent, 0xffffff, 0.35f)));
                dl->AddTriangleFilled(ImVec2(c.x, b.y - r * 0.1f), ImVec2(c.x + r * 0.4f, c.y + r * 0.05f), ImVec2(b.x - r * 0.1f, b.y - r * 0.1f), col(mix(kAccent, 0xffffff, 0.75f)));
                dl->AddCircleFilled(ImVec2(c.x + r * 0.45f, c.y - r * 0.28f), r * 0.14f, col(0xffffff));
                dl->AddRect(a, b, color, 2.0f * scale, 0, 1.0f);
                break;
            }
            case ToolIcon::Bundle: {   // a box
                dl->AddRect(ImVec2(c.x - r * 0.75f, c.y - r * 0.35f), ImVec2(c.x + r * 0.75f, c.y + r * 0.7f), color, 1.5f * scale, 0, t);
                dl->AddRectFilled(ImVec2(c.x - r * 0.85f, c.y - r * 0.7f), ImVec2(c.x + r * 0.85f, c.y - r * 0.3f), color, 1.5f * scale);
                dl->AddLine(ImVec2(c.x - r * 0.25f, c.y + r * 0.05f), ImVec2(c.x + r * 0.25f, c.y + r * 0.05f), color, t);
                break;
            }
            case ToolIcon::Headset: {   // goggles and a strap
                dl->AddRect(ImVec2(c.x - r * 0.8f, c.y - r * 0.4f), ImVec2(c.x + r * 0.8f, c.y + r * 0.35f), color, 4.0f * scale, 0, t);
                dl->AddLine(ImVec2(c.x - r * 0.1f, c.y + r * 0.35f), ImVec2(c.x, c.y + r * 0.1f), color, t);
                dl->AddLine(ImVec2(c.x + r * 0.1f, c.y + r * 0.35f), ImVec2(c.x, c.y + r * 0.1f), color, t);
                dl->AddLine(ImVec2(c.x - r * 0.8f, c.y - r * 0.1f), ImVec2(c.x - r * 1.0f, c.y - r * 0.1f), color, t);
                dl->AddLine(ImVec2(c.x + r * 0.8f, c.y - r * 0.1f), ImVec2(c.x + r * 1.0f, c.y - r * 0.1f), color, t);
                break;
            }
            case ToolIcon::ActiveTool: {   // a screwdriver, as Blender's Tool tab
                const ImVec2 a(c.x - r * 0.8f, c.y + r * 0.8f), m(c.x - r * 0.15f, c.y + r * 0.15f), b(c.x + r * 0.75f, c.y - r * 0.75f);
                dl->AddLine(a, m, color, t * 2.6f);                         // the handle
                dl->AddLine(m, b, color, t);                                // the shaft
                dl->AddLine(ImVec2(b.x - r * 0.18f, b.y - r * 0.08f), ImVec2(b.x + r * 0.08f, b.y + r * 0.18f), color, t);   // its tip
                break;
            }
            case ToolIcon::Physics: {   // a ball in flight: Blender's Physics tab
                const ImVec2 ball(c.x + r * 0.3f, c.y - r * 0.3f);
                dl->AddCircleFilled(ball, r * 0.36f, col(kAccent), 16);
                for (int k = -1; k <= 1; ++k) {
                    const float o = k * r * 0.22f;
                    dl->AddLine(ImVec2(ball.x - r * 0.45f + o, ball.y + r * 0.45f + o), ImVec2(ball.x - r * 1.0f + o, ball.y + r * 1.0f + o), color, t);
                }
                break;
            }
            case ToolIcon::MeshData: {   // a triangle of corners
                const ImU32 g = col(kAccent);
                const ImVec2 p0(c.x, c.y - r * 0.72f), p1(c.x - r * 0.78f, c.y + r * 0.6f), p2(c.x + r * 0.78f, c.y + r * 0.6f);
                dl->AddTriangle(p0, p1, p2, g, t);
                const float d = r * 0.16f;
                for (const ImVec2& p : {p0, p1, p2}) dl->AddRectFilled(ImVec2(p.x - d, p.y - d), ImVec2(p.x + d, p.y + d), color);
                break;
            }
            case ToolIcon::Output: {   // a printer, as Blender's Output tab
                dl->AddRect(ImVec2(c.x - r * 0.45f, c.y - r * 0.8f), ImVec2(c.x + r * 0.45f, c.y - r * 0.2f), color, 0, 0, t);   // the paper in
                dl->AddRectFilled(ImVec2(c.x - r * 0.85f, c.y - r * 0.25f), ImVec2(c.x + r * 0.85f, c.y + r * 0.4f), color, 1.5f * scale);
                dl->AddRect(ImVec2(c.x - r * 0.45f, c.y + r * 0.2f), ImVec2(c.x + r * 0.45f, c.y + r * 0.8f), color, 0, 0, t);   // the page out
                break;
            }
            case ToolIcon::Zoom: {   // a magnifier
                dl->AddCircle(ImVec2(c.x - r * 0.15f, c.y - r * 0.15f), r * 0.45f, color, 20, t);
                dl->AddLine(ImVec2(c.x + r * 0.18f, c.y + r * 0.18f), ImVec2(c.x + r * 0.7f, c.y + r * 0.7f), color, t * 1.6f);
                break;
            }
            case ToolIcon::Pan: {   // an open hand
                dl->AddRectFilled(ImVec2(c.x - r * 0.45f, c.y - r * 0.05f), ImVec2(c.x + r * 0.45f, c.y + r * 0.7f), color, r * 0.3f);
                for (int k = 0; k < 4; ++k) {
                    const float x = c.x - r * 0.36f + k * r * 0.24f;
                    dl->AddRectFilled(ImVec2(x - r * 0.08f, c.y - r * (k == 0 || k == 3 ? 0.45f : 0.7f)), ImVec2(x + r * 0.08f, c.y + r * 0.1f), color, r * 0.08f);
                }
                break;
            }
            case ToolIcon::Play:
                dl->AddTriangleFilled(ImVec2(c.x - r * 0.4f, c.y - r * 0.6f), ImVec2(c.x - r * 0.4f, c.y + r * 0.6f), ImVec2(c.x + r * 0.6f, c.y), color);
                break;
            case ToolIcon::Pause:
                dl->AddRectFilled(ImVec2(c.x - r * 0.5f, c.y - r * 0.55f), ImVec2(c.x - r * 0.15f, c.y + r * 0.55f), color, 1.0f);
                dl->AddRectFilled(ImVec2(c.x + r * 0.15f, c.y - r * 0.55f), ImVec2(c.x + r * 0.5f, c.y + r * 0.55f), color, 1.0f);
                break;
            case ToolIcon::SkipStart:
            case ToolIcon::SkipEnd: {
                const float k = icon == ToolIcon::SkipEnd ? 1.0f : -1.0f;
                dl->AddTriangleFilled(ImVec2(c.x - k * r * 0.45f, c.y - r * 0.55f), ImVec2(c.x - k * r * 0.45f, c.y + r * 0.55f), ImVec2(c.x + k * r * 0.35f, c.y), color);
                dl->AddRectFilled(ImVec2(c.x + k * r * 0.35f - r * 0.1f, c.y - r * 0.55f), ImVec2(c.x + k * r * 0.35f + r * 0.1f, c.y + r * 0.55f), color);
                break;
            }
            case ToolIcon::Sound:
            case ToolIcon::Muted: {   // a speaker, with waves or a cross
                dl->AddRectFilled(ImVec2(c.x - r * 0.75f, c.y - r * 0.22f), ImVec2(c.x - r * 0.45f, c.y + r * 0.22f), color);
                dl->AddTriangleFilled(ImVec2(c.x - r * 0.5f, c.y), ImVec2(c.x - r * 0.05f, c.y - r * 0.6f), ImVec2(c.x - r * 0.05f, c.y + r * 0.6f), color);
                if (icon == ToolIcon::Sound) {
                    dl->PathArcTo(ImVec2(c.x - r * 0.05f, c.y), r * 0.4f, -0.8f, 0.8f, 10); dl->PathStroke(color, 0, t);
                    dl->PathArcTo(ImVec2(c.x - r * 0.05f, c.y), r * 0.72f, -0.8f, 0.8f, 12); dl->PathStroke(color, 0, t);
                } else {
                    dl->AddLine(ImVec2(c.x + r * 0.2f, c.y - r * 0.3f), ImVec2(c.x + r * 0.8f, c.y + r * 0.3f), color, t);
                    dl->AddLine(ImVec2(c.x + r * 0.2f, c.y + r * 0.3f), ImVec2(c.x + r * 0.8f, c.y - r * 0.3f), color, t);
                }
                break;
            }
            case ToolIcon::FrameAll: {   // four corners
                const float a = r * 0.8f, l = r * 0.35f;
                for (int sx = -1; sx <= 1; sx += 2)
                    for (int sy = -1; sy <= 1; sy += 2) {
                        const ImVec2 k(c.x + sx * a, c.y + sy * a);
                        dl->AddLine(k, ImVec2(k.x - sx * l, k.y), color, t);
                        dl->AddLine(k, ImVec2(k.x, k.y - sy * l), color, t);
                    }
                break;
            }
        }
    }

    // Right-click menu for an object (viewport and explorer): what it is for the player first, then the usual.
    bool objMenuOpen = false;               // --selftest: the viewport's object menu is showing
    int menuObject = -1;
    ImVec2 surfButtonAt[kSurfModes];                 // --selftest: the object panel's Surface buttons
    bool surfScroll = false;                         // --selftest: scroll the panel to them (a small window hides them)
    bool rArmed = false;                    // right button down on the viewport: a click opens the menu, a drag flies
    float rMoved = 0;
    void surfaceItems(const std::vector<size_t>& objs) {
        int mode = -2;                      // the one they share (-1: mixed)
        size_t can = 0;
        for (size_t i : objs) { if (!canHaveCollision(objects[i])) continue; ++can; const int m = surfaceMode(objects[i]); mode = mode == -2 ? m : mode == m ? m : -1; }
        ImGui::TextDisabled(objs.size() > 1 ? "Collision (all %zu)" : "Collision", can);
        for (int m = 0; m < kSurfModes; ++m) {
            const uint32_t tint = m == kSurfSolid ? 0xc8b45a : m == kSurfObject ? 0xb07aff : kText;
            ImGui::PushStyleColor(ImGuiCol_Text, hex(can ? tint : kDim));
            const bool hit = ImGui::MenuItem((std::string("    ") + kSurfNames[m]).c_str(), nullptr, mode == m, can > 0);
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", can ? kSurfHelp[m] : "The sky or a far backdrop: nothing to bump into");
            if (hit && mode != m) {
                std::vector<size_t> v;
                for (size_t i : objs) if (canHaveCollision(objects[i])) v.push_back(i);
                setSurfaces(v, m);
            }
        }
    }
    void objectMenu(size_t i) {
        ImGui::TextUnformatted(objects[i].label.c_str());
        ImGui::Separator();
        surfaceItems({i});
        ImGui::Separator();
        if (ImGui::MenuItem("Frame", "F")) { selected = static_cast<int>(i); wKind = wIndex = -1; frameSelected(); }
        if (ImGui::MenuItem(objects[i].hidden ? "Unhide" : "Hide", "H")) toggleHidden(i);
        if (ImGui::MenuItem(isolating ? "Show All" : "Show Only This", "I")) { selected = static_cast<int>(i); wKind = wIndex = -1; toggleIsolate(); }
        if (ImGui::MenuItem("Delete", "X")) { selected = static_cast<int>(i); wKind = wIndex = -1; deleteSelected(); }
        ImGui::Separator();
        clipItems();
    }
    // A world item's right-click menu (the viewport, the explorer): the selected one.
    void worldItemMenu() {
        if (!scene || wKind < 0 || wIndex < 0 || wIndex >= worldCount(wKind)) { clipItems(); return; }
        ImGui::TextUnformatted(worldName(wKind, wIndex).c_str());
        ImGui::Separator();
        if (ImGui::MenuItem("Frame", "F")) frameWorld(wKind, wIndex);
        if (ImGui::MenuItem("Delete", "Delete")) deleteWorld();
        ImGui::Separator();
        clipItems();
    }
    // Copy / Cut / Paste / Duplicate (Edit menu, right-click menus): on what's selected.
    void clipItems() {
        const bool can = canCopy();
        if (ImGui::MenuItem("Copy", "Ctrl+C", false, can)) copySelection(false);
        if (ImGui::MenuItem("Cut", "Ctrl+X", false, can)) copySelection(true);
        if (ImGui::MenuItem("Paste", "Ctrl+V", false, canPaste())) pasteClipboard();
        if (ImGui::MenuItem("Duplicate in Place", "Ctrl+D", false, can && canPaste())) duplicateSelection();
        if (ImGui::MenuItem("Duplicate Beside", "Ctrl+Shift+D", false, can && canPaste())) duplicateSelection(true);
    }

    // ── Files: everything inside the open home's files, by what each thing was. Meta's homes keep each file as it
    //    was cooked: "<the original file>/<hash>/<cooked form>" ("t_lamp.png/8d1b8474/tex_r676"), a scene's
    //    meshes and materials inside it ("shell.usda/__mesh_sub_targets___ms61/root_xform_sm_lbg_vasec_wxuu").
    //    Here the original names and folders show, a scene's meshes, materials and collision meshes grouped under
    //    it, each with what it is; saved, each becomes what it was again (a texture a PNG, a mesh an OBJ, a sound
    //    bank its .bank or the sound in it), or exactly as stored. Read in the background the first time. ──
    enum SaveAs { kSaveRaw, kSavePng, kSaveObj };
    struct FileEntry {
        std::string name, kind;             // its original name, and what it is ("Texture", "Mesh", "Sound bank")
        uint64_t size = 0;
        std::vector<std::string> chain;     // the file, then the entries into the archives (as stored)
        std::string saveName;               // what it was
        int saveAs = kSaveRaw;
    };
    struct FileDir { std::map<std::string, FileDir> dirs; std::vector<FileEntry> files; uint64_t bytes = 0; size_t count = 0; };
    struct FileTree { std::string file; FileDir root; };
    std::vector<FileTree> fileTrees;
    std::string filesFor;                   // the home they were read for
    std::mutex filesMutex;
    std::thread filesReader;
    std::atomic<bool> filesBusy{false};
    static std::string lowerOf(std::string n) { for (char& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return n; }
    static std::string extOf(const std::string& n) { const size_t d = n.find_last_of('.'); return d == std::string::npos ? std::string() : lowerOf(n.substr(d)); }
    static bool isArchiveName(const std::string& n) {
        const std::string e = extOf(n);
        return e == ".zip" || e == ".ovrscene" || e == ".fenv" || e == ".apk";
    }
    // A file that was something before it was cooked: a texture, a scene, a sound bank, a template, a shader...
    static bool isSourceName(const std::string& n) {
        static const std::set<std::string> k = {".png", ".jpg", ".jpeg", ".tga", ".exr", ".hdr", ".bank", ".usda", ".usd", ".usdc", ".fbx",
                                                ".hstf", ".surface", ".wav", ".ogg", ".gltf", ".glb", ".json", ".jsonc", ".ktx", ".mat", ".anim"};
        return k.count(extOf(n)) != 0;
    }
    static bool isHashSeg(const std::string& s) { return s.size() == 8 && s.find_first_not_of("0123456789abcdef") == std::string::npos; }
    // "root_xform_sm_lbg_vasec_wxuu" -> "root_xform_sm_lbg_vasec" (the cook's 4-character tag)
    static std::string untagged(const std::string& s) {
        if (s.size() > 5 && s[s.size() - 5] == '_' && s.substr(s.size() - 4).find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyz") == std::string::npos)
            return s.substr(0, s.size() - 5);
        return s;
    }
    // "__mesh_sub_targets___ms61" -> "Meshes"
    static std::string groupName(const std::string& s) {
        if (s.rfind("__mesh_sub_targets", 0) == 0) return "Meshes";
        if (s.rfind("__material_sub_targets", 0) == 0) return "Materials";
        if (s.rfind("__phys_mesh_sub_targets", 0) == 0) return "Collision meshes";
        if (s.rfind("__phys_convex_mesh_sub_targets", 0) == 0) return "Convex collision meshes";
        if (s.rfind("__tex_sub_targets", 0) == 0) return "Texture streams";
        if (s.rfind("__", 0) == 0 && s.find("_sub_targets") != std::string::npos) {
            std::string g = s.substr(2, s.find("_sub_targets") - 2);
            for (char& c : g) if (c == '_') c = ' ';
            if (!g.empty()) g[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(g[0])));
            return g + "s";
        }
        return s;
    }
    static std::string kindOfExt(const std::string& e) {
        if (e == ".png" || e == ".jpg" || e == ".jpeg" || e == ".tga" || e == ".ktx" || e == ".exr" || e == ".hdr") return "Picture";
        if (e == ".ogg" || e == ".wav" || e == ".mp3" || e == ".opus" || e == ".flac") return "Sound";
        if (e == ".bank") return "Sound bank";
        if (e == ".gltf" || e == ".glb" || e == ".fbx" || e == ".obj") return "Model";
        if (e == ".hstf") return "Template";
        if (e == ".json" || e == ".jsonc" || e == ".txt" || e == ".xml") return "Text";
        if (e == ".dex") return "App code";
        return "File";
    }
    // Where a stored entry goes in the tree, and what it is.
    static void describe(const std::string& path, std::vector<std::string>& folders, FileEntry& f) {
        std::vector<std::string> segs;
        for (size_t a = 0; a <= path.size();) { const size_t b = std::min(path.find('/', a), path.size()); if (b > a) segs.push_back(path.substr(a, b - a)); a = b + 1; }
        if (segs.empty()) return;
        size_t k = segs.size() - 1;
        for (size_t i = 0; i + 1 < segs.size(); ++i) if (isSourceName(segs[i])) { k = i; break; }
        folders.assign(segs.begin(), segs.begin() + static_cast<std::ptrdiff_t>(k));
        const std::string asset = segs[k];
        if (k + 1 == segs.size()) {                                    // a plain file, as it is
            f.name = f.saveName = asset;
            f.kind = kindOfExt(extOf(asset));
            return;
        }
        std::vector<std::string> rest;
        for (size_t i = k + 1; i < segs.size(); ++i) if (!isHashSeg(segs[i])) rest.push_back(segs[i]);
        const std::string leaf = rest.empty() ? segs.back() : rest.back(), type = leaf.substr(0, leaf.find('_'));
        const std::string stem = asset.substr(0, asset.find_last_of('.')), e = extOf(asset);
        if (rest.size() <= 1 && rest.size() == 1 && untagged(leaf) == type) {   // the file itself, cooked
            f.name = asset;
            if (type == "tex") {
                f.kind = "Texture";
                if (e == ".exr" || e == ".hdr") f.saveName = asset;     // (HDR: kept as stored)
                else { f.saveName = stem + ".png"; f.saveAs = kSavePng; }
            } else if (type == "bank") { f.kind = "Sound bank"; f.saveName = asset; }
            else if (type == "shader") { f.kind = "Shader"; f.saveName = asset; }
            else if (type == "template") { f.kind = e == ".hstf" ? "Template" : "Template (from " + e.substr(1) + ")"; f.saveName = e == ".hstf" ? asset : stem + ".hstf"; }
            else { f.kind = "Cooked " + type; f.saveName = asset; }
            return;
        }
        folders.push_back(asset);                                       // a scene: what it holds, grouped
        for (size_t i = 0; i + 1 < rest.size(); ++i) folders.push_back(groupName(rest[i]));
        f.name = untagged(leaf);
        const std::string group = rest.size() > 1 ? groupName(rest[rest.size() - 2]) : std::string();
        if (group == "Meshes") { f.kind = "Mesh"; f.saveName = f.name + ".obj"; f.saveAs = kSaveObj; }
        else if (group == "Materials") { f.kind = "Material"; f.saveName = f.name + ".material"; }
        else if (group == "Collision meshes" || group == "Convex collision meshes") {
            f.kind = group == "Collision meshes" ? "Collision mesh" : "Convex collision mesh";
            f.saveName = f.name + ".collision";
        } else if (group == "Texture streams") { f.kind = "Texture stream (more detail for " + asset + ")"; f.saveName = stem + "." + f.name; }
        else { f.kind = group.empty() ? "Part" : group; f.saveName = f.name; }
    }
    // An archive's entries into `dir` (archives inside it become folders, two levels deep).
    static void listArchive(mz_zip_archive& z, const std::vector<std::string>& chain, FileDir& dir, int depth) {
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); ++i) {
            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&z, i, &st) || st.m_is_directory) continue;
            const std::string path = st.m_filename;
            std::vector<std::string> ch = chain;
            ch.push_back(path);
            std::vector<std::string> folders;
            FileEntry f;
            f.size = st.m_uncomp_size;
            f.chain = ch;
            describe(path, folders, f);
            FileDir* d = &dir;
            for (const auto& fo : folders) d = &d->dirs[fo];
            if (depth < 2 && isArchiveName(f.name) && st.m_uncomp_size < (1ull << 29)) {   // (its declared size is allocated: 512 MB at most)
                std::vector<uint8_t> bytes(static_cast<size_t>(st.m_uncomp_size));
                mz_zip_archive in = {};
                if (mz_zip_reader_extract_to_mem(&z, i, bytes.data(), bytes.size(), 0) && mz_zip_reader_init_mem(&in, bytes.data(), bytes.size(), 0)) {
                    listArchive(in, ch, d->dirs[f.name], depth + 1);
                    mz_zip_reader_end(&in);
                    continue;
                }
            }
            d->files.push_back(std::move(f));
        }
    }
    static void tally(FileDir& d) {
        d.bytes = 0; d.count = d.files.size();
        for (const auto& f : d.files) d.bytes += f.size;
        for (auto& kv : d.dirs) { tally(kv.second); d.bytes += kv.second.bytes; d.count += kv.second.count; }
    }
    void readFiles() {
        std::string key;
        for (const auto& p : homePaths) key += p + "|";
        if (key == filesFor || filesBusy) return;
        if (filesReader.joinable()) filesReader.join();
        filesFor = key;
        filesBusy = true;
        { std::lock_guard<std::mutex> l(filesMutex); fileTrees.clear(); }
        filesReader = std::thread([this, paths = homePaths, key] {
            std::vector<FileTree> trees;
            for (const auto& p : paths) try {   // (a damaged archive's sizes running memory out: that file isn't listed)
                FileTree t;
                t.file = p;
                mz_zip_archive z = {};
                if (mz_zip_reader_init_file(&z, p.c_str(), 0)) { listArchive(z, {p}, t.root, 0); mz_zip_reader_end(&z); }
                else {                                                 // a model file: itself
                    std::error_code ec;
                    FileEntry f;
                    f.name = f.saveName = narrow(fs::path(widen(p)).filename().wstring());
                    f.kind = kindOfExt(extOf(f.name));
                    f.size = fs::file_size(fs::path(widen(p)), ec);
                    f.chain = {p};
                    t.root.files.push_back(f);
                }
                tally(t.root);
                trees.push_back(std::move(t));
            } catch (const std::exception&) {}
            std::lock_guard<std::mutex> l(filesMutex);
            if (filesFor == key) fileTrees = std::move(trees);
            filesBusy = false;
        });
    }
    // A file's bytes as stored, opened down its chain of archives.
    static std::vector<uint8_t> readFileEntry(const std::vector<std::string>& chain) {
        std::vector<uint8_t> bytes;
        if (chain.empty()) return bytes;
        if (chain.size() == 1) { std::ifstream f(fs::path(widen(chain[0])), std::ios::binary); bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()); return bytes; }
        mz_zip_archive z = {};
        if (!mz_zip_reader_init_file(&z, chain[0].c_str(), 0)) return bytes;
        std::vector<uint8_t> outer;
        for (size_t k = 1; k < chain.size(); ++k) {
            size_t n = 0;
            void* p = mz_zip_reader_extract_file_to_heap(&z, chain[k].c_str(), &n, 0);
            mz_zip_reader_end(&z);
            if (!p) return {};
            bytes.assign(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + n);
            mz_free(p);
            if (k + 1 == chain.size()) return bytes;
            outer = std::move(bytes);
            z = {};
            if (!mz_zip_reader_init_mem(&z, outer.data(), outer.size(), 0)) return {};
        }
        return bytes;
    }
    static std::string sizeText(uint64_t b) {
        char t[32];
        if (b >= 1048576) std::snprintf(t, sizeof t, "%.1f MB", b / 1048576.0);
        else if (b >= 1024) std::snprintf(t, sizeof t, "%.0f KB", b / 1024.0);
        else std::snprintf(t, sizeof t, "%llu B", static_cast<unsigned long long>(b));
        return t;
    }
    static bool isSoundKind(const std::string& k) { return k == "Sound" || k == "Sound bank"; }
    // Saves a file: as what it was (asStored false), or exactly as stored; a sound bank's sound as an Ogg (asOgg).
    void saveFileCopy(const FileEntry& f, bool asStored, bool asOgg = false) {
        std::vector<uint8_t> bytes = readFileEntry(f.chain);
        if (bytes.empty()) { setStatus("Couldn't read " + f.name); return; }
        std::string name = asStored ? f.chain.back().substr(f.chain.back().find_last_of('/') + 1) : f.saveName;
        if (asOgg) {                                                   // the sound in an FMOD bank, as the Ogg it plays
            std::string why;
            bytes = fsb5::ambienceOgg(std::vector<const std::vector<uint8_t>*>{&bytes}, &why);
            if (bytes.empty()) { setStatus("No sound Frame Studio can play in " + f.name); return; }
            const size_t q0 = why.find('"'), q1 = q0 == std::string::npos ? q0 : why.find('"', q0 + 1);
            name = (q1 != std::string::npos ? why.substr(q0 + 1, q1 - q0 - 1) : f.name) + ".ogg";
        } else if (!asStored && f.saveAs == kSavePng) {               // a cooked texture: the picture again
            RendtxtrInfo ti;
            std::vector<uint8_t> rgba;
            if (!parseRendtxtrHeader(bytes, ti) || static_cast<uint64_t>(ti.rawDataOffset) + ti.rawDataLen > bytes.size() ||
                !astc::decodeASTC(bytes.data() + ti.rawDataOffset, ti.rawDataLen, ti.width, ti.height, ti.blockW, ti.blockH, rgba, false) ||
                rgba.size() < static_cast<size_t>(ti.width) * ti.height * 4) {
                setStatus("Couldn't turn " + f.name + " back into a picture: saving it as stored");
                name = f.chain.back().substr(f.chain.back().find_last_of('/') + 1);
            } else {
                std::vector<uint8_t> png;
                stbi_write_png_to_func([](void* ctx, void* data, int size) {
                    auto* v = static_cast<std::vector<uint8_t>*>(ctx);
                    v->insert(v->end(), static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + size);
                }, &png, static_cast<int>(ti.width), static_cast<int>(ti.height), 4, rgba.data(), static_cast<int>(ti.width) * 4);
                bytes = std::move(png);
            }
        } else if (!asStored && f.saveAs == kSaveObj) {               // a cooked mesh: an OBJ of it
            std::vector<float> pos, uv;
            std::vector<u32> idx;
            if (!parseRendMesh(bytes, pos, uv, idx) || pos.empty()) {
                setStatus("Couldn't read " + f.name + " as a mesh: saving it as stored");
                name = f.chain.back().substr(f.chain.back().find_last_of('/') + 1);
            } else {
                std::string o = "# " + f.name + ", from " + f.chain.back() + " (Frame Studio)\no " + f.name + "\n";
                char ln[128];
                for (size_t v = 0; v + 2 < pos.size(); v += 3) { std::snprintf(ln, sizeof ln, "v %.6g %.6g %.6g\n", pos[v], pos[v + 1], pos[v + 2]); o += ln; }
                const bool hasUv = uv.size() / 2 == pos.size() / 3;
                if (hasUv) for (size_t v = 0; v + 1 < uv.size(); v += 2) { std::snprintf(ln, sizeof ln, "vt %.6g %.6g\n", uv[v], 1.0f - uv[v + 1]); o += ln; }
                for (size_t t = 0; t + 2 < idx.size(); t += 3) {
                    const u32 a = idx[t] + 1, b = idx[t + 1] + 1, c = idx[t + 2] + 1;
                    if (hasUv) std::snprintf(ln, sizeof ln, "f %u/%u %u/%u %u/%u\n", a, a, b, b, c, c);
                    else std::snprintf(ln, sizeof ln, "f %u %u %u\n", a, b, c);
                    o += ln;
                }
                bytes.assign(o.begin(), o.end());
            }
        }
        saveSoundAs(bytes, name);
    }
    void filesSection(float h) {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col(0x2a2333));
        const bool open = collapsed.count(3001) != 0;                  // closed until opened (reading takes a moment)
        if (ImGui::Selectable("##fileshdr", false, ImGuiSelectableFlags_AllowOverlap, ImVec2(w, h))) {
            if (open) collapsed.erase(3001); else collapsed.insert(3001);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Everything inside the home's files, under the names they had before Meta cooked them.\nRight-click one to save it as what it was (a texture a PNG, a mesh an OBJ), or exactly as stored.");
        dl->AddText(ImVec2(p.x + 8 * scale, p.y + (h - ImGui::GetTextLineHeight()) * 0.5f), col(kAccent), open ? "▾  Files" : "▸  Files");
        if (!open) return;
        readFiles();
        std::lock_guard<std::mutex> l(filesMutex);
        if (fileTrees.empty()) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 14 * scale);
            ImGui::TextDisabled(filesBusy ? "Reading the files…" : "No files");
            return;
        }
        ImGui::PushStyleVar(ImGuiStyleVar_IndentSpacing, 14 * scale);
        std::function<void(const FileDir&)> dir = [&](const FileDir& d) {
            for (const auto& kv : d.dirs) {
                ImGui::PushID(kv.first.c_str());
                const bool group = kv.first == "Meshes" || kv.first == "Materials" || kv.first == "Collision meshes" ||
                                   kv.first == "Convex collision meshes" || kv.first == "Texture streams";
                if (group) ImGui::PushStyleColor(ImGuiCol_Text, hex(kHeading));
                const bool o = ImGui::TreeNodeEx("##dir", ImGuiTreeNodeFlags_SpanAvailWidth, "%s", kv.first.c_str());
                if (group) ImGui::PopStyleColor();
                ImGui::SameLine();
                ImGui::TextDisabled("%zu · %s", kv.second.count, sizeText(kv.second.bytes).c_str());
                if (o) { dir(kv.second); ImGui::TreePop(); }
                ImGui::PopID();
            }
            for (size_t i = 0; i < d.files.size(); ++i) {
                const FileEntry& f = d.files[i];
                ImGui::PushID(static_cast<int>(i));
                ImGui::PushStyleColor(ImGuiCol_Text, hex(isSoundKind(f.kind) ? kAccent : 0xd8d8d8));
                ImGui::TreeNodeEx("##file", ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_SpanAvailWidth, "%s", f.name.c_str());
                ImGui::PopStyleColor();
                const bool hov = ImGui::IsItemHovered();
                const bool menu = ImGui::BeginPopupContextItem("##filemenu");
                ImGui::SameLine();
                ImGui::TextDisabled("%s · %s", f.kind.c_str(), sizeText(f.size).c_str());
                std::string stored;
                for (size_t k = 0; k < f.chain.size(); ++k) stored += (k ? "\n  › " : "") + (k ? f.chain[k] : narrow(fs::path(widen(f.chain[k])).filename().wstring()));
                if (hov) ImGui::SetTooltip("%s (%s)\nStored in the home as:\n%s", f.name.c_str(), f.kind.c_str(), stored.c_str());
                if (menu) {
                    ImGui::TextDisabled("%s · %s", f.name.c_str(), f.kind.c_str());
                    ImGui::Separator();
                    if (ImGui::MenuItem(("Save as " + f.saveName + "…").c_str())) saveFileCopy(f, false);
                    if (f.saveAs != kSaveRaw || f.saveName != f.chain.back().substr(f.chain.back().find_last_of('/') + 1))
                        if (ImGui::MenuItem("Save as Stored (cooked)…")) saveFileCopy(f, true);
                    if (f.kind == "Sound bank" && ImGui::MenuItem("Save Its Sound as Ogg…")) saveFileCopy(f, false, true);
                    if (ImGui::MenuItem("Copy Where It's Stored")) ImGui::SetClipboardText(stored.c_str());
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
        };
        for (size_t t = 0; t < fileTrees.size(); ++t) {
            ImGui::PushID(static_cast<int>(t) + 31000);
            const bool o = ImGui::TreeNodeEx("##src", ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen, "%s",
                                             narrow(fs::path(widen(fileTrees[t].file)).filename().wstring()).c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("%zu files · %s", fileTrees[t].root.count, sizeText(fileTrees[t].root.bytes).c_str());
            if (o) { dir(fileTrees[t].root); ImGui::TreePop(); }
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
    }

    void outliner(float height) {
        testEyes.clear();
        // (its display mode and filter are in the Outliner's header)
        ImGui::BeginChild("outliner", ImVec2(0, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, hex(kList));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("rows", ImVec2(0, 0), ImGuiChildFlags_None);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
        std::string f = filter;
        for (char& c : f) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (!scene || (objects.empty() && splatItems.empty())) {
            ImGui::SetCursorPos(ImVec2(10 * scale, 8 * scale));
            ImGui::TextDisabled(scene ? "Loading…" : "No home open");
        }
        auto matches = [&](const Object& o) {
            if (o.deleted) return false;
            if (f.empty()) return true;
            std::string n = o.label + " " + o.name;
            for (char& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return n.find(f) != std::string::npos;
        };
        int row = 0;
        const float h = ImGui::GetFrameHeight(), indent = 14 * scale;
        // Rows outside the list's visible part take their space and draw nothing: a home with thousands of objects
        // drew every one of them every frame (storybook: ~1.5 ms of UI a frame).
        auto rowVisible = [&]() {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            if (ImGui::IsRectVisible(p, ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y + h))) return true;
            ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, h));
            return false;
        };
        // A collapsible header row (arrow, label, count) with an eye that shows/hides everything inside it.
        // Folders, object rows and world groups each get their own ID namespace: a folder key (src * 100 + category)
        // and an object index are both small numbers, and sharing one space gave a folder's eye the same ID as an
        // object's (ImGui's "conflicting ID" error; the folder's eye didn't hide it).
        auto header = [&](int key, const std::string& text, int depth, const std::vector<size_t>& members, bool strong) -> bool {
            const bool open = !f.empty() || !collapsed.count(key);
            if (!rowVisible()) return open;   // scrolled out of view: only its space
            ImGui::PushID("folder");
            ImGui::PushID(key);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float w = ImGui::GetContentRegionAvail().x;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            // a colour for each level of nesting (so a folder's insides read apart from its neighbours): its icon, and
            // a wash of it over the theme's panel behind the row
            static const uint32_t kFolderTint[4] = {0xe0a83a, 0x3fb8a6, 0x5b8ef0, 0xe0708f};   // amber, teal, blue, rose
            const uint32_t tint = kFolderTint[depth & 3];
            dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col(mix(kList, tint, strong ? 0.16f : 0.10f)));
            dl->AddRectFilled(p, ImVec2(p.x + 2 * scale, p.y + h), col(tint, 0.8f));   // its colour down the left edge
            ImGui::SetCursorScreenPos(p);
            if (ImGui::Selectable("##hdr", false, ImGuiSelectableFlags_AllowOverlap, ImVec2(w, h)) && f.empty()) {
                if (open) collapsed.insert(key); else collapsed.erase(key);
            }
            if (ImGui::BeginPopupContextItem("##hdrmenu")) {   // one surface role for everything in the folder
                ImGui::TextUnformatted(text.c_str());
                ImGui::Separator();
                surfaceItems(members);
                ImGui::EndPopup();
            }
            const float x = p.x + 8 * scale + depth * indent, cy = p.y + h * 0.5f, a = h * 0.16f;
            if (open) dl->AddTriangleFilled(ImVec2(x - a, cy - a * 0.6f), ImVec2(x + a, cy - a * 0.6f), ImVec2(x, cy + a * 0.8f), col(kDim));
            else dl->AddTriangleFilled(ImVec2(x - a * 0.6f, cy - a), ImVec2(x - a * 0.6f, cy + a), ImVec2(x + a * 0.8f, cy), col(kDim));
            const float ty = p.y + (h - ImGui::GetTextLineHeight()) * 0.5f;
            {   // folder: a tab and a body in its colour; open ones a lighter body with the outline in the colour
                const float fx = x + 11 * scale, fw = 13 * scale, fh = 9 * scale, fy = cy - fh * 0.5f + 1 * scale;
                const ImU32 fc = col(tint, strong ? 1.0f : 0.85f);
                dl->AddRectFilled(ImVec2(fx, fy - 2 * scale), ImVec2(fx + fw * 0.45f, fy + 1 * scale), fc, 1.5f * scale);
                if (open) {
                    dl->AddRectFilled(ImVec2(fx, fy), ImVec2(fx + fw, fy + fh), col(tint, 0.35f), 1.5f * scale);
                    dl->AddRect(ImVec2(fx, fy), ImVec2(fx + fw, fy + fh), fc, 1.5f * scale, 0, 1.3f * scale);
                } else dl->AddRectFilled(ImVec2(fx, fy), ImVec2(fx + fw, fy + fh), fc, 1.5f * scale);
            }
            const std::string count = std::to_string(members.size());
            const ImVec2 cs = ImGui::CalcTextSize(count.c_str());
            // Long folder names stop before the count and the eye instead of running under them.
            dl->PushClipRect(p, ImVec2(p.x + w - h - cs.x - 16 * scale, p.y + h), true);
            dl->AddText(ImVec2(x + 30 * scale, ty), col(strong ? kText : mix(kText, kDim, 0.3f)), text.c_str());
            dl->PopClipRect();
            dl->AddText(ImVec2(p.x + w - h - cs.x - 10 * scale, ty), col(kDim), count.c_str());
            bool anyShown = false;
            for (size_t i : members) anyShown |= !objects[i].hidden;
            ImGui::SetCursorScreenPos(ImVec2(p.x + w - h - 4 * scale, p.y + h * 0.1f));
            const ImVec2 eyeAt = ImGui::GetCursorScreenPos();
            if (eyeButton("eye", anyShown)) {
                beginBatch();
                for (size_t i : members)            // anything shown: hide the rest of them too; all hidden: show them all
                    if (objects[i].hidden != anyShown) toggleHidden(i);
                endBatch();
            }
            if (testing && ImGui::IsRectVisible(eyeAt, ImVec2(eyeAt.x + h, eyeAt.y + h * 0.8f))) testEyes.push_back({ImVec2(eyeAt.x + h * 0.5f, eyeAt.y + h * 0.4f), members});
            ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h));
            ImGui::PopID();
            ImGui::PopID();
            return open;
        };
        auto objectRow = [&](size_t i, int depth) {
            if (!rowVisible()) { ++row; return; }   // scrolled out of view: only its space (and its stripe parity)
            Object& o = objects[i];
            ImGui::PushID("object");
            ImGui::PushID(static_cast<int>(i));
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float w = ImGui::GetContentRegionAvail().x;
            if (row++ & 1) ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col(kListAlt));
            const bool sel = isSelected(static_cast<int>(i));
            ImGui::SetCursorScreenPos(p);
            if (ImGui::Selectable("##row", sel, ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_AllowDoubleClick, ImVec2(w, h))) {
                if (ImGui::GetIO().KeyShift || ImGui::GetIO().KeyCtrl) toggleSelected(static_cast<int>(i));
                else { alsoSelected.clear(); selected = static_cast<int>(i); }
                wKind = wIndex = -1;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) frameSelected();
            }
            if (ImGui::IsItemHovered() && o.label != o.name) ImGui::SetTooltip("%s", o.name.c_str());
            if (ImGui::BeginPopupContextItem("##rowmenu")) {
                if (selected != static_cast<int>(i)) { selected = static_cast<int>(i); wKind = wIndex = -1; }
                objectMenu(i);
                ImGui::EndPopup();
            }
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float ix = p.x + 10 * scale + depth * indent, iy = p.y + h * 0.5f, r = h * 0.2f;
            dl->AddTriangleFilled(ImVec2(ix, iy - r), ImVec2(ix + r * 0.95f, iy + r * 0.7f), ImVec2(ix - r * 0.95f, iy + r * 0.7f),
                                  col(o.hidden ? kDim : kAccent));
            dl->PushClipRect(p, ImVec2(p.x + w - h - 6 * scale, p.y + h), true);
            dl->AddText(ImVec2(ix + 12 * scale, p.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
                        col(o.hidden ? kDim : sel ? 0xffffff : kText), o.label.c_str());
            dl->PopClipRect();
            ImGui::SetCursorScreenPos(ImVec2(p.x + w - h - 4 * scale, p.y + h * 0.1f));
            const ImVec2 eyeAt = ImGui::GetCursorScreenPos();
            if (eyeButton("eye", !o.hidden)) toggleHidden(i);
            if (testing && ImGui::IsRectVisible(eyeAt, ImVec2(eyeAt.x + h, eyeAt.y + h * 0.8f))) testEyes.push_back({ImVec2(eyeAt.x + h * 0.5f, eyeAt.y + h * 0.4f), {i}});
            ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h));
            ImGui::PopID();
            ImGui::PopID();
        };
        // Footprint / Vista  >  the folders of the file, as it's laid out (or by kind: Architecture, Furniture & Props,
        // Plants, Lights & Glow, Terrain & Water, Sky)  >  objects
        const int sources = scene ? static_cast<int>(scene->apkPaths.size()) : 0;
        int meshSources = 0;                // (splat files have no meshes: no header of their own for them)
        for (int i = 0; i < sources; ++i) meshSources += i >= static_cast<int>(scene->sources.size()) || scene->sources[i].role != "Splats";
        // The file's own folders: each folder's subfolders, then its objects, in the order the file has them.
        std::function<void(const std::vector<size_t>&, size_t, int, const std::string&)> layoutTree =
            [&](const std::vector<size_t>& members, size_t level, int depth, const std::string& keyPath) {
                std::vector<std::string> order;
                std::map<std::string, std::vector<size_t>> sub;
                std::vector<size_t> here;
                for (size_t i : members) {
                    if (objects[i].folders.size() <= level) { here.push_back(i); continue; }
                    const std::string& k = objects[i].folders[level];
                    if (!sub.count(k)) order.push_back(k);
                    sub[k].push_back(i);
                }
                for (const std::string& k : order) {
                    const std::string kp = keyPath + "/" + k;
                    const int key = static_cast<int>(std::hash<std::string>()(kp) & 0x3fffffff) | 0x40000000;
                    if (header(key, k, depth, sub[k], depth == 0)) layoutTree(sub[k], level + 1, depth + 1, kp);
                }
                for (size_t i : here) objectRow(i, depth);
            };
        for (int src = 0; src < sources; ++src) {
            std::vector<size_t> inSource;
            for (size_t i = 0; i < objects.size(); ++i) if (objects[i].source == src && matches(objects[i])) inSource.push_back(i);
            if (inSource.empty()) continue;
            int depth = 0;
            if (meshSources > 1) {
                const bool sky = isSkyPanoramaPath(scene->apkPaths[src]);
                const std::string title = sky ? "Sky · " + skyPanoramaName(scene->apkPaths[src])
                                              : std::string(src == 0 ? "Footprint · " : "Vista · ") + prettyHome(scene->apkPaths[src]);
                // (header keys: sources 0x20000000 +, their kinds 0x10000000 +, apart from the World's 2000s, Files'
                // 3001 and the hashed folders, however many sources there are)
                if (!header(0x20000000 + src, title, 0, inSource, true)) continue;
                depth = 1;
            }
            if (byFileLayout) { layoutTree(inSource, 0, depth, std::to_string(src)); continue; }
            for (int cat = 0; cat < kCategoryCount; ++cat) {
                std::vector<size_t> members;
                for (size_t i : inSource) if (objects[i].category == cat) members.push_back(i);
                if (members.empty()) continue;
                if (!header(0x10000000 + src * 256 + cat, kCategoryNames[cat], depth, members, false)) continue;
                // Repeated objects (LightFixtureB, B2, B3...; plantBB10_7_INST, _13_INST(1)...) share a folder.
                std::map<std::string, std::vector<size_t>> fam;
                std::vector<std::string> order;
                for (size_t i : members) {
                    const std::string k = familyOf(objects[i].label);
                    if (!fam.count(k)) order.push_back(k);
                    fam[k].push_back(i);
                }
                for (const std::string& k : order) {
                    const std::vector<size_t>& v = fam[k];
                    if (v.size() < 2) { objectRow(v[0], depth + 1); continue; }
                    const int key = static_cast<int>(std::hash<std::string>()(std::to_string(src * 100 + cat) + "/" + k) & 0x3fffffff) | 0x40000000;
                    if (header(key, k, depth + 1, v, false))
                        for (size_t i : v) objectRow(i, depth + 2);
                }
            }
        }
        if (scene && !splatItems.empty()) splatRows(f, h);
        // World: the home's spawns, seats, hotspots and walls (Studio's own format, from Meta's when converted).
        if (scene && (!objects.empty() || !splatItems.empty())) {
            int total = 0;
            for (int k = 0; k < kWorldKinds; ++k) total += worldCount(k);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float w = ImGui::GetContentRegionAvail().x;
            ImDrawList* hdl = ImGui::GetWindowDrawList();
            hdl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col(0x1d2330));
            const bool open = !collapsed.count(2000);
            if (ImGui::Selectable("##worldhdr", false, ImGuiSelectableFlags_AllowOverlap, ImVec2(w, h))) { if (open) collapsed.insert(2000); else collapsed.erase(2000); }
            const std::string title = std::string(open ? "\u25be  " : "\u25b8  ") + "World" + (scene->world.origin == "meta" ? "  \u00b7 converted from Meta" : scene->world.origin == "studio" ? "  \u00b7 edited" : "");
            hdl->AddText(ImVec2(p.x + 8 * scale, p.y + (h - ImGui::GetTextLineHeight()) * 0.5f), col(kAccent), title.c_str());
            const std::string cnt = std::to_string(total);
            hdl->AddText(ImVec2(p.x + w - ImGui::CalcTextSize(cnt.c_str()).x - 10 * scale, p.y + (h - ImGui::GetTextLineHeight()) * 0.5f), col(kDim), cnt.c_str());
            if (open) {
                // One group per kind of thing: its eye shows / hides the whole group in the viewport, each row's eye
                // that item alone.
                for (int cat = 0; cat < kShowCats; ++cat) {
                    std::vector<std::pair<int, int>> items;
                    for (int k = 0; k < kWorldKinds; ++k)
                        for (int i = 0, n = worldCount(k); i < n; ++i)
                            if (worldCat(k, i) == cat) items.emplace_back(k, i);
                    // the navmesh with no pieces: the one worked out from the home (or none, deleted), a row of its own
                    const bool navRow = cat == kShowWalkArea && !scene->world.hasNavmesh();
                    if (items.empty() && !navRow) continue;
                    ImGui::PushID("worldgroup");
                    ImGui::PushID(cat);
                    const ImVec2 gp = ImGui::GetCursorScreenPos();
                    const bool gopen = !collapsed.count(2100 + cat);
                    if (ImGui::Selectable("##grp", false, ImGuiSelectableFlags_AllowOverlap, ImVec2(w, h))) { if (gopen) collapsed.insert(2100 + cat); else collapsed.erase(2100 + cat); }
                    if (ImGui::BeginPopupContextItem("##grpmenu")) {   // the whole group at once
                        ImGui::TextUnformatted(kShowNames[cat]);
                        ImGui::Separator();
                        if (ImGui::MenuItem("Select All", nullptr, false, !items.empty())) {
                            meshEdit.end();
                            selected = splatSel = -1;
                            walkAreaPicked = false;
                            wKind = items[0].first; wIndex = items[0].second;
                            wAlso.assign(items.begin() + 1, items.end());
                            wAlsoKind = wKind; wAlsoIndex = wIndex;
                        }
                        if (ImGui::MenuItem(cat == kShowWalkArea ? "Delete Navmesh" : "Delete All", nullptr, false, !items.empty() || (navRow && !scene->world.walkNone))) {
                            if (cat == kShowWalkArea) resetWalk();
                            else {
                                meshEdit.end();
                                wKind = items[0].first; wIndex = items[0].second;
                                wAlso.assign(items.begin() + 1, items.end());
                                wAlsoKind = wKind; wAlsoIndex = wIndex;
                                deleteWorldSelection();
                            }
                        }
                        if (cat == kShowWalkArea && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", kResetWalkTip);
                        ImGui::EndPopup();
                    }
                    const float ty = gp.y + (h - ImGui::GetTextLineHeight()) * 0.5f;
                    hdl->AddCircleFilled(ImVec2(gp.x + 20 * scale, gp.y + h * 0.5f), 4 * scale, col(kShowColors[cat], showCat[cat] ? 1.0f : 0.3f));
                    const std::string gt = std::string(gopen ? "\u25be " : "\u25b8 ") + kShowNames[cat];
                    hdl->AddText(ImVec2(gp.x + 30 * scale, ty), col(showCat[cat] ? kText : kDim), gt.c_str());
                    const std::string gc = std::to_string(items.size() + (navRow && !scene->world.walkNone ? 1 : 0));
                    hdl->AddText(ImVec2(gp.x + w - h - ImGui::CalcTextSize(gc.c_str()).x - 10 * scale, ty), col(kDim), gc.c_str());
                    ImGui::SetCursorScreenPos(ImVec2(gp.x + w - h - 4 * scale, gp.y + h * 0.1f));
                    if (eyeButton("geye", showCat[cat])) showCat[cat] = !showCat[cat];
                    ImGui::SetCursorScreenPos(ImVec2(gp.x, gp.y + h));
                    if (gopen && navRow) {   // the navmesh worked out from the home: select it for its settings, Tab to edit it, Delete
                        ImGui::PushID("navauto");
                        const ImVec2 rp = ImGui::GetCursorScreenPos();
                        const bool none = scene->world.walkNone;
                        const bool sel = walkAreaPicked && selected < 0 && wKind < 0 && splatSel < 0;
                        if (ImGui::Selectable("##navrow", sel, ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_AllowDoubleClick, ImVec2(w, h))) pickWalkArea();
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip(none ? "Deleted: nothing is walkable. Right-click to Auto-generate it or Add Navmesh."
                                                   : "Where you can walk, worked out from the home. Click for its settings, Tab to edit it (it becomes pieces you edit), Delete to delete it.");
                        if (ImGui::BeginPopupContextItem("##navmenu")) {
                            pickWalkArea();
                            if (ImGui::MenuItem(none ? "Auto-generate" : walkSaved() ? "Auto-generate Again" : "Auto-generate Navmesh")) autoGenerate();
                            if (ImGui::MenuItem("Edit (Tab)", nullptr, false, !none && walkShown != nullptr)) editNavmesh();
                            if (ImGui::MenuItem("Use Meta's Navmesh", nullptr, false, hasMetaNavmesh(*scene, scene->world))) useMetaNavmesh();
                            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", kMakeNavmeshTip);
                            if (ImGui::MenuItem("Add Navmesh")) addNavmesh();
                            if (ImGui::MenuItem("Clear Painted Floor", nullptr, false, !scene->world.walkPaint.empty())) clearPaint();
                            ImGui::Separator();
                            if (ImGui::MenuItem("Delete", "X", false, !none)) resetWalk();
                            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", kResetWalkTip);
                            ImGui::EndPopup();
                        }
                        const float ty2 = rp.y + (h - ImGui::GetTextLineHeight()) * 0.5f;
                        const bool shown = showCat[kShowWalkArea];
                        hdl->AddText(ImVec2(rp.x + 40 * scale, ty2), col(none ? kDim : sel ? kStrong : shown ? kText : kDim),
                                     none ? "None (deleted)" : scene->world.hasHomeCollision() || (scene->world.useHomeCollision && !metaNavmeshMeshes(*scene).empty())
                                                                   ? "Navmesh (Meta's)" : "Navmesh (worked out from the home)");
                        char area[48];
                        if (none) area[0] = 0;
                        else if (walkShown) std::snprintf(area, sizeof area, "%.0f m\u00b2", walkReport.walkArea);
                        else std::snprintf(area, sizeof area, "\u2026");
                        hdl->AddText(ImVec2(rp.x + w - h - ImGui::CalcTextSize(area).x - 10 * scale, ty2), col(kDim), area);
                        ImGui::SetCursorScreenPos(ImVec2(rp.x + w - h - 4 * scale, rp.y + h * 0.1f));
                        if (!none && eyeButton("naveye", shown)) { showCat[kShowWalkArea] = !shown; if (!shown) showWorld = true; }
                        ImGui::SetCursorScreenPos(ImVec2(rp.x, rp.y + h));
                        ImGui::PopID();
                    }
                    if (gopen) {
                        for (size_t r = 0; r < items.size(); ++r) {
                            const int k = items[r].first, i = items[r].second;
                            if (!rowVisible()) continue;   // (scrolled out of view: only its space)
                            ImGui::PushID(static_cast<int>(r));
                            const ImVec2 rp = ImGui::GetCursorScreenPos();
                            const bool sel = (wKind == k && wIndex == i) || worldAlsoSelected(k, i);
                            bool* hid = worldHidden(k, i);
                            if (ImGui::Selectable("##wrow", sel, ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_AllowDoubleClick, ImVec2(w, h))) {
                                if ((ImGui::GetIO().KeyShift || ImGui::GetIO().KeyCtrl) && wKind >= 0) toggleWorldSelected(k, i);
                                else { wAlso.clear(); wKind = k; wIndex = i; selected = -1; }
                                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) frameWorld(k, i);
                            }
                            if (ImGui::BeginPopupContextItem("##wrowmenu")) {
                                if (!sel) { wKind = k; wIndex = i; selected = splatSel = -1; }
                                worldItemMenu();
                                ImGui::EndPopup();
                            }
                            hdl->PushClipRect(rp, ImVec2(rp.x + w - h - 6 * scale, rp.y + h), true);
                            hdl->AddText(ImVec2(rp.x + 40 * scale, rp.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
                                         col(hid && *hid ? kDim : sel ? 0xffffff : kText), worldName(k, i).c_str());
                            hdl->PopClipRect();
                            ImGui::SetCursorScreenPos(ImVec2(rp.x + w - h - 4 * scale, rp.y + h * 0.1f));
                            if (hid && eyeButton("weye", !*hid)) { *hid = !*hid; worldEdited = dirty = true; updateTitle(); }
                            ImGui::SetCursorScreenPos(ImVec2(rp.x, rp.y + h));
                            ImGui::PopID();
                        }
                    }
                    ImGui::PopID();
                    ImGui::PopID();
                }
                if (total == 0) {
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 14 * scale);
                    ImGui::TextDisabled("None yet \u2014 World menu \u203a Add");
                }
            }
        }
        if (scene && (!objects.empty() || !splatItems.empty())) filesSection(h);
        ImGui::PopStyleVar();
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::EndChild();
    }

    // ── Properties' panels, drawn as Blender's Properties editor draws them: a rounded box per panel, a header row
    //    (an arrow, the title, sometimes a checkbox that switches the panel's thing on) over a slightly darker body.
    //    A header click folds the panel; each panel's state is kept for the session by its tab and title. The boxes
    //    go behind the fields (a draw-list channel under them, the body's filled in when the panel ends). Anywhere
    //    else (the viewport's sidebar) a section is its caption and a hairline. ──
    ImDrawList* panelList = nullptr;        // the draw list the panels being drawn go on (null: plain sections)
    float panelTop = -1;                    // the open panel's top (screen y), or -1
    float panelHeadH = 0;                   // its header's height
    bool panelBody = false;                 // it's unfolded: its body gets a box
    bool panelHidden = false;               // it doesn't match the search: drawn into a hidden child (its labels still read)
    int panelsShown = 0;                    // panels drawn in the open tab this frame (the search: none matched)
    std::string panelKey;                   // the panel being drawn ("<tab>/<title>")
    std::map<std::string, bool> panelOpen;  // each panel's and sub-panel's unfolded state this session
    std::map<std::string, int> panelHit;    // the search: the frame each panel last had something matching it
    std::string panelScrollTo;              // a panel to unfold and bring into view (showInspectorTab)
    char propSearch[64] = "";               // Properties' search field (in its header)
    bool searching() const { return propSearch[0] != 0; }
    bool searchMatches(const char* text) const {
        return searching() && text && *text && lowerOf(text).find(lowerOf(propSearch)) != std::string::npos;
    }
    // Something in the panel being drawn matches the search: it shows (from the next frame if it was hidden).
    void markSearchHit(const char* text) {
        if (!panelKey.empty() && searchMatches(text)) panelHit[panelKey] = ImGui::GetFrameCount();
    }
    void beginPanels() {
        panelList = ImGui::GetWindowDrawList();
        panelList->ChannelsSplit(2);
        panelList->ChannelsSetCurrent(1);
        panelTop = -1;
        panelHidden = false;
        panelsShown = 0;
        panelKey.clear();
    }
    void closePanel() {
        if (panelHidden) { ImGui::EndChild(); panelHidden = false; panelTop = -1; return; }
        if (!panelList || panelTop < 0 || panelList != ImGui::GetWindowDrawList()) return;
        if (panelBody) {
            const float x0 = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMin().x - 6 * scale;
            const float x1 = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x + 6 * scale;
            const float y0 = panelTop + panelHeadH, y1 = ImGui::GetCursorScreenPos().y + 2 * scale;
            panelList->ChannelsSetCurrent(0);
            if (y1 > y0) panelList->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), col(kPanelBox), 4 * scale, ImDrawFlags_RoundCornersBottom);
            panelList->ChannelsSetCurrent(1);
        }
        panelTop = -1;
        ImGui::Dummy(ImVec2(0, (panelBody ? 4 : 1) * scale));   // Blender's few pixels between panels
    }
    void endPanels() {
        if (!panelList) return;
        if (panelHidden || panelList == ImGui::GetWindowDrawList()) closePanel();
        if (searching() && panelsShown == 0) ImGui::TextDisabled("Nothing here matches \"%s\"", propSearch);
        panelList->ChannelsMerge();
        panelList = nullptr;
        panelKey.clear();
    }
    // "WALKABLE AREA" -> "Walkable Area": Blender's panels are titled in title case
    static std::string titleCase(const char* label) {
        std::string t = label;
        bool start = true;
        for (char& c : t) {
            if (std::isalpha(static_cast<unsigned char>(c))) { c = static_cast<char>(start ? std::toupper(static_cast<unsigned char>(c)) : std::tolower(static_cast<unsigned char>(c))); start = false; }
            else start = c == ' ' || c == '-';
        }
        return t;
    }
    // A header's arrow (down unfolded, right folded), its checkbox if it has one, and its title.
    void panelHeading(ImDrawList* dl, ImVec2 p, float h, const std::string& title, bool open, bool* check, const char* checkTip) {
        const float ax = p.x + 6 * scale, ay = p.y + h * 0.5f, a = 3.5f * scale;
        const ImU32 ac = col(kDim);
        if (open) dl->AddTriangleFilled(ImVec2(ax - a, ay - a * 0.5f), ImVec2(ax + a, ay - a * 0.5f), ImVec2(ax, ay + a * 0.7f), ac);
        else dl->AddTriangleFilled(ImVec2(ax - a * 0.5f, ay - a), ImVec2(ax - a * 0.5f, ay + a), ImVec2(ax + a * 0.7f, ay), ac);
        float tx = p.x + 16 * scale;
        if (check) {   // (submitted after the header's button, so it gets the click)
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2 * scale, 1 * scale));
            const float box = ImGui::GetFrameHeight();
            ImGui::SetCursorScreenPos(ImVec2(tx, p.y + (h - box) * 0.5f));
            ImGui::Checkbox("##headcheck", check);
            ImGui::PopStyleVar();
            tip(checkTip);
            tx += box + 5 * scale;
        }
        const bool hit = searchMatches(title.c_str());
        dl->AddText(ImVec2(tx, p.y + (h - ImGui::GetTextLineHeight()) * 0.5f), col(hit ? kBlueHover : kText), title.c_str());
    }
    // A video screen's panel: what it plays, and its sound — how loud, heard in full within the near distance of it and
    // fading to nothing by the far one (the view shows both as rings round it while it's selected).
    VideoClip panelClip;                    // the selected screen's clip as the panel shows it (read once, not every frame)
    std::string panelClipMissing;           // (one that didn't open: not tried again every frame)
    bool panelClipFailed(const std::string& path) const { return path == panelClipMissing; }
    void videoPanel(const Object& o) {
        MeshData& md = scene->meshes[o.scene];
        if (!section("VIDEO")) return;
        if (panelClip.path != md.video && !panelClipFailed(md.video)) { panelClip = VideoClip(); if (!panelClip.open(md.video)) panelClipMissing = md.video; }
        const VideoClip& clip = panelClip;
        const bool readable = clip.path == md.video;
        fieldLabel("Clip");
        if (readable)
            ImGui::TextDisabled("%u x %u, %.1f s at %.0f fps, %s", clip.width, clip.height, clip.seconds(), clip.fps, clip.hasSound() ? "with sound" : "no sound");
        else ImGui::TextDisabled("its video file is missing");
        bool changed = false;
        fieldLabel("Volume");
        float vol = md.videoVolume * 100;
        if (ImGui::SliderFloat("##vVol", &vol, 0, 100, "%.0f%%")) { md.videoVolume = vol / 100; changed = true; }
        fieldLabel("Full sound within");
        if (ImGui::SliderFloat("##vNear", &md.videoNear, 0, 30, "%.1f m")) { md.videoFar = std::max(md.videoFar, md.videoNear + 0.5f); changed = true; }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Closer than this to the screen, its sound plays at its full volume");
        fieldLabel("Silent beyond");
        if (ImGui::SliderFloat("##vFar", &md.videoFar, 0.5f, 60, "%.1f m")) { md.videoNear = std::min(md.videoNear, md.videoFar - 0.5f); md.videoNear = std::max(0.0f, md.videoNear); changed = true; }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Walking from the near ring to this one, the sound fades out; past it, it's silent");
        fieldLabel("Sound");
        buttonRow(1);
        const bool adding = videoJob && videoJob->soundMesh == o.scene;
        if (rowButton(adding ? "Adding It\u2026" : clip.hasSound() ? "Replace\u2026" : "Add Sound\u2026", "Play a sound file with this screen (it loops with the picture)",
                      videoJob == nullptr))
            chooseScreenSound(selected);
        if (changed) { dirty = true; updateTitle(); }
    }
    // A panel: its header (a click folds it) and true when its fields are to be drawn. startOpen: unfolded the first
    // time it shows (rarely used panels start folded). check: a checkbox in its header, switching its thing on.
    bool section(const char* label, bool startOpen = true, bool* check = nullptr, const char* checkTip = nullptr) {
        const std::string title = titleCase(label);
        if (!panelList || (!panelHidden && panelList != ImGui::GetWindowDrawList())) {   // not in Properties: a caption
            if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1) ImGui::Dummy(ImVec2(0, 6 * scale));
            caption(title.c_str());
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y), col(kLine), 1.0f);
            ImGui::Dummy(ImVec2(0, 5 * scale));
            if (check) { ImGui::Checkbox(("On##" + title).c_str(), check); tip(checkTip); }
            return true;
        }
        closePanel();
        panelKey = std::to_string(static_cast<int>(inspectorTab)) + "/" + title;
        bool& unfolded = panelOpen.try_emplace(panelKey, startOpen).first->second;
        const bool scrollHere = panelScrollTo == title;
        if (scrollHere) unfolded = true;
        if (searching()) {   // Blender's search: panels with nothing matching go, the rest unfold
            markSearchHit(title.c_str());
            const auto hit = panelHit.find(panelKey);
            if (hit == panelHit.end() || hit->second < ImGui::GetFrameCount() - 1) {
                ImGui::BeginChild(("##hidden" + panelKey).c_str(), ImVec2(1, 1), ImGuiChildFlags_None,
                                  ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNav);
                panelHidden = true;
                return true;
            }
        }
        const bool open = searching() || unfolded;
        ++panelsShown;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetFrameHeight() + 2 * scale;
        const float x0 = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMin().x - 6 * scale;
        const float x1 = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x + 6 * scale;
        panelTop = p.y;
        panelHeadH = h;
        panelBody = open;
        ImGui::PushID(panelKey.c_str());
        ImGui::SetNextItemAllowOverlap();
        if (ImGui::InvisibleButton("##head", ImVec2(std::max(1.0f, ImGui::GetContentRegionAvail().x), h)) && !searching()) unfolded = !unfolded;
        const bool hot = ImGui::IsItemHovered();
        if (scrollHere) { ImGui::SetScrollHereY(0.0f); panelScrollTo.clear(); }
        const ImVec2 after = ImGui::GetCursorScreenPos();
        panelList->ChannelsSetCurrent(0);
        panelList->AddRectFilled(ImVec2(x0, p.y), ImVec2(x1, p.y + h), col(hot ? mix(kPanelHead, kText, 0.06f) : kPanelHead), 4 * scale,
                                 open ? ImDrawFlags_RoundCornersTop : ImDrawFlags_RoundCornersAll);
        panelList->ChannelsSetCurrent(1);
        panelHeading(panelList, ImVec2(p.x - 2 * scale, p.y), h, title, open, check, checkTip);
        ImGui::SetCursorScreenPos(after);
        ImGui::PopID();
        return open;
    }
    // A sub-panel inside a panel, as Blender nests them: its own header, its fields indented under it. True: draw
    // them, then endSubPanel().
    bool subPanel(const char* label, bool startOpen = true, bool* check = nullptr, const char* checkTip = nullptr) {
        const std::string title = titleCase(label);
        const std::string key = panelKey + "/" + title;
        bool& unfolded = panelOpen.try_emplace(key, startOpen).first->second;
        markSearchHit(title.c_str());
        const bool open = searching() || unfolded;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetFrameHeight(), w = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        ImGui::PushID(key.c_str());
        ImGui::SetNextItemAllowOverlap();
        if (ImGui::InvisibleButton("##sub", ImVec2(w, h)) && !searching()) unfolded = !unfolded;
        const bool hot = ImGui::IsItemHovered();
        const ImVec2 after = ImGui::GetCursorScreenPos();
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), col(hot ? mix(kPanelHead, kText, 0.06f) : kPanelHead), 3 * scale);
        panelHeading(dl, p, h, title, open, check, checkTip);
        ImGui::SetCursorScreenPos(after);
        ImGui::PopID();
        if (open) ImGui::Indent(10 * scale);
        return open;
    }
    void endSubPanel() { ImGui::Unindent(10 * scale); ImGui::Dummy(ImVec2(0, 1 * scale)); }
    // The caption alone (the sidebar's sections, the explorer's title, the start screen's lists).
    void caption(const char* label) {
        ImGui::PushFont(fontOr(g_fontBold));
        ImGui::PushStyleColor(ImGuiCol_Text, hex(kHeading));
        ImGui::TextUnformatted(label);
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }

    // Angles read back from a transform come out as -0.0001, shown as "-0": within `half` of zero they're shown as 0.
    static void tidyZero(float* v, float half) { for (int k = 0; k < 3; ++k) if (std::fabs(v[k]) < half) v[k] = 0.0f; }

    // ── Properties' fields, the same in every tab: a label right-aligned in a column on the left (about 40%), the
    //    field filling the rest; a checkbox in the field column with its label after it; a pick-one choice as joined
    //    buttons with the chosen one blue; operator buttons sharing their row in equal widths. Help is a tooltip;
    //    at most one short dim line under a field. ──
    void fieldLabel(const char* text) {
        markSearchHit(text);
        const float x0 = ImGui::GetCursorPosX();
        const float colW = std::clamp(ImGui::GetContentRegionAvail().x * 0.4f, 60 * scale, 150 * scale);
        const float tw = ImGui::CalcTextSize(text).x;
        ImGui::AlignTextToFramePadding();
        ImGui::SetCursorPosX(x0 + std::max(0.0f, colW - tw - 8 * scale));
        ImGui::PushStyleColor(ImGuiCol_Text, hex(searchMatches(text) ? kBlueHover : kHeading));
        ImGui::TextUnformatted(text);
        ImGui::PopStyleColor();
        ImGui::SameLine(x0 + colW);
        ImGui::SetNextItemWidth(-1);
    }
    // One short dim line; the longer story in its tooltip.
    void hint(const char* text, const char* tipText = nullptr) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("%s", text);
        ImGui::PopTextWrapPos();
        tip(tipText);
    }
    // The last item's tooltip (disabled ones too: they say why).
    void tip(const char* text) {
        if (text && *text && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", text);
    }
    bool fieldCheck(const char* label, bool* v, const char* tipText = nullptr) {
        fieldLabel("");
        markSearchHit(label);
        const bool lit = searchMatches(label);
        if (lit) ImGui::PushStyleColor(ImGuiCol_Text, hex(kBlueHover));
        const bool changed = ImGui::Checkbox(label, v);
        if (lit) ImGui::PopStyleColor();
        tip(tipText);
        return changed;
    }
    // Operator buttons: buttonRow(n), then n rowButton()s across the width there is (after a fieldLabel: the field's).
    enum class Look { Plain, Primary, Danger, On };   // On: a mode that's running (blue, as Blender's pressed buttons)
    int rowCount = 1, rowAt = 0;
    float rowWidth = 0;
    void buttonRow(int n) {
        rowCount = std::max(1, n);
        rowAt = 0;
        rowWidth = std::max(1.0f, (ImGui::GetContentRegionAvail().x - (rowCount - 1) * 2 * scale) / rowCount);
    }
    bool rowButton(const char* text, const char* tipText = nullptr, bool enabled = true, Look look = Look::Plain, int icon = -1) {
        if (rowAt > 0 && rowAt < rowCount) ImGui::SameLine(0, 2 * scale);
        ++rowAt;
        markSearchHit(text);
        ImGui::BeginDisabled(!enabled);
        if (look == Look::Primary || look == Look::On) pushPrimary();
        else if (look == Look::Danger) pushDanger();
        const std::string label = icon >= 0 ? std::string("     ") + text : std::string(text);
        const bool hit = ImGui::Button(label.c_str(), ImVec2(rowWidth, 0));
        if (look != Look::Plain) ImGui::PopStyleColor(look == Look::Danger ? 3 : 4);
        if (icon >= 0) {   // its icon just before its name
            const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            const float full = ImGui::CalcTextSize(label.c_str(), nullptr, true).x, pad = ImGui::CalcTextSize("     ").x;
            const float x = a.x + std::max(ImGui::GetStyle().FramePadding.x, (b.x - a.x - full) * 0.5f);
            drawToolIcon(ImGui::GetWindowDrawList(), static_cast<ToolIcon>(icon), ImVec2(x + pad * 0.4f, (a.y + b.y) * 0.5f), (b.y - a.y) * 0.6f,
                         col(kText, ImGui::GetStyle().Alpha));
        }
        ImGui::EndDisabled();
        tip(tipText);
        return hit;
    }
    // A pick-one choice as Blender draws an expanded enum: joined buttons across the field, the chosen one blue.
    // Returns the one clicked (-1: none); the caller applies it. centres: where each was (--selftest clicks them).
    int segmented(const char* id, const char* const* names, int n, int chosen, const char* const* tips = nullptr, ImVec2* centres = nullptr) {
        ImGui::PushID(id);
        const float w = std::max(1.0f, ImGui::GetContentRegionAvail().x), h = ImGui::GetFrameHeight();
        const float alpha = ImGui::GetStyle().Alpha, round = ImGui::GetStyle().FrameRounding;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        int clicked = -1;
        for (int k = 0; k < n; ++k) {
            const ImVec2 a(std::floor(p.x + w * k / n), p.y), b(std::floor(p.x + w * (k + 1) / n), p.y + h);
            ImGui::SetCursorScreenPos(a);
            ImGui::PushID(k);
            if (ImGui::InvisibleButton("##seg", ImVec2(std::max(1.0f, b.x - a.x), h))) clicked = k;
            ImGui::PopID();
            const bool hot = ImGui::IsItemHovered(), on = k == chosen;
            const ImDrawFlags corners = n == 1 ? ImDrawFlags_RoundCornersAll : k == 0 ? ImDrawFlags_RoundCornersLeft
                                        : k == n - 1 ? ImDrawFlags_RoundCornersRight : ImDrawFlags_RoundCornersNone;
            dl->AddRectFilled(a, b, col(on ? (hot ? kBlueHover : kBlue) : hot ? kWidgetHover : kWidget, alpha), round, corners);
            if (k && !on && k - 1 != chosen) dl->AddLine(ImVec2(a.x, a.y + 3 * scale), ImVec2(a.x, b.y - 3 * scale), col(kPanelBox, alpha), 1.0f);
            const ImVec2 ts = ImGui::CalcTextSize(names[k]);
            dl->PushClipRect(ImVec2(a.x + 2 * scale, a.y), ImVec2(b.x - 2 * scale, b.y), true);
            dl->AddText(ImVec2(std::max(a.x + 3 * scale, (a.x + b.x - ts.x) * 0.5f), (a.y + b.y - ts.y) * 0.5f), col(on ? kOnBlue : kText, alpha), names[k]);
            dl->PopClipRect();
            markSearchHit(names[k]);
            if (tips) tip(tips[k]);
            if (centres) centres[k] = ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
        }
        ImGui::SetCursorScreenPos(p);
        ImGui::Dummy(ImVec2(w, h));
        ImGui::PopID();
        return clicked;
    }
    // A list row's small square button (a piece's ✕).
    bool listButton(const char* id, const char* glyph, const char* tipText) {
        ImGui::PushID(id);
        const float s = ImGui::GetFrameHeight();
        const bool hit = ImGui::Button(glyph, ImVec2(s, s));
        ImGui::PopID();
        tip(tipText);
        return hit;
    }

    // ── Properties: its tabs down the left edge as Blender's (icons; the open one lit; gaps between kinds of tab),
    //    the open tab's panels to their right under the path to what they show. ──
    enum class InspectorTab { Tool, Scene, Navmesh, Object, Physics, Data, Output };
    InspectorTab inspectorTab = InspectorTab::Object;
    int lastSelected = -1, lastWorldKind = -1, lastWorldIndex = -1, lastSplatSel = -1;   // selecting something new may show Object
    struct TabDef { InspectorTab tab; ToolIcon icon; const char* name; const char* tip; int group; };
    static const TabDef* tabDefs(int& n) {
        static const TabDef k[] = {
            {InspectorTab::Tool, ToolIcon::ActiveTool, "Tool", "Tool: the active tool's settings", 0},
            {InspectorTab::Scene, ToolIcon::Scene, "Scene", "Scene: the environment's name, picture, sky, sound and rendering", 1},
            {InspectorTab::Navmesh, ToolIcon::Walk, "Navmesh", "Navmesh: where you can walk, and how it's worked out", 1},
            {InspectorTab::Object, ToolIcon::Object, "Object", "Object: what you selected, where it is and how it's turned", 2},
            {InspectorTab::Physics, ToolIcon::Physics, "Physics", "Physics: walked on, bumped into or walked through", 2},
            {InspectorTab::Data, ToolIcon::MeshData, "Data", "Data: the selected surface's mesh, and editing its corners", 2},
            {InspectorTab::Output, ToolIcon::Output, "Output", "Output: saving, exporting, bundles and the headset", 3},
        };
        n = static_cast<int>(std::size(k));
        return k;
    }
    static const char* tabName(InspectorTab t) { int n = 0; return tabDefs(n)[static_cast<int>(t)].name; }
    bool objectPicked() const { return scene && selected >= 0 && selected < static_cast<int>(objects.size()); }
    bool worldPicked() const { return scene && wKind >= 0 && wIndex >= 0 && wIndex < worldCount(wKind); }
    bool splatPicked() const { return scene && splatSel >= 0 && static_cast<size_t>(splatSel) < splatItems.size(); }
    bool physicsShown() const {
        if (worldPicked()) return wKind == kCollider || wKind == kGravity;
        return objectPicked() && canHaveCollision(objects[selected]);
    }
    bool dataShown() const { return worldPicked() && wKind == kCollider; }
    bool tabShown(InspectorTab t) const { return t == InspectorTab::Physics ? physicsShown() : t == InspectorTab::Data ? dataShown() : true; }
    // A new selection keeps the open tab when it shows something for it; else Properties shows its Object tab.
    bool tabShowsSelection(InspectorTab t) const {
        switch (t) {
            case InspectorTab::Object: return true;
            case InspectorTab::Physics: return physicsShown();
            case InspectorTab::Data: return dataShown();
            case InspectorTab::Navmesh: return dataShown() && scene->world.colliders[wIndex].role == WorldCollider::Navmesh;
            case InspectorTab::Tool: return meshEdit.active() || navDrawing || drawing();
            default: return false;
        }
    }
    std::string activeToolName() const {
        if (navDrawing) return "Draw Navmesh";
        if (meshEdit.active()) return "Edit Mesh";
        if (tool == Tool::DrawFloor) return drawWhatName(drawWhat);
        return tool == Tool::Rotate ? "Rotate" : tool == Tool::Scale ? "Scale" : "Move";
    }

    void inspector(float height) {
        if (selected != lastSelected || wKind != lastWorldKind || wIndex != lastWorldIndex || splatSel != lastSplatSel) {
            if (!forceInspectorTab && (selected >= 0 || wKind >= 0 || splatSel >= 0) && !tabShowsSelection(inspectorTab)) inspectorTab = InspectorTab::Object;
            lastSelected = selected; lastWorldKind = wKind; lastWorldIndex = wIndex; lastSplatSel = splatSel;
        }
        forceInspectorTab = false;
        if (!tabShown(inspectorTab)) inspectorTab = InspectorTab::Object;
        int n = 0;
        const TabDef* tabs = tabDefs(n);
        const float side = 26 * scale, stripW = side + 8 * scale;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, hex(kBar));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
        ImGui::BeginChild("tabs", ImVec2(stripW, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        float y = 6 * scale;
        int group = 0;
        for (int i = 0; i < n; ++i) {
            const TabDef& t = tabs[i];
            if (!tabShown(t.tab)) continue;
            if (t.group != group) { y += 8 * scale; group = t.group; }
            ImGui::SetCursorPos(ImVec2((stripW - side) * 0.5f, y));
            ImGui::PushID(i);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            if (ImGui::InvisibleButton("##tab", ImVec2(side, side))) inspectorTab = t.tab;
            const bool on = inspectorTab == t.tab, hot = ImGui::IsItemHovered();
            if (on || hot) dl->AddRectFilled(p, ImVec2(p.x + side, p.y + side), col(on ? kPanelHead : kToolHover), 4 * scale);
            drawToolIcon(dl, t.icon, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.6f, col(on || hot ? kText : kDim));
            if (hot) ImGui::SetTooltip("%s", t.tip);
            ImGui::PopID();
            y += side + 2 * scale;
        }
        roundAreaBottom(4);
        ImGui::EndChild();
        ImGui::SameLine(0, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10 * scale, 6 * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4 * scale, 3 * scale));
        ImGui::BeginChild("inspectorBody", ImVec2(0, height), ImGuiChildFlags_AlwaysUseWindowPadding);
        contextPath();
        beginPanels();
        switch (inspectorTab) {
            case InspectorTab::Tool: toolTab(); break;
            case InspectorTab::Scene: sceneTab(); break;
            case InspectorTab::Navmesh: navmeshTab(); break;
            case InspectorTab::Object: objectTab(); break;
            case InspectorTab::Physics: physicsTab(); break;
            case InspectorTab::Data: dataTab(); break;
            case InspectorTab::Output: outputTab(); break;
        }
        endPanels();
        roundAreaBottom(8);
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
    }
    // Over the panels, what they're about, as Blender's Properties shows it: "Home › Chair".
    void contextPath() {
        std::string path = scene ? shownName() : std::string("No home open");
        switch (inspectorTab) {
            case InspectorTab::Tool: path = "Tool › " + activeToolName(); break;
            case InspectorTab::Navmesh: path += " › Navmesh"; break;
            case InspectorTab::Output: path += " › Output"; break;
            case InspectorTab::Object: case InspectorTab::Physics: case InspectorTab::Data:
                if (worldPicked()) path += " › " + worldName(wKind, wIndex);
                else if (objectPicked()) path += " › " + objects[selected].label;
                else if (splatPicked()) path += " › " + scene->splats[splatSel].name;
                if (inspectorTab == InspectorTab::Data && dataShown()) path += " › Mesh";
                break;
            default: break;
        }
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float s = ImGui::GetTextLineHeight();
        int n = 0;
        drawToolIcon(ImGui::GetWindowDrawList(), tabDefs(n)[static_cast<int>(inspectorTab)].icon, ImVec2(p.x + s * 0.5f, p.y + s * 0.5f), s * 0.85f, col(kDim));
        ImGui::Dummy(ImVec2(s, s));
        ImGui::SameLine(0, gapTight());
        ImGui::TextDisabled("%s", path.c_str());
        ImGui::Dummy(ImVec2(0, 1 * scale));
    }
    bool forceInspectorTab = false;         // inspectorTab was set in code (a selection the same frame doesn't change it)
    // Shows a tab; panel: that panel unfolded and scrolled to (sub: and that sub-panel in it unfolded).
    void showInspectorTab(InspectorTab t, const char* panel = nullptr, const char* sub = nullptr) {
        inspectorTab = t;
        forceInspectorTab = true;
        if (!panel) return;
        panelScrollTo = titleCase(panel);
        if (sub) panelOpen[std::to_string(static_cast<int>(t)) + "/" + panelScrollTo + "/" + titleCase(sub)] = true;
    }
    // The Outliner's Walkable Area row picked: nothing else selected, its settings shown.
    bool walkAreaPicked = false;
    void pickWalkArea() {
        selected = -1;
        wKind = wIndex = -1;
        splatSel = -1;
        alsoSelected.clear();
        walkAreaPicked = true;
        showInspectorTab(InspectorTab::Navmesh);
    }

    // A world item's fields (the Object and Physics tabs): a field's first real change is its undo step (a click alone
    // leaves the history alone); a one-shot edit (a choice) keeps the layer as it was in `before`.
    struct WorldFields { bool changed = false, letGo = false; std::shared_ptr<HomeWorld> before; };
    void trackWorldField(WorldFields& e) {
        if (ImGui::IsItemActivated() && !fieldBefore) fieldBefore = std::make_shared<HomeWorld>(scene->world);
        if (ImGui::IsItemEdited()) {
            e.changed = true;
            if (fieldBefore && !fieldPushed) { UndoStep u = {}; u.world = fieldBefore; undo.push_back(u); redo.clear(); fieldPushed = true; }
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) e.letGo = true;
        if (ImGui::IsItemDeactivated()) { fieldBefore.reset(); fieldPushed = false; }
    }
    void finishWorldFields(WorldFields& e) {
        if (e.before) { UndoStep u = {}; u.world = e.before; undo.push_back(u); redo.clear(); }
        if (e.changed) { dirty = worldEdited = true; scene->world.origin = "studio"; updateTitle(); }
        if (e.letGo && wKind == kCollider) {   // moved or resized by a field: overlapping placed surfaces become one
            const int was = static_cast<int>(scene->world.colliders.size());
            wIndex = combineTouching(wIndex);
            if (static_cast<int>(scene->world.colliders.size()) != was) worldReplaced();
        }
    }

    // Object: what's selected, its name and what it alone has (a seat's stand-up spot, a spawn's facing), and where
    // it is and how it's turned. The viewport's sidebar (N) shows it too, with Physics and Data under it.
    void objectTab() {
        if (worldPicked()) worldItemPanels();
        else if (objectPicked()) homeObjectPanels();
        else if (splatPicked()) splatPanel();
        else hint(scene ? "Nothing selected: click something in the 3D view or the Outliner." : "Open a home to start.");
    }
    void selectionTab() {
        objectTab();
        if (physicsShown()) physicsTab();
        if (dataShown()) dataTab();
    }
    void worldItemPanels() {
        WorldFields e;
        bool isolate = false, remove = false;
        WorldPoint* pt = worldPoint(wKind, wIndex);
        if (section("OBJECT")) {
            char nm[128];
            if (pt || wKind == kGravity || wKind == kAppSpot) {
                std::string& name = pt ? pt->name : wKind == kAppSpot ? appSpots[wIndex].name : scene->world.gravity[wIndex].name;
                std::snprintf(nm, sizeof nm, "%s", name.c_str());
                fieldLabel("Name");
                if (ImGui::InputTextWithHint("##wname", worldName(wKind, wIndex).c_str(), nm, sizeof nm)) { name = nm; e.changed = true; }
                trackWorldField(e);
            } else {
                fieldLabel("Name");
                ImGui::TextUnformatted(worldName(wKind, wIndex).c_str());
            }
            ImGui::BeginDisabled(drawing());   // (moving is Arrange mode's: not while drawing)
            if (pt && wKind == kSeat) {
                fieldLabel("Stand up at");
                ImGui::DragFloat3("##wexit", pt->exit, 0.01f, 0, 0, "%.2f m");
                trackWorldField(e);
                fieldLabel("");
                buttonRow(1);
                if (rowButton("Find a Spot", "The nearest place round the seat you can stand: in front if there's room, else to the side")) {
                    WorldPoint p = *pt;
                    if (autoStandUp(p)) { pushWorldUndo(); *pt = p; e.changed = true; } else note("No spot to stand up at round this seat");
                }
            }
            if (pt && wKind == kSpawn) {
                fieldLabel("Spawn");
                buttonRow(2);
                if (rowButton("Best View", "Turn it to face the widest view from eye height")) {
                    if (walkShown) { pushWorldUndo(); pt->yaw = spawnpick::bestFacing(*walkShown, pt->pos[0], pt->pos[1], pt->pos[2]); e.changed = true; }
                    else note("The navmesh isn't ready yet");
                }
                if (rowButton("Good Spot", "Move it to open, level floor with room round it, facing the widest view")) {
                    float at[3], yaw = 0;
                    if (walkShown && spawnpick::pick(*walkShown, at, yaw)) { pushWorldUndo(); std::copy_n(at, 3, pt->pos); pt->yaw = yaw; e.changed = true; }
                    else note("No open floor to stand on yet");
                }
            }
            ImGui::EndDisabled();
            if (bool* hid = worldHidden(wKind, wIndex)) {
                bool vis = !*hid;
                if (fieldCheck("Visible", &vis)) { *hid = !vis; worldEdited = dirty = true; updateTitle(); }
            }
            buttonRow(2);
            isolate = rowButton(isolating ? "Show All (I)" : "Only This (I)", "Show only what's selected, or everything again");
            remove = rowButton("Delete", nullptr, true, Look::Danger);
        }
        if (wKind == kAppSpot && section("APP SPOT")) {
            AppSpot& a = appSpots[wIndex];
            if (fieldCheck("Snap zone", &a.snap, "A window let go of on it takes exactly its size, place and angle. Off: a window let go "
                                                 "of on it lies flat on the surface there and keeps its own size")) { worldEdited = dirty = true; updateTitle(); }
            fieldLabel("Size");
            float sz[2] = {a.size[0], a.size[1]};
            if (ImGui::DragFloat2("##spotsize", sz, 0.01f, 0.2f, 8.0f, "%.2f m", ImGuiSliderFlags_AlwaysClamp)) {
                if (ImGui::IsItemActivated() || !spotFieldPushed) { pushWorldUndo(); spotFieldPushed = true; }
                a.size[0] = sz[0]; a.size[1] = sz[1];
                worldEdited = dirty = true;
            }
            if (ImGui::IsItemDeactivated()) spotFieldPushed = false;
            tip("Width and height. A 16:9 window: 1.6 × 0.9 m");
            fieldLabel("Shape");
            buttonRow(3);
            auto aspect = [&](float w, float h) { pushWorldUndo(); a.size[1] = std::clamp(a.size[0] * h / w, 0.2f, 8.0f); worldEdited = dirty = true; };
            if (rowButton("16:9", "Widescreen: videos, games")) aspect(16, 9);
            if (rowButton("4:3", "A browser or document")) aspect(4, 3);
            if (rowButton("Square")) aspect(1, 1);
            hint(a.snap ? "A window let go of here snaps to it." : "A window let go of here lies flat on it.",
                 "Move it with the gizmo (G), turn it (R), and resize it (S) or with Size. The short line shows its top.");
        }
        if (section("TRANSFORM")) {
            ImGui::BeginDisabled(drawing());
            if (pt) {
                fieldLabel("Location");
                ImGui::DragFloat3("##wpos", pt->pos, 0.01f, 0, 0, "%.2f m");
                trackWorldField(e);
                float deg = pt->yaw * 180.0f / kPi;
                fieldLabel("Facing");
                if (ImGui::DragFloat("##wyaw", &deg, 1.0f, -360, 360, "%.0f°")) pt->yaw = deg * kPi / 180.0f;
                trackWorldField(e);
            } else if (wKind == kCollider) {
                WorldCollider& c = scene->world.colliders[wIndex];
                if (!c.mesh.empty()) {   // made from a home object: it follows the object, so the object is what moves
                    int obj = -1;
                    for (size_t o = 0; o < objects.size(); ++o) if (objectKey(objects[o]) == c.mesh) obj = static_cast<int>(o);
                    fieldLabel("Moves with");
                    buttonRow(1);
                    if (rowButton(obj >= 0 ? objects[obj].label.c_str() : "A home object", "Made from it: select it to move it", obj >= 0)) { selected = obj; wKind = wIndex = -1; }
                } else {
                    float t[3], r[3], sc[3];
                    ImGuizmo::DecomposeMatrixToComponents(c.world, t, r, sc);
                    bool moved = false;
                    fieldLabel("Location"); moved |= ImGui::DragFloat3("##wloc", t, 0.01f, 0, 0, "%.2f m"); trackWorldField(e);
                    fieldLabel("Rotation"); tidyZero(r, 0.001f); moved |= ImGui::DragFloat3("##wrot", r, 0.5f, 0, 0, "%.0f°"); trackWorldField(e);
                    if (c.kind == WorldCollider::Mesh) { fieldLabel("Scale"); moved |= ImGui::DragFloat3("##wscl", sc, 0.01f, 0.01f, 1000.0f, "%.2f"); trackWorldField(e); }
                    if (moved) {
                        float was[16];
                        std::memcpy(was, c.world, 64);
                        ImGuizmo::RecomposeMatrixFromComponents(t, r, sc, c.world);
                        if (!finiteMatrix(c.world)) std::memcpy(c.world, was, 64);   // (typed "1e39" or "nan")
                    }
                }
            } else if (wKind == kGravity) {
                WorldGravity& g = scene->world.gravity[wIndex];
                float t[3], r[3], sc[3];
                ImGuizmo::DecomposeMatrixToComponents(g.world, t, r, sc);
                bool moved = false;
                fieldLabel(g.kind == WorldGravity::Planet ? "Centre" : "Location"); moved |= ImGui::DragFloat3("##gloc", t, 0.01f, 0, 0, "%.2f m"); trackWorldField(e);
                if (g.kind != WorldGravity::Planet) { fieldLabel("Rotation"); tidyZero(r, 0.001f); moved |= ImGui::DragFloat3("##grot", r, 0.5f, 0, 0, "%.0f°"); trackWorldField(e); }
                if (moved) {
                    float was[16];
                    std::memcpy(was, g.world, 64);
                    sc[0] = sc[1] = sc[2] = 1;
                    ImGuizmo::RecomposeMatrixFromComponents(t, r, sc, g.world);
                    if (!finiteMatrix(g.world)) std::memcpy(g.world, was, 64);   // (typed "1e39" or "nan")
                }
            }
            ImGui::EndDisabled();
            if (drawing()) hint("Moving is in Arrange mode: you're drawing (B).");
        }
        finishWorldFields(e);
        if (isolate) toggleIsolate();
        if (remove) deleteWorld();
    }
    void homeObjectPanels() {
        Object& o = objects[selected];
        bool reset = false, duplicate = false, isolate = false, remove = false;
        if (section("OBJECT")) {
            fieldLabel("Name");
            ImGui::TextUnformatted(o.name.c_str());
            fieldLabel("Mesh");
            ImGui::Text("%s triangles", withCommas(o.triangles).c_str());
            tip(o.surface.c_str());
            bool visible = !o.hidden;
            if (fieldCheck("Visible", &visible)) toggleHidden(selected);
            buttonRow(4);
            reset = rowButton("Reset", "Back where, how turned and how big the home has it", !drawing());
            duplicate = rowButton("Duplicate", "A copy in the same spot, selected (Ctrl+D; Ctrl+Shift+D: beside it)", !drawing() && canPaste());
            isolate = rowButton(isolating ? "Show All" : "Only This", "Show only what's selected (I), or everything again");
            remove = rowButton("Delete", nullptr, true, Look::Danger);
        }
        if (section("TRANSFORM")) {
            float t[3], r[3], s[3];
            ImGuizmo::DecomposeMatrixToComponents(o.pivot, t, r, s);
            bool changed = false;
            bool done = false;              // a field let go: its surfaces split again if it turned
            // One undo step per field, taken the first time its value really changes (a click alone leaves the
            // history, and the unsaved mark, alone).
            auto pivotField = [&](bool edited) {
                if (ImGui::IsItemActivated()) { std::memcpy(fieldPivot, o.pivot, 64); fieldPivotPushed = false; }
                if (edited && !fieldPivotPushed) { pushUndo(static_cast<size_t>(selected), fieldPivot); fieldPivotPushed = true; }
                changed |= edited;
                done |= ImGui::IsItemDeactivatedAfterEdit();
            };
            ImGui::BeginDisabled(drawing());   // (moving is Arrange mode's: not while drawing)
            fieldLabel("Location");
            pivotField(ImGui::DragFloat3("##loc", t, 0.01f, 0, 0, "%.3f m"));
            fieldLabel("Rotation");
            tidyZero(r, 0.001f);
            pivotField(ImGui::DragFloat3("##rot", r, 0.5f, 0, 0, "%.1f°"));
            fieldLabel("Scale");
            pivotField(ImGui::DragFloat3("##scl", s, 0.01f, 0.001f, 1000.0f, "%.3f"));
            {   // all of it at once, keeping its shape: its size as a part of what it was loaded at
                float t0[3], r0[3], s0[3];
                ImGuizmo::DecomposeMatrixToComponents(o.pivot0, t0, r0, s0);
                const float was = std::cbrt(std::fabs(s0[0] * s0[1] * s0[2])), now = std::cbrt(std::fabs(s[0] * s[1] * s[2]));
                float pct = was > 1e-6f ? now / was * 100 : 100;
                float mn[3], mx[3];
                worldBounds(o, mn, mx);
                char dims[1100];                // (room for any size gcc can think of)
                std::snprintf(dims, sizeof dims, "Bigger or smaller all over, keeping its shape (100%% = as the home has it)\nNow %.2f × %.2f × %.2f m",
                              mx[0] - mn[0], mx[1] - mn[1], mx[2] - mn[2]);
                fieldLabel("Size");
                const float before = pct;
                pivotField(ImGui::DragFloat("##size", &pct, 0.5f, 1.0f, 100000.0f, "%.0f%%"));
                tip(dims);
                if (pct != before && before > 1e-4f && pct > 0) for (float& v : s) v *= pct / before;
            }
            ImGui::EndDisabled();
            if (drawing()) hint("Moving is in Arrange mode: you're drawing (B).");
            if (changed) {
                float was[16];
                std::memcpy(was, o.pivot, 64);
                ImGuizmo::RecomposeMatrixFromComponents(t, r, s, o.pivot);
                if (finiteMatrix(o.pivot)) apply(o); else std::memcpy(o.pivot, was, 64);   // (typed "1e39" or "nan")
            }
            if (done) transformDone(static_cast<size_t>(selected));
        }
        if (o.scene >= 0 && static_cast<size_t>(o.scene) < scene->meshes.size() && !scene->meshes[o.scene].video.empty()) videoPanel(o);
        if (section("TIME OF DAY", false)) {
            bool timed = o.timed();
            if (fieldCheck("Only at some hours", &timed, "Shown on the headset only between these times (by its clock): a night sky, lamps, the sun")) {
                if (timed) { o.showFrom = 20 * 60; o.showTo = 6 * 60; } else o.showFrom = o.showTo = -1;
                dirty = true; updateTitle(); apply(o);
            }
            if (o.timed()) {
                fieldLabel("From");
                if (timeSlider("##from", &o.showFrom)) { if (o.showFrom == o.showTo) o.showTo = (o.showTo + 15) % 1440; dirty = true; updateTitle(); apply(o); }
                fieldLabel("Until");
                if (timeSlider("##to", &o.showTo)) { if (o.showFrom == o.showTo) o.showFrom = (o.showFrom + 1425) % 1440; dirty = true; updateTitle(); apply(o); }
                if (!timePreview) hint("Scene > Time of Day > Preview shows it here at any time.");
            }
        }
        if (reset) { pushUndo(selected); std::memcpy(o.pivot, o.pivot0, 64); apply(o); transformDone(static_cast<size_t>(selected)); }
        if (duplicate) duplicateSelection();
        if (isolate) toggleIsolate();
        if (remove) deleteSelected();
    }

    // Physics: what the selection is for the player. An object: walked on, bumped into or walked through (the
    // viewport tints what each part gives while it's selected: floor green, wall orange), and floor drawn on it. A
    // surface: its role and its size. A gravity zone: which way is down in it.
    void physicsTab() {
        if (worldPicked() && wKind == kCollider) colliderPhysics();
        else if (worldPicked() && wKind == kGravity) gravityPhysics();
        else if (objectPicked() && canHaveCollision(objects[selected])) objectPhysics();
        else hint("Select an object, a surface or a gravity zone.");
    }
    void objectPhysics() {
        Object& o = objects[selected];
        if (section("COLLISION")) collisionPanel(o);
        if (section("GRAB")) grabPanel(o);
    }
    // Physics > Grab: whether people in the headset can pick it up. Only ever what the creator turns on here.
    void grabPanel(Object& o) {
        if (fieldCheck("Grab-able", &o.grab, "In the headset: hold grip on it to pick it up, let go to throw it; it falls and bounces off "
                                             "the home's surfaces. Off for everything until you turn it on")) { dirty = true; updateTitle(); }
        if (!o.grab) return;
        fieldLabel("Weight");
        if (ImGui::DragFloat("##mass", &o.mass, 0.05f, 0.05f, 50.0f, "%.2f kg", ImGuiSliderFlags_AlwaysClamp)) { dirty = true; updateTitle(); }
        tip("Heavier things are thrown less far");
        fieldLabel("Bounce");
        float pct = o.bounce * 100;
        if (ImGui::SliderFloat("##bounce", &pct, 0, 95, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) { o.bounce = pct / 100; dirty = true; updateTitle(); }
        tip("0%: lands dead; higher bounces back up more");
        if (surfaceMode(o) != kSurfNone) hint("Its collision stays where it starts: Walk through suits most things you pick up.");
    }
    void collisionPanel(Object& o) {
        const int mode = surfaceMode(o);
        ImVec2 at[kSurfModes];
        const int pick = segmented("##surf", kSurfNames, kSurfModes, mode, kSurfHelp, at);
        if (testing) for (int m = 0; m < kSurfModes; ++m) surfButtonAt[m] = at[m];
        if (testing && surfScroll) { ImGui::SetScrollHereY(0.5f); surfScroll = false; }
        if (pick >= 0 && (pick != mode || (pick != kSurfNone && autoMade(o)))) setSurfaces({static_cast<size_t>(selected)}, pick);
        if (mode == kSurfSolid) {
            double fa = 0, wa = 0;
            surfaceAreas(static_cast<size_t>(selected), fa, wa);
            auto swatch = [&](uint32_t c) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float sz = ImGui::GetTextLineHeight(), y = p.y + (ImGui::GetFrameHeight() - sz) * 0.5f;
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, y + sz * 0.2f), ImVec2(p.x + sz * 0.6f, y + sz * 0.8f), col(c), 2 * scale);
                ImGui::Dummy(ImVec2(sz * 0.6f, ImGui::GetFrameHeight()));
                ImGui::SameLine(0, gapTight());
            };
            fieldLabel("Area");
            swatch(kFloorTint); ImGui::Text("%.1f m² floor", fa);
            tip("Flat enough to walk on");
            ImGui::SameLine(0, gap());
            swatch(kWallTint); ImGui::Text("%.1f m² wall", wa);
            tip("Too steep to walk up: it stops you");
        }
        if (mode != kSurfNone && autoMade(o)) {
            fieldLabel("Made by");
            ImGui::TextUnformatted("Auto-generate");
            tip("A re-run replaces it; click its choice again to make it yours.");
        }
        // a floor drawn on it by hand: always walkable, even on furniture
        const int df = drawnFloorIndex(o);
        const bool drawingFloor = tool == Tool::DrawFloor && drawWhat == DrawWhat::Floor;
        fieldLabel("Floor");
        buttonRow(df >= 0 ? 3 : 2);
        if (rowButton("Draw (B)###drawFloorBtn", "Paint walkable floor onto any surface in the view; Shift+drag erases floor", true, drawingFloor ? Look::On : Look::Plain)) {
            tool = Tool::DrawFloor;
            drawWhat = DrawWhat::Floor;
        }
        if (rowButton("Fill Flat", "Every face of it flat enough to stand on becomes walkable floor")) fillDrawnFloor(static_cast<size_t>(selected), true);
        if (df >= 0 && rowButton("Clear", "Take the floor drawn on it away")) fillDrawnFloor(static_cast<size_t>(selected), false);
        if (df >= 0 && drawnFloorIndex(o) == df) {
            double a = 0;
            const WorldCollider& c = scene->world.colliders[df];
            const std::vector<float> wp = worldMeshPositions(c);
            for (size_t t = 0; t + 2 < c.indices.size(); t += 3) {
                const float* p0 = &wp[c.indices[t] * 3]; const float* p1 = &wp[c.indices[t + 1] * 3]; const float* p2 = &wp[c.indices[t + 2] * 3];
                a += 0.5 * std::fabs((p1[0] - p0[0]) * (p2[2] - p0[2]) - (p2[0] - p0[0]) * (p1[2] - p0[2]));
            }
            fieldLabel("");
            ImGui::TextDisabled("%.1f m² drawn on it", a);
        }
    }
    void colliderPhysics() {
        WorldCollider& c = scene->world.colliders[wIndex];
        WorldFields e;
        if (section("COLLIDER")) {
            fieldLabel("Role");
            const char* roles[5] = {"Surface", c.kind == WorldCollider::Mesh ? "Collider" : "Invisible wall", "Walk through", "Drawn floor", "Navmesh"};
            static const int roleOf[5] = {WorldCollider::Solid, WorldCollider::Object, WorldCollider::Trigger, WorldCollider::Walkable, WorldCollider::Navmesh};
            int role = c.role == WorldCollider::Trigger ? 2 : c.role == WorldCollider::Object ? 1 : c.role == WorldCollider::Walkable ? 3 : c.role == WorldCollider::Navmesh ? 4 : 0;
            if (ImGui::Combo("##wrole", &role, roles, c.kind == WorldCollider::Mesh ? 5 : 4) && roleOf[role] != c.role) {
                e.before = std::make_shared<HomeWorld>(scene->world);
                c.role = roleOf[role];
                e.changed = true;
            }
            tip(kRoleHelp[std::clamp(c.role, 0, 6)]);
            if (c.mesh.empty()) {
                if (c.kind == WorldCollider::Box) {
                    float size[3] = {c.half[0] * 2, c.half[1] * 2, c.half[2] * 2};
                    fieldLabel("Size");
                    if (ImGui::DragFloat3("##wsize", size, 0.01f, 0.02f, 200.0f, "%.2f m")) for (int k = 0; k < 3; ++k) c.half[k] = std::max(0.01f, size[k] * 0.5f);
                    trackWorldField(e);
                }
                if (c.kind == WorldCollider::Sphere || c.kind == WorldCollider::Capsule) { fieldLabel("Radius"); ImGui::DragFloat("##wrad", &c.radius, 0.01f, 0.01f, 50.0f, "%.2f m"); trackWorldField(e); }
                if (c.kind == WorldCollider::Capsule) { fieldLabel("Length"); ImGui::DragFloat("##wlen", &c.length, 0.01f, 0.0f, 50.0f, "%.2f m"); trackWorldField(e); }
            }
        }
        finishWorldFields(e);
    }
    void gravityPhysics() {
        WorldGravity& g = scene->world.gravity[wIndex];
        WorldFields e;
        if (section("GRAVITY")) {
            fieldLabel("Kind");
            const int kind = std::clamp(g.kind, 0, 2);
            if (ImGui::BeginCombo("##gkind", kGravityNames[kind])) {
                for (int k = 0; k < 3; ++k) {
                    if (k == WorldGravity::Planet && kind != k) continue;   // planet zones are no longer made (older files keep theirs)
                    if (ImGui::Selectable(kGravityNames[k], k == kind) && k != g.kind) { e.before = std::make_shared<HomeWorld>(scene->world); g.kind = k; e.changed = true; }
                    tip(kGravityHelp[k]);
                }
                ImGui::EndCombo();
            }
            tip(kGravityHelp[kind]);
            if (g.kind == WorldGravity::Planet) { fieldLabel("Pull radius"); ImGui::DragFloat("##grad", &g.radius, 0.1f, 0.5f, 5000.0f, "%.1f m"); trackWorldField(e); }
            else {
                float size[3] = {g.half[0] * 2, g.half[1] * 2, g.half[2] * 2};
                fieldLabel("Size");
                if (ImGui::DragFloat3("##gsize", size, 0.05f, 0.2f, 5000.0f, "%.1f m")) for (int k = 0; k < 3; ++k) g.half[k] = std::max(0.1f, size[k] * 0.5f);
                trackWorldField(e);
            }
            fieldLabel("Priority");
            ImGui::DragInt("##gpri", &g.priority, 0.1f, -100, 100);
            trackWorldField(e);
            tip("Where zones overlap, the higher priority one decides down");
        }
        finishWorldFields(e);
    }

    // Data: a surface's mesh: what shape it is, its triangles, and editing its corners (Tab; the tools are in Tool).
    void dataTab() {
        if (!dataShown()) { hint("Select a surface or a piece of navmesh for its mesh."); return; }
        WorldCollider& c = scene->world.colliders[wIndex];
        if (!section("MESH")) return;
        static const char* kinds[] = {"Box", "Sphere", "Capsule", "Mesh"};
        fieldLabel("Shape");
        ImGui::TextUnformatted(kinds[std::clamp(c.kind, 0, 3)]);
        if (c.kind != WorldCollider::Mesh) {
            fieldLabel("");
            buttonRow(1);
            if (rowButton("Convert to Mesh", "Make it a mesh, so its corners can be edited (Tab)")) convertToMesh(c);
            return;
        }
        fieldLabel("Triangles");
        ImGui::TextUnformatted(withCommas(c.indices.size() / 3).c_str());
        const bool editing = meshEdit.active() && meshEdit.collider() == wIndex;
        if (editing) { fieldLabel("Selected"); ImGui::Text("%zu of %zu corners", meshEdit.selectedCount(), meshEdit.cornerCount()); }
        fieldLabel("");
        buttonRow(1);
        if (rowButton(editing ? "Done Editing (Tab)" : "Edit Mesh (Tab)", editing ? "Its tools are in the Tool tab" : "Edit its corners", true, editing ? Look::On : Look::Plain))
            toggleMeshEdit();
    }

    // Tool: the active tool's settings, as Blender's Tool tab (the viewport's toolbar picks the tool; the bar over
    // the view keeps the brush's quick settings too).
    void toolTab() {
        if (section("ACTIVE TOOL")) {
            fieldLabel("Tool");
            ImGui::TextUnformatted(activeToolName().c_str());
            if (!drawing() && !navDrawing) {
                static const char* kSpace[2] = {"Global", "Local"};
                static const char* kSpaceTips[2] = {"The gizmo along the world's axes", "The gizmo along the selection's own axes"};
                fieldLabel("Orientation");
                const int k = segmented("##orient", kSpace, 2, localSpace ? 1 : 0, kSpaceTips);
                if (k >= 0) localSpace = k == 1;
                fieldLabel("Snap");
                ImGui::TextUnformatted(tool == Tool::Rotate ? "Hold Ctrl: 15° steps" : tool == Tool::Scale ? "Hold Ctrl: 0.1 steps" : "Hold Ctrl: 0.25 m steps");
            }
        }
        if (navDrawing) navDrawPanel();
        else if (drawing()) drawToolPanel();
        if (meshEdit.active() && scene && meshEdit.collider() >= 0 && meshEdit.collider() < worldCount(kCollider)) editMeshPanel(scene->world.colliders[meshEdit.collider()]);
    }
    void drawToolPanel() {
        if (!section("DRAW")) return;
        static const char* kWhat[3] = {"Floor", "Wall", "Seats"};
        static const char* kWhatTips[3] = {"Paint walkable floor on any surface, through grass and plants (B cycles)",
                                           "Drag a line on the floor: an invisible wall stands along it (B cycles)",
                                           "Press where a seat goes and drag the way it faces; " FS_MOD_KEY "+drag: a row of seats (B cycles)"};
        fieldLabel("Draw");
        if (const int k = segmented("##drawwhat", kWhat, 3, static_cast<int>(drawWhat), kWhatTips); k >= 0) drawWhat = static_cast<DrawWhat>(k);
        if (drawWhat == DrawWhat::Floor) {
            const char* shapes[static_cast<int>(FloorShape::kCount)];
            for (int k = 0; k < static_cast<int>(FloorShape::kCount); ++k) shapes[k] = floorShapeName(static_cast<FloorShape>(k));
            static const char* kShapeTips[4] = {"Round brush: drag paints floor, Shift+drag erases it (Q cycles)", "Square brush (Q cycles)",
                                                "Rectangle: drag from one corner to the opposite one; Shift erases (Q cycles)",
                                                "Polygon: click its corners, the first again (or Enter) closes it; Backspace takes one back (Q cycles)"};
            fieldLabel("Shape");
            if (const int k = segmented("##shape", shapes, static_cast<int>(FloorShape::kCount), static_cast<int>(floorShape), kShapeTips); k >= 0) {
                floorShape = static_cast<FloorShape>(k);
                shapeCorners.clear();
            }
            if (floorShape == FloorShape::Round || floorShape == FloorShape::Square) {
                fieldLabel("Brush");
                ImGui::SliderFloat("##tBrush", &floorBrush, 0.05f, 3.0f, "%.2f m", ImGuiSliderFlags_Logarithmic);
                tip("Its size: [ and ] change it");
            }
            if (scene && !scene->world.walkPaint.empty()) {
                fieldLabel("");
                buttonRow(1);
                if (rowButton("Clear Painted Floor", "Take back everything painted or erased with the brush (Ctrl+Z undoes it)")) clearPaint();
            }
        } else if (drawWhat == DrawWhat::Wall) {
            fieldLabel("Height");
            ImGui::SliderFloat("##tWallH", &drawnWallHeight, 0.3f, 6.0f, "%.2f m");
        }
    }
    void navDrawPanel() {
        if (!section("DRAW NAVMESH")) return;
        fieldLabel("Corners");
        ImGui::Text("%zu", navPoints.size());
        tip("Click on the floor corner by corner (each where you click, at its height); the first again, a double-click or Enter closes it");
        buttonRow(3);
        if (rowButton("Back", "Take the last corner back (Backspace)", !navPoints.empty())) navPoints.pop_back();
        if (rowButton("Close", "Make it a piece of navmesh (Enter)", navPoints.size() >= 3, Look::Primary)) finishNavDraw();
        if (rowButton("Stop", "Stop drawing (Esc)")) stopNavDraw();
    }

    // Scene: the environment's name, picture and sky, what's in it, its sound, how the headset draws it, and trimming
    // what nobody can see.
    void sceneTab() {
        if (!scene) {
            if (section("ENVIRONMENT")) {
                buttonRow(1);
                if (rowButton("Open Home…", "Or drop an .apk on the window")) openDialog();
            }
            return;
        }
        if (section("ENVIRONMENT")) environmentPanel();
        if (section("CONTENTS", false)) contentsPanel();
        if (section("SOUND")) soundPanel();
        if (section("TIME OF DAY", false)) timeOfDayPanel();
        if (section("RENDERING", false)) renderingPanel();
        if (section("WHAT NOBODY CAN SEE", false)) trimPanel();
    }
    // A time of day, in 15 minute steps, shown as "7:30 PM". True when changed.
    bool timeSlider(const char* id, int* minute) {
        int q = std::clamp(*minute, 0, 1439) / 15;
        const std::string shown = sched::clock12(q * 15);
        const bool changed = ImGui::SliderInt(id, &q, 0, 95, shown.c_str(), ImGuiSliderFlags_AlwaysClamp);
        if (changed) *minute = q * 15;
        return changed;
    }
    // Scene > Time of Day: the view tinted by the headset's clock, blended between the times added here.
    void timeOfDayPanel() {
        hint("The headset tints the view by its clock, blending between these times. Objects can also show only at some hours (Object tab).");
        if (fieldCheck("Preview", &timePreview, "Show the view here as it looks at the time below")) refreshVisibility();
        if (timePreview) {
            fieldLabel("Time");
            if (timeSlider("##todprev", &previewMinute)) refreshVisibility();
        }
        int removeAt = -1;
        for (size_t i = 0; i < timeOfDay.size(); ++i) {
            TimeKey& k = timeOfDay[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::Separator();
            fieldLabel("At");
            if (timeSlider("##at", &k.minute)) dirty = true;
            fieldLabel("Colour");
            if (ImGui::ColorEdit3("##tint", k.tint, ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_Float)) dirty = true;
            tip("The colour laid over the view: dark blue for night, orange for a sunset");
            fieldLabel("Amount");
            float pct = k.amount * 100;
            if (ImGui::SliderFloat("##amt", &pct, 0, 95, "%.0f%%")) { k.amount = pct / 100; dirty = true; }
            tip("How much of the colour: 0% leaves the view as it is");
            fieldLabel("");
            buttonRow(1);
            if (rowButton("Remove")) removeAt = static_cast<int>(i);
            ImGui::PopID();
        }
        if (removeAt >= 0) { timeOfDay.erase(timeOfDay.begin() + removeAt); dirty = true; }
        if (!timeOfDay.empty()) ImGui::Separator();
        buttonRow(2);
        if (rowButton("Add a Time", "A point in the day: its colour and amount")) {
            TimeKey k;
            k.minute = timeOfDay.empty() ? 20 * 60 : (timeOfDay.back().minute + 180) % 1440;
            k.amount = 0.4f;
            timeOfDay.push_back(k);
            dirty = true;
        }
        if (rowButton("Day and Night", "Clear by day, a warm sunset, a dark blue night (replaces what's here)")) {
            auto key = [](int m, float r, float g, float b, float a) { TimeKey k; k.minute = m; k.tint[0] = r; k.tint[1] = g; k.tint[2] = b; k.amount = a; return k; };
            timeOfDay = {key(7 * 60, 1.0f, 0.85f, 0.7f, 0), key(17 * 60, 1.0f, 0.85f, 0.7f, 0), key(18 * 60 + 30, 1.0f, 0.45f, 0.15f, 0.25f),
                         key(20 * 60 + 30, 0.02f, 0.05f, 0.18f, 0.55f), key(5 * 60, 0.02f, 0.05f, 0.18f, 0.55f), key(6 * 60, 1.0f, 0.55f, 0.3f, 0.2f)};
            dirty = true;
        }
        updateTitle();
    }
    void environmentPanel() {
        fieldLabel("Name");
        {
            char nb[128];
            std::snprintf(nb, sizeof nb, "%s", envTitle.c_str());
            if (ImGui::InputTextWithHint("##envname", homeName.c_str(), nb, sizeof nb)) { envTitle = nb; dirty = true; updateTitle(); }
            tip("What it's called on the headset (Environments panel) and in a saved .fenv");
        }
        fieldLabel("Version");
        {
            char vb[40];
            std::snprintf(vb, sizeof vb, "%s", envRelease.c_str());
            if (ImGui::InputTextWithHint("##envrelease", "1.0", vb, sizeof vb)) { envRelease = vb; dirty = true; }
            tip("This environment's own version, shown on the headset. Share a newer one under the same file name with a higher "
                "version (1.1, 2.0) and Frame Home offers it as an update to everyone who has the old one");
        }
        fieldLabel("Picture");
        {
            const std::string file = envImage.empty() ? std::string() : envImage.substr(envImage.rfind(".image-") == std::string::npos ? 0 : envImage.rfind(".image-") + 1);
            const std::string chooseTip = envImage.empty() ? "A picture file for it on the headset; without one, a view of it is taken when it's saved" : "Now: " + file;
            buttonRow(envImage.empty() ? 2 : 3);
            if (rowButton(framingPicture ? "Take##envshot" : "From View##envshot", "Frames the picture in the view: move round to line it up, then Take (or Enter). F12",
                          true, framingPicture ? Look::On : Look::Plain)) {
                if (framingPicture) pictureWanted = true; else framePicture(true);
            }
            if (rowButton(envImage.empty() ? "Choose…##envimg" : "Change…##envimg", chooseTip.c_str())) chooseImage();
            if (!envImage.empty() && rowButton("Remove##envimg", "Back to a view of it, taken when it's saved")) { envImage.clear(); dirty = true; updateTitle(); }
        }
        fieldLabel("Sky");
        {
            const std::string sky = skyPanorama();
            const bool fenv = homePaths.size() == 1 && isFenvPath(homePaths[0]);
            const bool locked = loadState == 1 || saving || fenv;
            const std::string skyTip = locked && !saving && loadState != 1 ? std::string("A saved .fenv keeps its sky: open its original home to change it")
                                       : sky.empty() ? std::string("A 360° panorama (.hdr, .jpg or .png, twice as wide as it is tall) in place of the home's own sky")
                                                     : "Now: " + skyPanoramaName(sky);
            buttonRow(sky.empty() ? 1 : 2);
            if (rowButton(sky.empty() ? "Choose Panorama…##envsky" : "Change…##envsky", skyTip.c_str(), !locked)) chooseSkyPanorama();
            if (!sky.empty() && rowButton("Remove##envsky", "Back to the home's own sky", !locked)) setSkyPanorama("");
        }
    }
    void contentsPanel() {
        fieldLabel("Home");
        ImGui::TextUnformatted(homeName.c_str());
        for (size_t i = 0; i < scene->sources.size(); ++i) {
            const HslSourceInfo& src = scene->sources[i];
            fieldLabel(i ? "" : "From");
            ImGui::TextUnformatted(sourceLine(i).c_str());
            const std::string t = (src.package.empty() ? std::string() : src.package + "\n") + scene->apkPaths[i] +
                                  (scene->sources.size() == 1 && src.role == "Footprint" ? "\nRoom only: its lighting, sky and outside world ship in a vista." : "");
            tip(t.c_str());
        }
        size_t live = 0, hidden = 0, deleted = 0, lightmapped = 0;
        for (const Object& o : objects) { if (o.deleted) ++deleted; else if (o.hidden) ++hidden; else ++live; }
        for (const MeshData& md : scene->meshes) lightmapped += md.hasLightmap;
        const bool clay = scene->animate != nullptr;
        fieldLabel("Objects");
        ImGui::Text("%zu shown, %zu hidden, %zu deleted", live, hidden, deleted);
        if (!splatItems.empty()) { fieldLabel("Splats"); ImGui::Text("%s in %zu objects", withCommas(splatTotal()).c_str(), splatItems.size()); }
        fieldLabel("Shaders");
        ImGui::Text(clay ? "built-in unlit (Clay)" : "%zu of the home's own", scene->programs.size());
        fieldLabel("Lighting");
        ImGui::Text("%s", lightmapped ? (std::to_string(lightmapped) + " baked lightmaps").c_str()
                                      : clay ? "baked into textures" : scene->hasEnvAmbient ? "light probes" : "estimated ambient");
        fieldLabel("Animation");
        if (clay) ImGui::Text("%zu animated objects, %.0f s loop", scene->animatedMeshes.size(), scene->animDuration);
        else ImGui::Text("%zu rigs + shader motion", scene->anims.size());
        fieldLabel("Made with");
        ImGui::TextUnformatted(envMadeWith.empty() ? "not saved yet (Frame Studio " FRAME_VERSION ")" : envMadeWith.c_str());
    }
    void renderingPanel() {
        {
            std::lock_guard<std::mutex> l(statusMutex);
            if (tunedReady) { tunedReady = false; if (tuneGen == loadGen && tunedResult != worldSettings) { worldSettings = tunedResult; dirty = true; updateTitle(); } }
        }
        const WorldSettings was = worldSettings;
        const std::string uses = "On the headset it uses " + worldSettings.describe();
        fieldLabel("Resolution");
        {
            static const float kRes[] = {0, 0.8f, 0.9f, 1.0f, 1.1f, 1.2f, 1.3f, 1.4f, 1.5f};
            char cur[32];
            if (worldSettings.resolution > 0) std::snprintf(cur, sizeof cur, "%.0f%%", worldSettings.resolution * 100);
            if (ImGui::BeginCombo("##wsres", worldSettings.resolution > 0 ? cur : "The headset's")) {
                for (float v : kRes) {
                    char t[32];
                    if (v > 0) std::snprintf(t, sizeof t, "%.0f%%", v * 100);
                    if (ImGui::Selectable(v > 0 ? t : "The headset's", std::abs(worldSettings.resolution - v) < 1e-3f)) worldSettings.resolution = v;
                }
                ImGui::EndCombo();
            }
            tip(uses.c_str());
        }
        fieldLabel("Foveation");
        {
            bool own = worldSettings.foveation > 0;
            if (ImGui::Checkbox("##wsfovown", &own)) worldSettings.foveation = own ? 1.0f : 0.0f;
            tip("Its own foveation strength (off: the headset's level)");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(-1);
            ImGui::BeginDisabled(!own);
            float fv = own ? worldSettings.foveation : 1.0f;
            if (ImGui::SliderFloat("##wsfov", &fv, 1.0f, 3.0f, own ? "%.2f" : "The headset's")) worldSettings.foveation = std::round(fv * 4) / 4;
            ImGui::EndDisabled();
            tip("1 gentle .. 3 strong: where you look stays sharp, the edges of view get coarser (cheaper)");
        }
        fieldLabel("MSAA");
        {
            static const int kMsaa[] = {0, 1, 2, 4};
            static const char* kMsaaNames[] = {"The headset's", "Off", "2x", "4x"};
            int at = 0;
            for (int i = 0; i < 4; ++i) if (kMsaa[i] == worldSettings.msaa) at = i;
            if (ImGui::Combo("##wsmsaa", &at, kMsaaNames, 4)) worldSettings.msaa = kMsaa[at];
            tip("Different from the headset's: Frame Home restarts itself to show this world");
        }
        fieldLabel("Frame rate");
        {
            static const char* kRates[] = {"The headset's", "Full", "Half"};
            int at = worldSettings.frameRate + 1;
            if (ImGui::Combo("##wsrate", &at, kRates, 3)) worldSettings.frameRate = at - 1;
            tip("Half: drawn every other display frame, turned with your head in between (twice the GPU time a frame)");
        }
        if (worldSettings != was) { worldSettings.tuned.clear(); worldSettings.clamp(); dirty = true; updateTitle(); }
        fieldLabel("");
        buttonRow(2);
        if (rowButton(tuning ? "Calculating…" : "Calculate Best",
                      "On the headset: walks through the world at 120 Hz at a few settings and keeps the sharpest one that holds\n"
                      "its frame rate (at most 1% of frames late). Your MSAA stays; foveation moves first, then resolution.\n"
                      "Takes a few minutes; the headset cools between tries.", !tuning && !saving && !sending))
            calculateBestSettings();
        if (rowButton("Headset's", "Use the headset's own settings for all of these", !(worldSettings.empty() && worldSettings.tuned.empty()))) {
            worldSettings = WorldSettings();
            setTuneStatus("");
            dirty = true;
            updateTitle();
        }
        std::lock_guard<std::mutex> l(statusMutex);
        const std::string t = !tuneStatus.empty() && tuneGen == loadGen ? tuneStatus : worldSettings.tuned;   // (another home's measuring isn't this one's)
        if (!t.empty()) { fieldLabel(""); hint(t.c_str()); }
    }

    // Output: saving and exporting it, bundles, and the headset (sending it, installing Frame Home there or here).
    void outputTab() {
        if (section("SAVE")) savePanel();
        if (section("HEADSET")) headsetPanel();
        if (section("BUNDLE", false)) bundlePanel();
    }
    void savePanel() {
        if (!scene) { hint("Open a home to save it."); return; }
        fieldLabel("Saved");
        if (dirty) ImGui::TextUnformatted("Unsaved changes");
        else if (envFile.empty()) ImGui::TextUnformatted("Not in My Environments yet");
        else ImGui::TextUnformatted(narrow(fs::path(widen(envFile)).filename().wstring()).c_str());
        tip(envFile.c_str());
        const bool busy = saving || uploading;
        buttonRow(3);
        if (rowButton("Save", "All of it, into My Environments (Documents\\Frame Studio\\Environments). Ctrl+S", !busy && (dirty || envFile.empty()), Look::Primary))
            saveToLibrary();
        if (rowButton("Export…", "A copy of all of it as a .fenv anywhere you choose. Ctrl+E", !busy)) exportEnvironmentDialog();
        if (rowButton("Blender…", "Export for Blender: the environment as glTF (.glb) and, beside it, its navmesh with the colliders, spawns,\n"
                                     "seats and hotspots", !busy && !blenderBusy))
            exportBlenderDialog();
    }

    // Output > Headset: where it goes, sending the open environment there, and installing Frame Home (on the headset,
    // or on this PC where that's possible).
    void headsetPanel() {
        fieldLabel("Headset");
        ImGui::BeginDisabled(installing);
        ImGui::InputTextWithHint("##frameHost", "an ssh alias, or steamos@<address>", frameHost, sizeof frameHost);
        ImGui::EndDisabled();
        const std::string where = std::string("Send and Install reach it over ssh; environments go into ~/") + kFrameEnvDir;
        tip(where.c_str());
        buttonRow(1);
        if (rowButton(sending ? "Sending…###send" : "Send to Frame###send", "The open environment, onto the headset", scene && !sending, Look::Primary,
                      static_cast<int>(ToolIcon::Headset)))
            sendToFrame();
        const std::string st = status();
        if (!st.empty()) hint(st.c_str());
        if (subPanel("INSTALL FRAME HOME", false)) { installPanel(); endSubPanel(); }
        if (pcAvailable() && subPanel("THIS PC", false)) { pcPanel(); endSubPanel(); }
    }

    // ── This PC: Frame Home as SteamVR's environment on the computer Studio runs on (the installer beside Studio,
    // pc/install.sh, Linux only). It shows My Environments, so what's saved here is in VR straight away; the
    // Environments panel in the Steam menu switches them.
    std::thread pcJob;
    std::atomic<bool> pcBusy{false};
    std::string pcStatus;                    // (statusMutex)
    fs::path pcPayload() const { return exeDir() / L"pc"; }
    bool pcAvailable() const {
#if defined(_WIN32) || defined(__APPLE__)
        return false;                        // (Linux only: no SteamVR on macOS; no PC compositor layer on Windows)
#else
        return fs::exists(pcPayload() / L"install.sh");
#endif
    }
    static fs::path pcRoot() {
#ifdef _WIN32
        const wchar_t* l = _wgetenv(L"LOCALAPPDATA");   // (wide: the ANSI one isn't UTF-8, and u8path throws on a name like "José")
        return fs::path(l ? l : L"") / L"Frame Home";
#else
        const char* h = std::getenv("HOME");
        return fs::u8path(h ? h : "") / "frame-home";
#endif
    }
    bool pcInstalled() const { std::error_code ec; return fs::exists(pcRoot() / L"frame-switcher.vrmanifest", ec); }
    void pcInstall(bool uninstall, bool keepEnvs = true) {
        if (pcBusy) return;
        if (pcJob.joinable()) pcJob.join();
        pcBusy = true;
        { std::lock_guard<std::mutex> l(statusMutex); pcStatus = uninstall ? "Giving SteamVR its own environment back\u2026" : "Installing\u2026"; }
        pcJob = std::thread([this, uninstall, keepEnvs] {
            const std::string cmd = "sh \"" + narrow((pcPayload() / L"install.sh").wstring()) + "\"" + (uninstall ? (keepEnvs ? " uninstall keep" : " uninstall all") : "");
            std::string out;
            const int rc = platform::run(cmd, pcPayload(), out);
            std::string msg = lastLine(out);   // the installer's verdict: its last "frame-install:" line
            if (const size_t at = out.rfind("frame-install: "); at != std::string::npos) msg = lastLine(out.substr(at + 15, out.find('\n', at) == std::string::npos ? std::string::npos : out.find('\n', at) - at - 15));
            if (!msg.empty()) msg[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(msg[0])));
            { std::lock_guard<std::mutex> l(statusMutex); pcStatus = rc == 0 ? msg : "Failed: " + (msg.empty() ? std::to_string(rc) : msg); }
            pcBusy = false;
        });
    }
    void pcPanel() {
        const bool installed = pcInstalled();
        buttonRow(installed ? 2 : 1);
        static const char* kWhat = "SteamVR on this computer: your environments (My Environments) become its environment, switched in the\n"
                                   "Steam menu's Environments panel. SteamVR's own settings are put back exactly when you remove it.";
        if (rowButton(pcBusy ? "Working…###pcinst" : installed ? "Update###pcinst" : "Install###pcinst", kWhat, !pcBusy, installed ? Look::Plain : Look::Primary))
            pcInstall(false);
        if (installed && rowButton("Remove", "Removes Frame Home and everything it made from this computer and gives SteamVR its own\n"
                                   "environment back. Asks whether to keep the environments installed for it.", !pcBusy, Look::Danger))
            if (const std::optional<bool> keep = askKeepEnvironments("this computer's SteamVR")) pcInstall(true, *keep);
        std::string st;
        { std::lock_guard<std::mutex> l(statusMutex); st = pcStatus; }
        if (!st.empty()) hint(st.c_str());
    }



    // The selected object's own mesh: every triangle edge, Blender orange, plus a soft fill of its faces.
    void drawSelection(ImDrawList* dl, const float* viewProj) {
        if (!scene) return;
        for (int i : alsoSelected) if (i >= 0 && i < static_cast<int>(objects.size()) && i != selected) drawObjectSelection(dl, viewProj, i, 0.5f);
        if (selected >= 0) drawObjectSelection(dl, viewProj, selected, 1.0f);
    }
    // One selected object's faces (a faint tint) and wire; strength: 1 the gizmo's, less for the others selected.
    void drawObjectSelection(ImDrawList* dl, const float* viewProj, int i, float strength) {
        const Object& o = objects[i];
        if (o.hidden || o.deleted) return;
        const MeshData& md = scene->meshes[o.scene];
        float w[16], mvp[16];
        mul(o.pivot, o.offset, w);
        mul(viewProj, w, mvp);
        const size_t nv = md.positions.size() / 3;
        clip.resize(nv * 4);
        for (size_t v = 0; v < nv; ++v) {
            const float* p = &md.positions[v * 3];
            for (int k = 0; k < 4; ++k) clip[v * 4 + k] = mvp[k] * p[0] + mvp[4 + k] * p[1] + mvp[8 + k] * p[2] + mvp[12 + k];
        }
        auto screen = [&](const float* c) {
            return ImVec2(viewPos.x + (c[0] / c[3] * 0.5f + 0.5f) * viewSize.x, viewPos.y + (0.5f - c[1] / c[3] * 0.5f) * viewSize.y);
        };
        dl->PushClipRect(viewPos, ImVec2(viewPos.x + viewSize.x, viewPos.y + viewSize.y), true);
        const size_t tris = md.indices.size() / 3;
        const size_t step = tris > 6000 ? tris / 6000 + 1 : 1;       // dense meshes: a lighter wire (keeps the frame fast)
        // Faces first (a faint tint), then the wire on top.
        for (size_t t = 0; t < tris; t += step) {
            const u32 a = md.indices[t * 3], b = md.indices[t * 3 + 1], c = md.indices[t * 3 + 2];
            if (a >= nv || b >= nv || c >= nv) continue;
            if (clip[a * 4 + 3] < kNear || clip[b * 4 + 3] < kNear || clip[c * 4 + 3] < kNear) continue;
            dl->AddTriangleFilled(screen(&clip[a * 4]), screen(&clip[b * 4]), screen(&clip[c * 4]), col(kAccent, 0.10f * strength));
        }
        const ImU32 wire = col(kAccent, 0.85f * strength);
        const float thick = 1.0f * scale;
        for (size_t t = 0; t < tris; t += step) {
            const u32 idx[3] = {md.indices[t * 3], md.indices[t * 3 + 1], md.indices[t * 3 + 2]};
            for (int e = 0; e < 3; ++e) {
                const u32 a = idx[e], b = idx[(e + 1) % 3];
                if (a >= nv || b >= nv) continue;
                float pa[4], pb[4];
                std::memcpy(pa, &clip[a * 4], 16);
                std::memcpy(pb, &clip[b * 4], 16);
                if (pa[3] < kNear && pb[3] < kNear) continue;
                if (pa[3] < kNear || pb[3] < kNear) {                    // clip at the near plane
                    float* in = pa[3] < kNear ? pb : pa;
                    float* out = pa[3] < kNear ? pa : pb;
                    const float k = (kNear - in[3]) / (out[3] - in[3]);
                    for (int q = 0; q < 4; ++q) out[q] = in[q] + (out[q] - in[q]) * k;
                }
                dl->AddLine(screen(pa), screen(pb), wire, thick);
            }
        }
        dl->PopClipRect();
    }

    // Blender-style axis indicator in the viewport's top-right corner.
    // The navigation gizmo (top-right): the X/Y/Z axes as a little ball, like Blender's. Drag it to orbit the view;
    // click an axis ball to snap to that view (front/back, left/right, top/bottom). Returns true while it has the
    // mouse, so the viewport doesn't also orbit. Positive axes are solid and labelled; negative ones are hollow rings.
    bool drawAxes(ImDrawList* dl, const float* view) {
        const float r = 30 * scale, ballR = 9 * scale;
        const ImVec2 c(viewPos.x + viewSize.x - sidebarWidth() - r - 20 * scale, viewPos.y + r + 20 * scale);
        struct Ball { ImVec2 p; float depth; uint32_t color; const char* name; bool positive; int axis; };
        Ball balls[6];
        const uint32_t colors[3] = {0xff3352, 0x8bdc00, 0x2890ff};
        const char* names[3] = {"X", "Y", "Z"};
        for (int a = 0; a < 3; ++a) {
            const float vx = view[a * 4], vy = view[a * 4 + 1], vz = view[a * 4 + 2];
            balls[a * 2] = {ImVec2(c.x + vx * r, c.y - vy * r), vz, colors[a], names[a], true, a};
            balls[a * 2 + 1] = {ImVec2(c.x - vx * r, c.y + vy * r), -vz, colors[a], names[a], false, a};
        }
        // A button over the whole gizmo so it takes the mouse (and the viewport doesn't orbit under it).
        const float hitR = r + ballR + 4 * scale;
        ImGui::SetCursorScreenPos(ImVec2(c.x - hitR, c.y - hitR));
        ImGui::InvisibleButton("##navGizmo", ImVec2(hitR * 2, hitR * 2));
        const bool hot = ImGui::IsItemHovered(), active = ImGui::IsItemActive();
        ImGuiIO& io = ImGui::GetIO();
        int hover = -1;
        ImVec2 hoverPos;
        if (hot || active) {   // the ball nearest the pointer (so a click snaps to it)
            float best = (ballR + 3 * scale) * (ballR + 3 * scale);
            for (int i = 0; i < 6; ++i) { const float dx = io.MousePos.x - balls[i].p.x, dy = io.MousePos.y - balls[i].p.y; if (dx * dx + dy * dy < best) { best = dx * dx + dy * dy; hover = i; hoverPos = balls[i].p; } }
        }
        static bool dragged = false;
        if (active && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4 * scale)) {   // drag: orbit, like the viewport
            dragged = true;
            cam.yaw -= io.MouseDelta.x * 0.006f;
            cam.pitch = std::clamp(cam.pitch - io.MouseDelta.y * 0.006f, -1.55f, 1.55f);
        }
        if (ImGui::IsItemDeactivated()) {   // released: a click (not a drag) on a ball snaps to that view
            if (!dragged && hover >= 0) {
                const int a = balls[hover].axis;
                const bool pos = balls[hover].positive;
                if (a == 0) viewFrom(pos ? kPi * 0.5f : -kPi * 0.5f, 0);                        // X: right / left
                else if (a == 1) viewFrom(0, pos ? kPi * 0.5f - 0.001f : -kPi * 0.5f + 0.001f); // Y: top / bottom
                else viewFrom(pos ? 0 : kPi, 0);                                                 // Z: front / back
            }
            dragged = false;
        }
        std::sort(balls, balls + 6, [](const Ball& a, const Ball& b) { return a.depth < b.depth; });   // back to front
        dl->AddCircleFilled(c, r + 12 * scale, col(0x000000, hot || active ? 0.30f : 0.18f));
        for (const Ball& b : balls) {
            if (b.positive) {
                dl->AddLine(c, b.p, col(b.color), 2.0f * scale);
                dl->AddCircleFilled(b.p, ballR, col(b.color));
                const ImVec2 ts = ImGui::CalcTextSize(b.name);
                dl->AddText(ImVec2(b.p.x - ts.x * 0.5f, b.p.y - ts.y * 0.5f), col(0x111111), b.name);
            } else {
                dl->AddCircleFilled(b.p, ballR, col(b.color, 0.28f));
                dl->AddCircle(b.p, ballR, col(b.color), 16, 1.5f * scale);
            }
        }
        if (hover >= 0) dl->AddCircle(hoverPos, ballR + 2 * scale, col(0xffffff), 20, 2 * scale);   // highlight the one under the pointer
        return hot || active;
    }

    // The world layer drawn over the 3D view (x-ray: always visible): spawns cyan, seats green, hotspots yellow,
    // walls red (triggers dim), walkable areas green. The selected item is drawn brighter.
    void drawWorld(ImDrawList* dl, const float* viewProj) {
        if (!scene || !showWorld) return;
        const HomeWorld& w = scene->world;
        auto project = [&](const float* p, ImVec2& out) -> bool {
            float c[4];
            for (int k = 0; k < 4; ++k) c[k] = viewProj[k] * p[0] + viewProj[4 + k] * p[1] + viewProj[8 + k] * p[2] + viewProj[12 + k];
            if (c[3] < kNear) return false;
            out = ImVec2(viewPos.x + (c[0] / c[3] * 0.5f + 0.5f) * viewSize.x, viewPos.y + (0.5f - c[1] / c[3] * 0.5f) * viewSize.y);
            return true;
        };
        // Lines are clipped at the near plane: an edge running behind the camera (a big wall you stand in) is cut
        // where it leaves the view instead of being dropped or flung across the screen.
        auto line = [&](const float* a, const float* b, ImU32 color, float t) {
            float ca[4], cb[4];
            for (int k = 0; k < 4; ++k) {
                ca[k] = viewProj[k] * a[0] + viewProj[4 + k] * a[1] + viewProj[8 + k] * a[2] + viewProj[12 + k];
                cb[k] = viewProj[k] * b[0] + viewProj[4 + k] * b[1] + viewProj[8 + k] * b[2] + viewProj[12 + k];
            }
            if (ca[3] < kNear && cb[3] < kNear) return;
            if (ca[3] < kNear || cb[3] < kNear) {
                float* in = ca[3] < kNear ? cb : ca;
                float* out = ca[3] < kNear ? ca : cb;
                const float f = (kNear - in[3]) / (out[3] - in[3]);
                for (int k = 0; k < 4; ++k) out[k] = in[k] + (out[k] - in[k]) * f;
            }
            auto screen = [&](const float* c) { return ImVec2(viewPos.x + (c[0] / c[3] * 0.5f + 0.5f) * viewSize.x, viewPos.y + (0.5f - c[1] / c[3] * 0.5f) * viewSize.y); };
            dl->AddLine(screen(ca), screen(cb), color, t);
        };
        auto xf = [](const float* m, float x, float y, float z, float* o) { for (int k = 0; k < 3; ++k) o[k] = m[k] * x + m[4 + k] * y + m[8 + k] * z + m[12 + k]; };
        dl->PushClipRect(viewPos, ImVec2(viewPos.x + viewSize.x, viewPos.y + viewSize.y), true);
        const float th = 1.5f * scale;
        // Points: a floor ring, a facing arrow and the name.
        auto points = [&](const std::vector<WorldPoint>& v, int kind, uint32_t color, float radius) {
            for (size_t i = 0; i < v.size(); ++i) {
                if (!worldShown(kind, static_cast<int>(i))) continue;
                const WorldPoint& p = v[i];
                const bool sel = wKind == kind && wIndex == static_cast<int>(i), hov = hoverKind == kind && hoverIndex == static_cast<int>(i);
                const ImU32 c = hov && !sel ? col(0xfff2b0) : col(color, sel ? 1.0f : 0.8f);
                float prev[3] = {p.pos[0] + radius, p.pos[1], p.pos[2]};
                for (int k = 1; k <= 24; ++k) {
                    const float a = k * 2 * kPi / 24, cur[3] = {p.pos[0] + radius * std::cos(a), p.pos[1], p.pos[2] + radius * std::sin(a)};
                    line(prev, cur, c, sel || hov ? th * 2 : th);
                    std::memcpy(prev, cur, 12);
                }
                const float fx = -std::sin(p.yaw), fz = -std::cos(p.yaw);
                const float tip[3] = {p.pos[0] + fx * radius * 1.8f, p.pos[1], p.pos[2] + fz * radius * 1.8f};
                line(p.pos, tip, c, sel ? th * 2 : th);
                if (kind == kSeat) {   // a little chair: seat square and back
                    const float bx[3] = {p.pos[0] - fx * 0.25f, p.pos[1], p.pos[2] - fz * 0.25f}, top[3] = {bx[0], bx[1] + 0.5f, bx[2]};
                    line(bx, top, c, th);
                }
                if (kind == kSpawn) {   // someone standing there: a body to eye height, a head, and what they look at first
                    const float t = sel || hov ? th * 2 : th * 1.5f, eyeY = p.pos[1] + spawnpick::kEyeHeight;
                    const float eye[3] = {p.pos[0], eyeY, p.pos[2]};
                    line(p.pos, eye, c, t);
                    float hp[3] = {p.pos[0] + 0.14f, eyeY, p.pos[2]};
                    for (int k = 1; k <= 16; ++k) {
                        const float a = k * 2 * kPi / 16, cur[3] = {p.pos[0] + 0.14f * std::cos(a), eyeY, p.pos[2] + 0.14f * std::sin(a)};
                        line(hp, cur, c, t);
                        std::memcpy(hp, cur, 12);
                    }
                    for (float side : {-0.5f, 0.5f}) {   // the view, 60 degrees across, a metre out
                        const float a = p.yaw + side, edge[3] = {p.pos[0] - std::sin(a) * 1.0f, eyeY, p.pos[2] - std::cos(a) * 1.0f};
                        line(eye, edge, col(color, 0.6f), th);
                    }
                    const float ahead[3] = {p.pos[0] + fx * 1.0f, eyeY, p.pos[2] + fz * 1.0f};
                    line(eye, ahead, c, t);
                }
                ImVec2 sp;
                const float lab[3] = {p.pos[0], p.pos[1] + 0.15f, p.pos[2]};
                if (project(lab, sp)) dl->AddText(ImVec2(sp.x + 6 * scale, sp.y - 8 * scale), c, (p.name.empty() ? kWorldNames[kind] : p.name).c_str());
            }
        };
        points(w.spawns, kSpawn, kShowColors[kShowSpawns], 0.4f);
        points(w.seats, kSeat, kShowColors[kShowSeats], 0.25f);
        points(w.hotspots, kHotspot, kShowColors[kShowHotspots], 0.4f);
        if (wKind == kSeat && wIndex >= 0 && wIndex < static_cast<int>(w.seats.size())) {   // where you stand up: drag it
            const WorldPoint& st = w.seats[wIndex];
            float ex[3], prev[3];
            seatExitWorld(st, ex);
            const float from[3] = {st.pos[0], ex[1] + 0.02f, st.pos[2]}, at[3] = {ex[0], ex[1] + 0.02f, ex[2]};
            line(from, at, col(0x7cf0a0, 0.7f), th);
            for (int k = 0; k <= 24; ++k) {
                const float a = k * 2 * kPi / 24, cur[3] = {ex[0] + 0.18f * std::cos(a), ex[1] + 0.02f, ex[2] + 0.18f * std::sin(a)};
                if (k) line(prev, cur, col(0x7cf0a0), th * 1.5f);
                std::memcpy(prev, cur, 12);
            }
            ImVec2 sp;
            if (project(at, sp)) dl->AddText(ImVec2(sp.x + 10 * scale, sp.y - 8 * scale), col(0x7cf0a0), "stand up here (drag)");
        }
        if (scene && selected >= 0 && static_cast<size_t>(selected) < objects.size() && objects[selected].scene >= 0 &&
            !scene->meshes[objects[selected].scene].video.empty()) {   // a video screen's audio area: full sound inside, none outside
            const MeshData& vm = scene->meshes[objects[selected].scene];
            const float* wm = renderer.meshWorld(objects[selected].mesh);
            float base = wm[13];
            { float f; if (floorUnder(wm[12], wm[14], wm[13], f)) base = f; }
            for (int ring = 0; ring < 2; ++ring) {
                const float rr = ring ? vm.videoFar : vm.videoNear;
                if (rr <= 0.01f) continue;
                float prev[3];
                for (int k = 0; k <= 64; ++k) {
                    const float a = k * 2 * kPi / 64, cur[3] = {wm[12] + rr * std::cos(a), base + 0.03f, wm[14] + rr * std::sin(a)};
                    if (k) line(prev, cur, col(0x5ab0ff, ring ? 0.45f : 0.9f), th * (ring ? 1.0f : 1.6f));
                    std::memcpy(prev, cur, 12);
                }
            }
        }
        if (scene && tool == Tool::DrawFloor && (painting || walkPending || walkJob)) {   // the stroke, until the area shows it
            const std::vector<WalkStroke>& p = scene->world.walkPaint;
            for (size_t i = std::min(strokeFrom, p.size()); i < p.size(); ++i) {
                const std::vector<std::array<float, 3>> o = strokeOutline(p[i]);
                for (size_t k = 0; k < o.size(); ++k) line(o[k].data(), o[(k + 1) % o.size()].data(), col(p[i].erase ? 0xff5050 : kFloorTint, 0.45f), th);
            }
        }
        if (scene && tool == Tool::DrawFloor && painting && drawWhat != DrawWhat::Floor && !seatAiming() && strokePath.size() > 1) {   // the line so far
            const uint32_t c = drawWhat == DrawWhat::Wall ? kWallTint : 0x7cf0a0;
            // a wall: the runs it will make (straightened, ends carried on to what they reach), faint where the hand went
            const std::vector<std::array<float, 3>> shown = drawWhat == DrawWhat::Wall ? wallRuns(strokePath) : strokePath;
            if (drawWhat == DrawWhat::Wall)
                for (size_t i = 1; i < strokePath.size(); ++i) {
                    const float a[3] = {strokePath[i - 1][0], strokePath[i - 1][1] + 0.02f, strokePath[i - 1][2]}, b[3] = {strokePath[i][0], strokePath[i][1] + 0.02f, strokePath[i][2]};
                    line(a, b, col(c, 0.3f), th);
                }
            for (size_t i = 1; i < shown.size(); ++i) {
                const float a[3] = {shown[i - 1][0], shown[i - 1][1] + 0.02f, shown[i - 1][2]}, b[3] = {shown[i][0], shown[i][1] + 0.02f, shown[i][2]};
                line(a, b, col(c), th * 2);
                if (drawWhat == DrawWhat::Wall) {
                    const float a2[3] = {a[0], a[1] + drawnWallHeight, a[2]}, b2[3] = {b[0], b[1] + drawnWallHeight, b[2]};
                    line(a2, b2, col(c, 0.5f), th);
                    line(a, a2, col(c, 0.5f), th);
                    if (i + 1 == shown.size()) line(b, b2, col(c, 0.5f), th);
                }
            }
        }
        if ((brushShown || seatAiming()) && drawWhat != DrawWhat::Floor) {   // a wall's / a seat's spot under the mouse
            float prev[3];
            const float rr = drawWhat == DrawWhat::Seat ? 0.25f : 0.08f;
            const bool aiming = seatAiming();
            const float* ring = aiming ? strokePath.front().data() : brushAt;
            if (drawWhat == DrawWhat::Seat && (!painting || aiming)) {   // the way it faces: dragged, else towards the camera
                float fwd[3];
                cam.forward(fwd);
                const float ax = seatAim[0] - ring[0], az = seatAim[2] - ring[2], al = std::hypot(ax, az);
                const bool aimed = aiming && seatAimed && al >= kSeatAimMin;
                const float fl = std::hypot(fwd[0], fwd[2]);
                const float fx = aimed ? ax / al : fl > 1e-4f ? -fwd[0] / fl : 0, fz = aimed ? az / al : fl > 1e-4f ? -fwd[2] / fl : 1;
                const float from[3] = {ring[0], ring[1] + 0.03f, ring[2]}, to[3] = {ring[0] + fx * 0.45f, ring[1] + 0.03f, ring[2] + fz * 0.45f};
                line(from, to, col(0x7cf0a0), th * 2);
                const float lx = -fz * 0.1f, lz = fx * 0.1f, back[3] = {to[0] - fx * 0.12f, to[1], to[2] - fz * 0.12f};
                const float l[3] = {back[0] + lx, back[1], back[2] + lz}, r[3] = {back[0] - lx, back[1], back[2] - lz};
                line(to, l, col(0x7cf0a0), th * 2);
                line(to, r, col(0x7cf0a0), th * 2);
            }
            for (int k = 0; k <= 24; ++k) {
                const float a = k * 2 * kPi / 24, cur[3] = {ring[0] + rr * std::cos(a), ring[1] + 0.02f, ring[2] + rr * std::sin(a)};
                if (k) line(prev, cur, col(drawWhat == DrawWhat::Wall ? kWallTint : 0x7cf0a0), th * 1.5f);
                std::memcpy(prev, cur, 12);
            }
            if (drawWhat == DrawWhat::Wall) { const float top[3] = {brushAt[0], brushAt[1] + drawnWallHeight, brushAt[2]}; line(brushAt, top, col(kWallTint, 0.6f), th); }
        }
        if (scene && tool == Tool::DrawFloor && drawWhat == DrawWhat::Floor) {   // the Draw Floor brush or shape, flat on the surface under the mouse
            const uint32_t tint = ImGui::GetIO().KeyShift ? 0xff5050 : kFloorTint;
            auto loop = [&](const std::vector<std::array<float, 3>>& o, bool closed, float w) {
                for (size_t k = 0; k + (closed ? 0 : 1) < o.size(); ++k) line(o[k].data(), o[(k + 1) % o.size()].data(), col(tint), w);
            };
            auto marker = [&](const float* at, float r) {
                WalkStroke m;
                std::copy_n(at, 3, m.pos);
                m.radius = r;
                loop(strokeOutline(m), true, th * 1.5f);
            };
            if (floorShape == FloorShape::Rect) {
                if (painting && !shapeCorners.empty() && shapeEndSet) loop(strokeOutline(rectStroke(shapeCorners.front().data(), shapeEnd, viewYaw())), true, th * 2);
                else if (brushShown) marker(brushAt, 0.08f);
            } else if (floorShape == FloorShape::Polygon) {
                std::vector<std::array<float, 3>> o;
                for (const auto& c : shapeCorners) o.push_back({c[0], c[1] + 0.01f, c[2]});
                if (!shapeCorners.empty() && shapeEndSet) o.push_back({shapeEnd[0], shapeCorners.front()[1] + 0.01f, shapeEnd[2]});
                if (o.size() > 1) loop(o, o.size() > 2, th * 2);
                if (!shapeCorners.empty()) {                              // the first corner: click it to close
                    const ImVec2 first = toScreen(shapeCorners.front().data(), viewProj);
                    const ImVec2 m = ImGui::GetIO().MousePos;
                    const bool closes = shapeCorners.size() >= 3 && std::hypot(m.x - first.x, m.y - first.y) < 12 * scale;
                    marker(shapeCorners.front().data(), closes ? 0.18f : 0.1f);
                } else if (brushShown) marker(brushAt, 0.08f);
            } else if (brushShown) {
                WalkStroke b;
                std::copy_n(brushAt, 3, b.pos);
                b.radius = floorBrush;
                if (floorShape == FloorShape::Square) { b.shape = WalkStroke::Square; b.yaw = viewYaw(); }
                loop(strokeOutline(b), true, th * 1.5f);
            }
        }
        // Surfaces in their role's colour. Walkable floors are filled where you can stand; the rest are wireframes.
        // Big meshes are thinned to a budget of triangles per frame so the viewport stays smooth.
        // The selected object's own surfaces are always drawn, filled: floor parts green, wall parts orange.
        const std::string selKey = selected >= 0 && selected < static_cast<int>(objects.size()) && objectShown(objects[selected]) ? objectKey(objects[selected]) : "";
        size_t meshTris = 0;
        for (size_t i = 0; i < w.colliders.size(); ++i)
            if (w.colliders[i].kind == WorldCollider::Mesh && worldShown(kCollider, static_cast<int>(i))) meshTris += w.colliders[i].indices.size() / 3;
        const size_t budgetStep = meshTris > 30000 ? meshTris / 30000 + 1 : 1;
        double legendFloor = -1, legendWall = -1;
        // The selected object's parts last, its floor on top: on a sofa the seat reads green over the orange sides.
        std::vector<size_t> order, selFloors;
        for (size_t i = 0; i < w.colliders.size(); ++i) if (selKey.empty() || w.colliders[i].mesh != selKey) order.push_back(i);
        for (size_t i = 0; i < w.colliders.size(); ++i)
            if (!selKey.empty() && w.colliders[i].mesh == selKey) (w.colliders[i].role == WorldCollider::Floor ? selFloors : order).push_back(i);
        order.insert(order.end(), selFloors.begin(), selFloors.end());
        for (size_t i : order) {
            const WorldCollider& c = w.colliders[i];
            const bool ofSel = !selKey.empty() && (c.mesh == selKey || c.mesh == selKey + "#floor");
            if (ofSel ? c.hidden : !worldShown(kCollider, static_cast<int>(i))) continue;   // (a part's own eye still hides it)
            const bool sel = wKind == kCollider && wIndex == static_cast<int>(i), hov = hoverKind == kCollider && hoverIndex == static_cast<int>(i);
            const uint32_t rc = kRoleColors[std::clamp(c.role, 0, 6)];
            const ImU32 color = col(sel ? 0xffffff : hov ? 0xfff2b0 : rc, sel || hov ? 1.0f : c.role == WorldCollider::Trigger ? 0.45f : 0.8f);
            const float t = sel || hov ? th * 2 : th;
            if (c.kind == WorldCollider::Box) {
                float v[8][3];
                for (int k = 0; k < 8; ++k) xf(c.world, (k & 1 ? 1 : -1) * c.half[0], (k & 2 ? 1 : -1) * c.half[1], (k & 4 ? 1 : -1) * c.half[2], v[k]);
                static const int e[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
                for (auto& ed : e) line(v[ed[0]], v[ed[1]], color, t);
                if (c.role == WorldCollider::Floor || c.role == WorldCollider::Solid) {   // its top is floor
                    ImVec2 a, b, cc, d;
                    if (project(v[2], a) && project(v[3], b) && project(v[7], cc) && project(v[6], d))
                        dl->AddQuadFilled(a, b, cc, d, col(kRoleColors[WorldCollider::Floor], 0.18f));
                }
            } else if (c.kind == WorldCollider::Sphere || c.kind == WorldCollider::Capsule) {
                const float hl = c.kind == WorldCollider::Capsule ? c.length * 0.5f : 0.0f;
                for (float yy : {-hl, hl}) {
                    float prev[3];
                    xf(c.world, c.radius, yy, 0, prev);
                    for (int k = 1; k <= 20; ++k) {
                        const float a = k * 2 * kPi / 20;
                        float cur[3];
                        xf(c.world, c.radius * std::cos(a), yy, c.radius * std::sin(a), cur);
                        line(prev, cur, color, t);
                        std::memcpy(prev, cur, 12);
                    }
                }
                for (float sx : {-1.0f, 1.0f}) { float a[3], b[3]; xf(c.world, sx * c.radius, -hl, 0, a); xf(c.world, sx * c.radius, hl, 0, b); line(a, b, color, t); }
            } else if (c.kind == WorldCollider::Mesh) {
                // Each face as Frame Home takes it (WorldRuntime): a floor surface stands you on faces over ~60 deg
                // up, a wall blocks with faces under ~45, Floor + walls does both by slope; triggers are wireframes.
                const size_t nv = c.positions.size() / 3, tris = c.indices.size() / 3;
                const size_t step = sel || ofSel ? std::max<size_t>(1, tris / 30000 + 1) : budgetStep;
                const bool hot = sel || ofSel;
                const bool edges = tris / step < 4000;   // a dense mesh's edges would paint it solid
                for (size_t q = 0; q < tris; q += step) {
                    const u32 ia = c.indices[q * 3], ib = c.indices[q * 3 + 1], ic = c.indices[q * 3 + 2];
                    if (ia >= nv || ib >= nv || ic >= nv) continue;
                    float a[3], b[3], d[3];
                    xf(c.world, c.positions[ia * 3], c.positions[ia * 3 + 1], c.positions[ia * 3 + 2], a);
                    xf(c.world, c.positions[ib * 3], c.positions[ib * 3 + 1], c.positions[ib * 3 + 2], b);
                    xf(c.world, c.positions[ic * 3], c.positions[ic * 3 + 1], c.positions[ic * 3 + 2], d);
                    if (c.role == WorldCollider::Trigger) { line(a, b, color, 1.0f); line(b, d, color, 1.0f); line(d, a, color, 1.0f); continue; }
                    const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {d[0] - a[0], d[1] - a[1], d[2] - a[2]};
                    const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                    const float L = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    if (L < 1e-9f) continue;
                    const float up = std::fabs(n[1]) / L;
                    const bool obj = c.role == WorldCollider::Object;   // a collider: all of it stops you
                    const bool drawn = c.role == WorldCollider::Floor || c.role == WorldCollider::Walkable || c.role == WorldCollider::Navmesh;
                    const bool isFloor = !obj && (drawn ? up > 0.5f : c.role == WorldCollider::Solid && up > 0.7f);
                    const bool isWall = obj || (!isFloor && !drawn && up < 0.7f);
                    if (!isFloor && !isWall) continue;
                    ImVec2 pa, pb, pc;
                    if (!project(a, pa) || !project(b, pb) || !project(d, pc)) continue;
                    const uint32_t tint = obj ? kRoleColors[WorldCollider::Object] : c.role == WorldCollider::Navmesh ? kRoleColors[WorldCollider::Navmesh] : isFloor ? kFloorTint : kWallTint;
                    if (c.role != WorldCollider::Navmesh || hot) dl->AddTriangleFilled(pa, pb, pc, col(tint, hot ? (isFloor ? 0.55f : 0.32f) : isFloor ? 0.22f : 0.13f));
                    if (edges || sel) dl->AddTriangle(pa, pb, pc, col(sel ? 0xffffff : tint, hot ? 0.85f : isFloor ? 0.5f : 0.22f), 1.0f);
                }
                if (ofSel) legendFloor = 0;
                ImVec2 cp;   // the pivot: click it to select
                if (c.mesh.empty() && project(&c.world[12], cp)) {
                    const float r = (sel ? 6.0f : 4.5f) * scale;
                    dl->AddQuadFilled(ImVec2(cp.x, cp.y - r), ImVec2(cp.x + r, cp.y), ImVec2(cp.x, cp.y + r), ImVec2(cp.x - r, cp.y), col(sel ? 0xffffff : rc));
                }
            }
        }
        if (legendFloor < 0 && walkGuideOn && walkShown) {   // the walkable area's colours, above the timeline
            char a[64];
            std::snprintf(a, sizeof a, "Navmesh  %.0f m²", walkReport.walkArea);
            const char* items[4] = {a, "Bridged seam", "Edge", "Step / ledge up"};
            const uint32_t cols[4] = {0x2ec756, 0x1a8cff, 0xff7314, kShowColors[kShowSteps]};
            const size_t shown = showCat[kShowSteps] && showCat[kShowWalkArea] ? 4 : 3;
            const float lh = ImGui::GetTextLineHeight(), sw = lh * 0.7f, gap = 8 * scale;
            float wsum = 0;
            for (size_t k = 0; k < shown; ++k) wsum += ImGui::CalcTextSize(items[k]).x + sw + gap * 2;
            const ImVec2 p0(viewPos.x + 10 * scale, viewPos.y + viewSize.y - 34 * scale - lh - 22 * scale);
            dl->AddRectFilled(p0, ImVec2(p0.x + wsum + 10 * scale, p0.y + lh + 12 * scale), col(kBar, 0.9f), 6 * scale);
            float x = p0.x + 8 * scale;
            const float y = p0.y + 6 * scale;
            for (size_t k = 0; k < shown; ++k) {
                dl->AddRectFilled(ImVec2(x, y + lh * 0.15f), ImVec2(x + sw, y + lh * 0.85f), col(cols[k]), 2 * scale);
                x += sw + gap * 0.6f;
                dl->AddText(ImVec2(x, y), col(kText), items[k]);
                x += ImGui::CalcTextSize(items[k]).x + gap * 1.4f;
            }
        }
        if (legendFloor >= 0) {   // what the tint means, above the timeline
            surfaceAreas(static_cast<size_t>(selected), legendFloor, legendWall);
            char ft[64], wt[64];
            std::snprintf(ft, sizeof ft, "Floor  %.1f m\u00b2", legendFloor);
            std::snprintf(wt, sizeof wt, "Wall  %.1f m\u00b2", legendWall);
            const float lh = ImGui::GetTextLineHeight(), sw = lh * 0.7f, gap = 8 * scale;
            const char* head = kSurfNames[surfaceMode(objects[selected])];
            const float wHead = ImGui::CalcTextSize(head).x, wf = ImGui::CalcTextSize(ft).x, ww = ImGui::CalcTextSize(wt).x;
            const ImVec2 p0(viewPos.x + 10 * scale, viewPos.y + viewSize.y - 34 * scale - lh - 22 * scale);
            const ImVec2 p1(p0.x + wHead + wf + ww + 2 * sw + 6 * gap + 10 * scale, p0.y + lh + 12 * scale);
            dl->AddRectFilled(p0, p1, col(kBar, 0.9f), 6 * scale);
            float x = p0.x + 8 * scale;
            const float y = p0.y + 6 * scale;
            dl->AddText(ImVec2(x, y), col(kText), head);
            x += wHead + 2 * gap;
            for (int k = 0; k < 2; ++k) {
                dl->AddRectFilled(ImVec2(x, y + lh * 0.15f), ImVec2(x + sw, y + lh * 0.85f), col(k ? kWallTint : kFloorTint), 2 * scale);
                x += sw + gap * 0.6f;
                dl->AddText(ImVec2(x, y), col(kText), k ? wt : ft);
                x += (k ? ww : wf) + gap * 1.4f;
            }
        }
        // Gravity zones: the region, and arrows showing which way is down.
        for (size_t i = 0; i < w.gravity.size(); ++i) {
            if (!worldShown(kGravity, static_cast<int>(i))) continue;
            const WorldGravity& g = w.gravity[i];
            const bool sel = wKind == kGravity && wIndex == static_cast<int>(i);
            const ImU32 color = col(sel ? 0xffffff : kShowColors[kShowGravity], sel ? 1.0f : 0.75f);
            const float t = sel ? th * 2 : th;
            auto arrow = [&](const float* from, const float* to) {
                line(from, to, color, t);
                const float d[3] = {to[0] - from[0], to[1] - from[1], to[2] - from[2]};
                const float L = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                if (L < 1e-4f) return;
                float sd[3] = {-d[2], 0, d[0]};                 // a side direction for the head
                const float sl = std::sqrt(sd[0] * sd[0] + sd[2] * sd[2]);
                if (sl < 1e-4f) { sd[0] = 1; sd[2] = 0; } else { sd[0] /= sl; sd[2] /= sl; }
                for (float sgn : {-1.0f, 1.0f}) {
                    const float h[3] = {to[0] - d[0] / L * L * 0.2f + sd[0] * L * 0.1f * sgn, to[1] - d[1] / L * L * 0.2f, to[2] - d[2] / L * L * 0.2f + sd[2] * L * 0.1f * sgn};
                    line(to, h, color, t);
                }
            };
            if (g.kind == WorldGravity::Planet) {
                const float* c = &g.world[12];
                for (int axis = 0; axis < 3; ++axis) {   // three great circles of the pull radius
                    float prev[3];
                    for (int k = 0; k <= 48; ++k) {
                        const float a = k * 2 * kPi / 48, cs = std::cos(a) * g.radius, sn = std::sin(a) * g.radius;
                        const float p[3] = {c[0] + (axis == 0 ? 0 : cs), c[1] + (axis == 1 ? 0 : axis == 0 ? cs : sn), c[2] + (axis == 2 ? 0 : sn)};
                        if (k) line(prev, p, col(sel ? 0xffffff : kShowColors[kShowGravity], sel ? 0.8f : 0.35f), 1.0f);
                        std::memcpy(prev, p, 12);
                    }
                }
                for (int k = 0; k < 6; ++k) {             // arrows pointing in at the centre
                    const float d[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
                    const float from[3] = {c[0] + d[k][0] * g.radius, c[1] + d[k][1] * g.radius, c[2] + d[k][2] * g.radius};
                    const float to[3] = {c[0] + d[k][0] * g.radius * 0.7f, c[1] + d[k][1] * g.radius * 0.7f, c[2] + d[k][2] * g.radius * 0.7f};
                    arrow(from, to);
                }
            } else {
                float v[8][3];
                for (int k = 0; k < 8; ++k) xf(g.world, (k & 1 ? 1 : -1) * g.half[0], (k & 2 ? 1 : -1) * g.half[1], (k & 4 ? 1 : -1) * g.half[2], v[k]);
                static const int e[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
                for (auto& ed : e) line(v[ed[0]], v[ed[1]], color, t);
                if (g.kind == WorldGravity::Direction) {   // down: the frame's -Y
                    const float hs = std::min({g.half[0], g.half[1], g.half[2]}) * 0.8f;
                    float from[3], to[3];
                    xf(g.world, 0, hs, 0, from);
                    xf(g.world, 0, -hs, 0, to);
                    arrow(from, to);
                }
            }
            ImVec2 sp;
            if (project(&g.world[12], sp)) {
                const float r = (sel ? 6.0f : 4.5f) * scale;
                dl->AddQuadFilled(ImVec2(sp.x, sp.y - r), ImVec2(sp.x + r, sp.y), ImVec2(sp.x, sp.y + r), ImVec2(sp.x - r, sp.y), color);
                dl->AddText(ImVec2(sp.x + 8 * scale, sp.y - 8 * scale), color, (g.name.empty() ? std::string(kGravityNames[std::clamp(g.kind, 0, 2)]) : g.name).c_str());
            }
        }
        // App spots: the window's rectangle on its surface, a see-through dark grey with a grey edge (as the headset shows
        // them); a snap zone with a second, inner edge.
        for (size_t i = 0; i < appSpots.size(); ++i) {
            if (!worldShown(kAppSpot, static_cast<int>(i))) continue;
            const AppSpot& a = appSpots[i];
            const bool sel = wKind == kAppSpot && wIndex == static_cast<int>(i);
            const ImU32 color = col(sel ? 0xffffff : kShowColors[kShowAppSpots], sel ? 1.0f : 0.8f);
            const float t = sel ? th * 2 : th;
            auto corner = [&](float u, float v, float* out) {
                for (int k = 0; k < 3; ++k) out[k] = a.world[12 + k] + a.world[k] * u + a.world[4 + k] * v;
            };
            const float hw = a.size[0] * 0.5f, hh = a.size[1] * 0.5f;
            float c[4][3];
            corner(-hw, -hh, c[0]); corner(hw, -hh, c[1]); corner(hw, hh, c[2]); corner(-hw, hh, c[3]);
            ImVec2 sp[4];
            bool all = true;
            for (int k = 0; k < 4; ++k) all &= project(c[k], sp[k]);
            if (all) dl->AddQuadFilled(sp[0], sp[1], sp[2], sp[3], col(0x26262a, sel ? 0.55f : 0.45f));
            for (int k = 0; k < 4; ++k) line(c[k], c[(k + 1) % 4], color, t);
            if (a.snap) {
                const float in = std::min(hw, hh) * 0.12f;
                float d[4][3];
                corner(-hw + in, -hh + in, d[0]); corner(hw - in, -hh + in, d[1]); corner(hw - in, hh - in, d[2]); corner(-hw + in, hh - in, d[3]);
                for (int k = 0; k < 4; ++k) line(d[k], d[(k + 1) % 4], color, th);
            }
            {   // which way is up on it: a short tick from the top edge's middle
                float top[3], tip[3];
                corner(0, hh, top);
                corner(0, hh + std::min(hw, hh) * 0.15f, tip);
                line(top, tip, color, t);
            }
            ImVec2 lp;
            if (project(&a.world[12], lp)) {
                const std::string n = a.name.empty() ? "App spot" : a.name;
                const ImVec2 ts = ImGui::CalcTextSize(n.c_str());
                dl->AddText(ImVec2(lp.x - ts.x * 0.5f, lp.y - ts.y * 0.5f), color, n.c_str());
            }
        }
        dl->PopClipRect();
    }

    // The world item under a click: points and shape centres within a few pixels.
    // The world item under a viewport pixel: a wall or surface box anywhere on it (a placed mesh on its triangles),
    // a spawn, seat or hotspot within a finger's width of its marker (seats: the chair drawn),
    // a gravity zone at its centre. Markers win over a box they're in front of. hit: the point grabbed (dragging keeps
    // it under the mouse).
    bool worldUnder(float mx, float my, const float* viewProj, int& kind, int& index, float hit[3]) {
        if (!scene || !showWorld) return false;
        const HomeWorld& w = scene->world;
        float o[3], d[3];
        mouseRay(mx, my, o, d);
        const float dl = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        for (float& v : d) v /= dl;
        // shapes: the nearest along the ray
        float bestT = 1e30f;
        int vk = -1, vi = -1;
        auto boxHit = [&](const float* world, const float* half, float& t) {   // ray against a box in its frame
            float inv[16], lo[3], ld[3];
            if (!invert(world, inv)) return false;
            point(inv, o, lo);
            direction(inv, d, ld);
            float t0 = 0, t1 = 1e30f;
            for (int k = 0; k < 3; ++k) {
                if (std::fabs(ld[k]) < 1e-9f) { if (std::fabs(lo[k]) > half[k]) return false; continue; }
                float a = (-half[k] - lo[k]) / ld[k], b = (half[k] - lo[k]) / ld[k];
                if (a > b) std::swap(a, b);
                t0 = std::max(t0, a); t1 = std::min(t1, b);
                if (t0 > t1) return false;
            }
            if (t0 <= 0) return false;                                 // inside it (a room-sized volume): not a click on it
            t = t0;
            return true;
        };
        for (size_t i = 0; i < w.colliders.size(); ++i) {
            const WorldCollider& c = w.colliders[i];
            if (!c.mesh.empty() || !worldShown(kCollider, static_cast<int>(i))) continue;   // (object surfaces: click the object)
            // anywhere on it: boxes and what you placed; the home's triggers and big collision meshes by their centre
            if (c.role == WorldCollider::Trigger || (c.kind == WorldCollider::Mesh && !c.placed)) continue;
            float t = 1e30f;
            bool ok = false;
            if (c.kind == WorldCollider::Box) ok = boxHit(c.world, c.half, t);
            else if (c.kind == WorldCollider::Sphere || c.kind == WorldCollider::Capsule) {
                const float h[3] = {c.radius, c.radius + (c.kind == WorldCollider::Capsule ? c.length * 0.5f : 0.0f), c.radius};
                ok = boxHit(c.world, h, t);
            } else if (c.kind == WorldCollider::Mesh && c.indices.size() <= 60000) {
                const std::vector<float> tris = colliderTriangles(c);
                for (size_t k = 0; k + 8 < tris.size(); k += 9) {
                    const float* A = &tris[k]; const float* B = &tris[k + 3]; const float* C = &tris[k + 6];
                    const float e1[3] = {B[0] - A[0], B[1] - A[1], B[2] - A[2]}, e2[3] = {C[0] - A[0], C[1] - A[1], C[2] - A[2]};
                    const float pv[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
                    const float det = e1[0] * pv[0] + e1[1] * pv[1] + e1[2] * pv[2];
                    if (std::fabs(det) < 1e-12f) continue;
                    const float id = 1 / det, tv[3] = {o[0] - A[0], o[1] - A[1], o[2] - A[2]};
                    const float u = (tv[0] * pv[0] + tv[1] * pv[1] + tv[2] * pv[2]) * id;
                    if (u < 0 || u > 1) continue;
                    const float qv[3] = {tv[1] * e1[2] - tv[2] * e1[1], tv[2] * e1[0] - tv[0] * e1[2], tv[0] * e1[1] - tv[1] * e1[0]};
                    const float v = (d[0] * qv[0] + d[1] * qv[1] + d[2] * qv[2]) * id;
                    if (v < 0 || u + v > 1) continue;
                    const float tt = (e2[0] * qv[0] + e2[1] * qv[1] + e2[2] * qv[2]) * id;
                    if (tt > 0 && tt < t) { t = tt; ok = true; }
                }
            }
            if (ok && t < bestT) { bestT = t; vk = kCollider; vi = static_cast<int>(i); }
        }
        for (size_t i = 0; i < appSpots.size(); ++i) {   // app spots: a ray onto the rectangle
            if (!worldShown(kAppSpot, static_cast<int>(i))) continue;
            const AppSpot& a = appSpots[i];
            const float* n = &a.world[8];
            const float dn = d[0] * n[0] + d[1] * n[1] + d[2] * n[2];
            if (std::fabs(dn) < 1e-6f) continue;
            const float t = ((a.world[12] - o[0]) * n[0] + (a.world[13] - o[1]) * n[1] + (a.world[14] - o[2]) * n[2]) / dn;
            if (t <= 0 || t >= bestT) continue;
            const float hit[3] = {o[0] + d[0] * t - a.world[12], o[1] + d[1] * t - a.world[13], o[2] + d[2] * t - a.world[14]};
            const float u = hit[0] * a.world[0] + hit[1] * a.world[1] + hit[2] * a.world[2], v = hit[0] * a.world[4] + hit[1] * a.world[5] + hit[2] * a.world[6];
            if (std::fabs(u) <= a.size[0] * 0.5f && std::fabs(v) <= a.size[1] * 0.5f) { bestT = t; vk = kAppSpot; vi = static_cast<int>(i); }
        }
        // markers: the nearest on screen within reach, unless a shape is well in front of it
        float bestPx = 20 * scale, depth = 0;
        int pk = -1, pi = -1;
        auto marker = [&](int k, int i, const float* p, float reach) {
            float c[4];
            for (int j = 0; j < 4; ++j) c[j] = viewProj[j] * p[0] + viewProj[4 + j] * p[1] + viewProj[8 + j] * p[2] + viewProj[12 + j];
            if (c[3] < kNear) return;
            const float sx = viewPos.x + (c[0] / c[3] * 0.5f + 0.5f) * viewSize.x, sy = viewPos.y + (0.5f - c[1] / c[3] * 0.5f) * viewSize.y;
            const float dd = std::hypot(sx - mx, sy - my);
            if (dd < bestPx && dd < reach) { bestPx = dd; pk = k; pi = i; depth = (p[0] - o[0]) * d[0] + (p[1] - o[1]) * d[1] + (p[2] - o[2]) * d[2]; }
        };
        auto pointsOf = [&](const std::vector<WorldPoint>& v, int k, float r) {
            for (size_t i = 0; i < v.size(); ++i) {
                if (!worldShown(k, static_cast<int>(i))) continue;
                const WorldPoint& q = v[i];
                marker(k, static_cast<int>(i), q.pos, 20 * scale);
                const float fx = -std::sin(q.yaw), fz = -std::cos(q.yaw);
                const float tip[3] = {q.pos[0] + fx * r * 1.8f, q.pos[1], q.pos[2] + fz * r * 1.8f};
                marker(k, static_cast<int>(i), tip, 14 * scale);
                if (k == kSeat) {                                       // the chair's back
                    const float back[3] = {q.pos[0] - fx * 0.25f, q.pos[1] + 0.3f, q.pos[2] - fz * 0.25f};
                    marker(k, static_cast<int>(i), back, 16 * scale);
                }
            }
        };
        pointsOf(w.spawns, kSpawn, 0.3f);
        pointsOf(w.seats, kSeat, 0.25f);
        pointsOf(w.hotspots, kHotspot, 0.4f);
        for (size_t i = 0; i < w.gravity.size(); ++i) if (worldShown(kGravity, static_cast<int>(i))) marker(kGravity, static_cast<int>(i), &w.gravity[i].world[12], 14 * scale);
        for (size_t i = 0; i < w.colliders.size(); ++i) {              // the rest by their centre
            const WorldCollider& c = w.colliders[i];
            if (c.mesh.empty() && worldShown(kCollider, static_cast<int>(i)) && (c.role == WorldCollider::Trigger || (c.kind == WorldCollider::Mesh && !c.placed)))
                marker(kCollider, static_cast<int>(i), &c.world[12], 14 * scale);
        }
        if (pk >= 0 && (vk < 0 || depth <= bestT + 0.5f)) {
            kind = pk; index = pi;
            float m[16];
            if (worldMatrix(pk, pi, m)) { hit[0] = m[12]; hit[1] = m[13]; hit[2] = m[14]; }
            return true;
        }
        if (vk < 0) return false;
        kind = vk; index = vi;
        for (int k = 0; k < 3; ++k) hit[k] = o[k] + d[k] * bestT;
        return true;
    }
    bool pickWorld(float mx, float my, const float* viewProj) {
        int k, i;
        float hit[3];
        if (!worldUnder(mx, my, viewProj, k, i, hit)) return false;
        wKind = k; wIndex = i; selected = -1;
        return true;
    }
    int hoverKind = -1, hoverIndex = -1;    // the world item under the mouse (highlighted: click or drag it)

    void viewport(float width, float height) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("viewport", ImVec2(width, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();
        viewPos = ImGui::GetCursorScreenPos();
        viewSize = ImGui::GetContentRegionAvail();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImGuiIO& io = ImGui::GetIO();

        // ImGuizmo only grabs when no ImGui item is hovered, and this full-viewport button always is: while the
        // mouse is over the gizmo (as of last frame) the button steps aside so the gizmo can be dragged.
        const ImVec2 end(viewPos.x + viewSize.x, viewPos.y + viewSize.y);
        bool overView;
        if (gizmoHot) {
            ImGui::Dummy(ImVec2(std::max(1.0f, viewSize.x), std::max(1.0f, viewSize.y)));
            overView = ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(viewPos, end);
        } else {
            ImGui::SetNextItemAllowOverlap();
            ImGui::InvisibleButton("##view", ImVec2(std::max(1.0f, viewSize.x), std::max(1.0f, viewSize.y)),
                                   ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
            overView = ImGui::IsItemHovered();
        }
        const float tlH = 0;                            // (the timeline has its own row under the view)
        const bool overTimeline = scene && io.MousePos.y >= viewPos.y + viewSize.y - tlH && io.MousePos.y <= viewPos.y + viewSize.y &&
                                  io.MousePos.x >= viewPos.x && io.MousePos.x <= viewPos.x + viewSize.x;
        const bool hovered = overView && !overTimeline;
        dl->AddRectFilled(viewPos, end, col(kViewBg));
        if (rendered && viewTex) { dl->AddImage((ImTextureID)viewTex, viewPos, end); viewDrawn = true; }   // (a pointer on 64-bit Vulkan, an integer on 32-bit: as ImGui's backend casts it)
        if (walking && scene) {                         // walk mode: the walker's view, nothing of the editor over it
            renderer.setSelection(-1);
            walkStep(hovered);
            drawPictureFrame(dl);
            if (!framingPicture) drawWalkHint(dl);
            if (!viewMaximized) roundAreaBottom(4 | 8);
            ImGui::EndChild();
            return;
        }
        if (walking) stopWalking();                     // (the home went)

        const float ty = std::tan(kFovY * 0.5f), tx = ty * std::max(1.0f, viewSize.x) / std::max(1.0f, viewSize.y);
        float pose[16], view[16], proj[16], viewProj[16];
        cam.pose(pose);
        invert(pose, view);
        glProjection(tx, ty, proj);
        mul(proj, view, viewProj);

        // Gizmo (not while the camera is being dragged or Alt is held: Alt + drag orbits)
        bool overGizmo = false, gizmoShown = false;
        const bool gizmoAllowed = !io.KeyAlt && drag < 0;
        float worldM[16];
        keepWorldSelection();
        keepMeshEdit();
        if (navDrawing && (drawing() || walking)) stopNavDraw();
        if (scene && navDrawing) {   // Draw Navmesh: clicks are its corners; Alt+drag still orbits
            navDrawFrame(dl, viewProj, hovered);
            gizmoShown = true;
            overGizmo = hovered;
        } else if (scene && meshEdit.active()) {   // edit mode: the corners are what's picked and moved; Alt+drag still orbits
            MeshEditor::View mv;
            mv.view = view; mv.proj = proj; mv.viewProj = viewProj; mv.pos = viewPos; mv.size = viewSize; mv.nearW = kNear; mv.scale = scale;
            const int op = tool == Tool::Rotate ? ImGuizmo::ROTATE : tool == Tool::Scale ? ImGuizmo::SCALE : ImGuizmo::TRANSLATE;
            bool over = false;
            ImGuizmo::SetGizmoSizeClipSpace(0.14f);
            if (meshEdit.frame(scene->world.colliders[meshEdit.collider()], dl, mv, hovered, gizmoAllowed, op, io.KeyCtrl, [this] { pushWorldUndo(); }, over))
                meshEdited();
            gizmoShown = true;
            overGizmo = hovered;   // (nothing else picks in the view meanwhile)
            drawMeshEditHint(dl);
        } else if (scene && wKind >= 0 && wIndex >= 0 && wIndex < worldCount(wKind) && worldShown(wKind, wIndex) && !drawing() && worldMatrix(wKind, wIndex, worldM)) {
            float wasM[16];
            std::memcpy(wasM, worldM, sizeof wasM);
            ImGuizmo::SetOrthographic(false);
            ImGuizmo::SetGizmoSizeClipSpace(0.14f);      // a bit bigger than ImGuizmo's default: easier to grab
            ImGuizmo::SetDrawlist(dl);
            ImGuizmo::SetRect(viewPos.x, viewPos.y, viewSize.x, viewSize.y);
            const bool point = wKind == kSpawn || wKind == kSeat || wKind == kHotspot;
            ImGuizmo::OPERATION op = tool == Tool::Move ? ImGuizmo::TRANSLATE : tool == Tool::Rotate ? (point ? ImGuizmo::ROTATE_Y : ImGuizmo::ROTATE) : ImGuizmo::SCALE;
            if (point && op == ImGuizmo::SCALE) op = ImGuizmo::TRANSLATE;
            const bool snap = io.KeyCtrl;
            const float snapValues[3] = {tool == Tool::Rotate ? 15.0f : 0.25f, tool == Tool::Rotate ? 15.0f : 0.25f, tool == Tool::Rotate ? 15.0f : 0.25f};
            ImGuizmo::Enable(gizmoAllowed || ImGuizmo::IsUsing());
            gizmoShown = true;
            const bool changed = ImGuizmo::Manipulate(view, proj, op, localSpace ? ImGuizmo::LOCAL : ImGuizmo::WORLD, worldM, nullptr, snap ? snapValues : nullptr);
            const bool using_ = ImGuizmo::IsUsing();
            if (using_ && !gizmoWasUsing) { pushWorldUndo(); dragBase = scene->world; dragSpots = appSpots; }   // one undo step per drag, taken before it moves
            if (changed && finiteMatrix(worldM)) {
                setWorldMatrix(wKind, wIndex, worldM);
                moveAlsoSelected(wasM, worldM);   // (the others selected with it move as it does)
            }
            if (!using_ && gizmoWasUsing && wKind == kCollider) {   // let go: overlapping placed surfaces become one (same undo step)
                const int was = static_cast<int>(scene->world.colliders.size());
                wIndex = combineTouching(wIndex);
                if (static_cast<int>(scene->world.colliders.size()) != was) worldReplaced();
            }
            gizmoWasUsing = using_;
            overGizmo = ImGuizmo::IsOver() || using_;
        } else if (scene && selected >= 0 && objectShown(objects[selected]) && tool != Tool::DrawFloor) {
            ImGuizmo::SetOrthographic(false);
            ImGuizmo::SetGizmoSizeClipSpace(0.14f);      // a bit bigger than ImGuizmo's default: easier to grab
            ImGuizmo::SetDrawlist(dl);
            ImGuizmo::SetRect(viewPos.x, viewPos.y, viewSize.x, viewSize.y);
            const ImGuizmo::OPERATION op = tool == Tool::Move ? ImGuizmo::TRANSLATE : tool == Tool::Rotate ? ImGuizmo::ROTATE : ImGuizmo::SCALE;
            Object& o = objects[selected];
            float before[16];
            std::memcpy(before, o.pivot, 64);
            const bool snap = io.KeyCtrl;
            const float snapValues[3] = {tool == Tool::Rotate ? 15.0f : tool == Tool::Scale ? 0.1f : 0.25f,
                                         tool == Tool::Rotate ? 15.0f : tool == Tool::Scale ? 0.1f : 0.25f,
                                         tool == Tool::Rotate ? 15.0f : tool == Tool::Scale ? 0.1f : 0.25f};
            ImGuizmo::Enable(gizmoAllowed || ImGuizmo::IsUsing());
            gizmoShown = true;
            if (ImGuizmo::Manipulate(view, proj, op, localSpace ? ImGuizmo::LOCAL : ImGuizmo::WORLD, o.pivot, nullptr, snap ? snapValues : nullptr)) {
                if (finiteMatrix(o.pivot)) apply(o); else std::memcpy(o.pivot, before, 64);
            }
            const bool using_ = ImGuizmo::IsUsing();
            if (using_ && !gizmoWasUsing) pushUndo(selected, before);     // one undo step per drag
            if (!using_ && gizmoWasUsing) transformDone(static_cast<size_t>(selected));
            gizmoWasUsing = using_;
            overGizmo = ImGuizmo::IsOver() || using_;
        } else if (scene && splatSel >= 0 && splatShown(static_cast<size_t>(splatSel)) && tool != Tool::DrawFloor) {
            splatGizmo(dl, view, proj, gizmoAllowed, gizmoShown, overGizmo);
        }
        if (!gizmoShown && gizmoWasUsing) {   // the selection went away mid-drag: end the drag, don't carry it over
            ImGuizmo::Enable(false);
            ImGuizmo::Enable(true);
            gizmoWasUsing = false;
        }
        gizmoHot = overGizmo;
        // The highlight is drawn by the renderer on the GPU (built once per selection; the old per-frame CPU
        // wireframe made the whole app lag on big meshes like the floor).
        {
            const bool show = selected >= 0 && objectShown(objects[selected]) && !framingPicture;
            renderer.setSelection(show ? static_cast<int>(objects[selected].mesh) : -1);
        }
        if (scene && !framingPicture) drawWorld(dl, viewProj);
        drawPictureFrame(dl);
        if (scene && splatSel >= 0) drawSplatBox(dl, static_cast<size_t>(splatSel));
        const bool navGizmo = scene && drawAxes(dl, view);   // the navigation gizmo took the mouse: don't also orbit the view
        if (scene && isolating) {   // say why everything else vanished, and how to get it back
            const char* msg = "Showing only the selection  \u00b7  I or Esc shows everything";
            const ImVec2 ts = ImGui::CalcTextSize(msg);
            const ImVec2 a(viewPos.x + (viewSize.x - ts.x) * 0.5f - 10 * scale, viewPos.y + 46 * scale);
            dl->AddRectFilled(a, ImVec2(a.x + ts.x + 20 * scale, a.y + ts.y + 10 * scale), col(0x1d2330, 0.92f), 6 * scale);
            dl->AddText(ImVec2(a.x + 10 * scale, a.y + 5 * scale), col(0x8fb4ff), msg);
        }

        // Camera navigation
        const ImVec2 md = io.MouseDelta;
        if (hovered && drag < 0 && !navGizmo) {
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) drag = 2;
            else if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) drag = 1;
            else if (io.KeyAlt && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) drag = 0;
        }
        if (drag >= 0 && !ImGui::IsMouseDown(drag == 2 ? ImGuiMouseButton_Middle : drag == 1 ? ImGuiMouseButton_Right : ImGuiMouseButton_Left)) drag = -1;
        flying = drag == 1;
        float fwd[3], right[3] = {pose[0], pose[1], pose[2]}, up[3] = {pose[4], pose[5], pose[6]};
        cam.forward(fwd);
        if (drag == 2 && io.KeyShift) {                 // pan
            const float k = cam.dist * 2 * ty / std::max(1.0f, viewSize.y);
            for (int i = 0; i < 3; ++i) cam.pivot[i] += (-md.x * right[i] + md.y * up[i]) * k;
        } else if (drag == 2 && io.KeyCtrl) {           // zoom
            cam.dist = std::clamp(cam.dist * std::pow(1.01f, md.y), 0.05f, 5000.0f);
        } else if (drag == 2 || drag == 0) {            // orbit
            cam.yaw -= md.x * 0.006f;
            cam.pitch = std::clamp(cam.pitch - md.y * 0.006f, -1.55f, 1.55f);
        } else if (drag == 1) {                         // fly: look + WASD
            float e[3];
            cam.eye(e);
            cam.yaw -= md.x * 0.004f;
            cam.pitch = std::clamp(cam.pitch - md.y * 0.004f, -1.55f, 1.55f);
            cam.forward(fwd);
            const float sy = std::sin(cam.yaw), cy = std::cos(cam.yaw);
            float r2[3] = {cy, 0, -sy};
            float move[3] = {0, 0, 0};
            auto add = [&](const float* v, float s) { for (int i = 0; i < 3; ++i) move[i] += v[i] * s; };
            if (ImGui::IsKeyDown(ImGuiKey_W)) add(fwd, 1);
            if (ImGui::IsKeyDown(ImGuiKey_S)) add(fwd, -1);
            if (ImGui::IsKeyDown(ImGuiKey_D)) add(r2, 1);
            if (ImGui::IsKeyDown(ImGuiKey_A)) add(r2, -1);
            if (ImGui::IsKeyDown(ImGuiKey_E)) move[1] += 1;
            if (ImGui::IsKeyDown(ImGuiKey_Q)) move[1] -= 1;
            if (io.MouseWheel != 0) flySpeed = std::clamp(flySpeed * std::pow(1.2f, io.MouseWheel), 0.1f, 100.0f);
            const float sp = flySpeed * io.DeltaTime * (io.KeyShift ? 4.0f : 1.0f);
            for (int i = 0; i < 3; ++i) cam.pivot[i] = e[i] + move[i] * sp + fwd[i] * cam.dist;
        }
        if (hovered && drag != 1 && io.MouseWheel != 0)
            cam.dist = std::clamp(cam.dist * std::pow(0.85f, io.MouseWheel), 0.05f, 5000.0f);

        // A right click that didn't fly the camera (no drag, no WASD): the object menu for what's under the mouse.
        if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) { rArmed = true; rMoved = 0; }
        if (rArmed && ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
            rMoved += std::fabs(md.x) + std::fabs(md.y);
            for (ImGuiKey k : {ImGuiKey_W, ImGuiKey_A, ImGuiKey_S, ImGuiKey_D, ImGuiKey_Q, ImGuiKey_E}) if (ImGui::IsKeyDown(k)) rMoved += 100;
        }
        if (rArmed && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
            rArmed = false;
            if (rMoved < 5 * scale) {
                int wk = -1, wi = -1;
                float wh[3];
                if (scene && worldUnder(io.MousePos.x, io.MousePos.y, viewProj, wk, wi, wh)) {   // a world item's marker or shape
                    wKind = wk; wIndex = wi; selected = splatSel = -1;
                    ImGui::OpenPopup("##worldmenu");
                } else {
                    const int hit = pick(io.MousePos.x, io.MousePos.y);
                    if (hit >= 0) { selected = menuObject = hit; wKind = wIndex = -1; ImGui::OpenPopup("##objmenu"); }
                    else if (scene) ImGui::OpenPopup("##viewmenu");                                  // nothing there: paste
                }
            }
        }
        objMenuOpen = false;
        if (ImGui::BeginPopup("##objmenu")) {
            objMenuOpen = true;
            if (menuObject >= 0 && menuObject < static_cast<int>(objects.size())) objectMenu(static_cast<size_t>(menuObject));
            ImGui::EndPopup();
        }
        if (ImGui::BeginPopup("##worldmenu")) {
            objMenuOpen = true;
            worldItemMenu();
            ImGui::EndPopup();
        }
        if (ImGui::BeginPopup("##viewmenu")) {
            objMenuOpen = true;
            clipItems();
            ImGui::EndPopup();
        }

        // What's under the mouse: highlighted, with a hand to say it can be clicked or dragged.
        hoverKind = hoverIndex = -1;
        if (hovered && itemDrag == kDragNone && !overGizmo && tool != Tool::DrawFloor && drag < 0 && scene) {
            float hh[3];
            int k, i;
            if (worldUnder(io.MousePos.x, io.MousePos.y, viewProj, k, i, hh)) { hoverKind = k; hoverIndex = i; ImGui::SetMouseCursor(ImGuiMouseCursor_Hand); }
            else if (wKind == kSeat) {                                  // the selected seat's stand-up ring
                const WorldPoint* st = worldPoint(kSeat, wIndex);
                float ex[3];
                ImVec2 hs;
                if (st) { seatExitWorld(*st, ex); if (screenOf(ex, hs) && std::hypot(hs.x - io.MousePos.x, hs.y - io.MousePos.y) < 14 * scale) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand); }
            }
        }
        if (itemDrag != kDragNone && dragMoved) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        // Dragging an item: pressed on it, then moved more than a few pixels (a click alone selects, below).
        if (hovered && !io.KeyAlt && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !overGizmo && !navGizmo && tool != Tool::DrawFloor && scene) {
            itemDrag = kDragNone;
            dragMoved = false;
            dragFrom = io.MousePos;
            ImVec2 hs;
            float ex[3];
            const WorldPoint* seat = wKind == kSeat ? worldPoint(kSeat, wIndex) : nullptr;
            if (seat) seatExitWorld(*seat, ex);
            if (seat && screenOf(ex, hs) && std::hypot(hs.x - io.MousePos.x, hs.y - io.MousePos.y) < 12 * scale) {
                itemDrag = kDragExit; dragIndex = wIndex; dragY = ex[1];
            } else {
                int k, i;
                float grab[3];
                // Only what's already selected moves: a first click selects (below), so picking something can't
                // shove it, or a big mesh behind it, by a few pixels.
                if (worldUnder(io.MousePos.x, io.MousePos.y, viewProj, k, i, grab)) {   // (the click below selects; this arms a drag)
                    float m[16];
                    if (k == wKind && i == wIndex && worldMatrix(k, i, m)) {   // the point grabbed stays under the mouse
                        itemDrag = kDragWorld; dragKindW = k; dragIndex = i; dragY = grab[1];
                        dragGrab[0] = m[12] - grab[0]; dragGrab[1] = m[14] - grab[2];
                    }
                } else {
                    long tri = -1;
                    float on[3];
                    const int o = pick(io.MousePos.x, io.MousePos.y);
                    if (o >= 0 && o == selected && wKind < 0 && pickOn(o, io.MousePos.x, io.MousePos.y, on, &tri)) {
                        itemDrag = kDragObject; dragIndex = o; dragY = on[1];
                        dragGrab[0] = objects[o].pivot[12] - on[0]; dragGrab[1] = objects[o].pivot[14] - on[2];
                    }
                }
            }
        }
        if (itemDrag != kDragNone && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (!dragMoved && std::hypot(io.MousePos.x - dragFrom.x, io.MousePos.y - dragFrom.y) > 8 * scale) {
                dragMoved = true;
                clickArmed = false;                                    // a drag, not a click
                if (itemDrag == kDragObject) { pushUndo(dragIndex); selected = dragIndex; wKind = wIndex = -1; }
                else { pushWorldUndo(); dragBase = scene->world; wKind = itemDrag == kDragExit ? kSeat : dragKindW; wIndex = dragIndex; selected = -1; }
            }
            float hit[3];
            if (dragMoved && mouseOnLevel(io.MousePos.x, io.MousePos.y, dragY, hit)) {
                if (itemDrag == kDragWorld && dragIndex < worldCount(dragKindW)) {
                    float m[16];
                    if (worldMatrix(dragKindW, dragIndex, m)) {
                        m[12] = hit[0] + dragGrab[0]; m[14] = hit[2] + dragGrab[1];
                        float f;                                       // spawns and hotspots stay on the floor (up and down steps)
                        if ((dragKindW == kSpawn || dragKindW == kHotspot) && walkShown && walkShown->floorAt(m[12], m[14], m[13], 0.5f, 1.0f, f)) m[13] = f;
                        setWorldMatrix(dragKindW, dragIndex, m);
                    }
                } else if (itemDrag == kDragExit && dragIndex < static_cast<int>(scene->world.seats.size())) {
                    WorldPoint& st = scene->world.seats[dragIndex];      // back into the seat's own frame (exit is seat-local)
                    const float c = std::cos(st.yaw), sn = std::sin(st.yaw), dx = hit[0] - st.pos[0], dz = hit[2] - st.pos[2];
                    st.exit[0] = c * dx - sn * dz;
                    st.exit[2] = sn * dx + c * dz;
                } else if (itemDrag == kDragObject && dragIndex < static_cast<int>(objects.size())) {
                    Object& ob = objects[dragIndex];
                    ob.pivot[12] = hit[0] + dragGrab[0]; ob.pivot[14] = hit[2] + dragGrab[1];
                    apply(ob);
                }
                dirty = worldEdited = true;
                updateTitle();
            }
        }
        if (itemDrag != kDragNone && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (dragMoved) {
                if (itemDrag == kDragObject) transformDone(static_cast<size_t>(dragIndex));
                else if (itemDrag == kDragWorld && dragKindW == kCollider) {
                    const int was = static_cast<int>(scene->world.colliders.size());
                    wIndex = combineTouching(dragIndex);
                    if (static_cast<int>(scene->world.colliders.size()) != was) worldReplaced();
                }
                walkPending = true;                                    // the area follows what moved
            }
            itemDrag = kDragNone;
        }
        // Draw Floor: drag over any surface to paint walkable floor on it (Shift: erase it), one undo step a stroke.
        brushShown = false;
        if (tool == Tool::DrawFloor && scene && hovered && !io.KeyAlt && drag < 0) {
            bool on = pickSurface(io.MousePos.x, io.MousePos.y, brushAt, true);
            // The floor brush paints where there's nothing too (a gap, water, open air), at the level it was painting at:
            // a stroke carries on at its own height off an edge (a surface a step or more off it is passed over), and
            // with nothing under the mouse it paints at the last height it touched.
            if (drawWhat == DrawWhat::Floor && brushLevelKnown) {
                const bool offLevel = painting && on && std::fabs(brushAt[1] - brushLevel) > 0.4f;
                if (!on || offLevel) on = pickLevel(io.MousePos.x, io.MousePos.y, brushLevel, brushAt);
            }
            if (on && drawWhat == DrawWhat::Floor) { brushLevel = brushAt[1]; brushLevelKnown = true; }
            if (drawWhat == DrawWhat::Wall && painting && !strokePath.empty())   // a wall's line: on its floor's level
                on = pickLevel(io.MousePos.x, io.MousePos.y, strokePath.front()[1], brushAt) || on;
            brushShown = on;
            const bool rectShape = drawWhat == DrawWhat::Floor && floorShape == FloorShape::Rect, polyShape = drawWhat == DrawWhat::Floor && floorShape == FloorShape::Polygon;
            if (rectShape && painting && !shapeCorners.empty())          // the rectangle's other corner, on the first one's level
                shapeEndSet = pickLevel(io.MousePos.x, io.MousePos.y, shapeCorners.front()[1], shapeEnd) || shapeEndSet;
            if (polyShape) {                                             // corners after the first: on its level
                if (!shapeCorners.empty()) { shapeEndSet = pickLevel(io.MousePos.x, io.MousePos.y, shapeCorners.front()[1], shapeEnd); brushShown = brushShown || shapeEndSet; }
                // (the first corner where the brush is; later ones on its level: a click above the horizon adds none)
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && (shapeCorners.empty() ? on : shapeEndSet)) {
                    bool closing = shapeCorners.size() >= 3 && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                    if (shapeCorners.size() >= 3) {                          // a click on the first corner closes it
                        const ImVec2 first = toScreen(shapeCorners.front().data(), viewProj);
                        closing = closing || std::hypot(io.MousePos.x - first.x, io.MousePos.y - first.y) < 12 * scale;
                    }
                    if (closing) closePolygon(io.KeyShift);
                    else if (shapeCorners.empty()) shapeCorners.push_back({brushAt[0], brushAt[1], brushAt[2]});
                    else shapeCorners.push_back({shapeEnd[0], shapeEnd[1], shapeEnd[2]});
                }
            }
            if (seatAiming()) {
                float at[3];
                if (pickLevel(io.MousePos.x, io.MousePos.y, strokePath.front()[1], at)) { std::copy_n(at, 3, seatAim); seatAimed = true; }
            }
            if (on && !polyShape && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                painting = true;
                if (rectShape) { shapeCorners.assign(1, {brushAt[0], brushAt[1], brushAt[2]}); shapeEndSet = false; }
                seatRow = io.KeyCtrl;
                seatAimed = false;
                pushWorldUndo();
                strokeFrom = scene->world.walkPaint.size();
                strokePath.clear();
            }
            if (on && painting && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (drawWhat == DrawWhat::Floor) { if (!rectShape) paintDab(brushAt, floorBrush, io.KeyShift, floorShape == FloorShape::Square); }
                else if (!seatAiming()) extendStroke(brushAt);          // (a seat: placed where pressed, then aimed)
            }
        }
        if (painting && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            painting = false;
            if (drawWhat == DrawWhat::Wall && !commitDrawnWall() && !undo.empty()) undo.pop_back();   // (nothing made: no undo step)
            if (drawWhat == DrawWhat::Floor && floorShape == FloorShape::Rect) {
                strokeFrom = scene->world.walkPaint.size();
                const bool made = !shapeCorners.empty() && shapeEndSet && addShape(rectStroke(shapeCorners.front().data(), shapeEnd, viewYaw()), io.KeyShift);
                if (!made && !undo.empty()) undo.pop_back();
                shapeCorners.clear();
                shapeEndSet = false;
            }
            if (drawWhat == DrawWhat::Seat && !commitDrawnSeats() && !undo.empty()) undo.pop_back();
            strokePath.clear();
        }
        // Selection: a left click that did not drag and was not on the gizmo.
        if (hovered && !io.KeyAlt && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !overGizmo && !painting) { clickArmed = true; clickPos = io.MousePos; }
        if (clickArmed && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
            clickArmed = false;
            const float dx = io.MousePos.x - clickPos.x, dy = io.MousePos.y - clickPos.y;
            if (dx * dx + dy * dy < 64 * scale * scale) {   // (as far as an item drag waits before it moves)
                const auto p0 = std::chrono::steady_clock::now();
                if (!pickWorld(io.MousePos.x, io.MousePos.y, viewProj)) { wKind = wIndex = -1; pickSelect(io.MousePos.x, io.MousePos.y); }
                const double pms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - p0).count();
                if (pms > 3.0) std::fprintf(stderr, "[studio] pick took %.1f ms\n", pms);
            }
        }

        // Draw Floor's brush size, beside the toolbar under the view's name while that tool is on.
        if (scene && tool == Tool::DrawFloor) {
            const ImVec2 at(viewPos.x + (showToolbar ? 52 : 10) * scale, viewPos.y + 50 * scale);
            const float w = 180 * scale;
            const float modesW = ImGui::CalcTextSize("FloorWallSeat").x + ImGui::GetStyle().FramePadding.x * 6 + 4 * scale;
            dl->AddRectFilled(at, ImVec2(at.x + w + modesW + 20 * scale, at.y + ImGui::GetFrameHeight() + 8 * scale), col(kBar, 0.85f), 6 * scale);
            ImGui::SetCursorScreenPos(ImVec2(at.x + 4 * scale, at.y + 4 * scale));
            ImGui::SetNextItemWidth(w);
            if (drawWhat == DrawWhat::Floor) {
                const bool brush = floorShape == FloorShape::Round || floorShape == FloorShape::Square;
                if (brush) {
                    ImGui::SliderFloat("##brush", &floorBrush, 0.05f, 3.0f, "brush %.2f m", ImGuiSliderFlags_Logarithmic);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Brush size \u00b7 [ and ] change it \u00b7 drag paints floor \u00b7 Shift+drag erases it");
                } else {
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(floorShape == FloorShape::Rect ? "drag corner to corner" : "click the corners");
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", floorShape == FloorShape::Rect ? "Drag from one corner to the opposite one: floor inside it. Shift: erase it."
                                                                               : "Click each corner; click the first again (or Enter, or double-click) to close it.\n"
                                                                                 "Backspace takes the last corner back, Esc drops it. Shift when closing: erase.");
                }
            } else if (drawWhat == DrawWhat::Wall) {
                ImGui::SliderFloat("##wallH", &drawnWallHeight, 0.3f, 6.0f, "wall %.2f m tall");
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Drag a line on the floor: an invisible wall stands along it (Frame Home never draws it; it stops you)");
            } else {
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted("press, drag to aim \u00b7 " FS_MOD_KEY "+drag: a row");
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Press where the seat goes and drag the way it faces (a click faces you).\n"
                                                          FS_MOD_KEY "+drag a line along a sofa or bench: a row of seats, one every 60 cm.");
            }
            {   // what it draws (B cycles)
                ImGui::SetCursorScreenPos(ImVec2(at.x + w + 16 * scale, at.y + 4 * scale));
                static const char* labels[3] = {"Floor", "Wall", "Seat"};
                for (int k = 0; k < 3; ++k) {
                    if (k) ImGui::SameLine(0, 2 * scale);
                    const bool on = static_cast<int>(drawWhat) == k;
                    ImGui::PushStyleColor(ImGuiCol_Button, on ? hex(kGo) : hex(kWidget, 0.55f));
                    if (ImGui::Button(labels[k])) drawWhat = static_cast<DrawWhat>(k);
                    ImGui::PopStyleColor();
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s (B cycles)", drawWhatName(static_cast<DrawWhat>(k)));
                }
            }
            if (drawWhat == DrawWhat::Floor) {   // its shapes (Q cycles), and clearing what's painted
                const ImVec2 row(at.x, at.y + ImGui::GetFrameHeight() + 10 * scale);
                const float rowW = ImGui::CalcTextSize("RoundSquareRectanglePolygon").x + ImGui::GetStyle().FramePadding.x * 8 + 6 * scale + 8 * scale +
                                   (scene->world.walkPaint.empty() ? 0 : ImGui::CalcTextSize("Clear Painted Floor").x + ImGui::GetStyle().FramePadding.x * 2 + 10 * scale);
                dl->AddRectFilled(row, ImVec2(row.x + rowW, row.y + ImGui::GetFrameHeight() + 8 * scale), col(kBar, 0.85f), 6 * scale);
                ImGui::SetCursorScreenPos(ImVec2(row.x + 4 * scale, row.y + 4 * scale));
                for (int k = 0; k < static_cast<int>(FloorShape::kCount); ++k) {
                    if (k) ImGui::SameLine(0, 2 * scale);
                    const FloorShape f = static_cast<FloorShape>(k);
                    ImGui::PushStyleColor(ImGuiCol_Button, floorShape == f ? hex(kGo) : hex(kWidget, 0.55f));
                    if (ImGui::Button(floorShapeName(f))) { floorShape = f; shapeCorners.clear(); }
                    ImGui::PopStyleColor();
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s (Q cycles)", f == FloorShape::Round ? "Round brush" : f == FloorShape::Square ? "Square brush"
                                                                              : f == FloorShape::Rect ? "Rectangle: drag corner to corner" : "Polygon: click its corners");
                }
            }
            if (drawWhat == DrawWhat::Floor && !scene->world.walkPaint.empty()) {
                ImGui::SameLine(0, gap());
                if (ImGui::Button("Clear Painted Floor")) clearPaint();
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Take back everything painted or erased with the brush (Ctrl+Z undoes it)");
            }
        }
        if (scene) {
            if (flying) {
                char b[64];
                std::snprintf(b, sizeof b, "Fly \u00b7 %.1f m/s (wheel)", flySpeed);
                dl->AddText(ImVec2(viewPos.x + 12 * scale, end.y - tlH - ImGui::GetTextLineHeight() - 10 * scale), col(kText), b);
            }
            // A footprint on its own has no baked lighting, sky or outside world: those ship in a vista.
            if (footprintAlone() && !uploading) {
                const char* msg = "This footprint gets its lighting, sky and outside world from a vista.";
                const ImVec2 ts = ImGui::CalcTextSize(msg);
                const float bw = ImGui::CalcTextSize("Add Vista\u2026").x + 24 * scale;
                const float total = ts.x + 12 * scale + bw;
                const ImVec2 p(viewPos.x + (viewSize.x - total) * 0.5f, viewPos.y + 48 * scale);
                dl->AddRectFilled(ImVec2(p.x - 14 * scale, p.y - 8 * scale), ImVec2(p.x + total + 14 * scale, p.y + ImGui::GetFrameHeight() + 8 * scale),
                                  col(kBar, 0.94f), 6 * scale);
                dl->AddText(ImVec2(p.x, p.y + (ImGui::GetFrameHeight() - ts.y) * 0.5f), col(kText), msg);
                ImGui::SetCursorScreenPos(ImVec2(p.x + ts.x + 12 * scale, p.y));
                pushPrimary();
                if (ImGui::Button("Add Vista\u2026", ImVec2(bw, 0))) addVistaDialog();
                ImGui::PopStyleColor(4);
            }
            // Textures still streaming in (decoded in the background as their objects come into view).
            if (const size_t n = renderer.texturesPending()) {
                char b[96];
                std::snprintf(b, sizeof b, "Streaming %zu textures \u00b7 %zu objects in view", n, renderer.drawnCount());
                const ImVec2 ts = ImGui::CalcTextSize(b);
                dl->AddText(ImVec2(end.x - ts.x - 12 * scale, end.y - tlH - ts.y - 10 * scale), col(kDim), b);
            }
            if (trimJob || !trimStatus.empty()) {   // (a line above the streaming one)
                const std::string msg = trimJob ? std::string("Trimming: finding what can't be seen from anywhere you can be\u2026") : trimStatus;
                const ImVec2 ts = ImGui::CalcTextSize(msg.c_str());
                dl->AddText(ImVec2(end.x - ts.x - 12 * scale, end.y - tlH - 2 * ts.y - 16 * scale), col(trimJob ? kDim : 0xff6a5a), msg.c_str());
            }
            // A video being made into a clip (or given a sound), and how it went: a line above the trim's, with a Stop.
            if (videoJob || (!videoStatus.empty() && std::chrono::steady_clock::now() - videoStatusAt < std::chrono::seconds(8))) {
                char b[256];
                if (videoJob && videoJob->soundMesh >= 0) std::snprintf(b, sizeof b, "Adding the sound to the screen\u2026");
                else if (videoJob) std::snprintf(b, sizeof b, "Making %s into a screen\u2026 %.0f%%", fs::u8path(videoJob->source).filename().u8string().c_str(),
                                                  videoJob->progress.done.load() * 100);
                else std::snprintf(b, sizeof b, "%s", videoStatus.c_str());
                const ImVec2 ts = ImGui::CalcTextSize(b);
                const float y = end.y - tlH - 3 * ts.y - 22 * scale;
                const bool bad = !videoJob && videoStatus.rfind("Couldn't", 0) == 0;
                dl->AddText(ImVec2(end.x - ts.x - 12 * scale - (videoJob ? 60 * scale : 0), y), col(bad ? 0xff6a5a : kDim), b);
                if (videoJob && videoJob->soundMesh < 0) {
                    ImGui::SetCursorScreenPos(ImVec2(end.x - 64 * scale, y - 3 * scale));
                    if (ImGui::SmallButton("Stop##video")) videoJob->progress.stop = true;
                }
            }
        } else if (loadState != 1) {
            startScreen();
        }
        if (loadState == 1 || uploading || texLoading) {
            // Bottom-centre pill: reading the APKs, then a progress bar while meshes and textures go to the GPU.
            const std::string msg = texLoading ? "Loading textures\u2026" : uploading ? "Uploading to the GPU\u2026"
                                                                                   : "Reading " + displayName(loadingPaths) + "\u2026";
            const ImVec2 ts = ImGui::CalcTextSize(msg.c_str());
            const float w = std::max(ts.x, 260 * scale), barH = 4 * scale;
            const ImVec2 p(viewPos.x + (viewSize.x - w) * 0.5f, end.y - ts.y - barH - 40 * scale);
            dl->AddRectFilled(ImVec2(p.x - 16 * scale, p.y - 10 * scale), ImVec2(p.x + w + 16 * scale, p.y + ts.y + barH + 18 * scale),
                              col(kBar, 0.92f), 6 * scale);
            dl->AddText(p, col(kText), msg.c_str());
            const ImVec2 b0(p.x, p.y + ts.y + 8 * scale), b1(p.x + w, b0.y + barH);
            dl->AddRectFilled(b0, b1, col(kWidget), barH);
            const bool det = uploading || texLoading;
            const float f = texLoading ? renderer.textureProgress() : uploading ? renderer.loadProgress()
                                      : 0.5f + 0.5f * std::sin(static_cast<float>(ImGui::GetTime()) * 3.0f);   // indeterminate
            const float x0 = det ? b0.x : b0.x + (w * 0.7f) * (0.5f - 0.5f * std::cos(static_cast<float>(ImGui::GetTime()) * 2.0f));
            dl->AddRectFilled(ImVec2(x0, b0.y), ImVec2(det ? b0.x + w * f : x0 + w * 0.3f, b1.y), col(kBlue), barH);
        }
        viewportToolbar();
        viewportInfo();
        viewportNavigation(pose, ty);
        viewportSidebar();
        if (!viewMaximized) roundAreaBottom(4 | 8);
        ImGui::EndChild();
    }

    // ── The window, Blender's way ───────────────────────────────────────────────────────────────────────
    // The top bar (menus and workspace tabs), the areas docked under it (3D Viewport, Outliner, Properties, Timeline:
    // each with a header whose editor button changes what the area shows, and drags it elsewhere to dock), and the
    // status bar. The gutters between areas resize them. A workspace is a layout of the areas for one job.
    enum class Editor { Viewport, Outliner, Properties, Timeline, Count };
    static constexpr int kEditors = static_cast<int>(Editor::Count);
    static constexpr const char* kEditorWindow[kEditors] = {"3D Viewport###viewport", "Outliner###outliner", "Properties###properties", "Timeline###timeline"};
    static constexpr const char* kEditorName[kEditors] = {"3D Viewport", "Outliner", "Properties", "Timeline"};
    static constexpr ToolIcon kEditorIcon[kEditors] = {ToolIcon::Viewport, ToolIcon::Outliner, ToolIcon::Properties, ToolIcon::Timeline};
    bool editorShown[kEditors] = {true, true, true, true};
    ImGuiID editorDock[kEditors] = {};      // the dock node each was in last frame
    ImGuiID editorDockNext[kEditors] = {};  // to go into this node (the editor menu swapped two areas' editors)
    ImGuiID dockspaceId = 0;
    ImVec2 editorButtonAt[kEditors] = {};   // --selftest: each area's editor button, to drag it by
    ImVec2 areaCentre[kEditors] = {};       // --selftest: each area's middle, to drop one on

    static constexpr int kWorkspaces = 3;
    static constexpr const char* kWorkspaceName[kWorkspaces] = {"Layout", "Walking", "Headset"};
    int workspace = 0;
    bool layoutWanted = false;              // build the workspace's layout (a switch, Window > Reset Layout, a first run)

    bool viewMaximized = false;             // Ctrl+Space: the 3D Viewport fills the window
    bool showToolbar = true, showSidebar = false;   // the viewport's T toolbar and N sidebar
    int sidebarTab = 0;                     // Item, Tool, View
    bool searchOpen = false;                // F3: menu search (asked for; searchShowing: on screen)
    bool searchShowing = false;
    char searchText[96] = {};
    int searchPick = 0;

    // Each area's header: an editor button (its menu changes the editor here; drag it to move the area), then the
    // editor's own menus and buttons. Drawn in the window's menu bar, so headers line up with Blender's height.
    void editorButton(Editor e) {
        ImGuiWindow* win = ImGui::GetCurrentWindow();
        const float fh = ImGui::GetFrameHeight();
        ImGui::PushID("editor");
        ImGui::PushStyleColor(ImGuiCol_Button, hex(0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hex(kWidgetHover));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, hex(kWidget));
        if (ImGui::Button("##type", ImVec2(fh * 1.55f, fh))) ImGui::OpenPopup("##editorType");
        ImGui::PopStyleColor(3);
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        editorButtonAt[static_cast<int>(e)] = ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        drawToolIcon(dl, kEditorIcon[static_cast<int>(e)], ImVec2(a.x + fh * 0.5f, (a.y + b.y) * 0.5f), fh * 0.62f, col(kText));
        const float ax = b.x - fh * 0.38f, ay = (a.y + b.y) * 0.5f, s = fh * 0.12f;   // the little ▾
        dl->AddTriangleFilled(ImVec2(ax - s, ay - s * 0.5f), ImVec2(ax + s, ay - s * 0.5f), ImVec2(ax, ay + s * 0.7f), col(kDim));
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 6 * scale) && win->DockNode) {
            ImGui::CloseCurrentPopup();
            ImGui::StartMouseMovingWindowOrNode(win, win->DockNode, true);   // undock and carry it, as dragging a tab
        }
        if (ImGui::IsItemHovered() && !ImGui::IsItemActive())
            ImGui::SetTooltip("%s\nClick: show another editor here \u00b7 Drag: move this area and dock it elsewhere", kEditorName[static_cast<int>(e)]);
        if (ImGui::BeginPopup("##editorType")) {
            ImGui::TextDisabled("Editor Type");
            ImGui::Separator();
            for (int k = 0; k < kEditors; ++k) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                if (ImGui::MenuItem((std::string("      ") + kEditorName[k]).c_str(), nullptr, k == static_cast<int>(e))) swapEditor(e, static_cast<Editor>(k));
                drawToolIcon(ImGui::GetWindowDrawList(), kEditorIcon[k], ImVec2(p.x + fh * 0.45f, p.y + ImGui::GetTextLineHeight() * 0.5f + 1), fh * 0.55f, col(kText));
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }

    // The editor menu chose `to` for the area showing `from`: they swap places (one hidden is shown here instead).
    void swapEditor(Editor from, Editor to) {
        const int f = static_cast<int>(from), t = static_cast<int>(to);
        if (f == t) return;
        if (editorShown[t] && editorDock[t]) { editorDockNext[t] = editorDock[f]; editorDockNext[f] = editorDock[t]; }
        else { editorShown[t] = true; editorDockNext[t] = editorDock[f]; editorShown[f] = false; }
    }

    // A workspace's areas, as Blender lays its default ones out: the Outliner over Properties down the right, the
    // Timeline under the 3D Viewport.
    void buildLayout(ImGuiID id, ImVec2 size) {
        ImGui::DockBuilderRemoveNode(id);
        ImGui::DockBuilderAddNode(id, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(id, size);
        const float timelineFrac = std::clamp(78 * scale / std::max(1.0f, size.y), 0.08f, 0.3f);
        ImGuiID main = 0, right = 0, top = 0, bottom = 0, view = 0, timeline = 0;
        for (bool& b : editorShown) b = true;
        if (workspace == 1) {                     // Walking: the view large, Properties (World) with the Outliner as a tab
            right = ImGui::DockBuilderSplitNode(id, ImGuiDir_Right, 0.30f, nullptr, &main);
            timeline = ImGui::DockBuilderSplitNode(main, ImGuiDir_Down, timelineFrac, nullptr, &view);
            ImGui::DockBuilderDockWindow(kEditorWindow[2], right);
            ImGui::DockBuilderDockWindow(kEditorWindow[1], right);
            showInspectorTab(InspectorTab::Navmesh);
            showWorld = true;
        } else if (workspace == 2) {              // Headset: Properties (Headset) wide, the Outliner under it
            right = ImGui::DockBuilderSplitNode(id, ImGuiDir_Right, 0.40f, nullptr, &main);
            bottom = ImGui::DockBuilderSplitNode(right, ImGuiDir_Down, 0.30f, nullptr, &top);
            timeline = ImGui::DockBuilderSplitNode(main, ImGuiDir_Down, timelineFrac, nullptr, &view);
            ImGui::DockBuilderDockWindow(kEditorWindow[2], top);
            ImGui::DockBuilderDockWindow(kEditorWindow[1], bottom);
            showInspectorTab(InspectorTab::Output, "Headset");
        } else {                                  // Layout
            right = ImGui::DockBuilderSplitNode(id, ImGuiDir_Right, 0.25f, nullptr, &main);
            top = ImGui::DockBuilderSplitNode(right, ImGuiDir_Up, 0.38f, nullptr, &bottom);
            timeline = ImGui::DockBuilderSplitNode(main, ImGuiDir_Down, timelineFrac, nullptr, &view);
            ImGui::DockBuilderDockWindow(kEditorWindow[1], top);
            ImGui::DockBuilderDockWindow(kEditorWindow[2], bottom);
        }
        ImGui::DockBuilderDockWindow(kEditorWindow[0], view);
        ImGui::DockBuilderDockWindow(kEditorWindow[3], timeline);
        ImGui::DockBuilderFinish(id);
        for (ImGuiID& d : editorDockNext) d = 0;
    }

    void setWorkspace(int w) {
        if (w == workspace && !layoutWanted) return;
        workspace = w;
        layoutWanted = true;
        if (FILE* f = platform::openFile((dataDir() / L"workspace.txt").c_str(), "wb")) { std::fprintf(f, "%d\n", w); std::fclose(f); }
    }

    // ── The top bar: Frame Studio's menus, then the workspace tabs ──
    void topBar() {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7 * scale, 5 * scale));
        const bool bar = ImGui::BeginMainMenuBar();
        ImGui::PopStyleVar(2);
        if (!bar) return;
        fileMenu();
        editMenu();
        if (ImGui::BeginMenu("Headset")) { headsetMenu(); ImGui::EndMenu(); }
        if (ImGui::BeginMenu("Window")) { windowMenu(); ImGui::EndMenu(); }
        if (ImGui::BeginMenu("Help")) {
            if (ImGui::MenuItem("Controls", "F1", showControls)) showControls = !showControls;
            if (ImGui::MenuItem("Menu Search", "F3")) openSearch();
            ImGui::Separator();
            if (ImGui::MenuItem("Check for Updates…")) { showUpdate = true; updates.check(); }
            ImGui::Separator();
            if (ImGui::MenuItem("Join the Discord")) platform::openPath(kDiscordUrl);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Help, bug reports, feature requests and what people have made\n%s", kDiscordUrl);
            ImGui::Separator();
            ImGui::TextDisabled("Frame Studio %s", FRAME_VERSION);
            ImGui::EndMenu();
        }
        // The workspace tabs: the active one raised like Blender's
        ImGui::Dummy(ImVec2(gapGroup(), 0));
        for (int w = 0; w < kWorkspaces; ++w) {
            const bool on = w == workspace;
            const ImVec2 ts = ImGui::CalcTextSize(kWorkspaceName[w]);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float bh = ImGui::GetWindowHeight() - 6 * scale, bw = ts.x + 18 * scale;
            ImGui::SetCursorScreenPos(ImVec2(p.x, ImGui::GetWindowPos().y + 3 * scale));
            ImGui::PushID(w);
            if (ImGui::InvisibleButton("##ws", ImVec2(bw, bh))) setWorkspace(w);
            const bool hot = ImGui::IsItemHovered();
            ImGui::PopID();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            if (on || hot) dl->AddRectFilled(a, b, col(on ? kPanel : kHeader), 4 * scale);
            if (on) dl->AddRectFilled(ImVec2(a.x + 5 * scale, b.y - 2.5f * scale), ImVec2(b.x - 5 * scale, b.y), col(kBlue), 1);   // the one open
            dl->AddText(ImVec2(a.x + (bw - ts.x) * 0.5f, a.y + (bh - ts.y) * 0.5f), col(on ? kStrong : kDim), kWorkspaceName[w]);
            ImGui::SameLine(0, 2 * scale);
        }
        const updater::State us = updates.state();
        if (us == updater::State::Available || us == updater::State::Installing || us == updater::State::Ready) {
            ImGui::Dummy(ImVec2(gap(), 0));
            ImGui::SameLine(0, 0);
            ImGui::PushStyleColor(ImGuiCol_Button, hex(kBlue));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hex(kBlueHover));
            ImGui::PushStyleColor(ImGuiCol_Text, hex(kOnBlue));
            const char* label = us == updater::State::Ready ? "Restart to Update###upd" : us == updater::State::Installing ? "Updating…###upd" : "Update Available###upd";
            if (ImGui::SmallButton(label)) showUpdate = true;
            ImGui::PopStyleColor(3);
        }
        if (scene) {   // the open home's name, at the right end as Blender shows its scene
            const std::string name = shownName() + (dirty ? " *" : "");
            const float w = ImGui::CalcTextSize(name.c_str()).x;
            ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 20 * scale, ImGui::GetWindowWidth() - w - 16 * scale));
            ImGui::TextDisabled("%s", name.c_str());
        }
        ImGui::EndMainMenuBar();
    }

    void fileMenu() {
        if (!ImGui::BeginMenu("File")) return;
        if (ImGui::MenuItem("Open\u2026", "Ctrl+O")) openDialog();
        if (ImGui::BeginMenu("Open Recent", !recent.empty())) {
            for (size_t r = 0; r < recent.size(); ++r) {
                ImGui::PushID(static_cast<int>(r));
                if (ImGui::MenuItem(displayName(recent[r]).c_str())) { const auto paths = recent[r]; open(paths); }
                if (ImGui::IsItemHovered()) {
                    std::string tip;
                    for (const auto& p : recent[r]) tip += (tip.empty() ? "" : "\n") + p;
                    ImGui::SetTooltip("%s", tip.c_str());
                }
                ImGui::PopID();
            }
            ImGui::EndMenu();
        }
        {
            const std::vector<std::string> mine = libraryEnvs();
            if (ImGui::BeginMenu("My Environments")) {
                if (mine.empty()) ImGui::TextDisabled("None yet: Save (Ctrl+S) puts what you make here");
                for (size_t r = 0; r < mine.size(); ++r) {
                    ImGui::PushID(static_cast<int>(r) + 5000);
                    if (ImGui::MenuItem(recentDetails({mine[r]}).title.c_str())) open({mine[r]});
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", mine[r].c_str());
                    ImGui::PopID();
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Show the Folder")) platform::openPath(narrow(fs::path(libraryDir().c_str()).wstring()));
                ImGui::EndMenu();
            }
        }
        if (ImGui::MenuItem("Revert", nullptr, false, scene != nullptr)) revertAll();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Back to the home as it shipped, without your changes");
        ImGui::Separator();
        if (ImGui::MenuItem("Save", "Ctrl+S", false, scene != nullptr && !saving && !uploading)) saveToLibrary();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", envFile.empty() ? "All of it, into My Environments (Documents\\Frame Studio\\Environments) as a new environment under its name"
                                                    : ("All of it, into My Environments: " + narrow(fs::path(widen(envFile)).filename().wstring())).c_str());
        if (ImGui::MenuItem("Export\u2026", "Ctrl+E", false, scene != nullptr && !saving && !uploading)) exportEnvironmentDialog();
        if (ImGui::MenuItem("Export for Blender (.glb)\u2026", nullptr, false, scene != nullptr && !saving && !uploading && !blenderBusy)) exportBlenderDialog();
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("The environment as glTF (.glb) for Blender and other 3D tools: every object with its textures, and the sky.\n"
                              "Beside it, <name>_navmesh.glb: the navmesh alone, with the colliders and the spawns, seats and\n"
                              "hotspots, to delete or edit apart.");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("A copy of all of it as a .fenv anywhere you choose (Save still keeps it in My Environments)");
        if (ImGui::BeginMenu("Auto-saved Versions", scene != nullptr)) {
            const std::vector<fs::path> v = versions();
            if (v.empty()) ImGui::TextDisabled("None yet: every 5 minutes with unsaved changes, one is kept (the last 10)");
            for (size_t i = 0; i < v.size(); ++i) {
                ImGui::PushID(static_cast<int>(i) + 8000);
                if (ImGui::MenuItem(narrow(v[i].stem().wstring()).c_str())) open({narrow(v[i].wstring())});
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Opens this version on its own (Save keeps it as an environment of its own)");
                ImGui::PopID();
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Saving")) {
            if (ImGui::MenuItem("Faster Saving", nullptr, fastPack)) {
                fastPack = !fastPack;
                if (FILE* f = platform::openFile((dataDir() / L"fast-pack.txt").c_str(), "wb")) { std::fputs(fastPack ? "1\n" : "0\n", f); std::fclose(f); }
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Packs environments on all CPU cores: about 3x quicker to save, about 1%% bigger.\nOff: the smallest file. Either way nothing is lost.");
            ImGui::EndMenu();
        }
        ImGui::Separator();
        if (ImGui::BeginMenu("Import")) {
            if (ImGui::MenuItem("Vista\u2026", nullptr, false, scene != nullptr && homePaths.size() == 1)) addVistaDialog();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("The world outside a footprint: its lighting, sky and scenery");
            if (ImGui::MenuItem("Models (.glb .gltf .fbx .obj .stl .ply)\u2026", nullptr, false, scene != nullptr && !uploading)) importModelDialog();
            if (ImGui::MenuItem("Gaussian Splats (.ply .splat .spz)\u2026", nullptr, false, scene != nullptr && !uploading)) importModelDialog(true);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("A 3D capture of a real place or thing (Polycam, Luma, Scaniverse, Postshot, SuperSplat)");
            if (ImGui::MenuItem("Video or Moving Picture (.mp4 .mov .webm .gif ...)\u2026", nullptr, false, scene != nullptr && !uploading && !videoJob)) importVideoDialog();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("A screen that plays it, on the wall you're looking at, with its sound heard round it");
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Bundle")) { bundleMenuItems(); ImGui::EndMenu(); }
        ImGui::Separator();
        if (ImGui::MenuItem("Close Home", nullptr, false, scene != nullptr && !saving && !uploading && !texLoading && loadState != 1)) closeHome();
        if (ImGui::MenuItem("Quit", "Alt+F4") && window.requestClose) window.requestClose();
        ImGui::EndMenu();
    }

    void bundleMenuItems() {
        if (ImGui::MenuItem("New Bundle", nullptr, false, !bundleBusy)) newBundle();
        if (ImGui::MenuItem("Open Bundle\u2026", nullptr, false, !bundleBusy)) openBundleDialog();
        ImGui::Separator();
        if (ImGui::MenuItem("Add the Open Environment", nullptr, false, !openEnvFile().empty() && !bundleBusy)) addToBundle({openEnvFile()});
        if (ImGui::MenuItem("Add Environments\u2026", nullptr, false, !bundleBusy)) addToBundleDialog();
        ImGui::Separator();
        if (ImGui::MenuItem("Save Bundle", nullptr, false, !bundleMembers.empty() && !bundleBusy)) { if (bundleFile.empty()) saveBundleDialog(); else saveBundle(bundleFile); }
        if (ImGui::MenuItem("Save Bundle As\u2026", nullptr, false, !bundleMembers.empty() && !bundleBusy)) saveBundleDialog();
        if (ImGui::MenuItem("Install on Steam Frame\u2026", nullptr, false, !bundleFile.empty() && !bundleDirty)) installBundle();
        ImGui::Separator();
        if (ImGui::MenuItem("Bundle Panel")) showInspectorTab(InspectorTab::Output, "Bundle");
    }

    void editMenu() {
        if (!ImGui::BeginMenu("Edit")) return;
        if (ImGui::MenuItem("Undo", "Ctrl+Z", false, !undo.empty())) step(undo, redo);
        if (ImGui::MenuItem("Redo", "Ctrl+Shift+Z", false, !redo.empty())) step(redo, undo);
        ImGui::Separator();
        clipItems();
        ImGui::Separator();
        if (ImGui::MenuItem("Menu Search\u2026", "F3")) openSearch();
        ImGui::Separator();
        if (ImGui::MenuItem("Preferences\u2026")) { showSettings = true; if (!headsetLoaded && !headsetBusy) headsetSettings(false); }
        ImGui::EndMenu();
    }

    void headsetMenu() {
        if (ImGui::MenuItem("Send to Frame", nullptr, false, scene != nullptr && !sending)) sendToFrame();
        ImGui::Separator();
        if (ImGui::MenuItem("Install on Steam Frame\u2026")) openInstall();
        if (ImGui::MenuItem("Headset Panel")) showInspectorTab(InspectorTab::Output, "Headset");
        ImGui::Separator();
        if (ImGui::MenuItem("Headset Debug\u2026", nullptr, showHeadsetDebug)) {
            showHeadsetDebug = !showHeadsetDebug;
            if (showHeadsetDebug && !headsetDebugLoaded && !headsetDebugBusy) headsetDebugCall(0);
        }
    }

    void windowMenu() {
        if (ImGui::MenuItem("Toggle Maximize Area", "Ctrl+Space", viewMaximized)) viewMaximized = !viewMaximized;
        ImGui::Separator();
        for (int e = 0; e < kEditors; ++e)
            if (ImGui::MenuItem(kEditorName[e], nullptr, editorShown[e])) editorShown[e] = !editorShown[e];
        ImGui::Separator();
        if (ImGui::BeginMenu("Workspace")) {
            for (int w = 0; w < kWorkspaces; ++w) if (ImGui::MenuItem(kWorkspaceName[w], nullptr, w == workspace)) setWorkspace(w);
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Theme")) {   // the MetaDB (toastconcern.github.io) themes
            for (int i = 0; i < kThemeCount; ++i)
                if (ImGui::MenuItem(kThemes[i].name, nullptr, i == g_theme)) { g_theme = i; applyTheme(scale); saveStudioPerf(); }
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Reset Layout")) { layoutWanted = true; viewMaximized = false; }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("The workspace's areas back where they started");
        ImGui::Separator();
        if (ImGui::MenuItem("Home Report\u2026", nullptr, showReport, scene != nullptr && !uploading)) { showReport = !showReport; if (showReport) report.reset(); }
    }

    // ── The 3D Viewport's header menus (also Shift+A's Add, the object's right-click menu, F3) ──
    void viewMenu() {
        if (ImGui::MenuItem("Toolbar", "T", showToolbar)) showToolbar = !showToolbar;
        if (ImGui::MenuItem("Sidebar", "N", showSidebar)) showSidebar = !showSidebar;
        ImGui::Separator();
        if (ImGui::MenuItem("Frame Selected", "Numpad .", false, selected >= 0 || wKind >= 0)) { if (wKind >= 0) frameWorld(wKind, wIndex); else frameSelected(); }
        if (ImGui::MenuItem("Frame All", "Home", false, scene != nullptr)) frameAll();
        ImGui::Separator();
        if (ImGui::MenuItem("Player View", "Numpad 0")) cam.playerView();
        if (ImGui::MenuItem("Copy Camera Position")) {   // (where the view is, "x,y,z,yaw,pitch" in metres and degrees: to report a spot)
            float e[3];
            cam.eye(e);
            char b[128];
            std::snprintf(b, sizeof b, "%.2f,%.2f,%.2f,%.1f,%.1f", e[0], e[1], e[2], cam.yaw * 57.29578f, cam.pitch * 57.29578f);
            ImGui::SetClipboardText(b);
            note(std::string("Camera position copied: ") + b);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Copies where the view is (x,y,z,yaw,pitch) to paste when reporting a spot.");
        if (ImGui::MenuItem("Walk Around", "V", walking, scene != nullptr)) { if (walking) stopWalking(); else startWalking(); }
        if (ImGui::MenuItem("Take the Picture from the View", "F12", framingPicture, scene != nullptr)) { if (framingPicture) pictureWanted = true; else framePicture(true); }
        if (ImGui::BeginMenu("Viewpoint")) {
            if (ImGui::MenuItem("Top", "Numpad 7")) viewFrom(0, kPi * 0.5f - 0.001f);
            if (ImGui::MenuItem("Bottom", "Ctrl+Numpad 7")) viewFrom(0, -kPi * 0.5f + 0.001f);
            ImGui::Separator();
            if (ImGui::MenuItem("Front", "Numpad 1")) viewFrom(0, 0);
            if (ImGui::MenuItem("Back", "Ctrl+Numpad 1")) viewFrom(kPi, 0);
            ImGui::Separator();
            if (ImGui::MenuItem("Right", "Numpad 3")) viewFrom(kPi * 0.5f, 0);
            if (ImGui::MenuItem("Left", "Ctrl+Numpad 3")) viewFrom(-kPi * 0.5f, 0);
            ImGui::EndMenu();
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Local View (Show Only Selected)", "Numpad /", isolating, isolating || selected >= 0 || wKind >= 0)) toggleIsolate();
        if (ImGui::MenuItem("Show Everything")) {
            showMeshes = showWorld = true;
            for (bool& b : showCat) b = true;
            showCat[kShowUnreached] = false;               // (floors nobody can get to: never shown)
            isolating = false;
            refreshVisibility();
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Toggle Maximize Area", "Ctrl+Space", viewMaximized)) viewMaximized = !viewMaximized;
    }

    // Blender's numpad views: from the front (-Z towards +Z), the right, the top.
    void viewFrom(float yaw, float pitch) {
        cam.yaw = yaw;
        cam.pitch = std::clamp(-pitch, -1.55f, 1.55f);
    }

    void selectMenu() {
        if (ImGui::MenuItem("None", "Alt+A", false, selected >= 0 || wKind >= 0 || splatSel >= 0)) { selected = splatSel = -1; wKind = wIndex = -1; alsoSelected.clear(); }
        if (ImGui::MenuItem("Hide Selected", "H", false, selected >= 0 || splatSel >= 0)) { if (selected >= 0) toggleHidden(selected); else toggleSplatHidden(splatSel); }
        if (ImGui::MenuItem("Reveal Hidden", "Alt+H", false, scene != nullptr)) unhideAll();
    }

    void addMenuItems() {
        const bool on = scene != nullptr;
        if (ImGui::MenuItem("Spawn Point", nullptr, false, on)) addWorld(kSpawn);
        if (ImGui::MenuItem("Seat", nullptr, false, on)) addWorld(kSeat);
        if (ImGui::MenuItem("Teleport Hotspot", nullptr, false, on)) addWorld(kHotspot);
        ImGui::Separator();
        if (ImGui::MenuItem("Surface", nullptr, false, on)) addWorld(kCollider);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("A 2 x 2 m box: scale it into a floor, a step or a wall");
        if (ImGui::MenuItem("Invisible Wall", nullptr, false, on)) addInvisibleWall();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Stops the player, never drawn on the headset. Scale and turn it to fit;\nwhere it stands is no longer walkable.");
        ImGui::Separator();
        if (ImGui::BeginMenu("Gravity Zone", on)) {
            if (ImGui::MenuItem("Direction")) addGravity(WorldGravity::Direction);
            if (ImGui::MenuItem("Walk on Any Surface")) addGravity(WorldGravity::Surface);
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("App Spot", on)) {
            if (ImGui::MenuItem("Spot")) addAppSpot(false);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("A place on a wall or table for app windows: one let go of there\nlies flat on it, keeping its own size");
            if (ImGui::MenuItem("Snap Zone")) addAppSpot(true);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("A window let go of there takes exactly its size, place and angle");
            ImGui::EndMenu();
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Models (.glb .gltf .fbx .obj .stl .ply)\u2026", nullptr, false, on && !uploading)) importModelDialog();
        if (ImGui::MenuItem("Gaussian Splats (.ply .splat .spz)\u2026", nullptr, false, on && !uploading)) importModelDialog(true);
        if (ImGui::MenuItem("Vista\u2026", nullptr, false, on && homePaths.size() == 1)) addVistaDialog();
    }

    void objectMenuItems() {
        const bool on = scene != nullptr;
        if (ImGui::BeginMenu("Transform", on)) {
            if (ImGui::MenuItem("Move", "G", tool == Tool::Move)) tool = Tool::Move;
            if (ImGui::MenuItem("Rotate", "R", tool == Tool::Rotate)) tool = Tool::Rotate;
            if (ImGui::MenuItem("Scale", "S", tool == Tool::Scale)) tool = Tool::Scale;
            ImGui::EndMenu();
        }
        const bool objSel = on && selected >= 0 && canHaveCollision(objects[selected]);
        if (ImGui::BeginMenu("Surface", objSel)) {
            const int mode = surfaceMode(objects[selected]);
            for (int m = 0; m < kSurfModes; ++m) {
                if (ImGui::MenuItem(m == kSurfNone ? "Auto (from its shape)" : kSurfNames[m], nullptr, mode == m) && mode != m) setSurfaces({static_cast<size_t>(selected)}, m);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", kSurfHelp[m]);
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("All Visible Meshes", on)) {
            const std::vector<size_t> all = surfaceCandidates();
            ImGui::TextDisabled("%zu meshes (hidden ones are left out)", all.size());
            if (ImGui::MenuItem("Make Surfaces")) setSurfaces(all, kSurfSolid);
            ImGui::Separator();
            if (ImGui::MenuItem("Remove Mesh Surfaces")) {
                pushWorldUndo();
                auto& cs = scene->world.colliders;
                cs.erase(std::remove_if(cs.begin(), cs.end(), [](const WorldCollider& c) { return !c.mesh.empty(); }), cs.end());
                worldReplaced();
                wKind = wIndex = -1;
            }
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Auto-generate Navmesh", nullptr, false, on)) autoGenerate();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Bakes where you can walk from everything solid in the home and saves it with it:\nfloors with headroom you can reach from the start; furniture, plants and walls block; seams are bridged.\nObject Surfaces (Surface, Walk through) override it. Settings: Properties \u203a World.");
        if (ImGui::MenuItem("Delete Navmesh", nullptr, false, on)) resetWalk();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", kResetWalkTip);
        ImGui::Separator();
        if (ImGui::MenuItem("Edit Navmesh", "Tab", false, on)) editNavmesh();
        if (ImGui::MenuItem("Draw Navmesh", nullptr, navDrawing, on)) { if (navDrawing) stopNavDraw(); else startNavDraw(); }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Draw a piece of navmesh by points: click corner by corner on the floor, the first one again to close it");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", kMakeNavmeshTip);
        if (ImGui::MenuItem("Use Meta's Navmesh", nullptr, false, on && hasMetaNavmesh(*scene, scene->world))) useMetaNavmesh();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Back to the navmesh this home's makers shipped (Meta's floor), in place of yours");
        if (ImGui::MenuItem("Add Navmesh", nullptr, false, on)) addNavmesh();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("A new 2 m square of navmesh on the floor where you're looking: Tab edits its corners");
        ImGui::Separator();
        if (ImGui::BeginMenu("Show/Hide", on)) {
            if (ImGui::MenuItem("Hide Selected", "H", false, selected >= 0)) toggleHidden(selected);
            if (ImGui::MenuItem("Reveal Hidden", "Alt+H")) unhideAll();
            if (ImGui::MenuItem("Show Only Selected", "Numpad /", isolating, isolating || selected >= 0 || wKind >= 0)) toggleIsolate();
            ImGui::EndMenu();
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Delete", "X", false, selected >= 0 || wKind >= 0)) { if (wKind >= 0) deleteWorld(); else deleteSelected(); }
        if (ImGui::MenuItem("Clear World Layer", nullptr, false, on && !scene->world.empty())) {
            pushWorldUndo(); scene->world = HomeWorld{}; scene->world.origin = "studio"; worldReplaced(); wKind = wIndex = -1;
        }
    }

    // The viewport's shading and overlays, at the right of its header: the world layer (and its kinds), then the
    // view: Material (the home as the headset draws it), Solid (each mesh its colour), Wireframe; the rest in ▾.
    void viewportHeaderRight() {
        const float fh = ImGui::GetFrameHeight();
        const float w = fh * 1.2f;
        const float total = w * 5 + 14 * scale;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8 * scale, ImGui::GetWindowContentRegionMax().x - total));
        auto iconToggle = [&](const char* id, bool on, const char* tip, auto&& draw) {
            ImGui::PushStyleColor(ImGuiCol_Button, hex(on ? kBlue : kWidget));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hex(on ? kBlueHover : kWidgetHover));
            const bool hit = ImGui::Button(id, ImVec2(w, fh));
            ImGui::PopStyleColor(2);
            const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            draw(ImGui::GetWindowDrawList(), ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), fh * 0.3f);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
            ImGui::SameLine(0, 1);
            return hit;
        };
        ImDrawList* dl = ImGui::GetWindowDrawList();
        (void)dl;
        if (iconToggle("##ovl", showWorld, "World layer (W): spawns, seats, surfaces, walls and the navmesh over the view\nRight-click: which kinds",
                       [&](ImDrawList* d, ImVec2 c, float r) {   // stacked layers
                           for (int k = 1; k >= -1; --k) {
                               const float y = c.y + k * r * 0.45f;
                               d->AddQuadFilled(ImVec2(c.x - r, y), ImVec2(c.x, y - r * 0.5f), ImVec2(c.x + r, y), ImVec2(c.x, y + r * 0.5f), col(0xffffff, k == -1 ? 1.0f : 0.55f));
                           }
                       }))
            showWorld = !showWorld;
        if (ImGui::BeginPopupContextItem("##ovlkinds")) {
            ImGui::TextDisabled("Overlays");
            ImGui::Separator();
            for (int k = 0; k < kShowCats; ++k) {
                if (k == kShowUnreached) continue;
                ImGui::PushStyleColor(ImGuiCol_Text, hex(kShowColors[k]));
                ImGui::MenuItem(kShowNames[k], nullptr, &showCat[k]);
                ImGui::PopStyleColor();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("The Home's Meshes", nullptr, showMeshes)) { showMeshes = !showMeshes; refreshVisibility(); }
            ImGui::EndPopup();
        }
        {   // a divider: the overlay toggle is one thing, the shading modes another
            ImGui::SameLine(0, gap());
            const ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, p.y + 4 * scale), ImVec2(p.x, p.y + fh - 4 * scale), col(kLine));
            ImGui::SameLine(0, gap());
        }
        // Blender's shading spheres: wire, solid, material
        auto sphere = [&](ImDrawList* d, ImVec2 c, float r, int kind) {
            if (kind == 0) {
                d->AddCircle(c, r, col(0xffffff), 20, 1.2f * scale);
                d->AddEllipse(c, ImVec2(r * 0.45f, r), col(0xffffff), 0, 16, 1.0f * scale);
                d->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), col(0xffffff), 1.0f * scale);
            } else if (kind == 1) {
                d->AddCircleFilled(c, r, col(0xb8b8b8), 20);
                d->AddCircleFilled(ImVec2(c.x - r * 0.3f, c.y - r * 0.3f), r * 0.45f, col(0xe8e8e8), 16);
            } else {
                d->AddCircleFilled(c, r, col(0x6f8fbf), 20);
                d->AddCircleFilled(ImVec2(c.x + r * 0.15f, c.y + r * 0.15f), r * 0.75f, col(0x4d6a99), 16);
                d->AddCircleFilled(ImVec2(c.x - r * 0.35f, c.y - r * 0.35f), r * 0.25f, col(0xffffff), 12);
            }
        };
        auto shade = [&](const char* id, int v, const char* tip, int kind) {
            const bool off = v == HslRenderer::kViewWireframe && !renderer.wireframeAvailable();
            ImGui::BeginDisabled(off);
            if (iconToggle(id, debugView == v, off ? "This GPU can't draw lines." : tip,
                           [&](ImDrawList* d, ImVec2 c, float r) { sphere(d, c, r * 1.25f, kind); })) {
                debugView = v; renderer.setDebugView(v); debugView = renderer.debugView();
            }
            ImGui::EndDisabled();
        };
        shade("##shWire", HslRenderer::kViewWireframe, "Wireframe: every triangle edge over the home", 0);
        shade("##shSolid", HslRenderer::kViewMeshes, "Solid: each mesh in its own colour, shaded by its slope", 1);
        shade("##shMat", 0, "Material: the home as the headset draws it", 2);
        ImGui::PushStyleColor(ImGuiCol_Button, hex(kWidget));
        if (ImGui::Button("\u25be##shMore", ImVec2(fh * 0.8f, fh))) ImGui::OpenPopup("##shading");
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Shading: GPU cost, overdraw, what's left out");
        if (ImGui::BeginPopup("##shading")) {
            ImGui::TextDisabled("Viewport Shading");
            ImGui::Separator();
            static const char* views[] = {"Material", "Wireframe", "Solid", "GPU Cost", "Overdraw"};
            static const char* tips[] = {"The home as the headset draws it.", "Every triangle edge over the home: see-through meshes blue, cut-out green.",
                                         "Each mesh in its own colour, shaded by its slope: no textures or lighting.",
                                         "Tinted by what each mesh costs this PC's GPU: green cheap, yellow, red costly. The Home Report lists the costliest.",
                                         "Everything added up, nothing hidden: bright where many surfaces cover the same pixels."};
            for (int v = 0; v < HslRenderer::kDebugViews; ++v) {
                const bool off = v == HslRenderer::kViewWireframe && !renderer.wireframeAvailable();
                if (ImGui::MenuItem(views[v], nullptr, debugView == v, !off)) { debugView = v; renderer.setDebugView(v); debugView = renderer.debugView(); }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", off ? "This GPU can't draw lines." : tips[v]);
            }
            ImGui::Separator();
            if (ImGui::BeginMenu("Leave Out")) {
                static const char* parts[] = {"See-through Surfaces", "Cut-out Surfaces", "Sky", "Animated Meshes"};
                for (int b = 0; b < 4; ++b) {
                    const unsigned bit = 1u << b;
                    if (ImGui::MenuItem(parts[b], nullptr, (debugHide & bit) != 0)) { debugHide ^= bit; renderer.debugHide = debugHide; }
                }
                ImGui::EndMenu();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Show What Was Trimmed", nullptr, showTrimmed, scene != nullptr)) { showTrimmed = !showTrimmed; walkGuideDirty = true; }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Red: what World > Trim What Can't Be Seen took out, where it was. None of it shows from anywhere you\n"
                                  "can stand: fly behind walls, under floors or outside the home to see it.");
            ImGui::EndPopup();
        }
    }

    // ── The areas ──
    // Blender's areas have rounded corners over the gutter: the gutter's colour filled into each corner of `a`..`b`
    // (bits: 1 top-left, 2 top-right, 4 bottom-left, 8 bottom-right), on top of whatever was drawn there.
    void roundCorners(ImDrawList* dl, ImVec2 a, ImVec2 b, int corners) {
        const float r = 6 * scale;
        const ImU32 c = col(kSplit);
        const ImVec2 k[4] = {a, ImVec2(b.x, a.y), ImVec2(a.x, b.y), b};
        for (int i = 0; i < 4; ++i) {
            if (!(corners & (1 << i))) continue;
            const float sx = (i & 1) ? -1.0f : 1.0f, sy = (i & 2) ? -1.0f : 1.0f;   // into the area
            dl->PathLineTo(k[i]);
            const ImVec2 centre(k[i].x + sx * r, k[i].y + sy * r);
            const float a0 = std::atan2(-sy, 0.0f), a1 = std::atan2(0.0f, -sx);   // from the edge along y to the edge along x
            dl->PathArcTo(centre, r, a0, a0 + std::remainder(a1 - a0, 2 * kPi), 8);
            dl->PathFillConcave(c);
        }
    }
    void endArea() {
        ImGuiWindow* w = ImGui::GetCurrentWindow();
        roundCorners(ImGui::GetWindowDrawList(), w->Pos, ImVec2(w->Pos.x + w->Size.x, w->Pos.y + w->Size.y), 15);
        ImGui::End();
    }
    // The bottom corners again from inside a child that fills the area's bottom (children draw over their window).
    void roundAreaBottom(int corners) {
        const ImGuiWindow* root = ImGui::GetCurrentWindow()->RootWindow;   // the area's own window
        roundCorners(ImGui::GetWindowDrawList(), root->Pos, ImVec2(root->Pos.x + root->Size.x, root->Pos.y + root->Size.y), corners);
    }

    // A dropdown in a header: as wide as its longest choice needs.
    bool headerDropdown(const char* id, const char* value, float width) {
        ImGui::SetNextItemWidth(width);
        return ImGui::BeginCombo(id, value);
    }

    // Begins an editor's area: its window docked in the dockspace, its header in the menu bar. False: not shown.
    bool beginArea(Editor e) {
        const int k = static_cast<int>(e);
        if (!editorShown[k]) return false;
        if (editorDockNext[k]) { ImGui::SetNextWindowDockID(editorDockNext[k], ImGuiCond_Always); editorDockNext[k] = 0; }
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7 * scale, 4 * scale));   // the header's height: Blender's 26 px
        ImGui::PushStyleColor(ImGuiCol_MenuBarBg, hex(kHeader));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, hex(e == Editor::Outliner ? kList : kPanel));
        const bool visible = ImGui::Begin(kEditorWindow[k], nullptr, ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar |
                                                                   ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(2);
        editorDock[k] = ImGui::GetWindowDockID();
        areaCentre[k] = ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowWidth() * 0.5f, ImGui::GetWindowPos().y + ImGui::GetWindowHeight() * 0.5f);
        if (!visible) { ImGui::End(); return false; }
        if (ImGui::BeginMenuBar()) {
            editorButton(e);
            switch (e) {
                case Editor::Viewport: viewportHeader(); break;
                case Editor::Outliner: outlinerHeader(); break;
                case Editor::Properties: propertiesHeader(); break;
                case Editor::Timeline: timelineHeader(); break;
                default: break;
            }
            ImGui::EndMenuBar();
        }
        return true;
    }

    void viewportHeader() {
        {   // the mode: arranging things, or painting walkable floor onto one
            const char* mode = tool == Tool::DrawFloor ? drawWhatName(drawWhat) : "Arrange";
            ImGui::PushStyleColor(ImGuiCol_FrameBg, hex(kWidget));
            if (headerDropdown("##mode", mode, ImGui::CalcTextSize("Draw Floor").x + 30 * scale)) {
                if (ImGui::Selectable("Arrange", tool != Tool::DrawFloor)) { if (tool == Tool::DrawFloor) tool = Tool::Move; }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Select, move, turn and scale objects and world items");
                for (int k = 0; k < 3; ++k) {
                    const DrawWhat d = static_cast<DrawWhat>(k);
                    if (ImGui::Selectable(drawWhatName(d), tool == Tool::DrawFloor && drawWhat == d)) { tool = Tool::DrawFloor; drawWhat = d; }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", d == DrawWhat::Floor ? "Paint walkable floor onto any surface, or erase it (B)"
                                                : d == DrawWhat::Wall ? "Drag a line on the floor to stand an invisible wall along it (B again)"
                                                                      : "Click or drag along a sofa or bench to place seats (B again)");
                }
                ImGui::EndCombo();
            }
            ImGui::PopStyleColor();
        }
        if (ImGui::BeginMenu("View")) { viewMenu(); ImGui::EndMenu(); }
        if (ImGui::BeginMenu("Select")) { selectMenu(); ImGui::EndMenu(); }
        if (ImGui::BeginMenu("Add")) { addMenuItems(); ImGui::EndMenu(); }
        if (ImGui::BeginMenu("Object")) { objectMenuItems(); ImGui::EndMenu(); }
        {   // transform orientation, centred-ish as Blender's
            ImGui::SameLine(0, gapGroup());
            if (headerDropdown("##orient", localSpace ? "Local" : "Global", ImGui::CalcTextSize("Global").x + 30 * scale)) {
                if (ImGui::Selectable("Global", !localSpace)) localSpace = false;
                if (ImGui::Selectable("Local", localSpace)) localSpace = true;
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Transform orientation: the gizmo along the world's axes, or the object's own");
        }
        viewportHeaderRight();
    }

    void outlinerHeader() {
        if (headerDropdown("##display", byFileLayout ? "As in the File" : "By Kind", ImGui::CalcTextSize("As in the File").x + 30 * scale)) {
            if (ImGui::Selectable("As in the File", byFileLayout)) byFileLayout = true;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Folders as the home's file lays them out");
            if (ImGui::Selectable("By Kind", !byFileLayout)) byFileLayout = false;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Folders by kind: Architecture, Furniture & Props, Plants\u2026");
            ImGui::EndCombo();
        }
        ImGui::SetNextItemWidth(std::max(60.0f, ImGui::GetContentRegionAvail().x - 4 * scale));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, hex(kBar));
        ImGui::InputTextWithHint("##filter", "\u2315  Filter", filter, sizeof filter);
        ImGui::PopStyleColor();
    }

    // Properties' header: the open tab's name and, as Blender's, a search field (panels and settings by name).
    void propertiesHeader() {
        ImGui::TextDisabled("%s", tabName(inspectorTab));
        ImGui::SameLine(0, gap());
        ImGui::SetNextItemWidth(std::clamp(ImGui::GetContentRegionAvail().x - (searching() ? ImGui::GetFrameHeight() + 8 * scale : 4 * scale), 40 * scale, 240 * scale));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, hex(kBar));
        ImGui::InputTextWithHint("##propsearch", "⌕  Search", propSearch, sizeof propSearch);
        ImGui::PopStyleColor();
        tip("Find a panel or a setting by its name in the open tab");
        if (searching()) {
            ImGui::SameLine(0, 2 * scale);
            if (ImGui::Button("✕##clearsearch", ImVec2(ImGui::GetFrameHeight(), 0))) propSearch[0] = 0;
            tip("Clear the search");
        }
    }

    void timelineHeader() {
        if (ImGui::BeginMenu("Playback")) {
            if (ImGui::MenuItem(animPlaying ? "Pause" : "Play", "Space")) animPlaying = !animPlaying;
            if (ImGui::MenuItem("Jump to Start", "Shift+Left")) { animTime = 0; animTick = std::chrono::steady_clock::now(); }
            if (ImGui::MenuItem("Jump to End", "Shift+Right")) { animTime = animLength; animTick = std::chrono::steady_clock::now(); }
            ImGui::Separator();
            const bool muted = g_audioMuted.load();
            if (ImGui::MenuItem("Sound", nullptr, !muted)) g_audioMuted.store(!muted);
            ImGui::EndMenu();
        }
        const float fh = ImGui::GetFrameHeight();
        const float mid = (ImGui::GetWindowContentRegionMax().x - fh * 3.3f) * 0.5f;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8 * scale, mid));
        auto transport = [&](const char* id, ToolIcon ic, const char* tip) {
            const bool hit = ImGui::Button(id, ImVec2(fh * 1.1f, fh));
            const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            drawToolIcon(ImGui::GetWindowDrawList(), ic, ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), fh * 0.5f, col(kText));
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
            ImGui::SameLine(0, 1);
            return hit;
        };
        ImGui::BeginDisabled(!scene);
        if (transport("##start", ToolIcon::SkipStart, "Jump to the start (Shift+Left)")) { animTime = 0; animTick = std::chrono::steady_clock::now(); }
        if (transport("##play", animPlaying ? ToolIcon::Pause : ToolIcon::Play, animPlaying ? "Pause the home's animations (Space)" : "Play the home's animations (Space)"))
            animPlaying = !animPlaying;
        if (transport("##end", ToolIcon::SkipEnd, "Jump to the end (Shift+Right)")) { animTime = animLength; animTick = std::chrono::steady_clock::now(); }
        ImGui::EndDisabled();
        // the right: the time now, and the sound
        const bool muted = g_audioMuted.load();
        const bool playing = ambience.ok || addedSound.ok;
        char now[48];
        std::snprintf(now, sizeof now, "%.1f / %.1f s", animTime, animLength);
        const float tw = ImGui::CalcTextSize(now).x + fh * 1.4f + 12 * scale;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8 * scale, ImGui::GetWindowContentRegionMax().x - tw));
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", now);
        ImGui::SameLine(0, gapTight());
        ImGui::BeginDisabled(!playing);
        if (ImGui::Button("##sound", ImVec2(fh * 1.2f, fh))) g_audioMuted.store(!muted);
        {
            const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            drawToolIcon(ImGui::GetWindowDrawList(), playing && !muted ? ToolIcon::Sound : ToolIcon::Muted, ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), fh * 0.55f, col(kText));
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", addedSound.ok ? (muted ? "Sound off \u00b7 click to hear it" : "Your background sound (and the home's own) \u00b7 click to mute")
                                  : ambience.ok ? (muted ? "Sound off \u00b7 click to hear it" : "The home's ambience \u00b7 click to mute")
                                  : scene && !scene->ambientOgg.empty() ? "The ambience couldn't be played (no audio device?) \u2014 see studio.log"
                                                                       : "This home ships no ambience");
    }

    // The Timeline's body: a ruler in seconds, the playhead (blue, its time in a box at the top), click or drag to
    // scrub through the home's animation loop.
    void timelineBody() {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 a = ImGui::GetCursorScreenPos(), avail = ImGui::GetContentRegionAvail();
        const ImVec2 b(a.x + avail.x, a.y + avail.y);
        if (avail.x < 20 || avail.y < 10) return;
        const float pad = 14 * scale, x0 = a.x + pad, x1 = b.x - pad, rulerH = ImGui::GetFrameHeight();
        dl->AddRectFilled(a, b, col(kList));
        dl->AddRectFilled(a, ImVec2(b.x, a.y + rulerH), col(kHeader));
        if (!scene) {   // no home open: an empty timeline with a quiet hint — no ruler, no stray "0"
            const char* hint = "Open a home to see its animation";
            const ImVec2 ts = ImGui::CalcTextSize(hint);
            dl->AddText(ImVec2((a.x + b.x) * 0.5f - ts.x * 0.5f, a.y + rulerH + (b.y - a.y - rulerH - ts.y) * 0.5f), col(kDim), hint);
            return;
        }
        const float len = std::max(0.1f, animLength);
        // the loop's range, lighter
        dl->AddRectFilled(ImVec2(x0, a.y + rulerH), ImVec2(x1, b.y), col(kListAlt));
        // ticks: every second, a label where they fit
        const float pxPerS = (x1 - x0) / len;
        float stepS = 1;
        for (float st : {1.0f, 2.0f, 5.0f, 10.0f, 15.0f, 30.0f, 60.0f, 120.0f}) { stepS = st; if (st * pxPerS >= 46 * scale) break; }
        for (float t = 0; t <= len + 1e-3f; t += stepS) {
            const float x = x0 + t * pxPerS;
            dl->AddLine(ImVec2(x, a.y + rulerH), ImVec2(x, b.y), col(kList), 1.0f);
            char lb[16];
            std::snprintf(lb, sizeof lb, "%g", t);
            const ImVec2 ts = ImGui::CalcTextSize(lb);
            dl->AddText(ImVec2(x - ts.x * 0.5f, a.y + (rulerH - ts.y) * 0.5f), col(kDim), lb);
        }
        ImGui::SetCursorScreenPos(a);
        ImGui::InvisibleButton("##scrub", avail);
        if (scene && ImGui::IsItemActive()) {
            animTime = std::clamp((ImGui::GetIO().MousePos.x - x0) / pxPerS, 0.0f, len);
            animTick = std::chrono::steady_clock::now();
        }
        if (!scene) return;
        const float px = x0 + std::clamp(animTime, 0.0f, len) * pxPerS;
        dl->AddLine(ImVec2(px, a.y + rulerH), ImVec2(px, b.y), col(kBlue), 2.0f * scale);
        char now[16];
        std::snprintf(now, sizeof now, "%.1f", animTime);
        const ImVec2 ts = ImGui::CalcTextSize(now);
        const ImVec2 ba(px - ts.x * 0.5f - 6 * scale, a.y + 2 * scale), bb(px + ts.x * 0.5f + 6 * scale, a.y + rulerH - 2 * scale);
        dl->AddRectFilled(ba, bb, col(kBlue), 4 * scale);
        dl->AddText(ImVec2(px - ts.x * 0.5f, a.y + (rulerH - ts.y) * 0.5f), col(kOnBlue), now);
    }

    // ── The 3D Viewport's overlays: the toolbar (T), the navigation buttons, the view's name, the sidebar (N) ──
    void viewportToolbar() {
        if (!showToolbar || !scene) return;
        const float side = 32 * scale, gap = 2 * scale, pad = 3 * scale;
        const int n = 4;
        const ImVec2 a(viewPos.x + 6 * scale, viewPos.y + 6 * scale);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(a, ImVec2(a.x + side + pad * 2, a.y + n * side + (n - 1) * gap + pad * 2 + 6 * scale), col(kToolBg, 0.92f), 6 * scale);
        ImGui::SetCursorScreenPos(ImVec2(a.x + pad, a.y + pad));
        struct T { const char* id; ToolIcon icon; Tool t; const char* tip; };
        static const T tools[] = {{"##tMove", ToolIcon::Move, Tool::Move, "Move (G) \u00b7 hold Ctrl to snap"},
                                  {"##tRotate", ToolIcon::Rotate, Tool::Rotate, "Rotate (R) \u00b7 hold Ctrl to snap 15\u00b0"},
                                  {"##tScale", ToolIcon::Scale, Tool::Scale, "Scale (S) \u00b7 hold Ctrl to snap"}};
        for (const T& t : tools) if (toolbarButton(t.id, t.icon, tool == t.t, t.tip, side)) tool = t.t;
        ImGui::SetCursorScreenPos(ImVec2(a.x + pad, ImGui::GetCursorScreenPos().y + 6 * scale));
        {   // Draw: what it draws now (B again: floor, wall, seats)
            const char* help = drawWhat == DrawWhat::Wall ? " (B) \u00b7 drag a line on the floor: an invisible wall stands along it\nB again: Draw Seats"
                             : drawWhat == DrawWhat::Seat ? " (B) \u00b7 press where the seat goes and drag the way it faces (a click faces you)\n" FS_MOD_KEY "+drag: a row of seats along a line \u00b7 B again: Draw Floor"
                                                          : " (B) \u00b7 paint walkable floor on any surface, through grass and plants\nShapes (Q): round or square brush, rectangle, polygon \u00b7 Shift erases \u00b7 B again: Draw Wall";
            const std::string tip = std::string(drawWhatName(drawWhat)) + help;
            if (toolbarButton("##tFloor", ToolIcon::DrawFloor, tool == Tool::DrawFloor, tip.c_str(), side, kGo)) tool = Tool::DrawFloor;
        }
    }

    bool toolbarButton(const char* id, ToolIcon icon, bool on, const char* tip, float side, uint32_t onColor = kBlue) {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const bool clicked = ImGui::InvisibleButton(id, ImVec2(side, side));
        const bool hot = ImGui::IsItemHovered();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (on || hot) dl->AddRectFilled(p, ImVec2(p.x + side, p.y + side), col(on ? onColor : kToolHover), 4 * scale);
        drawToolIcon(dl, icon, ImVec2(p.x + side * 0.5f, p.y + side * 0.5f), side * 0.52f, col(on ? 0xffffff : hot ? kText : 0xc8c8c8));
        if (hot) ImGui::SetTooltip("%s", tip);
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + side + 2 * scale));
        return clicked;
    }

    float sidebarWidth() const { return showSidebar && scene ? 250 * scale : 0.0f; }

    // Under the axes, Blender's navigation buttons: drag the magnifier to zoom, the hand to pan; the person: the
    // player's view; the corners: frame everything.
    void viewportNavigation(const float* pose, float ty) {
        if (!scene) return;
        const float r = 14 * scale, x = viewPos.x + viewSize.x - sidebarWidth() - 52 * scale;
        float y = viewPos.y + 100 * scale;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImGuiIO& io = ImGui::GetIO();
        auto button = [&](const char* id, ToolIcon ic, const char* tip) {
            ImGui::SetCursorScreenPos(ImVec2(x - r, y - r));
            ImGui::InvisibleButton(id, ImVec2(r * 2, r * 2));
            const bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
            dl->AddCircleFilled(ImVec2(x, y), r, col(hot ? 0x5a5a5a : 0x000000, hot ? 0.8f : 0.22f), 24);
            drawToolIcon(dl, ic, ImVec2(x, y), r * 1.1f, col(0xe0e0e0));
            if (ImGui::IsItemHovered() && !ImGui::IsItemActive()) ImGui::SetTooltip("%s", tip);
            y += r * 2 + 6 * scale;
        };
        button("##navZoom", ToolIcon::Zoom, "Zoom: drag up and down");
        if (ImGui::IsItemActive()) cam.dist = std::clamp(cam.dist * std::pow(1.01f, io.MouseDelta.y), 0.05f, 5000.0f);
        button("##navPan", ToolIcon::Pan, "Pan: drag");
        if (ImGui::IsItemActive()) {
            const float k = cam.dist * 2 * ty / std::max(1.0f, viewSize.y);
            for (int i = 0; i < 3; ++i) cam.pivot[i] += (-io.MouseDelta.x * pose[i] + io.MouseDelta.y * pose[4 + i]) * k;
        }
        button("##navPlayer", ToolIcon::PlayerView, "Player view (Numpad 0): from the middle of the home, at head height");
        if (ImGui::IsItemClicked()) cam.playerView();
        button("##navAll", ToolIcon::FrameAll, "Frame everything (Home)");
        if (ImGui::IsItemClicked()) frameAll();
    }

    // Top-left over the view: a small chip naming the home and what's selected (and the view when it's special).
    void viewportInfo() {
        if (!scene) return;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        std::string what = shownName();
        if (selected >= 0) what += "  \u203a  " + objects[selected].label;
        else if (wKind >= 0 && wIndex >= 0 && wIndex < worldCount(wKind)) what += "  \u203a  " + worldName(wKind, wIndex);
        if (isolating) what += "   (only this)";
        if (flying) what += "   \u00b7 flying";
        const ImVec2 ts = ImGui::CalcTextSize(what.c_str());
        const ImVec2 a(viewPos.x + (showToolbar ? 52 * scale : 10 * scale), viewPos.y + 8 * scale);
        dl->AddRectFilled(a, ImVec2(a.x + ts.x + 20 * scale, a.y + ts.y + 8 * scale), col(kToolBg, 0.82f), (ts.y + 8 * scale) * 0.5f);
        dl->AddCircleFilled(ImVec2(a.x + 9 * scale, a.y + (ts.y + 8 * scale) * 0.5f), 2.5f * scale, col(kAccent));
        dl->AddText(ImVec2(a.x + 15 * scale, a.y + 4 * scale), col(kText), what.c_str());
    }

    // The sidebar (N): Item (the selection's settings), Tool (the active tool's), View (the camera's). Its tabs run
    // down its right edge, as Blender's.
    void viewportSidebar() {
        const float w = sidebarWidth();
        if (w <= 0) return;
        const float tabW = 22 * scale;
        const ImVec2 a(viewPos.x + viewSize.x - w, viewPos.y + 4 * scale), b(viewPos.x + viewSize.x - 4 * scale, viewPos.y + viewSize.y - 4 * scale);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(a, ImVec2(b.x - tabW, b.y), col(kPanel, 0.96f), 6 * scale);
        static const char* tabs[] = {"Item", "Tool", "View"};
        float ty = a.y + 6 * scale;
        for (int t = 0; t < 3; ++t) {   // the tab labels, written upwards
            const ImVec2 ts = ImGui::CalcTextSize(tabs[t]);
            const ImVec2 ta(b.x - tabW, ty), tb(b.x, ty + ts.x + 16 * scale);
            ImGui::SetCursorScreenPos(ta);
            ImGui::PushID(t);
            if (ImGui::InvisibleButton("##sbtab", ImVec2(tb.x - ta.x, tb.y - ta.y))) sidebarTab = t;
            ImGui::PopID();
            const bool on = sidebarTab == t, hot = ImGui::IsItemHovered();
            dl->AddRectFilled(ta, tb, col(on ? kPanel : hot ? kWidget : kHeader, 0.96f), 4 * scale, ImDrawFlags_RoundCornersRight);
            const int v0 = dl->VtxBuffer.Size;
            dl->AddText(ImVec2(0, 0), col(on ? kStrong : kDim), tabs[t]);
            for (int v = v0; v < dl->VtxBuffer.Size; ++v) {   // turn it 90 degrees anticlockwise into the tab
                ImDrawVert& vx = dl->VtxBuffer[v];
                const float px = vx.pos.x, py = vx.pos.y;
                vx.pos = ImVec2(ta.x + (tabW - ts.y) * 0.5f + py, tb.y - 8 * scale - px);
            }
            ty = tb.y + 2 * scale;
        }
        ImGui::SetCursorScreenPos(ImVec2(a.x + 8 * scale, a.y + 8 * scale));
        ImGui::BeginChild("##sidebar", ImVec2(w - tabW - 16 * scale, b.y - a.y - 16 * scale), ImGuiChildFlags_None);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4 * scale, 3 * scale));
        if (sidebarTab == 0) selectionTab();
        else if (sidebarTab == 1) toolTab();   // (the same as Properties' Tool tab)
        else {
            section("VIEW");
            fieldLabel("Fly speed");
            ImGui::DragFloat("##sbFly", &flySpeed, 0.05f, 0.1f, 100.0f, "%.1f m/s");
            fieldLabel("Distance");
            ImGui::DragFloat("##sbDist", &cam.dist, 0.05f, 0.05f, 5000.0f, "%.2f m");
            section("OVERLAYS");
            ImGui::Checkbox("World layer (W)", &showWorld);
            if (ImGui::Checkbox("The home's meshes", &showMeshes)) refreshVisibility();
        }
        ImGui::PopStyleVar();
        ImGui::EndChild();
    }

    // ── Blender's keys beyond the editing ones: Shift+A adds, X asks before deleting, F3 searches every command ──
    void addPopup() {
        if (ImGui::BeginPopup("##addAtMouse")) {
            ImGui::TextDisabled("Add");
            ImGui::Separator();
            addMenuItems();
            ImGui::EndPopup();
        }
        if (ImGui::BeginPopup("##deleteAsk")) {
            ImGui::TextDisabled("OK?");
            if (ImGui::MenuItem("Delete")) {
                if (walkAreaPicked && selected < 0 && wKind < 0 && splatSel < 0) resetWalk();
                else if (wKind >= 0) deleteWorld();
                else deleteSelected();
            }
            ImGui::EndPopup();
        }
    }

    struct Command { std::string name, keys; bool enabled; std::function<void()> run; };
    std::vector<Command> commands() {
        const bool on = scene != nullptr, sel = selected >= 0 || wKind >= 0;
        std::vector<Command> c = {
            {"Open", "Ctrl+O", true, [this] { openDialog(); }},
            {"Save", "Ctrl+S", on && !saving, [this] { saveToLibrary(); }},
            {"Export", "Ctrl+E", on && !saving, [this] { exportEnvironmentDialog(); }},
            {"Undo", "Ctrl+Z", !undo.empty(), [this] { step(undo, redo); }},
            {"Redo", "Ctrl+Shift+Z", !redo.empty(), [this] { step(redo, undo); }},
            {"Add Spawn Point", "", on, [this] { addWorld(kSpawn); }},
            {"Add Seat", "", on, [this] { addWorld(kSeat); }},
            {"Add Teleport Hotspot", "", on, [this] { addWorld(kHotspot); }},
            {"Add Surface", "", on, [this] { addWorld(kCollider); }},
            {"Add Invisible Wall", "", on, [this] { addInvisibleWall(); }},
            {"Add Gravity Zone", "", on, [this] { addGravity(WorldGravity::Direction); }},
            {"Import Models", "", on && !uploading, [this] { importModelDialog(); }},
            {"Add Vista", "", on && homePaths.size() == 1, [this] { addVistaDialog(); }},
            {"Auto-generate Navmesh", "", on, [this] { autoGenerate(); }},
            {"Delete Navmesh", "", on, [this] { resetWalk(); }},
            {"Edit Navmesh", "", on, [this] { editNavmesh(); }},
            {"Draw Navmesh", "", on, [this] { startNavDraw(); }},
            {"Use Meta's Navmesh", "", on && hasMetaNavmesh(*scene, scene->world), [this] { useMetaNavmesh(); }},
            {"Add Navmesh", "", on, [this] { addNavmesh(); }},
            {"Edit Mesh", "Tab", wKind == kCollider, [this] { toggleMeshEdit(); }},
            {"Delete", "X", sel, [this] { if (wKind >= 0) deleteWorld(); else deleteSelected(); }},
            {"Hide Selected", "H", selected >= 0, [this] { toggleHidden(selected); }},
            {"Reveal Hidden", "Alt+H", on, [this] { unhideAll(); }},
            {"Local View (Show Only Selected)", "Numpad /", on && (isolating || sel), [this] { toggleIsolate(); }},
            {"Frame Selected", "Numpad .", sel, [this] { if (wKind >= 0) frameWorld(wKind, wIndex); else frameSelected(); }},
            {"Frame All", "Home", on, [this] { frameAll(); }},
            {"Player View", "Numpad 0", on, [this] { cam.playerView(); }},
            {"Toggle World Layer", "W", on, [this] { showWorld = !showWorld; }},
            {"Toggle Toolbar", "T", true, [this] { showToolbar = !showToolbar; }},
            {"Toggle Sidebar", "N", true, [this] { showSidebar = !showSidebar; }},
            {"Toggle Maximize Area", "Ctrl+Space", true, [this] { viewMaximized = !viewMaximized; }},
            {"Move Tool", "G", on, [this] { tool = Tool::Move; }},
            {"Rotate Tool", "R", on, [this] { tool = Tool::Rotate; }},
            {"Scale Tool", "S", on, [this] { tool = Tool::Scale; }},
            {"Draw Floor", "B", on, [this] { tool = Tool::DrawFloor; drawWhat = DrawWhat::Floor; }},
            {"Draw Wall", "B, B", on, [this] { tool = Tool::DrawFloor; drawWhat = DrawWhat::Wall; }},
            {"Draw Seats", "B, B, B", on, [this] { tool = Tool::DrawFloor; drawWhat = DrawWhat::Seat; }},
            {"Play / Pause", "Space", on, [this] { animPlaying = !animPlaying; }},
            {"Send to Frame", "", on && !sending, [this] { sendToFrame(); }},
            {"Install Frame Home on the Steam Frame", "", true, [this] { openInstall(); }},
            {"New Bundle", "", !bundleBusy, [this] { newBundle(); }},
            {"Open Bundle", "", !bundleBusy, [this] { openBundleDialog(); }},
            {"Home Report", "", on, [this] { showReport = true; report.reset(); }},
            {"Preferences", "", true, [this] { showSettings = true; if (!headsetLoaded && !headsetBusy) headsetSettings(false); }},
            {"Reset Layout", "", true, [this] { layoutWanted = true; }},
            {"Controls", "F1", true, [this] { showControls = true; }},
        };
        for (int w = 0; w < kWorkspaces; ++w) c.push_back({std::string("Workspace: ") + kWorkspaceName[w], "", true, [this, w] { setWorkspace(w); }});
        return c;
    }

    void openSearch() { searchOpen = true; searchText[0] = 0; searchPick = 0; }

    void searchPopup() {
        if (searchOpen) { ImGui::OpenPopup("##search"); searchOpen = false; }
        const ImGuiIO& io = ImGui::GetIO();
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.18f), ImGuiCond_Appearing, ImVec2(0.5f, 0.0f));
        ImGui::SetNextWindowSize(ImVec2(420 * scale, 0));
        searchShowing = ImGui::BeginPopup("##search");
        if (!searchShowing) return;
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, hex(kBar));
        if (ImGui::InputTextWithHint("##q", "\u2315  Search menus", searchText, sizeof searchText)) searchPick = 0;
        ImGui::PopStyleColor();
        std::string q = searchText;
        for (char& ch : q) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        std::vector<Command> all = commands(), hits;
        for (Command& c : all) {   // every word typed is in the name
            std::string n = c.name;
            for (char& ch : n) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            bool ok = true;
            for (size_t i = 0; i < q.size() && ok;) {
                const size_t sp = q.find(' ', i);
                const std::string word = q.substr(i, sp == std::string::npos ? std::string::npos : sp - i);
                if (!word.empty() && n.find(word) == std::string::npos) ok = false;
                i = sp == std::string::npos ? q.size() : sp + 1;
            }
            if (ok && c.enabled) hits.push_back(std::move(c));
        }
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) searchPick = std::min(searchPick + 1, static_cast<int>(hits.size()) - 1);
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) searchPick = std::max(searchPick - 1, 0);
        int run = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) run = searchPick;
        for (size_t i = 0; i < hits.size() && i < 14; ++i) {
            if (ImGui::Selectable(hits[i].name.c_str(), static_cast<int>(i) == searchPick)) run = static_cast<int>(i);
            if (!hits[i].keys.empty()) {
                ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(hits[i].keys.c_str()).x);
                ImGui::TextDisabled("%s", hits[i].keys.c_str());
            }
        }
        if (hits.empty()) ImGui::TextDisabled("Nothing matches");
        if (run >= 0 && run < static_cast<int>(hits.size())) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            hits[static_cast<size_t>(run)].run();
            return;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    // ── The status bar: what the mouse buttons do (left), the scene's numbers (right) ──
    void statusBar(float y, float h) {
        ImGui::SetNextWindowPos(ImVec2(0, y));
        ImGui::SetNextWindowSize(ImVec2(ImGui::GetIO().DisplaySize.x, h));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10 * scale, (h - ImGui::GetTextLineHeight()) * 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, hex(kBar));
        ImGui::Begin("##status", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                          ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        // a little mouse with the button that does it lit
        auto mouseHint = [&](int button, const char* what) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float w = 9 * scale, hh = 13 * scale, cy = p.y + ImGui::GetTextLineHeight() * 0.5f;
            const ImVec2 a(p.x, cy - hh * 0.5f), b(p.x + w, cy + hh * 0.5f);
            dl->AddRect(a, b, col(kDim), 4 * scale, 0, 1.0f);
            const float mx = (a.x + b.x) * 0.5f, my = a.y + hh * 0.42f;
            if (button == 0) dl->AddRectFilled(ImVec2(a.x + 1, a.y + 1), ImVec2(mx, my), col(kText), 3 * scale, ImDrawFlags_RoundCornersTopLeft);
            else if (button == 1) dl->AddRectFilled(ImVec2(mx, a.y + 1), ImVec2(b.x - 1, my), col(kText), 3 * scale, ImDrawFlags_RoundCornersTopRight);
            else dl->AddRectFilled(ImVec2(mx - 1.2f * scale, a.y + 2.5f * scale), ImVec2(mx + 1.2f * scale, my - 0.5f * scale), col(kText));
            ImGui::Dummy(ImVec2(w + 4 * scale, 0));
            ImGui::SameLine(0, 0);
            ImGui::TextDisabled("%s", what);
            ImGui::SameLine(0, gapGroup());
        };
        ImGui::TextDisabled("Frame Studio %s", FRAME_VERSION);   // which build this is, bottom left
        ImGui::SameLine(0, gapGroup());
        if (scene && tool == Tool::DrawFloor) { mouseHint(0, drawWhat == DrawWhat::Floor ? "Draw floor (Shift: erase)" : drawWhat == DrawWhat::Wall ? "Draw a wall" : "Place a seat, drag to aim it (Ctrl: a row)"); mouseHint(2, "Rotate View"); mouseHint(1, "Fly"); }
        else if (scene) { mouseHint(0, "Select (drag a selected item to move it)"); mouseHint(2, "Rotate View"); mouseHint(1, "Context Menu / Fly"); }
        std::string right;
        {
            std::string saveMsg;
            { std::lock_guard<std::mutex> l(statusMutex); saveMsg = saveStatus; }
            if (!saveMsg.empty()) right += saveMsg + "  |  ";
        }
        if (!clipNote.empty() && std::chrono::steady_clock::now() - clipNoteAt < std::chrono::seconds(4)) right += clipNote + "  |  ";   // copy / paste
        if (scene) {
            size_t count = 0;
            for (const Object& o : objects) count += !o.deleted;
            char b[160];
            std::snprintf(b, sizeof b, "%zu objects  |  %.0f fps  |  ", count, ImGui::GetIO().Framerate);
            right += b;
        }
        right += "Frame: " + status();
        ImGui::SameLine(std::max(ImGui::GetCursorPosX(), ImGui::GetWindowWidth() - ImGui::CalcTextSize(right.c_str()).x - 12 * scale));
        ImGui::TextDisabled("%s", right.c_str());
        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(3);
    }

    // The window, each frame: the top bar, the areas in their dockspace (or the 3D Viewport alone, maximized), the
    // status bar, then the floating windows and popups.
    void ui() {
        freeRetiredThumbs();                        // (last frame, which may have drawn them, has been sent)
        if (selected >= 0 || wKind >= 0 || (splatSel >= 0 && static_cast<size_t>(splatSel) >= splatItems.size())) splatSel = -1;
        shortcuts();
        topBar();
        ImGuiIO& io = ImGui::GetIO();
        const float top = ImGui::GetFrameHeight() + 4 * scale, barH = ImGui::GetFrameHeight() + 2 * scale;
        const ImVec2 at(0, top), size(io.DisplaySize.x, std::max(1.0f, io.DisplaySize.y - top - barH));
        ImGui::SetNextWindowPos(at);
        ImGui::SetNextWindowSize(size);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(3 * scale, 3 * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, hex(kSplit));
        ImGui::Begin("##areas", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
        dockspaceId = ImGui::GetID("StudioAreas");
        if (layoutWanted || !ImGui::DockBuilderGetNode(dockspaceId)) {
            buildLayout(dockspaceId, ImGui::GetContentRegionAvail());
            layoutWanted = false;
        }
        ImGui::DockSpace(dockspaceId, ImVec2(0, 0), ImGuiDockNodeFlags_AutoHideTabBar | ImGuiDockNodeFlags_NoWindowMenuButton);
        ImGui::End();
        if (viewMaximized) {   // Ctrl+Space: the 3D Viewport over every other area until pressed again
            ImGui::SetNextWindowPos(ImVec2(at.x + 3 * scale, at.y + 3 * scale));
            ImGui::SetNextWindowSize(ImVec2(size.x - 6 * scale, size.y - 6 * scale));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(7 * scale, 4 * scale));
            ImGui::PushStyleColor(ImGuiCol_MenuBarBg, hex(kHeader));
            ImGui::Begin("##maximized", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoSavedSettings |
                                                 ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::PopStyleColor();
            ImGui::PopStyleVar(2);
            if (ImGui::BeginMenuBar()) {
                ImGui::PushID("max");
                const float fh = ImGui::GetFrameHeight();
                if (ImGui::Button("Back to Previous", ImVec2(0, fh))) viewMaximized = false;
                ImGui::PopID();
                viewportHeader();
                ImGui::EndMenuBar();
            }
            viewport(ImGui::GetContentRegionAvail().x, ImGui::GetContentRegionAvail().y);
            ImGui::End();
        } else {
            if (beginArea(Editor::Viewport)) { viewport(ImGui::GetContentRegionAvail().x, ImGui::GetContentRegionAvail().y); endArea(); }
            if (beginArea(Editor::Outliner)) { outliner(ImGui::GetContentRegionAvail().y); endArea(); }
            if (beginArea(Editor::Properties)) { inspector(ImGui::GetContentRegionAvail().y); endArea(); }
            if (beginArea(Editor::Timeline)) { timelineBody(); endArea(); }
        }
        statusBar(io.DisplaySize.y - barH, barH);
        addPopup();
        searchPopup();
        controlsWindow();
        updateWindow();
        settingsWindow();
        reportWindow();
        headsetDebugWindow();
        loadPrompt();
        vistaPicker();
        autoSummaryWindow();
    }

    // ── Headset > Install on Steam Frame ──
    // Puts Frame Home on the headset as its environment: SteamVR's home-app slot, which SteamVR itself runs whenever
    // no game is running (in place of the default environment, not as a game or an extra app), plus the chosen
    // environments. The headset side is frame\install.sh beside this exe, with Frame Home's arm64 binaries.

    void openInstall() { showInspectorTab(InspectorTab::Output, "Headset", "Install Frame Home"); }

    // The install list starts from the environments saved recently (once: after that it's yours).
    bool installEnvsSeeded = false;
    void seedInstallEnvs() {
        if (installEnvsSeeded) return;
        installEnvsSeeded = true;
        if (installEnvs.empty())
            for (const auto& r : recent)
                if (r.size() == 1 && isFenvPath(r[0]) && fs::exists(fs::path(widen(r[0])))) installEnvs.push_back(r[0]);
    }

    bool openHomeIsFenv() const { return homePaths.size() == 1 && isFenvPath(homePaths[0]); }

    void addInstallEnvDialog() {
        const std::vector<std::string> picked = platform::openFiles("Environments to install on the Steam Frame",
            {{"Environments and bundles", {"*.fenv", "*.fbundle"}}, {"Frame environment", {"*.fenv"}}, {"Environment bundle", {"*.fbundle"}}}, true);
        for (const auto& f : picked)
            if (std::find(installEnvs.begin(), installEnvs.end(), f) == installEnvs.end()) installEnvs.push_back(f);
    }

    // Uninstall's question: keep the environments installed (Yes), delete them too (No), or not at all (nothing).
    static std::optional<bool> askKeepEnvironments(const char* where) {
        const platform::Answer a = platform::ask("Uninstall Frame Home",
            std::string("Remove Frame Home from ") + where + "?\n\nEverything Frame Home put there goes, and SteamVR gets its own "
            "environment back.\n\nKeep the environments installed there?\n  Yes: keep them (a reinstall finds them again)\n  No: delete them too",
            true, platform::Icon::Question);
        if (a == platform::Answer::Cancel) return std::nullopt;
        return a == platform::Answer::Yes;
    }
    void startInstall(bool uninstall, bool keepEnvs = true) {
        if (installing) return;
        if (saving) { setInstallStatus("Wait for the environment being saved to finish, then install."); return; }
        if (sending) { setInstallStatus("Wait for the send to the headset to finish, then install."); return; }   // (it's copying the same file)
        saveHost();
        std::vector<std::string> envs;
        std::string openFenv;
        if (!uninstall) {
            for (const auto& e : installEnvs) if (fs::exists(fs::path(widen(e)))) envs.push_back(e);
            if (installOpenHome && scene) {
                if (openHomeIsFenv()) {
                    if (std::find(envs.begin(), envs.end(), homePaths[0]) == envs.end()) envs.insert(envs.begin(), homePaths[0]);
                } else if (!uploading) {         // the open home, saved as a .fenv for the headset
                    std::error_code ec;
                    fs::create_directories(dataDir() / L"install", ec);
                    openFenv = narrow((dataDir() / L"install" / widen(frameName(homeName + ".fenv"))).wstring());
                    fs::remove(fs::path(widen(openFenv)), ec);   // a failed save must not ship the last install's copy
                    saveEnvironment(openFenv, false);
                }
            }
        }
        if (installer.joinable()) installer.join();
        installing = true;
        const std::string host8 = hostArg();
        installer = std::thread([this, uninstall, keepEnvs, envs, openFenv, host8]() mutable {
            auto done = [&](const std::string& m) { setInstallStatus(m); installing = false; };
            const std::wstring host = widen(host8);
            const std::wstring ssh = sshTool(L"ssh") + L"-o BatchMode=yes -o ConnectTimeout=8 " + host + L" ";
            const std::wstring scp = sshTool(L"scp") + L"-q -o BatchMode=yes -o ConnectTimeout=8 ";
            const fs::path payload = exeDir() / L"frame";
            if (!uninstall && !fs::exists(payload / L"install.sh"))
                return done("Frame Home's headset files are missing: expected " + narrow((payload / L"install.sh").wstring()));
            if (!openFenv.empty()) {
                setInstallStatus("Saving the open home as an environment\u2026");
                while (saving) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                if (!fs::exists(fs::path(widen(openFenv)))) return done("Couldn't save the open home as an environment");
                envs.insert(envs.begin(), openFenv);
            }
            std::string out;
            setInstallStatus("Connecting to " + host8 + "\u2026");
            int rc = run(ssh + L"\"mkdir -p frame-home/envs frame-home/.install && uname -m\"", L"", out);
            if (rc != 0) return done("Can't reach the headset (" + host8 + "): " + lastLine(out) +
                                     (out.find("could not start") != std::string::npos ? " (install OpenSSH or Git for Windows)" : ""));
            if (lastLine(out) != "aarch64") return done(host8 + " isn't a Steam Frame (it reports " + lastLine(out) + ")");
            if (!uninstall) {
                setInstallStatus("Copying Frame Home\u2026");
                out.clear();
                rc = run(ssh + L"\"rm -rf frame-home/.install/frame\"", L"", out);
                // Relative source from its own folder: scp would read "C:\\..." as a host named C.
                if (rc == 0) rc = run(scp + L"-r frame " + host + L":frame-home/.install/", exeDir().wstring(), out);
                if (rc != 0) return done("Copying Frame Home failed: " + lastLine(out));
                for (size_t i = 0; i < envs.size(); ++i) {
                    const fs::path f = fs::path(widen(envs[i]));
                    const std::wstring name = widen(frameName(envs[i]));
                    out.clear();
                    rc = run(ssh + L"\"stat -c %s frame-home/envs/" + name + L" 2>/dev/null || echo 0\"", L"", out);
                    std::error_code ec;
                    const unsigned long long local = fs::file_size(f, ec);
                    // already there (by size; the open home was just saved, and an edit can keep its size: always sent)
                    if (rc == 0 && envs[i] != openFenv && std::strtoull(lastLine(out).c_str(), nullptr, 10) == local) continue;
                    char msg[256];
                    std::snprintf(msg, sizeof msg, "Copying %s (%zu of %zu, %.0f MB)\u2026", narrow(f.filename().wstring()).c_str(), i + 1, envs.size(), local / 1048576.0);
                    setInstallStatus(msg);
                    out.clear();
                    rc = run(scp + L"\"" + f.filename().wstring() + L"\" " + host + L":frame-home/envs/" + name + L".part", f.parent_path().wstring(), out);
                    if (rc == 0) rc = run(ssh + L"\"mv -f frame-home/envs/" + name + L".part frame-home/envs/" + name + L"\"", L"", out);
                    if (rc != 0) return done("Copying " + narrow(f.filename().wstring()) + " failed: " + lastLine(out));
                }
            }
            setInstallStatus(uninstall ? "Uninstalling Frame Home\u2026" : "Installing on the headset\u2026");
            out.clear();
            if (uninstall) {
                const std::wstring how = keepEnvs ? L"uninstall keep" : L"uninstall all";
                rc = run(ssh + L"\"if [ -f frame-home/uninstall.sh ]; then sh frame-home/uninstall.sh " + how + L"; "
                         L"elif [ -f frame-home/.install/frame/install.sh ]; then "
                         L"sed -i 's/\\r$//' frame-home/.install/frame/install.sh; sh frame-home/.install/frame/install.sh " + how + L"; "
                         L"elif [ -x frame-home/bin/frame-home ]; then frame-home/bin/frame-home --uninstall; fi\"", L"", out);
            } else {
                rc = run(ssh + L"\"sed -i 's/\\r$//' frame-home/.install/frame/install.sh; sh frame-home/.install/frame/install.sh\"", L"", out);
            }
            // The installer's own verdict (its tools' log lines can arrive after it).
            std::string msg = lastLine(out);
            if (const size_t at = out.rfind("frame-install: "); at != std::string::npos)
                msg = lastLine(out.substr(at + 15, out.find('\n', at) == std::string::npos ? std::string::npos : out.find('\n', at) - at - 15));
            if (rc != 0) return done("Failed: " + msg);
            // The first environment is the one shown (a bundle's are named once the headset unpacks it).
            const auto shown = std::find_if(envs.begin(), envs.end(), [](const std::string& e) { return !isFenvBundlePath(e); });
            if (!uninstall && shown != envs.end()) {
                out.clear();
                if (run(ssh + L"\"printf '" + widen(frameName(*shown)) + L"\\n' > frame-home/current\"", L"", out) != 0)
                    return done("Installed, but couldn't choose the first environment: " + lastLine(out));
            }
            if (msg.empty()) msg = uninstall ? "Frame Home uninstalled" : "Installed";
            msg[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(msg[0])));
            done(msg + (uninstall || envs.empty() ? "" : " (" + std::to_string(envs.size()) + (envs.size() == 1 ? " environment)" : " environments)")));
        });
    }

    // The Headset tab's install part: Frame Home onto the headset, with environments.
    // Output > Headset > Install Frame Home: what goes with it, and installing (or giving SteamVR its own back).
    void installPanel() {
        seedInstallEnvs();
        ImGui::BeginDisabled(installing);
        if (scene) {
            const std::string t = "The open home (" + homeName + ")" + (openHomeIsFenv() ? "" : ", saved as .fenv");
            fieldCheck("Open Home", &installOpenHome, t.c_str());
        }
        int remove = -1;
        for (size_t i = 0; i < installEnvs.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            fieldLabel(i ? "" : "With");
            const float x = ImGui::GetCursorPosX(), w = ImGui::GetContentRegionAvail().x, bw = ImGui::GetFrameHeight();
            ImGui::TextUnformatted(narrow(fs::path(widen(installEnvs[i])).filename().wstring()).c_str());
            tip(installEnvs[i].c_str());
            ImGui::SameLine(x + w - bw);
            if (listButton("x", "✕", "Leave it out")) remove = static_cast<int>(i);
            ImGui::PopID();
        }
        if (remove >= 0) installEnvs.erase(installEnvs.begin() + remove);
        buttonRow(3);
        if (rowButton("Add…", "A .fenv or .fbundle to install with it (none: Frame Home alone; it keeps the environments already on the headset)"))
            addInstallEnvDialog();
        if (rowButton(installing ? "Installing…###install" : "Install###install",
                      "Installs Frame Home on the headset as its environment. SteamVR runs it natively in place of the default\n"
                      "environment whenever no game is running, and brings it back when a game quits. It is not a game or an extra app.",
                      true, Look::Primary))
            startInstall(false);
        if (rowButton("Uninstall", "Removes Frame Home and everything it made from the headset and gives SteamVR its own environment\n"
                                   "back. Asks whether to keep the environments installed on it."))
            if (const std::optional<bool> keep = askKeepEnvironments("the headset")) startInstall(true, *keep);
        ImGui::EndDisabled();
        const std::string st = getInstallStatus();
        if (!st.empty()) hint(st.c_str());
    }

    // ── Bundles (Properties › Output › Bundle, the Bundle menu): several environments packed into one .fbundle ──
    // Each member stays its own environment; on the headset Frame Home unpacks a bundle into them. A member is a .fenv
    // on disk, or one inside the bundle that was opened (unpacked when it's needed: opened, saved into another bundle).
    struct BundleMember {
        std::string path;                    // the .fenv, or the opened bundle
        std::string member;                  // inside that bundle: its file there; empty for a .fenv on disk
        std::string name;                    // what the headset calls it
        uint64_t size = 0;
        VkImageView thumbView = VK_NULL_HANDLE;
        VkDescriptorSet thumb = VK_NULL_HANDLE;
        float thumbAspect = 0;               // its picture's height / width; 0: not read yet, < 0: it has none
    };
    std::vector<BundleMember> bundleMembers;
    std::string bundleFile;                  // the .fbundle opened or last saved; empty for a new one
    std::string bundleName;
    bool bundleDirty = false;
    std::thread bundler;                     // saving and unpacking, off the UI thread
    std::atomic<bool> bundleBusy{false};
    std::string bundleStatus;                // (statusMutex)
    std::vector<std::string> bundleOpenLater;   // a member unpacked to open: opened by the UI thread (statusMutex)

    void setBundleStatus(const std::string& s) { std::lock_guard<std::mutex> l(statusMutex); bundleStatus = s; }

    // Thumbnails are GPU pictures: freed together, once the frames that drew them are done. Not here: the frame
    // being built may already have drawn them (the row's ✕, the self-test after the UI), so its draw list still
    // names them. They're freed at the start of the next frame's UI, once that frame has been sent.
    struct RetiredThumb { VkDescriptorSet set; VkImageView view; };
    std::vector<RetiredThumb> retiredThumbs;
    void releaseBundleThumbs(std::vector<BundleMember>& members) {
        for (auto& m : members) {
            if (m.thumb || m.thumbView) retiredThumbs.push_back({m.thumb, m.thumbView});
            m.thumb = VK_NULL_HANDLE;
            m.thumbView = VK_NULL_HANDLE;
            m.thumbAspect = 0;
        }
    }
    void freeRetiredThumbs() {
        if (retiredThumbs.empty()) return;
        vkDeviceWaitIdle(renderer.device());
        for (const RetiredThumb& t : retiredThumbs) {
            if (t.set) ImGui_ImplVulkan_RemoveTexture(t.set);
            if (t.view) renderer.releasePicture(t.view);
        }
        retiredThumbs.clear();
    }

    // Its picture, read from the .fenv (or from inside the bundle) the first time the row is drawn, shrunk to 160 px.
    void loadBundleThumb(BundleMember& m) {
        m.thumbAspect = -1;
        FenvManifest fm;
        std::vector<uint8_t> png;
        const bool ok = m.member.empty() ? fenvReadManifest(m.path, fm, &png) : fenvBundleReadEnvironment(m.path, m.member, fm, &png);
        if (!ok || png.empty()) return;
        int w = 0, h = 0, c = 0;
        // (someone else's file: a picture of absurd size is no thumbnail, rather than gigabytes decoded on the UI thread)
        if (png.size() > 0x7fffffff || !stbi_info_from_memory(png.data(), static_cast<int>(png.size()), &w, &h, &c) || w <= 0 || h <= 0 ||
            static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > (uint64_t(1) << 26))
            return;
        unsigned char* px = stbi_load_from_memory(png.data(), static_cast<int>(png.size()), &w, &h, &c, 4);
        if (!px) return;
        const int tw = std::min(160, w), th = static_cast<int>(std::max<int64_t>(1, static_cast<int64_t>(h) * tw / std::max(1, w)));
        std::vector<u8> scaled(static_cast<size_t>(tw) * th * 4);
        for (int y = 0; y < th; ++y)
            for (int x = 0; x < tw; ++x) {   // box filter over the source pixels each covers
                const int x0 = x * w / tw, x1 = std::max(x0 + 1, (x + 1) * w / tw), y0 = y * h / th, y1 = std::max(y0 + 1, (y + 1) * h / th);
                uint32_t acc[4] = {}, n = 0;
                for (int yy = y0; yy < y1; ++yy)
                    for (int xx = x0; xx < x1; ++xx, ++n)
                        for (int k = 0; k < 4; ++k) acc[k] += px[(static_cast<size_t>(yy) * w + xx) * 4 + k];
                for (int k = 0; k < 4; ++k) scaled[(static_cast<size_t>(y) * tw + x) * 4 + k] = static_cast<u8>(k == 3 ? 255 : acc[k] / n);
            }
        stbi_image_free(px);
        m.thumbView = renderer.createPicture(scaled.data(), static_cast<uint32_t>(tw), static_cast<uint32_t>(th));
        if (!m.thumbView) return;
        m.thumb = ImGui_ImplVulkan_AddTexture(viewSampler, m.thumbView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        m.thumbAspect = static_cast<float>(th) / static_cast<float>(tw);
    }

    // Unsaved changes to the bundle: true when it's fine to drop them.
    bool confirmBundleDiscard() {
        if (!bundleDirty || bundleMembers.empty()) return true;
        const platform::Answer a = platform::ask("Frame Studio", "Save the bundle \"" + shownBundleName() + "\" first?", true);
        if (a == platform::Answer::Cancel) return false;
        if (a == platform::Answer::Yes) { saveBundleDialog(); return false; }   // saving runs in the background: try again after
        return true;
    }

    std::string shownBundleName() const { return bundleName.empty() ? std::string("New bundle") : bundleName; }

    void newBundle() {
        if (bundleBusy || !confirmBundleDiscard()) return;
        releaseBundleThumbs(bundleMembers);
        bundleMembers.clear();
        bundleFile.clear();
        bundleName.clear();
        bundleDirty = false;
        setBundleStatus("");
        showInspectorTab(InspectorTab::Output, "Bundle");
    }

    void openBundle(const std::string& path) {
        if (bundleBusy || !confirmBundleDiscard()) return;
        FenvBundleManifest bm;
        std::string err;
        if (!fenvBundleReadManifest(path, bm, &err)) {
            platform::message("Frame Studio", "Couldn't open the bundle " + narrow(fs::path(widen(path)).filename().wstring()) + (err.empty() ? "" : ": " + err),
                              platform::Icon::Warning);
            return;
        }
        releaseBundleThumbs(bundleMembers);
        bundleMembers.clear();
        for (const auto& e : bm.environments) {
            BundleMember m;
            m.path = path;
            m.member = e.file;
            m.name = e.name;
            m.size = e.size;
            bundleMembers.push_back(std::move(m));
        }
        bundleFile = path;
        bundleName = bm.name.empty() ? narrow(fs::path(widen(path)).stem().wstring()) : bm.name;
        bundleDirty = false;
        setBundleStatus("");
        showInspectorTab(InspectorTab::Output, "Bundle");
    }

    void openBundleDialog() {
        const std::vector<std::string> picked = platform::openFiles("Open an environment bundle", {{"Environment bundle", {"*.fbundle"}}}, false);
        if (!picked.empty()) openBundle(picked.front());
    }

    // Adds .fenv files (one already in the bundle isn't added twice).
    void addToBundle(const std::vector<std::string>& paths) {
        for (const auto& p : paths) {
            if (!isFenvPath(p)) continue;
            bool there = false;
            for (const auto& m : bundleMembers) there |= m.member.empty() && fs::path(widen(m.path)) == fs::path(widen(p));
            if (there) continue;
            FenvManifest fm;
            if (!fenvReadManifest(p, fm)) {
                platform::message("Frame Studio", "This isn't an environment Frame Studio can read: " + narrow(fs::path(widen(p)).filename().wstring()), platform::Icon::Warning);
                continue;
            }
            BundleMember m;
            m.path = p;
            m.name = fm.name.empty() ? narrow(fs::path(widen(p)).stem().wstring()) : fm.name;
            std::error_code ec;
            m.size = fs::file_size(fs::path(widen(p)), ec);
            bundleMembers.push_back(std::move(m));
            bundleDirty = true;
        }
        showInspectorTab(InspectorTab::Output, "Bundle");
    }

    void addToBundleDialog() {
        addToBundle(platform::openFiles("Environments to add to the bundle", {{"Frame environments", {"*.fenv"}}}, true));
    }

    // The open environment as a .fenv: the file it was opened from or last saved to.
    std::string openEnvFile() const { return openHomeIsFenv() && !inBundleScratch(homePaths[0]) ? homePaths[0] : envFile; }
    // A file in the scratch folder bundle members are unpacked into (not the user's: it's emptied when another opens).
    bool inBundleScratch(const std::string& path) const {
        const std::string rel = fs::path(widen(path)).lexically_normal().lexically_relative(bundleScratch().lexically_normal()).generic_u8string();
        return !rel.empty() && rel != "." && rel.rfind("..", 0) != 0;
    }

    void removeFromBundle(size_t i) {
        std::vector<BundleMember> gone(bundleMembers.begin() + static_cast<std::ptrdiff_t>(i), bundleMembers.begin() + static_cast<std::ptrdiff_t>(i) + 1);
        releaseBundleThumbs(gone);
        bundleMembers.erase(bundleMembers.begin() + static_cast<std::ptrdiff_t>(i));
        bundleDirty = true;
    }

    // Members inside a bundle are unpacked here when they're needed (a scratch folder, emptied each time).
    fs::path bundleScratch() const { return dataDir() / L"bundle-unpacked"; }

    // Opens one member: a .fenv straight away, one inside the bundle once it's unpacked.
    void openBundleMember(size_t i) {
        const BundleMember m = bundleMembers[i];
        if (m.member.empty()) { open({m.path}); return; }
        if (bundleBusy) return;
        if (bundler.joinable()) bundler.join();
        bundleBusy = true;
        setBundleStatus("Unpacking " + m.name + "\u2026");
        const fs::path dir = bundleScratch() / L"open";
        bundler = std::thread([this, m, dir] {
            std::error_code ec;
            fs::remove_all(dir, ec);
            fs::create_directories(dir, ec);
            std::vector<std::string> out;
            std::string err;
            if (!fenvBundleExtract(m.path, narrow(dir.wstring()), out, err, m.member) || out.empty()) setBundleStatus("Couldn't unpack " + m.name + ": " + err);
            else {
                std::lock_guard<std::mutex> l(statusMutex);
                bundleStatus.clear();
                bundleOpenLater = out;
            }
            bundleBusy = false;
        });
    }

    void saveBundleDialog() {
        if (bundleBusy || bundleMembers.empty()) return;
        const std::string name = suggestedFileName(shownBundleName());
        const std::string path = platform::saveFile("Save the bundle", name + ".fbundle", {{"Environment bundle", {"*.fbundle"}}}, "fbundle");
        if (!path.empty()) saveBundle(path);
    }

    // Packs the members into `out` in the background. Members from inside a bundle are unpacked first (the bundle
    // being replaced may be the one they're in).
    void saveBundle(const std::string& out) {
        if (bundleBusy || bundleMembers.empty()) return;
        for (const auto& m : bundleMembers) {
            std::error_code ec;
            if (m.member.empty() && fs::equivalent(fs::path(widen(m.path)), fs::path(widen(out)), ec)) {
                platform::message("Frame Studio", "The bundle can't be saved over " + narrow(fs::path(widen(out)).filename().wstring()) +
                                  ": that's one of the environments in it. Choose another name.", platform::Icon::Warning);
                return;
            }
        }
        if (bundler.joinable()) bundler.join();
        bundleBusy = true;
        const std::vector<BundleMember> members = bundleMembers;
        const std::string name = shownBundleName();
        const fs::path scratch = bundleScratch() / L"save";
        bundler = std::thread([this, members, name, out, scratch] {
            std::error_code ec;
            fs::remove_all(scratch, ec);
            std::vector<std::string> files;
            std::string err;
            for (const auto& m : members) {
                if (m.member.empty()) { files.push_back(m.path); continue; }
                setBundleStatus("Unpacking " + m.name + "\u2026");
                const fs::path dir = scratch / std::to_wstring(files.size());   // one folder each: same-named members stay apart
                fs::create_directories(dir, ec);
                std::vector<std::string> got;
                if (!fenvBundleExtract(m.path, narrow(dir.wstring()), got, err, m.member) || got.empty()) {
                    setBundleStatus("Couldn't save the bundle: unpacking " + m.name + " failed: " + err);
                    bundleBusy = false;
                    return;
                }
                files.push_back(got.front());
            }
            const bool ok = fenvBundleWrite(out, files, name, err, [this](uint64_t done, uint64_t total) {
                char msg[96];
                std::snprintf(msg, sizeof msg, "Saving the bundle\u2026 %.0f%%", total ? 100.0 * static_cast<double>(done) / static_cast<double>(total) : 100.0);
                setBundleStatus(msg);
            });
            fs::remove_all(scratch, ec);
            std::error_code sec;
            const double mb = static_cast<double>(fs::file_size(fs::path(widen(out)), sec)) / 1048576.0;
            char msg[512];
            if (ok) std::snprintf(msg, sizeof msg, "Saved %s (%zu environments, %.0f MB)", narrow(fs::path(widen(out)).filename().wstring()).c_str(), files.size(), mb);
            {
                std::lock_guard<std::mutex> l(statusMutex);
                bundleStatus = ok ? std::string(msg) : "Couldn't save the bundle: " + err;
                if (ok) bundleSavedTo = out;
            }
            bundleBusy = false;
        });
    }
    std::string bundleSavedTo;               // set by the saver (statusMutex); the UI thread then makes it the bundle's file

    // Unpacks the opened bundle into My Environments.
    void unpackBundle() {
        if (bundleBusy || bundleFile.empty() || bundleDirty) return;
        if (bundler.joinable()) bundler.join();
        bundleBusy = true;
        const std::string file = bundleFile;
        const fs::path dir = libraryDir();
        bundler = std::thread([this, file, dir] {
            std::vector<std::string> out;
            std::string err;
            const bool ok = fenvBundleExtract(file, narrow(dir.wstring()), out, err, {}, [this](uint64_t done, uint64_t total) {
                char msg[96];
                std::snprintf(msg, sizeof msg, "Unpacking\u2026 %.0f%%", total ? 100.0 * static_cast<double>(done) / static_cast<double>(total) : 100.0);
                setBundleStatus(msg);
            });
            setBundleStatus(ok ? "Unpacked into My Environments (" + std::to_string(out.size()) + (out.size() == 1 ? " environment)" : " environments)")
                               : "Couldn't unpack the bundle: " + err);
            bundleBusy = false;
        });
    }

    // The saved bundle goes onto the install list, and Output › Headset › Install Frame Home opens to install it.
    void installBundle() {
        if (bundleFile.empty() || bundleDirty) return;
        seedInstallEnvs();
        if (std::find(installEnvs.begin(), installEnvs.end(), bundleFile) == installEnvs.end()) installEnvs.push_back(bundleFile);
        showInspectorTab(InspectorTab::Output, "Headset", "Install Frame Home");
    }

    // What the background work left for the UI thread: a member to open, a bundle file saved.
    void bundleFinished() {
        std::vector<std::string> openNow;
        std::string saved;
        {
            std::lock_guard<std::mutex> l(statusMutex);
            openNow.swap(bundleOpenLater);
            saved.swap(bundleSavedTo);
        }
        if (!saved.empty()) {
            bundleFile = saved;
            bundleDirty = false;
            if (bundleName.empty()) bundleName = narrow(fs::path(widen(saved)).stem().wstring());
        }
        if (!openNow.empty()) open(openNow);
    }

    // Output > Bundle: several environments in one file, to share or install together (each stays its own
    // environment on the headset).
    void bundlePanel() {
        ImGui::BeginDisabled(bundleBusy);
        fieldLabel("Name");
        {
            char nb[128];
            std::snprintf(nb, sizeof nb, "%s", bundleName.c_str());
            if (ImGui::InputTextWithHint("##bundlename", "New bundle", nb, sizeof nb)) { bundleName = nb; bundleDirty = true; }
            tip(bundleFile.empty() ? "Not saved yet" : (bundleFile + (bundleDirty ? " (changed)" : "")).c_str());
        }
        const float thumbW = 64 * scale, rowH = std::max(thumbW * 9 / 16, ImGui::GetTextLineHeight() * 2 + 4 * scale);
        int remove = -1, openIt = -1, moveUp = -1;
        uint64_t total = 0;
        for (size_t i = 0; i < bundleMembers.size(); ++i) {
            BundleMember& m = bundleMembers[i];
            total += m.size;
            if (m.thumbAspect == 0) loadBundleThumb(m);
            ImGui::PushID(static_cast<int>(i));
            const ImVec2 a = ImGui::GetCursorScreenPos();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 t1(a.x + thumbW, a.y + rowH);
            if (m.thumb) {   // fitted into the slot, centred
                const float h = std::min(rowH, thumbW * m.thumbAspect), w = h / m.thumbAspect;
                const ImVec2 p((a.x + t1.x - w) * 0.5f, (a.y + t1.y - h) * 0.5f);
                dl->AddImage((ImTextureID)m.thumb, p, ImVec2(p.x + w, p.y + h));
            } else dl->AddRectFilled(a, t1, col(kWidget), 4 * scale);
            const float tx = t1.x + 8 * scale, lh = ImGui::GetTextLineHeight();
            const float right = ImGui::GetContentRegionMax().x + ImGui::GetWindowPos().x;
            dl->PushClipRect(ImVec2(tx, a.y), ImVec2(right - 52 * scale, a.y + rowH), true);
            dl->AddText(ImVec2(tx, a.y + rowH * 0.5f - lh - 1 * scale), col(kText), m.name.c_str());
            char sub[64];
            std::snprintf(sub, sizeof sub, "%.0f MB%s", static_cast<double>(m.size) / 1048576.0, m.member.empty() ? "" : " · in the bundle");
            dl->AddText(ImVec2(tx, a.y + rowH * 0.5f + 1 * scale), col(kDim), sub);
            dl->PopClipRect();
            ImGui::InvisibleButton("##row", ImVec2(std::max(1.0f, right - a.x - 52 * scale), rowH));
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s\n%s\nDouble-click to open it", m.name.c_str(), m.member.empty() ? m.path.c_str() : (m.path + " › " + m.member).c_str());
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) openIt = static_cast<int>(i);
            }
            ImGui::SameLine(0, gapTight());
            ImGui::BeginGroup();
            ImGui::BeginDisabled(i == 0);
            if (ImGui::SmallButton("▲")) moveUp = static_cast<int>(i);
            ImGui::EndDisabled();
            tip("Move up: the first one is the one shown after installing");
            if (ImGui::SmallButton("✕")) remove = static_cast<int>(i);
            tip("Take it out of the bundle (the file itself stays)");
            ImGui::EndGroup();
            ImGui::PopID();
        }
        if (moveUp > 0) { std::swap(bundleMembers[static_cast<size_t>(moveUp)], bundleMembers[static_cast<size_t>(moveUp) - 1]); bundleDirty = true; }
        if (remove >= 0) removeFromBundle(static_cast<size_t>(remove));
        if (openIt >= 0) openBundleMember(static_cast<size_t>(openIt));
        if (bundleMembers.empty()) hint("No environments in it yet.");
        else {
            char t[80];
            std::snprintf(t, sizeof t, "%zu environment%s · %.0f MB", bundleMembers.size(), bundleMembers.size() == 1 ? "" : "s", static_cast<double>(total) / 1048576.0);
            hint(t);
        }
        const std::string here = openEnvFile();
        buttonRow(3);
        if (rowButton("Add Open", here.empty() ? "Save it first (Ctrl+S): a bundle holds saved environments"
                                               : dirty ? "As it was last saved: save first (Ctrl+S) to include your latest changes" : here.c_str(), !here.empty()))
            addToBundle({here});
        if (rowButton("Add Mine ▾", "One of My Environments")) ImGui::OpenPopup("##mine");
        if (ImGui::BeginPopup("##mine")) {
            const std::vector<std::string> mine = libraryEnvs();
            if (mine.empty()) ImGui::TextDisabled("None yet: Save (Ctrl+S) puts what you make here");
            for (size_t r = 0; r < mine.size(); ++r) {
                ImGui::PushID(static_cast<int>(r));
                if (ImGui::MenuItem(recentDetails({mine[r]}).title.c_str())) addToBundle({mine[r]});
                ImGui::PopID();
            }
            ImGui::EndPopup();
        }
        if (rowButton("Add .fenv…", "Any saved environment file")) addToBundleDialog();
        const bool saved = !bundleFile.empty() && !bundleDirty, any = !bundleMembers.empty();
        buttonRow(4);
        if (rowButton("Save###savebundle", bundleFile.empty() ? "Save the bundle as a .fbundle" : bundleFile.c_str(), any, Look::Primary)) {
            if (bundleFile.empty()) saveBundleDialog(); else saveBundle(bundleFile);
        }
        if (rowButton("Save As…", "Save the bundle as another .fbundle", any)) saveBundleDialog();
        if (rowButton("Install…", saved ? "Adds it to Headset › Install Frame Home: Frame Home unpacks it there into its environments" : "Save the bundle first",
                      any && saved))
            installBundle();
        if (rowButton("Unpack", saved ? "Unpack it into My Environments" : "Save the bundle first", any && saved)) unpackBundle();
        ImGui::EndDisabled();
        std::string st;
        { std::lock_guard<std::mutex> l(statusMutex); st = bundleStatus; }
        if (!st.empty()) hint(st.c_str());
    }

    // A world point on the viewport (false behind the camera).
    bool screenOf(const float* p, ImVec2& out) const {
        const float ty = std::tan(kFovY * 0.5f), tx = ty * std::max(1.0f, viewSize.x) / std::max(1.0f, viewSize.y);
        float pose[16], view[16], proj[16], vp[16];
        cam.pose(pose);
        invert(pose, view);
        glProjection(tx, ty, proj);
        mul(proj, view, vp);
        float c[4];
        for (int k = 0; k < 4; ++k) c[k] = vp[k] * p[0] + vp[4 + k] * p[1] + vp[8 + k] * p[2] + vp[12 + k];
        if (c[3] < kNear) return false;
        out = ImVec2(viewPos.x + (c[0] / c[3] * 0.5f + 0.5f) * viewSize.x, viewPos.y + (0.5f - c[1] / c[3] * 0.5f) * viewSize.y);
        return true;
    }

    // Help > Controls (F1).
    void controlsWindow() {
        if (!showControls) return;
        ImGui::SetNextWindowSize(ImVec2(420 * scale, 0), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (!ImGui::Begin("Controls", &showControls, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) { ImGui::End(); return; }
        static const char* rows[][2] = {
            {"Orbit", "Middle drag, or Alt + left drag"}, {"Pan", "Shift + middle drag"}, {"Zoom", "Wheel, or Ctrl + middle drag"},
            {"Fly", "Hold right mouse + W A S D, Q / E down / up"}, {"Fly speed", "Wheel while flying, Shift = 4x"},
            {"Walk around (as on the headset)", "V: W A S D, drag to look, Shift to run, V or Esc back"},
            {"The environment's picture", "F12: frame it, Enter: take it, Esc: cancel"},
            {"Select", "Left click (viewport or explorer)"}, {"Move / Rotate / Scale", "G / R / S, hold Ctrl to snap"},
            {"Frame selected / all", "F / Home (or double-click a row)"}, {"Player view", "Numpad 0 or P"},
            {"Hide / reveal hidden", "H / Alt + H"}, {"Delete", "X (asks) or Delete"}, {"Undo / redo", "Ctrl + Z / Ctrl + Shift + Z"},
            {"Open / save edits", "Ctrl + O / Ctrl + S"}, {"Show only selected", "I (I or Esc shows everything)"},
            {"Show / hide world layer", "W (each kind: View \u203a Show, or the eyes in the explorer)"},
            {"Floor / wall from a mesh", "Properties \u203a Object \u203a Surface, or right-click it"},
            {"Every mesh walkable where flat, blocking where steep", "Object \u203a Auto-generate Navmesh"},
            {"Add at the view's centre", "Shift + A"}, {"Find any command", "F3"},
            {"Toolbar / sidebar", "T / N"}, {"Front / right / top view", "Numpad 1 / 3 / 7"},
            {"Maximize the 3D Viewport", "Ctrl + Space"}, {"Play / pause", "Space"},
            {"Deselect", "Esc or Alt + A"}};
        if (ImGui::BeginTable("keys", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
            for (const auto& r : rows) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", r[0]);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(r[1]);
            }
            ImGui::EndTable();
        }
        ImGui::End();
    }

    // Updates: checked a few seconds after start and every 6 hours (Help > Check for Updates any time); the top bar
    // shows a button when there is one. Installing happens only when asked, here.
    void updateWindow() {
        const auto now = std::chrono::steady_clock::now();
        if (!testing && !g_selfTestRun && updater::Updater::canUpdate() && now >= nextUpdateCheck) {
            nextUpdateCheck = now + std::chrono::hours(6);
            updates.check();
        }
        if (!showUpdate) return;
        ImGui::SetNextWindowSize(ImVec2(380 * scale, 0), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.4f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (!ImGui::Begin("Frame Studio Updates", &showUpdate, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking)) { ImGui::End(); return; }
        ImGui::PushTextWrapPos(360 * scale);
        if (!updater::Updater::canUpdate()) {
            ImGui::TextUnformatted("This copy of Frame Studio was built on this computer, not downloaded from GitHub, so it doesn't update itself.");
            if (ImGui::Button("Open the Downloads Page")) platform::openPath(updater::kPageUrl);
            ImGui::PopTextWrapPos();
            ImGui::End();
            return;
        }
        const updater::State s = updates.state();
        ImGui::TextUnformatted(updates.text().c_str());
        ImGui::TextDisabled("This build: %.7s", updater::kBuild);
        ImGui::Spacing();
        if (s == updater::State::Available) {
            if (ImGui::Button("Download and Install")) updates.install();
            ImGui::SameLine();
            if (ImGui::Button("Later")) showUpdate = false;
        } else if (s == updater::State::Ready) {
            if (ImGui::Button("Restart Now")) { restartAfterClose = true; if (window.requestClose) window.requestClose(); }
            ImGui::SameLine();
            if (ImGui::Button("Later")) showUpdate = false;
        } else if (s == updater::State::Failed) {
            if (ImGui::Button("Try Again")) updates.check();
            ImGui::SameLine();
            if (ImGui::Button("Open the Downloads Page")) platform::openPath(updater::kPageUrl);
        } else if (s == updater::State::Current) {
            if (ImGui::Button("Check Again")) updates.check();
        }
        ImGui::PopTextWrapPos();
        ImGui::End();
    }
};


// ── Self-test (Frame Studio.exe --selftest <home files>) ────────────────────────────────────────────
// Drives the real UI frame by frame — mouse moves, presses and drags fed to ImGui exactly like a user's, on the
// actual gizmo and viewport — and checks what changed: moving, rotating and scaling objects and world items,
// surfaces made from meshes, what is shown, undo. Writes selftest\report.txt (+ screenshots) next to the edits
// folder and quits. Nothing is saved to the home's edits.

struct SelfTest {
    Studio& a;
    std::vector<std::string> paths;
    fs::path dir;
    FILE* report = nullptr;
    int passes = 0, fails = 0;

    // Input for the coming frames: one batch per frame.
    struct In { bool move = false; ImVec2 pos; int button = -1; bool down = false; ImGuiKey key = ImGuiKey_None; bool ctrl = false; };
    std::deque<In> queue;
    ImVec2 mouse{-1, -1};

    // The script: each stage runs once its wait is over; it returns the frames to wait before the next one,
    // or -1 to run again next frame (polling).
    std::vector<std::function<int()>> stages;
    size_t stage = 0;
    int wait = 30;
    int polls = 0;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

    // Scratch shared between stages.
    std::vector<Studio::TestEye> eyes;
    int folderEye = -1, single = -1;
    int obj = -1;
    float before[16] = {}, objWorld[16] = {};
    ImVec2 probeHit{-1, -1};
    size_t collidersBefore = 0, spawnsBefore = 0, splitBefore = 0, trisBeforeTrim = 0;
    int autoCount = 0;
    std::vector<std::string> autoNames;
    std::string firstGrid;
    float wallAt[3] = {};
    std::shared_ptr<HomeWorld> worldBefore;

    bool autoCheck = false;                 // --autocheck: only what Studio does by itself, home after home
    SelfTest(Studio& app, std::vector<std::string> p, bool autoCheckOnly = false) : a(app), paths(std::move(p)), autoCheck(autoCheckOnly) {
        dir = dataDir() / L"selftest";
        std::error_code ec;
        fs::create_directories(dir, ec);
        report = platform::openFile((dir / (autoCheck ? L"autocheck.txt" : L"report.txt")).c_str(), "wb");
        a.testing = true;
        if (autoCheck) {
            log("Frame Studio: what it does by itself, checked");
            buildAutoCheck();
            return;
        }
        log("Frame Studio self-test");
        for (const auto& h : paths) log("home: %s", h.c_str());
        // A .fenv saves back into itself (Save Edits, Ctrl+S): the test works on a copy in its scratch library, so
        // the edits it makes never land in yours (and the next run starts from the same file).
        for (std::string& h : paths)
            if (isFenvPath(h)) {
                const fs::path copy = libraryDir() / fs::path(widen(h)).filename();
                fs::create_directories(copy.parent_path(), ec);
                if (fs::copy_file(fs::path(widen(h)), copy, fs::copy_options::overwrite_existing, ec)) { h = narrow(copy.wstring()); log("  (testing a copy: %s)", h.c_str()); }
            }
        build();
    }

    void log(const char* fmt, ...) {
        char b[2048];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        if (report) { std::fprintf(report, "%s\n", b); std::fflush(report); }
        std::fprintf(stderr, "[selftest] %s\n", b);
    }
    void check(bool ok, const char* what, const std::string& detail = {}) {
        (ok ? passes : fails)++;
        log("%s  %s%s%s", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : "  — ", detail.c_str());
    }
    static std::string f3(const float* v) { char b[96]; std::snprintf(b, sizeof b, "(%.3f %.3f %.3f)", v[0], v[1], v[2]); return b; }
    static float colLen(const float* m, int c) { return std::sqrt(m[c * 4] * m[c * 4] + m[c * 4 + 1] * m[c * 4 + 1] + m[c * 4 + 2] * m[c * 4 + 2]); }
    static float dist3(const float* p, const float* q) { return std::sqrt((p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2])); }

    void moveTo(ImVec2 p) { In i; i.move = true; i.pos = p; queue.push_back(i); }
    void press(bool down) { In i; i.button = 0; i.down = down; queue.push_back(i); }
    void key(ImGuiKey k, bool ctrl = false) { In i; i.key = k; i.ctrl = ctrl; queue.push_back(i); }
    void pressB(int b, bool down) { In i; i.button = b; i.down = down; queue.push_back(i); }
    void click(ImVec2 p) { moveTo(p); moveTo(p); press(true); queue.push_back(In{}); press(false); queue.push_back(In{}); }
    // A left-button drag in small steps, the way a hand does it.
    void drag(ImVec2 from, ImVec2 to, int steps = 12) {
        moveTo(from); moveTo(from);
        press(true);
        In hold; queue.push_back(hold);
        for (int k = 1; k <= steps; ++k) moveTo(ImVec2(from.x + (to.x - from.x) * k / steps, from.y + (to.y - from.y) * k / steps));
        moveTo(to);
        press(false);
        queue.push_back(In{}); queue.push_back(In{});
    }

    // Called between the backend's NewFrame and ImGui::NewFrame: these events land last, so they win.
    void inject(ImGuiIO& io) {
        io.ConfigInputTrickleEventQueue = false;
        if (mouse.x >= 0) io.AddMousePosEvent(mouse.x, mouse.y);
        if (queue.empty()) return;
        const In i = queue.front();
        queue.pop_front();
        if (i.move) { mouse = i.pos; io.AddMousePosEvent(mouse.x, mouse.y); }
        if (i.button >= 0) io.AddMouseButtonEvent(i.button, i.down);
        if (i.key != ImGuiKey_None) {
            if (i.ctrl) io.AddKeyEvent(ImGuiMod_Ctrl, true);
            io.AddKeyEvent(i.key, true);
            pendingUp.push_back({i.key, i.ctrl});
        } else {
            for (auto& u : pendingUp) { io.AddKeyEvent(u.first, false); if (u.second) io.AddKeyEvent(ImGuiMod_Ctrl, false); }
            pendingUp.clear();
        }
    }
    std::vector<std::pair<ImGuiKey, bool>> pendingUp;

    int idConflictFrames = 0;
    std::string idConflictWhere;
    std::chrono::steady_clock::time_point pollStart;   // when the stage being polled started waiting

    // After the UI of a frame.
    void afterUi() {
        if (ImGui::GetCurrentContext()->DebugDrawIdConflicts != 0) {   // ImGui's "conflicting ID" error, anywhere
            if (!idConflictFrames++) { char b[96]; std::snprintf(b, sizeof b, "first at mouse (%.0f, %.0f), stage %zu", mouse.x, mouse.y, stage); idConflictWhere = b; }
        }
        if (!queue.empty()) return;                      // input still playing
        if (wait > 0) { --wait; return; }
        if (stage >= stages.size()) return;
        if (!autoCheck && std::chrono::steady_clock::now() - started > std::chrono::minutes(6)) { check(false, "finished in time"); stage = stages.size(); finish(); return; }
        const int w = stages[stage]();
        if (w < 0) {   // still waiting: a minute, but at least 3000 frames (a software GPU draws ~30 a second, and a gizmo
                       // probe takes a frame a step); 5 minutes at most whatever the frame rate
            if (polls++ == 0) pollStart = std::chrono::steady_clock::now();
            const auto waited = std::chrono::steady_clock::now() - pollStart;
            if (autoCheck ? waited > std::chrono::minutes(20) : ((waited > std::chrono::seconds(60) && polls > 3000) || waited > std::chrono::minutes(5))) {
                check(false, "a stage timed out", std::to_string(stage)); polls = 0; ++stage;
            }
            return;
        }
        polls = 0;
        wait = w;
        ++stage;
    }

    // The whole window as shown (UI, gizmo and world overlays included).
    void screenshot(const char* name) {
        std::vector<u8> rgba;
        int w = 0, h = 0;
        if (!a.window.capture || !a.window.capture(rgba, w, h) || w < 8 || h < 8) { log("(no screenshot %s)", name); return; }
        const fs::path file = dir / widen(std::string(name) + ".png");
        const std::string path = narrow(file.wstring());
        if (FILE* f = platform::openFile(file.c_str(), "wb")) {
            stbi_write_png_to_func([](void* ctx, void* data, int size) { std::fwrite(data, 1, static_cast<size_t>(size), static_cast<FILE*>(ctx)); },
                                   f, w, h, 4, rgba.data(), w * 4);
            std::fclose(f);
        }
        log("screenshot %s", path.c_str());
    }

    // Walks the mouse outwards from the gizmo centre along `dir` until ImGuizmo reports a handle under it.
    // Stage helper: returns -1 while probing; sets probeHit (x < 0 = none) when done.
    float probeR = 0;
    ImVec2 probeC, probeD;
    void startProbe(ImVec2 c, ImVec2 d, float r0) {
        const float L = std::max(1e-3f, std::sqrt(d.x * d.x + d.y * d.y));
        probeC = c; probeD = ImVec2(d.x / L, d.y / L); probeR = r0; probeHit = ImVec2(-1, -1);
        moveTo(ImVec2(c.x + probeD.x * r0, c.y + probeD.y * r0));
        queue.push_back(In{}); queue.push_back(In{});
    }
    std::vector<ImVec2> probeDirs;                       // further directions to try when one finds nothing
    float probeR0 = 0;
    int probe() {
        if (a.gizmoHot) { probeHit = mouse; return 0; }
        probeR += 4 * a.scale;
        if (probeR > 320 * a.scale) {
            if (probeDirs.empty()) return 0;
            const ImVec2 d = probeDirs.back();
            probeDirs.pop_back();
            startProbe(probeC, d, probeR0);
            return -1;
        }
        moveTo(ImVec2(probeC.x + probeD.x * probeR, probeC.y + probeD.y * probeR));
        queue.push_back(In{}); queue.push_back(In{});    // ImGuizmo's hover is a frame behind
        return -1;
    }

    bool gizmoCentre(ImVec2& c, ImVec2& xDir, ImVec2& yDir, ImVec2& zDir) {
        float m[16];
        if (a.wKind >= 0) { if (!a.worldMatrix(a.wKind, a.wIndex, m)) return false; }
        else if (a.selected >= 0) std::memcpy(m, a.objects[a.selected].pivot, 64);
        else if (a.splatSel >= 0) std::memcpy(m, a.splatItems[a.splatSel].pivot, 64);
        else return false;
        const float o[3] = {m[12], m[13], m[14]};
        if (!a.screenOf(o, c)) return false;
        ImVec2 e;
        const float px[3] = {o[0] + 0.3f, o[1], o[2]}, py[3] = {o[0], o[1] + 0.3f, o[2]}, pz[3] = {o[0], o[1], o[2] + 0.3f};
        if (a.screenOf(px, e)) xDir = ImVec2(e.x - c.x, e.y - c.y);
        if (a.screenOf(py, e)) yDir = ImVec2(e.x - c.x, e.y - c.y);
        if (a.screenOf(pz, e)) zDir = ImVec2(e.x - c.x, e.y - c.y);
        return true;
    }

    // Probe for a handle along a screen direction, then drag it by `delta` pixels. Adds the stages.
    void gizmoDrag(const char* what, Tool tool, int axis /* 0 x, 1 y, 2 z, 3 centre, 4 rotate ring */, ImVec2 delta) {
        stages.push_back([this, tool] { a.tool = tool; a.localSpace = false; return 3; });
        stages.push_back([this, axis] {
            ImVec2 c, dx, dy, dz;
            if (!gizmoCentre(c, dx, dy, dz)) { probeHit = ImVec2(-1, -1); probeR = 1e9f; return 0; }
            const ImVec2 d = axis == 0 ? dx : axis == 1 ? dy : axis == 2 ? dz : axis == 4 ? ImVec2(0.7f, -0.7f) : ImVec2(1, 0);
            probeR0 = axis == 3 ? 0.0f : 14 * a.scale;
            probeDirs.clear();
            if (axis == 4) for (int k = 0; k < 8; ++k) probeDirs.push_back(ImVec2(std::cos(k * kPi / 4 + 0.3f), std::sin(k * kPi / 4 + 0.3f)));
            else if (axis < 3) probeDirs.push_back(ImVec2(-d.x, -d.y));
            log("  gizmo at (%.0f, %.0f), probing towards (%.1f, %.1f); view (%.0f, %.0f) %.0f x %.0f", c.x, c.y, d.x, d.y, a.viewPos.x, a.viewPos.y, a.viewSize.x, a.viewSize.y);
            startProbe(c, d, probeR0);
            return 0;
        });
        stages.push_back([this] { return probe(); });
        stages.push_back([this, what, delta] {
            if (probeHit.x < 0) {
                char st[200];
                std::snprintf(st, sizeof st, "no gizmo handle found under the mouse (world item %d #%d, object %d, tool %d, popup %s, %zu zones)", a.wKind, a.wIndex,
                              a.selected, static_cast<int>(a.tool), ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId) ? "open" : "none",
                              a.scene ? a.scene->world.gravity.size() : 0);
                check(false, what, st);
                screenshot("gizmo_not_found");
                return 0;
            }
            if (a.wKind >= 0) { float m[16]; a.worldMatrix(a.wKind, a.wIndex, m); std::memcpy(before, m, 64); }
            else if (a.splatSel >= 0) std::memcpy(before, a.splatItems[a.splatSel].pivot, 64);
            else std::memcpy(before, a.objects[a.selected].pivot, 64);
            drag(probeHit, ImVec2(probeHit.x + delta.x, probeHit.y + delta.y));
            return 4;
        });
    }

    float* current(float* m) {
        if (a.wKind >= 0) { if (!a.worldMatrix(a.wKind, a.wIndex, m)) std::memcpy(m, before, 64); }
        else if (a.selected >= 0) std::memcpy(m, a.objects[a.selected].pivot, 64);
        else if (a.splatSel >= 0) std::memcpy(m, a.splatItems[a.splatSel].pivot, 64);
        return m;
    }

    // ── --autocheck <home...>: each home opened as Studio opens it, then Auto-generate, checked: the walkable area,
    //    the spawn (on the area, room round it, facing a view), every seat standing you up on the area, and Draw
    //    Seats' snapping against the seats the home's makers placed. Pictures from each spawn and from above. ──
    bool homeOpen = false, wallDrawn = false;
    // Plants (trees, bushes, grass) stay yours to edit: each one's collision set by hand changes how you walk, and
    // it copies in place.
    std::vector<int> plantTargets;
    std::shared_ptr<HomeWorld> plantWorld;
    float plantAreaBlocked = 0;
    std::shared_ptr<const WalkGrid> plantAsCollider;
    // The plant as a Collider against walked through, where its own surface is: floor you walk through it to
    // (stopped as a Collider), floor that was its own top (stood on as a Collider), and floor within a body's height
    // of it at all (none: it hangs or stands where nobody walks, and the setting changes nothing there)
    struct PlantDiff { int through = 0, stoodOn = 0, reach = 0; };
    static bool okAt(const WalkGrid& g, float x, float z, float y) {
        int cx, cz;
        if (!g.cellOf(x, z, cx, cz)) return false;
        for (const WalkSpan* q = g.begin(cx, cz); q != g.end(cx, cz); ++q)
            if ((q->flags & kWalkOk) && std::fabs(q->hi - y) < 0.1f) return true;
        return false;
    }
    PlantDiff plantDiff(const Object& o, const WalkGrid& collider, const WalkGrid& through) {
        // the plant's own surface, sampled about a cell apart: where it's within a body's height over walkable floor
        // (walked through), that floor against the Collider's; where the Collider had floor at its height, its top
        PlantDiff d;
        const float cell = through.p.cell;
        std::set<std::tuple<int, int, int>> reach, stood;   // (cell x, cell z, floor height in cm)
        a.worldTris(o, [&](size_t, const float* p0, const float* p1, const float* p2, const float*, float) {
            const float L = std::max({dist3(p0, p1), dist3(p1, p2), dist3(p2, p0)});
            const int n = std::clamp(static_cast<int>(std::ceil(L / cell)), 1, 24);
            for (int i = 0; i <= n; ++i)
                for (int j = 0; i + j <= n; ++j) {
                    const float u = static_cast<float>(i) / n, v = static_cast<float>(j) / n, w = 1 - u - v;
                    const float x = p0[0] * w + p1[0] * u + p2[0] * v, y = p0[1] * w + p1[1] * u + p2[1] * v, z = p0[2] * w + p1[2] * u + p2[2] * v;
                    int cx, cz;
                    if (through.cellOf(x, z, cx, cz))
                        for (const WalkSpan* q = through.begin(cx, cz); q != through.end(cx, cz); ++q)
                            if ((q->flags & kWalkOk) && y >= q->hi - 0.05f && y <= q->hi + 1.8f &&
                                reach.insert({cx, cz, static_cast<int>(std::lround(q->hi * 100))}).second)
                                d.through += !okAt(collider, x, z, q->hi);
                    if (collider.cellOf(x, z, cx, cz))
                        for (const WalkSpan* q = collider.begin(cx, cz); q != collider.end(cx, cz); ++q)
                            if ((q->flags & kWalkOk) && std::fabs(q->hi - y) < 0.1f && !okAt(through, x, z, q->hi) &&
                                stood.insert({cx, cz, static_cast<int>(std::lround(q->hi * 100))}).second)
                                ++d.stoodOn;
                }
        });
        d.reach = static_cast<int>(reach.size());
        return d;
    }
    // Saved and opened again: what was set by hand before the save
    struct HandSet {
        fs::path file;
        std::vector<WorldPoint> seats;
        size_t spawns = 0, colliders = 0;
        std::string plant, moved;   // (object names)
        float movedAt[3] = {0, 0, 0};
    } handSet;
    void objectMiddle(const Object& o, float* c) {
        float mn[3], mx[3];
        a.worldBounds(o, mn, mx);
        for (int k = 0; k < 3; ++k) c[k] = (mn[k] + mx[k]) * 0.5f;
    }
    void listPlants() {
        plantTargets.clear();
        std::vector<std::pair<float, int>> plants;
        for (size_t i = 0; i < a.objects.size(); ++i) {
            const Object& o = a.objects[i];
            if (o.deleted || o.category != kPlants) continue;
            float mn[3], mx[3];
            a.worldBounds(o, mn, mx);
            plants.push_back({mx[1] - mn[1], static_cast<int>(i)});
        }
        if (plants.empty()) { log("  plants: none"); return; }
        std::sort(plants.rbegin(), plants.rend());
        log("  plants: %zu", plants.size());
        for (size_t k = 0; k < plants.size() && k < 8; ++k) {
            const Object& o = a.objects[plants[k].second];
            float mn[3], mx[3];
            a.worldBounds(o, mn, mx);
            log("    %-50s %5.1f x %4.1f x %5.1f m  %s%s%s", o.label.substr(0, 50).c_str(), mx[0] - mn[0], mx[1] - mn[1], mx[2] - mn[2],
                a.canHaveCollision(o) ? "collision settable" : "NO COLLISION SETTING", a.objectCopyable(o) ? ", copies" : ", DOESN'T COPY",
                a.renderer.meshDynamic(o.mesh) ? " (moves: wind)" : "");
        }
        plantTargets.push_back(plants.front().second);                  // the tallest (a tree)...
        if (plants.size() > 1) plantTargets.push_back(plants.back().second);   // ...and the lowest (grass)
    }
    void plantCopies(int i) {
        const Object& o = a.objects[i];
        if (!a.objectCopyable(o)) { log("  %s: not copied (%s)", o.label.c_str(), "an animated object: Studio can't copy those yet"); return; }
        a.selected = i; a.wKind = a.wIndex = -1; a.splatSel = -1;
        const size_t n = a.objects.size();
        const bool ok = a.duplicateSelection() && a.objects.size() == n + 1;
        check(ok, "a plant duplicates in place", o.label + (ok ? "" : ": " + a.clipNote));
        if (ok) a.deleteSelected();
    }
    static std::string stemOf(const std::string& path) { return narrow(fs::path(widen(path)).stem().wstring()); }
    void saveRendered(const std::vector<u8>& png, const std::string& name) {
        if (png.empty()) { log("  (no picture %s)", name.c_str()); return; }
        const fs::path file = dir / widen(name + ".png");
        if (FILE* f = platform::openFile(file.c_str(), "wb")) { std::fwrite(png.data(), 1, png.size(), f); std::fclose(f); log("  picture %s", narrow(file.wstring()).c_str()); }
    }
    // The area, spawns and seats as they stand now.
    void reportWorld(const char* when) {
        const WalkGrid* g = a.walkShown.get();
        const HomeWorld& w = a.scene->world;
        log("  %s: walkable %.1f m\u00b2 in %d area(s) (%.1f m\u00b2 out of reach), %zu spawns, %zu seats, %zu surfaces", when,
            a.walkReport.walkArea, a.walkReport.areas, a.walkReport.unreachedArea, w.spawns.size(), w.seats.size(), w.colliders.size());
        if (!g) { check(false, "there's a walkable area", when); return; }
        check(g->any(), "there's a walkable area", when);
        for (size_t i = 0; i < w.spawns.size(); ++i) {
            const WorldPoint& sp = w.spawns[i];
            float h = sp.pos[1];
            const bool floor = g->floorAt(sp.pos[0], sp.pos[2], sp.pos[1] + 0.5f, 0.6f, 3.0f, h);
            const bool on = floor && g->walkable(sp.pos[0], sp.pos[2], h);
            int cx = 0, cz = 0;
            const WalkSpan* span = g->cellOf(sp.pos[0], sp.pos[2], cx, cz) ? g->walkNear(cx, cz, h, 0.1f, kWalkOk) : nullptr;
            const float clear = span ? span->dist * 0.01f : 0;
            const float view = spawnpick::sightline(*g, sp.pos[0], h + spawnpick::kEyeHeight, sp.pos[2], -std::sin(sp.yaw), -std::cos(sp.yaw));
            const float best = spawnpick::bestFacing(*g, sp.pos[0], h, sp.pos[2]);
            const float bestView = spawnpick::sightline(*g, sp.pos[0], h + spawnpick::kEyeHeight, sp.pos[2], -std::sin(best), -std::cos(best));
            char d[256];
            std::snprintf(d, sizeof d, "%s at (%.2f %.2f %.2f) facing %.0f\u00b0: %.2f m of room, %.1f m of view ahead (best way %.1f m)", sp.name.c_str(),
                          sp.pos[0], h, sp.pos[2], sp.yaw * 57.2958f, clear, view, bestView);
            const bool floatingAtOrigin = !floor && std::hypot(sp.pos[0], sp.pos[2]) < 0.01f && std::fabs(sp.pos[1]) < 0.01f;
            check(on || floatingAtOrigin, floatingAtOrigin ? "a spawn floats at the origin (no floor there: seen from where it's made to be)"
                                                          : "a spawn stands on the walkable area", d);
            if (floatingAtOrigin) continue;
            if (sp.name == "Auto spawn") {
                check(clear >= 0.5f || a.walkReport.walkArea < 6, "...the Auto spawn has room round it", d);
                check(view >= std::min(4.0f, bestView * 0.6f), "...and faces a view, not a wall", d);
            }
        }
        int exitsOk = 0;
        std::string bad;
        for (const WorldPoint& st : w.seats) {
            float spot[3];
            bool own = false;
            const bool ok = g->seatExit(st, spot, &own) && own;
            exitsOk += ok;
            if (!ok && bad.size() < 300) bad += (bad.empty() ? "" : ", ") + st.name;
        }
        if (!w.seats.empty()) check(exitsOk == static_cast<int>(w.seats.size()), "every seat stands you up on the walkable area",
                                    std::to_string(exitsOk) + " of " + std::to_string(w.seats.size()) + (bad.empty() ? "" : "; not: " + bad));
    }
    // The walkable area from above, one pixel a cell (scaled up to ~1200 px): walkable green, out of reach grey,
    // things standing (furniture, walls, rocks) brown, nothing black; spawns red with their facing, seats yellow.
    void saveAreaMap(const std::string& name) {
        const WalkGrid* g = a.walkShown.get();
        if (!g || g->nx < 2 || g->nz < 2) return;
        // just the part with floor in it (a home's grid runs out to its far scenery)
        int x0 = g->nx, x1 = -1, z0 = g->nz, z1 = -1;
        for (int z = 0; z < g->nz; ++z)
            for (int x = 0; x < g->nx; ++x)
                for (const WalkSpan* q = g->begin(x, z); q != g->end(x, z); ++q)
                    if (q->flags & (kWalkOk | kWalkUnreached)) { x0 = std::min(x0, x); x1 = std::max(x1, x); z0 = std::min(z0, z); z1 = std::max(z1, z); }
        if (x1 < x0) return;
        x0 = std::max(0, x0 - 10); z0 = std::max(0, z0 - 10); x1 = std::min(g->nx - 1, x1 + 10); z1 = std::min(g->nz - 1, z1 + 10);
        const int w = x1 - x0 + 1, h = z1 - z0 + 1, k = std::max(1, std::min(8, 1200 / std::max(w, h)));
        std::vector<u8> img(static_cast<size_t>(w) * k * h * k * 4, 0);
        auto put = [&](int px, int py, uint32_t c) {
            if (px < 0 || py < 0 || px >= w * k || py >= h * k) return;
            u8* d = &img[(static_cast<size_t>(py) * w * k + px) * 4];
            d[0] = c >> 16 & 255; d[1] = c >> 8 & 255; d[2] = c & 255; d[3] = 255;
        };
        for (int z = z0; z <= z1; ++z)
            for (int x = x0; x <= x1; ++x) {
                uint32_t c = 0x101010;
                for (const WalkSpan* q = g->begin(x, z); q != g->end(x, z); ++q) {
                    if (q->flags & kWalkOk) { c = 0x3fbf5a; break; }
                    if (q->flags & kWalkUnreached) c = 0x7a7a7a;
                    else if (c == 0x101010) c = 0x5a4632;
                }
                for (int j = 0; j < k; ++j) for (int i = 0; i < k; ++i) put((x - x0) * k + i, (z - z0) * k + j, c);
            }
        auto mark = [&](const WorldPoint& p, uint32_t c, int r, bool arrow) {
            const float fx = ((p.pos[0] - g->ox) / g->p.cell - x0) * k, fz = ((p.pos[2] - g->oz) / g->p.cell - z0) * k;
            for (int j = -r; j <= r; ++j) for (int i = -r; i <= r; ++i) if (i * i + j * j <= r * r) put(static_cast<int>(fx) + i, static_cast<int>(fz) + j, c);
            if (arrow) for (int t = 0; t < r * 5; ++t) put(static_cast<int>(fx - std::sin(p.yaw) * t), static_cast<int>(fz - std::cos(p.yaw) * t), c);
        };
        for (const WorldPoint& st : a.scene->world.seats) mark(st, 0xffd23c, std::max(2, k), true);
        for (const WorldPoint& sp : a.scene->world.spawns) mark(sp, 0xff3c3c, std::max(3, k * 2), true);
        std::vector<u8> png;
        stbi_write_png_to_func([](void* ctx, void* data, int size) {
            auto* v = static_cast<std::vector<u8>*>(ctx);
            v->insert(v->end(), static_cast<u8*>(data), static_cast<u8*>(data) + size);
        }, &png, w * k, h * k, 4, img.data(), w * k * 4);
        log("  area map: %.1f x %.1f m shown, %d px a cell (green walkable, grey out of reach, brown things standing)", w * g->p.cell, h * g->p.cell, k);
        saveRendered(png, name);
    }

    // ── The trim, checked: the home from spots spread over the walkable area (the spawn first), four ways each, and
    //    from outside it, before and after World > Trim What Can't Be Seen. From where you can stand nothing may
    //    change; outside, what was trimmed shows (expected: the backs of things). ──
    struct View { float eye[3]; float yaw, pitch; bool inside; std::string name; };
    struct Shot { std::vector<u8> rgba; uint32_t w = 0, h = 0; };
    std::vector<View> trimViews;
    std::vector<Shot> trimBefore;
    size_t trisBefore = 0;
    std::vector<size_t> meshTrisBefore;
    void chooseTrimViews() {
        trimViews.clear();
        const WalkGrid* g = a.walkShown.get();
        std::vector<std::array<float, 3>> spots;
        if (!a.scene->world.spawns.empty()) {
            const WorldPoint& sp = a.scene->world.spawns[0];
            float f = sp.pos[1];
            if (g) g->floorAt(sp.pos[0], sp.pos[2], sp.pos[1] + 0.5f, 0.6f, 3.0f, f);
            spots.push_back({sp.pos[0], f, sp.pos[2]});
        }
        if (g) {                                         // three more, each as far as can be from the ones before
            std::vector<std::array<float, 3>> cells;
            for (int z = 0; z < g->nz; z += 2)
                for (int x = 0; x < g->nx; x += 2)
                    for (const WalkSpan* q = g->begin(x, z); q != g->end(x, z); ++q)
                        if ((q->flags & kWalkOk) && q->dist >= 40) cells.push_back({g->centerX(x), q->hi, g->centerZ(z)});
            for (int k = 0; k < 3 && !cells.empty(); ++k) {
                float best = -1;
                size_t bi = 0;
                for (size_t i = 0; i < cells.size(); ++i) {
                    float dmin = 1e30f;
                    for (const auto& s : spots) dmin = std::min(dmin, std::hypot(cells[i][0] - s[0], cells[i][2] - s[2]) + 3 * std::fabs(cells[i][1] - s[1]));
                    if (spots.empty()) dmin = 0;
                    if (dmin > best) { best = dmin; bi = i; }
                }
                if (best < 2.0f && !spots.empty()) break;   // (a small area: the spots there are)
                spots.push_back(cells[bi]);
            }
        }
        for (size_t i = 0; i < spots.size(); ++i)
            for (int k = 0; k < 4; ++k) {
                View v;
                v.eye[0] = spots[i][0]; v.eye[1] = spots[i][1] + spawnpick::kEyeHeight; v.eye[2] = spots[i][2];
                v.yaw = (a.scene->world.spawns.empty() ? 0.0f : a.scene->world.spawns[0].yaw) + k * 1.5707963f;
                v.pitch = -0.09f;
                v.inside = true;
                v.name = "spot" + std::to_string(i) + "_" + std::to_string(k * 90);
                trimViews.push_back(v);
            }
        // outside: from four sides of the walkable area, up high, looking at its middle
        if (g) {
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
            for (int z = 0; z < g->nz; ++z)
                for (int x = 0; x < g->nx; ++x)
                    for (const WalkSpan* q = g->begin(x, z); q != g->end(x, z); ++q)
                        if (q->flags & kWalkOk) {
                            lo[0] = std::min(lo[0], g->centerX(x)); hi[0] = std::max(hi[0], g->centerX(x));
                            lo[1] = std::min(lo[1], q->hi); hi[1] = std::max(hi[1], q->hi);
                            lo[2] = std::min(lo[2], g->centerZ(z)); hi[2] = std::max(hi[2], g->centerZ(z));
                        }
            if (lo[0] < hi[0]) {
                const float c[3] = {(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f};
                const float r = std::max(6.0f, 0.5f * std::hypot(hi[0] - lo[0], hi[2] - lo[2]));
                for (int k = 0; k < 4; ++k) {
                    const float yaw = k * 1.5707963f + 0.785398f, fx = -std::sin(yaw), fz = -std::cos(yaw);   // facing the middle
                    View v;
                    v.eye[0] = c[0] - fx * r * 1.6f; v.eye[1] = c[1] + r * 0.9f; v.eye[2] = c[2] - fz * r * 1.6f;
                    v.yaw = yaw;
                    v.pitch = -std::atan2(r * 0.9f, r * 1.6f);
                    v.inside = false;
                    v.name = "outside_" + std::to_string(k * 90 + 45);
                    trimViews.push_back(v);
                }
            }
        }
    }
    std::vector<Shot> shootTrimViews() {
        std::vector<Shot> shots;
        for (const View& v : trimViews) { Shot s; s.rgba = a.viewPicture(v.eye, v.yaw, v.pitch, s.w, s.h); shots.push_back(std::move(s)); }
        return shots;
    }
    // Two shots side by side (each at half size), as PNG.
    void savePair(const Shot& x, const Shot& y, const std::string& name) {
        if (x.rgba.empty() || y.rgba.empty() || x.w != y.w || x.h != y.h) return;
        const uint32_t hw = x.w / 2, hh = x.h / 2, W = hw * 2 + 6;
        std::vector<u8> out(static_cast<size_t>(W) * hh * 4, 255);
        for (uint32_t r = 0; r < hh; ++r)
            for (uint32_t c = 0; c < hw; ++c)
                for (int k = 0; k < 2; ++k) {
                    const Shot& s = k ? y : x;
                    const u8* src = &s.rgba[(static_cast<size_t>(r * 2) * s.w + c * 2) * 4];
                    u8* dst = &out[(static_cast<size_t>(r) * W + c + k * (hw + 6)) * 4];
                    dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = 255;
                }
        std::vector<u8> png;
        stbi_write_png_to_func([](void* ctx, void* data, int size) {
            auto* v = static_cast<std::vector<u8>*>(ctx);
            v->insert(v->end(), static_cast<u8*>(data), static_cast<u8*>(data) + size);
        }, &png, W, hh, 4, out.data(), W * 4);
        saveRendered(png, name);
    }
    // How much of a shot changed: the share of pixels off by more than 40 in any colour.
    static double changedShare(const Shot& x, const Shot& y) {
        if (x.rgba.empty() || x.rgba.size() != y.rgba.size()) return 1;
        size_t changed = 0, n = x.rgba.size() / 4;
        for (size_t i = 0; i < n; ++i) {
            int d = 0;
            for (int k = 0; k < 3; ++k) d = std::max(d, std::abs(static_cast<int>(x.rgba[i * 4 + k]) - static_cast<int>(y.rgba[i * 4 + k])));
            changed += d > 40;
        }
        return static_cast<double>(changed) / std::max<size_t>(1, n);
    }

    // Draw Wall, as someone would: a line across the floor 2 m in front of the spawn, 6 m long. Then walking straight at
    // it (from the spawn, and from 1.5 m either side) must stop on this side of it.
    float wallLine[2][3] = {};
    size_t wallsBefore = 0;
    bool drawWallAcross() {
        const WalkGrid* g = a.walkShown.get();
        if (!g || a.scene->world.spawns.empty()) return false;
        const WorldPoint& sp = a.scene->world.spawns[0];
        float f;
        if (!g->floorAt(sp.pos[0], sp.pos[2], sp.pos[1] + 0.5f, 0.6f, 3.0f, f)) return false;
        const float fx = -std::sin(sp.yaw), fz = -std::cos(sp.yaw), tx = -fz, tz = fx;
        const float c[3] = {sp.pos[0] + fx * 2, f, sp.pos[2] + fz * 2};
        float h;
        if (!g->floorAt(c[0], c[2], f + 0.3f, 0.4f, 1.0f, h) || !g->walkable(c[0], c[2], h)) return false;   // (no floor 2 m ahead)
        a.strokePath.clear();
        for (int k = -30; k <= 30; ++k) {                  // a hand's line: a little wobble along it
            const float t = k * 0.1f, wob = 0.03f * std::sin(k * 1.7f);
            a.extendStroke(std::array<float, 3>{c[0] + tx * t + fx * wob, h, c[2] + tz * t + fz * wob}.data());
        }
        wallsBefore = a.scene->world.colliders.size();
        a.pushWorldUndo();
        const int made = a.commitDrawnWall();
        a.strokePath.clear();
        const std::vector<std::array<float, 3>> runs = a.wallRuns({{c[0] - tx * 3, h, c[2] - tz * 3}, {c[0] + tx * 3, h, c[2] + tz * 3}});
        log("  Draw Wall: a 6 m line 2 m in front of the spawn made %d wall%s; its ends %s", made, made == 1 ? "" : "s",
            runs.size() >= 2 && std::hypot(runs.front()[0] - (c[0] - tx * 3), runs.front()[2] - (c[2] - tz * 3)) + std::hypot(runs.back()[0] - (c[0] + tx * 3), runs.back()[2] - (c[2] + tz * 3)) > 0.01f
                ? "reached on to what they were drawn up to" : "stayed where drawn");
        std::copy_n(c, 3, wallLine[0]);
        wallLine[1][0] = fx; wallLine[1][1] = 0; wallLine[1][2] = fz;
        return made > 0;
    }
    void walkIntoWall() {
        const WalkGrid* g = a.walkShown.get();
        const WorldPoint& sp = a.scene->world.spawns[0];
        const float fx = wallLine[1][0], fz = wallLine[1][2], tx = -fz, tz = fx;
        int stopped = 0, tries = 0;
        for (float side : {0.0f, -1.5f, 1.5f}) {
            float x = sp.pos[0] + tx * side, z = sp.pos[2] + tz * side, y;
            if (!g->floorAt(x, z, sp.pos[1] + 0.5f, 0.6f, 3.0f, y) || !g->walkable(x, z, y)) continue;
            ++tries;
            for (int k = 0; k < 400; ++k) {                // 4 m straight at it, a stick's steps
                g->move(x, z, y, fx * 0.01f, fz * 0.01f);
                float h;
                if (g->floorAt(x, z, y + 0.3f, 0.4f, 1.0f, h)) y = h;
            }
            const float past = (x - wallLine[0][0]) * fx + (z - wallLine[0][2]) * fz;   // > 0: through it
            stopped += past < -0.05f;
            if (past >= -0.05f) log("    walking at it from %.1f m to the side got %.2f m past it", side, past);
        }
        if (tries) check(stopped == tries, "a drawn wall stops you walking through it", std::to_string(stopped) + " of " + std::to_string(tries) + " walks stopped");
    }

    void buildAutoCheck() {
        for (const std::string& home : paths) {
            stages.push_back([this, home] {
                log("");
                log("== %s", home.c_str());
                a.loadPromptAfter = 1e9f;
                a.dirty = false;                             // (the last home's Auto-generate is thrown away, never asked about)
                a.open({home}, false);
                return 5;
            });
            stages.push_back([this, home] {
                if (a.isLoading() || a.uploading || a.texLoading) return -1;
                homeOpen = a.scene && !a.objects.empty() && !a.homePaths.empty() && a.homePaths.front() == home;
                if (!homeOpen && polls < 600) return -1;     // (not started yet: ten seconds before it counts as failed)
                if (!homeOpen) check(false, "it opens", home);
                return 1;
            });
            stages.push_back([this] {
                if (!homeOpen) return 1;
                if (a.walkJob || a.walkPending || !a.walkShown) return -1;
                check(true, "it opens", std::to_string(a.objects.size()) + " objects");
                reportWorld("as opened");
                saveAreaMap("auto_" + stemOf(a.homePaths.front()) + "_area_opened");
                return 1;
            });
            stages.push_back([this] {
                if (!homeOpen) return 1;
                a.autoGenerate();
                a.autoSummaryOpen = false;                   // (its summary would cover the view from above)
                return 2;
            });
            stages.push_back([this, home] {
                if (!homeOpen) return 1;
                if (a.walkJob || a.walkPending) return -1;
                const auto& r = a.autoReport;
                log("  Auto-generate: %s in %.1f s: %d surfaces, %d colliders%s", r.ok ? "done" : "nothing to stand on", r.ms / 1000,
                    r.objects, r.colliders, r.spawnAdded ? ", a spawn added" : "");
                const bool floating = !a.scene->world.spawns.empty() && std::hypot(a.scene->world.spawns[0].pos[0], a.scene->world.spawns[0].pos[2]) < 0.01f &&
                                      !(a.walkShown && a.walkShown->any());
                check(r.ok || floating, r.ok ? "Auto-generate finds somewhere to stand" : "Auto-generate leaves a floating home as it is (nowhere to stand)");
                reportWorld("after Auto-generate");
                {   // what stops you at the area's edges, most first: a mesh that shouldn't (grass, a light shaft) shows here
                    int shown = 0;
                    for (const auto& bl : a.walkReport.blockers) {
                        if (shown >= 10) break;
                        if (bl.first < 0 || static_cast<size_t>(bl.first) >= a.scene->meshes.size()) continue;
                        const MeshData& md = a.scene->meshes[bl.first];
                        float lo = 1e30f, hi = -1e30f;
                        float m[16];
                        if (md.hasWorldMatrix) std::memcpy(m, md.worldMatrix, sizeof m); else trsToMat4(md.transform, m);
                        for (size_t v = 0; v + 2 < md.positions.size(); v += 3) {
                            const float y = m[1] * md.positions[v] + m[5] * md.positions[v + 1] + m[9] * md.positions[v + 2] + m[13];
                            lo = std::min(lo, y); hi = std::max(hi, y);
                        }
                        log("    blocks %4d edge cells: %-60s %s%s %.1f m tall", bl.second, md.name.substr(0, 60).c_str(), md.useBlend ? "blended" : "opaque",
                            md.alphaTest ? " cut-out" : "", hi - lo);
                        if (shown < 4 && !a.scene->world.spawns.empty() && a.walkShown) {   // the nearest piece of it, seen from 2.5 m
                            const float* sp = a.scene->world.spawns[0].pos;
                            float best = 1e30f, at[3] = {0, 0, 0};
                            for (size_t v = 0; v + 2 < md.positions.size(); v += 3) {
                                float q[3];
                                for (int k = 0; k < 3; ++k) q[k] = m[k] * md.positions[v] + m[4 + k] * md.positions[v + 1] + m[8 + k] * md.positions[v + 2] + m[12 + k];
                                const float d = std::hypot(q[0] - sp[0], q[2] - sp[2]);
                                if (d > 3 && d < best) { best = d; std::copy_n(q, 3, at); }
                            }
                            if (best < 1e29f) {
                                const float dx = at[0] - sp[0], dz = at[2] - sp[2], L = std::hypot(dx, dz);
                                float f = at[1];
                                a.walkShown->floorAt(at[0] - dx / L * 2.5f, at[2] - dz / L * 2.5f, at[1] + 1.0f, 1.0f, 3.0f, f);
                                const float eye[3] = {at[0] - dx / L * 2.5f, f + spawnpick::kEyeHeight, at[2] - dz / L * 2.5f};
                                uint32_t w = 0, h = 0;
                                std::vector<u8> rgba = a.viewPicture(eye, std::atan2(-dx, -dz), -0.35f, w, h);
                                if (!rgba.empty()) {
                                    for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
                                    std::vector<u8> png;
                                    stbi_write_png_to_func([](void* ctx, void* data, int size) {
                                        auto* vv = static_cast<std::vector<u8>*>(ctx);
                                        vv->insert(vv->end(), static_cast<u8*>(data), static_cast<u8*>(data) + size);
                                    }, &png, w, h, 4, rgba.data(), w * 4);
                                    saveRendered(png, "auto_" + stemOf(home) + "_blocker" + std::to_string(shown));
                                }
                            }
                        }
                        ++shown;
                    }
                }
                saveAreaMap("auto_" + stemOf(home) + "_area");
                saveRendered(a.spawnThumb(), "auto_" + stemOf(home) + "_spawn");
                if (!a.scene->world.spawns.empty()) {            // all round from the spawn: what's walkable out there
                    const float yaw = a.scene->world.spawns[0].yaw;
                    for (int k = 1; k < 4; ++k) {
                        a.scene->world.spawns[0].yaw = yaw + k * 1.5707963f;
                        saveRendered(a.spawnThumb(), "auto_" + stemOf(home) + "_spawn_" + std::to_string(k * 90));
                    }
                    a.scene->world.spawns[0].yaw = yaw;
                }
                // from above: the area and the world items over it (the whole window)
                a.viewFrom(0, 3.14159265f * 0.5f - 0.001f);
                a.frameAll();
                return 10;
            });
            stages.push_back([this, home] { if (homeOpen) screenshot(("auto_" + stemOf(home) + "_above").c_str()); return 1; });
            // plants: Collider stops you, Walk through lets you through, and they copy (the tallest and the lowest)
            stages.push_back([this] { if (homeOpen) listPlants(); return 1; });
            for (int t = 0; t < 2; ++t) {
                stages.push_back([this, t] {
                    if (!homeOpen || t >= static_cast<int>(plantTargets.size())) return 1;
                    plantWorld = std::make_shared<HomeWorld>(a.scene->world);
                    a.setSurfaces({static_cast<size_t>(plantTargets[t])}, kSurfObject);
                    a.walkPending = true;
                    return 2;
                });
                stages.push_back([this, t] {
                    if (!homeOpen || t >= static_cast<int>(plantTargets.size())) return 1;
                    if (a.walkJob || a.walkPending) return -1;
                    plantAreaBlocked = a.walkReport.walkArea;
                    plantAsCollider = a.walkShown;
                    a.setSurfaces({static_cast<size_t>(plantTargets[t])}, kSurfTrigger);
                    a.walkPending = true;
                    return 2;
                });
                stages.push_back([this, t] {
                    if (!homeOpen || t >= static_cast<int>(plantTargets.size())) return 1;
                    if (a.walkJob || a.walkPending) return -1;
                    const float through = a.walkReport.walkArea;
                    const Object& plant = a.objects[plantTargets[t]];
                    const PlantDiff pd = plantAsCollider && a.walkShown ? plantDiff(plant, *plantAsCollider, *a.walkShown) : PlantDiff{};
                    const float c2 = a.walkShown ? a.walkShown->p.cell * a.walkShown->p.cell : 0;
                    char d[300];
                    std::snprintf(d, sizeof d, "%s: %.1f m\u00b2 walkable as a Collider, %.1f m\u00b2 walked through; over its footprint "
                                  "%.2f m\u00b2 you walk through it to, %.2f m\u00b2 you stood on as a Collider, %.2f m\u00b2 within reach of it",
                                  plant.label.c_str(), plantAreaBlocked, through, pd.through * c2, pd.stoodOn * c2, pd.reach * c2);
                    if (!pd.reach) log("  %s (it's nowhere you walk: the setting changes nothing there)", d);
                    else check(pd.through + pd.stoodOn > 0, "a plant's Collision setting is what you walk by (a Collider stops you or holds you up, Walk through lets you through)", d);
                    plantAsCollider.reset();
                    a.scene->world = *plantWorld;
                    a.worldReplaced();
                    a.walkPending = true;
                    plantCopies(plantTargets[t]);
                    return 2;
                });
                stages.push_back([this] { return homeOpen && (a.walkJob || a.walkPending) ? -1 : 1; });
            }
            // the trim: textures all in and the clock stopped first (a frame differs only by what the trim took)
            stages.push_back([this] {
                if (!homeOpen) return 1;
                a.animPlaying = false;
                if (a.renderer.texturesPending()) return -1;
                chooseTrimViews();
                return 3;
            });
            stages.push_back([this] {
                if (!homeOpen) return 1;
                trimBefore = shootTrimViews();
                trisBefore = 0;
                meshTrisBefore.clear();
                for (const MeshData& md : a.scene->meshes) { trisBefore += md.indices.size() / 3; meshTrisBefore.push_back(md.indices.size() / 3); }
                a.showTrimmed = false;
                a.startTrim();
                return 2;
            });
            stages.push_back([this, home] {
                if (!homeOpen) return 1;
                if (a.trimJob) return -1;
                size_t trisAfter = 0;
                for (const MeshData& md : a.scene->meshes) trisAfter += md.indices.size() / 3;
                log("  %s", a.trimStatus.c_str());
                log("  triangles: %zu before, %zu after (%+.1f%%)", trisBefore, trisAfter, trisBefore ? 100.0 * (static_cast<double>(trisAfter) - trisBefore) / trisBefore : 0.0);
                std::vector<std::pair<long, size_t>> grew;   // meshes with more triangles after it than before (shouldn't be)
                for (size_t m = 0; m < a.scene->meshes.size() && m < meshTrisBefore.size(); ++m) {
                    const long d = static_cast<long>(a.scene->meshes[m].indices.size() / 3) - static_cast<long>(meshTrisBefore[m]);
                    if (d > 0) grew.push_back({d, m});
                }
                std::sort(grew.rbegin(), grew.rend());
                for (size_t k = 0; k < grew.size() && k < 6; ++k)
                    log("    GREW: %s %zu -> %zu triangles%s", a.scene->meshes[grew[k].second].name.c_str(), meshTrisBefore[grew[k].second],
                        a.scene->meshes[grew[k].second].indices.size() / 3, a.scene->meshes[grew[k].second].cullBack ? " (one side)" : "");
                return 3;
            });
            stages.push_back([this, home] {
                if (!homeOpen) return 1;
                const std::vector<Shot> after = shootTrimViews();
                double worst = 0;
                size_t worstAt = 0;
                int insideViews = 0, insideClean = 0;
                for (size_t i = 0; i < trimViews.size() && i < after.size() && i < trimBefore.size(); ++i) {
                    const double share = changedShare(trimBefore[i], after[i]);
                    if (trimViews[i].inside) {
                        ++insideViews;
                        insideClean += share < 0.005;
                        if (share >= 0.005) log("    from %s: %.2f%% of the picture changed", trimViews[i].name.c_str(), share * 100);
                        if (share >= worst) { worst = share; worstAt = i; }
                    } else {
                        log("    %s: %.1f%% of the picture changed (what was trimmed, seen from where nobody stands)", trimViews[i].name.c_str(), share * 100);
                        savePair(trimBefore[i], after[i], "trim_" + stemOf(home) + "_" + trimViews[i].name);
                    }
                }
                if (insideViews) {
                    savePair(trimBefore[worstAt], after[worstAt], "trim_" + stemOf(home) + "_worst_" + trimViews[worstAt].name);
                    char d[160];
                    std::snprintf(d, sizeof d, "%d of %d views the same (worst %s: %.2f%% changed)", insideClean, insideViews, trimViews[worstAt].name.c_str(), worst * 100);
                    check(insideClean == insideViews, "the trim changes nothing seen from where you can stand", d);
                }
                trimBefore.clear();
                return 1;
            });
            // Draw Wall: drawn, walked into, pictured, taken away again
            stages.push_back([this] {
                if (!homeOpen) return 1;
                wallDrawn = drawWallAcross();
                if (!wallDrawn) log("  Draw Wall: no floor 2 m in front of the spawn to draw one across");
                return 2;
            });
            stages.push_back([this, home] {
                if (!homeOpen || !wallDrawn) return 1;
                if (a.walkJob || a.walkPending) return -1;
                walkIntoWall();
                const WorldPoint& sp = a.scene->world.spawns[0];
                a.wKind = kCollider; a.wIndex = static_cast<int>(a.scene->world.colliders.size()) - 1;
                a.cam.yaw = sp.yaw + 0.5f; a.cam.pitch = -0.5f; a.cam.dist = 7;
                std::copy_n(wallLine[0], 3, a.cam.pivot);
                return 6;
            });
            stages.push_back([this, home] {
                if (!homeOpen || !wallDrawn) return 1;
                screenshot(("auto_" + stemOf(home) + "_wall").c_str());
                a.scene->world.colliders.resize(wallsBefore);
                a.wKind = a.wIndex = -1;
                a.walkPending = true;
                return 2;
            });
            // ── Saved and opened again: seats drawn (a click and a row), one turned, a plant made a Collider and an
            //    object moved, all as they were set
            stages.push_back([this, home] {
                if (!homeOpen) return 1;
                if (a.walkJob || a.walkPending || a.saving) return -1;
                handSet = HandSet();
                HomeWorld& w = a.scene->world;
                if (w.spawns.empty()) { log("  saved and opened again: no spawn to draw seats beside"); return 1; }
                const WorldPoint sp = w.spawns[0];
                const float fx = -std::sin(sp.yaw), fz = -std::cos(sp.yaw), rx = -fz, rz = fx;
                a.pushWorldUndo();
                a.strokePath.clear();
                const float click[3] = {sp.pos[0] + fx, sp.pos[1], sp.pos[2] + fz};
                a.extendStroke(click);
                a.seatRow = false;
                a.seatAimed = true;                                        // dragged towards the spawn's right
                a.seatAim[0] = click[0] + rx; a.seatAim[1] = click[1]; a.seatAim[2] = click[2] + rz;
                const int one = a.commitDrawnSeats();
                a.seatAimed = false;
                a.strokePath.clear();
                for (int k = 0; k <= 18; ++k) {
                    const float t = -0.9f + 0.1f * k, q[3] = {sp.pos[0] + fx * 2 + rx * t, sp.pos[1], sp.pos[2] + fz * 2 + rz * t};
                    a.extendStroke(q);
                }
                a.seatRow = true;
                const int row = a.commitDrawnSeats();
                a.seatRow = false;
                a.strokePath.clear();
                check(one == 1 && row == 3, "a click draws a seat right there, a line a row of them", std::to_string(one) + " + " + std::to_string(row));
                if (one == 1 && row == 3) {
                    check(std::fabs(w.seats[w.seats.size() - 4].pos[0] - click[0]) < 1e-4f && std::fabs(w.seats[w.seats.size() - 4].pos[2] - click[2]) < 1e-4f,
                          "...the clicked one exactly where it was clicked", f3(w.seats[w.seats.size() - 4].pos));
                    const float yawAimed = std::atan2(-rx, -rz), dy = std::fabs(std::remainder(w.seats[w.seats.size() - 4].yaw - yawAimed, 6.2831853f));
                    check(dy < 1e-3f, "...facing the way it was dragged", std::to_string(dy * 57.2958f) + "\u00b0 off");
                    w.seats.back().yaw += 0.7f;                                    // one turned by hand
                }
                if (!plantTargets.empty()) {
                    a.setSurfaces({static_cast<size_t>(plantTargets[0])}, kSurfObject);
                    handSet.plant = a.objects[plantTargets[0]].name;
                }
                for (size_t i = 0; i < a.objects.size(); ++i) {           // the first thing that isn't a plant, moved 0.5 m
                    Object& o = a.objects[i];
                    if (o.deleted || o.hidden || o.skybox || o.category == kPlants) continue;
                    a.pushUndo(i);
                    o.pivot[12] += 0.5f;
                    a.apply(o);
                    handSet.moved = o.name;
                    objectMiddle(o, handSet.movedAt);
                    break;
                }
                handSet.seats = w.seats;
                handSet.spawns = w.spawns.size();
                handSet.colliders = w.colliders.size();
                handSet.file = dir / (L"saved again " + widen(stemOf(home)) + L".fenv");
                std::error_code ec;
                fs::remove(handSet.file, ec);
                check(a.saveEnvironment(narrow(handSet.file.wstring()), false, false), "it saves", narrow(handSet.file.filename().wstring()));
                return 2;
            });
            stages.push_back([this] {
                if (!homeOpen || handSet.file.empty()) return 1;
                if (a.saving) return -1;
                std::string status;
                { std::lock_guard<std::mutex> l(a.statusMutex); status = a.saveStatus; }
                check(status.rfind("Saved", 0) == 0, "...and it's written", status);
                a.dirty = false;
                a.open({narrow(handSet.file.wstring())}, false);
                return 2;
            });
            stages.push_back([this, home] {
                if (!homeOpen || handSet.file.empty()) return 1;
                if (a.loadState != 0 || a.isLoading() || !a.scene || a.uploading || a.texLoading || a.walkJob || a.walkPending) return -1;
                const HomeWorld& w = a.scene->world;
                int same = 0;
                std::string off;
                for (const WorldPoint& was : handSet.seats) {
                    bool found = false;
                    for (const WorldPoint& now : w.seats)
                        if (now.name == was.name && dist3(now.pos, was.pos) < 1e-3f && std::fabs(now.yaw - was.yaw) < 1e-3f && dist3(now.exit, was.exit) < 1e-3f) found = true;
                    same += found;
                    if (!found && off.size() < 200) off += (off.empty() ? "; not: " : ", ") + was.name;
                }
                check(same == static_cast<int>(handSet.seats.size()) && w.seats.size() == handSet.seats.size(),
                      "opened again, every seat is where it was put, facing the way it was turned",
                      std::to_string(same) + " of " + std::to_string(handSet.seats.size()) + " (" + std::to_string(w.seats.size()) + " there)" + off);
                check(w.spawns.size() == handSet.spawns && w.colliders.size() == handSet.colliders, "...the spawns and the surfaces",
                      std::to_string(w.spawns.size()) + " spawns, " + std::to_string(w.colliders.size()) + " surfaces (saved " +
                      std::to_string(handSet.spawns) + ", " + std::to_string(handSet.colliders) + ")");
                if (!handSet.plant.empty()) {
                    int named = 0, colliders = 0;   // (several objects can share a name: the one set is among them)
                    for (const Object& o : a.objects) if (!o.deleted && o.name == handSet.plant) { ++named; colliders += a.surfaceMode(o) == kSurfObject; }
                    check(colliders > 0, "...the plant set to Collider", handSet.plant + ": " + std::to_string(colliders) + " of " + std::to_string(named) + " so named");
                }
                if (!handSet.moved.empty()) {
                    float best = 1e30f;
                    for (const Object& o : a.objects) {
                        if (o.deleted || o.name != handSet.moved) continue;
                        float c[3];
                        objectMiddle(o, c);
                        best = std::min(best, dist3(c, handSet.movedAt));
                    }
                    check(best < 1e-3f, "...the object moved, where it was moved", handSet.moved + (best < 1e29f ? ", " + std::to_string(best) + " m off" : ": not there"));
                }
                screenshot(("auto_" + stemOf(home) + "_saved_again").c_str());
                a.dirty = false;
                std::error_code ec;
                fs::remove(handSet.file, ec);
                return 1;
            });
        }
        stages.push_back([this] {
            log("");
            log("done: %d passed, %d failed", passes, fails);
            finish();
            return 1;
        });
    }

    void build() {
        // ── A slow load asks; Stop Loading stops it, and the stopped load's result never shows up
        stages.push_back([this] { a.open(paths, false); a.loadPromptAfter = 0.05f; return 1; });
        stages.push_back([this] {
            if (!a.loadPromptOpen && a.isLoading()) return -1;
            check(a.loadPromptOpen, "a load that takes too long asks whether to keep waiting");
            return 3;                                     // drawn from the next frame
        });
        stages.push_back([this] {
            screenshot("00_still_loading");
            a.stopLoading();
            check(a.loadState == 0 && !a.scene && !a.isLoading(), "Stop Loading stops it");
            return 270;                                   // 3 s: long enough for the stopped load to have finished
        });
        stages.push_back([this] {
            check(a.loadState == 0 && !a.scene, "the stopped load doesn't appear later");
            return 1;
        });
        // ── Load
        stages.push_back([this] {
            if (isFootprintApk(paths[0])) {   // a footprint is paired with a vista beside it (the test opens the room alone)
                const std::vector<std::string> v = vistasBeside(paths[0]);
                check(!v.empty() && isVistaApk(v[0]), "the vistas beside a footprint are found to pair it with", std::to_string(v.size()) + (v.empty() ? "" : ", e.g. " + prettyHome(v[0])));
            }
            a.open(paths, false);
            return 5;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || !a.scene || a.uploading || a.texLoading || a.objects.empty() || !a.rendered) return -1;
            check(true, "home loaded", std::to_string(a.objects.size()) + " objects, " + std::to_string(a.scene->world.colliders.size()) + " surfaces");
            for (const fs::path& f : {a.worldFile(), a.editsFile()}) {   // put back as found when the test ends
                std::ifstream in(f, std::ios::binary);
                saved.push_back({f, static_cast<bool>(in), std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>())});
            }
            a.frameAll();
            return 20;
        });
        stages.push_back([this] { screenshot("01_loaded"); return 1; });
        // World > Trim What Can't Be Seen, then Put Back
        stages.push_back([this] {
            trisBeforeTrim = 0;
            for (const MeshData& md : a.scene->meshes) trisBeforeTrim += md.indices.size();
            a.showTrimmed = true;
            a.startTrim(300);   // (a quick one: the same pass from fewer spots)
            check(a.trimJob != nullptr, "World > Trim What Can't Be Seen starts");
            return 2;
        });
        stages.push_back([this] {
            if (a.trimJob) return -1;   // (a minute or so)
            size_t after = 0;
            for (const MeshData& md : a.scene->meshes) after += md.indices.size();
            check(!a.untrimmed.empty() && after != trisBeforeTrim && !a.trimmedGuide.empty(), "...takes out what can't be seen, shown red",
                  std::to_string(trisBeforeTrim / 3) + " -> " + std::to_string(after / 3) + " triangle indices/3; " + a.trimStatus);
            screenshot("13_trimmed");
            a.putBackTrimmed();
            size_t back = 0;
            for (const MeshData& md : a.scene->meshes) back += md.indices.size();
            check(back == trisBeforeTrim && a.untrimmed.empty() && a.trimmedGuide.empty(), "...and Put Back What Was Trimmed brings it all back",
                  std::to_string(back / 3));
            a.showTrimmed = false;
            a.dirty = false;
            return 2;
        });
        // ── Blender's window: an area dragged by its editor button docks elsewhere; Reset Layout puts it back;
        // workspaces; F3, Shift+A and X open their menus
        stages.push_back([this] {
            const int o = static_cast<int>(Studio::Editor::Outliner), v = static_cast<int>(Studio::Editor::Viewport);
            check(a.editorDock[o] != 0 && a.editorDock[v] != 0 && a.editorDock[o] != a.editorDock[v], "the areas start in Blender's layout (each its own)");
            outlinerDockWas = a.editorDock[o];
            const ImVec2 from = a.editorButtonAt[o], to = a.areaCentre[v];
            moveTo(from); moveTo(from); press(true); queue.push_back(In{});
            for (int k = 1; k <= 30; ++k) moveTo(ImVec2(from.x + (to.x - from.x) * k / 30, from.y + (to.y - from.y) * k / 30));
            for (int k = 0; k < 8; ++k) moveTo(to);   // over the target while the docking preview shows
            press(false);
            queue.push_back(In{}); queue.push_back(In{});
            return 4;
        });
        stages.push_back([this] {
            const int o = static_cast<int>(Studio::Editor::Outliner), v = static_cast<int>(Studio::Editor::Viewport);
            check(a.editorDock[o] != outlinerDockWas && a.editorDock[o] == a.editorDock[v], "dragging the Outliner by its editor button docks it with the 3D Viewport",
                  a.editorDock[o] == outlinerDockWas ? "it stayed where it was" : a.editorDock[o] == 0 ? "it floats, undocked" : "");
            screenshot("01_area_moved");
            a.layoutWanted = true;                      // Window > Reset Layout
            return 3;
        });
        stages.push_back([this] {
            const int o = static_cast<int>(Studio::Editor::Outliner), v = static_cast<int>(Studio::Editor::Viewport);
            check(a.editorDock[o] != 0 && a.editorDock[o] != a.editorDock[v], "Window \u203a Reset Layout puts the areas back");
            a.setWorkspace(1);
            return 3;
        });
        stages.push_back([this] {
            check(a.workspace == 1 && a.inspectorTab == Studio::InspectorTab::Navmesh, "the Walking workspace shows Properties \u203a Navmesh");
            screenshot("01_walking_workspace");
            a.setWorkspace(0);
            key(ImGuiKey_F3);
            return 3;
        });
        stages.push_back([this] {
            check(a.searchShowing, "F3 opens Menu Search");
            key(ImGuiKey_Escape);
            return 2;
        });
        stages.push_back([this] {
            check(!a.searchShowing, "...and Esc closes it");
            return 1;
        });

        // ── Pick a mid-sized object, centred in view
        stages.push_back([this] {
            float best = 1e30f;
            for (size_t i = 0; i < a.objects.size(); ++i) {
                const Object& o = a.objects[i];
                if (!a.canBeSurface(o) || o.hidden || o.category == kPlants) continue;
                float mn[3], mx[3];
                a.worldBounds(o, mn, mx);
                const float d = dist3(mn, mx);
                if (d <= 0.4f || std::fabs(d - 2.0f) >= best) continue;
                std::vector<u32> fl, wl;                      // furniture-like: something to stand on and sides
                a.classifyObject(o, fl, wl);
                if (fl.size() < 4 || wl.size() < 4) continue;
                best = std::fabs(d - 2.0f);
                obj = static_cast<int>(i);
            }
            // Nothing edited yet: the home is as it was opened (a saved walkable area is shown as saved, not re-baked into it)
            check(!a.dirty && !a.worldEdited, "opening it and looking round changes nothing in it",
                  std::string(a.dirty || a.worldEdited ? "edited" : "not edited") + (a.walkSaved() ? " (it has a saved walkable area)" : ""));
            check(obj >= 0, "found an object to edit", obj >= 0 ? a.objects[obj].label : "");
            if (obj < 0) { stage = stages.size() - 2; return 0; }
            a.selected = obj; a.wKind = a.wIndex = -1;
            a.frameSelected();
            a.cam.dist *= 1.6f;
            return 15;
        });

        // ── Objects: move (centre), move on X, rotate, scale — through the gizmo, with the mouse
        gizmoDrag("object: drag the gizmo centre", Tool::Move, 3, ImVec2(70, 30));
        stages.push_back([this] {
            float m[16]; current(m);
            const float d = dist3(&m[12], &before[12]);
            check(d > 0.02f, "object moves with the gizmo (screen drag)", f3(&before[12]) + " -> " + f3(&m[12]));
            return 2;
        });
        gizmoDrag("object: drag the X arrow", Tool::Move, 0, ImVec2(80, 0));
        stages.push_back([this] {
            float m[16]; current(m);
            const float dx = m[12] - before[12], dy = m[13] - before[13], dz = m[14] - before[14];
            check(std::fabs(dx) > 0.02f && std::fabs(dy) < 1e-3f && std::fabs(dz) < 1e-3f, "object moves along X only on the X arrow",
                  f3(&before[12]) + " -> " + f3(&m[12]));
            return 2;
        });
        gizmoDrag("object: drag the rotate ring", Tool::Rotate, 4, ImVec2(40, 60));
        stages.push_back([this] {
            float m[16]; current(m);
            float rot = 0;
            for (int k = 0; k < 11; ++k) if (k % 4 != 3) rot += std::fabs(m[k] - before[k]);
            check(rot > 0.05f && dist3(&m[12], &before[12]) < 1e-3f, "object rotates with the gizmo (and stays put)", "change " + std::to_string(rot));
            return 2;
        });
        gizmoDrag("object: drag the X scale handle", Tool::Scale, 0, ImVec2(60, 0));
        stages.push_back([this] {
            float m[16]; current(m);
            check(std::fabs(colLen(m, 0) - colLen(before, 0)) > 0.05f, "object scales with the gizmo",
                  std::to_string(colLen(before, 0)) + " -> " + std::to_string(colLen(m, 0)));
            return 2;
        });
        stages.push_back([this] { screenshot("02_object_edited"); return 1; });
        // Each drag is one undo step: four Ctrl+Z bring it back.
        stages.push_back([this] { for (int k = 0; k < 4; ++k) { key(ImGuiKey_Z, true); queue.push_back(In{}); } return 3; });
        stages.push_back([this] {
            const Object& o = a.objects[obj];
            float d = 0;
            for (int k = 0; k < 16; ++k) d += std::fabs(o.pivot[k] - o.pivot0[k]);
            check(d < 1e-3f, "Ctrl+Z x4 undoes the four drags", "difference " + std::to_string(d));
            return 2;
        });
        // Keyboard tools
        stages.push_back([this] { key(ImGuiKey_R); queue.push_back(In{}); return 1; });
        stages.push_back([this] { check(a.tool == Tool::Rotate, "R picks Rotate"); key(ImGuiKey_S); queue.push_back(In{}); return 1; });
        stages.push_back([this] { check(a.tool == Tool::Scale, "S picks Scale"); key(ImGuiKey_G); queue.push_back(In{}); return 1; });
        stages.push_back([this] { check(a.tool == Tool::Move, "G picks Move"); return 1; });
        // Clicking an object in the viewport selects the one in front there. Clicked where an object is what a click
        // hits: no world item's marker or shape on it (a click on a seat or a spawn selects that, as it should): the
        // edited object's centre when that is such a spot, else the nearest one to it.
        stages.push_back([this] {
            a.selected = -1; a.wKind = a.wIndex = -1;
            clickAt = ImVec2(-1, -1); clickNote.clear(); clickWant = -1;
            float mn[3], mx[3];
            a.worldBounds(a.objects[obj], mn, mx);
            const float ty = std::tan(kFovY * 0.5f), tx = ty * std::max(1.0f, a.viewSize.x) / std::max(1.0f, a.viewSize.y);
            float pose[16], view[16], proj[16], vp[16];
            a.cam.pose(pose); invert(pose, view); glProjection(tx, ty, proj); mul(proj, view, vp);
            auto onIt = [&](ImVec2 p) {
                if (p.x < a.viewPos.x + 40 || p.y < a.viewPos.y + 40 || p.x > a.viewPos.x + a.viewSize.x - 40 || p.y > a.viewPos.y + a.viewSize.y - 40) return false;
                int k, i;
                float h[3], ts;
                return a.pick(p.x, p.y) >= 0 && !a.worldUnder(p.x, p.y, vp, k, i, h) && a.pickSplat(p.x, p.y, ts) < 0;
            };
            const float c[3] = {(mn[0] + mx[0]) / 2, (mn[1] + mx[1]) / 2, (mn[2] + mx[2]) / 2};
            ImVec2 mid(a.viewPos.x + a.viewSize.x / 2, a.viewPos.y + a.viewSize.y / 2);
            const bool midOn = a.screenOf(c, mid);
            if (midOn && onIt(mid)) clickAt = mid;
            else {
                float best = 1e30f;
                for (int gy = 1; gy < 24; ++gy)
                    for (int gx = 1; gx < 24; ++gx) {
                        const ImVec2 p(a.viewPos.x + a.viewSize.x * gx / 24, a.viewPos.y + a.viewSize.y * gy / 24);
                        const float d = std::hypot(p.x - mid.x, p.y - mid.y);
                        if (d < best && onIt(p)) { best = d; clickAt = p; }
                    }
                int k, i;
                float h[3];
                clickNote = midOn && a.worldUnder(mid.x, mid.y, vp, k, i, h) ? " (beside a world item at its centre)" : " (its centre isn't on it)";
            }
            if (clickAt.x >= 0) { clickWant = a.pick(clickAt.x, clickAt.y); click(clickAt); }
            return 3;
        });
        stages.push_back([this] {
            check(clickAt.x >= 0 && a.selected >= 0 && a.selected == clickWant, "clicking in the viewport selects an object",
                  clickAt.x < 0 ? std::string("no object on screen to click") : (a.selected >= 0 ? a.objects[a.selected].label : std::string("nothing")) + clickNote);
            a.selected = obj;
            return 2;
        });

        // ── The explorer: every eye button hovered (no ImGui ID conflicts), and folders hide what's in them
        stages.push_back([this] {
            eyes = a.testEyes;
            check(!eyes.empty(), "the explorer shows eye buttons", std::to_string(eyes.size()) + " visible");
            for (const auto& e : eyes) { moveTo(e.at); queue.push_back(In{}); queue.push_back(In{}); }
            return 2;
        });
        stages.push_back([this] {
            check(idConflictFrames == 0, "no ImGui ID conflicts while hovering every eye", idConflictWhere);
            folderEye = -1;
            for (size_t k = 0; k < eyes.size(); ++k) if (eyes[k].members.size() > 1) { folderEye = static_cast<int>(k); break; }
            check(folderEye >= 0, "found a folder to hide");
            if (folderEye < 0) return 0;
            const ImVec2 p = eyes[folderEye].at;
            moveTo(p); moveTo(p); press(true); queue.push_back(In{}); press(false); queue.push_back(In{}); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            if (folderEye < 0) return 0;
            int hidden = 0;
            for (size_t i : eyes[folderEye].members) hidden += a.objects[i].hidden;
            check(hidden == static_cast<int>(eyes[folderEye].members.size()), "clicking a folder's eye hides everything in it",
                  std::to_string(hidden) + " of " + std::to_string(eyes[folderEye].members.size()));
            const ImVec2 p = eyes[folderEye].at;
            moveTo(p); press(true); queue.push_back(In{}); press(false); queue.push_back(In{}); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            if (folderEye < 0) return 0;
            int shown = 0;
            for (size_t i : eyes[folderEye].members) shown += !a.objects[i].hidden;
            check(shown == static_cast<int>(eyes[folderEye].members.size()), "clicking it again shows them all");
            // a single row's eye
            for (const auto& e : eyes)
                if (e.members.size() == 1) {
                    single = static_cast<int>(e.members[0]);
                    moveTo(e.at); moveTo(e.at); press(true); queue.push_back(In{}); press(false); queue.push_back(In{}); queue.push_back(In{});
                    break;
                }
            return 3;
        });
        stages.push_back([this] {
            if (single >= 0) {
                check(a.objects[single].hidden, "an object's eye hides just it", a.objects[single].label);
                a.toggleHidden(static_cast<size_t>(single));
            }
            return 1;
        });

        // ── Surfaces from meshes
        stages.push_back([this] {
            collidersBefore = a.scene->world.colliders.size();
            a.setSurfaces({static_cast<size_t>(obj)}, kSurfSolid);
            const int at = a.surfaceIndex(a.objects[obj]);
            check(at >= 0 && a.scene->world.colliders[at].role == WorldCollider::Solid && a.surfaceParts(a.objects[obj]).size() == 1, "object becomes a surface (one)");
            return 2;
        });
        gizmoDrag("surface object: move", Tool::Move, 3, ImVec2(-60, 20));
        stages.push_back([this] {
            const int at = a.surfaceIndex(a.objects[obj]);
            float w[16];
            mul(a.objects[obj].pivot, a.objects[obj].offset, w);
            float d = 0;
            if (at >= 0) for (int k = 0; k < 16; ++k) d += std::fabs(a.scene->world.colliders[at].world[k] - w[k]);
            check(at >= 0 && d < 1e-4f, "its surface follows the object when moved");
            WorldRuntime rt;
            rt.build(walkWorld(*a.scene));
            check(rt.hasFloor(), "Frame Home's walker finds floor");
            return 2;
        });
        stages.push_back([this] {
            a.deleteSelected();
            check(a.surfaceIndex(a.objects[obj]) < 0 && a.objects[obj].deleted, "deleting the object removes its surface");
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            check(!a.objects[obj].deleted && a.surfaceIndex(a.objects[obj]) >= 0, "one Ctrl+Z brings back both");
            return 1;
        });
        stages.push_back([this] {
            const std::vector<size_t> all = a.surfaceCandidates();
            const size_t n0 = a.scene->world.colliders.size();
            linkedBefore = 0;
            for (const WorldCollider& c : a.scene->world.colliders) linkedBefore += !c.mesh.empty();
            a.setSurfaces(all, kSurfSolid);
            size_t linked = 0;
            for (const WorldCollider& c : a.scene->world.colliders) linked += !c.mesh.empty() && c.role == WorldCollider::Solid;
            check(linked == all.size() && !all.empty(), "All Visible Meshes > Make Surfaces", std::to_string(all.size()) + " meshes, " + std::to_string(n0) + " -> " + std::to_string(a.scene->world.colliders.size()) + " surfaces");
            a.selected = -1; a.wKind = a.wIndex = -1;
            a.frameAll();
            return 15;
        });
        stages.push_back([this] { screenshot("03_all_walkable"); return 1; });
        stages.push_back([this] {
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            size_t linked = 0;
            std::string which;
            for (const WorldCollider& c : a.scene->world.colliders)
                if (!c.mesh.empty()) { ++linked; which += (which.empty() ? "" : ", ") + c.name + " [" + c.mesh + "]"; }
            check(linked == linkedBefore, "Ctrl+Z undoes making them all surfaces",
                  std::to_string(linked) + " mesh surfaces, " + std::to_string(linkedBefore) + " before: " + which);
            return 1;
        });

        // ── Surface from the object panel: walk on its flat parts, its steep parts stop you; the right-click menu; a turn
        stages.push_back([this] {
            a.selected = obj; a.wKind = a.wIndex = -1;
            a.frameSelected();
            a.cam.dist *= 1.6f;
            a.cam.pitch = -0.6f;            // from above: the floor part shows
            for (ImVec2& p : a.surfButtonAt) p = ImVec2(-1, -1);
            a.showInspectorTab(Studio::InspectorTab::Physics);   // (the Collision panel)
            a.surfScroll = true;                           // in view, however small the window
            return 10;
        });
        stages.push_back([this] {
            a.setSurfaces({static_cast<size_t>(obj)}, kSurfNone);
            if (a.surfButtonAt[kSurfSolid].x < 0) { check(false, "Physics shows the Collision choices"); return 0; }
            click(a.surfButtonAt[kSurfSolid]);
            return 4;
        });
        stages.push_back([this] {
            const std::vector<int> parts = a.surfaceParts(a.objects[obj]);
            const size_t total = a.scene->meshes[a.objects[obj].scene].indices.size() / 3;
            const size_t got = parts.size() == 1 ? a.scene->world.colliders[parts[0]].indices.size() / 3 : 0;
            check(parts.size() == 1 && a.scene->world.colliders[parts[0]].role == WorldCollider::Solid && a.surfaceMode(a.objects[obj]) == kSurfSolid && got > 0 && got <= total,
                  "Surface makes it one surface, simplified for walking", std::to_string(got) + " of " + std::to_string(total) + " triangles");
            // Frame Home's walker: stands on its flat top, is stopped by its steep side.
            HomeWorld hw;
            for (int p : parts) hw.colliders.push_back(a.scene->world.colliders[p]);
            WorldRuntime rt;
            rt.build(hw);
            float bestF = 0, bestW = 0, fc[3] = {}, wc[3] = {}, wn[3] = {};
            struct Flat { float area; float p[9]; };
            std::vector<Flat> flats;
            for (const WorldCollider& c : hw.colliders) {
                const std::vector<float> wp = worldMeshPositions(c);
                for (size_t t = 0; t + 2 < c.indices.size(); t += 3) {
                    const float* p0 = &wp[c.indices[t] * 3]; const float* p1 = &wp[c.indices[t + 1] * 3]; const float* p2 = &wp[c.indices[t + 2] * 3];
                    const float e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]}, e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
                    float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                    const float L = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    if (L < 1e-9f) continue;
                    const bool fl = n[1] / L > 0.9f;                       // flat enough to stand on
                    if (!fl && std::fabs(n[1]) / L > 0.2f) continue;      // else a near-vertical one to walk into
                    if (fl) { Flat f{L * 0.5f, {}}; std::copy_n(p0, 3, f.p); std::copy_n(p1, 3, f.p + 3); std::copy_n(p2, 3, f.p + 6); flats.push_back(f); continue; }
                    float& best = bestW;
                    if (L * 0.5f <= best) continue;
                    best = L * 0.5f;
                    float* cc = wc;
                    for (int k = 0; k < 3; ++k) cc[k] = (p0[k] + p1[k] + p2[k]) / 3;
                    if (!fl) for (int k = 0; k < 3; ++k) wn[k] = n[k] / L;
                }
            }
            // the largest flat face that is the top there: nothing of the object lies on it within a step (a rug, a
            // second floor layer a few cm up: you'd stand on that instead)
            std::sort(flats.begin(), flats.end(), [](const Flat& x, const Flat& y) { return x.area > y.area; });
            auto heightOn = [](const float* t, float x, float z, float& hy) {
                const float d = (t[5] - t[8]) * (t[0] - t[6]) + (t[6] - t[3]) * (t[2] - t[8]);
                if (std::fabs(d) < 1e-12f) return false;
                const float l1 = ((t[5] - t[8]) * (x - t[6]) + (t[6] - t[3]) * (z - t[8])) / d, l2 = ((t[8] - t[2]) * (x - t[6]) + (t[0] - t[6]) * (z - t[8])) / d;
                if (l1 < -1e-4f || l2 < -1e-4f || 1 - l1 - l2 < -1e-4f) return false;
                hy = l1 * t[1] + l2 * t[4] + (1 - l1 - l2) * t[7];
                return true;
            };
            for (size_t i = 0; i < flats.size() && i < 200 && bestF == 0; ++i) {
                const float* t = flats[i].p;
                const float m[3] = {(t[0] + t[3] + t[6]) / 3, (t[1] + t[4] + t[7]) / 3, (t[2] + t[5] + t[8]) / 3};
                bool covered = false;
                for (const Flat& o : flats) { float hy; if (&o != &flats[i] && heightOn(o.p, m[0], m[2], hy) && hy > m[1] + 0.005f && hy < m[1] + 0.15f) { covered = true; break; } }
                if (covered) continue;
                bestF = flats[i].area;
                std::copy_n(m, 3, fc);
            }
            float h = 0;
            check(bestF > 0 && rt.floorAt(fc[0], fc[2], fc[1] + 0.05f, 0.1f, 0.2f, h) && std::fabs(h - fc[1]) < 0.02f, "Frame Home stands on its flat part", f3(fc));
            if (bestW > 0) {
                const float hl = std::sqrt(wn[0] * wn[0] + wn[2] * wn[2]);
                const float nx = wn[0] / hl, nz = wn[2] / hl;
                float x = wc[0] + nx * 0.5f, z = wc[2] + nz * 0.5f;
                const float x0 = x, z0 = z;
                for (int k = 0; k < 20; ++k) rt.move(x, z, wc[1] - 0.935f, -nx * 0.05f, -nz * 0.05f);   // frame-sized steps, as walking does
                const float went = (x0 - x) * nx + (z0 - z) * nz;
                check(went < 0.4f, "...and its too-steep part stops you", "moved " + std::to_string(went) + " m of 1 m towards it");
            } else check(false, "...and its too-steep part stops you", "no upright face");
            screenshot("09_wall_floor");
            return 1;
        });
        // A right click on the object (no drag) opens its menu.
        stages.push_back([this] {
            float mn[3], mx[3];
            a.worldBounds(a.objects[obj], mn, mx);
            const float c[3] = {(mn[0] + mx[0]) / 2, (mn[1] + mx[1]) / 2, (mn[2] + mx[2]) / 2};
            ImVec2 sp;
            if (!a.screenOf(c, sp)) { check(false, "right-click opens the object menu", "object off screen"); return 0; }
            moveTo(sp); moveTo(sp); pressB(1, true); queue.push_back(In{}); pressB(1, false); queue.push_back(In{});
            return 4;
        });
        stages.push_back([this] {
            check(a.objMenuOpen && a.menuObject >= 0 && a.selected == a.menuObject, "right-clicking an object opens its menu (Auto / Surface / Walk through)",
                  a.menuObject >= 0 ? a.objects[a.menuObject].label : "");
            screenshot("10_object_menu");
            key(ImGuiKey_Escape); queue.push_back(In{});
            return 3;
        });
        // Turning it 90 deg: its surface turns with it (still one, every triangle), and one Ctrl+Z undoes the turn.
        stages.push_back([this] {
            a.selected = obj;
            Object& o = a.objects[obj];
            std::memcpy(before, o.pivot, 64);
            a.pushUndo(obj);
            float rx[16] = {1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1}, t[16], ti[16], m[16];
            translation(t, o.pivot[12], o.pivot[13], o.pivot[14]);
            translation(ti, -o.pivot[12], -o.pivot[13], -o.pivot[14]);
            mul(rx, ti, m); mul(t, m, m); mul(m, o.pivot, o.pivot);
            a.apply(o);
            a.transformDone(obj);
            const std::vector<int> parts = a.surfaceParts(a.objects[obj]);
            float w[16];
            mul(o.pivot, o.offset, w);
            float d = 0;
            if (parts.size() == 1) for (int k = 0; k < 16; ++k) d += std::fabs(a.scene->world.colliders[parts[0]].world[k] - w[k]);
            check(parts.size() == 1 && d < 1e-4f, "turning it on its side turns its surface with it (still one)");
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            check(std::memcmp(a.objects[obj].pivot, before, 64) == 0 && a.surfaceParts(a.objects[obj]).size() == 1, "one Ctrl+Z undoes the turn");
            a.deleteSelected();
            check(a.surfaceParts(a.objects[obj]).empty(), "deleting a Surface object removes its surface");
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            check(!a.objects[obj].deleted && a.surfaceParts(a.objects[obj]).size() == 1, "Ctrl+Z brings the object and its surface back");
            return 1;
        });

        // ── Draw Floor: fill its flat faces (walkable even on furniture), the brush erases, one Ctrl+Z each
        stages.push_back([this] {
            // Its own object: furniture-like, inside the walkable area's reach (a home's invisible walls keep the
            // area to its play space; one beyond them is never stood on), else the one edited above.
            a.rebakeWalk();
            drawObj = obj;
            float best = 1e30f;
            for (size_t i = 0; i < a.objects.size() && a.walkShown; ++i) {
                const Object& o = a.objects[i];
                if (!a.canBeSurface(o) || o.hidden || o.category == kPlants) continue;
                float mn[3], mx[3];
                a.worldBounds(o, mn, mx);
                const float d = dist3(mn, mx);
                int cx, cz;
                if (d <= 0.4f || std::fabs(d - 1.5f) >= best || !a.walkShown->cellOf((mn[0] + mx[0]) * 0.5f, (mn[2] + mx[2]) * 0.5f, cx, cz)) continue;
                // furniture-like: its top, at the middle, has the room to stand over it (else its flat faces are
                // under itself or under something else, and never stood on)
                bool room = false;
                for (const WalkSpan* s = a.walkShown->begin(cx, cz); s != a.walkShown->end(cx, cz); ++s) {
                    if (std::fabs(s->hi - mx[1]) > 0.1f) continue;
                    room = true;
                    for (const WalkSpan* u = s + 1; u != a.walkShown->end(cx, cz); ++u) if (u->lo < s->hi + a.walkEdit.headroom) room = false;
                    break;
                }
                if (!room) continue;
                std::vector<u32> fl, wl;
                a.classifyObject(o, fl, wl);
                if (fl.size() < 4) continue;
                best = std::fabs(d - 1.5f);
                drawObj = static_cast<int>(i);
            }
            const size_t partsBefore = a.surfaceParts(a.objects[drawObj]).size();
            a.fillDrawnFloor(static_cast<size_t>(drawObj), true);
            const int f = a.drawnFloorIndex(a.objects[drawObj]);
            check(f >= 0 && a.scene->world.colliders[f].role == WorldCollider::Walkable && a.surfaceParts(a.objects[drawObj]).size() == partsBefore,
                  "Fill Flat Faces draws a floor on it (its own part; the surface stays)", f >= 0 ? std::to_string(a.scene->world.colliders[f].indices.size() / 3) + " triangles" : "none");
            // its drawn faces: walkable (where there's headroom over them) once the area is baked
            a.rebakeWalk();
            int faces = 0, walk = 0;
            float at[3] = {};
            if (f >= 0 && a.walkShown) {
                const WorldCollider& c = a.scene->world.colliders[f];
                const std::vector<float> wp = worldMeshPositions(c);
                for (size_t t = 0; t + 2 < c.indices.size(); t += 3) {
                    const float* p0 = &wp[c.indices[t] * 3]; const float* p1 = &wp[c.indices[t + 1] * 3]; const float* p2 = &wp[c.indices[t + 2] * 3];
                    const float m[3] = {(p0[0] + p1[0] + p2[0]) / 3, (p0[1] + p1[1] + p2[1]) / 3, (p0[2] + p1[2] + p2[2]) / 3};
                    float h = 0;
                    ++faces;
                    if (a.walkShown->floorAt(m[0], m[2], m[1] + 0.05f, 0.1f, 0.1f, h)) { if (!walk++) std::copy_n(m, 3, at); }
                    else if (!faces || at[1] == 0) std::copy_n(m, 3, at);
                }
            }
            check(walk > 0, "...and you can stand on it", std::to_string(walk) + " of " + std::to_string(faces) + " faces, e.g. " + f3(at));
            std::copy_n(at, 3, wallAt);
            return 2;
        });
        stages.push_back([this] {
            a.fillDrawnFloor(static_cast<size_t>(drawObj), false);
            check(a.drawnFloorIndex(a.objects[drawObj]) < 0, "Clear takes the floor drawn on it away");
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            check(a.drawnFloorIndex(a.objects[drawObj]) >= 0, "Ctrl+Z brings the drawn floor back");
            a.fillDrawnFloor(static_cast<size_t>(drawObj), false);
            a.rebakeWalk();
            return 2;
        });
        // ── Draw Floor's brush on the walkable area: erase where you stand, paint it back, one undo step each
        stages.push_back([this] {
            paintAt[1] = -1e30f;
            if (a.walkShown && !a.scene->world.spawns.empty()) {
                const float* sp = a.scene->world.spawns[0].pos;
                float h;
                if (a.walkShown->floorAt(sp[0], sp[2], sp[1] + 0.3f, 0.6f, 1.0f, h) && a.walkShown->walkable(sp[0], sp[2], h)) { paintAt[0] = sp[0]; paintAt[1] = h; paintAt[2] = sp[2]; }
            }
            check(paintAt[1] > -1e29f, "the spawn stands on the walkable area (to paint on)", f3(paintAt));
            paintsBefore = a.scene->world.walkPaint.size();
            a.pushWorldUndo(); a.strokeFrom = a.scene->world.walkPaint.size();
            a.paintDab(paintAt, 0.6f, true);
            a.rebakeWalk();
            check(a.walkShown && !a.walkShown->walkable(paintAt[0], paintAt[2], paintAt[1]), "Shift+brush erases the floor under it");
            a.pushWorldUndo(); a.strokeFrom = a.scene->world.walkPaint.size();
            a.paintDab(paintAt, 0.8f, false);
            a.rebakeWalk();
            check(a.walkShown && a.walkShown->walkable(paintAt[0], paintAt[2], paintAt[1]), "the brush paints it back (the later dab wins)");
            HomeWorld r;
            check(worldFromJson(worldToJson(a.scene->world), r) && r.walkPaint.size() == paintsBefore + 2, "the dabs are saved with the world");
            key(ImGuiKey_Z, true); queue.push_back(In{}); key(ImGuiKey_Z, true); queue.push_back(In{});
            return 5;
        });
        stages.push_back([this] {
            check(a.scene->world.walkPaint.size() == paintsBefore, "Ctrl+Z takes back each stroke");
            a.rebakeWalk();
            return 2;
        });
        // ── Draw Floor's other shapes where you stand: a rectangle erased from a corner (the floor inside goes, beside
        //    it stays), a polygon round the same spot painted back, both saved, each one undo step
        stages.push_back([this] {
            if (paintAt[1] < -1e29f) return 1;
            paintsBefore = a.scene->world.walkPaint.size();
            const float c0[3] = {paintAt[0] - 0.6f, paintAt[1], paintAt[2] - 0.6f}, c1[3] = {paintAt[0] + 0.6f, paintAt[1], paintAt[2] + 0.6f};
            a.pushWorldUndo(); a.strokeFrom = a.scene->world.walkPaint.size();
            check(a.addShape(Studio::rectStroke(c0, c1, 0), true), "a rectangle dragged corner to corner is drawn");
            a.rebakeWalk();
            check(a.walkShown && !a.walkShown->walkable(paintAt[0], paintAt[2], paintAt[1]) && !a.walkShown->walkable(paintAt[0] + 0.45f, paintAt[2] - 0.45f, paintAt[1]),
                  "Shift+rectangle erases the floor inside it, out to its corners");
            const float tooSmall[3] = {c0[0] + 0.02f, c0[1], c0[2] + 0.02f};
            check(!a.addShape(Studio::rectStroke(c0, tooSmall, 0), false), "a click (no drag) makes no rectangle");
            a.shapeCorners = {{paintAt[0] - 1, paintAt[1], paintAt[2] - 1}, {paintAt[0] + 1, paintAt[1], paintAt[2] - 1}, {paintAt[0], paintAt[1], paintAt[2] + 1.2f}};
            check(a.closePolygon(false) && a.shapeCorners.empty(), "a polygon's corners close into one");
            a.rebakeWalk();
            check(a.walkShown && a.walkShown->walkable(paintAt[0], paintAt[2], paintAt[1]), "...and paint the floor back inside it");
            HomeWorld r;
            check(worldFromJson(worldToJson(a.scene->world), r) && r.walkPaint.size() == paintsBefore + 2 && r.walkPaint.back().shape == WalkStroke::Polygon &&
                  r.walkPaint[paintsBefore].shape == WalkStroke::Rect && r.walkPaint[paintsBefore].erase, "the rectangle and the polygon are saved with the world");
            key(ImGuiKey_Z, true); queue.push_back(In{}); key(ImGuiKey_Z, true); queue.push_back(In{});
            return 5;
        });
        stages.push_back([this] {
            if (paintAt[1] < -1e29f) return 1;
            check(a.scene->world.walkPaint.size() == paintsBefore, "Ctrl+Z takes back each shape");
            a.rebakeWalk();
            return 2;
        });
        // ── Import Video (FS_TEST_VIDEO: a video or GIF to import): made into a clip, put on a screen in front of the view,
        //    played (new pictures reach the renderer), heard near it and not far off, kept by a bake, one Ctrl+Z
        stages.push_back([this] {
            const char* v = std::getenv("FS_TEST_VIDEO");
            if (!v || !*v) { log("Import Video: skipped (set FS_TEST_VIDEO to a video to test it)"); return 1; }
            videoObjects = a.objects.size();
            a.importVideo(v);
            check(a.videoJob != nullptr, "Import Video starts making the clip", v);
            return 2;
        });
        stages.push_back([this] {
            if (!std::getenv("FS_TEST_VIDEO") || !*std::getenv("FS_TEST_VIDEO")) return 1;
            if (a.videoJob) return -1;                                   // (converting)
            check(a.objects.size() == videoObjects + 1 && a.selected == static_cast<int>(videoObjects), "...and puts it on a screen, selected", a.videoStatus);
            videoFrames = a.screens.framesShown();
            a.frameSelected();                                           // (the screenshot shows it)
            return 45;                                                   // (half a second of it)
        });
        stages.push_back([this] {
            if (!std::getenv("FS_TEST_VIDEO") || !*std::getenv("FS_TEST_VIDEO") || a.selected < 0) return 1;
            const Object& o = a.objects[a.selected];
            const MeshData& md = a.scene->meshes[o.scene];
            screenshot("14_video_screen");
            check(a.screens.count() == 1 && a.screens.framesShown() > videoFrames, "the screen plays (new pictures reach it)",
                  std::to_string(a.screens.framesShown() - videoFrames) + " frames in 45");
            const float* w = a.renderer.meshWorld(o.mesh);
            // heard: the camera put inside the near ring, then past the far one
            const float keep[3] = {a.cam.pivot[0], a.cam.pivot[1], a.cam.pivot[2]};
            const float keepDist = a.cam.dist;
            a.cam.pivot[0] = w[12] + w[8] * 1.0f; a.cam.pivot[1] = w[13]; a.cam.pivot[2] = w[14] + w[10] * 1.0f; a.cam.dist = 0.01f;
            a.updateVideos();
            const float nearHeard = a.screens.heard(0);
            a.cam.pivot[0] = w[12] + w[8] * (md.videoFar + 5); a.cam.pivot[2] = w[14] + w[10] * (md.videoFar + 5);
            a.updateVideos();
            const float farHeard = a.screens.heard(0);
            std::copy_n(keep, 3, a.cam.pivot); a.cam.dist = keepDist;
            char b[96];
            std::snprintf(b, sizeof b, "%.2f near, %.2f past %.1f m", nearHeard, farHeard, md.videoFar);
            check(nearHeard > 0.9f && farHeard == 0.0f, "its sound is heard in full near it and not at all past its far ring", b);
            // a bake keeps it: the screen's clip by its member name, and its audio area
            std::vector<u8> blob;
            std::string err;
            HslScene back;
            const bool baked = bakeScene(*a.scene, blob, err) && unbakeScene(blob.data(), blob.size(), back, err);
            bool kept = false;
            for (const MeshData& m : back.meshes) kept = kept || (m.video == videoMemberName(md.video) && m.videoFar == md.videoFar);
            check(baked && kept, "a bake keeps the screen and its clip (scene format 17)", err.empty() ? videoMemberName(md.video) : err);
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            if (!std::getenv("FS_TEST_VIDEO") || !*std::getenv("FS_TEST_VIDEO")) return 1;
            const Object& o = a.objects[videoObjects];
            check(a.screens.count() == 0 && o.deleted, "Ctrl+Z takes the screen away (and its sound)",
                  std::to_string(a.screens.count()) + " playing, deleted " + std::to_string(o.deleted) + ", drawn " + std::to_string(a.renderer.meshVisible(o.mesh)));
            return 1;
        });
        // ── Draw Wall / Draw Seats: a line dragged on the floor stands a wall along it; one along a sofa, a row of seats
        stages.push_back([this] {
            const float* p = paintAt;
            cBefore = a.scene->world.colliders.size(); sBefore = a.scene->world.seats.size();
            a.pushWorldUndo();
            a.strokePath.clear();
            for (int k = 0; k <= 20; ++k) { const float q[3] = {p[0] - 1 + 0.1f * k, p[1], p[2] + 0.6f}; a.extendStroke(q); }
            for (int k = 1; k <= 10; ++k) { const float q[3] = {p[0] + 1, p[1], p[2] + 0.6f + 0.1f * k}; a.extendStroke(q); }
            const int walls = a.commitDrawnWall();
            check(walls == 2 && a.scene->world.colliders.size() == cBefore + 2, "a line with a corner draws two invisible walls", std::to_string(walls));
            a.rebakeWalk();
            check(a.walkShown && !a.walkShown->walkable(p[0], p[2] + 0.6f, p[1]) && a.walkShown->walkable(p[0], p[2], p[1]),
                  "the drawn wall takes the walkable area along it, not beside it");
            a.strokePath.clear();
            for (int k = 0; k <= 18; ++k) { const float q[3] = {p[0] - 0.9f + 0.1f * k, p[1], p[2] - 0.5f}; a.extendStroke(q); }
            a.seatRow = true;
            const int seats = a.commitDrawnSeats();
            a.seatRow = false;
            check(seats == 3 && a.scene->world.seats.size() == sBefore + 3, "a 1.8 m line draws a row of 3 seats", std::to_string(seats));
            a.strokePath.clear();
            a.extendStroke(p);
            check(a.commitDrawnSeats() == 1, "a click draws one seat");
            a.strokePath.clear();
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            check(a.scene->world.colliders.size() == cBefore && a.scene->world.seats.size() == sBefore, "Ctrl+Z takes the drawn walls and seats back");
            a.rebakeWalk();
            return 2;
        });

        // ── World > Auto-generate Walkable Area: one step, a summary, saved for Frame Home, a re-run replaces it
        stages.push_back([this] {
            collidersBefore = a.scene->world.colliders.size();
            spawnsBefore = a.scene->world.spawns.size();
            // A home can come with its area already saved (Auto-generated before; a baked .fenv always carries one):
            // then that is what the viewport shows, else Frame Home's own bake of the home.
            walkSavedAtStart = a.walkSaved();
            walkGridAtStart = a.scene->world.walkGrid;
            check(a.walkShown && a.walkShown->any() && (walkSavedAtStart ? encodeWalkGrid(*a.walkShown) == a.scene->world.walkGrid : true),
                  walkSavedAtStart ? "before Auto-generate, the viewport shows the area saved with the home" : "before Auto-generate, the viewport previews the area Frame Home would bake",
                  a.walkShown ? std::to_string(static_cast<int>(a.walkReport.walkArea)) + " m2" : "none");
            a.selected = -1; a.wKind = a.wIndex = -1;
            a.frameAll();
            a.autoGenerate();
            return 6;
        });
        stages.push_back([this] {
            const auto& r = a.autoReport;
            int autos = 0;
            for (const WorldCollider& c : a.scene->world.colliders)   // the meshes' surfaces it made: Solid, one per mesh
                autos += Studio::isAuto(c.name) && !c.mesh.empty() && (c.role == WorldCollider::Solid || c.role == WorldCollider::Object) && c.kind == WorldCollider::Mesh;
            char d[240];
            std::snprintf(d, sizeof d, "%.1f m2 in %d areas, %d out of reach (%.0f m2), %.1f m2 bridged, %zu blockers, %d ledge cells, %.0f ms, spawn %s",
                          r.walk.walkArea, r.walk.areas, r.walk.unreached, r.walk.unreachedArea, r.walk.bridgedArea, r.walk.blockers.size(), r.walk.ledgeCells, r.ms,
                          r.spawnAdded ? "added" : "kept");
            // (a home with its own collision, Meta's colliders, is walked on that: nothing is added to its objects)
            const bool own = a.scene->world.hasHomeCollision();
            const bool made = own ? r.homeColliders > 0 && r.objects == 0 && r.colliders == 0 : r.objects > 0 && r.colliders > 0;
            check(r.ok && r.walk.walkArea > 1 && a.walkSaved() && autos == r.objects + r.colliders && made,
                  own ? "Auto-generate bakes the walkable area on the home's own collision and saves it with the home"
                      : "Auto-generate bakes the walkable area and saves it with the home", d);
            check(a.surfaceMode(a.objects[obj]) == kSurfSolid && !a.autoMade(a.objects[obj]), "...and keeps the surface set by hand");
            {   // the world items: walls (Wall-role boxes) and objects' collision (meshes); no seats or hotspots
                int walls = 0, objs = 0, seats = 0, hots = 0;
                for (const WorldCollider& c : a.scene->world.colliders) {
                    walls += c.name == "Auto wall" && c.role == WorldCollider::Wall && c.kind == WorldCollider::Box;
                    objs += (c.name.rfind("Auto surface", 0) == 0 && c.role == WorldCollider::Solid) || (c.name.rfind("Auto collider", 0) == 0 && c.role == WorldCollider::Object);
                }
                for (const WorldPoint& p : a.scene->world.seats) seats += p.name == "Auto seat";
                for (const WorldPoint& p : a.scene->world.hotspots) hots += p.name == "Auto hotspot";
                check(walls == 0 && r.walls == 0 && objs == r.objects + r.colliders && (own || r.objects > 0) && seats == 0 && hots == 0,
                      own ? "...and adds no surfaces, colliders, walls, seats or hotspots to its objects"
                          : "...and makes floor meshes surfaces and the other objects colliders (no walls, seats or hotspots)",
                      std::to_string(r.objects) + " surfaces, " + std::to_string(r.colliders) + " colliders, " + std::to_string(seats) +
                          " seats, " + std::to_string(hots) + " hotspots");
                genCounts = {walls, objs, seats + hots};   // (objs: surfaces + colliders)
                collidersAfter = a.scene->world.colliders.size();
            }
            firstGrid = a.scene->world.walkGrid;
            // Frame Home's side: world.json as written, read back, walked on
            HomeWorld back;
            const bool read = worldFromJson(worldToJson(a.scene->world), back);
            WorldRuntime rt;
            rt.build(back);
            const WorldPoint sp = back.spawns.empty() ? WorldPoint{} : back.spawns[0];
            float h = 0;
            check(read && rt.grid() && !back.spawns.empty() && rt.floorAt(sp.pos[0], sp.pos[2], sp.pos[1] + 0.3f, 0.45f, 1.2f, h),
                  "Frame Home reads the saved area from world.json and finds floor at the spawn", f3(sp.pos) + ", " + std::to_string(a.scene->world.walkGrid.size()) + " bytes");
            check(a.autoDoneAt.x >= 0, "the summary shows");
            screenshot("11_walk_summary");
            if (a.autoDoneAt.x >= 0) click(a.autoDoneAt);
            return 4;
        });
        stages.push_back([this] { check(a.autoDoneAt.x < 0, "Done closes the summary"); return 10; });
        stages.push_back([this] {
            check(a.walkGuideOn && a.walkGuideVerts > 0, "the viewport shows the area (walkable, edges, out of reach)", std::to_string(a.walkGuideVerts) + " vertices");
            screenshot("12_walk_area");
            return 1;
        });
        // A Wall surface always blocks: a small one dropped in the middle of the floor cuts the area there.
        stages.push_back([this] {
            float m[3];
            if (!a.walkShown || !Studio::walkMiddle(*a.walkShown, m)) { check(false, "a surface box placed on the floor blocks there", "no middle"); return 1; }
            std::copy_n(m, 3, wallAt);
            const bool before = a.walkShown->walkable(m[0], m[2], m[1]);
            // the floor round it, 0.9 m away (clear of the box and the body's radius): what was walkable stays so
            float ring[8][2];
            bool ringWas[8];
            int ringN = 0;
            for (int k = 0; k < 8; ++k) {
                ring[k][0] = m[0] + 0.9f * std::cos(k * 0.785398f); ring[k][1] = m[2] + 0.9f * std::sin(k * 0.785398f);
                ringN += ringWas[k] = a.walkShown->walkable(ring[k][0], ring[k][1], m[1]);
            }
            WorldCollider c;
            c.name = "selftest surface"; c.kind = WorldCollider::Box; c.role = WorldCollider::Solid;
            c.half[0] = c.half[2] = 0.3f; c.half[1] = 0.6f;            // 1.2 m high: its sides are too steep and too tall to step up
            translation(c.world, m[0], m[1] + 0.6f, m[2]);
            a.scene->world.colliders.push_back(c);
            a.rebakeWalk();
            const bool after = a.walkShown->walkable(m[0], m[2], m[1]);
            int ringKept = 0;
            for (int k = 0; k < 8; ++k) ringKept += ringWas[k] && a.walkShown->walkable(ring[k][0], ring[k][1], m[1]);
            const bool beside = ringN > 0 && ringKept == ringN;
            check(before && !after && beside, "a 1.2 m surface box blocks where it stands (only there)",
                  f3(m) + ", " + std::to_string(ringKept) + " of " + std::to_string(ringN) + " spots round it still walkable");
            a.scene->world.colliders.pop_back();
            a.rebakeWalk();
            check(a.walkShown->walkable(m[0], m[2], m[1]) && a.scene->world.walkGrid == firstGrid, "...and taking it away gives the same area back");
            return 2;
        });
        stages.push_back([this] {
            a.autoGenerate();
            return 6;
        });
        stages.push_back([this] {
            int autoSpawns = 0;
            for (const WorldPoint& p : a.scene->world.spawns) autoSpawns += p.name == "Auto spawn";
            const auto& r = a.autoReport;
            check(r.ok && a.scene->world.walkGrid == firstGrid && autoSpawns <= 1 && a.scene->world.colliders.size() == collidersAfter &&
                  std::array<int, 3>{r.walls, r.objects + r.colliders, r.seats + r.hotspots} == genCounts,
                  "re-running gives the same area and items (no duplicate spawns, surfaces, walls or objects)", std::to_string(a.scene->world.spawns.size()) + " spawns");
            if (a.autoUndoAt.x >= 0) click(a.autoUndoAt);   // the summary's Undo: just this run
            return 4;
        });
        stages.push_back([this] {
            check(a.walkSaved() && a.scene->world.walkGrid == firstGrid && a.autoDoneAt.x < 0, "the summary's Undo takes back the re-run alone");
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            check(a.walkSaved() == walkSavedAtStart && a.scene->world.walkGrid == walkGridAtStart && a.scene->world.colliders.size() == collidersBefore &&
                      a.scene->world.spawns.size() == spawnsBefore,
                  walkSavedAtStart ? "one Ctrl+Z puts back the area saved before (and takes its spawn away)" : "one Ctrl+Z removes the saved area (and its spawn)", std::to_string(a.scene->world.colliders.size()) + " surfaces, " + std::to_string(collidersBefore) + " before");
            return 15;
        });
        stages.push_back([this] {
            if (a.walkPending || a.walkJob) return -1;   // (the area is baked again in the background, 250 ms after the change)
            check(a.walkShown && (walkSavedAtStart ? a.walkSaved() && encodeWalkGrid(*a.walkShown) == walkGridAtStart : !a.walkSaved()),
                  walkSavedAtStart ? "...and the viewport goes back to it" : "...and the viewport goes back to the preview");
            return 1;
        });

        // ── World items: surface boxes, moved / scaled / rotated with the gizmo
        stages.push_back([this] {
            a.selected = obj;
            a.frameSelected();
            a.cam.dist *= 2.0f;
            a.addWorld(kCollider);
            check(a.wKind == kCollider && a.scene->world.colliders[a.wIndex].role == WorldCollider::Solid, "World > Add > Surface selects it");
            return 10;
        });
        gizmoDrag("surface: move", Tool::Move, 3, ImVec2(50, 25));
        stages.push_back([this] {
            float m[16]; current(m);
            check(dist3(&m[12], &before[12]) > 0.02f, "surface moves with the gizmo", f3(&before[12]) + " -> " + f3(&m[12]));
            return 2;
        });
        stages.push_back([this] {
            if (a.wKind == kCollider) a.scene->world.colliders[a.wIndex].world[14] += 60;   // the first one out of the way (else they'd become one)
            a.addWorld(kCollider);
            check(a.wKind == kCollider && a.scene->world.colliders[a.wIndex].role == WorldCollider::Solid, "World > Add > Surface makes a surface box");
            std::memcpy(before, a.scene->world.colliders[a.wIndex].half, 12);
            return 6;
        });
        gizmoDrag("wall: scale X", Tool::Scale, 0, ImVec2(70, 0));
        stages.push_back([this] {
            const WorldCollider& c = a.scene->world.colliders[a.wIndex];
            check(std::fabs(c.half[0] - 1.0f) > 0.05f && std::fabs(colLen(c.world, 0) - 1) < 1e-3f, "wall resizes with the scale gizmo (frame stays unscaled)",
                  "half x " + std::to_string(c.half[0]) + ", frame scale " + std::to_string(colLen(c.world, 0)));
            return 2;
        });
        gizmoDrag("wall: rotate", Tool::Rotate, 4, ImVec2(40, 60));
        stages.push_back([this] {
            float m[16]; current(m);
            float rot = 0;
            for (int k = 0; k < 11; ++k) if (k % 4 != 3) rot += std::fabs(m[k] - before[k]);
            check(rot > 0.05f, "wall rotates with the gizmo", "change " + std::to_string(rot));
            return 2;
        });
        gizmoDrag("wall: move", Tool::Move, 3, ImVec2(-40, -20));
        stages.push_back([this] {
            float m[16]; current(m);
            check(dist3(&m[12], &before[12]) > 0.02f, "wall moves with the gizmo");
            screenshot("04_world_items");
            return 2;
        });
        stages.push_back([this] {
            a.addWorld(kSpawn);
            return 6;
        });
        gizmoDrag("spawn: move", Tool::Move, 3, ImVec2(40, 20));
        stages.push_back([this] {
            float m[16]; current(m);
            check(dist3(&m[12], &before[12]) > 0.02f, "spawn point moves with the gizmo");
            return 2;
        });
        // A spawn turns about the vertical: its ring is a flat circle, edge-on from a level camera. Look down on it.
        stages.push_back([this] { a.cam.pitch = std::min(a.cam.pitch, -0.7f); return 3; });
        gizmoDrag("spawn: turn", Tool::Rotate, 4, ImVec2(40, 60));
        stages.push_back([this] {
            const WorldPoint* p = a.worldPoint(a.wKind, a.wIndex);
            float m[16]; current(m);
            check(p && std::fabs(m[0] - before[0]) + std::fabs(m[8] - before[8]) > 0.02f, "spawn point turns with the gizmo");
            return 2;
        });

        // ── Placed surfaces that overlap become one (walls crossing in a T); one Ctrl+Z splits them again
        stages.push_back([this] {
            auto& cs = a.scene->world.colliders;
            const size_t n0 = cs.size();
            float m[3] = {0, 0, 0};
            if (a.walkShown) Studio::walkMiddle(*a.walkShown, m);
            {   // clear of the surfaces placed before (they'd join in): above them all if any is near
                bool nearby = false;
                float top = m[1];
                for (const WorldCollider& o : cs) {
                    if (!o.placed) continue;
                    const std::vector<float> t = colliderTriangles(o);
                    if (t.empty()) continue;
                    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
                    for (size_t k = 0; k + 2 < t.size(); k += 3) for (int j = 0; j < 3; ++j) { lo[j] = std::min(lo[j], t[k + j]); hi[j] = std::max(hi[j], t[k + j]); }
                    top = std::max(top, hi[1]);
                    nearby |= lo[0] < m[0] + 4 && hi[0] > m[0] - 4 && lo[2] < m[2] + 4 && hi[2] > m[2] - 4 && lo[1] < m[1] + 3.5f && hi[1] > m[1] - 1;
                }
                if (nearby) m[1] = top + 5;
            }
            auto wall = [&](float x, float z, float hx, float hz) {
                WorldCollider c;
                c.name = "selftest wall"; c.kind = WorldCollider::Box; c.role = WorldCollider::Solid; c.placed = true;
                c.half[0] = hx; c.half[1] = 1.25f; c.half[2] = hz;
                translation(c.world, m[0] + x, m[1] + 1.25f, m[2] + z);
                return c;
            };
            a.pushWorldUndo();
            cs.push_back(wall(0, 0, 2, 0.1f));
            cs.push_back(wall(1, 1, 0.1f, 2));
            const int at = a.combineTouching(static_cast<int>(cs.size()) - 1);
            const WorldCollider* c = at >= 0 && at < static_cast<int>(cs.size()) ? &cs[at] : nullptr;
            const std::vector<float> tris = c ? colliderTriangles(*c) : std::vector<float>();
            const float vol = surface_detail::volume(tris);
            check(cs.size() == n0 + 1 && c && c->kind == WorldCollider::Mesh && c->boxes.size() == 38 && std::fabs(vol - 3.9f) < 0.01f,
                  "two placed walls crossing become one surface (their union)", std::to_string(vol) + " m3, " + std::to_string(tris.size() / 9) + " triangles");
            cs.push_back(wall(20, 0, 0.5f, 0.5f));
            const size_t n1 = cs.size();
            a.combineTouching(static_cast<int>(cs.size()) - 1);
            check(cs.size() == n1, "...one placed apart from them stays its own");
            cs.pop_back();
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            int walls = 0;
            for (const WorldCollider& c : a.scene->world.colliders) walls += c.name == "selftest wall";
            check(walls == 0, "Ctrl+Z takes them away");
            return 1;
        });

        // ── What is shown
        stages.push_back([this] {
            const int walk = static_cast<int>(a.scene->world.colliders.size()) - 2;   // the walkable area added above
            a.showCat[kShowWalls] = false;
            const bool hid = !a.worldShown(kCollider, walk);
            a.showCat[kShowWalls] = true;
            const bool back = a.worldShown(kCollider, walk);
            check(hid && back, "hiding Surface shapes hides surface boxes, showing brings them back");
            a.scene->world.colliders[walk].hidden = true;
            const bool itemHid = !a.worldShown(kCollider, walk);
            a.scene->world.colliders[walk].hidden = false;
            check(itemHid, "an item's eye hides just that item");
            a.wKind = a.wIndex = -1;
            a.selected = obj;
            key(ImGuiKey_I); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            int shownOthers = 0;
            for (size_t i = 0; i < a.objects.size(); ++i) if (static_cast<int>(i) != obj && a.objectShown(a.objects[i])) ++shownOthers;
            check(a.isolating && a.objectShown(a.objects[obj]) && shownOthers == 0, "I shows only the selected object", std::to_string(shownOthers) + " others still shown");
            screenshot("05_only_selected");
            key(ImGuiKey_Escape); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            int shown = 0;
            for (const Object& o : a.objects) shown += a.objectShown(o);
            check(!a.isolating && shown > 1, "Esc shows everything again", std::to_string(shown) + " objects shown");
            a.showMeshes = false; a.refreshVisibility();
            int s2 = 0;
            for (const Object& o : a.objects) s2 += a.objectShown(o);
            a.showMeshes = true; a.refreshVisibility();
            check(s2 == 0, "View > The Home's Meshes hides them all (world layer alone)");
            return 2;
        });
        // ── The world layer survives a save / load round trip (JSON and the baked .fenv form)
        stages.push_back([this] {
            const std::string j = worldToJson(a.scene->world);
            HomeWorld w2;
            const bool ok = worldFromJson(j, w2);
            size_t same = 0, surfaces = 0, linked = 0, linkedNow = 0;
            for (size_t i = 0; i < w2.colliders.size() && i < a.scene->world.colliders.size(); ++i) same += w2.colliders[i].role == a.scene->world.colliders[i].role;
            for (const WorldCollider& c : w2.colliders) { surfaces += c.role == WorldCollider::Solid; linked += !c.mesh.empty(); }
            for (const WorldCollider& c : a.scene->world.colliders) linkedNow += !c.mesh.empty();
            check(ok && w2.colliders.size() == a.scene->world.colliders.size() && same == w2.colliders.size() && surfaces >= 2 && linked == linkedNow && linked > 0,
                  "world.json keeps roles and links", std::to_string(surfaces) + " surfaces, " + std::to_string(linked) + " linked");
            return 1;
        });
        // ── Gravity zones
        stages.push_back([this] {
            a.selected = obj;
            a.frameSelected();
            a.cam.dist *= 2.0f;
            a.addGravity(WorldGravity::Direction);
            check(a.wKind == kGravity && a.scene->world.gravity.size() == 1, "World > Add > Gravity Zone adds and selects it");
            return 8;
        });
        gizmoDrag("gravity zone: move", Tool::Move, 3, ImVec2(50, 25));
        stages.push_back([this] {
            float m[16]; current(m);
            check(dist3(&m[12], &before[12]) > 0.02f, "gravity zone moves with the gizmo");
            return 2;
        });
        gizmoDrag("gravity zone: scale X", Tool::Scale, 0, ImVec2(60, 0));
        stages.push_back([this] {
            if (a.scene->world.gravity.empty()) { check(false, "gravity zone resizes with the scale gizmo", "the zone is gone"); return 1; }
            const WorldGravity& g = a.scene->world.gravity[0];
            check(std::fabs(g.half[0] - 5) > 0.1f && std::fabs(colLen(g.world, 0) - 1) < 1e-3f, "gravity zone resizes with the scale gizmo", "half x " + std::to_string(g.half[0]));
            return 2;
        });
        gizmoDrag("gravity zone: rotate (which way is down)", Tool::Rotate, 4, ImVec2(40, 60));
        stages.push_back([this] {
            if (a.scene->world.gravity.empty()) { check(false, "rotating the zone turns its down direction", "the zone is gone"); return 1; }
            const WorldGravity& g = a.scene->world.gravity[0];
            check(std::fabs(g.world[5] - 1) > 0.01f, "rotating the zone turns its down direction", "up y " + std::to_string(g.world[5]));
            a.scene->world.fallLimit = 12;
            const std::string j = worldToJson(a.scene->world);
            HomeWorld w2;
            check(worldFromJson(j, w2) && w2.gravity.size() == 1 && std::fabs(w2.fallLimit - 12) < 1e-3f && w2.gravity[0].kind == WorldGravity::Direction,
                  "world.json keeps gravity zones and the respawn distance");
            screenshot("06_gravity_zone");
            return 1;
        });
        // ── Invisible walls: one placed on walkable floor takes that floor away, and stops Frame Home's walker; one
        // through a drawn floor takes that away too
        stages.push_back([this] {
            a.rebakeWalk();
            if (!a.walkShown) { check(false, "World > Add > Invisible Wall", "no walkable area"); return 1; }
            // on walkable floor: the first spawn that's on it (the test's own spawn was dragged anywhere), else the
            // middle of the area
            float h = 0, at[3];
            bool found = false;
            for (const WorldPoint& sp : a.scene->world.spawns)
                if (a.walkShown->walkable(sp.pos[0], sp.pos[2], sp.pos[1] + 0.05f, &h)) { std::copy_n(sp.pos, 3, at); found = true; break; }
            if (!found && Studio::walkMiddle(*a.walkShown, at) && a.walkShown->walkable(at[0], at[2], at[1] + 0.05f, &h)) found = true;
            if (!found) { check(false, "World > Add > Invisible Wall", "no walkable floor at a spawn or the area's middle"); return 1; }
            invisibleWallAt[0] = at[0]; invisibleWallAt[1] = h; invisibleWallAt[2] = at[2];
            const size_t before = a.scene->world.colliders.size();
            a.cam.pivot[0] = invisibleWallAt[0]; a.cam.pivot[1] = invisibleWallAt[1] + 1.0f; a.cam.pivot[2] = invisibleWallAt[2];
            a.addInvisibleWall();
            const WorldCollider& w = a.scene->world.colliders.back();
            check(a.scene->world.colliders.size() == before + 1 && Studio::isInvisibleWall(w) && std::fabs(w.world[13] - (h + 1.25f)) < 0.01f,
                  "World > Add > Invisible Wall stands one on the floor", w.name);
            a.rebakeWalk();
            check(!a.walkShown->walkable(invisibleWallAt[0], invisibleWallAt[2], invisibleWallAt[1] + 0.05f), "...and where it stands is no longer walkable");
            // Frame Home's walker, a metre in front of it, walking straight at it.
            const float nx = w.world[8], nz = w.world[10];
            for (int grid = 1; grid >= 0; --grid) {
                WorldRuntime rt;
                if (grid) a.walkRuntime(rt);
                else { HomeWorld hw = a.scene->world; hw.walkGrid.clear(); hw.walkGridCache.reset(); rt.build(hw); }   // (no area: its shapes)
                float x = invisibleWallAt[0] - nx * 1.0f, z = invisibleWallAt[2] - nz * 1.0f;
                for (int k = 0; k < 40; ++k) rt.move(x, z, invisibleWallAt[1], nx * 0.05f, nz * 0.05f);
                const float past = (x - invisibleWallAt[0]) * nx + (z - invisibleWallAt[2]) * nz;   // > 0: through it
                check(past < -0.04f, grid ? "Frame Home's walker can't go through it" : "...nor without a walkable area (its shape alone)",
                      "stopped " + std::to_string(-past) + " m before it");
            }
            a.step(a.undo, a.redo);
            check(a.scene->world.colliders.size() == before, "Ctrl+Z takes the wall away");
            // A drawn floor there instead, then a wall through that.
            WorldCollider f;
            f.name = "selftest drawn floor";
            f.kind = WorldCollider::Box;
            f.role = WorldCollider::Walkable;
            f.half[0] = f.half[2] = 1.0f; f.half[1] = 0.02f;
            translation(f.world, invisibleWallAt[0], invisibleWallAt[1] + 0.02f, invisibleWallAt[2]);
            a.scene->world.colliders.push_back(f);
            a.rebakeWalk();
            const bool drawnWalkable = a.walkShown->walkable(invisibleWallAt[0], invisibleWallAt[2], invisibleWallAt[1] + 0.1f);
            a.addInvisibleWall();
            a.rebakeWalk();
            check(drawnWalkable && !a.walkShown->walkable(invisibleWallAt[0], invisibleWallAt[2], invisibleWallAt[1] + 0.1f),
                  "a wall through a drawn floor takes that floor away", drawnWalkable ? "" : "the drawn floor wasn't walkable to begin with");
            screenshot("07_invisible_wall");
            a.step(a.undo, a.redo);
            auto& cs = a.scene->world.colliders;
            cs.erase(std::remove_if(cs.begin(), cs.end(), [](const WorldCollider& c) { return c.name == "selftest drawn floor"; }), cs.end());
            check(cs.size() == before, "...and the one through the drawn floor");
            a.rebakeWalk();
            return 1;
        });
        // ── Copy and paste: a seat cut and pasted back, Ctrl+Z / Ctrl+Y; text on the clipboard that isn't Studio's is
        // ignored, another Studio's world items paste; an object copied, pasted beside itself, drawn, one undo step
        stages.push_back([this] {
            a.selected = a.splatSel = -1; a.wKind = a.wIndex = -1;
            pSeats = a.scene->world.seats.size();
            a.addWorld(kSeat);
            const WorldPoint& st = a.scene->world.seats.back();
            float ex[3];
            a.seatExitWorld(st, ex);
            const float fx = -std::sin(st.yaw), fz = -std::cos(st.yaw);
            const bool front = (ex[0] - st.pos[0]) * fx + (ex[2] - st.pos[2]) * fz > 0.4f;
            const bool standable = a.walkShown && a.walkShown->walkable(ex[0], ex[2], ex[1]);
            check(standable || (!a.walkShown && front), "a new seat's stand-up spot is somewhere you can stand (in front when there's room)",
                  std::string(front ? "in front" : "to the side") + (standable ? ", on the walkable area" : ""));
            std::copy_n(st.pos, 3, seatAt);
            seatYaw = st.yaw;
            pUndo = a.undo.size();
            key(ImGuiKey_X, true); queue.push_back(In{});
            return 2;
        });
        stages.push_back([this] {
            check(a.scene->world.seats.size() == pSeats && a.testClipboard.rfind(Studio::kClipHeader, 0) == 0 && a.undo.size() == pUndo + 1,
                  "Ctrl+X cuts the selected seat (onto the clipboard, one undo step)", std::to_string(a.scene->world.seats.size()) + " seats");
            key(ImGuiKey_V, true); queue.push_back(In{});
            return 2;
        });
        stages.push_back([this] {
            const bool one = a.scene->world.seats.size() == pSeats + 1;
            const WorldPoint* st = one ? &a.scene->world.seats.back() : nullptr;
            check(st && dist3(st->pos, seatAt) < 1e-3f && std::fabs(st->yaw - seatYaw) < 1e-5f && a.wKind == kSeat && a.wIndex == static_cast<int>(pSeats) && a.undo.size() == pUndo + 2,
                  "Ctrl+V pastes it back where it was cut from, facing the same way, selected", st ? f3(st->pos) + " " + st->name : "no seat");
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 2;
        });
        stages.push_back([this] {
            check(a.scene->world.seats.size() == pSeats, "Ctrl+Z takes the pasted seat away");
            key(ImGuiKey_Y, true); queue.push_back(In{});
            return 2;
        });
        stages.push_back([this] {
            check(a.scene->world.seats.size() == pSeats + 1, "Ctrl+Y brings it back");
            const size_t n = a.scene->world.seats.size(), u = a.undo.size();
            a.testClipboard = "some text copied in another program {\"format\":\"fenv-world\"}";
            key(ImGuiKey_V, true); queue.push_back(In{});
            pUndo = u; pSeats2 = n;
            return 2;
        });
        stages.push_back([this] {
            check(a.scene->world.seats.size() == pSeats2 && a.undo.size() == pUndo, "text on the clipboard that isn't Frame Studio's pastes nothing", a.clipNote);
            // another Frame Studio's copy of a seat (its own token): the text form alone
            Studio::Clip c;
            WorldPoint p; p.name = "Other window's seat"; p.pos[0] = seatAt[0] + 1; p.pos[1] = seatAt[1]; p.pos[2] = seatAt[2]; p.yaw = 1.0f;
            c.world.seats.push_back(p);
            std::copy_n(p.pos, 3, c.centre); c.base = p.pos[1]; c.width = 0.6f; c.what = p.name; c.token = 12345;
            a.testClipboard = a.clipToText(c);
            a.cam.pivot[0] = seatAt[0] + 4; a.cam.pivot[2] = seatAt[2];
            key(ImGuiKey_V, true); queue.push_back(In{});
            return 2;
        });
        stages.push_back([this] {
            const WorldPoint* st = a.scene->world.seats.size() == pSeats2 + 1 ? &a.scene->world.seats.back() : nullptr;
            check(st && std::fabs(st->pos[0] - (seatAt[0] + 4)) < 1e-3f && std::fabs(st->yaw - 1.0f) < 1e-5f && st->name.find("Other window's seat") == 0,
                  "another Frame Studio's copied seat pastes from the clipboard's text, where the view looks", st ? f3(st->pos) + " " + st->name : "none");
            for (int k = 0; k < 4; ++k) a.step(a.undo, a.redo);   // (that paste, the paste back, the cut, the seat added above)
            check(a.scene->world.seats.size() == pSeats, "...and undoing puts the seats back as they were", std::to_string(a.scene->world.seats.size()));
            // an object: copied, the view on it, pasted (beside it). An animated one isn't copied (it says so): the
            // edited object when it can be, else a still, solid one.
            pObj = a.objectCopyable(a.objects[obj]) ? obj : -1;
            if (pObj < 0) {
                a.wKind = a.wIndex = -1; a.selected = obj;
                const bool refused = !a.copySelection(false) && a.clipNote.find("can't be copied") != std::string::npos;
                check(refused, "an animated object isn't copied (the status bar says so)", a.clipNote);
                for (size_t i = 0; i < a.objects.size() && pObj < 0; ++i)
                    if (a.objectCopyable(a.objects[i]) && a.canBeSurface(a.objects[i]) && !a.objects[i].hidden) pObj = static_cast<int>(i);
            }
            if (pObj < 0) { check(false, "found an object that can be copied"); stage += 3; return 1; }
            a.wKind = a.wIndex = -1; a.selected = pObj;
            a.frameSelected();
            pObjects = a.objects.size(); pMeshes = a.renderer.meshCount(); pUndo = a.undo.size();
            mul(a.objects[pObj].pivot, a.objects[pObj].offset, pWorld);
            key(ImGuiKey_C, true); queue.push_back(In{});
            key(ImGuiKey_V, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            const bool one = a.objects.size() == pObjects + 1 && a.selected == static_cast<int>(pObjects);
            float w[16] = {};
            if (one) mul(a.objects.back().pivot, a.objects.back().offset, w);
            const float dx = w[12] - pWorld[12], dz = w[14] - pWorld[14];
            check(one && a.renderer.meshCount() == pMeshes + 1 && a.renderer.meshVisible(a.objects.back().mesh) && std::hypot(dx, dz) > 0.2f &&
                  std::fabs(w[13] - pWorld[13]) < 1e-4f && a.objects.back().name.find(" copy") != std::string::npos && a.undo.size() == pUndo + 1,
                  "Ctrl+C, Ctrl+V on an object: a copy beside it, drawn, selected, one undo step",
                  one ? a.objects.back().label + " moved " + std::to_string(std::hypot(dx, dz)) + " m" : std::to_string(a.objects.size()) + " objects");
            screenshot("07b_pasted_object");
            key(ImGuiKey_Z, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            const bool gone = a.objects.size() == pObjects + 1 && a.objects.back().deleted && !a.renderer.meshVisible(a.objects.back().mesh);
            check(gone && a.undo.size() == pUndo, "Ctrl+Z takes the pasted object away",
                  std::string(a.objects.back().deleted ? "deleted" : "not deleted") + (a.renderer.meshVisible(a.objects.back().mesh) ? ", drawn" : ", not drawn") +
                  ", undo steps " + std::to_string(a.undo.size()) + " (" + std::to_string(pUndo) + " before the paste)");
            a.selected = pObj;
            key(ImGuiKey_D, true); queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            check(a.objects.size() == pObjects + 2 && a.selected == static_cast<int>(pObjects + 1) && !a.objects.back().deleted, "Ctrl+D duplicates the selected object");
            a.step(a.undo, a.redo);
            check(a.objects.back().deleted, "...one Ctrl+Z takes that away too");
            a.selected = obj;
            return 2;
        });
        // ── A background sound: added, undone, saved with the edits, back on reopening, packed in a .fenv
        stages.push_back([this] {
            std::error_code ec;
            const fs::path dir = dataDir() / L"selftest";
            fs::create_directories(dir, ec);
            soundWav = dir / L"selftest tone.wav";
            {   // 2 s of a stereo chord, 16-bit 44.1 kHz
                const int sr = 44100, n = sr * 2;
                std::vector<int16_t> pcm(static_cast<size_t>(n) * 2);
                for (int i = 0; i < n; ++i) {
                    pcm[i * 2] = static_cast<int16_t>(9000 * std::sin(2 * kPi * 220 * i / sr));
                    pcm[i * 2 + 1] = static_cast<int16_t>(9000 * std::sin(2 * kPi * 330 * i / sr));
                }
                auto u32 = [](std::ofstream& f, uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
                auto u16 = [](std::ofstream& f, uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
                std::ofstream f(soundWav, std::ios::binary);
                const uint32_t data = static_cast<uint32_t>(pcm.size() * 2);
                f.write("RIFF", 4); u32(f, 36 + data); f.write("WAVEfmt ", 8); u32(f, 16); u16(f, 1); u16(f, 2); u32(f, sr); u32(f, sr * 4); u16(f, 4); u16(f, 16);
                f.write("data", 4); u32(f, data); f.write(reinterpret_cast<const char*>(pcm.data()), data);
            }
            // the user's own sound for this home (if any) is put back as found
            const std::wstring prefix = widen(frameName(a.homePaths.front()) + ".sound-");
            for (const auto& e : fs::directory_iterator(a.editsFile().parent_path(), ec))
                if (e.path().filename().wstring().rfind(prefix, 0) == 0) {
                    std::ifstream in(e.path(), std::ios::binary);
                    saved.push_back({e.path(), true, std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>())});
                }
            a.addSoundFile(narrow(soundWav.wstring()));
            check(a.sound.bytes && a.sound.name == "selftest tone.wav" && a.sound.s.file.find(".sound-") != std::string::npos && a.sound.s.file.size() > 4 &&
                  a.sound.s.file.compare(a.sound.s.file.size() - 4, 4, ".wav") == 0 && a.dirty, "a background sound can be added", a.sound.s.file);
            if (a.addedSound.ok) check(true, "...and plays in the preview");
            else log("  (the background sound isn't playing here: no audio device)");
            return 3;
        });
        stages.push_back([this] {
            const SoundState before = a.sound;
            a.pushSoundUndo(before);
            a.sound.s.volume = 0.3f;
            a.sound.s.homeVolume = 0;
            a.step(a.undo, a.redo);
            check(std::fabs(a.sound.s.volume - 0.8f) < 1e-4f && a.sound.s.homeVolume == 1 && a.sound.bytes == before.bytes, "Ctrl+Z puts the volumes back");
            a.pushSoundUndo(a.sound);
            a.sound = SoundState{HomeSound{}, nullptr, ""};
            a.addedSound.stop();
            a.step(a.undo, a.redo);
            check(a.sound.bytes == before.bytes && a.sound.name == before.name, "Ctrl+Z brings a removed sound back");
            a.sound.s.volume = 0.6f;
            a.sound.s.homeVolume = 0.25f;
            check(a.saveEdits(), "Save Edits saves it");   // (Ctrl+S: into the library's .fenv, in the background)
            return 2;
        });
        stages.push_back([this] {
            if (a.saving) return -1;
            // The saved environment's edits, as Frame Home and a reopen read them.
            FenvManifest m;
            std::vector<std::string> sources, models;
            std::string edits, err;
            const fs::path cache = dataDir() / L"selftest" / L"fenv-cache-save";
            const bool ok = !a.envFile.empty() && fenvExtract(a.envFile, narrow(cache.wstring()), m, sources, models, edits, err);
            HomeEdits e;
            const bool read = ok && loadHomeEdits(edits, e);
            std::error_code ec;
            const fs::path file = fs::path(widen(read ? soundPathFor(edits, e.sound) : std::string()));
            check(read && e.sound.name == "selftest tone.wav" && std::fabs(e.sound.volume - 0.6f) < 1e-4f &&
                  std::fabs(e.sound.homeVolume - 0.25f) < 1e-4f && a.sound.bytes && fs::file_size(file, ec) == a.sound.bytes->size(),
                  "...in the saved environment, with the file beside its edits", ok ? narrow(file.filename().wstring()) : err);
            a.sound = SoundState();
            a.loadSound(e.sound, edits);
            check(a.sound.bytes && a.sound.bytes->size() == fs::file_size(soundWav, ec) && a.sound.name == "selftest tone.wav" && std::fabs(a.sound.s.volume - 0.6f) < 1e-4f,
                  "reopening the home brings it back");
            soundFenv = dataDir() / L"selftest" / L"selftest-sound.fenv";
            a.saveEnvironment(narrow(soundFenv.wstring()), false);
            return 2;
        });
        stages.push_back([this] {
            if (a.saving) return -1;
            FenvManifest m;
            std::vector<std::string> sources, models;
            std::string edits, err;
            const fs::path cache = dataDir() / L"selftest" / L"fenv-cache";
            const bool ok = fenvExtract(narrow(soundFenv.wstring()), narrow(cache.wstring()), m, sources, models, edits, err);
            HomeEdits e;
            const bool read = ok && loadHomeEdits(edits, e);
            const std::string snd = read ? soundPathFor(edits, e.sound) : std::string();
            std::vector<uint8_t> bytes;
            {   // (closed before the folder is removed: Windows keeps an open file)
                std::ifstream in(fs::path(widen(snd)), std::ios::binary);
                bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            check(read && !snd.empty() && a.sound.bytes && bytes == *a.sound.bytes && std::fabs(e.sound.homeVolume - 0.25f) < 1e-4f,
                  "a saved environment (.fenv) carries it as Frame Home reads it", ok ? e.sound.file : err);
            std::error_code ec;
            fs::remove(soundFenv, ec);
            fenvRelease(narrow(cache.wstring()));   // (this process's hold on the folders: Windows won't remove them held)
            fenvRelease(narrow((dataDir() / L"selftest" / L"fenv-cache-save").wstring()));
            fs::remove_all(cache, ec);
            fs::remove_all(dataDir() / L"selftest" / L"fenv-cache-save", ec);
            fs::remove(soundWav, ec);
            if (!soundSaved.empty()) { bool kept = false; for (const SavedFile& f : saved) kept |= f.path == soundSaved; if (!kept) fs::remove(soundSaved, ec); }
            a.addedSound.stop();
            a.sound = SoundState();
            return 1;
        });
        // ── Bundles: the saved environment packed into a .fbundle, opened again and unpacked
        stages.push_back([this] {
            if (a.saving) return -1;
            bundleFile = dataDir() / L"selftest" / L"selftest.fbundle";
            std::error_code ec;
            fs::remove(bundleFile, ec);
            a.newBundle();
            libraryBefore = a.libraryEnvs().size();
            a.addToBundle({a.envFile, a.envFile});
            check(a.bundleMembers.size() == 1 && a.bundleDirty && a.inspectorTab == Studio::InspectorTab::Output,
                  "Bundle \u203a Add the Open Environment lists it once", std::to_string(a.bundleMembers.size()) + " listed");
            a.bundleName = "Self-test bundle";
            return 3;   // the tab draws it, reading its picture
        });
        stages.push_back([this] {
            check(a.bundleMembers.size() == 1 && a.bundleMembers[0].thumbAspect > 0, "...with its picture");
            screenshot("09_bundle");
            a.saveBundle(narrow(bundleFile.wstring()));
            return 2;
        });
        stages.push_back([this] {
            if (a.bundleBusy || a.bundler.joinable()) return -1;
            std::string err;
            check(a.bundleFile == narrow(bundleFile.wstring()) && !a.bundleDirty && fenvBundleValidate(a.bundleFile, err), "Save Bundle writes a valid .fbundle",
                  err.empty() ? narrow(bundleFile.filename().wstring()) : err);
            a.openBundle(narrow(bundleFile.wstring()));
            check(a.bundleMembers.size() == 1 && !a.bundleMembers[0].member.empty() && a.bundleName == "Self-test bundle", "Open Bundle lists what's in it",
                  a.bundleMembers.empty() ? "" : a.bundleMembers[0].member);
            a.unpackBundle();
            return 2;
        });
        stages.push_back([this] {
            if (a.bundleBusy || a.bundler.joinable()) return -1;
            std::string st;
            { std::lock_guard<std::mutex> l(a.statusMutex); st = a.bundleStatus; }
            check(st.rfind("Unpacked into My Environments (1 ", 0) == 0 && a.libraryEnvs().size() == libraryBefore, "Unpack puts it in My Environments (the same file isn't copied twice)", st);
            a.bundleDirty = false;
            a.newBundle();   // (after this frame's UI drew the members' pictures: freeing them now would crash its draw)
            check(!a.retiredThumbs.empty(), "New Bundle keeps the pictures this frame drew until it has been drawn");
            std::error_code ec;
            fs::remove(bundleFile, ec);
            return 2;
        });
        stages.push_back([this] { check(a.retiredThumbs.empty(), "...and frees them after"); return 1; });
        // ── Edit > Settings: this PC's options, and the headset's read over ssh (nothing is written there)
        stages.push_back([this] { a.showSettings = true; a.headsetSettings(false); return 5; });
        stages.push_back([this] {
            if (a.headsetBusy) return -1;
            std::string status;
            bool loaded;
            { std::lock_guard<std::mutex> l(a.statusMutex); status = a.headsetStatus; loaded = a.headsetLoaded; }
            check(loaded, "Settings reads the headset's settings", status);
            return 10;
        });
        stages.push_back([this] { screenshot("08_settings"); a.showSettings = false; return 2; });
        // ── Gaussian splats: a capture opened, drawn, picked, moved, undone, saved into a .fenv and opened from it
        stages.push_back([this] {
            if (a.saving) return -1;
            // The home saved earlier has no splats: its scene stays the version older Frame Homes read
            // (14; 19 for a home with see-through surfaces that write depth, as Del Mar's and Vista's floors are)
            const u32 plain = sceneNeedsV19(*a.scene) ? kSceneBakeVersion : kSceneBakeVersionNoSplats;
            check(sceneVersionOf(a.envFile) == plain, "an environment without splats is saved as before (scene version 14, or what its surfaces need)",
                  std::to_string(sceneVersionOf(a.envFile)));
            // a sphere of 2000 splats, 0.4 m across, 2.5 m in front of where you start: a 3DGS .ply in its training axes
            splatPly = dir / L"selftest splats.ply";
            std::ofstream f(splatPly, std::ios::binary);
            f << "ply\nformat binary_little_endian 1.0\nelement vertex 2000\n";
            for (const char* n : {"x", "y", "z", "f_dc_0", "f_dc_1", "f_dc_2", "opacity", "scale_0", "scale_1", "scale_2", "rot_0", "rot_1", "rot_2", "rot_3"})
                f << "property float " << n << "\n";
            f << "end_header\n";
            for (int i = 0; i < 2000; ++i) {
                const float y = 1 - 2 * (i + 0.5f) / 2000, r = std::sqrt(1 - y * y), ph = i * 2.39996323f;
                const float v[14] = {0.4f * r * std::cos(ph), -(1.5f + 0.4f * y), 2.5f - 0.4f * r * std::sin(ph), 1.2f * std::cos(ph), 1.2f * y, -1.0f, 2.5f,
                                     std::log(0.03f), std::log(0.03f), std::log(0.03f), 1, 0, 0, 0};
                f.write(reinterpret_cast<const char*>(v), sizeof v);
            }
            f.close();
            a.dirty = false;                                       // (nothing of the home is kept: no "save first?")
            a.open({narrow(splatPly.wstring())}, false);
            return 2;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || a.isLoading() || !a.scene) return -1;
            check(a.splatItems.size() == 1 && a.splatItems[0].count == 2000 && a.objects.empty(), "a Gaussian splat capture (3DGS .ply) opens as a splat object",
                  std::to_string(a.splatItems.size()) + " objects, " + std::to_string(a.splatItems.empty() ? 0 : a.splatItems[0].count) + " splats");
            if (a.splatItems.empty()) { stage = stages.size() - 2; return 0; }
            return 5;
        });
        stages.push_back([this] {
            check(a.renderer.splatsDrawn() == 2000, "its splats are drawn", std::to_string(a.renderer.splatsDrawn()));
            screenshot("10_splats");
            a.selected = a.splatSel = -1;
            const float c[3] = {0, 1.5f, -2.5f};
            ImVec2 sp;
            if (a.screenOf(c, sp)) click(sp);
            return 3;
        });
        stages.push_back([this] {
            check(a.splatSel == 0 && a.inspectorTab == Studio::InspectorTab::Object, "clicking the splats selects them", a.splatSel == 0 ? a.scene->splats[0].name : "nothing");
            a.splatSel = 0;
            return 2;
        });
        gizmoDrag("the splats move with the gizmo", Tool::Move, 0, ImVec2(80 * a.scale, 0));
        stages.push_back([this] {
            float m[16];
            current(m);
            const float* w = a.scene->splats[0].worldFromModel;
            check(std::fabs(m[12] - before[12]) > 0.02f && std::fabs(w[12] - (m[12] - before[12])) < 1e-3f && std::fabs(w[13]) < 1e-3f,
                  "the splats move with the gizmo (the drawn ones with it)", f3(&before[12]) + " -> " + f3(&m[12]));
            screenshot("10b_splats_selected");
            key(ImGuiKey_Z, true);
            queue.push_back(In{});
            return 3;
        });
        stages.push_back([this] {
            const float* w = a.scene->splats[0].worldFromModel;
            check(std::memcmp(a.splatItems[0].pivot, a.splatItems[0].pivot0, 64) == 0 && std::fabs(w[12]) < 1e-4f, "Ctrl+Z puts them back", f3(&w[12]));
            a.pushSplatUndo(0);                                     // a metre to the right, and saved so
            a.splatItems[0].pivot[12] += 1.0f;
            a.applySplat(0);
            splatFenv = dir / L"selftest-splats.fenv";
            std::error_code ec;
            fs::remove(splatFenv, ec);
            check(a.saveEnvironment(narrow(splatFenv.wstring()), false), "an environment with splats saves");
            return 2;
        });
        stages.push_back([this] {
            if (a.saving) return -1;
            FenvManifest m;
            const bool ok = fenvReadManifest(narrow(splatFenv.wstring()), m);
            const bool needs = std::find(m.needs.begin(), m.needs.end(), "splats") != m.needs.end();
            check(ok && m.splats.size() == 1 && m.splats[0].count == 2000 && m.splats[0].file.rfind("splats/", 0) == 0 && std::fabs(m.splats[0].xform[12] - 1.0f) < 1e-4f && needs,
                  "...with its splats in the .fenv (an .spz each, where they were moved to, \"requires\": splats)", ok && !m.splats.empty() ? m.splats[0].file : "");
            check(sceneVersionOf(narrow(splatFenv.wstring())) == kSceneBakeVersionSplats, "...and its scene says so to Frame Homes that can't draw them (version 15)",
                  std::to_string(sceneVersionOf(narrow(splatFenv.wstring()))));
            a.dirty = false;
            a.open({narrow(splatFenv.wstring())}, false);
            return 2;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || a.isLoading() || !a.scene) return -1;
            const bool one = a.splatItems.size() == 1 && a.scene->splats.size() == 1;
            check(one && a.splatItems[0].count == 2000 && std::fabs(a.scene->splats[0].worldFromModel[12] - 1.0f) < 1e-4f,
                  "opening the .fenv brings the splats back where they were saved", one ? f3(&a.scene->splats[0].worldFromModel[12]) : "none");
            screenshot("11_splats_fenv");
            std::error_code ec;
            fs::remove(splatPly, ec);
            a.dirty = false;
            return 2;
        });
        stages.push_back([this] {   // a splat object copied and pasted where the view looks (its splats shared), one undo step
            if (a.splatItems.empty()) return 1;
            const std::string clipWas = a.testClipboard;
            clipKeep = a.clipboard;
            a.selected = -1; a.wKind = a.wIndex = -1; a.splatSel = 0;
            const bool copied = a.copySelection(false);
            a.cam.pivot[0] = 4; a.cam.pivot[2] = -2.5f;
            const bool pasted = a.pasteClipboard();
            const bool two = a.splatItems.size() == 2 && a.scene->splats.size() == 2 && a.renderer.splatObjectCount() == 2;
            float mn[3] = {}, mx[3] = {};
            if (two) a.splatWorldBounds(1, mn, mx);
            check(copied && pasted && two && a.splatSel == 1 && a.scene->splats[1].splats == a.scene->splats[0].splats && a.scene->splats[1].name != a.scene->splats[0].name &&
                  std::fabs((mn[0] + mx[0]) * 0.5f - 4) < 0.01f,
                  "a splat object copies and pastes where the view looks (its splats shared, its own name)", two ? a.scene->splats[1].name : std::to_string(a.splatItems.size()) + " objects");
            a.step(a.undo, a.redo);
            check(two && a.splatItems[1].deleted && a.scene->splats[1].hidden, "...and Ctrl+Z takes it away");
            a.testClipboard = clipWas;                              // (the object copied earlier, for the paste test at the end)
            a.clipboard = clipKeep;
            a.dirty = false;
            return 2;
        });
        // ── A PLY mesh's vertex colours, and a panorama as the sky: shown, saved into a .fenv, opened from it
        stages.push_back([this] {
            colourPly = dir / L"selftest colours.ply";       // a 1 m square 2.5 m ahead, red / green / blue / white corners
            {
                std::ofstream f(colourPly, std::ios::binary);
                f << "ply\nformat ascii 1.0\nelement vertex 4\nproperty float x\nproperty float y\nproperty float z\n"
                     "property uchar red\nproperty uchar green\nproperty uchar blue\nelement face 1\nproperty list uchar int vertex_indices\nend_header\n"
                     "-0.5 1.0 -2.5 255 0 0\n0.5 1.0 -2.5 0 255 0\n0.5 2.0 -2.5 0 0 255\n-0.5 2.0 -2.5 255 255 255\n4 0 1 2 3\n";
            }
            // a 256 x 128 Radiance .hdr: blue above the horizon, brown below, a bright (over-white) red band ahead
            skyPng = dir / L"selftest sky.hdr";
            {
                std::vector<float> px(256 * 128 * 3);
                for (int y = 0; y < 128; ++y)
                    for (int x = 0; x < 256; ++x) {
                        const bool ahead = x >= 112 && x < 144 && y >= 56 && y < 72;
                        const float c[3] = {ahead ? 4.0f : y < 64 ? 0.06f : 0.16f, ahead ? 0.01f : y < 64 ? 0.26f : 0.08f, ahead ? 0.01f : y < 64 ? 0.72f : 0.03f};
                        std::memcpy(&px[(y * 256 + x) * 3], c, sizeof c);
                    }
                std::string hdr = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 128 +X 256\n";   // flat RGBE pixels (no run-length)
                for (size_t i = 0; i < px.size(); i += 3) {
                    const float m = std::max({px[i], px[i + 1], px[i + 2]});
                    int e = 0;
                    const float f = std::frexp(m, &e) * 256.0f / m;
                    for (int k = 0; k < 3; ++k) hdr += static_cast<char>(static_cast<u8>(px[i + k] * f));
                    hdr += static_cast<char>(static_cast<u8>(e + 128));
                }
                std::ofstream(skyPng, std::ios::binary) << hdr;
            }
            a.dirty = false;
            a.open({narrow(colourPly.wstring())}, false);
            return 2;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || a.isLoading() || !a.scene) return -1;
            const bool one = a.scene->meshes.size() == 1;
            const MeshData* md = one ? &a.scene->meshes[0] : nullptr;
            check(md && md->colors.size() == md->positions.size() / 3 * 4 && md->shaderPath == "builtin/clay_vcolor.surface/0/shader" && a.objects.size() == 1,
                  "a PLY mesh keeps its vertex colours and draws with them", md ? md->shaderPath + ", " + std::to_string(md->colors.size() / 4) + " colours" : "no mesh");
            std::string why;
            const std::string copy = a.copySkyPanorama(skyPng, why);
            check(isSkyPanoramaPath(copy), "a 2:1 panorama is taken as the sky", copy.empty() ? why : copy);
            std::string bad;
            check(a.copySkyPanorama(colourPly, bad).empty() && !bad.empty(), "...and a file that isn't a picture is refused", bad);
            if (copy.empty()) { stage = stages.size() - 2; return 0; }
            skyCopy = fs::u8path(copy);
            a.setSkyPanorama(copy);
            return 2;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || a.isLoading() || !a.scene || a.uploading) return -1;
            size_t sky = 0;
            for (const MeshData& md : a.scene->meshes) sky += md.isSkybox && md.texW >= 64 && md.texW == md.texH;
            check(sky == 6 && !a.skyPanorama().empty() && a.renderer.meshCount() == 7, "the panorama becomes the six faces of a sky cube, drawn with the model",
                  std::to_string(sky) + " sky faces, " + std::to_string(a.renderer.meshCount()) + " drawn");
            a.cam.playerView();
            a.showInspectorTab(Studio::InspectorTab::Scene);
            return 5;
        });
        stages.push_back([this] {
            screenshot("12_ply_colours_sky");
            skyFenv = dir / L"selftest-sky.fenv";
            std::error_code ec;
            fs::remove(skyFenv, ec);
            {   // the picture's middle is ahead (its over-white red clipped to full red), the sky's blue above
                const u8 *ahead = nullptr, *up = nullptr;
                for (const MeshData& md : a.scene->meshes) {
                    const u8* mid = md.texRGBA.size() >= static_cast<size_t>(md.texW) * md.texH * 4 && md.texW > 1
                                        ? &md.texRGBA[(static_cast<size_t>(md.texH / 2) * md.texW + md.texW / 2) * 4] : nullptr;
                    if (md.name == "Sky ahead") ahead = mid;
                    if (md.name == "Sky up") up = mid;
                }
                char got[96] = "no pictures";
                if (ahead && up) std::snprintf(got, sizeof got, "ahead %u,%u,%u  up %u,%u,%u", ahead[0], ahead[1], ahead[2], up[0], up[1], up[2]);
                check(ahead && up && ahead[0] == 255 && ahead[1] < 40 && up[2] > 200 && up[0] < 100, "...facing the right way, its .hdr light shown at its own exposure", got);
            }
            check(a.saveEnvironment(narrow(skyFenv.wstring()), false), "an environment with a coloured PLY and a panorama sky saves");
            return 2;
        });
        stages.push_back([this] {
            if (a.saving) return -1;
            check(sceneVersionOf(narrow(skyFenv.wstring())) == (sceneNeedsV19(*a.scene) ? kSceneBakeVersion : kSceneBakeVersionNoSplats),
                  "...as a scene older Frame Homes read (no new requirement)",
                  std::to_string(sceneVersionOf(narrow(skyFenv.wstring()))));
            a.dirty = false;
            a.open({narrow(skyFenv.wstring())}, false);
            return 2;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || a.isLoading() || !a.scene || a.uploading) return -1;
            size_t sky = 0, coloured = 0;
            for (const MeshData& md : a.scene->meshes) { sky += md.isSkybox; coloured += md.shaderPath == "builtin/clay_vcolor.surface/0/shader" && !md.colors.empty(); }
            check(sky == 6 && coloured == 1, "opening the .fenv brings back the sky and the coloured mesh (as Frame Home reads it)",
                  std::to_string(sky) + " sky faces, " + std::to_string(coloured) + " coloured");
            return 10;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || a.uploading || a.texLoading || a.objects.empty()) return -1;
            screenshot("13_sky_fenv");
            std::error_code ec;
            fs::remove(colourPly, ec);
            fs::remove(skyPng, ec);
            fs::remove(skyFenv, ec);
            fs::remove(skyCopy, ec);
            a.dirty = false;
            return 2;
        });
        // ── A folder deeper than 260 characters (Windows' old limit): a model imported from it, saved there, opened
        stages.push_back([this] {
            longRoot = dir / L"long path";
            fs::path deep = longRoot;
            for (int i = 0; i < 12; ++i) deep /= L"a folder name 24 letters " + std::to_wstring(i);
            longPly = deep / L"selftest long path.ply";
            longFenv = deep / L"selftest long path.fenv";
            std::error_code ec;
            fs::remove_all(longRoot, ec);
            fs::create_directories(deep, ec);
            if (!fs::is_directory(deep, ec)) {   // (Windows with long paths turned off: LongPathsEnabled)
                log("SKIP the %zu-character folder: this system can't make it (%s)", longPly.wstring().size(), ec.message().c_str());
                stage += 3;
                return 1;
            }
            std::ofstream(longPly, std::ios::binary)
                << "ply\nformat ascii 1.0\nelement vertex 4\nproperty float x\nproperty float y\nproperty float z\n"
                   "property uchar red\nproperty uchar green\nproperty uchar blue\nelement face 1\nproperty list uchar int vertex_indices\nend_header\n"
                   "-0.5 1.0 -2.5 255 0 0\n0.5 1.0 -2.5 0 255 0\n0.5 2.0 -2.5 0 0 255\n-0.5 2.0 -2.5 255 255 255\n4 0 1 2 3\n";
            a.dirty = false;
            a.open({narrow(longPly.wstring())}, false);
            return 2;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || a.isLoading() || !a.scene) return -1;
            check(a.scene->meshes.size() == 1 && a.objects.size() == 1, "a model in a folder over 260 characters deep imports",
                  std::to_string(longPly.wstring().size()) + " characters, " + std::to_string(a.scene->meshes.size()) + " meshes");
            check(a.saveEnvironment(narrow(longFenv.wstring()), false), "...saves as an environment there");
            return 2;
        });
        stages.push_back([this] {
            if (a.saving) return -1;
            std::error_code ec;
            const auto size = fs::file_size(longFenv, ec);
            check(!ec && size > 0, "...the .fenv is written", ec ? ec.message() : std::to_string(size) + " bytes");
            a.dirty = false;
            a.open({narrow(longFenv.wstring())}, false);
            return 2;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || a.isLoading() || !a.scene || a.uploading) return -1;
            size_t coloured = 0;
            for (const MeshData& md : a.scene->meshes) coloured += !md.colors.empty();
            check(coloured == 1 && a.objects.size() == 1, "...and opens again from there", std::to_string(coloured) + " coloured meshes");
            a.dirty = false;
            return 2;
        });
        // ── Copy and paste between homes, and saved: the first home's object pasted into a model; an object and a seat
        // copied and pasted, saved into a .fenv, opened from it where they were put
        stages.push_back([this] {
            pastePly = dir / L"selftest paste.ply";
            pasteFenv = dir / L"selftest-paste.fenv";
            std::error_code ec;
            fs::remove(pasteFenv, ec);
            std::ofstream(pastePly, std::ios::binary)
                << "ply\nformat ascii 1.0\nelement vertex 4\nproperty float x\nproperty float y\nproperty float z\n"
                   "property uchar red\nproperty uchar green\nproperty uchar blue\nelement face 1\nproperty list uchar int vertex_indices\nend_header\n"
                   "-0.5 1.0 -2.5 255 0 0\n0.5 1.0 -2.5 0 255 0\n0.5 2.0 -2.5 0 0 255\n-0.5 2.0 -2.5 255 255 255\n4 0 1 2 3\n";
            a.dirty = false;
            a.open({narrow(pastePly.wstring())}, false);
            return 2;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || a.isLoading() || !a.scene || a.uploading) return -1;
            const size_t n = a.objects.size();
            a.selected = a.splatSel = -1; a.wKind = a.wIndex = -1;
            a.cam.pivot[0] = -3; a.cam.pivot[1] = 1.5f; a.cam.pivot[2] = -2.5f;
            const bool pasted = !a.clipboard.meshes.empty() && a.pasteClipboard();   // (the first home's object, copied there)
            check(pasted && a.objects.size() == n + 1 && a.renderer.meshCount() == n + 1 && a.renderer.meshVisible(a.objects.back().mesh),
                  "an object copied in one home pastes into another (its shader comes with it), drawn", a.clipNote);
            if (pasted) a.step(a.undo, a.redo);
            // the model's quad: copied, pasted 3 m to the right
            a.selected = 0;
            a.copySelection(false);
            a.cam.pivot[0] = 3;
            const size_t before = a.objects.size();
            check(a.pasteClipboard() && a.objects.size() == before + 1, "an object pastes where the view looks");
            float mn[3], mx[3];
            a.worldBounds(a.objects.back(), mn, mx);
            for (int k = 0; k < 3; ++k) pasteAt[k] = (mn[k] + mx[k]) * 0.5f;
            check(std::fabs(pasteAt[0] - 3) < 1e-3f && std::fabs(pasteAt[2] + 2.5f) < 1e-3f, "...its middle there", f3(pasteAt));
            // a seat: added, copied, pasted 2 m away
            a.cam.pivot[0] = 0; a.cam.pivot[2] = 0;
            a.addWorld(kSeat);
            a.copySelection(false);
            a.cam.pivot[0] = -2;
            check(a.pasteClipboard() && a.scene->world.seats.size() == 2, "a seat copies and pastes");
            if (!a.scene->world.seats.empty()) std::copy_n(a.scene->world.seats.back().pos, 3, seatAt);
            check(a.saveEnvironment(narrow(pasteFenv.wstring()), false), "an environment with pasted things saves");
            return 2;
        });
        stages.push_back([this] {
            if (a.saving) return -1;
            a.dirty = false;
            // what a trim of this home leaves (as if one had run): none of it may come along to the next
            a.untrimmed.push_back({0, a.scene->meshes.empty() ? std::vector<u32>{} : a.scene->meshes[0].indices, {}, false});
            a.trimmedGuide.resize(3);
            a.trimStatus = "Trimmed: (the test's)";
            a.open({narrow(pasteFenv.wstring())}, false);
            return 2;
        });
        stages.push_back([this] {
            if (a.loadState != 0 || a.isLoading() || !a.scene || a.uploading) return -1;
            check(a.untrimmed.empty() && a.trimmedGuide.empty() && a.trimStatus.empty() && !a.trimJob && a.trimmedSig == 0,
                  "opening another environment leaves none of the last one's trimming behind (Put Back, the red view, its status)");
            size_t kept = 0;
            bool there = false;
            for (const Object& o : a.objects) {
                if (o.deleted) continue;
                ++kept;
                float mn[3], mx[3];
                a.worldBounds(o, mn, mx);
                const float c[3] = {(mn[0] + mx[0]) * 0.5f, (mn[1] + mx[1]) * 0.5f, (mn[2] + mx[2]) * 0.5f};
                there |= dist3(c, pasteAt) < 1e-3f;
            }
            check(kept == 2 && there, "reopened, the pasted object is there, where it was put (the undone paste stays gone)", std::to_string(kept) + " objects");
            const auto& ss = a.scene->world.seats;
            check(ss.size() == 2 && dist3(ss.back().pos, seatAt) < 1e-3f, "...and the pasted seat", std::to_string(ss.size()) + " seats");
            screenshot("12_pasted_reopened");
            a.cam.pivot[0] = 2; a.cam.pivot[2] = 1;
            check(a.pasteClipboard() && ss.size() == 3, "the clipboard still pastes into the environment opened since", std::to_string(ss.size()) + " seats");
            a.dirty = false;
            std::error_code ec;
            fs::remove(pastePly, ec);
            fs::remove(pasteFenv, ec);
            return 2;
        });
        stages.push_back([this] {
            std::error_code ec;
            if (!longRoot.empty()) fs::remove_all(longRoot, ec);
            check(idConflictFrames == 0, "no ImGui ID conflicts anywhere during the test", idConflictWhere);
            log("done: %d passed, %d failed", passes, fails);
            finish();
            return 0;
        });
    }

    struct SavedFile { fs::path path; bool existed; std::string bytes; };
    std::vector<SavedFile> saved;

    fs::path soundWav, soundSaved, soundFenv;
    fs::path splatPly, splatFenv;                      // the splat test's files
    size_t pSeats = 0, pSeats2 = 0, pUndo = 0, pObjects = 0, pMeshes = 0;   // the copy-and-paste test's counts before
    float pWorld[16] = {}, seatAt[3] = {}, seatYaw = 0, pasteAt[3] = {};
    int pObj = -1;                                     // ...its object
    fs::path pastePly, pasteFenv;
    Studio::Clip clipKeep;
    fs::path longRoot, longPly, longFenv;              // the long-path test's (longRoot: what it made)
    fs::path colourPly, skyPng, skyFenv, skyCopy;             // the vertex-colour and panorama-sky test's files
    // The version a .fenv's baked scene is written as (0: none, or unreadable), from its extracted copy.
    u32 sceneVersionOf(const std::string& fenv) {
        FenvManifest m;
        std::vector<std::string> sources, models;
        std::string edits, err;
        const fs::path cache = dataDir() / L"selftest" / L"fenv-cache-version";
        u32 head[2] = {0, 0};
        if (fenvExtract(fenv, narrow(cache.wstring()), m, sources, models, edits, err) && !m.scene.empty()) {
            std::ifstream in(fs::u8path(m.scene), std::ios::binary);
            in.read(reinterpret_cast<char*>(head), sizeof head);
        }
        std::error_code ec;
        fenvRelease(narrow(cache.wstring()));
        fs::remove_all(cache, ec);
        return head[1];
    }
    fs::path imageFenv;
    fs::path bundleFile;
    int drawObj = -1;                                  // the Draw Floor test's object
    float paintAt[3] = {};                             // the brush test's spot (on the walkable area)
    size_t paintsBefore = 0, cBefore = 0, sBefore = 0;
    size_t videoObjects = 0, videoFrames = 0;           // the Import Video test's   // (and the walls' / seats' counts before the draw test)
    ImVec2 clickAt{-1, -1};                            // the viewport click test's spot
    std::string clickNote;
    int clickWant = -1;                                // ...the object in front there
    bool walkSavedAtStart = false;                     // the Auto-generate test: the area saved with the home before it
    std::string walkGridAtStart;
    ImGuiID outlinerDockWas = 0;                       // the area-dragging test: where the Outliner was
    float invisibleWallAt[3] = {};                     // the invisible-wall test's spot (on the spawn's floor)
    size_t libraryBefore = 0;                          // My Environments' count before the bundle is unpacked into it
    std::string titleWas, imageWas;
    std::array<int, 3> genCounts{};                    // Auto-generate's walls, objects, seats + hotspots (first run)
    size_t collidersAfter = 0;
    size_t linkedBefore = 0;                           // mesh-linked surfaces before Make Walkable Floors (the home links its own)          // the background-sound test's files (removed when it ends)

    void finish() {
        for (const SavedFile& f : saved) {
            std::error_code ec;
            if (f.existed) std::ofstream(f.path, std::ios::binary) << f.bytes;
            else fs::remove(f.path, ec);
        }
        if (report) { std::fclose(report); report = nullptr; }
        a.dirty = false;                                 // nothing of the test is kept
        if (a.window.requestClose) a.window.requestClose();
    }
};
SelfTest* g_test = nullptr;

// ── The window: Vulkan swapchain (ImGui's helper), the frame loop, and the system's window ──────────────────
// runStudio() is the same everywhere; a StudioWindow is the system's window behind it: Win32Window on Windows,
// GlfwWindow on Linux and macOS.

Studio* g_app = nullptr;
FramePacer* g_pacer = nullptr;      // the frame loop's, while it runs (the window reports input and changes to it)
ImGui_ImplVulkanH_Window g_wd;
bool g_rebuild = false;
uint32_t g_resizeW = 0, g_resizeH = 0;   // a new size for the swapchain, in pixels (0: none pending)

void frameRender(Studio& app, ImDrawData* draw) {
    VkDevice dev = app.renderer.device();
    VkSemaphore acquired = g_wd.FrameSemaphores[g_wd.SemaphoreIndex].ImageAcquiredSemaphore;
    VkSemaphore done = g_wd.FrameSemaphores[g_wd.SemaphoreIndex].RenderCompleteSemaphore;
    const auto a0 = std::chrono::steady_clock::now();
    VkResult err = vkAcquireNextImageKHR(dev, g_wd.Swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &g_wd.FrameIndex);
    if (err == VK_ERROR_OUT_OF_DATE_KHR || err == VK_SUBOPTIMAL_KHR) g_rebuild = true;
    if (err == VK_ERROR_OUT_OF_DATE_KHR) return;
    ImGui_ImplVulkanH_Frame* fd = &g_wd.Frames[g_wd.FrameIndex];
    const auto a1 = std::chrono::steady_clock::now();
    vkWaitForFences(dev, 1, &fd->Fence, VK_TRUE, UINT64_MAX);
    const auto a2 = std::chrono::steady_clock::now();
    const double acqMs = std::chrono::duration<double, std::milli>(a1 - a0).count(), fenMs = std::chrono::duration<double, std::milli>(a2 - a1).count();
    if (acqMs + fenMs > 30.0) std::fprintf(stderr, "[studio] slow UI frame: acquire %.1f ms, UI fence %.1f ms\n", acqMs, fenMs);
    vkResetFences(dev, 1, &fd->Fence);
    vkResetCommandPool(dev, fd->CommandPool, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(fd->CommandBuffer, &bi);

    // The 3D frame (left the renderer in TRANSFER_SRC) is sampled by the UI, then handed back.
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = app.renderer.colorImage();
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, app.renderer.viewCount};
    bool sampled = app.rendered || app.viewDrawn;   // (drawn by the UI, then not rendered: the home closed meanwhile)
    app.viewDrawn = false;
    if (sampled && !app.viewHasFrame) {
        // The UI drew an image that was never rendered: the viewport was resized this frame (a new image, UNDEFINED)
        // and the home closed before the 3D view was drawn into it. Nothing to show and no layout to change from:
        // its draws are dropped (the viewport's background shows) rather than sampling an image in no known layout.
        for (ImDrawList* l : draw->CmdLists)
            for (ImDrawCmd& c : l->CmdBuffer)
                if (c.GetTexID() == (ImTextureID)app.viewTex) c.ElemCount = 0;
        sampled = false;
    }
    if (sampled) {
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(fd->CommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
    }
    VkRenderPassBeginInfo rp = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rp.renderPass = g_wd.RenderPass;
    rp.framebuffer = fd->Framebuffer;
    rp.renderArea.extent.width = g_wd.Width;
    rp.renderArea.extent.height = g_wd.Height;
    rp.clearValueCount = 1;
    rp.pClearValues = &g_wd.ClearValue;
    vkCmdBeginRenderPass(fd->CommandBuffer, &rp, VK_SUBPASS_CONTENTS_INLINE);
    ImGui_ImplVulkan_RenderDrawData(draw, fd->CommandBuffer);
    vkCmdEndRenderPass(fd->CommandBuffer);
    if (sampled) {
        b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        vkCmdPipelineBarrier(fd->CommandBuffer, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
    }
    vkEndCommandBuffer(fd->CommandBuffer);

    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &acquired;
    si.pWaitDstStageMask = &wait;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &fd->CommandBuffer;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &done;
    vkQueueSubmit(app.renderer.queue(), 1, &si, fd->Fence);
}

void framePresent(Studio& app) {
    if (g_rebuild) return;
    VkSemaphore done = g_wd.FrameSemaphores[g_wd.SemaphoreIndex].RenderCompleteSemaphore;
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &done;
    pi.swapchainCount = 1;
    pi.pSwapchains = &g_wd.Swapchain;
    pi.pImageIndices = &g_wd.FrameIndex;
    VkResult err = vkQueuePresentKHR(app.renderer.queue(), &pi);
    if (err == VK_ERROR_OUT_OF_DATE_KHR || err == VK_SUBOPTIMAL_KHR) g_rebuild = true;
    if (err == VK_ERROR_OUT_OF_DATE_KHR) return;
    g_wd.SemaphoreIndex = (g_wd.SemaphoreIndex + 1) % g_wd.SemaphoreCount;
}

// The window's close box (or File > Quit): false when the user chose to stay (unsaved changes, Cancel).
bool allowClose() {
    if (!g_app) return true;
    if (!g_app->confirmDiscard()) return false;
    if (g_app->installing)
        platform::message("Frame Studio", "Frame Home is still being installed on the headset. Frame Studio will close when the copy finishes.");
    if (g_app->pcBusy)
        platform::message("Frame Studio", "Frame Home is still being installed on this PC. Frame Studio will close when it's done.");
    if (!g_app->confirmBundleDiscard()) return false;
    if (g_app->bundleBusy)
        platform::message("Frame Studio", "A bundle is still being written. Frame Studio will close when it's done.");
    if (g_app->saving)   // closing waits for it (an unfinished .fenv would be lost)
        platform::message("Frame Studio", "An environment is still being saved. Frame Studio will close as soon as it's written.");
    return true;
}

// Files dropped on the window: a sound file becomes the background sound, anything else opens.
void filesDropped(const std::vector<std::string>& files) {
    if (!g_app || files.empty()) return;
    if (files.size() == 1 && isSoundFile(files[0]) && g_app->scene) g_app->addSoundFile(files[0]);
    else if (g_app->scene && std::all_of(files.begin(), files.end(), [](const std::string& f) { return isSplatPath(f); })) g_app->importFiles(files);   // splats join the home
    else g_app->open(files);
}

// The system's window, as runStudio() uses it.
class StudioWindow {
public:
    virtual ~StudioWindow() = default;
    virtual void* nativeHandle() = 0;                    // dialogs' owner (HWND on Windows)
    virtual float uiScale() = 0;                         // the display's scale for the UI (1 = 96 dpi)
    virtual float pixelDensity() { return 1.0f; }        // pixels per UI unit (2 on a Mac's Retina display)
    virtual std::vector<std::string> vulkanInstanceExtensions() = 0;
    virtual VkSurfaceKHR createSurface(VkInstance instance) = 0;
    virtual void pixelSize(int& width, int& height) = 0; // the swapchain's size
    virtual void show() = 0;
    virtual void initImGui() = 0;
    virtual void newImGuiFrame() = 0;
    virtual void shutdownImGui() = 0;
    virtual bool pumpEvents() = 0;                       // handles what arrived; false once the window has closed
    virtual bool minimized() = 0;
    virtual bool focused() = 0;
    virtual void waitForInput(double seconds) = 0;
    virtual double displayFps() = 0;                     // the refresh rate of the display it's on
    virtual Studio::WindowHooks hooks() = 0;
    virtual void startHangWatchdog() {}                  // (Windows: asks to force-close a window hung for 20 s)
    virtual void stopHangWatchdog() {}
};

// The UI fonts: the platform's own UI typeface when it's there (Segoe UI, the SF / Helvetica family, Noto / DejaVu),
// in regular and bold, plus one with the arrows and symbols the explorer uses.
struct FontFiles { std::vector<const char*> regular, bold, symbols; };
FontFiles fontFiles() {
#if defined(_WIN32)
    return {{"C:\\Windows\\Fonts\\segoeui.ttf"}, {"C:\\Windows\\Fonts\\seguisb.ttf"}, {"C:\\Windows\\Fonts\\seguisym.ttf"}};
#elif defined(__APPLE__)
    return {{"/System/Library/Fonts/Supplemental/Arial.ttf", "/Library/Fonts/Arial.ttf"},
            {"/System/Library/Fonts/Supplemental/Arial Bold.ttf", "/Library/Fonts/Arial Bold.ttf"},
            {"/System/Library/Fonts/Supplemental/Arial Unicode.ttf", "/Library/Fonts/Arial Unicode.ttf"}};
#else
    // Noto Sans (most desktops), else Liberation Sans (Arial's metrics), else DejaVu Sans (wide, but everywhere). Ubuntu's
    // own fonts ship as variable fonts only, which draw at one weight here.
    return {{"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf", "/usr/share/fonts/noto/NotoSans-Regular.ttf",
             "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
             "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf", "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
             "/usr/share/fonts/TTF/LiberationSans-Regular.ttf",
             "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf"},
            {"/usr/share/fonts/truetype/noto/NotoSans-SemiBold.ttf", "/usr/share/fonts/noto/NotoSans-SemiBold.ttf",
             "/usr/share/fonts/google-noto/NotoSans-SemiBold.ttf",
             "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf", "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf",
             "/usr/share/fonts/TTF/LiberationSans-Bold.ttf",
             "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf"},
            {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
             "/usr/share/fonts/truetype/noto/NotoSansSymbols2-Regular.ttf"}};
#endif
}
const char* firstExisting(const std::vector<const char*>& files) {
    std::error_code ec;
    for (const char* f : files) if (fs::exists(f, ec)) return f;
    return nullptr;
}

// `density`: pixels per UI unit. Fonts are made at that many pixels and drawn back at UI size, so text stays sharp
// on a Retina display.
void loadFonts(float scale, float density) {
    ImGuiIO& io = ImGui::GetIO();
    scale *= density;
    io.FontGlobalScale = 1.0f / density;
    const FontFiles files = fontFiles();
    const char* font = firstExisting(files.regular);
    const char* bold = firstExisting(files.bold);
    const char* symbols = firstExisting(files.symbols);
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x2010, 0x2027, 0x2190, 0x2193, 0x203A, 0x203A, 0};
    static const ImWchar symbolRanges[] = {0x2190, 0x21FF, 0x2300, 0x23FF, 0x25A0, 0x25FF, 0x2600, 0x27BF, 0};
    auto addFont = [&](const char* file, float px) -> ImFont* {
        ImFontConfig fc;
        fc.OversampleH = 2;
        ImFont* f = io.Fonts->AddFontFromFileTTF(file, px, &fc, ranges);
        if (f && symbols) {   // the few glyphs the UI font lacks (the explorer's arrows, the note, the cross), merged in
            ImFontConfig mc;
            mc.MergeMode = true;
            mc.OversampleH = 2;
            mc.GlyphOffset = ImVec2(0, 1.0f * scale);
            io.Fonts->AddFontFromFileTTF(symbols, px, &mc, symbolRanges);
        }
        return f;
    };
    // Inter, as Blender draws its interface, built in (the same on every system); the platform's own UI font only if
    // that fails. The few symbols Inter lacks come from the platform's symbol font, merged in.
    auto addInter = [&](const char* base85, float px) -> ImFont* {
        ImFontConfig fc;
        fc.OversampleH = 2;
        ImFont* f = io.Fonts->AddFontFromMemoryCompressedBase85TTF(base85, px, &fc, ranges);
        if (f && symbols) {
            ImFontConfig mc;
            mc.MergeMode = true;
            mc.OversampleH = 2;
            mc.GlyphOffset = ImVec2(0, 1.0f * scale);
            io.Fonts->AddFontFromFileTTF(symbols, px, &mc, symbolRanges);
        }
        return f;
    };
    if (!addInter(inter_regular_compressed_data_base85, 14.0f * scale) && (!font || !addFont(font, 14.0f * scale))) io.Fonts->AddFontDefault();
    g_fontBold = addInter(inter_semibold_compressed_data_base85, 14.0f * scale);
    g_fontTitle = addInter(inter_semibold_compressed_data_base85, 28.0f * scale);
    if (!g_fontBold && bold) { g_fontBold = addFont(bold, 14.0f * scale); g_fontTitle = addFont(bold, 28.0f * scale); }
}

// Diagnostics: FS_FRAMELOG=<file> writes one line per frame (where its time went); FS_BENCH=1 also drives the open
// home by itself (orbit, Inspector tabs, selecting, a gizmo drag, undo) and closes Studio when done. For measuring
// frame times without a person at the mouse; nothing of what it does is saved.
struct FrameBench {
    FILE* log = nullptr;
    bool driving = false;
    int phase = -1, frame = 0, phaseFrame = 0, gizmoObj = -1;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    FrameBench() {
        if (const char* f = std::getenv("FS_FRAMELOG")) log = std::fopen(f, "w");
        driving = std::getenv("FS_BENCH") != nullptr;
        if (log) std::fprintf(log, "frame phase t_ms interval_ms wait_ms pump_ms load_ms view3d_ms ui_ms present_ms work_ms gpu3d_ms slack_ms vphase_ms lead_ms\n");
    }
    ~FrameBench() { if (log) std::fclose(log); }
    const char* phaseName() const {
        static const char* const names[] = {"orbit", "tab-world", "tab-environment", "tab-bundle", "tab-headset", "tab-selection", "select", "gizmo", "undo", "done"};
        return phase < 0 ? "load" : names[std::min(phase, 9)];
    }
    double ms() const { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }
    void next() { ++phase; phaseFrame = 0; std::fprintf(stderr, "[bench] %s at %.0f ms\n", phaseName(), ms()); std::fflush(stderr); }

    // Before the frame's UI: moves the camera / selection / tabs and queues keys, as a person would.
    void drive(Studio& a, FramePacer& pacer) {
        if (!driving) return;
        pacer.noteInput();   // keep the frame rate up, as when someone is using it
        ++phaseFrame;
        ImGuiIO& io = ImGui::GetIO();
        if (phase < 0) { if (a.scene && !a.isLoading() && phaseFrame > 30) next(); return; }
        a.cam.yaw += 0.01f;   // a slow orbit throughout: the 3D view changes every frame
        auto done = [&](int frames) { if (phaseFrame >= frames) next(); };
        switch (phase) {
            case 0: done(600); break;
            case 1: case 2: case 3: case 4: case 5:
                if (phaseFrame == 1) a.showInspectorTab(phase == 1 ? Studio::InspectorTab::Navmesh : phase == 2 ? Studio::InspectorTab::Scene
                                                        : phase == 3 ? Studio::InspectorTab::Output : phase == 4 ? Studio::InspectorTab::Tool : Studio::InspectorTab::Object);
                done(150);
                break;
            case 6: {   // select objects one after another (the highlight and the Inspector rebuild for each)
                const int n = static_cast<int>(a.objects.size());
                if (n && phaseFrame % 3 == 0) { a.selected = (phaseFrame / 3) % n; a.wKind = a.wIndex = -1; }
                done(600);
                break;
            }
            case 7: {   // drag the biggest object with the gizmo, as Move would
                if (phaseFrame == 1) {
                    size_t best = 0;
                    for (size_t i = 0; i < a.objects.size(); ++i) if (a.objects[i].triangles > a.objects[best].triangles && !a.objects[i].deleted) best = i;
                    gizmoObj = a.objects.empty() ? -1 : static_cast<int>(best);
                    if (gizmoObj >= 0) { a.selected = gizmoObj; a.pushUndo(static_cast<size_t>(gizmoObj)); }
                }
                if (gizmoObj >= 0) { Object& o = a.objects[static_cast<size_t>(gizmoObj)]; o.pivot[12] += 0.002f; a.apply(o); }
                done(400);
                break;
            }
            case 8:   // Ctrl+Z, pressed every 20 frames
                if (phaseFrame % 20 == 1) { io.AddKeyEvent(ImGuiMod_Ctrl, true); io.AddKeyEvent(ImGuiKey_Z, true); }
                if (phaseFrame % 20 == 3) { io.AddKeyEvent(ImGuiKey_Z, false); io.AddKeyEvent(ImGuiMod_Ctrl, false); }
                done(200);
                break;
            default:
                if (phaseFrame == 1) { a.dirty = false; if (a.window.requestClose) a.window.requestClose(); }
                break;
        }
    }

    // slack: how long before the refresh it was meant for the frame was presented (locked pacing); vphase: when, after
    // the last refresh, it was presented.
    void record(Studio& a, const FramePacer& pacer, std::chrono::steady_clock::time_point presented, double interval, double wait, double pump,
                double load, double view, double ui, double present, double work) {
        if (!log) return;
        auto msBetween = [](std::chrono::steady_clock::time_point x, std::chrono::steady_clock::time_point y) { return std::chrono::duration<double, std::milli>(y - x).count(); };
        const double slack = pacer.targetVblank() == std::chrono::steady_clock::time_point() ? -99 : msBetween(presented, pacer.targetVblank());
        std::chrono::steady_clock::time_point last;
        double period = 0, phase = -1;
        if (pacer.vblank(last, period)) phase = std::fmod(std::fmod(msBetween(last, presented), period) + period, period);
        std::fprintf(log, "%d %s %.1f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f %.3f\n", frame++, phaseName(), ms(), interval, wait, pump, load, view,
                     ui, present, work, a.renderer.lastGpuMs(), slack, phase, std::clamp(pacer.frameCostMs() + FramePacer::kSpareMs, 1.5, period > 0 ? period - 0.5 : 99.0));
    }
};

int fail(const std::string& what) {
    platform::message("Frame Studio", what, platform::Icon::Error);
    return 1;
}

// Everything between the window opening and closing, the same on every platform. `args`: the command line after the
// program's name (homes to open, or --selftest and its homes).
int runStudio(StudioWindow& window, const std::vector<std::string>& args) {
    const fs::path data = dataDir();
    const float scale = window.uiScale();
    platform::setDialogOwner(window.nativeHandle());
    g_selfTestRun = !args.empty() && (args[0] == "--selftest" || args[0] == "--autocheck");   // (before anything saves)
    updater::cleanUp();                                          // what the last update set aside
    auto app = std::make_unique<Studio>();
    g_app = app.get();
    app->window = window.hooks();
    app->scale = scale;
    app->loadRecent();
    app->loadSettings();
    HslRenderer& r = app->renderer;
    r.instanceExtensions = window.vulkanInstanceExtensions();
    r.deviceExtensions = {"VK_KHR_swapchain"};
    r.clearColor[0] = r.clearColor[1] = r.clearColor[2] = 0.0467f;   // Blender's viewport grey (#3d3d3d)
    r.pipelineCachePath = narrow((data / L"pipelines.bin").wstring());   // shaders compile once, then load from here
    r.viewCount = 1;                                                 // the editor shows one view: draw it once, not per eye
    r.msaa = app->studioPerf.msaa;                                   // Edit > Settings
    r.anisotropy = static_cast<float>(app->studioPerf.anisotropy);
    if (!r.init(64, 64)) {
        const std::string seeLog = "See " + narrow((data / L"studio.log").wstring()) + ".";
        return fail(r.initError.empty() ? "Couldn't start Vulkan on this GPU. " + seeLog : r.initError + "\n\n" + seeLog);
    }
    r.costScaleMs = 0.05f;                     // Debug > GPU Cost: a desktop GPU is several times the Frame's

    VkSurfaceKHR surface = window.createSurface(r.instance());
    if (!surface) return fail("Couldn't create a Vulkan surface.");
    VkBool32 present = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(r.physicalDevice(), r.queueFamily(), surface, &present);
    if (!present) return fail("This GPU's graphics queue can't present to a window.");

    int pixelW = 0, pixelH = 0;
    window.pixelSize(pixelW, pixelH);
    g_wd.Surface = surface;
    const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    g_wd.SurfaceFormat = ImGui_ImplVulkanH_SelectSurfaceFormat(r.physicalDevice(), surface, formats, 2, VK_COLORSPACE_SRGB_NONLINEAR_KHR);
    // MAILBOX (3 images): the newest frame replaces a waiting one, so a late compositor never blocks the queue
    // the 3D renderer shares. FIFO is the fallback every driver has. FS_PRESENT=fifo forces vsync-blocking.
    const char* pm = std::getenv("FS_PRESENT");
    const bool fifo = pm && std::string(pm) == "fifo";
    const VkPresentModeKHR modes[] = {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_FIFO_KHR};
    g_wd.PresentMode = fifo ? VK_PRESENT_MODE_FIFO_KHR : ImGui_ImplVulkanH_SelectPresentMode(r.physicalDevice(), surface, modes, 3);
    std::fprintf(stderr, "[studio] present mode %d\n", static_cast<int>(g_wd.PresentMode));
    g_wd.ClearEnable = true;
    g_wd.ClearValue.color = {{0.11f, 0.11f, 0.11f, 1}};
    ImGui_ImplVulkanH_CreateOrResizeWindow(r.instance(), r.physicalDevice(), r.device(), &g_wd, r.queueFamily(), nullptr, pixelW, pixelH, 3);

    // The UI's pictures: the font, the 3D view and each bundle row's thumbnail. Room for far more than a bundle lists:
    // with the pool full the 3D view's own picture (made again on every resize) couldn't be made, and it went blank.
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpci.maxSets = 1024;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &ps;
    VkDescriptorPool uiPool = VK_NULL_HANDLE;
    vkCreateDescriptorPool(r.device(), &dpci, nullptr, &uiPool);
    VkSamplerCreateInfo smp = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    smp.magFilter = smp.minFilter = VK_FILTER_LINEAR;
    smp.addressModeU = smp.addressModeV = smp.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    vkCreateSampler(r.device(), &smp, nullptr, &app->viewSampler);

    window.show();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    // The areas' layout, kept between runs (the self-test always starts from the default one).
    static std::string ini = narrow((data / L"areas.ini").wstring());
    io.IniFilename = g_selfTestRun ? nullptr : ini.c_str();
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigDockingWithShift = false;
    if (FILE* f = platform::openFile((data / L"workspace.txt").c_str(), "rb")) {   // the workspace last used
        int w = 0;
        if (std::fscanf(f, "%d", &w) == 1 && w >= 0 && w < Studio::kWorkspaces && !g_selfTestRun) app->workspace = w;
        std::fclose(f);
    }
    applyTheme(scale);
    float fontDensity = window.pixelDensity();   // (the fonts are drawn again when it changes: the frame loop)
    loadFonts(scale, fontDensity);
    window.initImGui();
    ImGui_ImplVulkan_InitInfo ii = {};
    ii.Instance = r.instance();
    ii.PhysicalDevice = r.physicalDevice();
    ii.Device = r.device();
    ii.QueueFamily = r.queueFamily();
    ii.Queue = r.queue();
    ii.DescriptorPool = uiPool;
    ii.RenderPass = g_wd.RenderPass;
    ii.MinImageCount = 2;
    ii.ImageCount = g_wd.ImageCount;
    ii.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ImGui_ImplVulkan_Init(&ii);
    applyTheme(scale);   // again: window.initImGui() resets ImGui's style, so the saved theme is applied after it

    if (std::getenv("FS_TRIM")) app->trimWanted = true;   // diagnostics / screenshots: trim once the home is up, show what went
    if (const char* tab = std::getenv("FS_INSPECTOR_TAB")) {   // diagnostics / screenshots: start on this Inspector tab
        const std::string t = tab;
        // (the tabs by name; the old names too: world, environment, sound, bundle, headset)
        using IT = Studio::InspectorTab;
        const IT it = t == "tool" ? IT::Tool : t == "scene" || t == "environment" || t == "sound" ? IT::Scene : t == "navmesh" || t == "world" ? IT::Navmesh
                    : t == "physics" ? IT::Physics : t == "data" ? IT::Data : t == "output" || t == "bundle" || t == "headset" ? IT::Output : IT::Object;
        app->showInspectorTab(it, t == "bundle" ? "Bundle" : t == "headset" ? "Headset" : nullptr);
    }
    std::unique_ptr<SelfTest> selftest;
    if (args.size() > 1 && (args[0] == "--selftest" || args[0] == "--autocheck")) {
        selftest = std::make_unique<SelfTest>(*app, std::vector<std::string>(args.begin() + 1, args.end()), args[0] == "--autocheck");
        g_test = selftest.get();
    } else if (!args.empty()) {
        app->open(args);
    }

    if (!g_selfTestRun) window.startHangWatchdog();   // (a self-test has nobody to answer it, and a slow step isn't a hang)
    const bool benchFocus = std::getenv("FS_BENCH") != nullptr;   // (FS_BENCH: paced as if in use, whichever window has focus)
    FramePacer pacer([&window, benchFocus] { return benchFocus || window.focused(); }, [&window](double seconds) { window.waitForInput(seconds); });
    pacer.setDisplayFps(window.displayFps());
    if (const char* fps = std::getenv("FS_FPS")) pacer.setFpsOverride(std::atof(fps));
    g_pacer = &pacer;
    std::fprintf(stderr, "[studio] display %.0f Hz\n", pacer.displayFps());
    const bool logFrameRate = std::getenv("FS_STATS") != nullptr;

    FrameBench bench;                // FS_FRAMELOG / FS_BENCH (diagnostics)
    double benchWait = 0, benchPump = 0;
    auto benchLast = std::chrono::steady_clock::now();
    bool waitingForGpu = false;      // the last pass found the GPU still busy: this one is the same frame, already paced
    auto frameStart = std::chrono::steady_clock::now();   // (after the pacer's wait: what the frame costs is from here)
    for (;;) {
        const auto w0 = std::chrono::steady_clock::now();
        if (!waitingForGpu) pacer.waitForNextFrame(app->viewChangesByItself() || g_test != nullptr || bench.driving);
        const auto w1 = std::chrono::steady_clock::now();
        if (!waitingForGpu) frameStart = w1;
        waitingForGpu = false;
        if (!window.pumpEvents()) break;
        benchWait += std::chrono::duration<double, std::milli>(w1 - w0).count();
        benchPump += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w1).count();
        if (window.minimized()) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }
        // Moved to a display of another density (Wayland and macOS: 100% to 150%, a Retina screen), or Wayland told the
        // window its scale only once it was shown: the fonts drawn again at it, so text stays sharp.
        if (const float density = window.pixelDensity(); std::fabs(density - fontDensity) > 0.01f) {
            fontDensity = density;
            ImGui::GetIO().Fonts->Clear();
            loadFonts(scale, density);
            ImGui_ImplVulkan_CreateFontsTexture();   // (waits for the queue, then replaces the old one)
            std::fprintf(stderr, "[studio] fonts redrawn for density %.2f\n", density);
        }
        if (g_resizeW && g_resizeH) {
            ImGui_ImplVulkan_SetMinImageCount(3);
            ImGui_ImplVulkanH_CreateOrResizeWindow(r.instance(), r.physicalDevice(), r.device(), &g_wd, r.queueFamily(), nullptr,
                                                   static_cast<int>(g_resizeW), static_cast<int>(g_resizeH), 3);   // as at startup
            g_wd.FrameIndex = 0;
            g_wd.SemaphoreIndex = 0;                   // the new swapchain may have fewer semaphores
            g_resizeW = g_resizeH = 0;
            g_rebuild = false;
        } else if (g_rebuild) {
            int w = 0, h = 0;
            window.pixelSize(w, h);
            g_resizeW = static_cast<uint32_t>(w);
            g_resizeH = static_cast<uint32_t>(h);
            continue;
        }

        // Never wait on the GPU here: while it is still busy with the last frame (the system paging in a fresh
        // texture block, say), keep handling input and try again in a moment.
        if (r.gpuBusy()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); waitingForGpu = true; continue; }

        using clk = std::chrono::steady_clock;
        const auto f0 = clk::now();
        app->finishLoad();
        app->updateTrim();
        app->updateWalk();
        app->updateVideos();
        app->takeRequestedPicture();
        app->sizeViewport();
        const auto f1 = clk::now();

        ImGui_ImplVulkan_NewFrame();
        window.newImGuiFrame();
        if (g_test) g_test->inject(ImGui::GetIO());
        bench.drive(*app, pacer);
        ImGui::NewFrame();
        ImGuizmo::BeginFrame();
        app->ui();
        if (g_test) g_test->afterUi();
        ImGui::Render();
        const auto f2 = clk::now();
        // The 3D view after the UI: what the mouse did this frame (orbit, a gizmo drag) is in this frame's picture.
        app->renderViewport(false);
        const auto f3 = clk::now();
        ImDrawData* draw = ImGui::GetDrawData();
        if (draw->DisplaySize.x > 0 && draw->DisplaySize.y > 0) {
            frameRender(*app, draw);
            framePresent(*app);
        }
        const auto f4 = clk::now();
        if (const char* hang = std::getenv("FS_TEST_HANG")) {   // diagnostics: freeze the UI thread once (tests the watchdog)
            static bool hung = false;
            if (!hung) { hung = true; std::this_thread::sleep_for(std::chrono::seconds(std::atoi(hang))); }
        }
        auto ms = [](clk::time_point a, clk::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
        pacer.noteFrameCost(ms(frameStart, f4) + (app->rendered ? app->renderer.lastGpuMs() : 0.0));   // (how early the next frame starts)
        bench.record(*app, pacer, f4, ms(benchLast, f4), benchWait, benchPump, ms(f0, f1), ms(f2, f3), ms(f1, f2), ms(f3, f4), ms(f0, f4));
        benchLast = f4;
        benchWait = benchPump = 0;
        if (logFrameRate) {   // FS_STATS=1: the frame rate and where a frame's CPU time goes, every 5 s
            static int framesCounted = 0;
            static double viewMsSum = 0, uiMsSum = 0, presentMsSum = 0, gpuMsSum = 0;
            static clk::time_point windowStart = f0;
            ++framesCounted; gpuMsSum += app->renderer.lastGpuMs(); viewMsSum += ms(f2, f3); uiMsSum += ms(f1, f2); presentMsSum += ms(f3, f4);
            if (const double secs = ms(windowStart, f4) / 1000; secs >= 5) {
                std::fprintf(stderr, "[studio] %.1f fps (display %.0f Hz), 3D view %ux%u: 3D %.2f ms (GPU %.2f ms), UI %.2f ms, present %.2f ms a frame\n",
                             framesCounted / secs, pacer.displayFps(), app->viewW, app->viewH, viewMsSum / framesCounted, gpuMsSum / framesCounted,
                             uiMsSum / framesCounted, presentMsSum / framesCounted);
                std::fflush(stderr);
                framesCounted = 0; viewMsSum = uiMsSum = presentMsSum = gpuMsSum = 0; windowStart = f4;
            }
        }
        if (ms(f0, f4) > 40.0)
            std::fprintf(stderr, "[studio] slow frame %.1f ms: load step %.1f, 3D %.1f, UI %.1f, present %.1f\n",
                         ms(f0, f4), ms(f0, f1), ms(f2, f3), ms(f1, f2), ms(f3, f4));
    }

    g_pacer = nullptr;
    vkDeviceWaitIdle(r.device());
    window.stopHangWatchdog();
    if (app->saver.joinable()) app->saver.join();
    if (app->blenderJob.joinable()) app->blenderJob.join();   // (an export still writing)
    if (app->saveFailed) {   // the Save asked for on the way out didn't make it: say so (the window's already gone)
        std::string why;
        { std::lock_guard<std::mutex> l(app->statusMutex); why = app->saveStatus; }
        platform::message("Frame Studio", "Your changes couldn't be saved.\n" + why, platform::Icon::Warning);
    }
    if (app->restartAfterClose && !platform::launch(updater::updatedProgram()))   // Help > updates: Restart Now
        platform::message("Frame Studio", "The updated Frame Studio didn't start. Open it again from its folder.", platform::Icon::Warning);
    if (app->loadState == 1 || app->loadAbandoned) {   // a home still being read: nothing to lose, and waiting for it is what stalls
        std::fflush(stderr);
        std::_Exit(0);
    }
    if (app->loader.joinable()) app->loader.join();
    if (app->sender.joinable()) app->sender.join();
    app->stopTune = true;
    if (app->tuner.joinable()) app->tuner.join();
    if (app->filesReader.joinable()) app->filesReader.join();
    if (app->installer.joinable()) app->installer.join();
    if (app->pcJob.joinable()) app->pcJob.join();
    if (app->bundler.joinable()) app->bundler.join();
    if (app->headsetThread.joinable()) app->headsetThread.join();
    if (app->headsetDebugThread.joinable()) app->headsetDebugThread.join();
    if (app->loadAbandoned) {   // a stopped loader may still be running and would touch the app as it's torn down
        std::fflush(stderr);
        std::_Exit(0);
    }
    ImGui_ImplVulkan_Shutdown();
    window.shutdownImGui();
    ImGui::DestroyContext();
    ImGui_ImplVulkanH_DestroyWindow(r.instance(), r.device(), &g_wd, nullptr);
    vkDestroySampler(r.device(), app->viewSampler, nullptr);
    vkDestroyDescriptorPool(r.device(), uiPool, nullptr);
    r.shutdown();
    g_app = nullptr;
    return 0;
}

#ifdef _WIN32
// ── Windows: a Win32 window ──────────────────────────────────────────────────────────────────────────────────

// The refresh rate of the display a window is on.
double displayFpsOf(HWND hwnd) {
    MONITORINFOEXW info = {};
    info.cbSize = sizeof info;
    if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) {
        DEVMODEW mode = {};
        mode.dmSize = sizeof mode;
        if (EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
            return static_cast<double>(mode.dmDisplayFrequency);
    }
    return 60.0;
}

LRESULT WINAPI wndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_pacer) {   // window changes count as input (the picture must follow), and may move it to another display
        if (msg == WM_SIZE || msg == WM_ACTIVATE || msg == WM_DROPFILES || msg == WM_MOUSELEAVE) g_pacer->noteInput();
        if (msg == WM_DISPLAYCHANGE || msg == WM_EXITSIZEMOVE || msg == WM_DPICHANGED) { g_pacer->noteInput(); g_pacer->setDisplayFps(displayFpsOf(hWnd)); }
    }
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED) { g_resizeW = LOWORD(lParam); g_resizeH = HIWORD(lParam); }
            return 0;
        case WM_GETMINMAXINFO:
            reinterpret_cast<MINMAXINFO*>(lParam)->ptMinTrackSize = {900, 560};
            if (std::getenv("FS_WINDOW")) reinterpret_cast<MINMAXINFO*>(lParam)->ptMaxTrackSize = {8192, 8192};
            return 0;
        case WM_DROPFILES: {
            HDROP drop = reinterpret_cast<HDROP>(wParam);
            std::vector<std::string> files;
            const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < n; ++i) {
                std::wstring file(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');   // long paths: no MAX_PATH cut
                if (DragQueryFileW(drop, i, file.data(), static_cast<UINT>(file.size()))) files.push_back(narrow(file.c_str()));
            }
            DragFinish(drop);
            filesDropped(files);
            return 0;
        }
        case WM_CLOSE:
            if (allowClose()) DestroyWindow(hWnd);
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) return 0;      // Alt alone must not open the system menu
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

class Win32Window : public StudioWindow {
public:
    explicit Win32Window(HINSTANCE inst) : inst_(inst) {
        ImGui_ImplWin32_EnableDpiAwareness();
        scale_ = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
        // The app icon (studio.rc's icon 1, art/icon/frame-studio.ico): big for Alt+Tab and the taskbar, small for the title bar.
        HICON iconBig = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
        HICON iconSmall = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
        wc_ = {sizeof wc_, CS_CLASSDC, wndProc, 0, 0, inst, iconBig ? iconBig : LoadIconW(nullptr, MAKEINTRESOURCEW(32512) /* IDI_APPLICATION */),
               LoadCursorW(nullptr, MAKEINTRESOURCEW(32512) /* IDC_ARROW */), nullptr, nullptr, L"FrameStudio", iconSmall};
        RegisterClassExW(&wc_);
        // 1600 x 960, but never bigger than the screen's free area (so the taskbar can't cover the status bar), centred on it.
        RECT work = {0, 0, static_cast<LONG>(1600 * scale_), static_cast<LONG>(960 * scale_)};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        int winW = std::min(static_cast<int>(1600 * scale_), static_cast<int>(work.right - work.left));
        int winH = std::min(static_cast<int>(960 * scale_), static_cast<int>(work.bottom - work.top));
        if (const char* size = std::getenv("FS_WINDOW")) std::sscanf(size, "%dx%d", &winW, &winH);   // diagnostics: this size, even past the screen
        hwnd_ = CreateWindowW(wc_.lpszClassName, L"Frame Studio", WS_OVERLAPPEDWINDOW,
                              work.left + (work.right - work.left - winW) / 2, work.top + (work.bottom - work.top - winH) / 2,
                              winW, winH, nullptr, nullptr, inst, nullptr);
        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
        DragAcceptFiles(hwnd_, TRUE);
    }
    ~Win32Window() override {
        if (IsWindow(hwnd_)) DestroyWindow(hwnd_);
        UnregisterClassW(wc_.lpszClassName, wc_.hInstance);
    }

    void* nativeHandle() override { return hwnd_; }
    float uiScale() override { return scale_; }
    std::vector<std::string> vulkanInstanceExtensions() override { return {"VK_KHR_surface", "VK_KHR_win32_surface"}; }
    VkSurfaceKHR createSurface(VkInstance instance) override {
        VkWin32SurfaceCreateInfoKHR sci = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        sci.hinstance = inst_;
        sci.hwnd = hwnd_;
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        return vkCreateWin32SurfaceKHR(instance, &sci, nullptr, &surface) == VK_SUCCESS ? surface : VK_NULL_HANDLE;
    }
    void pixelSize(int& width, int& height) override {
        RECT rc;
        GetClientRect(hwnd_, &rc);
        width = rc.right - rc.left;
        height = rc.bottom - rc.top;
    }
    void show() override { ShowWindow(hwnd_, SW_SHOWDEFAULT); UpdateWindow(hwnd_); }
    void initImGui() override { ImGui_ImplWin32_Init(hwnd_); }
    void newImGuiFrame() override { ImGui_ImplWin32_NewFrame(); }
    void shutdownImGui() override { ImGui_ImplWin32_Shutdown(); }
    bool pumpEvents() override {
        MSG msg;
        bool quit = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            const bool fromUser = (msg.message >= WM_KEYFIRST && msg.message <= WM_KEYLAST) ||
                                  (msg.message >= WM_MOUSEFIRST && msg.message <= WM_MOUSELAST) ||
                                  (msg.message >= WM_NCMOUSEMOVE && msg.message <= WM_NCXBUTTONDBLCLK);
            if (fromUser && g_pacer) g_pacer->noteInput();
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) quit = true;
        }
        return !quit;
    }
    bool minimized() override { return IsIconic(hwnd_); }
    bool focused() override { return GetForegroundWindow() == hwnd_; }
    void waitForInput(double seconds) override {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(seconds * 1000), QS_ALLINPUT);
    }
    double displayFps() override { return displayFpsOf(hwnd_); }
    Studio::WindowHooks hooks() override {
        Studio::WindowHooks h;
        h.setTitle = [this](const std::string& title) { SetWindowTextW(hwnd_, widen(title).c_str()); };
        h.requestClose = [this] { PostMessageW(hwnd_, WM_CLOSE, 0, 0); };
        h.capture = [this](std::vector<u8>& rgba, int& w, int& h) { return capture(rgba, w, h); };
        return h;
    }

    // When the window stops responding (Windows calls it hung after 5 s without handling messages) for 20 s, ask
    // from this thread — the UI thread can't — whether to force Frame Studio closed. "No": not asked again for a minute.
    void startHangWatchdog() override {
        watchdog_ = std::thread([this] {
            int hungFor = 0;
            auto quietUntil = std::chrono::steady_clock::now();
            while (!watchdogStop_) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                if (!IsWindow(hwnd_)) continue;
                hungFor = IsHungAppWindow(hwnd_) ? hungFor + 1 : 0;
                if (hungFor < 15 || std::chrono::steady_clock::now() < quietUntil) continue;
                const int r = MessageBoxW(nullptr,
                    L"Frame Studio hasn't responded for 20 seconds. It may still be working on something big "
                    L"(opening, saving or uploading a home).\n\nForce it closed? Unsaved edits will be lost.",
                    L"Frame Studio isn't responding", MB_YESNO | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
                if (r == IDYES && IsHungAppWindow(hwnd_)) {   // not if it came back while the box was up
                    std::fprintf(stderr, "[studio] force closed (not responding)\n");
                    std::fflush(stderr);
                    std::_Exit(1);
                }
                quietUntil = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                hungFor = 0;
            }
        });
    }
    void stopHangWatchdog() override {
        watchdogStop_ = true;
        if (watchdog_.joinable()) watchdog_.join();
    }

private:
    // The whole window as shown (UI, gizmo and world overlays included), for the self-test's screenshots.
    bool capture(std::vector<u8>& rgba, int& w, int& h) {
        RECT rc;
        GetClientRect(hwnd_, &rc);
        w = rc.right - rc.left;
        h = rc.bottom - rc.top;
        if (w < 1 || h < 1) return false;
        HDC wdc = GetDC(hwnd_), mdc = CreateCompatibleDC(wdc);
        HBITMAP bmp = CreateCompatibleBitmap(wdc, w, h);
        HGDIOBJ old = SelectObject(mdc, bmp);
        PrintWindow(hwnd_, mdc, 0x2 /* PW_RENDERFULLCONTENT */ | PW_CLIENTONLY);
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        rgba.assign(static_cast<size_t>(w) * h * 4, 0);
        GetDIBits(mdc, bmp, 0, h, rgba.data(), &bi, DIB_RGB_COLORS);
        SelectObject(mdc, old);
        DeleteObject(bmp);
        DeleteDC(mdc);
        ReleaseDC(hwnd_, wdc);
        for (size_t q = 0; q + 3 < rgba.size(); q += 4) { std::swap(rgba[q], rgba[q + 2]); rgba[q + 3] = 255; }   // BGRA -> RGBA
        return true;
    }

    HINSTANCE inst_;
    WNDCLASSEXW wc_ = {};
    HWND hwnd_ = nullptr;
    float scale_ = 1;
    std::thread watchdog_;
    std::atomic<bool> watchdogStop_{false};
};

#else
// ── Linux and macOS: a GLFW window ───────────────────────────────────────────────────────────────────────────

class GlfwWindow : public StudioWindow {
public:
    GlfwWindow() {
        glfwInitVulkanLoader(vkGetInstanceProcAddr);   // (volk's: GLFW then needs no Vulkan library of its own)
#ifndef __APPLE__
        // Wayland when the session is Wayland and this build has it (GLFW's own choice); FRAME_STUDIO_X11=1: XWayland,
        // should a compositor misbehave with it.
        if (const char* x = std::getenv("FRAME_STUDIO_X11"); x && *x && std::strcmp(x, "0") != 0)
            glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
#endif
        glfwSetErrorCallback([](int code, const char* what) { std::fprintf(stderr, "GLFW error %d: %s\n", code, what ? what : ""); });
        if (!glfwInit()) return;
        wayland_ = glfwGetPlatform() == GLFW_PLATFORM_WAYLAND;
        std::fprintf(stderr, "window system: %s\n", wayland_ ? "Wayland" : glfwGetPlatform() == GLFW_PLATFORM_X11 ? "X11" : "other");
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
#ifdef __APPLE__
        glfwWindowHint(GLFW_COCOA_RETINA_FRAMEBUFFER, GLFW_TRUE);
#else
        // The name the desktop matches to frame-studio.desktop (platform::registerDesktop): its icon in
        // the task bar and the app menu's entry, on Wayland (app id) and X11 (WM_CLASS) alike.
        glfwWindowHintString(GLFW_WAYLAND_APP_ID, "frame-studio");
        glfwWindowHintString(GLFW_X11_CLASS_NAME, "frame-studio");
        glfwWindowHintString(GLFW_X11_INSTANCE_NAME, "frame-studio");
#endif
        // 1600 x 960 (in the display's own units), never bigger than the screen's free area, centred on it. Wayland
        // sizes windows in scaled units already, and places them itself.
        GLFWmonitor* monitor = glfwGetPrimaryMonitor();
        int wx = 0, wy = 0, ww = 1600, wh = 960;
        if (monitor) glfwGetMonitorWorkarea(monitor, &wx, &wy, &ww, &wh);
        const float s = wayland_ ? 1.0f : contentScale(monitor);
        if (wayland_ && monitor) { ww = static_cast<int>(ww / contentScale(monitor)); wh = static_cast<int>(wh / contentScale(monitor)); }
        const int winW = std::min(static_cast<int>(1600 * s), ww), winH = std::min(static_cast<int>(960 * s), wh);
        window_ = glfwCreateWindow(winW, winH, "Frame Studio", nullptr, nullptr);
        if (!window_) return;
        if (!wayland_) glfwSetWindowPos(window_, wx + (ww - winW) / 2, wy + (wh - winH) / 2);
        glfwSetWindowSizeLimits(window_, 900, 560, GLFW_DONT_CARE, GLFW_DONT_CARE);
#ifndef __APPLE__
        if (!wayland_) {   // the window's icon: frame-studio.png beside the program (macOS takes the bundle's .icns
                           // instead; Wayland, the .desktop file's)
            std::ifstream in(exeDir() / "frame-studio.png", std::ios::binary);
            const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            int w = 0, h = 0, c = 0;
            if (unsigned char* px = bytes.empty() ? nullptr : stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &c, 4)) {
                const GLFWimage icon{w, h, px};
                glfwSetWindowIcon(window_, 1, &icon);
                stbi_image_free(px);
            }
        }
#endif
        // Ours first: ImGui's backend (initImGui) chains to them. Every input counts for the frame pacer.
        glfwSetKeyCallback(window_, [](GLFWwindow*, int, int, int, int) { noteInput(); });
        glfwSetCharCallback(window_, [](GLFWwindow*, unsigned) { noteInput(); });
        glfwSetMouseButtonCallback(window_, [](GLFWwindow*, int, int, int) { noteInput(); });
        glfwSetCursorPosCallback(window_, [](GLFWwindow*, double, double) { noteInput(); });
        glfwSetCursorEnterCallback(window_, [](GLFWwindow*, int) { noteInput(); });
        glfwSetScrollCallback(window_, [](GLFWwindow*, double, double) { noteInput(); });
        glfwSetWindowFocusCallback(window_, [](GLFWwindow*, int) { noteInput(); });
        glfwSetFramebufferSizeCallback(window_, [](GLFWwindow*, int w, int h) {
            noteInput();
            if (w > 0 && h > 0) { g_resizeW = static_cast<uint32_t>(w); g_resizeH = static_cast<uint32_t>(h); }
        });
        glfwSetWindowPosCallback(window_, [](GLFWwindow* w, int, int) {   // moved, maybe to another display
            if (auto* self = static_cast<GlfwWindow*>(glfwGetWindowUserPointer(w)); self && g_pacer) g_pacer->setDisplayFps(self->displayFps());
        });
        glfwSetDropCallback(window_, [](GLFWwindow*, int count, const char** paths) {
            noteInput();
            filesDropped(std::vector<std::string>(paths, paths + count));
        });
        glfwSetWindowCloseCallback(window_, [](GLFWwindow* w) { if (!allowClose()) glfwSetWindowShouldClose(w, GLFW_FALSE); });
        glfwSetWindowUserPointer(window_, this);
    }
    ~GlfwWindow() override {
        if (window_) glfwDestroyWindow(window_);
        glfwTerminate();
    }
    bool ok() const { return window_ != nullptr; }

    void* nativeHandle() override { return window_; }
    // macOS and Wayland work in scaled units and hand over a framebuffer at the display's density (2 on Retina, 1.25
    // at KDE's 125%): the UI stays at 1 and its fonts are drawn at the density. X11 works in pixels: the UI scales.
    float uiScale() override {
#ifdef __APPLE__
        return 1.0f;
#else
        return wayland_ ? 1.0f : windowScale();
#endif
    }
    float pixelDensity() override {
#ifdef __APPLE__
        return contentScale(glfwGetPrimaryMonitor());
#else
        return wayland_ ? windowScale() : 1.0f;
#endif
    }
    std::vector<std::string> vulkanInstanceExtensions() override {
        uint32_t n = 0;
        const char** names = glfwGetRequiredInstanceExtensions(&n);
        return names ? std::vector<std::string>(names, names + n) : std::vector<std::string>();
    }
    VkSurfaceKHR createSurface(VkInstance instance) override {
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        return glfwCreateWindowSurface(instance, window_, nullptr, &surface) == VK_SUCCESS ? surface : VK_NULL_HANDLE;
    }
    void pixelSize(int& width, int& height) override { glfwGetFramebufferSize(window_, &width, &height); }
    void show() override { glfwShowWindow(window_); }
    void initImGui() override { ImGui_ImplGlfw_InitForVulkan(window_, true); }
    void newImGuiFrame() override { ImGui_ImplGlfw_NewFrame(); }
    void shutdownImGui() override { ImGui_ImplGlfw_Shutdown(); }
    bool pumpEvents() override {
        glfwPollEvents();
        return !glfwWindowShouldClose(window_);
    }
    bool minimized() override { return glfwGetWindowAttrib(window_, GLFW_ICONIFIED) != 0; }
    bool focused() override { return glfwGetWindowAttrib(window_, GLFW_FOCUSED) != 0; }
    void waitForInput(double seconds) override { glfwWaitEventsTimeout(seconds); }
    double displayFps() override {
        int x = 0, y = 0, w = 0, h = 0, count = 0;
        if (wayland_) {   // (Wayland doesn't say where a window is: the fastest display, so the pacer never holds it back)
            double best = 0;
            GLFWmonitor** monitors = glfwGetMonitors(&count);
            for (int i = 0; i < count; ++i)
                if (const GLFWvidmode* mode = glfwGetVideoMode(monitors[i])) best = std::max(best, static_cast<double>(mode->refreshRate));
            return best > 1 ? best : 60.0;
        }
        // the display holding the window's centre
        glfwGetWindowPos(window_, &x, &y);
        glfwGetWindowSize(window_, &w, &h);
        GLFWmonitor** monitors = glfwGetMonitors(&count);
        for (int i = 0; i < count; ++i) {
            int mx = 0, my = 0;
            glfwGetMonitorPos(monitors[i], &mx, &my);
            const GLFWvidmode* mode = glfwGetVideoMode(monitors[i]);
            if (mode && x + w / 2 >= mx && x + w / 2 < mx + mode->width && y + h / 2 >= my && y + h / 2 < my + mode->height && mode->refreshRate > 1)
                return mode->refreshRate;
        }
        const GLFWvidmode* primary = glfwGetPrimaryMonitor() ? glfwGetVideoMode(glfwGetPrimaryMonitor()) : nullptr;
        return primary && primary->refreshRate > 1 ? primary->refreshRate : 60.0;
    }
    Studio::WindowHooks hooks() override {
        Studio::WindowHooks h;
        h.setTitle = [this](const std::string& title) { glfwSetWindowTitle(window_, title.c_str()); };
        h.requestClose = [this] { if (allowClose()) glfwSetWindowShouldClose(window_, GLFW_TRUE); };
        // (no capture: the self-test notes its screenshots as skipped)
        return h;
    }

private:
    static void noteInput() { if (g_pacer) g_pacer->noteInput(); }
    static float contentScale(GLFWmonitor* monitor) {
        float sx = 1, sy = 1;
        if (monitor) glfwGetMonitorContentScale(monitor, &sx, &sy);
        return std::max(1.0f, sx);
    }
    // the scale of the display the window is on (the primary one's before it's open)
    float windowScale() const {
        float sx = 0, sy = 0;
        if (window_) glfwGetWindowContentScale(window_, &sx, &sy);
        return sx > 0 ? std::max(1.0f, sx) : contentScale(glfwGetPrimaryMonitor());
    }

    GLFWwindow* window_ = nullptr;
    bool wayland_ = false;
};
#endif

}  // namespace

#ifdef _WIN32
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    _wfreopen((dataDir() / L"studio.log").c_str(), L"w", stderr);
    std::vector<std::string> args;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int a = 1; a < argc; ++a) args.push_back(narrow(argv[a]));
        LocalFree(argv);
    }
    if (volkInitialize() != VK_SUCCESS) return fail("Vulkan isn't available on this PC. Update your graphics driver.");
    Win32Window window(inst);
    return runStudio(window, args);
}
#else
// Vulkan: the system's loader, else (macOS) the MoltenVK the app bundle carries in Contents/Frameworks, used directly.
bool loadVulkan() {
    if (volkInitialize() == VK_SUCCESS) return true;
#ifdef __APPLE__
    const fs::path moltenVk = exeDir().parent_path() / "Frameworks" / "libMoltenVK.dylib";
    if (void* lib = dlopen(moltenVk.c_str(), RTLD_NOW | RTLD_LOCAL))
        if (auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"))) {
            volkInitializeCustom(gipa);
            return true;
        }
#endif
    return false;
}

int main(int argc, char** argv) {
#ifndef __APPLE__
    // (the installer: the app menu, icons and file types, then out; before the log opens, so it keeps the last run's)
    if (argc > 1 && std::strcmp(argv[1], "--register-desktop") == 0) {
        platform::registerDesktop();
        return 0;
    }
#endif
    if (!std::freopen((dataDir() / "studio.log").c_str(), "w", stderr)) std::perror("studio.log");   // (logs to the terminal then)
    else std::setvbuf(stderr, nullptr, _IOLBF, 0);   // (a line at a time: a crash or a kill keeps what was written)
    std::vector<std::string> args(argv + 1, argv + argc);
#ifdef __APPLE__
    // Started from Finder, macOS may add a "-psn_..." process serial number argument: not a home.
    args.erase(std::remove_if(args.begin(), args.end(), [](const std::string& a) { return a.rfind("-psn_", 0) == 0; }), args.end());
#endif
    if (!loadVulkan()) return fail("Vulkan isn't available on this computer. Install your graphics driver's Vulkan support.");
    // (before the window opens: on Wayland the task bar finds its icon through the .desktop file as it appears)
    if (args.empty() || (args[0] != "--selftest" && args[0] != "--autocheck")) platform::registerDesktop();
    GlfwWindow window;
    if (!window.ok()) return fail("Couldn't open a window (GLFW).");
    return runStudio(window, args);
}
#endif
