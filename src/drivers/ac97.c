/*
 * AC'97 sound (Intel 82801 and compatible): /dev/dsp plays 48 kHz, 16-bit, stereo, little endian.
 * Programs that ask with the OSS ioctls get told that format.
 */
#include "ac97.h"
#include "../driver.h"
#include "../errno.h"
#include "../idt.h"
#include "../io.h"
#include "../kmutex.h"
#include "../paging.h"
#include "../pci.h"
#include "../pmm.h"
#include "../scheduler.h"
#include "../serial.h"
#include "../signal.h"
#include "../timer.h"
#include "../uaccess.h"
#include <string.h>

/* Mixer registers, 16 bits each */
#define MIX_RESET    0x00
#define MIX_MASTER   0x02
#define MIX_PCM      0x18
#define MIX_POWER    0x26

/* Bus master registers of the PCM output, and the global ones */
#define PO_BDBAR 0x10
#define PO_CIV   0x14 /* the buffer it plays */
#define PO_LVI   0x15 /* the last valid buffer */
#define PO_SR    0x16
#define PO_CR    0x1B
#define GLOB_CNT 0x2C
#define GLOB_STA 0x30

#define SR_DCH   0x01 /* stopped */
#define SR_CAUSE 0x1C /* last buffer done, buffer done, FIFO error: cleared by writing 1 */
#define CR_RUN   0x01
#define CR_RESET 0x02
#define CR_IRQS  0x14 /* on every buffer, and on FIFO errors */

#define BUFFERS  32 /* fixed by the hardware */
#define QUEUE    30 /* fewer, so that a full queue and an empty one look different */
#define BUF_SIZE FRAME_SIZE
#define FRAME_BYTES 4 /* left and right sample */

struct buffer {
    uint32_t addr;
    uint16_t samples; /* both channels counted */
    uint16_t flags;
} __attribute__((packed));

static uint16_t s_mixer, s_bus;
static uint8_t s_vector;
static int s_present = 0;
static volatile struct buffer* s_list;
static uint8_t* s_buf[BUFFERS];
static uint32_t s_tail;    /* the buffer that is filled next */
static uint32_t s_queued;  /* buffers the card has not finished */
static int s_running;
static uint8_t s_part[FRAME_BYTES]; /* the start of a sample pair, until the next write brings the rest */
static uint32_t s_part_len;
static kmutex_t s_lock;
static int s_wait;

int ac97_present(void) {
    return s_present;
}

/* Interrupts must be off */
static void update_queue(void) {
    if (!s_queued) return;
    uint32_t left = ((s_tail - 1 - inb(s_bus + PO_CIV)) & (BUFFERS - 1)) + 1;
    /* Stopped at the last buffer. Stopped before it means that the card has yet to notice a new one. */
    if (left == 1 && (inw(s_bus + PO_SR) & SR_DCH)) left = 0;
    if (left < s_queued) s_queued = left;
}

static void ac97_irq(struct registers* regs) {
    (void)regs;
    uint16_t cause = inw(s_bus + PO_SR) & SR_CAUSE;
    if (!cause) return;
    outw(s_bus + PO_SR, cause);
    update_queue();
    scheduler_wake_channel(&s_wait);
}

/* Waits until at most `most` buffers are queued. */
static int wait_queue(uint32_t most, int nonblock) {
    process_t* me = scheduler_current();
    uint32_t start = timer_get_ticks();
    for (;;) {
        uint64_t f = irq_save();
        update_queue();
        if (s_queued <= most) {
            irq_restore(f);
            return 0;
        }
        int err = 0;
        if (nonblock) err = -EAGAIN;
        else if (signal_has_deliverable(me)) err = -EINTR;
        else if (timer_get_ticks() - start > 500) err = -EIO; /* all buffers together last 0.7 s */
        if (err) {
            irq_restore(f);
            return err;
        }
        /* Not only the interrupt: a card that stops working must not leave the program asleep */
        timer_sleep_enqueue(me, timer_get_ticks() + 10);
        scheduler_sleep_channel_irq(&s_wait, f);
        timer_sleep_dequeue(me);
    }
}

static void queue_buffer(uint32_t bytes) {
    uint64_t f = irq_save();
    s_list[s_tail].samples = (uint16_t)(bytes / 2);
    s_list[s_tail].flags = 0x8000; /* interrupt when done */
    asm volatile ("sfence" ::: "memory");
    update_queue();
    outb(s_bus + PO_LVI, (uint8_t)s_tail); /* also lets a card that ran dry continue */
    if (!s_running) {
        outb(s_bus + PO_CR, CR_RUN | CR_IRQS);
        s_running = 1;
    }
    s_tail = (s_tail + 1) % BUFFERS;
    s_queued++;
    irq_restore(f);
}

int ac97_write(const uint8_t* data, uint32_t count, int nonblock) {
    if (!s_present) return -ENODEV;
    if (count > 0x7FFFFFFF) count = 0x7FFFFFFF;
    kmutex_lock(&s_lock);
    uint32_t done = 0;
    int err = 0;
    while (done < count) {
        uint32_t have = s_part_len, take = count - done;
        if (have + take < FRAME_BYTES) {
            memcpy(s_part + have, data + done, take);
            s_part_len += take;
            done += take;
            break;
        }
        /* The lock is not held while waiting, so that others can write or give up */
        kmutex_unlock(&s_lock);
        err = wait_queue(QUEUE - 1, nonblock);
        kmutex_lock(&s_lock);
        if (err) break;
        uint64_t f = irq_save();
        int full = s_queued > QUEUE - 1;
        irq_restore(f);
        if (full || s_part_len != have) continue; /* another writer was faster */

        uint8_t* buf = s_buf[s_tail];
        if (take > BUF_SIZE - have) take = BUF_SIZE - have;
        take = ((have + take) & ~(FRAME_BYTES - 1u)) - have;
        memcpy(buf, s_part, have);
        memcpy(buf + have, data + done, take);
        s_part_len = 0;
        queue_buffer(have + take);
        done += take;
    }
    kmutex_unlock(&s_lock);
    return done ? (int)done : err;
}

short ac97_poll(short events, void** chan_out) {
    if (!s_present) return POLLERR;
    short ready = 0;
    if (events & POLLOUT) {
        uint64_t f = irq_save();
        update_queue();
        if (s_queued < QUEUE) ready = POLLOUT;
        else if (chan_out && !*chan_out) *chan_out = &s_wait;
        irq_restore(f);
    }
    return ready;
}

#define SNDCTL_DSP_RESET    0x5000
#define SNDCTL_DSP_SYNC     0x5001
#define SNDCTL_DSP_SPEED    0xC0045002u
#define SNDCTL_DSP_STEREO   0xC0045003u
#define SNDCTL_DSP_GETBLKSIZE 0xC0045004u
#define SNDCTL_DSP_SETFMT   0xC0045005u
#define SNDCTL_DSP_CHANNELS 0xC0045006u
#define SNDCTL_DSP_GETFMTS  0x8004500Bu
#define AFMT_S16_LE 0x10

int ac97_ioctl(unsigned long req, void* argp) {
    if (!s_present) return -ENODEV;
    int value;
    switch ((uint32_t)req) {
        case SNDCTL_DSP_RESET:
        case SNDCTL_DSP_SYNC:
            return wait_queue(0, 0);
        case SNDCTL_DSP_SPEED: value = 48000; break;
        case SNDCTL_DSP_STEREO: value = 1; break;
        case SNDCTL_DSP_GETBLKSIZE: value = BUF_SIZE; break;
        case SNDCTL_DSP_SETFMT:
        case SNDCTL_DSP_GETFMTS: value = AFMT_S16_LE; break;
        case SNDCTL_DSP_CHANNELS: value = 2; break;
        default: return -EINVAL;
    }
    return copy_to_user(argp, &value, sizeof(value)) == 0 ? 0 : -EFAULT;
}

static int wait_for(uint16_t port, uint32_t mask, uint32_t want, uint32_t ticks) {
    uint32_t start = timer_get_ticks();
    while ((inl(port) & mask) != want) {
        if (timer_get_ticks() - start > ticks) return -1;
    }
    return 0;
}

static int ac97_init(void) {
    /* 82801AA, AB, ICH2, ICH3, ICH4, ICH5, ICH6 */
    static const uint16_t ids[] = { 0x2415, 0x2425, 0x2445, 0x2485, 0x24C5, 0x24D5, 0x266E };
    const pci_device_t* pci = NULL;
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]) && !pci; i++) pci = pci_find_device(0x8086, ids[i]);
    if (!pci) return -1;
    if (pci->device_id == 0x24C5 || pci->device_id == 0x24D5 || pci->device_id == 0x266E) {
        /* From ICH4 on the port registers are off by default */
        pci_write_config_byte(pci->bus, pci->dev, pci->func, 0x41, 1);
    }
    uint32_t bar0 = pci_read_config_dword(pci->bus, pci->dev, pci->func, 0x10);
    uint32_t bar1 = pci_read_config_dword(pci->bus, pci->dev, pci->func, 0x14);
    if (!(bar0 & 1) || !(bar1 & 1) || !(bar0 & 0xFFFC) || !(bar1 & 0xFFFC) || pci->irq_line == 0 || pci->irq_line > 15) {
        kprintf("[ac97] no usable registers or interrupt line\n");
        return -1;
    }
    s_mixer = (uint16_t)(bar0 & 0xFFFC);
    s_bus = (uint16_t)(bar1 & 0xFFFC);
    pci_enable_bus_master(pci);

    outl(s_bus + GLOB_CNT, 2); /* out of reset, stereo, no interrupts of the codec */
    if (wait_for(s_bus + GLOB_STA, 1u << 8, 1u << 8, 100) != 0) {
        kprintf("[ac97] codec does not answer\n");
        return -1;
    }
    outw(s_mixer + MIX_RESET, 0);
    outw(s_mixer + MIX_POWER, 0);
    outw(s_mixer + MIX_MASTER, 0);     /* full volume */
    outw(s_mixer + MIX_PCM, 0x0808);   /* 0 dB; smaller values amplify */

    outb(s_bus + PO_CR, CR_RESET);
    uint32_t start = timer_get_ticks();
    while (inb(s_bus + PO_CR) & CR_RESET) {
        if (timer_get_ticks() - start > 10) {
            kprintf("[ac97] reset failed\n");
            return -1;
        }
    }

    uint64_t list = pmm_alloc_frame_low();
    if (!list) return -1;
    memset(P2V(list), 0, FRAME_SIZE);
    s_list = (volatile struct buffer*)P2V(list);
    for (int i = 0; i < BUFFERS; i++) {
        uint64_t phys = pmm_alloc_frame_low();
        if (!phys) {
            while (i-- > 0) pmm_free_frame(s_list[i].addr);
            pmm_free_frame(list);
            kprintf("[ac97] out of memory\n");
            return -1;
        }
        s_list[i].addr = (uint32_t)phys;
        s_buf[i] = (uint8_t*)P2V(phys);
    }
    outl(s_bus + PO_BDBAR, (uint32_t)list);
    outw(s_bus + PO_SR, SR_CAUSE);

    kmutex_init(&s_lock, "ac97");
    s_vector = (uint8_t)(32 + pci->irq_line);
    register_interrupt_handler(s_vector, ac97_irq);
    s_present = 1;
    kprintf("[ac97] /dev/dsp: 48 kHz, 16-bit stereo, IRQ %d\n", pci->irq_line);
    return 0;
}
DRIVER_INIT(ac97_init);
