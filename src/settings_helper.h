/* settings_helper.h - helper 1: the Pi's status page and a Pi1MHz.cfg editor,
 * composed here and printed by the Beeb.  See docs/dev/helper1-status-config.md. */
#ifndef SETTINGS_HELPER_H
#define SETTINGS_HELPER_H

/* Claim the services commands and the poll.  From helpers_init, at every
   BBC reset, once 6502code.bin (which holds helper 1's page) is loaded. */
void settings_helper_init(void);

#endif
