// Frame Home — the Steam Frame's environment, rendered from Meta HSL homes with each home's own shaders.
//
//   frame-home                                          environment mode: shows the home named in
//                                                       ~/frame-home/current, reloading live when it,
//                                                       the home or its edits change
//   frame-home <home.apk>                               run one home in SteamVR (scene application)
//   frame-home --install | --uninstall                  make Frame Home SteamVR's environment (home app)
//                                                       or give the environment back to SteamVR
//   frame-home --snapshot out.ppm [--cam x,y,z,yaw,pitch] [--size N] <home.apk>
//                                                       headless render of one eye (no SteamVR)
//   frame-home --register <frame-home.vrmanifest>       add an app manifest to SteamVR
#include "debug_geom.h"
#include "home_edits.h"
#include "home_report.h"
#include "hsl_renderer.h"
#include "hsl_scene.h"
#include "scene_bake.h"
#include "locomotion.h"
#include "panorama.h"
#include "core/audio.h"
#include "video_screens.h"
#include "env_export.h"
#include "gamescope_focus.h"
#include "world_apps.h"
#include "app_spots.h"
#include "grab_physics.h"
#include "shell_link.h"
#include "floating_windows.h"
#include "anchor_link.h"
#include "perf_settings.h"
#include "thermal.h"
#include "fenv.h"
#include "home_platform.h"
#include "vr_compat.h"
#include "stb_image_write.h"

#include <openvr.h>


#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <condition_variable>
#include <functional>
#include <deque>
#include <set>
#include <vector>
#ifdef __linux__
#include <fcntl.h>
#include <sys/resource.h>
#include <sched.h>
#include <malloc.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define LOG(...)  do { std::fprintf(stderr, "[frame-home] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)

std::atomic<bool> g_audioMuted{false};   // core/audio.h: the ambience plays silence while set
float g_volume = 1.0f;                   // Settings: all of the home's sound (times each sound's own volume)
std::atomic<float> g_gameDim{1.0f};      // Settings > During games: the home's sound while a 2D game has focus (eased)

namespace {

constexpr float kNear = 0.05f;
#ifndef _WIN32
volatile std::sig_atomic_t stopVrRequested = 0;
#endif

// Reversed-Z, infinite-far Vulkan projection (y-down) from view-space tangents (x right, y up).
Mat4 projection(float l, float r, float b, float t) {
    Mat4 m = {};
    m.m[0] = 2.0f / (r - l);
    m.m[8] = (r + l) / (r - l);
    m.m[5] = -2.0f / (t - b);
    m.m[9] = -(t + b) / (t - b);
    m.m[14] = kNear;
    m.m[11] = -1.0f;
    return m;
}

// Column-major rigid transform -> inverse.
Mat4 rigidInverse(const Mat4& a) {
    Mat4 r = {};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r.m[j * 4 + i] = a.m[i * 4 + j];
    for (int i = 0; i < 3; ++i)
        r.m[12 + i] = -(r.m[i] * a.m[12] + r.m[4 + i] * a.m[13] + r.m[8 + i] * a.m[14]);
    r.m[15] = 1;
    return r;
}

Mat4 fromHmd34(const vr::HmdMatrix34_t& h) {
    Mat4 r = {};
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 4; ++col) r.m[col * 4 + row] = h.m[row][col];
    r.m[15] = 1;
    return r;
}

Mat4 mul(const Mat4& a, const Mat4& b) {
    Mat4 r;
    mat4mul4(a.m, b.m, r.m);
    return r;
}

#if defined(__linux__)
// Frame Home's world origin, published for the framehome SteamVR driver (anchor_driver/): SteamVR's own float-in-world
// windows are parented to that device, so they stay where you put them in the world while you walk or turn.
struct WorldAnchor {
    anchorlink::Shared* shm = nullptr;
    anchorlink::Pose last{};
    bool have = false;
    uint32_t device = vr::k_unTrackedDeviceIndexInvalid;
    std::chrono::steady_clock::time_point nextCheck{}, nextFind{}, nextMap{};
    uint32_t findAt = 0;                // (the device looked at next: a few a frame, never all 64 in one frame)
    int errN = 0; double errSum = 0, errMax = 0, angMax = 0;   // (windows vs world while moving: logged)
    std::chrono::steady_clock::time_point nextErrLog{};
    static void quat(const Mat4& a, double q[4]) {   // column-major rotation -> w, x, y, z
        auto m = [&](int r, int c) { return double(a.m[c * 4 + r]); };
        const double t = m(0, 0) + m(1, 1) + m(2, 2);
        if (t > 0) { double s = std::sqrt(t + 1) * 2; q[0] = s / 4; q[1] = (m(2, 1) - m(1, 2)) / s; q[2] = (m(0, 2) - m(2, 0)) / s; q[3] = (m(1, 0) - m(0, 1)) / s; }
        else if (m(0, 0) > m(1, 1) && m(0, 0) > m(2, 2)) { double s = std::sqrt(1 + m(0, 0) - m(1, 1) - m(2, 2)) * 2; q[0] = (m(2, 1) - m(1, 2)) / s; q[1] = s / 4; q[2] = (m(0, 1) + m(1, 0)) / s; q[3] = (m(0, 2) + m(2, 0)) / s; }
        else if (m(1, 1) > m(2, 2)) { double s = std::sqrt(1 + m(1, 1) - m(0, 0) - m(2, 2)) * 2; q[0] = (m(0, 2) - m(2, 0)) / s; q[1] = (m(0, 1) + m(1, 0)) / s; q[2] = s / 4; q[3] = (m(1, 2) + m(2, 1)) / s; }
        else { double s = std::sqrt(1 + m(2, 2) - m(0, 0) - m(1, 1)) * 2; q[0] = (m(1, 0) - m(0, 1)) / s; q[1] = (m(0, 2) + m(2, 0)) / s; q[2] = (m(1, 2) + m(2, 1)) / s; q[3] = s / 4; }
    }
    // standingFromWorld: the rig of the frame being made, its light shown at stampNs. The anchor is stamped with that
    // moment (when SteamVR places windows for) and moves as that frame's world does, so its windows and the home step
    // together.
    void publish(const Mat4& standingFromWorld, uint64_t stampNs) {
        if (!shm) {   // (the shared memory: tried again once a second, not every frame)
            const auto now = std::chrono::steady_clock::now();
            if (now < nextMap) return;
            nextMap = now + std::chrono::seconds(1);
            if (!(shm = anchorlink::map(true))) return;
        }
        // The driver poses in raw tracking space; this app sees the standing universe.
        const Mat4 standingFromRaw = fromHmd34(vr::VRSystem()->GetRawZeroPoseToStandingAbsoluteTrackingPose());
        const Mat4 rawFromWorld = mul(rigidInverse(standingFromRaw), standingFromWorld);
        // How well the windows keep up: where SteamVR has the anchor for this frame's moment (from what it was told
        // last), against where this frame's world is. Logged every 2 s while the world moves (stick walking, turning).
        if (device != vr::k_unTrackedDeviceIndexInvalid && have && stampNs && (last.vel[0] || last.vel[1] || last.vel[2] || last.angVel[0] || last.angVel[1] || last.angVel[2])) {
            const uint64_t nowNs = anchorlink::nowNs();
            const float ahead = stampNs > nowNs ? (stampNs - nowNs) * 1e-9f : 0.0f;
            vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
            vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, ahead, poses, device + 1);
            if (poses[device].bPoseIsValid) {
                const Mat4 seen = fromHmd34(poses[device].mDeviceToAbsoluteTracking);
                double e = 0; for (int i = 12; i < 15; ++i) e += double(seen.m[i] - standingFromWorld.m[i]) * (seen.m[i] - standingFromWorld.m[i]);
                double tr = 0; for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) tr += double(seen.m[i * 4 + j]) * standingFromWorld.m[i * 4 + j];
                const double ang = std::acos(std::clamp((tr - 1) / 2, -1.0, 1.0)) * 57.29578;
                // the error at 2 m in front of you: what you'd see a window at that distance be off by
                const double at2 = std::sqrt(e) + ang / 57.29578 * 2.0;
                errN++; errSum += at2; errMax = std::max(errMax, at2); angMax = std::max(angMax, ang);
            }
            const auto t = std::chrono::steady_clock::now();
            if (t >= nextErrLog && errN) {
                std::fprintf(stderr, "frame-home: windows vs world while moving: %d frames, off by %.1f mm on average, %.1f mm at most (turn %.2f deg at most; a window 2 m away)\n",
                             errN, errSum / errN * 1000, errMax * 1000, angMax);
                errN = 0; errSum = errMax = angMax = 0; nextErrLog = t + std::chrono::seconds(2);
            }
        }
        anchorlink::Pose p{};
        for (int i = 0; i < 3; ++i) p.pos[i] = rawFromWorld.m[12 + i];
        quat(rawFromWorld, p.rot);
        p.stampNs = stampNs ? stampNs : anchorlink::nowNs();
        if (have) {
            double d = 0; for (int i = 0; i < 4; ++i) d += p.rot[i] * last.rot[i];
            if (d < 0) { for (double& v : p.rot) v = -v; d = -d; }                    // same hemisphere as the last one
            const double moved = std::abs(p.pos[0] - last.pos[0]) + std::abs(p.pos[1] - last.pos[1]) + std::abs(p.pos[2] - last.pos[2]);
            const bool still = d > 0.999999995 && moved < 1e-6;
            const bool lastStill = last.vel[0] == 0 && last.vel[1] == 0 && last.vel[2] == 0 && last.angVel[0] == 0 && last.angVel[1] == 0 && last.angVel[2] == 0;
            if (still && lastStill && p.stampNs > last.stampNs && p.stampNs - last.stampNs < 500000000ull) goto check;   // nothing new
            const double dt = p.stampNs > last.stampNs ? (p.stampNs - last.stampNs) * 1e-9 : 0;
            if (!still && dt > 0.002 && dt < 0.1) {
                // From one shown frame to the next: exactly how the world moved per second (no smoothing: that lags).
                double v[3];
                for (int i = 0; i < 3; ++i) v[i] = (p.pos[i] - last.pos[i]) / dt;
                // angular velocity, raw space: q * q_last^-1
                const double* q = p.rot; const double b[4] = {last.rot[0], -last.rot[1], -last.rot[2], -last.rot[3]};
                const double r[4] = {q[0]*b[0] - q[1]*b[1] - q[2]*b[2] - q[3]*b[3], q[0]*b[1] + q[1]*b[0] + q[2]*b[3] - q[3]*b[2],
                                     q[0]*b[2] - q[1]*b[3] + q[2]*b[0] + q[3]*b[1], q[0]*b[3] + q[1]*b[2] - q[2]*b[1] + q[3]*b[0]};
                const double ang = 2 * std::acos(std::min(1.0, std::abs(r[0])));
                const double sn = std::sqrt(r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
                const double speed = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                if (ang < 0.15 && speed < 20) {                 // a snap turn, a teleport, a seat: a jump, not motion
                    for (int i = 0; i < 3; ++i) p.vel[i] = v[i];
                    if (sn > 1e-9) for (int i = 0; i < 3; ++i) p.angVel[i] = (r[0] < 0 ? -1 : 1) * r[i + 1] / sn * ang / dt;
                }
            }
        }
        anchorlink::write(shm, p);
        last = p; have = true;
    check:
        const auto now = std::chrono::steady_clock::now();
        // The anchor's device: looked for 4 devices a frame (each a call to SteamVR), a pass every 2 s until found.
        if (device == vr::k_unTrackedDeviceIndexInvalid && now >= nextFind) {
            for (int n = 0; n < 4 && device == vr::k_unTrackedDeviceIndexInvalid; ++n) {
                const uint32_t i = 1 + findAt;
                findAt = (findAt + 1) % (vr::k_unMaxTrackedDeviceCount - 1);
                if (findAt == 0) nextFind = now + std::chrono::seconds(2);
                char serial[64] = {};
                vr::VRSystem()->GetStringTrackedDeviceProperty(i, vr::Prop_SerialNumber_String, serial, sizeof serial);
                if (std::strcmp(serial, "framehome_anchor") == 0) { device = i; std::fprintf(stderr, "frame-home: world anchor is device %u\n", i); }
            }
        }
        if (device != vr::k_unTrackedDeviceIndexInvalid && now >= nextCheck) {
            nextCheck = now + std::chrono::seconds(5);
            vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
            vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, poses, vr::k_unMaxTrackedDeviceCount);
            if (!poses[device].bDeviceIsConnected) {   // (the driver restarted: found again, maybe at another index)
                std::fprintf(stderr, "frame-home: world anchor device %u went away: looking for it again\n", device);
                device = vr::k_unTrackedDeviceIndexInvalid;
                findAt = 0;
                return;
            }
            const Mat4 seen = fromHmd34(poses[device].mDeviceToAbsoluteTracking);
            float err = 0; for (int i = 12; i < 15; ++i) err += std::abs(seen.m[i] - standingFromWorld.m[i]);
            if (!poses[device].bPoseIsValid || err > 0.01f) std::fprintf(stderr, "frame-home: world anchor valid=%d off by %.3f m (seen %.2f %.2f %.2f, want %.2f %.2f %.2f)\n",
                         poses[device].bPoseIsValid, err, seen.m[12], seen.m[13], seen.m[14], standingFromWorld.m[12], standingFromWorld.m[13], standingFromWorld.m[14]);
        }
    }
};
#else
struct WorldAnchor { void publish(const Mat4&, uint64_t) {} };
#endif

// Eye view from a world pose (camera-to-world).
EyeView eyeFromPose(const Mat4& cameraToWorld, const Mat4& proj) {
    EyeView e;
    e.proj = proj;
    e.view = rigidInverse(cameraToWorld);
    for (int k = 0; k < 3; ++k) e.position[k] = cameraToWorld.m[12 + k];
    return e;
}

std::vector<std::string> split(const char* s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    std::string w;
    while (in >> w) out.push_back(w);
    return out;
}

namespace fs = std::filesystem;

// SteamVR's home-app slot: the app it keeps running as the world whenever no game is open.
constexpr const char* kHomeAppKey = "openvr.tool.steamvr_environments";

fs::path rootDir() { return homeos::root(); }   // (home_platform.h: ~/frame-home, or a PC's)

std::string readText(const fs::path& p) {
    std::ifstream f(p);
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

// The home environment mode shows: ~/frame-home/current lists its APKs in envs/, one per line (footprint,
// then vista); else the first home there.
std::vector<std::string> currentHome() {
    const fs::path envs = homeos::envs();
    std::vector<std::string> home;
    std::istringstream lines(readText(rootDir() / "current"));
    std::string name;
    std::error_code ec;
    while (std::getline(lines, name))
        if (!name.empty() && fs::exists(envs / name, ec)) home.push_back((envs / name).string());
    if (!home.empty()) return home;
    if (fs::file_size(rootDir() / "current", ec) == 0 && !ec) return {};
    std::vector<std::string> all;
    for (const auto& e : fs::directory_iterator(envs, ec))
        if (e.path().extension() == ".apk" || e.path().extension() == ".fenv") all.push_back(e.path().string());
    std::sort(all.begin(), all.end());
    if (!all.empty()) home.push_back(all.front());
    return home;
}

// Modification stamp of a file ("-" when missing); polled to notice new homes and new edits.
std::string stamp(const std::string& p) {
    std::error_code ec;
    auto t = fs::last_write_time(p, ec);
    return ec ? std::string("-") : std::to_string(static_cast<long long>(t.time_since_epoch().count()));
}

// Every mesh back to the transform and visibility the home shipped with.
void resetMeshes(HslRenderer& r, const HslScene& scene) {
    for (size_t i = 0; i < r.meshCount(); ++i) {
        const MeshData& md = scene.meshes[r.meshSceneIndex(i)];
        float w[16];
        if (md.hasWorldMatrix) std::memcpy(w, md.worldMatrix, 64);
        else trsToMat4(md.transform, w);
        r.setMeshWorld(i, w);
        r.setMeshVisible(i, true);
    }
}

// Frame Studio's edits for a home: "<home>.edits.json" next to it wins; a .fenv carries its own (used when there are
// none beside it). path: the file read.
bool homeEditsFor(const HslScene& scene, const std::string& apk, HomeEdits& edits, std::string& path) {
    if (loadHomeEdits(editsPathFor(apk), edits)) { path = editsPathFor(apk); return true; }
    if (!scene.fenvEdits.empty() && loadHomeEdits(scene.fenvEdits, edits)) { path = scene.fenvEdits; return true; }
    edits = HomeEdits();
    path.clear();
    return false;
}

// The home's time of day (Studio's Time of Day and objects' hours), by the headset's clock: kept from its edits by
// applyEdits, applied by the main loop once a second (DayLook::apply). Pictures (thumbnails) are made without it.
struct DayLook {
    std::vector<TimeKey> keys;
    struct Timed { size_t mesh; int from, to; bool deleted; int shown = -1; };
    std::vector<Timed> timed;
    void clear() { keys.clear(); timed.clear(); }
    // The minute of the day now (local time), with its seconds.
    static float minuteNow() {
        const std::time_t t = std::time(nullptr);
        std::tm lt{};
#ifdef _WIN32
        localtime_s(&lt, &t);
#else
        localtime_r(&t, &lt);
#endif
        return static_cast<float>(lt.tm_hour * 60 + lt.tm_min) + static_cast<float>(lt.tm_sec) / 60.0f;
    }
    void apply(HslRenderer& r, float minute) {
        float tint[4];
        timeOfDayAt(keys, minute, tint);
        r.setScreenTint(tint);
        for (Timed& t : timed) {
            const int show = !t.deleted && shownAtMinute(t.from, t.to, minute) ? 1 : 0;
            if (show != t.shown && t.mesh < r.meshCount()) { r.setMeshVisible(t.mesh, show != 0); t.shown = show; }
        }
    }
};
DayLook g_dayLook;
// The home's grab-able objects (Studio's Physics > Grab): renderer mesh and its edit, kept by applyEdits.
std::vector<std::pair<size_t, ObjectEdit>> g_grabList;
// The home's app spots (Studio's App Spots), kept by applyEdits: SteamVR's dashboard places windows on them.
std::vector<appspots::Spot> g_appSpots;

// Applies Frame Studio's "<home>.edits.json" (moved / deleted objects), when the home has one.
void applyEdits(HslRenderer& r, HslScene& scene, const std::string& apk) {
    HomeEdits edits;
    std::string path;
    g_dayLook.clear();
    g_grabList.clear();
    g_appSpots.clear();
    if (!homeEditsFor(scene, apk, edits, path)) return;
    g_dayLook.keys = edits.timeOfDay;
    g_appSpots = appspots::fromEdits(edits.appSpots);
    size_t applied = 0;
    for (const ObjectEdit& e : edits.objects) {
        if (e.index < 0 || static_cast<size_t>(e.index) >= scene.meshes.size() || scene.meshes[e.index].name != e.name) continue;
        for (size_t i = 0; i < r.meshCount(); ++i) {
            if (r.meshSceneIndex(i) != e.index) continue;
            r.setMeshWorld(i, e.world);
            r.setMeshVisible(i, !e.deleted);
            if (e.hasHours()) g_dayLook.timed.push_back({i, e.showFrom, e.showTo, e.deleted});
            if (e.grab && !e.deleted) g_grabList.push_back({i, e});
            ++applied;
        }
        if (e.hasVideo) {   // a video screen's sound, as set in Studio
            MeshData& md = scene.meshes[e.index];
            md.videoNear = e.video[0]; md.videoFar = e.video[1]; md.videoVolume = e.video[2];
        }
    }
    LOG("applied %zu of %zu object edits (%zu by the hour, %zu time-of-day points)", applied, edits.objects.size(), g_dayLook.timed.size(), g_dayLook.keys.size());
}

// ── Sound: the home's own ambience and a background sound added in Frame Studio ──────────────────
// Decoded off the frame loop (a minute of Opus or MP3 is tens of milliseconds); the loop only starts the players.

struct LoopSound {
    std::vector<short> pcm;
    int chs = 0, sr = 0;
    bool any() const { return chs > 0 && !pcm.empty(); }
};

struct HomeSounds {
    LoopSound home, added;              // home: decoded only when it plays (homeVolume > 0)
    HomeSound settings;
    std::string addedPath;              // the added sound's file ("" none)
};

// homeAmbience: the home's own bed (HslScene::ambientOgg), copied by the caller when this runs beside the frame loop.
HomeSounds loadSounds(const std::vector<u8>& homeAmbience, const HomeEdits& edits, const std::string& editsPath) {
    HomeSounds hs;
    hs.settings = edits.sound;
    auto decode = [](const std::vector<u8>& bytes, LoopSound& out, const char* what) {
        const char* fmt = "sound";
        if (bytes.empty()) return;
        if (!AudioPlayer::decode(bytes.data(), bytes.size(), out.pcm, out.chs, out.sr, &fmt)) { LOG("%s: %s doesn't decode", what, fmt); out = LoopSound(); }
    };
    if (hs.settings.homeVolume > 0) decode(homeAmbience, hs.home, "the home's ambience");
    hs.addedPath = soundPathFor(editsPath, hs.settings);
    if (!hs.addedPath.empty()) {
        std::ifstream f(hs.addedPath, std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (bytes.empty()) LOG("background sound %s: missing", hs.addedPath.c_str());
        decode(bytes, hs.added, "the background sound");
    }
    return hs;
}

// The audio calls that block (opening the output, closing it, starting and stopping it) run here, in the order they
// were asked for, never on the frame loop: opening PipeWire's output and copying a long loop in (Abstraction's is
// 160 s) held a frame for tens of milliseconds just as a home faded in. Volumes are set straight (they're atomic).
struct AudioWorker {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::function<void()>> q;
    bool quit = false;
    std::thread t;
    AudioWorker() {
        t = std::thread([this] {
            for (;;) {
                std::function<void()> f;
                {
                    std::unique_lock<std::mutex> l(m);
                    cv.wait(l, [&] { return quit || !q.empty(); });
                    if (q.empty()) return;                 // (quit, and everything asked for done)
                    f = std::move(q.front());
                    q.pop_front();
                }
                f();
            }
        });
    }
    void post(std::function<void()> f) {
        { std::lock_guard<std::mutex> l(m); q.push_back(std::move(f)); }
        cv.notify_one();
    }
    void finish() {
        { std::lock_guard<std::mutex> l(m); quit = true; }
        cv.notify_one();
        if (t.joinable()) t.join();
    }
    ~AudioWorker() { finish(); }
};

void playSounds(AudioPlayer& home, AudioPlayer& added, const HomeSounds& hs) {
    home.stop();
    added.stop();
    if (hs.home.any()) {
        home.gain = hs.settings.homeVolume * g_volume * g_gameDim.load();
        home.startPCM(hs.home.pcm.data(), hs.home.pcm.size() / hs.home.chs, hs.home.chs, hs.home.sr);
    }
    if (hs.added.any()) {
        added.gain = hs.settings.volume * g_volume * g_gameDim.load();
        added.startPCM(hs.added.pcm.data(), hs.added.pcm.size() / hs.added.chs, hs.added.chs, hs.added.sr, false);   // as it was made
        LOG("background sound %s at %.0f%% (the home's own at %.0f%%)", hs.addedPath.c_str(), hs.settings.volume * 100, hs.settings.homeVolume * 100);
    }
}

// ── Frame timing ────────────────────────────────────────────────────────────────────────────────

// Running min / avg / max / percentile over a window of samples (ms).
struct Window {
    std::vector<double> v;
    void add(double x) { v.push_back(x); }
    size_t n() const { return v.size(); }
    double avg() const { double s = 0; for (double x : v) s += x; return v.empty() ? 0 : s / v.size(); }
    double max() const { return v.empty() ? 0 : *std::max_element(v.begin(), v.end()); }
    double pct(double p) const {
        if (v.empty()) return 0;
        std::vector<double> s = v;
        const size_t k = std::min(s.size() - 1, static_cast<size_t>(p * s.size()));
        std::nth_element(s.begin(), s.begin() + k, s.end());
        return s[k];
    }
    double stddev() const {
        if (v.size() < 2) return 0;
        const double a = avg();
        double s = 0;
        for (double x : v) s += (x - a) * (x - a);
        return std::sqrt(s / (v.size() - 1));
    }
    void clear() { v.clear(); }
};

// FH_PROFILE=1: one line a second of where each frame's time went (CPU phases, GPU, publish cadence).
struct FrameProfile {
    bool on = std::getenv("FH_PROFILE") != nullptr;
    Window pre, cpu, wait, gpu, gpuCopy, loop, anim, dyn, upload, record, publishGap, lead, sleep;
    uint32_t frames = 0, uploads = 0, late = 0, dynRebuilt = 0, dynMeshes = 0, draws = 0, binds = 0;
    uint64_t lastPublish = 0;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    void frame(const HslRenderer& r, double loopMs, double animMs, double gpuMs, bool gpuNew) {
        if (!on) return;
        const HslRenderer::FrameStats& s = r.lastStats();
        ++frames;
        cpu.add(s.totalMs);
        wait.add(s.waitMs);
        loop.add(loopMs);
        anim.add(animMs + s.animMs);
        dyn.add(s.dynamicMs);
        upload.add(s.uploadMs);
        record.add(s.recordMs);
        uploads += s.uploads;
        dynRebuilt += s.dynamicRebuilt;
        dynMeshes = s.dynamicMeshes;
        draws = s.draws;
        binds = s.pipelineBinds;
        if (gpuNew) { gpu.add(gpuMs); gpuCopy.add(r.lastGpuCopyMs()); }
    }
    void published(uint64_t ns, double leadMs, bool wasLate) {
        if (!on) return;
        if (lastPublish) publishGap.add((ns - lastPublish) / 1e6);
        lastPublish = ns;
        lead.add(leadMs);
        late += wasLate ? 1 : 0;
    }
    void report(const char* tag) {
        if (!on) return;
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - since).count();
        if (secs < 1.0) return;
        std::fprintf(stderr,
                     "[profile] %s %.0f fps | loop %.2f/%.2f | pre %.2f/%.2f | render %.2f/%.2f (wait %.2f/%.2f, anim %.2f/%.2f, dyn %.2f [%u of %u rebuilt], "
                     "uploads %u %.2f/%.2f, record %.2f/%.2f, %u draws %u pipelines) | gpu %.2f/%.2f/%.2f (copy %.2f) | publish gap %.2f/%.2f sd %.2f, lead %.2f/%.2f, "
                     "late %u (avg/max, gpu avg/p95/max, ms)\n",
                     tag, frames / secs, loop.avg(), loop.max(), pre.avg(), pre.max(), cpu.avg(), cpu.max(), wait.avg(), wait.max(), anim.avg(), anim.max(), dyn.avg(),
                     dynRebuilt, dynMeshes * frames, uploads, upload.avg(), upload.max(), record.avg(), record.max(), draws, binds, gpu.avg(),
                     gpu.pct(0.95), gpu.max(), gpuCopy.avg(), publishGap.avg(), publishGap.max(), publishGap.stddev(), lead.avg(), lead.max(), late);
        for (Window* w : {&pre, &cpu, &wait, &gpu, &gpuCopy, &loop, &anim, &dyn, &upload, &record, &publishGap, &lead, &sleep}) w->clear();
        frames = uploads = late = dynRebuilt = 0;
        since = now;
    }
};

// System mode pacing: one frame for every frame the compositor draws, finished just before it samples ours.
// The layer stamps sampledNs whenever it draws the home; that moment's offset from vsync (the phase) is tracked, and
// each frame starts `lead` (how long a frame takes to make, plus a margin) before the next sample.
struct SystemPacer {
    double period = 1.0 / 90;                  // s
    double phaseNs = -1;                       // compositor sample time after vsync (-1: not seen yet)
    uint64_t lastSampleSeen = 0, lastTarget = 0;
    std::vector<double> leads;                 // recent frame make times (ms): start-to-publish
    size_t leadAt = 0;
    uint64_t vsyncNs = 0;                      // a recent vsync
    static constexpr size_t kLeads = 240;      // two seconds at 120 Hz
    double pct = 0.98, marginMs = 1.0;
    int stride = 1;                            // compositor samples per frame: 2 at half rate (every other one)
    // The lead to start with: a high percentile of recent make times + margin. More than a refresh (a frame that
    // can't be made in one) aims two samples ahead: frames overlap (render() waits for the one before) and every
    // compositor frame still gets a new one, a refresh later.
    double leadMs() const {
        if (leads.empty()) return 6.0;
        std::vector<double> s = leads;
        const size_t k = std::min(s.size() - 1, static_cast<size_t>(s.size() * pct));
        std::nth_element(s.begin(), s.begin() + k, s.end());
        return std::clamp(s[k] + marginMs, 2.0, period * 1000.0 * 1.9);
    }
    void addLead(double ms) { if (leads.size() < kLeads) leads.push_back(ms); else leads[leadAt++ % kLeads] = ms; }
    // Learns the compositor's phase from the layer's stamps.
    void observe(uint64_t sampledNs) {
        if (!vsyncNs || !sampledNs || sampledNs == lastSampleSeen) return;
        lastSampleSeen = sampledNs;
        const double p = period * 1e9;
        double ph = std::fmod(static_cast<double>(static_cast<int64_t>(sampledNs - vsyncNs)), p);
        if (ph < 0) ph += p;
        if (phaseNs < 0) { phaseNs = ph; return; }
        double d = ph - phaseNs;                // unwrapped toward the estimate
        if (d > p / 2) d -= p;
        if (d < -p / 2) d += p;
        // Late stamps (the last of a frame's draws) only ever add: follow quickly down, slowly up.
        phaseNs += d < 0 ? d * 0.5 : d * 0.05;
        phaseNs = std::fmod(phaseNs + p, p);
    }
    // When to start the next frame, the compositor sample it aims at, and how far ahead (s) to predict the pose.
    void plan(uint64_t now, float vsyncToPhotons, uint64_t& start, uint64_t& target, float& predict) {
        const double p = period * 1e9, lead = leadMs() * 1e6;
        if (phaseNs < 0 || !vsyncNs) {         // nothing seen yet: once a refresh, aimed two refreshes ahead
            start = std::max(now, lastTarget + static_cast<uint64_t>(p * stride));
            target = start + static_cast<uint64_t>(p);
            lastTarget = start;
            predict = static_cast<float>(2 * period) + vsyncToPhotons;
            return;
        }
        // The first sample far enough ahead to make a frame for, and never the same one twice (at half rate, never the
        // one straight after the last either: every other sample, locked to the display like full rate).
        double t = static_cast<double>(vsyncNs) + phaseNs;
        // (whole periods at once: a vsync seen long ago, after the display slept, is many thousands of them back)
        if (t < static_cast<double>(now) + lead) t += std::ceil((static_cast<double>(now) + lead - t) / p) * p;
        if (t < static_cast<double>(now) + lead) t += p;
        while (lastTarget && t < static_cast<double>(lastTarget) + p * (stride - 0.5)) t += p;
        target = static_cast<uint64_t>(t);
        start = target - static_cast<uint64_t>(lead);
        lastTarget = target;
        // Its compositor frame scans out at the vsync after the sample; light leaves the display vsyncToPhotons later.
        predict = static_cast<float>((target - std::min(start, target)) / 1e9 + (p - phaseNs) / 1e9) + vsyncToPhotons;
    }
};

// Freed memory back to the system (glibc keeps what's freed for reuse: a home parsed on a worker thread, then
// dropped for the next one, stayed counted against the headset's RAM switch after switch).
static void giveBackMemory() {
#if defined(__linux__) && defined(__GLIBC__)
    malloc_trim(0);
#endif
}

// System mode on Linux: the threads that make and send out the home's frames run ahead of a game's (a game in a window,
// often an x86 one translated on the headset's CPU, takes every core it can; a frame of the home's then waits for a
// core and comes late: the world stutters). RealtimeKit (rtkit) gives the thread a real-time slot; where it won't,
// the highest normal priority. Children (apps the home starts) don't inherit either.
static void boostThread(const char* what) {
#if defined(__linux__)
    static bool rttimeSet = false;
    if (!rttimeSet) {   // rtkit's condition for real-time: a CPU time limit on it (a runaway thread gets SIGXCPU)
        struct rlimit rl{100000, 200000};
        ::setrlimit(RLIMIT_RTTIME, &rl);
        // A real-time thread that works 0.1 s without a break (a big home loading on the render thread) gets
        // SIGXCPU, which would end the program: it goes back to normal priority instead, and carries on.
        struct sigaction sa{};
        sa.sa_handler = [](int) {
            struct sched_param sp{};
            ::sched_setscheduler(0, SCHED_OTHER, &sp);   // (0: the thread that ran over; async-signal-safe)
            static const char msg[] = "[frame-home] a real-time thread ran 0.1 s without a break: normal priority now\n";
            (void)!::write(2, msg, sizeof msg - 1);
        };
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        ::sigaction(SIGXCPU, &sa, nullptr);
        rttimeSet = true;
    }
    const std::string pid = std::to_string(::getpid()), tid = std::to_string(static_cast<long>(::syscall(SYS_gettid)));
    auto call = [&](const char* method, const char* sig, const char* level) {
        const pid_t child = ::fork();
        if (child == 0) {
            const int null = ::open("/dev/null", O_WRONLY);
            if (null >= 0) { ::dup2(null, 1); ::dup2(null, 2); }
            ::execl("/usr/bin/busctl", "busctl", "--system", "call", "--", "org.freedesktop.RealtimeKit1",
                    "/org/freedesktop/RealtimeKit1", "org.freedesktop.RealtimeKit1", method, sig, pid.c_str(), tid.c_str(), level,
                    static_cast<char*>(nullptr));
            ::_exit(127);
        }
        int status = 0;
        return child > 0 && ::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    };
    if (call("MakeThreadRealtimeWithPID", "ttu", "8")) LOG("%s thread: real-time priority", what);
    else if (call("MakeThreadHighPriorityWithPID", "tti", "-15")) LOG("%s thread: high priority", what);
    else LOG("%s thread: normal priority (rtkit refused)", what);
#else
    (void)what;
#endif
}

// System mode: publishes each frame to the compositor layer the moment the GPU has finished it, from a thread of its
// own, so the next frame's CPU work overlaps this one's GPU work and no frame waits a refresh to go out.
struct Publisher {
    struct Job { uint64_t serial; int slot; float vp[2][16]; float eye[2][3]; uint64_t startNs, target; envshare::Motion motion; };
    struct Done { uint64_t ns; double leadMs; bool late; };
    HslRenderer* r = nullptr;
    EnvExport* env = nullptr;
    std::thread th;
    std::mutex m;
    std::condition_variable cv, idle;
    std::deque<Job> jobs;
    std::vector<Done> done;
    bool stop = false, working = false;
    void start(HslRenderer& rr, EnvExport& e) {
        r = &rr;
        env = &e;
        th = std::thread([this] {
            boostThread("frame publishing");
            std::unique_lock<std::mutex> l(m);
            for (;;) {
                cv.wait(l, [&] { return stop || !jobs.empty(); });
                if (jobs.empty()) return;            // stopping, nothing left
                const Job j = jobs.front();
                working = true;
                l.unlock();
                // A GPU that never finishes it (the device lost): after 3 s the frame is let go, so drain() and
                // the main loop (which notices the lost device and restarts) aren't held up forever.
                bool finished = false;
                for (int tries = 0; !finished && tries < 30; ++tries) {
                    finished = r->waitFrameSerial(j.serial, 100000000ull);
                    std::lock_guard<std::mutex> g(m);
                    if (stop) break;
                }
                if (finished) env->publish(j.slot, j.vp, j.eye, j.motion);
                else LOG("publisher: frame %llu never finished on the GPU: not shown", static_cast<unsigned long long>(j.serial));
                const uint64_t now = envshare::nowNs();
                l.lock();
                jobs.pop_front();
                working = false;
                done.push_back({now, (now - j.startNs) / 1e6, j.target && now > j.target});
                if (jobs.empty()) idle.notify_all();
            }
        });
    }
    void push(const Job& j) { { std::lock_guard<std::mutex> l(m); jobs.push_back(j); } cv.notify_one(); }
    // Every queued frame out (before the images change: a resize, or shutting down).
    void drain() { std::unique_lock<std::mutex> l(m); idle.wait(l, [&] { return jobs.empty() && !working; }); }
    std::vector<Done> take() { std::lock_guard<std::mutex> l(m); std::vector<Done> d; d.swap(done); return d; }
    void finish() {
        if (!th.joinable()) return;
        { std::lock_guard<std::mutex> l(m); stop = true; }
        cv.notify_all();
        th.join();
    }
};

void sleepUntilNs(uint64_t t) {
    if (t <= envshare::nowNs()) return;
#ifdef _WIN32
    // (nowNs is steady_clock here: a high-resolution timer to within half a millisecond of it, then a short spin)
    static const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const uint64_t now = envshare::nowNs();
    if (timer && t > now + 600000) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>((t - now - 500000) / 100);   // relative, in 100 ns
        if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) WaitForSingleObject(timer, INFINITE);
    }
    while (envshare::nowNs() < t) std::this_thread::yield();
#else
    timespec ts;
    ts.tv_sec = static_cast<time_t>(t / 1000000000ull);
    ts.tv_nsec = static_cast<long>(t % 1000000000ull);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
#endif
}

// ── Headless snapshot (no SteamVR) ──────────────────────────────────────────────────────────────

// Where Frame Home starts you: the first spawn, eyes 1.6 m over its floor, facing its way (cam: x, y, z, yaw; the
// pitch is left as given).
void spawnView(const HslScene& scene, float cam[5]) {
    Locomotion loco;
    loco.setWorld(walkWorld(scene));
    float rig[16];
    loco.rig(rig);
    cam[0] = rig[12]; cam[1] = rig[13] + 1.6f; cam[2] = rig[14];
    cam[3] = std::atan2(rig[8], rig[0]) * 180.0f / 3.14159265f;
    LOG("spawn view: (%.2f %.2f %.2f) yaw %.0f", cam[0], cam[1], cam[2], cam[3]);
}

int runSnapshot(const std::string& out, const std::vector<std::string>& apks, const float camIn[5], uint32_t size, bool fromSpawn) {
    HslScene scene;
    std::string err;
    if (!loadHslScene(apks, scene, err)) { LOG("%s", err.c_str()); return 1; }
    float cam[5] = {camIn[0], camIn[1], camIn[2], camIn[3], camIn[4]};
    if (fromSpawn) spawnView(scene, cam);
    HslRenderer r;
    // FH_FOVEATE=level (1-3) and FH_GAZE=x,y (0..1 of the image): render foveated, looking there (tests foveation).
    if (const char* fv = std::getenv("FH_FOVEATE")) r.foveation = std::atoi(fv) > 0;
    r.exportDirect = std::getenv("FH_DIRECT") != nullptr;   // foveation as system mode does it (the map moved, no offsets)
    // FH_SNAP_MSAA=n, FH_SNAP_ANISO=n, FH_SNAP_TEXDETAIL=0..2, FH_SNAP_SAMPLESHADE=0/1: quality settings (A/B pictures)
    if (const char* v = std::getenv("FH_SNAP_MSAA")) r.msaa = std::atoi(v);
    if (const char* v = std::getenv("FH_SNAP_ANISO")) r.anisotropy = static_cast<float>(std::atof(v));
    if (const char* v = std::getenv("FH_SNAP_TEXDETAIL")) { const int d = std::atoi(v); r.lodBias = d == 2 ? -1.0f : d == 1 ? -0.5f : 0.0f; }
    if (const char* v = std::getenv("FH_SNAP_SAMPLESHADE")) r.sampleShading = std::atoi(v) != 0;
    if (!r.init(size, size)) return 1;
    if (const char* fv = std::getenv("FH_FOVEATE")) r.setFoveationLevel(std::atoi(fv));
    if (const char* gz = std::getenv("FH_GAZE")) {
        float gx = 0.5f, gy = 0.5f;
        std::sscanf(gz, "%f,%f", &gx, &gy);
        for (uint32_t e = 0; e < 2; ++e) r.setFoveationCenter(e, gx * size, gy * size);
    }
    // FH_ANIM_T=seconds: a Clay / glTF home's animation at that time, through the per-frame vertex path (tests it).
    const char* animT = std::getenv("FH_ANIM_T");
    if (animT) r.setDynamicMeshes(scene.animatedMeshes);
    if (!r.load(scene)) { LOG("nothing renderable"); return 1; }
    if (animT && scene.animate) scene.animate(static_cast<float>(std::atof(animT)), scene.meshes);
    // FH_FRAMES=N: render N frames while textures stream in (the interactive path), instead of waiting for all.
    const int streamFrames = std::getenv("FH_FRAMES") ? std::atoi(std::getenv("FH_FRAMES")) : 0;
    if (!streamFrames) r.finishStreaming();
    applyEdits(r, scene, apks.front());

    const float yaw = cam[3] * 3.14159265f / 180.0f, pitch = cam[4] * 3.14159265f / 180.0f;
    // camera-to-world: yaw about +Y, then pitch about +X; looks down -Z at yaw = pitch = 0.
    const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
    Mat4 pose = {};
    pose.m[0] = cy;            pose.m[1] = 0;   pose.m[2] = -sy;
    pose.m[4] = sy * sp;       pose.m[5] = cp;  pose.m[6] = cy * sp;
    pose.m[8] = sy * cp;       pose.m[9] = -sp; pose.m[10] = cy * cp;
    pose.m[12] = cam[0]; pose.m[13] = cam[1]; pose.m[14] = cam[2]; pose.m[15] = 1;
    const Mat4 proj = projection(-1, 1, -1, 1);                         // 90 degree square eye
    // FH_SNAP_IPD=metres: the two eyes that far apart along the camera's right (stereo checks; default 0: one view);
    // FH_SNAP_EYE=1: the picture is the right eye's
    const float ipd = std::getenv("FH_SNAP_IPD") ? static_cast<float>(std::atof(std::getenv("FH_SNAP_IPD"))) : 0.0f;
    Mat4 eyePose[2] = {pose, pose};
    for (int e = 0; e < 2; ++e)
        for (int k = 0; k < 3; ++k) eyePose[e].m[12 + k] += pose.m[k] * ipd * (e == 0 ? -0.5f : 0.5f);
    EyeView eyes[2] = {eyeFromPose(eyePose[0], proj), eyeFromPose(eyePose[1], proj)};
    // FH_TEST_GUIDE=1: draw the locomotion guide as Frame Home would, from this camera: the right hand aims a
    // teleport arc through the home's real world (FH_GUIDE_AIM=pitch,yaw degrees off the view, default -25,0), the
    // left hand points (FH_GUIDE_LEFT=pitch,yaw; none by default), seats within reach show markers.
    // FH_GUIDE_T=seconds: the animation time (dashes, pulses).
    if (std::getenv("FH_TEST_GUIDE")) {
        Locomotion gl;
        gl.setWorld(walkWorld(scene));
        Mat4 rig;
        gl.rig(rig.m);
        const Mat4 headT = mul(rigidInverse(rig), pose);                // tracking space, so rig * head = the camera
        auto handAt = [&](const char* env, float defPitch, float side, float* m34) {
            float pd = defPitch, yd = 0;
            if (env && std::getenv(env)) std::sscanf(std::getenv(env), "%f,%f", &pd, &yd);
            else if (env) return false;
            const float pr = pd * 3.14159265f / 180, yr = yd * 3.14159265f / 180;
            // hand = head * translate(side, -0.35, -0.25) * Ry(yaw) * Rx(pitch)
            const float cyh = std::cos(yr), syh = std::sin(yr), cph = std::cos(pr), sph = std::sin(pr);
            const float L[9] = {cyh, 0, -syh, syh * sph, cph, cyh * sph, syh * cph, -sph, cyh * cph};   // columns
            const float off[3] = {side, -0.35f, -0.25f};
            for (int r3 = 0; r3 < 3; ++r3) {
                for (int c = 0; c < 3; ++c)
                    m34[r3 * 4 + c] = headT.m[r3] * L[c * 3] + headT.m[4 + r3] * L[c * 3 + 1] + headT.m[8 + r3] * L[c * 3 + 2];
                m34[r3 * 4 + 3] = headT.m[12 + r3] + headT.m[r3] * off[0] + headT.m[4 + r3] * off[1] + headT.m[8 + r3] * off[2];
            }
            return true;
        };
        float right[12], left[12];
        if (!handAt("FH_GUIDE_AIM", -25, 0.18f, right)) handAt(nullptr, -25, 0.18f, right);
        const bool hasLeft = handAt("FH_GUIDE_LEFT", 0, -0.18f, left);
        gl.testInput(0, 0, 0, 1, right);
        gl.testButtons(false, false, hasLeft ? left : nullptr);
        for (int i = 0; i < 20; ++i) gl.update(1.0f / 72, headT.m);
        std::vector<GuideVertex> verts;
        const float gt = std::getenv("FH_GUIDE_T") ? static_cast<float>(std::atof(std::getenv("FH_GUIDE_T"))) : 0.3f;
        buildGuide(gl.guide(), &pose.m[12], gt, verts);
        float tg[3];
        const bool ok = gl.testTarget(tg);
        LOG("guide: arc %zu points, %s at (%.2f %.2f %.2f)%s, %zu seat markers, pointer %d; %zu vertices", gl.guide().arc.size() / 3,
            ok ? "lands" : "invalid", tg[0], tg[1], tg[2], gl.testTargetSeat() >= 0 ? " (a seat)" : "", gl.guide().seats.size(),
            gl.guide().pointer ? 1 : 0, verts.size());
        for (const LocoGuide::Seat& st : gl.guide().seats) LOG("  seat marker at (%.2f %.2f %.2f)%s", st.pos[0], st.pos[1], st.pos[2], st.hot ? " (pointed at)" : "");
        r.setGuide(verts);
    }
    // FH_DEBUG_VIEW=1..4 (HslRenderer::DebugView), FH_DEBUG_HIDE=bits, FH_DEBUG_WORLD=1: the Debug page's views.
    if (const char* dv = std::getenv("FH_DEBUG_VIEW")) r.setDebugView(std::atoi(dv));
    if (const char* dh = std::getenv("FH_DEBUG_HIDE")) r.debugHide = static_cast<unsigned>(std::atoi(dh));
    if (std::getenv("FH_DEBUG_WORLD")) {
        Locomotion wl;
        wl.setWorld(walkWorld(scene));
        std::vector<GuideVertex> ov;
        debuggeom::build(wl.world(), wl.walkGrid(), ov);
        LOG("debug world overlay: %zu triangles", ov.size() / 3);
        r.setStaticGuide(ov);
    }
    if (r.debugView() == HslRenderer::kViewCost) {   // a few frames to time every draw
        for (int f = 0; f < 6; ++f) r.render(eyes, 0.0f);
        for (const auto& c : r.costliest(6))
            LOG("  %.3f ms  %s", c.first, c.second >= 0 && static_cast<size_t>(c.second) < scene.meshes.size() ? scene.meshes[c.second].name.c_str() : "?");
    }
    for (int f = 0; f < streamFrames; ++f) {
        const auto t0 = std::chrono::steady_clock::now();
        r.render(eyes, f / 72.0f);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (f % 30 == 0 || ms > 20) LOG("frame %d: %.1f ms, %zu textures still streaming", f, ms, r.texturesPending());
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    r.render(eyes, animT ? static_cast<float>(std::atof(animT)) : 0.0f);   // (HSL homes: their shader clock and rigs too)
    std::vector<u8> rgba;
    r.readback(std::getenv("FH_SNAP_EYE") && std::atoi(std::getenv("FH_SNAP_EYE")) == 1 ? 1 : 0, rgba);
    std::ofstream f(out, std::ios::binary);
    f << "P6\n" << size << " " << size << "\n255\n";
    for (size_t i = 0; i < rgba.size(); i += 4) f.write(reinterpret_cast<const char*>(&rgba[i]), 3);
    LOG("wrote %s", out.c_str());
    r.shutdown();
    return 0;
}

// ── Benchmark (no SteamVR) ──────────────────────────────────────────────────────────────────────
// frame-home --bench <footprint.apk> [vista.apk] [--seconds N] [--size WxH | N] [--hz N] [--unpaced]
// Renders both eyes the way system mode does (settings.json's MSAA, filtering and foveation; the export copy into a
// shared slot; the GPU waited for and the frame "published" at once) from a camera turning slowly at the spawn, paced
// to the display rate, and prints what frames cost. The live environment shares the GPU: the numbers include that.
// FH_BENCH_WALK=1: walking about instead (the left stick held forward through the real locomotion, steering slowly
// and turning away from whatever stops it, looking around as it goes), so the frames cover the whole home. The JSON's
// "worst" lists the views of the dearest GPU frames (x,y,z,yaw,pitch in degrees, ms), a few apart, for
// FH_BENCH_CAM=x,y,z,yaw,pitch: the bench held at one view (with FH_BENCH_COST=1, what each draw there costs).
// FH_BENCH_MOVES=1 (with FH_BENCH_WALK): every 8 s, after 4 s of walking, a snap turn, a teleport ahead (aimed with the
// real arc, landing at once) and a fast head turn (180 degrees in half a second): what a visitor does. The JSON's
// "moves" says, for each, how many frames ran late and the slowest; "spikes" the slowest frames (s, ms, move).
// Timing starts after a quarter second of untimed frames at the spawn (FH_BENCH_WARMUP=s), once the GPU's clock is up.
// FH_BENCH_TRACE=out.csv: every frame's times (CPU phases, GPU, uploads) and the GPU clock, one line each.
static long peakRamMB() { return homeos::peakRamMB(); }

// The CPU time this thread has used, ns: a bench frame's own work (what cpuAvg can't tell apart: it includes the
// wait for the GPU's last frame). 0 where there's no per-thread clock.
static uint64_t threadCpuNs() {
#ifdef _WIN32
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return 0;
    return ((static_cast<uint64_t>(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (static_cast<uint64_t>(u.dwHighDateTime) << 32 | u.dwLowDateTime)) * 100;
#else
    timespec ts;
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0 ? static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + ts.tv_nsec : 0;
#endif
}

int runBench(const std::vector<std::string>& apks, double seconds, uint32_t w, uint32_t h, float hz, bool unpaced) {
    const fs::path settingsPath = rootDir() / "settings.json";
    PerfSettings perf;
    if (!perf.fromJson(readText(settingsPath))) perf = PerfSettings();
    // The world's own settings over the headset's (FH_BENCH_NOWORLD=1: the headset's alone, as `fenv-tool tune` measures).
    const WorldSettings world = std::getenv("FH_BENCH_NOWORLD") ? WorldSettings() : worldSettingsFor(apks.front());
    float fovStrength = world.foveationStrength(perf);
    perf = world.apply(perf);
    if (!world.empty()) LOG("bench: the world's own settings: %s", world.describe().c_str());
    // FH_BENCH_MSAA=n, FH_BENCH_FOV=0..2, FH_BENCH_FOVLEVEL=1..3, FH_BENCH_FOVSTRENGTH=1..3 (in between too),
    // FH_BENCH_SCALE=x (resolution, of SteamVR's 100%): other settings than the headset's (A/B tests, tuning).
    if (const char* v = std::getenv("FH_BENCH_MSAA")) perf.msaa = std::atoi(v);
    if (const char* v = std::getenv("FH_BENCH_FOV")) perf.foveation = std::atoi(v);
    if (const char* v = std::getenv("FH_BENCH_FOVLEVEL")) { perf.foveationLevel = std::atoi(v); fovStrength = static_cast<float>(perf.foveationLevel); }
    if (const char* v = std::getenv("FH_BENCH_FOVSTRENGTH")) fovStrength = static_cast<float>(std::atof(v));
    if (const char* v = std::getenv("FH_BENCH_ANISO")) perf.anisotropy = std::atoi(v);
    if (const char* v = std::getenv("FH_BENCH_TEXDETAIL")) perf.textureDetail = std::atoi(v);
    if (const char* v = std::getenv("FH_BENCH_SAMPLESHADE")) perf.sampleShading = std::atoi(v);
    perf.clamp();
    if (!w || !h) {
        // SteamVR's 100% (the live instance's size over its scale, in stats.json; else the Frame's 2016) times the
        // resolution: FH_BENCH_SCALE's, the world's own, the live instance's, else settings.json's.
        const std::string st = readText(rootDir() / "stats.json");
        auto num = [&](const char* k) { const size_t p = st.find(k); return p == std::string::npos ? 0.0 : std::atof(st.c_str() + p + std::strlen(k)); };
        const double liveScale = num("\"scale\":");
        double baseW = num("\"width\":"), baseH = num("\"height\":");
        if (baseW > 0 && baseH > 0 && liveScale > 0) { baseW /= liveScale; baseH /= liveScale; }
        else { baseW = baseH = 2016; }
        double scale = liveScale > 0 ? liveScale : perf.autoResolution ? 1.0 : perf.resolution;
        if (world.resolution > 0) scale = world.resolution;
        if (const char* v = std::getenv("FH_BENCH_SCALE")) scale = std::atof(v);
        w = std::max(256u, static_cast<uint32_t>(std::lround(baseW * scale / 8.0)) * 8u);
        h = std::max(256u, static_cast<uint32_t>(std::lround(baseH * scale / 8.0)) * 8u);
    }
    const auto tl0 = std::chrono::steady_clock::now();
    HslScene scene;
    std::string err;
    if (!loadHslScene(apks, scene, err)) { LOG("%s", err.c_str()); return 1; }
    const auto tl1 = std::chrono::steady_clock::now();
    HslRenderer r;
    r.msaa = perf.msaa;
    r.anisotropy = static_cast<float>(perf.anisotropy);
    r.lodBias = perf.textureDetail == 2 ? -1.0f : perf.textureDetail == 1 ? -0.5f : 0.0f;
    r.sampleShading = perf.sampleShading != 0;
    r.foveation = perf.foveation > 0;
#ifdef _WIN32
    r.exportDirect = false;                           // (a PC: as the scene app draws; there's no system mode)
#else
    r.deviceExtensions = {"VK_KHR_external_memory", "VK_KHR_external_memory_fd"};
    r.exportDirect = !std::getenv("FH_BENCH_COPY");   // as system mode draws (FH_BENCH_COPY=1: copied in, the old way)
#endif
    // as the home does it (not with FH_BENCH_RELOAD: the same scene goes up again)
    r.releaseSources = !std::getenv("FH_KEEP_TEXTURE_COPIES") && !std::getenv("FH_BENCH_RELOAD");
    r.exportSubsampled = !std::getenv("FH_EXPORT_PLAIN");   // likewise (FH_EXPORT_PLAIN=1: our smoothing pass)
    r.pipelineCachePath = (fs::temp_directory_path() / "frame-home-bench-pipelines.bin").string();
    if (const char* pc = std::getenv("FH_BENCH_PIPELINES")) r.pipelineCachePath = pc;
    if (!r.init(w, h)) return 1;
    r.setFoveationStrength(fovStrength);
    r.setDynamicMeshes(scene.animatedMeshes);
    if (std::getenv("FH_BENCH_COST")) r.setDebugView(HslRenderer::kViewCost);
    if (const char* v = std::getenv("FH_BENCH_VIEW")) r.setDebugView(static_cast<HslRenderer::DebugView>(std::atoi(v)));   // A/B: a debug view's cheap shading
    if (const char* v = std::getenv("FH_BENCH_HIDE")) r.debugHide = static_cast<unsigned>(std::atoi(v));   // A/B: parts left out
    const auto tl2 = std::chrono::steady_clock::now();
    if (!r.load(scene)) { LOG("nothing renderable"); return 1; }
    if (std::getenv("FH_BENCH_SCENEMEM")) {   // FH_BENCH_SCENEMEM=1: what the scene holds in RAM, by kind (shared data once)
        std::set<const void*> seen;
        double geo = 0, rgba = 0, astc = 0, half = 0, other = 0;
        auto src = [&](const std::shared_ptr<const TexSource>& t) { if (t && seen.insert(t.get()).second) astc += t->astc.size(); };
        for (const MeshData& md : scene.meshes) {
            geo += md.positions.size() * 4.0 + md.uvs.size() * 4.0 + md.colors.size() + (md.uvs3.size() + md.uvs4.size()) * 4.0 + md.indices.size() * 4.0 +
                   md.boneIndices.size() + md.boneWeights.size();
            rgba += md.texRGBA.size() + md.normalRGBA.size() + md.ormRGBA.size() + md.emissiveRGBA.size() + md.lmRGBA.size() + md.cubeRGBA.size();
            astc += md.srcAstc.size() + md.astcRaw.size();
            other += md.vatRaw.size() + md.matParamsBlob.size();
            half += md.reflCubeHalf.size() * 2.0;
            if (md.lmHalf && seen.insert(md.lmHalf.get()).second) half += md.lmHalf->size() * 2.0;
            for (const auto& [k, h] : md.namedHdr) { if (h.half && seen.insert(h.half.get()).second) half += h.half->size() * 2.0; src(h.src); }
            src(md.lmSrc); src(md.lmLdrSrc); src(md.cubeSrc); src(md.texSrc); src(md.normalSrc); src(md.ormSrc); src(md.emissiveSrc); src(md.reflCubeSrc);
            for (const auto& [k, t] : md.namedTex) src(t);
        }
        LOG("bench: scene in RAM: geometry %.1f MB, RGBA %.1f MB, ASTC %.1f MB, half %.1f MB, other %.1f MB (%zu meshes)",
            geo / 1048576, rgba / 1048576, astc / 1048576, half / 1048576, other / 1048576, scene.meshes.size());
    }
    if (const char* v = std::getenv("FH_BENCH_RELOAD")) {   // FH_BENCH_RELOAD=n: unloaded and loaded n times first (switching homes)
        for (int i = 0, n = std::atoi(v); i < n; ++i) {
            r.requestAllTextures(); r.finishStreaming();
            r.unload();
            LOG("bench: unloaded (%.0f MB in use)", homeos::ramMB());
            if (!r.load(scene)) { LOG("nothing renderable after a reload"); return 1; }
        }
    }
    if (std::getenv("FH_BENCH_PRELOAD")) { r.requestAllTextures(); r.finishStreaming(); }   // every texture in before timing
    r.logMemory("bench: loaded");
    const auto tl3 = std::chrono::steady_clock::now();
    applyEdits(r, scene, apks.front());
    // FH_BENCH_HIDENAME=part,part: meshes whose name holds one left out (A/B: what one mesh costs); FH_BENCH_LIST=1
    // lists the see-through and cut-out meshes with their triangles and size.
    if (const char* hn = std::getenv("FH_BENCH_HIDENAME"))
        for (size_t i = 0; i < r.meshCount(); ++i)
            for (std::string rest = hn; !rest.empty();) {
                const size_t c = rest.find(',');
                const std::string part = rest.substr(0, c);
                const int si = r.meshSceneIndex(i);
                if (!part.empty() && si >= 0 && static_cast<size_t>(si) < scene.meshes.size() &&
                    scene.meshes[si].name.find(part) != std::string::npos) { r.setMeshVisible(i, false); break; }
                rest = c == std::string::npos ? std::string() : rest.substr(c + 1);
            }
    if (std::getenv("FH_BENCH_LIST"))
        for (size_t mi = 0; mi < r.meshCount(); ++mi) {
            const int si = r.meshSceneIndex(mi);
            if (si < 0 || static_cast<size_t>(si) >= scene.meshes.size()) continue;
            const MeshData& m = scene.meshes[si];
            if (!r.meshBlend(mi) && !m.alphaTest && !m.alphaToCoverage && !r.meshDynamic(mi)) continue;
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
            for (size_t i = 0; i + 2 < m.positions.size(); i += 3)
                for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], m.positions[i + k]); hi[k] = std::max(hi[k], m.positions[i + k]); }
            std::fprintf(stderr, "list: %-60s %s%s%s%s %7zu tris  %.1f x %.1f x %.1f  [%s]\n", m.name.c_str(), r.meshBlend(mi) == 1 ? "blend " : r.meshBlend(mi) == 2 ? "add " : "",
                         r.meshDynamic(mi) ? "anim " : "",
                         m.alphaToCoverage || m.alphaTest ? "cutout " : "", "", m.indices.size() / 3, hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], m.shaderPath.c_str());
        }
    std::vector<HslRenderer::ExportImage> exports;
    uint32_t memType = 0;
    uint8_t uuid[16];
    const bool exported = r.createExportImages(envshare::kSlots, exports, memType, uuid);
    LOG("bench: %ux%u per eye, %dx MSAA, %dx filtering, foveation %s (level %d), %s%.0f Hz, %zu animated meshes", r.width(), r.height(), perf.msaa,
        perf.anisotropy, r.foveationActive() ? "on" : "off", perf.foveationLevel, unpaced ? "unpaced, display " : "paced to ", hz, scene.animatedMeshes.size());
    LOG("bench: load %.2f s parse + %.2f s upload (%zu meshes)", std::chrono::duration<double>(tl1 - tl0).count(),
        std::chrono::duration<double>(tl3 - tl2).count(), r.meshCount());

    Locomotion loco;
    loco.setWorld(walkWorld(scene));
    float rig[16];
    loco.rig(rig);
    const float base[3] = {rig[12], rig[13] + 1.6f, rig[14]};
    const float yaw0 = std::atan2(rig[8], rig[0]);
    const Mat4 proj = projection(-1.12f, 1.12f, -1.12f, 1.12f);
    static const bool walk = std::getenv("FH_BENCH_WALK") != nullptr;
    static const bool moves = walk && std::getenv("FH_BENCH_MOVES") != nullptr;
    if (walk) loco.setOptions(1, moves ? 1 : 0, moves ? 0 : 1, 45, 1.4f);   // smooth walking (and turning, or snap turns and teleports)
    enum Move { kWalk, kSnap, kTeleport, kWhip, kMoves };
    static const char* const kMoveName[kMoves] = {"walk", "snap", "teleport", "whip"};
    struct MoveStat { uint32_t frames = 0, late = 0; double maxMs = 0; } moveStat[kMoves];
    struct Spike { float t; double ms; int move; };
    std::vector<Spike> spikes;
    int move = kWalk, teleports = 0;
    float whipYaw = 0;
    float walked = 0, lastPos[2] = {rig[12], rig[14]}, stuckFor = 0, lastT = 0;
    float fixedCam[5] = {0, 0, 0, 0, 0};
    const bool fixedView = std::getenv("FH_BENCH_CAM") &&
                           std::sscanf(std::getenv("FH_BENCH_CAM"), "%f,%f,%f,%f,%f", &fixedCam[0], &fixedCam[1], &fixedCam[2], &fixedCam[3], &fixedCam[4]) == 5;
    struct View { float gpuMs, v[5]; };
    std::vector<View> views;                   // every frame's view and the GPU time that came back with it
    FrameProfile prof;
    prof.on = true;
    Window make, cpu, gpu, gap, work;
    const double period = 1.0 / hz;
    uint32_t over = 0, hitches = 0, frames = 0, earlyFrames = 0;
    float animTime = 0;
    uint32_t slot = 0;
    // FH_BENCH_FRAMES=n: exactly n frames, each 1/120 s after the one before (the same pictures every run: with
    // FH_BENCH_SHOT=out.ppm, the last one is saved, so ways of making frames can be compared pixel for pixel).
    static const int fixedFrames = std::getenv("FH_BENCH_FRAMES") ? std::atoi(std::getenv("FH_BENCH_FRAMES")) : 0;
    // Warm-up, untimed: the spawn view drawn at the display rate for a moment first. An idle GPU sits at its lowest
    // clock (231-310 MHz on the Frame, of 903) until the governor's next look (every 50 ms) raises it, so a run's
    // first frames took 3-4x as long and showed as 10-20 ms "spikes" at t=0 in every build. A shown home never draws
    // those (it fades in). FH_BENCH_WARMUP=s (default 0.25; 0: none, the old way; never with FH_BENCH_FRAMES).
    const double warmup = fixedFrames > 0 ? 0.0 : std::getenv("FH_BENCH_WARMUP") ? std::atof(std::getenv("FH_BENCH_WARMUP")) : 0.25;
    if (warmup > 0) {
        Mat4 pose = {};
        pose.m[0] = std::cos(yaw0);  pose.m[2] = -std::sin(yaw0);
        pose.m[5] = 1;
        pose.m[8] = std::sin(yaw0);  pose.m[10] = std::cos(yaw0);
        pose.m[15] = 1;
        EyeView eyes[2];
        for (int e = 0; e < 2; ++e) {
            Mat4 p = pose;
            for (int k = 0; k < 3; ++k) p.m[12 + k] = base[k] + pose.m[k] * (e ? 0.032f : -0.032f);
            eyes[e] = eyeFromPose(p, proj);
        }
        const uint64_t w0 = envshare::nowNs();
        uint64_t wn = w0;
        while (envshare::nowNs() - w0 < static_cast<uint64_t>(warmup * 1e9) && !r.deviceLost()) {
            if (!unpaced) { sleepUntilNs(wn); wn += static_cast<uint64_t>(period * 1e9); }
            r.exportSlot = exported ? static_cast<int>(slot++ % static_cast<uint32_t>(envshare::kSlots)) : -1;
            // (the CPU's animation too: its first frames took 5-25 ms while the CPU clock came up)
            if (scene.animate && !scene.animatedMeshes.empty() && !std::getenv("FH_BENCH_NOANIM")) scene.animate(0, scene.meshes);
            r.render(eyes, 0);
        }
        r.waitFrame();
    }
    const uint64_t t0 = envshare::nowNs();
    uint64_t next = t0, lastDone = 0, gpuSeen = r.gpuResults();
    // Latency, as system mode has it: from the pose (the frame's start) to the frame finished on the GPU (when the
    // publisher hands it to the compositor), each frame's waited for on a thread of its own like Publisher does;
    // and from the submit to finished (the GPU's queue and its work). Printed as "bench latency:" on stderr.
    // (system mode reads the pose again inside render(): HslRenderer::latePose; here only the moment it would)
    struct LatJob { uint64_t serial, startNs, lateNs, submitNs; };
    std::mutex latM;
    std::condition_variable latCv;
    std::deque<LatJob> latJobs;
    bool latStop = false;
    Window latTotal, latLate, latGpu;
    uint64_t lateNs = 0;
    r.latePose = [&](EyeView*) { lateNs = envshare::nowNs(); return false; };
    std::thread latThread([&] {
        std::unique_lock<std::mutex> l(latM);
        for (;;) {
            latCv.wait(l, [&] { return latStop || !latJobs.empty(); });
            if (latJobs.empty()) return;
            const LatJob j = latJobs.front();
            latJobs.pop_front();
            l.unlock();
            const bool ok = r.waitFrameSerial(j.serial, 1000000000ull);
            const uint64_t doneNs = envshare::nowNs();
            l.lock();
            if (ok) {
                latTotal.add((doneNs - j.startNs) / 1e6);
                latLate.add((doneNs - (j.lateNs ? j.lateNs : j.startNs)) / 1e6);
                latGpu.add((doneNs - j.submitNs) / 1e6);
            }
        }
    });
    while (fixedFrames > 0 ? frames < static_cast<uint32_t>(fixedFrames) : envshare::nowNs() - t0 < static_cast<uint64_t>(seconds * 1e9)) {
        if (!unpaced) { sleepUntilNs(next); next += static_cast<uint64_t>(period * 1e9); if (next < envshare::nowNs()) next = envshare::nowNs(); }
        const uint64_t fs0 = envshare::nowNs(), cpu0 = threadCpuNs();
        const float t = fixedFrames > 0 ? frames / 120.0f : (fs0 - t0) / 1e9f;
        // Looking around at the spawn: a full turn every 16 s, nodding, swaying a little.
        const float yaw = yaw0 + t * 6.2831853f / 16.0f, pitch = 0.25f * std::sin(t * 0.9f);
        const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        Mat4 pose = {};
        pose.m[0] = cy;            pose.m[1] = 0;   pose.m[2] = -sy;
        pose.m[4] = sy * sp;       pose.m[5] = cp;  pose.m[6] = cy * sp;
        pose.m[8] = sy * cp;       pose.m[9] = -sp; pose.m[10] = cy * cp;
        pose.m[15] = 1;
        EyeView eyes[2];
        if (fixedView) {
            const float y = fixedCam[3] * 0.01745329f, pi = fixedCam[4] * 0.01745329f;
            const float c = std::cos(y), s = std::sin(y), cq = std::cos(pi), sq = std::sin(pi);
            pose = {};
            pose.m[0] = c;           pose.m[2] = -s;
            pose.m[4] = s * sq;      pose.m[5] = cq;  pose.m[6] = c * sq;
            pose.m[8] = s * cq;      pose.m[9] = -sq; pose.m[10] = c * cq;
            pose.m[12] = fixedCam[0]; pose.m[13] = fixedCam[1]; pose.m[14] = fixedCam[2]; pose.m[15] = 1;
            for (int e = 0; e < 2; ++e) {
                Mat4 p = pose;
                for (int k = 0; k < 3; ++k) p.m[12 + k] += pose.m[k] * (e ? 0.032f : -0.032f);
                eyes[e] = eyeFromPose(p, proj);
            }
        } else if (walk) {
            // The head looks about (side to side every 9 s, nodding) in a rig the stick walks forward; it steers
            // gently, and hard once it hasn't got anywhere for half a second.
            // FH_BENCH_MOVES: the cycle's moves (each a short window; the stick released between them).
            const float ph = std::fmod(t, 8.0f);
            move = !moves || ph < 4.0f ? kWalk : ph < 4.4f ? kSnap : ph < 5.6f ? kTeleport : ph < 6.6f ? kWhip : kWalk;
            if (move == kWhip) {
                const float u = std::clamp((ph - 6.0f) / 0.5f, 0.0f, 1.0f);
                whipYaw = (std::floor(t / 8.0f) + u * u * (3 - 2 * u)) * 3.14159265f;
            } else if (moves) whipYaw = std::floor(t / 8.0f + (ph >= 6.6f ? 1 : 0)) * 3.14159265f;
            const float hy = whipYaw + 0.6f * std::sin(t * 0.7f), hp = 0.2f * std::sin(t * 1.1f);
            const float c = std::cos(hy), s = std::sin(hy), cp = std::cos(hp), sp = std::sin(hp);
            Mat4 head = {};
            head.m[0] = c;           head.m[2] = -s;
            head.m[4] = s * sp;      head.m[5] = cp;  head.m[6] = c * sp;
            head.m[8] = s * cp;      head.m[9] = -sp; head.m[10] = c * cp;
            head.m[13] = 1.6f;       head.m[15] = 1;
            const float dt = t - lastT;
            lastT = t;
            float now[16];
            loco.rig(now);
            const float moved = std::hypot(now[12] - lastPos[0], now[14] - lastPos[1]);
            walked += moved;
            lastPos[0] = now[12]; lastPos[1] = now[14];
            stuckFor = dt > 0 && moved / dt < 0.3f ? stuckFor + dt : 0;
            if (!moves) loco.testInput(0, 1, stuckFor > 0.5f ? 1.0f : 0.35f * std::sin(t * 0.37f), 0);
            else if (move == kSnap) loco.testInput(0, 0, ph < 4.1f ? 1.0f : 0.0f, 0);
            else if (move == kTeleport) {
                // The right hand just below the head, pointing where it looks and 25 degrees down; the stick
                // forward for 0.8 s (the arc), then let go (the jump).
                const float dn = -0.436f, cd = std::cos(dn), sd = std::sin(dn);
                const float fwd[3] = {-s * cd, sd, -c * cd};     // the head looks down -Z
                const float x[3] = {c, 0, -s}, up[3] = {fwd[1] * x[2] - fwd[2] * x[1], fwd[2] * x[0] - fwd[0] * x[2], fwd[0] * x[1] - fwd[1] * x[0]};
                const float aim34[12] = {x[0], up[0], -fwd[0], 0.15f, x[1], up[1], -fwd[1], 1.3f, x[2], up[2], -fwd[2], 0.0f};
                const bool hold = ph < 5.2f;
                loco.testInput(0, 0, 0, hold ? 1.0f : 0.0f, aim34);
                if (!hold && ph - dt < 5.2f) ++teleports;
            } else loco.testInput(0, move == kWhip ? 0.0f : 1.0f, move == kWalk && stuckFor > 0.5f ? 1.0f : move == kWalk ? 0.35f * std::sin(t * 0.37f) : 0.0f, 0);
            loco.update(dt, head.m);
            Mat4 rg;
            loco.rig(rg.m);
            pose = mul(rg, head);
            for (int e = 0; e < 2; ++e) {
                Mat4 p = pose;
                for (int k = 0; k < 3; ++k) p.m[12 + k] += pose.m[k] * (e ? 0.032f : -0.032f);
                eyes[e] = eyeFromPose(p, proj);
            }
        } else {
            for (int e = 0; e < 2; ++e) {
                Mat4 p = pose;
                const float off = (e ? 0.032f : -0.032f) + 0.1f * std::sin(t * 0.7f);
                for (int k = 0; k < 3; ++k) p.m[12 + k] = base[k] + pose.m[k] * off;
                eyes[e] = eyeFromPose(p, proj);
            }
        }
        const auto a0 = std::chrono::steady_clock::now();
        float rt = t;
        static const bool noAnim = std::getenv("FH_BENCH_NOANIM") != nullptr;   // A/B: the home held still
        if (scene.animate && !scene.animatedMeshes.empty() && !noAnim) {
            animTime = std::fmod(t, scene.animDuration > 0 ? scene.animDuration : 60.0f);
            scene.animate(animTime, scene.meshes);
            rt = animTime;
        }
        const double animMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a0).count();
        static const int slots = std::getenv("FH_BENCH_SLOTS") ? std::max(1, std::atoi(std::getenv("FH_BENCH_SLOTS"))) : static_cast<int>(envshare::kSlots);
        static const bool noExport = std::getenv("FH_BENCH_NOEXPORT") != nullptr;   // A/B: no copy into the compositor's images
        r.exportSlot = exported && !noExport ? static_cast<int>(slot++ % static_cast<uint32_t>(slots)) : -1;   // FH_BENCH_SLOTS=n: only the first n
        // FH_BENCH_OVERLAP=1: no wait here (as in system mode, render() waits for the frame before itself);
        // FH_BENCH_EARLY=1: and frames recorded while the GPU still draws the one before.
        static const bool overlap = std::getenv("FH_BENCH_OVERLAP") != nullptr;
        static const bool early = [&] { const bool e = std::getenv("FH_BENCH_EARLY") != nullptr; r.setEarlyRecord(e); return e; }();
        (void)early;
        r.render(eyes, rt);
        if (frames > 2) { std::lock_guard<std::mutex> l(latM); latJobs.push_back({r.frameSerial(), fs0, lateNs, envshare::nowNs()}); latCv.notify_one(); }
        lateNs = 0;
        if (!overlap) r.waitFrame();
        if (r.deviceLost()) { LOG("bench: device lost (a GPU reset) after %u frames", frames); break; }
        const uint64_t done = envshare::nowNs();
        const double makeMs = (done - fs0) / 1e6;
        make.add(makeMs);
        cpu.add(r.lastStats().totalMs + animMs);
        work.add((threadCpuNs() - cpu0) / 1e6);
        const bool gpuNew = r.gpuResults() != gpuSeen;
        gpuSeen = r.gpuResults();
        if (gpuNew && frames > 2) gpu.add(r.lastGpuMs());
        if (gpuNew && frames > 2)
            views.push_back({static_cast<float>(r.lastGpuMs()), {pose.m[12], pose.m[13], pose.m[14], std::atan2(pose.m[8], pose.m[10]) * 57.29578f,
                                                                  std::asin(std::clamp(-pose.m[9], -1.0f, 1.0f)) * 57.29578f}});
        if (lastDone) gap.add((done - lastDone) / 1e6);
        lastDone = done;
        prof.frame(r, makeMs, animMs, r.lastGpuMs(), gpuNew);
        prof.published(done, makeMs, makeMs > period * 1000);
        prof.report("bench");
        if (makeMs > period * 1000) ++over;
        if (makeMs > period * 1500) ++hitches;
        if (frames > 2) {
            MoveStat& ms = moveStat[move];
            ++ms.frames;
            ms.late += makeMs > period * 1000 ? 1 : 0;
            ms.maxMs = std::max(ms.maxMs, makeMs);
            if (makeMs > period * 1500) spikes.push_back({t, makeMs, move});
        }
        earlyFrames += r.lastStats().early ? 1 : 0;
        // FH_BENCH_TRACE=out.csv: one line a frame (where a slow one's time went, and the GPU clock then).
        static FILE* trace = [] {
            const char* p = std::getenv("FH_BENCH_TRACE");
            FILE* f = p ? std::fopen(p, "w") : nullptr;
            if (f) std::fprintf(f, "frame,t,move,makeMs,waitMs,prepMs,uploadMs,uploads,recordMs,submitMs,animMs,gpuNew,gpuMs,gpuUploadMs,gpuCopyMs,draws,early,mhz\n");
            return f;
        }();
        if (trace) {
            int mhz = 0;
#ifndef _WIN32
            if (FILE* g = std::fopen("/sys/class/devfreq/3d00000.gpu/cur_freq", "r")) { long hzv = 0; if (std::fscanf(g, "%ld", &hzv) == 1) mhz = static_cast<int>(hzv / 1000000); std::fclose(g); }
#endif
            const HslRenderer::FrameStats& s = r.lastStats();
            std::fprintf(trace, "%u,%.4f,%d,%.3f,%.3f,%.3f,%.3f,%u,%.3f,%.3f,%.3f,%d,%.3f,%.3f,%.3f,%u,%d,%d\n", frames, t, move, makeMs, s.waitMs,
                         s.readbackMs + s.animMs + s.globalsMs + s.dynamicMs, s.uploadMs, s.uploads, s.recordMs, s.submitMs, animMs, gpuNew ? 1 : 0,
                         r.lastGpuMs(), r.lastGpuUploadMs(), r.lastGpuCopyMs(), s.draws, s.early ? 1 : 0, mhz);
        }
        ++frames;
    }
    const double secs = (envshare::nowNs() - t0) / 1e9;
    { std::lock_guard<std::mutex> l(latM); latStop = true; }
    latCv.notify_all();
    latThread.join();
    r.latePose = nullptr;
    std::fprintf(stderr, "bench latency: first pose to GPU done %.2f/%.2f/%.2f, late pose to GPU done %.2f/%.2f/%.2f, submit to GPU done %.2f/%.2f/%.2f "
                 "(avg/p95/max ms, %zu frames)\n", latTotal.avg(), latTotal.pct(0.95), latTotal.max(), latLate.avg(), latLate.pct(0.95), latLate.max(),
                 latGpu.avg(), latGpu.pct(0.95), latGpu.max(), latTotal.v.size());
    std::sort(views.begin(), views.end(), [](const View& a, const View& b) { return a.gpuMs > b.gpuMs; });
    std::string worst;
    std::vector<const View*> picked;
    for (const View& v : views) {
        if (picked.size() >= 5) break;
        bool nearOne = false;                  // another picked view within 1.5 m looking within 40 degrees
        for (const View* q : picked) {
            float dy = std::fabs(v.v[3] - q->v[3]);
            if (dy > 180) dy = 360 - dy;
            nearOne |= std::hypot(v.v[0] - q->v[0], v.v[2] - q->v[2]) < 1.5f && dy < 40;
        }
        if (nearOne) continue;
        picked.push_back(&v);
        char b[128];
        std::snprintf(b, sizeof b, "%s[%.2f,%.2f,%.2f,%.0f,%.0f,%.2f]", worst.empty() ? "" : ",", v.v[0], v.v[1], v.v[2], v.v[3], v.v[4], v.gpuMs);
        worst += b;
    }
    std::string movesJson, spikesJson;
    if (moves) {
        for (int m = 0; m < kMoves; ++m) {
            char b[160];
            std::snprintf(b, sizeof b, "%s\"%s\":{\"frames\":%u,\"late\":%u,\"maxMs\":%.2f}", m ? "," : "", kMoveName[m], moveStat[m].frames, moveStat[m].late, moveStat[m].maxMs);
            movesJson += b;
        }
        char b[48];
        std::snprintf(b, sizeof b, ",\"teleports\":%d", teleports);
        movesJson += b;
    }
    std::sort(spikes.begin(), spikes.end(), [](const Spike& a, const Spike& b) { return a.ms > b.ms; });
    for (size_t i = 0; i < spikes.size() && i < 8; ++i) {
        char b[80];
        std::snprintf(b, sizeof b, "%s[%.2f,%.1f,\"%s\"]", i ? "," : "", spikes[i].t, spikes[i].ms, kMoveName[spikes[i].move]);
        spikesJson += b;
    }
    if (const char* shot = std::getenv("FH_BENCH_SHOT")) {
        r.waitFrame();
        std::vector<u8> rgba;
        if (r.readback(0, rgba) && rgba.size() >= static_cast<size_t>(r.width()) * r.height() * 4) {
            std::ofstream f(shot, std::ios::binary);
            f << "P6\n" << r.width() << " " << r.height() << "\n255\n";
            for (size_t i = 0; i < rgba.size(); i += 4) f.write(reinterpret_cast<const char*>(&rgba[i]), 3);
        }
    }
    std::printf("{\"home\":\"%s\",\"width\":%u,\"height\":%u,\"msaa\":%d,\"foveation\":%s,\"fovStrength\":%.2f,\"frames\":%u,\"fps\":%.1f,"
                "\"makeAvg\":%.2f,\"makeP95\":%.2f,\"makeP99\":%.2f,\"makeMax\":%.2f,\"cpuAvg\":%.2f,\"cpuP95\":%.2f,\"cpuMax\":%.2f,"
                "\"cpuWorkAvg\":%.2f,\"cpuWorkP95\":%.2f,"
                "\"gpuP10\":%.2f,\"gpuAvg\":%.2f,\"gpuP95\":%.2f,\"gpuMax\":%.2f,\"gapSd\":%.2f,\"gapMax\":%.2f,\"overBudget\":%u,\"hitches\":%u,"
                "\"parseS\":%.2f,\"uploadS\":%.2f,\"draws\":%u,\"early\":%u,\"walkedM\":%.1f,\"peakRamMB\":%ld,\"worst\":[%s],\"moves\":{%s},\"spikes\":[%s]}\n",
                fs::path(apks.front()).filename().c_str(), r.width(), r.height(), perf.msaa, r.foveationActive() ? "true" : "false", r.foveationStrength(), frames,
                frames / secs, make.avg(), make.pct(0.95), make.pct(0.99), make.max(), cpu.avg(), cpu.pct(0.95), cpu.max(), work.avg(), work.pct(0.95), gpu.pct(0.10), gpu.avg(),
                gpu.pct(0.95), gpu.max(), gap.stddev(), gap.max(), over, hitches, std::chrono::duration<double>(tl1 - tl0).count(),
                std::chrono::duration<double>(tl3 - tl2).count(), r.lastStats().draws, earlyFrames, walked, peakRamMB(), worst.c_str(), movesJson.c_str(), spikesJson.c_str());
    for (const auto& pc : r.perfCounterAverages()) std::fprintf(stderr, "perf: %14.0f  %s\n", pc.second, pc.first.c_str());
    if (r.debugView() == HslRenderer::kViewCost) {   // FH_BENCH_COST=1: where the GPU time went, mesh by mesh
        double sum = 0;
        for (size_t i = 0; i < r.meshCount(); ++i) sum += std::max(0.0f, r.meshCostMs(i));
        std::fprintf(stderr, "cost: %.2f ms in all draws\n", sum);
        for (const auto& c : r.costliest(15)) {
            const MeshData& md = scene.meshes[c.second];
            std::fprintf(stderr, "cost: %6.3f ms  %-60s %s%s %zu tris  [%s]\n", c.first, md.name.c_str(), md.useBlend || md.additive ? "blend " : "",
                         md.alphaTest ? "cutout " : "", md.indices.size() / 3, md.shaderPath.c_str());
        }
    }
    r.destroyExportImages(exports);
    r.shutdown();
    return 0;
}

// Renders a home into the Frame's native environment panorama (equirect PNG) and prints the dome radius.
// A 360-degree picture of the home (equirectangular PNG, width x width/2) from `cam` (or the spawn), and beside it
// <out>.json: the eye height and the dome radius SteamVR's background needs to project it (the panel on a PC sets it).
int runPanorama(const std::string& out, const std::vector<std::string>& apks, const float camIn[5], uint32_t width, bool fromSpawn) {
    HslScene scene;
    std::string err;
    if (!loadHslScene(apks, scene, err)) { LOG("%s", err.c_str()); return 1; }
    float cam[5] = {camIn[0], camIn[1], camIn[2], camIn[3], camIn[4]};
    if (fromSpawn) spawnView(scene, cam);
    HslRenderer r;
    if (!r.init(256, 256)) return 1;
    if (!r.load(scene)) { LOG("nothing renderable"); return 1; }
    r.finishStreaming();
    applyEdits(r, scene, apks.front());
    PanoramaView v;
    std::memcpy(v.eye, cam, 12);
    v.yawDeg = cam[3];
    std::vector<u8> rgb;
    if (!renderPanorama(r, v, width, rgb) || !writePng(out, rgb, width, width / 2)) { LOG("panorama failed"); return 1; }
    char j[512];
    std::snprintf(j, sizeof j, "{\"width\": %u, \"eyeHeight\": %.3f, \"domeRadius\": %.3f}\n", width, fromSpawn ? 1.6f : cam[1], panoramaDomeRadius(r, scene, v.eye));
    std::printf("%s", j);
    if (FILE* f = homeos::openFile(out + ".json", "w")) { std::fputs(j, f); std::fclose(f); }
    r.shutdown();
    return 0;
}

// ── SteamVR ─────────────────────────────────────────────────────────────────────────────────────

VkPhysicalDevice pickVrDevice(VkInstance instance) {
    uint64_t dev = 0;
    vr::VRSystem()->GetOutputDevice(&dev, vr::TextureType_Vulkan, instance);
    return reinterpret_cast<VkPhysicalDevice>(dev);
}

// widen > 1: a wider view than the lens shows (system mode: margin for the compositor's rotation reprojection).
Mat4 eyeProjection(vr::EVREye eye, float widen = 1.0f) {
    // Tangents from OpenVR's own projection (GL style: row 3 = [0 0 -1 0], y up).
    vr::HmdMatrix44_t p = vrcompat::projectionMatrix(eye, kNear, 100.0f);
    const float l = (p.m[0][2] - 1) / p.m[0][0], r = (p.m[0][2] + 1) / p.m[0][0];
    const float b = (p.m[1][2] - 1) / p.m[1][1], t = (p.m[1][2] + 1) / p.m[1][1];
    return projection(l * widen, r * widen, b * widen, t * widen);
}

// system: Frame Home as the system environment (frame-home --system): not a scene app; it renders for the
// compositor layer, which shows it in Aurora's place (env_share.h, layer/frame_home_layer.cpp).
constexpr int kLostDeviceExit = 75;   // frame-home --system: the GPU was reset (see the end of runVr)
int runVr(const std::vector<std::string>& apks, bool system = false) {
#if defined(__linux__) && defined(__GLIBC__)
    // Big blocks (a home's textures and meshes as read) straight from the system and straight back when freed:
    // glibc otherwise raises this threshold each time one is freed, and later ones stay in its pools.
    mallopt(M_MMAP_THRESHOLD, 512 * 1024);
#endif
    if (!homeos::stderrIsTerminal()) {   // started by SteamVR: messages go to ~/frame-home/logs/frame-home.log
        std::error_code ec;
        fs::create_directories(rootDir() / "logs", ec);
        if (homeos::reopenStderr(rootDir() / "logs" / "frame-home.log", std::getenv("FH_RESTARTED") ? "a" : "w")) setvbuf(stderr, nullptr, _IOLBF, 0);
    }
#ifdef _WIN32
    // The environment renderer runs one at a time (a restarted panel, or a stray second launch, mustn't make a
    // second renderer fighting over the compositor's textures). A named mutex guards it; a pid file lets the panel
    // find the running one. Both go when this process ends.
    struct SystemGuard {
        HANDLE mutex = nullptr;
        bool held = false;
        fs::path pidFile;
        ~SystemGuard() { if (held) { std::error_code ec; fs::remove(pidFile, ec); } if (mutex) CloseHandle(mutex); }
    } systemGuard;
    if (system) {
        systemGuard.mutex = CreateMutexW(nullptr, TRUE, L"Local\\FrameHomeSystemEnv");
        if (systemGuard.mutex && GetLastError() == ERROR_ALREADY_EXISTS) { LOG("another frame-home --system is running: this one steps aside"); return 0; }
        systemGuard.held = true;
        std::error_code ec;
        fs::create_directories(rootDir() / "layer", ec);
        systemGuard.pidFile = rootDir() / "layer" / "system.pid";
        if (FILE* f = homeos::openFile(systemGuard.pidFile, "w")) { std::fprintf(f, "%lu\n", static_cast<unsigned long>(GetCurrentProcessId())); std::fclose(f); }
    }
#endif
    vr::EVRInitError ierr = vr::VRInitError_None;
    vr::VR_Init(&ierr, system ? vr::VRApplication_Overlay : vr::VRApplication_Scene);
    if (ierr != vr::VRInitError_None) { LOG("VR_Init: %s", vr::VR_GetVRInitErrorAsEnglishDescription(ierr)); return 1; }
    if (!system) vr::VRCompositor()->SetTrackingSpace(vr::TrackingUniverseStanding);

    HslRenderer r;
    uint32_t n = vr::VRCompositor()->GetVulkanInstanceExtensionsRequired(nullptr, 0);
    std::string ext(n, '\0');
    if (n) vr::VRCompositor()->GetVulkanInstanceExtensionsRequired(&ext[0], n);
    r.instanceExtensions = split(ext.c_str());
    r.pickPhysicalDevice = pickVrDevice;
    uint32_t w = 0, h = 0;
    vr::VRSystem()->GetRecommendedRenderTargetSize(&w, &h);

    // Device extensions depend on the physical device, which needs the instance: init in two steps.
    {
        VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_2;
        VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        std::vector<const char*> ie;
        for (auto& e : r.instanceExtensions) ie.push_back(e.c_str());
        ici.enabledExtensionCount = static_cast<uint32_t>(ie.size());
        ici.ppEnabledExtensionNames = ie.data();
        VkInstance probe = VK_NULL_HANDLE;
        if (vkCreateInstance(&ici, nullptr, &probe) != VK_SUCCESS) { LOG("no Vulkan instance"); vr::VR_Shutdown(); return 1; }
#ifdef FH_USE_VOLK
        volkLoadInstanceOnly(probe);               // (the renderer loads its own instance's after)
#endif
        VkPhysicalDevice pd = pickVrDevice(probe);
        uint32_t dn = vr::VRCompositor()->GetVulkanDeviceExtensionsRequired(pd, nullptr, 0);
        std::string dext(dn, '\0');
        if (dn) vr::VRCompositor()->GetVulkanDeviceExtensionsRequired(pd, &dext[0], dn);
        r.deviceExtensions = split(dext.c_str());
        if (system) {   // the frames go to the compositor's device as external memory
#ifdef _WIN32
            r.importWin32 = true;   // the renderer adds VK_KHR_external_memory_win32 (the compositor owns the textures)
#else
            for (const char* e : {"VK_KHR_external_memory", "VK_KHR_external_memory_fd"})
                if (std::find(r.deviceExtensions.begin(), r.deviceExtensions.end(), e) == r.deviceExtensions.end()) r.deviceExtensions.push_back(e);
#endif
        }
        vkDestroyInstance(probe, nullptr);
    }
    r.pipelineCachePath = (rootDir() / "pipelines.bin").string();
    // Performance settings (settings.json; the Environments panel and Frame Studio edit it).
    const fs::path settingsPath = rootDir() / "settings.json", statsPath = rootDir() / "stats.json";
    PerfSettings perf;
    {
        const std::string j = readText(settingsPath);
        std::error_code ec;
        if (!fs::exists(settingsPath, ec)) std::ofstream(settingsPath) << perf.toJson();
        else if (!perf.fromJson(j)) { perf = PerfSettings(); LOG("settings.json unreadable: defaults for now (the file is left as it is)"); }
    }
    std::string settingsStamp = stamp(settingsPath.string());
    // The shown world's own settings (world_settings.h: a .fenv's, or "<apk>.settings.json") over the headset's:
    // `global` is settings.json, `perf` what applies now. The first home's already decide how the renderer is built.
    PerfSettings global = perf;
    auto worldFor = [](const std::vector<std::string>& home) { return home.empty() ? WorldSettings() : worldSettingsFor(home.front()); };
    WorldSettings world = worldFor(apks.empty() ? currentHome() : apks);
    perf = world.apply(global);
    if (!world.empty()) LOG("the world's own settings: %s", world.describe().c_str());
    auto fovBase = [&] { return world.foveationStrength(global); };   // the foveation strength before any added for the GPU
    g_volume = perf.volume;
    // Debug tools (debug.json, the Environments panel's Debug page): for finding out why a home looks or runs wrong,
    // not for keeping, so a fresh start clears them (a restart for new settings keeps them).
    const fs::path debugPath = rootDir() / "debug.json";
    DebugSettings dbg;
    {
        std::error_code ec;
        if (!std::getenv("FH_RESTARTED")) fs::remove(debugPath, ec);
        else dbg.fromJson(readText(debugPath));
    }
    std::string debugStamp = stamp(debugPath.string());
    int shotSeen = dbg.shot;
    long startedAt = static_cast<long>(std::time(nullptr));         // picture requests from before this are old
    bool overlayDirty = true;                         // the world overlay is (re)built for the home shown
    r.msaa = perf.msaa;
    r.anisotropy = static_cast<float>(perf.anisotropy);
    r.lodBias = perf.textureDetail == 2 ? -1.0f : perf.textureDetail == 1 ? -0.5f : 0.0f;
    r.sampleShading = perf.sampleShading != 0;
    r.foveation = perf.foveation > 0;
    // System mode: frames go straight into the compositor's images (no 1.1-1.5 ms copy a frame). FH_EXPORT_COPY=1: the old way.
    r.exportDirect = system && !std::getenv("FH_EXPORT_COPY");
    r.releaseSources = !std::getenv("FH_KEEP_TEXTURE_COPIES");   // (each home is parsed afresh: its textures' RAM copies go once uploaded)
    // Smooth foveation's smoothing done by the compositor as it samples (no pass of ours). FH_EXPORT_PLAIN=1: our pass,
    // as before (also set by the restart below when the layer can't read subsampled images).
    r.exportSubsampled = !std::getenv("FH_EXPORT_PLAIN");
    r.setEarlyRecord(system);   // (frames recorded while the GPU finishes the one before)
    const uint32_t baseW = w, baseH = h;              // SteamVR's recommended size: 100%
    float scale = perf.autoResolution ? 1.0f : perf.resolution;
    auto scaled = [&](uint32_t v) { return std::max(256u, static_cast<uint32_t>(std::lround(v * scale / 8.0f)) * 8u); };
    if (!r.init(scaled(baseW), scaled(baseH))) { vr::VR_Shutdown(); return 1; }
    EnvExport env;
    if (system && (!env.init() || !env.createImages(r))) { LOG("system mode: cannot share frames with the compositor"); vr::VR_Shutdown(); r.shutdown(); return 1; }
    r.setFoveationStrength(fovBase());
    r.setDebugView(dbg.view);
    r.debugHide = dbg.hideBits();
    float hz = vr::VRSystem()->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_DisplayFrequency_Float);
    if (!(hz >= 30 && hz <= 500)) hz = 90;   // (NaN too: it would pace system mode's frames to never)
    LOG("settings: resolution %s (%ux%u per eye), %dx MSAA, %dx filtering, foveation %s, %.0f Hz display", perf.autoResolution ? "auto" : "fixed",
        r.width(), r.height(), perf.msaa, perf.anisotropy, !r.foveationActive() ? "off" : perf.foveation == 2 ? "eye tracked" : "fixed", hz);
    // Walking, turning and teleporting through the home's world layer (spawns, floors, walls, seats).
    Locomotion loco;
    if (!loco.init(rootDir() / "input")) LOG("controller input unavailable: walking and teleport are off");
    loco.setOptions(perf.walk, perf.teleport, perf.turn, perf.snapAngle, perf.moveSpeed);
    loco.setEyeHeight(perf.eyeHeight);
    loco.setRingFallback(!r.guideAvailable());       // Frame Home draws the arc itself; the overlay ring only if it can't
    loco.setOwnFade(system);                         // (SteamVR's fade is the scene app's: a blink fades through the layer)
    std::vector<GuideVertex> guideVerts;
    // Homes are parsed (and their textures decoded) on a worker thread and uploaded between frames,
    // so the headset keeps getting frames while a new home loads.
    const bool follow = apks.empty();                // environment mode: follow ~/frame-home/current
    std::unique_ptr<HslScene> scene, pending;
    HomeWorld pendingWalk;                           // the loaded home's world with its walkable area (worker-made)
    HomeSounds pendingSounds;                        // ...and its sounds, decoded
    HomeReport pendingReport;                        // ...and its report (report.json, for the Debug page)
    VideoScreens videos;                            // the home's video screens: their pictures and their sound
    g_audioMuted = true;
    AudioPlayer ambience, addedSound;               // the home's own ambience; a background sound added in Frame Studio
    AudioWorker audio;                               // (after the players: it finishes, and stops using them, first)
    // The home's sounds: paused while a game has them (one in focus in Gamescope, or one on screen); one state for
    // both, so the one ending never starts them under the other. New sounds start paused when they are.
    bool soundsPaused = false;
    auto pauseSounds = [&](bool on) {
        if (on == soundsPaused) return;
        soundsPaused = on;
        audio.post([&, on] { ambience.pause(on); addedSound.pause(on); });
    };
    auto startSounds = [&](std::shared_ptr<HomeSounds> hs) {
        audio.post([&, hs, paused = soundsPaused] {
            playSounds(ambience, addedSound, *hs);
            if (paused) { ambience.pause(true); addedSound.pause(true); }
        });
    };
    std::string playingSound;                        // the added sound's file + stamp, as playing
    float soundBase[2] = {1, 1};                     // the home's and the added sound's own volumes (times g_volume)
    bool homeSoundOn = false;                        // the home's ambience was decoded (its volume above 0)
    std::thread soundJob;                            // new sounds (edits changed), decoded beside the frame loop
    std::atomic<bool> soundReady{false};
    HomeSounds soundNext;
    std::vector<std::string> shown, pendingHome;
    std::string shownFile, shownEdits, failed, loadErr;
    std::atomic<int> loadState{0};                   // 0 idle, 1 loading, 2 loaded, 3 failed
    std::thread worker;
    // A home's identity + file stamps (footprint and vista), and its edits stamp (keyed by the footprint).
    auto fileSig = [](const std::vector<std::string>& h) {
        std::string s;
        for (const auto& p : h) s += p + "|" + stamp(p) + "\n";
        return s;
    };
    float fade = 0, fadeTarget = 1;                  // switching homes fades through black (a scene app: SteamVR's fade)
    // Quick fades: out while the next home loads (it takes 0.01-0.1 s), in once it's there. 0.3 s each made a switch
    // feel slow without hiding anything more.
    constexpr float kFadeOutS = 0.15f, kFadeInS = 0.2f;
    auto fadeStep = [&](float& f, float target) {
        f = target > f ? std::min(target, f + 1.0f / hz / kFadeInS) : std::max(target, f - 1.0f / hz / kFadeOutS);
    };
    float sceneFadeSent = -1;                        // the fade target last given SteamVR's compositor (scene mode)
    std::chrono::steady_clock::time_point texturesUntil{};   // black until the home's textures are in (8 s at most)
    bool uploading = false, uploadDone = false;      // the parsed home going to the GPU between frames
    auto uploadStart = std::chrono::steady_clock::now();
    // What Frame Home is doing, for the panel to name in a crash ("loading<TAB>file", "showing<TAB>file", "aurora"):
    // the phase file, written at each change (system mode).
    auto setPhase = [&](const char* what, const std::string& home) {
        if (!system) return;
        if (FILE* f = homeos::openFile(rootDir() / "phase", "w")) {
            std::fprintf(f, "%s\t%s\n", what, home.empty() ? "" : fs::u8path(home).filename().u8string().c_str());
            std::fclose(f);
        }
    };
    auto startLoad = [&](const std::vector<std::string>& home) {
        if (worker.joinable()) worker.join();
        setPhase("loading", home.front());
        pendingHome = home;
        loadState = 1;
        fadeTarget = 0;
        LOG("loading %s%s", home.front().c_str(), home.size() > 1 ? " + vista" : "");
        worker = std::thread([&, home] {
            const auto began = std::chrono::steady_clock::now();
            auto s = std::make_unique<HslScene>();
            std::string e;
            bool loaded = false;
            try {   // (thrown out of this thread it would end Frame Home: a damaged home fails to load instead)
                loaded = loadHslScene(home, *s, e);
            } catch (const std::exception& x) {
                e = std::string("couldn't load ") + home.front() + ": " + x.what();
            } catch (...) {
                e = "couldn't load " + home.front();
            }
            if (loaded) {
                // The world layer sent from Frame Studio next to the home replaces the converted one; then the
                // walkable area (read from it, or baked) — here, not on the frame loop: a bake can take a while.
                std::ifstream wf(worldPathFor(home.front()));
                const std::string wj((std::istreambuf_iterator<char>(wf)), std::istreambuf_iterator<char>());
                HomeWorld w;
                if (!wj.empty() && worldFromJson(wj, w)) { s->world = std::move(w); LOG("world layer from %s", worldPathFor(home.front()).c_str()); }
                pendingWalk = walkWorld(*s);
                pendingReport = makeHomeReport(*s, &pendingWalk);
                pendingReport.loadSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
                HomeEdits edits;
                std::string editsPath;
                homeEditsFor(*s, home.front(), edits, editsPath);
                pendingSounds = loadSounds(s->ambientOgg, edits, editsPath);
                pending = std::move(s);
                loadState = 2;
            } else {
                loadErr = e;
                loadState = 3;
            }
        });
    };
    grab::Physics grabPhysics;                       // grab-able objects (grab_physics.h)
    appspots::Link spotLink;                         // app spots, told to SteamVR's dashboard (app_spots.h)
    bool carryingWindow = false;                     // the dashboard says a window is being carried: spots shown
    float spotsShown = 0;                            // (faded in and out)
    int spotTarget = -1;                             // the spot the carried window would go onto (lit up), -1 none
    std::vector<float> spotLit;                      // each spot's lighting up: in as the window comes over it, out as it leaves
    float spotPulse = 0;                             // (the lit one's gentle pulse: its phase, in turns)
    float spotFit[4] = {};                           // (where the carried window will be on it: its outline hugs that)
    std::vector<std::array<float, 4>> spotRect;      // each spot's outline as drawn: eased between its own size and that
    double spotClock = 0;                            // (the glints' clock, seconds)
    std::chrono::steady_clock::time_point nextSpotPoll{};
    // Walls hiding windows (perf.hideWindows): the windows the dashboard last said are out, as mask quads, and how many
    // frames have been drawn with the mask (the layer is told only once the frames it may show all carry it).
    std::string maskWindowsRaw;
    std::vector<GuideVertex> maskQuads, maskCut;
    std::vector<appspots::WindowPlace> maskWindows;
    std::chrono::steady_clock::time_point nextMaskPoll{};
    // A game's theater screen up (the dashboard says, framehome.theater): the home dims as SteamVR dims Aurora, by its
    // theater brightness setting (envBrightnessTheater, -1.1..1). Read ten times a second, eased in and out.
    std::chrono::steady_clock::time_point nextTheaterPoll{};
    float theaterWant = 0, theaterDim = 0;
    // A 2D game holding the controllers (its window clicked into; the dashboard says, framehome.gamefocus): the sticks
    // are the game's then and don't walk you. Clicking away from its window gives them back.
    bool gameHasControls = false;
    int maskFrames = 0;
    auto dropScene = [&] {   // the home shown, gone (none chosen, or the chosen one failed): nothing of it left
        if (!scene) return;
        g_audioMuted = true;
        if (soundJob.joinable()) soundJob.join();
        soundReady = false;
        audio.post([&] { ambience.stop(); addedSound.stop(); });
        videos.stop();
        r.unload();
        scene.reset();
        giveBackMemory();
        shown.clear();
        texturesUntil = {};
        fade = 0;
    };
    auto checkHome = [&] {
        const std::vector<std::string> want = follow ? currentHome() : apks;
        if (want.empty()) {
            dropScene();
            return;
        }
        const std::string file = fileSig(want) + stamp(worldPathFor(want.front())), edits = stamp(editsPathFor(want.front()));
        if (want != shown || file != shownFile) {
            if (file + edits != failed) startLoad(want);
        } else if (edits != shownEdits && scene) {   // only the edits changed: re-apply in place
            resetMeshes(r, *scene);
            applyEdits(r, *scene, want.front());
            g_dayLook.apply(r, DayLook::minuteNow());
            grabPhysics.setup(r, *scene, g_grabList, loco.world());
            videos.sync(r, *scene);                        // (restarted only if a screen was hidden, shown or changed)
            shownEdits = edits;
            // The sounds: volumes change as they play; a new sound (or the home's own back on) is decoded aside.
            HomeEdits e;
            std::string ep;
            homeEditsFor(*scene, want.front(), e, ep);
            const std::string sp = soundPathFor(ep, e.sound), want2 = sp + "|" + stamp(sp);
            soundBase[0] = e.sound.homeVolume;
            soundBase[1] = e.sound.volume;
            if (want2 == playingSound && (e.sound.homeVolume > 0) == homeSoundOn) {
                ambience.gain = e.sound.homeVolume * g_volume * g_gameDim.load();
                addedSound.gain = e.sound.volume * g_volume * g_gameDim.load();
            } else {
                if (soundJob.joinable()) soundJob.join();
                soundReady = false;
                playingSound = want2;
                homeSoundOn = e.sound.homeVolume > 0;
                soundJob = std::thread([&, amb = scene->ambientOgg, e, ep] { soundNext = loadSounds(amb, e, ep); soundReady = true; });
            }
        }
    };
    checkHome();
    if (loadState == 0) LOG("no home to show yet: put one in %s", homeos::envs().string().c_str());
    auto lastCheck = std::chrono::steady_clock::now(), lastPickCheck = lastCheck;
    std::string pickStamp = stamp((rootDir() / "current").string()), configStamp;

    // System mode draws a little wider than the lens shows: the compositor turns the last frame with your head until the
    // next one, and the margin is what it turns into. It follows how fast your head turns: small while you look about
    // slowly (the pixels go to the view itself: sharper), wider the moment you turn fast (no edge ever shows), easing
    // back after. FH_WIDEN=x fixes it.
    const float widenFixed = std::getenv("FH_WIDEN") ? static_cast<float>(std::atof(std::getenv("FH_WIDEN"))) : 0.0f;
    float widen = system ? (widenFixed > 0 ? widenFixed : 1.12f) : 1.0f;
    Mat4 proj[2] = {eyeProjection(vr::Eye_Left, widen), eyeProjection(vr::Eye_Right, widen)};
    float lastHeadR[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    double widenSum = 0;
    uint64_t widenN = 0;
    const Mat4 eyeToHead[2] = {fromHmd34(vrcompat::eyeToHead(vr::Eye_Left)),
                               fromHmd34(vrcompat::eyeToHead(vr::Eye_Right))};
    auto start = std::chrono::steady_clock::now();      // the shader clock (Animations off holds it)
    const auto loopEpoch = start;
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
    auto validHeadPose = [](const vr::TrackedDevicePose_t& pose) {
        if (!pose.bPoseIsValid) return false;
        for (const auto& row : pose.mDeviceToAbsoluteTracking.m)
            for (float value : row)
                if (!std::isfinite(value)) return false;
        return true;
    };
    Mat4 head = {};
    head.m[0] = head.m[5] = head.m[10] = head.m[15] = 1;
    head.m[13] = 1.6f;
    bool running = true;
    uint64_t frames = 0;
    auto lastFrame = std::chrono::steady_clock::now();
    // Auto resolution: the GPU time of the last frames against the display's budget, every 2 s.
    double gpuSum = 0;
    int gpuN = 0;
    auto lastTune = std::chrono::steady_clock::now(), settleUntil = lastTune + std::chrono::seconds(4);
    int calmWindows = 0;                             // auto resolution: calm GPU windows in a row
    float fovExtra = 0;                              // foveation strength added for the GPU budget (half levels)
    ThermalSensors thermal;                          // the headset's temperature, and the strength added to hold it
    ThermalGovernor heat;
    auto lastHeat = std::chrono::steady_clock::now();
    auto applyFoveation = [&] { r.setFoveationStrength(std::min(3.0f, fovBase() + fovExtra + heat.extra())); };
    // How far the GPU budget may push foveation: a level past the setting, never past 2.5 (at 3 the coarse rings come
    // close in round where you look and the edges go to a quarter of the resolution: plain to see, gaze or not). Past
    // that, auto resolution lowers the resolution; a fixed one drops the odd frame rather than look blocky.
    auto fovGpuRoom = [&] { return fovBase() + fovExtra < std::min(2.5f, fovBase() + 1.0f) - 1e-3f; };
    int overWindows = 0;                             // budget windows over in a row (one alone: a hitch, not a heavy home)
    int tuneFrames = 0, tuneLate = 0;                // frames shown since the last tuning, and how many came late (stutter)
    auto lastDown = lastTune;
    bool gazeOk = false;
    float gazeSmooth[2][2] = {{-1, -1}, {-1, -1}};   // pixels: restarted when the resolution changes
    std::chrono::steady_clock::time_point gazeLost;   // when the eye tracker last stopped answering (0: it answers)
    uint32_t gazeW = 0;
    uint64_t gpuSeen = 0;
    bool restart = false, lostDevice = false, quitAsked = false;
    float animTime = 0, animLength = 60;
    auto animTick = std::chrono::steady_clock::now();
    SystemPacer pacer;                               // system mode: frames timed to the compositor's
    FrameProfile prof;                               // FH_PROFILE=1: a line a second
    Publisher publisher;                             // system mode: frames out the moment the GPU is done
    // A new render size (Settings, or auto resolution); system mode needs new images for the compositor. When those
    // can't be had (memory), back to the size before; failing that too, no frames go out (Aurora shows) rather
    // than the layer re-aiming the last ones forever.
    bool exportLost = false;
    auto rescale = [&](float to) {
        const float was = scale;
        scale = to;
        r.resize(scaled(baseW), scaled(baseH));
        if (!system) return;
        publisher.drain();
        if (env.createImages(r)) return;
        LOG("no frame images for the compositor at %.0f%%: back to %.0f%%", to * 100, was * 100);
        scale = was;
        r.resize(scaled(baseW), scaled(baseH));
        if (!env.createImages(r)) { LOG("no frame images for the compositor at all: Aurora shows until Frame Home restarts"); exportLost = true; }
    };
    // Auto resolution remembers where each home settled (autoscale.txt: "<scale> <home>" lines), so switching to a
    // heavy home starts at its size instead of the light one's before it (seconds of missed frames otherwise).
    std::map<std::string, float> autoScales;
    {
        std::ifstream in(rootDir() / "autoscale.txt");
        float v;
        // (only what auto resolution itself would pick: a damaged line mustn't make enormous render targets)
        for (std::string key; in >> v && std::getline(in >> std::ws, key);)
            if (v >= PerfSettings::kAutoMin && v <= PerfSettings::kAutoMax) autoScales[key] = v;
    }
    auto homeKey = [&] { std::string k; for (const auto& f : shown) k += fs::path(f).filename().string() + "+"; return k; };
    std::string appHomeKey;
    // Fixed resolution: the foveation each home needed to keep its frames (the budget's extra strength), by home and
    // the settings it was for: a home shown again starts there instead of stuttering its way up again.
    std::map<std::string, float> fovExtras;
    std::string fovHome;                             // the key fovExtra is for ("" while none)
    {
        std::ifstream in(rootDir() / "fovextra.txt");
        std::string line;
        while (std::getline(in, line)) {
            float v = 0;
            char key[1024] = {};
            if (std::sscanf(line.c_str(), "%f %1023[^\n]", &v, key) == 2 && v > 0 && v <= 2.0f) fovExtras[key] = v;
        }
    }
    auto fovKey = [&] {
        char b[96];
        std::snprintf(b, sizeof b, "%.2f/%d/%d/%d/", perf.resolution, perf.msaa, perf.sampleShading, perf.foveationLevel);
        return std::string(b) + homeKey();
    };
    auto rememberFov = [&] {
        if (fovHome.empty()) return;
        if (fovExtra > 0) fovExtras[fovHome] = fovExtra; else fovExtras.erase(fovHome);
        if (FILE* f = homeos::openFile(rootDir() / "fovextra.txt.part", "w")) {
            for (const auto& [k, v] : fovExtras) std::fprintf(f, "%.2f %s\n", v, k.c_str());
            std::fclose(f);
            std::error_code ec;
            fs::rename(rootDir() / "fovextra.txt.part", rootDir() / "fovextra.txt", ec);
        }
    };
    auto rememberScale = [&] {
        if (shown.empty()) return;
        autoScales[homeKey()] = scale;
        if (FILE* f = homeos::openFile(rootDir() / "autoscale.txt.part", "w")) {
            for (const auto& [k, v] : autoScales) std::fprintf(f, "%.2f %s\n", v, k.c_str());
            std::fclose(f);
            std::error_code ec;
            fs::rename(rootDir() / "autoscale.txt.part", rootDir() / "autoscale.txt", ec);
        }
    };
    // New settings (settings.json changed, or the shown world's own): resolution and foveation apply now, the rest by
    // starting again (the renderer is built for them). fovWas: the foveation strength before.
    std::string worldStamp;
    auto applySettings = [&](const PerfSettings& next, float fovWas) {
        if (next == perf && std::abs(fovBase() - fovWas) < 1e-3f) return;
        const auto now = std::chrono::steady_clock::now();
        LOG("settings now: %s", next.toJson().c_str());
        if (next.needsRestart(perf)) { restart = true; running = false; }
        // (auto resolution's extra foveation goes with it when Auto is turned off)
        if (std::abs(fovBase() - fovWas) > 1e-3f || next.autoResolution != perf.autoResolution) { fovExtra = 0; applyFoveation(); }
        if (!next.autoResolution && (perf.autoResolution || std::abs(next.resolution - perf.resolution) > 1e-3f)) {
            rescale(next.resolution);
            settleUntil = now + std::chrono::seconds(3);
        }
        loco.setOptions(next.walk, next.teleport, next.turn, next.snapAngle, next.moveSpeed);
        loco.setEyeHeight(next.eyeHeight);
        if (std::abs(next.volume - perf.volume) > 1e-3f) {
            g_volume = next.volume;
            ambience.gain = soundBase[0] * g_volume * g_gameDim.load();
            addedSound.gain = soundBase[1] * g_volume * g_gameDim.load();
        }
        perf = next;
        // (fixed resolution: what these settings needed in this home, remembered apart from the old ones')
        if (!fovHome.empty()) {
            if (perf.autoResolution) fovHome.clear();
            else if (fovKey() != fovHome) {
                fovHome = fovKey();
                const auto it = fovExtras.find(fovHome);
                fovExtra = it != fovExtras.end() ? it->second : 0.0f;
                applyFoveation();
            }
        }
    };
    if (system && r.hasFrameSerial()) publisher.start(r, env);
    int statLate = 0, statPublished = 0;              // stats.json: frames handed to the compositor / after the moment it took one
    auto published = [&](uint64_t ns, double leadMs, bool late) {
        if (!(env.sinceSampled() > 1.0)) { pacer.addLead(leadMs); statLate += late ? 1 : 0; ++statPublished; }   // (idle frames aren't timed to anything)
        prof.published(ns, leadMs, late);
    };
    uint64_t frameStartNs = 0, frameTarget = 0;
    uint64_t posePhotonNs = 0;                       // system mode: when the frame's pose was predicted for (its light)
    uint64_t audibleSinceNs = 0;                     // wait for the layer to sample the newly visible home
    uint64_t lastLocoTarget = 0;                     // system mode: the last frame's target (walking steps by targets)
    int frameStride = 1;                             // system mode: compositor samples per frame (2: half rate)
    auto movingUntil = std::chrono::steady_clock::time_point{};   // half rate: drawn at full rate until then (moving)
    bool moveFull = false;                           // ...and frames fit in a refresh (decided as the moving starts)
    // Your head's own movement (walking about the room, leaning, getting up: the tracking, not the sticks), for the
    // same: the layer carries a skipped frame on by your head's turn, never by a step, so any step draws every frame.
    float headWas[3] = {0, 0, 0};
    bool headWasSet = false;
    envshare::Motion motion;                         // this frame's, for the layer (env_share.h)
    const float vsyncToPhotons = vr::VRSystem()->GetFloatTrackedDeviceProperty(vr::k_unTrackedDeviceIndex_Hmd, vr::Prop_SecondsFromVsyncToPhotons_Float);
    if (system) LOG("display: %.0f Hz, %.1f ms from vsync to photons", hz, vsyncToPhotons * 1000);
    auto loopStart = std::chrono::steady_clock::now();
    double animMs = 0;
    Window gpuWindow;                                // auto resolution: this window's GPU times
    auto lastStats = std::chrono::steady_clock::now();   // stats.json: written every 2 s from these
    double statGpu = 0, statCpu = 0;
    int statGpuN = 0, statFrames = 0, statHitchShown = 0;
    int smoothFrames = 0;                            // frames in a row on time, the textures in (before fading a home in)
    double lastLoopMs = 0;
    std::vector<GuideVertex> overlayVerts;            // the debug world overlay (built per home)
    float vignetteAmt = 0;                           // comfort vignette, 0..1, eased
    float lastRig[16] = {}, lastRigYaw = 0;
    bool haveLastRig = false;
    float frozenT = -1;                              // Settings > Animations off: the clock the home holds at
    bool dashboard = false;                          // system mode: the Steam menu is open
    auto dashChecked = std::chrono::steady_clock::time_point{};
    vr::EVRSceneApplicationState sceneState = vr::EVRSceneApplicationState_None;   // system mode: a game's (every 250 ms)
    bool inGame = false;                             // system mode: a game is on screen and the home is stopped
    GamescopeFocus gamescopeFocus;
    worldapps::Panels worldApps;
    frameshell::Link shellLink;
    uint32_t shellWorld = 0;
    floating::Windows floatingWindows;               // apps' windows as panels in the home's world (floating_windows.h)
    WorldAnchor worldAnchor;
    bool triggerWas[2] = {false, false}, triggerClicked[2] = {false, false}, triggerReleased[2] = {false, false};
    // Both sticks clicked at once: whatever you're looking at gets the controllers. A window (a game's theater screen, or
    // one out in the world) takes them, and its game has the sticks; looking at nothing, or at the window that already
    // has them, gives them back to walking. Frame Home asks, the dashboard does it (framehome.focus: it knows the
    // windows); one short buzz in both hands only if it did something (framehome.focusdone).
    bool bothSticksWas = false;
    uint32_t focusAsks = 0;
    std::string focusAsked;   // the last ask, until the dashboard answers it
    bool gripWas[2] = {false, false}, gripPressed[2] = {false, false}, gripReleased[2] = {false, false};
    auto lastWindowsUpdate = std::chrono::steady_clock::now();
    if (system) {
        boostThread("render");
        floatingWindows.open(rootDir(), perf.appWindows == 1);   // SteamVR's own otherwise, world-locked by WorldAnchor
#ifndef _WIN32
        std::signal(SIGTERM, [](int) { stopVrRequested = 1; });
#endif
    }
    uint32_t flatGame = 0;                           // the Gamescope app with focus (0: none)
    bool waitingForHomeFrame = false;
    uint64_t publicationOnResume = 0;
    while (running) {
#ifndef _WIN32
        if (stopVrRequested) break;
#endif
        vr::VREvent_t ev;
        while (vr::VRSystem()->PollNextEvent(&ev, sizeof(ev))) {
            if (ev.eventType == vr::VREvent_StandingZeroPoseReset || ev.eventType == vr::VREvent_ChaperoneUniverseHasChanged ||
                ev.eventType == vr::VREvent_SeatedZeroPoseReset) loco.recheckFloor();   // a recenter: the floor looked at again
            if (ev.eventType == vr::VREvent_Quit) { vr::VRSystem()->AcknowledgeQuit_Exiting(); running = false; quitAsked = true; }
            if (ev.eventType == vr::VREvent_SceneApplicationStateChanged || ev.eventType == vr::VREvent_SceneApplicationChanged)
                dashChecked = {};
            // A trigger pressed (SteamVR tells every app, also while a window has the controller's input).
            if (ev.eventType == vr::VREvent_ButtonPress || ev.eventType == vr::VREvent_ButtonUnpress) {
                const auto role = vr::VRSystem()->GetControllerRoleForTrackedDeviceIndex(ev.trackedDeviceIndex);
                const int h = role == vr::TrackedControllerRole_RightHand ? 0 : role == vr::TrackedControllerRole_LeftHand ? 1 : -1;
                const bool down = ev.eventType == vr::VREvent_ButtonPress;
                if (h >= 0 && ev.data.controller.button == vr::k_EButton_SteamVR_Trigger) (down ? triggerClicked : triggerReleased)[h] = true;
                if (h >= 0 && ev.data.controller.button == vr::k_EButton_Grip) (down ? gripPressed : gripReleased)[h] = true;
            }
        }
        if (!running) break;
        {   // Both sticks clicked in (the moment the second goes down): focus on what you're looking at.
            const bool both = loco.stickClickHeld(0) && loco.stickClickHeld(1);
            const bool known = loco.stickClickKnown(0) && loco.stickClickKnown(1);   // (unknown: the state held as it was)
            if (known && both && !bothSticksWas && perf.gameControls != 3 && vr::VRSettings()) {   // (Off: nothing to switch)
                char nonce[32];
                std::snprintf(nonce, sizeof nonce, "%u-%lld", ++focusAsks,
                              static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000000));
                vr::EVRSettingsError err = vr::VRSettingsError_None;
                vr::VRSettings()->SetString("framehome", "focus", nonce, &err);
                focusAsked = nonce;   // (the buzz comes when the dashboard says it did something: framehome.focusdone)
                LOG("both sticks clicked: focus on what you're looking at");
            }
            if (known) bothSticksWas = both;
        }
        if (system) {
            const uint32_t app = gamescopeFocus.game();
            Mat4 worldFromTracking;
            loco.rig(worldFromTracking.m);
            shellLink.publish(worldFromTracking.m, shellWorld, app);
            const Mat4 trackingFromWorld = rigidInverse(worldFromTracking);
            if (!scene) appHomeKey.clear();
            if (floatingWindows.enabled()) {
                floating::Hands hands;
                for (int h = 0; h < 2; ++h) {
                    const bool grip = loco.gripHeld(h), trig = loco.triggerHeld(h);
                    hands.gripDown[h] = std::exchange(gripPressed[h], false) || (grip && !gripWas[h]);
                    hands.gripUp[h] = std::exchange(gripReleased[h], false) || (!grip && gripWas[h]);
                    hands.triggerUp[h] = std::exchange(triggerReleased[h], false) || (!trig && triggerWas[h]);
                    gripWas[h] = grip;
                }
                hands.rightX = loco.rightStickX();
                hands.rightY = loco.rightStickY();
                const auto t = std::chrono::steady_clock::now();
                hands.dt = std::min(0.1f, std::chrono::duration<float>(t - lastWindowsUpdate).count());
                lastWindowsUpdate = t;
                {   // until the frame shows: the rest of this refresh and the display's own delay
                    float since = 0;
                    const float frame = 1.0f / std::max(30.0f, hz);
                    if (!vr::VRSystem()->GetTimeSinceLastVsync(&since, nullptr)) since = 0;
                    hands.predict = std::clamp(frame - since + vsyncToPhotons, 0.0f, 0.05f);   // (the display's delay: read once)
                }
                floatingWindows.update(appHomeKey, worldFromTracking.m, hands);
                loco.takeRightStick(floatingWindows.dragging());
            }
            else worldApps.update(appHomeKey, app, worldFromTracking.m, trackingFromWorld.m);
            // A flat game (Gamescope window) has focus: the home keeps drawing at full rate and full quality around
            // it, never paused (a still or late world while you look round is what makes you sick). Its GPU queue is
            // ahead of the game's (HslRenderer: high priority), so the game can't make the world's frames late.
            // The home's own sounds pause while the game plays.
            if (app && !flatGame) {
                LOG("Gamescope app %u has focus: the home keeps drawing beside it", app);
            } else if (!app && flatGame) {
                LOG("Gamescope game released focus");
            }
            flatGame = app;
            // Settings > During games: muted pauses the home's sounds while the game has focus; otherwise they ease
            // down to that share of their volume (over about half a second) and back up when it lets go.
            pauseSounds(inGame || (flatGame != 0 && perf.gameVolume <= 0.001f));
            {
                static auto dimAt = std::chrono::steady_clock::now();
                const auto t = std::chrono::steady_clock::now();
                const float dtDim = std::min(0.1f, std::chrono::duration<float>(t - dimAt).count());
                dimAt = t;
                const float want = flatGame ? perf.gameVolume : 1.0f;
                float dim = g_gameDim.load();
                if (dim != want) {
                    dim = std::abs(want - dim) < 0.01f ? want : dim + (want - dim) * std::min(1.0f, dtDim * 6.0f);
                    g_gameDim = dim;
                    ambience.gain = soundBase[0] * g_volume * dim;
                    addedSound.gain = soundBase[1] * g_volume * dim;
                }
            }
            // Stay on SteamVR's background until a fresh frame is ready. If there is no selected
            // home, leave SteamVR in place until the next selection can publish a visible frame.
            if (waitingForHomeFrame && scene && env.state()->published.load() != publicationOnResume) {
                waitingForHomeFrame = false;
                env.state()->useSteamVrBackground = 0;
            }
        }
        dashboard = vr::VROverlay() && vr::VROverlay()->IsDashboardVisible();
        {   // told to the dashboard (framehome.dashopen): looking away from a game lets go of it only with the menu closed;
            // and how the sticks switch between a game and walking (framehome.gamecontrols: Settings > Game controls)
            static int dashTold = -1, controlsTold = -1;
            if (perf.gameControls != controlsTold && vr::VRSettings()) {
                controlsTold = perf.gameControls;
                const char mode[2] = {static_cast<char>('0' + perf.gameControls), 0};
                vr::EVRSettingsError err = vr::VRSettingsError_None;
                vr::VRSettings()->SetString("framehome", "gamecontrols", mode, &err);
            }
            if (int(dashboard) != dashTold && vr::VRSettings()) {
                dashTold = int(dashboard);
                vr::EVRSettingsError err = vr::VRSettingsError_None;
                vr::VRSettings()->SetString("framehome", "dashopen", dashboard ? "1" : "0", &err);
            }
        }
        if (!system) {   // a scene app (a PC): SteamVR's compositor fades the view, and `fade` follows it over the same 0.3 s
            fadeStep(fade, fadeTarget);
            if (fadeTarget != sceneFadeSent) {
                vr::VRCompositor()->FadeToColor(fadeTarget > sceneFadeSent ? kFadeInS : kFadeOutS, 0, 0, 0, 1.0f - fadeTarget);
                sceneFadeSent = fadeTarget;
            }
        }

        // A parsed home goes to the GPU a few milliseconds a frame (once faded to black), so frames keep flowing at the
        // display rate while it uploads.
        if ((loadState == 2 || loadState == 3) && !uploading && (!scene || fade <= 0.01f)) {
            worker.join();
            if (loadState == 2) {
                r.setDynamicMeshes(pending->animatedMeshes);   // Clay / glTF animation: re-uploaded each frame
                g_audioMuted = true;
                audibleSinceNs = 0;
                videos.stop();                                 // (the last home's screens: their meshes are going)
                r.beginLoad(*pending);
                scene.reset();                                 // the old home's meshes are gone from the GPU now
                appHomeKey.clear();
                uploading = true;
                uploadStart = std::chrono::steady_clock::now();
            }
        }
        // Nothing of the home on screen (faded to black for the switch, or nobody looking): it goes up in big steps
        // (a long frame shows nobody anything), not the few milliseconds a shown frame can spare. Idle (a frame a
        // second) that took a home 13 s.
        const bool unseen = fade <= 0.01f || (system && env.sinceSampled() > 1.0);
        r.setUploadsUnseen(unseen);
        if (uploading && r.loadStep(unseen ? 40.0 : system ? std::max(1.0, 1000.0 / hz * 0.45) : 6.0)) uploading = false, uploadDone = true;
        // Its textures in isn't yet smooth: the first frames with them still stall (Windows makes new GPU memory
        // resident on first use, drivers finish shaders on first draw: 100 ms frames for a second or two). Black
        // until 45 frames in a row are on time as well (8 s at most).
        smoothFrames = r.texturesPending() == 0 && lastLoopMs < 1.2 * 1000.0 / hz * frameStride ? smoothFrames + 1 : 0;
        if (texturesUntil != std::chrono::steady_clock::time_point{} && loadState == 0) {
            const bool late = std::chrono::steady_clock::now() > texturesUntil;
            if ((r.texturesPending() == 0 && smoothFrames >= 45) || late) {
                if (late) LOG("textures still loading (or frames still slow) after 8 s: showing the home anyway");
                texturesUntil = {};
                fadeTarget = 1;
            } else {
                fadeTarget = 0;
            }
        }
        if (uploadDone || loadState == 3) {
            const bool ok = uploadDone && (r.meshCount() > 0 || r.splatObjectCount() > 0);   // (a splats-only environment has no meshes)
            uploadDone = false;
            const std::string edits = stamp(editsPathFor(pendingHome.front())), file = fileSig(pendingHome) + stamp(worldPathFor(pendingHome.front()));
            const double uploadSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - uploadStart).count();
            if (ok) LOG("home uploaded in %.2f s while drawing", uploadSec);
            if (ok) r.logMemory("home uploaded");
            giveBackMemory();                          // (the last home's parse and meshes, freed: given back)
            if (ok) {
                scene = std::move(pending);
                fadeTarget = 1;
                // Every texture now, not as things come into view: turning round never waits on one (no pop-in, no
                // decode in the middle of looking around). System mode stays black until they're in (8 s at most).
                r.requestAllTextures();
                if (r.texturesPending() > 0) { fadeTarget = 0; texturesUntil = std::chrono::steady_clock::now() + std::chrono::seconds(8); }
                // The home's ambience (Clay's _BACKGROUND_LOOP.ogg, or an HSL home's FMOD bed), a background sound
                // added in Frame Studio, and the animation clock.
                if (soundJob.joinable()) soundJob.join();       // (the last home's: never played over this one)
                soundReady = false;
                soundBase[0] = pendingSounds.settings.homeVolume;
                soundBase[1] = pendingSounds.settings.volume;
                playingSound = pendingSounds.addedPath + "|" + stamp(pendingSounds.addedPath);
                homeSoundOn = pendingSounds.settings.homeVolume > 0;
                {
                    startSounds(std::make_shared<HomeSounds>(std::move(pendingSounds)));
                }
                pendingSounds = HomeSounds();
                animTime = 0;
                animLength = scene->animDuration > 0 ? scene->animDuration : 60.0f;
                shown = pendingHome;
                appHomeKey = homeKey();
                shownFile = file;
                shownEdits = edits;
                {   // this world's own settings (none: the headset's)
                    worldStamp = stamp(worldSettingsPathFor(shown.front()));
                    const WorldSettings nw = worldFor(shown);
                    if (nw != world) {
                        const float fovWas = fovBase();
                        world = nw;
                        LOG("the world's own settings: %s", world.describe().c_str());
                        applySettings(world.apply(global), fovWas);
                    }
                }
                applyEdits(r, *scene, shown.front());
                g_dayLook.apply(r, DayLook::minuteNow());
                videos.start(r, *scene);
                if (!perf.autoResolution && !shown.empty()) {   // fixed resolution: the foveation this home needed last time
                    rememberFov();
                    fovHome = fovKey();
                    const auto it = fovExtras.find(fovHome);
                    const float want = it != fovExtras.end() ? it->second : 0.0f;
                    if (std::abs(want - fovExtra) > 1e-3f) {
                        fovExtra = want;
                        applyFoveation();
                        LOG("fixed resolution: foveation %.2g for this home (what it needed last time)", r.foveationStrength());
                    }
                }
                if (perf.autoResolution) {   // where this home settled last time, else 100%
                    const auto it = autoScales.find(homeKey());
                    const float start = it != autoScales.end() ? it->second : 1.0f;
                    if (std::abs(start - scale) > 1e-3f) { LOG("auto resolution: %.0f%% for this home", start * 100); rescale(start); }
                }
                loco.setWorld(std::move(pendingWalk));
                grabPhysics.setup(r, *scene, g_grabList, loco.world());
                if (grabPhysics.any()) LOG("%zu grab-able object(s)", g_grabList.size());
                ++shellWorld;
                pendingWalk = HomeWorld();
                overlayDirty = true;
                {   // what it's made of and what's wrong with it, for the Debug page (and logs/report.txt to read)
                    pendingReport.loadSec += uploadSec;
                    std::error_code ec;
                    if (FILE* f = homeos::openFile(rootDir() / "report.json.part", "w")) {
                        const std::string j = pendingReport.json();
                        std::fwrite(j.data(), 1, j.size(), f);
                        std::fclose(f);
                        fs::rename(rootDir() / "report.json.part", rootDir() / "report.json", ec);
                    }
                    if (FILE* f = homeos::openFile(rootDir() / "logs" / "report.txt", "w")) {
                        const std::string t = pendingReport.text();
                        std::fwrite(t.data(), 1, t.size(), f);
                        std::fclose(f);
                    }
                    if (pendingReport.worst() >= 1)
                        LOG("report: %zu things to look at (logs/report.txt), first: %s", pendingReport.problems.size(), pendingReport.problems.front().what.c_str());
                    pendingReport = HomeReport();
                }
                { std::error_code fec; fs::remove(rootDir() / "home-failed", fec); }   // (shown: nothing failed)
                setPhase("showing", shown.front());
                LOG("showing %s (%zu spawns, %zu seats, %zu colliders)", shown.front().c_str(), scene->world.spawns.size(),
                    scene->world.seats.size(), scene->world.colliders.size());
            } else {
                LOG("cannot show %s: %s", pendingHome.front().c_str(), loadState == 3 ? loadErr.c_str() : "nothing renderable");
                failed = file + edits;
                if (loadState != 3) r.unload();               // whatever of it did upload
                pending.reset();
                if (system) {   // SteamVR's Aurora instead (the default), not the last home: said on the panel
                    dropScene();
                    LOG("showing SteamVR's Aurora instead");
                    setPhase("aurora", "");
                    const std::string why = loadState == 3 ? loadErr : std::string("nothing in it could be drawn");
                    if (FILE* f = homeos::openFile(rootDir() / "home-failed", "w")) {
                        std::fprintf(f, "%s\t%s\n", fs::u8path(pendingHome.front()).filename().u8string().c_str(), why.c_str());
                        std::fclose(f);
                    }
                }
            }
            loadState = 0;
            fadeTarget = texturesUntil == std::chrono::steady_clock::time_point{} ? 1 : 0;
        }
        const auto now = std::chrono::steady_clock::now();
        if (soundReady.exchange(false)) {             // sounds decoded after an edit: they play now
            if (soundJob.joinable()) soundJob.join();
            {
                startSounds(std::make_shared<HomeSounds>(std::move(soundNext)));
            }
            soundNext = HomeSounds();
        }
        // A home picked in the panel (it rewrites `current`) is seen within 50 ms, not at the next once-a-second look:
        // that wait was most of a switch. (One stat; the rest is still looked at once a second.)
        if (loadState == 0 && follow && now - lastPickCheck > std::chrono::milliseconds(50)) {
            lastPickCheck = now;
            const std::string ps = stamp((rootDir() / "current").string());
            if (ps != pickStamp) { pickStamp = ps; lastCheck = now - std::chrono::seconds(2); }
            // ...and a change on the Settings or Debug page: applied now, not up to a second later.
            const std::string cs = stamp(settingsPath.string()) + "|" + stamp(debugPath.string());
            if (cs != configStamp) { configStamp = cs; lastCheck = now - std::chrono::seconds(2); }
        }
        if (loadState == 0 && now - lastCheck > std::chrono::seconds(1)) {
            lastCheck = now;
            checkHome();
            // Settings changed? Resolution and foveation strength apply now; the rest needs a restart.
            const std::string st = stamp(settingsPath.string());
            PerfSettings g = global;
            if (st != settingsStamp && g.fromJson(readText(settingsPath))) {   // unreadable (mid-edit): tried again next second
                settingsStamp = st;
                const float fovWas = fovBase();
                global = g;
                applySettings(world.apply(global), fovWas);
            }
            // An APK home's own settings file changed (a .fenv's are in the file: a new one reloads the home).
            const std::string ws = shown.empty() ? std::string() : stamp(worldSettingsPathFor(shown.front()));
            if (!shown.empty() && ws != worldStamp) {
                worldStamp = ws;
                const WorldSettings nw = worldFor(shown);
                if (nw != world) {
                    const float fovWas = fovBase();
                    world = nw;
                    LOG("the world's own settings: %s", world.describe().c_str());
                    applySettings(world.apply(global), fovWas);
                }
            }
            if (scene) g_dayLook.apply(r, DayLook::minuteNow());   // the time of day, by the headset's clock
            spotLink.publish(scene ? appspots::encode(g_appSpots) : std::string());   // (when they changed)
            // Debug tools changed? All of them apply now.
            const std::string ds = stamp(debugPath.string());
            DebugSettings nd;
            if (ds != debugStamp && (ds == "-" || nd.fromJson(readText(debugPath)))) {   // ("-": deleted, every view off)
                debugStamp = ds;
                if (!(nd == dbg)) {
                    LOG("debug: %s", nd.toJson().c_str());
                    if (nd.world != dbg.world) overlayDirty = true;
                    r.setDebugView(nd.view);
                    r.debugHide = nd.hideBits();
                    dbg = nd;
                }
            }
        }
        // Loading, or textures still going to the GPU: its time isn't what the home costs.
        if (loadState != 0 || uploading || r.texturesPending() > 0 || texturesUntil != std::chrono::steady_clock::time_point{})
            settleUntil = now + std::chrono::seconds(3);
        // The Cost view times every draw (it slows the GPU), and the overdraw view draws everything: neither says what the
        // home costs, so auto resolution holds still meanwhile.
        if (r.debugView() == HslRenderer::kViewCost || r.debugView() == HslRenderer::kViewOverdraw) settleUntil = now + std::chrono::seconds(3);
        if (overlayDirty && scene && loadState == 0 && !uploading) {   // the world overlay for the home shown
            overlayDirty = false;
            overlayVerts.clear();
            if (dbg.world) debuggeom::build(loco.world(), loco.walkGrid(), overlayVerts);
            r.setStaticGuide(overlayVerts);
            if (dbg.world) LOG("debug: world overlay %zu triangles", overlayVerts.size() / 3);
            overlayVerts = std::vector<GuideVertex>();
        }
        // System mode: a new size means new images for the compositor, so adjust less often there.
        // (auto resolution in system mode: 8 s, every new size is new images for the compositor; foveation alone: 2 s)
        if (now - lastTune > std::chrono::seconds(system && perf.autoResolution ? 8 : 2)) {
            lastTune = now;
            // (at half rate each frame has two display frames' time)
            const int gpuCount = gpuN;                  // (GPU times this window)
            const double avg = gpuN ? gpuSum / gpuN : 0, budget = 1000.0 / hz * (system && frameStride == 2 ? 2 : 1);
            gpuSum = 0;
            gpuN = 0;
            const double p95 = gpuWindow.pct(0.95);
            gpuWindow.clear();
            // Frames you'd see stutter: more than 1 in 100 late in the window. The GPU time alone isn't the signal (it
            // swings with the GPU's clocks and the compositor's own work: a light home read as "busy" and got coarser
            // edges for nothing); coarser edges are for when frames are really being missed.
            const bool stuttering = tuneFrames > 0 && tuneLate * 100 > tuneFrames;
            // Badly: 1 in 20 late (at once, not two windows), 1 in 8 (a whole level at once): a heavy home stuttered
            // for several seconds while half a level at a time crept up.
            // (a window of a second's frames or more, and of GPU times: just after a start or a load there are a handful)
            const bool enough = tuneFrames >= static_cast<int>(hz) && gpuCount >= static_cast<int>(hz / 2);
            const bool badly = enough && tuneLate * 20 > tuneFrames, veryBadly = enough && tuneLate * 8 > tuneFrames;
            // Drawing at the display's rate? Behind the dashboard (or idle) the home draws a frame a second or so at
            // the GPU's idle clocks: slow, "late" frames that say nothing of what the home costs. Such a window isn't
            // judged (it read as a heavy home: the edges went coarser, and stayed so for that home).
            const bool drawing = tuneFrames * 2 >= static_cast<int>(hz * 2.0 / std::max(1, frameStride));
            tuneFrames = tuneLate = 0;
            if (!drawing) { overWindows = 0; calmWindows = 0; }
            if (perf.autoResolution && drawing && avg > 0 && now > settleUntil) {
                // Every new size is new images for the compositor (a hitch), so the size settles: GPU time follows
                // the pixel count (scale squared), each change aims for the middle of the band at once, going down
                // is immediate, going up needs two calm windows in a row, a while after the last step down, and a
                // size predicted to stay in the band. Over budget, a stronger foveation comes first (no new images).
                // System mode shares the GPU with the compositor's own work in the same frame: aim lower.
                const double hi = system ? 0.6 : 0.85, lo = system ? 0.4 : 0.6, mid = (hi + lo) / 2;
                float next = scale;
                if (avg > budget * hi || p95 > budget * (hi + 0.25)) {
                    calmWindows = 0;
                    lastDown = now;
                    if (r.foveationActive() && fovGpuRoom() && stuttering) {
                        fovExtra += 0.5f;
                        applyFoveation();
                        LOG("auto resolution: GPU %.2f ms (p95 %.2f) of %.2f: foveation %.2g first", avg, p95, budget, r.foveationStrength());
                        settleUntil = now + std::chrono::seconds(2);
                    } else {
                        next = std::min(scale - 0.05f, static_cast<float>(scale * std::sqrt(budget * mid / std::max(avg, p95 * 0.8))));
                        next = std::max(next, scale * (avg > budget * 1.3 ? 0.6f : 0.8f));   // far over: further at once
                    }
                } else if (avg < budget * lo && ++calmWindows >= 2 && now - lastDown > std::chrono::seconds(45)) {
                    calmWindows = 0;
                    if (fovExtra > 0) {
                        fovExtra = std::max(0.0f, fovExtra - 0.5f);
                        applyFoveation();
                        LOG("auto resolution: GPU %.2f ms of %.2f: foveation back to %.2g", avg, budget, r.foveationStrength());
                        settleUntil = now + std::chrono::seconds(2);
                    } else {
                        next = std::min(scale * 1.10f, static_cast<float>(scale * std::sqrt(budget * mid / avg)));
                    }
                } else if (avg >= budget * lo) {
                    calmWindows = 0;
                }
                next = std::clamp(std::floor(next * 20 + 1e-3f) / 20, PerfSettings::kAutoMin, PerfSettings::kAutoMax);   // 5% steps
                if (std::abs(next - scale) > 1e-3f) {
                    LOG("auto resolution: GPU %.2f ms (p95 %.2f) of %.2f: %.0f%% -> %.0f%%", avg, p95, budget, scale * 100, next * 100);
                    rescale(next);
                    rememberScale();
                    settleUntil = now + std::chrono::seconds(2);
                }
            } else if (!perf.autoResolution && drawing && r.foveationActive() && avg > 0 && now > settleUntil) {
                // A fixed resolution stays as chosen, but a home too heavy for it would drop frames (stutter): the edges
                // of view get coarser first (stronger foveation; where you look stays sharp), and go back when there's room.
                // Up only after two windows over in a row, down only after a long calm (the coarser edges themselves
                // make the GPU time drop: going straight back would pump the detail in and out every few seconds).
                const double hi = system ? 0.65 : 0.9;
                const bool over = stuttering && (avg > budget * hi || p95 > budget * (hi + 0.25));
                overWindows = over ? overWindows + 1 : 0;
                if (over && (overWindows >= 2 || badly) && fovGpuRoom()) {
                    overWindows = 0;
                    const float room = std::min(2.5f, fovBase() + 1.0f) - fovBase();
                    fovExtra = std::min(room, fovExtra + (veryBadly ? 1.0f : 0.5f));
                    applyFoveation();
                    rememberFov();
                    LOG("fixed resolution, GPU %.2f ms (p95 %.2f) of %.2f: foveation %.2g", avg, p95, budget, r.foveationStrength());
                    settleUntil = now + std::chrono::seconds(2);
                    calmWindows = 0;
                    lastDown = now;
                } else if (!stuttering && fovExtra > 0 && ++calmWindows >= 5 && now - lastDown > std::chrono::seconds(30)) {
                    calmWindows = 0;
                    fovExtra = std::max(0.0f, fovExtra - 0.5f);
                    applyFoveation();
                    rememberFov();
                    LOG("fixed resolution, GPU %.2f ms of %.2f: foveation back to %.2g", avg, budget, r.foveationStrength());
                    settleUntil = now + std::chrono::seconds(2);
                } else if (stuttering) {
                    calmWindows = 0;
                }
            }
        }
        // The thermal governor, once a second: above the temperature limit the edges of view give up a little detail
        // at a time (the foveation strength), and get it back once the headset has cooled.
        if (thermal.available() && r.foveationActive() && now - lastHeat >= std::chrono::seconds(1)) {
            const float dt = std::chrono::duration<float>(now - lastHeat).count();
            lastHeat = now;
            const float before = heat.extra();
            heat.update(thermal.hottest(), static_cast<float>(perf.tempLimit), dt);
            if (heat.extra() != before) {
                applyFoveation();
                LOG("thermal: %.1f C (limit %d): foveation %.2f", heat.smoothed(), perf.tempLimit, r.foveationStrength());
            }
        }
        // How it's doing, every 2 s, for the Settings and Debug pages and Frame Studio (stats.json).
        if (now - lastStats > std::chrono::seconds(2)) {
            const double secs = std::chrono::duration<double>(now - lastStats).count(), budget = 1000.0 / hz;
            lastStats = now;
            std::string j = "{";
            char b[768];
            if (statGpuN) {
                std::snprintf(b, sizeof b, "\"gpuMs\":%.2f,", statGpu / statGpuN);
                j += b;
            }
            const HslRenderer::FrameStats& rs = r.lastStats();
            std::snprintf(b, sizeof b,
                          "\"budgetMs\":%.2f,\"scale\":%.2f,\"width\":%u,\"height\":%u,\"foveation\":%s,\"eyeTracking\":%s,\"msaa\":%d,"
                          "\"cpuMs\":%.2f,\"fps\":%.1f,\"draws\":%u,\"triangles\":%llu,\"meshes\":%zu,\"drawn\":%zu,\"texturesLoading\":%zu,"
                          "\"ramMB\":%.0f,\"dashboard\":%s,\"debugView\":%d,\"loading\":%s,\"foveationLevel\":%d,\"tempC\":%.1f,\"margin\":%.3f,\"late\":%d,\"shownFps\":%.1f,\"home\":",
                          budget, scale, r.width(), r.height(), r.foveationActive() ? "true" : "false", gazeOk ? "true" : "false", perf.msaa,
                          statFrames ? statCpu / statFrames : 0.0, statFrames / secs, rs.draws, static_cast<unsigned long long>(rs.triangles), r.meshCount(),
                          r.drawnCount(), r.texturesPending(), homeos::ramMB(), dashboard ? "true" : "false", r.debugView(),
                          loadState != 0 || uploading ? "true" : "false", r.foveationActive() ? static_cast<int>(std::lround(r.foveationStrength())) : 0,
                          thermal.available() ? thermal.hottest() : 0.0f, widenN ? widenSum / widenN : widen, statLate, statPublished / secs);
            statLate = statPublished = 0;
            widenSum = 0;
            widenN = 0;
            j += b;
            j += HomeReport::q(shown.empty() ? std::string() : fs::path(shown.front()).filename().string());
            j += ",\"world\":" + HomeReport::q(world.describe()) + ",\"fovStrength\":" + std::to_string(r.foveationStrength());
            j += ",\"fade\":" + std::to_string(fade);   // 0 black (loading, or waiting for its textures) .. 1 shown
            j += ",\"hitchesShown\":" + std::to_string(statHitchShown);   // since the last stats: late frames while fully shown
            statHitchShown = 0;
            if (r.debugView() == HslRenderer::kViewCost && scene) {   // the costliest meshes, for the Debug page
                j += ",\"costly\":[";
                const auto top = r.costliest(8);
                for (size_t i = 0; i < top.size(); ++i) {
                    const int si = top[i].second;
                    const std::string nm = si >= 0 && static_cast<size_t>(si) < scene->meshes.size() ? scene->meshes[si].name : std::string("?");
                    std::snprintf(b, sizeof b, "%s{\"ms\":%.3f,\"name\":", i ? "," : "", top[i].first);
                    j += b + HomeReport::q(nm) + "}";
                }
                j += "]";
            }
            j += "}\n";
            statGpu = 0; statGpuN = 0; statCpu = 0; statFrames = 0;
            if (FILE* f = homeos::openFile(statsPath.string() + ".part", "w")) {
                std::fwrite(j.data(), 1, j.size(), f);
                std::fclose(f);
                std::error_code rec;
                fs::rename(statsPath.string() + ".part", statsPath, rec);
            }
        }

        if (system) {
            // No WaitGetPoses for a process that isn't the scene app: pace to the display and predict the pose for
            // when the compositor shows this frame (it re-aims it by rotation anyway).
            env.poll();
            const bool layer = env.connect();
            if (env.refusedFlags()) {   // an older layer, or a compositor that can't sample them: plain images instead
                LOG("the compositor can't read the frames with flags 0x%x: restarting with plain ones", env.refusedFlags());
                homeos::setEnv("FH_EXPORT_PLAIN", "1");
                restart = true;
                running = false;
            }
            env.state()->show = scene && !exportLost ? 1 : 0;
            fadeStep(fade, fadeTarget);
            env.state()->fade = static_cast<uint32_t>(fade * loco.blinkLevel() * 1000);   // (a teleport blink too)
            // The Steam menu is open: the home is only the dimmed backdrop behind it, so it's drawn every other
            // compositor frame (the layer re-aims the last one) and the GPU goes to the menu and the apps in it.
            // Auto resolution waits it out: the GPU is shared then, and its times would only lower the home's size.
            if (now - dashChecked > std::chrono::milliseconds(250)) {
                dashChecked = now;
                sceneState = vr::VRApplications() ? vr::VRApplications()->GetSceneApplicationState() : vr::EVRSceneApplicationState_None;
            }
            // The sticks always walk: also with an app's window clicked into, and while carrying one (the left stick
            // walks you with it; the right one pushes, pulls and sizes it: Locomotion::takeRightStick).
            for (int h = 0; h < 2; ++h) triggerWas[h] = loco.triggerHeld(h);
            loco.setControllerInputEnabled(!dashboard && !gameHasControls && !shellLink.captured() && !waitingForHomeFrame &&
                                           sceneState == vr::EVRSceneApplicationState_None &&
                                           vr::VRSystem()->IsInputAvailable());
            // A game loading (launched, or connected and waiting to be shown): the home is what's on screen meanwhile,
            // so it keeps going at full rate, never idle.
            const bool gameLoading = sceneState == vr::EVRSceneApplicationState_Starting || sceneState == vr::EVRSceneApplicationState_Waiting;
            // Nobody looking (the compositor is idle, passthrough, or no layer yet): a frame a second keeps one fresh
            // for the layer (it goes back to Aurora only after 5 s without one); waking every 50 ms catches Aurora's
            // slot being drawn again, and then it's full rate. No layer yet: every 100 ms (it connects once a second).
            const bool idle = !layer || (env.sinceSampled() > 1.0 && !gameLoading && !(waitingForHomeFrame && scene));
            // (an idle home still loads at full speed: uploading, or its textures' 8 s window)
            const bool loadingIn = uploading || texturesUntil != std::chrono::steady_clock::time_point{};
            // Nothing to show (no environment chosen, or the chosen one couldn't be loaded and nothing else is coming):
            // SteamVR's Aurora, the default, at once (the layer steps aside on this flag), and no frames drawn.
            const bool nothingToShow = system && !scene && !uploading && loadState == 0;
            if (system && env.state()) {
                const uint32_t aurora = nothingToShow ? 1u : 0u;
                if (env.state()->useSteamVrBackground.load() != aurora) {
                    env.state()->useSteamVrBackground = aurora;
                    LOG("%s", aurora ? "nothing to show: SteamVR's Aurora" : "a home to show: Aurora steps aside");
                }
            }
            if (nothingToShow) {
                g_audioMuted = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                lastFrame = animTick = std::chrono::steady_clock::now();
                lastLocoTarget = 0;
                continue;
            }
            // A game on screen (running, and the home not drawn for a second): nothing of the home runs. No frames,
            // no sound, no clock, no controllers: the GPU and CPU are the game's. The last frame stays in the layer,
            // marked fresh once a second instead of drawn again (so Aurora doesn't take over), for the moment the
            // game quits or the Steam menu shows the home; checking every 50 ms, the home is back at full rate then.
            if (layer && idle && !loadingIn && sceneState == vr::EVRSceneApplicationState_Running) {
                if (!inGame) {
                    inGame = true;
                    LOG("a game is on screen: the home stops (no frames, no sound) until it shows again");
                    // The frame held meanwhile is shown black: when the home shows again (a loading screen, the game
                    // quitting) it fades in from new frames, never from one drawn where your head was minutes ago.
                    fade = 0;
                    env.state()->fade = 0;
                }
                g_audioMuted = true;
                pauseSounds(true);
                if (env.state()->published.load() && envshare::nowNs() - env.state()->publishNs.load() > 1000000000ull)
                    env.state()->publishNs.store(envshare::nowNs());
                env.still();                               // (a turn under way isn't carried on while the frame waits)
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                lastFrame = animTick = std::chrono::steady_clock::now();   // (back: no long step in walking or the clock)
                lastLocoTarget = 0;
                continue;
            }
            if (inGame) {
                inGame = false;
                pauseSounds(flatGame != 0 && perf.gameVolume <= 0.001f);
                LOG("the home shows again: drawing");
            }
            if (dashboard && perf.menuRate == 0) settleUntil = now + std::chrono::seconds(2);
            // Settings > Frame rate: Half draws every other compositor frame (as Meta's home does), timed to the
            // display like full rate (SystemPacer::stride). The layer shows each frame twice, carrying the second on
            // by your head's turn and the rig's (Motion). Walking it can only guess at (no depth), so while you move
            // (walk, turn, dash, blink, fall) every frame is drawn, if frames are made within a refresh (a home too
            // heavy for that stays at half: frames would come late, which is worse).
            // A game open in a window (a 2D game) changes nothing: the home runs at full rate as if there were none.
            // (It used to go to half rate while the sticks were still, but you get up and walk about the room during a
            // game, which the sticks don't see: every other frame then came from where your head had been, re-aimed
            // only by its turn, so near things swam as you moved and edges smeared as you turned.)
            const bool halfAsked = !idle && ((dashboard && perf.menuRate == 0) || perf.frameRate == 1);
            if (now >= movingUntil) moveFull = false;
            frameStride = halfAsked && !moveFull ? 2 : 1;
            pacer.stride = frameStride;
            if (idle && !layer && !loadingIn) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            // (a 2D game open changes nothing here either: still a frame a second while nobody looks. Without one the
            // layer went back to Aurora after 5 s, the compositor then never sampled the home again, so it stayed idle
            // and Aurora stayed for as long as the game was open)
            else if (idle && !loadingIn)
                for (int i = 0; i < 20 && env.sinceSampled() > 1.0 && running; ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
            // One frame per compositor frame, timed to be finished just before the compositor samples it (see
            // SystemPacer): the frame is made (CPU, then GPU) and published the moment the GPU is done.
            pacer.period = 1.0 / hz;
            float sinceVsync = 0;
            uint64_t vsyncFrame = 0;
            if (vr::VRSystem()->GetTimeSinceLastVsync(&sinceVsync, &vsyncFrame) && sinceVsync >= 0 && sinceVsync < 1.0f)
                pacer.vsyncNs = envshare::nowNs() - static_cast<uint64_t>(sinceVsync * 1e9);
            for (const Publisher::Done& d : publisher.take()) published(d.ns, d.leadMs, d.late);
            pacer.observe(env.state()->sampledNs.load());
            uint64_t startNs = 0;
            float predict = 0;
            pacer.plan(envshare::nowNs(), vsyncToPhotons, startNs, frameTarget, predict);
            if (!idle) {
                const uint64_t before = envshare::nowNs();
                sleepUntilNs(startNs);
                if (prof.on) prof.sleep.add((envshare::nowNs() - before) / 1e6);
            }
            frameStartNs = envshare::nowNs();
            if (frameStartNs > startNs) predict = std::max(0.0f, predict - (frameStartNs - startNs) / 1e9f);   // started late
            posePhotonNs = frameStartNs + static_cast<uint64_t>(predict * 1e9);
            vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, predict, poses, vr::k_unMaxTrackedDeviceCount);
            r.exportSlot = env.beginFrame();
        } else {
            loco.setControllerInputEnabled(!dashboard && vr::VRSystem()->IsInputAvailable());
            poses[vr::k_unTrackedDeviceIndex_Hmd] = {};
            vr::VRCompositor()->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
            frameStartNs = envshare::nowNs();
        }
        const vr::TrackedDevicePose_t& hp = poses[vr::k_unTrackedDeviceIndex_Hmd];
        const bool tracking = validHeadPose(hp);
        loco.setPoseValid(tracking);
        if (tracking) head = fromHmd34(hp.mDeviceToAbsoluteTracking);
        const auto frameNow = std::chrono::steady_clock::now();
        float frameDt = std::chrono::duration<float>(frameNow - lastFrame).count();
        // System mode: each frame is shown at its target, so walking and turning step by the time between targets
        // (whole display periods: speed / 120 a frame at 120 Hz, / 60 at half rate), not by when the loop woke up
        // (sleep jitter, a changing lead), which made the speed per shown frame wobble.
        if (system && lastLocoTarget && frameTarget > lastLocoTarget && frameTarget - lastLocoTarget < 250000000ull)
            frameDt = static_cast<float>((frameTarget - lastLocoTarget) / 1e9);
        lastLocoTarget = system ? frameTarget : 0;
        Mat4 rigBefore;
        loco.rig(rigBefore.m);
        loco.update(frameDt, head.m);
        lastFrame = frameNow;
        Mat4 rig;
        loco.rig(rig.m);
        if (scene && grabPhysics.any()) {   // grab-able objects: picked up with grip, thrown, falling
            const bool grip[2] = {loco.gripHeld(0), loco.gripHeld(1)};
            const bool allow = (!system || !dashboard) && !floatingWindows.dragging();
            bool buzz[2];
            grabPhysics.update(r, frameDt, poses, rig.m, loco.floorY(), allow, grip, buzz);   // (the floor itself: the rig is raised by the eye-height lift)
            for (int h = 0; h < 2; ++h) if (buzz[h]) loco.buzz(h, 0.04f, 0.5f);
        }
        const Mat4 headWorld = mul(rig, head);
        // SteamVR's world windows: this frame's world (Settings > Windows stay in the world off: your room, as SteamVR has it)
        // Stamped with when this frame's light is shown (the moment SteamVR places windows for), not when the compositor
        // takes it: stamped earlier, SteamVR carries the anchor on by its speed to then, and windows run ahead of the
        // world (they'd be where the world will be, while the frame on screen shows it as it was).
        if (system) worldAnchor.publish(perf.worldWindows ? rigidInverse(rig) : Mat4{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}},
                                        posePhotonNs ? posePhotonNs : frameTarget);
        const bool visible = scene && fade > 0.01f && (!system || !exportLost);
        if (!visible) audibleSinceNs = 0;
        else if (!audibleSinceNs) audibleSinceNs = envshare::nowNs();
        g_audioMuted = !visible || (system && (env.sinceSampled() > 1.0 ||
                                               env.state()->sampledNs.load() < audibleSinceNs));
        videos.update(r, &headWorld.m[12], &headWorld.m[0], g_volume * g_gameDim.load(), g_audioMuted.load());
        if (system) {
            env.state()->fade = static_cast<uint32_t>(fade * loco.blinkLevel() * 1000);
            // How the rig moves this frame (not your body): its smooth turn, and where the head's spot in the room
            // went (walking, a dash, a step; turning pivots about the head, so it isn't in this), in this frame's
            // tracking space. A jump (a teleport, a seat, a snap turn) isn't motion: nothing to carry on.
            motion = envshare::Motion();
            motion.targetNs = frameTarget;
            motion.yawRate = loco.turnRate();
            const float dtm = std::max(frameDt, 1e-3f);
            float dw[3];
            for (int k = 0; k < 3; ++k)
                dw[k] = rig.m[k] * head.m[12] + rig.m[4 + k] * head.m[13] + rig.m[8 + k] * head.m[14] + rig.m[12 + k] -
                        (rigBefore.m[k] * head.m[12] + rigBefore.m[4 + k] * head.m[13] + rigBefore.m[8 + k] * head.m[14] + rigBefore.m[12 + k]);
            const float moved = std::sqrt(dw[0] * dw[0] + dw[1] * dw[1] + dw[2] * dw[2]);
            if (moved < 0.3f && moved > 1e-5f) {
                for (int k = 0; k < 3; ++k)   // world to tracking: the rig's rotation, transposed
                    motion.velocity[k] = (rig.m[k * 4] * dw[0] + rig.m[k * 4 + 1] * dw[1] + rig.m[k * 4 + 2] * dw[2]) / dtm;
                motion.depth = loco.viewDepth(head.m);
            }
            // Moving (half rate: every frame drawn meanwhile, and 0.3 s after, so stopping isn't a step back down):
            // the rig (sticks, dashes, blinks) or your head stepping in the room (over 8 cm/s; a still head's tracking
            // wobbles well under that)
            float headSpeed = 0;
            if (headWasSet) {
                const float hx = head.m[12] - headWas[0], hy = head.m[13] - headWas[1], hz2 = head.m[14] - headWas[2];
                headSpeed = std::sqrt(hx * hx + hy * hy + hz2 * hz2) / dtm;
            }
            headWas[0] = head.m[12]; headWas[1] = head.m[13]; headWas[2] = head.m[14];
            headWasSet = true;
            if ((moved < 0.3f && moved / dtm > 0.02f) || (headSpeed > 0.08f && headSpeed < 20.0f) || motion.yawRate != 0 ||
                loco.sliding() || loco.blinkLevel() < 1) {
                if (now >= movingUntil) moveFull = pacer.leadMs() < 1000.0 / hz * 0.9;   // frames fit in a refresh
                movingUntil = now + std::chrono::milliseconds(300);
            }
        }
        if (system && widenFixed <= 0) {
            // head turn rate (rad/s) from the rotation since the last frame: angle of R_prev^T * R
            float tr = 0;
            for (int c = 0; c < 3; ++c)
                for (int k = 0; k < 3; ++k) tr += lastHeadR[c * 3 + k] * head.m[c * 4 + k];
            for (int c = 0; c < 3; ++c) for (int k = 0; k < 3; ++k) lastHeadR[c * 3 + k] = head.m[c * 4 + k];
            const float ang = std::acos(std::clamp((tr - 1) * 0.5f, -1.0f, 1.0f));
            const float rate = frameDt > 1e-4f ? ang / std::max(frameDt, 1.0f / hz) : 0.0f;
            // The frame is shown up to ~2 refreshes after its pose was predicted (more when only every other one is
            // drawn): the margin covers that much turning at the lens edge (tan grows ~2.5x per radian out there).
            const bool half = frameStride == 2;
            // A game starting, waiting or running: the frame may be held far longer than a refresh or two (the game has
            // the GPU while it loads, and the home stops once it's on screen), and whatever you turn through meanwhile
            // has to be in it: a wide margin then (1.5 to 2x the lens' tangents), or the edge smears as you look about
            // (sharpness hardly matters behind a loading screen). Always at least as wide as frames are actually late.
            const bool gameAround = sceneState != vr::EVRSceneApplicationState_None;
            const float hold = std::max((half ? 3.0f : 2.0f) / hz, std::min(0.25f, static_cast<float>(lastLoopMs) / 1000.0f * 1.5f));
            const float want = std::clamp(1.03f + rate * hold * 2.5f, gameAround ? 1.5f : half ? 1.05f : 1.03f, gameAround ? 2.0f : 1.18f);
            const float next = want > widen ? want : std::max(want, widen - frameDt * 0.25f);   // up at once, down over ~0.4 s
            if (std::abs(next - widen) > 0.002f) {
                widen = next;
                for (int e = 0; e < 2; ++e) proj[e] = eyeProjection(e == 0 ? vr::Eye_Left : vr::Eye_Right, widen);
            }
            widenSum += widen;
            ++widenN;
        }
        EyeView eyes[2];
        for (int e = 0; e < 2; ++e) eyes[e] = eyeFromPose(mul(headWorld, eyeToHead[e]), proj[e]);
        if (r.foveationActive()) {
            // Where each eye looks, in its image: the gaze (eye tracked), else straight ahead through the lens.
            float go[3], gt[3];
            gazeOk = perf.foveation == 2 && loco.gaze(go, gt);
            // A blink or a lost track for a moment: where you were looking stays sharp (it jumping to the lens centre and
            // back showed); only after half a second without a gaze does it go to the centre.
            bool hold = false;
            if (gazeOk) gazeLost = std::chrono::steady_clock::time_point{};
            else if (perf.foveation == 2 && gazeSmooth[0][0] >= 0) {
                if (gazeLost == std::chrono::steady_clock::time_point{}) gazeLost = std::chrono::steady_clock::now();
                hold = std::chrono::steady_clock::now() - gazeLost < std::chrono::milliseconds(500);   // (the centres stay as they are)
            }
            for (int e = 0; e < 2 && !hold; ++e) {
                const Mat4 eyeT = mul(head, eyeToHead[e]);   // eye pose in standing space
                float d[3] = {0, 0, -1};                     // eye space: straight ahead
                if (gazeOk) {
                    const float wd[3] = {gt[0] - eyeT.m[12], gt[1] - eyeT.m[13], gt[2] - eyeT.m[14]};   // from this eye to the gaze point
                    for (int k = 0; k < 3; ++k) d[k] = eyeT.m[k * 4] * wd[0] + eyeT.m[k * 4 + 1] * wd[1] + eyeT.m[k * 4 + 2] * wd[2];   // R^T * dir
                }
                float px = r.width() * 0.5f, py = r.height() * 0.5f;
                if (d[2] < -1e-3f) {
                    const float* P = proj[e].m;
                    const float nx = (P[0] * d[0] + P[8] * d[2]) / -d[2], ny = (P[5] * d[1] + P[9] * d[2]) / -d[2];
                    px = (std::clamp(nx, -1.0f, 1.0f) * 0.5f + 0.5f) * r.width();
                    py = (std::clamp(ny, -1.0f, 1.0f) * 0.5f + 0.5f) * r.height();
                }
                // A light filter against tracker noise (saccades still land within a frame or two).
                if (gazeSmooth[e][0] < 0 || gazeW != r.width()) { gazeSmooth[e][0] = px; gazeSmooth[e][1] = py; }
                gazeSmooth[e][0] += (px - gazeSmooth[e][0]) * 0.6f;
                gazeSmooth[e][1] += (py - gazeSmooth[e][1]) * 0.6f;
                r.setFoveationCenter(static_cast<uint32_t>(e), gazeSmooth[e][0], gazeSmooth[e][1]);
            }
            gazeW = r.width();
        }
        float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
        // Settings > Animations off: the home holds still where it was (its shader clock and its baked loops).
        if (perf.animations == 0) { if (frozenT < 0) frozenT = t; t = frozenT; }
        else if (frozenT >= 0) { start += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<float>(t - frozenT)); t = frozenT; frozenT = -1; }
        {   // Clay / glTF loops are baked on the CPU here (HSL homes animate in their shaders on the running clock)
            const auto an = std::chrono::steady_clock::now();
            if (perf.animations) animTime += std::min(0.1f, std::chrono::duration<float>(an - animTick).count());
            animTick = an;
            if (animLength > 0 && animTime >= animLength) animTime = std::fmod(animTime, animLength);
            if (scene && scene->animate && !scene->animatedMeshes.empty()) {
                if (perf.animations || frozenT < 0 || frames < 2) scene->animate(animTime, scene->meshes);
                t = animTime;
            }
            animMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - an).count();
        }
        {   // the teleport arc, landing and seat markers, drawn into this frame (so they show in system mode too)
            guideVerts.clear();
            const float gt = std::chrono::duration<float>(frameNow - loopEpoch).count();
            if (perf.seatMarkers) buildGuide(loco.guide(), &headWorld.m[12], gt, guideVerts);
            else {                                   // only the seat you point at (or aim the arc on)
                LocoGuide g = loco.guide();
                g.seats.erase(std::remove_if(g.seats.begin(), g.seats.end(), [](const LocoGuide::Seat& st) { return !st.hot; }), g.seats.end());
                buildGuide(g, &headWorld.m[12], gt, guideVerts);
            }
            // Comfort vignette: how fast the rig (not your body) moves and turns this frame. Jumps (a teleport, a
            // snap turn, a seat) aren't motion you watch, so they don't count.
            const float dtv = std::min(0.05f, std::max(1e-4f, frameDt));
            const float rigYaw = std::atan2(-rig.m[8], rig.m[0]);
            float want = 0;
            if (haveLastRig) {
                const float dx = rig.m[12] - lastRig[12], dy = rig.m[13] - lastRig[13], dz = rig.m[14] - lastRig[14];
                const float move = std::sqrt(dx * dx + dz * dz + dy * dy * 0.25f);
                float dyaw = std::fabs(rigYaw - lastRigYaw);
                if (dyaw > 3.14159f) dyaw = 6.28318f - dyaw;
                if (move < 0.3f) want = std::max(want, std::clamp(move / dtv / 1.6f, 0.0f, 1.0f));
                if (dyaw < 0.3f) want = std::max(want, std::clamp(dyaw / dtv / 1.4f, 0.0f, 1.0f));
            }
            std::copy(rig.m, rig.m + 16, lastRig);
            lastRigYaw = rigYaw;
            haveLastRig = true;
            vignetteAmt += (want - vignetteAmt) * (1 - std::exp(-dtv * (want > vignetteAmt ? 10.0f : 4.0f)));
            if (perf.vignette > 0 && vignetteAmt > 0.01f) {
                const float* hw = headWorld.m;
                const guide::P eye{hw[12], hw[13], hw[14]}, f{-hw[8], -hw[9], -hw[10]}, u{hw[0], hw[1], hw[2]}, w{hw[4], hw[5], hw[6]};
                const float strong = perf.vignette >= 2 ? 1.0f : 0.0f;
                guide::vignette(guideVerts, eye, f, u, w, 0.95f - 0.35f * vignetteAmt - 0.15f * strong, 1.35f - 0.25f * vignetteAmt - 0.2f * strong,
                                std::min(1.0f, vignetteAmt * (0.75f + 0.25f * strong)));
            }
            // App spots, while a window of SteamVR's is carried (asked of SteamVR ten times a second)
            if (frameNow >= nextSpotPoll) {
                nextSpotPoll = frameNow + std::chrono::milliseconds(100);
                carryingWindow = !g_appSpots.empty() && spotLink.carrying();
                const int t = carryingWindow ? spotLink.target(spotFit) : -1;
                spotTarget = t >= 0 && t < static_cast<int>(g_appSpots.size()) ? t : -1;
            }
            {
                const float dt = std::max(1e-4f, frameDt);
                spotLit.resize(g_appSpots.size(), 0.0f);
                for (size_t i = 0; i < spotLit.size(); ++i)   // in in about 0.1 s, out in about 0.3 s
                    spotLit[i] += ((static_cast<int>(i) == spotTarget ? 1.0f : 0.0f) - spotLit[i]) * std::min(1.0f, dt * (static_cast<int>(i) == spotTarget ? 22.0f : 9.0f));
                spotPulse = std::fmod(spotPulse + dt / 1.4f, 1.0f);   // one breath each 1.4 s
                spotClock += dt;
                spotRect.resize(g_appSpots.size(), {0, 0, 0, 0});
                for (size_t i = 0; i < spotRect.size(); ++i) {   // the lit one's outline closes in round the window it'd take
                    const appspots::Spot& sp = g_appSpots[i];
                    const bool fit = static_cast<int>(i) == spotTarget && spotFit[0] > 0;
                    const float m = 0.03f;   // (the outline just outside the window's edge: 1.5 cm each side)
                    const std::array<float, 4> want = fit ? std::array<float, 4>{std::min(sp.w, spotFit[0] + m), std::min(sp.h, spotFit[1] + m), spotFit[2], spotFit[3]}
                                                          : std::array<float, 4>{sp.w, sp.h, 0, 0};
                    std::array<float, 4>& r = spotRect[i];
                    if (r[0] <= 0) r = want;
                    const float k = std::min(1.0f, dt * 14.0f);
                    for (int c = 0; c < 4; ++c) r[c] += (want[c] - r[c]) * k;
                }
                // shown only while a window is held: in quickly, and gone quickly once it's let go of
                spotsShown += ((carryingWindow ? 1.0f : 0.0f) - spotsShown) * std::min(1.0f, dt * (carryingWindow ? 12.0f : 10.0f));
                if (spotsShown < 0.01f && !carryingWindow) spotsShown = 0;
            }
            if (scene) appspots::draw(guideVerts, g_appSpots, spotsShown, spotLit, 0.5f - 0.5f * std::cos(spotPulse * 6.2831853f), spotRect, spotClock);
            r.setGuide(guideVerts);
            if (system && frameNow >= nextTheaterPoll) {
                nextTheaterPoll = frameNow + std::chrono::milliseconds(50);
                theaterWant = 0;
                if (vr::IVRSettings* vs = vr::VRSettings()) {
                    char b[16] = {};
                    vr::EVRSettingsError err = vr::VRSettingsError_None;
                    vs->GetString("framehome", "theater", b, sizeof b, &err);
                    const bool theater = err == vr::VRSettingsError_None && b[0] == '1';
                    char g[8] = {};
                    vs->GetString("framehome", "gamefocus", g, sizeof g, &err);
                    const bool gameFocus = err == vr::VRSettingsError_None && g[0] == '1';
                    if (!focusAsked.empty()) {   // the dashboard's answer to the sticks' click: a buzz if it did something
                        char done[48] = {};
                        vs->GetString("framehome", "focusdone", done, sizeof done, &err);
                        const std::string d = err == vr::VRSettingsError_None ? done : "";
                        if (d.size() == focusAsked.size() + 2 && d.compare(0, focusAsked.size(), focusAsked) == 0) {
                            if (d.back() == '1') loco.buzz(-1, 0.06f, 0.6f);
                            else LOG("both sticks: nothing to focus or let go of (no buzz)");
                            focusAsked.clear();
                        }
                    }
                    if (gameFocus != gameHasControls) LOG("controllers: %s", gameFocus ? "the game has them (sticks don't walk)" : "back to walking");
                    gameHasControls = gameFocus && perf.gameControls != 3;   // (Off: the sticks always walk)
                    if (theater) {
                        float bright = vs->GetFloat(vr::k_pch_SteamVR_Section, "envBrightnessTheater", &err);
                        if (err != vr::VRSettingsError_None || !std::isfinite(bright)) bright = 0;
                        theaterWant = std::clamp(0.4f * (1.0f - std::clamp(bright, -1.1f, 1.0f)), 0.0f, 0.9f);
                    }
                }
            }
            theaterDim += (theaterWant - theaterDim) * std::min(1.0f, frameDt * 3.0f);   // (about half a second)
            if (std::fabs(theaterWant - theaterDim) < 0.002f) theaterDim = theaterWant;
            r.setDim(theaterDim);
            // Walls hiding windows: the windows' places read ten times a second; the quads rebuilt when they move
            const bool masking = system && scene && perf.hideWindows && perf.worldWindows && r.windowMaskAvailable();   // (windows in the home's space only)
            if (masking && frameNow >= nextMaskPoll) {
                nextMaskPoll = frameNow + std::chrono::milliseconds(100);
                const std::string raw = appspots::Link::windows();
                if (raw != maskWindowsRaw) {
                    maskWindowsRaw = raw;
                    appspots::parseWindows(raw, maskWindows);
                }
            }
            if (!masking) { maskWindowsRaw.clear(); maskWindows.clear(); }
            appspots::windowMask(maskWindows, &headWorld.m[12], maskQuads, maskCut);   // (each frame: which side you're on)
            r.setWindowMask(maskQuads, maskCut, masking);
            maskFrames = masking ? std::min(maskFrames + 1, 1000) : 0;
            if (env.state()) {
                const uint32_t want = maskFrames > static_cast<int>(envshare::kSlots) + 1 ? 1u : 0u;   // (every slot drawn with it)
                if (env.state()->windowMask.load() != want) env.state()->windowMask = want;
            }
        }
        if (prof.on) prof.pre.add((envshare::nowNs() - frameStartNs) / 1e6);   // this frame's main-thread work before render()
        // System mode: the head pose read again inside render(), once the frame is recorded and the GPU is free for it,
        // for the same moment of light: the frame's view is that much newer (the CPU's work for the frame, and any wait
        // for the frame before, no longer age it). The rig, culling and the rest stay with the first read; the frame
        // is published with the pose it was drawn from. FH_NO_LATE_POSE=1: the first read only (A/B).
        static const bool latePoseOff = std::getenv("FH_NO_LATE_POSE") != nullptr;
        if (system && tracking && posePhotonNs && !latePoseOff)
            r.latePose = [&](EyeView out[2]) {
                const uint64_t nowL = envshare::nowNs();
                const float ahead = posePhotonNs > nowL ? (posePhotonNs - nowL) / 1e9f : 0.0f;
                vr::TrackedDevicePose_t lp[vr::k_unMaxTrackedDeviceCount]{};
                vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, ahead, lp, vr::k_unMaxTrackedDeviceCount);
                const vr::TrackedDevicePose_t& hp = lp[vr::k_unTrackedDeviceIndex_Hmd];
                if (!validHeadPose(hp)) return false;
                const Mat4 lh = fromHmd34(hp.mDeviceToAbsoluteTracking);
                // (a jump since the first read, e.g. tracking recentred: that frame keeps the first)
                const float dx = lh.m[12] - head.m[12], dy = lh.m[13] - head.m[13], dz = lh.m[14] - head.m[14];
                if (dx * dx + dy * dy + dz * dz > 0.05f * 0.05f) return false;
                // The two reads target the same display time. Reject an abrupt rotation between them too.
                float rotationTrace = 0.0f;
                for (int axis = 0; axis < 3; ++axis)
                    for (int component = 0; component < 3; ++component)
                        rotationTrace += head.m[axis * 4 + component] * lh.m[axis * 4 + component];
                if (rotationTrace < 2.88f) return false;   // approximately 20 degrees
                head = lh;
                const Mat4 hw = mul(rig, head);
                for (int e = 0; e < 2; ++e) out[e] = eyeFromPose(mul(hw, eyeToHead[e]), proj[e]);
                return true;
            };
        r.render(eyes, t);
        r.latePose = nullptr;
        if (r.deviceLost()) {   // a GPU reset (a hang anywhere on the GPU) took the device: start again with a new one
            LOG("the GPU was reset and this process lost its device: restarting");
            restart = lostDevice = true;
            running = false;
            break;
        }
        statCpu += (envshare::nowNs() - frameStartNs) / 1e6;
        ++statFrames;
        if (dbg.shot != shotSeen) {   // Debug > Save a Picture: the left eye as it was just drawn, to logs/
            shotSeen = dbg.shot;
            // The clock set back since the start (a fast clock corrected after boot): the start moves back with it,
            // or every request would look older than it.
            if (const long t = static_cast<long>(std::time(nullptr)); t < startedAt) startedAt = t;
            std::vector<u8> px;
            if (dbg.shot >= startedAt && r.readback(0, px) && px.size() >= static_cast<size_t>(r.width()) * r.height() * 4) {
                char name[64];
                const std::time_t tt = std::time(nullptr);
                std::strftime(name, sizeof name, "frame-%Y%m%d-%H%M%S.png", std::localtime(&tt));
                const std::string path = (rootDir() / "logs" / name).string();
                std::error_code ec;
                fs::create_directories(rootDir() / "logs", ec);
                const bool ok = stbi_write_png(path.c_str(), static_cast<int>(r.width()), static_cast<int>(r.height()), 4, px.data(), static_cast<int>(r.width() * 4)) != 0;
                LOG("debug: picture %s %s", path.c_str(), ok ? "saved" : "couldn't be saved");
            }
        }

        if (system) {
            // Hand the frame to the compositor layer as soon as the GPU has finished it, with the eye poses it was
            // rendered from (publishing it only after the next frame's render() cost a whole refresh of latency).
            float vpOut[2][16], eyeOut[2][3];
            for (int e = 0; e < 2; ++e) {
                const Mat4 eyeT = mul(head, eyeToHead[e]);   // tracking space
                Mat4 rot = rigidInverse(eyeT);
                rot.m[12] = rot.m[13] = rot.m[14] = 0;
                const Mat4 vp = mul(proj[e], rot);
                std::memcpy(vpOut[e], vp.m, sizeof vpOut[e]);
                for (int k = 0; k < 3; ++k) eyeOut[e][k] = eyeT.m[12 + k];
            }
            if (r.hasFrameSerial()) {
                Publisher::Job j;
                j.serial = r.frameSerial();
                j.slot = r.exportSlot;
                std::memcpy(j.vp, vpOut, sizeof j.vp);
                std::memcpy(j.eye, eyeOut, sizeof j.eye);
                j.startNs = frameStartNs;
                j.target = frameTarget;
                j.motion = motion;
                publisher.push(j);
            } else {                                     // no timeline semaphores: wait here
                r.waitFrame();
                env.publish(r.exportSlot, vpOut, eyeOut, motion);
                const uint64_t pubNs = envshare::nowNs();
                published(pubNs, (pubNs - frameStartNs) / 1e6, frameTarget && pubNs > frameTarget);
            }
        }
        for (int e = 0; e < 2 && !system; ++e) {
            vr::VRVulkanTextureArrayData_t vk = {};
            vk.m_nImage = reinterpret_cast<uint64_t>(r.colorImage());
            vk.m_pDevice = r.device();
            vk.m_pPhysicalDevice = r.physicalDevice();
            vk.m_pInstance = r.instance();
            vk.m_pQueue = r.queue();
            vk.m_nQueueFamilyIndex = r.queueFamily();
            vk.m_nWidth = r.width();
            vk.m_nHeight = r.height();
            vk.m_nFormat = VK_FORMAT_R8G8B8A8_SRGB;
            vk.m_nSampleCount = 1;
            vk.m_unArrayIndex = static_cast<uint32_t>(e);
            vk.m_unArraySize = 2;
            vr::Texture_t tex = {&vk, vr::TextureType_Vulkan, vr::ColorSpace_Auto};
            vr::EVRCompositorError ce = vr::VRCompositor()->Submit(e == 0 ? vr::Eye_Left : vr::Eye_Right, &tex, nullptr,
                                                                   vr::Submit_VulkanTextureWithArrayData);
            if (ce != vr::VRCompositorError_None && frames < 3) LOG("Submit(eye %d): %d", e, static_cast<int>(ce));
        }
        const bool gpuNew = r.gpuResults() != gpuSeen;
        if (gpuNew) { gpuSeen = r.gpuResults(); gpuSum += r.lastGpuMs(); ++gpuN; gpuWindow.add(r.lastGpuMs()); statGpu += r.lastGpuMs(); ++statGpuN; }
        {
            const auto le = std::chrono::steady_clock::now();
            const double loopMs = std::chrono::duration<double, std::milli>(le - loopStart).count();
            lastLoopMs = loopMs;
            if (fade >= 0.99f && loopMs > 1.5 * 1000.0 / hz * frameStride) { ++statHitchShown; ++tuneLate; }   // a frame you could see, late (stuttered)
            if (fade >= 0.99f) ++tuneFrames;
            prof.frame(r, loopMs, animMs, r.lastGpuMs(), gpuNew);
            loopStart = le;
            prof.report(system ? (uploading ? "system(loading)" : "system") : "scene");
        }
        if (++frames == 1) LOG("first frame submitted");
        if (frames % 5400 == 0) LOG("%llu frames", static_cast<unsigned long long>(frames));   // alive (about once a minute)
    }
    floatingWindows.close();
    worldApps.close();
    if (quitAsked && !restart) {   // SteamVR wants the scene for a game (or room setup) now, and kills a home that takes
                                   // more than 5 s: off SteamVR at once, no waiting for a load under way; the system frees
                                   // the rest.
        vr::VR_Shutdown();
        LOG("quit: SteamVR asked for the scene");
        std::fflush(stderr);
        std::_Exit(0);
    }
    if (worker.joinable()) worker.join();
    if (soundJob.joinable()) soundJob.join();
    publisher.finish();
    // SteamVR first: its client holds our Vulkan device for the frames it composited, and cleaning up after a
    // device we'd already destroyed crashed every exit (game launches, restarts).
    vr::VR_Shutdown();
    if (system) env.release(r);
    r.shutdown();
    if (restart && lostDevice && system) {   // a GPU reset: ended with kLostDeviceExit, and the panel starts a new one. It
                                             // counts these as crashes: a home that resets the GPU each time it's drawn
                                             // (a looping shader) leaves Aurora showing rather than a restart loop.
        LOG("the GPU was reset: ending (the panel starts Frame Home again)");
        std::fflush(stderr);
        return kLostDeviceExit;
    }
    if (restart) {   // settings that build the renderer differently: start again as the same program (SteamVR
                     // knows it by its path, so it's still the environment)
        if (lostDevice) std::this_thread::sleep_for(std::chrono::seconds(2));   // (a GPU still resetting: not straight back into it)
        LOG("restarting %s", lostDevice ? "with a new GPU device" : "with the new settings");
        std::fflush(stderr);
        homeos::setEnv("FH_RESTARTED", "1");
#ifdef _WIN32
        // (restartSelf ends with exit(), which skips the guard's destructor: let go of the mutex and the pid file
        // here, or the new copy finds the mutex still held and steps aside, leaving no renderer)
        if (systemGuard.held) { std::error_code ec; fs::remove(systemGuard.pidFile, ec); systemGuard.held = false; }
        if (systemGuard.mutex) { ReleaseMutex(systemGuard.mutex); CloseHandle(systemGuard.mutex); systemGuard.mutex = nullptr; }
#endif
        homeos::restartSelf();
    }
    return 0;
}

int runRegister(const char* manifest) {
    vr::EVRInitError ierr = vr::VRInitError_None;
    vr::VR_Init(&ierr, vr::VRApplication_Utility);
    if (ierr != vr::VRInitError_None) { LOG("VR_Init: %s", vr::VR_GetVRInitErrorAsEnglishDescription(ierr)); return 1; }
    int rc = 1;
    std::error_code ec;
    if (fs::exists(manifest, ec)) {
        const std::string full = fs::absolute(manifest, ec).u8string();
        vr::EVRApplicationError ae = vr::VRApplications()->AddApplicationManifest(full.c_str(), false);
        LOG("AddApplicationManifest(%s): %s", full.c_str(), vr::VRApplications()->GetApplicationsErrorNameFromEnum(ae));
        rc = ae == vr::VRApplicationError_None ? 0 : 1;
    } else {
        LOG("no such manifest: %s", manifest);
    }
    vr::VR_Shutdown();
    return rc;
}

// SteamVR's own settings that a PC install changes (steamvr section), kept in <root>/steamvr-before.json the first
// time so an uninstall puts back exactly what was there.
struct SteamVrBefore { bool homeApp = false, dome = false; int envMode = 1; std::string background; float camHeight = 1.6f, domeRadius = 0; };
void saveSteamVrBefore() {
    const fs::path f = rootDir() / "steamvr-before.json";
    std::error_code ec;
    if (fs::exists(f, ec)) return;                   // (already saved: what was there before Frame Home, not since)
    vr::IVRSettings* s = vr::VRSettings();
    vr::EVRSettingsError se = vr::VRSettingsError_None;
    char bg[2048] = {};
    s->GetString(vr::k_pch_SteamVR_Section, "background", bg, sizeof bg, &se);
    std::string esc;
    for (const char* c = bg; *c; ++c) { if (*c == '\\' || *c == '"') esc += '\\'; esc += *c; }
    char j[4096];
    std::snprintf(j, sizeof j, "{\"enableHomeApp\": %s, \"environmentMode\": %d, \"background\": \"%s\", \"backgroundUseDomeProjection\": %s, "
                               "\"backgroundCameraHeight\": %.3f, \"backgroundDomeRadius\": %.3f}\n",
                  s->GetBool(vr::k_pch_SteamVR_Section, "enableHomeApp", &se) ? "true" : "false", s->GetInt32(vr::k_pch_SteamVR_Section, "environmentMode", &se),
                  esc.c_str(), s->GetBool(vr::k_pch_SteamVR_Section, "backgroundUseDomeProjection", &se) ? "true" : "false",
                  s->GetFloat(vr::k_pch_SteamVR_Section, "backgroundCameraHeight", &se), s->GetFloat(vr::k_pch_SteamVR_Section, "backgroundDomeRadius", &se));
    fs::create_directories(rootDir(), ec);
    if (FILE* o = homeos::openFile(f, "w")) { std::fputs(j, o); std::fclose(o); }
}
void restoreSteamVrBefore() {
    const fs::path f = rootDir() / "steamvr-before.json";
    std::error_code ec;
    SteamVrBefore b;
    try {
        const tinyjson::Value d = tinyjson::parse(readText(f));
        b.homeApp = d["enableHomeApp"].boolVal; b.envMode = static_cast<int>(d["environmentMode"].asFloat()); b.background = d["background"].asString();
        b.dome = d["backgroundUseDomeProjection"].boolVal; b.camHeight = d["backgroundCameraHeight"].asFloat(); b.domeRadius = d["backgroundDomeRadius"].asFloat();
    } catch (...) {}                                  // (none saved: SteamVR's defaults)
    vr::IVRSettings* s = vr::VRSettings();
    vr::EVRSettingsError se = vr::VRSettingsError_None;
    s->SetBool(vr::k_pch_SteamVR_Section, "enableHomeApp", b.homeApp, &se);
    s->SetInt32(vr::k_pch_SteamVR_Section, "environmentMode", b.envMode, &se);
    s->SetString(vr::k_pch_SteamVR_Section, "background", b.background.c_str(), &se);
    s->SetBool(vr::k_pch_SteamVR_Section, "backgroundUseDomeProjection", b.dome, &se);
    s->SetFloat(vr::k_pch_SteamVR_Section, "backgroundCameraHeight", b.camHeight, &se);
    s->SetFloat(vr::k_pch_SteamVR_Section, "backgroundDomeRadius", b.domeRadius, &se);
    fs::remove(f, ec);
    fs::remove_all(rootDir() / "background", ec);
}

// Makes Frame Home SteamVR's environment: registers it under the home-app key and turns the home app on,
// so vrserver starts it whenever no game is running (and again after one quits). --uninstall reverts both.
// Frame Home takes SteamVR's home-app slot (openvr.tool.steamvr_environments): SteamVR itself runs it as the
// headset's environment whenever no game is running — not a game, not an extra app — and brings it back when a game
// quits. The manifest is written first; with SteamVR not running this returns 3 and the installer (install.sh)
// registers it in SteamVR's config files instead.
int runInstall(bool install) {
    const fs::path manifest = rootDir() / "frame-home.vrmanifest";
    std::string self;
    if (install) {
        self = homeos::selfPath().string();
        if (self.empty()) { LOG("cannot find my own path"); return 1; }
        // The installed copy is what SteamVR runs. The installer runs this from its own folder on purpose: SteamVR
        // knows apps by binary path, and the installed path would make this process pass for the running home.
        std::error_code ec;
        const fs::path installed = rootDir() / "bin" / homeos::exeName("frame-home");
        if (fs::exists(installed, ec)) self = installed.string();
        fs::create_directories(homeos::envs(), ec);
        std::string json = self;                     // (JSON: a Windows path's backslashes doubled)
        for (size_t at = 0; (at = json.find('\\', at)) != std::string::npos; at += 2) json.insert(at, 1, '\\');
        std::ofstream m(manifest);
        m << "{\n  \"source\": \"builtin\",\n  \"applications\": [ {\n"
          << "    \"app_key\": \"" << kHomeAppKey << "\",\n"
          << "    \"launch_type\": \"binary\",\n"
          << "    \"binary_path_linux\": \"" << json << "\",\n"
          << "    \"binary_path_linux_arm\": \"" << json << "\",\n"
          << "    \"binary_path_windows\": \"" << json << "\",\n"
          << "    \"arguments\": \"\",\n"
          << "    \"is_dashboard_overlay\": false,\n"
          // The environment, not an app: kept out of SteamVR's app lists and its dock.
          << "    \"is_hidden\": true,\n"
          << "    \"is_internal\": true,\n"
          << "    \"strings\": { \"en_us\": { \"name\": \"Frame Home\",\n"
          << "      \"description\": \"Meta homes as SteamVR's environment\" } }\n"
          << "  } ]\n}\n";
    }
    if (!homeos::steamVrRunning()) { LOG("SteamVR isn't running: the installer registers Frame Home in its config files"); return 3; }
    vr::EVRInitError ierr = vr::VRInitError_None;
    vr::VR_Init(&ierr, vr::VRApplication_Utility);
    if (ierr != vr::VRInitError_None) { LOG("VR_Init: %s (SteamVR not running)", vr::VR_GetVRInitErrorAsEnglishDescription(ierr)); return 3; }
    int rc = 0;
    vr::EVRSettingsError se = vr::VRSettingsError_None;
    if (install) {
        if (vr::VRApplications()->IsApplicationInstalled(kHomeAppKey)) {
            char path[4096] = {};
            vr::EVRApplicationError pe = vr::VRApplicationError_None;
            vr::VRApplications()->GetApplicationPropertyString(kHomeAppKey, vr::VRApplicationProperty_BinaryPath_String, path, sizeof path, &pe);
            if (std::string(path) != self) LOG("replacing the existing environment app (%s)", path);
        }
        vr::EVRApplicationError ae = vr::VRApplications()->AddApplicationManifest(manifest.u8string().c_str(), false);
        LOG("AddApplicationManifest(%s): %s", manifest.u8string().c_str(), vr::VRApplications()->GetApplicationsErrorNameFromEnum(ae));
        if (ae != vr::VRApplicationError_None) rc = 1;
        // An older Frame Home still running: replace it with the installed one.
        const bool replaced = !homeos::runningCopies("frame-home").empty();
        homeos::stopCopies("frame-home");
        const bool wasEnabled = vr::VRSettings()->GetBool(vr::k_pch_SteamVR_Section, "enableHomeApp");
#ifdef _WIN32
        // A Windows PC: SteamVR's classic environment (its background: the panel makes it a picture of the home)
        // instead of Aurora, for the moments before Frame Home draws.
        saveSteamVrBefore();
        vr::VRSettings()->SetInt32(vr::k_pch_SteamVR_Section, "environmentMode", 0, &se);
#endif
        vr::VRSettings()->SetBool(vr::k_pch_SteamVR_Section, "enableHomeApp", true, &se);
        // Turning the setting on makes SteamVR start the home app itself; when it was already on, start it now
        // unless a game is running (SteamVR brings the home back when the game quits).
        homeos::sleepMs(1500);
        if ((wasEnabled || replaced) && homeos::runningCopies("frame-home").empty() &&
            vr::VRApplications()->GetSceneApplicationState() == vr::EVRSceneApplicationState_None) {
            const vr::EVRApplicationError le = vr::VRApplications()->LaunchApplication(kHomeAppKey);
            LOG("start: %s", vr::VRApplications()->GetApplicationsErrorNameFromEnum(le));
        }
    } else {
#ifdef _WIN32
        restoreSteamVrBefore();                      // the settings as they were before Frame Home
#else
        vr::VRSettings()->SetBool(vr::k_pch_SteamVR_Section, "enableHomeApp", false, &se);
#endif
        std::error_code ec;
        if (fs::exists(manifest, ec)) {
            vr::EVRApplicationError ae = vr::VRApplications()->RemoveApplicationManifest(manifest.u8string().c_str());
            LOG("RemoveApplicationManifest: %s", vr::VRApplications()->GetApplicationsErrorNameFromEnum(ae));
            fs::remove(manifest, ec);                // (the panel takes SteamVR's settings in hand only while this is here)
        }
        // Close a running Frame Home so SteamVR's own environment comes back.
        homeos::stopCopies("frame-home");
    }
    if (se != vr::VRSettingsError_None) { LOG("settings error %d", static_cast<int>(se)); rc = 1; }
    LOG("%s", rc ? "failed" : install ? "Frame Home is now the environment" : "SteamVR's environment restored");
    vr::VR_Shutdown();
    return rc;
}

}  // namespace

int main(int argc, char** argv) {
    homeos::logCrashes();
#ifdef __linux__
    // Turnip (the headset's driver): its low-resolution depth (LRZ) lives in the depth image's own memory, so the
    // whole multisampled depth image (about 90 MB at the headset's size) gets real memory where it would otherwise
    // stay on-chip. Measured on the headset no faster with it (our homes draw little that's hidden), so it's off;
    // FH_LRZ=1 keeps it. (Read when the driver starts: set before any Vulkan call; other drivers ignore it.)
    if (!std::getenv("FH_LRZ")) {
        const char* had = std::getenv("TU_DEBUG");
        const std::string want = had && *had ? std::string(had) + ",nolrz" : std::string("nolrz");
        if (!had || !std::strstr(had, "nolrz")) setenv("TU_DEBUG", want.c_str(), 1);
    }
#endif
#ifdef _WIN32
    // A GUI-subsystem build (no console window) has nowhere for the tool modes (--snapshot, --panorama, --bench) to
    // print; send their messages to the log instead. runVr reopens it afresh for the environment itself.
    if (!homeos::stderrIsTerminal()) {
        std::error_code ec;
        fs::create_directories(rootDir() / "logs", ec);
        homeos::reopenStderr(rootDir() / "logs" / "frame-home.log", "a");
    }
#endif
#ifdef FH_USE_VOLK
    if (volkInitialize() != VK_SUCCESS) { std::fprintf(stderr, "frame-home: no Vulkan on this system\n"); return 1; }
#endif
    std::string snapshot, panorama;
    std::vector<std::string> apks;                   // footprint [+ vista]
    bool list = false, fromSpawn = false, bench = false, unpaced = false;
    float cam[5] = {0, 1.6f, 0, 0, 0};
    uint32_t size = 1024, sizeH = 0;
    double benchSeconds = 20;
    float benchHz = 120;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--register" && i + 1 < argc) return runRegister(argv[++i]);
        if (a == "--hidden-area") {   // what of each eye's image the lens never shows (SteamVR's hidden area mesh)
            vr::EVRInitError ierr = vr::VRInitError_None;
            vr::VR_Init(&ierr, vr::VRApplication_Utility);
            if (ierr != vr::VRInitError_None) { LOG("VR_Init: %s", vr::VR_GetVRInitErrorAsEnglishDescription(ierr)); return 3; }
            for (int e = 0; e < 2; ++e) {
                const vr::HiddenAreaMesh_t m = vr::VRSystem()->GetHiddenAreaMesh(e ? vr::Eye_Right : vr::Eye_Left, vr::k_eHiddenAreaMesh_Standard);
                double area = 0;
                for (uint32_t t = 0; t < m.unTriangleCount; ++t) {
                    const vr::HmdVector2_t* v = m.pVertexData + t * 3;
                    area += std::abs((v[1].v[0] - v[0].v[0]) * (v[2].v[1] - v[0].v[1]) - (v[2].v[0] - v[0].v[0]) * (v[1].v[1] - v[0].v[1])) * 0.5;
                }
                std::printf("eye %d: %u triangles, %.1f%% of the image hidden\n", e, m.unTriangleCount, area * 100);
            }
            vr::VR_Shutdown();
            return 0;
        }
        if (a == "--version") { std::printf("frame-home %s, scene format %u\n", __DATE__, kSceneBakeVersion); return 0; }
        if (a == "--install") return runInstall(true);
        if (a == "--uninstall") return runInstall(false);
        if (a == "--list") list = true;
        else if (a == "--panorama" && i + 1 < argc) panorama = argv[++i];
        else if (a == "--snapshot" && i + 1 < argc) snapshot = argv[++i];
        else if (a == "--spawn") fromSpawn = true;
        else if (a == "--cam" && i + 1 < argc) std::sscanf(argv[++i], "%f,%f,%f,%f,%f", &cam[0], &cam[1], &cam[2], &cam[3], &cam[4]);
        else if (a == "--size" && i + 1 < argc) {   // N, or WxH (--bench)
            unsigned sw = 0, sh = 0;
            const int got = std::sscanf(argv[++i], "%ux%u", &sw, &sh);
            size = sw;
            sizeH = got == 2 ? sh : 0;
        }
        else if (a == "--bench") bench = true;
        else if (a == "--seconds" && i + 1 < argc) benchSeconds = std::atof(argv[++i]);
        else if (a == "--hz" && i + 1 < argc) benchHz = static_cast<float>(std::atof(argv[++i]));
        else if (a == "--unpaced") unpaced = true;
        else apks.push_back(a);
    }
    if (list && !apks.empty()) {                     // every mesh in a home: index, kind, name, shader
        {
            HslScene scene;
            std::string err;
            if (!loadHslScene(apks, scene, err)) { LOG("%s", err.c_str()); return 1; }
            for (size_t m = 0; m < scene.meshes.size(); ++m) {
                const MeshData& md = scene.meshes[m];
                std::printf("%3zu overlay=%d sky=%d tex=%ux%u verts=%u uv2=%zu lm=%d %s | %s\n", m, static_cast<int>(md.overlayKind),
                            md.isSkybox, md.hasTexture ? md.texW : 0, md.hasTexture ? md.texH : 0, md.nVerts, md.uvs2.size() / 2,
                            md.hasLightmap, md.name.c_str(), md.shaderPath.c_str());
                if (md.isSkybox && md.hasTexture && std::getenv("FH_DUMP_SKY")) {
                    std::ofstream f(std::getenv("FH_DUMP_SKY"), std::ios::binary);
                    f << "P6\n" << md.texW << " " << md.texH << "\n255\n";
                    for (size_t p = 0; p + 3 < md.texRGBA.size(); p += 4) f.write(reinterpret_cast<const char*>(&md.texRGBA[p]), 3);
                    // cube UVs: where each corner samples
                    for (u32 v = 0; v < md.nVerts && v < 24; ++v)
                        std::printf("    v%u pos (%.2f %.2f %.2f) uv (%.3f %.3f)\n", v, md.positions[v * 3], md.positions[v * 3 + 1],
                                    md.positions[v * 3 + 2], v * 2 + 1 < md.uvs.size() ? md.uvs[v * 2] : -1.f,
                                    v * 2 + 1 < md.uvs.size() ? md.uvs[v * 2 + 1] : -1.f);
                }
            }
            return 0;
        }
    }
    if (bench) {
        if (apks.empty()) { std::fprintf(stderr, "usage: frame-home --bench <footprint.apk> [vista.apk] [--seconds N] [--size WxH] [--hz N] [--unpaced]\n"); return 2; }
        const bool given = std::any_of(argv + 1, argv + argc, [](const char* x) { return std::strcmp(x, "--size") == 0; });
        return runBench(apks, benchSeconds, given ? size : 0, given ? (sizeH ? sizeH : size) : 0, benchHz, unpaced);
    }
    if (!panorama.empty() && !apks.empty()) return runPanorama(panorama, apks, cam, size >= 512 ? size : 8192, fromSpawn);
    if (!snapshot.empty()) {
        if (apks.empty()) {
            std::fprintf(stderr, "usage: frame-home --snapshot out.ppm [--cam x,y,z,yaw,pitch] [--size N] <footprint.apk> [vista.apk]\n");
            return 2;
        }
        return runSnapshot(snapshot, apks, cam, size, fromSpawn);
    }
    if (std::getenv("FH_SYSTEM") || (argc > 1 && std::string(argv[1]) == "--system")) return runVr({}, true);
    return runVr(apks);                              // no home given: environment mode
}
