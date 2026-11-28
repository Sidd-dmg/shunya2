#ifndef GATEWAY_STORED_DATA_CHECK_H
#define GATEWAY_STORED_DATA_CHECK_H

/* What counts as believable data read back from EEPROM. Pure checks, tested by
 * the static_asserts below on every build. A comparison with NaN is false, so
 * each range test also rejects NaN and infinity (the compiler cannot assert the
 * NaN case at build time). */

#include <stdint.h>

/* Rules built without a temperature condition store -999 and 999. */
constexpr bool storedRuleBoundValid(float value) {
    return value >= -1000.0f && value <= 1000.0f;
}

constexpr bool storedFlagValid(uint8_t value) { return value <= 1; }

/* 0xFF is an erased byte: blank, not damaged. */
constexpr bool storedSwitchValid(uint8_t value) { return value <= 1 || value == 0xFF; }

constexpr bool storedRuleValid(uint8_t node, uint8_t relay, uint8_t enabled, uint8_t useTemp,
                               uint8_t useHum, uint8_t logicOr, float tempMin, float tempMax,
                               float humMin, float humMax, uint8_t maxNodes, uint8_t relays) {
    return node >= 1 && node <= maxNodes && relay >= 1 && relay <= relays &&
           enabled == 1 && storedFlagValid(useTemp) && storedFlagValid(useHum) &&
           storedFlagValid(logicOr) && storedRuleBoundValid(tempMin) &&
           storedRuleBoundValid(tempMax) && storedRuleBoundValid(humMin) &&
           storedRuleBoundValid(humMax);
}

constexpr bool storedTemperatureValid(float value) { return value >= -45.0f && value <= 130.0f; }
constexpr bool storedHumidityValid(float value) { return value >= 0.0f && value <= 100.0f; }
constexpr bool storedBatteryValid(uint8_t value) { return value <= 100 || value == 0xFF; }

static_assert(storedRuleValid(1, 7, 1, 1, 0, 1, 20, 30, 0, 100, 16, 7), "ordinary rule");
static_assert(storedRuleValid(16, 1, 1, 0, 1, 0, -999, 999, 40, 70, 16, 7), "humidity only");
static_assert(!storedRuleValid(0, 1, 1, 1, 0, 1, 20, 30, 0, 100, 16, 7), "node 0");
static_assert(!storedRuleValid(1, 8, 1, 1, 0, 1, 20, 30, 0, 100, 16, 7), "relay 8");
static_assert(!storedRuleValid(1, 1, 0xFF, 1, 0, 1, 20, 30, 0, 100, 16, 7), "erased flag");
static_assert(!storedRuleValid(1, 1, 1, 1, 0, 1, 20, 3.0e30f, 0, 100, 16, 7), "huge");
static_assert(storedTemperatureValid(0) && !storedTemperatureValid(200), "temp");
static_assert(storedHumidityValid(100) && !storedHumidityValid(101), "humidity");
static_assert(storedBatteryValid(0xFF) && !storedBatteryValid(200), "battery");
static_assert(storedSwitchValid(0xFF) && !storedSwitchValid(2), "switch");

#endif
