#ifndef SHUNYA_DISPLAY_RTC_CLOCK_H
#define SHUNYA_DISPLAY_RTC_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

/* The battery-backed RTC on the panel's I2C bus. It keeps UTC.
 * DS1307 only; see rtc_clock.cpp for wiring. */

/* Call after the panel has installed the I2C driver. Slows the bus to 100 kHz. */
bool rtcClockBegin();
/* False if there is no RTC, the bus fails, or the RTC lost its time. */
bool rtcClockRead(uint32_t &utcEpoch);
bool rtcClockWrite(uint32_t utcEpoch);

#endif
