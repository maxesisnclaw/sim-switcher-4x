#include "serial_cli.h"
#include "app_config.h"
#include "switcher.h"
#include "wifi_mgr.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "driver/usb_serial_jtag.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static void write_line(const char *s) {
    size_t len = strlen(s);
    usb_serial_jtag_write_bytes(s, len, pdMS_TO_TICKS(100));
    usb_serial_jtag_write_bytes("\r\n", 2, pdMS_TO_TICKS(100));
}

static void write_json_obj(cJSON *obj) {
    char *text = cJSON_PrintUnformatted(obj);
    if (text) {
        write_line(text);
        free(text);
    }
}

static void write_err(const char *msg) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "ok", false);
    cJSON_AddStringToObject(obj, "error", msg);
    write_json_obj(obj);
    cJSON_Delete(obj);
}

static void write_status(void) {
    cJSON *obj = switcher_build_status_json();
    if (obj) {
        write_json_obj(obj);
        cJSON_Delete(obj);
    }
}

static bool parse_populated_arg(const char *arg, uint8_t *out_mask) {
    uint8_t mask = 0;
    const char *p = arg;
    while (*p) {
        if (*p >= '1' && *p <= '4') {
            mask |= (uint8_t)(1u << (*p - '1'));
            p++;
            if (*p == ',') {
                p++;
            } else if (*p != '\0') {
                return false;
            }
        } else {
            return false;
        }
    }
    if (mask == 0) {
        return false;
    }
    *out_mask = mask;
    return true;
}

static void dispatch_line(char *line) {
    char *argv[5] = {0};
    int argc = 0;
    char *p = line;
    while (*p && argc < 5) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        argv[argc++] = p;
        while (*p && !isspace((unsigned char)*p)) {
            p++;
        }
        if (*p) {
            *p++ = '\0';
        }
    }

    if (argc == 0) {
        return;
    }

    char err_msg[96] = {0};

    if (strcmp(argv[0], "status") == 0) {
        write_status();
        return;
    }

    if (strcmp(argv[0], "select") == 0) {
        if (argc < 2) {
            write_err("usage: select <1-4> [timeout_s] [force]");
            return;
        }
        int slot = atoi(argv[1]);
        int timeout_s = (argc >= 3) ? atoi(argv[2]) : DEFAULT_CONFIRM_TIMEOUT_S;
        bool force = (argc >= 4 && strcmp(argv[3], "force") == 0);
        if (switcher_select(slot, timeout_s, force, "serial_select", err_msg, sizeof(err_msg)) != ESP_OK) {
            write_err(err_msg);
            return;
        }
        write_status();
        return;
    }

    if (strcmp(argv[0], "confirm") == 0) {
        switcher_confirm("serial_confirm", err_msg, sizeof(err_msg));
        write_status();
        return;
    }

    if (strcmp(argv[0], "rollback") == 0) {
        switcher_rollback("rollback_serial", err_msg, sizeof(err_msg));
        write_status();
        return;
    }

    if (strcmp(argv[0], "populated") == 0) {
        if (argc < 2) {
            write_err("usage: populated <1,2,...>");
            return;
        }
        uint8_t mask = 0;
        if (!parse_populated_arg(argv[1], &mask)) {
            write_err("invalid populated list, expected e.g. 1,2 or 1,2,3,4");
            return;
        }
        if (switcher_set_populated_mask(mask, err_msg, sizeof(err_msg)) != ESP_OK) {
            write_err(err_msg);
            return;
        }
        write_status();
        return;
    }

    if (strcmp(argv[0], "wifi") == 0) {
        if (argc < 3) {
            write_err("usage: wifi <ssid> <password>");
            return;
        }
        if (switcher_set_wifi_creds(argv[1], argv[2]) != ESP_OK) {
            write_err("invalid ssid or password length");
            return;
        }
        wifi_mgr_reconnect_with_saved();
        write_status();
        return;
    }

    if (strcmp(argv[0], "token") == 0) {
        if (argc < 2) {
            write_err("usage: token <new_token_min8>");
            return;
        }
        if (switcher_set_api_token(argv[1]) != ESP_OK) {
            write_err("token must be 8..64 chars");
            return;
        }
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddBoolToObject(obj, "ok", true);
        cJSON_AddBoolToObject(obj, "token_updated", true);
        write_json_obj(obj);
        cJSON_Delete(obj);
        return;
    }

    if (strcmp(argv[0], "brightness") == 0) {
        if (argc < 2) {
            write_err("usage: brightness <0-100>");
            return;
        }
        int pct = atoi(argv[1]);
        if (switcher_set_led_brightness(pct, err_msg, sizeof(err_msg)) != ESP_OK) {
            write_err(err_msg);
            return;
        }
        write_status();
        return;
    }

    if (strcmp(argv[0], "ledtest") == 0) {
        switcher_start_led_test();
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddBoolToObject(obj, "ok", true);
        cJSON_AddBoolToObject(obj, "led_test_started", true);
        write_json_obj(obj);
        cJSON_Delete(obj);
        return;
    }

    if (strcmp(argv[0], "heartbeat") == 0) {
        switcher_record_heartbeat();
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddBoolToObject(obj, "ok", true);
        cJSON_AddNumberToObject(obj, "last_heartbeat_ago_s", 0);
        write_json_obj(obj);
        cJSON_Delete(obj);
        return;
    }

    if (strcmp(argv[0], "reboot") == 0) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddBoolToObject(obj, "ok", true);
        cJSON_AddBoolToObject(obj, "rebooting", true);
        write_json_obj(obj);
        cJSON_Delete(obj);
        vTaskDelay(pdMS_TO_TICKS(150));
        esp_restart();
        return;
    }

    if (strcmp(argv[0], "help") == 0) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddBoolToObject(obj, "ok", true);
        cJSON_AddStringToObject(obj, "commands",
            "status | select <1-4> [timeout_s] [force] | confirm | rollback | populated <1,2,...> | brightness <0-100> | wifi <ssid> <pass> | token <tok> | ledtest | heartbeat | reboot | help");
        write_json_obj(obj);
        cJSON_Delete(obj);
        return;
    }

    write_err("unknown command (try: help)");
}

static void cli_task(void *arg) {
    (void)arg;
    char line[256];
    size_t pos = 0;
    uint8_t rx[64];

    while (1) {
        int n = usb_serial_jtag_read_bytes(rx, sizeof(rx), pdMS_TO_TICKS(100));
        for (int i = 0; i < n; ++i) {
            char c = (char)rx[i];
            if (c == '\r' || c == '\n') {
                if (pos > 0) {
                    line[pos] = '\0';
                    dispatch_line(line);
                    pos = 0;
                }
            } else if (c == '\b' || c == 0x7f) {
                if (pos > 0) {
                    pos--;
                }
            } else if (pos + 1 < sizeof(line) && (unsigned char)c >= 0x20) {
                line[pos++] = c;
            }
        }
    }
}

esp_err_t serial_cli_start(void) {
    usb_serial_jtag_driver_config_t cfg = {
        .rx_buffer_size = 1024,
        .tx_buffer_size = 1024,
    };
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK) {
        return err;
    }
    BaseType_t ok = xTaskCreate(cli_task, "serial_cli", 4096, NULL, 5, NULL);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
