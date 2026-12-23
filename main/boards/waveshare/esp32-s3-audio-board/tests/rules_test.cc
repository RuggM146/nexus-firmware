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
    TestPlaylist();
    puts("ok");
}
