#ifndef SLEEP_SOUND_H_
#define SLEEP_SOUND_H_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

static constexpr const char* kSleepSoundPath = "/sleep/";

// How loud a sleep sound is after `seconds` of `total`, 0-1: the last 5 minutes, or the last third of
// a short one, go down to silence. The square: to the ear a straight line stays loud and then drops.
inline float SleepGain(float seconds, float total) {
    const float left = std::clamp((total - seconds) / std::min(300.0f, total / 3), 0.0f, 1.0f);
    return left * left;
}

// Rain, waves and soft noise, made sample by sample: no file, and nothing that comes back the same,
// because every drop and every wave is drawn at random. No ESP-IDF in here: the tests of the board run
// it on a computer. In the list of songs it is a path, "/sleep/rain/30": the sound and its minutes.
class SleepSound {
public:
    static constexpr int kRate = 24000;   // of the codec
    static constexpr size_t kBlock = 48;  // 2 ms: what changes slowly is worked out once for each
    static constexpr float kShare = 1.0f / kBlock;  // not a division for every sample: slow here
    enum class Kind { kRain, kWaves, kNoise };

    static bool Parse(const char* path, Kind& kind, int& minutes) {
        static constexpr const char* kNames[] = {"/sleep/rain/", "/sleep/waves/", "/sleep/noise/"};
        for (int i = 0; i < 3; i++) {
            if (strncmp(path, kNames[i], strlen(kNames[i])) == 0) {
                kind = static_cast<Kind>(i);
                minutes = atoi(path + strlen(kNames[i]));
                return minutes > 0;
            }
        }
        return false;
    }

    // `from`: the seconds already played, before a pause. `seed`: never 0
    SleepSound(Kind kind, int minutes, uint32_t from, uint32_t seed)
        : kind_(kind), total_(minutes * 60), start_(from), seed_(seed) {
        for (auto& swell : swells_) {
            NewSwell(swell);
        }
        swells_[0].at = 0.25f;  // the first wave is already coming in
        swells_[1].at = 0.7f;
    }

    uint32_t seconds() const { return start_ + blocks_ * kBlock / kRate; }

    // `count` is a number of whole blocks. False = it is over
    bool Read(int16_t* out, size_t count) {
        if (seconds() >= total_) {
            return false;
        }
        for (; count >= kBlock; count -= kBlock, out += kBlock) {
            float block[kBlock] = {};
            switch (kind_) {
                case Kind::kRain: Rain(block); break;
                case Kind::kWaves: Waves(block); break;
                case Kind::kNoise: Noise(block); break;
            }
            blocks_++;
            const float played = blocks_ * (float(kBlock) / kRate);
            // Three seconds to come in, also after a pause: never a jump
            const float gain = SleepGain(start_ + played, total_) * std::min(played / 3, 1.0f);
            for (size_t i = 0; i < kBlock; i++) {
                out[i] = std::clamp(block[i] * gain, -1.0f, 1.0f) * 32767;
            }
        }
        return true;
    }

private:
    // A value that wanders between two others, slowly and without corners
    struct Drift {
        float value = 0.5f, middle = 0.5f, target = 0.5f;
        void Step(SleepSound& sound, float seconds) {
            if (sound.Random() < kBlock / (kRate * seconds)) {
                target = sound.Random();
            }
            const float k = 3 * kBlock / (kRate * seconds);
            middle += (target - middle) * k;
            value += (middle - value) * k;
        }
    };
    struct Drop {  // a short ring, louder at the start: a resonator that has been struck
        float y1 = 0, y2 = 0, a1 = 0, a2 = 0;
        int left = 0;  // blocks
    };
    struct Swell {
        float at, step, size, bright;
        float gain = 0, foam = 0, low1 = 0, low2 = 0, cut = 0;
    };

    Kind kind_;
    uint32_t total_, start_, blocks_ = 0;
    uint32_t seed_;
    float pink0_ = 0, pink1_ = 0, pink2_ = 0, low_ = 0, rumble_ = 0, base_gain_ = 0.5f;
    Drift drift_, slow_drift_;
    Drop drops_[10];
    Swell swells_[2];

    uint32_t Next() {  // xorshift: starts again after 4 billion samples, about two days
        seed_ ^= seed_ << 13;
        seed_ ^= seed_ >> 17;
        seed_ ^= seed_ << 5;
        return seed_;
    }
    float White() { return static_cast<int32_t>(Next()) * 4.6566e-10f; }  // -1 to 1
    float Random() { return Next() * 2.3283e-10f; }                       // 0 to 1
    float Between(float low, float high) { return low + (high - low) * Random(); }

    float Pink() {  // the same energy in each octave (Paul Kellet's filter)
        const float white = White();
        pink0_ = 0.99765f * pink0_ + white * 0.0990460f;
        pink1_ = 0.96300f * pink1_ + white * 0.2965164f;
        pink2_ = 0.57000f * pink2_ + white * 1.0526913f;
        return pink0_ + pink1_ + pink2_ + white * 0.1848f;
    }

    void Noise(float* out) {
        for (size_t i = 0; i < kBlock; i++) {
            const float pink = Pink();
            rumble_ += (pink - rumble_) * 0.04f;  // under 150 Hz the speaker only shakes
            low_ += (pink - rumble_ - low_) * 0.40f;
            out[i] = low_ * 0.115f;
        }
    }

    void Rain(float* out) {
        drift_.Step(*this, 6);
        slow_drift_.Step(*this, 40);
        const float heavy = 0.35f * drift_.value + 0.65f * slow_drift_.value;  // now more, now less
        const float next = 0.055f + 0.045f * heavy;
        for (size_t i = 0; i < kBlock; i++) {
            const float pink = Pink();
            rumble_ += (pink - rumble_) * 0.08f;  // the patter has little below 300 Hz
            out[i] = (pink - rumble_) * (base_gain_ + (next - base_gain_) * i * kShare);
        }
        base_gain_ = next;
        // The nearer drops, 80 to 200 a second: many small, a few big
        const float chance = (80 + 120 * heavy) * kBlock / kRate;
        const bool falls = Random() < chance;
        for (auto& drop : drops_) {
            if (drop.left == 0) {
                continue;
            }
            for (size_t i = 0; i < kBlock; i++) {
                const float y = drop.a1 * drop.y1 + drop.a2 * drop.y2;
                drop.y2 = drop.y1;
                drop.y1 = y;
                out[i] += y;
            }
            drop.left--;
        }
        if (falls) {
            Fall();
        }
    }

    void Fall() {
        for (auto& drop : drops_) {
            if (drop.left != 0) {
                continue;
            }
            const float pitch = Random();
            const float hertz = 700 * std::exp2(3.0f * pitch);                    // 700 to 5600
            const float tau = (0.0075f - 0.0055f * pitch) * Between(0.6f, 1.3f);  // seconds: high ones are shorter
            const float size = Random();
            const float level = 0.015f + 0.22f * size * size * size * size;
            const float angle = 2 * 3.14159265f * hertz / kRate, fall = std::exp(-1 / (tau * kRate));
            drop.a1 = 2 * fall * std::cos(angle);
            drop.a2 = -fall * fall;
            drop.y1 = 0;
            drop.y2 = -level * std::sin(angle) / fall;  // so that it starts from zero, at `level`
            drop.left = static_cast<int>(9 * tau * kRate / kBlock) + 1;  // by then it is 80 dB down
            return;
        }
    }

    void NewSwell(Swell& swell) {
        swell.at = 0;
        swell.step = kBlock / (kRate * Between(13, 21));  // seconds from its start to its end
        swell.size = Between(0.55f, 1.0f);
        swell.bright = Between(0.7f, 1.0f);
    }

    static float Smooth(float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        return x * x * (3 - 2 * x);
    }

    void Waves(float* out) {
        slow_drift_.Step(*this, 30);
        const float next = 0.037f + 0.019f * slow_drift_.value;
        for (size_t i = 0; i < kBlock; i++) {  // the open sea, always there
            const float pink = Pink();
            low_ += (pink - low_) * 0.15f;
            out[i] = low_ * (base_gain_ + (next - base_gain_) * i * kShare);
        }
        base_gain_ = next;
        for (auto& swell : swells_) {
            swell.at += swell.step;
            if (swell.at >= 1) {
                NewSwell(swell);
            }
            // It rises, breaks at 0.38 and goes back more slowly; the foam comes when it breaks and fizzes out
            const float body = swell.at < 0.38f ? Smooth(swell.at / 0.38f) : 1 - Smooth((swell.at - 0.38f) / 0.45f);
            const float foam = Smooth((swell.at - 0.28f) / 0.14f) * (1 - Smooth((swell.at - 0.42f) / 0.58f));
            const float gain = 0.75f * swell.size * body * (0.3f + 0.7f * body), fizz = 0.069f * swell.size * foam;
            const float cut = 0.05f + 0.33f * swell.bright * body * body;  // the higher, the brighter
            for (size_t i = 0; i < kBlock; i++) {
                const float part = i * kShare, white = White();
                const float k = swell.cut + (cut - swell.cut) * part;
                swell.low1 += (white - swell.low1) * k;
                swell.low2 += (swell.low1 - swell.low2) * k;
                out[i] += swell.low2 * (swell.gain + (gain - swell.gain) * part) +
                          (white - swell.low1) * (swell.foam + (fizz - swell.foam) * part);
            }
            swell.gain = gain;
            swell.foam = fizz;
            swell.cut = cut;
        }
        for (size_t i = 0; i < kBlock; i++) {  // as above
            rumble_ += (out[i] - rumble_) * 0.04f;
            out[i] -= rumble_;
        }
    }
};

#endif  // SLEEP_SOUND_H_
