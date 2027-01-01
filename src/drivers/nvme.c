/*
 * NVMe disks. One admin queue and one I/O queue per controller, one request at a
 * time, completion by polling the queue in memory. Namespaces with 512-byte or 4 KB
 * blocks and no metadata are supported.
 */

#include "driver.h"
#include "block.h"
#include "pci.h"
#include "pmm.h"
#include "paging.h"
#include "ioremap.h"
#include "kheap.h"
#include "kmutex.h"
#include "serial.h"
#include "errno.h"
#include "poll.h"
#include <string.h>

/* Registers, as indexes of 32-bit words */
#define REG_CAP_LO 0x00
#define REG_CAP_HI 0x01
#define REG_VS     0x02
#define REG_INTMS  0x03
#define REG_CC     0x05
#define REG_CSTS   0x07
#define REG_AQA    0x09
#define REG_ASQ    0x0A
#define REG_ACQ    0x0C

#define CC_ENABLE  ((6U << 16) | (4U << 20) | 1U) /* 64-byte commands, 16-byte completions, 4 KB pages, NVM */
#define CSTS_RDY   1U
#define CSTS_CFS   2U

#define ADMIN_CREATE_SQ    0x01
#define ADMIN_CREATE_CQ    0x05
#define ADMIN_IDENTIFY     0x06
#define ADMIN_SET_FEATURES 0x09
#define NVM_FLUSH          0x00
#define NVM_WRITE          0x01
#define NVM_READ           0x02
#define NVM_DATASET        0x09

#define QUEUE_DEPTH      16U   /* a queue is one page, so depth costs nothing here */
#define MAX_IO_SECTORS   256U
#define MAX_NAMESPACES   16
#define IO_TIMEOUT_MS    10000
#define FLUSH_TIMEOUT_MS 30000
#define ADMIN_TIMEOUT_MS 10000

typedef struct {
    uint32_t dw0;       /* opcode and command id */
    uint32_t nsid;
    uint32_t reserved[2];
    uint64_t metadata;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} command_t;

typedef struct {
    uint32_t result;
    uint32_t reserved;
    uint16_t sq_head, sq_id;
    uint16_t cid;
    uint16_t status;    /* bit 0 is the phase */
} completion_t;

typedef struct {
    uint64_t sq_phys, cq_phys;
    command_t* sq;
    volatile completion_t* cq;
    volatile uint32_t* sq_bell;
    volatile uint32_t* cq_bell;
    uint32_t tail, head, phase;
} queue_t;

typedef struct {
    const pci_device_t* pci;
    volatile uint32_t* regs;
    kmutex_t lock;      /* namespaces share the queues */
    kmutex_t range_lock;
    queue_t admin, io;
    uint32_t depth;
    uint32_t ready_ms;
    uint64_t list_phys; /* PRP list for transfers of more than two pages */
    uint64_t* list;
    uint32_t max_sectors;
    uint16_t next_cid;
    int index;
    int write_cache;
    int can_discard;
    uint64_t range_phys; /* for the list of one discard */
    int dead;
} ctrl_t;

typedef struct {
    block_device_t dev;
    ctrl_t* ctrl;
    uint32_t nsid;
    uint32_t shift;     /* log2 of the 512-byte sectors in one block: 0 or 3 */
} ns_t;

static int s_controllers;

static int wait_ready(ctrl_t* c, uint32_t want) {
    poll_t w;
    int rc = -EIO;
    poll_begin(&w, c->ready_ms);
    do {
        uint32_t s = c->regs[REG_CSTS];
        if (s == 0xFFFFFFFFU || (want && (s & CSTS_CFS))) break;
        if ((s & CSTS_RDY) == want) { rc = 0; break; }
    } while (!poll_expired(&w));
    poll_end(&w);
    return rc;
}

static void queue_reset(queue_t* q) {
    memset(q->sq, 0, FRAME_SIZE);
    memset((void*)q->cq, 0, FRAME_SIZE);
    q->tail = q->head = 0;
    q->phase = 1;
}

/* Put a command into the queue and wait for its completion. No recovery here. */
static int submit(ctrl_t* c, queue_t* q, command_t* cmd, uint32_t* result, uint32_t ms) {
    uint16_t cid = c->next_cid++;
    cmd->dw0 = (cmd->dw0 & 0xFFFF) | (uint32_t)cid << 16;
    q->sq[q->tail] = *cmd;
    q->tail = (q->tail + 1) % c->depth;
    asm volatile ("mfence" ::: "memory");
    *q->sq_bell = q->tail;

    poll_t w;
    int rc = -ETIMEDOUT;
    poll_begin(&w, ms);
    do {
        volatile completion_t* e = &q->cq[q->head];
        uint16_t status = e->status;
        if ((status & 1U) != q->phase) continue; /* not written yet */
        asm volatile ("lfence" ::: "memory");
        uint16_t done = e->cid;
        if (result) *result = e->result;
        q->head = (q->head + 1) % c->depth;
        if (q->head == 0) q->phase ^= 1;
        *q->cq_bell = q->head;
        if (done != cid) continue;
        rc = (status >> 1) & 0x7FF;
        break;
    } while (!poll_expired(&w));
    poll_end(&w);
    return rc;
}

/* Reset the controller and set up both queues, at the start and after a failure */
static int start(ctrl_t* c) {
    c->regs[REG_CC] = c->regs[REG_CC] & ~1U;
    if (wait_ready(c, 0) != 0) return -EIO;
    c->regs[REG_INTMS] = 0xFFFFFFFFU; /* everything is polled */
    queue_reset(&c->admin);
    queue_reset(&c->io);
    c->regs[REG_AQA] = (c->depth - 1) << 16 | (c->depth - 1);
    c->regs[REG_ASQ] = (uint32_t)c->admin.sq_phys;
    c->regs[REG_ASQ + 1] = (uint32_t)(c->admin.sq_phys >> 32);
    c->regs[REG_ACQ] = (uint32_t)c->admin.cq_phys;
    c->regs[REG_ACQ + 1] = (uint32_t)(c->admin.cq_phys >> 32);
    c->regs[REG_CC] = CC_ENABLE;
    if (wait_ready(c, CSTS_RDY) != 0) return -EIO;

    command_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dw0 = ADMIN_SET_FEATURES;
    cmd.cdw10 = 7; /* number of queues: one of each kind */
    int rc = submit(c, &c->admin, &cmd, 0, ADMIN_TIMEOUT_MS);
    if (rc < 0) return rc; /* a refusal does not matter, the default is at least one */

    memset(&cmd, 0, sizeof(cmd));
    cmd.dw0 = ADMIN_CREATE_CQ;
    cmd.prp1 = c->io.cq_phys;
    cmd.cdw10 = (c->depth - 1) << 16 | 1;
    cmd.cdw11 = 1; /* contiguous, no interrupts */
    if (submit(c, &c->admin, &cmd, 0, ADMIN_TIMEOUT_MS) != 0) return -EIO;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dw0 = ADMIN_CREATE_SQ;
    cmd.prp1 = c->io.sq_phys;
    cmd.cdw10 = (c->depth - 1) << 16 | 1;
    cmd.cdw11 = 1U << 16 | 1; /* completions go to queue 1 */
    return submit(c, &c->admin, &cmd, 0, ADMIN_TIMEOUT_MS) == 0 ? 0 : -EIO;
}

static void give_up(ctrl_t* c) {
    /* Without bus mastering it cannot write into memory that is reused for something else */
    uint16_t cmd = pci_read_config_word(c->pci->bus, c->pci->dev, c->pci->func, 0x04);
    pci_write_config_word(c->pci->bus, c->pci->dev, c->pci->func, 0x04, cmd & ~4U);
    c->dead = 1;
}

/* page: physical address for the 4 KB reply */
static int identify(ctrl_t* c, uint32_t what, uint32_t nsid, uint64_t page) {
    if (c->dead) return -EIO;
    command_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dw0 = ADMIN_IDENTIFY;
    cmd.nsid = nsid;
    cmd.prp1 = page;
    cmd.cdw10 = what;
    int rc = submit(c, &c->admin, &cmd, 0, ADMIN_TIMEOUT_MS);
    if (rc < 0 && start(c) != 0) give_up(c); /* a late reply must not land in the page */
    return rc == 0 ? 0 : -EIO;
}

/* pages: size of the data, 0 for none */
static int run_io(ns_t* n, command_t* cmd, uint32_t pages, uint32_t ms) {
    ctrl_t* c = n->ctrl;
    int rc = -EIO;
    kmutex_lock(&c->lock);
    kmutex_begin_long_op(&c->lock);
    if (!c->dead) {
        cmd->nsid = n->nsid;
        if (pages == 2) cmd->prp2 = cmd->prp1 + FRAME_SIZE;
        if (pages > 2) { /* the list is shared, so fill it under the lock */
            for (uint32_t i = 1; i < pages; i++) c->list[i - 1] = cmd->prp1 + (uint64_t)i * FRAME_SIZE;
            cmd->prp2 = c->list_phys;
        }
        rc = submit(c, &c->io, cmd, 0, ms);
        if (rc > 0) {
            kprintf("[nvme] %s: command 0x%x failed with status 0x%x\n", n->dev.name, cmd->dw0 & 0xFF, rc);
            rc = -EIO;
        } else if (rc < 0) {
            /* The buffer belongs to the controller until a reset takes it back */
            kprintf("[nvme] %s: command 0x%x timed out, resetting the controller\n", n->dev.name, cmd->dw0 & 0xFF);
            if (start(c) != 0) {
                kprintf("[nvme] nvme%d: no longer responds, disabled\n", c->index);
                give_up(c);
            }
            rc = -EIO;
        }
    }
    kmutex_end_long_op(&c->lock);
    kmutex_unlock(&c->lock);
    return rc;
}

static int ns_io(ns_t* n, uint64_t lba, uint32_t count, const void* buf, uint8_t opcode) {
    uint32_t limit = n->dev.max_sectors ? n->dev.max_sectors : 8;
    if (count == 0 || count > limit || lba >= n->dev.sectors || count > n->dev.sectors - lba) return -EINVAL;
    if ((lba | count) & ((1U << n->shift) - 1)) return -EINVAL;
    command_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dw0 = opcode;
    cmd.prp1 = V2P(buf); /* contiguous, starts at a page */
    lba >>= n->shift;
    cmd.cdw10 = (uint32_t)lba;
    cmd.cdw11 = (uint32_t)(lba >> 32);
    cmd.cdw12 = (count >> n->shift) - 1;
    return run_io(n, &cmd, (count + 7) / 8, IO_TIMEOUT_MS);
}

static int ns_read(block_device_t* dev, uint64_t lba, uint32_t count, void* buf) {
    return ns_io(dev->priv, lba, count, buf, NVM_READ);
}

static int ns_write(block_device_t* dev, uint64_t lba, uint32_t count, const void* buf) {
    return ns_io(dev->priv, lba, count, buf, NVM_WRITE);
}

static int ns_flush(block_device_t* dev) {
    ns_t* n = dev->priv;
    if (!n->ctrl->write_cache) return 0;
    command_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dw0 = NVM_FLUSH;
    return run_io(n, &cmd, 0, FLUSH_TIMEOUT_MS);
}

static int ns_discard(block_device_t* dev, uint64_t lba, uint32_t count) {
    ns_t* n = dev->priv;
    command_t cmd;
    if (count == 0 || lba >= dev->sectors || count > dev->sectors - lba || ((lba | count) & ((1U << n->shift) - 1))) return -EINVAL;
    uint32_t* range = P2V(n->ctrl->range_phys);
    kmutex_lock(&n->ctrl->range_lock);
    range[0] = 0;
    range[1] = count >> n->shift;
    *(uint64_t*)&range[2] = lba >> n->shift;
    memset(&cmd, 0, sizeof(cmd));
    cmd.dw0 = NVM_DATASET;
    cmd.prp1 = n->ctrl->range_phys;
    cmd.cdw11 = 4; /* deallocate; cdw10 0: one range */
    int rc = run_io(n, &cmd, 1, FLUSH_TIMEOUT_MS);
    kmutex_unlock(&n->ctrl->range_lock);
    return rc;
}

/* ---- detection ----------------------------------------------------------- */

static uint32_t le32(const uint8_t* p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* id: a page for the reply. Returns 0 if a disk was registered. */
static int setup_namespace(ctrl_t* c, uint32_t nsid, uint64_t id_phys) {
    const uint8_t* id = P2V(id_phys);
    if (identify(c, 0, nsid, id_phys) != 0) return -EIO;
    uint64_t blocks = le32(id) | (uint64_t)le32(id + 4) << 32;
    if (blocks == 0) return -ENODEV; /* inactive */
    uint32_t format = le32(id + 128 + (id[26] & 0xF) * 4);
    uint32_t bits = (format >> 16) & 0xFF;
    if ((bits != 9 && bits != 12) || (format & 0xFFFF) != 0) {
        kprintf("[nvme] nvme%dn%u: unsupported format (blocks of 2^%u bytes, %u bytes of metadata)\n",
                c->index, nsid, bits, format & 0xFFFF);
        return -ENODEV;
    }
    if (blocks > 1ULL << 48) return -EINVAL;
    ns_t* n = kmalloc(sizeof(*n));
    if (!n) return -ENOMEM;
    memset(n, 0, sizeof(*n));
    n->ctrl = c;
    n->nsid = nsid;
    n->shift = bits - 9;
    n->dev.priv = n;
    ksnprintf(n->dev.name, sizeof(n->dev.name), "nvme%dn%u", c->index, nsid);
    n->dev.sectors = blocks << n->shift;
    n->dev.max_sectors = n->shift ? 0 : c->max_sectors; /* 4 KB blocks cannot take requests of any size */
    n->dev.read = ns_read;
    n->dev.write = ns_write;
    n->dev.flush = ns_flush;
    if (c->can_discard) n->dev.discard = ns_discard;
    n->dev.read_only = id[99] & 1;
    int rc = block_register(&n->dev);
    if (rc != 0) kfree(n);
    return rc;
}

static int queue_alloc(queue_t* q) {
    q->sq_phys = pmm_alloc_frame_low();
    q->cq_phys = pmm_alloc_frame_low();
    if (!q->sq_phys || !q->cq_phys) return -ENOMEM;
    q->sq = P2V(q->sq_phys);
    q->cq = P2V(q->cq_phys);
    return 0;
}

static int setup_controller(ctrl_t* c) {
    const pci_device_t* pci = c->pci;
    /* pci.c keeps 32 bits per BAR; this one has 64 */
    uint32_t lo = pci_read_config_dword(pci->bus, pci->dev, pci->func, 0x10);
    uint64_t base = lo & ~0xFU;
    if (lo & 1) return -ENODEV;
    if ((lo & 6) == 4) base |= (uint64_t)pci_read_config_dword(pci->bus, pci->dev, pci->func, 0x14) << 32;
    if (!base) return -ENODEV;
    pci_enable_bus_master(pci);
    uint16_t cmd = pci_read_config_word(pci->bus, pci->dev, pci->func, 0x04);
    pci_write_config_word(pci->bus, pci->dev, pci->func, 0x04, cmd | 1U << 10); /* no INTx */

    c->regs = ioremap(base, 0x1000, IOMAP_NOCACHE);
    if (!c->regs) return -ENOMEM;
    uint32_t cap = c->regs[REG_CAP_LO], cap_hi = c->regs[REG_CAP_HI];
    if (cap == 0xFFFFFFFFU && cap_hi == 0xFFFFFFFFU) return -EIO;
    if (((cap_hi >> 16) & 0xF) != 0) { /* smallest page size */
        kprintf("[nvme] controller does not support 4 KB pages\n");
        return -ENODEV;
    }
    c->ready_ms = ((cap >> 24) & 0xFF) * 500 + 500;
    c->depth = (cap & 0xFFFF) + 1 < QUEUE_DEPTH ? (cap & 0xFFFF) + 1 : QUEUE_DEPTH;
    if (c->depth < 2) return -ENODEV;
    uint32_t stride = 1U << (cap_hi & 0xF); /* distance of the doorbells in words */
    volatile uint32_t* bells = ioremap(base + 0x1000, 4 * 4 * stride, IOMAP_NOCACHE);
    if (!bells || queue_alloc(&c->admin) != 0 || queue_alloc(&c->io) != 0) return -ENOMEM;
    c->list_phys = pmm_alloc_frame_low();
    if (!c->list_phys) return -ENOMEM;
    c->list = P2V(c->list_phys);
    c->admin.sq_bell = bells;
    c->admin.cq_bell = bells + stride;
    c->io.sq_bell = bells + 2 * stride;
    c->io.cq_bell = bells + 3 * stride;
    return start(c);
}

static void free_controller(ctrl_t* c) {
    give_up(c);
    uint64_t pages[6] = { c->admin.sq_phys, c->admin.cq_phys, c->io.sq_phys, c->io.cq_phys, c->list_phys, c->range_phys };
    for (int i = 0; i < 6; i++)
        if (pages[i]) pmm_free_frame(pages[i]);
    kmutex_destroy(&c->lock);
    kmutex_destroy(&c->range_lock);
    kfree(c);
}

static void add_controller(const pci_device_t* pci) {
    ctrl_t* c = kmalloc(sizeof(*c));
    uint64_t id_phys = pmm_alloc_frame_low();
    int disks = 0;
    if (!c || !id_phys) goto out;
    memset(c, 0, sizeof(*c));
    c->pci = pci;
    c->index = s_controllers;
    kmutex_init(&c->lock, "nvme");
    kmutex_init(&c->range_lock, "nvme_range");
    const uint8_t* id = P2V(id_phys);
    if (setup_controller(c) != 0 || identify(c, 1, 0, id_phys) != 0) {
        kprintf("[nvme] controller does not start\n");
        free_controller(c);
        c = 0;
        goto out;
    }
    s_controllers++;
    uint32_t mdts = id[77], count = le32(id + 516);
    c->max_sectors = mdts == 0 || mdts > 5 ? MAX_IO_SECTORS : 8U << mdts;
    c->write_cache = id[525] & 1;
    c->range_phys = id[520] & 4 ? pmm_alloc_frame_low() : 0; /* dataset management */
    c->can_discard = c->range_phys != 0;
    char model[41];
    int end = 0;
    for (int i = 0; i < 40; i++) {
        model[i] = id[24 + i] >= ' ' && id[24 + i] < 127 ? (char)id[24 + i] : ' ';
        if (model[i] != ' ') end = i + 1;
    }
    model[end] = '\0';
    kprintf("[nvme] nvme%d: %s, %u KB per request%s\n", c->index, model, c->max_sectors / 2,
            c->write_cache ? ", write cache" : "");

    /* Version 1.1 has a list of the used ids; before that, ids start at 1 without large gaps */
    uint32_t ids[MAX_NAMESPACES];
    int n = 0;
    if (c->regs[REG_VS] >= 0x00010100U && identify(c, 2, 0, id_phys) == 0) {
        for (; n < MAX_NAMESPACES && le32(id + n * 4) != 0; n++) ids[n] = le32(id + n * 4);
    } else {
        for (; n < MAX_NAMESPACES && (uint32_t)n < count; n++) ids[n] = (uint32_t)n + 1;
    }
    for (int i = 0; i < n; i++)
        if (setup_namespace(c, ids[i], id_phys) == 0) disks++;
    if (!disks) {
        /* Stop it before its memory goes back */
        c->regs[REG_CC] = c->regs[REG_CC] & ~1U;
        wait_ready(c, 0);
        free_controller(c);
        c = 0;
    }
out:
    if (id_phys) pmm_free_frame(id_phys);
    if (c && !disks) kfree(c);
}

static int nvme_init(void) {
    int found = 0;
    for (int i = 0; i < pci_device_count(); i++) {
        const pci_device_t* d = pci_get_device(i);
        if (d->class_code != 0x01 || d->subclass != 0x08 || d->prog_if != 0x02) continue;
        add_controller(d);
        found = 1;
    }
    return found ? 0 : -ENODEV;
}
DRIVER_INIT_EARLY(nvme_init);
