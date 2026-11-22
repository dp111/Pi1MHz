#pragma once
/* Host-test stub: interrupt masking is a no-op on the host (the test runs
   the producer's IRQ render itself, synchronously, from its poll loop). */
static inline unsigned int _disable_irq_cspr(void) { return 0; }
static inline void _set_interrupts(unsigned int cpsr) { (void)cpsr; }
