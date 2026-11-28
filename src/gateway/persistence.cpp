#include "persistence.h"
#include "hub_link.h"
#include "app_state.h"
#include "rtos.h"
#include <EEPROM.h>
#include <Arduino.h>
#include <cstring>
#include "schedule_logic.h"
#include "stored_data_check.h"

static uint8_t s_repairs;

uint8_t persistenceRepairs(void) {
    return s_repairs;
}

#if !defined(TEST_EEPROM_H)
#include <nvs.h>

/* Arduino writes the EEPROM image as one NVS blob and keeps the old copy
 * until the new copy fits. Erase the oversized blob before opening it. */
static void shrinkStoredEeprom(void) {
    nvs_handle_t handle;
    if (nvs_open("eeprom", NVS_READWRITE, &handle) != ESP_OK) return;
    size_t stored = 0;
    if (nvs_get_blob(handle, "eeprom", nullptr, &stored) == ESP_OK &&
        stored > EEPROM_SIZE) {
        uint8_t *previous = (uint8_t *)malloc(stored);
        uint8_t *kept = (uint8_t *)malloc(EEPROM_SIZE);
        size_t readSize = stored;
        if (previous && kept &&
            nvs_get_blob(handle, "eeprom", previous, &readSize) == ESP_OK) {
            memcpy(kept, previous, EEPROM_SIZE);
            if (nvs_erase_key(handle, "eeprom") == ESP_OK &&
                nvs_commit(handle) == ESP_OK &&
                nvs_set_blob(handle, "eeprom", kept, EEPROM_SIZE) == ESP_OK) {
                nvs_commit(handle);
                Serial.printf("EEPROM image reduced from %u to %u bytes\n",
                              (unsigned)stored, EEPROM_SIZE);
            }
        }
        free(previous);
        free(kept);
    }
    nvs_close(handle);
}

static bool commitEeprom(void) {
    if (EEPROM.commit()) return true;
    Serial.println("EEPROM commit failed; reclaiming NVS blob");
    nvs_handle_t handle;
    if (nvs_open("eeprom", NVS_READWRITE, &handle) != ESP_OK) return false;
    nvs_erase_key(handle, "eeprom");
    nvs_commit(handle);
    nvs_close(handle);
    const bool saved = EEPROM.commit();
    if (!saved) Serial.println("EEPROM commit failed after reclaim");
    return saved;
}
#else
static bool commitEeprom(void) { return EEPROM.commit(); }
#endif

struct __attribute__((packed)) NodeSchemaMarker {
    uint32_t magic;
    uint8_t version;
    uint8_t count;
    uint16_t recordsCrc;
};

static uint16_t nodeRecordsCrc(const uint8_t *data, size_t length) {
    uint16_t crc = 0xFFFFu;
    while (length--) {
        crc ^= (uint16_t)*data++ << 8;
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u)
                                  : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static void readNodeRecord(int address, NodeInfo &node) {
    node.nodeId = EEPROM.read(address);
    for (uint8_t j = 0; j < 8; ++j) {
        node.ieee[j] = EEPROM.read(address + 1 + j);
    }
    node.shortAddr = (uint16_t)EEPROM.read(address + 9) |
                     ((uint16_t)EEPROM.read(address + 10) << 8);
    node.active = true;
    node.lqi = 0;
    node.lastTemperature = 0;
    node.lastHumidity = 0;
    node.lastSeen = 0;
    node.live = false;
    node.batteryPercent = BATTERY_PCT_UNKNOWN;
}

void persistenceBegin(void) {
#if !defined(TEST_EEPROM_H)
    shrinkStoredEeprom();
#endif
    EEPROM.begin(EEPROM_SIZE);
}

void initializeAutomationRules(void) {
    for (int i = 0; i < MAX_AUTO_RULES; i++) {
        autoRules[i].nodeId = 0;
        autoRules[i].relayId = 0;
        autoRules[i].tempMin = 20.0;
        autoRules[i].tempMax = 30.0;
        autoRules[i].humMin = 30.0;
        autoRules[i].humMax = 70.0;
        autoRules[i].enabled = false;
        autoRules[i].lastState = false;
        autoRules[i].useTempControl = false;
        autoRules[i].useHumControl = false;
        autoRules[i].logicOR = true;
        autoRules[i].lastStateChange = 0;
    }
}

void initializeQueueConfig(void) {
    queueConfig.stepCount = 0;
    queueConfig.enabled = false;
    memset(queueConfig.steps, 0, sizeof(queueConfig.steps));
}

/* Drops records with no usable identity and blanks impossible readings. A
 * dropped sensor that the hub still knows is restored from its node list. */
static void sanitizeNodes(void) {
    uint8_t kept = 0;
    bool changed = false;
    uint32_t seenIds = 0;
    for (uint8_t i = 0; i < nodeCount; ++i) {
        NodeInfo node = nodes[i];
        if (node.nodeId < 1 || node.nodeId > MAX_NODES || (seenIds & (1UL << node.nodeId))) {
            changed = true;
            continue;
        }
        seenIds |= 1UL << node.nodeId;
        if (!storedTemperatureValid(node.lastTemperature)) {
            node.lastTemperature = 0;
            changed = true;
        }
        if (!storedHumidityValid(node.lastHumidity)) {
            node.lastHumidity = 0;
            changed = true;
        }
        if (!storedBatteryValid(node.batteryPercent)) {
            node.batteryPercent = BATTERY_PCT_UNKNOWN;
            changed = true;
        }
        nodes[kept++] = node;
    }
    nodeCount = kept;
    if (changed) {
        s_repairs |= STORAGE_RESET_SENSORS;
        Serial.println("Stored sensor data was invalid; repaired");
        saveNodesToEEPROM();
    }
}

static int nodeRecordSize(uint8_t version) {
    return version >= 3 ? EEPROM_NODE_RECORD_V3_SIZE : EEPROM_NODE_RECORD_SIZE;
}

void loadNodesFromEEPROM(void) {
    NodeSchemaMarker marker{};
    EEPROM.get(EEPROM_NODES_SCHEMA_ADDR, marker);
    const bool versioned =
        marker.magic == EEPROM_NODES_SCHEMA_MAGIC &&
        (marker.version == 2 || marker.version == EEPROM_NODES_SCHEMA_VERSION) &&
        marker.count <= MAX_NODES;
    if (versioned) {
        const int recordSize = nodeRecordSize(marker.version);
        uint8_t records[MAX_NODES * EEPROM_NODE_RECORD_V3_SIZE];
        const size_t bytes = (size_t)MAX_NODES * (size_t)recordSize;
        for (size_t i = 0; i < bytes; ++i)
            records[i] = EEPROM.read(EEPROM_NODES_V2_START_ADDR + (int)i);
        if (marker.recordsCrc == nodeRecordsCrc(records, bytes)) {
            nodeCount = marker.count;
            for (uint8_t i = 0; i < nodeCount; ++i) {
                const int address = EEPROM_NODES_V2_START_ADDR + i * recordSize;
                readNodeRecord(address, nodes[i]);
                if (marker.version >= 3) {
                    EEPROM.get(address + 11, nodes[i].lastTemperature);
                    EEPROM.get(address + 15, nodes[i].lastHumidity);
                    nodes[i].batteryPercent = EEPROM.read(address + 19);
                }
            }
            Serial.printf("Loaded %u nodes from EEPROM schema v%u\n",
                          nodeCount, marker.version);
            if (marker.version != EEPROM_NODES_SCHEMA_VERSION) {
                saveNodesToEEPROM();
            }
            sanitizeNodes();
            return;
        }
        /* A recognized marker with an invalid count/CRC is a torn write,
         * not permission to resurrect stale legacy records. */
        nodeCount = 0;
        s_repairs |= STORAGE_RESET_SENSORS;
        Serial.println("Node schema corrupt; resetting node table");
        saveNodesToEEPROM();
        return;
    }

    const uint8_t legacyCount = EEPROM.read(EEPROM_NODE_COUNT_ADDR);
    nodeCount = legacyCount <= 4 ? legacyCount : 0;
    for (uint8_t i = 0; i < nodeCount; ++i)
        readNodeRecord(EEPROM_NODES_START_ADDR + i * EEPROM_NODE_RECORD_SIZE,
                       nodes[i]);
    Serial.printf("Migrating %u legacy EEPROM nodes to schema v%u\n",
                  nodeCount, EEPROM_NODES_SCHEMA_VERSION);
    saveNodesToEEPROM();
    /* Migration is one-way. Clearing the old count prevents an erased v2
     * marker from reviving records that the user later forgot. */
    EEPROM.write(EEPROM_NODE_COUNT_ADDR, 0);
    commitEeprom();
    sanitizeNodes();
}

void saveNodesToEEPROM(void) {
    if (eepromMutex && xSemaphoreTake(eepromMutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        return;
    }
    uint8_t records[MAX_NODES * EEPROM_NODE_RECORD_V3_SIZE] = {};
    const uint8_t savedCount = nodeCount <= MAX_NODES ? nodeCount : MAX_NODES;
    for (uint8_t i = 0; i < savedCount; ++i) {
        const size_t offset = i * EEPROM_NODE_RECORD_V3_SIZE;
        records[offset] = nodes[i].nodeId;
        for (uint8_t j = 0; j < 8; ++j) {
            records[offset + 1 + j] = nodes[i].ieee[j];
        }
        records[offset + 9] = (uint8_t)(nodes[i].shortAddr & 0xFF);
        records[offset + 10] = (uint8_t)(nodes[i].shortAddr >> 8);
        memcpy(&records[offset + 11], &nodes[i].lastTemperature, 4);
        memcpy(&records[offset + 15], &nodes[i].lastHumidity, 4);
        records[offset + 19] = nodes[i].batteryPercent;
    }
    for (size_t i = 0; i < sizeof(records); ++i)
        EEPROM.write(EEPROM_NODES_V2_START_ADDR + (int)i, records[i]);
    const NodeSchemaMarker marker = {
        EEPROM_NODES_SCHEMA_MAGIC, EEPROM_NODES_SCHEMA_VERSION, savedCount,
        nodeRecordsCrc(records, sizeof(records))
    };
    EEPROM.put(EEPROM_NODES_SCHEMA_ADDR, marker);
    const bool saved = commitEeprom();
    if (eepromMutex) {
        xSemaphoreGive(eepromMutex);
    }
    Serial.println(saved ? "Nodes saved to EEPROM" : "Node save failed");
}

void saveManualModeConfig(void) {
    for (int i = 0; i < RELAY_COUNT; i++) {
        EEPROM.write(EEPROM_MANUAL_RELAYS_ADDR + i, relayStates[i] ? 1 : 0);
    }
    commitEeprom();
}

void saveModeConfig(void) {
    if (eepromMutex && xSemaphoreTake(eepromMutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        return;
    }
    EEPROM.write(EEPROM_MODE_ADDR, operationMode);
    commitEeprom();
    if (eepromMutex) {
        xSemaphoreGive(eepromMutex);
    }
}

void loadManualModeConfig(void) {
    for (int i = 0; i < RELAY_COUNT; i++) {
        uint8_t state = EEPROM.read(EEPROM_MANUAL_RELAYS_ADDR + i);
        relayStates[i] = (state == 1);
        digitalWrite(relayPins[i], relayStates[i] ? HIGH : LOW);
    }
}

void saveAutomationConfig(void) {
    int addr = EEPROM_AUTO_RULES_ADDR;
    uint8_t activeRules = 0;
    for (int i = 0; i < MAX_AUTO_RULES; i++) {
        if (autoRules[i].enabled) {
            activeRules++;
        }
    }
    EEPROM.write(addr++, activeRules);
    for (int i = 0; i < MAX_AUTO_RULES; i++) {
        if (!autoRules[i].enabled) {
            continue;
        }
        EEPROM.write(addr++, autoRules[i].nodeId);
        EEPROM.write(addr++, autoRules[i].relayId);
        EEPROM.write(addr++, autoRules[i].enabled ? 1 : 0);
        EEPROM.write(addr++, autoRules[i].useTempControl ? 1 : 0);
        EEPROM.write(addr++, autoRules[i].useHumControl ? 1 : 0);
        EEPROM.write(addr++, autoRules[i].logicOR ? 1 : 0);
        EEPROM.put(addr, autoRules[i].tempMin);
        addr += sizeof(float);
        EEPROM.put(addr, autoRules[i].tempMax);
        addr += sizeof(float);
        EEPROM.put(addr, autoRules[i].humMin);
        addr += sizeof(float);
        EEPROM.put(addr, autoRules[i].humMax);
        addr += sizeof(float);
        EEPROM.write(addr++, autoRules[i].lastState ? 1 : 0);
    }
    commitEeprom();
}

void loadAutomationConfig(void) {
    int addr = EEPROM_AUTO_RULES_ADDR;
    const uint8_t stored = EEPROM.read(addr++);
    initializeAutomationRules();
    if (stored == 0xFF) {
        return; /* blank */
    }
    bool damaged = stored > MAX_AUTO_RULES;
    uint8_t kept = 0;
    for (int i = 0; !damaged && i < stored; i++) {
        const uint8_t node = EEPROM.read(addr++);
        const uint8_t relay = EEPROM.read(addr++);
        const uint8_t enabled = EEPROM.read(addr++);
        const uint8_t useTemp = EEPROM.read(addr++);
        const uint8_t useHum = EEPROM.read(addr++);
        const uint8_t logicOr = EEPROM.read(addr++);
        float bounds[4];
        for (float &bound : bounds) {
            EEPROM.get(addr, bound);
            addr += sizeof(float);
        }
        addr++; /* the saved on/off state: relays start off, so rules do too */
        if (!storedRuleValid(node, relay, enabled, useTemp, useHum, logicOr, bounds[0],
                             bounds[1], bounds[2], bounds[3], MAX_NODES, RELAY_COUNT)) {
            s_repairs |= STORAGE_RESET_RULES;
            continue;
        }
        AutomationRule &rule = autoRules[kept++];
        rule.nodeId = node;
        rule.relayId = relay;
        rule.enabled = true;
        rule.useTempControl = useTemp == 1;
        rule.useHumControl = useHum == 1;
        rule.logicOR = logicOr == 1;
        rule.tempMin = bounds[0];
        rule.tempMax = bounds[1];
        rule.humMin = bounds[2];
        rule.humMax = bounds[3];
    }
    if (damaged) {
        s_repairs |= STORAGE_RESET_RULES;
    }
    if (s_repairs & STORAGE_RESET_RULES) {
        Serial.println("Invalid automation rules removed");
        saveAutomationConfig();
    }
}

static uint8_t eepromSum(int address, int length) {
    uint8_t sum = 0xA7;
    for (int i = 0; i < length; ++i) {
        sum = (uint8_t)((sum << 1 | sum >> 7) ^ EEPROM.read(address + i));
    }
    return sum;
}

static constexpr int SCHEDULE_BYTES = 3 + MAX_QUEUE_STEPS * 5;

void saveQueueConfig(void) {
    int addr = EEPROM_SCHEDULE_ADDR;
    EEPROM.write(addr++, EEPROM_SCHEDULE_MAGIC);
    EEPROM.write(addr++, queueConfig.stepCount);
    EEPROM.write(addr++, queueConfig.enabled ? 1 : 0);
    for (int i = 0; i < MAX_QUEUE_STEPS; i++) {
        const bool used = i < queueConfig.stepCount;
        const QueueStep step = used ? queueConfig.steps[i] : QueueStep{0, 0, 0};
        EEPROM.write(addr++, step.relayMask);
        EEPROM.write(addr++, (uint8_t)(step.onMin & 0xFF));
        EEPROM.write(addr++, (uint8_t)(step.onMin >> 8));
        EEPROM.write(addr++, (uint8_t)(step.offMin & 0xFF));
        EEPROM.write(addr++, (uint8_t)(step.offMin >> 8));
    }
    EEPROM.write(addr, eepromSum(EEPROM_SCHEDULE_ADDR, SCHEDULE_BYTES));
    commitEeprom();
}

void loadQueueConfig(void) {
    initializeQueueConfig();
    const uint8_t count = EEPROM.read(EEPROM_SCHEDULE_ADDR + 1);
    if (EEPROM.read(EEPROM_SCHEDULE_ADDR) != EEPROM_SCHEDULE_MAGIC || count > MAX_QUEUE_STEPS ||
        EEPROM.read(EEPROM_SCHEDULE_ADDR + SCHEDULE_BYTES) !=
            eepromSum(EEPROM_SCHEDULE_ADDR, SCHEDULE_BYTES)) {
        return;
    }
    queueConfig.enabled = EEPROM.read(EEPROM_SCHEDULE_ADDR + 2) == 1;
    int addr = EEPROM_SCHEDULE_ADDR + 3;
    for (int i = 0; i < count; i++, addr += 5) {
        QueueStep step;
        step.relayMask = EEPROM.read(addr) & RELAY_MASK_ALL;
        step.onMin = (uint16_t)(EEPROM.read(addr + 1) | (EEPROM.read(addr + 2) << 8));
        step.offMin = (uint16_t)(EEPROM.read(addr + 3) | (EEPROM.read(addr + 4) << 8));
        if (scheduleWindowValid(step.onMin, step.offMin)) {
            queueConfig.steps[queueConfig.stepCount++] = step;
        }
    }
}

void saveHybridConfig(void) {
    EEPROM.write(EEPROM_HYBRID_MAP_ADDR, EEPROM_HYBRID_MAP_MAGIC);
    EEPROM.write(EEPROM_HYBRID_MAP_ADDR + 1, hybridAutoMask);
    EEPROM.write(EEPROM_HYBRID_MAP_ADDR + 2, hybridQueueMask);
    EEPROM.write(EEPROM_HYBRID_MAP_ADDR + 3, hybridManualStates);
    EEPROM.write(EEPROM_HYBRID_MAP_ADDR + 4, eepromSum(EEPROM_HYBRID_MAP_ADDR, 4));
    commitEeprom();
}

void loadHybridConfig(void) {
    hybridAutoMask = 0;
    hybridQueueMask = 0;
    hybridManualStates = 0;
    if (EEPROM.read(EEPROM_HYBRID_MAP_ADDR) != EEPROM_HYBRID_MAP_MAGIC ||
        EEPROM.read(EEPROM_HYBRID_MAP_ADDR + 4) != eepromSum(EEPROM_HYBRID_MAP_ADDR, 4)) {
        return;
    }
    const uint8_t autoMask = EEPROM.read(EEPROM_HYBRID_MAP_ADDR + 1);
    const uint8_t queueMask = EEPROM.read(EEPROM_HYBRID_MAP_ADDR + 2);
    if (!hybridOwnershipValid(autoMask, queueMask, RELAY_MASK_ALL)) {
        return;
    }
    hybridAutoMask = autoMask;
    hybridQueueMask = queueMask;
    hybridManualStates = EEPROM.read(EEPROM_HYBRID_MAP_ADDR + 3) &
                         hybridManualMask(autoMask, queueMask, RELAY_MASK_ALL);
}

void saveSensorSleep(void) {
    uint16_t seconds = shunya_clamp_sleep_sec(sensorSleepSec);
    EEPROM.write(EEPROM_SENSOR_SLEEP_ADDR, (uint8_t)(seconds & 0xFF));
    EEPROM.write(EEPROM_SENSOR_SLEEP_ADDR + 1, (uint8_t)(seconds >> 8));
    commitEeprom();
}

void loadSensorSleep(void) {
    uint16_t seconds = (uint16_t)EEPROM.read(EEPROM_SENSOR_SLEEP_ADDR) |
                       ((uint16_t)EEPROM.read(EEPROM_SENSOR_SLEEP_ADDR + 1) << 8);
    if (seconds == 0xFFFFu || seconds == 0) {
        sensorSleepSec = SENSOR_SLEEP_DEFAULT_S;
        return;
    }
    sensorSleepSec = shunya_clamp_sleep_sec(seconds);
    if (sensorSleepSec != seconds) {
        s_repairs |= STORAGE_RESET_SLEEP;
        sensorSleepSec = SENSOR_SLEEP_DEFAULT_S;
        saveSensorSleep();
    }
}

void applySensorSleep(uint16_t seconds) {
    sensorSleepSec = shunya_clamp_sleep_sec(seconds);
    saveSensorSleep();
    hubRequestSetSleep(sensorSleepSec);
}

void loadConfigFromEEPROM(void) {
    operationMode = EEPROM.read(EEPROM_MODE_ADDR);
    if (operationMode > MODE_HYBRID) {
        if (operationMode != 0xFF) {
            s_repairs |= STORAGE_RESET_MODE;
        }
        operationMode = MODE_MANUAL;
        EEPROM.write(EEPROM_MODE_ADDR, operationMode);
        commitEeprom();
    }
    for (int i = 0; i < RELAY_COUNT; i++) {
        if (!storedSwitchValid(EEPROM.read(EEPROM_MANUAL_RELAYS_ADDR + i))) {
            /* One bad byte makes the set untrustworthy: all off. */
            for (int j = 0; j < RELAY_COUNT; j++) {
                EEPROM.write(EEPROM_MANUAL_RELAYS_ADDR + j, 0);
            }
            commitEeprom();
            s_repairs |= STORAGE_RESET_RELAY_STATES;
            break;
        }
    }
    /* Saved relay states belong to Manual mode. Energising them in any other
     * mode leaves outputs on that nothing will switch off. */
    if (operationMode == MODE_MANUAL) {
        loadManualModeConfig();
    }
    loadAutomationConfig();
    loadQueueConfig();
    loadHybridConfig();
    loadSensorSleep();
    if (operationMode == MODE_HYBRID) {
        for (int i = 0; i < RELAY_COUNT; i++) {
            relayStates[i] = (hybridManualStates & (1u << i)) != 0;
            digitalWrite(relayPins[i], relayStates[i] ? HIGH : LOW);
        }
    }
}

void persistenceFlushSettings(void) {
    /* Two spans around the paired-sensor table. Erased bytes read as blank to
     * this and earlier firmware, so a rollback stays safe. */
    for (int i = EEPROM_MODE_ADDR; i < EEPROM_NODES_SCHEMA_ADDR; i++) {
        EEPROM.write(i, 0xFF);
    }
    for (int i = EEPROM_SCHEDULE_ADDR; i < EEPROM_SIZE; i++) {
        EEPROM.write(i, 0xFF);
    }
    commitEeprom();
    s_repairs |= STORAGE_RESET_CRASH_LOOP;
}

void eepromFlushAll(void) {
    for (int i = 0; i < EEPROM_SIZE; i++) {
        EEPROM.write(i, 0xFF);
    }
    commitEeprom();
}
