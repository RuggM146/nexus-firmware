#include "sd_card.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <driver/sdmmc_host.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_rom_crc.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>
#include <ssid_manager.h>

#include "application.h"
#include "config.h"
#include "mcp_server.h"
#include "ota.h"
#include "settings.h"
#include "airplay/airplay.h"
#include "sleep_sounds.h"

#define TAG "SdCard"

static constexpr const char* kMountPoint = "/sdcard";
static constexpr int kMaxStopMinutes = 600;
static constexpr const char* kNoCard =
    "La microSD non è inserita (o non è in formato FAT32): dillo all'utente.";

static std::mutex mutex_;  // the tools and the version check run in different tasks
static sdmmc_card_t* card_ = nullptr;
static std::string songs_;  // the path of every song, one per line: a single block, kept in PSRAM
static bool songs_read_ = false;

// With mutex_ held. Also finds a card inserted or changed after power-on.
static bool Mount() {
    if (card_ != nullptr) {
        if (sdmmc_get_status(card_) == ESP_OK) {
            return true;
        }
        ESP_LOGI(TAG, "Card removed");
        esp_vfs_fat_sdcard_unmount(kMountPoint, card_);
        card_ = nullptr;
    }
    songs_.clear();
    songs_read_ = false;

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 1;
    slot.clk = SD_CLK_PIN;
    slot.cmd = SD_CMD_PIN;
    slot.d0 = SD_D0_PIN;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    esp_vfs_fat_sdmmc_mount_config_t config = {};
    config.max_files = 3;
    esp_err_t err = esp_vfs_fat_sdmmc_mount(kMountPoint, &host, &slot, &config, &card_);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "No usable card: %s", esp_err_to_name(err));
        card_ = nullptr;
        return false;
    }
    ESP_LOGI(TAG, "Card found: %llu MB",
             (unsigned long long)card_->csd.capacity * card_->csd.sector_size >> 20);
    return true;
}

static void AddFolder(const std::string& folder, int depth) {
    DIR* dir = opendir(folder.c_str());
    if (dir == nullptr) {
        return;
    }
    while (dirent* entry = readdir(dir)) {
        std::string path = folder + "/" + entry->d_name;
        if (entry->d_name[0] == '.') {
            continue;  // Mac computers leave a hidden "._song.mp3" beside every song
        }
        if (entry->d_type == DT_DIR) {
            if (depth < 5) {
                AddFolder(path, depth + 1);
            }
        } else if (path.size() > 4 && strcasecmp(path.c_str() + path.size() - 4, ".mp3") == 0) {
            songs_ += path + "\n";
        }
    }
    closedir(dir);
}

template <typename Callback>
static void ForEachSong(Callback callback) {
    for (size_t start = 0, end; (end = songs_.find('\n', start)) != std::string::npos; start = end + 1) {
        callback(std::string_view(songs_).substr(start, end - start));
    }
}

// With mutex_ held and the card mounted
static void ReadSongs() {
    if (!songs_read_) {
        AddFolder(std::string(kMountPoint) + "/Musica", 0);
        // The card gives them in the order they were copied: "02 - ..." can come before "01 - ..."
        std::vector<std::string_view> paths;
        ForEachSong([&](std::string_view path) { paths.push_back(path); });
        std::sort(paths.begin(), paths.end());
        std::string sorted;
        sorted.reserve(songs_.size());
        for (auto path : paths) {
            sorted.append(path) += '\n';
        }
        songs_ = std::move(sorted);
        songs_read_ = true;
        ESP_LOGI(TAG, "%d songs", (int)std::count(songs_.begin(), songs_.end(), '\n'));
    }
}

int CountSdSongs() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!Mount()) {
        return -1;
    }
    ReadSongs();
    return std::count(songs_.begin(), songs_.end(), '\n');
}

SdInfo ReadSdInfo() {
    SdInfo info = {.songs = CountSdSongs()};
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t total, free;
    if (info.songs >= 0 && esp_vfs_fat_info(kMountPoint, &total, &free) == ESP_OK) {
        info.free_mb = free >> 20;
        info.total_mb = total >> 20;
    }
    return info;
}

void WriteSdBackup(const std::string& json) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!Mount()) {
        return;
    }
    mkdir("/sdcard/Nexus", 0775);  // fails when it is there already: harmless
    FILE* file = fopen("/sdcard/Nexus/backup.json", "w");
    if (file == nullptr) {
        ESP_LOGW(TAG, "The backup cannot be written");
        return;
    }
    size_t written = fwrite(json.data(), 1, json.size(), file);
    if (fclose(file) != 0 || written != json.size()) {
        ESP_LOGW(TAG, "The backup was not written in full");
    }
}

void EraseSdBackup() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (Mount()) {
        remove("/sdcard/Nexus/backup.json");  // fails when there is none: harmless
    }
}

// "Caffè_Nero" -> " caffe nero ": lower case, no accents, every word between spaces
static std::string Plain(std::string_view text) {
    static const char kLatin1[] = "aaaaaaaceeeeiiiidnooooo ouuuuyts";  // U+00C0 to U+00DF, then again
    std::string plain = " ";
    for (size_t i = 0; i < text.size(); i++) {
        unsigned char c = text[i];
        if (c == 0xC3 && i + 1 < text.size()) {
            c = kLatin1[text[++i] & 0x1F];
        } else if (c >= 0x80) {
            continue;
        }
        c = isalnum(c) ? tolower(c) : ' ';
        if (c != ' ' || plain.back() != ' ') {
            plain += c;
        }
    }
    if (plain.back() != ' ') {
        plain += ' ';
    }
    return plain;
}

// The same word, give or take a letter: names are often misheard
static bool Alike(std::string_view a, std::string_view b) {
    if (a.size() > b.size()) {
        std::swap(a, b);
    }
    if (a.size() < 5 || b.size() - a.size() > 1) {
        return false;
    }
    size_t i = 0;
    while (i < a.size() && a[i] == b[i]) {
        i++;
    }
    return i == a.size() || a.substr(i + (a.size() == b.size())) == b.substr(i + 1);
}

// Every word asked is in the name, in any order. Words of one or two letters ("di") only count
// when there are no others ("U2").
static bool Matches(std::string_view name, std::string_view asked) {
    std::string words = Plain(name), request = Plain(asked);
    bool found_all = true, compared = false;
    for (int shortest : {3, 1}) {
        for (size_t start = 1, end; (end = request.find(' ', start)) != std::string::npos; start = end + 1) {
            std::string word = request.substr(start, end - start);
            if ((int)word.size() < shortest) {
                continue;
            }
            compared = true;
            bool found = words.find(" " + word) != std::string::npos;
            for (size_t s = 1, e; !found && (e = words.find(' ', s)) != std::string::npos; s = e + 1) {
                found = Alike(std::string_view(words).substr(s, e - s), word);
            }
            found_all = found_all && found;
        }
        if (compared) {
            break;
        }
    }
    return found_all;
}

static std::string_view FolderOf(std::string_view path) {
    path = path.substr(0, path.rfind('/'));
    return path.substr(path.rfind('/') + 1);
}

static std::string_view TitleOf(std::string_view path) {
    path = path.substr(path.rfind('/') + 1);
    return path.substr(0, path.size() - 4);
}

std::string SongName(const std::string& path) {
    if (path.empty()) {
        return "";
    }
    if (path.starts_with(kSleepSoundPath)) {
        return SleepSoundName(path);
    }
    if (path == kAirPlayPath) {
        return "Musica dal telefono";
    }
    std::string title(TitleOf(path)), folder(FolderOf(path));
    return folder == "Musica" || title.find(" - ") != std::string::npos ? title : folder + " - " + title;
}

static constexpr const char* kBadMode = "Scelta non valida: shuffle on o off, repeat off, one o all.";

// "" = as it is; false = not understood
static bool ReadMode(const std::string& shuffle, const std::string& repeat, Playlist::Mode& mode) {
    if (!shuffle.empty()) {
        mode.shuffle = shuffle == "on";
    }
    if (!repeat.empty()) {
        mode.repeat = repeat == "one" ? Playlist::Repeat::kOne
                    : repeat == "all" ? Playlist::Repeat::kAll : Playlist::Repeat::kOff;
    }
    return (shuffle.empty() || shuffle == "on" || shuffle == "off") &&
           (repeat.empty() || repeat == "one" || repeat == "all" || repeat == "off");
}

// With mutex_ held and the songs read: the paths of those asked for, one per line
static std::string Find(const std::string& title, const std::string& artist, const std::string& playlist) {
    std::string queue;
    auto add = [&](std::string_view path) { queue.append(path) += '\n'; };
    if (!title.empty()) {
        // One song: the closest name, by that artist if the names tell. "Caruso" may be
        // both in the artist's folder and in a playlist: play it once.
        std::string_view best;
        for (bool by_artist : {true, false}) {
            ForEachSong([&](std::string_view path) {
                if (Matches(TitleOf(path), title) && (!by_artist || Matches(path, artist)) &&
                    (best.empty() || TitleOf(path).size() < TitleOf(best).size())) {
                    best = path;
                }
            });
            if (!best.empty()) {
                add(best);
                break;
            }
        }
    }
    if (queue.empty() && (title.empty() || (artist.empty() && playlist.empty()))) {
        // An artist or a playlist, also when the assistant took its name for a title
        ForEachSong([&](std::string_view path) {
            if (Matches(path, artist) && Matches(FolderOf(path), playlist) && Matches(path, title)) {
                add(path);
            }
        });
    }
    return queue;
}

std::string FindSong(const std::string& name) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!Mount()) {
        return "";
    }
    ReadSongs();
    Playlist found(esp_random);
    found.Set(Find(name, "", ""), {.shuffle = true, .repeat = {}});
    return found.Current();
}

static Result Play(const std::string& title, const std::string& artist, const std::string& playlist,
                   const Playlist::Mode& mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!Mount()) {
        return {false, kNoCard};
    }
    ReadSongs();
    if (songs_.empty()) {
        return {false, "La microSD c'è, ma nella cartella Musica non ci sono file MP3."};
    }
    std::string queue = Find(title, artist, playlist);
    const int count = std::count(queue.begin(), queue.end(), '\n');
    if (count == 0) {
        return {false, "Non trovata sulla microSD."};
    }
    auto& app = Application::GetInstance();
    app.PlayMusic(std::move(queue), mode);
    auto music = app.GetMusicState();
    return {true, count == 1 ? "Trovata: " + SongName(music.song) + "."
                             : std::to_string(count) + " canzoni" + (music.shuffle ? " in ordine casuale." : ".")};
}

Result MusicCommand(const std::string& command, const cJSON* args) {
    auto text = [args](const char* name) {
        auto item = cJSON_GetObjectItem(args, name);
        return cJSON_IsString(item) ? std::string(item->valuestring)
               : cJSON_IsBool(item) ? std::string(cJSON_IsTrue(item) ? "on" : "off") : std::string();
    };
    auto& app = Application::GetInstance();
    Playlist::Mode mode;
    if (!ReadMode(text("shuffle"), text("repeat"), mode)) {
        return {false, kBadMode};
    }
    if (command == "play") {
        return Play(text("query"), "", "", mode);
    }
    if (command == "mode") {
        app.SetMusicMode(mode);
        return {true, "Fatto."};
    }
    if (command == "stop") {
        app.StopMusic();
        return {true, "Musica fermata."};
    }
    using Step = Application::MusicStep;
    static const std::pair<const char*, Step> kSteps[] = {{"next", Step::kNext}, {"previous", Step::kPrevious},
                                                          {"pause", Step::kPause}, {"resume", Step::kResume}};
    for (const auto& [name, step] : kSteps) {
        if (command != name) {
            continue;
        }
        bool done = app.StepMusic(step);
        std::string song = SongName(app.GetMusicState().song);
        if (song.empty() && !done) {
            return {false, "Non c'è musica in corso o in pausa."};
        }
        if (song.empty()) {
            song = SongName(kAirPlayPath);  // the phone has been asked, and is about to start
        }
        if (!done) {
            return {false, song == SongName(kAirPlayPath) ? "Il telefono non risponde: fai partire la musica da lì."
                                                          : "Non ci sono altre canzoni dopo questa."};
        }
        return {true, (step == Step::kPause ? "In pausa: " : "Ora: ") + song + "."};
    }
    return {false, "Questa scheda non conosce ancora questo comando."};
}

Result StopAudioIn(int minutes) {
    if (minutes < 0 || minutes > kMaxStopMinutes) {
        return {false, "Minuti non validi: da 0 a 600."};
    }
    Application::GetInstance().StopAudioIn(minutes);
    return {true, minutes == 0 ? "Musica e radio non si spengono più da sole."
                               : "Musica o radio si spengono tra " + std::to_string(minutes) + " minuti."};
}

static ReturnValue List() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!Mount()) {
        return std::string(kNoCard);
    }
    ReadSongs();
    std::string list, titles;
    std::string_view folder;
    int count = 0;
    auto close_folder = [&]() {
        if (count > 0 && list.size() < 1500) {
            // The titles only of the first few songs: the answer is read aloud
            list += std::string(folder) + " (" + std::to_string(count) + "): " + titles + "\n";
        }
    };
    ForEachSong([&](std::string_view path) {
        if (FolderOf(path) != folder) {  // the songs of a folder are one after the other
            close_folder();
            folder = FolderOf(path);
            titles.clear();
            count = 0;
        }
        if (++count <= 5) {
            titles += (count > 1 ? ", " : "") + std::string(TitleOf(path));
        }
    });
    close_folder();
    return list.empty() ? std::string("Nella cartella Musica della microSD non ci sono file MP3.") : list;
}

void AddSdMusicTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool("self.music.play",
        "Play the user's own songs from the memory card: \"metti Caruso di Lucio Dalla\", \"metti "
        "Battisti\", \"metti la playlist Relax\". Fill in only what the user said; with nothing "
        "filled in, all the songs are played. shuffle and repeat as in self.music.mode. K2 stops the music.",
        PropertyList({Property("title", kPropertyTypeString, std::string()),
                      Property("artist", kPropertyTypeString, std::string()),
                      Property("playlist", kPropertyTypeString, std::string()),
                      Property("shuffle", kPropertyTypeString, std::string()),
                      Property("repeat", kPropertyTypeString, std::string())}),
        [](const PropertyList& properties) -> ReturnValue {
            auto text = [&](const char* name) { return properties[name].value<std::string>(); };
            Playlist::Mode mode;
            if (!ReadMode(text("shuffle"), text("repeat"), mode)) {
                return std::string(kBadMode);
            }
            auto result = Play(text("title"), text("artist"), text("playlist"), mode);
            return result.text + (result.ok ? kPlaysAfterwards : " Con self.music.list vedi che cosa c'è.");
        });
    mcp.AddTool("self.music.mode",
        "How the songs of the memory card follow each other. shuffle: \"on\" = random order, \"off\". "
        "repeat: \"one\" = this song again and again, \"all\" = from the start when they are over, "
        "\"off\". Leave empty what the user did not mention.",
        PropertyList({Property("shuffle", kPropertyTypeString, std::string()),
                      Property("repeat", kPropertyTypeString, std::string())}),
        [](const PropertyList& properties) -> ReturnValue {
            Playlist::Mode mode;
            if (!ReadMode(properties["shuffle"].value<std::string>(), properties["repeat"].value<std::string>(),
                          mode)) {
                return std::string(kBadMode);
            }
            auto& app = Application::GetInstance();
            app.SetMusicMode(mode);
            // Asking has interrupted the song, if there was one
            const bool plays = !app.GetMusicState().song.empty() && app.StepMusic(Application::MusicStep::kResume);
            return std::string("Fatto.") + (plays ? kPlaysAfterwards : "");
        });
    static constexpr struct {
        const char *tool, *description;
    } kTools[] = {
        {"self.music.next", "The next song, of the memory card or of the user's phone."},
        {"self.music.previous", "The song before this one, of the memory card or of the user's phone."},
        {"self.music.pause", "Pause the songs of the memory card or of the phone: self.music.resume goes on from the same point."},
        {"self.music.resume",
         "The songs of the memory card or of the user's phone go on. They pause by themselves when the user talks to you: call "
         "this when they must go on, e.g. after changing the volume of the music."},
        {"self.music.stop", "Stop the songs of the memory card or of the phone, also those still to play, and the radio."},
    };
    for (const auto& [tool, description] : kTools) {
        std::string command = tool + strlen("self.music.");
        mcp.AddTool(tool, description, PropertyList(), [command](const PropertyList&) -> ReturnValue {
            auto result = MusicCommand(command, nullptr);
            bool plays = result.ok && command != "pause" && command != "stop";
            return result.text + (plays ? kPlaysAfterwards : "");
        });
    }
    mcp.AddTool("self.audio.stop_in",
        "Switch off the songs or the radio by itself after some minutes, e.g. \"spegni la musica tra mezz'ora\". "
        "0 = no longer.",
        PropertyList({Property("minutes", kPropertyTypeInteger, 0, kMaxStopMinutes)}),
        [](const PropertyList& properties) -> ReturnValue {
            return StopAudioIn(properties["minutes"].value<int>()).text;
        });
    mcp.AddTool("self.music.list",
        "The songs on the memory card, by folder (artist or playlist). Tell the user only the "
        "names that matter for the question.",
        PropertyList(), [](const PropertyList&) -> ReturnValue { return List(); });
}

static std::string Trim(std::string text) {
    text.erase(0, text.find_first_not_of(" \t\r\n"));
    text.erase(text.find_last_not_of(" \t\r\n") + 1);
    return text;
}

void ApplySdSettings() {
    std::lock_guard<std::mutex> lock(mutex_);
    FILE* file = Mount() ? fopen("/sdcard/nexus.txt", "r") : nullptr;
    if (file == nullptr) {
        return;
    }
    char buffer[256];
    uint32_t crc = 0;
    while (fgets(buffer, sizeof(buffer), file) != nullptr) {
        crc = esp_rom_crc32_le(crc, (const uint8_t*)buffer, strlen(buffer));
    }
    Settings applied("nexus", true);
    if (applied.GetInt("card_crc") == (int32_t)crc) {  // or it would undo what was changed since
        fclose(file);
        return;
    }
    rewind(file);

    std::string wifi, password;
    while (fgets(buffer, sizeof(buffer), file) != nullptr) {
        std::string line = buffer;
        if (line.compare(0, 3, "\xEF\xBB\xBF") == 0) {
            line.erase(0, 3);  // the mark Notepad puts at the start of the file
        }
        size_t equals = line.find('=');
        if (equals == std::string::npos || Trim(line)[0] == '#') {
            continue;
        }
        std::string name = Trim(line.substr(0, equals)), value = Trim(line.substr(equals + 1));
        if (value.empty()) {
            continue;
        }
        if (strcasecmp(name.c_str(), "wifi") == 0) {
            wifi = value;
        } else if (strcasecmp(name.c_str(), "password") == 0) {
            password = value;
        } else if (strcasecmp(name.c_str(), "volume") == 0) {
            Settings audio("audio", true);
            audio.SetInt("output_volume", std::clamp(atoi(value.c_str()), 0, 100));
            audio.SetInt("day_volume", -1);  // the night would bring the old one back
        } else if (strcasecmp(name.c_str(), "server") == 0) {
            // The address as people know it: the page the board asks for is added here
            if (value.find("://") == std::string::npos) {
                value = "https://" + value;
            }
            if (value.find("/ota", value.find("://") + 3) == std::string::npos) {
                value += value.back() == '/' ? "xiaozhi/ota/" : "/xiaozhi/ota/";
            } else if (value.ends_with("/ota")) {
                value += '/';  // the server knows the page only with it
            }
            if (!Ota::IsValidUrl(value)) {
                ESP_LOGW(TAG, "nexus.txt: the server address is not valid");
                continue;
            }
            Settings("wifi", true).SetString("ota_url", value);
        } else {
            ESP_LOGW(TAG, "nexus.txt: unknown setting %s", name.c_str());
            continue;
        }
        ESP_LOGI(TAG, "nexus.txt: %s applied", name.c_str());  // never the value: it may be a password
    }
    fclose(file);
    auto& networks = SsidManager::GetInstance();
    const auto& saved = networks.GetSsidList();
    bool known = std::any_of(saved.begin(), saved.end(),
                             [&](const SsidItem& item) { return item.ssid == wifi; });
    // Without a password: an open network, unless it is saved already (the guide says to delete it)
    if (!wifi.empty() && (!password.empty() || !known)) {
        networks.AddSsid(wifi, password);
    }
    applied.SetInt("card_crc", (int32_t)crc);
}
