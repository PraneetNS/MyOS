#ifndef BLKDEV_H
#define BLKDEV_H

#include <stdint.h>
#include <stddef.h>
#include "config.h"

#define BLKDEV_SECTOR_SIZE 512U
#define BLKDEV_MAX_SECTORS (CONFIG_DISK_REQUEST_KB * 2U) /* max single request */

typedef struct blkdev_ops {
    const char* name;
    uint64_t capacity_sectors;
    uint32_t max_sectors;
    int read_only;
    int (*read)(uint64_t lba, uint32_t count, void* buf);
    int (*write)(uint64_t lba, uint32_t count, const void* buf);
    int (*flush)(void);
} blkdev_ops_t;

void blkdev_init(int force_ata);
/* Without a virtio or ATA disk: use a disk of the block layer. Called after its drivers have started. */
void blkdev_late_init(void);
int blkdev_read(uint64_t lba, uint32_t count, void* buf);
int blkdev_write(uint64_t lba, uint32_t count, const void* buf);
int blkdev_flush(void);

const char* blkdev_name(void);
uint64_t blkdev_capacity_sectors(void);
uint32_t blkdev_max_sectors(void);
int blkdev_is_read_only(void);
int blkdev_is_virtio(void);
int blkdev_is_dma(void); /* large requests are cheap */

/* Diagnostics & test hooks (used by A.3 benchmarks and malformed-request fuzz) */
int blkdev_run_malformed_fuzz(void);
int blkdev_bench_seq_mb(uint32_t megabytes, int use_ata, uint64_t* out_read_ms, uint64_t* out_write_ms);

#endif
