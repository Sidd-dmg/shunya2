#ifndef SHUNYA_SCHEDULE_LOGIC_H
#define SHUNYA_SCHEDULE_LOGIC_H

/* Pure rules for the daily relay schedule and Hybrid relay ownership, shared by
 * the gateway and the HMI. The static_asserts at the end are the tests: every
 * firmware build runs them. */

#include <stdint.h>

#define SCHEDULE_MINUTES_PER_DAY 1440u

/* On from onMin up to, but not including, offMin. offMin below onMin crosses
 * midnight. Equal values are rejected when a schedule is accepted. */
constexpr bool scheduleWindowActive(uint16_t onMin, uint16_t offMin, uint16_t nowMin) {
    return onMin < offMin ? (nowMin >= onMin && nowMin < offMin)
         : onMin > offMin ? (nowMin >= onMin || nowMin < offMin)
         : false;
}

constexpr bool scheduleWindowValid(uint16_t onMin, uint16_t offMin) {
    return onMin < SCHEDULE_MINUTES_PER_DAY && offMin < SCHEDULE_MINUTES_PER_DAY &&
           onMin != offMin;
}

constexpr uint16_t scheduleWindowLength(uint16_t onMin, uint16_t offMin) {
    return (uint16_t)((offMin + SCHEDULE_MINUTES_PER_DAY - onMin) % SCHEDULE_MINUTES_PER_DAY);
}

constexpr bool scheduleIsDigit(char c) { return c >= '0' && c <= '9'; }

/* Written as single expressions because the gateway builds as C++11. */
constexpr int scheduleClock(int hour, int minute) {
    return (hour <= 23 && minute <= 59) ? hour * 60 + minute : -1;
}

constexpr int scheduleParseMinutes(const char *text, int hour) {
    return (text[0] == ':' && scheduleIsDigit(text[1]) && scheduleIsDigit(text[2]) && text[3] == '\0')
               ? scheduleClock(hour, (text[1] - '0') * 10 + (text[2] - '0'))
               : -1;
}

/* "H:MM" or "HH:MM", 24-hour. Returns minutes after midnight, or -1. */
constexpr int scheduleParseTime(const char *text) {
    return (!text || !scheduleIsDigit(text[0])) ? -1
         : scheduleIsDigit(text[1])
               ? scheduleParseMinutes(text + 2, (text[0] - '0') * 10 + (text[1] - '0'))
               : scheduleParseMinutes(text + 1, text[0] - '0');
}

/* A relay may belong to Automation or to the queue, never both. */
constexpr bool hybridOwnershipValid(uint8_t autoMask, uint8_t queueMask, uint8_t allMask) {
    return (autoMask & queueMask) == 0 && ((autoMask | queueMask) & (uint8_t)~allMask) == 0;
}

constexpr uint8_t hybridManualMask(uint8_t autoMask, uint8_t queueMask, uint8_t allMask) {
    return (uint8_t)(allMask & (uint8_t)~(autoMask | queueMask));
}

static_assert(scheduleWindowActive(1080, 1330, 1080), "starts on the on-minute");
static_assert(scheduleWindowActive(1080, 1330, 1329), "runs to the minute before off");
static_assert(!scheduleWindowActive(1080, 1330, 1330), "off at the off-minute");
static_assert(!scheduleWindowActive(1080, 1330, 1079), "not before on");
static_assert(scheduleWindowActive(1380, 120, 1439), "overnight, before midnight");
static_assert(scheduleWindowActive(1380, 120, 0), "overnight, at midnight");
static_assert(!scheduleWindowActive(1380, 120, 120), "overnight, off-minute");
static_assert(!scheduleWindowActive(1380, 120, 700), "overnight, midday");
static_assert(!scheduleWindowActive(600, 600, 600), "empty window never runs");
static_assert(!scheduleWindowValid(600, 600) && !scheduleWindowValid(0, 1440), "bounds");
static_assert(scheduleWindowLength(1380, 120) == 180, "overnight length");
static_assert(scheduleParseTime("22:10") == 1330, "10:10 pm");
static_assert(scheduleParseTime("0:00") == 0 && scheduleParseTime("23:59") == 1439, "limits");
static_assert(scheduleParseTime("24:00") == -1 && scheduleParseTime("12:60") == -1, "range");
static_assert(scheduleParseTime("10:10pm") == -1 && scheduleParseTime("1010") == -1, "format");
static_assert(scheduleParseTime("") == -1 && scheduleParseTime(":10") == -1, "empty");
static_assert(hybridOwnershipValid(0x0C, 0x70, 0x7F), "disjoint");
static_assert(!hybridOwnershipValid(0x04, 0x04, 0x7F), "overlap");
static_assert(!hybridOwnershipValid(0x80, 0, 0x7F), "unknown relay");
static_assert(hybridManualMask(0x0C, 0x70, 0x7F) == 0x03, "remainder is manual");

#endif
