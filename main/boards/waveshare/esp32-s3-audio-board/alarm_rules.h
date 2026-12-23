#ifndef ALARM_RULES_H
#define ALARM_RULES_H

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>

// When an alarm rings. No ESP-IDF in here: tests/ runs it on a computer. Times are seconds on the
// board clock, which holds local time, where they are not said to be UTC. Days: bit 0 = Monday ...
// bit 6 = Sunday, 0 = no repetition.

static constexpr int64_t kDay = 24 * 3600;
static constexpr int kLateSeconds = 5 * 60;  // missed by more than this, an alarm does not ring
static constexpr int kReminderLateSeconds = 2 * 3600;  // the same for a reminder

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
inline bool RingsNow(int64_t when, int64_t done, int64_t now, int late = kLateSeconds) {
    return when > done && when <= now && now - when < late;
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

// When (UTC) a repeated alarm rings next: the first moment after `utc` at which RepeatedRings says so
inline int64_t NextRepeatedUtc(int hour, int minute, int days, int64_t utc, int offset) {
    const int first_hour = offset == 0 ? 0 : 120;
    int64_t local = utc;  // the local time is ahead of it, so nothing is skipped
    do {
        local = NextRing(hour, minute, days, local);
    } while (ToUtc(local, first_hour) <= utc);
    return ToUtc(local, first_hour);
}

// ---- dates and reminders

// Year 0 = not known: then 29 February is good
inline bool IsDate(int day, int month, int year) {
    using namespace std::chrono;
    return day > 0 && month > 0 &&
           year_month_day{std::chrono::year(year == 0 ? 2000 : year), std::chrono::month(month),
                          std::chrono::day(day)}.ok();
}

// "2026-12-24" and an hour on the board clock; -1 = there is no such day
inline int64_t LocalTime(const std::string& date, int hour, int minute) {
    using namespace std::chrono;
    if (date.size() != 10 || date[4] != '-' || date[7] != '-') {
        return -1;
    }
    for (int i : {0, 1, 2, 3, 5, 6, 8, 9}) {
        if (date[i] < '0' || date[i] > '9') {
            return -1;
        }
    }
    const int y = atoi(date.c_str()), m = atoi(date.c_str() + 5), d = atoi(date.c_str() + 8);
    if (y < 1970 || !IsDate(d, m, y)) {
        return -1;
    }
    return sys_days{year(y) / month(m) / day(d)}.time_since_epoch().count() * kDay + hour * 3600 + minute * 60;
}

// The first midnight, today's included, that begins this day of the year. 29 February is on the 28th
// in the years that do not have it.
inline int64_t NextDate(int day, int month, int64_t now) {
    using namespace std::chrono;
    const sys_days today = floor<days>(sys_seconds{seconds{now}});
    for (auto y = year_month_day{today}.year();; ++y) {
        const year_month_day date{y, std::chrono::month(month), std::chrono::day(day)};
        const sys_days when = date.ok() ? sys_days{date} : sys_days{y / std::chrono::month(month) / last};
        if (when >= today) {
            return when.time_since_epoch().count() * kDay;
        }
    }
}

// Since when (UTC) a reminder is waiting to be said, 0 = it is not. Everything up to `done` (UTC) has
// been said. `date` is empty for the repeated ones.
inline int64_t ReminderDue(const std::string& date, int hour, int minute, int days, int64_t done, int64_t utc,
                           int offset) {
    if (done > utc + kLateSeconds) {  // said with a clock that was wrong
        done = 0;
    }
    const int first_hour = offset == 0 ? 0 : 120;
    const int64_t when = date.empty() ? LastRing(hour, minute, days, utc + first_hour * 60)
                                      : LocalTime(date, hour, minute);
    // In October the hour that comes twice: the first time, and for a date also the second
    for (int64_t due : {ToUtc(when, first_hour), date.empty() ? 0 : ToUtc(when, offset)}) {
        if (RingsNow(due, done, utc, kReminderLateSeconds)) {
            return due;
        }
    }
    return 0;
}

// Whether the moment of a reminder with a date has gone by
inline bool ReminderOver(const std::string& date, int hour, int minute, int64_t utc, int offset) {
    return ToUtc(LocalTime(date, hour, minute), offset) <= utc;
}

template <typename Reminder>
int64_t DueSince(const Reminder& it, int64_t utc, int offset) {
    return !it.on || it.at == 0 ? 0 : ReminderDue(it.date, it.hour, it.minute, it.days, it.at, utc, offset);
}

// The one to say now, the one that has been waiting longest; end() = none
template <typename Reminders>
auto FirstDue(const Reminders& reminders, int64_t utc, int offset) {
    auto first = reminders.end();
    int64_t since = 0;
    for (auto it = reminders.begin(); it != reminders.end(); ++it) {
        const int64_t due = DueSince(*it, utc, offset);
        if (due != 0 && (since == 0 || due < since)) {
            first = it;
            since = due;
        }
    }
    return first;
}

// Since when the last of them is waiting, 0 = none is
template <typename Reminders>
int64_t NewestDue(const Reminders& reminders, int64_t utc, int offset) {
    int64_t newest = 0;
    for (const auto& reminder : reminders) {
        newest = std::max(newest, DueSince(reminder, utc, offset));
    }
    return newest;
}

// It has been said: a repeated one comes back, one with a date goes off
template <typename Reminder>
void ReminderSaid(Reminder& reminder, int64_t utc) {
    reminder.on = reminder.date.empty();
    reminder.at = reminder.on ? utc : 0;
}

// What there is to write down without saying anything: a new one counts from now, and one with a date
// that nobody could say in time goes off. True = something has changed
template <typename Reminders>
bool SettleReminders(Reminders& reminders, int64_t utc, int offset) {
    bool changed = false;
    for (auto& reminder : reminders) {
        if (reminder.on && reminder.at == 0) {
            reminder.at = utc;
            changed = true;
        }
        if (reminder.on && !reminder.date.empty() && DueSince(reminder, utc, offset) == 0 &&
            ReminderOver(reminder.date, reminder.hour, reminder.minute, utc, offset)) {
            ReminderSaid(reminder, utc);
            changed = true;
        }
    }
    return changed;
}

// How long to wait before trying again to say a reminder that the server did not say
inline int RetrySeconds(int tries) {
    return std::min(60 << std::min(tries, 4), 15 * 60);
}

// When to try again, if the server did not say a reminder: at once for a new one, then only after a wait
// that grows and once the server has answered to something else. Times in seconds since the start
struct ReminderTries {
    int64_t told = 0;      // since when the last of those of which it was said "Hai un promemoria" is due
    int tries = 0;
    int64_t next = 0;
    uint32_t answers = 0;  // of the server, at the last try

    bool IsNew(int64_t newest_due) const { return newest_due > told; }
    bool MayTry(int64_t newest_due, int64_t now, uint32_t server_answers) const {
        return tries == 0 || IsNew(newest_due) || (now >= next && server_answers != answers);
    }
    void Failed(int64_t newest_due, int64_t now, uint32_t server_answers) {
        told = std::max(told, newest_due);
        next = now + RetrySeconds(tries++);
        answers = server_answers;
    }
    void Said() { tries = 0; }
};

// The volume of a reminder. `limit` is the one of the night, -1 = it is day
inline int ReminderVolume(int volume, int limit) {
    return std::max(limit < 0 ? volume : std::min(volume, limit), 20);
}

// ---- the gradual alarm

static constexpr int kDawnSeconds = 10 * 60;

// 0-255, `left` seconds before it rings. The eye sees half of the light as almost all of it: so the
// square, or the ring would seem to be already bright after two minutes
inline int DawnLevel(int64_t left) {
    const int64_t gone = kDawnSeconds - std::clamp<int64_t>(left, 0, kDawnSeconds);
    return 255 * gone * gone / (kDawnSeconds * kDawnSeconds);
}

// From a tenth of the volume to all of it in a minute
inline int RisingVolume(int volume, int seconds) {
    return volume * (10 + 90 * std::clamp(seconds, 0, 60) / 60) / 100;
}

// ---- the gift: the first starts of a board that has just been given

enum class GiftStep { kWait, kWelcome, kAskName };

// `welcomes` times the welcome was said, the last one `seconds` ago. `ready`: connected and idle
inline GiftStep NextGiftStep(bool set_up_page, bool ready, int welcomes, int seconds) {
    if (set_up_page) {
        return welcomes == 0 || (welcomes < 5 && seconds >= 180) ? GiftStep::kWelcome : GiftStep::kWait;
    }
    return ready ? GiftStep::kAskName : GiftStep::kWait;
}

// `starts`: how many asked for the name, this one included
inline bool GiftIsOver(int starts, bool something_remembered) {
    return starts >= 3 || something_remembered;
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
