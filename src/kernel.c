#include "filesystem.h"
#include "driver.h"
#include "vga.h"
#include "gdt.h"
#include "idt.h"
#include "timer.h"
#include "clock.h"
#include "keyboard.h"
#include "mouse.h"
#include "input.h"
#include "pmm.h"
#include "paging.h"
#include "kheap.h"
#include "tss.h"
#include "syscall.h"
#include "ata.h"
#include "blkdev.h"
#include "fs.h"
#include "process.h"
#include "scheduler.h"
#include "pipe.h"

#include "serial.h"
#include "multiboot2.h"
#include "bcache.h"
#include "vfs.h"
#include "fat16.h"
#include "tty.h"
#include "devfs.h"
#include "procfs.h"
#include "rtc.h"
#include "fpu.h"
#include "fb.h"
#include "tmpfs.h"
#include "socket.h"
#include "epoll.h"
#include "pty.h"
#include "io.h"
#include "signal.h"
#include "agent.h"
#include "stress.h"
#include "pci.h"
#include "random.h"
#include "netdev.h"
#include "pbuf.h"
#include "arp.h"
#include "ipv4.h"
#include "icmp.h"
#include "udp.h"
#include "tcp.h"
#include "virtio_net.h"
#include "drivers/acpi.h"

int kernel_has_serial_shell = 0;
int g_kernel_shutting_down = 0;
static char kernel_cmdline[256] = "mode=text\n";

int strcmp(const char* s1, const char* s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char*)s1 - *(const unsigned char*)s2;
}

void* __memset_chk(void* dest, int c, size_t len, size_t destlen) {
    (void)destlen;
    return memset(dest, c, len);
}

void* __memcpy_chk(void* dest, const void* src, size_t len, size_t destlen) {
    (void)destlen;
    return memcpy(dest, src, len);
}

const char* kernel_get_cmdline(void) {
    return kernel_cmdline;
}

static void save_cmdline(uint64_t mb_info_addr) {
    if (!mb_info_addr) return;
    uint8_t* ptr = (uint8_t*) P2V(mb_info_addr);
    uint32_t total_size = *(uint32_t*) ptr;
    uint8_t* end = ptr + total_size;
    uint8_t* tag_ptr = ptr + 8;

    while (tag_ptr < end) {
        struct mb2_tag* tag = (struct mb2_tag*) tag_ptr;
        if (tag->type == MB2_TAG_TYPE_END) break;

        if (tag->type == MB2_TAG_TYPE_CMDLINE) {
            struct mb2_tag_string* cmd = (struct mb2_tag_string*) tag;
            const char* s = cmd->string;
            /* If string starts with the binary path, skip to arguments */
            const char* p = s;
            if (*p == '/') { /* GRUB leaves the path out, other loaders may not */
                while (*p && *p != ' ') p++;
                while (*p == ' ') p++;
            }
            if (*p) {
                s = p;
            } else {
                /* No additional arguments given; default to mode=text */
                kernel_cmdline[0] = 'm'; kernel_cmdline[1] = 'o'; kernel_cmdline[2] = 'd'; kernel_cmdline[3] = 'e';
                kernel_cmdline[4] = '='; kernel_cmdline[5] = 't'; kernel_cmdline[6] = 'e'; kernel_cmdline[7] = 'x';
                kernel_cmdline[8] = 't'; kernel_cmdline[9] = '\n'; kernel_cmdline[10] = '\0';
                return;
            }

            int k = 0;
            while (s[k] && k < 254) {
                kernel_cmdline[k] = s[k];
                k++;
            }
            kernel_cmdline[k++] = '\n';
            kernel_cmdline[k] = '\0';
            return;
        }
        tag_ptr += (tag->size + 7) & ~7u;
    }
}

#define LINUX_REBOOT_CMD_RESTART   0x01234567
#define LINUX_REBOOT_CMD_HALT      0xcdef0123
#define LINUX_REBOOT_CMD_POWER_OFF 0x4321fedc
#define LINUX_REBOOT_CMD_RESTART2  0xa1b2c3d4

void kernel_reboot(uint32_t cmd) {
    process_t* me = scheduler_current();
    g_kernel_shutting_down = 1;

    /* Enable interrupts so timer and preemptive scheduling can tick during shutdown */
    asm volatile ("sti");

    /* 1. Send SIGTERM to all user processes */
    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (p && p != me && p->pid > 0 && p->state != PROC_UNUSED && p->state != PROC_EXITED && p->state != PROC_ZOMBIE) {
            sig_send(p, SIGTERM);
        }
    }

    /* 2. Wait up to 2 seconds (200 ticks) or until all user processes exit */
    uint32_t start_tick = timer_get_ticks();
    while (timer_get_ticks() - start_tick < 200) {
        int any_alive = 0;
        for (int i = 0; i < MAX_PROCESSES; i++) {
            process_t* p = process_table_entry(i);
            if (p && p != me && p->pid > 0 && p->state != PROC_UNUSED && p->state != PROC_EXITED && p->state != PROC_ZOMBIE) {
                any_alive = 1;
                break;
            }
        }
        if (!any_alive) break;
        scheduler_yield();
    }

    /* 3. Send SIGKILL to any remaining processes and let them unwind kernel locks */
    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t* p = process_table_entry(i);
        if (p && p != me && p->pid > 0 && p->state != PROC_UNUSED && p->state != PROC_EXITED && p->state != PROC_ZOMBIE) {
            sig_send(p, SIGKILL);
        }
    }
    uint32_t kill_tick = timer_get_ticks();
    while (timer_get_ticks() - kill_tick < 50) {
        int any_alive = 0;
        for (int i = 0; i < MAX_PROCESSES; i++) {
            process_t* p = process_table_entry(i);
            if (p && p != me && p->pid > 0 && p->state != PROC_UNUSED && p->state != PROC_EXITED && p->state != PROC_ZOMBIE) {
                any_alive = 1;
                break;
            }
        }
        if (!any_alive) break;
        scheduler_yield();
    }

    /* 4. Save CSPRNG seed and flush buffer cache twice to ensure clean quiesce */
    random_save_seed();
    filesystem_sync_all();
    bcache_sync();
    bcache_sync();

    /* 5. Perform requested power action */
    if (cmd == LINUX_REBOOT_CMD_POWER_OFF) {
        kprintf("[power] Powering off system...\n");
        console_flush_deferred(1);
        acpi_power_off();
        kprintf("[power] ACPI did not power off, trying the ports of known emulators\n");
        console_flush_deferred(1);
        outw(0x604, 0x2000);
        outw(0xB004, 0x2000);
        outw(0x4004, 0x3400);
        outw(0x600, 0x34);
        for (;;) { asm volatile ("cli; hlt"); }
    } else if (cmd == LINUX_REBOOT_CMD_RESTART || cmd == LINUX_REBOOT_CMD_RESTART2) {
        kprintf("[power] Rebooting system...\n");
        console_flush_deferred(1);
        acpi_reset();
        kprintf("[power] Resetting through the keyboard controller\n");
        /* The keyboard controller. Machines without one read 0xFF here for ever. */
        for (int i = 0; i < 100000 && (inb(0x64) & 0x02); i++) {}
        outb(0x64, 0xFE);
        struct { uint16_t limit; uint32_t base; } __attribute__((packed)) null_idt = { 0, 0 };
        asm volatile ("lidt %0; int $3" : : "m"(null_idt));
        for (;;) { asm volatile ("cli; hlt"); }
    } else {
        kprintf("[power] System halted.\n");
        for (;;) { asm volatile ("cli; hlt"); }
    }
}

static int check_boot_flag(uint64_t mb_info_addr, const char* needle) {
    if (!mb_info_addr || !needle) return 0;
    uint8_t* ptr = (uint8_t*) P2V(mb_info_addr);
    uint32_t total_size = *(uint32_t*) ptr;
    uint8_t* end = ptr + total_size;
    uint8_t* tag_ptr = ptr + 8;

    while (tag_ptr < end) {
        struct mb2_tag* tag = (struct mb2_tag*) tag_ptr;
        if (tag->type == MB2_TAG_TYPE_END) break;

        if (tag->type == MB2_TAG_TYPE_CMDLINE) {
            struct mb2_tag_string* cmd = (struct mb2_tag_string*) tag;
            const char* s = cmd->string;
            for (int i = 0; s[i]; i++) {
                int j = 0;
                while (needle[j] && s[i + j] == needle[j]) j++;
                if (!needle[j]) return 1;
            }
        }
        tag_ptr += (tag->size + 7) & ~7u;
    }
    return 0;
}

void kernel_main(uint64_t magic, uint64_t mb_info_addr) {
    (void) magic;

    serial_init();
    serial1_init();
    terminal_initialize();
    save_cmdline(mb_info_addr);
    acpi_save_boot_info(mb_info_addr);
    kprintf("MyOS kernel booted successfully.\n");

    gdt_install();
    kprintf("[ok] GDT installed\n");

    idt_install();
    kprintf("[ok] IDT installed, PIC remapped\n");

    timer_install(100);
    kprintf("[ok] PIT timer installed (100Hz)\n");

    rtc_init();
    clock_init();
    kprintf("[ok] RTC driver initialized\n");

    keyboard_install();
    kprintf("[ok] Keyboard driver installed\n");

    input_init();
    mouse_install();
    kprintf("[ok] PS/2 mouse driver installed (IRQ12)\n");

    serial_install_irq();
    kprintf("[ok] Serial COM1 IRQ installed\n");
    serial1_install_irq();
    kprintf("[ok] Serial COM2 IRQ installed\n");

    fpu_init();

    pmm_init(mb_info_addr);
    paging_init();
    kheap_init();

    fb_init(mb_info_addr);

    asm volatile ("sti");
    kprintf("[ok] Interrupts enabled\n");

    kprintf("Free physical frames: %u\n", pmm_free_frame_count());

    tss_install(6, 0);
    kprintf("[ok] TSS installed\n");
    /* TSS.rsp0 is updated per-process by the scheduler on every switch
       (see scheduler.c's enter_process()) -- no one-shot setup needed
       here anymore, unlike Stage 5/6. */

    syscall_install();
    kprintf("[ok] Syscall interface installed (int 0x80)\n");

    clock_init_interrupt();

    pci_init();
    kprintf("[ok] PCI bus initialized\n");

    int force_ata = check_boot_flag(mb_info_addr, "blk=ata");
    blkdev_init(force_ata);

    /* Optional cmdline override: bcache_kb=1024..4096 */
    {
        const char* cl = kernel_get_cmdline();
        for (int i = 0; cl[i]; i++) {
            if (cl[i] == 'b' && cl[i+1] == 'c' && cl[i+2] == 'a' && cl[i+3] == 'c' &&
                cl[i+4] == 'h' && cl[i+5] == 'e' && cl[i+6] == '_' && cl[i+7] == 'k' &&
                cl[i+8] == 'b' && cl[i+9] == '=') {
                uint32_t val = 0;
                int j = i + 10;
                while (cl[j] >= '0' && cl[j] <= '9') {
                    val = val * 10U + (uint32_t)(cl[j] - '0');
                    j++;
                }
                if (val > 0) bcache_configure_kb(val);
                break;
            }
        }
    }
    bcache_init();
    kprintf("[ok] Buffer cache initialized (%u KB)\n", bcache_size_kb());

    vfs_init();
    kprintf("[ok] VFS initialized\n");
    block_init();
    filesystem_init();
    drivers_init_early();
#if !defined(MYOS_TINY)
    int rooted = root_mount_myfs(0) == 0; /* does the command line name one? */
#else
    int rooted = 0;
#endif
    if (!rooted) {
        blkdev_late_init(); /* the root disk may belong to one of these drivers */
        if (fat16_init() == 0) {
            const char* ftype = fat16_is_fat32() ? "fat32" : "fat16";
            vfs_mount_type("/dev/root", "/", ftype, fat16_get_root());
            kprintf("[ok] Mounted %s filesystem at /\n", fat16_is_fat32() ? "FAT32" : "FAT16");
            rooted = 1;
        }
    }
#if !defined(MYOS_TINY)
    if (!rooted && root_mount_myfs(1) == 0) rooted = 1;
#endif
    if (!rooted) {
        kprintf("[err] No disk with a root file system: neither FAT nor MyFS\n");
        fs_init();
        vfs_mount_type("/dev/root", "/", "none", myfs_get_root_vnode());
    }

#ifdef MYOS_STRESS
    {
        uint64_t seed = 0x51a7e5eed1ULL;
        const char* cl = kernel_get_cmdline();
        for (int i = 0; cl[i]; i++) {
            if (cl[i] == 's' && cl[i+1] == 't' && cl[i+2] == 'r' && cl[i+3] == 'e' &&
                cl[i+4] == 's' && cl[i+5] == 's' && cl[i+6] == '_' && cl[i+7] == 's' &&
                cl[i+8] == 'e' && cl[i+9] == 'e' && cl[i+10] == 'd' && cl[i+11] == '=') {
                uint64_t v = 0;
                int j = i + 12;
                while (cl[j] >= '0' && cl[j] <= '9') {
                    v = v * 10ULL + (uint64_t)(cl[j] - '0');
                    j++;
                }
                if (v > 0) seed = v;
                break;
            }
        }
        stress_init(seed);
        stress_load_seed_file();
    }
#endif

    tty_init();
    kprintf("[ok] TTY layer initialized\n");

    devfs_init();
    vfs_mount_type("devfs", "/dev", "devfs", devfs_get_root());
    devfs_get_root()->parent = vfs_get_root();
    vnode_ref(vfs_get_root());
    kprintf("[ok] Mounted devfs at /dev\n");

    procfs_init();
    vfs_mount_type("procfs", "/proc", "procfs", procfs_get_root());
    procfs_get_root()->parent = vfs_get_root();
    vnode_ref(vfs_get_root());
    kprintf("[ok] Mounted procfs at /proc\n");

    tmpfs_init();
    tmpfs_mount("/dev/shm");
    tmpfs_mount("/run");

    pipe_init();
    kprintf("[ok] Pipe (IPC) initialized\n");

    socket_init();
    kprintf("[ok] Socket (IPC) initialized\n");

    epoll_subsystem_init();
    kprintf("[ok] Epoll/eventfd/timerfd/signalfd/flock initialized\n");

    pty_init();
    kprintf("[ok] PTY layer initialized\n");

    agent_init();
    kprintf("[ok] Agent subsystem initialized\n");

    pbuf_pool_init();
    netdev_init();
    arp_init();
    ipv4_init();
    icmp_init();
    udp_init();
    tcp_init();
    virtio_net_init();
    kprintf("[ok] Network stack initialized\n");
    drivers_init_late();

    random_init();
    kprintf("[ok] CSPRNG initialized\n");

    int use_kshell = check_boot_flag(mb_info_addr, "kshell");
    if (check_boot_flag(mb_info_addr, "serial_shell=1")) {
        kernel_has_serial_shell = 1;
        kprintf("[ok] serial_shell=1 enabled\n");
    }

    process_init_table(use_kshell);
    if (use_kshell) {
        kprintf("[ok] Process table initialized (kshell = process 0)\n");
    } else {
        kprintf("[ok] Process table initialized (idle = process 0)\n");
        process_t* init_p = process_spawn_by_name("/sbin/init", 0);
        if (!init_p) init_p = process_spawn_by_name("init.elf", 0);
        if (!init_p) init_p = process_spawn_by_name("sh.elf", 0);
        if (init_p) {
            kprintf("[ok] Spawned init (PID %d)\n", init_p->pid);
        } else {
            kprintf("[err] Failed to spawn init\n");
        }

        if (kernel_has_serial_shell) {
            vnode_t* ser_vn = NULL;
            if (vfs_resolve_path("/dev/serial0", "/", &ser_vn) == 0 && ser_vn) {
                open_file_t* ser_of = open_file_alloc(OPEN_FILE_CONSOLE, ser_vn, O_RDWR);
                vnode_unref(ser_vn);
                if (ser_of) {
                    process_t* ser_sh = process_spawn_by_name("sh.elf", 0);
                    if (ser_sh) {
                        for (int fd = 0; fd < 3; fd++) {
                            if (ser_sh->fds[fd]) vfs_close(ser_sh->fds[fd]);
                            ser_sh->fds[fd] = ser_of;
                            open_file_ref(ser_of);
                        }
                        vfs_close(ser_of);
                        kprintf("[ok] Spawned serial shell on /dev/serial0 (PID %d)\n", ser_sh->pid);
                    }
                }
            }
        }
    }

    kprintf("BOOT OK\n");

    scheduler_start(); /* never returns -- enters ring 3 sh.elf (or kshell if flag set) */

    for (;;) { asm volatile ("hlt"); }
}
