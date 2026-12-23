#ifndef ALARM_RULES_H
#define ALARM_RULES_H

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>

// When an alarm rings. No ESP-IDF in here: tests/ runs it on a computer. Times are seconds on the
// board clock, which holds local time, where they are not said to be UTC. Days: bit 0 = Monday ...
// bit 6 = Sunday, 0 = no repetition.

static constexpr int64_t kDay = 24 * 3600;
static constexpr int kLateSeconds = 5 * 60;  // missed by more than this, an alarm does not ring

inline bool IsAlarmDay(int days, int64_t time) {
    return days == 0 || (days >> ((time / kDay + 3) % 7) & 1);  // 1 January 1970 was a Thursday
}

// The first time after `now`
inline int64_t NextRing(int hour, int minute, int days, int64_t now) {
    int64_t when = now - now % kDay + hour * 3600 + minute * 60;
    while (when <= now || !IsAlarmDay(days, when)) {
        when += kDay;
    }
    return when;
}

// The last time up to `now`, 0 if that day is not one of its days
inline int64_t LastRing(int hour, int minute, int days, int64_t now) {
    int64_t when = now - now % kDay + hour * 3600 + minute * 60;
    if (when > now) {
        when -= kDay;
    }
    return IsAlarmDay(days, when) ? when : 0;
}

// Whether something set for `when` rings now, if everything up to `done` has been dealt with
inline bool RingsNow(int64_t when, int64_t done, int64_t now) {
    return when > done && when <= now && now - when < kLateSeconds;
}

// Whether `now` is between two times, "HH:MM", also over midnight. The same time twice = all day
inline bool IsNight(const std::string& start, const std::string& end, int64_t now) {
    auto minutes = [](const std::string& time) { return atoi(time.c_str()) * 60 + atoi(time.c_str() + 3); };
    const int from = minutes(start), to = minutes(end), at = now % kDay / 60;
    return from < to ? from <= at && at < to : from <= at || at < to;
}

// ---- summer time. The offset is how many minutes the board clock is ahead of UTC: 60 or 120 in Italy,
// 0 = not known, or a place with other rules, where only the server moves the clock.

// In the whole EU the clocks change on the last Sunday of March and of October, at 01:00 UTC
inline int ItalyOffset(int64_t utc) {
    using namespace std::chrono;
    const sys_seconds now{seconds{utc}};
    const auto year = year_month_day{floor<days>(now)}.year();
    const auto change = [year](month month) { return sys_days{year / month / Sunday[last]} + hours{1}; };
    return now >= change(March) && now < change(October) ? 120 : 60;
}

// The offset to remember when the server sets the clock: 0 if Italy has another one on that day
inline int KnownOffset(int64_t now, int offset) {
    return ItalyOffset(now - offset * 60) == offset ? offset : 0;
}

// Moves a clock on which summer time has begun or ended since it was last set or moved
inline bool MoveClock(int64_t& now, int& offset) {
    const int right = offset == 0 ? 0 : ItalyOffset(now - offset * 60);
    const bool moved = right != offset;
    now += (right - offset) * 60;
    offset = right;
    return moved;
}

// The UTC of a local time. What falls in the hour skipped in March is at its end, 03:00. The hour
// that comes twice in October counts with `offset`: 120 the first time, 60 the second.
inline int64_t ToUtc(int64_t local, int offset) {
    if (offset == 0) {
        return local;
    }
    for (int minutes : {offset, 180 - offset}) {
        if (ItalyOffset(local - minutes * 60) == minutes) {
            return local - minutes * 60;
        }
    }
    return local - local % 3600 - 3600;
}

// Whether a repeated alarm rings now. In October it rings the first time its hour comes, or just after
// the change if that found it still waiting: the board was off, or busy with another alarm.
inline bool RepeatedRings(int hour, int minute, int days, int64_t done, int64_t utc, int offset) {
    const int first_hour = offset == 0 ? 0 : 120;  // in winter this looks an hour ahead: no harm, it is not yet due
    return RingsNow(ToUtc(LastRing(hour, minute, days, utc + first_hour * 60), first_hour), done, utc);
}

// The same for one that rings once, at the local time `at`: that may also be meant in the second hour
inline bool OnceRings(int64_t at, int64_t done, int64_t utc, int offset) {
    return RingsNow(ToUtc(at, offset), done, utc) || (offset == 60 && RingsNow(ToUtc(at, 120), done, utc));
}

static constexpr const char* kDayNames[] = {"lunedi", "martedi", "mercoledi", "giovedi",
                                            "venerdi", "sabato", "domenica"};

// "lun,mar" or "tutti" -> days; -1 = not understood; an empty text is 0
inline int ParseDays(const std::string& text) {
    int days = 0;
    for (size_t start = 0; start < text.size();) {
        size_t end = text.find_first_of(", ", start);
        end = end == std::string::npos ? text.size() : end;
        std::string word = text.substr(start, end - start);
        start = end + 1;
        for (char& c : word) {
            c = c >= 'A' && c <= 'Z' ? c + 32 : c;
        }
        if (word.empty() || word == "e") {
            continue;
        }
        if (word == "tutti") {
            days = 127;
            continue;
        }
        int found = -1;
        word.resize(word.size() < 5 ? word.size() : 5);  // the accent of "lunedì" comes after
        for (int i = 0; i < 7 && word.size() >= 3; i++) {
            if (std::string(kDayNames[i]).compare(0, word.size(), word) == 0) {
                found = i;
            }
        }
        if (found < 0) {
            return -1;
        }
        days |= 1 << found;
    }
    return days;
}

inline std::string DaysText(int days) {
    if (days == 127) {
        return "tutti i giorni";
    }
    std::string text;
    for (int i = 0; i < 7; i++) {
        if (days >> i & 1) {
            text += (text.empty() ? "" : ",") + std::string(kDayNames[i], 3);
        }
    }
    return text.empty() ? "una volta" : text;
}

#endif  // ALARM_RULES_H
