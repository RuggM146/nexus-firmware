#ifndef SD_CARD_H
#define SD_CARD_H

#include <string>

// The memory card: nexus.txt holds emergency settings, the folder Musica the user's songs.

// Reads nexus.txt, if there is one: the values it fills in replace those saved on the board.
// To be called at power-on, before the Wi-Fi starts and the volume is read.
void ApplySdSettings();
// The tools the assistant uses to play the songs
void AddSdMusicTools();
// How many songs the card holds, -1 without a card
int CountSdSongs();
struct SdInfo {
    int songs = -1;
    int free_mb = 0, total_mb = 0;
};
SdInfo ReadSdInfo();
// Nexus/backup.json: a copy of the user's data, if there is a card
void WriteSdBackup(const std::string& json);

#endif
