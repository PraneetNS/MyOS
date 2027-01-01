#include "blkdev.h"
#include "virtio_blk.h"
#include "fat16.h"
#include "ata.h"
#include "io.h"
#include "block.h"
#include "kheap.h"
#include "kmutex.h"
#include "scheduler.h"
#include "timer.h"
#include "serial.h"
#include "errno.h"
#include "trace.h"
#include <string.h>

/* Default ATA PIO fallback capacity (28-bit LBA max or 512MB = 1,048,576 sectors) */
#define ATA_FALLBACK_CAPACITY_SECTORS (1048576ULL)

static blkdev_ops_t s_active_ops;
static blkdev_ops_t s_ata_ops;
static kmutex_t s_ata_lock;
static int s_is_virtio = 0;
static int s_is_dma = 0;

static int ata_blk_read(uint64_t lba, uint32_t count, void* buf) {
    if (!buf || count == 0 || count > BLKDEV_MAX_SECTORS) return -EINVAL;
    if (lba >= ATA_FALLBACK_CAPACITY_SECTORS || count > ATA_FALLBACK_CAPACITY_SECTORS - lba) return -EINVAL;
    int sched_up = scheduler_is_started();
    if (sched_up) kmutex_lock(&s_ata_lock);
    uint8_t* dst = (uint8_t*) buf;
    int rc = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (ata_read_sector((uint32_t)(lba + i), dst + i * BLKDEV_SECTOR_SIZE) != 0) {
            rc = -EIO;
            break;
        }
    }
    if (sched_up) kmutex_unlock(&s_ata_lock);
    return rc;
}

static int ata_blk_write(uint64_t lba, uint32_t count, const void* buf) {
    if (!buf || count == 0 || count > BLKDEV_MAX_SECTORS) return -EINVAL;
    if (lba >= ATA_FALLBACK_CAPACITY_SECTORS || count > ATA_FALLBACK_CAPACITY_SECTORS - lba) return -EINVAL;
    int sched_up = scheduler_is_started();
    if (sched_up) kmutex_lock(&s_ata_lock);
    const uint8_t* src = (const uint8_t*) buf;
    int rc = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (ata_write_sector((uint32_t)(lba + i), src + i * BLKDEV_SECTOR_SIZE) != 0) {
            rc = -EIO;
            break;
        }
    }
    if (sched_up) kmutex_unlock(&s_ata_lock);
    return rc;
}

static int ata_blk_flush(void) {
    int sched_up = scheduler_is_started();
    if (sched_up) kmutex_lock(&s_ata_lock);
    int rc = ata_flush() == 0 ? 0 : -EIO;
    if (sched_up) kmutex_unlock(&s_ata_lock);
    return rc;
}

/* Is there a disk behind the legacy ports? An absent drive has a status of 0, absent ports read 0xFF. */
static int ata_present(void) {
    outb(0x1F6, 0xE0);
    uint8_t status = 0;
    for (int i = 0; i < 5; i++) status = inb(0x1F7); /* valid 400 ns after the selection */
    if (status == 0 || status == 0xFF) return 0;
    uint8_t* sector = kmalloc(BLKDEV_SECTOR_SIZE);
    int ok = sector && ata_read_sector(0, sector) == 0;
    kfree(sector);
    return ok;
}

static int root_read(uint64_t lba, uint32_t count, void* buf) {
    return block_root_io(lba, count, buf, 0);
}

static int root_write(uint64_t lba, uint32_t count, const void* buf) {
    return block_root_io(lba, count, 0, buf);
}

static int root_flush(void) {
    return block_flush(block_find(s_active_ops.name));
}

/* 0: no FAT file system, 1: some FAT file system, 2: one with the label of a MyOS disk */
static int fat_kind(block_device_t* dev, uint8_t* s) {
    if (block_read(dev, 0, s, 512) != 0 || s[510] != 0x55 || s[511] != 0xAA) return 0;
    if (s[11] != 0 || s[12] != 2 || s[13] == 0 || (s[14] | s[15]) == 0 || s[16] == 0) return 0;
    const uint8_t* label = (s[22] | s[23]) ? s + 43 : s + 71; /* FAT16, FAT32 */
    return memcmp(label, "MYOS       ", 11) == 0 ? 2 : 1;
}

/* The value of root= on the command line, without /dev/ */
static int root_option(char* out, size_t cap) {
    extern const char* kernel_get_cmdline(void);
    const char* c = kernel_get_cmdline();
    for (int i = 0; c[i]; i++) {
        if ((i > 0 && c[i - 1] != ' ') || strncmp(c + i, "root=", 5) != 0) continue;
        const char* v = c + i + 5;
        if (strncmp(v, "/dev/", 5) == 0) v += 5;
        size_t n = 0;
        while (v[n] > ' ' && n + 1 < cap) { out[n] = v[n]; n++; }
        out[n] = '\0';
        return n > 0;
    }
    return 0;
}

void blkdev_late_init(void) {
    if (s_active_ops.read) return;
    char wanted[16];
    block_device_t* root = 0;
    uint8_t* sector = kmalloc(BLKDEV_SECTOR_SIZE);
    if (sector && root_option(wanted, sizeof(wanted))) {
        root = block_find(wanted);
        if (!root) kprintf("[blkdev] root=%s: no such disk\n", wanted);
    } else if (sector) {
        /*
         * A disk with the MyOS label wins. Any other FAT file system is accepted only if it fills
         * a whole disk: a FAT partition is probably the boot partition of another system.
         */
        int best = 0;
        block_device_t* d;
        for (int i = 0; (d = block_at(i)) != 0; i++) {
            if ((d->parent ? d->parent : d)->max_sectors == 0) continue;
            int kind = fat_kind(d, sector);
            if (kind > best && (kind == 2 || !d->parent)) {
                best = kind;
                root = d;
            }
        }
    }
    kfree(sector);
    if (root) {
        int read_only = root->read_only, rc = block_use_as_root(root);
        if (rc == 0) {
            s_active_ops.name = root->name;
            s_active_ops.capacity_sectors = root->sectors;
            s_active_ops.max_sectors = BLKDEV_MAX_SECTORS;
            s_active_ops.read_only = read_only;
            s_active_ops.read = root_read;
            s_active_ops.write = root_write;
            s_active_ops.flush = root_flush;
            s_is_dma = 1;
            kprintf("[blkdev] Root disk: %s (%lu MB)\n", root->name, (unsigned long)(root->sectors / 2048));
            return;
        }
        kprintf("[blkdev] %s cannot be the root disk (%d)\n", root->name, rc);
    }
    s_active_ops = s_ata_ops;
    kprintf("[blkdev] No root disk found\n");
}

void blkdev_init(int force_ata) {
    kmutex_init(&s_ata_lock, "ata_pio");
    s_ata_ops.name = "ata-pio";
    s_ata_ops.capacity_sectors = ATA_FALLBACK_CAPACITY_SECTORS;
    s_ata_ops.max_sectors = BLKDEV_MAX_SECTORS;
    s_ata_ops.read_only = 0;
    s_ata_ops.read = ata_blk_read;
    s_ata_ops.write = ata_blk_write;
    s_ata_ops.flush = ata_blk_flush;

    if (!force_ata) {
        blkdev_ops_t vops;
        memset(&vops, 0, sizeof(vops));
        if (virtio_blk_init(&vops) == 0) {
            s_active_ops = vops;
            s_is_virtio = s_is_dma = 1;
            kprintf("[blkdev] Active block driver: %s (%lu MB, max %u KB/req, IRQ-driven DMA)\n",
                    s_active_ops.name,
                    (unsigned long)((s_active_ops.capacity_sectors * 512ULL) / (1024ULL * 1024ULL)),
                    (s_active_ops.max_sectors * 512U) / 1024U);
            return;
        }
    }

    if (!force_ata && !ata_present()) {
        kprintf("[blkdev] No virtio or ATA disk, waiting for other drivers\n");
        return;
    }
    s_active_ops = s_ata_ops;
    s_is_virtio = 0;
    kprintf("[blkdev] Active block driver: %s (fallback)\n", s_active_ops.name);
}

int blkdev_read(uint64_t lba, uint32_t count, void* buf) {
    if (!s_active_ops.read) return -ENODEV;
    if (!buf || count == 0 || count > s_active_ops.max_sectors) return -EINVAL;
    if (lba >= s_active_ops.capacity_sectors) return -EINVAL;
    if ((uint64_t)count > s_active_ops.capacity_sectors - lba) return -EINVAL;
    TRACE(TR_BLOCK, EV_BLOCK, lba, count);
    int rc = s_active_ops.read(lba, count, buf);
    TRACE(TR_BLOCK, EV_BLOCK_END, lba, rc);
    return rc;
}

int blkdev_write(uint64_t lba, uint32_t count, const void* buf) {
    if (!s_active_ops.write) return -ENODEV;
    if (!buf || count == 0 || count > s_active_ops.max_sectors) return -EINVAL;
    if (s_active_ops.read_only) return -EROFS;
    if (lba >= s_active_ops.capacity_sectors) return -EINVAL;
    if ((uint64_t)count > s_active_ops.capacity_sectors - lba) return -EINVAL;
    TRACE(TR_BLOCK, EV_BLOCK, lba, count | 1ULL << 32);
    int rc = s_active_ops.write(lba, count, buf);
    TRACE(TR_BLOCK, EV_BLOCK_END, lba, rc);
    return rc;
}

int blkdev_flush(void) {
    if (!s_active_ops.flush) return 0;
    TRACE(TR_BLOCK, EV_BLOCK, 0, 1ULL << 33);
    int rc = s_active_ops.flush();
    TRACE(TR_BLOCK, EV_BLOCK_END, 0, rc);
    return rc;
}

const char* blkdev_name(void) { return s_active_ops.name ? s_active_ops.name : "none"; }
uint64_t blkdev_capacity_sectors(void) { return s_active_ops.capacity_sectors; }
uint32_t blkdev_max_sectors(void) { return s_active_ops.max_sectors; }
int blkdev_is_read_only(void) { return s_active_ops.read_only || !s_active_ops.write; }
int blkdev_is_virtio(void) { return s_is_virtio; }
int blkdev_is_dma(void) { return s_is_dma; }

int blkdev_run_malformed_fuzz(void) {
    uint8_t* tmp = (uint8_t*) kmalloc(4096);
    if (!tmp) return -ENOMEM;
    uint64_t cap = s_active_ops.capacity_sectors;
    uint32_t maxs = s_active_ops.max_sectors;
    int fails = 0;

    /* 1. Zero count */
    if (blkdev_read(0, 0, tmp) != -EINVAL) fails++;
    if (blkdev_write(0, 0, tmp) != -EINVAL) fails++;
    /* 2. NULL buffer */
    if (blkdev_read(0, 1, NULL) != -EINVAL) fails++;
    if (blkdev_write(0, 1, NULL) != -EINVAL) fails++;
    /* 3. Exceeds max_sectors (>128KB) */
    if (blkdev_read(0, maxs + 1, tmp) != -EINVAL) fails++;
    if (blkdev_write(0, maxs + 1, tmp) != -EINVAL) fails++;
    if (blkdev_read(0, 0xFFFFFFFFU, tmp) != -EINVAL) fails++;
    /* 4. LBA at or beyond capacity */
    if (blkdev_read(cap, 1, tmp) != -EINVAL) fails++;
    if (blkdev_write(cap, 1, tmp) != -EINVAL) fails++;
    if (blkdev_read(cap + 1000, 1, tmp) != -EINVAL) fails++;
    /* 5. Span crossing capacity boundary */
    if (cap > 0 && blkdev_read(cap - 1, 2, tmp) != -EINVAL) fails++;
    if (cap > 0 && blkdev_write(cap - 1, 2, tmp) != -EINVAL) fails++;
    /* 6. 64-bit overflow wraparound */
    if (blkdev_read(0xFFFFFFFFFFFFFFFFULL, 1, tmp) != -EINVAL) fails++;
    if (blkdev_read(0xFFFFFFFFFFFFFFF0ULL, 32, tmp) != -EINVAL) fails++;
    if (blkdev_write(0xFFFFFFFFFFFFFFFFULL, 1, tmp) != -EINVAL) fails++;
    /* 7. Valid 1-sector read at LBA 0 still works after fuzzing */
    if (blkdev_read(0, 1, tmp) != 0) fails++;

    kfree(tmp);
    serial_printf("[blkdev_fuzz] driver=%s cap=%lu max_sec=%u cases=16 failures=%d\n",
                  blkdev_name(), (unsigned long)cap, maxs, fails);
    return (fails == 0) ? 0 : -EIO;
}

int blkdev_bench_seq_mb(uint32_t megabytes, int use_ata, uint64_t* out_read_ms, uint64_t* out_write_ms) {
    if (megabytes == 0 || megabytes > 120) return -EINVAL;
    uint64_t fat_secs = (uint64_t)fat16_total_sectors();
    const uint64_t base_lba = (fat_secs > 262144ULL) ? fat_secs : 262144ULL; /* Beyond FAT16 volume */
    uint64_t total_sectors = (uint64_t)megabytes * 2048ULL;
    blkdev_ops_t* ops = use_ata ? &s_ata_ops : &s_active_ops;
    if (ops->capacity_sectors < base_lba + total_sectors) {
        return -ENOSPC;
    }

    uint32_t chunk_sec = use_ata ? 16U : ops->max_sectors; /* 128KB chunks for virtio-blk */
    uint32_t chunk_bytes = chunk_sec * BLKDEV_SECTOR_SIZE;
    uint8_t* buf = (uint8_t*) kmalloc(chunk_bytes);
    if (!buf) return -ENOMEM;

    /* Fill recognizable pattern */
    for (uint32_t i = 0; i < chunk_bytes; i += 4) {
        buf[i + 0] = (uint8_t)(i & 0xFF);
        buf[i + 1] = (uint8_t)((i >> 8) & 0xFF);
        buf[i + 2] = 0xA5;
        buf[i + 3] = 0x5A;
    }

    /* Sequential write benchmark */
    uint32_t t0 = timer_get_ticks();
    uint64_t done = 0;
    while (done < total_sectors) {
        uint32_t n = (uint32_t)((total_sectors - done < chunk_sec) ? (total_sectors - done) : chunk_sec);
        /* Stamp sector number into first 8 bytes for integrity check */
        *(uint64_t*)buf = base_lba + done;
        if (ops->write(base_lba + done, n, buf) != 0) {
            kfree(buf);
            return -EIO;
        }
        done += n;
    }
    if (ops->flush) ops->flush();
    uint32_t t1 = timer_get_ticks();
    uint64_t write_ms = (uint64_t)(t1 - t0) * 10ULL;
    if (write_ms == 0) write_ms = 1;

    /* Sequential read + pattern verification benchmark */
    memset(buf, 0, chunk_bytes);
    uint32_t t2 = timer_get_ticks();
    done = 0;
    int verify_errs = 0;
    while (done < total_sectors) {
        uint32_t n = (uint32_t)((total_sectors - done < chunk_sec) ? (total_sectors - done) : chunk_sec);
        if (ops->read(base_lba + done, n, buf) != 0) {
            kfree(buf);
            return -EIO;
        }
        if (*(uint64_t*)buf != base_lba + done || buf[chunk_bytes - 2] != 0xA5 || buf[chunk_bytes - 1] != 0x5A) {
            verify_errs++;
        }
        done += n;
    }
    uint32_t t3 = timer_get_ticks();
    uint64_t read_ms = (uint64_t)(t3 - t2) * 10ULL;
    if (read_ms == 0) read_ms = 1;

    kfree(buf);
    if (out_read_ms) *out_read_ms = read_ms;
    if (out_write_ms) *out_write_ms = write_ms;

    uint64_t r_mbps_x10 = ((uint64_t)megabytes * 10000ULL) / read_ms;
    uint64_t w_mbps_x10 = ((uint64_t)megabytes * 10000ULL) / write_ms;
    uint64_t v_reqs = 0, v_irqs = 0, v_srd = 0, v_swr = 0;
    virtio_blk_get_stats(&v_reqs, &v_irqs, &v_srd, &v_swr);

    serial_printf("[blkdev_bench] driver=%s size=%uMB write_ms=%lu (%lu.%lu MB/s) read_ms=%lu (%lu.%lu MB/s) verify_errs=%d virtio_reqs=%lu virtio_irqs=%lu\n",
                  ops->name, megabytes,
                  (unsigned long)write_ms, (unsigned long)(w_mbps_x10 / 10), (unsigned long)(w_mbps_x10 % 10),
                  (unsigned long)read_ms, (unsigned long)(r_mbps_x10 / 10), (unsigned long)(r_mbps_x10 % 10),
                  verify_errs, (unsigned long)v_reqs, (unsigned long)v_irqs);
    return (verify_errs == 0) ? 0 : -EIO;
}
