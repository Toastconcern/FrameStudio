// Steam's background work kept behind VR (Linux; the headset). While a game downloads, Steam's decompress and
// install workers take every core at the same priority as the headset's tracking (XRService), and tracking falls
// behind: the world and the windows hitch. Its shader precompiling (fossilize_replay) does the same while a game plays.
// Those threads (only those: the games are processes of their own, and stay as they are) get nice 19 here, so they
// still use every core nobody else wants and the download goes as fast, but tracking, the compositor and Frame Home
// always come first. Nothing to undo: Steam's next start makes them anew.
#pragma once
#ifdef __linux__
#include <dirent.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <thread>

namespace calm {

// A process's or thread's name (/proc/.../comm, at most 15 characters).
inline bool readName(const char* path, char* out, size_t n) {
    FILE* f = std::fopen(path, "re");
    if (!f) return false;
    const bool ok = std::fgets(out, int(n), f) != nullptr;
    std::fclose(f);
    if (ok) out[std::strcspn(out, "\n")] = 0;
    return ok;
}

// Steam's threads that only do background work: content jobs, downloads, decompression, disk.
inline bool backgroundSteamThread(const char* name) {
    static const char* kPrefixes[] = {"CJobMgr", "CHTTPClient", "steam:z", "steam:disk", "HTTPDownload", "ContentUpd"};
    for (const char* p : kPrefixes)
        if (std::strncmp(name, p, std::strlen(p)) == 0) return true;
    return false;
}

// One pass over /proc: returns how many threads it moved back.
inline int pass(std::set<long>& done) {
    int moved = 0;
    const uid_t me = getuid();
    DIR* procs = opendir("/proc");
    if (!procs) return 0;
    char path[96], name[32];
    while (dirent* p = readdir(procs)) {
        const long pid = std::strtol(p->d_name, nullptr, 10);
        if (pid <= 0) continue;
        std::snprintf(path, sizeof path, "/proc/%ld", pid);
        struct stat st {};
        if (stat(path, &st) != 0 || st.st_uid != me) continue;
        std::snprintf(path, sizeof path, "/proc/%ld/comm", pid);
        if (!readName(path, name, sizeof name)) continue;
        const bool steam = std::strcmp(name, "steam") == 0;
        const bool shaders = std::strncmp(name, "fossilize_repl", 14) == 0;
        if (!steam && !shaders) continue;
        std::snprintf(path, sizeof path, "/proc/%ld/task", pid);
        DIR* tasks = opendir(path);
        if (!tasks) continue;
        while (dirent* t = readdir(tasks)) {
            const long tid = std::strtol(t->d_name, nullptr, 10);
            if (tid <= 0 || done.count(tid)) continue;
            if (steam) {
                std::snprintf(path, sizeof path, "/proc/%ld/task/%ld/comm", pid, tid);
                if (!readName(path, name, sizeof name) || !backgroundSteamThread(name)) continue;
            }
            if (setpriority(PRIO_PROCESS, id_t(tid), 19) == 0) { done.insert(tid); ++moved; }
        }
        closedir(tasks);
    }
    closedir(procs);
    return moved;
}

// Runs for as long as the process does (the panel: while SteamVR does), a pass every 3 s at the lowest priority.
inline void start(void (*log)(int moved)) {
    std::thread([log] {
        setpriority(PRIO_PROCESS, 0, 19);   // this thread only (Linux: a thread's own nice)
        std::set<long> done;
        for (;;) {
            if (const int n = pass(done); n > 0 && log) log(n);
            if (done.size() > 4096) done.clear();   // thread ids come back around; a cleared one is just set again
            std::this_thread::sleep_for(std::chrono::seconds(3));
        }
    }).detach();
}

}  // namespace calm
#endif
