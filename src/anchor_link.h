// Frame Home world anchor: shared memory that Frame Home writes and the framehome SteamVR driver reads.
// The driver exposes it as an invisible tracked device whose pose is Frame Home's world origin in SteamVR's raw
// tracking space; SteamVR's dashboard parents float-in-world windows to it, so they stay put while you walk.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#if defined(__linux__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

namespace anchorlink {
constexpr const char* kShmName = "/framehome-anchor";
constexpr const char* kDevicePath = "/devices/framehome/framehome_anchor";
constexpr uint32_t kMagic = 0x46484131; // FHA1

struct Pose {
    double pos[3];     // raw tracking space, metres
    double rot[4];     // w, x, y, z
    double vel[3];     // m/s
    double angVel[3];  // rad/s, raw tracking space
    uint64_t stampNs;  // CLOCK_MONOTONIC when this pose was true
};

struct Shared {
    uint32_t magic;
    std::atomic<uint32_t> seq; // odd while being written
    Pose pose;
};

#if defined(__linux__)
inline uint64_t nowNs() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return uint64_t(t.tv_sec) * 1000000000ull + t.tv_nsec; }

inline Shared* map(bool create) {
    int fd = shm_open(kShmName, create ? (O_RDWR | O_CREAT) : O_RDWR, 0600);
    if (fd < 0) return nullptr;
    if (create) {
        struct stat st{};
        if (fstat(fd, &st) == 0 && st.st_size < (off_t)sizeof(Shared) && ftruncate(fd, sizeof(Shared)) != 0) { close(fd); return nullptr; }
    }
    void* p = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return nullptr;
    auto* s = static_cast<Shared*>(p);
    if (create && s->magic != kMagic) {
        std::memset(static_cast<void*>(s), 0, sizeof(Shared));
        s->pose.rot[0] = 1;
        s->magic = kMagic;
    }
    return s;
}

inline void write(Shared* s, const Pose& p) {
    uint32_t q = s->seq.load(std::memory_order_relaxed);
    s->seq.store(q + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    s->pose = p;
    std::atomic_thread_fence(std::memory_order_release);
    s->seq.store(q + 2, std::memory_order_release);
}

inline bool read(const Shared* s, Pose& out, uint32_t& seqOut) {
    for (int i = 0; i < 16; ++i) {
        uint32_t a = s->seq.load(std::memory_order_acquire);
        if (a & 1) continue;
        Pose p = s->pose;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s->seq.load(std::memory_order_relaxed) == a) { out = p; seqOut = a; return true; }
    }
    return false;
}
#endif
} // namespace anchorlink
