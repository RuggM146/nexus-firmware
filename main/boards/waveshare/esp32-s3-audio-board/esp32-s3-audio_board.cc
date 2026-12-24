#include "wifi_board.h"
#include "codecs/box_audio_codec.h"
#include "display/display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "sd_card.h"
#include "airplay/airplay.h"
#include "alarms.h"
#include "board_doc.h"
#include "board_sync.h"
#include "gift.h"
#include "night.h"
#include "reminders.h"
#include "sleep_sounds.h"
#include "rtc_clock.h"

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
        if (delta > 0) {
            AirPlay::Unmute();
        }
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
        // The beep plays at the new volume, so the user hears the level. Not behind a queue of voice: with
        // its 9 packets it must stay under MAX_DECODE_PACKETS_IN_QUEUE, or the keys would wait for room.
        // Nor over music, which tells the level by itself: the beep would cut it, and a phone does not wait
        if (Application::GetInstance().GetDeviceState() != kDeviceStateNotifying &&
            Application::GetInstance().GetAudioService().QueuedVoiceMs() < 600) {
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
        }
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
                        } else if (Application::GetInstance().InConversation() || !PutOutDawn()) {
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

    // Ready for the box: dark and silent until it is switched off and on again, no key wakes it
    void SleepInTheBox() {
        static_cast<CircularStrip*>(GetLed())->SetAllColor({0, 0, 0});
        esp_io_expander_set_level(io_expander, IO_EXPANDER_PIN_NUM_8, 0);  // speaker amplifier
        esp_deep_sleep_start();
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

public:
    CustomBoard() :
        boot_button_(BOOT_BUTTON_GPIO, false, 5000) {
        // Asleep on a flat battery: stay so until the charger is back
        if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER &&
            ReadSupplyPin(GPIO_PULLUP_PULLDOWN) < kHalfBack) {
            SleepUntilCharged();
        }
        InitializeI2c();
        StartRtc(i2c_bus_);
        InitializeTca9555();
        ApplySdSettings();  // before the Wi-Fi starts and the codec reads its volume
        LoadDoc();
        if (EraseForGift()) {
            SleepInTheBox();
        }
        InitializeButtons();
        InitializeExpanderButtons();  // last: the callbacks use the display and codec
        InitializeServerKeepAwake();
        StartAlarms();
        AddReminderTools();
        AddMemoryTools();
        AddNightTool();
        StartBoardSync();
        InitializeBatteryGuard();
        AddSdMusicTools();
        AddSleepTool();
        StartGift();
    }

    // The version check tells the server how many songs the memory card holds (-1: no card)
    virtual std::string GetBoardJson() override {
        std::string json = WifiBoard::GetBoardJson();
        json.pop_back();
        return json + ",\"sd_songs\":" + std::to_string(CountSdSongs()) + "}";
    }

    virtual void SetClock(const timeval& time, int offset) override { ::SetClock(time, offset); }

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
