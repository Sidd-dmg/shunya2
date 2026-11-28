#include "time_service.h"
#include "app_state.h"
#include "config.h"
#include "display_link.h"
#include "diagnostics.h"
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <sys/time.h>
#include <time.h>

namespace {

constexpr uint32_t EPOCH_MIN = 1735689600UL; /* 2025-01-01 */
constexpr uint32_t EPOCH_MAX = 4102444799UL; /* 2099-12-31, the RTC's limit */
constexpr uint32_t NTP_UNIX_DELTA = 2208988800UL;
constexpr uint32_t ASK_WHEN_INVALID_MS = 5000UL;
constexpr uint32_t ASK_WHEN_VALID_MS = 60000UL;
constexpr uint32_t NTP_RETRY_MS = 60000UL;
constexpr uint32_t NTP_REPLY_MS = 5000UL;

std::atomic<bool> s_valid{false};
std::atomic<uint32_t> s_lastReportMs{0};
uint32_t s_lastAskMs;
WiFiUDP s_udp;
bool s_waitingNtp;
uint32_t s_ntpSentMs;
uint32_t s_nextNtpMs;

bool plausible(uint32_t utc) {
    return utc >= EPOCH_MIN && utc <= EPOCH_MAX;
}

}  // namespace

void timeServiceBegin(void) {
    /* POSIX offsets are inverted: IST (UTC+5:30) is written as -5:30. */
    const long offset = GMT_OFFSET_SEC + DAYLIGHT_OFFSET_SEC;
    char tz[24];
    snprintf(tz, sizeof(tz), "LCL%c%ld:%02ld", offset >= 0 ? '-' : '+',
             labs(offset) / 3600, (labs(offset) % 3600) / 60);
    setenv("TZ", tz, 1);
    tzset();
}

void timeServiceTick(void) {
    const uint32_t now = millis();
    const uint32_t period = s_valid.load() ? ASK_WHEN_VALID_MS : ASK_WHEN_INVALID_MS;
    if (s_lastAskMs == 0 || now - s_lastAskMs >= period) {
        s_lastAskMs = now;
        displayRequestRtcTime();
    }
}

void timeOnRtcReport(bool valid, uint32_t utcEpoch) {
    if (!valid || !plausible(utcEpoch)) {
        diagnosticsLog("time", "RTC reports no usable time");
        return;
    }
    const time_t current = time(nullptr);
    if (!s_valid.load() || llabs((long long)current - (long long)utcEpoch) > 1) {
        const struct timeval tv = {(time_t)utcEpoch, 0};
        settimeofday(&tv, nullptr);
        diagnosticsLog("time", "clock set from RTC");
    }
    s_lastReportMs.store(millis());
    s_valid.store(true);
    timeSync = true;
}

bool timeWriteRtc(uint32_t utcEpoch) {
    if (!plausible(utcEpoch)) return false;
    displaySetRtcTime(utcEpoch);
    return true;
}

bool timeParseLocal(const char *text, uint32_t *utcEpoch) {
    int year, month, day, hour, minute, second = 0;
    if (!text || !utcEpoch ||
        sscanf(text, "%d-%d-%d %d:%d:%d", &year, &month, &day, &hour, &minute, &second) < 5) {
        return false;
    }
    if (year < 2025 || year > 2099 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        return false;
    }
    struct tm info = {};
    info.tm_year = year - 1900;
    info.tm_mon = month - 1;
    info.tm_mday = day;
    info.tm_hour = hour;
    info.tm_min = minute;
    info.tm_sec = second;
    info.tm_isdst = 0;
    const time_t value = mktime(&info);
    /* mktime would silently turn 31 February into March. */
    if (value <= 0 || info.tm_mday != day || info.tm_mon != month - 1) return false;
    *utcEpoch = (uint32_t)value;
    return true;
}

bool timeIsValid(void) {
    return s_valid.load();
}

int timeMinuteOfDay(void) {
    if (!s_valid.load()) return -1;
    const time_t now = time(nullptr);
    struct tm info;
    localtime_r(&now, &info);
    return info.tm_hour * 60 + info.tm_min;
}

uint32_t timeSecondsSinceRtc(void) {
    return s_valid.load() ? (millis() - s_lastReportMs.load()) / 1000UL : UINT32_MAX;
}

void timeServiceNtpTick(void) {
    if (WiFi.status() != WL_CONNECTED) {
        return;
    }
    const uint32_t now = millis();
    if (!s_waitingNtp) {
        if (s_nextNtpMs != 0 && (int32_t)(now - s_nextNtpMs) < 0) return;
        s_nextNtpMs = now + NTP_RETRY_MS;
        IPAddress server;
        if (!WiFi.hostByName(NTP_SERVER, server) || !s_udp.begin(2390)) return;
        uint8_t packet[48] = {0};
        packet[0] = 0x1B; /* version 3, client */
        if (s_udp.beginPacket(server, 123) && s_udp.write(packet, sizeof(packet)) &&
            s_udp.endPacket()) {
            s_waitingNtp = true;
            s_ntpSentMs = now;
        } else {
            s_udp.stop();
        }
        return;
    }
    if (s_udp.parsePacket() >= 48) {
        uint8_t packet[48];
        s_udp.read(packet, sizeof(packet));
        s_udp.stop();
        s_waitingNtp = false;
        const uint32_t seconds = ((uint32_t)packet[40] << 24) | ((uint32_t)packet[41] << 16) |
                                 ((uint32_t)packet[42] << 8) | (uint32_t)packet[43];
        if ((packet[0] & 0x07) == 4 && packet[1] != 0 && seconds > NTP_UNIX_DELTA &&
            timeWriteRtc(seconds - NTP_UNIX_DELTA)) {
            s_nextNtpMs = now + NTP_SYNC_INTERVAL_MS;
            diagnosticsLog("time", "NTP time sent to RTC");
        }
    } else if (now - s_ntpSentMs >= NTP_REPLY_MS) {
        s_udp.stop();
        s_waitingNtp = false;
    }
}
