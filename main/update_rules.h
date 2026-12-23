#ifndef UPDATE_RULES_H
#define UPDATE_RULES_H

#include <cstdint>
#include <string>

// What became of the last update, worked out at boot. No ESP-IDF in here: the tests of the board run
// it on a computer. The bootloader starts a new version once; if that never says that it is good,
// the next restart brings the old version back.
struct UpdateNotes {
    std::string tried;   // downloaded, and not yet found good
    std::string cut;     // came back because the power went: tried once more
    std::string failed;  // does not start on this board: not to be installed again
};

// `rolled_back`: the version that the bootloader gave up, "" = none. After a USB flash there is none,
// whatever the notes say, and nothing is judged.
inline void JudgeUpdate(UpdateNotes& notes, const std::string& running, const std::string& rolled_back,
                        bool power_lost) {
    if (notes.tried.empty() || notes.tried == running) {
        return;  // still on trial: UpdateIsGood ends it
    }
    if (rolled_back == notes.tried) {
        if (power_lost && notes.cut != notes.tried) {
            notes.cut = notes.tried;
        } else {
            notes.failed = notes.tried;
        }
    }
    notes.tried.clear();
}

// The version that is running has been found good. The notes about another one stay: the old version says
// this of itself too, also just before it restarts into the new one
inline void UpdateIsGood(UpdateNotes& notes, const std::string& running) {
    if (notes.tried == running) {
        notes.tried.clear();
    }
    if (notes.cut == running) {
        notes.cut.clear();
    }
}

// Without an answer from the server: five minutes with the Wi-Fi driver running, also in a house that
// has had no Wi-Fi for days
inline bool HasRunEnough(int64_t uptime_us, bool wifi_driver) {
    return wifi_driver && uptime_us >= 5 * 60 * 1000000LL;
}

#endif  // UPDATE_RULES_H
