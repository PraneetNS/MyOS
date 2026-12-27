#include "driver.h"

extern const driver_init_t __drivers_early_start[], __drivers_early_end[];
extern const driver_init_t __drivers_late_start[], __drivers_late_end[];

void drivers_init_early(void) {
    for (const driver_init_t* d = __drivers_early_start; d < __drivers_early_end; d++) (*d)();
}

void drivers_init_late(void) {
    for (const driver_init_t* d = __drivers_late_start; d < __drivers_late_end; d++) (*d)();
}
