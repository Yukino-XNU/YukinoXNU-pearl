#pragma once

/* Setup runs with IRQs masked in PE_init_cpu. The optional selftest runs
 * in the bootstrap thread with the scheduler and timer interrupts enabled. */
void yukino_gic_init(void);
void yukino_gic_selftest(void);
void yukino_send_self_ipi(void);

void yukino_send_ipi(unsigned long long affinity);
/* Mask one exclusively owned SPI for a polling driver. Return0 only after
 * distributor RWP and enable readback confirm masking. No routing changes. */
int yukino_gic_mask_spi(unsigned);
/* Quarantine an actually delivered, unregistered SPI. PPIs/SGIs are refused. */
int yukino_gic_mask_unhandled_spi(unsigned);
