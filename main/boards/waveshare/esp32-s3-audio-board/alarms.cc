#include "alarms.h"

#include <algorithm>
#include <atomic>
#include <ctime>
#include <mutex>
#include <string_view>

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "alarm_rules.h"
#include "application.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "config.h"
#include "led/circular_strip.h"
#include "mcp_server.h"
#include "night.h"
#include "reminders.h"
#include "rtc_clock.h"
#include "sd_card.h"
#include "settings.h"

#define TAG "Alarms"

static constexpr int kRingSeconds = 120;
static constexpr StripColor kDawn = {255, 140, 40};
static constexpr int kMorningVolume = 40;  // the most, for the question after the alarm
static constexpr const char* kClockNotReady = "L'orologio della scheda non è ancora pronto: riprova tra poco.";

struct Timer {
    int64_t when;
    std::string label;
};
static std::mutex mutex_;
static std::vector<Timer> timers_;  // sorted

static std::string FormatTime(int64_t when) {
    time_t t = when;
    struct tm tm;
    gmtime_r(&t, &tm);  // the board clock already holds local time
    char text[32];
    strftime(text, sizeof(text), "%d/%m alle %H:%M:%S", &tm);
    return text;
}

// ---- timers. NVS holds "epoch|label,epoch,": without labels it is what 2.10.0 wrote, and its
// alarms go on as timers.

static void SaveTimers() {  // with mutex_ held
    std::string list;
    for (const auto& timer : timers_) {
        list += std::to_string(timer.when) + (timer.label.empty() ? "" : "|" + timer.label) + ",";
    }
    Settings("alarms", true).SetString("list", list);
}

static void LoadTimers() {
    std::string list = Settings("alarms", false).GetString("list");
    for (size_t start = 0, end; (end = list.find(',', start)) != std::string::npos; start = end + 1) {
        std::string item = list.substr(start, end - start);
        size_t bar = item.find('|');
        timers_.push_back({strtoll(item.c_str(), nullptr, 10),
                           bar == std::string::npos ? "" : item.substr(bar + 1)});
    }
}

static std::string AddTimer(int seconds, std::string label) {
    if (!ClockIsSet()) {
        return kClockNotReady;
    }
    std::replace(label.begin(), label.end(), ',', ' ');
    std::lock_guard<std::mutex> lock(mutex_);
    if (timers_.size() >= kMaxAlarms) {
        return "Ci sono già 10 timer: cancellane prima qualcuno.";
    }
    int64_t when = time(nullptr) + seconds;
    auto later = [](int64_t when, const Timer& timer) { return when < timer.when; };
    timers_.insert(std::upper_bound(timers_.begin(), timers_.end(), when, later), {when, label});
    SaveTimers();
    return "Fatto: suonerà il " + FormatTime(when);
}

// ---- alarms

static std::string Describe(const Alarm& alarm) {
    char hour[8];
    snprintf(hour, sizeof(hour), "%02d:%02d", alarm.hour, alarm.minute);
    std::string text = std::string(hour) + " " + DaysText(alarm.days);
    if (!alarm.label.empty()) {
        text += " \"" + alarm.label + "\"";
    }
    if (alarm.gradual) {
        text += ", graduale con la luce";
    }
    if (alarm.sound == "song") {
        text += ", con una canzone" + (alarm.song.empty() ? "" : " (" + alarm.song + ")");
    }
    if (!alarm.on) {
        text += ", spenta";
    } else if (ClockIsSet()) {
        text += ", suonerà il " + FormatTime(NextRing(alarm.hour, alarm.minute, alarm.days, time(nullptr)));
    }
    return text;
}

static Result Save(int id, const std::function<std::string(Alarm&)>& change) {
    std::string done;
    auto result = ChangeDoc([&](BoardDoc& doc) -> std::string {
        Alarm alarm;
        auto old = FindId(doc.alarms, id);
        if (id != 0) {
            if (old == doc.alarms.end()) {
                return "Non c'è una sveglia con questo numero.";
            }
            alarm = *old;
        } else if (doc.alarms.size() >= kMaxAlarms) {
            return "Ci sono già 10 sveglie: cancellane prima qualcuna.";
        }
        std::string error = change(alarm);
        if (!error.empty()) {
            return error;
        }
        alarm.id = id != 0 ? id : FreeId(doc.alarms);
        // Until the clock is set, the task below works it out
        alarm.at = alarm.on && alarm.days == 0 && ClockIsSet()
                       ? NextRing(alarm.hour, alarm.minute, 0, time(nullptr)) : 0;
        if (id != 0) {
            *old = alarm;
        } else {
            doc.alarms.push_back(alarm);
        }
        done = "Sveglia " + std::to_string(alarm.id) + ": " + Describe(alarm);
        return "";
    }, "");
    return result.ok ? Result{true, done} : result;
}

Result SaveAlarm(const cJSON* json) {
    auto id = cJSON_GetObjectItem(json, "id");
    return Save(cJSON_IsNumber(id) ? id->valueint : 0, [&](Alarm& alarm) { return ReadAlarm(json, alarm); });
}

Result DeleteAlarm(int id) {
    return ChangeDoc([&](BoardDoc& doc) -> std::string {
        auto alarm = FindId(doc.alarms, id);
        if (alarm == doc.alarms.end()) {
            return "Non c'è una sveglia con questo numero.";
        }
        doc.alarms.erase(alarm);
        return "";
    }, "Sveglia cancellata.");
}

// ---- ringing

static AudioCodec* Codec() { return Board::GetInstance().GetAudioCodec(); }

VolumeForNow::VolumeForNow(int volume, bool keep_keys)
    : saved_(Codec()->output_volume()), now_(volume), keep_keys_(keep_keys) {
    Codec()->SaveOutputVolume(false);
    Codec()->SetOutputVolume(volume);
}

VolumeForNow::~VolumeForNow() {
    const int volume = Codec()->output_volume();
    Codec()->SaveOutputVolume(true);
    Codec()->SetOutputVolume(keep_keys_ && volume != now_ ? volume : saved_);
}

void VolumeForNow::Set(int volume) {
    if (volume != now_ && Codec()->output_volume() == now_) {
        now_ = volume;
        Codec()->SetOutputVolume(volume);
    }
}

static CircularStrip* Strip() { return static_cast<CircularStrip*>(Board::GetInstance().GetLed()); }

static std::atomic<int64_t> dawn_of_ = 0;  // the ring (UTC) whose light is on
static std::atomic<int64_t> put_out_ = 0;  // the ring whose light the user does not want

struct Call {  // what rings now: a timer, or one or more alarms
    std::string sound = "classic", song;
    bool ask = false;
    bool gradual = false;
};

static void Ring(const Call& call, int volume) {
    auto& app = Application::GetInstance();
    for (int i = 0; i < 50 && app.GetDeviceState() == kDeviceStateSpeaking; i++) {
        vTaskDelay(pdMS_TO_TICKS(200));  // an answer may end, a radio would not
    }
    app.alarm_asks = call.ask;
    app.alarm_ringing = true;
    app.MakeRoomForAlarm();
    vTaskDelay(pdMS_TO_TICKS(100));  // the change of state repaints the LEDs and empties the sounds
    auto led = Strip();
    dawn_of_ = 0;  // from here on K2 stops the sound
    if (call.gradual) {
        led->SetDawn(kDawn);
    } else {
        led->Blink({255, 80, 0}, 300);
    }
    VolumeForNow loud(call.gradual ? RisingVolume(volume, 0) : volume, false);
    // So loud, the alarm overloaded the microphone and "Nexus" was not heard over it
    auto codec = Codec();
    codec->SetInputGain(AUDIO_INPUT_GAIN - 18);
    std::string song = call.sound == "song" ? FindSong(call.song) : "";
    const auto& ogg = call.sound == "soft" ? Lang::Sounds::OGG_ALARM_SOFT
                    : call.sound == "medium" ? Lang::Sounds::OGG_ALARM_MEDIUM : Lang::Sounds::OGG_ALARM;
    const TickType_t period = pdMS_TO_TICKS(call.sound == "soft" ? 8500 : call.sound == "medium" ? 4500 : 2000);
    const TickType_t start = xTaskGetTickCount();
    TickType_t played = start - period;
    bool was_idle = false, song_tried = false;
    // Until K2, the panel or the wake word
    while (app.alarm_ringing && xTaskGetTickCount() - start < pdMS_TO_TICKS(kRingSeconds * 1000)) {
        bool idle = app.GetDeviceState() == kDeviceStateIdle;
        if (was_idle && !idle) {
            break;
        }
        was_idle = idle;
        if (call.gradual) {
            loud.Set(RisingVolume(volume, pdTICKS_TO_MS(xTaskGetTickCount() - start) / 1000));
        }
        if (!song.empty() && !app.AlarmSongPlays()) {
            // Again when it is over. One that does not even last 3 seconds cannot be read
            const bool broken = song_tried && xTaskGetTickCount() - played < pdMS_TO_TICKS(3000);
            song_tried = true;
            played = xTaskGetTickCount();
            if (broken || !app.PlayAlarmSong(song)) {
                ESP_LOGW(TAG, "The song does not play");
                song.clear();
                played -= period;
            }
        } else if (song.empty() && xTaskGetTickCount() - played >= period) {
            played = xTaskGetTickCount();
            if (call.gradual) {
                app.PlaySoundAside(ogg);  // meanwhile the volume grows
            } else {
                app.PlaySound(ogg);  // comes back a second before the end, or at once if it is stopped
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (app.alarm_ringing && app.GetDeviceState() == kDeviceStateIdle) {
        ESP_LOGI(TAG, "Nobody stopped it");
        app.StopAlarm();
    } else if (app.AlarmSongPlays()) {
        app.StopAlarm();
    }
    app.alarm_ringing = false;
    codec->SetInputGain(AUDIO_INPUT_GAIN);
    led->SetDawn({});
    led->OnStateChanged();
}

// ---- the light before a gradual alarm. Every second it is worked out from the time alone: it goes on
// after a restart, and an alarm set a few minutes ahead starts from where it should be.

bool PutOutDawn() {
    if (dawn_of_ == 0 || put_out_ == dawn_of_) {
        return false;
    }
    put_out_ = dawn_of_.load();
    Strip()->SetDawn({});
    return true;
}

static void UpdateDawn(int64_t utc, int offset) {
    int64_t next = 0;
    for (const auto& alarm : GetAlarms()) {
        if (!alarm.on || !alarm.gradual || (alarm.days == 0 && alarm.at == 0)) {
            continue;
        }
        const int64_t rings = alarm.days == 0 ? ToUtc(alarm.at, offset)
                                              : NextRepeatedUtc(alarm.hour, alarm.minute, alarm.days, utc, offset);
        next = rings > utc && (next == 0 || rings < next) ? rings : next;
    }
    const int level = next == 0 ? 0 : DawnLevel(next - utc);
    if (level > 0 && dawn_of_ != next) {
        ESP_LOGI(TAG, "Light before the alarm, %d s to go", (int)(next - utc));
    }
    const bool was_lit = dawn_of_ != 0;
    dawn_of_ = level > 0 ? next : 0;
    if (Application::called.exchange(false) && was_lit) {
        PutOutDawn();
    }
    auto part = [level](int full) { return static_cast<uint8_t>((full * level + 127) / 255); };
    Strip()->SetDawn(put_out_ == dawn_of_ ? StripColor{} : StripColor{part(kDawn.red), part(kDawn.green),
                                                                     part(kDawn.blue)});
}

// "Sono le sette e trenta", from the board's own voice clips
static void SayTime() {
    using namespace Lang::Sounds;
    static const std::string_view* const kNumbers[60] = {
        &OGG_N00, &OGG_N01, &OGG_N02, &OGG_N03, &OGG_N04, &OGG_N05, &OGG_N06, &OGG_N07, &OGG_N08, &OGG_N09,
        &OGG_N10, &OGG_N11, &OGG_N12, &OGG_N13, &OGG_N14, &OGG_N15, &OGG_N16, &OGG_N17, &OGG_N18, &OGG_N19,
        &OGG_N20, &OGG_N21, &OGG_N22, &OGG_N23, &OGG_N24, &OGG_N25, &OGG_N26, &OGG_N27, &OGG_N28, &OGG_N29,
        &OGG_N30, &OGG_N31, &OGG_N32, &OGG_N33, &OGG_N34, &OGG_N35, &OGG_N36, &OGG_N37, &OGG_N38, &OGG_N39,
        &OGG_N40, &OGG_N41, &OGG_N42, &OGG_N43, &OGG_N44, &OGG_N45, &OGG_N46, &OGG_N47, &OGG_N48, &OGG_N49,
        &OGG_N50, &OGG_N51, &OGG_N52, &OGG_N53, &OGG_N54, &OGG_N55, &OGG_N56, &OGG_N57, &OGG_N58, &OGG_N59};
    auto& app = Application::GetInstance();
    int minutes = time(nullptr) % kDay / 60;
    int hour = minutes / 60, minute = minutes % 60;
    if (hour == 0) {
        app.PlaySound(OGG_TIME_MIDNIGHT);
    } else if (hour == 1) {
        app.PlaySound(OGG_TIME_ONE);
    } else {
        app.PlaySound(OGG_TIME_IS);
        app.PlaySound(*kNumbers[hour]);
    }
    if (minute != 0) {
        app.PlaySound(OGG_TIME_AND);
        app.PlaySound(*kNumbers[minute]);
    }
}

void WaitForSilence() {
    auto& audio = Application::GetInstance().GetAudioService();
    for (int i = 0; i < 100 && !audio.IsPlaybackIdle(); i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void AskForTheMorning() {
    auto& app = Application::GetInstance();
    VolumeForNow moderate(std::min(Board::GetInstance().GetAudioCodec()->output_volume(), kMorningVolume), true);
    if (app.GetAudioService().IsMicrophoneOff()) {
        SayTime();  // it could not hear the answer
        WaitForSilence();
        return;
    }
    int hour = time(nullptr) % kDay / 3600;
    bool morning = hour >= 4 && hour < 13;
    CJsonUniquePtr event(cJSON_CreateObject());
    cJSON_AddStringToObject(event.get(), "event", "alarm_asked");
    cJSON_AddBoolToObject(event.get(), "morning", morning);
    auto asked = app.Ask(morning ? Lang::Sounds::OGG_MORNING : Lang::Sounds::OGG_MORNING_ASK, event.get());
    if (asked == Application::AskResult::kNoServer) {
        SayTime();
        app.PlaySound(Lang::Sounds::OGG_MORNING_OFFLINE);
    }
    if (asked != Application::AskResult::kBusy) {
        WaitForSilence();
    }
}

static void AlarmTask(void*) {
    // Everything up to `done` has rung or is too late. An alarm that has already rung before a
    // restart does not ring again. In UTC: summer time moves the clock, not what is done.
    int64_t done = Settings("alarms", false).GetInt("rung");
    int offset = ClockOffset();
    bool first = true;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        BackUpDoc();
        if (!ClockIsSet() || Application::GetInstance().GetDeviceState() == kDeviceStateUpgrading) {
            continue;  // after an update the board restarts, and rings then
        }
        const int old_offset = offset;
        const int64_t now = ClockNow(offset);
        const int64_t utc = now - offset * 60;
        UpdateNight();  // in this task: an alarm that rings has a volume of its own
        if (done > utc + kLateSeconds) {  // the clock went back, or the saved time is from a wrong one
            done = first ? 0 : utc;
        }
        if (first) {
            done = std::max(utc - kLateSeconds, done);
            first = false;
        }
        bool ring = false, repeated = false, changed = false;
        Call call;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (old_offset != offset && old_offset != 0 && offset != 0) {
                for (auto& timer : timers_) {  // they count the time that passes, not the hour
                    timer.when += (offset - old_offset) * 60;
                }
                changed = true;
            }
            while (!timers_.empty() && timers_.front().when <= now) {
                // One missed while the board was off rings only if it is just a little late
                ring |= now - timers_.front().when < kLateSeconds;
                ESP_LOGI(TAG, "Timer %s", timers_.front().label.c_str());
                timers_.erase(timers_.begin());
                changed = true;
            }
            if (changed) {
                SaveTimers();
            }
        }
        changed = false;
        for (const auto& alarm : GetAlarms()) {
            if (!alarm.on) {
                continue;
            }
            const bool once = alarm.days == 0;
            const bool rings = once ? OnceRings(alarm.at, done, utc, offset)
                                    : RepeatedRings(alarm.hour, alarm.minute, alarm.days, done, utc, offset);
            changed |= once && (rings || alarm.at <= now);  // to be switched off, or worked out
            if (rings) {
                ESP_LOGI(TAG, "Alarm %d", alarm.id);
                call.gradual = alarm.gradual && (!ring || call.gradual);  // one that is not decides for all
                ring = true;
                call.ask |= alarm.morning;
                repeated |= !once;
                call.sound = alarm.sound;
                call.song = alarm.song;
            }
        }
        if (changed) {
            ChangeDoc([=](BoardDoc& doc) -> std::string {
                for (auto& alarm : doc.alarms) {
                    if (alarm.on && alarm.days == 0 && alarm.at == 0) {
                        alarm.at = NextRing(alarm.hour, alarm.minute, 0, now);
                    } else if (alarm.on && alarm.days == 0 &&
                               (alarm.at <= now || OnceRings(alarm.at, done, utc, offset))) {
                        alarm.on = false;
                        alarm.at = 0;
                    }
                }
                return "";
            }, "");
        }
        done = std::max(done, utc);  // the server may have set the clock back by a few seconds
        if (repeated) {
            Settings("alarms", true).SetInt("rung", utc);
        }
        if (ring) {
            Ring(call, GetDoc().settings.alarm_volume);
            if (call.ask) {
                AskForTheMorning();
            }
            continue;
        }
        UpdateDawn(utc, offset);
        UpdateReminders(utc, offset);
    }
}

static void AddTimerTool() {
    McpServer::GetInstance().AddTool("self.alarm.set_timer",
        "Start a countdown timer, e.g. \"timer di 10 minuti\", \"timer per la pasta di 9 minuti\" "
        "(label: pasta). The board rings when it ends, even without the server. Tell the user when "
        "it will ring.",
        PropertyList({Property("seconds", kPropertyTypeInteger, 1, 86400),
                      Property("label", kPropertyTypeString, std::string()).SetMaxLength(40)}),
        [](const PropertyList& properties) -> ReturnValue {
            return AddTimer(properties["seconds"].value<int>(), properties["label"].value<std::string>());
        });
}

static void AddAlarmTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool("self.alarm.set_alarm",
        "Set an alarm clock at a local time, e.g. \"svegliami alle 7\". The board rings even without "
        "the server. days: empty = only once, at the next occurrence; \"tutti\" = every day; or a list "
        "from lun,mar,mer,gio,ven,sab,dom, e.g. \"lun,mar,mer,gio,ven\". sound: classic, medium, soft "
        "(gentle) or song = a song of the memory card; then song is its title or artist, empty = any. "
        "gradual: 10 minutes of light that grows, then a sound that grows, e.g. \"svegliami piano\", "
        "\"con la luce\".",
        PropertyList({Property("hour", kPropertyTypeInteger, 0, 23),
                      Property("minute", kPropertyTypeInteger, 0, 0, 59),
                      Property("days", kPropertyTypeString, std::string()),
                      Property("sound", kPropertyTypeString, std::string("classic")),
                      Property("song", kPropertyTypeString, std::string()).SetMaxLength(kMaxSong),
                      Property("gradual", kPropertyTypeBoolean, false),
                      Property("label", kPropertyTypeString, std::string()).SetMaxLength(60)}),
        [](const PropertyList& properties) -> ReturnValue {
            auto sound = properties["sound"].value<std::string>();
            int days = ParseDays(properties["days"].value<std::string>());
            if (days < 0) {
                return std::string("Giorni non capiti: usa lun,mar,mer,gio,ven,sab,dom oppure tutti.");
            }
            if (sound != "classic" && sound != "medium" && sound != "soft" && sound != "song") {
                return std::string("Suono non valido: classic, medium, soft o song.");
            }
            return Save(0, [&](Alarm& alarm) -> std::string {
                alarm.hour = properties["hour"].value<int>();
                alarm.minute = properties["minute"].value<int>();
                alarm.days = days;
                alarm.sound = sound;
                alarm.song = sound == "song" ? properties["song"].value<std::string>() : "";
                alarm.gradual = properties["gradual"].value<bool>();
                alarm.label = properties["label"].value<std::string>();
                return "";
            }).text;
        });
    mcp.AddTool("self.alarm.list", "The alarms and the timers, with their ids.", PropertyList(),
        [](const PropertyList&) -> ReturnValue {
            std::string list;
            for (const auto& alarm : GetDoc().alarms) {
                list += "Sveglia " + std::to_string(alarm.id) + ": " + Describe(alarm) + "\n";
            }
            std::lock_guard<std::mutex> lock(mutex_);
            for (size_t i = 0; i < timers_.size(); i++) {
                list += "Timer " + std::to_string(kMaxAlarms + 1 + i) + ": " + FormatTime(timers_[i].when) +
                        " " + timers_[i].label + "\n";
            }
            return list.empty() ? std::string("Nessuna sveglia o timer.") : list;
        });
    mcp.AddTool("self.alarm.enable", "Turn an alarm on or off without deleting it. The id is in self.alarm.list.",
        PropertyList({Property("id", kPropertyTypeInteger, 1, kMaxAlarms), Property("on", kPropertyTypeBoolean)}),
        [](const PropertyList& properties) -> ReturnValue {
            return Save(properties["id"].value<int>(), [&](Alarm& alarm) -> std::string {
                alarm.on = properties["on"].value<bool>();
                return "";
            }).text;
        });
    mcp.AddTool("self.alarm.cancel", "Delete one alarm or timer. The id is in self.alarm.list.",
        PropertyList({Property("id", kPropertyTypeInteger, 1, 2 * kMaxAlarms)}),
        [](const PropertyList& properties) -> ReturnValue {
            int id = properties["id"].value<int>();
            if (id <= kMaxAlarms) {
                return DeleteAlarm(id).text;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            size_t index = id - kMaxAlarms - 1;
            if (index >= timers_.size()) {
                return std::string("Non c'è un timer con questo numero.");
            }
            timers_.erase(timers_.begin() + index);
            SaveTimers();
            return std::string("Timer cancellato.");
        });
    mcp.AddTool("self.alarm.cancel_all", "Delete every alarm, also the repeated ones, and every timer.",
        PropertyList(), [](const PropertyList&) -> ReturnValue {
            auto result = ChangeDoc([](BoardDoc& doc) -> std::string {
                doc.alarms.clear();
                return "";
            }, "Sveglie e timer cancellati.");
            std::lock_guard<std::mutex> lock(mutex_);
            timers_.clear();
            SaveTimers();
            return result.text;
        });
}

void StartAlarms() {
    LoadTimers();
    xTaskCreate(AlarmTask, "alarms", 4096 * 2, nullptr, 3, nullptr);
    AddTimerTool();
    AddAlarmTools();
}
