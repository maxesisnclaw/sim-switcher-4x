#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef struct {
    bool connected;
    char ip[16];
    char mac[18];
    int rssi;
} wifi_status_t;

esp_err_t wifi_mgr_init(void);
esp_err_t wifi_mgr_reconnect_with_saved(void);
void wifi_mgr_get_status(wifi_status_t *out);
