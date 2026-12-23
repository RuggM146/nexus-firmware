#ifndef RTC_CLOCK_H
#define RTC_CLOCK_H

#include <driver/i2c_master.h>
#include <sys/time.h>

#include <cstdint>

// The PCF85063 clock chip keeps the time while the board is off (with a battery): the alarms ring
// after a power cut even without the server. Like the board clock, it holds local time.

// At boot, before the alarms: sets the board clock from the chip, if the chip knows the time
void StartRtc(i2c_master_bus_handle_t bus);
// The time from the server, local, and its minutes ahead of UTC: for the board clock and for the chip
void SetClock(const timeval& time, int offset);
// The board clock and its offset (see alarm_rules.h). It is this that moves the clock when summer time
// begins or ends, also if the board was off: to be called often.
int64_t ClockNow(int& offset);
// The offset before the first ClockNow is the one the board was switched off with
int ClockOffset();
bool ClockIsSet();
// Who set the clock: "server", "rtc" or "none"
const char* ClockSource();

#endif  // RTC_CLOCK_H
