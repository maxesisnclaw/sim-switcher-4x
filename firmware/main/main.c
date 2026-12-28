#include "app_config.h"
#include "http_api.h"
#include "serial_cli.h"
#include "switcher.h"
#include "wifi_mgr.h"

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static void init_nvs(void) {
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

static void mark_ota_valid_if_pending(void) {
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running && esp_ota_get_state_partition(running, &state) == ESP_OK) {
        if (state == ESP_OTA_IMG_PENDING_VERIFY) {
            esp_ota_mark_app_valid_cancel_rollback();
        }
    }
}

void app_main(void) {
    esp_log_level_set("*", ESP_LOG_ERROR);

    init_nvs();
    ESP_ERROR_CHECK(switcher_init());
    ESP_ERROR_CHECK(serial_cli_start());
    ESP_ERROR_CHECK(wifi_mgr_init());
    ESP_ERROR_CHECK(http_api_start());

    mark_ota_valid_if_pending();

    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    while (1) {
        switcher_tick();
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
