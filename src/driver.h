#ifndef DRIVER_H
#define DRIVER_H

/*
 * Drivers register themselves: put a .c file into src/drivers/ or src/fs/ and add
 * one line. No list elsewhere needs to change.
 *
 *   static int ahci_init(void) { ... return 0; }   // nonzero: hardware not present
 *   DRIVER_INIT_EARLY(ahci_init);                  // disks: before the root file system is mounted
 *   DRIVER_INIT(e1000_init);                       // everything else: after the network stack is up
 *   FILESYSTEM(ext2_filesystem);                   // a filesystem_t, see filesystem.h
 *
 * Interrupts and the timer run during both phases, but there is no process yet:
 * scheduler_is_started() is 0, so wait by polling with a timeout, not by sleeping.
 */

typedef int (*driver_init_t)(void);

#define DRIVER_INIT_EARLY(fn) \
    static const driver_init_t driver_early_##fn __attribute__((used, section(".drivers.early"))) = fn
#define DRIVER_INIT(fn) \
    static const driver_init_t driver_late_##fn __attribute__((used, section(".drivers.late"))) = fn
#define FILESYSTEM(fs) \
    static filesystem_t* const filesystem_entry_##fs __attribute__((used, section(".filesystems"))) = &fs

void drivers_init_early(void);
void drivers_init_late(void);

#endif
