/* Pi1MHz.h for the settings helper's host test: the JIM buffer, the FRED
   result write, the poll table and the emulator table, as stubs.c fakes them. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*func_ptr)(void);
typedef struct {
   uint8_t *JIM_ram;
   uint32_t JIM_ram_size;
} Pi1MHz_t;
extern Pi1MHz_t *Pi1MHz;

#define DISC_RAM_SIZE 0x1000000u
#define DISC_RAM_BASE 0u

extern uint32_t Pi1MHz_now_us;
void Pi1MHz_MemoryWrite(uint32_t addr, uint8_t data);
void Pi1MHz_Register_Poll(func_ptr function_ptr, const char *name);
bool Pi1MHz_EmulatorEnabled(const char *name, uint8_t *address);
