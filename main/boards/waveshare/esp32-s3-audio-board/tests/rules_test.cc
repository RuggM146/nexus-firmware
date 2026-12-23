// The logic of the board that needs no board. On a computer, from this folder, for example:
//   cl /std:c++20 /EHsc rules_test.cc && rules_test
//   g++ -std=c++20 rules_test.cc -o rules_test && ./rules_test
#undef NDEBUG
#include "../alarm_rules.h"
#include "../two_copies.h"

#include <cassert>
#include <cstdio>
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

int main() {
    TestTwoCopies();
    TestAlarms();
    puts("ok");
}
