#include "ota_service.h"
#include "app_state.h"
#include "rtos.h"
#include "config.h"
#include "relay_control.h"
#include "mqtt_service.h"
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_ota_ops.h>
#include <ArduinoJson.h>
#include <Arduino.h>

static WiFiClientSecure secureClient;

void requestOtaUpdate(void) {
    if (otaTriggerSemaphore) {
        xSemaphoreGive(otaTriggerSemaphore);
    }
}

void requestOtaCheck(void) {
    if (otaCheckSemaphore) {
        xSemaphoreGive(otaCheckSemaphore);
    }
}

static bool checkNewVersion(String &newVersion) {
    HTTPClient http;
    secureClient.setInsecure();
    http.begin(secureClient, VERSION_URL);
    http.setTimeout(10000);
    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
        newVersion = http.getString();
        newVersion.trim();
        http.end();
        return newVersion != CURRENT_VERSION && newVersion.length() > 0;
    }
    http.end();
    return false;
}

static void checkForOTAUpdate(void) {
    if (WiFi.status() != WL_CONNECTED) {
        return;
    }
    String newVersion;
    if (checkNewVersion(newVersion)) {
        ota_available = 1;
        JsonDocument doc;
        doc["ota_available"] = true;
        doc["current_version"] = CURRENT_VERSION;
        doc["new_version"] = newVersion;
        char buffer[256];
        serializeJson(doc, buffer);
        mqttEnqueuePublish((deviceMAC + "/ota/status").c_str(), buffer, true);
    } else {
        ota_available = 0;
    }
}

static void downloadAndInstall(void) {
    if (WiFi.status() != WL_CONNECTED) {
        return;
    }
    HTTPClient http;
    secureClient.setInsecure();
    http.begin(secureClient, OTA_URL);
    http.setTimeout(30000);
    int httpCode = http.GET();
    if (httpCode != HTTP_CODE_OK) {
        http.end();
        return;
    }
    int contentLength = http.getSize();
    if (contentLength <= 0) {
        http.end();
        return;
    }
    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        http.end();
        Serial.println("No OTA partition found!");
        return;
    }
    esp_ota_handle_t ota_handle;
    if (esp_ota_begin(update_partition, contentLength, &ota_handle) != ESP_OK) {
        http.end();
        return;
    }
    WiFiClient *stream = http.getStreamPtr();
    size_t written = 0;
    uint8_t buff[512] = {0};
    unsigned long lastDataMs = millis();
    while (http.connected() && written < (size_t)contentLength &&
           millis() - lastDataMs < OTA_STALL_TIMEOUT_MS) {
        size_t available = stream->available();
        if (available) {
            size_t toRead = available < sizeof(buff) ? available : sizeof(buff);
            int bytesRead = stream->readBytes(buff, toRead);
            if (esp_ota_write(ota_handle, buff, bytesRead) != ESP_OK) {
                esp_ota_abort(ota_handle);
                http.end();
                return;
            }
            written += bytesRead;
            lastDataMs = millis();
        }
        vTaskDelay(1);
    }
    http.end();
    if (written != (size_t)contentLength) {
        esp_ota_abort(ota_handle);
        return;
    }
    if (esp_ota_end(ota_handle) != ESP_OK) {
        return;
    }
    if (esp_ota_set_boot_partition(update_partition) != ESP_OK) {
        return;
    }
    mqttEnqueuePublish((deviceMAC + "/ota/status").c_str(),
                       "{\"ota_status\":\"success\"}", true);
    vTaskDelay(pdMS_TO_TICKS(1500));
    ESP.restart();
}

static void performOTAUpdate(void) {
    if (WiFi.status() != WL_CONNECTED) {
        return;
    }
    otaInProgress = true;
    vTaskDelay(pdMS_TO_TICKS(100)); /* let a mode pass already running finish */
    requestAllRelays(false, 0);
    downloadAndInstall(); /* restarts the chip on success */
    otaInProgress = false;
}

/* The Arduino core marks a new image valid before setup() runs, which leaves the
 * bootloader's rollback with nothing to do. Returning true here defers that
 * decision to verifyRunningImage(). The symbol must keep C linkage. */
extern "C" bool verifyRollbackLater() { return true; }

/* A new image is kept only once it reaches the broker, which is the path the
 * next update would arrive by. Any reset before then boots the previous image. */
static void verifyRunningImage(void) {
    static bool decided = false;
    if (decided) {
        return;
    }
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        decided = true;
        return;
    }
    if (millis() >= OTA_VERIFY_MIN_UPTIME_MS && mqttIsConnected()) {
        decided = true;
        esp_ota_mark_app_valid_cancel_rollback();
        Serial.println("OTA image verified");
        mqttEnqueuePublish((deviceMAC + "/ota/status").c_str(),
                           "{\"ota_status\":\"verified\"}", true);
    } else if (millis() >= OTA_VERIFY_TIMEOUT_MS) {
        decided = true;
        Serial.println("OTA image never reached the broker; rolling back");
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
}

void otaTask(void *pvParameters) {
    (void)pvParameters;
    vTaskDelay(pdMS_TO_TICKS(5000));
    if (WiFi.status() == WL_CONNECTED) {
        checkForOTAUpdate();
    }
    unsigned long lastOTACheck = millis();
    for (;;) {
        verifyRunningImage();
        if (xSemaphoreTake(otaTriggerSemaphore, pdMS_TO_TICKS(200)) == pdTRUE) {
            performOTAUpdate();
        }
        if (xSemaphoreTake(otaCheckSemaphore, 0) == pdTRUE) {
            checkForOTAUpdate();
            lastOTACheck = millis();
        }
        if (millis() - lastOTACheck >= OTA_CHECK_INTERVAL_MS) {
            if (WiFi.status() == WL_CONNECTED) {
                checkForOTAUpdate();
            }
            lastOTACheck = millis();
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
