#include "sd_card.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <string_view>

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

#define TAG "SdCard"

static constexpr const char* kMountPoint = "/sdcard";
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

// With mutex_ held and the card mounted
static void ReadSongs() {
    if (!songs_read_) {
        AddFolder(std::string(kMountPoint) + "/Musica", 0);
        songs_read_ = true;
        ESP_LOGI(TAG, "%d songs", (int)std::count(songs_.begin(), songs_.end(), '\n'));
    }
}

template <typename Callback>
static void ForEachSong(Callback callback) {
    for (size_t start = 0, end; (end = songs_.find('\n', start)) != std::string::npos; start = end + 1) {
        callback(std::string_view(songs_).substr(start, end - start));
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

static ReturnValue Play(const std::string& title, const std::string& artist, const std::string& playlist) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!Mount()) {
        return std::string(kNoCard);
    }
    ReadSongs();
    if (songs_.empty()) {
        return std::string("La microSD c'è, ma nella cartella Musica non ci sono file MP3.");
    }
    std::deque<std::string> queue;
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
                queue.emplace_back(best);
                break;
            }
        }
    }
    if (queue.empty() && (title.empty() || (artist.empty() && playlist.empty()))) {
        // An artist or a playlist, also when the assistant took its name for a title
        ForEachSong([&](std::string_view path) {
            if (Matches(path, artist) && Matches(FolderOf(path), playlist) && Matches(path, title)) {
                queue.emplace_back(path);
            }
        });
        std::shuffle(queue.begin(), queue.end(), std::minstd_rand(esp_random()));
    }
    if (queue.empty()) {
        return std::string("Non trovata sulla microSD. Con self.music.list vedi che cosa c'è.");
    }
    std::string reply = "Trovata: " + std::string(FolderOf(queue[0])) + ", " + std::string(TitleOf(queue[0]));
    if (queue.size() > 1) {
        reply = std::to_string(queue.size()) + " canzoni in ordine casuale";
    }
    Application::GetInstance().PlayMusic(std::move(queue));
    return reply + ". Parte appena finisci di parlare: rispondi con pochissime parole e senza domande.";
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
        "filled in, all the songs are played in random order. K2 stops the music.",
        PropertyList({Property("title", kPropertyTypeString, std::string()),
                      Property("artist", kPropertyTypeString, std::string()),
                      Property("playlist", kPropertyTypeString, std::string())}),
        [](const PropertyList& properties) -> ReturnValue {
            return Play(properties["title"].value<std::string>(), properties["artist"].value<std::string>(),
                        properties["playlist"].value<std::string>());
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
            Settings("audio", true).SetInt("output_volume", std::clamp(atoi(value.c_str()), 0, 100));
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
