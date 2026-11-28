#ifndef GATEWAY_EVENT_LOG_H
#define GATEWAY_EVENT_LOG_H

#include <stdint.h>
#include <stdbool.h>

void initSPIFFS(void);
/* Captures a relay edge while the broker is unreachable. Never touches flash. */
void logRelayEvent(uint8_t relayId, bool state, uint8_t triggerSource);
/* Starts an upload. mqttTask sends one batch per loop via serviceEventLogUpload. */
void sendEventLogs(bool clearAfterwards = false);
void serviceEventLogUpload(void);
void clearEventLogs(void);
uint32_t getEventLogCount(void);
void eventLogTask(void *pvParameters);

#endif
