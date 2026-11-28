#include "crash_recovery.h"
#include "persistence.h"
#include <Arduino.h>
#include <esp_attr.h>
#include <esp_system.h>

namespace {

constexpr uint32_t MARK = 0x53484E59UL;
constexpr uint32_t CRASH_LIMIT = 3;
constexpr uint32_t STABLE_AFTER_MS = 120000UL;

/* RTC memory survives a panic or watchdog reset, not a power cut, and costs no
 * flash wear. MARK tells a kept count from power-on garbage. */
RTC_NOINIT_ATTR uint32_t s_mark;
RTC_NOINIT_ATTR uint32_t s_crashes;

bool isCrash(esp_reset_reason_t reason) {
    /* Not brownout: a weak supply is no reason to erase settings. */
    return reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
           reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT;
}

}  // namespace

void crashRecoveryCheck(void) {
    if (s_mark != MARK || !isCrash(esp_reset_reason())) {
        s_mark = MARK;
        s_crashes = 0;
        return;
    }
    s_crashes++;
    Serial.printf("Restarted after a crash (%lu in a row)\n", (unsigned long)s_crashes);
    if (s_crashes >= CRASH_LIMIT) {
        s_crashes = 0;
        Serial.println("Crash loop: erasing stored settings");
        persistenceFlushSettings();
    }
}

void crashRecoveryTick(void) {
    if (s_crashes != 0 && millis() >= STABLE_AFTER_MS) {
        s_crashes = 0;
    }
}
