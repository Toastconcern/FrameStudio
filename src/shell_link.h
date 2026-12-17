#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <new>
#include <cstdlib>

#ifdef __linux__
#include <fcntl.h>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// The renderer owns the player rig. The shell owns its windows and reports when its pointer has input.
namespace frameshell {

inline constexpr std::array<float, 16> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

struct View {
    std::array<float, 16> rig = identity;
    uint32_t world = 0;
    uint32_t game = 0;
};

struct Shared {
    std::atomic<uint32_t> sequence{0};
    std::array<std::atomic<float>, 16> rig{};
    std::atomic<uint32_t> world{0}, game{0};
    std::atomic<uint64_t> captureUntil{0};
    std::atomic<bool> openRequested{false};
    uint32_t ownerPid = 0;

    Shared() {
        for (size_t i = 0; i < rig.size(); ++i) rig[i] = identity[i];
    }

    void publish(const View& next) {
        sequence.fetch_add(1);
        for (size_t i = 0; i < rig.size(); ++i) rig[i] = next.rig[i];
        world = next.world;
        game = next.game;
        sequence.fetch_add(1);
    }

    bool read(View& view) const {
        const auto before = sequence.load();
        if (before & 1u) return false;
        View next;
        for (size_t i = 0; i < rig.size(); ++i) next.rig[i] = rig[i].load();
        next.world = world.load();
        next.game = game.load();
        if (sequence.load() != before) return false;
        view = next;
        return true;
    }
};

class Link {
public:
    Link() = default;
    Link(const Link&) = delete;
    Link& operator=(const Link&) = delete;
    ~Link() {
#ifdef __linux__
        if (state_) ::munmap(state_, sizeof(Shared));
        if (owner_) ::unlink(path_.c_str());
#endif
    }

    bool create() {
#ifdef __linux__
        path_ = path();
        if (path_.empty()) return false;
        std::string stage = path_ + ".XXXXXX";
        const int fd = ::mkostemp(stage.data(), O_CLOEXEC);
        if (fd < 0) return false;
        if (::ftruncate(fd, sizeof(Shared)) == 0) {
            void* memory = ::mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (memory != MAP_FAILED) {
                state_ = new (memory) Shared;
                state_->ownerPid = static_cast<uint32_t>(::getpid());
                if (::rename(stage.c_str(), path_.c_str()) == 0) owner_ = true;
                else { ::munmap(state_, sizeof(Shared)); state_ = nullptr; }
            }
        }
        ::close(fd);
        if (!owner_) ::unlink(stage.c_str());
        return owner_;
#else
        return false;
#endif
    }

    void publish(const float rig[16], uint32_t world, uint32_t game) {
#ifdef __linux__
        connect();
#endif
        if (!state_) return;
        View next;
        for (size_t i = 0; i < next.rig.size(); ++i) next.rig[i] = rig[i];
        next.world = world;
        next.game = game;
        if (published_ && last_.world == world && last_.game == game && last_.rig == next.rig) return;
        state_->publish(next);
        last_ = next;
        published_ = true;
    }

    void read(View& view) const { if (state_) state_->read(view); }

    void capture(bool active) {
        if (state_) state_->captureUntil = active ? now() + 250 : 0;
    }

    bool captured() const {
        return state_ && state_->captureUntil.load() > now();
    }

    bool requestOpen() {
#ifdef __linux__
        connect();
        if (!state_ || !state_->ownerPid || ::kill(static_cast<pid_t>(state_->ownerPid), 0) != 0) return false;
        state_->openRequested = true;
        return true;
#else
        return false;
#endif
    }

    bool takeOpenRequest() {
        return state_ && state_->openRequested.exchange(false);
    }

private:
    static uint64_t now() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

#ifdef __linux__
    static std::string path() {
        const char* runtime = std::getenv("XDG_RUNTIME_DIR");
        return runtime && *runtime ? std::string(runtime) + "/frame-shell-view" : std::string();
    }

    void connect() {
        const uint64_t tick = now();
        if (tick < nextCheck_) return;
        nextCheck_ = tick + 500;
        if (path_.empty()) path_ = path();
        if (path_.empty()) return;
        const int fd = ::open(path_.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return;
        struct stat info{};
        if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == ::getuid() &&
            info.st_size == sizeof(Shared) && (!state_ || info.st_ino != inode_)) {
            void* memory = ::mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (memory != MAP_FAILED) {
                if (state_) ::munmap(state_, sizeof(Shared));
                state_ = static_cast<Shared*>(memory);
                inode_ = info.st_ino;
                published_ = false;
            }
        }
        ::close(fd);
    }

    std::string path_;
    ino_t inode_ = 0;
    uint64_t nextCheck_ = 0;
    bool owner_ = false;
#endif
    Shared* state_ = nullptr;
    View last_{};
    bool published_ = false;
};

} // namespace frameshell
