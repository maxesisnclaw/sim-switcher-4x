#include "http_api.h"
#include "app_config.h"
#include "switcher.h"
#include "wifi_mgr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static void delayed_reboot_cb(void *arg) {
    (void)arg;
    esp_restart();
}

static void schedule_reboot_ms(uint32_t ms) {
    esp_timer_handle_t t = NULL;
    esp_timer_create_args_t args = {
        .callback = delayed_reboot_cb,
        .name = "ota_reboot",
    };
    if (esp_timer_create(&args, &t) == ESP_OK) {
        esp_timer_start_once(t, (uint64_t)ms * 1000ULL);
    }
}

static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *obj) {
    char *text = cJSON_PrintUnformatted(obj);
    if (!text) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_ERR_NO_MEM;
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
    free(text);
    return err;
}

static esp_err_t send_error_json(httpd_req_t *req, const char *status, const char *msg) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", false);
    cJSON_AddStringToObject(obj, "error", msg);
    esp_err_t err = send_json(req, status, obj);
    cJSON_Delete(obj);
    return err;
}

static bool verify_auth(httpd_req_t *req) {
    char buf[128] = {0};

    if (httpd_req_get_hdr_value_str(req, "X-Token", buf, sizeof(buf)) == ESP_OK) {
        return switcher_check_api_token(buf);
    }

    if (httpd_req_get_hdr_value_str(req, "Authorization", buf, sizeof(buf)) == ESP_OK) {
        if (strncmp(buf, "Bearer ", 7) == 0) {
            return switcher_check_api_token(buf + 7);
        }
    }

    return false;
}

static bool require_auth(httpd_req_t *req) {
    if (!verify_auth(req)) {
        send_error_json(req, "401 Unauthorized", "unauthorized");
        return false;
    }
    return true;
}

static cJSON *read_json_body(httpd_req_t *req, char *err_buf, size_t err_len) {
    if (req->content_len <= 0) {
        return cJSON_CreateObject();
    }
    if (req->content_len > 1024) {
        snprintf(err_buf, err_len, "body too large");
        return NULL;
    }
    char *buf = malloc((size_t)req->content_len + 1);
    if (!buf) {
        snprintf(err_buf, err_len, "oom");
        return NULL;
    }
    int received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, buf + received, req->content_len - received);
        if (r <= 0) {
            free(buf);
            snprintf(err_buf, err_len, "recv failed");
            return NULL;
        }
        received += r;
    }
    buf[received] = '\0';
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root || !cJSON_IsObject(root)) {
        if (root) {
            cJSON_Delete(root);
        }
        snprintf(err_buf, err_len, "invalid json object");
        return NULL;
    }
    return root;
}

static esp_err_t handle_health(httpd_req_t *req) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", true);
    cJSON_AddStringToObject(obj, "fw_version", FW_VERSION);
    esp_err_t err = send_json(req, "200 OK", obj);
    cJSON_Delete(obj);
    return err;
}

static esp_err_t handle_status(httpd_req_t *req) {
    if (!require_auth(req)) {
        return ESP_OK;
    }
    cJSON *obj = switcher_build_status_json();
    esp_err_t err = send_json(req, "200 OK", obj);
    cJSON_Delete(obj);
    return err;
}

static esp_err_t handle_select(httpd_req_t *req) {
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char err_msg[96] = {0};
    cJSON *body = read_json_body(req, err_msg, sizeof(err_msg));
    if (!body) {
        return send_error_json(req, "400 Bad Request", err_msg);
    }

    cJSON *j_slot = cJSON_GetObjectItem(body, "slot");
    if (!cJSON_IsNumber(j_slot)) {
        cJSON_Delete(body);
        return send_error_json(req, "400 Bad Request", "missing numeric slot");
    }

    int slot = j_slot->valueint;
    int timeout_s = DEFAULT_CONFIRM_TIMEOUT_S;
    cJSON *j_timeout = cJSON_GetObjectItem(body, "confirm_timeout_s");
    if (cJSON_IsNumber(j_timeout)) {
        timeout_s = j_timeout->valueint;
    }
    bool force = false;
    cJSON *j_force = cJSON_GetObjectItem(body, "force");
    if (cJSON_IsBool(j_force)) {
        force = cJSON_IsTrue(j_force);
    }
    cJSON_Delete(body);

    esp_err_t err = switcher_select(slot, timeout_s, force, "api_select", err_msg, sizeof(err_msg));
    if (err != ESP_OK) {
        return send_error_json(req, "400 Bad Request", err_msg);
    }

    cJSON *status = switcher_build_status_json();
    esp_err_t resp_err = send_json(req, "200 OK", status);
    cJSON_Delete(status);
    return resp_err;
}

static esp_err_t handle_confirm(httpd_req_t *req) {
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char err_msg[96] = {0};
    switcher_confirm("api_confirm", err_msg, sizeof(err_msg));
    cJSON *status = switcher_build_status_json();
    esp_err_t err = send_json(req, "200 OK", status);
    cJSON_Delete(status);
    return err;
}

static esp_err_t handle_rollback(httpd_req_t *req) {
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char err_msg[96] = {0};
    switcher_rollback("rollback_api", err_msg, sizeof(err_msg));
    cJSON *status = switcher_build_status_json();
    esp_err_t err = send_json(req, "200 OK", status);
    cJSON_Delete(status);
    return err;
}

static esp_err_t handle_config(httpd_req_t *req) {
    if (!require_auth(req)) {
        return ESP_OK;
    }
    char err_msg[96] = {0};
    cJSON *body = read_json_body(req, err_msg, sizeof(err_msg));
    if (!body) {
        return send_error_json(req, "400 Bad Request", err_msg);
    }

    cJSON *j_pop = cJSON_GetObjectItem(body, "populated");
    if (j_pop) {
        if (!cJSON_IsArray(j_pop)) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "populated must be an array of 1..4");
        }
        uint8_t mask = 0;
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, j_pop) {
            if (!cJSON_IsNumber(item) || item->valueint < 1 || item->valueint > 4) {
                cJSON_Delete(body);
                return send_error_json(req, "400 Bad Request", "populated items must be 1..4");
            }
            mask |= (uint8_t)(1u << (item->valueint - 1));
        }
        if (switcher_set_populated_mask(mask, err_msg, sizeof(err_msg)) != ESP_OK) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", err_msg);
        }
    }

    cJSON *j_bri = cJSON_GetObjectItem(body, "led_brightness");
    if (j_bri) {
        if (!cJSON_IsNumber(j_bri) ||
            switcher_set_led_brightness(j_bri->valueint, err_msg, sizeof(err_msg)) != ESP_OK) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", err_msg[0] ? err_msg : "led_brightness must be 0..100");
        }
    }

    cJSON *j_token = cJSON_GetObjectItem(body, "api_token");
    if (j_token) {
        if (!cJSON_IsString(j_token) || switcher_set_api_token(j_token->valuestring) != ESP_OK) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "api_token must be 8..64 chars");
        }
    }

    bool wifi_changed = false;
    cJSON *j_ssid = cJSON_GetObjectItem(body, "wifi_ssid");
    cJSON *j_pass = cJSON_GetObjectItem(body, "wifi_pass");
    if (j_ssid || j_pass) {
        if (!cJSON_IsString(j_ssid) || !cJSON_IsString(j_pass) ||
            switcher_set_wifi_creds(j_ssid->valuestring, j_pass->valuestring) != ESP_OK) {
            cJSON_Delete(body);
            return send_error_json(req, "400 Bad Request", "wifi_ssid and wifi_pass must both be valid strings");
        }
        wifi_changed = true;
    }

    cJSON_Delete(body);

    cJSON *status = switcher_build_status_json();
    esp_err_t err = send_json(req, "200 OK", status);
    cJSON_Delete(status);

    if (wifi_changed) {
        wifi_mgr_reconnect_with_saved();
    }
    return err;
}

static esp_err_t handle_led_test(httpd_req_t *req) {
    if (!require_auth(req)) {
        return ESP_OK;
    }
    switcher_start_led_test();
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", true);
    cJSON_AddBoolToObject(obj, "led_test_started", true);
    esp_err_t err = send_json(req, "200 OK", obj);
    cJSON_Delete(obj);
    return err;
}

static esp_err_t handle_heartbeat(httpd_req_t *req) {
    if (!require_auth(req)) {
        return ESP_OK;
    }
    switcher_record_heartbeat();
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", true);
    cJSON_AddNumberToObject(obj, "last_heartbeat_ago_s", 0);
    esp_err_t err = send_json(req, "200 OK", obj);
    cJSON_Delete(obj);
    return err;
}

static esp_err_t handle_ota(httpd_req_t *req) {
    if (!require_auth(req)) {
        return ESP_OK;
    }
    if (req->content_len <= 0) {
        return send_error_json(req, "400 Bad Request", "empty firmware body");
    }

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        return send_error_json(req, "500 Internal Server Error", "no ota partition");
    }
    if ((size_t)req->content_len > update_part->size) {
        return send_error_json(req, "413 Payload Too Large", "firmware exceeds partition size");
    }

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(update_part, (size_t)req->content_len, &ota_handle);
    if (err != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    uint8_t *buf = malloc(4096);
    if (!buf) {
        esp_ota_abort(ota_handle);
        return send_error_json(req, "500 Internal Server Error", "oom");
    }

    int remaining = req->content_len;
    while (remaining > 0) {
        int to_read = remaining > 4096 ? 4096 : remaining;
        int r = httpd_req_recv(req, (char *)buf, to_read);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            free(buf);
            esp_ota_abort(ota_handle);
            return send_error_json(req, "400 Bad Request", "ota stream interrupted");
        }
        err = esp_ota_write(ota_handle, buf, (size_t)r);
        if (err != ESP_OK) {
            free(buf);
            esp_ota_abort(ota_handle);
            return send_error_json(req, "500 Internal Server Error", esp_err_to_name(err));
        }
        remaining -= r;
        vTaskDelay(1);
    }
    free(buf);

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        return send_error_json(req, "400 Bad Request", esp_err_to_name(err));
    }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        return send_error_json(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", true);
    cJSON_AddBoolToObject(obj, "rebooting", true);
    cJSON_AddStringToObject(obj, "target_partition", update_part->label);
    esp_err_t resp_err = send_json(req, "200 OK", obj);
    cJSON_Delete(obj);

    schedule_reboot_ms(500);
    return resp_err;
}

esp_err_t http_api_start(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = HTTP_SERVER_PORT;
    cfg.max_uri_handlers = 12;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        return err;
    }

    const httpd_uri_t routes[] = {
        { .uri = "/health",    .method = HTTP_GET,  .handler = handle_health },
        { .uri = "/status",    .method = HTTP_GET,  .handler = handle_status },
        { .uri = "/select",    .method = HTTP_POST, .handler = handle_select },
        { .uri = "/confirm",   .method = HTTP_POST, .handler = handle_confirm },
        { .uri = "/rollback",  .method = HTTP_POST, .handler = handle_rollback },
        { .uri = "/config",    .method = HTTP_POST, .handler = handle_config },
        { .uri = "/led-test",  .method = HTTP_POST, .handler = handle_led_test },
        { .uri = "/heartbeat", .method = HTTP_POST, .handler = handle_heartbeat },
        { .uri = "/ota",       .method = HTTP_POST, .handler = handle_ota },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &routes[i]));
    }
    return ESP_OK;
}
