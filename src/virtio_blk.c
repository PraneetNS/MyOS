#include "virtio_blk.h"
#include "pci.h"
#include "pmm.h"
#include "paging.h"
#include "idt.h"
#include "io.h"
#include "kheap.h"
#include "kmutex.h"
#include "scheduler.h"
#include "serial.h"
#include "errno.h"
#include <string.h>

#define VIRTIO_VENDOR_ID      0x1AF4
#define VIRTIO_DEV_BLK        0x1001

/* Legacy VirtIO-PCI BAR0 I/O registers */
#define VIRTIO_REG_HOST_FEAT  0x00
#define VIRTIO_REG_GUEST_FEAT 0x04
#define VIRTIO_REG_QUEUE_PFN  0x08
#define VIRTIO_REG_QUEUE_SIZE 0x0C
#define VIRTIO_REG_QUEUE_SEL  0x0E
#define VIRTIO_REG_QUEUE_NOT  0x10
#define VIRTIO_REG_STATUS     0x12
#define VIRTIO_REG_ISR        0x13
#define VIRTIO_REG_CONFIG     0x14

/* VirtIO-blk feature bits */
#define VIRTIO_BLK_F_SIZE_MAX (1U << 1)
#define VIRTIO_BLK_F_SEG_MAX  (1U << 2)
#define VIRTIO_BLK_F_RO       (1U << 5)
#define VIRTIO_BLK_F_FLUSH    (1U << 9)

/* VirtIO-blk request types */
#define VIRTIO_BLK_T_IN       0
#define VIRTIO_BLK_T_OUT      1
#define VIRTIO_BLK_T_FLUSH    4

/* VirtIO-blk status codes */
#define VIRTIO_BLK_S_OK       0
#define VIRTIO_BLK_S_IOERR    1
#define VIRTIO_BLK_S_UNSUPP   2

#define VRING_DESC_F_NEXT     1
#define VRING_DESC_F_WRITE    2

#define VBLK_DMA_PAGES        (CONFIG_DISK_REQUEST_KB / 4U) /* DMA bounce region */
#define VBLK_MAX_SECTORS      (VBLK_DMA_PAGES * 8U)

struct vblk_vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct vblk_vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[256];
} __attribute__((packed));

struct vblk_vring_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct vblk_vring_used {
    uint16_t flags;
    uint16_t idx;
    struct vblk_vring_used_elem ring[256];
} __attribute__((packed));

struct virtio_blk_req_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

static uint16_t s_io_base = 0;
static uint8_t  s_irq_line = 0;
static uint64_t s_capacity_sectors = 0;
static uint32_t s_max_sectors = VBLK_MAX_SECTORS;
static int      s_read_only = 0;
static int      s_has_flush = 0;

static uint16_t s_qsize = 0;
static struct vblk_vring_desc*  s_desc  = NULL;
static struct vblk_vring_avail* s_avail = NULL;
static struct vblk_vring_used*  s_used  = NULL;
static uint16_t s_last_used = 0;

/* Physically contiguous DMA buffers */
static uint64_t s_hdr_phys = 0;
static struct virtio_blk_req_hdr* s_hdr_virt = NULL;
static uint8_t* s_status_virt = NULL;
static uint64_t s_status_phys = 0;

static uint64_t s_dma_phys = 0;
static uint8_t* s_dma_virt = NULL;

/* Synchronization: mutex serializes submissions; IRQ wakes waiting thread */
static kmutex_t s_vblk_lock;
static int s_vblk_wait_chan = 0;
static volatile int s_req_done = 0;

/* A flush can take seconds on a slow disk. It has its own two descriptors at the end of the queue
 * and its own lock, so that reads and writes go on meanwhile. Queues that are too short do without. */
#define FLUSH_HEAD ((uint16_t)(s_qsize - 2))
#define FLUSH_HDR_OFF    96U /* behind the header (0) and status (64) of the other requests */
#define FLUSH_STATUS_OFF 112U
static int s_own_flush = 0;
static kmutex_t s_flush_lock;
static int s_flush_wait_chan = 0;
static volatile int s_flush_done = 0;

static uint64_t s_stat_reqs = 0;
static uint64_t s_stat_irqs = 0;
static uint64_t s_stat_sectors_rd = 0;
static uint64_t s_stat_sectors_wr = 0;

void virtio_blk_get_stats(uint64_t* reqs, uint64_t* irqs, uint64_t* sectors_rd, uint64_t* sectors_wr) {
    if (reqs) *reqs = s_stat_reqs;
    if (irqs) *irqs = s_stat_irqs;
    if (sectors_rd) *sectors_rd = s_stat_sectors_rd;
    if (sectors_wr) *sectors_wr = s_stat_sectors_wr;
}

static void virtio_blk_irq(struct registers* regs) {
    (void) regs;
    if (!s_io_base) return;

    uint8_t isr = inb(s_io_base + VIRTIO_REG_ISR);
    if (!(isr & 1)) return;

    s_stat_irqs++;
    asm volatile ("lfence" ::: "memory");
    int completed = 0;
    while (s_last_used != s_used->idx) {
        uint32_t head = s_used->ring[s_last_used % s_qsize].id;
        s_last_used++;
        completed = 1;
        if (s_own_flush && head == FLUSH_HEAD) {
            s_flush_done = 1;
            scheduler_wake_channel(&s_flush_wait_chan);
        } else {
            s_req_done = 1;
            scheduler_wake_channel(&s_vblk_wait_chan);
        }
    }
    if (completed) scheduler_request_preempt();
}

/* Hand the chain that starts at descriptor head to the device */
static void vblk_kick(uint16_t head) {
    uint64_t flags = irq_save(); /* a flush and another request can come at the same time */
    s_avail->ring[s_avail->idx % s_qsize] = head;
    asm volatile ("sfence" ::: "memory");
    s_avail->idx++;
    asm volatile ("mfence" ::: "memory");
    outw(s_io_base + VIRTIO_REG_QUEUE_NOT, 0);
    s_stat_reqs++;
    irq_restore(flags);
}

static int virtio_blk_submit(uint32_t type, uint64_t lba, uint32_t count, void* buf) {
    if (!s_io_base || !s_desc || !s_avail || !s_used) return -ENODEV;

    /* Strict bounds and length validation on every request */
    if (type == VIRTIO_BLK_T_IN || type == VIRTIO_BLK_T_OUT) {
        if (!buf) return -EINVAL;
        if (count == 0 || count > s_max_sectors) return -EINVAL;
        if (lba >= s_capacity_sectors) return -EINVAL;
        if ((uint64_t)count > s_capacity_sectors - lba) return -EINVAL;
        if (type == VIRTIO_BLK_T_OUT && s_read_only) return -EROFS;
    } else if (type == VIRTIO_BLK_T_FLUSH) {
        if (!s_has_flush) return 0;
        lba = 0;
        count = 0;
    } else {
        return -EINVAL;
    }

    int sched_up = scheduler_is_started();
    if (sched_up) kmutex_lock(&s_vblk_lock);

    uint32_t total_bytes = count * BLKDEV_SECTOR_SIZE;
    if (type == VIRTIO_BLK_T_OUT && total_bytes > 0) {
        memcpy(s_dma_virt, buf, total_bytes);
    }

    /* Populate request header */
    s_hdr_virt->type = type;
    s_hdr_virt->reserved = 0;
    s_hdr_virt->sector = lba;
    *s_status_virt = 0xFF;

    /* Build chained descriptor list:
       desc[0] = header (device-readable, NEXT)
       desc[1..num_data] = 4KB data chunks (chained with NEXT; WRITE if read)
       desc[last] = 1-byte status (device-writable, no NEXT) */
    uint16_t idx = 0;
    s_desc[idx].addr  = s_hdr_phys;
    s_desc[idx].len   = sizeof(struct virtio_blk_req_hdr);
    s_desc[idx].flags = VRING_DESC_F_NEXT;
    s_desc[idx].next  = 1;
    idx++;

    uint32_t offset = 0;
    while (offset < total_bytes) {
        uint32_t chunk = total_bytes - offset;
        if (chunk > FRAME_SIZE) chunk = FRAME_SIZE;
        s_desc[idx].addr  = s_dma_phys + offset;
        s_desc[idx].len   = chunk;
        s_desc[idx].flags = VRING_DESC_F_NEXT | ((type == VIRTIO_BLK_T_IN) ? VRING_DESC_F_WRITE : 0);
        s_desc[idx].next  = (uint16_t)(idx + 1);
        offset += chunk;
        idx++;
    }

    /* Status descriptor */
    s_desc[idx].addr  = s_status_phys;
    s_desc[idx].len   = 1;
    s_desc[idx].flags = VRING_DESC_F_WRITE;
    s_desc[idx].next  = 0;

    /* Arm completion flag BEFORE notifying host */
    s_req_done = 0;
    vblk_kick(0);

    /* Interrupt-driven wait: sleep on wait queue (no busy polling!) */
    if (sched_up) {
        kmutex_begin_long_op(&s_vblk_lock);
        scheduler_wait_until(&s_req_done, &s_vblk_wait_chan);
        kmutex_end_long_op(&s_vblk_lock);
    } else {
        while (!s_req_done) {
            asm volatile ("sti; hlt");
        }
    }

    asm volatile ("lfence" ::: "memory");
    uint8_t status = *s_status_virt;

    int ret = 0;
    if (status != VIRTIO_BLK_S_OK) {
        ret = -EIO;
    } else {
        if (type == VIRTIO_BLK_T_IN && total_bytes > 0) {
            memcpy(buf, s_dma_virt, total_bytes);
            s_stat_sectors_rd += count;
        } else if (type == VIRTIO_BLK_T_OUT) {
            s_stat_sectors_wr += count;
        }
    }

    if (sched_up) kmutex_unlock(&s_vblk_lock);
    return ret;
}

static int virtio_blk_read(uint64_t lba, uint32_t count, void* buf) {
    return virtio_blk_submit(VIRTIO_BLK_T_IN, lba, count, buf);
}

static int virtio_blk_write(uint64_t lba, uint32_t count, const void* buf) {
    return virtio_blk_submit(VIRTIO_BLK_T_OUT, lba, count, (void*)buf);
}

static int virtio_blk_flush(void) {
    if (s_own_flush && s_has_flush && scheduler_is_started()) {
        uint8_t* page = (uint8_t*) s_hdr_virt;
        struct virtio_blk_req_hdr* hdr = (struct virtio_blk_req_hdr*)(page + FLUSH_HDR_OFF);
        kmutex_lock(&s_flush_lock);
        hdr->type = VIRTIO_BLK_T_FLUSH;
        hdr->reserved = 0;
        hdr->sector = 0;
        page[FLUSH_STATUS_OFF] = 0xFF;
        s_desc[FLUSH_HEAD] = (struct vblk_vring_desc){ .addr = s_hdr_phys + FLUSH_HDR_OFF, .len = sizeof(*hdr),
                                                       .flags = VRING_DESC_F_NEXT, .next = (uint16_t)(FLUSH_HEAD + 1) };
        s_desc[FLUSH_HEAD + 1] = (struct vblk_vring_desc){ .addr = s_hdr_phys + FLUSH_STATUS_OFF, .len = 1,
                                                           .flags = VRING_DESC_F_WRITE, .next = 0 };
        s_flush_done = 0;
        vblk_kick(FLUSH_HEAD);
        kmutex_begin_long_op(&s_flush_lock);
        scheduler_wait_until(&s_flush_done, &s_flush_wait_chan);
        kmutex_end_long_op(&s_flush_lock);
        asm volatile ("lfence" ::: "memory");
        int ok = ((volatile uint8_t*) page)[FLUSH_STATUS_OFF] == VIRTIO_BLK_S_OK;
        kmutex_unlock(&s_flush_lock);
        return ok ? 0 : -EIO;
    }
    return virtio_blk_submit(VIRTIO_BLK_T_FLUSH, 0, 0, NULL);
}

int virtio_blk_init(blkdev_ops_t* out_ops) {
    const pci_device_t* pci_dev = pci_find_device(VIRTIO_VENDOR_ID, VIRTIO_DEV_BLK);
    if (!pci_dev) {
        serial_printf("[virtio_blk] Device not found on PCI bus (falling back to ATA PIO)\n");
        return -1;
    }

    pci_enable_bus_master(pci_dev);
    s_io_base = (uint16_t)(pci_dev->bars[0] & ~1u);
    s_irq_line = pci_dev->irq_line;

    /* Reset device -> ACKNOWLEDGE -> DRIVER */
    outb(s_io_base + VIRTIO_REG_STATUS, 0);
    outb(s_io_base + VIRTIO_REG_STATUS, 1);
    outb(s_io_base + VIRTIO_REG_STATUS, 1 | 2);

    /* Feature negotiation */
    uint32_t host_features = inl(s_io_base + VIRTIO_REG_HOST_FEAT);
    uint32_t guest_features = 0;
    if (host_features & VIRTIO_BLK_F_FLUSH) {
        guest_features |= VIRTIO_BLK_F_FLUSH;
        s_has_flush = 1;
    }
    if (host_features & VIRTIO_BLK_F_RO) {
        guest_features |= VIRTIO_BLK_F_RO;
        s_read_only = 1;
    }
    outl(s_io_base + VIRTIO_REG_GUEST_FEAT, guest_features);

    /* Read capacity (64-bit sector count at config offset 0) */
    uint32_t cap_lo = inl(s_io_base + VIRTIO_REG_CONFIG + 0);
    uint32_t cap_hi = inl(s_io_base + VIRTIO_REG_CONFIG + 4);
    s_capacity_sectors = ((uint64_t)cap_hi << 32) | (uint64_t)cap_lo;
    if (s_capacity_sectors == 0) {
        serial_printf("[virtio_blk] Zero-capacity disk; aborting\n");
        outb(s_io_base + VIRTIO_REG_STATUS, 0x80); /* FAILED */
        return -1;
    }

    /* Setup Request Queue (0) */
    outw(s_io_base + VIRTIO_REG_QUEUE_SEL, 0);
    s_qsize = inw(s_io_base + VIRTIO_REG_QUEUE_SIZE);
    if (s_qsize < 4 || s_qsize > 256) {
        serial_printf("[virtio_blk] Invalid queue size %u\n", s_qsize);
        outb(s_io_base + VIRTIO_REG_STATUS, 0x80);
        return -1;
    }

    /* Ensure chained request fits in queue (hdr + data pages + status) */
    s_own_flush = s_qsize >= 8;
    uint32_t max_data_pages = (uint32_t)(s_qsize - (s_own_flush ? 4 : 2));
    if (max_data_pages > VBLK_DMA_PAGES) max_data_pages = VBLK_DMA_PAGES;
    s_max_sectors = max_data_pages * 8U;

    uint32_t avail_end = sizeof(struct vblk_vring_desc) * s_qsize + sizeof(uint16_t) * (3 + s_qsize);
    uint32_t used_off = (avail_end + 4095U) & ~4095U;
    uint32_t vring_pages = (used_off + 6U + sizeof(struct vblk_vring_used_elem) * s_qsize + 4095U) / FRAME_SIZE;
    uint64_t vring_phys = pmm_alloc_contiguous_frames(vring_pages);
    if (!vring_phys) return -1;
    uint8_t* vring_virt = (uint8_t*) P2V(vring_phys);
    memset(vring_virt, 0, vring_pages * FRAME_SIZE);

    s_desc  = (struct vblk_vring_desc*) vring_virt;
    s_avail = (struct vblk_vring_avail*)(vring_virt + sizeof(struct vblk_vring_desc) * s_qsize);
    s_used  = (struct vblk_vring_used*)(vring_virt + used_off);
    s_last_used = 0;
    s_avail->flags = 0; /* Enable interrupts! */

    outl(s_io_base + VIRTIO_REG_QUEUE_PFN, (uint32_t)(vring_phys >> 12));

    /* The request header and status fit in the gap between the avail and used rings, if there is one */
    uint32_t hdr_off = (avail_end + 63U) & ~63U;
    if (hdr_off + 128U <= used_off) {
        s_hdr_phys = vring_phys + hdr_off;
    } else {
        s_hdr_phys = pmm_alloc_frame();
        if (!s_hdr_phys) return -1;
        memset(P2V(s_hdr_phys), 0, FRAME_SIZE);
    }
    uint8_t* hdr_page = (uint8_t*) P2V(s_hdr_phys);

    /* DMA bounce pages */
    s_hdr_virt = (struct virtio_blk_req_hdr*) hdr_page;
    s_status_virt = hdr_page + 64;
    s_status_phys = s_hdr_phys + 64;

    s_dma_phys = pmm_alloc_contiguous_frames(VBLK_DMA_PAGES);
    if (!s_dma_phys) return -1;
    s_dma_virt = (uint8_t*) P2V(s_dma_phys);
    memset(s_dma_virt, 0, VBLK_DMA_PAGES * FRAME_SIZE);

    kmutex_init(&s_vblk_lock, "virtio_blk");
    kmutex_init(&s_flush_lock, "virtio_flush");
    register_interrupt_handler(32 + s_irq_line, &virtio_blk_irq);

    /* Mark DRIVER_OK */
    outb(s_io_base + VIRTIO_REG_STATUS, 1 | 2 | 4);

    serial_printf("[virtio_blk] Ready at IO 0x%x, IRQ %u, qsize=%u, capacity=%lu sectors (%lu MB), max_req=%u KB, flush=%s, ro=%s\n",
                  s_io_base, s_irq_line, s_qsize,
                  (unsigned long)s_capacity_sectors,
                  (unsigned long)((s_capacity_sectors * 512ULL) / (1024ULL * 1024ULL)),
                  (s_max_sectors * 512U) / 1024U,
                  s_has_flush ? "yes" : "no",
                  s_read_only ? "yes" : "no");

    if (out_ops) {
        out_ops->name = "virtio-blk";
        out_ops->capacity_sectors = s_capacity_sectors;
        out_ops->max_sectors = s_max_sectors;
        out_ops->read_only = s_read_only;
        out_ops->read = virtio_blk_read;
        out_ops->write = virtio_blk_write;
        out_ops->flush = virtio_blk_flush;
    }
    return 0;
}
