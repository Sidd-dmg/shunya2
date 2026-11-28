#ifndef SHUNYA_DISPLAY_RTC_CLOCK_H
#define SHUNYA_DISPLAY_RTC_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

/* The battery-backed RTC on the panel's I2C bus. It keeps UTC.
 * Supports PCF85063A (0x51) and DS3231 / DS1307 (0x68). */

/* Call after the panel has installed the I2C driver. */
bool rtcClockBegin();
/* False if there is no RTC, the bus fails, or the RTC lost its time. */
bool rtcClockRead(uint32_t &utcEpoch);
bool rtcClockWrite(uint32_t utcEpoch);

#endif
