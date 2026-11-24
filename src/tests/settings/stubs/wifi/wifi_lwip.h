#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct { uint32_t addr; } ip4_addr_t;
struct netif { ip4_addr_t ip_addr; };
#define netif_ip4_addr(n) (&(n)->ip_addr)
#define ip4_addr_get_u32(a) ((a)->addr)
typedef struct {
   bool address_ready;
   struct netif netif;
} wifi_lwip_context_t;
const wifi_lwip_context_t *wifi_lwip_get_context(void);
