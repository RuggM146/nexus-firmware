#ifndef AIRPLAY_H_
#define AIRPLAY_H_

#include <cstdint>  // the next one needs it and does not say so
#include <vector>

#include <esp_ae_rate_cvt.h>

// The board as an AirPlay speaker, for any iPhone on the same Wi-Fi. It is the classic AirPlay: the
// newer one does not fit in memory. The phone chooses the music; here it is one more song of the
// player, so keys, wake word, alarms and "switch off in" find it like any other.
constexpr char kAirPlayPath[] = "/airplay";

class AirPlay {
public:
    // At every connection to the network
    static void Start();
    // "play", "nextitem", "previtem" on the phone. false = no phone is listening. An iPhone leaves 2 s after
    // a pause: then it takes up to 2 s to call it, and it needs about as many to come back
    static bool Send(const char* command);
    static bool Connected();
    // The board wants no more music: a phone that is sending it goes in pause. It may be called at any time
    static void Stop();
    // Someone raises the volume here: the music comes back, also if the slider of the phone is at zero
    static void Unmute();
};

// The music arriving from the phone, for as long as the player wants it
class AirPlayStream {
public:
    explicit AirPlayStream(int rate);
    ~AirPlayStream();

    // About 100 ms of mono sound, empty = nothing yet. false = the phone has stopped
    bool Read(std::vector<int16_t>& pcm);

private:
    const int rate_;
    void* decoder_ = nullptr;
    esp_ae_rate_cvt_handle_t resampler_ = nullptr;
    std::vector<uint8_t> packet_;
    std::vector<int16_t> samples_;
    bool waiting_ = true;
    int waits_ = 0, lost_ = 0;
};

#endif  // AIRPLAY_H_
