#include "event_log.h"
#include "app_state.h"
#include "rtos.h"
#include "mqtt_service.h"
#include "config.h"
#include <SPIFFS.h>
#include <ArduinoJson.h>
#include <Arduino.h>
#include <atomic>
#include <cstdlib>
#include <time.h>

static const char *EVENT_LOG_TMP = "/evt_tmp.jsonl";

/* Counting lines means reading the whole file, and the count is wanted by every
 * status message and screen snapshot. Count once at boot, then keep it here. */
static std::atomic<uint32_t> s_count{0};

enum UploadRequest : uint8_t { UPLOAD_NONE = 0, UPLOAD_SEND, UPLOAD_SEND_AND_CLEAR };
static std::atomic<uint8_t> s_uploadRequest{UPLOAD_NONE};
/* Upload progress, owned by mqttTask. */
static bool s_uploading;
static bool s_clearWhenSent;
static size_t s_uploadOffset;
static uint32_t s_uploadTotal;
static uint32_t s_uploadSent;
static int s_uploadBatch;

static uint32_t countLogLines(void) {
    if (!SPIFFS.exists(EVENT_LOG_FILE)) {
        return 0;
    }
    File f = SPIFFS.open(EVENT_LOG_FILE, "r");
    if (!f) {
        return 0;
    }
    uint32_t count = 0;
    while (f.available()) {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length() > 0) {
            count++;
        }
    }
    f.close();
    return count;
}

void initSPIFFS(void) {
    if (!SPIFFS.begin(true)) {
        Serial.println("SPIFFS mount failed! Formatting...");
        SPIFFS.format();
        if (!SPIFFS.begin(true)) {
            Serial.println("SPIFFS mount failed after format!");
            return;
        }
    }
    Serial.printf("SPIFFS Total: %d bytes, Used: %d bytes\n",
                  SPIFFS.totalBytes(), SPIFFS.usedBytes());
    if (SPIFFS.exists(EVENT_LOG_TMP)) {
        SPIFFS.remove(EVENT_LOG_TMP);
    }
    s_count.store(countLogLines());
}

uint32_t getEventLogCount(void) {
    return s_count.load();
}

void logRelayEvent(uint8_t relayId, bool state, uint8_t triggerSource) {
    if (mqttIsConnected() || !eventLogQueue) {
        return;
    }
    RelayLogItem item;
    item.uptimeMs = millis();
    item.epoch = (int64_t)time(nullptr);
    item.relayId = relayId;
    item.state = state ? 1 : 0;
    item.triggerSource = triggerSource;
    item.mode = operationMode;
    xQueueSend(eventLogQueue, &item, 0);
}

/* Drops the oldest entries in one pass. Rewriting a full log for every new
 * entry would copy the whole file each time a relay moved. */
static void trimLog(uint32_t drop) {
    File source = SPIFFS.open(EVENT_LOG_FILE, "r");
    File target = SPIFFS.open(EVENT_LOG_TMP, "w");
    if (!source || !target) {
        if (source) source.close();
        if (target) target.close();
        return;
    }
    uint32_t skipped = 0;
    uint32_t kept = 0;
    while (source.available()) {
        String line = source.readStringUntil('\n');
        line.trim();
        if (line.length() == 0) {
            continue;
        }
        if (skipped < drop) {
            skipped++;
            continue;
        }
        target.println(line);
        if ((++kept % 64) == 0) {
            vTaskDelay(1);
        }
    }
    source.close();
    target.close();
    SPIFFS.remove(EVENT_LOG_FILE);
    SPIFFS.rename(EVENT_LOG_TMP, EVENT_LOG_FILE);
    s_count.store(kept);
}

/* Same formats as getCurrentTimestamp(), for the moment the relay moved. */
static void formatTimestamp(int64_t epoch, char *out, size_t size) {
    const time_t when = (time_t)epoch;
    struct tm info;
    localtime_r(&when, &info);
    if (info.tm_year <= (2016 - 1900) ||
        strftime(out, size, "%Y-%m-%d %H:%M:%S", &info) == 0) {
        strlcpy(out, "N/A", size);
    }
}

static void appendEvent(const RelayLogItem &item) {
    static const char *names[] = {"manual", "automation", "queue", "hybrid"};
    char timestamp[24];
    formatTimestamp(item.epoch, timestamp, sizeof(timestamp));
    JsonDocument doc;
    doc["relay_id"] = item.relayId + 1;
    doc["state"] = item.state ? "ON" : "OFF";
    doc["mode"] = names[item.mode > 3 ? 0 : item.mode];
    doc["trigger"] = names[item.triggerSource > 3 ? 0 : item.triggerSource];
    doc["timestamp"] = timestamp;
    doc["uptime_ms"] = item.uptimeMs;
    JsonArray nodesArr = doc["nodes"].to<JsonArray>();
    if (xSemaphoreTake(nodesMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        for (int i = 0; i < nodeCount; i++) {
            if (nodes[i].active) {
                JsonObject n = nodesArr.add<JsonObject>();
                n["id"] = nodes[i].nodeId;
                n["temp"] = nodes[i].lastTemperature;
                n["hum"] = nodes[i].lastHumidity;
            }
        }
        xSemaphoreGive(nodesMutex);
    }

    if (xSemaphoreTake(spiffsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return;
    }
    if (s_count.load() >= EVENT_LOG_MAX_ENTRIES) {
        trimLog(s_count.load() - EVENT_LOG_MAX_ENTRIES + EVENT_LOG_TRIM_BATCH);
    }
    File f = SPIFFS.open(EVENT_LOG_FILE, "a");
    if (f) {
        serializeJson(doc, f);
        f.println();
        f.close();
        s_count.fetch_add(1);
    }
    xSemaphoreGive(spiffsMutex);
}

void eventLogTask(void *pvParameters) {
    (void)pvParameters;
    RelayLogItem item;
    for (;;) {
        if (xQueueReceive(eventLogQueue, &item, portMAX_DELAY) == pdTRUE) {
            appendEvent(item);
        }
    }
}

void sendEventLogs(bool clearAfterwards) {
    if (!mqttIsConnected()) {
        return;
    }
    s_uploadRequest.store(clearAfterwards ? UPLOAD_SEND_AND_CLEAR : UPLOAD_SEND);
}

static bool publishLogDocument(JsonDocument &doc) {
    const size_t length = measureJson(doc);
    char *buffer = (char *)malloc(length + 1);
    if (!buffer) {
        return false;
    }
    serializeJson(doc, buffer, length + 1);
    const bool sent = mqttPublishNow(mqtt_event_log_topic.c_str(), buffer, length, false);
    free(buffer);
    return sent;
}

/* Reads the next batch under the SPIFFS mutex. Returns false if it was busy. */
static bool readBatch(JsonArray batch, uint32_t &read, bool &finished) {
    if (xSemaphoreTake(spiffsMutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return false;
    }
    read = 0;
    finished = true;
    File f = SPIFFS.open(EVENT_LOG_FILE, "r");
    if (f) {
        f.seek(s_uploadOffset);
        while (f.available() && read < EVENT_LOG_BATCH_SIZE) {
            String line = f.readStringUntil('\n');
            line.trim();
            if (line.length() == 0) {
                continue;
            }
            JsonDocument entry;
            if (deserializeJson(entry, line)) {
                continue;
            }
            batch.add(entry.as<JsonObject>());
            read++;
        }
        s_uploadOffset = f.position();
        finished = !f.available();
        f.close();
    }
    xSemaphoreGive(spiffsMutex);
    return true;
}

void serviceEventLogUpload(void) {
    if (!mqttIsConnected()) {
        s_uploading = false;
        return;
    }
    const uint8_t request = s_uploadRequest.exchange(UPLOAD_NONE);
    if (request != UPLOAD_NONE) {
        s_clearWhenSent = request == UPLOAD_SEND_AND_CLEAR;
        s_uploading = false;
        if (!SPIFFS.exists(EVENT_LOG_FILE)) {
            mqttEnqueuePublish(mqtt_event_log_topic.c_str(), "{\"status\":\"no_logs\"}", false);
            return;
        }
        s_uploadOffset = 0;
        s_uploadSent = 0;
        s_uploadBatch = 0;
        s_uploadTotal = s_count.load();
        JsonDocument start;
        start["status"] = "sending";
        start["total_count"] = s_uploadTotal;
        start["batch_size"] = EVENT_LOG_BATCH_SIZE;
        s_uploading = publishLogDocument(start);
        return;
    }
    if (!s_uploading) {
        return;
    }

    JsonDocument doc;
    JsonArray logs = doc["logs"].to<JsonArray>();
    doc["total"] = s_uploadTotal;
    uint32_t read = 0;
    bool finished = false;
    if (!readBatch(logs, read, finished)) {
        return;
    }
    if (read > 0) {
        doc["batch_index"] = s_uploadBatch++;
        doc["batch_count"] = read;
        if (!publishLogDocument(doc)) {
            /* Keep the file: nothing may be cleared that did not leave. */
            s_uploading = false;
            return;
        }
        s_uploadSent += read;
    }
    if (finished) {
        s_uploading = false;
        JsonDocument done;
        done["status"] = "complete";
        done["sent_count"] = s_uploadSent;
        if (publishLogDocument(done) && s_clearWhenSent) {
            clearEventLogs();
        }
    }
}

void clearEventLogs(void) {
    if (xSemaphoreTake(spiffsMutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        return;
    }
    if (SPIFFS.exists(EVENT_LOG_FILE)) {
        SPIFFS.remove(EVENT_LOG_FILE);
    }
    s_count.store(0);
    s_uploading = false;
    xSemaphoreGive(spiffsMutex);
    mqttEnqueuePublish(mqtt_event_log_topic.c_str(), "{\"status\":\"cleared\"}", false);
}
