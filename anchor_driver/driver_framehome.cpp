// framehome SteamVR driver: two invisible devices. The world anchor, posed from Frame Home's shared memory; and the
// glide device, the anchor's pose carried by an eased offset that runs out to nothing: a window parented to it for
// the while (patch_dashboard.py's __fhPlace) slides to its place as smoothly as the compositor draws, every pose
// worked out here a thousand times a second, not stepped by the dashboard's scripts.
#include "openvr_driver.h"
#include "anchor_link.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

using namespace vr;

namespace {
DriverPose_t toDriver(const anchorlink::Pose& p, bool valid) {
    DriverPose_t d{};
    d.qWorldFromDriverRotation.w = 1;
    d.qDriverFromHeadRotation.w = 1;
    d.qRotation.w = p.rot[0]; d.qRotation.x = p.rot[1]; d.qRotation.y = p.rot[2]; d.qRotation.z = p.rot[3];
    for (int i = 0; i < 3; ++i) { d.vecPosition[i] = p.pos[i]; d.vecVelocity[i] = p.vel[i]; d.vecAngularVelocity[i] = p.angVel[i]; }
    const uint64_t now = anchorlink::nowNs();
    // When the pose is true (Frame Home stamps each with the moment its frame is shown, usually a little ahead).
    d.poseTimeOffset = p.stampNs ? (double(int64_t(p.stampNs - now)) * 1e-9) : 0;
    if (std::abs(d.poseTimeOffset) > 0.1) { d.poseTimeOffset = 0; for (int i = 0; i < 3; ++i) d.vecVelocity[i] = d.vecAngularVelocity[i] = 0; }
    d.poseIsValid = valid;
    d.deviceIsConnected = true;
    d.result = TrackingResult_Running_OK;
    return d;
}

// Quaternions (w, x, y, z) and the little the glide needs.
struct Q { double w, x, y, z; };
Q mul(const Q& a, const Q& b) {
    return {a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z, a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w};
}
void rot(const Q& q, const double v[3], double out[3]) {
    const Q p = mul(mul(q, Q{0, v[0], v[1], v[2]}), Q{q.w, -q.x, -q.y, -q.z});
    out[0] = p.x; out[1] = p.y; out[2] = p.z;
}
Q slerpToIdentity(const Q& a, double k) {   // a at k = 0, identity at k = 1
    Q b{1, 0, 0, 0};
    double d = a.w;   // dot with identity
    Q s = a;
    if (d < 0) { s = {-a.w, -a.x, -a.y, -a.z}; d = -d; }
    double wa, wb;
    if (d > 0.9995) { wa = 1 - k; wb = k; }
    else { const double th = std::acos(std::min(1.0, d)); wa = std::sin((1 - k) * th) / std::sin(th); wb = std::sin(k * th) / std::sin(th); }
    Q r{s.w * wa + b.w * wb, s.x * wa, s.y * wa, s.z * wa};
    const double n = std::sqrt(r.w * r.w + r.x * r.x + r.y * r.y + r.z * r.z);
    return {r.w / n, r.x / n, r.y / n, r.z / n};
}

// A glide: the offset (in the anchor's space) the glide device starts at, eased (cubic out) to none over `ms`,
// starting `delayMs` after it was asked for. Asked through SteamVR's settings, section "framehome", key "glide":
// "nonce delayMs ms px py pz qw qx qy qz".
struct Glide {
    std::mutex m;
    std::string seen;
    double pos[3] = {0, 0, 0};
    Q q{1, 0, 0, 0};
    uint64_t startNs = 0, durNs = 0;
    void ask(const std::string& text) {
        std::lock_guard<std::mutex> l(m);
        if (text == seen) return;
        seen = text;
        unsigned long long nonce = 0;
        double delay = 0, ms = 0, p[3], r[4];
        if (std::sscanf(text.c_str(), "%llu %lf %lf %lf %lf %lf %lf %lf %lf %lf", &nonce, &delay, &ms, &p[0], &p[1], &p[2], &r[0], &r[1], &r[2], &r[3]) != 10) return;
        const double n = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3]);
        if (!(n > 1e-6) || !(ms >= 0 && ms < 5000) || !(delay >= 0 && delay < 2000) || !std::isfinite(p[0] + p[1] + p[2])) return;
        for (int i = 0; i < 3; ++i) pos[i] = p[i];
        q = {r[0] / n, r[1] / n, r[2] / n, r[3] / n};
        startNs = anchorlink::nowNs() + uint64_t(delay * 1e6);
        durNs = uint64_t(ms * 1e6);
        if (VRDriverLog()) { char b[200]; std::snprintf(b, sizeof b, "framehome: glide %.0f ms from %.3f %.3f %.3f\n", ms, p[0], p[1], p[2]); VRDriverLog()->Log(b); }
    }
    // The offset at time t: position and turn.
    void at(uint64_t t, double p[3], Q& r) {
        std::lock_guard<std::mutex> l(m);
        double k = t <= startNs ? 0 : durNs == 0 ? 1 : std::min(1.0, double(t - startNs) / double(durNs));
        if (!startNs) k = 1;
        const double e = 1 - (1 - k) * (1 - k) * (1 - k);
        for (int i = 0; i < 3; ++i) p[i] = pos[i] * (1 - e);
        r = slerpToIdentity(q, e);
    }
};
Glide g_glide;

// A test (framehome.wiggle "<nonce> <seconds> <metres>"): the anchor swayed side to side (raw x, 0.7 Hz) for that
// long, so whether windows keep up with a moving world can be measured with nobody walking.
struct Wiggle {
    std::mutex m;
    std::string lastText;
    uint64_t until = 0, from = 0;
    double amp = 0;
    void ask(const std::string& text) {
        std::lock_guard<std::mutex> l(m);
        if (text == lastText) return;
        lastText = text;
        double secs = 0, a = 0; char nonce[64] = {};
        if (std::sscanf(text.c_str(), "%63s %lf %lf", nonce, &secs, &a) != 3 || !(secs > 0 && secs <= 20) || !(std::fabs(a) <= 1)) return;
        from = anchorlink::nowNs(); until = from + static_cast<uint64_t>(secs * 1e9); amp = a;
        activeUntil.store(until);
        VRDriverLog()->Log(("framehome: wiggle " + text).c_str());
    }
    std::atomic<uint64_t> activeUntil{0};   // (read every millisecond without the lock: 0 when no test runs)
    bool on(uint64_t t) { const uint64_t u = activeUntil.load(std::memory_order_relaxed); return u && t < u; }
    void apply(anchorlink::Pose& p) {
        const uint64_t t = p.stampNs ? p.stampNs : anchorlink::nowNs();
        std::lock_guard<std::mutex> l(m);
        if (t < from || t >= until) return;
        const double w = 2 * 3.14159265358979 * 0.7, x = (t - from) * 1e-9;
        p.pos[0] += amp * std::sin(w * x);
        p.vel[0] += amp * w * std::cos(w * x);
    }
};
Wiggle g_wiggle;

class Anchor : public ITrackedDeviceServerDriver {
public:
    explicit Anchor(bool glide = false) : glide_(glide) {}
    EVRInitError Activate(uint32_t id) override {
        id_ = id;
        auto c = VRProperties()->TrackedDeviceToPropertyContainer(id);
        VRProperties()->SetStringProperty(c, Prop_ModelNumber_String, glide_ ? "Frame Home glide" : "Frame Home world anchor");
        VRProperties()->SetStringProperty(c, Prop_ManufacturerName_String, "Frame Home");
        VRProperties()->SetStringProperty(c, Prop_RenderModelName_String, "{framehome}framehome_anchor");   // nothing to see
        VRProperties()->SetStringProperty(c, Prop_ControllerType_String, "framehome_anchor");
        VRProperties()->SetStringProperty(c, Prop_InputProfilePath_String, "");
        VRProperties()->SetBoolProperty(c, Prop_NeverTracked_Bool, false);
        VRProperties()->SetBoolProperty(c, Prop_WillDriftInYaw_Bool, false);
        VRProperties()->SetBoolProperty(c, Prop_DeviceProvidesBatteryStatus_Bool, false);
        VRProperties()->SetBoolProperty(c, Prop_Identifiable_Bool, false);
        VRProperties()->SetInt32Property(c, Prop_ControllerRoleHint_Int32, TrackedControllerRole_OptOut);
        run_ = true;
        thread_ = std::thread([this] { loop(); });
        return VRInitError_None;
    }
    void Deactivate() override { run_ = false; if (thread_.joinable()) thread_.join(); id_ = k_unTrackedDeviceIndexInvalid; }
    void EnterStandby() override {}
    void* GetComponent(const char*) override { return nullptr; }
    void DebugRequest(const char*, char* r, uint32_t n) override { if (n) r[0] = 0; }
    DriverPose_t GetPose() override { return toDriver(glide_ ? glided(last_) : last_, true); }

private:
    void loop() {
        anchorlink::Shared* s = nullptr;
        uint32_t seen = ~0u;
        auto lastPush = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        while (run_) {
            if (!s) s = anchorlink::map(true);
            anchorlink::Pose p; uint32_t q;
            const auto now = std::chrono::steady_clock::now();
            bool fresh = s && anchorlink::read(s, p, q) && q != seen;
            if (fresh) { seen = q; last_ = p; }
            if (glide_) {   // every millisecond: the anchor carried by the glide's offset now
                if (now - lastPush > std::chrono::milliseconds(50) && !fresh) { last_.stampNs = 0; for (int i = 0; i < 3; ++i) last_.vel[i] = last_.angVel[i] = 0; }
                if (fresh) lastPush = now;
                VRServerDriverHost()->TrackedDevicePoseUpdated(id_, toDriver(glided(last_), true), sizeof(DriverPose_t));
            } else if (g_wiggle.on(anchorlink::nowNs())) {   // (a test: every millisecond, swayed)
                anchorlink::Pose w = last_;
                if (!fresh && now - lastPush > std::chrono::milliseconds(50)) { w.stampNs = 0; for (int i = 0; i < 3; ++i) w.vel[i] = w.angVel[i] = 0; }
                else if (fresh) lastPush = now;
                g_wiggle.apply(w);
                VRServerDriverHost()->TrackedDevicePoseUpdated(id_, toDriver(w, true), sizeof(DriverPose_t));
            } else if (fresh || now - lastPush > std::chrono::milliseconds(50)) {
                if (!fresh) { last_.stampNs = 0; for (int i = 0; i < 3; ++i) last_.vel[i] = last_.angVel[i] = 0; }
                VRServerDriverHost()->TrackedDevicePoseUpdated(id_, toDriver(last_, true), sizeof(DriverPose_t));
                lastPush = now;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(1000));
        }
    }
    // The anchor's pose (as true at a's stamp, moving as a's velocities say) carried by the glide's offset at that
    // moment; its velocities the anchor's plus the glide's own (from the offset 2 ms on).
    static anchorlink::Pose glided(const anchorlink::Pose& a) {
        const uint64_t now = anchorlink::nowNs(), t = a.stampNs ? a.stampNs : now, dt = 2000000;
        const Q aq{a.rot[0], a.rot[1], a.rot[2], a.rot[3]};
        auto compose = [&](uint64_t when, double pos[3], Q& q) {
            double gp[3]; Q gq; g_glide.at(when, gp, gq);
            double w[3]; rot(aq, gp, w);
            for (int i = 0; i < 3; ++i) pos[i] = a.pos[i] + w[i];
            q = mul(aq, gq);
        };
        double p0[3], p1[3]; Q q0, q1;
        compose(t, p0, q0); compose(t + dt, p1, q1);
        anchorlink::Pose o = a;
        for (int i = 0; i < 3; ++i) o.pos[i] = p0[i];
        o.rot[0] = q0.w; o.rot[1] = q0.x; o.rot[2] = q0.y; o.rot[3] = q0.z;
        // its own turning: q1 = d * q0, d's axis-angle over dt (in tracking space, as angVel is)
        Q d = mul(q1, Q{q0.w, -q0.x, -q0.y, -q0.z});
        if (d.w < 0) d = {-d.w, -d.x, -d.y, -d.z};
        const double s = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z), ang = 2 * std::atan2(s, d.w), k = s > 1e-9 ? ang / s / (dt * 1e-9) : 0;
        for (int i = 0; i < 3; ++i) o.vel[i] = a.vel[i] + (p1[i] - p0[i]) / (dt * 1e-9);
        o.angVel[0] = a.angVel[0] + d.x * k; o.angVel[1] = a.angVel[1] + d.y * k; o.angVel[2] = a.angVel[2] + d.z * k;
        if (!a.stampNs) o.stampNs = now;
        return o;
    }
    bool glide_ = false;
    uint32_t id_ = k_unTrackedDeviceIndexInvalid;
    std::atomic<bool> run_{false};
    std::thread thread_;
    anchorlink::Pose last_{{0, 0, 0}, {1, 0, 0, 0}, {}, {}, 0};
};

class Provider : public IServerTrackedDeviceProvider {
public:
    EVRInitError Init(IVRDriverContext* ctx) override {
        VR_INIT_SERVER_DRIVER_CONTEXT(ctx);
        VRServerDriverHost()->TrackedDeviceAdded("framehome_anchor", TrackedDeviceClass_GenericTracker, &anchor_);
        VRServerDriverHost()->TrackedDeviceAdded("framehome_glide", TrackedDeviceClass_GenericTracker, &glide_);
        return VRInitError_None;
    }
    void Cleanup() override { VR_CLEANUP_SERVER_DRIVER_CONTEXT(); }
    const char* const* GetInterfaceVersions() override { return k_InterfaceVersions; }
    void RunFrame() override {
        VREvent_t e;
        while (VRServerDriverHost()->PollNextEvent(&e, sizeof e)) {}
        // a glide asked for by the dashboard (each frame: a setting read here is a lookup, not a message)
        char b[256] = {};
        EVRSettingsError err = VRSettingsError_None;
        VRSettings()->GetString("framehome", "glide", b, sizeof b, &err);
        if (err == VRSettingsError_None && b[0]) g_glide.ask(b);
        // the sway test (framehome.wiggle): looked for four times a second, not every frame
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextWiggleRead_) {
            nextWiggleRead_ = now + std::chrono::milliseconds(250);
            char w[128] = {};
            err = VRSettingsError_None;
            VRSettings()->GetString("framehome", "wiggle", w, sizeof w, &err);
            if (err == VRSettingsError_None && w[0]) g_wiggle.ask(w);
        }
    }
    bool ShouldBlockStandbyMode() override { return false; }
    void EnterStandby() override {}
    void LeaveStandby() override {}
private:
    std::chrono::steady_clock::time_point nextWiggleRead_{};
    Anchor anchor_;
    Anchor glide_{true};
};
Provider g_provider;
}

extern "C" __attribute__((visibility("default"))) void* HmdDriverFactory(const char* iface, int* ret) {
    if (std::strcmp(iface, IServerTrackedDeviceProvider_Version) == 0) return &g_provider;
    if (ret) *ret = VRInitError_Init_InterfaceNotFound;
    return nullptr;
}
