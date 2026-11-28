#ifndef GATEWAY_MODE_ENGINE_H
#define GATEWAY_MODE_ENGINE_H

#include <stdint.h>
#include <stdbool.h>

void runAutomationMode(void);
void runQueueMode(void);
void runHybridMode(void);
void transitionToMode(uint8_t newMode);
/* Relays the schedule wants on right now. */
uint8_t scheduleRelayMask(void);
/* Relays the user may switch in the current mode. */
uint8_t userRelayMask(void);
void saveUserRelayStates(void);
void allRelaysOff(void);
bool applyHybridOwnership(uint8_t autoMask, uint8_t queueMask);
uint8_t automationReleaseMask(void);
void applyAutomationRelease(uint8_t mask);
void pauseQueue(void);
void resumeQueue(void);
void modeTask(void *pvParameters);
void sensorTask(void *pvParameters);
void relayTask(void *pvParameters);

#endif
