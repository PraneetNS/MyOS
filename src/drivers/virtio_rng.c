/*
 * virtio entropy device. Its bytes are mixed into the pool of the CSPRNG next to the
 * processor's and the timer's: a host that sends known bytes cannot make the output known.
 */
#include "../driver.h"
#include "../pci.h"
#include "../pmm.h"
#include "../paging.h"
#include "../io.h"
#include "../random.h"
#include "../serial.h"
#include "../timer.h"
#include <string.h>

#define REG_GUEST_FEATURES 0x04
#define REG_QUEUE_PFN      0x08
#define REG_QUEUE_SIZE     0x0C
#define REG_QUEUE_SELECT   0x0E
#define REG_QUEUE_NOTIFY   0x10
#define REG_STATUS         0x12

#define SEED_BYTES 64

struct desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

static uint16_t s_io;
static uint16_t s_size;
static volatile uint16_t* s_avail; /* flags, index, ring */
static volatile uint16_t* s_used;  /* flags, index, then pairs of 32-bit numbers: id, length */
static uint16_t s_seen;
static uint8_t* s_buf;

static void request(void) {
    s_avail[2 + s_avail[1] % s_size] = 0;
    asm volatile ("sfence" ::: "memory");
    s_avail[1]++;
    asm volatile ("mfence" ::: "memory");
    outw(s_io + REG_QUEUE_NOTIFY, 0);
}

/* Mixes in what the device has written and asks for more. Returns the number of bytes, 0 when not ready. */
static uint32_t collect(void) {
    uint64_t f = irq_save();
    if (s_used[1] == s_seen) {
        irq_restore(f);
        return 0;
    }
    asm volatile ("lfence" ::: "memory");
    uint32_t len = ((volatile uint32_t*)(s_used + 2))[2 * (s_seen % s_size) + 1];
    s_seen = s_used[1];
    if (len > SEED_BYTES) len = SEED_BYTES;
    random_add_entropy(s_buf, len);
    memset(s_buf, 0, SEED_BYTES);
    request();
    irq_restore(f);
    return len;
}

/* Runs before the CSPRNG takes a new key: the answer to the last request is used, the next one is not waited for */
static void refill(void) {
    collect();
}

static int virtio_rng_init(void) {
    const pci_device_t* pci = pci_find_device(0x1AF4, 0x1005);
    if (!pci) return -1;
    if (pci->bar_types[0] != PCI_BAR_IO || !pci->bars[0]) {
        kprintf("[virtio_rng] no legacy registers\n");
        return -1;
    }
    pci_enable_bus_master(pci);
    s_io = (uint16_t)pci->bars[0];
    outb(s_io + REG_STATUS, 0);
    outb(s_io + REG_STATUS, 1);
    outb(s_io + REG_STATUS, 1 | 2);
    outl(s_io + REG_GUEST_FEATURES, 0);
    outw(s_io + REG_QUEUE_SELECT, 0);
    s_size = inw(s_io + REG_QUEUE_SIZE);
    if (s_size == 0 || s_size > 256 || (s_size & (s_size - 1))) {
        kprintf("[virtio_rng] bad queue size %u\n", s_size);
        return -1;
    }

    /* Descriptors and the available ring, then on a new page the used ring. The buffer sits behind that. */
    uint32_t used = (sizeof(struct desc) * s_size + 2 * (3 + (uint32_t)s_size) + 4095) & ~4095u;
    uint32_t buf = used + 6 + 8 * (uint32_t)s_size + 2;
    uint32_t frames = (buf + SEED_BYTES + FRAME_SIZE - 1) / FRAME_SIZE;
    uint64_t phys = pmm_alloc_contiguous_frames(frames);
    if (!phys) return -1;
    uint8_t* mem = (uint8_t*)P2V(phys);
    memset(mem, 0, frames * FRAME_SIZE);
    struct desc* d = (struct desc*)mem;
    d->addr = phys + buf;
    d->len = SEED_BYTES;
    d->flags = 2; /* the device writes */
    s_avail = (volatile uint16_t*)(mem + sizeof(struct desc) * s_size);
    s_avail[0] = 1; /* no interrupts */
    s_used = (volatile uint16_t*)(mem + used);
    s_buf = mem + buf;
    s_seen = 0;
    outl(s_io + REG_QUEUE_PFN, (uint32_t)(phys >> 12));
    outb(s_io + REG_STATUS, 1 | 2 | 4);

    request();
    uint32_t start = timer_get_ticks(), got = 0;
    while (!(got = collect()) && timer_get_ticks() - start < 50) asm volatile ("pause");
    random_set_source(refill);
    kprintf("[virtio_rng] entropy device, %u bytes mixed in at boot\n", got);
    return 0;
}
DRIVER_INIT(virtio_rng_init);
