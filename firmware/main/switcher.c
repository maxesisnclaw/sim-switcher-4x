#include "switcher.h"
#include "app_config.h"
#include "wifi_mgr.h"

#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#define NVS_NAMESPACE "switcher"

static const gpio_num_t k_led_pins[4] = {
    PIN_LED1, PIN_LED2, PIN_LED3, PIN_LED4,
};

static const ledc_channel_t k_led_channels[4] = {
    LEDC_CHANNEL_0, LEDC_CHANNEL_1, LEDC_CHANNEL_2, LEDC_CHANNEL_3,
};

typedef struct {
    int current_slot;
    int confirmed_slot;
    int fallback_slot;
    sw_state_t state;
    int64_t rollback_deadline_us;
    uint8_t populated_mask;
    uint8_t led_brightness;
    uint32_t boot_id;
    uint32_t abnormal_reboots;
    bool abnormal_cleared;
    int64_t last_heartbeat_us;
    char last_switch_reason[40];
    char wifi_ssid[33];
    char wifi_pass[65];
    char api_token[65];

    bool btn_prev_pressed;
    int64_t btn_press_start_us;
    bool btn_long_fired;

    bool led_test_active;
    int64_t led_test_start_us;
    int64_t short_blink_until_us;
} sw_ctx_t;

static sw_ctx_t s_ctx;
static SemaphoreHandle_t s_lock;

static bool is_valid_slot(int slot) {
    return slot >= 1 && slot <= 4;
}

static bool is_slot_populated(uint8_t mask, int slot) {
    return is_valid_slot(slot) && ((mask & (1u << (slot - 1))) != 0);
}

static const char *reset_reason_str(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON:   return "poweron";
        case ESP_RST_EXT:       return "ext";
        case ESP_RST_SW:        return "sw";
        case ESP_RST_PANIC:     return "panic";
        case ESP_RST_INT_WDT:   return "int_wdt";
        case ESP_RST_TASK_WDT:  return "task_wdt";
        case ESP_RST_WDT:       return "wdt";
        case ESP_RST_DEEPSLEEP: return "deepsleep";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_SDIO:      return "sdio";
        case ESP_RST_USB:       return "usb";
        case ESP_RST_JTAG:      return "jtag";
        case ESP_RST_EFUSE:     return "efuse";
        case ESP_RST_PWR_GLITCH:return "pwr_glitch";
        default:                return "unknown";
    }
}

static bool is_abnormal_reset(esp_reset_reason_t r) {
    return r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT ||
           r == ESP_RST_WDT || r == ESP_RST_BROWNOUT || r == ESP_RST_PWR_GLITCH;
}

static void apply_slot_gpio(int slot) {
    int idx = is_valid_slot(slot) ? (slot - 1) : 0;
    int sel_a = (idx >> 1) & 1;
    int sel_b = idx & 1;
    gpio_set_level(PIN_SEL_A, sel_a);
    gpio_set_level(PIN_SEL_B, sel_b);
}

static uint32_t brightness_to_duty(uint8_t pct) {
    if (pct == 0) {
        return 0;
    }
    if (pct >= 100) {
        return 1023;
    }
    // Gamma ~2.0 curve gives fine low-end dimming for high-efficiency 0603 white LEDs.
    uint32_t d = 1 + ((uint32_t)pct * (uint32_t)pct * 1022u) / 10000u;
    return d > 1023 ? 1023 : d;
}

static void write_leds_mask(uint8_t mask) {
    uint32_t on_duty = brightness_to_duty(s_ctx.led_brightness);
    for (int i = 0; i < 4; ++i) {
        uint32_t duty = (mask & (1u << i)) ? on_duty : 0;
        ledc_set_duty(LEDC_LOW_SPEED_MODE, k_led_channels[i], duty);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, k_led_channels[i]);
    }
}

static void refresh_leds_locked(int64_t now_us) {
    if (s_ctx.led_test_active) {
        int64_t elapsed_ms = (now_us - s_ctx.led_test_start_us) / 1000;
        if (elapsed_ms < 350) {
            write_leds_mask(0x01);
            return;
        }
        if (elapsed_ms < 700) {
            write_leds_mask(0x02);
            return;
        }
        if (elapsed_ms < 1050) {
            write_leds_mask(0x04);
            return;
        }
        if (elapsed_ms < 1400) {
            write_leds_mask(0x08);
            return;
        }
        if (elapsed_ms < 1750) {
            write_leds_mask(0x0F);
            return;
        }
        s_ctx.led_test_active = false;
    }

    uint8_t active_bit = (uint8_t)(1u << (s_ctx.current_slot - 1));

    if (now_us < s_ctx.short_blink_until_us) {
        int phase = (int)(((s_ctx.short_blink_until_us - now_us) / 120000) & 1);
        write_leds_mask(phase ? active_bit : 0);
        return;
    }

    if (s_ctx.state == SW_STATE_PENDING_CONFIRM) {
        int on = (int)(((now_us / 250000) & 1) == 0);
        write_leds_mask(on ? active_bit : 0);
        return;
    }

    write_leds_mask(active_bit);
}

static void nvs_save_u8(const char *key, uint8_t val) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, key, val);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void nvs_save_u32(const char *key, uint32_t val) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u32(h, key, val);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void nvs_save_str(const char *key, const char *val) {
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, key, val);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void nvs_load_str(nvs_handle_t h, const char *key, char *dst, size_t dst_len, const char *fallback) {
    size_t len = dst_len;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK || dst[0] == '\0') {
        snprintf(dst, dst_len, "%s", fallback);
    }
}

static void do_rollback_locked(const char *reason) {
    int target = is_valid_slot(s_ctx.fallback_slot) ? s_ctx.fallback_slot : 1;
    s_ctx.current_slot = target;
    s_ctx.state = SW_STATE_CONFIRMED;
    s_ctx.rollback_deadline_us = 0;
    snprintf(s_ctx.last_switch_reason, sizeof(s_ctx.last_switch_reason), "%s", reason);
    apply_slot_gpio(target);
    refresh_leds_locked(esp_timer_get_time());
}

esp_err_t switcher_init(void) {
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.confirmed_slot = 1;
    s_ctx.populated_mask = 0x0F;
    s_ctx.led_brightness = DEFAULT_LED_BRIGHTNESS;
    s_ctx.last_heartbeat_us = -1;
    snprintf(s_ctx.wifi_ssid, sizeof(s_ctx.wifi_ssid), "%s", DEFAULT_WIFI_SSID);
    snprintf(s_ctx.wifi_pass, sizeof(s_ctx.wifi_pass), "%s", DEFAULT_WIFI_PASS);
    snprintf(s_ctx.api_token, sizeof(s_ctx.api_token), "%s", DEFAULT_API_TOKEN);

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        uint8_t slot_u8 = 1;
        if (nvs_get_u8(h, "confirmed_slot", &slot_u8) == ESP_OK && is_valid_slot(slot_u8)) {
            s_ctx.confirmed_slot = slot_u8;
        }
        uint8_t mask_u8 = 0x0F;
        if (nvs_get_u8(h, "populated", &mask_u8) == ESP_OK && (mask_u8 & 0x0F) != 0) {
            s_ctx.populated_mask = mask_u8 & 0x0F;
        }
        uint8_t bri_u8 = DEFAULT_LED_BRIGHTNESS;
        if (nvs_get_u8(h, "led_bri", &bri_u8) == ESP_OK && bri_u8 <= 100) {
            s_ctx.led_brightness = bri_u8;
        }
        uint32_t boot_id = 0;
        nvs_get_u32(h, "boot_id", &boot_id);
        s_ctx.boot_id = boot_id + 1;
        nvs_set_u32(h, "boot_id", s_ctx.boot_id);

        uint32_t abnormal = 0;
        nvs_get_u32(h, "abn_boots", &abnormal);
        if (is_abnormal_reset(esp_reset_reason())) {
            abnormal++;
            nvs_set_u32(h, "abn_boots", abnormal);
        }
        s_ctx.abnormal_reboots = abnormal;

        nvs_load_str(h, "wifi_ssid", s_ctx.wifi_ssid, sizeof(s_ctx.wifi_ssid), DEFAULT_WIFI_SSID);
        nvs_load_str(h, "wifi_pass", s_ctx.wifi_pass, sizeof(s_ctx.wifi_pass), DEFAULT_WIFI_PASS);
        nvs_load_str(h, "api_token", s_ctx.api_token, sizeof(s_ctx.api_token), DEFAULT_API_TOKEN);

        nvs_commit(h);
        nvs_close(h);
    }

    if (s_ctx.abnormal_reboots >= ABNORMAL_BOOT_LIMIT) {
        s_ctx.confirmed_slot = 1;
        nvs_save_u8("confirmed_slot", 1);
        snprintf(s_ctx.last_switch_reason, sizeof(s_ctx.last_switch_reason), "bootloop_fallback");
    } else {
        snprintf(s_ctx.last_switch_reason, sizeof(s_ctx.last_switch_reason), "boot_restore");
    }

    s_ctx.current_slot = s_ctx.confirmed_slot;
    s_ctx.fallback_slot = s_ctx.confirmed_slot;
    s_ctx.state = SW_STATE_CONFIRMED;

    // INPUT_OUTPUT allows gpio_get_level() to read back actual driven pin state.
    gpio_config_t sel_cfg = {
        .pin_bit_mask = (1ULL << PIN_SEL_A) | (1ULL << PIN_SEL_B),
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    apply_slot_gpio(s_ctx.current_slot);
    ESP_ERROR_CHECK(gpio_config(&sel_cfg));
    apply_slot_gpio(s_ctx.current_slot);

    ledc_timer_config_t ledc_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));

    for (int i = 0; i < 4; ++i) {
        ledc_channel_config_t ch = {
            .gpio_num = k_led_pins[i],
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel = k_led_channels[i],
            .intr_type = LEDC_INTR_DISABLE,
            .timer_sel = LEDC_TIMER_0,
            .duty = 0,
            .hpoint = 0,
        };
        ESP_ERROR_CHECK(ledc_channel_config(&ch));
    }

    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << PIN_BTN_NEXT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&btn_cfg));

    refresh_leds_locked(esp_timer_get_time());
    return ESP_OK;
}

static int find_next_populated_slot(uint8_t mask, int current) {
    for (int step = 1; step <= 4; ++step) {
        int candidate = ((current - 1 + step) % 4) + 1;
        if (is_slot_populated(mask, candidate)) {
            return candidate;
        }
    }
    return current;
}

void switcher_tick(void) {
    int64_t now_us = esp_timer_get_time();
    bool need_settle = false;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (s_ctx.state == SW_STATE_PENDING_CONFIRM &&
        s_ctx.rollback_deadline_us > 0 &&
        now_us >= s_ctx.rollback_deadline_us) {
        do_rollback_locked("rollback_timeout");
        need_settle = true;
    }

    if (!s_ctx.abnormal_cleared && s_ctx.abnormal_reboots > 0 &&
        now_us >= (int64_t)ABNORMAL_BOOT_CLEAR_S * 1000000LL) {
        s_ctx.abnormal_reboots = 0;
        s_ctx.abnormal_cleared = true;
        nvs_save_u32("abn_boots", 0);
    }

    bool pressed = (gpio_get_level(PIN_BTN_NEXT) == 0);
    if (pressed && !s_ctx.btn_prev_pressed) {
        s_ctx.btn_press_start_us = now_us;
        s_ctx.btn_long_fired = false;
    } else if (pressed && s_ctx.btn_prev_pressed && !s_ctx.btn_long_fired) {
        int64_t held_ms = (now_us - s_ctx.btn_press_start_us) / 1000;
        if (held_ms >= BTN_LONG_PRESS_MS) {
            s_ctx.btn_long_fired = true;
            int next = find_next_populated_slot(s_ctx.populated_mask, s_ctx.current_slot);
            s_ctx.current_slot = next;
            s_ctx.confirmed_slot = next;
            s_ctx.fallback_slot = next;
            s_ctx.state = SW_STATE_CONFIRMED;
            s_ctx.rollback_deadline_us = 0;
            snprintf(s_ctx.last_switch_reason, sizeof(s_ctx.last_switch_reason), "button");
            apply_slot_gpio(next);
            nvs_save_u8("confirmed_slot", (uint8_t)next);
            need_settle = true;
        }
    } else if (!pressed && s_ctx.btn_prev_pressed) {
        int64_t held_ms = (now_us - s_ctx.btn_press_start_us) / 1000;
        if (!s_ctx.btn_long_fired && held_ms >= 50) {
            s_ctx.short_blink_until_us = now_us + 720000;
        }
    }
    s_ctx.btn_prev_pressed = pressed;

    refresh_leds_locked(now_us);
    xSemaphoreGive(s_lock);

    if (need_settle) {
        vTaskDelay(pdMS_TO_TICKS(SWITCH_SETTLE_MS));
    }
}

esp_err_t switcher_select(int slot, int confirm_timeout_s, bool force, const char *reason, char *err_buf, size_t err_len) {
    if (!is_valid_slot(slot)) {
        snprintf(err_buf, err_len, "slot must be 1..4");
        return ESP_ERR_INVALID_ARG;
    }
    if (confirm_timeout_s < 0 || (confirm_timeout_s > 0 && confirm_timeout_s < MIN_CONFIRM_TIMEOUT_S) ||
        confirm_timeout_s > MAX_CONFIRM_TIMEOUT_S) {
        snprintf(err_buf, err_len, "confirm_timeout_s must be 0 or %d..%d",
                 MIN_CONFIRM_TIMEOUT_S, MAX_CONFIRM_TIMEOUT_S);
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (!force && !is_slot_populated(s_ctx.populated_mask, slot)) {
        xSemaphoreGive(s_lock);
        snprintf(err_buf, err_len, "slot %d is marked unpopulated (pass force=true to override)", slot);
        return ESP_ERR_INVALID_STATE;
    }

    bool changed = (s_ctx.current_slot != slot);
    if (s_ctx.state == SW_STATE_CONFIRMED) {
        s_ctx.fallback_slot = s_ctx.confirmed_slot;
    }
    s_ctx.current_slot = slot;
    snprintf(s_ctx.last_switch_reason, sizeof(s_ctx.last_switch_reason), "%s", reason);

    if (confirm_timeout_s == 0) {
        s_ctx.confirmed_slot = slot;
        s_ctx.fallback_slot = slot;
        s_ctx.state = SW_STATE_CONFIRMED;
        s_ctx.rollback_deadline_us = 0;
        nvs_save_u8("confirmed_slot", (uint8_t)slot);
    } else {
        s_ctx.state = SW_STATE_PENDING_CONFIRM;
        s_ctx.rollback_deadline_us = esp_timer_get_time() + (int64_t)confirm_timeout_s * 1000000LL;
    }

    apply_slot_gpio(slot);
    refresh_leds_locked(esp_timer_get_time());
    xSemaphoreGive(s_lock);

    if (changed) {
        vTaskDelay(pdMS_TO_TICKS(SWITCH_SETTLE_MS));
    }
    return ESP_OK;
}

esp_err_t switcher_confirm(const char *reason, char *err_buf, size_t err_len) {
    (void)err_buf;
    (void)err_len;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ctx.confirmed_slot = s_ctx.current_slot;
    s_ctx.fallback_slot = s_ctx.current_slot;
    s_ctx.state = SW_STATE_CONFIRMED;
    s_ctx.rollback_deadline_us = 0;
    snprintf(s_ctx.last_switch_reason, sizeof(s_ctx.last_switch_reason), "%s", reason);
    nvs_save_u8("confirmed_slot", (uint8_t)s_ctx.confirmed_slot);
    refresh_leds_locked(esp_timer_get_time());
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t switcher_rollback(const char *reason, char *err_buf, size_t err_len) {
    (void)err_buf;
    (void)err_len;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = (s_ctx.current_slot != s_ctx.fallback_slot);
    do_rollback_locked(reason);
    xSemaphoreGive(s_lock);

    if (changed) {
        vTaskDelay(pdMS_TO_TICKS(SWITCH_SETTLE_MS));
    }
    return ESP_OK;
}

esp_err_t switcher_set_populated_mask(uint8_t mask, char *err_buf, size_t err_len) {
    mask &= 0x0F;
    if (mask == 0) {
        snprintf(err_buf, err_len, "populated mask cannot be empty");
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ctx.populated_mask = mask;
    nvs_save_u8("populated", mask);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t switcher_set_led_brightness(int pct, char *err_buf, size_t err_len) {
    if (pct < 0 || pct > 100) {
        snprintf(err_buf, err_len, "led_brightness must be 0..100");
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ctx.led_brightness = (uint8_t)pct;
    nvs_save_u8("led_bri", (uint8_t)pct);
    refresh_leds_locked(esp_timer_get_time());
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t switcher_set_wifi_creds(const char *ssid, const char *pass) {
    if (!ssid || ssid[0] == '\0' || strlen(ssid) >= sizeof(s_ctx.wifi_ssid) ||
        !pass || strlen(pass) >= sizeof(s_ctx.wifi_pass)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_ctx.wifi_ssid, sizeof(s_ctx.wifi_ssid), "%s", ssid);
    snprintf(s_ctx.wifi_pass, sizeof(s_ctx.wifi_pass), "%s", pass);
    nvs_save_str("wifi_ssid", s_ctx.wifi_ssid);
    nvs_save_str("wifi_pass", s_ctx.wifi_pass);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t switcher_set_api_token(const char *token) {
    if (!token || strlen(token) < 8 || strlen(token) >= sizeof(s_ctx.api_token)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_ctx.api_token, sizeof(s_ctx.api_token), "%s", token);
    nvs_save_str("api_token", s_ctx.api_token);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

void switcher_get_wifi_creds(char *ssid, size_t ssid_len, char *pass, size_t pass_len) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(ssid, ssid_len, "%s", s_ctx.wifi_ssid);
    snprintf(pass, pass_len, "%s", s_ctx.wifi_pass);
    xSemaphoreGive(s_lock);
}

bool switcher_check_api_token(const char *candidate) {
    if (!candidate) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t expected_len = strlen(s_ctx.api_token);
    size_t got_len = strlen(candidate);
    uint8_t diff = (expected_len != got_len) ? 1 : 0;
    size_t n = expected_len < got_len ? expected_len : got_len;
    for (size_t i = 0; i < n; ++i) {
        diff |= (uint8_t)(s_ctx.api_token[i] ^ candidate[i]);
    }
    xSemaphoreGive(s_lock);
    return diff == 0 && expected_len > 0;
}

void switcher_start_led_test(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ctx.led_test_active = true;
    s_ctx.led_test_start_us = esp_timer_get_time();
    refresh_leds_locked(s_ctx.led_test_start_us);
    xSemaphoreGive(s_lock);
}

void switcher_record_heartbeat(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ctx.last_heartbeat_us = esp_timer_get_time();
    xSemaphoreGive(s_lock);
}

cJSON *switcher_build_status_json(void) {
    int64_t now_us = esp_timer_get_time();
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }

    wifi_status_t w = {0};
    wifi_mgr_get_status(&w);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int slot = s_ctx.current_slot;
    int confirmed = s_ctx.confirmed_slot;
    int fallback = s_ctx.fallback_slot;
    sw_state_t state = s_ctx.state;
    int64_t remain_s = 0;
    if (state == SW_STATE_PENDING_CONFIRM && s_ctx.rollback_deadline_us > now_us) {
        remain_s = (s_ctx.rollback_deadline_us - now_us + 999999) / 1000000;
    }
    uint8_t pop_mask = s_ctx.populated_mask;
    uint8_t led_bri = s_ctx.led_brightness;
    uint32_t boot_id = s_ctx.boot_id;
    uint32_t abn = s_ctx.abnormal_reboots;
    int64_t hb_ago = (s_ctx.last_heartbeat_us < 0) ? -1 : ((now_us - s_ctx.last_heartbeat_us) / 1000000);
    char reason[40];
    snprintf(reason, sizeof(reason), "%s", s_ctx.last_switch_reason);
    char ssid[33];
    snprintf(ssid, sizeof(ssid), "%s", s_ctx.wifi_ssid);
    xSemaphoreGive(s_lock);

    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "slot", slot);

    cJSON *gpio = cJSON_AddObjectToObject(root, "gpio");
    cJSON_AddNumberToObject(gpio, "sel_a", gpio_get_level(PIN_SEL_A));
    cJSON_AddNumberToObject(gpio, "sel_b", gpio_get_level(PIN_SEL_B));

    cJSON_AddStringToObject(root, "state", state == SW_STATE_PENDING_CONFIRM ? "pending_confirm" : "confirmed");
    cJSON_AddNumberToObject(root, "pending_rollback_in_s", (double)remain_s);
    cJSON_AddNumberToObject(root, "confirmed_slot", confirmed);
    cJSON_AddNumberToObject(root, "fallback_slot", fallback);

    cJSON *pop = cJSON_AddArrayToObject(root, "populated");
    for (int i = 1; i <= 4; ++i) {
        if (is_slot_populated(pop_mask, i)) {
            cJSON_AddItemToArray(pop, cJSON_CreateNumber(i));
        }
    }

    cJSON_AddNumberToObject(root, "led_brightness", led_bri);
    cJSON_AddStringToObject(root, "last_switch_reason", reason);
    cJSON_AddNumberToObject(root, "boot_id", (double)boot_id);
    cJSON_AddNumberToObject(root, "abnormal_reboots", (double)abn);
    cJSON_AddNumberToObject(root, "uptime_s", (double)(now_us / 1000000));
    cJSON_AddNumberToObject(root, "last_heartbeat_ago_s", (double)hb_ago);
    cJSON_AddBoolToObject(root, "wifi_connected", w.connected);
    cJSON_AddStringToObject(root, "wifi_ssid", ssid);
    cJSON_AddStringToObject(root, "ip", w.ip);
    cJSON_AddStringToObject(root, "mac", w.mac);
    cJSON_AddNumberToObject(root, "wifi_rssi", w.rssi);
    cJSON_AddStringToObject(root, "reset_reason", reset_reason_str(esp_reset_reason()));

    const esp_partition_t *running = esp_ota_get_running_partition();
    cJSON_AddStringToObject(root, "ota_partition", running ? running->label : "unknown");
    cJSON_AddStringToObject(root, "fw_version", FW_VERSION);

    return root;
}
