#include "board_doc.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

#include <esp_log.h>
#include <esp_partition.h>
#include <esp_rom_crc.h>

#include "application.h"
#include "cjson_utils.h"
#include "mcp_server.h"
#include "sd_card.h"
#include "two_copies.h"

#define TAG "BoardDoc"

static constexpr size_t kCopySize = 8192;
static constexpr size_t kMaxJson = 6000;
static constexpr int kMaxMemories = 40;
static constexpr size_t kMaxMemoryText = 200;
static constexpr size_t kMaxLabel = 60;

// The last 16 KB of the partition that holds the speech models: they fill less than half of it, and
// Assets::Download refuses what would reach here.
struct AssetsTail {
    const esp_partition_t* partition;
    size_t start;

    bool Read(size_t offset, void* data, size_t size) {
        return partition != nullptr && esp_partition_read(partition, start + offset, data, size) == ESP_OK;
    }
    bool Erase(size_t offset, size_t size) {
        return partition != nullptr && esp_partition_erase_range(partition, start + offset, size) == ESP_OK;
    }
    bool Write(size_t offset, const void* data, size_t size) {
        return partition != nullptr && esp_partition_write(partition, start + offset, data, size) == ESP_OK;
    }
    uint32_t Crc(uint32_t crc, const void* data, size_t size) {
        return esp_rom_crc32_le(crc, static_cast<const uint8_t*>(data), size);
    }
};

static AssetsTail FindAssetsTail() {
    auto partition = esp_partition_find_first(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, "assets");
    return {partition, partition == nullptr ? 0 : partition->size - 2 * kCopySize};
}

static std::mutex mutex_;
static TwoCopies<AssetsTail>& Store() {
    static TwoCopies<AssetsTail> store(FindAssetsTail(), kCopySize);
    return store;
}
static BoardDoc doc_;
static std::atomic<bool> card_copy_due_ = false;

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
        !OneOf(alarm.sound, {"classic", "medium", "soft"}) ||
        !ReadText(json, "label", kMaxLabel, alarm.label) || !ReadBool(json, "morning", alarm.morning)) {
        return "Sveglia non valida.";
    }
    alarm.at = 0;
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

std::string ReadSettings(const cJSON* json, BoardSettings& settings) {
    if (!cJSON_IsObject(json) || !ReadInt(json, "alarm_volume", 0, 100, settings.alarm_volume) ||
        !ReadBool(json, "led_music", settings.led_music) || !ReadBool(json, "interrupt", settings.interrupt)) {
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

// ---- values -> JSON

static std::string ToJson(const BoardDoc& doc) {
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
        cJSON_AddStringToObject(json, "label", alarm.label.c_str());
        cJSON_AddBoolToObject(json, "morning", alarm.morning);
        if (alarm.at != 0) {
            cJSON_AddNumberToObject(json, "at", alarm.at);
        }
        cJSON_AddItemToArray(alarms, json);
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
    cJSON_AddBoolToObject(settings, "interrupt", doc.settings.interrupt);
    CJsonStringUniquePtr text(cJSON_PrintUnformatted(root.get()));
    return text == nullptr ? "" : text.get();
}

// ---- the document

void LoadDoc() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string text;
    if (!Store().Load(text)) {
        ESP_LOGI(TAG, "Nothing saved yet");
        return;
    }
    CJsonUniquePtr json(cJSON_ParseWithLength(text.data(), text.size()));
    BoardDoc doc;
    std::string error = ReadDoc(json.get(), doc);
    if (!error.empty()) {
        ESP_LOGE(TAG, "The saved data cannot be read");
        return;
    }
    auto alarms = cJSON_GetObjectItem(json.get(), "alarms");
    for (size_t i = 0; i < doc.alarms.size(); i++) {  // only our own copy is trusted with this
        auto at = cJSON_GetObjectItem(cJSON_GetArrayItem(alarms, i), "at");
        doc.alarms[i].at = cJSON_IsNumber(at) ? (int64_t)at->valuedouble : 0;
    }
    doc_ = std::move(doc);
    Application::interrupt = doc_.settings.interrupt;
    Application::led_music = doc_.settings.led_music;
    ESP_LOGI(TAG, "Revision %u: %u alarms, %u memories", (unsigned)Store().sequence(),
             (unsigned)doc_.alarms.size(), (unsigned)doc_.memory.size());
}

BoardDoc GetDoc() {
    std::lock_guard<std::mutex> lock(mutex_);
    return doc_;
}

std::vector<Alarm> GetAlarms() {
    std::lock_guard<std::mutex> lock(mutex_);
    return doc_.alarms;
}

Night GetNight() {
    std::lock_guard<std::mutex> lock(mutex_);
    return doc_.night;
}

std::string DocJson() {
    return ToJson(GetDoc());
}

uint32_t DocRev() {
    std::lock_guard<std::mutex> lock(mutex_);
    return Store().sequence();
}

Result ChangeDoc(const std::function<std::string(BoardDoc&)>& change, const std::string& done) {
    std::lock_guard<std::mutex> lock(mutex_);
    BoardDoc doc = doc_;
    std::string error = change(doc);
    if (!error.empty()) {
        return {false, error};
    }
    std::string json = ToJson(doc);
    if (json.empty() || json.size() > kMaxJson) {
        return {false, "Non c'è più posto: cancella prima qualche ricordo o sveglia."};
    }
    if (!Store().Save(json)) {
        ESP_LOGE(TAG, "Not saved");
        return {false, "Non sono riuscito a salvare: riprova."};
    }
    doc_ = std::move(doc);
    Application::interrupt = doc_.settings.interrupt;
    Application::led_music = doc_.settings.led_music;
    card_copy_due_ = true;
    ESP_LOGI(TAG, "Saved revision %u, %u bytes", (unsigned)Store().sequence(), (unsigned)json.size());
    return {true, done};
}

void BackUpDoc() {
    if (card_copy_due_.exchange(false)) {
        WriteSdBackup(DocJson());
    }
}

// ---- the memories

Result SaveMemory(int id, const std::string& text) {
    if (text.empty() || text.size() > kMaxMemoryText) {
        return {false, "Il ricordo deve avere da 1 a 200 caratteri."};
    }
    return ChangeDoc([&](BoardDoc& doc) -> std::string {
        if (id == 0) {
            if (doc.memory.size() >= kMaxMemories) {
                return "Ci sono già 40 ricordi: cancellane prima qualcuno.";
            }
            doc.memory.push_back({FreeId(doc.memory), text});
            return "";
        }
        auto memory = FindId(doc.memory, id);
        if (memory == doc.memory.end()) {
            return "Non c'è un ricordo con questo numero.";
        }
        memory->text = text;
        return "";
    }, "Fatto: lo ricorderò.");
}

Result DeleteMemory(int id) {
    return ChangeDoc([&](BoardDoc& doc) -> std::string {
        auto memory = FindId(doc.memory, id);
        if (memory == doc.memory.end()) {
            return "Non c'è un ricordo con questo numero.";
        }
        doc.memory.erase(memory);
        return "";
    }, "Dimenticato.");
}

Result ClearMemory() {
    return ChangeDoc([](BoardDoc& doc) -> std::string {
        doc.memory.clear();
        return "";
    }, "Ho dimenticato tutto.");
}

void AddMemoryTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool("self.memory.add",
        "Remember something about the user for ever, e.g. \"ricordati che mi chiamo Anna\". Only when "
        "the user asks to remember it. Never passwords, card or document numbers, or health data. "
        "Write one short sentence, e.g. \"Si chiama Anna\".",
        PropertyList({Property("text", kPropertyTypeString).SetMaxLength(kMaxMemoryText)}),
        [](const PropertyList& properties) -> ReturnValue {
            return SaveMemory(0, properties["text"].value<std::string>()).text;
        });
    mcp.AddTool("self.memory.update",
        "Correct something remembered, only when the user asks for it. The id is in self.memory.list. "
        "Never passwords, card or document numbers, or health data.",
        PropertyList({Property("id", kPropertyTypeInteger, 1, 9999),
                      Property("text", kPropertyTypeString).SetMaxLength(kMaxMemoryText)}),
        [](const PropertyList& properties) -> ReturnValue {
            return SaveMemory(properties["id"].value<int>(), properties["text"].value<std::string>()).text;
        });
    mcp.AddTool("self.memory.remove",
        "Forget something remembered, only when the user asks for it. The id is in self.memory.list.",
        PropertyList({Property("id", kPropertyTypeInteger, 1, 9999)}),
        [](const PropertyList& properties) -> ReturnValue {
            return DeleteMemory(properties["id"].value<int>()).text;
        });
    mcp.AddTool("self.memory.list", "What the user asked to remember, with the ids.", PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            std::string list;
            for (const auto& memory : GetDoc().memory) {
                list += std::to_string(memory.id) + ": " + memory.text + "\n";
            }
            return list.empty() ? std::string("Nessun ricordo.") : list;
        });
}
