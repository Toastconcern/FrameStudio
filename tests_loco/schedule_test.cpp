// The schedule's times (src/schedule.h): which one is in effect, which comes next, the file round trip.
#include "schedule.h"

#include <cstdio>
#include <cstdlib>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++fails; } } while (0)

static std::time_t at(int y, int mo, int d, int h, int mi) {
    std::tm t{};
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d; t.tm_hour = h; t.tm_min = mi; t.tm_isdst = -1;
    return std::mktime(&t);
}

int main() {
    setenv("TZ", "America/Chicago", 1);
    tzset();
    const sched::Schedule s = sched::parse("on\n07:00\t1111111\tLodge.fenv\n17:30\t1111100\tSpace.fenv|vista.apk\n22:00\t0000011\tBeach.fenv\nbad line\n25:00\t1111111\tX.fenv\n09:00\t1111111\t../evil.fenv\n");
    CHECK(s.on);
    CHECK(s.entries.size() == 3);
    CHECK(s.entries[1].files.size() == 2 && s.entries[1].files[1] == "vista.apk");
    CHECK(sched::parse(sched::text(s)).entries.size() == 3);
    CHECK(sched::text(sched::parse(sched::text(s))) == sched::text(s));
    // Tuesday 15 Dec 2026, 18:53: the 17:30 weekday time is in effect; next is 07:00 Wednesday.
    std::pair<int, std::time_t> e = sched::inEffect(s, at(2026, 12, 15, 18, 53));
    CHECK(e.first == 1 && e.second == at(2026, 12, 15, 17, 30));
    std::pair<int, std::time_t> n = sched::upNext(s, at(2026, 12, 15, 18, 53));
    CHECK(n.first == 0 && n.second == at(2026, 12, 16, 7, 0));
    // Tuesday 06:00: yesterday's (Monday) 17:30 still in effect.
    e = sched::inEffect(s, at(2026, 12, 15, 6, 0));
    CHECK(e.first == 1 && e.second == at(2026, 12, 14, 17, 30));
    // Saturday 23:00: the weekend 22:00; Saturday 18:00: the 07:00 (17:30 is weekdays only).
    e = sched::inEffect(s, at(2026, 12, 19, 23, 0));
    CHECK(e.first == 2);
    e = sched::inEffect(s, at(2026, 12, 19, 18, 0));
    CHECK(e.first == 0 && e.second == at(2026, 12, 19, 7, 0));
    // Exactly at the time: in effect.
    e = sched::inEffect(s, at(2026, 12, 15, 7, 0));
    CHECK(e.first == 0 && e.second == at(2026, 12, 15, 7, 0));
    // Summer time starts 8 Mar 2026 (02:00 -> 03:00): 07:00 that day is still 07:00 local.
    e = sched::inEffect(s, at(2026, 3, 8, 8, 0));
    std::tm lt{};
    localtime_r(&e.second, &lt);
    CHECK(e.first == 0 && lt.tm_hour == 7 && lt.tm_min == 0);
    // No days ticked: never.
    sched::Schedule none = sched::parse("on\n07:00\t0000000\tA.fenv\n");
    CHECK(sched::inEffect(none, at(2026, 12, 15, 9, 0)).first == -1);
    CHECK(sched::upNext(none, at(2026, 12, 15, 9, 0)).first == -1);
    CHECK(sched::clock12(0) == "12:00 AM" && sched::clock12(12 * 60 + 5) == "12:05 PM" && sched::clock12(17 * 60 + 30) == "5:30 PM");
    std::printf(fails ? "schedule: %d failed\n" : "schedule: ok\n", fails);
    return fails ? 1 : 0;
}
