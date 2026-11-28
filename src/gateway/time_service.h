#ifndef GATEWAY_TIME_SERVICE_H
#define GATEWAY_TIME_SERVICE_H

#include <stdint.h>
#include <stdbool.h>

/* The gateway clock is set only from the RTC on the HMI. MQTT and NTP never set
 * it directly: they write the RTC, and the value comes back from the RTC. */

void timeServiceBegin(void);
/* modeTask: asks the HMI for the RTC time when due. */
void timeServiceTick(void);
/* mqttTask: when online, asks NTP for the time and forwards it to the RTC. */
void timeServiceNtpTick(void);
/* displayRxTask: the HMI's answer. */
void timeOnRtcReport(bool valid, uint32_t utcEpoch);
/* Writes the RTC. Returns false for an implausible time. */
bool timeWriteRtc(uint32_t utcEpoch);
/* "YYYY-MM-DD HH:MM:SS" in local time. Returns false if it is not a real time. */
bool timeParseLocal(const char *text, uint32_t *utcEpoch);
/* True once the RTC has been read since boot. */
bool timeIsValid(void);
/* Minutes after local midnight, or -1 without a valid time. */
int timeMinuteOfDay(void);
/* Seconds since the RTC last answered, or UINT32_MAX. */
uint32_t timeSecondsSinceRtc(void);

#endif
