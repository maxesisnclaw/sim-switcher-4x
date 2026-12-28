#include "wifi_mgr.h"
#include "app_config.h"
#include "switcher.h"

#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static SemaphoreHandle_t s_wifi_lock;
static wifi_status_t s_status;
static esp_timer_handle_t s_reconn_timer;
static uint32_t s_backoff_ms = 1000;

static void reconnect_timer_cb(void *arg) {
    (void)arg;
    esp_wifi_connect();
}

/* SSID 为空 = 未配网（首次上电）：静默等待串口 wifi 命令，不连接、不重连、不刷日志。 */
static bool wifi_ssid_configured(void) {
    char ssid[33] = {0};
    char pass[65] = {0};
    switcher_get_wifi_creds(ssid, sizeof(ssid), pass, sizeof(pass));
    return ssid[0] != '\0';
}

static void schedule_reconnect(void) {
    if (!wifi_ssid_configured()) {
        return;
    }
    uint32_t delay_ms = s_backoff_ms;
    s_backoff_ms = (s_backoff_ms < 30000) ? (s_backoff_ms * 2) : 30000;
    if (s_backoff_ms > 30000) {
        s_backoff_ms = 30000;
    }
    esp_timer_stop(s_reconn_timer);
    esp_timer_start_once(s_reconn_timer, (uint64_t)delay_ms * 1000ULL);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (wifi_ssid_configured()) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
        s_status.connected = false;
        s_status.ip[0] = '\0';
        s_status.rssi = 0;
        xSemaphoreGive(s_wifi_lock);
        schedule_reconnect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *evt = (ip_event_got_ip_t *)data;
        s_backoff_ms = 1000;
        esp_timer_stop(s_reconn_timer);
        xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
        s_status.connected = true;
        snprintf(s_status.ip, sizeof(s_status.ip), IPSTR, IP2STR(&evt->ip_info.ip));
        xSemaphoreGive(s_wifi_lock);
    }
}

static esp_err_t apply_saved_wifi_config(void) {
    wifi_config_t cfg = {0};
    char ssid[33] = {0};
    char pass[65] = {0};
    switcher_get_wifi_creds(ssid, sizeof(ssid), pass, sizeof(pass));

    strncpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid) - 1);
    strncpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password) - 1);
    cfg.sta.threshold.authmode = (pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;

    return esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

esp_err_t wifi_mgr_init(void) {
    s_wifi_lock = xSemaphoreCreateMutex();
    if (!s_wifi_lock) {
        return ESP_ERR_NO_MEM;
    }

    memset(&s_status, 0, sizeof(s_status));

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_status.mac, sizeof(s_status.mac), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    esp_timer_create_args_t targs = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconn",
    };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_reconn_timer));

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(netif, DEFAULT_HOSTNAME);

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(apply_saved_wifi_config());
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    return ESP_OK;
}

esp_err_t wifi_mgr_reconnect_with_saved(void) {
    s_backoff_ms = 1000;
    esp_timer_stop(s_reconn_timer);
    esp_wifi_disconnect();
    if (!wifi_ssid_configured()) {
        return ESP_OK;
    }
    esp_err_t err = apply_saved_wifi_config();
    if (err == ESP_OK) {
        esp_wifi_connect();
    }
    return err;
}

void wifi_mgr_get_status(wifi_status_t *out) {
    xSemaphoreTake(s_wifi_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_wifi_lock);

    if (out->connected) {
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            out->rssi = ap.rssi;
        }
    }
}
