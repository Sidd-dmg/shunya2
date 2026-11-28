#include "mqtt_service.h"
#include "mqtt_commands.h"
#include "app_state.h"
#include "rtos.h"
#include "config.h"
#include "event_log.h"
#include "diagnostics.h"
#include "relay_control.h"
#include "time_service.h"
#include "persistence.h"
#include "mode_engine.h"
#include "schedule_logic.h"
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <Arduino.h>
#include <atomic>
#include <cstdlib>
#include <cstring>

static WiFiClient espClient;
static PubSubClient mqttClient(espClient);
static std::atomic<bool> s_statusRequested{false};

bool mqttIsConnected(void) {
    return mqttClient.connected();
}

String getCurrentTimestamp(void) {
    struct tm timeinfo;
    if (!getLocalTime(&timeinfo, 0)) {
        return "N/A";
    }
    char timestamp[32];
    snprintf(timestamp, sizeof(timestamp), "%04d-%02d-%02d %02d:%02d:%02d",
             timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
    return String(timestamp);
}

void mqttEnqueuePublish(const char *topic, const char *payload, bool retain) {
    if (!mqttPublishQueue || !topic || !payload) {
        return;
    }
    const size_t topicLength = strlen(topic);
    const size_t payloadLength = strlen(payload);
    if (payloadLength > UINT16_MAX) {
        return;
    }
    MqttPublishItem *item = (MqttPublishItem *)malloc(
        sizeof(MqttPublishItem) + topicLength + payloadLength + 2);
    if (!item) {
        diagnosticsLog("mqttTx", "FAIL no memory bytes=%u", (unsigned)payloadLength);
        return;
    }
    item->topicLength = (uint16_t)topicLength;
    item->payloadLength = (uint16_t)payloadLength;
    item->retain = retain;
    memcpy(item->data, topic, topicLength + 1);
    memcpy(item->data + topicLength + 1, payload, payloadLength + 1);
    if (xQueueSend(mqttPublishQueue, &item, pdMS_TO_TICKS(50)) != pdTRUE) {
        free(item);
    }
}

bool mqttPublishNow(const char *topic, const char *payload, size_t length, bool retain) {
    if (xSemaphoreTake(mqttMutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    bool published = false;
    if (mqttClient.connected()) {
        const uint8_t *bytes = (const uint8_t *)payload;
        if (length + strlen(topic) + 16 < MQTT_CLIENT_BUFFER) {
            published = mqttClient.publish(topic, bytes, length, retain);
        } else if (mqttClient.beginPublish(topic, length, retain)) {
            /* Larger than the client buffer: stream it instead of truncating. */
            published = mqttClient.write(bytes, length) == length;
            published = mqttClient.endPublish() && published;
        }
        diagnosticsLog("mqttTask", "publish topic=%s bytes=%u result=%s",
                       topic, (unsigned)length, published ? "ok" : "FAIL");
    }
    xSemaphoreGive(mqttMutex);
    return published;
}

static void mqttCallback(char *topic, byte *payload, unsigned int length) {
    (void)topic;
    unsigned int n = length;
    if (n >= MQTT_CMD_PAYLOAD_MAX) {
        n = MQTT_CMD_PAYLOAD_MAX - 1;
    }
    MqttCmdItem *item = (MqttCmdItem *)malloc(sizeof(MqttCmdItem) + n + 1);
    if (!item) {
        diagnosticsLog("mqttRx", "FAIL no memory bytes=%u", n);
        return;
    }
    memcpy(item->payload, payload, n);
    item->payload[n] = 0;
    item->length = n;
    if (xQueueSend(cmdQueue, &item, pdMS_TO_TICKS(20)) != pdTRUE) {
        free(item);
        diagnosticsLog("mqttRx", "FAIL command queue full bytes=%u", n);
    } else {
        diagnosticsLog("mqttRx", "command queued bytes=%u depth=%u", n,
                       (unsigned)uxQueueMessagesWaiting(cmdQueue));
    }
}

void mqttServiceBegin(void) {
    mqttClient.setServer(MQTT_SERVER, MQTT_PORT);
    mqttClient.setCallback(mqttCallback);
    mqttClient.setKeepAlive(60);
    /* PubSubClient waits for CONNACK, and for the rest of a partial packet, in
     * a tight loop that never yields. mqttTask outranks IDLE0, so a wait longer
     * than the task watchdog window starves IDLE0 and panics the chip. Keep the
     * socket timeout well under that window; a timed-out attempt just retries. */
    mqttClient.setSocketTimeout(3);
    mqttClient.setBufferSize(MQTT_CLIENT_BUFFER);
}

void publishSensorData(uint8_t nodeId, float temperature, float humidity, uint8_t batteryPercent) {
    JsonDocument doc;
    doc["node_id"] = nodeId;
    doc["temperature"] = temperature;
    doc["humidity"] = humidity;
    if (batteryPercent != 0xFF) {
        doc["battery"] = batteryPercent;
    }
    doc["sleep_sec"] = sensorSleepSec;
    doc["timestamp"] = getCurrentTimestamp();
    char buffer[256];
    serializeJson(doc, buffer);
    String topic = deviceMAC + "/node/" + String(nodeId) + "/data";
    mqttEnqueuePublish(topic.c_str(), buffer, false);
}

void publishStatus(void) {
    s_statusRequested.store(true);
}

/* Returns false if the node table was busy, so the caller retries. */
static bool buildAndPublishStatus(void) {
    /* Relay commands are applied by the higher-priority relay task. Wait for
     * commands queued before this snapshot so mode/queue state and GPIO state
     * are reported atomically instead of one transition apart. */
    if (!relayWaitForIdle(150)) {
        diagnosticsLog("mqtt/status", "relay settle timeout");
    }
    JsonDocument doc;
    doc["mode"] = operationMode;
    doc["mode_name"] = (operationMode == MODE_MANUAL) ? "manual" :
                       (operationMode == MODE_AUTOMATION) ? "automation" :
                       (operationMode == MODE_QUEUE) ? "queue" : "hybrid";
    doc["timestamp"] = getCurrentTimestamp();
    doc["uptime_ms"] = millis();
    doc["wifi_connected"] = (WiFi.status() == WL_CONNECTED);
    doc["wifi_rssi"] = WiFi.RSSI();
    doc["wifi_channel"] = WiFi.channel();
    if (WiFi.status() == WL_CONNECTED) {
        doc["wifi_ssid"] = WiFi.SSID();
        doc["ip_address"] = WiFi.localIP().toString();
    }
    doc["mqtt_connected"] = mqttClient.connected();
    doc["pairing_mode"] = pairingMode;
    doc["paired_nodes"] = nodeCount;
    doc["sensor_sleep_sec"] = sensorSleepSec;
    JsonArray relays = doc["relays"].to<JsonArray>();
    for (int i = 0; i < RELAY_COUNT; i++) {
        relays.add(relayStates[i]);
    }
    JsonArray nodesArray = doc["nodes"].to<JsonArray>();
    if (xSemaphoreTake(nodesMutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    for (int i = 0; i < nodeCount; i++) {
        JsonObject node = nodesArray.add<JsonObject>();
        node["id"] = nodes[i].nodeId;
        node["active"] = nodes[i].active;
        node["temperature"] = nodes[i].lastTemperature;
        node["humidity"] = nodes[i].lastHumidity;
        node["last_seen_ms"] = nodes[i].lastSeen ? (millis() - nodes[i].lastSeen) : 0;
        node["lqi"] = nodes[i].lqi;
        if (nodes[i].batteryPercent != 0xFF) {
            node["battery"] = nodes[i].batteryPercent;
        }
        node["short_addr"] = nodes[i].shortAddr;
        char ieeeStr[20];
        formatIeee(nodes[i].ieee, ieeeStr, sizeof(ieeeStr));
        node["ieee"] = ieeeStr;
    }
    xSemaphoreGive(nodesMutex);
    /* Non-zero means stored data was reset at this boot: resend settings. */
    if (persistenceRepairs() != 0) {
        doc["storage_reset"] = persistenceRepairs();
    }
    doc["time_valid"] = timeIsValid();
    if (timeIsValid()) {
        doc["rtc_age_sec"] = timeSecondsSinceRtc();
    }
    if (operationMode == MODE_QUEUE || operationMode == MODE_HYBRID) {
        const int minute = timeMinuteOfDay();
        const bool running = queueConfig.enabled && !queuePaused && minute >= 0;
        JsonObject queue = doc["queue"].to<JsonObject>();
        queue["enabled"] = queueConfig.enabled;
        queue["paused"] = queuePaused;
        queue["running"] = running;
        queue["total_steps"] = queueConfig.stepCount;
        JsonArray stepsArr = queue["steps"].to<JsonArray>();
        for (int i = 0; i < queueConfig.stepCount; i++) {
            const QueueStep &entry = queueConfig.steps[i];
            JsonObject step = stepsArr.add<JsonObject>();
            step["step"] = i + 1;
            step["relay_mask"] = entry.relayMask;
            char text[6];
            snprintf(text, sizeof(text), "%02u:%02u", (entry.onMin / 60) % 24, entry.onMin % 60);
            step["on"] = text;
            snprintf(text, sizeof(text), "%02u:%02u", (entry.offMin / 60) % 24, entry.offMin % 60);
            step["off"] = text;
            step["active"] = running &&
                scheduleWindowActive(entry.onMin, entry.offMin, (uint16_t)minute);
        }
    }
    if (operationMode == MODE_AUTOMATION || operationMode == MODE_HYBRID) {
        int enabledCount = 0;
        JsonArray rules = doc["automation_rules"].to<JsonArray>();
        for (int i = 0; i < MAX_AUTO_RULES; i++) {
            if (!autoRules[i].enabled) {
                continue;
            }
            enabledCount++;
            JsonObject rule = rules.add<JsonObject>();
            rule["rule_index"] = i + 1;
            rule["node_id"] = autoRules[i].nodeId;
            rule["relay_id"] = autoRules[i].relayId;
            rule["use_temp"] = autoRules[i].useTempControl;
            rule["use_hum"] = autoRules[i].useHumControl;
            rule["logic"] = autoRules[i].logicOR ? "OR" : "AND";
            rule["last_state"] = autoRules[i].lastState ? "ON" : "OFF";
        }
        doc["automation_rule_count"] = enabledCount;
    }
    if (operationMode == MODE_HYBRID) {
        JsonObject hybrid = doc["hybrid"].to<JsonObject>();
        JsonObject owners = hybrid["relays"].to<JsonObject>();
        const char *names[] = {"manual", "auto", "queue"};
        const uint8_t masks[] = {userRelayMask(), hybridAutoMask, hybridQueueMask};
        for (int group = 0; group < 3; ++group) {
            JsonArray list = owners[names[group]].to<JsonArray>();
            for (int i = 0; i < RELAY_COUNT; ++i) {
                if (masks[group] & (1u << i)) list.add(i + 1);
            }
        }
        hybrid["automation_active"] = automationActive;
        hybrid["queue_active"] = queueActive;
    }
    JsonObject eventLog = doc["event_log"].to<JsonObject>();
    eventLog["pending_count"] = getEventLogCount();
    eventLog["max_entries"] = EVENT_LOG_MAX_ENTRIES;
    eventLog["topic"] = mqtt_event_log_topic;
    doc["ota_available"] = ota_available;
    doc["firmware_version"] = CURRENT_VERSION;
    const size_t length = measureJson(doc);
    char *buffer = (char *)malloc(length + 1);
    if (!buffer) {
        return false;
    }
    serializeJson(doc, buffer, length + 1);
    mqttPublishNow(mqtt_status_topic.c_str(), buffer, length, true);
    free(buffer);
    return true;
}

void mqttTask(void *pvParameters) {
    (void)pvParameters;
    unsigned long lastStatus = 0;
    for (;;) {
        if (WiFi.status() != WL_CONNECTED) {
            wifi_flag = 1;
            WiFi.reconnect();
            diagnosticsLog("mqttTask", "Wi-Fi offline; reconnect requested");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        if (wifi_flag != 2) {
            wifi_flag = 2;
        }
        timeServiceNtpTick();
        if (xSemaphoreTake(mqttMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (!mqttClient.connected()) {
                bool connected = mqttClient.connect(mqtt_client_id.c_str(), MQTT_USER, MQTT_PASSWORD);
                if (connected) {
                    diagnosticsLog("mqttTask", "broker connected; subscribing");
                    mqttClient.subscribe(mqtt_command_topic.c_str());
                    xSemaphoreGive(mqttMutex);
                    if (getEventLogCount() > 0) {
                        sendEventLogs();
                    }
                    publishStatus();
                } else {
                    diagnosticsLog("mqttTask", "FAIL broker connect state=%d",
                                   mqttClient.state());
                    xSemaphoreGive(mqttMutex);
                    vTaskDelay(pdMS_TO_TICKS(5000));
                    continue;
                }
            } else {
                mqttClient.loop();
                xSemaphoreGive(mqttMutex);
            }
        }
        MqttPublishItem *item = nullptr;
        while (xQueueReceive(mqttPublishQueue, &item, 0) == pdTRUE) {
            mqttPublishNow(item->data, item->data + item->topicLength + 1,
                           item->payloadLength, item->retain);
            free(item);
        }
        serviceEventLogUpload();
        if (millis() - lastStatus >= STATUS_PUBLISH_INTERVAL_MS) {
            publishStatus();
            lastStatus = millis();
        }
        if (mqttClient.connected() && s_statusRequested.exchange(false)) {
            if (!buildAndPublishStatus()) {
                s_statusRequested.store(true);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
