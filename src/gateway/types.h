#ifndef GATEWAY_TYPES_H
#define GATEWAY_TYPES_H

#include <stdint.h>
#include <stdbool.h>
#include "config.h"

typedef struct {
    uint8_t nodeId;
    uint8_t ieee[8];
    uint16_t shortAddr;
    uint8_t lqi;
    uint8_t batteryPercent;
    float lastTemperature;
    float lastHumidity;
    unsigned long lastSeen;
    bool active;
    /* RAM only: set by a sensor report received since this boot. */
    bool live;
} NodeInfo;

typedef struct {
    uint8_t nodeId;
    uint8_t relayId;
    float tempMin;
    float tempMax;
    float humMin;
    float humMax;
    bool enabled;
    bool lastState;
    bool useTempControl;
    bool useHumControl;
    bool logicOR;
    unsigned long lastStateChange;
} AutomationRule;

/* A daily window, in minutes after local midnight. */
typedef struct {
    uint8_t relayMask;
    uint16_t onMin;
    uint16_t offMin;
} QueueStep;

typedef struct {
    QueueStep steps[MAX_QUEUE_STEPS];
    uint8_t stepCount;
    bool enabled;
} QueueConfig;

typedef struct {
    uint8_t relayId;
    bool state;
    uint8_t triggerSource;
} RelayCommand;

/* Queued by pointer and sized to the message. `data` holds the topic, a NUL,
 * the payload and a NUL. The receiver frees it. */
typedef struct {
    uint16_t topicLength;
    uint16_t payloadLength;
    bool retain;
    char data[];
} MqttPublishItem;

/* A relay edge captured by relayTask and written to SPIFFS by eventLogTask. */
typedef struct {
    uint32_t uptimeMs;
    int64_t epoch;
    uint8_t relayId;
    uint8_t state;
    uint8_t triggerSource;
    uint8_t mode;
} RelayLogItem;

/* Queued by pointer and sized to the message. The receiver frees it. */
typedef struct {
    unsigned int length;
    char payload[];
} MqttCmdItem;

typedef enum {
    SENSOR_EVT_DATA = 0,
    SENSOR_EVT_JOINED,
    SENSOR_EVT_LEFT,
    SENSOR_EVT_LIST
} SensorEvtType;

typedef struct {
    SensorEvtType type;
    uint8_t nodeId;
    uint8_t ieee[8];
    uint16_t shortAddr;
    float temperature;
    float humidity;
    uint8_t lqi;
    uint8_t batteryPercent;
    bool hasReading;
} SensorQueueItem;

typedef struct {
    uint8_t cmd;
    uint8_t payload[48];
    uint8_t length;
} HubTxItem;

#endif
