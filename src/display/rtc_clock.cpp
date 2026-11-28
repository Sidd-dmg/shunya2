#include "rtc_clock.h"

#include <Arduino.h>
#include <driver/i2c.h>
#include <freertos/FreeRTOS.h>
#include <time.h>

namespace {

/* Shared with the GT911 touch controller and CH422G expander (SDA 8, SCL 9).
 * The driver serialises transactions on the port, so any task may call. */
constexpr i2c_port_t RTC_PORT = I2C_NUM_0;
constexpr uint8_t PCF85063_ADDRESS = 0x51;
constexpr uint8_t DS3231_ADDRESS = 0x68;
constexpr TickType_t RTC_TIMEOUT = pdMS_TO_TICKS(50);

enum class Chip : uint8_t { none, pcf85063, ds3231 };
Chip s_chip = Chip::none;

bool readRegisters(uint8_t address, uint8_t reg, uint8_t *out, size_t length) {
    return i2c_master_write_read_device(RTC_PORT, address, &reg, 1, out, length,
                                        RTC_TIMEOUT) == ESP_OK;
}

bool writeRegisters(uint8_t address, uint8_t reg, const uint8_t *data, size_t length) {
    uint8_t buffer[8];
    if (length + 1 > sizeof(buffer)) return false;
    buffer[0] = reg;
    memcpy(buffer + 1, data, length);
    return i2c_master_write_to_device(RTC_PORT, address, buffer, length + 1,
                                      RTC_TIMEOUT) == ESP_OK;
}

constexpr bool bcdValid(uint8_t value) { return (value & 0x0F) <= 9 && (value >> 4) <= 9; }
constexpr int fromBcd(uint8_t value) { return (value >> 4) * 10 + (value & 0x0F); }
constexpr uint8_t toBcd(int value) { return (uint8_t)(((value / 10) << 4) | (value % 10)); }

/* Days since 1970-01-01, for years 2000 and later. */
constexpr int64_t daysFromCivil(int year, int month, int day) {
    const int y = month <= 2 ? year - 1 : year;
    const int era = y / 400;
    const int yearOfEra = y - era * 400;
    const int dayOfYear = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const int dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
    return (int64_t)era * 146097 + dayOfEra - 719468;
}

static_assert(daysFromCivil(1970, 1, 1) == 0, "epoch");
static_assert(daysFromCivil(2000, 3, 1) == 11017, "after a leap day");
static_assert(daysFromCivil(2025, 1, 1) * 86400 == 1735689600, "known timestamp");
static_assert(fromBcd(toBcd(59)) == 59 && toBcd(23) == 0x23, "BCD");

}  // namespace

bool rtcClockBegin() {
    uint8_t probe = 0;
    if (readRegisters(PCF85063_ADDRESS, 0x00, &probe, 1)) {
        s_chip = Chip::pcf85063;
        /* 24-hour mode, oscillator running. */
        const uint8_t control = (uint8_t)(probe & ~0x22);
        if (control != probe) writeRegisters(PCF85063_ADDRESS, 0x00, &control, 1);
        Serial.println("RTC: PCF85063 at 0x51");
    } else if (readRegisters(DS3231_ADDRESS, 0x00, &probe, 1)) {
        s_chip = Chip::ds3231;
        Serial.println("RTC: DS3231/DS1307 at 0x68");
    } else {
        s_chip = Chip::none;
        Serial.println("RTC: none found at 0x51 or 0x68");
    }
    return s_chip != Chip::none;
}

bool rtcClockRead(uint32_t &utcEpoch) {
    if (s_chip == Chip::none && !rtcClockBegin()) return false;

    uint8_t raw[7];
    int second, minute, hour, day, month, year;
    if (s_chip == Chip::pcf85063) {
        if (!readRegisters(PCF85063_ADDRESS, 0x04, raw, sizeof(raw))) return false;
        if (raw[0] & 0x80) return false; /* oscillator stopped: time was lost */
        const uint8_t fields[6] = {(uint8_t)(raw[0] & 0x7F), (uint8_t)(raw[1] & 0x7F),
                                   (uint8_t)(raw[2] & 0x3F), (uint8_t)(raw[3] & 0x3F),
                                   (uint8_t)(raw[5] & 0x1F), raw[6]};
        for (uint8_t value : fields) {
            if (!bcdValid(value)) return false;
        }
        second = fromBcd(fields[0]);
        minute = fromBcd(fields[1]);
        hour = fromBcd(fields[2]);
        day = fromBcd(fields[3]);
        month = fromBcd(fields[4]);
        year = 2000 + fromBcd(fields[5]);
    } else {
        uint8_t status = 0;
        if (!readRegisters(DS3231_ADDRESS, 0x00, raw, sizeof(raw)) ||
            !readRegisters(DS3231_ADDRESS, 0x0F, &status, 1)) {
            return false;
        }
        /* DS3231 oscillator-stop flag, DS1307 clock-halt bit, 12-hour mode. */
        if ((status & 0x80) || (raw[0] & 0x80) || (raw[2] & 0x40)) return false;
        const uint8_t fields[6] = {raw[0], raw[1], (uint8_t)(raw[2] & 0x3F), raw[4],
                                   (uint8_t)(raw[5] & 0x1F), raw[6]};
        for (uint8_t value : fields) {
            if (!bcdValid(value)) return false;
        }
        second = fromBcd(fields[0]);
        minute = fromBcd(fields[1]);
        hour = fromBcd(fields[2]);
        day = fromBcd(fields[3]);
        month = fromBcd(fields[4]);
        year = 2000 + fromBcd(fields[5]);
    }
    if (second > 59 || minute > 59 || hour > 23 || day < 1 || day > 31 ||
        month < 1 || month > 12 || year < 2025) {
        return false;
    }
    utcEpoch = (uint32_t)(daysFromCivil(year, month, day) * 86400 +
                          hour * 3600 + minute * 60 + second);
    return true;
}

bool rtcClockWrite(uint32_t utcEpoch) {
    if (s_chip == Chip::none && !rtcClockBegin()) return false;

    const time_t value = (time_t)utcEpoch;
    struct tm info;
    gmtime_r(&value, &info);
    if (info.tm_year < 125 || info.tm_year > 199) return false; /* 2025..2099 */

    const uint8_t second = toBcd(info.tm_sec);
    const uint8_t minute = toBcd(info.tm_min);
    const uint8_t hour = toBcd(info.tm_hour);
    const uint8_t day = toBcd(info.tm_mday);
    const uint8_t month = toBcd(info.tm_mon + 1);
    const uint8_t year = toBcd(info.tm_year - 100);
    if (s_chip == Chip::pcf85063) {
        /* seconds, minutes, hours, days, weekdays, months, years */
        const uint8_t data[7] = {second, minute, hour, day, (uint8_t)info.tm_wday, month, year};
        return writeRegisters(PCF85063_ADDRESS, 0x04, data, sizeof(data));
    }
    /* seconds, minutes, hours, weekday (1-7), date, month, year */
    const uint8_t data[7] = {second, minute, hour, (uint8_t)(info.tm_wday + 1), day, month, year};
    if (!writeRegisters(DS3231_ADDRESS, 0x00, data, sizeof(data))) return false;
    uint8_t status = 0;
    if (!readRegisters(DS3231_ADDRESS, 0x0F, &status, 1)) return false;
    status &= (uint8_t)~0x80; /* the time is trustworthy again */
    return writeRegisters(DS3231_ADDRESS, 0x0F, &status, 1);
}
