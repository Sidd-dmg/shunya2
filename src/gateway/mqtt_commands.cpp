#include "mqtt_commands.h"
#include "app_state.h"
#include "config.h"
#include "mode_engine.h"
#include "relay_control.h"
#include "persistence.h"
#include "mqtt_service.h"
#include "event_log.h"
#include "ota_service.h"
#include "button.h"
#include "link_test.h"
#include "time_service.h"
#include "schedule_logic.h"
#include <ArduinoJson.h>
#include <Arduino.h>
#include <EEPROM.h>

/* ArduinoJson 7 deprecates containsKey(); a missing key yields a null variant. */
static inline bool hasKey(JsonVariantConst value) {
    return !value.isNull();
}

static void reportCommandError(const char *command, const char *detail) {
    JsonDocument doc;
    doc["command_error"] = command;
    doc["detail"] = detail;
    char buffer[192];
    serializeJson(doc, buffer);
    Serial.println(buffer);
    mqttEnqueuePublish(mqtt_status_topic.c_str(), buffer, false);
}

static void handleModeCommand(JsonDocument &doc) {
    uint8_t newMode = doc["mode"];
    if (newMode > MODE_HYBRID) {
        return;
    }
    transitionToMode(newMode);
    if (doc["auto_save"].as<bool>()) {
        saveModeConfig();
    }
    publishStatus();
}

/* Manual mode, and the manual relays of Hybrid mode. */
static void handleRelayCommand(JsonDocument &doc) {
    const uint8_t allowed = userRelayMask();
    bool changed = false;
    if (hasKey(doc["all"])) {
        if (!doc["all"].as<bool>()) {
            allRelaysOff();
        } else {
            for (int i = 0; i < RELAY_COUNT; i++) {
                if (allowed & (1u << i)) requestRelay(i, true, 0);
            }
        }
        changed = true;
    }
    for (int i = 0; i < RELAY_COUNT; i++) {
        String relayKey = "relay" + String(i + 1);
        if (!hasKey(doc[relayKey])) {
            continue;
        }
        if (!(allowed & (1u << i))) {
            reportCommandError("relay", "that relay is not manual in this mode");
            continue;
        }
        requestRelay(i, doc[relayKey].as<bool>(), 0);
        changed = true;
    }
    if (changed) {
        saveUserRelayStates();
        publishStatus();
    }
}

static void handleAutomationConfig(JsonDocument &doc) {
    if (!hasKey(doc["automation"])) {
        return;
    }
    JsonObject automation = doc["automation"];
    if (automation["clear"] | false) {
        const uint8_t release = automationReleaseMask();
        initializeAutomationRules();
        applyAutomationRelease(release);
        saveAutomationConfig();
        publishStatus();
        return;
    }
    if (!hasKey(automation["rules"])) {
        return;
    }
    const uint8_t release = automationReleaseMask();
    initializeAutomationRules();
    int ruleIndex = 0;
    for (JsonObject ruleObj : automation["rules"].as<JsonArray>()) {
        if (ruleIndex >= MAX_AUTO_RULES) {
            break;
        }
        if (!hasKey(ruleObj["node"]) || !hasKey(ruleObj["relay"])) {
            continue;
        }
        autoRules[ruleIndex].nodeId = ruleObj["node"];
        autoRules[ruleIndex].relayId = ruleObj["relay"];
        autoRules[ruleIndex].enabled = true;
        bool hasTemp = hasKey(ruleObj["temp"]);
        bool hasHum = hasKey(ruleObj["humidity"]);
        autoRules[ruleIndex].useTempControl = hasTemp;
        autoRules[ruleIndex].useHumControl = hasHum;
        autoRules[ruleIndex].logicOR = true;
        if (hasKey(ruleObj["logic"])) {
            String logic = ruleObj["logic"].as<String>();
            autoRules[ruleIndex].logicOR = (logic == "OR" || logic == "or");
        }
        if (hasTemp) {
            autoRules[ruleIndex].tempMin = ruleObj["temp"]["min"];
            autoRules[ruleIndex].tempMax = ruleObj["temp"]["max"];
        } else {
            autoRules[ruleIndex].tempMin = -999.0;
            autoRules[ruleIndex].tempMax = 999.0;
        }
        if (hasHum) {
            autoRules[ruleIndex].humMin = ruleObj["humidity"]["min"];
            autoRules[ruleIndex].humMax = ruleObj["humidity"]["max"];
        } else {
            autoRules[ruleIndex].humMin = 0;
            autoRules[ruleIndex].humMax = 100;
        }
        autoRules[ruleIndex].lastState = false;
        autoRules[ruleIndex].lastStateChange = 0;
        ruleIndex++;
    }
    applyAutomationRelease(release);
    saveAutomationConfig();
    publishStatus();
}

static bool addRelay(JsonVariantConst value, uint8_t &mask) {
    const int relay = value.as<int>();
    if (relay < 1 || relay > RELAY_COUNT) return false;
    mask |= (uint8_t)(1u << (relay - 1));
    return true;
}

static bool readRelayList(JsonVariantConst list, uint8_t &mask) {
    mask = 0;
    if (list.isNull()) return true;
    if (!list.is<JsonArrayConst>()) return false;
    for (JsonVariantConst value : list.as<JsonArrayConst>()) {
        if (!addRelay(value, mask)) return false;
    }
    return true;
}

/* {"queue":{"steps":[{"relays":[1,2],"on":"18:00","off":"22:10"}]}}
 * The whole schedule is accepted or none of it: a half-applied schedule could
 * run a pump with nothing to stop it. */
static void handleQueueConfig(JsonDocument &doc) {
    if (!hasKey(doc["queue"])) {
        return;
    }
    JsonObjectConst queueObj = doc["queue"].as<JsonObjectConst>();
    JsonArrayConst steps = queueObj["steps"].as<JsonArrayConst>();
    if (steps.isNull() || steps.size() > MAX_QUEUE_STEPS) {
        reportCommandError("queue", "steps must be a list of at most 20 entries");
        return;
    }
    QueueStep parsed[MAX_QUEUE_STEPS];
    uint8_t count = 0;
    for (JsonObjectConst step : steps) {
        uint8_t mask = 0;
        const bool relaysOk = hasKey(step["relays"]) ? readRelayList(step["relays"], mask)
                                                     : addRelay(step["relay"], mask);
        const int on = scheduleParseTime(step["on"] | "");
        const int off = scheduleParseTime(step["off"] | "");
        if (!relaysOk || mask == 0 || on < 0 || off < 0 ||
            !scheduleWindowValid((uint16_t)on, (uint16_t)off)) {
            reportCommandError("queue", "each step needs relays, and different on and off times as HH:MM");
            return;
        }
        parsed[count++] = QueueStep{mask, (uint16_t)on, (uint16_t)off};
    }
    memcpy(queueConfig.steps, parsed, count * sizeof(QueueStep));
    queueConfig.stepCount = count;
    queueConfig.enabled = queueObj["enabled"] | true;
    queuePaused = false;
    saveQueueConfig();
    publishStatus();
}

static void handleQueueControl(JsonDocument &doc) {
    String control = doc["queue_control"].as<String>();
    if (control == "pause") {
        pauseQueue();
    } else if (control == "resume" || control == "restart") {
        resumeQueue();
        queueConfig.enabled = true;
        saveQueueConfig();
    } else if (control == "stop") {
        queueConfig.enabled = false;
        saveQueueConfig();
    } else {
        reportCommandError("queue_control", "use pause, resume, restart or stop");
        return;
    }
    publishStatus();
}

/* {"hybrid":{"relays":{"manual":[1,2],"auto":[3,4],"queue":[5,6,7]}}}
 * Unlisted relays are manual. "automation" and "queue" may come along. */
static void handleHybridConfig(JsonDocument &doc) {
    if (!hasKey(doc["hybrid"])) {
        return;
    }
    JsonObject hybrid = doc["hybrid"];
    if (hasKey(hybrid["relays"])) {
        uint8_t manualMask = 0, autoMask = 0, queueMask = 0;
        if (!readRelayList(hybrid["relays"]["manual"], manualMask) ||
            !readRelayList(hybrid["relays"]["auto"], autoMask) ||
            !readRelayList(hybrid["relays"]["queue"], queueMask) ||
            (manualMask & (autoMask | queueMask)) != 0 ||
            !applyHybridOwnership(autoMask, queueMask)) {
            reportCommandError("hybrid", "relays are 1-7 and each may appear in one list");
            return;
        }
    }
    if (hasKey(hybrid["automation"])) {
        JsonDocument autoDoc;
        autoDoc["automation"] = hybrid["automation"];
        handleAutomationConfig(autoDoc);
    }
    if (hasKey(hybrid["queue"])) {
        JsonDocument queueDoc;
        queueDoc["queue"] = hybrid["queue"];
        handleQueueConfig(queueDoc);
    }
    publishStatus();
}

/* {"set_time":"2026-11-28 21:30:00"} (local) or a Unix time in seconds. */
static void handleSetTime(JsonDocument &doc) {
    uint32_t utc = 0;
    bool ok;
    if (doc["set_time"].is<const char *>()) {
        ok = timeParseLocal(doc["set_time"].as<const char *>(), &utc);
    } else {
        utc = doc["set_time"].as<uint32_t>();
        ok = utc != 0;
    }
    if (!ok || !timeWriteRtc(utc)) {
        reportCommandError("set_time", "use YYYY-MM-DD HH:MM:SS from 2025 to 2099");
    }
}

static void handleEventLogCommand(JsonDocument &doc) {
    String cmd = doc["event_log"].as<String>();
    if (cmd == "send") {
        sendEventLogs();
    } else if (cmd == "clear") {
        clearEventLogs();
    } else if (cmd == "count") {
        JsonDocument resp;
        resp["status"] = "count";
        resp["count"] = getEventLogCount();
        resp["max"] = EVENT_LOG_MAX_ENTRIES;
        char buffer[256];
        serializeJson(resp, buffer);
        mqttEnqueuePublish(mqtt_event_log_topic.c_str(), buffer, false);
    } else if (cmd == "send_and_clear") {
        /* Cleared only after every batch has been published. */
        sendEventLogs(true);
    }
}

void processMqttCommandPayload(const char *payload, unsigned int length) {
    JsonDocument doc;
    if (deserializeJson(doc, payload, length)) {
        Serial.println("JSON parse failed");
        return;
    }
    if (hasKey(doc["event_log"])) {
        handleEventLogCommand(doc);
        return;
    }
    if (doc["ota_update"].as<bool>()) {
        requestOtaUpdate();
        return;
    }
    if (doc["ota_check"].as<bool>()) {
        requestOtaCheck();
        return;
    }
    if (hasKey(doc["set_time"])) {
        handleSetTime(doc);
        return;
    }
    if (hasKey(doc["mode"])) {
        handleModeCommand(doc);
        return;
    }
    if (hasKey(doc["queue_control"])) {
        handleQueueControl(doc);
        return;
    }
    if (hasKey(doc["hybrid"])) {
        handleHybridConfig(doc);
        return;
    }
    if (hasKey(doc["pair"])) {
        if (doc["pair"].as<bool>()) {
            enablePairingMode();
        } else {
            disablePairingMode();
        }
        return;
    }
    if (hasKey(doc["sensor_sleep"])) {
        applySensorSleep((uint16_t)doc["sensor_sleep"].as<unsigned int>());
        publishStatus();
        return;
    }
    if (hasKey(doc["link_test"])) {
        String t = doc["link_test"].as<String>();
        t.toLowerCase();
        if (t == "hub") {
            linkTestRequest(LINK_TEST_HUB);
        } else if (t == "display-tx") {
            linkTestRequest(LINK_TEST_DISPLAY_TX);
        } else if (t == "display") {
            linkTestRequest(LINK_TEST_DISPLAY_ECHO);
        } else if (t == "display-loop" || t == "display-loopback") {
            linkTestRequest(LINK_TEST_DISPLAY_LOOPBACK);
        } else if (t == "all") {
            linkTestRequest(LINK_TEST_ALL);
        } else if (t == "stats") {
            linkTestRequest(LINK_TEST_STATS);
        }
        return;
    }
    switch (operationMode) {
        case MODE_MANUAL:
            handleRelayCommand(doc);
            break;
        case MODE_AUTOMATION:
            handleAutomationConfig(doc);
            break;
        case MODE_QUEUE:
            handleQueueConfig(doc);
            break;
        case MODE_HYBRID:
            handleAutomationConfig(doc);
            handleQueueConfig(doc);
            handleRelayCommand(doc);
            break;
        default:
            break;
    }
}
