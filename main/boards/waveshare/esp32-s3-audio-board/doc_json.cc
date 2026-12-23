// The document as JSON. No ESP-IDF in here: tests/ runs it on a computer.
#include "board_doc.h"

#include <algorithm>
#include <cstring>

#include "alarm_rules.h"
#include "cjson_utils.h"

// ---- JSON -> values. A field that is not there keeps its value; false = not valid.

static bool ReadInt(const cJSON* json, const char* name, int min, int max, int& value) {
    auto item = cJSON_GetObjectItem(json, name);
    if (item == nullptr) {
        return true;
    }
    if (!cJSON_IsNumber(item) || item->valuedouble != item->valueint || item->valueint < min ||
        item->valueint > max) {
        return false;
    }
    value = item->valueint;
    return true;
}

static bool ReadBool(const cJSON* json, const char* name, bool& value) {
    auto item = cJSON_GetObjectItem(json, name);
    if (item != nullptr && !cJSON_IsBool(item)) {
        return false;
    }
    value = item == nullptr ? value : cJSON_IsTrue(item);
    return true;
}

static bool ReadText(const cJSON* json, const char* name, size_t max, std::string& value) {
    auto item = cJSON_GetObjectItem(json, name);
    if (item == nullptr) {
        return true;
    }
    if (!cJSON_IsString(item) || strlen(item->valuestring) > max) {
        return false;
    }
    value = item->valuestring;
    return true;
}

static bool OneOf(const std::string& value, std::initializer_list<const char*> choices) {
    return std::find(choices.begin(), choices.end(), value) != choices.end();
}

static constexpr size_t kMaxLabel = 60;
static constexpr size_t kAtSize = 16;  // ,"at":1798131600

static bool IsTime(const std::string& text) {  // "23:00"
    return text.size() == 5 && text[2] == ':' && text.find_first_not_of("0123456789:") == std::string::npos &&
           atoi(text.c_str()) < 24 && atoi(text.c_str() + 3) < 60 && text[3] != ':' && text[4] != ':' &&
           text[0] != ':' && text[1] != ':';
}

std::string ReadAlarm(const cJSON* json, Alarm& alarm) {
    if (!cJSON_IsObject(json) || !ReadInt(json, "id", 1, 9999, alarm.id) ||
        !ReadInt(json, "h", 0, 23, alarm.hour) || !ReadInt(json, "m", 0, 59, alarm.minute) ||
        !ReadInt(json, "days", 0, 127, alarm.days) || !ReadBool(json, "on", alarm.on) ||
        !ReadText(json, "sound", 10, alarm.sound) ||
        !OneOf(alarm.sound, {"classic", "medium", "soft", "song"}) ||
        !ReadText(json, "song", kMaxSong, alarm.song) || !ReadBool(json, "gradual", alarm.gradual) ||
        !ReadText(json, "label", kMaxLabel, alarm.label) || !ReadBool(json, "morning", alarm.morning)) {
        return "Sveglia non valida.";
    }
    alarm.at = 0;
    return "";
}

std::string ReadReminder(const cJSON* json, Reminder& reminder) {
    if (!cJSON_IsObject(json) || !ReadInt(json, "id", 1, 9999, reminder.id) ||
        !ReadText(json, "text", kMaxReminderText, reminder.text) || reminder.text.empty() ||
        !ReadText(json, "date", 10, reminder.date) || !ReadInt(json, "h", 0, 23, reminder.hour) ||
        !ReadInt(json, "m", 0, 59, reminder.minute) || !ReadInt(json, "days", 0, 127, reminder.days) ||
        !ReadBool(json, "on", reminder.on)) {
        return "Promemoria non valido.";
    }
    if (reminder.days != 0) {
        reminder.date.clear();
    } else if (LocalTime(reminder.date, 0, 0) < 0) {
        return "Promemoria non valido: serve un giorno che esiste, oppure i giorni in cui ripeterlo.";
    }
    reminder.at = 0;
    return "";
}

std::string ReadDate(const cJSON* json, ImportantDate& date) {
    if (!cJSON_IsObject(json) || !ReadInt(json, "id", 1, 9999, date.id) ||
        !ReadText(json, "name", kMaxDateName, date.name) || date.name.empty() ||
        !ReadInt(json, "d", 1, 31, date.day) || !ReadInt(json, "m", 1, 12, date.month) ||
        !ReadInt(json, "y", 0, 2100, date.year) || (date.year != 0 && date.year < 1900) ||
        !IsDate(date.day, date.month, date.year)) {
        return "Data non valida.";
    }
    return "";
}

std::string ReadNight(const cJSON* json, Night& night) {
    if (!cJSON_IsObject(json) || !ReadBool(json, "on", night.on) ||
        !ReadText(json, "start", 5, night.start) || !IsTime(night.start) ||
        !ReadText(json, "end", 5, night.end) || !IsTime(night.end) ||
        !ReadInt(json, "volume", 0, 100, night.volume) || !ReadText(json, "leds", 5, night.leds) ||
        !OneOf(night.leds, {"dim", "off"})) {
        return "Modalità notte non valida.";
    }
    return "";
}

static bool IsColor(const std::string& text) {
    return text.size() == 7 && text[0] == '#' && text.find_first_not_of("0123456789abcdefABCDEF", 1) == std::string::npos;
}

std::string ReadSettings(const cJSON* json, BoardSettings& settings) {
    if (!cJSON_IsObject(json) || !ReadInt(json, "alarm_volume", 0, 100, settings.alarm_volume) ||
        !ReadBool(json, "led_music", settings.led_music) || !ReadBool(json, "interrupt", settings.interrupt) ||
        !ReadText(json, "led_show", 9, settings.led_show) ||
        !OneOf(settings.led_show, {"character", "color", "rainbow"}) ||
        !ReadText(json, "led_color", 7, settings.led_color) || !IsColor(settings.led_color)) {
        return "Impostazioni non valide.";
    }
    return "";
}

static std::string ReadMemory(const cJSON* json, Memory& memory) {
    if (!cJSON_IsObject(json) || !ReadInt(json, "id", 1, 9999, memory.id) ||
        !ReadText(json, "text", kMaxMemoryText, memory.text) || memory.text.empty()) {
        return "Ricordo non valido.";
    }
    return "";
}

template <typename Item>
static std::string ReadList(const cJSON* json, size_t max, std::vector<Item>& items,
                            std::string (*read)(const cJSON*, Item&)) {
    if (json == nullptr) {
        return "";
    }
    if (!cJSON_IsArray(json) || cJSON_GetArraySize(json) > (int)max) {
        return "Dati non validi.";
    }
    const cJSON* element;
    cJSON_ArrayForEach (element, json) {
        Item item;
        std::string error = read(element, item);
        if (!error.empty()) {
            return error;
        }
        if (item.id == 0 || item.id > (int)max || FindId(items, item.id) != items.end()) {
            item.id = FreeId(items);
        }
        items.push_back(item);
    }
    return "";
}

std::string ReadDoc(const cJSON* json, BoardDoc& doc) {
    if (!cJSON_IsObject(json)) {
        return "Dati non validi.";
    }
    std::string error = ReadList(cJSON_GetObjectItem(json, "alarms"), kMaxAlarms, doc.alarms, ReadAlarm);
    if (error.empty()) {
        error = ReadList(cJSON_GetObjectItem(json, "reminders"), kMaxReminders, doc.reminders, ReadReminder);
    }
    if (error.empty()) {
        error = ReadList(cJSON_GetObjectItem(json, "dates"), kMaxDates, doc.dates, ReadDate);
    }
    if (error.empty()) {
        error = ReadList(cJSON_GetObjectItem(json, "memory"), kMaxMemories, doc.memory, ReadMemory);
    }
    if (auto night = cJSON_GetObjectItem(json, "night"); error.empty() && night != nullptr) {
        error = ReadNight(night, doc.night);
    }
    if (auto settings = cJSON_GetObjectItem(json, "settings"); error.empty() && settings != nullptr) {
        error = ReadSettings(settings, doc.settings);
    }
    return error;
}

// `at` is only believed from our own copy: the board works it out again for what comes from outside
template <typename Item>
static void ReadTimes(const cJSON* json, std::vector<Item>& items) {
    for (size_t i = 0; i < items.size(); i++) {
        auto at = cJSON_GetObjectItem(cJSON_GetArrayItem(json, i), "at");
        items[i].at = cJSON_IsNumber(at) ? (int64_t)at->valuedouble : 0;
    }
}

bool ReadOwnDoc(const std::string& text, BoardDoc& doc) {
    CJsonUniquePtr json(cJSON_ParseWithLength(text.data(), text.size()));
    if (!ReadDoc(json.get(), doc).empty()) {
        return false;
    }
    ReadTimes(cJSON_GetObjectItem(json.get(), "alarms"), doc.alarms);
    ReadTimes(cJSON_GetObjectItem(json.get(), "reminders"), doc.reminders);
    return true;
}

// ---- values -> JSON

std::string DocToJson(const BoardDoc& doc) {
    CJsonUniquePtr root(cJSON_CreateObject());
    auto alarms = cJSON_AddArrayToObject(root.get(), "alarms");
    for (const auto& alarm : doc.alarms) {
        auto json = cJSON_CreateObject();
        cJSON_AddNumberToObject(json, "id", alarm.id);
        cJSON_AddNumberToObject(json, "h", alarm.hour);
        cJSON_AddNumberToObject(json, "m", alarm.minute);
        cJSON_AddNumberToObject(json, "days", alarm.days);
        cJSON_AddBoolToObject(json, "on", alarm.on);
        cJSON_AddStringToObject(json, "sound", alarm.sound.c_str());
        cJSON_AddStringToObject(json, "song", alarm.song.c_str());
        cJSON_AddBoolToObject(json, "gradual", alarm.gradual);
        cJSON_AddStringToObject(json, "label", alarm.label.c_str());
        cJSON_AddBoolToObject(json, "morning", alarm.morning);
        if (alarm.at != 0) {
            cJSON_AddNumberToObject(json, "at", alarm.at);
        }
        cJSON_AddItemToArray(alarms, json);
    }
    auto reminders = cJSON_AddArrayToObject(root.get(), "reminders");
    for (const auto& reminder : doc.reminders) {
        auto json = cJSON_CreateObject();
        cJSON_AddNumberToObject(json, "id", reminder.id);
        cJSON_AddStringToObject(json, "text", reminder.text.c_str());
        cJSON_AddStringToObject(json, "date", reminder.date.c_str());
        cJSON_AddNumberToObject(json, "h", reminder.hour);
        cJSON_AddNumberToObject(json, "m", reminder.minute);
        cJSON_AddNumberToObject(json, "days", reminder.days);
        cJSON_AddBoolToObject(json, "on", reminder.on);
        if (reminder.at != 0) {
            cJSON_AddNumberToObject(json, "at", reminder.at);
        }
        cJSON_AddItemToArray(reminders, json);
    }
    auto dates = cJSON_AddArrayToObject(root.get(), "dates");
    for (const auto& date : doc.dates) {
        auto json = cJSON_CreateObject();
        cJSON_AddNumberToObject(json, "id", date.id);
        cJSON_AddStringToObject(json, "name", date.name.c_str());
        cJSON_AddNumberToObject(json, "d", date.day);
        cJSON_AddNumberToObject(json, "m", date.month);
        cJSON_AddNumberToObject(json, "y", date.year);
        cJSON_AddItemToArray(dates, json);
    }
    auto memories = cJSON_AddArrayToObject(root.get(), "memory");
    for (const auto& memory : doc.memory) {
        auto json = cJSON_CreateObject();
        cJSON_AddNumberToObject(json, "id", memory.id);
        cJSON_AddStringToObject(json, "text", memory.text.c_str());
        cJSON_AddItemToArray(memories, json);
    }
    auto night = cJSON_AddObjectToObject(root.get(), "night");
    cJSON_AddBoolToObject(night, "on", doc.night.on);
    cJSON_AddStringToObject(night, "start", doc.night.start.c_str());
    cJSON_AddStringToObject(night, "end", doc.night.end.c_str());
    cJSON_AddNumberToObject(night, "volume", doc.night.volume);
    cJSON_AddStringToObject(night, "leds", doc.night.leds.c_str());
    auto settings = cJSON_AddObjectToObject(root.get(), "settings");
    cJSON_AddNumberToObject(settings, "alarm_volume", doc.settings.alarm_volume);
    cJSON_AddBoolToObject(settings, "led_music", doc.settings.led_music);
    cJSON_AddStringToObject(settings, "led_show", doc.settings.led_show.c_str());
    cJSON_AddStringToObject(settings, "led_color", doc.settings.led_color.c_str());
    cJSON_AddBoolToObject(settings, "interrupt", doc.settings.interrupt);
    CJsonStringUniquePtr text(cJSON_PrintUnformatted(root.get()));
    return text == nullptr ? "" : text.get();
}

bool DocFits(const BoardDoc& doc, const std::string& json) {
    size_t size = json.size();
    for (const auto& alarm : doc.alarms) {
        size += alarm.on && alarm.days == 0 && alarm.at == 0 ? kAtSize : 0;
    }
    for (const auto& reminder : doc.reminders) {
        size += reminder.on && reminder.at == 0 ? kAtSize : 0;
    }
    return !json.empty() && size <= kMaxJson;
}
