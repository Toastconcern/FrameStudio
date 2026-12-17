#pragma once

#include <charconv>
#include <cstdint>
#include <string_view>

namespace gamescope {

inline uint32_t focusedGame(std::string_view line) {
    constexpr std::string_view property = "GAMESCOPE_FOCUSED_APP = ";
    if (line.substr(0, property.size()) != property) return 0;
    line.remove_prefix(property.size());
    uint32_t app = 0;
    const auto result = std::from_chars(line.data(), line.data() + line.size(), app);
    if (result.ec != std::errc{} || result.ptr != line.data() + line.size()) return 0;
    return app == 769 || app == UINT32_MAX ? 0 : app; // 769 is Steam's own UI.
}

} // namespace gamescope

#ifdef __linux__
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

// Gamescope reports flat-game focus separately from OpenVR scene focus. Follow the Xwayland
// root property with one watcher instead of asking SteamVR or starting xprop every frame.
class GamescopeFocus {
public:
    GamescopeFocus() = default;
    GamescopeFocus(const GamescopeFocus&) = delete;
    GamescopeFocus& operator=(const GamescopeFocus&) = delete;
    ~GamescopeFocus() {
        if (fd_ >= 0) ::close(fd_);
        if (pid_ > 0) {
            ::kill(pid_, SIGTERM);
            while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }

    uint32_t game() {
        if (!std::getenv("GAMESCOPE_WAYLAND_DISPLAY") || !std::getenv("DISPLAY")) return 0;
        const auto now = std::chrono::steady_clock::now();
        if (fd_ < 0 && now >= retry_) {
            retry_ = now + std::chrono::seconds(2);
            if (pid_ > 0) {
                const pid_t exited = ::waitpid(pid_, nullptr, WNOHANG);
                if (exited == pid_ || (exited < 0 && errno == ECHILD)) pid_ = -1;
            }
            if (pid_ <= 0) start();
        }
        if (fd_ < 0) return app_;
        char data[512];
        for (;;) {
            const ssize_t count = ::read(fd_, data, sizeof data);
            if (count > 0) {
                pending_.append(data, static_cast<size_t>(count));
                for (size_t end; (end = pending_.find('\n')) != std::string::npos;) {
                    app_ = gamescope::focusedGame(std::string_view(pending_).substr(0, end));
                    pending_.erase(0, end + 1);
                }
                continue;
            }
            if (count < 0 && errno == EINTR) continue;
            if (count == 0 || errno != EAGAIN) {
                ::close(fd_);
                fd_ = -1;
                pending_.clear();
            }
            return app_;
        }
    }

private:
    void start() {
        int fds[2];
        if (::pipe2(fds, O_CLOEXEC) < 0) return;
        if (::fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0) {
            const pid_t parent = ::getpid();
            pid_ = ::fork();
            if (pid_ == 0) {
                // Frame Home can be stopped without running destructors, for example by a panel restart.
                if (::prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || ::getppid() != parent) ::_exit(1);
                const int errors = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
                if (errors < 0 || ::dup2(errors, STDERR_FILENO) < 0 || ::dup2(fds[1], STDOUT_FILENO) < 0) ::_exit(1);
                ::execl("/usr/bin/xprop", "xprop", "-spy", "-root", "-notype", "GAMESCOPE_FOCUSED_APP", static_cast<char*>(nullptr));
                ::_exit(1);
            }
            if (pid_ > 0) fd_ = fds[0];
        }
        if (fd_ < 0) ::close(fds[0]);
        ::close(fds[1]);
    }

    int fd_ = -1;
    pid_t pid_ = -1;
    uint32_t app_ = 0;
    std::string pending_;
    std::chrono::steady_clock::time_point retry_{};
};
#else
class GamescopeFocus {
public:
    uint32_t game() { return 0; }
};
#endif
