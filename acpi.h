#ifndef MOP_ACPI_H
#define MOP_ACPI_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - ACPI / QEMU power management (Step 6.1)
 *
 *  acpi_init()  probes the ACPI RSDP in the legacy BIOS memory window
 *               (0xE0000..0xFFFFF), walks the RSDT to the FADT and latches the
 *               PM1a_CNT_BLK I/O port that backs the power button (SLP_TYP5 =
 *               soft-off).  If no usable table is found it falls back to the
 *               QEMU/Bochs reserved ACPI port 0x604, which is what seabios
 *               programmes into FADT anyway.
 *
 *  sys_shutdown() latches S5 by writing SLP_EN (and SLP_TYP5) to that port,
 *               then tries the well-known emulator poweroff ports, waits for
 *               the power state to latch, and falls back to sys_reboot().
 *
 *  sys_reboot()  pulses the 8042 reset line (port 0x64 <- 0xFE) and, if the
 *               controller ignores it, zeroes the IDT and executes int3 so the
 *               triple fault hard-resets the machine.
 * ------------------------------------------------------------------------- */

void acpi_init(void);
void sys_shutdown(void);
void sys_reboot(void);

#endif /* MOP_ACPI_H */