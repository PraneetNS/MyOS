/*
 * Intel PRO/1000: 82540EM and 82545EM (QEMU e1000, VirtualBox, VMware) and
 * 82574L (QEMU e1000e, many boards). All use the same legacy descriptors.
 */
#include "../driver.h"
#include "../pci.h"
#include "../pmm.h"
#include "../paging.h"
#include "../ioremap.h"
#include "../idt.h"
#include "../io.h"
#include "../timer.h"
#include "../serial.h"
#include "../net/netdev.h"
#include <string.h>

#define INTEL 0x8086
#define MAX_CARDS 4
#define REGS_SIZE 0x20000

#define CTRL   0x0000
#define STATUS 0x0008
#define EERD   0x0014
#define ICR    0x00C0
#define ITR    0x00C4
#define ICS    0x00C8
#define IMS    0x00D0
#define IMC    0x00D8
#define RCTL   0x0100
#define TCTL   0x0400
#define TIPG   0x0410
#define RDBAL  0x2800
#define RDBAH  0x2804
#define RDLEN  0x2808
#define RDH    0x2810
#define RDT    0x2818
#define TDBAL  0x3800
#define TDBAH  0x3804
#define TDLEN  0x3808
#define TDH    0x3810
#define TDT    0x3818
#define TXDCTL 0x3828
#define MTA    0x5200
#define RAL0   0x5400
#define RAH0   0x5404

#define CTRL_ASDE  (1u << 5)
#define CTRL_SLU   (1u << 6)
#define CTRL_LRST  (1u << 3)
#define CTRL_RST   (1u << 26)
#define CTRL_PHYRST (1u << 31)
#define STATUS_LU  (1u << 1)
#define INT_LSC    (1u << 2)
#define INT_RXDMT0 (1u << 4)
#define INT_RXO    (1u << 6)
#define INT_RXT0   (1u << 7)
#define RCTL_EN    (1u << 1)
#define RCTL_BAM   (1u << 15)
#define RCTL_SECRC (1u << 26)
#define TCTL_EN    (1u << 1)
#define TCTL_PSP   (1u << 3)
#define RAH_AV     (1u << 31)

#define DESC_DD  0x01
#define RXD_EOP  0x02
#define TXD_CMD  (0x01 | 0x02 | 0x08) /* end of packet, insert checksum, report status */

#define RX_COUNT 32 /* a multiple of 8 */
#define TX_COUNT 16
#define BUF_SIZE 2048

struct rx_desc {
    uint64_t addr;
    uint16_t len;
    uint16_t csum;
    uint8_t status;
    uint8_t errors;
    uint16_t special;
} __attribute__((packed));

struct tx_desc {
    uint64_t addr;
    uint16_t len;
    uint8_t cso;
    uint8_t cmd;
    uint8_t status;
    uint8_t css;
    uint16_t special;
} __attribute__((packed));

typedef struct {
    netdev_t net; /* first, so that a netdev_t* is also a card_t* */
    volatile uint8_t* regs;
    uint8_t vector;
    int is_82574;
    volatile struct rx_desc* rx;
    volatile struct tx_desc* tx;
    uint8_t* rx_buf[RX_COUNT];
    uint8_t* tx_buf[TX_COUNT];
    uint32_t rx_next;
    uint32_t tx_next;
} card_t;

static card_t s_cards[MAX_CARDS];
static int s_card_count = 0;

static uint32_t rd(card_t* c, uint32_t reg) { return *(volatile uint32_t*)(c->regs + reg); }
static void wr(card_t* c, uint32_t reg, uint32_t v) { *(volatile uint32_t*)(c->regs + reg) = v; }

static void wait_ticks(uint32_t n) {
    uint32_t start = timer_get_ticks();
    while (timer_get_ticks() - start <= n) asm volatile ("pause");
}

static void receive(card_t* c) {
    /* At most one round, so that a card that never stops cannot hold the interrupt */
    for (int budget = RX_COUNT; budget > 0; budget--) {
        volatile struct rx_desc* d = &c->rx[c->rx_next];
        if (!(d->status & DESC_DD)) return;
        asm volatile ("lfence" ::: "memory");
        uint32_t len = d->len;
        if (d->errors || !(d->status & RXD_EOP) || len > BUF_SIZE) c->net.rx_errors++;
        else netdev_rx(&c->net, c->rx_buf[c->rx_next], len);
        d->status = 0;
        asm volatile ("sfence" ::: "memory");
        wr(c, RDT, c->rx_next);
        c->rx_next = (c->rx_next + 1) % RX_COUNT;
    }
    if (c->rx[c->rx_next].status & DESC_DD) wr(c, ICS, INT_RXT0); /* continue in a new interrupt */
}

static void e1000_irq(struct registers* regs) {
    for (int i = 0; i < s_card_count; i++) {
        card_t* c = &s_cards[i];
        if (c->vector != regs->int_no) continue;
        uint32_t cause = rd(c, ICR);
        if (!cause || cause == 0xFFFFFFFFu) continue; /* another device on the line, or no card */
        wr(c, ICR, cause);
        if (cause & INT_LSC) netdev_set_link(&c->net, rd(c, STATUS) & STATUS_LU);
        if (cause & (INT_RXT0 | INT_RXDMT0 | INT_RXO)) receive(c);
    }
}

static int e1000_send(netdev_t* dev, pbuf_t* pbuf) {
    card_t* c = (card_t*)dev;
    if (!dev || !pbuf || pbuf->len > 1514) return -1;
    if (net_killswitch_active()) {
        dev->tx_dropped++;
        return -1;
    }

    /* Interrupt handlers send too (ACK, ARP), so a mutex would not be enough */
    uint64_t f = irq_save();
    volatile struct tx_desc* d = &c->tx[c->tx_next];
    uint32_t timeout = 500000;
    while (!(d->status & DESC_DD) && --timeout) asm volatile ("pause");
    if (!timeout) {
        dev->tx_errors++;
        irq_restore(f);
        return -1;
    }
    memcpy(c->tx_buf[c->tx_next], pbuf->payload + pbuf->offset, pbuf->len);
    d->len = pbuf->len;
    d->cso = 0;
    d->css = 0;
    d->special = 0;
    d->status = 0;
    d->cmd = TXD_CMD;
    asm volatile ("sfence" ::: "memory");
    c->tx_next = (c->tx_next + 1) % TX_COUNT;
    wr(c, TDT, c->tx_next);
    dev->tx_packets++;
    dev->tx_bytes += pbuf->len;
    irq_restore(f);
    return 0;
}

static int eeprom_word(card_t* c, uint32_t index, uint16_t* out) {
    /* The done bit and the address moved in the 82574L */
    uint32_t done = c->is_82574 ? 1u << 1 : 1u << 4;
    wr(c, EERD, 1u | index << (c->is_82574 ? 2 : 8));
    for (int i = 0; i < 100000; i++) {
        uint32_t v = rd(c, EERD);
        if (v & done) {
            *out = (uint16_t)(v >> 16);
            return 0;
        }
    }
    return -1;
}

static int mac_ok(const uint8_t* m) {
    return !(m[0] & 1) && (m[0] | m[1] | m[2] | m[3] | m[4] | m[5]);
}

static int read_mac(card_t* c) {
    /* The card loads its address from the EEPROM on reset */
    uint32_t lo = rd(c, RAL0), hi = rd(c, RAH0);
    for (int i = 0; i < 4; i++) c->net.mac[i] = (uint8_t)(lo >> (8 * i));
    for (int i = 0; i < 2; i++) c->net.mac[4 + i] = (uint8_t)(hi >> (8 * i));
    if ((hi & RAH_AV) && mac_ok(c->net.mac)) return 0;
    for (uint32_t i = 0; i < 3; i++) {
        uint16_t w;
        if (eeprom_word(c, i, &w) != 0) return -1;
        c->net.mac[2 * i] = (uint8_t)w;
        c->net.mac[2 * i + 1] = (uint8_t)(w >> 8);
    }
    return mac_ok(c->net.mac) ? 0 : -1;
}

/* Every frame holds two buffers. Their physical addresses go to addrs. */
static int alloc_buffers(uint8_t** virt, uint64_t* addrs, int count) {
    for (int i = 0; i < count; i += 2) {
        uint64_t phys = pmm_alloc_frame_low();
        if (!phys) return -1;
        for (int k = 0; k < 2; k++) {
            addrs[i + k] = phys + (uint64_t)k * BUF_SIZE;
            virt[i + k] = (uint8_t*)P2V(addrs[i + k]);
        }
    }
    return 0;
}

static void free_memory(card_t* c, uint64_t ring) {
    for (int i = 0; i < RX_COUNT; i += 2) if (c->rx_buf[i]) pmm_free_frame(V2P(c->rx_buf[i]));
    for (int i = 0; i < TX_COUNT; i += 2) if (c->tx_buf[i]) pmm_free_frame(V2P(c->tx_buf[i]));
    if (ring) pmm_free_frame(ring);
}

static int setup(const pci_device_t* pci, int is_82574) {
    if (s_card_count >= MAX_CARDS) return -1;
    card_t* c = &s_cards[s_card_count];
    memset(c, 0, sizeof(*c));
    c->is_82574 = is_82574;

    if (pci->bar_types[0] != PCI_BAR_MEM || !pci->bars[0] || pci->irq_line == 0 || pci->irq_line > 15) {
        kprintf("[e1000] no usable registers or interrupt line\n");
        return -1;
    }
    uint64_t base = pci->bars[0];
    if ((pci_read_config_dword(pci->bus, pci->dev, pci->func, 0x10) & 6) == 4) base |= (uint64_t)pci->bars[1] << 32;
    pci_enable_bus_master(pci);
    c->regs = ioremap(base, REGS_SIZE, IOMAP_NOCACHE);
    if (!c->regs) return -1;

    wr(c, IMC, 0xFFFFFFFFu);
    wr(c, RCTL, 0);
    wr(c, TCTL, TCTL_PSP);
    rd(c, STATUS);
    wait_ticks(1);
    wr(c, CTRL, rd(c, CTRL) | CTRL_RST);
    wait_ticks(2); /* registers must not be touched right after a reset */
    if (rd(c, CTRL) & CTRL_RST) {
        kprintf("[e1000] reset failed\n");
        return -1;
    }
    wr(c, IMC, 0xFFFFFFFFu);
    rd(c, ICR);
    if (read_mac(c) != 0) {
        kprintf("[e1000] no valid MAC address\n");
        return -1;
    }

    uint64_t rx_addr[RX_COUNT], tx_addr[TX_COUNT];
    uint64_t ring = pmm_alloc_frame_low();
    if (!ring || alloc_buffers(c->rx_buf, rx_addr, RX_COUNT) != 0 || alloc_buffers(c->tx_buf, tx_addr, TX_COUNT) != 0) {
        free_memory(c, ring);
        kprintf("[e1000] out of memory\n");
        return -1;
    }
    memset(P2V(ring), 0, FRAME_SIZE);
    c->rx = (volatile struct rx_desc*)P2V(ring);
    c->tx = (volatile struct tx_desc*)P2V(ring + FRAME_SIZE / 2);
    for (int i = 0; i < RX_COUNT; i++) c->rx[i].addr = rx_addr[i];
    for (int i = 0; i < TX_COUNT; i++) {
        c->tx[i].addr = tx_addr[i];
        c->tx[i].status = DESC_DD; /* free */
    }

    /* Accept frames for our address and broadcasts, nothing else */
    const uint8_t* m = c->net.mac;
    wr(c, RAL0, m[0] | (uint32_t)m[1] << 8 | (uint32_t)m[2] << 16 | (uint32_t)m[3] << 24);
    wr(c, RAH0, m[4] | (uint32_t)m[5] << 8 | RAH_AV);
    for (uint32_t i = 0; i < 128; i++) wr(c, MTA + 4 * i, 0);

    wr(c, TDBAL, (uint32_t)(ring + FRAME_SIZE / 2));
    wr(c, TDBAH, 0);
    wr(c, TDLEN, TX_COUNT * sizeof(struct tx_desc));
    wr(c, TDH, 0);
    wr(c, TDT, 0);
    if (is_82574) wr(c, TXDCTL, rd(c, TXDCTL) | 1u << 22); /* must be set on this chip */
    wr(c, TIPG, 8 | 8 << 10 | 6 << 20);
    wr(c, TCTL, TCTL_EN | TCTL_PSP | 0x0F << 4 | 0x40 << 12);

    wr(c, RDBAL, (uint32_t)ring);
    wr(c, RDBAH, 0);
    wr(c, RDLEN, RX_COUNT * sizeof(struct rx_desc));
    wr(c, RDH, 0);
    wr(c, RDT, RX_COUNT - 1);

    c->net.flags = NETDEV_FLAG_UP;
    if (rd(c, STATUS) & STATUS_LU) c->net.flags |= NETDEV_FLAG_RUNNING;
    c->net.mtu = 1500;
    c->net.send = e1000_send;
    c->vector = (uint8_t)(32 + pci->irq_line);
    netdev_register(&c->net);
    s_card_count++;
    register_interrupt_handler(c->vector, e1000_irq);

    wr(c, CTRL, (rd(c, CTRL) & ~(CTRL_LRST | CTRL_PHYRST)) | CTRL_SLU | CTRL_ASDE);
    wr(c, ITR, 196); /* at most about 20000 interrupts a second */
    wr(c, RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);
    wr(c, IMS, INT_LSC | INT_RXDMT0 | INT_RXO | INT_RXT0);
    /* The link may have come up before its interrupt was enabled */
    netdev_set_link(&c->net, rd(c, STATUS) & STATUS_LU);
    kprintf("[e1000] %s: %04x:%04x MAC %02x:%02x:%02x:%02x:%02x:%02x IRQ %d\n", c->net.name, INTEL, pci->device_id,
            m[0], m[1], m[2], m[3], m[4], m[5], pci->irq_line);
    return 0;
}

static int e1000_init(void) {
    static const uint16_t ids[] = { 0x100E, 0x100F, 0x10D3 }; /* 82540EM, 82545EM, 82574L */
    int found = 0;
    for (int i = 0; i < pci_device_count(); i++) {
        const pci_device_t* pci = pci_get_device(i);
        if (pci->vendor_id != INTEL) continue;
        for (unsigned k = 0; k < sizeof(ids) / sizeof(ids[0]); k++)
            if (pci->device_id == ids[k] && setup(pci, ids[k] == 0x10D3) == 0) found++;
    }
    return found ? 0 : -1;
}
DRIVER_INIT(e1000_init);
