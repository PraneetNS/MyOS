/*
 * USB sticks and disks: Bulk-Only Transport with SCSI commands. Logical unit 0 only.
 *
 * After an unplug the block device stays registered, with all I/O failing, until
 * nobody uses it any more (umount, close). Then the USB thread removes it.
 */
#include "usb.h"
#include "block.h"
#include "errno.h"
#include "kheap.h"
#include "paging.h"
#include "pmm.h"
#include "serial.h"
#include <string.h>

#define CBW_SIZE 31
#define CSW_SIZE 13
#define CBW_TICKS  500
#define DATA_TICKS 2000 /* a cheap stick can be busy with itself for many seconds */

typedef struct storage {
    usb_device_t* dev;      /* 0 when unplugged; protected by lock */
    usb_endpoint_t* in;
    usb_endpoint_t* out;
    uint8_t intf;
    uint8_t no_flush;
    uint32_t tag;
    uint32_t shift;         /* logical block = 512 << shift */
    uint8_t* bounce;        /* one page; belongs to us, so a late transfer cannot hit foreign memory */
    kmutex_t lock;
    block_device_t disk;
    struct storage* next;   /* unplugged, waiting for the last user */
} storage_t;

static storage_t* s_unplugged;

static void put32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static uint32_t get32(const uint8_t* p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t get32be(const uint8_t* p) { return p[3] | (uint32_t)p[2] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 24; }

static void clear_stall(storage_t* s, usb_endpoint_t* ep) { usb_clear_halt(s->dev, ep); }

/* The device and we disagree about the state: start again */
static void reset_transport(storage_t* s) {
    usb_control(s->dev, 0x21, 0xFF, 0, s->intf, 0, 0);
    clear_stall(s, s->in);
    clear_stall(s, s->out);
}

/*
 * One command; data goes through the bounce page. Returns the number of data bytes,
 * 1 << 30 for "failed, ask for the sense data", or a negative errno.
 */
#define NEEDS_SENSE (1 << 30)
static int transport(storage_t* s, const uint8_t* cdb, int cdb_len, uint32_t len, int in) {
    uint8_t* cbw = s->dev->buf_page + USB_BUF_CBW;
    volatile uint8_t* csw = s->dev->buf_page + USB_BUF_CSW;
    memset(cbw, 0, CBW_SIZE);
    memcpy(cbw, "USBC", 4);
    put32(cbw + 4, ++s->tag);
    put32(cbw + 8, len);
    cbw[12] = in ? 0x80 : 0;
    cbw[14] = (uint8_t)cdb_len;
    memcpy(cbw + 15, cdb, (uint32_t)cdb_len);
    int rc = xhci_bulk(s->dev, s->out, V2P(cbw), CBW_SIZE, CBW_TICKS);
    if (rc != CBW_SIZE) goto reset;

    int moved = 0;
    if (len) {
        usb_endpoint_t* ep = in ? s->in : s->out;
        moved = xhci_bulk(s->dev, ep, V2P(s->bounce), len, DATA_TICKS);
        if (moved == -EPIPE) { /* allowed: the device ends the data early, the status follows */
            clear_stall(s, ep);
            moved = 0;
        } else if (moved < 0) {
            rc = moved;
            goto reset;
        }
    }
    rc = xhci_bulk(s->dev, s->in, V2P(csw), CSW_SIZE, DATA_TICKS);
    if (rc == -EPIPE) {
        clear_stall(s, s->in);
        rc = xhci_bulk(s->dev, s->in, V2P(csw), CSW_SIZE, DATA_TICKS);
    }
    if (rc != CSW_SIZE || memcmp((const void*)csw, "USBS", 4) != 0 || get32((const uint8_t*)csw + 4) != s->tag ||
        csw[12] > 1) goto reset;
    if (csw[12] == 1) return NEEDS_SENSE;
    uint32_t residue = get32((const uint8_t*)csw + 8);
    if (residue > len) return -EIO;
    /* Some devices report a wrong residue, but never fewer missing bytes than there are */
    return (uint32_t)moved < len - residue ? moved : (int)(len - residue);
reset:
    if (rc == -ENODEV || s->dev->gone) return -ENODEV;
    reset_transport(s);
    return rc == -ETIMEDOUT ? rc : -EIO;
}

/* Returns data bytes or a negative errno. *key gets the sense key and code (key << 8 | asc). */
static int scsi(storage_t* s, const uint8_t* cdb, int cdb_len, uint32_t len, int in, uint32_t* sense) {
    static const uint8_t request_sense[6] = { 0x03, 0, 0, 0, 18, 0 };
    int rc = -EIO;
    if (sense) *sense = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        rc = transport(s, cdb, cdb_len, len, in);
        if (rc == -ENODEV) return rc;
        if (rc == -ETIMEDOUT) return -EIO; /* not again: that took long enough */
        if (rc < 0) continue;
        if (rc != NEEDS_SENSE) return rc;

        /* The sense data uses the bounce page; keep what a repeated write still needs */
        uint8_t saved[18];
        memcpy(saved, s->bounce, sizeof(saved));
        rc = transport(s, request_sense, 6, 18, 1);
        uint32_t key = rc >= 14 && rc != NEEDS_SENSE ? (uint32_t)(s->bounce[2] & 15) << 8 | s->bounce[12] : 0;
        memcpy(s->bounce, saved, sizeof(saved));
        if (rc == -ENODEV) return rc;
        if (sense) *sense = key;
        rc = key >> 8 == 5 ? -EOPNOTSUPP : key >> 8 == 7 ? -EROFS : -EIO;
        if (key >> 8 != 6 && key >> 8 != 0) return rc; /* 6: "something happened since", asks for a repetition */
    }
    return rc;
}

/* ---- block device -------------------------------------------------------- */

static int storage_io(block_device_t* disk, uint64_t lba, uint32_t count, void* rbuf, const void* wbuf) {
    storage_t* s = disk->priv;
    uint32_t len = count * BLOCK_SECTOR, mask = (1u << s->shift) - 1;
    if (count == 0 || len > BLOCK_PAGE || lba >= disk->sectors || count > disk->sectors - lba) return -EINVAL;
    if (((uint32_t)lba & mask) || (count & mask)) return -EINVAL;
    uint32_t block = (uint32_t)(lba >> s->shift), blocks = count >> s->shift;
    uint8_t cdb[10] = { wbuf ? 0x2A : 0x28, 0, (uint8_t)(block >> 24), (uint8_t)(block >> 16), (uint8_t)(block >> 8),
                        (uint8_t)block, 0, 0, (uint8_t)blocks, 0 };
    int rc = -EIO;
    kmutex_lock(&s->lock);
    kmutex_begin_long_op(&s->lock);
    if (s->dev && !s->dev->gone) {
        if (wbuf) memcpy(s->bounce, wbuf, len);
        rc = scsi(s, cdb, 10, len, rbuf != 0, 0);
        if (rc == (int)len) {
            if (rbuf) memcpy(rbuf, s->bounce, len);
            rc = 0;
        } else if (rc != -EROFS) {
            rc = -EIO;
        }
    }
    kmutex_unlock(&s->lock);
    return rc;
}

static int storage_read(block_device_t* disk, uint64_t lba, uint32_t count, void* buf) {
    return storage_io(disk, lba, count, buf, 0);
}

static int storage_write(block_device_t* disk, uint64_t lba, uint32_t count, const void* buf) {
    return storage_io(disk, lba, count, 0, buf);
}

static int storage_flush(block_device_t* disk) {
    storage_t* s = disk->priv;
    static const uint8_t sync_cache[10] = { 0x35 };
    int rc = -EIO;
    kmutex_lock(&s->lock);
    kmutex_begin_long_op(&s->lock);
    if (s->no_flush) rc = 0;
    else if (s->dev && !s->dev->gone) {
        rc = scsi(s, sync_cache, 10, 0, 0, 0);
        if (rc == -EOPNOTSUPP) { /* sticks without a cache do not know the command */
            s->no_flush = 1;
            rc = 0;
        } else if (rc < 0) {
            rc = -EIO;
        }
    }
    kmutex_unlock(&s->lock);
    return rc;
}

static void storage_free(storage_t* s) {
    kmutex_destroy(&s->lock);
    if (s->bounce) pmm_free_frame(V2P(s->bounce));
    kfree(s);
}

static void storage_release(block_device_t* disk) { storage_free(disk->priv); }

/* ---- driver -------------------------------------------------------------- */

static int storage_match(const usb_interface_t* intf) {
    return intf->cls == USB_CLASS_STORAGE && intf->subclass == 6 && intf->protocol == 0x50;
}

/* The lock is held. Fills in the size; 0 or a negative errno. */
static int identify(storage_t* s) {
    static const uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 }, ready[6] = { 0 };
    static const uint8_t capacity[10] = { 0x25 }, mode_sense[6] = { 0x1A, 0, 0x3F, 0, 192, 0 };
    int rc = scsi(s, inquiry, 6, 36, 1, 0);
    if (rc < 5) return rc < 0 ? rc : -EIO;
    int type = s->bounce[0] & 31, cdrom = type == 5;
    if (type != 0 && !cdrom) return -ENOTSUP;
    char model[25] = "";
    for (int i = 0; i < 24 && 8 + i < rc; i++) {
        uint8_t c = s->bounce[8 + i];
        model[i] = c >= 32 && c < 127 ? (char)c : ' ';
    }

    uint32_t sense = 0;
    for (int i = 0; i < 10; i++) {
        rc = scsi(s, ready, 6, 0, 0, &sense);
        if (rc == 0 || rc == -ENODEV) break;
        if ((sense & 0xFF) == 0x3A) {
            kprintf("[usb] %s: no medium\n", model);
            return -ENXIO;
        }
        usb_msleep(300); /* spinning up */
    }
    if (rc != 0) return rc;

    rc = scsi(s, capacity, 10, 8, 1, 0);
    if (rc != 8) return rc < 0 ? rc : -EIO;
    uint32_t last = get32be(s->bounce), size = get32be(s->bounce + 4);
    for (s->shift = 0; s->shift < 4 && size != 512u << s->shift; s->shift++) { }
    if (s->shift == 4) return -ENOTSUP;
    /* READ(10) reaches 2^32 blocks; of a larger disk only that part is usable */
    s->disk.sectors = ((uint64_t)last + (last != 0xFFFFFFFF)) << s->shift;

    s->disk.read_only = cdrom;
    rc = scsi(s, mode_sense, 6, 192, 1, 0);
    if (rc >= 4 && (s->bounce[2] & 0x80) && !cdrom) s->disk.read_only = 1; /* write protected */
    kprintf("[usb] storage: %s\n", model);
    return 0;
}

static int storage_probe(usb_device_t* dev, usb_interface_t* intf) {
    storage_t* s = kmalloc(sizeof(*s));
    if (!s) return -ENOMEM;
    memset(s, 0, sizeof(*s));
    kmutex_init(&s->lock, "usb_storage");
    s->dev = dev;
    s->intf = intf->number;
    s->in = usb_find_ep(dev, intf, USB_EP_BULK, 1);
    s->out = usb_find_ep(dev, intf, USB_EP_BULK, 0);
    uint64_t frame = pmm_alloc_frame_low();
    s->bounce = frame ? P2V(frame) : 0;
    int rc = !s->in || !s->out ? -EINVAL : !frame ? -ENOMEM : 0;
    if (rc == 0) {
        kmutex_lock(&s->lock);
        kmutex_begin_long_op(&s->lock);
        rc = identify(s);
        kmutex_unlock(&s->lock);
    }
    if (rc != 0) {
        storage_free(s);
        return rc;
    }
    s->disk.priv = s;
    s->disk.read = storage_read;
    s->disk.write = s->disk.read_only ? 0 : storage_write;
    s->disk.flush = storage_flush;
    s->disk.release = storage_release;
    rc = -EEXIST;
    for (char c = 'a'; c <= 'z' && rc == -EEXIST; c++) {
        memcpy(s->disk.name, "sdx", 4);
        s->disk.name[2] = c;
        rc = block_register(&s->disk);
    }
    if (rc != 0) {
        storage_free(s);
        return rc;
    }
    intf->priv = s;
    return 0;
}

static uint32_t storage_service(void) {
    for (storage_t** at = &s_unplugged; *at;) {
        storage_t* s = *at;
        storage_t* next = s->next;
        if (block_unregister(&s->disk) == 0) *at = next; /* s is freed */
        else at = &s->next;
    }
    return 100;
}

static void storage_disconnect(usb_device_t* dev, usb_interface_t* intf) {
    (void)dev;
    storage_t* s = intf->priv;
    intf->priv = 0;
    s->disk.gone = 1;
    /* A running transfer has failed already. Wait until its caller has left the device. */
    kmutex_lock(&s->lock);
    s->dev = 0;
    kmutex_unlock(&s->lock);
    s->next = s_unplugged;
    s_unplugged = s;
    storage_service();
}

const usb_driver_t usb_storage_driver = {
    .name = "storage", .match = storage_match, .probe = storage_probe, .disconnect = storage_disconnect,
    .service = storage_service,
};
