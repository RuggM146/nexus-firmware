// The logic of the board that needs no board. On a computer, from this folder, for example:
//   cl /std:c++20 /EHsc rules_test.cc && rules_test
//   g++ -std=c++20 rules_test.cc -o rules_test && ./rules_test
#undef NDEBUG
#include "../alarm_rules.h"
#include "../two_copies.h"
#include "../../../../notify/playlist.h"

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

int main() {
    TestTwoCopies();
    TestAlarms();
    TestNight();
    TestSummerTime();
    TestAlarmsOfTheChange();
    TestPlaylist();
    puts("ok");
}
