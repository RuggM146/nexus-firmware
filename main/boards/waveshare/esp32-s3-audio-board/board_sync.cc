#include "board_sync.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <deque>
#include <vector>

#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <http.h>
#include <wifi_manager.h>

#include "airplay/airplay.h"
#include "alarms.h"
#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "board_doc.h"
#include "board_key.h"
#include "cjson_utils.h"
#include "gift.h"
#include "ota.h"
#include "reminders.h"
#include "rtc_clock.h"
#include "sd_card.h"
#include "sleep_sounds.h"
#include "system_info.h"

#define TAG "BoardSync"

static constexpr int kTimeoutMs = 40000;  // the server answers after 25 s when it has nothing to say

struct Done {
    uint32_t crc;  // of the whole command: the ids start again when the server restarts
    std::string result;
};
static std::deque<Done> done_;
static std::vector<std::string> results_;  // not yet accepted by the server
static std::atomic<uint32_t> answers_ = 0;

uint32_t SyncAnswers() { return answers_; }

static std::string SyncUrl() {
    std::string url = Ota().GetCheckVersionUrl();  // https://server/xiaozhi/ota/
    size_t end = url.rfind("/ota");
    return end == std::string::npos ? "" : url.substr(0, end) + "/board/sync";
}

static const char* StateName() {
    switch (Application::GetInstance().GetDeviceState()) {
        case kDeviceStateIdle: return "idle";
        case kDeviceStateConnecting: return "connecting";
        case kDeviceStateListening: return "listening";
        case kDeviceStateSpeaking: return "speaking";
        case kDeviceStateNotifying: return "music";
        default: return "other";
    }
}

static const SdInfo& CardInfo() {
    static SdInfo info;
    static int64_t read_at = 0;
    // Looking for a card takes a moment and disturbs the music
    bool due = read_at == 0 || esp_timer_get_time() - read_at > 5 * 60 * 1000000LL;
    if (due && Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
        info = ReadSdInfo();
        read_at = esp_timer_get_time();
    }
    return info;
}

static std::string Request(bool with_doc, uint32_t rev) {
    auto& app = Application::GetInstance();
    CJsonUniquePtr root(cJSON_CreateObject());
    cJSON_AddNumberToObject(root.get(), "v", 1);
    cJSON_AddStringToObject(root.get(), "fw", esp_app_get_description()->version);
    auto results = cJSON_AddArrayToObject(root.get(), "results");
    for (const auto& result : results_) {
        cJSON_AddItemToArray(results, cJSON_CreateRaw(result.c_str()));
    }
    cJSON_AddNumberToObject(root.get(), "rev", rev);
    if (with_doc) {
        cJSON_AddRawToObject(root.get(), "doc", DocJson().c_str());
    }

    auto state = cJSON_AddObjectToObject(root.get(), "state");
    cJSON_AddStringToObject(state, "device", StateName());
    cJSON_AddNumberToObject(state, "volume", Board::GetInstance().GetAudioCodec()->output_volume());
    cJSON_AddBoolToObject(state, "mic_off", app.GetAudioService().IsMicrophoneOff());
    time_t now = time(nullptr);
    struct tm tm;
    gmtime_r(&now, &tm);  // the board clock holds local time
    char text[32];
    strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &tm);
    cJSON_AddStringToObject(state, "time", text);
    cJSON_AddStringToObject(state, "clock", ClockSource());
    const auto& card = CardInfo();
    auto sd = cJSON_AddObjectToObject(state, "sd");
    cJSON_AddNumberToObject(sd, "songs", card.songs);
    cJSON_AddNumberToObject(sd, "free_mb", card.free_mb);
    cJSON_AddNumberToObject(sd, "total_mb", card.total_mb);
    auto music = cJSON_AddObjectToObject(state, "music");
    const auto songs = app.GetMusicState();
    cJSON_AddBoolToObject(music, "playing", songs.playing);
    cJSON_AddBoolToObject(music, "paused", songs.paused);
    cJSON_AddStringToObject(music, "title", SongName(songs.song).c_str());
    cJSON_AddBoolToObject(music, "sleep", songs.song.starts_with(kSleepSoundPath));
    cJSON_AddNumberToObject(music, "index", songs.index);
    cJSON_AddNumberToObject(music, "count", songs.count);
    cJSON_AddBoolToObject(music, "shuffle", songs.shuffle);
    cJSON_AddStringToObject(music, "repeat", songs.repeat == Playlist::Repeat::kOne   ? "one"
                                             : songs.repeat == Playlist::Repeat::kAll ? "all" : "off");
    cJSON_AddNumberToObject(state, "stop_in_min", songs.stop_in_min);
    cJSON_AddNumberToObject(state, "rssi", WifiManager::GetInstance().GetRssi());
    cJSON_AddBoolToObject(state, "ringing", Application::alarm_ringing);

    CJsonStringUniquePtr json(cJSON_PrintUnformatted(root.get()));
    return json == nullptr ? "" : json.get();
}

// The fields of a command, or of the object inside it: {"night":{...}} and {...} are the same
static const cJSON* Inner(const cJSON* args, const char* name) {
    auto inner = cJSON_GetObjectItem(args, name);
    return cJSON_IsObject(inner) ? inner : args;
}

static Result Execute(const std::string& command, const cJSON* args) {
    auto number = [args](const char* name) {
        auto item = cJSON_GetObjectItem(args, name);
        return cJSON_IsNumber(item) ? item->valueint : 0;
    };
    if (command == "alarms.save") {
        return SaveAlarm(Inner(args, "alarm"));
    } else if (command == "alarms.delete") {
        return DeleteAlarm(number("id"));
    } else if (command == "reminders.save") {
        return SaveReminder(Inner(args, "reminder"));
    } else if (command == "reminders.delete") {
        return DeleteReminder(number("id"));
    } else if (command == "dates.save") {
        return SaveDate(Inner(args, "date"));
    } else if (command == "dates.delete") {
        return DeleteDate(number("id"));
    } else if (command == "memory.save") {
        auto text = cJSON_GetObjectItem(args, "text");
        return SaveMemory(number("id"), cJSON_IsString(text) ? text->valuestring : "");
    } else if (command == "memory.delete") {
        return DeleteMemory(number("id"));
    } else if (command == "memory.clear") {
        return ClearMemory();
    } else if (command == "night.set") {
        return ChangeDoc([args](BoardDoc& doc) { return ReadNight(Inner(args, "night"), doc.night); }, "Salvato.");
    } else if (command == "settings.set") {
        return ChangeDoc([args](BoardDoc& doc) { return ReadSettings(Inner(args, "settings"), doc.settings); },
                         "Salvato.");
    } else if (command == "doc.restore") {
        return ChangeDoc([args](BoardDoc& doc) {
            doc = {};
            return ReadDoc(Inner(args, "doc"), doc);
        }, "Copia ripristinata.");
    } else if (command == "volume.set") {
        auto volume = cJSON_GetObjectItem(args, "volume");
        if (!cJSON_IsNumber(volume)) {
            return {false, "Volume non valido."};
        }
        auto codec = Board::GetInstance().GetAudioCodec();
        if (volume->valueint >= codec->output_volume()) {
            AirPlay::Unmute();
        }
        codec->SetOutputVolume(std::clamp(volume->valueint, 0, 100));
        return {true, ""};
    } else if (command.starts_with("music.")) {
        return MusicCommand(command.substr(strlen("music.")), args);
    } else if (command.starts_with("sleep.")) {
        return SleepCommand(command.substr(strlen("sleep.")), args);
    } else if (command == "audio.stop_in") {
        auto minutes = cJSON_GetObjectItem(args, "minutes");
        return StopAudioIn(cJSON_IsNumber(minutes) ? minutes->valueint : -1);
    } else if (command == "alarm.stop") {
        Application::GetInstance().StopAlarm();
        return {true, ""};
    } else if (command == "gift.prepare") {
        return PrepareGift(cJSON_IsTrue(cJSON_GetObjectItem(args, "wifi")));
    }
    return {false, "Questa scheda non conosce ancora questo comando."};
}

static void RunCommand(const cJSON* json) {
    auto id = cJSON_GetObjectItem(json, "id");
    auto name = cJSON_GetObjectItem(json, "cmd");
    CJsonStringUniquePtr text(cJSON_PrintUnformatted(json));
    if (!cJSON_IsNumber(id) || !cJSON_IsString(name) || text == nullptr) {
        ESP_LOGW(TAG, "Command not valid");
        return;
    }
    uint32_t crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(text.get()), strlen(text.get()));
    auto done = std::find_if(done_.begin(), done_.end(), [crc](const Done& done) { return done.crc == crc; });
    if (done == done_.end()) {
        auto result = Execute(name->valuestring, cJSON_GetObjectItem(json, "args"));
        // Never the arguments: they are the user's private data
        ESP_LOGI(TAG, "Command %d %s: %s", id->valueint, name->valuestring, result.ok ? "done" : "refused");
        CJsonUniquePtr answer(cJSON_CreateObject());
        cJSON_AddNumberToObject(answer.get(), "id", id->valuedouble);
        cJSON_AddBoolToObject(answer.get(), "ok", result.ok);
        cJSON_AddStringToObject(answer.get(), "msg", result.text.c_str());
        CJsonStringUniquePtr answer_text(cJSON_PrintUnformatted(answer.get()));
        done_.push_back({crc, answer_text == nullptr ? "{}" : answer_text.get()});
        if (done_.size() > 32) {
            done_.pop_front();
        }
        done = done_.end() - 1;
    }
    results_.push_back(done->result);  // again, if the server did not get it the first time
}

static void SyncTask(void*) {
    auto& app = Application::GetInstance();
    std::unique_ptr<Http> http;
    uint32_t sent_rev = 0;
    bool doc_due = true;
    int wait_seconds = 5;
    while (true) {
        auto state = app.GetDeviceState();
        // A new connection takes the saved TLS session away from the one of the conversation, which
        // is in a hurry
        if (state == kDeviceStateUnknown || state == kDeviceStateStarting || state == kDeviceStateActivating ||
            state == kDeviceStateWifiConfiguring || state == kDeviceStateAudioTesting ||
            state == kDeviceStateUpgrading || (http == nullptr && state == kDeviceStateConnecting)) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        std::string url = SyncUrl();
        uint32_t rev = DocRev();
        bool with_doc = doc_due || rev != sent_rev;
        if (http == nullptr) {
            http = Board::GetInstance().GetNetwork()->CreateHttp(0);
            http->SetKeepAlive(true);
            http->SetTimeout(kTimeoutMs);
        }
        http->SetHeader("Device-Id", SystemInfo::GetMacAddress());
        http->SetHeader("Content-Type", "application/json");
        if (auto key = BoardKeyFor(url); !key.empty()) {
            http->SetHeader("X-Nexus-Key", key);
        }
        http->SetContent(Request(with_doc, rev));
        int64_t start = esp_timer_get_time();
        int status = 0;
        std::string body;
        if (http->Open("POST", url)) {
            status = http->GetStatusCode().value_or(0);
            body = status == 0 ? "" : http->ReadAll();
        }
        CJsonUniquePtr root(status == 200 ? cJSON_Parse(body.c_str()) : nullptr);
        if (root == nullptr) {
            ESP_LOGW(TAG, "No answer (status %d), again in %d s", status, wait_seconds);
            if (status == 0) {
                http.reset();
            }
            vTaskDelay(pdMS_TO_TICKS(wait_seconds * 1000));
            wait_seconds = std::min(wait_seconds * 2, 60);
            continue;
        }
        wait_seconds = 5;
        answers_++;
        results_.clear();
        GiftConfirmed();
        if (with_doc) {
            sent_rev = rev;
        }
        doc_due = cJSON_IsTrue(cJSON_GetObjectItem(root.get(), "need_doc"));
        app.SetCharacterColors(root.get());
        const cJSON* command;
        cJSON_ArrayForEach (command, cJSON_GetObjectItem(root.get(), "commands")) {
            RunCommand(command);
        }
        // Whatever the server does, not a request after the other without a pause
        if (results_.empty() && (!doc_due || with_doc) && esp_timer_get_time() - start < 1000000) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
}

void StartBoardSync() {
    xTaskCreate(SyncTask, "board_sync", 4096 * 2, nullptr, 1, nullptr);
}
