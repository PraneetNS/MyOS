#ifndef BCACHE_H
#define BCACHE_H

#include <stdint.h>
#include "config.h"

#define BCACHE_BLOCK_SIZE       512U
#define BCACHE_DEFAULT_KB       ((uint32_t)CONFIG_BCACHE_DEFAULT_KB)
#define BCACHE_MIN_KB           ((uint32_t)CONFIG_BCACHE_MIN_KB)
#define BCACHE_MAX_KB           ((uint32_t)CONFIG_BCACHE_MAX_KB)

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

/* Part of a file. Large pieces go around the cache unless `keep` is set, see bcache_keep_limit(). */
int bcache_read_file(uint32_t lba, uint32_t count, uint8_t* out, int keep);
uint32_t bcache_keep_limit(void);   /* bytes */
int bcache_read_word(uint32_t lba, uint32_t offset, uint32_t* word);

#if CONFIG_BCACHE_GROW_SHARE
uint32_t bcache_reclaim(uint32_t want);     /* give up to this many frames back */
uint32_t bcache_reclaimable(void);          /* frames that it could give back */
#else
static inline uint32_t bcache_reclaim(uint32_t want) { (void)want; return 0; }
static inline uint32_t bcache_reclaimable(void) { return 0; }
#endif

#endif
