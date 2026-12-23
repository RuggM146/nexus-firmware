#ifndef REMINDERS_H
#define REMINDERS_H

#include "board_doc.h"

// Reminders that Nexus says at their time, and the dates that come back every year. They are in the
// document (board_doc.h); the voice is the server's, so without it the board only says that there is one.

// Every second, from the task of the alarms, with the clock set. It waits while a reminder is spoken.
void UpdateReminders(int64_t utc, int offset);
void AddReminderTools();

// The same for the voice tools and for the commands of the panel. Without an id: a new one
Result SaveReminder(const cJSON* json);
Result DeleteReminder(int id);
Result SaveDate(const cJSON* json);
Result DeleteDate(int id);

#endif  // REMINDERS_H
