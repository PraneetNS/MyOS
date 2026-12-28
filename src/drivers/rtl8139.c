/* Realtek RTL8139: one receive ring that the card writes frames into, four transmit buffers. */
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

#define IDR0    0x00
#define MAR0    0x08
#define TSD0    0x10
#define TSAD0   0x20
#define RBSTART 0x30
#define CR      0x37
#define CAPR    0x38
#define IMR     0x3C
#define ISR     0x3E
#define TCR     0x40
#define RCR     0x44
#define CONFIG1 0x52
#define MSR     0x58

#define CR_BUFE 0x01
#define CR_TE   0x04
#define CR_RE   0x08
#define CR_RST  0x10

#define INT_ROK    0x0001
#define INT_RER    0x0002
#define INT_RXOVW  0x0010
#define INT_LINK   0x0020
#define INT_FOVW   0x0040
#define INT_MASK   (INT_ROK | INT_RER | INT_RXOVW | INT_LINK | INT_FOVW)

#define TSD_OWN  (1u << 13)
#define RX_ROK   0x0001
#define MSR_LINKB 0x04 /* set: no link */

/* 32 KB ring. In WRAP mode a frame that starts near the end continues past it, so there is room for one more. */
#define RX_RING   32768u
#define RX_FRAMES ((RX_RING + 16 + 2048 + FRAME_SIZE - 1) / FRAME_SIZE)
#define RCR_VALUE (0x02 | 0x08 | 0x80 | 7u << 8 | 2u << 11 | 7u << 13) /* own address, broadcast, WRAP, 32 KB */
#define TCR_VALUE (6u << 8 | 3u << 24)

#define TX_COUNT 4
#define TX_SIZE  2048

typedef struct {
    netdev_t net; /* first, so that a netdev_t* is also a card_t* */
    uint16_t io;
    uint8_t vector;
    uint8_t* rx;
    uint64_t rx_phys;
    uint32_t rx_pos;
    uint8_t* tx;
    uint32_t tx_next;
} card_t;

static card_t s_cards[MAX_CARDS];
static int s_card_count = 0;

static void start_receiver(card_t* c) {
    c->rx_pos = 0;
    outb(c->io + CR, CR_TE); /* receiver off: resets its ring */
    outl(c->io + RBSTART, (uint32_t)c->rx_phys);
    outb(c->io + CR, CR_TE | CR_RE);
    outl(c->io + RCR, RCR_VALUE);
    outw(c->io + CAPR, (uint16_t)(0 - 16));
}

static void receive(card_t* c) {
    /* The ring holds at most RX_RING / 64 frames; more in one interrupt means a broken card */
    for (int budget = RX_RING / 64; budget > 0 && !(inb(c->io + CR) & CR_BUFE); budget--) {
        const uint8_t* p = c->rx + c->rx_pos;
        uint16_t status = *(const volatile uint16_t*)p;
        uint32_t len = *(const volatile uint16_t*)(p + 2); /* with the 4 byte checksum */
        if (!(status & RX_ROK) || len < 18 || len > 1522) {
            c->net.rx_errors++;
            start_receiver(c); /* the position of the next frame is unknown */
            return;
        }
        netdev_rx(&c->net, p + 4, len - 4);
        c->rx_pos = ((c->rx_pos + 4 + len + 3) & ~3u) % RX_RING;
        outw(c->io + CAPR, (uint16_t)(c->rx_pos - 16)); /* the card wants it 16 less */
    }
}

static void rtl8139_irq(struct registers* regs) {
    for (int i = 0; i < s_card_count; i++) {
        card_t* c = &s_cards[i];
        if (c->vector != regs->int_no) continue;
        uint16_t cause = inw(c->io + ISR);
        if (!cause || cause == 0xFFFF) continue;
        outw(c->io + ISR, cause); /* before reading, so that a frame arriving meanwhile interrupts again */
        if (cause & INT_LINK) netdev_set_link(&c->net, !(inb(c->io + MSR) & MSR_LINKB));
        if (cause & (INT_RXOVW | INT_FOVW)) c->net.rx_dropped++;
        if (cause & (INT_ROK | INT_RER | INT_RXOVW | INT_FOVW)) receive(c);
    }
}

static int rtl8139_send(netdev_t* dev, pbuf_t* pbuf) {
    card_t* c = (card_t*)dev;
    if (!dev || !pbuf || pbuf->len > 1514) return -1;
    if (net_killswitch_active()) {
        dev->tx_dropped++;
        return -1;
    }

    uint64_t f = irq_save(); /* interrupt handlers send too */
    uint32_t n = c->tx_next;
    uint32_t timeout = 100000;
    while (!(inl(c->io + TSD0 + 4 * n) & TSD_OWN) && --timeout) {}
    if (!timeout) {
        dev->tx_errors++;
        irq_restore(f);
        return -1;
    }
    uint8_t* buf = c->tx + n * TX_SIZE;
    uint32_t len = pbuf->len;
    memcpy(buf, pbuf->payload + pbuf->offset, len);
    if (len < 60) { /* the card does not pad */
        memset(buf + len, 0, 60 - len);
        len = 60;
    }
    asm volatile ("sfence" ::: "memory");
    outl(c->io + TSD0 + 4 * n, len); /* clears OWN: starts sending */
    c->tx_next = (n + 1) % TX_COUNT;
    dev->tx_packets++;
    dev->tx_bytes += pbuf->len;
    irq_restore(f);
    return 0;
}

static int setup(const pci_device_t* pci) {
    if (s_card_count >= MAX_CARDS) return -1;
    card_t* c = &s_cards[s_card_count];
    memset(c, 0, sizeof(*c));
    if (pci->bar_types[0] != PCI_BAR_IO || !pci->bars[0] || pci->irq_line == 0 || pci->irq_line > 15) {
        kprintf("[rtl8139] no usable registers or interrupt line\n");
        return -1;
    }
    c->io = (uint16_t)pci->bars[0];
    pci_enable_bus_master(pci);

    outb(c->io + CONFIG1, 0); /* power on */
    outb(c->io + CR, CR_RST);
    uint32_t start = timer_get_ticks();
    while (inb(c->io + CR) & CR_RST) {
        if (timer_get_ticks() - start > 10) {
            kprintf("[rtl8139] reset failed\n");
            return -1;
        }
    }
    for (int i = 0; i < 6; i++) c->net.mac[i] = inb(c->io + IDR0 + i);

    c->rx_phys = pmm_alloc_contiguous_frames(RX_FRAMES);
    uint64_t tx_phys = pmm_alloc_contiguous_frames(TX_COUNT * TX_SIZE / FRAME_SIZE);
    /* The card has 32 address bits */
    if (!c->rx_phys || !tx_phys || c->rx_phys + RX_FRAMES * FRAME_SIZE > 0x100000000ULL ||
        tx_phys + TX_COUNT * TX_SIZE > 0x100000000ULL) {
        if (c->rx_phys) pmm_free_contiguous_frames(c->rx_phys, RX_FRAMES);
        if (tx_phys) pmm_free_contiguous_frames(tx_phys, TX_COUNT * TX_SIZE / FRAME_SIZE);
        kprintf("[rtl8139] out of memory\n");
        return -1;
    }
    c->rx = (uint8_t*)P2V(c->rx_phys);
    c->tx = (uint8_t*)P2V(tx_phys);
    memset(c->rx, 0, RX_FRAMES * FRAME_SIZE);

    c->net.flags = NETDEV_FLAG_UP;
    if (!(inb(c->io + MSR) & MSR_LINKB)) c->net.flags |= NETDEV_FLAG_RUNNING;
    c->net.mtu = 1500;
    c->net.send = rtl8139_send;
    c->vector = (uint8_t)(32 + pci->irq_line);
    netdev_register(&c->net);
    s_card_count++;
    register_interrupt_handler(c->vector, rtl8139_irq);

    start_receiver(c);
    outl(c->io + TCR, TCR_VALUE);
    for (uint32_t i = 0; i < TX_COUNT; i++) outl(c->io + TSAD0 + 4 * i, (uint32_t)(tx_phys + i * TX_SIZE));
    outl(c->io + MAR0, 0); /* no multicast */
    outl(c->io + MAR0 + 4, 0);
    outw(c->io + ISR, 0xFFFF);
    outw(c->io + IMR, INT_MASK);

    const uint8_t* m = c->net.mac;
    kprintf("[rtl8139] %s: MAC %02x:%02x:%02x:%02x:%02x:%02x IRQ %d\n", c->net.name,
            m[0], m[1], m[2], m[3], m[4], m[5], pci->irq_line);
    return 0;
}

static int rtl8139_init(void) {
    int found = 0;
    for (int i = 0; i < pci_device_count(); i++) {
        const pci_device_t* pci = pci_get_device(i);
        if (pci->vendor_id == 0x10EC && pci->device_id == 0x8139 && setup(pci) == 0) found++;
    }
    return found ? 0 : -1;
}
DRIVER_INIT(rtl8139_init);
