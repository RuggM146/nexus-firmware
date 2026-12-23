#include "gift.h"

#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <ssid_manager.h>
#include <wifi_manager.h>

#include "alarm_rules.h"
#include "application.h"
#include "assets/lang_config.h"
#include "cjson_utils.h"
#include "ota.h"
#include "sd_card.h"
#include "settings.h"

#define TAG "Gift"

enum { kNone, kFirstStarts, kErase, kEraseWithWifi };
static constexpr int kVolume = 60;

static int State() { return Settings("nexus").GetInt("gift"); }
static void SetState(int state) { Settings("nexus", true).SetInt("gift", state); }

static int asked_ = kNone;  // only the task of the synchronisation uses it

Result PrepareGift(bool wifi) {
    asked_ = wifi ? kEraseWithWifi : kErase;
    return {true, "Nexus cancella tutto e si spegne: quando le luci sono spente puoi metterlo nella scatola."};
}

void GiftConfirmed() {
    if (asked_ == kNone) {
        return;
    }
    ESP_LOGW(TAG, "Preparing the present: restart to erase");
    SetState(asked_);
    Ota::MarkCurrentVersionValid();  // or, on the first day of an update, the old version would come back
    esp_restart();
}

bool EraseForGift() {
    const int state = State();
    if (state != kErase && state != kEraseWithWifi) {
        return false;
    }
    ESP_LOGW(TAG, "Erasing the owner's data%s", state == kEraseWithWifi ? " and networks" : "");
    if (!EraseDoc()) {
        ESP_LOGE(TAG, "Not erased: again at the next start");
        return false;  // lights and voice as always: who prepares it sees that it is not ready
    }
    EraseSdBackup();
    Settings("alarms", true).EraseAll();
    {
        Settings audio("audio", true);
        audio.SetInt("output_volume", kVolume);
        audio.SetInt("day_volume", -1);
        audio.SetInt("mic_off", 0);
    }
    if (state == kEraseWithWifi) {
        SsidManager::GetInstance().Clear();
    }
    Settings("nexus", true).SetInt("gift_starts", 0);
    SetState(kFirstStarts);
    ESP_LOGW(TAG, "Ready for the box");
    // After a power cut in the middle it has been switched on again already: the welcome can begin
    return esp_reset_reason() == ESP_RST_SW;
}

void EndGift() {
    if (State() == kFirstStarts) {
        SetState(kNone);
    }
}

static void GiftTask(void*) {
    auto& app = Application::GetInstance();
    int welcomes = 0;
    int64_t last = 0;
    while (State() == kFirstStarts) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        const bool set_up = WifiManager::GetInstance().IsConfigMode() &&
                            app.GetDeviceState() == kDeviceStateWifiConfiguring;
        const bool ready = app.GetDeviceState() == kDeviceStateIdle && WifiManager::GetInstance().IsConnected() &&
                           app.GetAudioService().IsPlaybackIdle();
        const int seconds = (esp_timer_get_time() - last) / 1000000;
        const auto step = NextGiftStep(set_up, ready, welcomes, seconds);
        if (step == GiftStep::kWelcome) {
            ESP_LOGI(TAG, "Welcome %d", ++welcomes);
            last = esp_timer_get_time();
            app.PlaySound(Lang::Sounds::OGG_GIFT_HELLO);
        } else if (step == GiftStep::kAskName && app.GetAudioService().IsMicrophoneOff()) {
            app.ToggleMicrophone();  // BOOT touched during the set-up, where nothing shows it
            vTaskDelay(pdMS_TO_TICKS(2000));
        } else if (step == GiftStep::kAskName) {
            CJsonUniquePtr event(cJSON_CreateObject());
            cJSON_AddStringToObject(event.get(), "event", "first_start");
            if (app.Ask(Lang::Sounds::OGG_GIFT_NAME, event.get()) != Application::AskResult::kAsked) {
                vTaskDelay(pdMS_TO_TICKS(30000));
                continue;
            }
            const int starts = Settings("nexus").GetInt("gift_starts") + 1;
            ESP_LOGI(TAG, "Asked for the name, time %d", starts);
            Settings("nexus", true).SetInt("gift_starts", starts);
            if (GiftIsOver(starts, false)) {
                EndGift();
            }
            break;  // once for each start
        }
    }
    vTaskDelete(nullptr);
}

void StartGift() {
    if (State() != kFirstStarts) {
        return;
    }
    if (GiftIsOver(Settings("nexus").GetInt("gift_starts"), !GetDoc().memory.empty())) {
        EndGift();
        return;
    }
    xTaskCreate(GiftTask, "gift", 4096, nullptr, 2, nullptr);
}
