#ifndef ALARMS_H
#define ALARMS_H

#include "board_doc.h"

// Alarms and timers live on the board, so they ring even while the server sleeps. The alarms are in
// the document (board_doc.h), the timers in NVS. Times are on the board clock, which holds local time.

void StartAlarms();

// K2 during the light before a gradual alarm: puts out the light only, the alarm rings all the same.
// false = there is no light
bool PutOutDawn();

// Loud or soft for a while; the user's volume stays saved. With `keep_keys` a volume chosen with the keys
// meanwhile stays: not after an alarm, or softening the ring would leave Nexus at 90 for good
class VolumeForNow {
public:
    VolumeForNow(int volume, bool keep_keys);
    ~VolumeForNow();
    // The same for the next step of a volume that grows, unless the keys have chosen another
    void Set(int volume);

private:
    int saved_, now_;
    bool keep_keys_;
};

void WaitForSilence();

// The same for the voice tools and for the commands of the panel
Result SaveAlarm(const cJSON* json);  // without an id: a new one
Result DeleteAlarm(int id);

#endif  // ALARMS_H
