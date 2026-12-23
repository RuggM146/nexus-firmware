#ifndef _CIRCULAR_STRIP_H_
#define _CIRCULAR_STRIP_H_

#include "led.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/gpio.h>
#include <led_strip.h>
#include <esp_timer.h>
#include <atomic>
#include <mutex>
#include <vector>

#define DEFAULT_BRIGHTNESS 32
#define LOW_BRIGHTNESS 4

struct StripColor {
    uint8_t red = 0, green = 0, blue = 0;
};

class CircularStrip : public Led {
public:
    CircularStrip(gpio_num_t gpio, uint16_t max_leds);
    virtual ~CircularStrip();

    void OnStateChanged() override;
    void BlinkError() override;
    void OnActivated() override;
    void SetColors(int color, int speak_color) override;
    void SetBrightness(uint8_t default_brightness, uint8_t low_brightness);
    // Percent of every colour shown from now on, 0 = dark: for the night
    void SetIntensity(int percent);
    // The light before an alarm: over the lights of the idle state and of the music, and at full strength
    // also in the night. Black = none
    void SetDawn(StripColor color);
    void SetAllColor(StripColor color);
    void SetSingleColor(uint8_t index, StripColor color);
    void SetMultiColors(const std::vector<StripColor>& colors);
    void Blink(StripColor color, int interval_ms);
    void Breathe(StripColor low, StripColor high, int interval_ms);
    void Scroll(StripColor low, StripColor high, int length, int interval_ms);

private:
    std::mutex mutex_;
    TaskHandle_t blink_task_ = nullptr;
    led_strip_handle_t led_strip_ = nullptr;
    int max_leds_ = 0;
    std::vector<StripColor> colors_;
    int blink_counter_ = 0;
    int blink_interval_ms_ = 0;
    esp_timer_handle_t strip_timer_ = nullptr;
    std::function<void()> strip_callback_ = nullptr;

    uint8_t default_brightness_ = DEFAULT_BRIGHTNESS;
    uint8_t low_brightness_ = LOW_BRIGHTNESS;

    // Per-effect state — reset at the start of each effect call so that
    // re-triggering an effect always starts clean.
    bool       blink_on_        = true;
    bool       breathe_up_      = true;
    StripColor breathe_color_   = {};
    int        scroll_offset_   = 0;

    std::atomic<int> intensity_ = 100;
    std::atomic<int> dawn_ = 0;              // 0xRRGGBB
    std::atomic<int> color_, speak_color_;  // 0xRRGGBB
    std::atomic<int64_t> activated_until_ = 0;
    int breathe_step_ = 0;
    int loudest_ = 0;        // of the music in the last seconds
    int music_percent_ = 0;
    int hue_ = 0, hue_turn_ = 1;  // of the rainbow: where it is, and which way it turns

    // Every pixel passes here
    void SetPixel(int index, StripColor color);
    void StartStripTask(int interval_ms, std::function<void()> cb);
    void Rainbow(StripColor low, StripColor high, int interval_ms);
    void FadeOut(int interval_ms);
    void ShowColors();
    bool DawnIsSeen() const;
    void Listen();
    void Think();
    void Speak();
};

#endif // _CIRCULAR_STRIP_H_
