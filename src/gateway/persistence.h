#ifndef GATEWAY_PERSISTENCE_H
#define GATEWAY_PERSISTENCE_H

#include <stdint.h>

void persistenceBegin(void);
void loadNodesFromEEPROM(void);
void saveNodesToEEPROM(void);
void loadConfigFromEEPROM(void);
void saveModeConfig(void);
void saveManualModeConfig(void);
void loadManualModeConfig(void);
void saveAutomationConfig(void);
void loadAutomationConfig(void);
void saveQueueConfig(void);
void loadQueueConfig(void);
void saveHybridConfig(void);
void loadHybridConfig(void);
void saveSensorSleep(void);
void loadSensorSleep(void);
void applySensorSleep(uint16_t seconds);
void initializeAutomationRules(void);
void initializeQueueConfig(void);
void eepromFlushAll(void);
/* Erases mode, relay states, rules, schedule, Hybrid map and sleep interval.
 * Paired sensors are kept. */
void persistenceFlushSettings(void);

/* What this boot had to reset, as bits, so the server knows to resend. */
#define STORAGE_RESET_MODE          0x01
#define STORAGE_RESET_RELAY_STATES  0x02
#define STORAGE_RESET_RULES         0x04
#define STORAGE_RESET_SLEEP         0x08
#define STORAGE_RESET_SENSORS       0x10
#define STORAGE_RESET_CRASH_LOOP    0x20
uint8_t persistenceRepairs(void);

#endif
