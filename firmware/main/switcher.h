#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"

typedef enum {
    SW_STATE_CONFIRMED = 0,
    SW_STATE_PENDING_CONFIRM = 1,
} sw_state_t;

esp_err_t switcher_init(void);
void switcher_tick(void);

esp_err_t switcher_select(int slot, int confirm_timeout_s, bool force, const char *reason, char *err_buf, size_t err_len);
esp_err_t switcher_confirm(const char *reason, char *err_buf, size_t err_len);
esp_err_t switcher_rollback(const char *reason, char *err_buf, size_t err_len);

esp_err_t switcher_set_populated_mask(uint8_t mask, char *err_buf, size_t err_len);
esp_err_t switcher_set_led_brightness(int pct, char *err_buf, size_t err_len);
esp_err_t switcher_set_wifi_creds(const char *ssid, const char *pass);
esp_err_t switcher_set_api_token(const char *token);

void switcher_get_wifi_creds(char *ssid, size_t ssid_len, char *pass, size_t pass_len);
bool switcher_check_api_token(const char *candidate);

void switcher_start_led_test(void);
void switcher_record_heartbeat(void);

cJSON *switcher_build_status_json(void);
