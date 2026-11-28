#include "mode_engine.h"
#include "app_state.h"
#include "rtos.h"
#include "relay_control.h"
#include "persistence.h"
#include "mqtt_service.h"
#include "mqtt_commands.h"
#include "display_link.h"
#include "diagnostics.h"
#include "button.h"
#include <cstdlib>
#include <Arduino.h>
#include <cstring>

namespace {
int8_t s_pendingMode = -1;
unsigned long s_nodeReadingSaveMs = 0;
unsigned long s_queuePauseStartedMs = 0;

void saveNodeReadings(void) {
    const unsigned long now = millis();
    if (s_nodeReadingSaveMs != 0 && now - s_nodeReadingSaveMs < 300000UL) {
        return;
    }
    s_nodeReadingSaveMs = now;
    saveNodesToEEPROM();
}

uint32_t staleWindowMs(uint32_t baseMs) {
    const uint32_t byInterval =
        (uint32_t)sensorSleepSec * 1000UL * STALE_REPORT_INTERVALS;
    return byInterval > baseMs ? byInterval : baseMs;
}

/* A rule may only act on a node that has reported since boot and recently. */
const NodeInfo *freshNode(uint8_t nodeId, uint32_t windowMs) {
    const int8_t index = findNodeById(nodeId);
    if (index < 0 || !nodes[index].active || !nodes[index].live) return nullptr;
    if (millis() - nodes[index].lastSeen > windowMs) return nullptr;
    return &nodes[index];
}

/* Above max is on, below min is off, inside the band keeps the last state. */
bool bandWantsOn(float value, float low, float high, bool lastState) {
    if (value > high) return true;
    if (value < low) return false;
    return lastState;
}

bool ruleWantsOn(const AutomationRule &rule, const NodeInfo &node) {
    const bool temp = rule.useTempControl &&
        bandWantsOn(node.lastTemperature, rule.tempMin, rule.tempMax, rule.lastState);
    const bool hum = rule.useHumControl &&
        bandWantsOn(node.lastHumidity, rule.humMin, rule.humMax, rule.lastState);
    if (rule.useTempControl && rule.useHumControl) {
        return rule.logicOR ? (temp || hum) : (temp && hum);
    }
    return rule.useTempControl ? temp : hum;
}

/* Applies the 3 s debounce. Returns true when lastState changed. */
bool updateRuleState(AutomationRule &rule, bool wantsOn) {
    if (wantsOn == rule.lastState) return false;
    const unsigned long now = millis();
    if (rule.lastStateChange != 0 && now - rule.lastStateChange < 3000) return false;
    rule.lastState = wantsOn;
    rule.lastStateChange = now;
    return true;
}

/* The relays were just forced off, so every rule has to decide again. */
void rearmAutomationRules(void) {
    for (int i = 0; i < MAX_AUTO_RULES; ++i) {
        autoRules[i].lastState = false;
        autoRules[i].lastStateChange = 0;
    }
    for (int i = 0; i < RELAY_COUNT; ++i) {
        automationOwns[i] = false;
        hybridRelayStates[i] = false;
    }
    automationActive = false;
    queueActive = false;
}
}

void runAutomationMode(void) {
    const uint32_t window = staleWindowMs(AUTOMATION_STALE_MS);
    for (int i = 0; i < MAX_AUTO_RULES; i++) {
        AutomationRule &rule = autoRules[i];
        if (!rule.enabled || rule.relayId < 1 || rule.relayId > RELAY_COUNT) {
            continue;
        }
        const NodeInfo *node = freshNode(rule.nodeId, window);
        if (node && updateRuleState(rule, ruleWantsOn(rule, *node))) {
            requestRelay(rule.relayId - 1, rule.lastState, 1);
        }
    }
}

void runQueueMode(void) {
    if (!queueRunning || queueConfig.stepCount == 0 || queuePaused) {
        return;
    }
    unsigned long currentMillis = millis();
    unsigned long elapsed = (currentMillis - queueStepStartTime) / 1000;
    QueueStep &currentStep = queueConfig.steps[currentQueueStep];
    if (elapsed < currentStep.duration) {
        return;
    }
    for (int i = 0; i < RELAY_COUNT; i++) {
        if (currentStep.relayMask & (1 << i)) {
            requestRelay(i, false, 2);
        }
    }
    currentQueueStep++;
    if (currentQueueStep >= queueConfig.stepCount) {
        if (queueConfig.loop) {
            currentQueueStep = 0;
        } else {
            queueRunning = false;
            requestAllRelays(false, 2);
            if (s_pendingMode >= 0) {
                const uint8_t targetMode = (uint8_t)s_pendingMode;
                s_pendingMode = -1;
                transitionToMode(targetMode, false);
            }
            publishStatus();
            return;
        }
    }
    queueStepStartTime = currentMillis;
    QueueStep &newStep = queueConfig.steps[currentQueueStep];
    if (newStep.relayMask != 0) {
        for (int i = 0; i < RELAY_COUNT; i++) {
            if (newStep.relayMask & (1 << i)) {
                requestRelay(i, true, 2);
            }
        }
    }
    publishStatus();
}

void runHybridMode(void) {
    for (int i = 0; i < RELAY_COUNT; i++) {
        automationOwns[i] = false;
    }
    automationActive = false;
    const uint32_t window = staleWindowMs(HYBRID_STALE_MS);
    for (int i = 0; i < MAX_AUTO_RULES; i++) {
        AutomationRule &rule = autoRules[i];
        if (!rule.enabled || rule.relayId < 1 || rule.relayId > RELAY_COUNT) {
            continue;
        }
        const NodeInfo *node = freshNode(rule.nodeId, window);
        if (!node) {
            continue;
        }
        updateRuleState(rule, ruleWantsOn(rule, *node));
        if (rule.lastState) {
            automationOwns[rule.relayId - 1] = true;
            automationActive = true;
        }
    }
    for (int i = 0; i < MAX_AUTO_RULES; i++) {
        if (!autoRules[i].enabled) {
            continue;
        }
        uint8_t relayIdx = autoRules[i].relayId - 1;
        if (relayIdx >= RELAY_COUNT) {
            continue;
        }
        if (automationOwns[relayIdx]) {
            hybridRelayStates[relayIdx] = true;
            if (!relayStates[relayIdx]) {
                requestRelay(relayIdx, true, 3);
            }
        }
    }
    queueActive = false;
    if (queueRunning && queueConfig.stepCount > 0 && !queuePaused) {
        unsigned long elapsed = (millis() - queueStepStartTime) / 1000;
        QueueStep &currentStep = queueConfig.steps[currentQueueStep];
        if (elapsed >= currentStep.duration) {
            for (int i = 0; i < RELAY_COUNT; i++) {
                if ((currentStep.relayMask & (1 << i)) && !automationOwns[i]) {
                    requestRelay(i, false, 3);
                    hybridRelayStates[i] = false;
                }
            }
            currentQueueStep++;
            if (currentQueueStep >= queueConfig.stepCount) {
                if (queueConfig.loop) {
                    currentQueueStep = 0;
                } else {
                    queueRunning = false;
                    publishStatus();
                    return;
                }
            }
            queueStepStartTime = millis();
            QueueStep &newStep = queueConfig.steps[currentQueueStep];
            if (newStep.relayMask != 0) {
                for (int i = 0; i < RELAY_COUNT; i++) {
                    if ((newStep.relayMask & (1 << i)) && !automationOwns[i]) {
                        requestRelay(i, true, 3);
                        hybridRelayStates[i] = true;
                        queueActive = true;
                    }
                }
            }
            publishStatus();
        } else if (currentStep.relayMask != 0) {
            for (int i = 0; i < RELAY_COUNT; i++) {
                if ((currentStep.relayMask & (1 << i)) && !automationOwns[i]) {
                    if (!relayStates[i]) {
                        requestRelay(i, true, 3);
                        hybridRelayStates[i] = true;
                    }
                    queueActive = true;
                }
            }
        }
    }
    for (int i = 0; i < RELAY_COUNT; i++) {
        if (!automationOwns[i] && relayStates[i]) {
            bool queueWantsIt = false;
            if (queueRunning && !queuePaused && queueConfig.stepCount > 0) {
                QueueStep &currentStep = queueConfig.steps[currentQueueStep];
                if (currentStep.relayMask & (1 << i)) {
                    queueWantsIt = true;
                }
            }
            if (!queueWantsIt && hybridRelayStates[i]) {
                requestRelay(i, false, 3);
                hybridRelayStates[i] = false;
            }
        }
    }
}

uint8_t automationReleaseMask(void) {
    uint8_t mask = 0;
    if (operationMode != MODE_AUTOMATION && operationMode != MODE_HYBRID) return 0;
    for (int i = 0; i < MAX_AUTO_RULES; ++i) {
        if (!autoRules[i].enabled || !autoRules[i].lastState) continue;
        if (autoRules[i].relayId < 1 || autoRules[i].relayId > RELAY_COUNT) continue;
        mask |= (uint8_t)(1u << (autoRules[i].relayId - 1));
    }
    return mask;
}

void applyAutomationRelease(uint8_t mask) {
    for (uint8_t i = 0; i < RELAY_COUNT; ++i) {
        if ((mask & (uint8_t)(1u << i)) == 0) continue;
        hybridRelayStates[i] = false;
        requestRelay(i, false, operationMode);
    }
}

void pauseQueue(void) {
    if (!queueRunning || queuePaused) return;
    s_queuePauseStartedMs = millis();
    queuePaused = true;
}

void resumeQueue(void) {
    if (!queueRunning || !queuePaused) return;
    queueStepStartTime += millis() - s_queuePauseStartedMs;
    queuePaused = false;
}

void transitionToMode(uint8_t newMode, bool graceful) {
    if (newMode == operationMode) {
        return;
    }
    if (graceful && operationMode == MODE_QUEUE && queueRunning) {
        queueConfig.loop = false;
        s_pendingMode = (int8_t)newMode;
        return;
    }
    s_pendingMode = -1;
    const uint8_t oldMode = operationMode;
    if (operationMode == MODE_QUEUE || operationMode == MODE_HYBRID) {
        queueRunning = false;
        queuePaused = false;
    }
    operationMode = newMode;
    if (oldMode != MODE_MANUAL || operationMode != MODE_MANUAL) {
        requestAllRelays(false, operationMode);
    }
    rearmAutomationRules();
    if (operationMode == MODE_MANUAL) {
        /* Otherwise a reboot restores the states from the last Manual session. */
        relayWaitForIdle(200);
        saveManualModeConfig();
    }
    if ((operationMode == MODE_QUEUE || operationMode == MODE_HYBRID) && queueConfig.stepCount > 0) {
        queueRunning = true;
        queuePaused = false;
        queueConfig.autoStart = true;
        currentQueueStep = 0;
        queueStepStartTime = millis();
        QueueStep &firstStep = queueConfig.steps[0];
        if (firstStep.relayMask != 0) {
            for (int i = 0; i < RELAY_COUNT; i++) {
                if (firstStep.relayMask & (1 << i)) {
                    if (operationMode == MODE_QUEUE) {
                        requestRelay(i, true, 2);
                    } else {
                        queueActive = true;
                        hybridRelayStates[i] = true;
                    }
                }
            }
        }
        saveQueueConfig();
    }
}

void relayTask(void *pvParameters) {
    (void)pvParameters;
    RelayCommand cmd;
    for (;;) {
        /* Blocking here costs no CPU and applies a command as soon as it is queued. */
        if (xQueueReceive(relayQueue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (xSemaphoreTake(relayMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (cmd.relayId == 0xFF) {
                for (int i = 0; i < RELAY_COUNT; i++) {
                    applyRelayLocked(i, cmd.state, cmd.triggerSource);
                }
            } else {
                applyRelayLocked(cmd.relayId, cmd.state, cmd.triggerSource);
            }
            xSemaphoreGive(relayMutex);
        } else {
            diagnosticsLog("relay/apply", "FAIL mutex timeout");
        }
        relayCommandApplied();
    }
}

void sensorTask(void *pvParameters) {
    (void)pvParameters;
    SensorQueueItem item;
    for (;;) {
        if (xQueueReceive(sensorQueue, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (xSemaphoreTake(nodesMutex, pdMS_TO_TICKS(100)) != pdTRUE) {
            continue;
        }
        if (item.type == SENSOR_EVT_JOINED || item.type == SENSOR_EVT_LIST) {
            int8_t idx = findNodeByIeee(item.ieee);
            if (idx < 0 && item.nodeId >= 1) {
                idx = findNodeById(item.nodeId);
            }
            /* The hub NVS is the recovery source after an S3 reboot. If the
             * local EEPROM record was interrupted or erased, restore this
             * known hub node instead of deleting it as a "stale" entry. */
            const bool restoreFromHub = item.type == SENSOR_EVT_LIST;
            bool added = false;
            if (idx < 0 && nodeCount < MAX_NODES &&
                (item.type == SENSOR_EVT_JOINED || restoreFromHub) &&
                item.nodeId >= 1 && item.nodeId <= MAX_NODES) {
                idx = (int8_t)nodeCount;
                nodeCount++;
                memset(&nodes[idx], 0, sizeof(nodes[idx]));
                nodes[idx].nodeId = item.nodeId;
                nodes[idx].batteryPercent = BATTERY_PCT_UNKNOWN;
                added = true;
            }
            if (idx >= 0) {
                if (item.nodeId >= 1 && item.nodeId <= MAX_NODES) {
                    nodes[idx].nodeId = item.nodeId;
                }
                memcpy(nodes[idx].ieee, item.ieee, 8);
                nodes[idx].shortAddr = item.shortAddr;
                if (item.lqi) {
                    nodes[idx].lqi = item.lqi;
                }
                nodes[idx].active = true;
                /* The hub lists every slot once a minute, dead sensors included,
                 * and its stored reading can be old or zero after it reboots. So
                 * the list never refreshes the age of a known node, and supplies
                 * readings only for a node this gateway had lost. */
                if (added || item.type == SENSOR_EVT_JOINED) {
                    nodes[idx].lastSeen = millis();
                }
                if (added && item.hasReading) {
                    nodes[idx].lastTemperature = item.temperature;
                    nodes[idx].lastHumidity = item.humidity;
                    nodes[idx].batteryPercent = item.batteryPercent;
                }
            }
            xSemaphoreGive(nodesMutex);
            if (item.type == SENSOR_EVT_JOINED || added) {
                diagnosticsLog("sensor", "joined node=%u short=0x%04X",
                               item.nodeId, item.shortAddr);
                s_nodeReadingSaveMs = millis();
                saveNodesToEEPROM();
                publishStatus();
            }
            continue;
        }
        if (item.type == SENSOR_EVT_LEFT) {
            /* Leave announcements do not unpair a node. FORGET and FORGET ALL
             * are the only paths that remove one. */
            xSemaphoreGive(nodesMutex);
            diagnosticsLog("sensor", "ignored leave for node=%u; still paired",
                           item.nodeId);
            continue;
        }
        bool adopted = false;
        int8_t idx = findNodeByIeee(item.ieee);
        if (idx < 0) {
            idx = findNodeById(item.nodeId);
        }
        if (idx < 0 && item.nodeId >= 1 && item.nodeId <= MAX_NODES &&
            nodeCount < MAX_NODES) {
            idx = (int8_t)nodeCount;
            nodeCount++;
            memset(&nodes[idx], 0, sizeof(nodes[idx]));
            nodes[idx].nodeId = item.nodeId;
            memcpy(nodes[idx].ieee, item.ieee, 8);
            nodes[idx].batteryPercent = BATTERY_PCT_UNKNOWN;
            adopted = true;
        }
        if (idx < 0) {
            xSemaphoreGive(nodesMutex);
            diagnosticsLog("sensor", "dropped data node=%u (table full)", item.nodeId);
            continue;
        }
        nodes[idx].lastTemperature = item.temperature;
        nodes[idx].lastHumidity = item.humidity;
        nodes[idx].batteryPercent = item.batteryPercent;
        nodes[idx].lastSeen = millis();
        nodes[idx].active = true;
        nodes[idx].live = true;
        nodes[idx].lqi = item.lqi;
        if (item.shortAddr) {
            nodes[idx].shortAddr = item.shortAddr;
        }
        uint8_t nid = nodes[idx].nodeId;
        xSemaphoreGive(nodesMutex);
        if (adopted) {
            diagnosticsLog("sensor", "adopted node=%u from sensor data", nid);
            s_nodeReadingSaveMs = millis();
            saveNodesToEEPROM();
            publishStatus();
        } else {
            saveNodeReadings();
        }
        publishSensorData(nid, item.temperature, item.humidity, item.batteryPercent);
    }
}

void modeTask(void *pvParameters) {
    (void)pvParameters;
    unsigned long lastDisplayTime = 0;
    unsigned long lastDisplayHeartbeat = 0;
    for (;;) {
        MqttCmdItem *cmd = nullptr;
        while (xQueueReceive(cmdQueue, &cmd, 0) == pdTRUE) {
            processMqttCommandPayload(cmd->payload, cmd->length);
            free(cmd);
        }
        displayProcessPendingCommands();
        switch (operationMode) {
            case MODE_AUTOMATION:
                runAutomationMode();
                break;
            case MODE_QUEUE:
                runQueueMode();
                break;
            case MODE_HYBRID:
                runHybridMode();
                break;
            default:
                break;
        }
        if (millis() - lastDisplayHeartbeat >= DISPLAY_LINK_HEARTBEAT_MS) {
            displaySendHeartbeat();
            lastDisplayHeartbeat = millis();
        }
        /* A waiting touch command owns the link. The periodic snapshot is
         * sent on the next free pass, and forced out if it is 10 s late. */
        if (millis() - lastDisplayTime >= DISPLAY_LINK_SNAPSHOT_REFRESH_MS) {
            if (displayHasPendingCommands() &&
                millis() - lastDisplayTime < DISPLAY_LINK_SNAPSHOT_REFRESH_MS * 2UL) {
                displayProcessPendingCommands();
            } else {
                displaySendSnapshot();
                lastDisplayTime = millis();
            }
        }
        displayProcessPendingCommands();
        if (pairingMode && (millis() - pairingModeStartTime >= PAIRING_MODE_DURATION_MS)) {
            disablePairingMode();
        }
        checkButtonPress();
        vTaskDelay(pdMS_TO_TICKS(displayHasPendingCommands() ? 1 : 50));
    }
}
