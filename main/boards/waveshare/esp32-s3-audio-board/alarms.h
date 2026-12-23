#ifndef ALARMS_H
#define ALARMS_H

#include "board_doc.h"

// Alarms and timers live on the board, so they ring even while the server sleeps. The alarms are in
// the document (board_doc.h), the timers in NVS. Times are on the board clock, which holds local time.

void StartAlarms();

// The same for the voice tools and for the commands of the panel
Result SaveAlarm(const cJSON* json);  // without an id: a new one
Result DeleteAlarm(int id);

#endif  // ALARMS_H
