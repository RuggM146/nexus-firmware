#include "night.h"

#include <ctime>
#include <string>

#include <esp_log.h>

#include "alarm_rules.h"
#include "audio_codec.h"
#include "board.h"
#include "board_doc.h"
#include "cjson_utils.h"
#include "led/circular_strip.h"
#include "mcp_server.h"
#include "settings.h"

#define TAG "Night"

static constexpr int kDimmed = 25;  // percent

int NightLimit() {
    const Night night = GetNight();
    return night.on && IsNight(night.start, night.end, time(nullptr)) ? night.volume : -1;
}

void UpdateNight() {
    // The user's volume, to go back to; -1 = the night has not lowered it. Kept in NVS: the board may
    // restart in the night, and what the codec saves is the volume of the night.
    static int day_volume = Settings("audio", false).GetInt("day_volume", -1);
    static int limit = -2;  // of the volume, now in force; -1 = it is day, -2 = nothing worked out yet
    auto keep = [](int volume) {
        if (volume != day_volume) {
            day_volume = volume;
            Settings("audio", true).SetInt("day_volume", volume);
        }
    };

    const Night night = GetNight();
    const int new_limit = NightLimit();
    const bool now = new_limit >= 0;
    static_cast<CircularStrip*>(Board::GetInstance().GetLed())
        ->SetIntensity(!now ? 100 : night.leds == "off" ? 0 : kDimmed);
    if (new_limit == limit) {
        return;  // from here on the keys win
    }
    limit = new_limit;
    auto codec = Board::GetInstance().GetAudioCodec();
    const int volume = day_volume >= 0 ? day_volume : codec->output_volume();
    const bool lower = now && volume > night.volume;
    ESP_LOGI(TAG, "%s", now ? "Night" : "Day");
    // In this order, or a power cut in between would lose the user's volume
    if (lower) {
        keep(volume);
    }
    const int wanted = lower ? night.volume : volume;
    if (codec->output_volume() != wanted) {
        codec->SetOutputVolume(wanted);
    }
    if (!lower) {
        keep(-1);
    }
}

void AddNightTool() {
    McpServer::GetInstance().AddTool("self.night.set",
        "Night mode: every day between two times you speak and play softly and the lights are dimmed; "
        "the alarms stay loud. \"modalità notte dalle 23 alle 7\", \"togli la modalità notte\". Times as "
        "\"HH:MM\"; leave empty what the user did not say.",
        PropertyList({Property("on", kPropertyTypeBoolean),
                      Property("start", kPropertyTypeString, std::string()),
                      Property("end", kPropertyTypeString, std::string())}),
        [](const PropertyList& properties) -> ReturnValue {
            CJsonUniquePtr json(cJSON_CreateObject());
            cJSON_AddBoolToObject(json.get(), "on", properties["on"].value<bool>());
            for (const char* name : {"start", "end"}) {
                auto time = properties[name].value<std::string>();
                if (!time.empty()) {
                    cJSON_AddStringToObject(json.get(), name, time.c_str());
                }
            }
            std::string done;
            auto result = ChangeDoc([&](BoardDoc& doc) -> std::string {
                if (!ReadNight(json.get(), doc.night).empty()) {
                    return "Orario non valido: scrivilo come 23:00.";
                }
                done = !doc.night.on ? "Modalità notte spenta."
                                     : "Modalità notte dalle " + doc.night.start + " alle " + doc.night.end +
                                           ", volume al massimo " + std::to_string(doc.night.volume) + ".";
                return "";
            }, "");
            return result.ok ? done : result.text;
        });
}
