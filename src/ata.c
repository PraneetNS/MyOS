#include "ata.h"
#include "io.h"
#include "serial.h"
#include "drivers/poll.h"

#define ATA_DATA        0x1F0
#define ATA_ERROR       0x1F1
#define ATA_SECCOUNT    0x1F2
#define ATA_LBA_LO      0x1F3
#define ATA_LBA_MID     0x1F4
#define ATA_LBA_HI      0x1F5
#define ATA_DRIVE_HEAD  0x1F6
#define ATA_STATUS      0x1F7
#define ATA_COMMAND     0x1F7
#define ATA_CONTROL     0x3F6
#define ATA_CTL_RESET   0x04

#define ATA_CMD_READ_SECTORS   0x20
#define ATA_CMD_WRITE_SECTORS  0x30
#define ATA_CMD_CACHE_FLUSH    0xE7

#define ATA_SR_BSY  0x80
#define ATA_SR_DRQ  0x08
#define ATA_SR_ERR  0x01
#define ATA_SR_DF   0x20

/* A slow disk is not a broken one: wait by the clock, and long enough for a busy host */
#define ATA_IO_MS    10000
#define ATA_FLUSH_MS 30000
#define ATA_RESET_MS 5000

/* Until the drive is not busy and shows all bits of `want`. -1 after an error or too long. */
static int ata_wait(uint8_t want, uint8_t errors, uint32_t ms) {
    uint8_t status = inb(ATA_STATUS); /* most answers are there at once */
    if (!(status & ATA_SR_BSY)) {
        if (status & errors) return -1;
        if ((status & want) == want) return 0;
    }
    poll_t w;
    int rc = -1;
    poll_begin(&w, ms);
    do {
        status = inb(ATA_STATUS);
        if (status & ATA_SR_BSY) continue;
        if (status & errors) break;
        if ((status & want) == want) { rc = 0; break; }
    } while (!poll_expired(&w));
    poll_end(&w);
    if (rc != 0 && !(status & errors)) {
        /* The request is still on its way. Drop it, or its data would answer the next one. */
        kprintf("[ata] The disk does not answer, resetting it (status %x)\n", status);
        outb(ATA_CONTROL, ATA_CTL_RESET);
        poll_sleep(10);
        outb(ATA_CONTROL, 0);
        poll_sleep(10);
        poll_begin(&w, ATA_RESET_MS);
        while ((inb(ATA_STATUS) & ATA_SR_BSY) && !poll_expired(&w)) { }
        poll_end(&w);
    }
    return rc;
}

/* Select the drive and the sector. The drive takes a command only while it is not busy. */
static int ata_select(uint32_t lba, uint8_t count) {
    if (ata_wait(0, 0, ATA_IO_MS) != 0) return -1;
    outb(ATA_DRIVE_HEAD, 0xE0 | ((lba >> 24) & 0x0F)); /* master drive, LBA mode, top 4 LBA bits */
    outb(ATA_SECCOUNT, count);
    outb(ATA_LBA_LO,  (uint8_t)(lba & 0xFF));
    outb(ATA_LBA_MID, (uint8_t)((lba >> 8) & 0xFF));
    outb(ATA_LBA_HI,  (uint8_t)((lba >> 16) & 0xFF));
    return 0;
}

int ata_read_sector(uint32_t lba, uint8_t* buffer) {
    if (ata_select(lba, 1) != 0) return -1;
    outb(ATA_COMMAND, ATA_CMD_READ_SECTORS);

    if (ata_wait(ATA_SR_DRQ, ATA_SR_ERR | ATA_SR_DF, ATA_IO_MS) != 0) return -1;

    /* 256 16-bit words = 512 bytes, transferred via the data port */
    uint16_t* buf16 = (uint16_t*) buffer;
    for (int i = 0; i < 256; i++) {
        uint16_t data;
        asm volatile ("inw %1, %0" : "=a"(data) : "Nd"((uint16_t)ATA_DATA));
        buf16[i] = data;
    }

    return 0;
}

int ata_write_sector(uint32_t lba, const uint8_t* buffer) {
    if (ata_select(lba, 1) != 0) return -1;
    outb(ATA_COMMAND, ATA_CMD_WRITE_SECTORS);

    if (ata_wait(ATA_SR_DRQ, ATA_SR_ERR | ATA_SR_DF, ATA_IO_MS) != 0) return -1;

    const uint16_t* buf16 = (const uint16_t*) buffer;
    for (int i = 0; i < 256; i++) {
        uint16_t data = buf16[i];
        asm volatile ("outw %0, %1" : : "a"(data), "Nd"((uint16_t)ATA_DATA));
    }

    if (ata_wait(0, ATA_SR_ERR | ATA_SR_DF, ATA_IO_MS) != 0) return -1;

    return 0;
}

int ata_flush(void) {
    if (ata_select(0, 0) != 0) return -1;
    outb(ATA_COMMAND, ATA_CMD_CACHE_FLUSH);
    return ata_wait(0, ATA_SR_ERR | ATA_SR_DF, ATA_FLUSH_MS);
}
