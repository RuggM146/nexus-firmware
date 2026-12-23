#include "rtc_clock.h"

#include <atomic>
#include <ctime>
#include <mutex>

#include <esp_log.h>

#include "alarm_rules.h"

#define TAG "RtcClock"

static constexpr uint8_t kAddress = 0x51;
static constexpr uint8_t kControl1 = 0x00;
// A free byte of the chip, here the offset in hours, then seconds, minutes, hours, day, weekday, month,
// year in BCD: the time and its offset are written together, no power cut can separate them
static constexpr uint8_t kOffset = 0x03;

// I2cDevice restarts the board at the first error: an alarm clock must not
static i2c_master_dev_handle_t chip_ = nullptr;
static std::atomic<const char*> source_ = "none";
static std::mutex mutex_;  // the clock and its offset change together
static int offset_ = 0;

static uint8_t ToBcd(int value) { return value / 10 << 4 | value % 10; }
static int FromBcd(uint8_t value) { return (value >> 4) * 10 + (value & 0x0F); }

bool ClockIsSet() {
    return time(nullptr) > 1700000000;
}

const char* ClockSource() {
    return source_;
}

static bool ReadRtc(time_t& now, int& offset) {
    uint8_t bytes[8];
    // All in one go: the chip stops counting meanwhile, or the date could change halfway
    if (i2c_master_transmit_receive(chip_, &kOffset, 1, bytes, sizeof(bytes), 100) != ESP_OK) {
        ESP_LOGW(TAG, "The clock chip does not answer");
        return false;
    }
    offset = bytes[0] == 1 || bytes[0] == 2 ? bytes[0] * 60 : 0;
    const uint8_t* b = bytes + 1;
    if (b[0] & 0x80) {
        ESP_LOGI(TAG, "The clock chip lost the time (no battery)");
        return false;
    }
    struct tm tm = {};
    tm.tm_sec = FromBcd(b[0] & 0x7F);
    tm.tm_min = FromBcd(b[1] & 0x7F);
    tm.tm_hour = FromBcd(b[2] & 0x3F);
    tm.tm_mday = FromBcd(b[3] & 0x3F);
    tm.tm_mon = FromBcd(b[5] & 0x1F) - 1;
    tm.tm_year = FromBcd(b[6]) + 100;
    if (tm.tm_sec > 59 || tm.tm_min > 59 || tm.tm_hour > 23 || tm.tm_mday < 1 || tm.tm_mday > 31 ||
        tm.tm_mon < 0 || tm.tm_mon > 11) {
        return false;
    }
    now = mktime(&tm);  // no time zone is ever set: local time in, local time out
    return now > 1700000000;
}

void StartRtc(i2c_master_bus_handle_t bus) {
    i2c_device_config_t config = {};
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    config.device_address = kAddress;
    config.scl_speed_hz = 400 * 1000;
    if (i2c_master_probe(bus, kAddress, 100) != ESP_OK ||
        i2c_master_bus_add_device(bus, &config, &chip_) != ESP_OK) {
        ESP_LOGW(TAG, "No clock chip");
        chip_ = nullptr;
    }
    time_t now;
    int offset;
    if (chip_ != nullptr && ReadRtc(now, offset)) {
        offset_ = offset;
        struct timeval tv = {.tv_sec = now, .tv_usec = 0};
        settimeofday(&tv, nullptr);
        ESP_LOGI(TAG, "Clock set from the chip");
    }
    if (ClockIsSet()) {  // a restart keeps the time also without the chip
        source_ = "rtc";
    }
}

static void WriteRtc(time_t now, int offset) {
    struct tm tm;
    gmtime_r(&now, &tm);
    uint8_t control[] = {kControl1, 0};  // running, 24 hours
    // Writing the seconds also clears the mark of the lost time
    uint8_t date[] = {kOffset, (uint8_t)(offset / 60), ToBcd(tm.tm_sec), ToBcd(tm.tm_min),
                      ToBcd(tm.tm_hour), ToBcd(tm.tm_mday), (uint8_t)tm.tm_wday,
                      ToBcd(tm.tm_mon + 1), ToBcd(tm.tm_year % 100)};
    if (i2c_master_transmit(chip_, control, sizeof(control), 100) != ESP_OK ||
        i2c_master_transmit(chip_, date, sizeof(date), 100) != ESP_OK) {
        ESP_LOGW(TAG, "The clock chip did not take the time");
    }
}

// With mutex_ held
static void Set(const timeval& time, int offset) {
    settimeofday(&time, nullptr);
    offset_ = offset;
    if (chip_ != nullptr) {
        WriteRtc(time.tv_sec, offset);
    }
}

void SetClock(const timeval& time, int offset) {
    std::lock_guard<std::mutex> lock(mutex_);
    Set(time, KnownOffset(time.tv_sec, offset));
    source_ = "server";
}

int64_t ClockNow(int& offset) {
    std::lock_guard<std::mutex> lock(mutex_);
    timeval time;
    gettimeofday(&time, nullptr);
    int64_t now = time.tv_sec;
    offset = offset_;
    if (MoveClock(now, offset)) {
        ESP_LOGI(TAG, "Summer time %s", offset == 120 ? "begins" : "ends");
        time.tv_sec = now;
        Set(time, offset);
    }
    return now;
}

int ClockOffset() {
    std::lock_guard<std::mutex> lock(mutex_);
    return offset_;
}
