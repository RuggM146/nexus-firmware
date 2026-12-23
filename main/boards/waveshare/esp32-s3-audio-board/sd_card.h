#ifndef SD_CARD_H
#define SD_CARD_H

#include <string>

#include "board_doc.h"

// The memory card: nexus.txt holds emergency settings, the folder Musica the user's songs.

// Reads nexus.txt, if there is one: the values it fills in replace those saved on the board.
// To be called at power-on, before the Wi-Fi starts and the volume is read.
void ApplySdSettings();
// The tools the assistant uses to play the songs
void AddSdMusicTools();
// The same for the panel: play, next, previous, pause, resume, stop, mode
Result MusicCommand(const std::string& command, const cJSON* args);
// Switches off the songs and the radio after these minutes, 0 = no longer
Result StopAudioIn(int minutes);
// "Lucio Dalla - Caruso": the artist is the folder, unless the file name has it already
std::string SongName(const std::string& path);
// How many songs the card holds, -1 without a card
int CountSdSongs();
struct SdInfo {
    int songs = -1;
    int free_mb = 0, total_mb = 0;
};
SdInfo ReadSdInfo();
// Nexus/backup.json: a copy of the user's data, if there is a card
void WriteSdBackup(const std::string& json);
void EraseSdBackup();
// The path of a song by its title, artist or playlist, "" = any: one at random if there are more.
// "" if there is none. The first time it reads the whole card, which takes seconds.
std::string FindSong(const std::string& name);
// For the answer of a tool that starts a sound
static constexpr const char* kPlaysAfterwards =
    " Parte appena finisci di parlare: rispondi con pochissime parole e senza domande.";

#endif
