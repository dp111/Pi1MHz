#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef enum { WIFI_IP_MODE_DHCP = 0, WIFI_IP_MODE_STATIC } wifi_ip_mode_t;
typedef enum { WIFI_STATE_DISABLED = 0, WIFI_STATE_HTTP_READY = 6, WIFI_STATE_ERROR = 7 } wifi_state_t;
typedef struct {
   char ssid[33];
   wifi_ip_mode_t ip_mode;
   uint16_t http_port;
} wifi_config_t;
const wifi_config_t *wifi_get_config(void);
wifi_state_t wifi_get_state(void);
const char *wifi_last_error(void);
bool wifi_link_is_wired(void);
