#ifndef RTC_CLOCK_H
#define RTC_CLOCK_H

#include <driver/i2c_master.h>

// The PCF85063 clock chip keeps the time while the board is off (with a battery): the alarms ring
// after a power cut even without the server. Like the board clock, it holds local time.

// At boot, before the alarms: sets the board clock from the chip, if the chip knows the time
void StartRtc(i2c_master_bus_handle_t bus);
// The server has just set the board clock: the chip learns it
void SaveClockToRtc();
bool ClockIsSet();
// Who set the clock: "server", "rtc" or "none"
const char* ClockSource();

#endif  // RTC_CLOCK_H
