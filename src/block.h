#ifndef BLOCK_H
#define BLOCK_H

/*
 * Block devices beyond the boot disk.
 *
 * Drivers call block_register(). Partitions (MBR and GPT) are found and
 * registered automatically. Each device appears as /dev/<name> and in
 * /proc/partitions, and file systems read and write it through the cached byte
 * interface below. The boot disk keeps its own path (blkdev.h, bcache.h); it is
 * listed here read-only, because raw writes would bypass its write-back cache.
 * If the boot disk belongs to a driver of this layer, blkdev.c uses it through
 * block_root_io().
 */

#include <stdint.h>
#include "kmutex.h"

#define BLOCK_SECTOR 512U
#define BLOCK_PAGE   4096U

struct block_cache;

typedef struct block_device {
    char name[16];          /* "nvme0n1", "sda", "loop0" */
    uint64_t sectors;       /* capacity in 512-byte sectors */
    int read_only;
    /*
     * Optional: the driver also takes requests of any start and up to this many sectors
     * (at most 256), in a physically contiguous buffer that starts at a page. 0 means
     * no. Only such disks can hold the root file system.
     */
    uint32_t max_sectors;
    void* priv;             /* for the driver */
    volatile int gone;      /* set by the driver when the hardware was unplugged: all I/O returns -EIO */
    /*
     * Transfer count (1..8) sectors at lba. buf is always one page-aligned 4 KB
     * page in the direct map, so V2P(buf) is valid for DMA. Calls for one device
     * are serialized and may sleep. Return 0 or a negative errno.
     */
    int (*read)(struct block_device* dev, uint64_t lba, uint32_t count, void* buf);
    int (*write)(struct block_device* dev, uint64_t lba, uint32_t count, const void* buf);
    int (*flush)(struct block_device* dev);     /* optional */
    /* Optional: the contents of these sectors are not needed any more. Whole blocks of 4 KB. */
    int (*discard)(struct block_device* dev, uint64_t lba, uint32_t count);
    void (*release)(struct block_device* dev);  /* optional, called by block_unregister */

    /* Managed by block.c */
    struct block_device* parent; /* whole disk of a partition */
    uint64_t start;              /* first sector within the parent */
    int users;                   /* mounts and open claims */
    kmutex_t lock;
    struct block_cache* cache;
    uint8_t* bulk;               /* buffer for large requests, made when first needed */
    uint32_t bulk_frames;
    struct block_device* next;
} block_device_t;

/* dev must stay allocated until block_unregister. Returns 0 or a negative errno. */
int block_register(block_device_t* dev);
/* -EBUSY while the device or one of its partitions is in use */
int block_unregister(block_device_t* dev);
block_device_t* block_find(const char* name);       /* name without /dev/ */
block_device_t* block_at(int index);
/* The two above do not claim: a disk that can be unplugged may vanish right after them. */
block_device_t* block_get(const char* name);        /* find and claim in one step */
/* Name and size of the device at this position, or -ENODEV. Safe while devices come and go. */
int block_info(int index, char name[16], uint64_t* sectors);
int block_claim(block_device_t* dev);               /* for the time of a mount */
void block_release(block_device_t* dev);

/* Byte access through a small write-through cache. Kernel buffers only. Returns 0 or -errno. */
int block_read(block_device_t* dev, uint64_t offset, void* buf, uint32_t len);
int block_write(block_device_t* dev, uint64_t offset, const void* buf, uint32_t len);
int block_flush(block_device_t* dev);
int block_can_discard(const block_device_t* dev);
int block_discard(block_device_t* dev, uint64_t offset, uint64_t len); /* whole pages; afterwards they read as anything */
int block_flush_all(void);

/*
 * The root file system lives on this disk or partition: claim it and make it read-only
 * for everybody else. Other partitions of the disk stay writable.
 */
int block_use_as_root(block_device_t* dev);
/*
 * Uncached transfer for the root file system, which has its own cache. One of rbuf and
 * wbuf is NULL; the other can have any alignment. Cached pages of written sectors are
 * dropped, so that /dev/<disk> shows what is on the disk.
 */
int block_root_io(uint64_t lba, uint32_t count, void* rbuf, const void* wbuf);

/*
 * The disk of blkdev.h is read-only here, because its FAT driver writes past this layer. If it has a MyFS root
 * instead, this layer writes to it, and blkdev.h nobody any more.
 */
void block_take_boot_disk(const block_device_t* root);

/* Register the boot disk; called once at start */
void block_init(void);

/* Make a block device from a regular file. The vnode is referenced until it is unregistered. */
struct vnode;
int loop_attach(struct vnode* file, int read_only, block_device_t** out);

#endif
