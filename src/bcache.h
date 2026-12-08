#ifndef BCACHE_H
#define BCACHE_H

#include <stdint.h>

#define BCACHE_BLOCK_SIZE       512U
#define BCACHE_DEFAULT_KB       2048U   /* 2 MB default (4096 blocks) */
#define BCACHE_MIN_KB           1024U   /* 1 MB min */
#define BCACHE_MAX_KB           4096U   /* 4 MB max */

void bcache_configure_kb(uint32_t kb);
void bcache_init(void);

/* Reads/writes a single 512-byte block at `lba`. Returns 0 on success, -1 on error. */
int bcache_read(uint32_t lba, uint8_t* out);
int bcache_write(uint32_t lba, const uint8_t* in);

/* Multi-sector reads/writes (coalesces DMA transfers + sequential read-ahead). */
int bcache_read_sectors(uint32_t lba, uint32_t count, uint8_t* out);
int bcache_write_sectors(uint32_t lba, uint32_t count, const uint8_t* in);

/* Flushes all dirty cached blocks to disk in coalesced multi-sector writes + device flush. */
int bcache_sync(void);

void bcache_get_stats(uint64_t* hits, uint64_t* misses);
void bcache_get_ext_stats(uint64_t* evictions, uint64_t* bypass_sectors);
void bcache_reset_stats(void);
uint32_t bcache_size_kb(void);

#endif
