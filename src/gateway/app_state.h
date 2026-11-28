#ifndef GATEWAY_APP_STATE_H
#define GATEWAY_APP_STATE_H

#include <Arduino.h>
#include "types.h"

extern NodeInfo nodes[MAX_NODES];
extern uint8_t nodeCount;
extern bool pairingMode;
extern unsigned long pairingModeStartTime;
extern unsigned long buttonPressStartTime;
extern bool buttonPressed;

extern bool relayStates[RELAY_COUNT];
extern uint8_t relayPins[RELAY_COUNT];
extern uint8_t operationMode;
extern AutomationRule autoRules[MAX_AUTO_RULES];
extern QueueConfig queueConfig;
extern bool queuePaused;

extern uint8_t wifi_flag;
extern uint8_t ota_available;
extern uint16_t sensorSleepSec;

/* Hybrid ownership. Relays in neither mask are manual. */
extern uint8_t hybridAutoMask;
extern uint8_t hybridQueueMask;
extern uint8_t hybridManualStates;
extern bool automationActive;
extern bool queueActive;

extern bool timeSync;
/* Stops the mode engine re-energising relays while an image downloads. */
extern bool otaInProgress;

extern String deviceMAC;
extern String mqtt_client_id;
extern String mqtt_command_topic;
extern String mqtt_status_topic;
extern String mqtt_event_log_topic;
extern String provServiceName;

int8_t findNodeById(uint8_t nodeId);
int8_t findNodeByIeee(const uint8_t *ieee);
int8_t getNextAvailableNodeId(void);
void formatIeee(const uint8_t *ieee, char *out, size_t outLen);

#endif
