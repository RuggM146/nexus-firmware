#ifndef BOARD_DOC_H
#define BOARD_DOC_H

#include <cJSON.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// The user's own data: alarms, memories, night mode and settings. It lives on the board, because
// the server's disk is wiped and its repository is public; the server only holds a copy.

struct Alarm {
    int id = 0;
    int hour = 7, minute = 0;
    int days = 0;  // bit 0 = Monday ... bit 6 = Sunday; 0 = once, then it stays in the list, off
    bool on = true;
    std::string sound = "classic";
    std::string label;
    bool morning = true;  // after it, Nexus asks whether to tell time, weather and news
    int64_t at = 0;       // once: when it rings, on the board clock; 0 = still to be worked out
};

struct Memory {
    int id = 0;
    std::string text;
};

struct Night {
    bool on = false;
    std::string start = "23:00", end = "07:00";
    int volume = 30;
    std::string leds = "dim";
};

struct BoardSettings {
    int alarm_volume = 100;
    bool led_music = true;
    bool interrupt = true;
};

struct BoardDoc {
    std::vector<Alarm> alarms;
    std::vector<Memory> memory;
    Night night;
    BoardSettings settings;
};

// What a tool or a command of the panel answers, in Italian
struct Result {
    bool ok;
    std::string text;
};

static constexpr int kMaxAlarms = 10;

// At boot, before anything reads it
void LoadDoc();
BoardDoc GetDoc();
std::vector<Alarm> GetAlarms();
Night GetNight();
std::string DocJson();
// Grows by one at every change
uint32_t DocRev();
// `change` edits a copy and returns an error for the user, or "" to keep it. It is kept only once
// it is safe in the flash.
Result ChangeDoc(const std::function<std::string(BoardDoc&)>& change, const std::string& done);
// After a change, writes the copy on the memory card. Not from the main loop: a card is slow.
void BackUpDoc();

// Each reads the fields that are there and leaves the others as they are; an error for the user, or ""
std::string ReadAlarm(const cJSON* json, Alarm& alarm);
std::string ReadNight(const cJSON* json, Night& night);
std::string ReadSettings(const cJSON* json, BoardSettings& settings);
std::string ReadDoc(const cJSON* json, BoardDoc& doc);

// id 0 = a new one
Result SaveMemory(int id, const std::string& text);
Result DeleteMemory(int id);
Result ClearMemory();
void AddMemoryTools();

// The lowest number not in use
template <typename Items>
int FreeId(const Items& items) {
    for (int id = 1;; id++) {
        bool used = false;
        for (const auto& item : items) {
            used = used || item.id == id;
        }
        if (!used) {
            return id;
        }
    }
}

template <typename Items>
auto FindId(Items& items, int id) {
    auto it = items.begin();
    while (it != items.end() && it->id != id) {
        ++it;
    }
    return it;
}

#endif  // BOARD_DOC_H
