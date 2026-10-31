#pragma once

/* MT6895 addresses verified from pearl's live bootloader FDT
 * (out/pearl/inputs/live.dts, captured 2026-10-27):
 *   apuart0: serial@11001000
 *   keypad:  kp@1c00e000
 *   spmi:    spmi@1c804000
 * These are SoC controller addresses, not board GPIO numbers.
 */
#define LK_MT6895_UART0_BASE 0x11001000ULL
#define LK_MT6895_KPD_BASE   0x1c00e000ULL
#define LK_MT6895_SPMI_BASE  0x1c804000ULL
