#include "wifi_board.h"
#include "codecs/box_audio_codec.h"
#include "display/display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "sd_card.h"

#include <esp_log.h>
#include <algorithm>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>
#include "mcp_server.h"
#include "settings.h"
#include "assets/lang_config.h"
#include "i2c_device.h"
#include <driver/i2c_master.h>
#include <esp_timer.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_sleep.h>
#include <esp_wifi.h>
#include "esp_io_expander_tca95xx_16bit.h"
#include "led/circular_strip.h"

#define TAG "waveshare_s3_audio_board"

// Nexus has neither the screen nor the camera this board can carry: they are left out, so the
// assistant is not told that it has them
class CustomBoard : public WifiBoard {
private:
    Button boot_button_;
    bool wifi_setup_asked_ = false;  // BOOT held long enough, not yet released
    i2c_master_bus_handle_t i2c_bus_;
    esp_io_expander_handle_t io_expander = NULL;
    static constexpr int kLedCount = 7;  // WS2812B ring on this board

    // Alarms and timers live on the board, so they ring even while the server sleeps, and are
    // saved in NVS. Times are on the board clock, which the version check sets to local time.
    static constexpr int kMaxAlarms = 10;
    std::mutex alarms_mutex_;
    std::vector<int64_t> alarms_;  // sorted

    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = I2C_SDA_IO,
            .scl_io_num = I2C_SCL_IO,
            .clk_source = I2C_CLK_SRC_DEFAULT,
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }
    
    void InitializeTca9555(void)
    {
        esp_err_t ret = esp_io_expander_new_i2c_tca95xx_16bit(i2c_bus_, I2C_ADDRESS, &io_expander);  
        if(ret != ESP_OK)
            ESP_LOGE(TAG, "TCA9554 create returned error");                                                                                  // 打印引脚状态

        ret = esp_io_expander_set_dir(io_expander, IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1 | IO_EXPANDER_PIN_NUM_8|IO_EXPANDER_PIN_NUM_5|IO_EXPANDER_PIN_NUM_6, IO_EXPANDER_OUTPUT);                 // 设置引脚 EXIO0 和 EXIO1 模式为输出
        ESP_ERROR_CHECK(ret);
        ret = esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1, 1);                                // 复位 LCD 与 TouchPad
        ESP_ERROR_CHECK(ret);
        vTaskDelay(pdMS_TO_TICKS(10));
        ret = esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1, 0);                                // 复位 LCD 与 TouchPad
        ESP_ERROR_CHECK(ret);
        vTaskDelay(pdMS_TO_TICKS(10));
        ret = esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_0 | IO_EXPANDER_PIN_NUM_1, 1);                                // 复位 LCD 与 TouchPad
        ESP_ERROR_CHECK(ret);
        ret = esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_8, 1);                                                         // 启用喇叭功放
        ret = esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_5, false);                                                     // 复位摄像头
        vTaskDelay(pdMS_TO_TICKS(5));
        ret = esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_6, true); 
        vTaskDelay(pdMS_TO_TICKS(5));
        ESP_ERROR_CHECK(ret);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            Application::GetInstance().ToggleMicrophone();
        });
        // Held for 5 s, from any state: the Wi-Fi set-up, or out of it. It starts when the key is
        // let go: still held after the restart, it would count again.
        boot_button_.OnLongPress([this]() {
            if (Application::GetInstance().GetDeviceState() == kDeviceStateUpgrading) {
                return;
            }
            wifi_setup_asked_ = true;
            static_cast<CircularStrip*>(GetLed())->Blink({4, 4, 32}, 100);
        });
        boot_button_.OnPressUp([this]() {
            if (wifi_setup_asked_) {
                wifi_setup_asked_ = false;
                RestartIntoWifiSetup();
            }
        });
    }

    void ChangeVolume(int delta) {
        auto codec = GetAudioCodec();
        int volume = std::clamp(codec->output_volume() + delta, 0, 100);
        codec->SetOutputVolume(volume);
        if (auto display = GetDisplay()) {
            display->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        }
        // Volume bar on the ring: one LED per ~14%, any volume above 0 lights at least one
        int lit = (volume * kLedCount + 99) / 100;
        std::vector<StripColor> colors(kLedCount);
        for (int i = 0; i < lit; i++) {
            colors[i] = {0, 24, 8};
        }
        static_cast<CircularStrip*>(GetLed())->SetMultiColors(colors);
        // The beep plays at the new volume, so the user hears the level
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
    }

    // K1 (EXIO9) volume up, K2 (EXIO10) start/stop chat, K3 (EXIO11) volume down.
    // They sit on the TCA9555 (active low, no interrupt line), so they are polled.
    void InitializeExpanderButtons() {
        xTaskCreate([](void* arg) {
            auto* board = static_cast<CustomBoard*>(arg);
            const uint32_t mask = IO_EXPANDER_PIN_NUM_9 | IO_EXPANDER_PIN_NUM_10 | IO_EXPANDER_PIN_NUM_11;
            uint32_t last = mask;
            TickType_t led_restore_at = 0;  // 0 = volume bar not shown
            // The state at boot counts as "released", so a line already low does not fire a click
            esp_io_expander_get_level(board->io_expander, mask, &last);
            ESP_LOGI(TAG, "EXIO buttons at boot: K1=%d K2=%d K3=%d", !!(last & IO_EXPANDER_PIN_NUM_9),
                     !!(last & IO_EXPANDER_PIN_NUM_10), !!(last & IO_EXPANDER_PIN_NUM_11));
            while (true) {
                uint32_t levels = mask;
                if (esp_io_expander_get_level(board->io_expander, mask, &levels) == ESP_OK) {
                    uint32_t pressed = last & ~levels & mask;  // high -> low edges
                    if (pressed & (IO_EXPANDER_PIN_NUM_9 | IO_EXPANDER_PIN_NUM_11)) {
                        board->ChangeVolume((pressed & IO_EXPANDER_PIN_NUM_9) ? 10 : -10);
                        led_restore_at = xTaskGetTickCount() + pdMS_TO_TICKS(1500);
                    }
                    if (pressed & IO_EXPANDER_PIN_NUM_10) {
                        if (Application::alarm_ringing) {
                            Application::GetInstance().StopAlarm();
                        } else {
                            Application::GetInstance().ToggleChatState();
                        }
                    }
                    last = levels;
                }
                if (led_restore_at != 0 && (int32_t)(xTaskGetTickCount() - led_restore_at) >= 0) {
                    led_restore_at = 0;
                    board->GetLed()->OnStateChanged();  // back to the normal state colours
                }
                vTaskDelay(pdMS_TO_TICKS(30));
            }
        }, "exio_buttons", 4096, this, 5, nullptr);
    }

    // Render Free spins the server down after 15 min without inbound requests, and its
    // ~1 min cold start outlasts our 10 s hello timeout: while idle, check in every 10 min.
    // The check also brings firmware updates and the console's wake word and Wi-Fi settings.
    void InitializeServerKeepAwake() {
        xTaskCreate([](void*) {
            while (true) {
                vTaskDelay(pdMS_TO_TICKS(10 * 60 * 1000));
                Application::GetInstance().CheckServerWhileIdle();
            }
        }, "server_check", 4096 * 2, nullptr, 1, nullptr);
    }

    // The chip cannot measure the battery: its pin (GPIO1) goes to the camera Nexus does not have.
    // But when the battery is nearly flat the regulator can no longer make 3.3 V, and the chip's own
    // supply follows the battery down. The ADC has a reference of its own, so GPIO1 shows it: with
    // the pull-up alone it sits at the supply (the ADC tops out at 3.1 V), with both pulls at a bit
    // less than half of it, which also shows the first drop.
    // shortcut: sees only the last few percent, move R53 to its other pads to read the real charge.
    static constexpr int kHalfLow = 1395;     // about 3.2 V; this board reads 1440 at 3.3 V
    static constexpr int kHalfBack = 1415;    // the charger is back
    static constexpr int kSupplyEmpty = 3050;  // under 3 V the battery is damaged

    static int ReadSupplyPin(gpio_pull_mode_t pulls) {
        static adc_oneshot_unit_handle_t adc = nullptr;
        static adc_cali_handle_t cali = nullptr;
        if (adc == nullptr) {
            adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
            ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit, &adc));
            adc_oneshot_chan_cfg_t channel = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
            ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, ADC_CHANNEL_0, &channel));
            adc_cali_curve_fitting_config_t scheme = {.unit_id = ADC_UNIT_1, .chan = ADC_CHANNEL_0,
                .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
            ESP_ERROR_CHECK(adc_cali_create_scheme_curve_fitting(&scheme, &cali));
        }
        gpio_set_pull_mode(GPIO_NUM_1, pulls);
        vTaskDelay(pdMS_TO_TICKS(20));
        int sum = 0, count = 0, raw, millivolts = 0;
        for (int i = 0; i < 256; i++) {
            if (adc_oneshot_read(adc, ADC_CHANNEL_0, &raw) == ESP_OK) {
                sum += raw;
                count++;
            }
        }
        if (count == 0 || adc_cali_raw_to_voltage(cali, sum / count, &millivolts) != ESP_OK) {
            return 9999;  // unknown: never a reason to sleep
        }
        return millivolts;
    }

    static void SleepUntilCharged() {
        esp_sleep_enable_timer_wakeup(5 * 60 * 1000000LL);  // no pin tells that the charger is back
        esp_deep_sleep_start();
    }

    // Asleep the board still draws a little: only its ON/OFF switch cuts the battery off
    void SwitchOff() {
        auto& app = Application::GetInstance();
        app.alarm_ringing = false;
        app.MakeRoomForAlarm();
        vTaskDelay(pdMS_TO_TICKS(200));  // the change of state repaints the LEDs and empties the sounds
        auto led = static_cast<CircularStrip*>(GetLed());
        led->Blink({64, 0, 0}, 300);
        app.PlaySound(Lang::Sounds::OGG_BATTERY_EMPTY);
        vTaskDelay(pdMS_TO_TICKS(3000));  // PlaySound returns about 2 s before the end
        if (ReadSupplyPin(GPIO_PULLUP_PULLDOWN) >= kHalfBack) {  // put on charge meanwhile
            led->OnStateChanged();
            return;
        }
        ESP_LOGW(TAG, "Battery empty: going to sleep");
        led->SetAllColor({0, 0, 0});
        esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_8, 0);  // speaker amplifier
        GetAudioCodec()->EnableInput(false);
        GetAudioCodec()->EnableOutput(false);
        esp_wifi_stop();
        vTaskDelay(pdMS_TO_TICKS(100));
        SleepUntilCharged();
    }

    void InitializeBatteryGuard() {
        xTaskCreate([](void* arg) {
            auto* board = static_cast<CustomBoard*>(arg);
            auto& app = Application::GetInstance();
            int low = 0, empty = 0;  // readings in a row: one dip under a loud word does not count
            int64_t say_after = 0;
            while (true) {
                vTaskDelay(pdMS_TO_TICKS(10000));
                low = ReadSupplyPin(GPIO_PULLUP_PULLDOWN) < kHalfLow ? low + 1 : 0;
                empty = ReadSupplyPin(GPIO_PULLUP_ONLY) < kSupplyEmpty ? empty + 1 : 0;
                if (app.GetDeviceState() == kDeviceStateUpgrading) {
                    continue;
                }
                if (empty >= 3) {
                    board->SwitchOff();
                    empty = 0;
                } else if (low >= 3 && esp_timer_get_time() >= say_after && !app.alarm_ringing &&
                           app.GetDeviceState() == kDeviceStateIdle) {
                    ESP_LOGW(TAG, "Battery low");
                    say_after = esp_timer_get_time() + 10 * 60 * 1000000LL;
                    auto led = static_cast<CircularStrip*>(board->GetLed());
                    led->Blink({64, 0, 0}, 300);
                    app.PlaySound(Lang::Sounds::OGG_BATTERY_LOW);
                    vTaskDelay(pdMS_TO_TICKS(3000));
                    led->OnStateChanged();
                }
            }
        }, "battery", 4096, this, 2, nullptr);
    }

    static std::string FormatTime(int64_t when) {
        time_t t = when;
        struct tm tm;
        gmtime_r(&t, &tm);  // the board clock already holds local time
        char text[32];
        strftime(text, sizeof(text), "%d/%m alle %H:%M:%S", &tm);
        return text;
    }

    void SaveAlarms() {  // with alarms_mutex_ held
        std::string list;
        for (auto when : alarms_) {
            list += std::to_string(when) + ",";
        }
        Settings("alarms", true).SetString("list", list);
    }

    ReturnValue AddAlarm(int64_t when) {
        std::lock_guard<std::mutex> lock(alarms_mutex_);
        if (alarms_.size() >= kMaxAlarms) {
            return std::string("Ci sono già 10 sveglie e timer: cancellane prima qualcuno.");
        }
        alarms_.insert(std::upper_bound(alarms_.begin(), alarms_.end(), when), when);
        SaveAlarms();
        return "Fatto: suonerà il " + FormatTime(when);
    }

    static bool ClockIsSet() {
        return time(nullptr) > 1700000000;  // the version check sets it a few seconds after boot
    }

    void Ring() {
        auto& app = Application::GetInstance();
        for (int i = 0; i < 50 && app.GetDeviceState() == kDeviceStateSpeaking; i++) {
            vTaskDelay(pdMS_TO_TICKS(200));  // an answer may end, a radio would not
        }
        app.alarm_ringing = true;
        app.MakeRoomForAlarm();
        vTaskDelay(pdMS_TO_TICKS(100));  // the change of state repaints the LEDs and empties the sounds
        auto led = static_cast<CircularStrip*>(GetLed());
        led->Blink({255, 80, 0}, 300);
        // Loud whatever the volume of the voice, which stays the saved one if the power goes
        auto codec = GetAudioCodec();
        int volume = codec->output_volume();
        codec->SetOutputVolume(100);
        Settings("audio", true).SetInt("output_volume", volume);
        // So loud, the alarm overloaded the microphone and "Nexus" was not heard over it
        codec->SetInputGain(AUDIO_INPUT_GAIN - 18);
        bool was_idle = false;
        for (int i = 0; i < 600 && app.alarm_ringing; i++) {  // a minute, or until K2 or the wake word
            bool idle = app.GetDeviceState() == kDeviceStateIdle;
            if (was_idle && !idle) {
                break;
            }
            was_idle = idle;
            if (i % 20 == 0) {
                app.PlaySound(Lang::Sounds::OGG_ALARM);
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        app.alarm_ringing = false;
        codec->SetInputGain(AUDIO_INPUT_GAIN);
        codec->SetOutputVolume(volume);
        led->OnStateChanged();
    }

    void InitializeAlarms() {
        std::string list = Settings("alarms", false).GetString("list");
        for (size_t start = 0, end; (end = list.find(',', start)) != std::string::npos; start = end + 1) {
            alarms_.push_back(strtoll(list.c_str() + start, nullptr, 10));
        }
        xTaskCreate([](void* arg) {
            auto* board = static_cast<CustomBoard*>(arg);
            while (true) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (!ClockIsSet() || Application::GetInstance().GetDeviceState() == kDeviceStateUpgrading) {
                    continue;  // after an update the board restarts, and rings then
                }
                int64_t now = time(nullptr);
                bool ring = false;
                {
                    std::lock_guard<std::mutex> lock(board->alarms_mutex_);
                    bool changed = false;
                    while (!board->alarms_.empty() && board->alarms_.front() <= now) {
                        // One missed while the board was off rings only if it is just a little late
                        ring |= now - board->alarms_.front() < 5 * 60;
                        board->alarms_.erase(board->alarms_.begin());
                        changed = true;
                    }
                    if (changed) {
                        board->SaveAlarms();
                    }
                }
                if (ring) {
                    board->Ring();
                }
            }
        }, "alarms", 4096, this, 3, nullptr);

        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.alarm.set_timer",
            "Start a countdown timer, e.g. \"timer di 10 minuti\". The board rings when it ends, "
            "even without the server. Tell the user when it will ring.",
            PropertyList({Property("seconds", kPropertyTypeInteger, 1, 86400)}),
            [this](const PropertyList& properties) -> ReturnValue {
                if (!ClockIsSet()) {
                    return std::string("L'orologio della scheda non è ancora pronto: riprova tra poco.");
                }
                return AddAlarm(time(nullptr) + properties["seconds"].value<int>());
            });
        mcp.AddTool("self.alarm.set_alarm",
            "Set an alarm clock at the next occurrence of a local time, e.g. \"svegliami alle 7\". "
            "The board rings even without the server.",
            PropertyList({Property("hour", kPropertyTypeInteger, 0, 23),
                          Property("minute", kPropertyTypeInteger, 0, 0, 59)}),
            [this](const PropertyList& properties) -> ReturnValue {
                if (!ClockIsSet()) {
                    return std::string("L'orologio della scheda non è ancora pronto: riprova tra poco.");
                }
                time_t now = time(nullptr);
                struct tm tm;
                gmtime_r(&now, &tm);
                int64_t midnight = now - (tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec);
                int64_t when = midnight + properties["hour"].value<int>() * 3600 +
                               properties["minute"].value<int>() * 60;
                return AddAlarm(when > now ? when : when + 24 * 3600);
            });
        mcp.AddTool("self.alarm.list", "List the alarms and timers that are set.", PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                std::lock_guard<std::mutex> lock(alarms_mutex_);
                if (alarms_.empty()) {
                    return std::string("Nessuna sveglia o timer.");
                }
                std::string list;
                for (auto when : alarms_) {
                    list += FormatTime(when) + "; ";
                }
                return list;
            });
        mcp.AddTool("self.alarm.cancel_all", "Cancel every alarm and timer.", PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                std::lock_guard<std::mutex> lock(alarms_mutex_);
                alarms_.clear();
                SaveAlarms();
                return std::string("Sveglie e timer cancellati.");
            });
    }

public:
    CustomBoard() :
        boot_button_(BOOT_BUTTON_GPIO, false, 5000) {
        // Asleep on a flat battery: stay so until the charger is back
        if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER &&
            ReadSupplyPin(GPIO_PULLUP_PULLDOWN) < kHalfBack) {
            SleepUntilCharged();
        }
        InitializeI2c();
        InitializeTca9555();
        ApplySdSettings();  // before the Wi-Fi starts and the codec reads its volume
        InitializeButtons();
        InitializeExpanderButtons();  // last: the callbacks use the display and codec
        InitializeServerKeepAwake();
        InitializeAlarms();
        InitializeBatteryGuard();
        AddSdMusicTools();
    }

    // The version check tells the server how many songs the memory card holds (-1: no card)
    virtual std::string GetBoardJson() override {
        std::string json = WifiBoard::GetBoardJson();
        json.pop_back();
        return json + ",\"sd_songs\":" + std::to_string(CountSdSongs()) + "}";
    }

    virtual Led* GetLed() override {
        static CircularStrip led(BUILTIN_LED_GPIO, kLedCount);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
        static BoxAudioCodec audio_codec(i2c_bus_, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR, AUDIO_CODEC_ES7210_ADDR, AUDIO_INPUT_REFERENCE, AUDIO_INPUT_GAIN);
            return &audio_codec;
    }

};

DECLARE_BOARD(CustomBoard);
