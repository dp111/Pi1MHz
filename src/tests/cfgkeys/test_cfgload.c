/* config_load falls back to "<file>.bak" when the file itself is missing:
   the safe write renames the old file to .bak before it renames the new one
   in, so a power cut between the two leaves only the .bak (review
   2026-11-24).  The card here holds only that .bak. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "config.h"

uint32_t filesystemReadFile(const char *f, uint8_t **a, unsigned int m)
{
   static const char bak[] = "wifi_ssid=Saved\nwatchdog=7\n";
   (void)m;
   if (strcmp(f, "/Pi1MHz/Pi1MHz.cfg.bak") != 0)
      return 0;
   *a = malloc(sizeof bak);
   memcpy(*a, bak, sizeof bak);
   return (uint32_t)(sizeof bak - 1u);
}

int main(void)
{
   int keys = -1;
   config_load("/Pi1MHz/Pi1MHz.cfg");
   const char *ssid = config_get("wifi_ssid");
   bool ok = ssid != NULL && strcmp(ssid, "Saved") == 0 && config_file_found(&keys) && keys == 2;
   puts(ok ? "  ok: a missing Pi1MHz.cfg falls back to Pi1MHz.cfg.bak"
           : "  FAIL: a missing Pi1MHz.cfg does not fall back to Pi1MHz.cfg.bak");
   return ok ? 0 : 1;
}
