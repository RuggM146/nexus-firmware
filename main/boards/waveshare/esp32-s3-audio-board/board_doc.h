#ifndef BOARD_DOC_H
#define BOARD_DOC_H

#include <cJSON.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// The user's own data: alarms, reminders, dates, memories, night mode and settings. It lives on the
// board, because the server's disk is wiped and its repository is public; the server only holds a copy.

struct Alarm {
    int id = 0;
    int hour = 7, minute = 0;
    int days = 0;  // bit 0 = Monday ... bit 6 = Sunday; 0 = once, then it stays in the list, off
    bool on = true;
    std::string sound = "classic";  // or medium, soft, song
    std::string song;               // what to look for on the memory card, "" = any
    std::string label;
    bool morning = true;  // after it, Nexus asks whether to tell time, weather and news
    bool gradual = false;  // ten minutes of light first, and the sound grows
    int64_t at = 0;       // once: when it rings, on the board clock; 0 = still to be worked out
};

struct Reminder {
    int id = 0;
    std::string text;
    std::string date;  // "2026-12-24" = once, then it stays in the list, off; empty = the days
    int hour = 9, minute = 0;
    int days = 0;  // as in Alarm
    bool on = true;
    int64_t at = 0;  // UTC: everything up to here has been said, or is too old; 0 = still to be worked out
};

struct ImportantDate {
    int id = 0;
    std::string name;
    int day = 0, month = 0;
    int year = 0;  // 0 = not known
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
    std::string led_show = "character";  // or "color", which is led_color, or "rainbow"
    std::string led_color = "#ff0000";
    bool interrupt = true;
};

struct BoardDoc {
    std::vector<Alarm> alarms;
    std::vector<Reminder> reminders;
    std::vector<ImportantDate> dates;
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
static constexpr int kMaxReminders = 20;
static constexpr int kMaxDates = 30;
static constexpr int kMaxMemories = 40;
static constexpr size_t kMaxReminderText = 160;  // bytes, as all of these
static constexpr size_t kMaxDateName = 60;
static constexpr size_t kMaxMemoryText = 200;
static constexpr size_t kMaxSong = 60;
static constexpr size_t kMaxJson = 7850;  // a copy in the flash takes 8176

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
// Back to an empty document, in both copies: nothing of the old one stays in the flash
bool EraseDoc();
// After a change, writes the copy on the memory card. Not from the main loop: a card is slow.
void BackUpDoc();

// ---- doc_json.cc: no ESP-IDF, tests/ runs it on a computer

// Each reads the fields that are there and leaves the others as they are; an error for the user, or ""
std::string ReadAlarm(const cJSON* json, Alarm& alarm);
std::string ReadReminder(const cJSON* json, Reminder& reminder);
std::string ReadDate(const cJSON* json, ImportantDate& date);
std::string ReadNight(const cJSON* json, Night& night);
std::string ReadSettings(const cJSON* json, BoardSettings& settings);
std::string ReadDoc(const cJSON* json, BoardDoc& doc);
// The board's own copy: also with what only the board knows. False = it cannot be read
bool ReadOwnDoc(const std::string& text, BoardDoc& doc);
std::string DocToJson(const BoardDoc& doc);
// With room for the times still to be worked out: a full document must not stop the board from writing
// that a reminder has been said, or it would say it for ever
bool DocFits(const BoardDoc& doc, const std::string& json);

// ----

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
