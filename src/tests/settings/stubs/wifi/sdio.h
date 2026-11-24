#pragma once
#include <stdbool.h>
#include <stdint.h>
bool sdio_runtime_link_is_up(void);
void sdio_runtime_request_rssi(void);
bool sdio_runtime_get_rssi(int32_t *out);
