#ifndef NIGHT_H
#define NIGHT_H

// Between two times of the board clock the voice and the music are softer and the lights dimmed or
// off. Alarms and timers stay loud: they set their own volume.

// Every second, with the clock set and no alarm ringing
void UpdateNight();
void AddNightTool();

#endif  // NIGHT_H
