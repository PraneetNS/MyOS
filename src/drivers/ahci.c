/*
 * SATA disks and CD drives on AHCI controllers.
 *
 * Every port with a device gets one page of DMA memory and uses command slot 0 only:
 * the block layer sends one request at a time per device. Completion is polled.
 * Port multipliers, hot plugging and drives with sectors other than 512 bytes are not supported.
 */

#include "driver.h"
#include "block.h"
#include "pci.h"
#include "pmm.h"
#include "paging.h"
#include "ioremap.h"
#include "kheap.h"
#include "serial.h"
#include "errno.h"
#include "poll.h"
#include <string.h>

/* Controller registers, as indexes of 32-bit words */
#define HBA_CAP   0x00
#define HBA_GHC   0x01
#define HBA_PI    0x03
#define HBA_CAP2  0x09
#define HBA_BOHC  0x0A
#define HBA_PORTS 0x40
#define HBA_SIZE  0x1100

#define CAP_SSS   (1U << 27)
#define GHC_HR    (1U << 0)
#define GHC_AE    (1U << 31)
#define BOHC_BOS  (1U << 0)
#define BOHC_OOS  (1U << 1)

/* Port registers */
#define PX_CLB    0x00
#define PX_CLBU   0x01
#define PX_FB     0x02
#define PX_FBU    0x03
#define PX_IS     0x04
#define PX_IE     0x05
#define PX_CMD    0x06
#define PX_TFD    0x08
#define PX_SIG    0x09
#define PX_SSTS   0x0A
#define PX_SCTL   0x0B
#define PX_SERR   0x0C
#define PX_CI     0x0E

#define CMD_ST    (1U << 0)
#define CMD_SUD   (1U << 1)
#define CMD_POD   (1U << 2)
#define CMD_FRE   (1U << 4)
#define CMD_FR    (1U << 14)
#define CMD_CR    (1U << 15)
#define CMD_ICC   (0xFU << 28)
#define CMD_ACTIVE (1U << 28)
#define TFD_BUSY  0x88U        /* BSY or DRQ */
#define TFD_ERR   0x21U        /* ERR or DF */
#define IS_ERRORS 0x79000000U  /* task file, host bus, fatal interface and overflow errors */

#define SIG_ATA   0x00000101U
#define SIG_ATAPI 0xEB140101U

#define ATA_READ_DMA         0xC8
#define ATA_READ_DMA_EXT     0x25
#define ATA_WRITE_DMA        0xCA
#define ATA_WRITE_DMA_EXT    0x35
#define ATA_FLUSH            0xE7
#define ATA_FLUSH_EXT        0xEA
#define ATA_IDENTIFY         0xEC
#define ATA_IDENTIFY_PACKET  0xA1
#define ATA_PACKET           0xA0

#define IO_TIMEOUT_MS     10000
#define FLUSH_TIMEOUT_MS  30000
#define SPINUP_TIMEOUT_MS 10000

/* Layout of the port's DMA page */
#define OFF_LIST  0x000  /* 32 command headers */
#define OFF_FIS   0x400  /* received FISes */
#define OFF_TABLE 0x500  /* command table of slot 0, with one PRD entry */
#define OFF_DATA  0x800  /* small replies: IDENTIFY, SCSI */

typedef struct {
    volatile uint32_t* regs;
    const pci_device_t* pci;
    int dead;
} hba_t;

typedef struct {
    block_device_t dev;
    hba_t* hba;
    volatile uint32_t* regs;
    uint64_t page_phys;
    uint8_t* page;
    int lba48;
    int dead;
} port_t;

static int s_disks, s_cds;

static int wait_clear(volatile uint32_t* reg, uint32_t bits, uint32_t ms) {
    poll_t w;
    int rc = -EIO;
    poll_begin(&w, ms);
    do {
        if ((*reg & bits) == 0) { rc = 0; break; }
    } while (!poll_expired(&w));
    poll_end(&w);
    return rc;
}

static int link_up(port_t* p) {
    return (p->regs[PX_SSTS] & 0xF) == 3;
}

/* ---- port state ---------------------------------------------------------- */

static int port_stop(port_t* p) {
    p->regs[PX_CMD] &= ~CMD_ST;
    if (wait_clear(&p->regs[PX_CMD], CMD_CR, 500) != 0) return -EIO;
    p->regs[PX_CMD] &= ~CMD_FRE;
    return wait_clear(&p->regs[PX_CMD], CMD_FR, 500);
}

static void port_receive(port_t* p) {
    uint64_t list = p->page_phys + OFF_LIST, fis = p->page_phys + OFF_FIS;
    p->regs[PX_CLB] = (uint32_t)list;
    p->regs[PX_CLBU] = (uint32_t)(list >> 32);
    p->regs[PX_FB] = (uint32_t)fis;
    p->regs[PX_FBU] = (uint32_t)(fis >> 32);
    p->regs[PX_SERR] = 0xFFFFFFFFU;
    p->regs[PX_IS] = 0xFFFFFFFFU;
    p->regs[PX_IE] = 0;
    p->regs[PX_CMD] |= CMD_FRE;
}

static int port_start(port_t* p) {
    if (wait_clear(&p->regs[PX_TFD], TFD_BUSY, 1000) != 0) return -EIO;
    p->regs[PX_SERR] = 0xFFFFFFFFU;
    p->regs[PX_IS] = 0xFFFFFFFFU;
    p->regs[PX_CMD] |= CMD_ST;
    return 0;
}

/* COMRESET: takes the drive back to its power-on state */
static int port_reset_link(port_t* p) {
    p->regs[PX_SCTL] = (p->regs[PX_SCTL] & ~0xFU) | 1;
    poll_sleep(10);
    p->regs[PX_SCTL] &= ~0xFU;
    poll_t w;
    int rc = -EIO;
    poll_begin(&w, 1000);
    do {
        if (link_up(p)) { rc = 0; break; }
    } while (!poll_expired(&w));
    poll_end(&w);
    return rc;
}

/*
 * After a failed request: get the port to accept commands again. A drive that did not answer in time
 * may still be working on the request, and only a reset makes sure that it does not use the buffer later.
 */
static void port_recover(port_t* p, int timed_out) {
    int rc = port_stop(p);
    if (rc != 0 || timed_out || (p->regs[PX_TFD] & TFD_BUSY)) {
        rc = port_reset_link(p);
        if (rc == 0) rc = port_stop(p);
    }
    if (p->regs[PX_CMD] & CMD_CR) {
        /* The controller will not let go of our memory, so take the bus from it */
        uint16_t cmd = pci_read_config_word(p->hba->pci->bus, p->hba->pci->dev, p->hba->pci->func, 0x04);
        pci_write_config_word(p->hba->pci->bus, p->hba->pci->dev, p->hba->pci->func, 0x04, cmd & ~4U);
        p->hba->dead = 1;
    }
    if (rc == 0) {
        port_receive(p);
        rc = port_start(p);
    }
    if (rc != 0) {
        p->dead = 1;
        kprintf("[ahci] %s: no longer responds, disabled\n", p->dev.name);
    }
}

/* ---- commands ------------------------------------------------------------ */

/*
 * Run one command. fis points to 16 bytes, cdb is NULL or a 12-byte SCSI command,
 * data is one physically contiguous buffer.
 */
static int port_run(port_t* p, const uint8_t* fis, const uint8_t* cdb, uint64_t data, uint32_t len, int write, uint32_t ms) {
    if (p->dead || p->hba->dead) return -EIO;
    uint32_t* head = (uint32_t*)(p->page + OFF_LIST);
    uint8_t* table = p->page + OFF_TABLE;
    uint64_t table_phys = p->page_phys + OFF_TABLE;

    memset(table, 0, 0x90);
    memcpy(table, fis, 16);
    if (cdb) memcpy(table + 0x40, cdb, 12);
    if (len) {
        uint32_t* prd = (uint32_t*)(table + 0x80);
        prd[0] = (uint32_t)data;
        prd[1] = (uint32_t)(data >> 32);
        prd[3] = len - 1;
    }
    head[0] = 5U | (cdb ? 1U << 5 : 0) | (write ? 1U << 6 : 0) | (len ? 1U << 16 : 0); /* FIS of 5 words */
    head[1] = 0;
    head[2] = (uint32_t)table_phys;
    head[3] = (uint32_t)(table_phys >> 32);

    p->regs[PX_IS] = 0xFFFFFFFFU;
    asm volatile ("mfence" ::: "memory");
    p->regs[PX_CI] = 1;

    poll_t w;
    int rc = -ETIMEDOUT;
    poll_begin(&w, ms);
    do {
        uint32_t is = p->regs[PX_IS], ci = p->regs[PX_CI];
        if ((is & IS_ERRORS) || ci == 0xFFFFFFFFU) { rc = -EIO; break; }
        if (!(ci & 1)) {
            rc = (p->regs[PX_TFD] & TFD_ERR) ? -EIO : 0;
            break;
        }
    } while (!poll_expired(&w));
    poll_end(&w);
    asm volatile ("" ::: "memory");

    /* A short transfer would leave old data in the buffer */
    if (rc == 0 && len && !write && !cdb && ((volatile uint32_t*)head)[1] != len) rc = -EIO;
    if (rc != 0) {
        if (!cdb || rc == -ETIMEDOUT)
            kprintf("[ahci] %s: command 0x%x %s (status 0x%x, interrupts 0x%x)\n", p->dev.name, fis[2],
                    rc == -ETIMEDOUT ? "timed out" : "failed", p->regs[PX_TFD], p->regs[PX_IS]);
        port_recover(p, rc == -ETIMEDOUT);
        rc = -EIO;
    }
    return rc;
}

static int ata_command(port_t* p, uint8_t command, uint64_t lba, uint32_t count, uint64_t data, uint32_t len, int write, uint32_t ms) {
    uint8_t fis[16];
    memset(fis, 0, sizeof(fis));
    fis[0] = 0x27; /* register, host to device */
    fis[1] = 0x80; /* a command, not a control change */
    fis[2] = command;
    fis[4] = (uint8_t)lba;
    fis[5] = (uint8_t)(lba >> 8);
    fis[6] = (uint8_t)(lba >> 16);
    fis[7] = 0x40; /* LBA mode */
    if (p->lba48) {
        fis[8] = (uint8_t)(lba >> 24);
        fis[9] = (uint8_t)(lba >> 32);
        fis[10] = (uint8_t)(lba >> 40);
        fis[13] = (uint8_t)(count >> 8);
    } else {
        fis[7] |= (uint8_t)(lba >> 24) & 0x0F;
    }
    fis[12] = (uint8_t)count; /* 256 sectors are written as 0 in the 28-bit form */
    return port_run(p, fis, 0, data, len, write, ms);
}

static int disk_io(port_t* p, uint64_t lba, uint32_t count, const void* buf, int write) {
    if (count == 0 || count > p->dev.max_sectors || lba >= p->dev.sectors || count > p->dev.sectors - lba) return -EINVAL;
    uint8_t command = write ? (p->lba48 ? ATA_WRITE_DMA_EXT : ATA_WRITE_DMA) : (p->lba48 ? ATA_READ_DMA_EXT : ATA_READ_DMA);
    return ata_command(p, command, lba, count, V2P(buf), count * BLOCK_SECTOR, write, IO_TIMEOUT_MS);
}

static int disk_read(block_device_t* dev, uint64_t lba, uint32_t count, void* buf) {
    return disk_io(dev->priv, lba, count, buf, 0);
}

static int disk_write(block_device_t* dev, uint64_t lba, uint32_t count, const void* buf) {
    return disk_io(dev->priv, lba, count, buf, 1);
}

static int disk_flush(block_device_t* dev) {
    port_t* p = dev->priv;
    return ata_command(p, p->lba48 ? ATA_FLUSH_EXT : ATA_FLUSH, 0, 0, 0, 0, 0, FLUSH_TIMEOUT_MS);
}

static int packet_command(port_t* p, const uint8_t* cdb, uint64_t data, uint32_t len) {
    uint8_t fis[16];
    memset(fis, 0, sizeof(fis));
    fis[0] = 0x27;
    fis[1] = 0x80;
    fis[2] = ATA_PACKET;
    fis[3] = len ? 1 : 0; /* DMA */
    fis[6] = 0x08;        /* byte count limit 2048, for drives that look at it */
    return port_run(p, fis, cdb, data, len, 0, IO_TIMEOUT_MS);
}

static int cd_read(block_device_t* dev, uint64_t lba, uint32_t count, void* buf) {
    port_t* p = dev->priv;
    /* The block layer reads whole pages, so requests always cover whole 2048-byte sectors */
    if (count == 0 || count > 8 || (lba | count) & 3 || lba >= dev->sectors || count > dev->sectors - lba) return -EINVAL;
    uint32_t at = (uint32_t)(lba / 4);
    uint8_t cdb[12] = { 0x28, 0, (uint8_t)(at >> 24), (uint8_t)(at >> 16), (uint8_t)(at >> 8), (uint8_t)at, 0, 0, (uint8_t)(count / 4) };
    int rc = packet_command(p, cdb, V2P(buf), count * BLOCK_SECTOR);
    if (rc == 0 && ((volatile uint32_t*)(p->page + OFF_LIST))[1] != count * BLOCK_SECTOR) rc = -EIO;
    if (rc != 0) kprintf("[ahci] %s: read error at sector %u\n", dev->name, at);
    return rc;
}

/* ---- detection ----------------------------------------------------------- */

static uint16_t word(const uint8_t* id, int n) {
    return (uint16_t)(id[n * 2] | id[n * 2 + 1] << 8);
}

/* The model name: 40 characters, swapped in pairs and padded with spaces */
static void model_name(const uint8_t* id, char* out) {
    int end = 0;
    for (int i = 0; i < 40; i++) {
        char c = (char)id[54 + (i ^ 1)];
        out[i] = c >= ' ' && c < 127 ? c : ' ';
        if (out[i] != ' ') end = i + 1;
    }
    out[end] = '\0';
}

static int setup_disk(port_t* p, const char* model) {
    const uint8_t* id = p->page + OFF_DATA;
    p->lba48 = (word(id, 83) & 0xC400) == 0x4400; /* the top bits say that the word is valid */
    uint64_t sectors = word(id, 60) | (uint32_t)word(id, 61) << 16;
    if (p->lba48)
        sectors = word(id, 100) | (uint64_t)word(id, 101) << 16 | (uint64_t)word(id, 102) << 32 | (uint64_t)word(id, 103) << 48;
    if ((word(id, 106) & 0xD000) == 0x5000) {
        kprintf("[ahci] %s: sectors larger than 512 bytes are not supported\n", model);
        return -ENODEV;
    }
    if (sectors == 0 || sectors > 1ULL << 48 || s_disks >= 26) return -ENODEV;
    memcpy(p->dev.name, "sda", 4);
    p->dev.name[2] = (char)('a' + s_disks);
    p->dev.sectors = sectors;
    p->dev.max_sectors = 256;
    p->dev.read = disk_read;
    p->dev.write = disk_write;
    p->dev.flush = disk_flush;
    kprintf("[ahci] %s: %s, %s\n", p->dev.name, model, p->lba48 ? "LBA48" : "LBA28");
    int rc = block_register(&p->dev);
    if (rc == 0) s_disks++;
    return rc;
}

static int setup_cd(port_t* p, const char* model) {
    uint8_t ready[12] = { 0 };
    uint8_t sense[12] = { 0x03, 0, 0, 0, 18 };
    uint8_t capacity[12] = { 0x25 };
    uint64_t data = p->page_phys + OFF_DATA;
    const uint8_t* d = p->page + OFF_DATA;
    /* The first commands after a reset report "unit attention"; reading the sense data clears it */
    int rc = -EIO;
    for (int i = 0; i < 5 && rc != 0; i++) {
        rc = packet_command(p, ready, 0, 0);
        if (rc != 0) packet_command(p, sense, data, 18);
    }
    if (rc == 0) rc = packet_command(p, capacity, data, 8);
    if (rc != 0) {
        kprintf("[ahci] CD drive %s: no disc\n", model);
        return -ENODEV;
    }
    uint32_t last = (uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | d[3];
    uint32_t size = (uint32_t)d[4] << 24 | (uint32_t)d[5] << 16 | (uint32_t)d[6] << 8 | d[7];
    if (size != 2048 || last == 0xFFFFFFFFU || s_cds >= 10) return -ENODEV;
    memcpy(p->dev.name, "sr0", 4);
    p->dev.name[2] = (char)('0' + s_cds);
    p->dev.sectors = ((uint64_t)last + 1) * 4;
    p->dev.read = cd_read;
    p->dev.read_only = 1;
    kprintf("[ahci] %s: %s\n", p->dev.name, model);
    rc = block_register(&p->dev);
    if (rc == 0) s_cds++;
    return rc;
}

static int setup_port(port_t* p) {
    /* A drive that spins up is busy for some seconds; its signature is valid after that */
    if (wait_clear(&p->regs[PX_TFD], TFD_BUSY, SPINUP_TIMEOUT_MS) != 0) {
        kprintf("[ahci] a drive does not get ready\n");
        return -EIO;
    }
    uint32_t sig = p->regs[PX_SIG];
    if (sig != SIG_ATA && sig != SIG_ATAPI) {
        kprintf("[ahci] unsupported device with signature 0x%x\n", sig);
        return -ENODEV;
    }
    int rc = port_start(p);
    if (rc != 0) return rc;
    memcpy(p->dev.name, "port", 5); /* for messages until it has a name */
    p->dev.priv = p;
    rc = ata_command(p, sig == SIG_ATA ? ATA_IDENTIFY : ATA_IDENTIFY_PACKET, 0, 0, p->page_phys + OFF_DATA, 512, 0, IO_TIMEOUT_MS);
    if (rc != 0) return rc;
    char model[41];
    model_name(p->page + OFF_DATA, model);
    return sig == SIG_ATA ? setup_disk(p, model) : setup_cd(p, model);
}

static int hba_reset(hba_t* h) {
    volatile uint32_t* r = h->regs;
    if ((r[HBA_CAP2] & 1) && (r[HBA_BOHC] & BOHC_BOS)) { /* take the controller over from the firmware */
        r[HBA_BOHC] |= BOHC_OOS;
        wait_clear(&r[HBA_BOHC], BOHC_BOS, 2000);
    }
    /* The reset may clear these two, which only the firmware knows */
    r[HBA_GHC] |= GHC_AE;
    uint32_t cap = r[HBA_CAP], ports = r[HBA_PI];
    r[HBA_GHC] |= GHC_HR;
    if (wait_clear(&r[HBA_GHC], GHC_HR, 1000) != 0) return -EIO;
    r[HBA_GHC] = GHC_AE; /* interrupts stay off */
    if (r[HBA_PI] == 0) r[HBA_PI] = ports;
    if ((cap & CAP_SSS) && !(r[HBA_CAP] & CAP_SSS)) r[HBA_CAP] = cap;
    return 0;
}

static void setup_controller(const pci_device_t* pci) {
    if (pci->bar_types[5] != PCI_BAR_MEM || pci->bars[5] == 0) return;
    pci_enable_bus_master(pci);
    uint16_t cmd = pci_read_config_word(pci->bus, pci->dev, pci->func, 0x04);
    pci_write_config_word(pci->bus, pci->dev, pci->func, 0x04, cmd | 1U << 10); /* no INTx */

    hba_t* h = kmalloc(sizeof(*h));
    if (!h) return;
    h->pci = pci;
    h->dead = 0;
    h->regs = ioremap(pci->bars[5], HBA_SIZE, IOMAP_NOCACHE);
    if (!h->regs || h->regs[HBA_CAP] == 0xFFFFFFFFU || hba_reset(h) != 0) {
        kprintf("[ahci] controller does not respond\n");
        kfree(h);
        return;
    }
    uint32_t implemented = h->regs[HBA_PI], up = 0;
    for (int i = 0; i < 32; i++)
        if (implemented & (1U << i)) h->regs[HBA_PORTS + i * 32 + PX_CMD] |= CMD_SUD | CMD_POD;
    /* All links come up at the same time, usually within 10 ms */
    poll_t w;
    poll_begin(&w, 100);
    do {
        for (int i = 0; i < 32; i++)
            if ((implemented & (1U << i)) && (h->regs[HBA_PORTS + i * 32 + PX_SSTS] & 0xF) == 3) up |= 1U << i;
    } while (up != implemented && !poll_expired(&w));
    poll_end(&w);

    int used = 0;
    for (int i = 0; i < 32; i++) {
        if (!(up & (1U << i))) continue;
        port_t* p = kmalloc(sizeof(*p));
        if (!p) break;
        memset(p, 0, sizeof(*p));
        p->hba = h;
        p->regs = h->regs + HBA_PORTS + i * 32;
        p->page_phys = pmm_alloc_frame_low(); /* below 4 GB: not every controller has 64-bit addresses */
        if (!p->page_phys) {
            kfree(p);
            break;
        }
        p->page = P2V(p->page_phys);
        memset(p->page, 0, FRAME_SIZE);
        int rc = port_stop(p);
        if (rc == 0) {
            p->regs[PX_CMD] = (p->regs[PX_CMD] & ~CMD_ICC) | CMD_ACTIVE;
            port_receive(p);
            rc = setup_port(p);
        }
        if (rc == 0) {
            used++;
            continue;
        }
        if (port_stop(p) == 0) pmm_free_frame(p->page_phys); /* otherwise the controller may still write there */
        kfree(p);
    }
    if (!used) kfree(h);
}

static int ahci_init(void) {
    int found = 0;
    for (int i = 0; i < pci_device_count(); i++) {
        const pci_device_t* d = pci_get_device(i);
        if (d->class_code != 0x01 || d->subclass != 0x06 || d->prog_if != 0x01) continue;
        setup_controller(d);
        found = 1;
    }
    return found ? 0 : -ENODEV;
}
DRIVER_INIT_EARLY(ahci_init);
