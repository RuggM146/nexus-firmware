#ifndef SLEEP_SOUNDS_H
#define SLEEP_SOUNDS_H

#include "board_doc.h"
#include "notify/sleep_sound.h"

// Rain, waves and soft noise to fall asleep. They are a song of the music player: keys, wake word,
// alarms and "switch off in" find it like any other.

void AddSleepTool();
// The same for the panel: play {sound, minutes}, stop
Result SleepCommand(const std::string& command, const cJSON* args);
// "/sleep/rain/30" -> "Pioggia"
std::string SleepSoundName(const std::string& path);

#endif  // SLEEP_SOUNDS_H
