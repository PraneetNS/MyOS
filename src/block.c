#include "block.h"
#include "blkdev.h"
#include "bcache.h"
#include "kheap.h"
#include "paging.h"
#include "pmm.h"
#include "vfs.h"
#include "serial.h"
#include "errno.h"
#include "trace.h"
#include <string.h>

#ifndef BLOCK_CACHE_PAGES
#define BLOCK_CACHE_PAGES CONFIG_BLOCK_CACHE_PAGES /* per device in use */
#endif

struct block_cache {
    struct {
        uint64_t page;     /* page number on the device, or ~0 */
        uint32_t used;     /* clock value of the last use */
        uint8_t* data;
    } slot[BLOCK_CACHE_PAGES];
    uint32_t clock;
};

static block_device_t* s_devices;
static kmutex_t s_list_lock;
static block_device_t s_boot;
static block_device_t* s_root;      /* see block_use_as_root */
static uint8_t* s_root_buf;         /* DMA buffer, protected by the lock of the disk */
static uint32_t s_root_buf_sectors;

static int same(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void append(char* out, size_t cap, const char* text) {
    size_t n = strlen(out);
    while (*text && n + 1 < cap) out[n++] = *text++;
    out[n] = '\0';
}

static void append_num(char* out, size_t cap, uint32_t v) {
    char t[12];
    int i = 11;
    t[i] = '\0';
    do { t[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    append(out, cap, t + i);
}

block_device_t* block_find(const char* name) {
    kmutex_lock(&s_list_lock);
    block_device_t* d = s_devices;
    while (d && !same(d->name, name)) d = d->next;
    kmutex_unlock(&s_list_lock);
    return d;
}

block_device_t* block_at(int index) {
    kmutex_lock(&s_list_lock);
    block_device_t* d = s_devices;
    while (d && index-- > 0) d = d->next;
    kmutex_unlock(&s_list_lock);
    return d;
}

block_device_t* block_get(const char* name) {
    kmutex_lock(&s_list_lock);
    block_device_t* d = s_devices;
    while (d && !same(d->name, name)) d = d->next;
    if (d) {
        d->users++;
        if (d->parent) d->parent->users++;
    }
    kmutex_unlock(&s_list_lock);
    return d;
}

int block_info(int index, char name[16], uint64_t* sectors) {
    kmutex_lock(&s_list_lock);
    block_device_t* d = s_devices;
    while (d && index-- > 0) d = d->next;
    if (d) {
        memcpy(name, d->name, sizeof(d->name));
        *sectors = d->sectors;
    }
    kmutex_unlock(&s_list_lock);
    return d ? 0 : -ENODEV;
}

int block_claim(block_device_t* dev) {
    if (!dev) return -ENODEV;
    kmutex_lock(&s_list_lock);
    dev->users++;
    if (dev->parent) dev->parent->users++;
    kmutex_unlock(&s_list_lock);
    return 0;
}

void block_release(block_device_t* dev) {
    if (!dev) return;
    kmutex_lock(&s_list_lock);
    dev->users--;
    if (dev->parent) dev->parent->users--;
    kmutex_unlock(&s_list_lock);
}

/* One request to a driver, with its trace points. The boot disk has its own in blkdev.c. */
static int request(block_device_t* d, uint64_t lba, uint32_t count, void* rbuf, const void* wbuf) {
    if (d == &s_boot) return wbuf ? d->write(d, lba, count, wbuf) : d->read(d, lba, count, rbuf);
    TRACE(TR_BLOCK, EV_BLOCK, lba, count | (uint64_t)(wbuf != 0) << 32);
    int rc = wbuf ? d->write(d, lba, count, wbuf) : d->read(d, lba, count, rbuf);
    TRACE(TR_BLOCK, EV_BLOCK_END, lba, rc);
    return rc;
}

/* ---- cache --------------------------------------------------------------- */

/* Sectors in this page; the last page of a device can be short */
static uint32_t page_sectors(const block_device_t* d, uint64_t page) {
    uint64_t left = d->sectors - page * 8;
    return left < 8 ? (uint32_t)left : 8;
}

/* Find or load a page. The device lock is held. */
static int get_page(block_device_t* d, uint64_t page, int load, uint8_t** out) {
    if (!d->cache) {
        d->cache = kmalloc(sizeof(struct block_cache));
        if (!d->cache) return -ENOMEM;
        memset(d->cache, 0, sizeof(struct block_cache));
        for (int i = 0; i < BLOCK_CACHE_PAGES; i++) d->cache->slot[i].page = ~0ULL;
    }
    struct block_cache* c = d->cache;
    int pick = 0;
    for (int i = 0; i < BLOCK_CACHE_PAGES; i++) {
        if (c->slot[i].page == page) {
            c->slot[i].used = ++c->clock;
            *out = c->slot[i].data;
            return 0;
        }
        if (c->slot[i].used < c->slot[pick].used) pick = i;
    }
    if (!c->slot[pick].data) {
        uint64_t frame = pmm_alloc_frame_low(); /* below 4 GB, for controllers with 32-bit DMA */
        if (!frame) return -ENOMEM;
        c->slot[pick].data = P2V(frame);
    }
    c->slot[pick].page = ~0ULL; /* not valid until the read succeeds */
    if (load) {
        uint32_t n = page_sectors(d, page);
        if (n < 8) memset(c->slot[pick].data, 0, BLOCK_PAGE);
        int rc = request(d, page * 8, n, c->slot[pick].data, 0);
        if (rc != 0) return rc;
    }
    c->slot[pick].page = page;
    c->slot[pick].used = ++c->clock;
    *out = c->slot[pick].data;
    return 0;
}

static void drop_page(block_device_t* d, uint64_t page) {
    if (!d->cache) return;
    for (int i = 0; i < BLOCK_CACHE_PAGES; i++)
        if (d->cache->slot[i].page == page) {
            d->cache->slot[i].page = ~0ULL;
            d->cache->slot[i].used = 0;
        }
}

/* Whole pages past the cache, in requests as large as the disk takes. The device lock is held. Returns the bytes
 * that are done; 0: this way is not possible. */
static uint32_t bulk(block_device_t* d, uint64_t off, uint8_t* rbuf, const uint8_t* wbuf, uint32_t len, int* rc) {
    if (off % BLOCK_PAGE || len < 2 * BLOCK_PAGE || d->max_sectors < 16) return 0;
    if (!d->bulk) {
        const uint32_t frames = (d->max_sectors < 256 ? d->max_sectors : 256) / 8;
        uint64_t phys = pmm_alloc_contiguous_frames(frames);
        if (!phys) return 0;
        if (phys + frames * BLOCK_PAGE > 1ULL << 32) { /* not every controller reaches it */
            pmm_free_contiguous_frames(phys, frames);
            return 0;
        }
        d->bulk = P2V(phys);
        d->bulk_frames = frames;
    }
    uint32_t n = len / BLOCK_PAGE;
    if (n > d->bulk_frames) n = d->bulk_frames;
    const uint64_t page = off / BLOCK_PAGE;
    if (wbuf) {
        memcpy(d->bulk, wbuf, n * BLOCK_PAGE);
        for (uint32_t i = 0; i < n; i++) drop_page(d, page + i);
    }
    *rc = request(d, page * 8, n * 8, wbuf ? 0 : d->bulk, wbuf ? d->bulk : 0);
    if (rbuf && *rc == 0) memcpy(rbuf, d->bulk, n * BLOCK_PAGE);
    return n * BLOCK_PAGE;
}

static int transfer(block_device_t* dev, uint64_t off, uint8_t* rbuf, const uint8_t* wbuf, uint32_t len) {
    if (!dev) return -ENODEV;
    uint64_t size = dev->sectors * BLOCK_SECTOR;
    if (off > size || len > size - off) return -EINVAL;
    if (wbuf && dev->read_only) return -EROFS;
    /* Partitions share the cache of their disk, so both views agree */
    if (dev->parent) {
        off += dev->start * BLOCK_SECTOR;
        dev = dev->parent; /* may be read-only for raw access because another partition is the root */
    }
    int rc = 0;
    kmutex_lock(&dev->lock);
    kmutex_begin_long_op(&dev->lock);
    while (len > 0 && rc == 0) {
        if (dev->gone) { /* the cache must not hide it */
            rc = -EIO;
            break;
        }
        const uint32_t many = bulk(dev, off, rbuf, wbuf, len, &rc);
        if (many) {
            if (rbuf) rbuf += many;
            else wbuf += many;
            off += many;
            len -= many;
            continue;
        }
        uint64_t page = off / BLOCK_PAGE;
        uint32_t at = (uint32_t)(off % BLOCK_PAGE), n = BLOCK_PAGE - at;
        if (n > len) n = len;
        uint8_t* data;
        if (dev == &s_boot && dev->cache) drop_page(dev, page); /* the root file system writes past this cache */
        rc = get_page(dev, page, !wbuf || n < BLOCK_PAGE, &data);
        if (rc != 0) break;
        if (rbuf) {
            memcpy(rbuf, data + at, n);
            rbuf += n;
        } else {
            memcpy(data + at, wbuf, n);
            uint32_t first = at / BLOCK_SECTOR, last = (at + n - 1) / BLOCK_SECTOR;
            if (first == 0 && last == 7) {
                rc = request(dev, page * 8, 8, 0, data);
            } else {
                /* Drivers take whole pages only, so write the page's real sectors */
                rc = request(dev, page * 8, page_sectors(dev, page), 0, data);
            }
            if (rc != 0) drop_page(dev, page); /* the disk may differ from the cache now */
            wbuf += n;
        }
        off += n;
        len -= n;
    }
    kmutex_end_long_op(&dev->lock);
    kmutex_unlock(&dev->lock);
    return rc;
}

int block_read(block_device_t* dev, uint64_t offset, void* buf, uint32_t len) {
    return transfer(dev, offset, buf, 0, len);
}

int block_write(block_device_t* dev, uint64_t offset, const void* buf, uint32_t len) {
    return transfer(dev, offset, 0, buf, len);
}

int block_flush(block_device_t* dev) {
    if (!dev) return -ENODEV;
    if (dev->parent) dev = dev->parent;
    if (!dev->flush) return 0;
    kmutex_lock(&dev->lock);
    kmutex_begin_long_op(&dev->lock);
    int rc = dev->flush(dev);
    kmutex_end_long_op(&dev->lock);
    kmutex_unlock(&dev->lock);
    return rc;
}

int block_can_discard(const block_device_t* dev) {
    return (dev->parent ? dev->parent : dev)->discard != 0;
}

int block_discard(block_device_t* dev, uint64_t offset, uint64_t len) {
    const uint64_t size = dev->sectors * BLOCK_SECTOR;
    if (offset > size || len > size - offset) return -EINVAL;
    if (dev->read_only) return -EROFS;
    if (dev->parent) {
        offset += dev->start * BLOCK_SECTOR;
        dev = dev->parent;
    }
    if (!dev->discard) return -EOPNOTSUPP;
    if (offset % BLOCK_PAGE || len % BLOCK_PAGE) return -EINVAL;
    int rc = 0;
    kmutex_lock(&dev->lock);
    kmutex_begin_long_op(&dev->lock);
    for (int i = 0; dev->cache && i < BLOCK_CACHE_PAGES; i++) {
        const uint64_t page = dev->cache->slot[i].page;
        if (page >= offset / BLOCK_PAGE && page < (offset + len) / BLOCK_PAGE) drop_page(dev, page);
    }
    while (len > 0 && rc == 0) {
        const uint64_t n = len < 1U << 30 ? len : 1U << 30;
        rc = dev->gone ? -EIO : dev->discard(dev, offset / BLOCK_SECTOR, (uint32_t)(n / BLOCK_SECTOR));
        offset += n;
        len -= n;
    }
    kmutex_end_long_op(&dev->lock);
    kmutex_unlock(&dev->lock);
    return rc;
}

int block_flush_all(void) {
    int rc = 0;
    kmutex_lock(&s_list_lock); /* nothing is unregistered meanwhile */
    kmutex_begin_long_op(&s_list_lock);
    for (block_device_t* d = s_devices; d; d = d->next)
        if (!d->parent && d != &s_boot && !d->gone) {
            int r = block_flush(d);
            if (r != 0) rc = r;
        }
    kmutex_end_long_op(&s_list_lock);
    kmutex_unlock(&s_list_lock);
    return rc;
}

/* ---- root file system ---------------------------------------------------- */

int block_use_as_root(block_device_t* dev) {
    block_device_t* disk = dev->parent ? dev->parent : dev;
    if (s_root) return -EBUSY;
    if (disk->max_sectors == 0) return -EINVAL;
    uint32_t frames = (disk->max_sectors < 256 ? disk->max_sectors : 256) / 8;
    /* Large requests need contiguous memory that every controller can reach */
    uint64_t phys = frames > 1 ? pmm_alloc_contiguous_frames(frames) : 0;
    if (phys && phys + frames * BLOCK_PAGE > 1ULL << 32) {
        pmm_free_contiguous_frames(phys, frames);
        phys = 0;
    }
    if (!phys) {
        frames = 1;
        phys = pmm_alloc_frame_low();
        if (!phys) return -ENOMEM;
    }
    s_root_buf = P2V(phys);
    s_root_buf_sectors = frames * 8 < disk->max_sectors ? frames * 8 : disk->max_sectors;
    block_claim(dev);
    dev->read_only = 1;
    disk->read_only = 1;
    s_root = dev;
    return 0;
}

int block_root_io(uint64_t lba, uint32_t count, void* rbuf, const void* wbuf) {
    block_device_t* dev = s_root;
    if (!dev) return -ENODEV;
    if (lba > dev->sectors || count > dev->sectors - lba) return -EINVAL;
    if (dev->parent) {
        lba += dev->start;
        dev = dev->parent;
    }
    int rc = 0;
    kmutex_lock(&dev->lock);
    kmutex_begin_long_op(&dev->lock);
    while (count > 0 && rc == 0) {
        uint32_t n = count < s_root_buf_sectors ? count : s_root_buf_sectors;
        if (wbuf) {
            memcpy(s_root_buf, wbuf, n * BLOCK_SECTOR);
            rc = request(dev, lba, n, 0, s_root_buf);
            for (uint64_t page = lba / 8; page <= (lba + n - 1) / 8; page++) drop_page(dev, page);
            wbuf = (const uint8_t*)wbuf + n * BLOCK_SECTOR;
        } else {
            rc = request(dev, lba, n, s_root_buf, 0);
            if (rc == 0) memcpy(rbuf, s_root_buf, n * BLOCK_SECTOR);
            rbuf = (uint8_t*)rbuf + n * BLOCK_SECTOR;
        }
        lba += n;
        count -= n;
    }
    kmutex_end_long_op(&dev->lock);
    kmutex_unlock(&dev->lock);
    return rc;
}

/* ---- partitions ---------------------------------------------------------- */

static uint32_t le32(const uint8_t* p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t* p) {
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static void link_device(block_device_t* d) {
    kmutex_lock(&s_list_lock);
    block_device_t** at = &s_devices;
    while (*at) at = &(*at)->next;
    d->next = 0;
    *at = d;
    kmutex_unlock(&s_list_lock);
}

static void add_partition(block_device_t* disk, int number, uint64_t start, uint64_t sectors) {
    if (start == 0 || sectors == 0 || start >= disk->sectors || sectors > disk->sectors - start) return;
    block_device_t* p = kmalloc(sizeof(*p));
    if (!p) return;
    memset(p, 0, sizeof(*p));
    append(p->name, sizeof(p->name), disk->name);
    char last = disk->name[strlen(disk->name) - 1];
    if (last >= '0' && last <= '9') append(p->name, sizeof(p->name), "p"); /* nvme0n1p1, but sda1 */
    append_num(p->name, sizeof(p->name), (uint32_t)number);
    p->sectors = sectors;
    p->read_only = disk->read_only;
    p->parent = disk;
    p->start = start;
    link_device(p);
    kprintf("[block] %s: %lu MB\n", p->name, (unsigned long)(sectors / 2048));
}

static void scan_partitions(block_device_t* disk) {
    uint8_t* s = kmalloc(512);
    if (!s) return;
    if (disk->sectors < 3 || block_read(disk, 0, s, 512) != 0 || s[510] != 0x55 || s[511] != 0xAA) goto out;
    /* A FAT, exFAT or NTFS volume without a partition table has the same signature */
    if ((s[0] == 0xEB || s[0] == 0xE9) && (s[446] & 0x7F) != 0) goto out;

    if (s[446 + 4] == 0xEE) {
        if (block_read(disk, 512, s, 512) != 0 || memcmp(s, "EFI PART", 8) != 0) goto out;
        uint64_t table = le64(s + 72);
        uint32_t count = le32(s + 80), size = le32(s + 84);
        if (size < 128 || size > 512 || count > 128 || table >= disk->sectors) goto out;
        for (uint32_t i = 0; i < count; i++) {
            if (block_read(disk, table * 512 + (uint64_t)i * size, s, 128) != 0) break;
            uint64_t first = le64(s + 32), last = le64(s + 40);
            if ((le64(s) | le64(s + 8)) != 0 && last >= first) add_partition(disk, (int)i + 1, first, last - first + 1);
        }
        goto out;
    }
    uint64_t extended = 0;
    for (int i = 0; i < 4; i++) {
        const uint8_t* e = s + 446 + i * 16;
        if ((e[0] & 0x7F) != 0) goto out; /* not a partition table */
    }
    for (int i = 0; i < 4; i++) {
        const uint8_t* e = s + 446 + i * 16;
        if (e[4] == 0x05 || e[4] == 0x0F || e[4] == 0x85) extended = le32(e + 8);
        else if (e[4] != 0) add_partition(disk, i + 1, le32(e + 8), le32(e + 12));
    }
    /* Logical partitions: a chain of tables inside the extended partition */
    uint64_t at = extended;
    for (int n = 5; at != 0 && at < disk->sectors && n < 32; n++) {
        if (block_read(disk, at * 512, s, 512) != 0 || s[510] != 0x55 || s[511] != 0xAA) break;
        if (s[446 + 4] != 0) add_partition(disk, n, at + le32(s + 446 + 8), le32(s + 446 + 12));
        uint32_t next = s[462 + 4] ? le32(s + 462 + 8) : 0;
        at = next ? extended + next : 0;
    }
out:
    kfree(s);
}

int block_register(block_device_t* dev) {
    if (!dev || !dev->read || dev->sectors == 0 || !dev->name[0]) return -EINVAL;
    if (block_find(dev->name)) return -EEXIST;
    if (!dev->write) dev->read_only = 1;
    dev->parent = 0;
    dev->users = 0;
    dev->cache = 0;
    kmutex_init(&dev->lock, "block");
    link_device(dev);
    kprintf("[block] %s: %lu MB%s\n", dev->name, (unsigned long)(dev->sectors / 2048), dev->read_only ? ", read-only" : "");
    scan_partitions(dev);
    return 0;
}

int block_unregister(block_device_t* dev) {
    kmutex_lock(&s_list_lock);
    if (dev->users > 0) {
        kmutex_unlock(&s_list_lock);
        return -EBUSY;
    }
    block_device_t* gone = 0;
    for (block_device_t** at = &s_devices; *at;) {
        block_device_t* d = *at;
        if (d != dev && d->parent != dev) {
            at = &d->next;
            continue;
        }
        *at = d->next;
        if (d != dev) {
            d->next = gone;
            gone = d;
        }
    }
    kmutex_unlock(&s_list_lock);
    while (gone) {
        block_device_t* next = gone->next;
        kfree(gone);
        gone = next;
    }
    if (dev->flush) dev->flush(dev);
    if (dev->cache) {
        for (int i = 0; i < BLOCK_CACHE_PAGES; i++)
            if (dev->cache->slot[i].data) pmm_free_frame(V2P(dev->cache->slot[i].data));
        kfree(dev->cache);
        dev->cache = 0;
    }
    kmutex_destroy(&dev->lock);
    if (dev->release) dev->release(dev);
    return 0;
}

/* ---- boot disk and loop devices ------------------------------------------ */

static int boot_read(block_device_t* dev, uint64_t lba, uint32_t count, void* buf) {
    (void)dev;
    return blkdev_read(lba, count, buf);
}

static int boot_write(block_device_t* dev, uint64_t lba, uint32_t count, const void* buf) {
    (void)dev;
    return blkdev_write(lba, count, buf);
}

static int boot_flush(block_device_t* dev) {
    (void)dev;
    return blkdev_flush();
}

void block_take_boot_disk(const block_device_t* root) {
    if ((root->parent ? root->parent : root) != &s_boot || blkdev_is_read_only()) return;
    s_boot.write = boot_write;
    s_boot.flush = boot_flush;
    s_boot.max_sectors = blkdev_max_sectors();
    for (block_device_t* d = s_devices; d; d = d->next)
        if (d == &s_boot || d->parent == &s_boot) d->read_only = 0;
}

void block_init(void) {
    kmutex_init(&s_list_lock, "block_list");
    append(s_boot.name, sizeof(s_boot.name), blkdev_is_virtio() ? "vda" : "hda");
    s_boot.sectors = blkdev_capacity_sectors();
    s_boot.read = boot_read;
    s_boot.read_only = 1;
    if (s_boot.sectors) block_register(&s_boot);
}

static int loop_io(vnode_t* f, uint64_t lba, uint32_t count, uint8_t* rbuf, const uint8_t* wbuf) {
    uint64_t off = lba * 512;
    uint32_t len = count * 512;
    while (len > 0) {
        int n = rbuf ? f->ops->read(f, off, rbuf, len) : f->ops->write(f, off, wbuf, len);
        if (n <= 0) return n < 0 ? n : -EIO;
        off += (uint32_t)n;
        len -= (uint32_t)n;
        if (rbuf) rbuf += n; else wbuf += n;
    }
    return 0;
}

static int loop_read(block_device_t* dev, uint64_t lba, uint32_t count, void* buf) {
    return loop_io(dev->priv, lba, count, buf, 0);
}

static int loop_write(block_device_t* dev, uint64_t lba, uint32_t count, const void* buf) {
    return loop_io(dev->priv, lba, count, 0, buf);
}

/* The file is below this device, and its file system has a cache of its own: without this,
   the order that a file system on the device relies on would be lost. */
static int loop_flush(block_device_t* dev) {
    (void)dev;
    return bcache_sync() == 0 ? 0 : -EIO;
}

static void loop_release(block_device_t* dev) {
    vnode_unref(dev->priv);
    kfree(dev);
}

int loop_attach(vnode_t* file, int read_only, block_device_t** out) {
    if (!file || file->type != VNODE_FILE || !file->ops || !file->ops->read) return -EINVAL;
    if (file->size < 512) return -EINVAL;
    block_device_t* d = kmalloc(sizeof(*d));
    if (!d) return -ENOMEM;
    memset(d, 0, sizeof(*d));
    for (uint32_t i = 0; i < 32; i++) {
        d->name[0] = '\0';
        append(d->name, sizeof(d->name), "loop");
        append_num(d->name, sizeof(d->name), i);
        if (!block_find(d->name)) break;
    }
    d->sectors = file->size / 512;
    d->read = loop_read;
    if (!read_only && file->ops->write) d->write = loop_write;
    d->flush = loop_flush;
    d->priv = file;
    d->release = loop_release;
    vnode_ref(file);
    int rc = block_register(d);
    if (rc != 0) {
        vnode_unref(file);
        kfree(d);
        return rc;
    }
    *out = d;
    return 0;
}
