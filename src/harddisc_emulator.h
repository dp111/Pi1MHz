#include <stdbool.h>
#include <stdint.h>

void harddisc_emulator_init( uint8_t instance , uint8_t address);
/* Fast SCSI teardown, driven by the nRST edge interrupt - see the .c */
void hd_emulator_bus_reset(void);
uint8_t harddisc_emulator_get_address(void);
uint8_t harddisc_emulator_get_instance(void);

/* Service the audio between sectors of a long transfer (see .c) */
void hd_audio_service(void);

/* Transfer diagnostics for /status */
void hd_juke_service(void);
void hd_card_service(void);
/* Ask for the restart *FX147,203,3 makes (eject, then reboot), from the main
   loop: helper 1's R.  The SCSI poll does it, between commands.  False if the
   hard disc emulator is not running, so nothing would. */
bool hd_card_restart_request(void);
void hd_juke_request(uint8_t dir);
uint32_t hd_diag_flags(void);
extern uint32_t hd_ev_writes, hd_ev_reads, hd_ev_sel;
extern uint32_t hd_ack_timeouts;     /* host never ACKed: transfer abandoned */
extern uint32_t hd_service_max_us;   /* longest audio_pump() inside a transfer */
extern uint32_t hd_ack_wait_max_us;  /* longest single wait for the host ACK */
