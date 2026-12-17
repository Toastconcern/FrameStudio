#pragma once

// Floating windows: every app or game window Gamescope shows becomes a panel of Frame Home's own, placed in the home's
// world. It stays where it was put while you walk, turn or teleport (it doesn't follow you). The row under it: the
// handle moves it (point, hold the trigger, move the controller), Dock gives it back to SteamVR (its own window, control
// row and taskbar; a Float button beside that window floats it again where it is), Pin opens the app there again with
// this home, and Close closes the app's window.
// Where each app's window was is kept per home (window-places.json); pinned apps are app-pins.json.
//
// SteamVR lets only an overlay's owner move it, so Gamescope's own window for the app can't be placed. Instead the
// app's X window is tagged with STEAM_GAMESCOPE_VROVERLAY_TARGET: Gamescope draws its frames into our overlay (and no
// longer shows its own). Clicks and scrolls on the panel go to the app through XTest.
//
// Off unless <root>/frame-windows exists: by default every window is SteamVR's own, kept in the world by the anchor.

#include <openvr.h>

#include "world_apps.h"
#include "home_platform.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#if defined(__linux__) && __has_include(<xcb/xcb.h>) && __has_include(<xcb/xtest.h>)
#define FH_FLOATING_WINDOWS 1
#include <dlfcn.h>
#include <xcb/xcb.h>
#include <xcb/xtest.h>
#endif

namespace floating {

using M = vr::HmdMatrix34_t;

inline M mul(const M& a, const M& b) {
    M r{};
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 4; ++col) {
            float v = col == 3 ? a.m[row][3] : 0;
            for (int i = 0; i < 3; ++i) v += a.m[row][i] * b.m[i][col];
            r.m[row][col] = v;
        }
    return r;
}

inline M inverse(const M& a) {   // rigid (rotation + translation)
    M r{};
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col) r.m[row][col] = a.m[col][row];
    for (int row = 0; row < 3; ++row)
        r.m[row][3] = -(r.m[row][0] * a.m[0][3] + r.m[row][1] * a.m[1][3] + r.m[row][2] * a.m[2][3]);
    return r;
}

inline M fromRig(const float rig[16]) {   // Frame Home's column-major worldFromTracking
    M r{};
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 4; ++col) r.m[row][col] = rig[col * 4 + row];
    return r;
}

// Standing at `pos`, upright, its face (+Z) turned to `look` (only round the vertical).
inline M facing(const float pos[3], const float look[3]) {
    float zx = look[0] - pos[0], zz = look[2] - pos[2];
    const float len = std::hypot(zx, zz);
    if (!(len > 1e-3f)) { zx = 0; zz = 1; } else { zx /= len; zz /= len; }
    return {{{zz, 0, zx, pos[0]}, {0, 1, 0, pos[1]}, {-zx, 0, zz, pos[2]}}};
}

inline bool differs(const M& a, const M& b) {
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 4; ++col)
            if (std::abs(a.m[row][col] - b.m[row][col]) > 0.0002f) return true;
    return false;
}

// Whether a controller's laser is on an overlay (any app's: reading where it is needs no ownership). The laser starts
// at the controller model's "tip", which on the Frame's controllers is angled from the controller's own forward.
class Lasers {
public:
    bool hits(vr::VROverlayHandle_t target) { return hit(target, 0) || hit(target, 1); }
    // One hand's laser (0 right, 1 left: Locomotion's numbering) on the overlay.
    bool hit(vr::VROverlayHandle_t target, int locoHand) { float d; M t; return cast(target, locoHand, d, t); }
    // ...and how far along it, and the laser's start (tracking space; it points down its -Z).
    bool cast(vr::VROverlayHandle_t target, int locoHand, float& distance, M& tipOut) {
        if (!target || !vr::VROverlay()) return false;
        M tipPose{};
        if (!aim(locoHand, tipPose)) return false;
        vr::VROverlayIntersectionParams_t ray{};
        ray.eOrigin = vr::TrackingUniverseStanding;
        for (int i = 0; i < 3; ++i) {
            ray.vSource.v[i] = tipPose.m[i][3];
            ray.vDirection.v[i] = -tipPose.m[i][2];
        }
        vr::VROverlayIntersectionResults_t result{};
        if (!vr::VROverlay()->ComputeOverlayIntersection(target, &ray, &result)) return false;
        distance = result.fDistance;
        tipOut = tipPose;
        return true;
    }
    // A hand's laser start now, predicted to when the next frame shows (what you see, not what was).
    bool aim(int locoHand, M& tipPose, float predict = 0) {
        const auto now = std::chrono::steady_clock::now();
        vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
        vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, predict, poses, vr::k_unMaxTrackedDeviceCount);
        const int hand = locoHand == 0 ? 1 : 0;   // (tips_: 0 left, 1 right)
        const auto device = vr::VRSystem()->GetTrackedDeviceIndexForControllerRole(
            hand == 0 ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
        if (device >= vr::k_unMaxTrackedDeviceCount || !poses[device].bPoseIsValid) return false;
        tipPose = mul(poses[device].mDeviceToAbsoluteTracking, tip(hand, device, now));
        return true;
    }
private:
    struct Tip { vr::TrackedDeviceIndex_t device = vr::k_unTrackedDeviceIndexInvalid; M local = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
                 std::chrono::steady_clock::time_point retry{}; };
    Tip tips_[2];
    M tip(int hand, vr::TrackedDeviceIndex_t device, std::chrono::steady_clock::time_point now) {
        Tip& t = tips_[hand];
        if (t.device != device) { t = Tip{}; t.device = device; }
        if (now >= t.retry) {
            t.retry = now + std::chrono::seconds(2);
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
                t.local = component.mTrackingToComponentLocal;
        }
        return t.local;
    }
};

// What the controllers did this frame (0 right hand, 1 left): Frame Home reads them (its own actions, and SteamVR's
// button events, which come also while a window has the laser).
struct Hands {
    bool gripDown[2] = {false, false}, gripUp[2] = {false, false}, triggerUp[2] = {false, false};
    float rightX = 0, rightY = 0;   // the right stick
    float dt = 0;                   // seconds since the last update
    float predict = 0;              // seconds until this frame shows
};

#ifdef FH_FLOATING_WINDOWS

// libxcb is loaded when there is a Gamescope, so Frame Home needs no X libraries anywhere else.
struct Xcb {
    void* lib = nullptr;
    void* test = nullptr;
#define FH_XCB(name) decltype(&::name) name = nullptr;
    FH_XCB(xcb_connect) FH_XCB(xcb_disconnect) FH_XCB(xcb_connection_has_error) FH_XCB(xcb_flush)
    FH_XCB(xcb_get_setup) FH_XCB(xcb_setup_roots_iterator)
    FH_XCB(xcb_intern_atom) FH_XCB(xcb_intern_atom_reply)
    FH_XCB(xcb_get_property) FH_XCB(xcb_get_property_reply) FH_XCB(xcb_get_property_value) FH_XCB(xcb_get_property_value_length)
    FH_XCB(xcb_change_property) FH_XCB(xcb_delete_property)
    FH_XCB(xcb_get_geometry) FH_XCB(xcb_get_geometry_reply)
    FH_XCB(xcb_translate_coordinates) FH_XCB(xcb_translate_coordinates_reply)
    FH_XCB(xcb_query_tree) FH_XCB(xcb_query_tree_reply) FH_XCB(xcb_query_tree_children) FH_XCB(xcb_query_tree_children_length)
    FH_XCB(xcb_send_event)
    FH_XCB(xcb_test_fake_input)
#undef FH_XCB

    bool load() {
        lib = ::dlopen("libxcb.so.1", RTLD_NOW | RTLD_LOCAL);
        test = ::dlopen("libxcb-xtest.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!lib || !test) return false;
        bool ok = true;
#define FH_XCB(name) ok &= (name = reinterpret_cast<decltype(name)>(::dlsym(lib, #name))) != nullptr;
        FH_XCB(xcb_connect) FH_XCB(xcb_disconnect) FH_XCB(xcb_connection_has_error) FH_XCB(xcb_flush)
        FH_XCB(xcb_get_setup) FH_XCB(xcb_setup_roots_iterator)
        FH_XCB(xcb_intern_atom) FH_XCB(xcb_intern_atom_reply)
        FH_XCB(xcb_get_property) FH_XCB(xcb_get_property_reply) FH_XCB(xcb_get_property_value) FH_XCB(xcb_get_property_value_length)
        FH_XCB(xcb_change_property) FH_XCB(xcb_delete_property)
        FH_XCB(xcb_get_geometry) FH_XCB(xcb_get_geometry_reply)
        FH_XCB(xcb_translate_coordinates) FH_XCB(xcb_translate_coordinates_reply)
        FH_XCB(xcb_query_tree) FH_XCB(xcb_query_tree_reply) FH_XCB(xcb_query_tree_children) FH_XCB(xcb_query_tree_children_length)
        FH_XCB(xcb_send_event)
#undef FH_XCB
        ok &= (xcb_test_fake_input = reinterpret_cast<decltype(xcb_test_fake_input)>(::dlsym(test, "xcb_test_fake_input"))) != nullptr;
        return ok;
    }
};

class Windows {
public:
    Windows() = default;
    Windows(const Windows&) = delete;
    Windows& operator=(const Windows&) = delete;
    ~Windows() { close(); }

    bool open(const std::filesystem::path& root, bool wanted = false) {
        if (!std::getenv("GAMESCOPE_WAYLAND_DISPLAY")) return false;
        std::error_code ec;
        if (!wanted && !std::filesystem::exists(root / "frame-windows", ec)) {
            std::fprintf(stderr, "[frame-home] floating windows: off (SteamVR's own windows; touch frame-windows for these)\n");
            return false;
        }
        overlay_ = vr::VROverlay();
        if (!overlay_ || !x_.load()) {
            std::fprintf(stderr, "[frame-home] floating windows: no libxcb/libxcb-xtest\n");
            overlay_ = nullptr;
            return false;
        }
        for (const char* name : {":0", ":1", ":2", ":3"}) {
            Display d;
            d.c = x_.xcb_connect(name, nullptr);
            if (!d.c || x_.xcb_connection_has_error(d.c)) {
                if (d.c) x_.xcb_disconnect(d.c);
                continue;
            }
            d.root = x_.xcb_setup_roots_iterator(x_.xcb_get_setup(d.c)).data->root;
            const auto pid = cardinals(d, d.root, atom(d, "GAMESCOPE_PID"));
            if (pid.empty() || (gamescopePid_ && pid[0] != gamescopePid_)) { x_.xcb_disconnect(d.c); continue; }
            if (cardinals(d, d.root, atom(d, "GAMESCOPE_VROVERLAY_FORWARDING")).empty()) { x_.xcb_disconnect(d.c); continue; }
            gamescopePid_ = pid[0];
            d.focusable = atom(d, "GAMESCOPE_FOCUSABLE_WINDOWS");
            d.target = atom(d, "STEAM_GAMESCOPE_VROVERLAY_TARGET");
            d.steamGame = atom(d, "STEAM_GAME");
            d.protocols = atom(d, "WM_PROTOCOLS");
            d.deleteWindow = atom(d, "WM_DELETE_WINDOW");
            displays_.push_back(d);
        }
        if (displays_.empty()) {
            std::fprintf(stderr, "[frame-home] floating windows: no Gamescope that forwards windows\n");
            overlay_ = nullptr;
            return false;
        }
        placesFile_ = root / "window-places.json";
        sizesFile_ = root / "window-sizes.txt";
        loadSizes();
        pinsFile_ = root / "app-pins.json";
        try {
            places_ = worldapps::readPins(placesFile_);
            pins_ = worldapps::readPins(pinsFile_);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[frame-home] floating windows: places couldn't be read: %s\n", e.what());
        }
        // Windows a Frame Home before this one floated (it stopped without giving them back) are taken again.
        for (auto& d : displays_)
            if (auto* tree = x_.xcb_query_tree_reply(d.c, x_.xcb_query_tree(d.c, d.root), nullptr)) {
                const xcb_window_t* kids = x_.xcb_query_tree_children(tree);
                for (int i = 0; i < x_.xcb_query_tree_children_length(tree); ++i)
                    if (!cardinals(d, kids[i], d.target).empty()) {
                        const auto app = cardinals(d, kids[i], d.steamGame);
                        adoptLater_.push_back({kids[i], app.empty() ? 0u : app[0]});
                    }
                std::free(tree);
            }
        std::fprintf(stderr, "[frame-home] floating windows: on (Gamescope %u, %zu displays)\n", gamescopePid_, displays_.size());
        return true;
    }

    void close() {
        if (!displays_.empty()) {
            for (auto& w : wins_) release(w, false);
            wins_.clear();
            for (auto& [xid, d] : docked_) if (d.button) overlay_->DestroyOverlay(d.button);
            docked_.clear();
            for (auto& d : displays_) { x_.xcb_flush(d.c); x_.xcb_disconnect(d.c); }
            displays_.clear();
        }
        overlay_ = nullptr;
    }

    bool enabled() const { return !displays_.empty(); }
    bool active() const { return !wins_.empty(); }
    bool dragging() const { return grab_.on; }
    // One hand's laser (0 right, 1 left) on a floating window itself (not its row): a click there focuses it.
    bool laserOnWindow(int hand) {
        for (const auto& w : wins_) if (lasers_.hit(w.ov, hand)) return true;
        return false;
    }
    // ...or on anything of ours (a click on the row isn't a click off the window).
    bool laserOnAny(int hand) {
        for (const auto& w : wins_) if (lasers_.hit(w.ov, hand) || lasers_.hit(w.bar, hand)) return true;
        for (const auto& [xid, d] : docked_) if (d.button && lasers_.hit(d.button, hand)) return true;
        return false;
    }

    void update(const std::string& home, const float rig[16], const Hands& hands) {
        if (displays_.empty()) return;
        const auto now = Clock::now();
        const M worldFromTracking = fromRig(rig);
        const M trackingFromWorld = inverse(worldFromTracking);
        if (home != home_) {
            home_ = home;
            attempted_.clear();
            nextLaunch_ = now + std::chrono::seconds(2);
            for (auto& w : wins_) {
                place(w, worldFromTracking);
                if (auto size = sizes_.find(home_ + "\t" + std::to_string(w.app)); size != sizes_.end()) w.width = size->second;
                overlay_->SetOverlayWidthInMeters(w.ov, w.width);
            }
        }
        if (now >= nextScan_) {
            nextScan_ = now + std::chrono::milliseconds(400);
            scan(worldFromTracking);
            launchPinned(now);
        }
        // Grip on a window (or its row) picks it up; let go puts it down.
        for (int h = 0; h < 2; ++h) {
            if (grab_.on && grab_.hand == h && ((grab_.byGrip && hands.gripUp[h]) || (!grab_.byGrip && hands.triggerUp[h]))) endGrab();
            if (!grab_.on && hands.gripDown[h])
                for (auto& w : wins_)
                    if (startGrab(w, h, true, worldFromTracking, w.ov) || startGrab(w, h, true, worldFromTracking, w.bar)) break;
        }
        aim(now);
        for (size_t i = 0; i < wins_.size();) {
            const Action act = events(wins_[i], worldFromTracking);
            if (act == Action::Dock) { dock(wins_[i]); wins_.erase(wins_.begin() + i); continue; }
            if (act == Action::Close) closeApp(wins_[i]);
            ++i;
        }
        holdGrab(worldFromTracking, hands);
        dockedButtons(worldFromTracking);
        for (auto& w : wins_) {
            const M pose = mul(trackingFromWorld, w.world);
            if (w.shownPose && !differs(pose, w.lastPose)) continue;
            overlay_->SetOverlayTransformAbsolute(w.ov, vr::TrackingUniverseStanding, &pose);
            const float height = w.width * w.h / std::max(1, w.w);
            const M under = {{{1, 0, 0, 0}, {0, 1, 0, -(height * 0.5f + 0.05f)}, {0, 0, 1, 0.01f}}};
            const M barPose = mul(pose, under);
            overlay_->SetOverlayTransformAbsolute(w.bar, vr::TrackingUniverseStanding, &barPose);
            w.lastPose = pose;
            w.shownPose = true;
        }
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr float kWidth = 1.6f, kDistance = 1.8f, kBarWidth = 0.56f;
    static constexpr int kBarW = 560, kBarH = 48, kButtonW = 70;
    // The row: the move handle, then Dock, Pin and Close (kButtonW each, from the right).
    enum Part { Handle = 0, DockPart = 1, PinPart = 2, ClosePart = 3 };
    static int part(float x) {
        if (x < kBarW - 3 * kButtonW) return Handle;
        if (x < kBarW - 2 * kButtonW) return DockPart;
        if (x < kBarW - kButtonW) return PinPart;
        return ClosePart;
    }
    enum class Action { None, Dock, Close };
    static constexpr uint32_t kClassApp = 0x40000000u;   // marks an app known by its window class (not a Steam app id)

    struct Win {
        xcb_window_t xid = 0;
        uint32_t app = 0;
        size_t display = 0;
        int w = 0, h = 0;
        vr::VROverlayHandle_t ov = 0, bar = 0;
        float width = 1.6f;   // metres
        M world{}, lastPose{};
        bool shownPose = false;
        bool leftDown = false;
        float scroll = 0;
        bool paintedPinned = false, painted = false;
        int barHover = -1;
    };

    // Gamescope's Xwayland servers (:0 has Steam; games can be on another): a window is on the one that knows it.
    struct Display {
        xcb_connection_t* c = nullptr;
        xcb_window_t root = 0;
        xcb_atom_t focusable = 0, target = 0, steamGame = 0, protocols = 0, deleteWindow = 0;
    };
    Xcb x_;
    std::vector<Display> displays_;
    uint32_t gamescopePid_ = 0;
    vr::IVROverlay* overlay_ = nullptr;
    std::vector<Win> wins_;
    std::vector<std::pair<xcb_window_t, uint32_t>> adoptLater_;
    std::set<xcb_window_t> skipped_;
    std::filesystem::path placesFile_, pinsFile_;
    std::vector<worldapps::Pin> places_, pins_;
    std::string home_;
    std::set<uint32_t> attempted_;
    Clock::time_point nextScan_{}, nextLaunch_{}, nextAim_{};
    vr::VROverlayHandle_t interactive_ = 0;
    Lasers lasers_;
    // Windows given back to SteamVR (Dock), each with a Float button beside SteamVR's window.
    struct Docked { size_t display = 0; uint32_t app = 0; vr::VROverlayHandle_t button = 0; bool shown = false; };
    std::map<xcb_window_t, Docked> docked_;
    // The hand whose laser is on each overlay (for a drag), and the drag under way.
    std::map<vr::VROverlayHandle_t, vr::TrackedDeviceIndex_t> hand_;
    // A window held: by which hand and button, how far along the laser, and where the laser met it (in the window).
    struct Grab { bool on = false; xcb_window_t xid = 0; int hand = 0; bool byGrip = true; float distance = 1; float local[3] = {}; };
    Grab grab_;
    std::map<std::string, float> sizes_;   // each app's window width per home (window-sizes.txt)
    std::filesystem::path sizesFile_;

    xcb_atom_t atom(Display& d, const char* name) {
        auto* r = x_.xcb_intern_atom_reply(d.c, x_.xcb_intern_atom(d.c, 0, static_cast<uint16_t>(std::strlen(name)), name), nullptr);
        const xcb_atom_t a = r ? r->atom : 0;
        std::free(r);
        return a;
    }

    std::vector<uint32_t> cardinals(Display& d, xcb_window_t win, xcb_atom_t prop) {
        std::vector<uint32_t> out;
        if (!prop) return out;
        auto* r = x_.xcb_get_property_reply(d.c, x_.xcb_get_property(d.c, 0, win, prop, XCB_ATOM_CARDINAL, 0, 4096), nullptr);
        if (r && r->format == 32) {
            const auto* v = static_cast<const uint32_t*>(x_.xcb_get_property_value(r));
            out.assign(v, v + x_.xcb_get_property_value_length(r) / 4);
        }
        std::free(r);
        return out;
    }

    std::string windowClass(Display& d, xcb_window_t win) {
        std::string out;
        auto* r = x_.xcb_get_property_reply(d.c, x_.xcb_get_property(d.c, 0, win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 0, 256), nullptr);
        if (r && r->format == 8) {
            const char* v = static_cast<const char*>(x_.xcb_get_property_value(r));
            const int n = x_.xcb_get_property_value_length(r);
            const std::string both(v, static_cast<size_t>(n));   // instance\0class\0
            const size_t split = both.find('\0');
            out = split == std::string::npos ? both : both.substr(split + 1);
            while (!out.empty() && out.back() == '\0') out.pop_back();
        }
        std::free(r);
        return out;
    }

    bool geometry(Display& d, xcb_window_t win, int& w, int& h) {
        auto* g = x_.xcb_get_geometry_reply(d.c, x_.xcb_get_geometry(d.c, win), nullptr);
        if (!g) return false;
        w = g->width;
        h = g->height;
        std::free(g);
        return true;
    }

    std::vector<worldapps::Pin>::iterator find(std::vector<worldapps::Pin>& list, uint32_t app) {
        return std::find_if(list.begin(), list.end(), [&](const worldapps::Pin& p) { return p.home == home_ && p.app == app; });
    }
    bool pinned(uint32_t app) { return find(pins_, app) != pins_.end(); }

    void scan(const M& worldFromTracking) {
        // Gone, or resized (the mouse maps onto its new size).
        for (size_t i = 0; i < wins_.size();) {
            int w = 0, h = 0;
            if (!geometry(displays_[wins_[i].display], wins_[i].xid, w, h)) {
                std::fprintf(stderr, "[frame-home] floating window %u (app %u) closed\n", wins_[i].xid, wins_[i].app);
                release(wins_[i], true);
                wins_.erase(wins_.begin() + i);
                continue;
            }
            if (w != wins_[i].w || h != wins_[i].h) {
                wins_[i].w = w;
                wins_[i].h = h;
                const vr::HmdVector2_t scale{{static_cast<float>(w), static_cast<float>(h)}};
                overlay_->SetOverlayMouseScale(wins_[i].ov, &scale);
                wins_[i].shownPose = false;
            }
            ++i;
        }
        for (auto it = docked_.begin(); it != docked_.end();) {
            int w = 0, h = 0;
            if (geometry(displays_[it->second.display], it->first, w, h)) { ++it; continue; }
            if (it->second.button) overlay_->DestroyOverlay(it->second.button);
            it = docked_.erase(it);
        }
        // New windows: Gamescope's focusable ones (window, app, pid triples), apps only (not Steam's own).
        auto found = std::move(adoptLater_);
        adoptLater_.clear();
        for (auto& d : displays_) {
            const auto list = cardinals(d, d.root, d.focusable);
            for (size_t i = 0; i + 2 < list.size(); i += 3) found.push_back({list[i], list[i + 1]});
        }
        for (auto [xid, app] : found) {
            if (app == 769 || skipped_.count(xid) || docked_.count(xid)) continue;   // (769: Steam's own overlay)
            if (std::any_of(wins_.begin(), wins_.end(), [&](const Win& w) { return w.xid == xid; })) continue;
            // The display it's on: the one where it's this app's window (window numbers repeat across servers).
            int w = 0, h = 0;
            size_t on = displays_.size();
            for (size_t i = 0; i < displays_.size(); ++i) {
                int ww = 0, hh = 0;
                if (!geometry(displays_[i], xid, ww, hh)) continue;
                const auto game = cardinals(displays_[i], xid, displays_[i].steamGame);
                if (on == displays_.size() || (!game.empty() && game[0] == app)) { on = i; w = ww; h = hh; }
            }
            if (on == displays_.size()) continue;
            if (w < 320 || h < 200) { skipped_.insert(xid); continue; }   // splashes, tooltips
            // An app Steam didn't start (a browser, a Flatpak): known by its window class, so its place is kept too.
            if (!app) {
                const std::string cls = windowClass(displays_[on], xid);
                if (cls.empty()) { skipped_.insert(xid); continue; }
                uint32_t hash = 2166136261u;
                for (unsigned char ch : cls) hash = (hash ^ ch) * 16777619u;
                app = kClassApp | (hash & 0x3fffffffu);
            }
            adopt(on, xid, app, w, h, worldFromTracking, nullptr);
        }
    }

    void adopt(size_t display, xcb_window_t xid, uint32_t app, int w, int h, const M& worldFromTracking, const M* at) {
        Win win;
        win.display = display;
        win.xid = xid;
        win.app = app;
        win.w = w;
        win.h = h;
        const std::string key = "framehome.window." + std::to_string(xid);
        const std::string name = "App " + std::to_string(app);
        if (overlay_->CreateOverlay(key.c_str(), name.c_str(), &win.ov) != vr::VROverlayError_None) return;
        if (overlay_->CreateOverlay((key + ".bar").c_str(), (name + " bar").c_str(), &win.bar) != vr::VROverlayError_None) {
            overlay_->DestroyOverlay(win.ov);
            return;
        }
        if (overlay_->SetOverlayRenderingPid(win.ov, gamescopePid_) != vr::VROverlayError_None) {
            std::fprintf(stderr, "[frame-home] floating window %u: Gamescope can't draw into it\n", xid);
            overlay_->DestroyOverlay(win.ov);
            overlay_->DestroyOverlay(win.bar);
            skipped_.insert(xid);
            return;
        }
        if (auto size = sizes_.find(home_ + "\t" + std::to_string(app)); size != sizes_.end()) win.width = size->second;
        else win.width = kWidth;
        overlay_->SetOverlayWidthInMeters(win.ov, win.width);
        overlay_->SetOverlayInputMethod(win.ov, vr::VROverlayInputMethod_Mouse);
        overlay_->SetOverlayFlag(win.ov, vr::VROverlayFlags_SendVRSmoothScrollEvents, true);
        overlay_->SetOverlayFlag(win.ov, vr::VROverlayFlags_IsPremultiplied, true);
        const vr::HmdVector2_t scale{{static_cast<float>(w), static_cast<float>(h)}};
        overlay_->SetOverlayMouseScale(win.ov, &scale);
        overlay_->SetOverlayWidthInMeters(win.bar, kBarWidth);
        overlay_->SetOverlayInputMethod(win.bar, vr::VROverlayInputMethod_Mouse);
        const vr::HmdVector2_t barScale{{static_cast<float>(kBarW), static_cast<float>(kBarH)}};
        overlay_->SetOverlayMouseScale(win.bar, &barScale);
        if (at) { win.world = *at; remember(win); }
        else place(win, worldFromTracking);
        // Gamescope draws the window into our overlay from now on.
        const uint32_t words[2] = {static_cast<uint32_t>(win.ov), static_cast<uint32_t>(win.ov >> 32)};
        Display& d = displays_[display];
        x_.xcb_change_property(d.c, XCB_PROP_MODE_REPLACE, xid, d.target, XCB_ATOM_CARDINAL, 32, 2, words);
        x_.xcb_flush(d.c);
        paintBar(win);
        overlay_->ShowOverlay(win.ov);
        overlay_->ShowOverlay(win.bar);
        std::fprintf(stderr, "[frame-home] floating window %u (app %u, %dx%d, display %zu) in the home's world\n", xid, app, w, h, display);
        wins_.push_back(win);
    }

    // Where it was in this home before; else in front of you, at eye height, facing you.
    void place(Win& w, const M& worldFromTracking) {
        w.shownPose = false;
        if (auto saved = find(places_, w.app); saved != places_.end()) {
            w.world = saved->pose;
            return;
        }
        vr::TrackedDevicePose_t head{};
        vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, &head, 1);
        const auto& m = head.mDeviceToAbsoluteTracking.m;
        float bx = m[0][2], bz = m[2][2];
        const float len = std::hypot(bx, bz);
        if (!head.bPoseIsValid || !(len > 0.02f)) { bx = 0; bz = 1; } else { bx /= len; bz /= len; }
        const float headPos[3] = {m[0][3], m[1][3], m[2][3]};
        const float pos[3] = {headPos[0] - kDistance * bx, headPos[1] - 0.1f, headPos[2] - kDistance * bz};
        w.world = mul(worldFromTracking, facing(pos, headPos));
        remember(w);
    }

    void remember(const Win& w) {
        if (auto saved = find(places_, w.app); saved != places_.end()) saved->pose = w.world;
        else places_.push_back(worldapps::Pin{home_, w.app, w.world});
        if (!worldapps::writePins(placesFile_, places_)) std::fprintf(stderr, "[frame-home] window places couldn't be saved\n");
    }

    void release(Win& w, bool gone) {
        if (!gone) x_.xcb_delete_property(displays_[w.display].c, w.xid, displays_[w.display].target);   // back to Gamescope's own
        if (interactive_ == w.ov || interactive_ == w.bar) interactive_ = 0;
        if (grab_.xid == w.xid) grab_ = Grab{};
        hand_.erase(w.ov);
        hand_.erase(w.bar);
        overlay_->DestroyOverlay(w.ov);
        overlay_->DestroyOverlay(w.bar);
    }

    // The laser shows on an overlay of ours only while a controller points at it (an always-interactive overlay would
    // take the laser from everything else).
    void aim(Clock::time_point now) {
        if (now < nextAim_) return;
        nextAim_ = now + std::chrono::milliseconds(11);
        vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
        vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, poses, vr::k_unMaxTrackedDeviceCount);
        vr::VROverlayHandle_t wanted = 0;
        float nearest = 10.0f;
        hand_.clear();
        for (int hand = 0; hand < 2; ++hand) {
            const auto device = vr::VRSystem()->GetTrackedDeviceIndexForControllerRole(
                hand == 0 ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
            if (device >= vr::k_unMaxTrackedDeviceCount || !poses[device].bPoseIsValid) continue;
            const M tipPose = mul(poses[device].mDeviceToAbsoluteTracking, tip(hand, device, now));
            const auto& m = tipPose.m;
            vr::VROverlayIntersectionParams_t ray{};
            ray.eOrigin = vr::TrackingUniverseStanding;
            for (int i = 0; i < 3; ++i) {
                ray.vSource.v[i] = m[i][3];
                ray.vDirection.v[i] = -m[i][2];
            }
            std::vector<vr::VROverlayHandle_t> targets;
            for (const auto& w : wins_) { targets.push_back(w.ov); targets.push_back(w.bar); }
            for (const auto& [xid, d] : docked_) if (d.button && d.shown) targets.push_back(d.button);
            for (const auto target : targets) {
                vr::VROverlayIntersectionResults_t hit{};
                if (!overlay_->ComputeOverlayIntersection(target, &ray, &hit)) continue;
                hand_[target] = device;
                if (hit.fDistance < nearest) { nearest = hit.fDistance; wanted = target; }
            }
        }
        if (grab_.on) wanted = 0;   // a window held: no laser on ours, so the controllers (sticks) are Frame Home's
        if (wanted == interactive_) return;
        if (interactive_) overlay_->SetOverlayFlag(interactive_, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible, false);
        interactive_ = 0;
        if (wanted && overlay_->SetOverlayFlag(wanted, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible, true) == vr::VROverlayError_None)
            interactive_ = wanted;
    }

    // Where SteamVR's laser starts and points: the controller model's "tip" (on the Frame's controllers it is angled
    // from the controller's own forward), looked up again every few seconds.
    struct Tip { vr::TrackedDeviceIndex_t device = vr::k_unTrackedDeviceIndexInvalid; M local = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}; Clock::time_point retry{}; };
    Tip tips_[2];
    M tip(int hand, vr::TrackedDeviceIndex_t device, Clock::time_point now) {
        Tip& t = tips_[hand];
        if (t.device != device) { t = Tip{}; t.device = device; }
        if (now >= t.retry) {
            t.retry = now + std::chrono::seconds(2);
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
                t.local = component.mTrackingToComponentLocal;
        }
        return t.local;
    }

    void pointer(const Win& w, float mx, float my, int type, int button) {
        Display& d = displays_[w.display];
        auto* r = x_.xcb_translate_coordinates_reply(d.c, x_.xcb_translate_coordinates(d.c, w.xid, d.root, 0, 0), nullptr);
        if (!r) return;
        const int x = r->dst_x + std::clamp(static_cast<int>(mx), 0, w.w - 1);
        const int y = r->dst_y + std::clamp(static_cast<int>(w.h - my), 0, w.h - 1);   // (overlay y is from the bottom)
        std::free(r);
        x_.xcb_test_fake_input(d.c, XCB_MOTION_NOTIFY, 0, XCB_CURRENT_TIME, d.root, static_cast<int16_t>(x), static_cast<int16_t>(y), 0);
        if (type) x_.xcb_test_fake_input(d.c, static_cast<uint8_t>(type), static_cast<uint8_t>(button), XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
        x_.xcb_flush(d.c);
    }

    static int xButton(uint32_t vrButton) {
        return vrButton == vr::VRMouseButton_Right ? 3 : vrButton == vr::VRMouseButton_Middle ? 2 : 1;
    }

    Action events(Win& w, const M& worldFromTracking) {
        vr::VREvent_t e{};
        while (overlay_->PollNextOverlayEvent(w.ov, &e, sizeof e)) {
            switch (e.eventType) {
                case vr::VREvent_MouseMove:
                    pointer(w, e.data.mouse.x, e.data.mouse.y, 0, 0);
                    break;
                case vr::VREvent_MouseButtonDown:
                case vr::VREvent_MouseButtonUp:
                    pointer(w, e.data.mouse.x, e.data.mouse.y,
                            e.eventType == vr::VREvent_MouseButtonDown ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE, xButton(e.data.mouse.button));
                    break;
                case vr::VREvent_ScrollSmooth:
                case vr::VREvent_ScrollDiscrete: {
                    auto& d = displays_[w.display];
                    w.scroll += e.data.scroll.ydelta * (e.eventType == vr::VREvent_ScrollSmooth ? 3.0f : 1.0f);
                    while (std::abs(w.scroll) >= 1.0f) {
                        const int button = w.scroll > 0 ? 4 : 5;
                        w.scroll -= w.scroll > 0 ? 1.0f : -1.0f;
                        x_.xcb_test_fake_input(d.c, XCB_BUTTON_PRESS, static_cast<uint8_t>(button), XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
                        x_.xcb_test_fake_input(d.c, XCB_BUTTON_RELEASE, static_cast<uint8_t>(button), XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
                    }
                    x_.xcb_flush(d.c);
                    break;
                }
            }
        }
        Action act = Action::None;
        while (overlay_->PollNextOverlayEvent(w.bar, &e, sizeof e)) {
            const int at = part(e.data.mouse.x);
            switch (e.eventType) {
                case vr::VREvent_MouseMove:
                    if (at != w.barHover) { w.barHover = at; paintBar(w); }
                    break;
                case vr::VREvent_FocusLeave:
                    if (w.barHover != -1) { w.barHover = -1; paintBar(w); }
                    break;
                case vr::VREvent_MouseButtonDown:
                    if (e.data.mouse.button != vr::VRMouseButton_Left) break;
                    if (at == Handle && !grab_.on) {
                        const auto role = vr::VRSystem()->GetControllerRoleForTrackedDeviceIndex(e.trackedDeviceIndex);
                        int hand = role == vr::TrackedControllerRole_LeftHand ? 1 : role == vr::TrackedControllerRole_RightHand ? 0 : -1;
                        if (hand < 0) hand = lasers_.hit(w.bar, 0) ? 0 : 1;
                        startGrab(w, hand, false, worldFromTracking, w.bar);
                    }
                    break;
                case vr::VREvent_MouseButtonUp:
                    if (e.data.mouse.button != vr::VRMouseButton_Left) break;
                    if (grab_.on && grab_.xid == w.xid) break;
                    if (at == DockPart) act = Action::Dock;
                    else if (at == PinPart) togglePin(w);
                    else if (at == ClosePart) act = Action::Close;
                    break;
            }
        }
        return act;
    }

    // Back to SteamVR: its own window (and control row, and taskbar entry) shows the app again. A Float button of ours
    // sits beside that window to float it again.
    void dock(Win& w) {
        std::fprintf(stderr, "[frame-home] floating window %u (app %u) docked: SteamVR's window again\n", w.xid, w.app);
        Docked d;
        d.display = w.display;
        d.app = w.app;
        release(w, false);
        x_.xcb_flush(displays_[d.display].c);
        const std::string key = "framehome.float." + std::to_string(w.xid);
        if (overlay_->CreateOverlay(key.c_str(), "Float in this home", &d.button) == vr::VROverlayError_None) {
            overlay_->SetOverlayWidthInMeters(d.button, 0.15f);
            overlay_->SetOverlayInputMethod(d.button, vr::VROverlayInputMethod_Mouse);
            const vr::HmdVector2_t scale{{96, 96}};
            overlay_->SetOverlayMouseScale(d.button, &scale);
            paintFloatButton(d.button);
        } else {
            d.button = 0;
        }
        docked_[w.xid] = d;
    }

    // Each docked window's Float button, beside the bottom right of SteamVR's window while it shows; clicked, the
    // window floats again just where SteamVR's was.
    void dockedButtons(const M& worldFromTracking) {
        for (auto it = docked_.begin(); it != docked_.end();) {
            Docked& d = it->second;
            vr::VROverlayHandle_t native = vr::k_ulOverlayHandleInvalid;
            const bool steamApp = (d.app & 0xc0000000u) != kClassApp;
            const std::string key = "valve.steam.desktopgame." + std::to_string(d.app);
            vr::HmdMatrix34_t corner{};
            const bool there = d.button && steamApp && overlay_->FindOverlay(key.c_str(), &native) == vr::VROverlayError_None &&
                               overlay_->IsOverlayVisible(native) &&
                               overlay_->GetTransformForOverlayCoordinates(native, vr::TrackingUniverseStanding, {{0.97f, 0.0f}}, &corner) ==
                                   vr::VROverlayError_None;
            if (there) {
                for (int row = 0; row < 3; ++row) {
                    corner.m[row][3] -= 0.10f * corner.m[row][1];
                    corner.m[row][3] += 0.015f * corner.m[row][2];
                }
                overlay_->SetOverlayTransformAbsolute(d.button, vr::TrackingUniverseStanding, &corner);
            }
            if (there != d.shown) {
                if (there) overlay_->ShowOverlay(d.button);
                else overlay_->HideOverlay(d.button);
                d.shown = there;
            }
            bool floatAgain = false;
            vr::VREvent_t e{};
            while (d.button && overlay_->PollNextOverlayEvent(d.button, &e, sizeof e))
                if (e.eventType == vr::VREvent_MouseButtonUp && e.data.mouse.button == vr::VRMouseButton_Left) floatAgain = true;
            if (floatAgain && there) {
                vr::HmdMatrix34_t centre{};
                const xcb_window_t xid = it->first;
                int w = 0, h = 0;
                if (overlay_->GetTransformForOverlayCoordinates(native, vr::TrackingUniverseStanding, {{0.5f, 0.5f}}, &centre) ==
                        vr::VROverlayError_None &&
                    geometry(displays_[d.display], xid, w, h)) {
                    const M at = mul(worldFromTracking, centre);
                    const size_t display = d.display;
                    const uint32_t app = d.app;
                    if (interactive_ == d.button) interactive_ = 0;
                    overlay_->DestroyOverlay(d.button);
                    it = docked_.erase(it);
                    adopt(display, xid, app, w, h, worldFromTracking, &at);
                    continue;
                }
            }
            ++it;
        }
    }

    // Close: the app is asked to close the window, as its own close button would (WM_DELETE_WINDOW).
    void closeApp(const Win& w) {
        auto& d = displays_[w.display];
        xcb_client_message_event_t msg{};
        msg.response_type = XCB_CLIENT_MESSAGE;
        msg.format = 32;
        msg.window = w.xid;
        msg.type = d.protocols;
        msg.data.data32[0] = d.deleteWindow;
        msg.data.data32[1] = XCB_CURRENT_TIME;
        x_.xcb_send_event(d.c, 0, w.xid, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&msg));
        x_.xcb_flush(d.c);
        std::fprintf(stderr, "[frame-home] floating window %u (app %u): asked to close\n", w.xid, w.app);
    }

    void paintFloatButton(vr::VROverlayHandle_t button) {
        constexpr int size = 96;
        static std::array<uint8_t, size * size * 4> px;
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x) {
                uint8_t* p = &px[(y * size + x) * 4];
                const int dx = std::max(10 - x, x - 85), dy = std::max(10 - y, y - 85);
                if (std::max(dx, 0) * std::max(dx, 0) + std::max(dy, 0) * std::max(dy, 0) > 90) { p[0] = p[1] = p[2] = p[3] = 0; continue; }
                // an upward arrow out of a tray: float
                const bool arrow = (y >= 20 && y <= 60 && std::abs(x - 48) <= 4) || (y >= 20 && y <= 40 && std::abs(x - 48) <= (y - 20) && std::abs(x - 48) >= (y - 20) - 7);
                const bool tray = (y >= 68 && y <= 74 && x >= 24 && x <= 72) || (y >= 56 && y <= 74 && (std::abs(x - 26) <= 2 || std::abs(x - 70) <= 2));
                const uint32_t c = arrow || tray ? 0xf2ece4 : 0x1d2630;
                p[0] = static_cast<uint8_t>(c >> 16);
                p[1] = static_cast<uint8_t>(c >> 8);
                p[2] = static_cast<uint8_t>(c);
                p[3] = 240;
            }
        overlay_->SetOverlayRaw(button, px.data(), size, size, 4);
    }

    // Picked up where a hand's laser meets it: the window stays on the laser at that distance, the same point of it
    // under the laser, and turned to face you, wherever the hand points and wherever you walk with it. The right stick
    // pushes it away and pulls it in (up, down) and makes it bigger and smaller (right, left).
    bool startGrab(Win& w, int hand, bool byGrip, const M& worldFromTracking, vr::VROverlayHandle_t on) {
        float distance = 0;
        M tip{};
        if (!lasers_.cast(on, hand, distance, tip)) return false;
        float hit[3];
        for (int i = 0; i < 3; ++i) hit[i] = tip.m[i][3] - tip.m[i][2] * distance;
        float hitWorld[3];
        for (int i = 0; i < 3; ++i)
            hitWorld[i] = worldFromTracking.m[i][3] + worldFromTracking.m[i][0] * hit[0] + worldFromTracking.m[i][1] * hit[1] +
                          worldFromTracking.m[i][2] * hit[2];
        grab_ = Grab{};
        for (int i = 0; i < 3; ++i) {   // where the laser met it, in the window's own axes
            float v = 0;
            for (int j = 0; j < 3; ++j) v += w.world.m[j][i] * (w.world.m[j][3] - hitWorld[j]);
            grab_.local[i] = v;
        }
        grab_.on = true;
        grab_.xid = w.xid;
        grab_.hand = hand;
        grab_.byGrip = byGrip;
        grab_.distance = distance;
        if (interactive_) {
            overlay_->SetOverlayFlag(interactive_, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible, false);
            interactive_ = 0;
        }
        return true;
    }

    void holdGrab(const M& worldFromTracking, const Hands& hands) {
        if (!grab_.on) return;
        Win* w = nullptr;
        for (auto& candidate : wins_) if (candidate.xid == grab_.xid) w = &candidate;
        M tip{};
        if (!w || !lasers_.aim(grab_.hand, tip, hands.predict)) return;
        const float dead = 0.15f;
        const float ry = std::abs(hands.rightY) > dead ? hands.rightY : 0, rx = std::abs(hands.rightX) > dead ? hands.rightX : 0;
        grab_.distance = std::clamp(grab_.distance + ry * 2.5f * hands.dt, 0.35f, 12.0f);
        if (rx != 0) {
            w->width = std::clamp(w->width * std::exp(rx * 1.2f * hands.dt), 0.4f, 6.0f);
            overlay_->SetOverlayWidthInMeters(w->ov, w->width);
        }
        float hit[3], hitWorld[3];
        for (int i = 0; i < 3; ++i) hit[i] = tip.m[i][3] - tip.m[i][2] * grab_.distance;
        for (int i = 0; i < 3; ++i)
            hitWorld[i] = worldFromTracking.m[i][3] + worldFromTracking.m[i][0] * hit[0] + worldFromTracking.m[i][1] * hit[1] +
                          worldFromTracking.m[i][2] * hit[2];
        vr::TrackedDevicePose_t head{};
        vr::VRSystem()->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, hands.predict, &head, 1);
        if (!head.bPoseIsValid) return;
        const M headWorld = mul(worldFromTracking, head.mDeviceToAbsoluteTracking);
        const float look[3] = {headWorld.m[0][3], headWorld.m[1][3], headWorld.m[2][3]};
        const M turned = facing(hitWorld, look);
        float centre[3];
        for (int i = 0; i < 3; ++i)
            centre[i] = hitWorld[i] + turned.m[i][0] * grab_.local[0] + turned.m[i][1] * grab_.local[1] + turned.m[i][2] * grab_.local[2];
        w->world = facing(centre, look);
    }

    void endGrab() {
        for (auto& w : wins_)
            if (w.xid == grab_.xid) {
                remember(w);
                sizes_[home_ + "\t" + std::to_string(w.app)] = w.width;
                saveSizes();
            }
        grab_ = Grab{};
    }

    void loadSizes() {
        std::ifstream in(sizesFile_);
        float v;
        for (std::string key; in >> v && std::getline(in >> std::ws, key);)
            if (v >= 0.4f && v <= 6.0f) sizes_[key] = v;
    }
    void saveSizes() {
        auto temp = sizesFile_;
        temp += ".part";
        {
            std::ofstream out(temp);
            for (const auto& [k, v] : sizes_) out << v << ' ' << k << '\n';
        }
        std::error_code ec;
        std::filesystem::rename(temp, sizesFile_, ec);
    }

    void togglePin(Win& w) {
        if (auto it = find(pins_, w.app); it != pins_.end()) pins_.erase(it);
        else pins_.push_back(worldapps::Pin{home_, w.app, w.world});
        if (!worldapps::writePins(pinsFile_, pins_)) std::fprintf(stderr, "[frame-home] app pins couldn't be saved\n");
        remember(w);
        paintBar(w);
    }

    // Pinned apps of this home that aren't open start, one at a time, once each per visit.
    void launchPinned(Clock::time_point now) {
        if (home_.empty() || now < nextLaunch_) return;
        for (const auto& pin : pins_) {
            if (pin.home != home_ || !attempted_.insert(pin.app).second) continue;
            if (std::any_of(wins_.begin(), wins_.end(), [&](const Win& w) { return w.app == pin.app; })) continue;
            if ((pin.app & 0xc0000000u) == kClassApp) continue;   // (Steam can't start it: it keeps its place when opened)
            const uint64_t game = (pin.app & 0x80000000u) ? (static_cast<uint64_t>(pin.app) << 32) | 0x02000000ull : pin.app;
            homeos::run({"/usr/bin/steam", "steam://rungameid/" + std::to_string(game)}, 0, false);
            nextLaunch_ = now + std::chrono::seconds(7);
            return;
        }
    }

    // The row under a window, SteamVR's control row's look: a dark pill, the handle in the middle of its left part, and
    // Dock, Pin (lit when pinned) and Close on the right.
    void paintBar(Win& w) {
        static std::array<uint8_t, kBarW * kBarH * 4> px;
        const bool isPinned = pinned(w.app);
        const int r = kBarH / 2;
        for (int y = 0; y < kBarH; ++y)
            for (int x = 0; x < kBarW; ++x) {
                uint8_t* p = &px[(y * kBarW + x) * 4];
                const int cx = x < r ? r : x >= kBarW - r ? kBarW - r - 1 : x;
                if ((x - cx) * (x - cx) + (y - r) * (y - r) > r * r) { p[0] = p[1] = p[2] = p[3] = 0; continue; }
                const int at = part(static_cast<float>(x));
                uint32_t c = 0x1d2630;
                if (at == w.barHover) c = at == ClosePart ? 0x6a2c2c : 0x2e3b49;
                if (at == PinPart && isPinned) c = 0xa55d24;
                const int bx = at == Handle ? 0 : kBarW - (4 - at) * kButtonW, mid = bx + kButtonW / 2;
                const int dx = x - mid, dy = y - r;
                bool icon = false;
                if (at == Handle) {
                    const int hx = (kBarW - 3 * kButtonW) / 2;
                    icon = std::abs(x - hx) <= 60 && std::abs(dy) <= 3;
                } else if (at == DockPart) {   // a down arrow into a tray
                    icon = (std::abs(dx) <= 2 && dy >= -14 && dy <= 4) || (dy >= -2 && dy <= 6 && std::abs(dx) <= 8 - (dy + 2) && std::abs(dx) >= 8 - (dy + 2) - 4) ||
                           (dy >= 10 && dy <= 13 && std::abs(dx) <= 14);
                } else if (at == PinPart) {
                    icon = (dy >= -14 && dy <= -11 && std::abs(dx) <= 9) || (dy > -11 && dy < 0 && std::abs(dx) <= 5) ||
                           (dy >= 0 && dy <= 3 && std::abs(dx) <= 11) || (dy > 3 && dy <= 14 && std::abs(dx) <= 1);
                } else {   // an X
                    icon = std::abs(dx) <= 11 && std::abs(dy) <= 11 && (std::abs(dx - dy) <= 2 || std::abs(dx + dy) <= 2);
                }
                if (icon) c = 0xf2ece4;
                p[0] = static_cast<uint8_t>(c >> 16);
                p[1] = static_cast<uint8_t>(c >> 8);
                p[2] = static_cast<uint8_t>(c);
                p[3] = 235;
            }
        overlay_->SetOverlayRaw(w.bar, px.data(), kBarW, kBarH, 4);
        w.paintedPinned = isPinned;
        w.painted = true;
    }
};

#else

class Windows {
public:
    bool open(const std::filesystem::path&, bool = false) { return false; }
    void close() {}
    bool enabled() const { return false; }
    bool active() const { return false; }
    bool dragging() const { return false; }
    bool laserOnWindow(int) { return false; }
    bool laserOnAny(int) { return false; }
    void update(const std::string&, const float[16], const Hands&) {}
};

#endif

} // namespace floating
