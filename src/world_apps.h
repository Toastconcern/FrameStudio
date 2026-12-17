#pragma once

#include <openvr.h>

#include "core/tinyjson.h"
#include "home_platform.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace worldapps {

// OpenVR's overlay transforms are in tracking space. Pin files store the same pose in the home's world.
inline vr::HmdMatrix34_t transform(const float worldFromTracking[16], const vr::HmdMatrix34_t& pose) {
    vr::HmdMatrix34_t result{};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) {
            float value = col == 3 ? worldFromTracking[12 + row] : 0;
            for (int i = 0; i < 3; ++i) value += worldFromTracking[4 * i + row] * pose.m[i][col];
            result.m[row][col] = value;
        }
    }
    return result;
}

struct Pin {
    std::string home;
    uint32_t app = 0;
    vr::HmdMatrix34_t pose{};
};

inline std::vector<Pin> readPins(const std::filesystem::path& file) {
    std::ifstream in(file);
    if (!in) return {};
    std::vector<Pin> pins;
    const auto data = tinyjson::parse(std::string(std::istreambuf_iterator<char>(in), {}));
    for (const auto& entry : data.arrVal) {
        Pin pin;
        pin.home = entry["home"].asString();
        const auto app = entry["app"].asInt();
        const auto& pose = entry["pose"].arrVal;
        if (pin.home.empty() || app <= 0 || app >= UINT32_MAX || pose.size() != 12) continue;
        pin.app = static_cast<uint32_t>(app);
        bool valid = true;
        for (size_t i = 0; i < pose.size(); ++i) {
            pin.pose.m[i / 4][i % 4] = static_cast<float>(pose[i].asFloat());
            valid &= pose[i].isNumber() && std::isfinite(pin.pose.m[i / 4][i % 4]);
        }
        if (valid && std::none_of(pins.begin(), pins.end(), [&](const Pin& saved) {
                return saved.home == pin.home && saved.app == pin.app;
            }))
            pins.push_back(std::move(pin));
    }
    return pins;
}

inline bool writePins(const std::filesystem::path& file, const std::vector<Pin>& pins) {
    auto temp = file;
    temp += ".part";
    std::ofstream out(temp);
    out << std::setprecision(std::numeric_limits<float>::max_digits10) << "[";
    for (size_t i = 0; i < pins.size(); ++i) {
        const auto& pin = pins[i];
        if (i) out << ',';
        out << "\n  {\"home\":\"";
        for (unsigned char c : pin.home) {
            if (c < 32) {
                constexpr char hex[] = "0123456789abcdef";
                out << "\\u00" << hex[c >> 4] << hex[c & 15];
            } else {
                if (c == '"' || c == '\\') out << '\\';
                out << static_cast<char>(c);
            }
        }
        out << "\",\"app\":" << pin.app << ",\"pose\":[";
        for (size_t j = 0; j < 12; ++j) {
            if (j) out << ',';
            out << pin.pose.m[j / 4][j % 4];
        }
        out << "]}";
    }
    out << "\n]\n";
    out.close();
    std::error_code ec;
    if (out) {
        std::filesystem::rename(temp, file, ec);
        if (!ec) return true;
    }
    std::filesystem::remove(temp, ec);
    return false;
}

class Panels {
public:
    Panels() = default;
    Panels(const Panels&) = delete;
    Panels& operator=(const Panels&) = delete;

    void open(const std::filesystem::path& root) {
#ifdef __linux__
        if (!std::getenv("GAMESCOPE_WAYLAND_DISPLAY")) return;
        overlay_ = vr::VROverlay();
        if (!overlay_) return;
        file_ = root / "app-pins.json";
        try {
            pins_ = readPins(file_);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[frame-home] app pins couldn't be read: %s\n", e.what());
            overlay_ = nullptr;   // Keep an unreadable pin file intact.
        }
#endif
    }

    void close() {
        if (!overlay_) return;
        restorePanels();
        if (button_) overlay_->DestroyOverlay(button_);
        button_ = vr::k_ulOverlayHandleInvalid;
        overlay_ = nullptr;
    }

    void update(const std::string& home, uint32_t focused, const float rig[16], const float inverseRig[16]) {
        if (!overlay_) return;
        const auto now = Clock::now();
        if (home != home_) {
            restorePanels();
            home_ = home;
            nextLookup_ = now;
            nextLaunch_ = now + std::chrono::seconds(2);
        }

        // Throttle SteamVR lookups. The transforms of pinned windows follow rig updates immediately, including
        // snap turns and teleports. No tracking-space update is needed while the rig is stationary.
        const bool lookup = now >= nextLookup_;
        if (lookup) nextLookup_ = now + std::chrono::milliseconds(200);
        for (const Pin& pin : pins_) {
            if (pin.home != home_) continue;
            auto& panel = attached_[pin.app];
            if (lookup) {
                const auto handle = findPanel(pin.app);
                if (handle != panel.handle) {
                    panel = {};
                    if (handle) captureNative(panel, handle);
                }
            }
            if (!panel.handle) continue;
            const auto pose = transform(inverseRig, pin.pose);
            if (lookup || !panel.valid || moved(panel.last, pose)) apply(panel, pose, lookup);
        }

        if (lookup && !home_.empty() && now >= nextLaunch_) {
            for (const Pin& pin : pins_) {
                if (pin.home != home_ || !attempted_.insert(pin.app).second) continue;
                if (findPanel(pin.app)) continue;
                launch(pin.app);
                nextLaunch_ = now + std::chrono::seconds(7);
                break;
            }
        }

        if (button_) {
            vr::VREvent_t event{};
            while (overlay_->PollNextOverlayEvent(button_, &event, sizeof event)) {
                if (buttonShown_ && buttonApp_ && event.eventType == vr::VREvent_MouseButtonUp &&
                    event.data.mouse.button == vr::VRMouseButton_Left)
                    togglePin(buttonApp_, rig);
            }
        }
        if (home_.empty()) focused = 0;
        if (focused != buttonApp_) {
            hideButton();
            buttonApp_ = focused;
        }
        if (lookup || !buttonShown_) {
            target_ = focused ? findPanel(focused) : vr::k_ulOverlayHandleInvalid;
        }
        if (!target_ || !overlay_->IsOverlayVisible(target_)) {
            hideButton();
            return;
        }
        const bool pinned = isPinned(focused);
        if (lookup || !buttonShown_ || focused != paintedApp_ || pinned != paintedPinned_) {
            // Gamescope owns the native control row. A separate overlay puts Frame Home's button beside it.
            vr::HmdMatrix34_t corner{};
            if (overlay_->GetTransformForOverlayCoordinates(target_, vr::TrackingUniverseStanding,
                                                            {{0.94f, 0.0f}}, &corner) != vr::VROverlayError_None) {
                hideButton();
                return;
            }
            if (!button_ && !makeButton()) return;
            for (int row = 0; row < 3; ++row) {
                corner.m[row][3] -= 0.10f * corner.m[row][1];
                corner.m[row][3] -= 0.015f * corner.m[row][2];
            }
            buttonTracking_ = corner;
            if (pinned) buttonWorld_ = transform(rig, corner);
            overlay_->SetOverlayTransformAbsolute(button_, vr::TrackingUniverseStanding, &corner);
            if (focused != paintedApp_ || pinned != paintedPinned_) paintButton(focused);
            if (!buttonShown_) buttonShown_ = overlay_->ShowOverlay(button_) == vr::VROverlayError_None;
        } else if (pinned) {
            const auto corner = transform(inverseRig, buttonWorld_);
            if (moved(corner, buttonTracking_)) {
                overlay_->SetOverlayTransformAbsolute(button_, vr::TrackingUniverseStanding, &corner);
                buttonTracking_ = corner;
            }
        }
    }

private:
    using Clock = std::chrono::steady_clock;
    struct Attached {
        vr::VROverlayHandle_t handle = 0;
        vr::ETrackingUniverseOrigin origin = vr::TrackingUniverseStanding;
        vr::TrackedDeviceIndex_t device = vr::k_unTrackedDeviceIndexInvalid;
        vr::HmdMatrix34_t original{}, last{};
        bool valid = false;
    };
    vr::IVROverlay* overlay_ = nullptr;
    std::filesystem::path file_;
    std::string home_;
    std::vector<Pin> pins_;
    std::set<uint32_t> attempted_;
    std::map<uint32_t, Attached> attached_;
    Clock::time_point nextLookup_{}, nextLaunch_{};
    vr::VROverlayHandle_t button_ = 0, target_ = 0;
    uint32_t buttonApp_ = 0, paintedApp_ = 0;
    bool buttonShown_ = false, paintedPinned_ = false;
    vr::HmdMatrix34_t buttonWorld_{}, buttonTracking_{};

    vr::VROverlayHandle_t findPanel(uint32_t app) const {
        vr::VROverlayHandle_t id = vr::k_ulOverlayHandleInvalid;
        const std::string key = "valve.steam.desktopgame." + std::to_string(app);
        return overlay_->FindOverlay(key.c_str(), &id) == vr::VROverlayError_None ? id : vr::k_ulOverlayHandleInvalid;
    }

    auto findPin(uint32_t app) {
        return std::find_if(pins_.begin(), pins_.end(), [&](const Pin& p) { return p.home == home_ && p.app == app; });
    }
    bool isPinned(uint32_t app) { return findPin(app) != pins_.end(); }

    bool captureNative(Attached& panel, vr::VROverlayHandle_t handle) {
        vr::VROverlayTransformType type{};
        if (overlay_->GetOverlayTransformType(handle, &type) != vr::VROverlayError_None) return false;
        if (type == vr::VROverlayTransform_Absolute) {
            if (overlay_->GetOverlayTransformAbsolute(handle, &panel.origin, &panel.original) != vr::VROverlayError_None) return false;
        } else if (type == vr::VROverlayTransform_TrackedDeviceRelative) {
            if (overlay_->GetOverlayTransformTrackedDeviceRelative(handle, &panel.device, &panel.original) != vr::VROverlayError_None) return false;
        } else {
            return false;
        }
        panel.handle = handle;
        return true;
    }

    static bool moved(const vr::HmdMatrix34_t& a, const vr::HmdMatrix34_t& b) {
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 4; ++col)
                if (std::abs(a.m[row][col] - b.m[row][col]) > 0.0003f) return true;
        return false;
    }

    bool apply(Attached& panel, const vr::HmdMatrix34_t& pose, bool checkFirst = false) {
        if (checkFirst) {
            vr::HmdMatrix34_t current{};
            vr::ETrackingUniverseOrigin origin{};
            if (overlay_->GetOverlayTransformAbsolute(panel.handle, &origin, &current) == vr::VROverlayError_None &&
                origin == vr::TrackingUniverseStanding && !moved(current, pose)) {
                panel.last = pose;
                return panel.valid = true;
            }
        }
        if (overlay_->SetOverlayTransformAbsolute(panel.handle, vr::TrackingUniverseStanding, &pose) != vr::VROverlayError_None)
            return false;
        panel.last = pose;
        return panel.valid = true;
    }

    void restorePanel(const Attached& panel) {
        if (!panel.handle || !panel.valid) return;
        if (panel.device != vr::k_unTrackedDeviceIndexInvalid)
            overlay_->SetOverlayTransformTrackedDeviceRelative(panel.handle, panel.device, &panel.original);
        else
            overlay_->SetOverlayTransformAbsolute(panel.handle, panel.origin, &panel.original);
    }

    void restorePanels() {
        for (const auto& entry : attached_) restorePanel(entry.second);
        attached_.clear();
        hideButton();
    }

    void togglePin(uint32_t app, const float rig[16]) {
        auto pin = findPin(app);
        const auto before = pins_;
        if (pin != pins_.end()) {
            pins_.erase(pin);
            if (writePins(file_, pins_)) {
                auto panel = attached_.find(app);
                if (panel != attached_.end()) {
                    restorePanel(panel->second);
                    attached_.erase(panel);
                }
                return;
            }
        } else {
            Attached panel;
            vr::HmdMatrix34_t standing{};
            if (!captureNative(panel, target_) ||
                overlay_->GetTransformForOverlayCoordinates(target_, vr::TrackingUniverseStanding, {{0.5f, 0.5f}}, &standing) != vr::VROverlayError_None ||
                !apply(panel, standing)) {
                std::fprintf(stderr, "[frame-home] Gamescope app %u could not be anchored\n", app);
                return;
            }
            pins_.push_back(Pin{home_, app, transform(rig, standing)});
            if (writePins(file_, pins_)) {
                attached_[app] = panel;
                attempted_.insert(app);
                return;
            }
            restorePanel(panel);
        }
        pins_ = before;
        std::fprintf(stderr, "[frame-home] couldn't save app pins\n");
    }

    static void launch(uint32_t app) {
#ifdef __linux__
        const uint64_t game = (app & 0x80000000u) ? (static_cast<uint64_t>(app) << 32) | 0x02000000ull : app;
        homeos::run({"/usr/bin/steam", "steam://rungameid/" + std::to_string(game)}, 0, false);
#endif
    }

    bool makeButton() {
        if (overlay_->CreateOverlay("framehome.apps.pin", "Pin app to home", &button_) != vr::VROverlayError_None)
            return false;
        overlay_->SetOverlayWidthInMeters(button_, 0.15f);
        overlay_->SetOverlayInputMethod(button_, vr::VROverlayInputMethod_Mouse);
        overlay_->SetOverlayFlag(button_, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible, true);
        return true;
    }

    void hideButton() {
        if (buttonShown_) overlay_->HideOverlay(button_);
        buttonShown_ = false;
    }

    void paintButton(uint32_t app) {
        constexpr int size = 96;
        std::array<uint8_t, size * size * 4> pixels{};
        const bool pinned = isPinned(app);
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x) {
                const int dx = std::max(10 - x, x - 85), dy = std::max(10 - y, y - 85);
                if (std::max(dx, 0) * std::max(dx, 0) + std::max(dy, 0) * std::max(dy, 0) > 90) continue;
                uint8_t* p = &pixels[(y * size + x) * 4];
                const bool icon = (y >= 22 && y <= 28 && x >= 33 && x <= 63) ||
                                  (y > 28 && y < 48 && x >= 41 && x <= 55) ||
                                  (y >= 48 && y <= 55 && x >= 29 && x <= 67) ||
                                  (y > 55 && y <= 73 && x >= 46 && x <= 50);
                p[0] = icon ? 250 : pinned ? 165 : 34;
                p[1] = icon ? 242 : pinned ? 93 : 37;
                p[2] = icon ? 230 : pinned ? 36 : 41;
                p[3] = 255;
            }
        overlay_->SetOverlayName(button_, pinned ? "Unpin app from this home" : "Pin app to this home");
        overlay_->SetOverlayRaw(button_, pixels.data(), size, size, 4);
        paintedApp_ = app;
        paintedPinned_ = pinned;
    }
};
} // namespace worldapps
