#ifndef SD_CARD_H
#define SD_CARD_H

// The memory card: nexus.txt holds emergency settings, the folder Musica the user's songs.

// Reads nexus.txt, if there is one: the values it fills in replace those saved on the board.
// To be called at power-on, before the Wi-Fi starts and the volume is read.
void ApplySdSettings();
// The tools the assistant uses to play the songs
void AddSdMusicTools();
// How many songs the card holds, -1 without a card
int CountSdSongs();

#endif
