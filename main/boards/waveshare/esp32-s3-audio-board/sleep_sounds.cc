#include "sleep_sounds.h"

#include "application.h"
#include "mcp_server.h"
#include "sd_card.h"

static constexpr int kDefaultMinutes = 30, kMinMinutes = 5, kMaxMinutes = 180;

std::string SleepSoundName(const std::string& path) {
    SleepSound::Kind kind;
    int minutes;
    if (!SleepSound::Parse(path.c_str(), kind, minutes)) {
        return "";
    }
    return kind == SleepSound::Kind::kRain ? "Pioggia" : kind == SleepSound::Kind::kWaves ? "Onde" : "Fruscio";
}

static Result Play(const std::string& sound, int minutes) {
    const std::string path = kSleepSoundPath + sound + "/" + std::to_string(minutes);
    const std::string name = SleepSoundName(path);
    if (name.empty() || minutes < kMinMinutes || minutes > kMaxMinutes) {
        return {false, "Suono non valido: rain, waves o noise, da 5 a 180 minuti."};
    }
    Application::GetInstance().PlayMusic(path + "\n", {});
    return {true, name + " per " + std::to_string(minutes) + " minuti, poi si spegne piano piano."};
}

Result SleepCommand(const std::string& command, const cJSON* args) {
    if (command == "play") {
        auto sound = cJSON_GetObjectItem(args, "sound");
        auto minutes = cJSON_GetObjectItem(args, "minutes");
        return Play(cJSON_IsString(sound) ? sound->valuestring : "",
                    cJSON_IsNumber(minutes) ? minutes->valueint : kDefaultMinutes);
    }
    if (command == "stop") {
        auto& app = Application::GetInstance();
        if (app.GetMusicState().song.starts_with(kSleepSoundPath)) {
            app.StopMusic();
        }
        return {true, "Suono fermato."};
    }
    return {false, "Questa scheda non conosce ancora questo comando."};
}

void AddSleepTool() {
    McpServer::GetInstance().AddTool("self.sleep.play",
        "A sound to fall asleep or relax, made by the board: \"metti il rumore della pioggia\", \"fammi "
        "sentire il mare\", \"rumore bianco per un'ora\". sound: rain, waves (the sea) or noise (soft white "
        "noise). It fades out by itself. self.music.stop stops it.",
        PropertyList({Property("sound", kPropertyTypeString),
                      Property("minutes", kPropertyTypeInteger, kDefaultMinutes, kMinMinutes, kMaxMinutes)}),
        [](const PropertyList& properties) -> ReturnValue {
            auto result = Play(properties["sound"].value<std::string>(), properties["minutes"].value<int>());
            return result.text + (result.ok ? kPlaysAfterwards : "");
        });
}
