#include "reminders.h"

#include <algorithm>
#include <ctime>

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "alarm_rules.h"
#include "alarms.h"
#include "application.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "board_sync.h"
#include "cjson_utils.h"
#include "mcp_server.h"
#include "night.h"
#include "rtc_clock.h"

#define TAG "Reminders"

static constexpr const char* kClockNotReady = "L'orologio della scheda non è ancora pronto: riprova tra poco.";

// "giovedì 24/12/2026"
static std::string DayText(int64_t local) {
    time_t t = local;
    struct tm tm;
    gmtime_r(&t, &tm);
    char text[16];
    strftime(text, sizeof(text), "%d/%m/%Y", &tm);
    std::string day = kDayNames[(tm.tm_wday + 6) % 7];
    if (day.back() == 'i') {
        day.replace(day.size() - 1, 1, "ì");
    }
    return day + " " + text;
}

static std::string TimeText(int hour, int minute) {
    char text[8];
    snprintf(text, sizeof(text), "%02d:%02d", hour % 100, minute % 100);
    return text;
}

static std::string DateIso(int64_t local) {
    time_t t = local;
    struct tm tm;
    gmtime_r(&t, &tm);
    char text[16];
    strftime(text, sizeof(text), "%Y-%m-%d", &tm);
    return text;
}

// In every answer, so that the model can check "domani" and "tra due ore"
static std::string NowText() {
    const int64_t now = time(nullptr);
    return " Adesso sono le " + TimeText(now % kDay / 3600, now % 3600 / 60) + " di " + DayText(now) + " (" +
           DateIso(now) + ").";
}

static std::string Describe(const Reminder& reminder) {
    const std::string when = reminder.date.empty() ? DaysText(reminder.days) : DayText(LocalTime(reminder.date, 0, 0));
    return "\"" + reminder.text + "\", " + when + " alle " + TimeText(reminder.hour, reminder.minute) +
           (reminder.on ? "" : ", spento");
}

static std::string Describe(const ImportantDate& date) {
    std::string text = date.name + ", " + std::to_string(date.day) + "/" + std::to_string(date.month) +
                       (date.year == 0 ? "" : "/" + std::to_string(date.year));
    if (!ClockIsSet()) {
        return text;
    }
    const int64_t now = time(nullptr), days = (NextDate(date.day, date.month, now) - now / kDay * kDay) / kDay;
    return text + (days == 0 ? ", oggi" : days == 1 ? ", domani" : ", tra " + std::to_string(days) + " giorni");
}

// ---- reminders

static Result Save(int id, const std::function<std::string(Reminder&)>& change) {
    int offset;
    const int64_t now = ClockNow(offset), utc = ClockIsSet() ? now - offset * 60 : 0;
    std::string done;
    auto result = ChangeDoc([&](BoardDoc& doc) -> std::string {
        Reminder reminder;
        auto old = FindId(doc.reminders, id);
        if (id != 0) {
            if (old == doc.reminders.end()) {
                return "Non c'è un promemoria con questo numero.";
            }
            reminder = *old;
        }
        std::string error = change(reminder);
        if (!error.empty()) {
            return error;
        }
        if (reminder.on && utc != 0 && !reminder.date.empty() &&
            ReminderOver(reminder.date, reminder.hour, reminder.minute, utc, offset)) {
            return "Quel momento è già passato.";
        }
        if (id == 0 && doc.reminders.size() >= kMaxReminders) {
            // The oldest that is over makes room, or they would pile up until somebody deletes them
            auto oldest = doc.reminders.end();
            for (auto it = doc.reminders.begin(); it != doc.reminders.end(); ++it) {
                if (!it->on && !it->date.empty() && (oldest == doc.reminders.end() || it->date < oldest->date)) {
                    oldest = it;
                }
            }
            if (oldest == doc.reminders.end()) {
                return "Ci sono già 20 promemoria: cancellane prima qualcuno.";
            }
            doc.reminders.erase(oldest);
        }
        reminder.id = id != 0 ? id : FreeId(doc.reminders);
        reminder.at = reminder.on ? utc : 0;  // 0 = until the clock is set, UpdateReminders works it out
        if (id != 0) {
            *old = reminder;
        } else {
            doc.reminders.push_back(reminder);
        }
        done = "Promemoria " + std::to_string(reminder.id) + ": " + Describe(reminder) + ".";
        return "";
    }, "");
    return result.ok ? Result{true, done} : result;
}

Result SaveReminder(const cJSON* json) {
    auto id = cJSON_GetObjectItem(json, "id");
    return Save(cJSON_IsNumber(id) ? id->valueint : 0,
                [&](Reminder& reminder) { return ReadReminder(json, reminder); });
}

Result DeleteReminder(int id) {
    return ChangeDoc([&](BoardDoc& doc) -> std::string {
        auto reminder = FindId(doc.reminders, id);
        if (reminder == doc.reminders.end()) {
            return "Non c'è un promemoria con questo numero.";
        }
        doc.reminders.erase(reminder);
        return "";
    }, "Promemoria cancellato.");
}

// ---- saying them

static bool MarkSaid(const Reminder& said, int64_t utc) {
    return ChangeDoc([&](BoardDoc& doc) -> std::string {
        auto reminder = FindId(doc.reminders, said.id);
        if (reminder != doc.reminders.end() && reminder->at == said.at) {  // or it was changed meanwhile
            ReminderSaid(*reminder, utc);
        }
        return "";
    }, "").ok;
}

void UpdateReminders(int64_t utc, int offset) {
    static std::vector<Reminder> reminders;
    static uint32_t read_rev = UINT32_MAX;
    static ReminderTries tries;
    static int64_t flash_retry = 0;  // the flash does not write: a reminder would be said for ever
    const int64_t uptime = esp_timer_get_time() / 1000000;
    if (uptime < flash_retry) {
        return;
    }
    if (const uint32_t rev = DocRev(); rev != read_rev) {
        read_rev = rev;
        reminders = GetDoc().reminders;
    }
    bool saved = true;
    if (SettleReminders(reminders, utc, offset)) {
        saved = ChangeDoc([=](BoardDoc& doc) -> std::string {
            SettleReminders(doc.reminders, utc, offset);
            return "";
        }, "").ok;
    }
    const auto due = FirstDue(reminders, utc, offset);
    const int64_t newest = NewestDue(reminders, utc, offset);
    if (!saved || due == reminders.end()) {
        flash_retry = saved ? 0 : uptime + 3600;
        tries.Said();
        return;
    }

    auto& app = Application::GetInstance();
    const auto state = app.GetDeviceState();
    const bool starting = state == kDeviceStateStarting || state == kDeviceStateActivating;
    if (app.InConversation() || state == kDeviceStateAudioTesting || (starting && uptime < 90)) {
        return;  // it waits its turn. Not for the set-up page: without a router it can be open for days
    }
    if (!tries.MayTry(newest, uptime, SyncAnswers())) {
        return;
    }
    const bool is_new = tries.IsNew(newest);

    const Reminder reminder = *due;
    ESP_LOGI(TAG, "Reminder %d, try %d", reminder.id, tries.tries + 1);  // never the text
    CJsonUniquePtr event(cJSON_CreateObject());
    cJSON_AddStringToObject(event.get(), "event", "reminder");
    cJSON_AddNumberToObject(event.get(), "id", reminder.id);
    cJSON_AddStringToObject(event.get(), "text", reminder.text.c_str());
    {
        VolumeForNow volume(ReminderVolume(Board::GetInstance().GetAudioCodec()->output_volume(), NightLimit()), true);
        const auto result = app.LetServerSpeak(is_new ? Lang::Sounds::OGG_REMINDER : std::string_view(), event.get());
        if (result == Application::AskResult::kAsked) {
            ESP_LOGI(TAG, "Reminder %d said", reminder.id);
            tries.Said();
            flash_retry = MarkSaid(reminder, utc) ? 0 : uptime + 3600;
            for (int i = 0; i < 600 && app.GetDeviceState() == kDeviceStateSpeaking; i++) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
        } else {
            tries.Failed(newest, esp_timer_get_time() / 1000000, SyncAnswers());
            ESP_LOGW(TAG, "Not said: the server did not speak, or K2");
            if (is_new && result == Application::AskResult::kNoServer) {
                app.PlaySound(Lang::Sounds::OGG_REMINDER_OFFLINE);
                WaitForSilence();
            }
        }
    }
    // "Ricordamelo tra dieci minuti": the 5 seconds to say it, and longer if the user is talking
    for (int i = 0; i < 100 && app.InConversation(); i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

// ---- dates

Result SaveDate(const cJSON* json) {
    std::string done;
    auto id = cJSON_GetObjectItem(json, "id");
    auto result = ChangeDoc([&](BoardDoc& doc) -> std::string {
        ImportantDate date;
        auto old = doc.dates.end();
        if (cJSON_IsNumber(id)) {
            old = FindId(doc.dates, id->valueint);
            if (old == doc.dates.end()) {
                return "Non c'è una data con questo numero.";
            }
            date = *old;
        } else if (doc.dates.size() >= kMaxDates) {
            return "Ci sono già 30 date: cancellane prima qualcuna.";
        }
        std::string error = ReadDate(json, date);
        if (!error.empty()) {
            return error;
        }
        if (old != doc.dates.end()) {
            *old = date;
        } else {
            date.id = FreeId(doc.dates);
            doc.dates.push_back(date);
        }
        done = "Data " + std::to_string(date.id) + ": " + Describe(date) + ".";
        return "";
    }, "");
    return result.ok ? Result{true, done} : result;
}

Result DeleteDate(int id) {
    return ChangeDoc([&](BoardDoc& doc) -> std::string {
        auto date = FindId(doc.dates, id);
        if (date == doc.dates.end()) {
            return "Non c'è una data con questo numero.";
        }
        doc.dates.erase(date);
        return "";
    }, "Data cancellata.");
}

// ---- voice tools

static std::string AddReminder(const PropertyList& properties) {
    if (!ClockIsSet()) {
        return kClockNotReady;
    }
    const int days = ParseDays(properties["days"].value<std::string>());
    if (days < 0) {
        return "Giorni non capiti: usa lun,mar,mer,gio,ven,sab,dom oppure tutti.";
    }
    int hour = properties["hour"].value<int>(), minute = properties["minute"].value<int>();
    auto date = properties["date"].value<std::string>();
    if (const int in_minutes = properties["in_minutes"].value<int>(); in_minutes > 0 && days == 0) {
        const int64_t local = time(nullptr) + in_minutes * 60 + 30;  // to the nearest minute
        hour = local / 3600 % 24;
        minute = local / 60 % 60;
        date = DateIso(local);
    } else if (hour < 0) {
        return "Manca l'ora: chiedi quando.";
    } else if (days == 0 && date.empty()) {
        date = DateIso(NextRing(hour, minute, 0, time(nullptr)));
    }
    CJsonUniquePtr json(cJSON_CreateObject());
    cJSON_AddStringToObject(json.get(), "text", properties["text"].value<std::string>().c_str());
    cJSON_AddStringToObject(json.get(), "date", date.c_str());
    cJSON_AddNumberToObject(json.get(), "h", hour);
    cJSON_AddNumberToObject(json.get(), "m", minute);
    cJSON_AddNumberToObject(json.get(), "days", days);
    return SaveReminder(json.get()).text + NowText();
}

static std::string ListReminders() {
    std::string list;
    for (const auto& reminder : GetDoc().reminders) {
        list += std::to_string(reminder.id) + ": " + Describe(reminder) + "\n";
    }
    return (list.empty() ? "Nessun promemoria." : list) + NowText();
}

static std::string AddDate(const PropertyList& properties) {
    CJsonUniquePtr json(cJSON_CreateObject());
    cJSON_AddStringToObject(json.get(), "name", properties["name"].value<std::string>().c_str());
    cJSON_AddNumberToObject(json.get(), "d", properties["day"].value<int>());
    cJSON_AddNumberToObject(json.get(), "m", properties["month"].value<int>());
    cJSON_AddNumberToObject(json.get(), "y", properties["year"].value<int>());
    return SaveDate(json.get()).text + NowText();
}

static std::string ListDates() {
    std::string list;
    for (const auto& date : GetDoc().dates) {
        list += std::to_string(date.id) + ": " + Describe(date) + "\n";
    }
    return (list.empty() ? "Nessuna data." : list) + NowText();
}

void AddReminderTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool("self.reminder.add",
        "Say something to the user at a given time: \"ricordami di chiamare la mamma domani alle 18\", "
        "\"ogni lunedì alle 8 ricordami la palestra\", \"ricordamelo tra dieci minuti\". Not for waking up "
        "(self.alarm.set_alarm) nor for a countdown (self.alarm.set_timer). text: only what to remember, e.g. "
        "\"chiamare la mamma\". date: \"YYYY-MM-DD\", empty = the next time that hour comes. days, for a "
        "repeated one: \"tutti\" or a list from lun,mar,mer,gio,ven,sab,dom. in_minutes: for \"tra dieci minuti\" "
        "or \"tra due ore\" (120), without hour, minute and date: the device counts. The answer has the board's "
        "present date and time: if the reminder is on the wrong day, remove it and add it again.",
        PropertyList({Property("text", kPropertyTypeString).SetMaxLength(kMaxReminderText),
                      Property("in_minutes", kPropertyTypeInteger, 0, 0, 7 * 24 * 60),
                      Property("hour", kPropertyTypeInteger, -1, -1, 23),
                      Property("minute", kPropertyTypeInteger, 0, 0, 59),
                      Property("date", kPropertyTypeString, std::string()),
                      Property("days", kPropertyTypeString, std::string())}),
        [](const PropertyList& properties) -> ReturnValue { return AddReminder(properties); });
    mcp.AddTool("self.reminder.list", "The reminders with their ids, and the present date and time.", PropertyList(),
        [](const PropertyList&) -> ReturnValue { return ListReminders(); });
    mcp.AddTool("self.reminder.remove", "Delete a reminder. The id is in self.reminder.list.",
        PropertyList({Property("id", kPropertyTypeInteger, 1, kMaxReminders)}),
        [](const PropertyList& properties) -> ReturnValue {
            return DeleteReminder(properties["id"].value<int>()).text;
        });
    mcp.AddTool("self.date.add",
        "Remember a day that comes back every year, such as a birthday or an anniversary: \"il compleanno di "
        "Anna è il 24 marzo\". name: e.g. \"Compleanno di Anna\". year: of the birth or of the event, 0 = not said.",
        PropertyList({Property("name", kPropertyTypeString).SetMaxLength(kMaxDateName),
                      Property("day", kPropertyTypeInteger, 1, 31), Property("month", kPropertyTypeInteger, 1, 12),
                      Property("year", kPropertyTypeInteger, 0, 0, 2100)}),
        [](const PropertyList& properties) -> ReturnValue { return AddDate(properties); });
    mcp.AddTool("self.date.list", "The birthdays and the other yearly dates, with their ids and how far they are.",
        PropertyList(), [](const PropertyList&) -> ReturnValue { return ListDates(); });
    mcp.AddTool("self.date.remove", "Delete a yearly date. The id is in self.date.list.",
        PropertyList({Property("id", kPropertyTypeInteger, 1, kMaxDates)}),
        [](const PropertyList& properties) -> ReturnValue {
            return DeleteDate(properties["id"].value<int>()).text;
        });
}
