#include "rtc_clock.h"
#include "waveshare_panel.h"

#include <Arduino.h>
#include <driver/i2c.h>
#include <freertos/FreeRTOS.h>
#include <cstring>
#include <time.h>

/* DS1307 (Maxim datasheet rev 121906).
 *
 * Wiring on the ESP32-S3-Touch-LCD-7: I2C header H1 (VCC, GND, SDA, SCL), which
 * sits behind a level shifter. Jumper H2 must select 5V: the DS1307 needs
 * 4.5-5.5 V and ignores the bus while VCC is below 1.25 x its battery voltage.
 *
 * The chip runs in standard mode only, 100 kHz, while the panel library starts
 * the shared bus at 400 kHz. */

namespace {

/* Shared with the GT911 touch controller and CH422G expander. The driver
 * serialises transactions on the port, so any task may call. */
constexpr i2c_port_t RTC_PORT = I2C_NUM_0;
constexpr int RTC_SDA_GPIO = 8;
constexpr int RTC_SCL_GPIO = 9;
constexpr uint32_t BUS_HZ = 100000;
constexpr uint8_t DS1307_ADDRESS = 0x68;
constexpr TickType_t RTC_TIMEOUT = pdMS_TO_TICKS(50);

/* Registers 00h-06h are the time, 07h is control, 08h-3Fh battery-backed RAM. */
constexpr size_t TIME_BYTES = 7;
constexpr size_t CONTROL_INDEX = 7;
constexpr size_t SIGNATURE_INDEX = 8;
constexpr size_t SIGNATURE_BYTES = 4;
constexpr size_t BLOCK_BYTES = SIGNATURE_INDEX + SIGNATURE_BYTES;
constexpr uint8_t CLOCK_HALT = 0x80;  /* seconds, bit 7 */
constexpr uint8_t TWELVE_HOUR = 0x40; /* hours, bit 6 */

/* Register contents are undefined at first power-up, so a plausible time alone
 * proves nothing. This is written with the time and is lost with the battery. */
constexpr uint8_t SIGNATURE[SIGNATURE_BYTES] = {'S', 'H', 'N', 'Y'};

bool s_bus_ready;
bool s_present;
bool s_reported_unset;

bool slowBusDown() {
    if (s_bus_ready) return true;
    i2c_config_t config = {};
    config.mode = I2C_MODE_MASTER;
    config.sda_io_num = RTC_SDA_GPIO;
    config.scl_io_num = RTC_SCL_GPIO;
    config.sda_pullup_en = GPIO_PULLUP_ENABLE;
    config.scl_pullup_en = GPIO_PULLUP_ENABLE;
    config.master.clk_speed = BUS_HZ;
    /* Touch is read from inside the LVGL task, under this lock. */
    if (!waveshareLvglLock(1000)) return false;
    s_bus_ready = i2c_param_config(RTC_PORT, &config) == ESP_OK;
    waveshareLvglUnlock();
    return s_bus_ready;
}

bool readBlock(uint8_t *out, size_t length) {
    const uint8_t start = 0x00;
    /* One burst: the DS1307 latches the time at the START condition. */
    return i2c_master_write_read_device(RTC_PORT, DS1307_ADDRESS, &start, 1, out, length,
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
    uint8_t seconds = 0;
    const bool present = slowBusDown() && readBlock(&seconds, 1);
    if (present && !s_present) {
        Serial.println("RTC: DS1307 at 0x68, bus 100 kHz");
    } else if (!present) {
        static bool reported;
        if (!reported) {
            Serial.println("RTC: no DS1307 answer at 0x68. Check wiring and that "
                           "jumper H2 selects 5V");
            reported = true;
        }
    }
    s_present = present;
    return present;
}

bool rtcClockRead(uint32_t &utcEpoch) {
    if (!s_present && !rtcClockBegin()) return false;

    uint8_t block[BLOCK_BYTES];
    if (!readBlock(block, sizeof(block))) {
        s_present = false;
        return false;
    }
    if ((block[0] & CLOCK_HALT) || (block[2] & TWELVE_HOUR) ||
        memcmp(block + SIGNATURE_INDEX, SIGNATURE, SIGNATURE_BYTES) != 0) {
        if (!s_reported_unset) {
            Serial.println("RTC: time not set (new chip or flat battery)");
            s_reported_unset = true;
        }
        return false;
    }

    /* seconds, minutes, hours, day of week, date, month, year */
    const uint8_t fields[6] = {block[0], block[1], (uint8_t)(block[2] & 0x3F), block[4],
                               block[5], block[6]};
    for (uint8_t value : fields) {
        if (!bcdValid(value)) return false;
    }
    const int second = fromBcd(fields[0]);
    const int minute = fromBcd(fields[1]);
    const int hour = fromBcd(fields[2]);
    const int day = fromBcd(fields[3]);
    const int month = fromBcd(fields[4]);
    const int year = 2000 + fromBcd(fields[5]);
    if (second > 59 || minute > 59 || hour > 23 || day < 1 || day > 31 ||
        month < 1 || month > 12 || year < 2025) {
        return false;
    }
    utcEpoch = (uint32_t)(daysFromCivil(year, month, day) * 86400 +
                          hour * 3600 + minute * 60 + second);
    return true;
}

bool rtcClockWrite(uint32_t utcEpoch) {
    if (!s_present && !rtcClockBegin()) return false;

    const time_t value = (time_t)utcEpoch;
    struct tm info;
    gmtime_r(&value, &info);
    if (info.tm_year < 125 || info.tm_year > 199) return false; /* 2025..2099 */

    /* Register address, then everything in one burst: writing the seconds
     * restarts the divider, and the rest must follow within a second. CH = 0
     * starts the oscillator and bit 6 of the hours = 0 selects 24-hour. */
    uint8_t message[1 + BLOCK_BYTES] = {0x00};
    uint8_t *block = message + 1;
    block[0] = toBcd(info.tm_sec);
    block[1] = toBcd(info.tm_min);
    block[2] = toBcd(info.tm_hour);
    block[3] = (uint8_t)(info.tm_wday + 1); /* 1-7 */
    block[4] = toBcd(info.tm_mday);
    block[5] = toBcd(info.tm_mon + 1);
    block[6] = toBcd(info.tm_year - 100);
    block[CONTROL_INDEX] = 0x00; /* square-wave output off */
    memcpy(block + SIGNATURE_INDEX, SIGNATURE, SIGNATURE_BYTES);
    static_assert(CONTROL_INDEX == TIME_BYTES, "control follows the time");

    const bool written = i2c_master_write_to_device(RTC_PORT, DS1307_ADDRESS, message,
                                                    sizeof(message), RTC_TIMEOUT) == ESP_OK;
    if (written) s_reported_unset = false;
    return written;
}
