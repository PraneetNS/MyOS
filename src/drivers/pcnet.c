/* AMD PCnet-PCI II and PCnet-FAST III (QEMU pcnet, VirtualBox, VMware vlance), with 32-bit descriptors. */
#include "../driver.h"
#include "../pci.h"
#include "../pmm.h"
#include "../paging.h"
#include "../idt.h"
#include "../io.h"
#include "../timer.h"
#include "../serial.h"
#include "../net/netdev.h"
#include <string.h>

#define MAX_CARDS 4

/* Ports in 16-bit mode */
#define RDP   0x10
#define RAP   0x12
#define RESET 0x14
#define BDP   0x16

#define CSR0_INIT 0x0001
#define CSR0_STRT 0x0002
#define CSR0_STOP 0x0004
#define CSR0_TDMD 0x0008
#define CSR0_INEA 0x0040
#define CSR0_INTR 0x0080
#define CSR0_IDON 0x0100
#define CSR0_RINT 0x0400
#define CSR0_MISS 0x1000
#define CSR0_ACK  0x7F00 /* interrupt causes, cleared by writing 1 */

#define OWN 0x8000 /* the card owns the descriptor */
#define ERR 0x4000
#define STP 0x0200
#define ENP 0x0100

#define RX_COUNT 32
#define TX_COUNT 16
#define RX_LOG2  5
#define TX_LOG2  4
#define BUF_SIZE 2048

struct desc {
    uint32_t addr;
    uint16_t size;   /* negative */
    uint16_t status;
    uint32_t length; /* received bytes with checksum */
    uint32_t reserved;
} __attribute__((packed));

struct init_block {
    uint16_t mode;
    uint8_t rx_len; /* log2 of the count, in the upper half */
    uint8_t tx_len;
    uint8_t mac[6];
    uint16_t reserved;
    uint32_t multicast[2];
    uint32_t rx_ring;
    uint32_t tx_ring;
} __attribute__((packed));

typedef struct {
    netdev_t net; /* first, so that a netdev_t* is also a card_t* */
    uint16_t io;
    uint8_t vector;
    volatile struct desc* rx;
    volatile struct desc* tx;
    uint8_t* rx_buf[RX_COUNT];
    uint8_t* tx_buf[TX_COUNT];
    uint32_t rx_next;
    uint32_t tx_next;
    uint32_t link_checked;
} card_t;

static card_t s_cards[MAX_CARDS];
static int s_card_count = 0;

/* An address register selects what the data port means: use these with interrupts off */
static uint16_t csr_read(card_t* c, uint16_t n) { outw(c->io + RAP, n); return inw(c->io + RDP); }
static void csr_write(card_t* c, uint16_t n, uint16_t v) { outw(c->io + RAP, n); outw(c->io + RDP, v); }
static uint16_t bcr_read(card_t* c, uint16_t n) { outw(c->io + RAP, n); return inw(c->io + BDP); }
static void bcr_write(card_t* c, uint16_t n, uint16_t v) { outw(c->io + RAP, n); outw(c->io + BDP, v); }

static int link_up(card_t* c) {
    /* BCR4 drives an LED; when that shows the link (bit 6), bit 15 is its state */
    uint16_t led = bcr_read(c, 4);
    return !(led & 0x40) || (led & 0x8000);
}

static void receive(card_t* c) {
    for (int budget = RX_COUNT; budget > 0; budget--) {
        volatile struct desc* d = &c->rx[c->rx_next];
        uint16_t status = d->status;
        if (status & OWN) return;
        asm volatile ("lfence" ::: "memory");
        uint32_t len = d->length & 0xFFF;
        if ((status & ERR) || (status & (STP | ENP)) != (STP | ENP) || len < 18 || len > BUF_SIZE) c->net.rx_errors++;
        else netdev_rx(&c->net, c->rx_buf[c->rx_next], len - 4);
        d->length = 0;
        d->size = (uint16_t)-BUF_SIZE;
        asm volatile ("sfence" ::: "memory");
        d->status = OWN;
        c->rx_next = (c->rx_next + 1) % RX_COUNT;
    }
}

static void pcnet_irq(struct registers* regs) {
    for (int i = 0; i < s_card_count; i++) {
        card_t* c = &s_cards[i];
        if (c->vector != regs->int_no) continue;
        /* Sending from receive() writes CSR0 as well, which keeps INEA, so new frames interrupt again */
        for (int budget = 4; budget > 0; budget--) {
            uint16_t cause = csr_read(c, 0);
            if (cause == 0xFFFF || !(cause & CSR0_INTR)) break;
            csr_write(c, 0, (cause & CSR0_ACK) | CSR0_INEA);
            if (cause & CSR0_MISS) c->net.rx_dropped++;
            if (cause & (CSR0_RINT | CSR0_MISS)) receive(c);
        }
    }
}

static int pcnet_send(netdev_t* dev, pbuf_t* pbuf) {
    card_t* c = (card_t*)dev;
    if (!dev || !pbuf || pbuf->len > 1514) return -1;
    if (net_killswitch_active()) {
        dev->tx_dropped++;
        return -1;
    }

    uint64_t f = irq_save(); /* interrupt handlers send too */
    if (timer_get_ticks() - c->link_checked >= 100) { /* there is no interrupt for the link */
        c->link_checked = timer_get_ticks();
        netdev_set_link(dev, link_up(c));
    }
    volatile struct desc* d = &c->tx[c->tx_next];
    uint32_t timeout = 500000;
    while ((d->status & OWN) && --timeout) asm volatile ("pause");
    if (!timeout) {
        dev->tx_errors++;
        irq_restore(f);
        return -1;
    }
    uint32_t len = pbuf->len;
    memcpy(c->tx_buf[c->tx_next], pbuf->payload + pbuf->offset, len);
    if (len < 60) {
        memset(c->tx_buf[c->tx_next] + len, 0, 60 - len);
        len = 60;
    }
    d->size = (uint16_t)-len;
    d->length = 0;
    asm volatile ("sfence" ::: "memory");
    d->status = OWN | STP | ENP;
    c->tx_next = (c->tx_next + 1) % TX_COUNT;
    csr_write(c, 0, CSR0_TDMD | CSR0_INEA);
    dev->tx_packets++;
    dev->tx_bytes += pbuf->len;
    irq_restore(f);
    return 0;
}

static int alloc_buffers(uint8_t** virt, volatile struct desc* ring, int count, uint16_t status) {
    for (int i = 0; i < count; i += 2) {
        uint64_t phys = pmm_alloc_frame_low();
        if (!phys) return -1;
        for (int k = 0; k < 2; k++) {
            ring[i + k].addr = (uint32_t)(phys + (uint64_t)k * BUF_SIZE);
            ring[i + k].size = (uint16_t)-BUF_SIZE;
            ring[i + k].status = status;
            virt[i + k] = (uint8_t*)P2V(phys + (uint64_t)k * BUF_SIZE);
        }
    }
    return 0;
}

static int setup(const pci_device_t* pci) {
    if (s_card_count >= MAX_CARDS) return -1;
    card_t* c = &s_cards[s_card_count];
    memset(c, 0, sizeof(*c));
    if (pci->bar_types[0] != PCI_BAR_IO || !pci->bars[0] || pci->irq_line == 0 || pci->irq_line > 15) {
        kprintf("[pcnet] no usable registers or interrupt line\n");
        return -1;
    }
    c->io = (uint16_t)pci->bars[0];
    pci_enable_bus_master(pci);

    /* A read of either reset port resets; firmware may have left the card in 32-bit mode */
    inl(c->io + 0x18);
    inw(c->io + RESET);
    uint32_t start = timer_get_ticks();
    while (timer_get_ticks() - start < 2) asm volatile ("pause");
    if (!(csr_read(c, 0) & CSR0_STOP)) {
        kprintf("[pcnet] reset failed\n");
        return -1;
    }
    for (int i = 0; i < 6; i++) c->net.mac[i] = inb(c->io + i);

    uint64_t page = pmm_alloc_frame_low(); /* rings, then the init block */
    if (!page) return -1;
    memset(P2V(page), 0, FRAME_SIZE);
    c->rx = (volatile struct desc*)P2V(page);
    c->tx = (volatile struct desc*)P2V(page + 1024);
    if (alloc_buffers(c->rx_buf, c->rx, RX_COUNT, OWN) != 0 || alloc_buffers(c->tx_buf, c->tx, TX_COUNT, 0) != 0) {
        for (int i = 0; i < RX_COUNT; i += 2) if (c->rx_buf[i]) pmm_free_frame(V2P(c->rx_buf[i]));
        for (int i = 0; i < TX_COUNT; i += 2) if (c->tx_buf[i]) pmm_free_frame(V2P(c->tx_buf[i]));
        pmm_free_frame(page);
        kprintf("[pcnet] out of memory\n");
        return -1;
    }
    uint32_t block = (uint32_t)page + 2048;
    struct init_block* ib = (struct init_block*)P2V(block);
    ib->rx_len = RX_LOG2 << 4;
    ib->tx_len = TX_LOG2 << 4;
    memcpy(ib->mac, c->net.mac, 6);
    ib->rx_ring = (uint32_t)page;
    ib->tx_ring = (uint32_t)page + 1024;

    uint64_t f = irq_save();
    bcr_write(c, 20, 2);                       /* 32-bit descriptors */
    bcr_write(c, 2, bcr_read(c, 2) | 0x0002);  /* choose the connector itself */
    csr_write(c, 3, 0x0200 | 0x0100);          /* no interrupts for sent frames and the end of init */
    csr_write(c, 4, csr_read(c, 4) | 0x0800);  /* pad short frames */
    csr_write(c, 1, (uint16_t)block);
    csr_write(c, 2, (uint16_t)(block >> 16));
    csr_write(c, 0, CSR0_INIT);
    irq_restore(f);
    start = timer_get_ticks();
    while (!(csr_read(c, 0) & CSR0_IDON)) {
        if (timer_get_ticks() - start > 10) {
            csr_write(c, 0, CSR0_STOP);
            kprintf("[pcnet] start failed\n"); /* its memory stays allocated: the card may still use it */
            return -1;
        }
    }

    c->net.flags = NETDEV_FLAG_UP;
    if (link_up(c)) c->net.flags |= NETDEV_FLAG_RUNNING;
    c->net.mtu = 1500;
    c->net.send = pcnet_send;
    c->vector = (uint8_t)(32 + pci->irq_line);
    netdev_register(&c->net);
    s_card_count++;
    register_interrupt_handler(c->vector, pcnet_irq);
    f = irq_save();
    csr_write(c, 0, CSR0_IDON | CSR0_STRT | CSR0_INEA);
    irq_restore(f);

    const uint8_t* m = c->net.mac;
    kprintf("[pcnet] %s: MAC %02x:%02x:%02x:%02x:%02x:%02x IRQ %d\n", c->net.name,
            m[0], m[1], m[2], m[3], m[4], m[5], pci->irq_line);
    return 0;
}

static int pcnet_init(void) {
    int found = 0;
    for (int i = 0; i < pci_device_count(); i++) {
        const pci_device_t* pci = pci_get_device(i);
        if (pci->vendor_id == 0x1022 && pci->device_id == 0x2000 && setup(pci) == 0) found++;
    }
    return found ? 0 : -1;
}
DRIVER_INIT(pcnet_init);
