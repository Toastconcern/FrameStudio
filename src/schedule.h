// Changing the environment at set times, by the headset's clock.
//
// ~/frame-home/schedule.txt, written by the Environments panel's Schedule page:
//   on                                  (or "off": kept, not used)
//   07:00<TAB>1111100<TAB>Lodge.fenv     a time, its days (Monday first, 1 = on) and the environment (current's lines, "|")
//   20:30<TAB>1111111<TAB>Space.fenv
// ~/frame-home/schedule-state holds when the last time came (seconds since 1970): each time is used once, when it
// comes, so a home picked by hand in between stays until the next time. A headset off at 07:00 and on at 09:00 shows
// the 07:00 home (the time came while it was off).
#pragma once

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <sstream>
#include <string>
#include <vector>

namespace sched {

struct Entry {
    int minute = 0;                  // of the day, 0..1439
    uint8_t days = 0x7f;             // bit 0 Monday .. bit 6 Sunday
    std::vector<std::string> files;  // the environment: current's lines
};

struct Schedule {
    bool on = false;
    std::vector<Entry> entries;
};

inline std::string joinFiles(const std::vector<std::string>& f) {
    std::string s;
    for (size_t i = 0; i < f.size(); ++i) s += (i ? "|" : "") + f[i];
    return s;
}

inline Schedule parse(const std::string& text) {
    Schedule s;
    std::istringstream in(text);
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (first && (line == "on" || line == "off")) { s.on = line == "on"; first = false; continue; }
        first = false;
        const size_t t1 = line.find('\t'), t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
        if (t2 == std::string::npos || t1 != 5 || line[2] != ':') continue;
        const int h = std::atoi(line.substr(0, 2).c_str()), m = std::atoi(line.substr(3, 2).c_str());
        if (h < 0 || h > 23 || m < 0 || m > 59) continue;
        Entry e;
        e.minute = h * 60 + m;
        const std::string days = line.substr(t1 + 1, t2 - t1 - 1);
        if (days.size() != 7) continue;
        e.days = 0;
        for (int d = 0; d < 7; ++d) if (days[d] == '1') e.days |= 1 << d;
        std::istringstream files(line.substr(t2 + 1));
        for (std::string f; std::getline(files, f, '|');)
            if (!f.empty() && f.find_first_of("/\\") == std::string::npos && f.find("..") == std::string::npos) e.files.push_back(f);
        if (!e.files.empty()) s.entries.push_back(std::move(e));
    }
    return s;
}

inline std::string text(const Schedule& s) {
    std::string out = s.on ? "on\n" : "off\n";
    for (const Entry& e : s.entries) {
        const int m = std::clamp(e.minute, 0, 1439);
        char t[16];
        std::snprintf(t, sizeof t, "%02d:%02d", m / 60, m % 60);
        out += t;
        out += '\t';
        for (int d = 0; d < 7; ++d) out += (e.days >> d & 1) ? '1' : '0';
        out += '\t' + joinFiles(e.files) + '\n';
    }
    return out;
}

// The local time of `t` (localtime_r isn't on Windows; localtime_s is, with its arguments the other way round).
inline std::tm localTime(std::time_t t) {
    std::tm out{};
#ifdef _WIN32
    localtime_s(&out, &t);
#else
    localtime_r(&t, &out);
#endif
    return out;
}

// Monday 0 .. Sunday 6 (tm_wday is Sunday 0).
inline int weekday(const std::tm& t) { return (t.tm_wday + 6) % 7; }

// When entry e last came at or before `now`, within the last 8 days; -1 never (no days ticked).
inline std::time_t lastTime(const Entry& e, std::time_t now) {
    const std::tm today = localTime(now);
    for (int back = 0; back < 8; ++back) {
        std::tm t = today;
        t.tm_mday -= back;
        t.tm_hour = e.minute / 60;
        t.tm_min = e.minute % 60;
        t.tm_sec = 0;
        t.tm_isdst = -1;                       // (mktime works out summer time for that day)
        const std::time_t when = std::mktime(&t);
        if (when == -1 || when > now) continue;
        if (e.days >> weekday(t) & 1) return when;
    }
    return -1;
}

// When entry e next comes after `now`; -1 never.
inline std::time_t nextTime(const Entry& e, std::time_t now) {
    const std::tm today = localTime(now);
    for (int ahead = 0; ahead < 8; ++ahead) {
        std::tm t = today;
        t.tm_mday += ahead;
        t.tm_hour = e.minute / 60;
        t.tm_min = e.minute % 60;
        t.tm_sec = 0;
        t.tm_isdst = -1;
        const std::time_t when = std::mktime(&t);
        if (when == -1 || when <= now) continue;
        if (e.days >> weekday(t) & 1) return when;
    }
    return -1;
}

// The entry whose time came last (its index, and when), or -1 / -1. Of two at the same time, the later one in the list.
inline std::pair<int, std::time_t> inEffect(const Schedule& s, std::time_t now) {
    std::pair<int, std::time_t> best{-1, -1};
    for (size_t i = 0; i < s.entries.size(); ++i)
        if (const std::time_t t = lastTime(s.entries[i], now); t >= 0 && t >= best.second) best = {static_cast<int>(i), t};
    return best;
}

// The entry that comes next, and when, or -1 / -1.
inline std::pair<int, std::time_t> upNext(const Schedule& s, std::time_t now) {
    std::pair<int, std::time_t> best{-1, -1};
    for (size_t i = 0; i < s.entries.size(); ++i)
        if (const std::time_t t = nextTime(s.entries[i], now); t >= 0 && (best.second < 0 || t < best.second)) best = {static_cast<int>(i), t};
    return best;
}

// "7:00 AM": the minute of the day on a 12-hour clock.
inline std::string clock12(int minute) {
    const int h = minute / 60 % 24, m = minute % 60;
    char b[16];
    std::snprintf(b, sizeof b, "%d:%02d %s", h % 12 == 0 ? 12 : h % 12, m, h < 12 ? "AM" : "PM");
    return b;
}

}  // namespace sched
