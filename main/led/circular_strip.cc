#include "circular_strip.h"
#include "application.h"
#include "settings.h"
#include <esp_log.h>
#include <esp_random.h>
#include <algorithm>

#define TAG "CircularStrip"

#define BLINK_INFINITE -1

static constexpr int64_t kActivationUs = 400000;

// A colour of the character as the ring shows it: at full strength it would dazzle on a desk
static StripColor Shade(int rgb, int percent) {
    auto part = [=](int shift) { return static_cast<uint8_t>((rgb >> shift & 255) * percent / 400); };
    return {part(16), part(8), part(0)};
}

// The same colour, a quarter of the way to white
static int Lighter(int rgb) { return rgb - (rgb >> 2 & 0x3F3F3F) + 0x3F3F3F; }

// A colour of the rainbow: red at 0 degrees, green at 120, blue at 240, red again at 360
static int Hue(int degrees) {
    auto part = [=](int peak) {
        const int distance = std::abs((degrees + 540 - peak) % 360 - 180);
        return std::clamp(510 - distance * 255 / 60, 0, 255);
    };
    return part(0) << 16 | part(120) << 8 | part(240);
}

CircularStrip::CircularStrip(gpio_num_t gpio, uint16_t max_leds) : max_leds_(max_leds) {
    // If the gpio is not connected, you should use NoLed class
    assert(gpio != GPIO_NUM_NC);

    colors_.resize(max_leds_);
    Settings settings("nexus", false);  // those of the last character, for when there is no server
    color_ = settings.GetInt("color", 0x005AFF);
    speak_color_ = settings.GetInt("speak_color", 0x00C882);

    led_strip_config_t strip_config = {};
    strip_config.strip_gpio_num = gpio;
    strip_config.max_leds = max_leds_;
    // Nexus: the ring of the Waveshare audio board takes red first, or red and green are swapped
    strip_config.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_RGB;
    strip_config.led_model = LED_MODEL_WS2812;

    led_strip_rmt_config_t rmt_config = {};
    rmt_config.resolution_hz = 10 * 1000 * 1000; // 10MHz

    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip_));
    led_strip_clear(led_strip_);

    esp_timer_create_args_t strip_timer_args = {
        .callback = [](void *arg) {
            auto strip = static_cast<CircularStrip*>(arg);
            std::lock_guard<std::mutex> lock(strip->mutex_);
            if (strip->strip_callback_ != nullptr) {
                strip->strip_callback_();
            }
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "strip_timer",
        .skip_unhandled_events = false,
    };
    ESP_ERROR_CHECK(esp_timer_create(&strip_timer_args, &strip_timer_));
}

CircularStrip::~CircularStrip() {
    esp_timer_stop(strip_timer_);
    if (led_strip_ != nullptr) {
        led_strip_del(led_strip_);
    }
}

void CircularStrip::SetPixel(int index, StripColor color) {
    // Rounded up: what is lit stays lit
    const int intensity = DawnIsSeen() ? 100 : intensity_.load();
    auto dim = [intensity](int value) { return (value * intensity + 99) / 100; };
    led_strip_set_pixel(led_strip_, index, dim(color.red), dim(color.green), dim(color.blue));
}

void CircularStrip::SetIntensity(int percent) {
    if (intensity_.exchange(percent) != percent) {
        OnStateChanged();  // what is lit now changes too
    }
}

bool CircularStrip::DawnIsSeen() const {
    auto state = Application::GetInstance().GetDeviceState();
    return dawn_ != 0 && (state == kDeviceStateIdle || state == kDeviceStateNotifying ||
                          state == kDeviceStateStarting || state == kDeviceStateActivating ||
                          state == kDeviceStateWifiConfiguring);  // so it stays for days without a router
}

void CircularStrip::SetDawn(StripColor color) {
    const int rgb = color.red << 16 | color.green << 8 | color.blue;
    const bool seen = DawnIsSeen();
    if (dawn_.exchange(rgb) != rgb && (seen || DawnIsSeen())) {
        OnStateChanged();
    }
}

void CircularStrip::SetAllColor(StripColor color) {
    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(strip_timer_);
    for (int i = 0; i < max_leds_; i++) {
        colors_[i] = color;
        SetPixel(i, color);
    }
    led_strip_refresh(led_strip_);
}

void CircularStrip::SetSingleColor(uint8_t index, StripColor color) {
    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(strip_timer_);
    colors_[index] = color;
    SetPixel(index, color);
    led_strip_refresh(led_strip_);
}

void CircularStrip::SetMultiColors(const std::vector<StripColor>& colors) {
    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(strip_timer_);
    int count = std::min(max_leds_, static_cast<int>(colors.size()));
    for (int i = 0; i < count; i++) {
        colors_[i] = colors[i];
        SetPixel(i, colors[i]);
    }
    led_strip_refresh(led_strip_);
}

void CircularStrip::Blink(StripColor color, int interval_ms) {
    for (int i = 0; i < max_leds_; i++) {
        colors_[i] = color;
    }
    blink_on_ = true;
    StartStripTask(interval_ms, [this]() {
        if (blink_on_) {
            for (int i = 0; i < max_leds_; i++) {
                SetPixel(i, colors_[i]);
            }
            led_strip_refresh(led_strip_);
        } else {
            led_strip_clear(led_strip_);
        }
        blink_on_ = !blink_on_;
    });
}

// Three red flashes, then the lights of the present state again
void CircularStrip::BlinkError() {
    std::fill(colors_.begin(), colors_.end(), StripColor{});  // or the state's fade would follow
    blink_counter_ = 6;
    StartStripTask(200, [this]() {
        if (blink_counter_ == 0) {
            esp_timer_stop(strip_timer_);
            // Not from here: this runs with mutex_ held, and OnStateChanged takes it
            Application::GetInstance().Schedule([this]() { OnStateChanged(); });
            return;
        }
        blink_counter_--;
        for (int i = 0; i < max_leds_; i++) {
            SetPixel(i, {static_cast<uint8_t>(blink_counter_ % 2 ? 64 : 0), 0, 0});
        }
        led_strip_refresh(led_strip_);
    });
}

void CircularStrip::FadeOut(int interval_ms) {
    StartStripTask(interval_ms, [this]() {
        bool all_off = true;
        for (int i = 0; i < max_leds_; i++) {
            colors_[i].red /= 2;
            colors_[i].green /= 2;
            colors_[i].blue /= 2;
            if (colors_[i].red != 0 || colors_[i].green != 0 || colors_[i].blue != 0) {
                all_off = false;
            }
            SetPixel(i, colors_[i]);
        }
        if (all_off) {
            led_strip_clear(led_strip_);
            esp_timer_stop(strip_timer_);
        } else {
            led_strip_refresh(led_strip_);
        }
    });
}

void CircularStrip::Breathe(StripColor low, StripColor high, int interval_ms) {
    breathe_up_    = true;
    breathe_color_ = low;
    StartStripTask(interval_ms, [this, low, high]() {
        if (breathe_up_) {
            if (breathe_color_.red   < high.red)   breathe_color_.red++;
            if (breathe_color_.green < high.green) breathe_color_.green++;
            if (breathe_color_.blue  < high.blue)  breathe_color_.blue++;
            if (breathe_color_.red == high.red && breathe_color_.green == high.green && breathe_color_.blue == high.blue)
                breathe_up_ = false;
        } else {
            if (breathe_color_.red   > low.red)   breathe_color_.red--;
            if (breathe_color_.green > low.green) breathe_color_.green--;
            if (breathe_color_.blue  > low.blue)  breathe_color_.blue--;
            if (breathe_color_.red == low.red && breathe_color_.green == low.green && breathe_color_.blue == low.blue)
                breathe_up_ = true;
        }
        for (int i = 0; i < max_leds_; i++)
            SetPixel(i, breathe_color_);
        led_strip_refresh(led_strip_);
    });
}

void CircularStrip::Scroll(StripColor low, StripColor high, int length, int interval_ms) {
    for (int i = 0; i < max_leds_; i++) {
        colors_[i] = low;
    }
    StartStripTask(interval_ms, [this, low, high, length]() {
        int offset = scroll_offset_;
        for (int i = 0; i < max_leds_; i++) {
            colors_[i] = low;
        }
        for (int j = 0; j < length; j++) {
            int i = (offset + j) % max_leds_;
            colors_[i] = high;
        }
        for (int i = 0; i < max_leds_; i++) {
            SetPixel(i, colors_[i]);
        }
        led_strip_refresh(led_strip_);
        scroll_offset_ = (offset + 1) % max_leds_;
    });
}

void CircularStrip::ShowColors() {
    for (int i = 0; i < max_leds_; i++) {
        SetPixel(i, colors_[i]);
    }
    led_strip_refresh(led_strip_);
}

// The lighter colour for a moment, then the ring breathes. This and the next one go on from where
// they were when they are started again: the state is painted more often than it changes.
void CircularStrip::Listen() {
    StartStripTask(40, [this]() {
        bool activated = esp_timer_get_time() < activated_until_;
        breathe_step_ = activated ? 0 : (breathe_step_ + 1) % 50;
        std::fill(colors_.begin(), colors_.end(),
                  activated ? Shade(Lighter(color_), 100) : Shade(color_, 25 + 3 * std::abs(25 - breathe_step_)));
        ShowColors();
    });
}

// Turns fast, with a tail
void CircularStrip::Think() {
    StartStripTask(70, [this]() {
        scroll_offset_ = (scroll_offset_ + 1) % max_leds_;
        std::fill(colors_.begin(), colors_.end(), StripColor{});
        int led = scroll_offset_ + max_leds_;
        for (int percent : {100, 40, 10}) {
            colors_[led-- % max_leds_] = Shade(color_, percent);
        }
        ShowColors();
    });
}

// One steady colour; with music its strength follows the sound, against the loudest of the last
// seconds: a quiet song moves it as much as a loud one. The rainbow also turns, faster when it is
// loud, and a strong beat sends it the other way from a random colour.
void CircularStrip::Speak() {
    StartStripTask(50, [this]() {
        auto& app = Application::GetInstance();
        int percent = 60, color = speak_color_;
        bool rainbow = false;
        if (app.RingFollowsMusic()) {
            const int chosen = Application::music_color, before = music_percent_;
            int level = app.GetAudioService().OutputLevel();
            loudest_ = std::max({level, loudest_ - loudest_ / 256, 200});
            int part = level * 100 / loudest_;
            percent = music_percent_ = std::max(15 + part * part * 85 / 10000, music_percent_ - 8);
            rainbow = chosen == Application::kRainbow;
            color = chosen >= 0 ? chosen : color;
            if (percent > before + 40) {
                hue_turn_ = -hue_turn_;
                hue_ += esp_random() % 360;
            }
            hue_ = (hue_ + 360 + hue_turn_ * (2 + percent / 8)) % 360;
        }
        for (int i = 0; i < max_leds_; i++) {
            colors_[i] = Shade(rainbow ? Hue(hue_ + i * 360 / max_leds_) : color, percent);
        }
        ShowColors();
    });
}

void CircularStrip::OnActivated() {
    activated_until_ = esp_timer_get_time() + kActivationUs;
    OnStateChanged();
}

void CircularStrip::SetColors(int color, int speak_color) {
    if (color == color_ && speak_color == speak_color_) {
        return;
    }
    color_ = color;
    speak_color_ = speak_color;
    Settings settings("nexus", true);
    settings.SetInt("color", color);
    settings.SetInt("speak_color", speak_color);
    // Idle, the ring is dark or shows something else, like an alarm
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        OnStateChanged();
    }
}

void CircularStrip::StartStripTask(int interval_ms, std::function<void()> cb) {
    if (led_strip_ == nullptr) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(strip_timer_);
    
    strip_callback_ = cb;
    esp_timer_start_periodic(strip_timer_, interval_ms * 1000);
}

void CircularStrip::SetBrightness(uint8_t default_brightness, uint8_t low_brightness) {
    default_brightness_ = default_brightness;
    low_brightness_ = low_brightness;
    OnStateChanged();
}

void CircularStrip::OnStateChanged() {
    auto& app = Application::GetInstance();
    auto device_state = app.GetDeviceState();
    if (const int rgb = dawn_; rgb != 0 && DawnIsSeen()) {
        SetAllColor({static_cast<uint8_t>(rgb >> 16), static_cast<uint8_t>(rgb >> 8), static_cast<uint8_t>(rgb)});
        return;
    }
    if (device_state == kDeviceStateNotifying && app.SleepSoundPlays()) {
        FadeOut(50);  // dark, also with the microphone off
        return;
    }
    if (app.GetAudioService().IsMicrophoneOff() &&
        (device_state == kDeviceStateIdle || device_state == kDeviceStateSpeaking ||
         device_state == kDeviceStateNotifying)) {
        SetAllColor({16, 0, 0});  // steady red: the microphone is off
        return;
    }
    switch (device_state) {
        case kDeviceStateStarting: {
            StripColor low = { 0, 0, 0 };
            StripColor high = { low_brightness_, low_brightness_, default_brightness_ };
            Scroll(low, high, 3, 100);
            break;
        }
        case kDeviceStateWifiConfiguring: {
            StripColor color = { low_brightness_, low_brightness_, default_brightness_ };
            Blink(color, 500);
            break;
        }
        case kDeviceStateIdle:
            FadeOut(50);
            break;
        case kDeviceStateConnecting:
            activated_until_ = esp_timer_get_time() + kActivationUs;  // seen even if it connects at once
            SetAllColor(Shade(Lighter(color_), 100));
            break;
        case kDeviceStateListening:
        case kDeviceStateAudioTesting:
            app.IsThinking() ? Think() : Listen();
            break;
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
            app.IsThinking() ? Think() : Speak();
            break;
        case kDeviceStateUpgrading: {
            StripColor color = { low_brightness_, default_brightness_, low_brightness_ };
            Blink(color, 100);
            break;
        }
        case kDeviceStateActivating: {
            StripColor color = { low_brightness_, default_brightness_, low_brightness_ };
            Blink(color, 500);
            break;
        }
        default:
            ESP_LOGW(TAG, "Unknown led strip event: %d", device_state);
            return;
    }
}
