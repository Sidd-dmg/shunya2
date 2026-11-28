#ifndef GATEWAY_OTA_SERVICE_H
#define GATEWAY_OTA_SERVICE_H

void otaTask(void *pvParameters);
void requestOtaUpdate(void);
void requestOtaCheck(void);

#endif
