#include "board_doc.h"

#include <atomic>
#include <mutex>

#include <esp_log.h>
#include <esp_partition.h>
#include <esp_rom_crc.h>

#include "application.h"
#include "gift.h"
#include "mcp_server.h"
#include "sd_card.h"
#include "two_copies.h"

#define TAG "BoardDoc"

static constexpr size_t kCopySize = 8192;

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

// ---- the document

static void ApplySettings() {
    const auto& settings = doc_.settings;
    Application::interrupt = settings.interrupt;
    Application::led_music = settings.led_music;
    Application::music_color = settings.led_show == "rainbow" ? Application::kRainbow
                               : settings.led_show == "color" ? std::stoi(settings.led_color.substr(1), nullptr, 16)
                                                              : Application::kCharacterColor;
}

void LoadDoc() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string text;
    if (!Store().Load(text)) {
        ESP_LOGI(TAG, "Nothing saved yet");
        return;
    }
    BoardDoc doc;
    if (!ReadOwnDoc(text, doc)) {
        ESP_LOGE(TAG, "The saved data cannot be read");
        return;
    }
    doc_ = std::move(doc);
    ApplySettings();
    ESP_LOGI(TAG, "Revision %u: %u alarms, %u reminders, %u dates, %u memories", (unsigned)Store().sequence(),
             (unsigned)doc_.alarms.size(), (unsigned)doc_.reminders.size(), (unsigned)doc_.dates.size(),
             (unsigned)doc_.memory.size());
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
    return DocToJson(GetDoc());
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
    std::string json = DocToJson(doc);
    if (!DocFits(doc, json)) {
        return {false, "Non c'è più posto: cancella prima qualche ricordo, promemoria, data o sveglia."};
    }
    if (!Store().Save(json)) {
        ESP_LOGE(TAG, "Not saved");
        return {false, "Non sono riuscito a salvare: riprova."};
    }
    doc_ = std::move(doc);
    ApplySettings();
    card_copy_due_ = true;
    ESP_LOGI(TAG, "Saved revision %u, %u bytes", (unsigned)Store().sequence(), (unsigned)json.size());
    return {true, done};
}

bool EraseDoc() {
    std::lock_guard<std::mutex> lock(mutex_);
    const BoardDoc empty;
    const std::string json = DocToJson(empty);
    if (!Store().Save(json) || !Store().Save(json)) {
        return false;
    }
    doc_ = empty;
    return true;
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
    auto result = ChangeDoc([&](BoardDoc& doc) -> std::string {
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
    if (result.ok) {
        EndGift();
    }
    return result;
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
