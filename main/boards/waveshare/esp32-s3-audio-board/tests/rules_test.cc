// The logic of the board that needs no board. On a computer, from this folder, for example:
//   J=../../../../../managed_components/espressif__cjson/cJSON; gcc -c $J/cJSON.c -o cJSON.o
//   g++ -std=c++20 -I../../../.. -I$J rules_test.cc ../doc_json.cc cJSON.o -o rules_test && ./rules_test
#undef NDEBUG
#include "../alarm_rules.h"
#include "../board_doc.h"
#include "../two_copies.h"
#include "../../../../airplay/airplay_rules.h"
#include "../../../../cjson_utils.h"
#include "../../../../nexus_rules.h"
#include "../../../../notify/playlist.h"
#include "../../../../notify/sleep_sound.h"
#include "../../../../update_rules.h"

#include <cassert>
#include <cstdio>
#include <set>
#include <vector>

// A flash that loses power after a given number of bytes erased or written
struct FakeFlash {
    std::vector<uint8_t>* bytes;
    int* power;  // -1 = no cut

    bool Read(size_t offset, void* data, size_t size) {
        memcpy(data, bytes->data() + offset, size);
        return true;
    }
    bool Step() { return *power < 0 || (*power)-- > 0; }
    bool Erase(size_t offset, size_t size) {
        for (size_t i = 0; i < size; i++) {
            if (!Step()) return false;
            (*bytes)[offset + i] = 0xFF;
        }
        return true;
    }
    bool Write(size_t offset, const void* data, size_t size) {
        for (size_t i = 0; i < size; i++) {
            if (!Step()) return false;
            (*bytes)[offset + i] &= static_cast<const uint8_t*>(data)[i];
        }
        return true;
    }
    uint32_t Crc(uint32_t crc, const void* data, size_t size) {
        crc = ~crc;
        for (size_t i = 0; i < size; i++) {
            crc ^= static_cast<const uint8_t*>(data)[i];
            for (int bit = 0; bit < 8; bit++) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320 : 0);
        }
        return ~crc;
    }
};

static void TestTwoCopies() {
    constexpr size_t kSize = 256;
    std::vector<uint8_t> bytes(2 * kSize, 0x5A);  // whatever was there before
    int power = -1;
    FakeFlash flash{&bytes, &power};
    std::string text;
    {
        TwoCopies<FakeFlash> store(flash, kSize);
        assert(!store.Load(text) && store.sequence() == 0);
        assert(!store.Save(std::string(kSize, 'x')));  // too long
        assert(store.Save("one") && store.Save("two") && store.sequence() == 2);
    }
    // Cut the power at every byte of the third write: "two" or "three", never anything else
    int kept = 0, changed = 0;
    for (int cut = 0; cut <= (int)kSize + 32; cut++) {
        auto copy = bytes;
        FakeFlash cut_flash{&copy, &power};
        TwoCopies<FakeFlash> store(cut_flash, kSize);
        assert(store.Load(text) && text == "two");
        power = cut;
        bool saved = store.Save("three");
        power = -1;
        TwoCopies<FakeFlash> after(cut_flash, kSize);
        assert(after.Load(text) && text == (saved ? "three" : "two"));
        assert(after.sequence() == (saved ? 3u : 2u));
        assert(after.Save("four") && after.Load(text) && text == "four");  // and it goes on working
        (saved ? changed : kept)++;
    }
    assert(kept > 0 && changed > 0);
    // A worn bit in the newest copy: the older one is used
    TwoCopies<FakeFlash> store(flash, kSize);
    bytes[kSize + 17] ^= 4;
    assert(store.Load(text) && text == "one" && store.sequence() == 1);
    assert(store.Save("five") && store.Load(text) && text == "five");
}

static int64_t At(int day, int hour, int minute, int second = 0) {  // day 0 = Monday 21/12/2026
    return 1797811200 + day * kDay + hour * 3600 + minute * 60 + second;
}

static void TestAlarms() {
    assert(NextRing(7, 0, 31, At(2, 6, 59)) == At(2, 7, 0));
    assert(NextRing(7, 0, 31, At(2, 7, 0)) == At(3, 7, 0));
    assert(NextRing(7, 0, 31, At(4, 8, 0)) == At(7, 7, 0));    // Friday -> Monday
    assert(NextRing(9, 30, 64, At(0, 0, 0)) == At(6, 9, 30));  // Sunday only
    assert(NextRing(7, 0, 0, At(2, 7, 1)) == At(3, 7, 0));     // once: tomorrow
    assert(NextRing(0, 0, 0, At(2, 23, 59)) == At(3, 0, 0));

    assert(LastRing(7, 0, 31, At(2, 7, 0)) == At(2, 7, 0));
    assert(LastRing(23, 58, 1, At(1, 0, 1)) == At(0, 23, 58));  // Monday's, just after midnight
    assert(LastRing(7, 0, 31, At(5, 7, 0)) == 0);               // Saturday

    assert(RingsNow(At(2, 7, 0), At(2, 6, 59, 59), At(2, 7, 0)));
    assert(!RingsNow(At(2, 7, 0), At(2, 7, 0), At(2, 7, 0, 1)));   // done already
    assert(RingsNow(At(2, 7, 0), At(2, 6, 0), At(2, 7, 4, 59)));   // the board was off: a bit late
    assert(!RingsNow(At(2, 7, 0), At(2, 6, 0), At(2, 7, 5)));      // too late
    assert(!RingsNow(At(2, 7, 0), At(2, 6, 0), At(2, 6, 59)));

    assert(ParseDays("lun,mar") == 3 && ParseDays("tutti") == 127 && ParseDays("") == 0);
    assert(ParseDays("Sabato e Domenica") == 96 && ParseDays("luned\xC3\xAC, gio") == 9);
    assert(ParseDays("domani") == -1 && ParseDays("lun-ven") == -1 && ParseDays("lu") == -1);
    assert(DaysText(3) == "lun,mar" && DaysText(127) == "tutti i giorni" && DaysText(0) == "una volta");
}

static void TestNight() {
    assert(!IsNight("23:00", "07:00", At(0, 22, 59, 59)) && IsNight("23:00", "07:00", At(0, 23, 0)));
    assert(IsNight("23:00", "07:00", At(1, 0, 0)) && IsNight("23:00", "07:00", At(1, 6, 59, 59)));
    assert(!IsNight("23:00", "07:00", At(1, 7, 0)) && !IsNight("23:00", "07:00", At(1, 12, 0)));
    assert(IsNight("13:30", "15:00", At(1, 13, 30)) && !IsNight("13:30", "15:00", At(1, 15, 0)));
    assert(!IsNight("13:30", "15:00", At(1, 13, 29)) && !IsNight("13:30", "15:00", At(1, 0, 0)));
    assert(IsNight("22:15", "00:00", At(1, 23, 59)) && !IsNight("22:15", "00:00", At(1, 0, 0)));
    assert(IsNight("08:00", "08:00", At(1, 7, 59)) && IsNight("08:00", "08:00", At(1, 8, 0)));
}

static int64_t Utc(int year, unsigned month, unsigned day, int hour, int minute = 0, int second = 0) {
    using namespace std::chrono;
    const sys_days date = std::chrono::year(year) / std::chrono::month(month) / std::chrono::day(day);
    return date.time_since_epoch().count() * kDay + hour * 3600 + minute * 60 + second;
}

static void TestSummerTime() {
    struct Changes {
        int year;
        unsigned march, october;
    };
    // 2024, 2028 and 2032 are leap years; the last Sunday is the 31st in March 2024 and in October 2027
    for (auto [year, march, october] : {Changes{2024, 31, 27}, Changes{2026, 29, 25}, Changes{2027, 28, 31},
                                        Changes{2028, 26, 29}, Changes{2032, 28, 31}}) {
        const int64_t spring = Utc(year, 3, march, 1), autumn = Utc(year, 10, october, 1);
        assert(ItalyOffset(spring - 1) == 60 && ItalyOffset(spring) == 120);
        assert(ItalyOffset(autumn - 1) == 120 && ItalyOffset(autumn) == 60);
        assert(ItalyOffset(Utc(year, 1, 1, 0)) == 60 && ItalyOffset(Utc(year, 12, 31, 23)) == 60);

        // The board clock: nothing one second before, then once and not again
        for (auto [change, before] : {std::pair{spring, 60}, std::pair{autumn, 120}}) {
            const int after = 180 - before;
            int64_t now = change - 1 + before * 60;
            int offset = before;
            assert(!MoveClock(now, offset) && now == change - 1 + before * 60 && offset == before);
            now++;
            assert(MoveClock(now, offset) && now == change + after * 60 && offset == after);
            assert(!MoveClock(now, offset) && now == change + after * 60);
            now += 3600;  // October: 03:00 for the second time
            assert(!MoveClock(now, offset) && offset == after);

            // Off across the change: it starts a month later with the offset of before
            now = change + 30 * kDay + before * 60;
            offset = before;
            assert(MoveClock(now, offset) && now == change + 30 * kDay + after * 60 && offset == after);

            // The server afterwards, or first: the board has nothing left to do
            now = change + 5 + after * 60;
            offset = KnownOffset(now, after);
            assert(offset == after && !MoveClock(now, offset) && now == change + 5 + after * 60);
            // The server a few seconds behind the board: the clock goes back, then the board moves it again
            now = change - 5 + before * 60;
            offset = KnownOffset(now, before);
            assert(offset == before && !MoveClock(now, offset));
            now += 5;
            assert(MoveClock(now, offset) && now == change + after * 60);
        }
    }

    // Other places, or never told: the board leaves the clock alone
    const int64_t winter = Utc(2027, 1, 10, 12), summer = Utc(2027, 7, 10, 12);
    for (int offset : {0, -300, 330, 180}) {
        assert(KnownOffset(winter + offset * 60, offset) == 0 && KnownOffset(summer + offset * 60, offset) == 0);
    }
    assert(KnownOffset(winter + 120 * 60, 120) == 0 && KnownOffset(summer + 60 * 60, 60) == 0);  // Cairo, Tunis
    int64_t now = Utc(2027, 3, 28, 2);
    int offset = 0;
    assert(!MoveClock(now, offset) && now == Utc(2027, 3, 28, 2) && offset == 0);
    assert(ToUtc(Utc(2027, 3, 28, 2, 30), 0) == Utc(2027, 3, 28, 2, 30));

    // From local time to UTC
    assert(ToUtc(Utc(2027, 3, 28, 1, 59, 59), 60) == Utc(2027, 3, 28, 0, 59, 59));
    for (int known : {60, 120}) {
        assert(ToUtc(Utc(2027, 3, 28, 2, 0), known) == Utc(2027, 3, 28, 1));  // skipped: at 03:00
        assert(ToUtc(Utc(2027, 3, 28, 2, 59), known) == Utc(2027, 3, 28, 1));
        assert(ToUtc(Utc(2027, 3, 28, 3, 0), known) == Utc(2027, 3, 28, 1));
        assert(ToUtc(Utc(2027, 3, 28, 7, 0), known) == Utc(2027, 3, 28, 5));
        assert(ToUtc(Utc(2027, 10, 31, 1, 59), known) == Utc(2027, 10, 30, 23, 59));
        assert(ToUtc(Utc(2027, 10, 31, 3, 0), known) == Utc(2027, 10, 31, 2));
    }
    assert(ToUtc(Utc(2027, 10, 31, 2, 30), 120) == Utc(2027, 10, 31, 0, 30));  // twice
    assert(ToUtc(Utc(2027, 10, 31, 2, 30), 60) == Utc(2027, 10, 31, 1, 30));
}

// The alarm task over a night, second by second: when an alarm rings (UTC), 0 = never, -1 = more than once.
// The board is off from `off` to `on`, or `busy` with another alarm; set in the night, an alarm that rings
// once has its time from `set`.
static int64_t Rings(int64_t from, int hour, int minute, bool once, int64_t off = 0, int64_t on = 0, int64_t set = 0,
                     bool busy = false) {
    int offset = ItalyOffset(from);
    int64_t now = from + offset * 60, done = 0, saved = 0, rang = 0, at = 0;
    bool first = true;
    for (int64_t utc = from; utc < from + 9 * 3600; utc++, now++) {
        if (utc >= off && utc < on) {
            first = !busy;
            continue;
        }
        MoveClock(now, offset);
        assert(now == utc + offset * 60);
        if (first) {
            done = std::max(utc - kLateSeconds, saved);
            first = false;
        }
        if (once && at == 0 && utc >= set) {
            at = NextRing(hour, minute, 0, now);
        }
        const bool rings = once ? at > 0 && OnceRings(at, done, utc, offset)
                                : RepeatedRings(hour, minute, 127, done, utc, offset);
        if (rings) {
            rang = rang == 0 ? utc : -1;
            saved = utc;
        }
        if (once && at > 0 && (rings || at <= now)) {
            at = -1;  // off
        }
        done = utc;
    }
    return rang;
}

static void TestAlarmsOfTheChange() {
    const int64_t spring = Utc(2027, 3, 28, 1), autumn = Utc(2027, 10, 31, 1);
    const int64_t spring_evening = spring - 3 * 3600, autumn_evening = autumn - 3 * 3600;
    for (bool once : {false, true}) {
        // March: 02:00-02:59 do not exist, they ring at 03:00
        assert(Rings(spring_evening, 1, 59, once) == spring - 60);
        for (int minute : {0, 1, 30, 59}) {
            assert(Rings(spring_evening, 2, minute, once) == spring);
        }
        assert(Rings(spring_evening, 3, 0, once) == spring && Rings(spring_evening, 3, 1, once) == spring + 60);
        assert(Rings(spring_evening, 7, 0, once) == Utc(2027, 3, 28, 5));
        // The board off across the change: a little late or not at all, as always
        assert(Rings(spring_evening, 2, 30, once, spring - 600, spring + 120) == spring + 120);
        assert(Rings(spring_evening, 2, 30, once, spring - 600, spring + kLateSeconds) == 0);
        assert(Rings(spring_evening, 2, 30, once, spring + 10, spring + 60) == spring);

        // October: 02:00-02:59 come twice, they ring the first time
        for (int minute : {0, 1, 30, 59}) {
            assert(Rings(autumn_evening, 2, minute, once) == autumn - 3600 + minute * 60);
            // also if the board restarts in the second
            assert(Rings(autumn_evening, 2, minute, once, autumn, autumn + 60) == autumn - 3600 + minute * 60);
        }
        // Still waiting when the clock goes back: another alarm rings from 02:58 to 03:00, or the board is off
        assert(Rings(autumn_evening, 2, 59, once, autumn - 120, autumn, 0, true) == autumn);
        assert(Rings(autumn_evening, 2, 58, once, autumn - 130, autumn + 10) == autumn + 10);
        assert(Rings(autumn_evening, 3, 1, once, autumn - 120, autumn, 0, true) == autumn + 3660);
        assert(Rings(autumn_evening, 1, 59, once) == autumn - 3660);
        assert(Rings(autumn_evening, 3, 0, once) == autumn + 3600);
        assert(Rings(autumn_evening, 7, 0, once) == Utc(2027, 10, 31, 6));
    }
    // Off the whole first time: a repeated alarm is an hour late by then, the other still rings
    assert(Rings(autumn_evening, 2, 30, false, autumn - 3600, autumn) == 0);
    assert(Rings(autumn_evening, 2, 30, true, autumn - 3600, autumn) == autumn + 1800);
    // "Alle 2:30", said at 02:10 for the second time
    assert(Rings(autumn_evening, 2, 30, true, 0, 0, autumn + 600) == autumn + 1800);
}

struct TestReminder {
    int id;
    std::string date;
    int hour, minute, days;
    bool on;
    int64_t at;
};

// What the alarm task does with one reminder, second by second: every time (UTC) it is said. The board is
// off or busy from `off` to `on`. What is said is kept, as in the flash: `off` can come at any second.
static std::vector<int64_t> Said(int64_t from, int64_t to, const std::string& date, int hour, int minute, int days,
                                 int64_t off = 0, int64_t on = 0) {
    std::vector<int64_t> said;
    int offset = ItalyOffset(from);
    int64_t now = from + offset * 60;
    std::vector<TestReminder> list = {{1, date, hour, minute, days, true, 0}};
    for (int64_t utc = from; utc < to; utc++, now++) {
        if (utc >= off && utc < on) {
            continue;
        }
        MoveClock(now, offset);
        SettleReminders(list, utc, offset);
        assert(!SettleReminders(list, utc, offset));  // once is enough: the flash is not written every second
        if (FirstDue(list, utc, offset) != list.end()) {
            said.push_back(utc);
            ReminderSaid(list[0], utc);
        }
    }
    // One with a date is off as soon as its moment is over, said or not
    assert(list[0].on == (date.empty() || LocalTime(date, hour, minute) >= to + offset * 60));
    return said;
}

static void TestDates() {
    assert(LocalTime("1970-01-02", 1, 2) == kDay + 3720);
    assert(LocalTime("2026-12-31", 23, 59) == Utc(2026, 12, 31, 23, 59));
    assert(LocalTime("2028-02-29", 0, 0) == Utc(2028, 2, 29, 0));
    for (const char* wrong : {"", "2027-02-29", "2026-13-01", "2026-00-10", "2026-04-31", "2026-4-3", "2026/12/24",
                              "26-12-2024", "2026-12-24 ", "2026-12-2x", "1969-12-31", "-026-12-24"}) {
        assert(LocalTime(wrong, 0, 0) == -1);
    }
    assert(IsDate(29, 2, 0) && IsDate(29, 2, 2028) && IsDate(29, 2, 2000) && !IsDate(29, 2, 2027));
    assert(!IsDate(29, 2, 1900) && !IsDate(30, 2, 0) && !IsDate(31, 4, 0) && !IsDate(0, 1, 0) && !IsDate(1, 13, 0));

    // Today counts, all day; tomorrow it is next year's
    assert(NextDate(24, 12, Utc(2026, 12, 24, 0)) == Utc(2026, 12, 24, 0));
    assert(NextDate(24, 12, Utc(2026, 12, 24, 23, 59, 59)) == Utc(2026, 12, 24, 0));
    assert(NextDate(24, 12, Utc(2026, 12, 25, 0)) == Utc(2027, 12, 24, 0));
    assert(NextDate(1, 1, Utc(2026, 12, 31, 23, 59, 59)) == Utc(2027, 1, 1, 0));
    // 29 February
    assert(NextDate(29, 2, Utc(2027, 2, 27, 12)) == Utc(2027, 2, 28, 0));
    assert(NextDate(29, 2, Utc(2027, 2, 28, 23, 59)) == Utc(2027, 2, 28, 0));
    assert(NextDate(29, 2, Utc(2027, 3, 1, 0)) == Utc(2028, 2, 29, 0));
    assert(NextDate(29, 2, Utc(2028, 2, 28, 12)) == Utc(2028, 2, 29, 0));
    assert(NextDate(28, 2, Utc(2028, 2, 29, 0)) == Utc(2029, 2, 28, 0));
}

static void TestReminders() {
    using List = std::vector<int64_t>;
    // Winter: 18:00 is 17:00 UTC. In time, late, and too late
    const int64_t day = Utc(2026, 12, 24, 0), when = day + 17 * 3600;
    assert(Said(day, day + kDay, "2026-12-24", 18, 0, 0) == List{when});
    assert(Said(day, day + kDay, "2026-12-24", 18, 0, 0, when - 60, when + 7199) == List{when + 7199});
    assert(Said(day, day + kDay, "2026-12-24", 18, 0, 0, when - 60, when + 7200).empty());
    assert(Said(day, day + kDay, "2026-12-25", 18, 0, 0).empty());
    assert(Said(when + 1, day + 2 * kDay, "2026-12-24", 18, 0, 0).empty());  // written when it was over
    // Every day, and a restart just after it was said does not say it again
    assert(Said(day, day + 2 * kDay, "", 18, 0, 127, when + 1, when + 60) == (List{when, when + kDay}));
    assert(Said(day, day + 3 * kDay, "", 18, 0, 1 << 4) == List{when + kDay});  // 24/12/2026 is a Thursday
    // Midnight, late over midnight, New Year, 29 February
    assert(Said(day, day + kDay, "2026-12-25", 0, 0, 0) == List{day + 23 * 3600});
    assert(Said(day, day + 2 * kDay, "2026-12-24", 23, 30, 0, day + 22 * 3600, day + kDay) == List{day + kDay});
    assert(Said(day, day + 2 * kDay, "", 23, 30, 1 << 3, day + 22 * 3600, day + kDay) == List{day + kDay});
    const int64_t eve = Utc(2026, 12, 31, 12);
    assert(Said(eve, eve + kDay, "2027-01-01", 0, 0, 0) == List{Utc(2026, 12, 31, 23)});
    assert(Said(eve, eve + kDay, "", 0, 5, 127) == List{Utc(2026, 12, 31, 23, 5)});
    assert(Said(Utc(2028, 2, 28, 12), Utc(2028, 3, 1, 12), "2028-02-29", 9, 0, 0) == List{Utc(2028, 2, 29, 8)});

    // The night of March: 02:30 does not exist, it is said at 03:00
    const int64_t spring = Utc(2027, 3, 28, 1), autumn = Utc(2027, 10, 31, 1);
    for (const char* date : {"2027-03-28", ""}) {
        const int64_t from = spring - 5 * 3600, to = spring + 12 * 3600;
        assert(Said(from, to, date, 2, 30, 127) == List{spring});
        assert(Said(from, to, date, 1, 59, 127) == List{spring - 60});
        assert(Said(from, to, date, 9, 0, 127) == List{Utc(2027, 3, 28, 7)});
        // Late across the change: two hours that really pass
        assert(Said(from, to, date, 1, 30, 127, spring - 3600, spring + 5399) == List{spring + 5399});
        assert(Said(from, to, date, 1, 30, 127, spring - 3600, spring + 5400).empty());
    }
    // October: 02:30 comes twice, it is said the first time only
    for (const char* date : {"2027-10-31", ""}) {
        const int64_t from = autumn - 5 * 3600, to = autumn + 12 * 3600;
        assert(Said(from, to, date, 2, 30, 127) == List{autumn - 1800});
        assert(Said(from, to, date, 2, 30, 127, autumn - 1799, autumn + 1) == List{autumn - 1800});
        assert(Said(from, to, date, 2, 30, 127, autumn - 3600, autumn + 60) == List{autumn + 60});
        assert(Said(from, to, date, 1, 30, 127, autumn - 7200, autumn + 1799) == List{autumn + 1799});
        assert(Said(from, to, date, 1, 30, 127, autumn - 7200, autumn + 1800).empty());
        assert(Said(from, to, date, 9, 0, 127) == List{Utc(2027, 10, 31, 8)});
    }
    // "Alle 2:30", said at 02:10 for the second time
    assert(Said(autumn + 600, autumn + 7200, "2027-10-31", 2, 30, 0) == List{autumn + 1800});

    // A clock that was a day ahead: today's is still said. Set back by some seconds: not twice
    assert(ReminderDue("", 18, 0, 127, when + kDay, when, 60) == when);
    assert(ReminderDue("", 18, 0, 127, when + 3, when + 1, 60) == 0);

    // Two at the same second, and one that waits longer: each once, in order
    std::vector<TestReminder> list = {{1, "", 18, 0, 127, true, day},
                                      {2, "2026-12-24", 18, 0, 0, true, day},
                                      {3, "2026-12-24", 17, 30, 0, true, day},
                                      {4, "2026-12-24", 17, 0, 0, false, day},
                                      {5, "2026-12-24", 17, 0, 0, true, 0}};  // its `at` is still to be worked out
    std::string order;
    for (int64_t utc = when; utc < when + 60; utc++) {
        auto it = FirstDue(list, utc, 60);
        if (it != list.end()) {
            order += std::to_string(it->id);
            assert(NewestDue(list, utc, 60) == when);
            ReminderSaid(list[it - list.begin()], utc);
        }
    }
    assert(order == "312");
    list.clear();
    assert(FirstDue(list, when, 60) == list.end() && NewestDue(list, when, 60) == 0);

    assert(RetrySeconds(0) == 60 && RetrySeconds(1) == 120 && RetrySeconds(3) == 480);
    assert(RetrySeconds(4) == 900 && RetrySeconds(100) == 900);
    assert(ReminderVolume(60, -1) == 60 && ReminderVolume(5, -1) == 20 && ReminderVolume(60, 30) == 30);
    assert(ReminderVolume(25, 30) == 25 && ReminderVolume(60, 0) == 20 && ReminderVolume(0, 100) == 20);
}

// The server does not answer from the first try to `back`: when the board tries, "!" with "Hai un promemoria"
static std::string Tries(int64_t back, std::vector<int64_t> due, int64_t until) {
    ReminderTries tries;
    uint32_t answers = 7;
    std::string log;
    for (int64_t now = 0; now < until; now++) {
        answers += now >= back && now % 25 == 0;
        int64_t newest = 0;
        for (int64_t when : due) {
            newest = when <= now ? std::max(newest, when) : newest;
        }
        if (newest == 0 || !tries.MayTry(newest, now, answers)) {
            continue;
        }
        log += (log.empty() ? "" : " ") + std::to_string(now) + (tries.IsNew(newest) ? "!" : "");
        tries.Failed(newest, now, answers);
    }
    return log;
}

static void TestReminderTries() {
    // No server for an hour: said once that there is one, then nothing until the server answers
    assert(Tries(3600, {10}, 3601) == "10! 3600");
    // It comes back at once, but not before a minute
    assert(Tries(20, {10}, 80) == "10! 70");
    // A second one meanwhile is told too
    assert(Tries(3600, {10, 500}, 3601) == "10! 500! 3600");
    // An old server answers but never says it: less and less often
    assert(Tries(0, {10}, 7200) == "10! 70 190 430 910 1810 2710 3610 4510 5410 6310");
    ReminderTries tries;
    tries.Failed(5, 100, 1);
    tries.Said();
    assert(tries.MayTry(5, 101, 1) && !tries.IsNew(5) && tries.IsNew(6));  // the next in the list, at once
}

// The bootloader and the board around an update: see bootloader_utility.c
struct FakeUpdates {
    enum State { kValid, kNew, kPending, kAborted, kEmpty };
    struct Slot {
        std::string version;
        State state;
    } slots[2] = {{"3.1.0", kValid}, {"", kEmpty}};
    int active = 0;
    UpdateNotes notes;

    const std::string& Running() { return slots[active].version; }
    void Download(const std::string& version, bool finished = true) {
        slots[1 - active] = {version, kEmpty};
        notes.tried = version;
        if (finished) {
            slots[1 - active].state = kNew;
            UpdateIsGood(notes, Running());  // the old version, in Reboot()
            active = 1 - active;
        }
    }
    void Boot(bool power_lost, bool from_deep_sleep = false) {
        auto& slot = slots[active];
        if (!from_deep_sleep && slot.state == kPending) {
            slot.state = kAborted;
            active = 1 - active;
        } else if (slot.state == kNew) {
            slot.state = kPending;
        }
        const auto& other = slots[1 - active];
        JudgeUpdate(notes, Running(), other.state == kAborted ? other.version : "", power_lost);
    }
    void Good() {
        slots[active].state = kValid;
        UpdateIsGood(notes, Running());
    }
};

static void TestUpdates() {
    FakeUpdates board;
    board.Boot(true);
    board.Download("3.1.1");
    board.Boot(false);
    assert(board.Running() == "3.1.1" && board.notes.tried == "3.1.1" && board.notes.failed.empty());
    board.Good();
    board.Boot(true);
    assert(board.Running() == "3.1.1" && board.notes.tried.empty() && board.notes.failed.empty());

    // It crashes before it is found good: back, and not again
    board.Download("3.1.2");
    board.Boot(false);
    board.Boot(false);
    assert(board.Running() == "3.1.1" && board.notes.failed == "3.1.2" && board.notes.tried.empty());
    board.Boot(true);
    board.Boot(false);
    assert(board.notes.failed == "3.1.2" && board.Running() == "3.1.1");
    board.Download("3.1.3");  // a newer one is tried
    board.Boot(false);
    board.Good();
    assert(board.Running() == "3.1.3");

    // The power goes in the first minutes: tried once more, the second time it is enough
    FakeUpdates cut;
    cut.Download("3.1.1");
    cut.Boot(false);
    cut.Boot(true);
    cut.Good();  // the old version gets its answer from the server, before it downloads again
    assert(cut.Running() == "3.1.0" && cut.notes.failed.empty() && cut.notes.cut == "3.1.1");
    FakeUpdates twice = cut;
    cut.Download("3.1.1");
    cut.Boot(false);
    cut.Good();
    assert(cut.Running() == "3.1.1" && cut.notes.cut.empty() && cut.notes.failed.empty());
    twice.Download("3.1.1");
    twice.Boot(false);
    twice.Boot(true);
    assert(twice.Running() == "3.1.0" && twice.notes.failed == "3.1.1");

    // Flat battery during the trial: the board wakes up in the same version, still on trial
    FakeUpdates flat;
    flat.Download("3.1.1");
    flat.Boot(false);
    flat.Boot(false, true);
    assert(flat.Running() == "3.1.1" && flat.notes.tried == "3.1.1" && flat.notes.failed.empty());
    flat.Good();
    assert(flat.notes.tried.empty());

    // The power goes before the end of the download; a USB flash during the trial: nothing to judge
    FakeUpdates half;
    half.Download("3.1.1", false);
    half.Boot(true);
    assert(half.Running() == "3.1.0" && half.notes.tried.empty() && half.notes.failed.empty() && half.notes.cut.empty());
    FakeUpdates usb;
    usb.Download("3.1.1");
    usb.Boot(false);
    usb.slots[0] = {"3.1.0", FakeUpdates::kValid};
    usb.slots[1] = {"", FakeUpdates::kEmpty};
    usb.active = 0;
    usb.Boot(false);
    assert(usb.notes.tried.empty() && usb.notes.failed.empty() && usb.notes.cut.empty());

    const int64_t minute = 60 * 1000000LL;
    assert(!HasRunEnough(5 * minute - 1, true) && HasRunEnough(5 * minute, true));
    assert(!HasRunEnough(600 * minute, false));
}

static void TestVolume() {
    assert(WantedVolume(40, 55, 0) == 55 && WantedVolume(40, 0, 0) == 0);  // a level
    assert(WantedVolume(40, -1, 10) == 50 && WantedVolume(40, -1, -15) == 25);
    assert(WantedVolume(95, -1, 10) == 100 && WantedVolume(5, -1, -10) == 0);
    assert(WantedVolume(40, -1, 0) == -1);  // nothing said
    assert(WantedVolume(40, 55, 10) == -1 && WantedVolume(40, 0, 10) == -1);  // both: never silent by mistake
}

static void TestNewServer() {
    const std::string old = "https://old.example.com/xiaozhi/ota/", home = "https://new.example.com/xiaozhi/ota/";
    assert(IsNewServer(home, old) && !IsNewServer(home, home));
    assert(!IsNewServer("", old) && !IsNewServer("http://new.example.com/xiaozhi/ota/", old));
}

static void TestGradualAlarm() {
    assert(DawnLevel(kDawnSeconds + 5) == 0 && DawnLevel(kDawnSeconds) == 0 && DawnLevel(0) == 255);
    assert(DawnLevel(-3) == 255 && DawnLevel(kDawnSeconds / 2) == 63);
    for (int left = kDawnSeconds; left > 0; left--) {
        const int step = DawnLevel(left - 1) - DawnLevel(left);
        assert(step == 0 || step == 1);  // no jump that wakes up
    }
    assert(RisingVolume(100, 0) == 10 && RisingVolume(100, 30) == 55 && RisingVolume(100, 60) == 100);
    assert(RisingVolume(80, 0) == 8 && RisingVolume(80, 500) == 80 && RisingVolume(0, 30) == 0);
    for (int i = 0; i < 60; i++) {
        assert(RisingVolume(70, i) <= RisingVolume(70, i + 1));
    }

    // The light looks ahead to the second at which the alarm really rings, also on the nights of the change
    for (int64_t from : {Utc(2027, 3, 27, 20), Utc(2027, 10, 30, 20), Utc(2026, 12, 31, 20), Utc(2028, 2, 28, 20)}) {
        for (auto [hour, minute] : {std::pair{0, 0}, std::pair{1, 59}, std::pair{2, 0}, std::pair{2, 30},
                                    std::pair{3, 0}, std::pair{4, 45}}) {
            const int64_t rings = Rings(from, hour, minute, false);
            assert(rings > 0);
            int offset = ItalyOffset(from);
            int64_t now = from + offset * 60;
            for (int64_t utc = from; utc < rings; utc++, now++) {
                MoveClock(now, offset);
                assert(NextRepeatedUtc(hour, minute, 127, utc, offset) == rings);
            }
            assert(NextRepeatedUtc(hour, minute, 127, rings, 60) >= rings + 23 * 3600);
        }
    }
    assert(NextRepeatedUtc(7, 0, 1, Utc(2026, 12, 24, 12), 60) == Utc(2026, 12, 28, 6));  // Monday only
    assert(NextRepeatedUtc(7, 0, 127, Utc(2026, 12, 24, 5), 0) == Utc(2026, 12, 24, 7));  // offset not known
}

static void TestGift() {
    // The set-up page stays open for an hour: five times, three minutes apart
    int welcomes = 0, last = 0;
    for (int second = 0; second < 3600; second++) {
        if (NextGiftStep(true, false, welcomes, second - last) == GiftStep::kWelcome) {
            assert(welcomes == 0 ? second == 0 : second - last == 180);
            welcomes++;
            last = second;
        }
    }
    assert(welcomes == 5);
    assert(NextGiftStep(false, false, 0, 0) == GiftStep::kWait);  // connecting
    assert(NextGiftStep(false, true, 0, 0) == GiftStep::kAskName && NextGiftStep(false, true, 5, 9) == GiftStep::kAskName);
    assert(!GiftIsOver(0, false) && !GiftIsOver(2, false) && GiftIsOver(3, false) && GiftIsOver(1, true));
}

// What 3.0.0 wrote in the flash, to the letter
static constexpr const char* kDoc300 =
    R"({"alarms":[{"id":1,"h":7,"m":30,"days":31,"on":true,"sound":"soft","label":"Scuola","morning":true},)"
    R"({"id":3,"h":6,"m":5,"days":0,"on":true,"sound":"classic","label":"","morning":false,"at":1798005900}],)"
    R"("memory":[{"id":1,"text":"Si chiama Anna"},{"id":2,"text":"Le piace il caff\u00e8 \"lungo\""}],)"
    R"("night":{"on":true,"start":"22:30","end":"06:45","volume":25,"leds":"off"},)"
    R"("settings":{"alarm_volume":80,"led_music":false,"interrupt":true}})";

static std::string ReadError(std::string (*read)(const cJSON*, BoardDoc&), const std::string& json, BoardDoc& doc) {
    CJsonUniquePtr root(cJSON_Parse(json.c_str()));
    return read(root.get(), doc);
}

static bool Reads(const std::string& json) {
    BoardDoc doc;
    return ReadError(ReadDoc, json, doc).empty();
}

static void TestDocument() {
    // The one of 3.0.0 is read as it is, and nothing is lost when it is written again
    BoardDoc old;
    assert(ReadOwnDoc(kDoc300, old));
    assert(old.alarms.size() == 2 && old.reminders.empty() && old.dates.empty() && old.memory.size() == 2);
    assert(old.alarms[0].sound == "soft" && !old.alarms[0].gradual && old.alarms[0].song.empty());
    assert(old.alarms[1].at == 1798005900 && old.alarms[1].id == 3 && !old.alarms[1].morning);
    assert(old.memory[1].text == "Le piace il caff\xC3\xA8 \"lungo\"" && old.night.leds == "off");
    assert(old.settings.alarm_volume == 80 && !old.settings.led_music && old.settings.led_show == "character");
    const std::string json = DocToJson(old);
    BoardDoc again;
    assert(ReadOwnDoc(json, again) && DocToJson(again) == json && again.alarms[1].at == 1798005900);

    // The lights of the music
    BoardDoc lights;
    assert(ReadError(ReadDoc, R"({"settings":{"led_show":"color","led_color":"#0aF29c"}})", lights).empty());
    assert(ReadOwnDoc(DocToJson(lights), again) && again.settings.led_show == "color" && again.settings.led_color == "#0aF29c");
    for (const char* wrong : {R"("led_show":"disco")", R"("led_color":"red")", R"("led_color":"#12345g")",
                              R"("led_color":"#12345")", R"("led_color":255)"}) {
        assert(!Reads(std::string(R"({"settings":{)") + wrong + "}}"));
    }

    // All the new parts, there and back
    const std::string parts =
        R"({"alarms":[{"id":1,"h":7,"m":0,"days":0,"on":true,"sound":"song","song":"Volare","gradual":true}],)"
        R"("reminders":[{"id":2,"text":"chiamare la mamma","date":"2026-12-24","h":18,"m":5,"days":0,"on":true,"at":5},)"
        R"({"id":1,"text":"la pastiglia","date":"2026-12-24","h":8,"m":0,"days":127,"on":false}],)"
        R"("dates":[{"id":1,"name":"Compleanno di Anna","d":29,"m":2,"y":0}]})";
    BoardDoc doc;
    assert(ReadError(ReadDoc, parts, doc).empty());
    assert(doc.alarms[0].sound == "song" && doc.alarms[0].song == "Volare" && doc.alarms[0].gradual);
    assert(doc.reminders[0].id == 2 && doc.reminders[0].hour == 18 && doc.reminders[0].minute == 5);
    assert(doc.reminders[0].at == 0);              // nobody else says what has been said
    assert(doc.reminders[1].date.empty());         // it is repeated: the date does not count
    assert(doc.dates[0].day == 29 && doc.night.start == "23:00");  // what is missing has its default
    doc.reminders[0].at = 1798131605;
    BoardDoc back;
    assert(ReadOwnDoc(DocToJson(doc), back) && back.reminders[0].at == 1798131605 && back.reminders[1].at == 0);
    assert(DocToJson(back) == DocToJson(doc));

    // Changing one: what is not said stays
    Reminder reminder = doc.reminders[0];
    CJsonUniquePtr change(cJSON_Parse(R"({"id":2,"h":19})"));
    assert(ReadReminder(change.get(), reminder).empty() && reminder.hour == 19 && reminder.minute == 5);
    assert(reminder.text == "chiamare la mamma" && reminder.date == "2026-12-24" && reminder.at == 0);

    // The limits
    auto one = [](const std::string& fields) { return R"({"reminders":[{"text":"x",)" + fields + "}]}"; };
    assert(Reads(one(R"("date":"2028-02-29")")) && !Reads(one(R"("date":"2027-02-29")")));
    assert(Reads(one(R"("days":1)")) && !Reads(one(R"("days":128)")) && !Reads(one(R"("h":9)")));
    assert(!Reads(one(R"("days":1,"h":24)")) && !Reads(one(R"("days":1,"on":1)")));
    auto text = [](size_t size) {
        return R"({"reminders":[{"days":1,"text":")" + std::string(size, 'a') + R"("}]})";
    };
    assert(Reads(text(160)) && !Reads(text(161)) && !Reads(text(0)));
    auto date = [](const std::string& fields) { return R"({"dates":[{"name":"x",)" + fields + "}]}"; };
    assert(Reads(date(R"("d":31,"m":12,"y":1998)")) && Reads(date(R"("d":29,"m":2,"y":2000)")));
    assert(!Reads(date(R"("d":29,"m":2,"y":2001)")) && !Reads(date(R"("d":31,"m":4)")) && !Reads(date(R"("d":1)")));
    assert(!Reads(date(R"("d":1,"m":1,"y":1899)")) && !Reads(date(R"("d":1,"m":1,"y":-5)")));
    auto name = [](size_t size) { return R"({"dates":[{"d":1,"m":1,"name":")" + std::string(size, 'a') + R"("}]})"; };
    assert(Reads(name(60)) && !Reads(name(61)) && !Reads(name(0)));
    auto song = [](size_t size) { return R"({"alarms":[{"song":")" + std::string(size, 'a') + R"("}]})"; };
    assert(Reads(song(60)) && !Reads(song(61)) && !Reads(R"({"alarms":[{"sound":"loud"}]})"));
    assert(!Reads("[]") && !Reads("") && !Reads(R"({"reminders":{}})") && Reads("{}"));
    auto many = [](const std::string& list, const std::string& item, int count) {
        std::string json = "{\"" + list + "\":[" + item;
        while (--count > 0) {
            json += "," + item;
        }
        return json + "]}";
    };
    assert(Reads(many("reminders", R"({"text":"x","days":1})", 20)));
    assert(!Reads(many("reminders", R"({"text":"x","days":1})", 21)));
    assert(Reads(many("dates", R"({"name":"x","d":1,"m":1})", 30)) && !Reads(many("dates", R"({"name":"x","d":1,"m":1})", 31)));
    BoardDoc ids;
    assert(ReadError(ReadDoc, many("dates", R"({"id":7,"name":"x","d":1,"m":1})", 3), ids).empty());
    assert(ids.dates[0].id == 7 && ids.dates[1].id == 1 && ids.dates[2].id == 2);

    // Full: whatever still fits also fits in its copy in the flash once every time is worked out
    BoardDoc full;
    for (int i = 1; i <= kMaxReminders; i++) {
        full.reminders.push_back({.id = i, .text = std::string(100, 'a'), .date = "2026-12-24"});
    }
    while (DocFits(full, DocToJson(full))) {
        full.memory.push_back({(int)full.memory.size() + 1, std::string(150, 'b')});
    }
    assert(full.memory.size() > 10 && (int)full.memory.size() <= kMaxMemories);
    full.memory.pop_back();
    assert(DocFits(full, DocToJson(full)));
    for (auto& reminder : full.reminders) {
        reminder.at = 1798131600;
    }
    assert(DocFits(full, DocToJson(full)) && DocToJson(full).size() <= kMaxJson && kMaxJson <= 8192 - 16);
    assert(!DocFits(full, ""));
    BoardDoc once;
    once.alarms.push_back({.id = 1});
    assert(DocFits(once, std::string(kMaxJson - 16, 'x')) && !DocFits(once, std::string(kMaxJson - 15, 'x')));
    once.alarms[0].days = 127;
    assert(DocFits(once, std::string(kMaxJson, 'x')) && !DocFits(once, std::string(kMaxJson + 1, 'x')));

    // The power goes while 3.1 writes for the first time over the two copies of 3.0.0
    constexpr size_t kSize = 8192;
    std::vector<uint8_t> bytes(2 * kSize, 0xFF);
    int power = -1, kept = 0, changed = 0;
    FakeFlash flash{&bytes, &power};
    TwoCopies<FakeFlash> before(flash, kSize);
    assert(before.Save("{}") && before.Save(kDoc300));
    for (int cut = 0; cut < 17000; cut += 487) {
        auto copy = bytes;
        FakeFlash cut_flash{&copy, &power};
        TwoCopies<FakeFlash> store(cut_flash, kSize);
        std::string found;
        assert(store.Load(found));
        power = cut;
        const bool saved = store.Save(DocToJson(full));
        power = -1;
        TwoCopies<FakeFlash> after(cut_flash, kSize);
        BoardDoc doc;
        assert(after.Load(found) && ReadOwnDoc(found, doc));
        assert(saved ? doc.memory.size() == full.memory.size() : doc.memory[0].text == "Si chiama Anna");
        (saved ? changed : kept)++;
    }
    assert(kept > 0 && changed > 0);
}

static uint32_t NextSeed() {
    static uint32_t seed = 0;
    return ++seed;
}

static void TestPlaylist() {
    using Repeat = Playlist::Repeat;
    Playlist list(NextSeed);
    assert(list.empty() && list.Current().empty() && !list.Next() && !list.SongEnded(true));
    list.Previous();
    list.SetMode({true, {}});  // nothing is playing: for the next time

    // In order, to the end
    list.Set("a\nb\nc\n", {false, {}});
    assert(list.size() == 3 && list.Current() == "a");
    assert(list.Next() && list.Current() == "b" && list.SongEnded(true) && list.Current() == "c");
    assert(!list.Next() && list.Current() == "c" && !list.SongEnded(true));  // the last one goes on
    list.Previous();
    list.Previous();
    list.Previous();
    assert(list.Current() == "a");

    // One: it comes back when it ends, not when the user wants the next. All: round and round
    list.SetMode({{}, Repeat::kOne});
    assert(list.SongEnded(true) && list.Current() == "a" && list.Next() && list.Current() == "b");
    list.SetMode({{}, Repeat::kAll});
    assert(list.Next() && list.Next() && list.Current() == "a");
    list.Previous();
    assert(list.Current() == "c");
    list.SetMode({{}, Repeat::kOne});
    list.Set("a\nb\nc\n", {});
    assert(list.repeat() == Repeat::kOff && !list.shuffle());

    // The order changes around the song that is playing, and every song is there once
    std::string songs;
    for (int i = 100; i < 300; i++) {
        songs += "/sdcard/Musica/" + std::to_string(i) + ".mp3\n";
    }
    list.Set(songs, {false, Repeat::kAll});
    for (int i = 0; i < 50; i++) {
        list.Next();
    }
    std::string current = list.Current();
    assert(current == "/sdcard/Musica/150.mp3");
    list.SetMode({true, {}});
    assert(list.Current() == current && list.position() == 0);
    std::set<std::string> heard;
    std::string last;
    for (int i = 0; i < 200; i++) {
        last = list.Current();
        heard.insert(last);
        list.SongEnded(true);
    }
    assert(heard.size() == 200 && list.position() == 0 && list.Current() != last);
    list.SetMode({false, {}});
    current = list.Current();
    list.Next();
    assert(std::stoi(list.Current().substr(15)) == (std::stoi(current.substr(15)) - 99) % 200 + 100);

    // A damaged song is skipped, a missing card ends the music even when it repeats
    assert(list.SongEnded(false) && list.SongEnded(true));
    for (int i = 0; i < 4; i++) {
        assert(list.SongEnded(false));
    }
    assert(!list.SongEnded(false));
    list.Set("a\n", {{}, Repeat::kOne});
    assert(list.SongEnded(true) && !list.SongEnded(false));
}

static void TestSleepSounds() {
    using Kind = SleepSound::Kind;
    Kind kind;
    int minutes;
    assert(SleepSound::Parse("/sleep/rain/30", kind, minutes) && kind == Kind::kRain && minutes == 30);
    assert(SleepSound::Parse("/sleep/noise/180", kind, minutes) && kind == Kind::kNoise && minutes == 180);
    assert(!SleepSound::Parse("/sdcard/rain/30.mp3", kind, minutes) && !SleepSound::Parse("/sleep/rain/", kind, minutes));

    assert(SleepGain(0, 1800) == 1 && SleepGain(1500, 1800) == 1 && SleepGain(1650, 1800) == 0.25f);
    assert(SleepGain(1800, 1800) == 0 && SleepGain(9999, 1800) == 0);
    assert(SleepGain(200, 300) == 1 && SleepGain(250, 300) == 0.25f);  // a short one: the last third

    std::vector<int16_t> pcm(SleepSound::kRate / 10);
    for (Kind kind : {Kind::kRain, Kind::kWaves, Kind::kNoise}) {
        SleepSound sound(kind, 5, 0, 1234567);
        std::set<std::vector<int16_t>> heard;
        std::vector<double> power;  // of each second
        double corners = 0;
        int before = 0, before2 = 0, corner = 0, parts = 0;
        while (sound.Read(pcm.data(), pcm.size())) {
            double sum = 0;
            for (int sample : pcm) {
                const int bend = sample - 2 * before + before2;
                corner = std::max(corner, std::abs(bend));
                corners += double(bend) * bend / (3000.0 * pcm.size());
                before2 = before;
                before = sample;
                sum += double(sample) * sample / pcm.size();
                assert(std::abs(sample) < 32767);  // never cut off at the top
            }
            if (parts < 1950) {
                assert(heard.insert({pcm.begin(), pcm.begin() + 16}).second);  // nothing comes back
            }
            if (parts++ % 10 == 0) {
                power.push_back(0);
            }
            power.back() += sum / 10;
        }
        assert(parts == 3000 && sound.seconds() == 300);
        auto level = [&](int from, int to) {  // dB under the loudest possible
            double sum = 0;
            for (int i = from; i < to; i++) {
                sum += power[i] / (to - from);
            }
            return 10 * std::log10(sum / (32768.0 * 32768.0) + 1e-12);
        };
        assert(level(5, 200) > -25 && level(5, 200) < -17);
        assert(level(0, 1) < level(5, 200) - 6);  // it comes in softly
        assert(level(270, 300) < level(5, 200) - 18 && level(299, 300) < -60);
        assert(corner < 12 * std::sqrt(corners));  // a click would stand out of the noise around it
        for (int i = 5; i < 200; i++) {  // steady, but the waves come and go
            assert(std::abs(level(i, i + 1) - level(5, 200)) < (kind == Kind::kWaves ? 14 : 4));
        }
        // After a pause it goes on from there: softly again, and it ends when it would have
        SleepSound later(kind, 5, 290, 7);
        for (parts = 0; later.Read(pcm.data(), pcm.size()); parts++) {
            assert(parts > 0 || std::abs(pcm[0]) < 4);
        }
        assert(parts == 100);
    }
}

static void TestAirPlayText() {
    using namespace airplay;
    const std::string head = "SETUP rtsp://x RTSP/1.0\r\ncseq:  4 \r\nTransport: RTP/AVP/UDP;control_port=6001;timing_port=70000\r\n";
    assert(Line(head, "CSeq:") == "4" && Line(head, "Missing:").empty() && Line("", "a").empty() && Line("a=", "a=fmtp:").empty());
    auto transport = Line(head, "Transport:");
    assert(Number(transport, "control_port=", 65535) == 6001 && Number(transport, "timing_port=", 65535) == -1);
    assert(Number("seq=", "seq=", 9) == -1 && Number("99999999999999999999", "", 1 << 24) == -1 && Number("0", "", 9) == 0);
    assert(Volume("0.000000") == 100 && Volume("-144.000000") == -1 && Volume("-15") == 50 && Volume("-30") == 0);
    assert(Volume("9") == 100 && Volume("-31") == 0 && Volume("nan") == 0 && Volume("-inf") == -1);
    assert(Decibels(100) == "-0.0" && Decibels(0) == "-144.0" && Decibels(-5) == "-144.0" && Decibels(200) == "-0.0");
    for (int v = 1; v <= 100; v++) assert(Volume(Decibels(v)) == v);  // or the two would run after each other

    for (int v = 0; v <= 100; v++) {
        for (int from = 0; from <= 100; from++) {
            assert(Follow(v, from, 100) == (from < 100 ? 100 : v) && Follow(v, from, 0) == (from > 0 ? 0 : v));
            for (int to = 0; to <= 100; to++) {
                const int now = Follow(v, from, to);
                assert(to > from ? now >= v : to < from ? now <= v : now == v);  // never the other way
                assert(std::abs(now - to) <= std::abs(v - from) + 1 && (v != from || now == to));  // closer and closer
            }
        }
    }

    uint8_t block[16] = {0x20};
    assert(ValidBlock(block, 16) && !ValidBlock(block, 7));
    block[2] = 0x10;  // it says its length: 0, then 352, then 353 samples, then far too many
    assert(!ValidBlock(block, 16));
    block[5] = 352 >> 7, block[6] = (352 & 0x7F) << 1;
    assert(ValidBlock(block, 16));
    block[6] = (353 & 0x7F) << 1;
    assert(!ValidBlock(block, 16));
    block[2] = 0x11, block[6] = 0;
    assert(!ValidBlock(block, 16));
    block[0] = 0, block[2] = 0;  // not stereo
    assert(!ValidBlock(block, 16));
}

static void TestAirPlayBuffer() {
    using airplay::Buffer;
    std::vector<Buffer::Slot> slots(Buffer::kSlots);
    Buffer buffer;
    uint8_t data[Buffer::kBytes];
    auto put = [&](uint16_t number) {
        data[0] = number, data[1] = number >> 8;
        return buffer.Put(number, data, 2);
    };
    auto take = [&]() { return buffer.Take(data) == 0 ? -1 : data[0] | data[1] << 8; };
    assert(!put(1) && buffer.level() == 0);  // no memory yet
    buffer.Use(slots.data());
    assert(!buffer.Put(1, data, 0) && !buffer.Put(1, data, Buffer::kBytes + 1));

    // Over the end of the numbers, with three lost, one of which comes back
    uint16_t first, count;
    for (int n : {65534, 65535, 3}) assert(put(n));
    assert(buffer.level() == 6 && !put(3) && !buffer.Lost(0, first, count) == false && first == 0 && count == 3);
    assert(!buffer.Lost(100, first, count) && put(1) && buffer.Lost(300, first, count) && first == 0 && count == 1);
    assert(buffer.Lost(300, first, count) && first == 2 && count == 1 && !buffer.Lost(300, first, count));
    assert(buffer.Whole(2) && !buffer.Whole(3));
    for (int n : {65534, 65535, -1, 1, -1, 3}) assert(take() == n);
    assert(buffer.Whole(0) && !buffer.Whole(1));
    assert(buffer.level() == 0 && !put(2) && put(4) && take() == 4);

    // Many lost together: ten at a time
    assert(put(30) && buffer.Lost(1000, first, count) && first == 5 && count == 10);
    assert(buffer.Lost(1000, first, count) && first == 15 && count == 10 && buffer.Lost(1000, first, count) && count == 5);

    // Another song: what was on its way is thrown away, also when the new one starts before it
    buffer.Flush(100);
    assert(!put(99) && !put(5) && buffer.level() == 0 && put(100) && put(102) && buffer.level() == 3);
    buffer.Flush(100);
    assert(put(40000) && take() == 40000);  // nothing to do with the number that was given
    buffer.Flush(-1);
    assert(put(7) && take() == 7);
    // A jump forwards or back with no word: from there on
    assert(put(7 + 5000) && buffer.level() == 1 && put(10) && buffer.level() == 1 && take() == 10);
    // Nobody plays it: only the newest stay
    for (int n = 11; n < 3000; n++) assert(put(n));
    assert(buffer.level() == Buffer::kSlots);
    buffer.SkipTo(100);
    assert(buffer.level() == 100 && take() == 2900);
    buffer.SkipTo(200);
    assert(buffer.level() == 99);

    // Anything at all may come: never outside the memory
    uint32_t random = 1;
    for (int i = 0; i < 300000; i++) {
        random = random * 1103515245 + 12345;
        const int what = random >> 16 & 15;
        if (what == 0) buffer.Flush((int)(random >> 8 & 0x1FFFF) - 1 & 0xFFFF);
        else if (what < 3) { if (buffer.level() > 0) take(); }
        else if (what == 3) buffer.Lost(i, first, count);
        else put(what < 8 ? random >> 12 : (random >> 20) + i);
        assert(buffer.level() >= 0 && buffer.level() <= Buffer::kSlots);
    }
}

static void TestAirPlayNames() {
    using namespace airplay;
    const Speaker speaker = {"A1B2C3D4E5F6@Nexus._raop._tcp.local.", "nexus-D4E5F6.local.", 5000};
    auto question = [](std::string_view name, int type, int kind) {
        std::string packet("\0\0\0\0\0\1\0\0\0\0\0\0", 12);
        AddName(packet, name);
        Add16(packet, type);
        Add16(packet, kind);
        return packet;
    };
    bool directly;
    assert(AsksFor(speaker, question("_RAOP._tcp.local.", kTypePtr, 1), directly) && !directly);
    assert(AsksFor(speaker, question(speaker.instance, kTypeSrv, 0x8001), directly) && directly);
    assert(AsksFor(speaker, question("NEXUS-d4e5f6.local.", kTypeA, 1), directly));
    assert(!AsksFor(speaker, question("_airplay._tcp.local.", kTypePtr, 1), directly) && !AsksFor(speaker, "", directly));

    // The answer, read back: five records, and the right address and port
    const uint32_t address = 0x0403A8C0;
    const std::string answer = Announcement(speaker, address);
    std::string names;
    ReadRecords(answer, [&](bool question, const std::string& name, int type, int, size_t at, size_t size) {
        assert(!question);
        names += std::to_string(type) + " ";
        if (type == kTypeSrv) assert(name == Lower(speaker.instance) && Number16(answer, at + 4) == 5000);
        if (type == kTypeA) assert(name == Lower(speaker.host) && size == 4 && memcmp(&answer[at], &address, 4) == 0);
    });
    assert(names == "12 33 16 1 47 " && answer.size() < 600 && !AsksFor(speaker, answer, directly));
    // Who already knows it does not get it again, unless they ask for something else too
    std::string known = question(kService, kTypePtr, 1);
    known[7] = 1;
    known += std::string("\xC0\x0C\0\x0C\0\1\0\0\x11\x94\0\x15", 12) + std::string("\x12") + "a1b2c3d4e5f6@nexus" + "\xC0\x0C";
    assert(!AsksFor(speaker, known, directly));
    known[known.size() - 3] = 'z';
    assert(AsksFor(speaker, known, directly));

    // The remote control of the phone, with the zeros at the start or without; not the one of another phone
    auto remote = [](std::string_view id) {
        std::string packet("\0\0\x84\0\0\0\0\1\0\0\0\0", 12);
        AddName(packet, "iTunes_Ctrl_" + std::string(id) + "._dacp._tcp.local.");
        return packet + std::string("\0\x21\x80\1\0\0\0\x78\0\7\0\0\0\0\xC0\x01\0", 17);
    };
    assert(RemotePort(remote("00AB12"), "ab12") == 0xC001 && RemotePort(remote("AB12"), "00AB12") == 0xC001);
    assert(RemotePort(remote("AB13"), "ab12") == 0 && RemotePort(answer, "ab12") == 0);
    assert(RemoteQuestion("").empty() && RemoteQuestion("a.b").empty() && RemoteQuestion(std::string(33, 'a')).empty());
    names.clear();
    ReadRecords(RemoteQuestion("AB12"), [&](bool, const std::string& name, int, int, size_t, size_t) { names += name; });
    assert(names == "_dacp._tcp.local.itunes_ctrl_ab12._dacp._tcp.local.");

    // A name that goes round and round, one with no end, one that is too long
    size_t at = 0;
    std::string name;
    assert(!ReadName("\xC0", at = 0, name) && !ReadName(std::string("\xC0\0", 2), at = 0, name) && !ReadName("\3ab", at = 0, name));
    assert(!ReadName(std::string("\1a\xC0\0", 4), at = 0, name) && !ReadName(std::string(600, '\1'), at = 0, name));
    // Anything at all: packets that were good, damaged here and there, and cut
    uint32_t random = 7;
    auto next = [&]() { return (random = random * 1103515245 + 12345) >> 12; };
    const std::string good[] = {answer, known, remote("AB12"), question(speaker.host, kTypeA, 1), RemoteQuestion("AB12")};
    for (int i = 0; i < 100000; i++) {
        std::string packet = good[next() % 5];
        for (int n = next() % 6; n >= 0; n--) packet[next() % packet.size()] = next();
        packet.resize(next() % 4 == 0 ? next() % packet.size() : packet.size());
        packet.shrink_to_fit();
        AsksFor(speaker, packet, directly);
        RemotePort(packet, "ab12");
    }
}

int main() {
    TestAirPlayNames();
    TestAirPlayText();
    TestAirPlayBuffer();
    TestTwoCopies();
    TestAlarms();
    TestNight();
    TestSummerTime();
    TestAlarmsOfTheChange();
    TestDates();
    TestDocument();
    TestReminders();
    TestReminderTries();
    TestUpdates();
    TestVolume();
    TestNewServer();
    TestGradualAlarm();
    TestGift();
    TestPlaylist();
    TestSleepSounds();
    puts("ok");
}
