/*
 * SD cards on SDHCI controllers. Transfers use the simple DMA mode (SDMA) with at most
 * one page, so a request never crosses a DMA boundary. Completion is polled. Runs at
 * default speed with a 4-bit bus. eMMC, card changes and the UHS modes are not supported.
 */

#include "driver.h"
#include "block.h"
#include "pci.h"
#include "paging.h"
#include "ioremap.h"
#include "kheap.h"
#include "serial.h"
#include "errno.h"
#include "poll.h"
#include <string.h>

/* Registers, as byte offsets */
#define SD_DMA_ADDR   0x00
#define SD_BLOCK_SIZE 0x04
#define SD_BLOCK_CNT  0x06
#define SD_ARGUMENT   0x08
#define SD_MODE       0x0C
#define SD_COMMAND    0x0E
#define SD_RESPONSE   0x10
#define SD_PRESENT    0x24
#define SD_HOST_CTL   0x28
#define SD_POWER      0x29
#define SD_CLOCK      0x2C
#define SD_TIMEOUT    0x2E
#define SD_RESET      0x2F
#define SD_STATUS     0x30
#define SD_ERROR      0x32
#define SD_STATUS_EN  0x34
#define SD_ERROR_EN   0x36
#define SD_SIGNAL_EN  0x38
#define SD_CAPS       0x40
#define SD_VERSION    0xFE

#define PRESENT_CMD_BUSY  (1U << 0)
#define PRESENT_DAT_BUSY  (1U << 1)
#define PRESENT_CARD      (1U << 16)
#define PRESENT_WRITABLE  (1U << 19)
#define RESET_ALL   1
#define RESET_LINES 6
#define ST_COMMAND  (1U << 0)
#define ST_TRANSFER (1U << 1)
#define ST_ERROR    (1U << 15)

#define MODE_READ_MULTI  0x37 /* DMA, count blocks, stop command, read, multiple */
#define MODE_WRITE_MULTI 0x27
#define MODE_READ_ONE    0x13
#define MODE_WRITE_ONE   0x03

/* Response types with their checks */
#define R_NONE 0x00
#define R1     0x1A
#define R1B    0x1B
#define R2     0x09
#define R3     0x02
#define R_DATA 0x3A

#define R1_ERRORS 0xFDF90000U
#define IO_TIMEOUT_MS 5000

typedef struct {
    block_device_t dev;
    volatile uint8_t* regs;
    uint32_t address;       /* relative card address, in the upper half */
    int block_addressed;    /* SDHC and SDXC count in sectors, older cards in bytes */
    int dead;
    uint64_t sectors;
    uint32_t cid[4];
} card_t;

static int s_cards;

static inline uint32_t rd32(card_t* c, uint32_t r) { return *(volatile uint32_t*)(c->regs + r); }
static inline uint16_t rd16(card_t* c, uint32_t r) { return *(volatile uint16_t*)(c->regs + r); }
static inline uint8_t rd8(card_t* c, uint32_t r) { return c->regs[r]; }
static inline void wr32(card_t* c, uint32_t r, uint32_t v) { *(volatile uint32_t*)(c->regs + r) = v; }
static inline void wr16(card_t* c, uint32_t r, uint16_t v) { *(volatile uint16_t*)(c->regs + r) = v; }
static inline void wr8(card_t* c, uint32_t r, uint8_t v) { c->regs[r] = v; }

static int host_reset(card_t* c, uint8_t what) {
    poll_t w;
    int rc = -EIO;
    wr8(c, SD_RESET, what);
    poll_begin(&w, 200);
    do {
        if ((rd8(c, SD_RESET) & what) == 0) { rc = 0; break; }
    } while (!poll_expired(&w));
    poll_end(&w);
    return rc;
}

/* Wait for bits in the status register and acknowledge them */
static int wait_status(card_t* c, uint16_t bits, uint32_t ms) {
    poll_t w;
    int rc = -EIO;
    poll_begin(&w, ms);
    do {
        uint16_t s = rd16(c, SD_STATUS);
        if (s == 0xFFFF || (s & ST_ERROR)) break;
        if (s & bits) {
            wr16(c, SD_STATUS, bits);
            rc = 0;
            break;
        }
    } while (!poll_expired(&w));
    poll_end(&w);
    return rc;
}

/* mode: transfer mode for commands with data, otherwise 0 */
static int command(card_t* c, uint32_t index, uint32_t arg, uint32_t type, uint16_t mode) {
    uint32_t busy = PRESENT_CMD_BUSY | (type == R_DATA || type == R1B ? PRESENT_DAT_BUSY : 0);
    poll_t w;
    int rc = -EIO;
    poll_begin(&w, 1000);
    do {
        if ((rd32(c, SD_PRESENT) & busy) == 0) { rc = 0; break; }
    } while (!poll_expired(&w));
    poll_end(&w);
    if (rc == 0) {
        wr16(c, SD_ERROR, 0xFFFF);
        wr16(c, SD_STATUS, 0xFFFF);
        wr32(c, SD_ARGUMENT, arg);
        wr16(c, SD_MODE, mode);
        wr16(c, SD_COMMAND, (uint16_t)(index << 8 | type));
        rc = wait_status(c, ST_COMMAND, 1000);
    }
    if (rc == 0 && type == R1B) rc = wait_status(c, ST_TRANSFER, 1000);
    /* The reply to command 3 has the new address in the place of these bits */
    if (rc == 0 && index != 3 && (type == R1 || type == R1B || type == R_DATA) && (rd32(c, SD_RESPONSE) & R1_ERRORS)) rc = -EIO;
    if (rc != 0) host_reset(c, RESET_LINES);
    return rc;
}

static int app_command(card_t* c, uint32_t index, uint32_t arg, uint32_t type) {
    int rc = command(c, 55, c->address, R1, 0);
    return rc != 0 ? rc : command(c, index, arg, type, 0);
}

static int set_clock(card_t* c, uint32_t khz) {
    uint32_t caps = rd32(c, SD_CAPS), v3 = (rd16(c, SD_VERSION) & 0xFF) >= 2;
    uint32_t base = ((caps >> 8) & (v3 ? 0xFF : 0x3F)) * 1000;
    if (base == 0) base = v3 ? 255000 : 63000; /* unknown: assume the highest, which is safe */
    uint32_t div = 1, max = v3 ? 512 : 128;     /* the clock is base / (2 * div); 2.0 hosts need powers of two */
    while (base / (2 * div) > khz && div < max) div *= 2;
    wr16(c, SD_CLOCK, 0);
    wr16(c, SD_CLOCK, (uint16_t)((div & 0xFF) << 8 | ((div >> 8) & 3) << 6 | 1));
    poll_t w;
    int rc = -EIO;
    poll_begin(&w, 200);
    do {
        if (rd16(c, SD_CLOCK) & 2) { rc = 0; break; }
    } while (!poll_expired(&w));
    poll_end(&w);
    if (rc == 0) wr16(c, SD_CLOCK, rd16(c, SD_CLOCK) | 4);
    return rc;
}

/* Bits hi..lo of the 128-bit card register in a long response; the host leaves out the lowest 8 bits */
static uint32_t csd_bits(const uint32_t* r, int hi, int lo) {
    uint32_t v = 0;
    for (int b = hi; b >= lo; b--) v = v << 1 | ((r[(b - 8) / 32] >> ((b - 8) % 32)) & 1);
    return v;
}

/* Bring up controller and card. Fills in address, capacity and identity. */
static int card_start(card_t* c, int* write_protected) {
    c->address = 0;
    if (host_reset(c, RESET_ALL) != 0) return -EIO;
    if (!(rd32(c, SD_PRESENT) & PRESENT_CARD)) return -ENODEV;
    uint32_t caps = rd32(c, SD_CAPS);
    if (!(caps & (1U << 22)) || !(caps & (1U << 24))) return -ENODEV; /* no SDMA or no 3.3 V */
    wr32(c, SD_SIGNAL_EN, 0); /* no interrupts */
    wr16(c, SD_STATUS_EN, 0x00FF);
    wr16(c, SD_ERROR_EN, 0xFFFF);
    wr8(c, SD_POWER, 0x0F); /* 3.3 V, on */
    wr8(c, SD_TIMEOUT, 0x0E);
    wr8(c, SD_HOST_CTL, 0);
    if (set_clock(c, 400) != 0) return -EIO;
    poll_sleep(10);

    int rc = command(c, 0, 0, R_NONE, 0);
    if (rc != 0) return rc;
    int v2 = command(c, 8, 0x1AA, R1, 0) == 0 && (rd32(c, SD_RESPONSE) & 0xFFF) == 0x1AA;
    if (!v2 && (rc = command(c, 0, 0, R_NONE, 0)) != 0) return rc; /* old cards call command 8 an error, clear that */
    uint32_t ocr = 0;
    poll_t w;
    rc = -EIO;
    poll_begin(&w, 1500);
    do {
        if (app_command(c, 41, 0x00FF8000U | (v2 ? 1U << 30 : 0), R3) != 0) break; /* no SD card */
        ocr = rd32(c, SD_RESPONSE);
        if (ocr & (1U << 31)) { rc = 0; break; }
    } while (!poll_expired(&w));
    poll_end(&w);
    if (rc != 0) return rc;
    c->block_addressed = (ocr >> 30) & 1;

    if (command(c, 2, 0, R2, 0) != 0) return -EIO;
    for (int i = 0; i < 4; i++) c->cid[i] = rd32(c, SD_RESPONSE + (uint32_t)i * 4);
    if (command(c, 3, 0, R1, 0) != 0) return -EIO;
    c->address = rd32(c, SD_RESPONSE) & 0xFFFF0000U;
    if (command(c, 9, c->address, R2, 0) != 0) return -EIO;
    uint32_t csd[4];
    for (int i = 0; i < 4; i++) csd[i] = rd32(c, SD_RESPONSE + (uint32_t)i * 4);
    uint32_t version = csd_bits(csd, 127, 126);
    if (version == 0) {
        uint32_t shift = csd_bits(csd, 49, 47) + 2 + csd_bits(csd, 83, 80);
        c->sectors = ((uint64_t)(csd_bits(csd, 73, 62) + 1) << shift) / 512;
    } else if (version == 1) {
        c->sectors = (uint64_t)(csd_bits(csd, 69, 48) + 1) * 1024;
    } else {
        return -ENODEV;
    }
    *write_protected = csd_bits(csd, 13, 12) != 0 || !(rd32(c, SD_PRESENT) & PRESENT_WRITABLE);

    if (command(c, 7, c->address, R1B, 0) != 0) return -EIO; /* select it */
    if (command(c, 16, 512, R1, 0) != 0) return -EIO;
    if (app_command(c, 6, 2, R1) == 0) wr8(c, SD_HOST_CTL, 2); /* 4 data lines on both sides */
    return set_clock(c, 25000);
}

static int card_io(card_t* c, uint64_t lba, uint32_t count, const void* buf, int write) {
    if (count == 0 || count > 8 || lba >= c->dev.sectors || count > c->dev.sectors - lba) return -EINVAL;
    if (c->dead) return -EIO;
    uint32_t arg = (uint32_t)(c->block_addressed ? lba : lba * 512);
    uint32_t index = write ? (count > 1 ? 25 : 24) : (count > 1 ? 18 : 17);
    uint16_t mode = write ? (count > 1 ? MODE_WRITE_MULTI : MODE_WRITE_ONE) : (count > 1 ? MODE_READ_MULTI : MODE_READ_ONE);
    wr32(c, SD_DMA_ADDR, (uint32_t)V2P(buf));
    wr16(c, SD_BLOCK_SIZE, 7U << 12 | 512); /* DMA pauses only at 512 KB boundaries */
    wr16(c, SD_BLOCK_CNT, (uint16_t)count);
    asm volatile ("mfence" ::: "memory");
    int rc = command(c, index, arg, R_DATA, mode);
    if (rc == 0) rc = wait_status(c, ST_TRANSFER, IO_TIMEOUT_MS);
    if (rc == 0) return 0;

    kprintf("[sdhci] %s: %s error at sector %lu (0x%x)\n", c->dev.name, write ? "write" : "read",
            (unsigned long)lba, rd16(c, SD_ERROR));
    /* Start the card again, and make sure that it is still the same one */
    uint32_t cid[4];
    memcpy(cid, c->cid, sizeof(cid));
    int protected;
    if (card_start(c, &protected) != 0 || memcmp(cid, c->cid, sizeof(cid)) != 0 || c->sectors != c->dev.sectors) {
        host_reset(c, RESET_ALL);
        c->dead = 1;
        kprintf("[sdhci] %s: card is gone, disabled\n", c->dev.name);
    }
    return -EIO;
}

static int card_read(block_device_t* dev, uint64_t lba, uint32_t count, void* buf) {
    return card_io(dev->priv, lba, count, buf, 0);
}

static int card_write(block_device_t* dev, uint64_t lba, uint32_t count, const void* buf) {
    return card_io(dev->priv, lba, count, buf, 1);
}

/* A card has no cache that we turned on: wait until it has finished programming */
static int card_flush(block_device_t* dev) {
    card_t* c = dev->priv;
    if (c->dead) return -EIO;
    poll_t w;
    int rc = -EIO;
    poll_begin(&w, IO_TIMEOUT_MS);
    do {
        if (command(c, 13, c->address, R1, 0) != 0) break;
        uint32_t s = rd32(c, SD_RESPONSE);
        if ((s & (1U << 8)) && ((s >> 9) & 0xF) == 4) { rc = 0; break; } /* ready, transfer state */
    } while (!poll_expired(&w));
    poll_end(&w);
    return rc;
}

static void add_controller(const pci_device_t* pci) {
    if (pci->bar_types[0] != PCI_BAR_MEM || pci->bars[0] == 0 || s_cards >= 10) return;
    pci_enable_bus_master(pci);
    uint16_t cmd = pci_read_config_word(pci->bus, pci->dev, pci->func, 0x04);
    pci_write_config_word(pci->bus, pci->dev, pci->func, 0x04, cmd | 1U << 10); /* no INTx */
    card_t* c = kmalloc(sizeof(*c));
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->regs = ioremap(pci->bars[0], 0x100, IOMAP_NOCACHE);
    int protected = 0;
    int rc = c->regs ? card_start(c, &protected) : -ENOMEM;
    if (rc != 0 || c->sectors == 0) {
        kprintf("[sdhci] no usable card (%d)\n", rc);
        kfree(c);
        return;
    }
    ksnprintf(c->dev.name, sizeof(c->dev.name), "mmcblk%d", s_cards);
    c->dev.priv = c;
    c->dev.sectors = c->sectors;
    c->dev.max_sectors = 8;
    c->dev.read_only = protected;
    c->dev.read = card_read;
    c->dev.write = card_write;
    c->dev.flush = card_flush;
    if (block_register(&c->dev) == 0) s_cards++;
    else kfree(c);
}

static int sdhci_init(void) {
    int found = 0;
    for (int i = 0; i < pci_device_count(); i++) {
        const pci_device_t* d = pci_get_device(i);
        if (d->class_code != 0x08 || d->subclass != 0x05) continue;
        add_controller(d);
        found = 1;
    }
    return found ? 0 : -ENODEV;
}
DRIVER_INIT_EARLY(sdhci_init);
