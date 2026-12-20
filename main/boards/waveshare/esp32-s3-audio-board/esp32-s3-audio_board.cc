#include "wifi_board.h"
#include "codecs/box_audio_codec.h"
#include "display/lcd_display.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"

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
#include <driver/ledc.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_st77916.h>
#include <esp_timer.h>
#include "esp_io_expander_tca95xx_16bit.h"
#include "esp_video.h"
#include "led/circular_strip.h"
#include "esp_lcd_jd9853.h"

#define TAG "waveshare_s3_audio_board"

#define LCD_OPCODE_WRITE_CMD        (0x02ULL)
#define LCD_OPCODE_READ_CMD         (0x0BULL)
#define LCD_OPCODE_WRITE_COLOR      (0x32ULL)

class CustomBoard : public WifiBoard {
private:
    Button boot_button_;
    i2c_master_bus_handle_t i2c_bus_;
    esp_io_expander_handle_t io_expander = NULL;
    static constexpr int kLedCount = 7;  // WS2812B ring on this board
    LcdDisplay* display_;
    EspVideo* camera_;

    // Alarms and timers live on the board, so they ring even while the server sleeps, and are
    // saved in NVS. Times are on the board clock, which the version check sets to local time.
    static constexpr int kMaxAlarms = 10;
    std::mutex alarms_mutex_;
    std::vector<int64_t> alarms_;  // sorted
    volatile bool ringing_ = false;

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

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = DISPLAY_MOSI_PIN;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = DISPLAY_SCLK_PIN;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeSt7789Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;
        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = 0;
        io_config.pclk_hz = DISPLAY_SPI_SCLK_HZ;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片ST7789
        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, DISPLAY_INVERT_COLOR));

        display_ = new SpiLcdDisplay(panel_io, panel,
                                     DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeJd9853Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;
        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = DISPLAY_CS_PIN;
        io_config.dc_gpio_num = DISPLAY_DC_PIN;
        io_config.spi_mode = 0;
        io_config.pclk_hz = DISPLAY_SPI_SCLK_HZ;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片JD9853
        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        //ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));
        ESP_ERROR_CHECK(esp_lcd_new_panel_jd9853(panel_io, &panel_config, &panel));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, true));
        ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel, 0, 34));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel, true, false));
        ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel, true));
        display_ = new SpiLcdDisplay(panel_io, panel,
                                     DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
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
                        if (board->ringing_) {
                            board->ringing_ = false;  // K2 silences an alarm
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

    void InitializeCamera() {
        static esp_cam_ctlr_dvp_pin_config_t dvp_pin_config = {
            .data_width = CAM_CTLR_DATA_WIDTH_8,
            .data_io = {
                [0] = CAMERA_PIN_D0,
                [1] = CAMERA_PIN_D1,
                [2] = CAMERA_PIN_D2,
                [3] = CAMERA_PIN_D3,
                [4] = CAMERA_PIN_D4,
                [5] = CAMERA_PIN_D5,
                [6] = CAMERA_PIN_D6,
                [7] = CAMERA_PIN_D7,
            },
            .vsync_io = CAMERA_PIN_VSYNC,
            .de_io = CAMERA_PIN_HREF,
            .pclk_io = CAMERA_PIN_PCLK,
            .xclk_io = CAMERA_PIN_XCLK,
        };

        esp_video_init_sccb_config_t sccb_config = {
            .init_sccb = false,  // 不初始化新的 SCCB，使用现有的 I2C 总线
            .i2c_handle = i2c_bus_,  // 使用现有的 I2C 总线句柄
            .freq = 100000,  // 100kHz
        };

        esp_video_init_dvp_config_t dvp_config = {
            .sccb_config = sccb_config,
            .reset_pin = CAMERA_PIN_RESET,
            .pwdn_pin = CAMERA_PIN_PWDN,
            .dvp_pin = dvp_pin_config,
            .xclk_freq = 12000000,
        };

        esp_video_init_config_t video_config = {
            .dvp = &dvp_config,
        };

        camera_ = new EspVideo(video_config);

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
        auto led = static_cast<CircularStrip*>(GetLed());
        led->Blink({255, 80, 0}, 300);
        ringing_ = true;
        for (int i = 0; i < 50 && ringing_; i++) {  // about a minute, or until K2
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(1200));
        }
        ringing_ = false;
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
                if (!ClockIsSet()) {
                    continue;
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
        boot_button_(BOOT_BUTTON_GPIO) {
        InitializeI2c();
        InitializeTca9555();
        InitializeSpi();
        InitializeButtons();
        #ifdef LCD_TYPE_JD9853_SERIAL
        InitializeJd9853Display(); 
        #else
        InitializeSt7789Display(); 
        #endif
        InitializeCamera();
        GetBacklight()->RestoreBrightness();
        InitializeExpanderButtons();  // last: the callbacks use the display and codec
        InitializeServerKeepAwake();
        InitializeAlarms();
    }

    virtual Led* GetLed() override {
        static CircularStrip led(BUILTIN_LED_GPIO, kLedCount);
        return &led;
    }

    virtual AudioCodec* GetAudioCodec() override {
        static BoxAudioCodec audio_codec(i2c_bus_, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR, AUDIO_CODEC_ES7210_ADDR, AUDIO_INPUT_REFERENCE);
            return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
    
    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, BACKLIGHT_INVERT);
        return &backlight;
    }

    virtual Camera* GetCamera() override {
        return camera_;
    }
};

DECLARE_BOARD(CustomBoard);
