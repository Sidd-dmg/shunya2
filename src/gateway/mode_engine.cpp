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
#include "time_service.h"
#include "schedule_logic.h"
#include <cstdlib>
#include <Arduino.h>
#include <cstring>

namespace {
unsigned long s_nodeReadingSaveMs = 0;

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
    automationActive = false;
    queueActive = false;
}

/* Brings the relays in `owned` to `wanted`. Returns true if any had to move. */
bool driveRelays(uint8_t owned, uint8_t wanted, uint8_t source) {
    bool moved = false;
    for (int i = 0; i < RELAY_COUNT; ++i) {
        const uint8_t bit = (uint8_t)(1u << i);
        if (!(owned & bit)) continue;
        const bool on = (wanted & bit) != 0;
        if (relayStates[i] != on) {
            requestRelay(i, on, source);
            moved = true;
        }
    }
    return moved;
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

/* The schedule is a function of the time of day, so it needs no progress state:
 * a reboot, a clock correction or a new schedule all just re-evaluate it. */
uint8_t scheduleRelayMask(void) {
    const int minute = timeMinuteOfDay();
    if (!queueConfig.enabled || queuePaused || minute < 0) return 0;
    uint8_t mask = 0;
    for (uint8_t i = 0; i < queueConfig.stepCount; ++i) {
        const QueueStep &step = queueConfig.steps[i];
        if (scheduleWindowActive(step.onMin, step.offMin, (uint16_t)minute)) {
            mask |= step.relayMask;
        }
    }
    return mask;
}

void runQueueMode(void) {
    const uint8_t wanted = scheduleRelayMask();
    queueActive = wanted != 0;
    if (driveRelays(RELAY_MASK_ALL, wanted, 2)) {
        publishStatus();
    }
}

/* Each relay has one controller: the user, the rules or the schedule. */
void runHybridMode(void) {
    const uint32_t window = staleWindowMs(HYBRID_STALE_MS);
    uint8_t byRules = 0;
    for (int i = 0; i < MAX_AUTO_RULES; i++) {
        AutomationRule &rule = autoRules[i];
        if (!rule.enabled || rule.relayId < 1 || rule.relayId > RELAY_COUNT) {
            continue;
        }
        const NodeInfo *node = freshNode(rule.nodeId, window);
        if (!node) {
            continue; /* a stale sensor no longer asks for its relay */
        }
        updateRuleState(rule, ruleWantsOn(rule, *node));
        if (rule.lastState) {
            byRules |= (uint8_t)(1u << (rule.relayId - 1));
        }
    }
    const uint8_t bySchedule = scheduleRelayMask() & hybridQueueMask;
    automationActive = (byRules & hybridAutoMask) != 0;
    queueActive = bySchedule != 0;
    bool moved = driveRelays(hybridAutoMask, byRules, 3);
    moved = driveRelays(hybridQueueMask, bySchedule, 3) || moved;
    if (moved) {
        publishStatus();
    }
}

bool applyHybridOwnership(uint8_t autoMask, uint8_t queueMask) {
    if (!hybridOwnershipValid(autoMask, queueMask, RELAY_MASK_ALL)) return false;
    const uint8_t changed = (uint8_t)((hybridAutoMask ^ autoMask) | (hybridQueueMask ^ queueMask));
    hybridAutoMask = autoMask;
    hybridQueueMask = queueMask;
    hybridManualStates &= (uint8_t)~changed;
    if (operationMode == MODE_HYBRID) {
        /* A relay that changes hands starts off. */
        driveRelays(changed, 0, 3);
    }
    saveHybridConfig();
    return true;
}

uint8_t userRelayMask(void) {
    if (operationMode == MODE_MANUAL) return RELAY_MASK_ALL;
    if (operationMode == MODE_HYBRID) {
        return hybridManualMask(hybridAutoMask, hybridQueueMask, RELAY_MASK_ALL);
    }
    return 0;
}

void saveUserRelayStates(void) {
    if (!relayWaitForIdle(200)) return;
    if (operationMode == MODE_MANUAL) {
        saveManualModeConfig();
    } else if (operationMode == MODE_HYBRID) {
        uint8_t states = 0;
        for (int i = 0; i < RELAY_COUNT; ++i) {
            if (relayStates[i]) states |= (uint8_t)(1u << i);
        }
        hybridManualStates = states & userRelayMask();
        saveHybridConfig();
    }
}

void allRelaysOff(void) {
    switch (operationMode) {
        case MODE_QUEUE:
            /* Otherwise the schedule would switch them straight back on. */
            queuePaused = true;
            requestAllRelays(false, 2);
            break;
        case MODE_HYBRID:
            queuePaused = true;
            driveRelays((uint8_t)(userRelayMask() | hybridQueueMask), 0, 0);
            saveUserRelayStates();
            break;
        case MODE_MANUAL:
            requestAllRelays(false, 0);
            saveUserRelayStates();
            break;
        default:
            requestAllRelays(false, 0);
            break;
    }
}

uint8_t automationReleaseMask(void) {
    uint8_t mask = 0;
    if (operationMode != MODE_AUTOMATION) return 0; /* Hybrid re-evaluates by level */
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
        requestRelay(i, false, operationMode);
    }
}

void pauseQueue(void) {
    queuePaused = true;
}

void resumeQueue(void) {
    queuePaused = false;
}

void transitionToMode(uint8_t newMode) {
    const bool scheduled = newMode == MODE_QUEUE || newMode == MODE_HYBRID;
    /* Selecting a scheduled mode, even the current one, runs the schedule. */
    if (scheduled && (!queueConfig.enabled || queuePaused)) {
        queuePaused = false;
        if (!queueConfig.enabled) {
            queueConfig.enabled = true;
            saveQueueConfig();
        }
    }
    if (newMode == operationMode) {
        return;
    }
    operationMode = newMode;
    queuePaused = false;
    requestAllRelays(false, operationMode);
    rearmAutomationRules();
    relayWaitForIdle(200);
    if (operationMode == MODE_MANUAL) {
        /* Otherwise a reboot restores the states from the last Manual session. */
        saveManualModeConfig();
    } else if (operationMode == MODE_HYBRID) {
        hybridManualStates = 0;
        saveHybridConfig();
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
        timeServiceTick();
        /* Relays stay off while an update downloads. If it fails, the rules
         * must decide again because their relays were switched off. */
        static bool updating = false;
        if (updating && !otaInProgress) {
            rearmAutomationRules();
        }
        updating = otaInProgress;
        switch (otaInProgress ? MODE_MANUAL : operationMode) {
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
