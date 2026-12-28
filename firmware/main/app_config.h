#pragma once

#define FW_VERSION "1.2.0"

#define PIN_SEL_A     6
#define PIN_SEL_B     7
#define PIN_LED1      5
#define PIN_LED2      4
#define PIN_LED3      0
#define PIN_LED4      1
#define PIN_BTN_NEXT  3

#define DEFAULT_WIFI_SSID      ""
#define DEFAULT_WIFI_PASS      ""
#define DEFAULT_HOSTNAME       "sim-switcher"
#define DEFAULT_API_TOKEN      "change-me-please"

#define DEFAULT_CONFIRM_TIMEOUT_S   180
#define MIN_CONFIRM_TIMEOUT_S       5
#define MAX_CONFIRM_TIMEOUT_S       3600
#define SWITCH_SETTLE_MS            200
#define BTN_LONG_PRESS_MS           2000
#define ABNORMAL_BOOT_CLEAR_S       300
#define ABNORMAL_BOOT_LIMIT         3
#define HTTP_SERVER_PORT            80
#define DEFAULT_LED_BRIGHTNESS      12
