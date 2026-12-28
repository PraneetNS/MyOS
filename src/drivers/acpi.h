#ifndef ACPI_H
#define ACPI_H

#include <stdint.h>

/* Remembers the RSDP that the boot loader found: machines with UEFI have it only there */
void acpi_save_boot_info(uint64_t mb_info_addr);

/* Both return only when the tables have no way to do it, or when it had no effect */
void acpi_power_off(void);
void acpi_reset(void);

#endif
