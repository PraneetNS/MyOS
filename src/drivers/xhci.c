/* xHCI host controller (USB 1 to 3). Everything the controller writes is checked before use. */
#include "usb.h"
#include "driver.h"
#include "errno.h"
#include "idt.h"
#include "io.h"
#include "ioremap.h"
#include "kheap.h"
#include "paging.h"
#include "pci.h"
#include "pmm.h"
#include "scheduler.h"
#include "serial.h"
#include "timer.h"
#include <string.h>

typedef struct xhci_trb {
    uint64_t param;
    uint32_t status;
    uint32_t control;
} xhci_trb_t;

/* Operational registers */
#define USBCMD   0x00
#define USBSTS   0x04
#define PAGESIZE 0x08
#define CRCR     0x18
#define DCBAAP   0x30
#define CONFIG   0x38
#define PORTSC(p) (0x400u + 0x10u * ((p) - 1u))

#define CMD_RUN   (1u << 0)
#define CMD_RESET (1u << 1)
#define CMD_INTE  (1u << 2)
#define STS_HALT  (1u << 0)
#define STS_HSE   (1u << 2)
#define STS_EINT  (1u << 3)
#define STS_CNR   (1u << 11)
#define STS_HCE   (1u << 12)

#define PORT_CCS     (1u << 0)
#define PORT_PED     (1u << 1)
#define PORT_PR      (1u << 4)
#define PORT_PP      (1u << 9)
#define PORT_CSC     (1u << 17)
#define PORT_PRC     (1u << 21)
#define PORT_CHANGES (0x7Fu << 17)
#define PORT_KEEP    (PORT_PP | 0x0E00C000u) /* bits to write back unchanged: power, indicator, wake */

/* Interrupter 0, relative to the runtime registers */
#define IMAN   0x20
#define IMOD   0x24
#define ERSTSZ 0x28
#define ERSTBA 0x30
#define ERDP   0x38

#define TRB_TYPE(t)      ((uint32_t)(t) << 10)
#define TRB_NORMAL       1
#define TRB_SETUP        2
#define TRB_DATA         3
#define TRB_STATUS       4
#define TRB_LINK         6
#define TRB_ENABLE_SLOT  9
#define TRB_DISABLE_SLOT 10
#define TRB_ADDRESS      11
#define TRB_CONFIGURE    12
#define TRB_EVALUATE     13
#define TRB_RESET_EP     14
#define TRB_STOP_EP      15
#define TRB_SET_DEQUEUE  16
#define TRB_NOOP_CMD     23
#define TRB_EV_TRANSFER  32
#define TRB_EV_COMMAND   33
#define TRB_EV_PORT      34

#define TRB_CYCLE (1u << 0)
#define TRB_TC    (1u << 1) /* link: toggle the cycle bit */
#define TRB_ISP   (1u << 2)
#define TRB_IOC   (1u << 5)
#define TRB_IDT   (1u << 6)
#define TRB_IN    (1u << 16)

#define CC_SUCCESS 1
#define CC_STALL   6
#define CC_SHORT   13

#define EVENTS       256
#define CMD_TRBS     64
#define EP_TRBS      32
#define EP_RING_SIZE (EP_TRBS * 16)
#define CTX_BYTES    2048 /* 32 contexts of up to 64 bytes */

#define CMD_TIMEOUT  500  /* ticks of 10 ms */
#define CTRL_TIMEOUT 500

typedef struct xhci {
    volatile uint8_t* cap;
    volatile uint8_t* op;
    volatile uint8_t* rt;
    volatile uint32_t* db;
    uint32_t ctx_size;
    uint32_t slots;
    uint32_t ports;

    uint8_t* page;              /* DCBAA, command ring, event ring table */
    volatile xhci_trb_t* cmd_ring;
    volatile xhci_trb_t* events;
    uint8_t* input;             /* input context, used under cmd_lock */
    uint32_t cmd_next, cmd_cycle, ev_next, ev_cycle;

    kmutex_t cmd_lock;
    uint64_t cmd_trb;
    volatile int cmd_done;
    uint32_t cmd_code, cmd_slot;

    volatile int dead;          /* hardware failure: nothing works any more */
    uint32_t port_pending[8];   /* one bit for each port */
    uint32_t port_seen[8];      /* looked at since the start */
    int use_polling;            /* interrupts do not arrive */
    volatile int irq_events;    /* the interrupt handler ran for us since the last check */
    int polled_events, missed;
    usb_device_t* dev[XHCI_SLOTS + 1];
    struct xhci* next;
} xhci_t;

static xhci_t* s_controllers;

static uint32_t rd(volatile uint8_t* base, uint32_t reg) { return *(volatile uint32_t*)(base + reg); }
static void wr(volatile uint8_t* base, uint32_t reg, uint32_t v) { *(volatile uint32_t*)(base + reg) = v; }
static void wr64(volatile uint8_t* base, uint32_t reg, uint64_t v) {
    wr(base, reg, (uint32_t)v);
    wr(base, reg + 4, (uint32_t)(v >> 32));
}

static uint8_t* dma_page(void) {
    uint64_t f = pmm_alloc_frame_low();
    if (!f) return 0;
    memset(P2V(f), 0, FRAME_SIZE);
    return P2V(f);
}

static void dma_free(uint8_t* page) {
    if (page) pmm_free_frame(V2P(page));
}

/* ---- rings --------------------------------------------------------------- */

static void ring_init(volatile xhci_trb_t* ring, uint64_t phys, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        ring[i].param = 0;
        ring[i].status = 0;
        ring[i].control = 0;
    }
    ring[count - 1].param = phys;
}

/* Returns the physical address of the entry */
static uint64_t ring_push(volatile xhci_trb_t* ring, uint64_t phys, uint32_t count, uint32_t* next, uint32_t* cycle,
                          uint64_t param, uint32_t status, uint32_t control) {
    uint32_t at = *next;
    ring[at].param = param;
    ring[at].status = status;
    asm volatile ("" ::: "memory"); /* x86 keeps stores in order; the cycle bit goes last */
    ring[at].control = control | *cycle;
    if (++*next == count - 1) {
        ring[count - 1].control = TRB_TYPE(TRB_LINK) | TRB_TC | *cycle;
        *next = 0;
        *cycle ^= 1;
    }
    return phys + at * 16ULL;
}

static uint64_t ep_push(usb_endpoint_t* ep, uint64_t param, uint32_t status, uint32_t control) {
    uint32_t next = ep->next, cycle = ep->cycle;
    uint64_t trb = ring_push(ep->ring, ep->ring_phys, EP_TRBS, &next, &cycle, param, status, control);
    ep->next = (uint8_t)next;
    ep->cycle = (uint8_t)cycle;
    return trb;
}

static void ep_ring_init(usb_device_t* dev, usb_endpoint_t* ep, int index) {
    ep->ring = (volatile xhci_trb_t*)(dev->ctx_page + CTX_BYTES + index * EP_RING_SIZE);
    ep->ring_phys = V2P(ep->ring);
    ep->next = 0;
    ep->cycle = 1;
    ring_init(ep->ring, ep->ring_phys, EP_TRBS);
}

/* ---- events (interrupts off) --------------------------------------------- */

static void ep_finish(usb_endpoint_t* ep, int status) {
    ep->busy = 0;
    ep->status = status;
    ep->done = 1;
    scheduler_wake_channel((void*)&ep->done);
    scheduler_request_preempt();
}

void xhci_mark_gone(usb_device_t* dev) {
    uint64_t f = irq_save();
    dev->gone = 1;
    if (dev->ep0.busy) ep_finish(&dev->ep0, -ENODEV);
    for (int i = 0; i < USB_MAX_EPS; i++)
        if (dev->ep[i].busy) ep_finish(&dev->ep[i], -ENODEV);
    irq_restore(f);
}

static void hc_die(xhci_t* hc, const char* why) {
    uint64_t f = irq_save();
    if (!hc->dead) {
        hc->dead = 1;
        kprintf("[xhci] controller failed: %s\n", why);
        wr(hc->op, USBCMD, 0);
        for (int i = 1; i <= XHCI_SLOTS; i++)
            if (hc->dev[i]) xhci_mark_gone(hc->dev[i]);
        hc->cmd_done = 1;
        scheduler_wake_channel((void*)&hc->cmd_done);
        usb_wake_thread();
    }
    irq_restore(f);
}

static void push_int(usb_device_t* dev, usb_endpoint_t* ep) {
    ep->len = ep->mps < USB_INT_MAX ? ep->mps : USB_INT_MAX;
    ep->data_trb = 0;
    ep->done = 0;
    ep->busy = 1;
    ep->last_trb = ep_push(ep, V2P(ep->buf), ep->len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    dev->hc->db[dev->slot] = ep->dci;
}

static void transfer_event(xhci_t* hc, uint64_t trb, uint32_t status, uint32_t control) {
    uint32_t slot = control >> 24, dci = (control >> 16) & 31, code = status >> 24, left = status & 0xFFFFFF;
    usb_device_t* dev = slot >= 1 && slot <= XHCI_SLOTS ? hc->dev[slot] : 0;
    if (!dev || dev->gone) return;
    usb_endpoint_t* ep = dci == 1 ? &dev->ep0 : 0;
    for (int i = 0; i < dev->nep && !ep; i++)
        if (dev->ep[i].dci == dci) ep = &dev->ep[i];
    if (!ep || !ep->busy) return;
    if (trb != ep->last_trb && (ep->data_trb == 0 || trb != ep->data_trb)) {
        /* A failed control transfer may name its setup entry. Anything else is an old, cancelled transfer. */
        if (ep != &dev->ep0 || code == CC_SUCCESS || code == CC_SHORT || (code >= 26 && code <= 28)) return;
    }
    if (left > ep->len) left = ep->len;

    if (code == CC_SHORT && trb == ep->data_trb) {
        ep->actual = ep->len - left; /* the status stage still follows */
        return;
    }
    if (code != CC_SUCCESS && code != CC_SHORT) {
        if (ep->complete) {
            ep->busy = 0;
            ep->broken = 1;
            ep->status = code == CC_STALL ? -EPIPE : -EIO;
            usb_wake_thread();
        } else {
            ep_finish(ep, code == CC_STALL ? -EPIPE : -EIO);
        }
        return;
    }
    if (ep->data_trb == 0) ep->actual = ep->len - left;
    if (ep->complete) {
        ep->errors = 0;
        ep->busy = 0;
        ep->complete(dev, ep->ctx, ep->buf, ep->actual);
        push_int(dev, ep);
    } else {
        ep_finish(ep, 0);
    }
}

static void port_event(xhci_t* hc, uint32_t port) {
    if (port == 0 || port > hc->ports) return;
    uint32_t sc = rd(hc->op, PORTSC(port));
    if (!(sc & PORT_CCS) || (sc & PORT_CSC)) {
        /* Fail running transfers now; the thread cleans up */
        for (int i = 1; i <= XHCI_SLOTS; i++)
            if (hc->dev[i] && hc->dev[i]->root_port == port) xhci_mark_gone(hc->dev[i]);
    }
    hc->port_pending[port / 32] |= 1u << (port % 32);
    usb_wake_thread();
}

static int handle_events(xhci_t* hc) {
    int n = 0;
    while (n < EVENTS) { /* the rest, if any, raises the interrupt again */
        volatile xhci_trb_t* e = &hc->events[hc->ev_next];
        uint32_t control = e->control;
        if ((control & TRB_CYCLE) != hc->ev_cycle) break;
        asm volatile ("lfence" ::: "memory");
        uint64_t param = e->param;
        uint32_t status = e->status;
        if (++hc->ev_next == EVENTS) {
            hc->ev_next = 0;
            hc->ev_cycle ^= 1;
        }
        n++;
        switch ((control >> 10) & 63) {
        case TRB_EV_TRANSFER:
            transfer_event(hc, param, status, control);
            break;
        case TRB_EV_COMMAND:
            if (param != hc->cmd_trb || hc->cmd_done) break;
            hc->cmd_code = status >> 24;
            hc->cmd_slot = control >> 24;
            hc->cmd_done = 1;
            scheduler_wake_channel((void*)&hc->cmd_done);
            scheduler_request_preempt();
            break;
        case TRB_EV_PORT:
            port_event(hc, (uint32_t)(param >> 24) & 0xFF);
            break;
        }
    }
    if (n) wr64(hc->rt, ERDP, V2P(&hc->events[hc->ev_next]) | (1u << 3));
    return n;
}

static int check_alive(xhci_t* hc) {
    if (hc->dead) return 0;
    uint32_t sts = rd(hc->op, USBSTS);
    if (sts == 0xFFFFFFFF) hc_die(hc, "it is not on the bus any more");
    else if (sts & (STS_HSE | STS_HCE)) hc_die(hc, "internal error");
    return !hc->dead;
}

void xhci_poll(xhci_t* hc) {
    uint64_t f = irq_save();
    if (check_alive(hc)) hc->polled_events += handle_events(hc);
    irq_restore(f);
}

static void xhci_irq(struct registers* regs) {
    (void)regs;
    for (xhci_t* hc = s_controllers; hc; hc = hc->next) {
        if (hc->dead) continue;
        uint32_t iman = rd(hc->rt, IMAN);
        if (!(iman & 1)) continue; /* another device on this line */
        if (!check_alive(hc)) continue;
        wr(hc->op, USBSTS, STS_EINT);
        wr(hc->rt, IMAN, 3); /* clear pending, keep enabled */
        hc->irq_events = 1;
        handle_events(hc);
    }
}

/* ---- commands ------------------------------------------------------------ */

/* cmd_lock is held. Returns 0 or a negative errno. */
static int command(xhci_t* hc, uint64_t param, uint32_t control) {
    uint64_t f = irq_save();
    if (hc->dead) {
        irq_restore(f);
        return -ENODEV;
    }
    hc->cmd_done = 0;
    hc->cmd_code = 0;
    hc->cmd_trb = ring_push(hc->cmd_ring, V2P(hc->cmd_ring), CMD_TRBS, &hc->cmd_next, &hc->cmd_cycle, param, 0, control);
    hc->db[0] = 0;
    irq_restore(f);
    if (!usb_wait(hc, &hc->cmd_done, CMD_TIMEOUT)) hc_die(hc, "a command got no answer");
    if (hc->dead) return -ENODEV;
    return hc->cmd_code == CC_SUCCESS ? 0 : -EIO;
}

static void lock_commands(xhci_t* hc) {
    kmutex_lock(&hc->cmd_lock);
    kmutex_begin_long_op(&hc->cmd_lock);
}

static int locked_command(xhci_t* hc, uint64_t param, uint32_t control) {
    lock_commands(hc);
    int rc = command(hc, param, control);
    kmutex_unlock(&hc->cmd_lock);
    return rc;
}

static uint32_t* in_ctx(xhci_t* hc, int index) { return (uint32_t*)(hc->input + index * hc->ctx_size); }
static volatile uint32_t* out_ctx(usb_device_t* dev, int index) {
    return (volatile uint32_t*)(dev->ctx_page + index * dev->hc->ctx_size);
}

/* Fill the input context with the current slot context. cmd_lock is held. */
static uint32_t* begin_input(usb_device_t* dev, uint32_t add) {
    memset(dev->hc->input, 0, FRAME_SIZE);
    in_ctx(dev->hc, 0)[1] = add;
    uint32_t* slot = in_ctx(dev->hc, 1);
    for (int i = 0; i < 4; i++) slot[i] = out_ctx(dev, 0)[i];
    return slot;
}

static void fill_ep(xhci_t* hc, usb_endpoint_t* ep, uint32_t kind, uint32_t interval, uint32_t average) {
    uint32_t* c = in_ctx(hc, ep->dci + 1);
    c[0] = interval << 16;
    c[1] = 3u << 1 | kind << 3 | (uint32_t)ep->burst << 8 | (uint32_t)ep->mps << 16; /* 3 retries */
    c[2] = (uint32_t)ep->ring_phys | 1;
    c[3] = (uint32_t)(ep->ring_phys >> 32);
    c[4] = average | (ep->type == USB_EP_INT ? (uint32_t)ep->mps * (ep->burst + 1u) << 16 : 0);
}

int xhci_address(usb_device_t* dev) {
    xhci_t* hc = dev->hc;
    dev->ctx_page = dma_page();
    dev->buf_page = dma_page();
    if (!dev->ctx_page || !dev->buf_page) return -ENOMEM;
    lock_commands(hc);
    int rc = command(hc, 0, TRB_TYPE(TRB_ENABLE_SLOT));
    if (rc != 0) goto out;
    if (hc->cmd_slot == 0 || hc->cmd_slot > hc->slots || hc->dev[hc->cmd_slot]) {
        rc = -EIO;
        goto out;
    }
    dev->slot = (uint8_t)hc->cmd_slot;
    ((volatile uint64_t*)hc->page)[dev->slot] = V2P(dev->ctx_page);

    memset(hc->input, 0, FRAME_SIZE);
    in_ctx(hc, 0)[1] = 3; /* slot and endpoint 0 */
    uint32_t* slot = in_ctx(hc, 1);
    slot[0] = (dev->parent ? dev->port : 0) | (uint32_t)dev->speed << 20 | 1u << 27;
    slot[1] = (uint32_t)dev->root_port << 16;
    if (dev->parent && dev->parent->speed == USB_SPEED_HIGH && dev->speed < USB_SPEED_HIGH)
        slot[2] = dev->parent->slot | (uint32_t)dev->port << 8; /* the hub translates to high speed */
    dev->ep0.dci = 1;
    dev->ep0.mps = dev->speed >= USB_SPEED_SUPER ? 512 : dev->speed == USB_SPEED_HIGH ? 64 : 8;
    ep_ring_init(dev, &dev->ep0, 0);
    fill_ep(hc, &dev->ep0, 4, 0, 8);

    uint64_t f = irq_save();
    hc->dev[dev->slot] = dev;
    irq_restore(f);
    rc = command(hc, V2P(hc->input), TRB_TYPE(TRB_ADDRESS) | (uint32_t)dev->slot << 24);
out:
    kmutex_unlock(&hc->cmd_lock);
    return rc;
}

int xhci_update_mps0(usb_device_t* dev) {
    xhci_t* hc = dev->hc;
    lock_commands(hc);
    memset(hc->input, 0, FRAME_SIZE);
    in_ctx(hc, 0)[1] = 2;
    fill_ep(hc, &dev->ep0, 4, 0, 8);
    int rc = command(hc, V2P(hc->input), TRB_TYPE(TRB_EVALUATE) | (uint32_t)dev->slot << 24);
    kmutex_unlock(&hc->cmd_lock);
    return rc;
}

static uint32_t int_interval(const usb_device_t* dev, const usb_endpoint_t* ep) {
    uint32_t v = ep->interval ? ep->interval : 1;
    if (dev->speed >= USB_SPEED_HIGH) return v > 16 ? 15 : v - 1; /* 2^(v-1) units of 125 us */
    uint32_t n = 3; /* milliseconds, rounded down to a power of two */
    while (n < 10 && (2u << n) <= v * 8) n++;
    return n;
}

static int configure_ep(usb_device_t* dev, usb_endpoint_t* ep, int again) {
    xhci_t* hc = dev->hc;
    int in = ep->addr >> 7, index = (int)(ep - dev->ep);
    ep->dci = (uint8_t)((ep->addr & 15) * 2 + in);
    ep->buf = dev->buf_page + USB_BUF_INT + index * USB_INT_MAX;
    ep_ring_init(dev, ep, index + 1);
    lock_commands(hc);
    uint32_t* slot = begin_input(dev, 1u | 1u << ep->dci);
    if (again) in_ctx(hc, 0)[0] = 1u << ep->dci; /* drop and add: the data toggle starts at 0 */
    if ((slot[0] >> 27) < ep->dci) slot[0] = (slot[0] & 0x07FFFFFF) | (uint32_t)ep->dci << 27;
    fill_ep(hc, ep, ep->type + (in ? 4u : 0), ep->type == USB_EP_INT ? int_interval(dev, ep) : 0,
            ep->type == USB_EP_INT ? ep->mps : 3072);
    int rc = command(hc, V2P(hc->input), TRB_TYPE(TRB_CONFIGURE) | (uint32_t)dev->slot << 24);
    kmutex_unlock(&hc->cmd_lock);
    return rc;
}

int xhci_open_ep(usb_device_t* dev, usb_endpoint_t* ep) { return configure_ep(dev, ep, 0); }

int xhci_set_hub(usb_device_t* dev, uint8_t ports, uint8_t think_time) {
    xhci_t* hc = dev->hc;
    lock_commands(hc);
    uint32_t* slot = begin_input(dev, 1);
    slot[0] |= 1u << 26;
    slot[1] = (slot[1] & 0x00FFFFFF) | (uint32_t)ports << 24;
    if (dev->speed == USB_SPEED_HIGH) slot[2] = (slot[2] & ~(3u << 16)) | (uint32_t)(think_time & 3) << 16;
    int rc = command(hc, V2P(hc->input), TRB_TYPE(TRB_CONFIGURE) | (uint32_t)dev->slot << 24);
    kmutex_unlock(&hc->cmd_lock);
    return rc;
}

/* Make an endpoint usable after an error or a timeout, and forget its transfer */
int xhci_reset_ep(usb_device_t* dev, usb_endpoint_t* ep) {
    uint32_t target = (uint32_t)dev->slot << 24 | (uint32_t)ep->dci << 16;
    int rc = -EIO;
    ep->busy = 0;
    for (int i = 0; i < 2 && rc != 0 && !dev->gone; i++) { /* it can halt while we stop it */
        uint32_t state = out_ctx(dev, ep->dci)[0] & 7;
        if (state == 1) locked_command(dev->hc, 0, TRB_TYPE(TRB_STOP_EP) | target);
        else if (state == 2) locked_command(dev->hc, 0, TRB_TYPE(TRB_RESET_EP) | target);
        rc = locked_command(dev->hc, (ep->ring_phys + ep->next * 16ULL) | ep->cycle, TRB_TYPE(TRB_SET_DEQUEUE) | target);
    }
    return dev->gone ? -ENODEV : rc;
}

/* Start over, with the data toggle at 0 as after CLEAR_FEATURE(ENDPOINT_HALT) in the device */
int xhci_reopen_ep(usb_device_t* dev, usb_endpoint_t* ep) {
    int rc = xhci_reset_ep(dev, ep); /* stops it */
    return rc != 0 ? rc : configure_ep(dev, ep, 1);
}

void xhci_free(usb_device_t* dev) {
    xhci_t* hc = dev->hc;
    int idle = 1; /* does the controller let go of the memory? */
    if (dev->slot) {
        idle = locked_command(hc, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (uint32_t)dev->slot << 24) == 0 ||
               (rd(hc->op, USBSTS) & STS_HALT) != 0;
        uint64_t f = irq_save();
        if (hc->dev[dev->slot] == dev) hc->dev[dev->slot] = 0;
        irq_restore(f);
        if (idle) ((volatile uint64_t*)hc->page)[dev->slot] = 0;
    }
    if (idle) {
        dma_free(dev->ctx_page);
        dma_free(dev->buf_page);
    } else {
        kprintf("[xhci] slot %d does not stop, its memory stays reserved\n", dev->slot);
    }
}

usb_device_t* xhci_device_at(xhci_t* hc, int index) {
    return index >= 1 && index <= XHCI_SLOTS ? hc->dev[index] : 0;
}

/* ---- transfers ----------------------------------------------------------- */

static int finish_wait(usb_device_t* dev, usb_endpoint_t* ep, uint32_t ticks) {
    int rc = usb_wait(dev->hc, &ep->done, ticks) ? ep->status : -ETIMEDOUT;
    if (rc != 0 && !dev->gone && xhci_reset_ep(dev, ep) == -EIO) {
        /* The hardware may still own the buffers, so nothing may use this device again */
        kprintf("[xhci] endpoint %02x of slot %d cannot be stopped\n", ep->addr, dev->slot);
        xhci_mark_gone(dev);
    }
    if (dev->gone) return -ENODEV;
    return rc != 0 ? rc : (int)ep->actual;
}

/* The data is in buf_page at USB_BUF_CTRL. The caller holds ctrl_lock. */
int xhci_control(usb_device_t* dev, uint64_t setup, uint16_t len, int in) {
    usb_endpoint_t* ep = &dev->ep0;
    uint64_t f = irq_save();
    if (dev->gone) {
        irq_restore(f);
        return -ENODEV;
    }
    ep->len = ep->actual = len;
    ep->data_trb = 0;
    ep->done = 0;
    ep->busy = 1;
    ep_push(ep, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | (len ? (in ? 3u : 2u) << 16 : 0));
    if (len) ep->data_trb = ep_push(ep, V2P(dev->buf_page + USB_BUF_CTRL), len, TRB_TYPE(TRB_DATA) | TRB_ISP | (in ? TRB_IN : 0));
    ep->last_trb = ep_push(ep, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | (len && in ? 0 : TRB_IN));
    if (!len) ep->data_trb = ~0ULL; /* so that the status stage does not count as data */
    dev->hc->db[dev->slot] = 1;
    irq_restore(f);
    return finish_wait(dev, ep, CTRL_TIMEOUT);
}

/* One buffer that does not cross a 64 KB boundary */
int xhci_bulk(usb_device_t* dev, usb_endpoint_t* ep, uint64_t phys, uint32_t len, uint32_t ticks) {
    uint64_t f = irq_save();
    if (dev->gone) {
        irq_restore(f);
        return -ENODEV;
    }
    ep->len = len;
    ep->actual = 0;
    ep->data_trb = 0;
    ep->done = 0;
    ep->busy = 1;
    ep->last_trb = ep_push(ep, phys, len, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    dev->hc->db[dev->slot] = ep->dci;
    irq_restore(f);
    return finish_wait(dev, ep, ticks);
}

int xhci_start_int(usb_device_t* dev, usb_endpoint_t* ep) {
    uint64_t f = irq_save();
    int rc = dev->gone ? -ENODEV : 0;
    if (rc == 0 && !ep->busy) push_int(dev, ep);
    irq_restore(f);
    return rc;
}

/* ---- root ports ---------------------------------------------------------- */

static int reset_port(xhci_t* hc, uint32_t port) {
    uint32_t sc = rd(hc->op, PORTSC(port));
    wr(hc->op, PORTSC(port), (sc & PORT_KEEP) | PORT_PR);
    for (int i = 0; i < 80 && !hc->dead; i++) {
        usb_msleep(10);
        sc = rd(hc->op, PORTSC(port));
        if (!(sc & PORT_CCS)) return -ENODEV;
        if ((sc & PORT_PRC) && !(sc & PORT_PR)) {
            wr(hc->op, PORTSC(port), (sc & PORT_KEEP) | PORT_PRC);
            usb_msleep(10); /* reset recovery */
            return sc & PORT_PED ? 0 : -EIO;
        }
    }
    return -ETIMEDOUT;
}

static void check_port(xhci_t* hc, uint32_t port) {
    int changed = 0;
    uint32_t sc = rd(hc->op, PORTSC(port));
    if (sc & PORT_CHANGES) {
        changed = (sc & PORT_CSC) != 0;
        wr(hc->op, PORTSC(port), (sc & PORT_KEEP) | (sc & PORT_CHANGES));
        sc = rd(hc->op, PORTSC(port));
    }
    if (!(hc->port_seen[port / 32] & (1u << (port % 32)))) changed = 1;
    hc->port_seen[port / 32] |= 1u << (port % 32);
    for (int i = 1; i <= XHCI_SLOTS; i++) {
        usb_device_t* d = hc->dev[i];
        if (d && !d->parent && d->root_port == port && (changed || !(sc & PORT_CCS) || d->gone)) usb_disconnect(d);
    }
    if (!changed || !(sc & PORT_CCS)) return;

    usb_msleep(100); /* the plug bounces */
    for (int attempt = 0; attempt < 3 && !hc->dead; attempt++) {
        sc = rd(hc->op, PORTSC(port));
        if (!(sc & PORT_CCS)) return;
        /* USB 3 ports enable themselves */
        if ((attempt > 0 || !(sc & PORT_PED)) && reset_port(hc, port) != 0) continue;
        uint32_t speed = (rd(hc->op, PORTSC(port)) >> 10) & 15;
        if (speed == 0) continue;
        if (usb_new_device(hc, 0, (uint8_t)port, 0, (uint8_t)speed)) return;
    }
    kprintf("[usb] port %u: the device does not answer correctly\n", port);
}

static void recover_int_eps(xhci_t* hc) {
    for (int i = 1; i <= XHCI_SLOTS; i++) {
        usb_device_t* dev = hc->dev[i];
        for (int n = 0; dev && !dev->gone && n < dev->nep; n++) {
            usb_endpoint_t* ep = &dev->ep[n];
            if (!ep->broken) continue;
            ep->broken = 0;
            if (++ep->errors > 5) {
                kprintf("[usb] slot %d: endpoint %02x fails repeatedly, given up\n", dev->slot, ep->addr);
                continue;
            }
            int stalled = ep->status == -EPIPE;
            usb_msleep(20);
            if (xhci_reset_ep(dev, ep) != 0) continue;
            if (stalled) usb_clear_halt(dev, ep);
            xhci_start_int(dev, ep);
        }
    }
}

int xhci_service(xhci_t* hc) {
    /* Notice when interrupts do not arrive, for example because the firmware gave a wrong line */
    xhci_poll(hc);
    uint64_t f = irq_save();
    if (hc->irq_events) hc->missed = 0;
    else if (hc->polled_events) hc->missed++;
    hc->irq_events = hc->polled_events = 0;
    irq_restore(f);
    if (hc->missed >= 5 && !hc->use_polling) {
        hc->use_polling = 1;
        wr(hc->op, USBCMD, CMD_RUN);
        kprintf("[xhci] no interrupts, polling instead\n");
    }
    if (hc->dead) {
        for (int i = 1; i <= XHCI_SLOTS; i++)
            if (hc->dev[i] && !hc->dev[i]->parent) usb_disconnect(hc->dev[i]);
        return 0;
    }
    for (uint32_t port = 1; port <= hc->ports; port++) {
        uint32_t bit = 1u << (port % 32);
        f = irq_save();
        int pending = (hc->port_pending[port / 32] & bit) != 0;
        hc->port_pending[port / 32] &= ~bit;
        irq_restore(f);
        if (!pending) continue;
        check_port(hc, port);
        /* Changes during the work above may not have raised a new event */
        if (!hc->dead && (rd(hc->op, PORTSC(port)) & PORT_CHANGES)) {
            f = irq_save();
            hc->port_pending[port / 32] |= bit;
            irq_restore(f);
            usb_wake_thread();
        }
    }
    recover_int_eps(hc);
    return hc->use_polling;
}

/* ---- start --------------------------------------------------------------- */

static int wait_reg(volatile uint8_t* base, uint32_t reg, uint32_t mask, uint32_t want, uint32_t ticks) {
    uint32_t start = timer_get_ticks();
    while ((rd(base, reg) & mask) != want) {
        if (timer_get_ticks() - start > ticks) return -ETIMEDOUT;
        asm volatile ("pause");
    }
    return 0;
}

/* Take the controller from the firmware, which may use it for a USB keyboard */
static void take_ownership(xhci_t* hc, uint32_t hccparams, uint32_t mapped) {
    uint32_t at = (hccparams >> 16) * 4;
    for (int i = 0; i < 64 && at != 0 && at + 8 <= mapped; i++) {
        uint32_t v = rd(hc->cap, at);
        if ((v & 0xFF) == 1) {
            wr(hc->cap, at, v | 1u << 24);
            wait_reg(hc->cap, at, 1u << 16, 0, 100);
            uint32_t ctl = rd(hc->cap, at + 4);
            wr(hc->cap, at + 4, (ctl & 0x000E1FEEu) | 0xE0000000u); /* no SMIs, clear their status */
            return;
        }
        uint32_t next = ((v >> 8) & 0xFF) * 4;
        if (next == 0) return;
        at += next;
    }
}

static int start_controller(xhci_t* hc, const pci_device_t* pci) {
    uint32_t lo = pci_read_config_dword(pci->bus, pci->dev, pci->func, 0x10);
    uint32_t hi = (lo & 6) == 4 ? pci_read_config_dword(pci->bus, pci->dev, pci->func, 0x14) : 0;
    uint64_t phys = ((uint64_t)hi << 32) | (lo & ~15u);
    if ((lo & 1) || phys == 0) return -ENODEV;

    /* Size of the register window, probed with decoding switched off */
    uint16_t cmd = pci_read_config_word(pci->bus, pci->dev, pci->func, 4);
    pci_write_config_word(pci->bus, pci->dev, pci->func, 4, cmd & ~7);
    pci_write_config_dword(pci->bus, pci->dev, pci->func, 0x10, 0xFFFFFFFF);
    uint32_t size = ~(pci_read_config_dword(pci->bus, pci->dev, pci->func, 0x10) & ~15u) + 1;
    pci_write_config_dword(pci->bus, pci->dev, pci->func, 0x10, lo);
    /* Memory and bus master on, INTx not disabled */
    pci_write_config_word(pci->bus, pci->dev, pci->func, 4, (uint16_t)((cmd | 6) & ~(1 << 10)));
    if (size < 0x1000) return -ENODEV;
    if (size > 0x10000) size = 0x10000;

    hc->cap = ioremap(phys, size, IOMAP_NOCACHE);
    if (!hc->cap) return -ENOMEM;
    uint32_t caplen = rd(hc->cap, 0) & 0xFF, p1 = rd(hc->cap, 4), p2 = rd(hc->cap, 8), hcc = rd(hc->cap, 0x10);
    uint32_t dboff = rd(hc->cap, 0x14) & ~3u, rtsoff = rd(hc->cap, 0x18) & ~31u;
    hc->ports = p1 >> 24;
    hc->slots = p1 & 0xFF;
    if (hc->slots > XHCI_SLOTS) hc->slots = XHCI_SLOTS;
    if (caplen < 0x20 || hc->ports == 0 || hc->slots == 0 || caplen + PORTSC(hc->ports) + 16 > size ||
        dboff > size - 4 * (XHCI_SLOTS + 1) || rtsoff > size - 0x40) return -EIO;
    hc->op = hc->cap + caplen;
    hc->rt = hc->cap + rtsoff;
    hc->db = (volatile uint32_t*)(hc->cap + dboff);
    hc->ctx_size = hcc & 4 ? 64 : 32;
    take_ownership(hc, hcc, size);

    wr(hc->op, USBCMD, rd(hc->op, USBCMD) & ~(CMD_RUN | CMD_INTE));
    wait_reg(hc->op, USBSTS, STS_HALT, STS_HALT, 5);
    wr(hc->op, USBCMD, CMD_RESET);
    if (wait_reg(hc->op, USBCMD, CMD_RESET, 0, 100) != 0 || wait_reg(hc->op, USBSTS, STS_CNR, 0, 100) != 0) return -ETIMEDOUT;
    if (!(rd(hc->op, PAGESIZE) & 1)) return -EIO; /* no 4 KB pages */

    hc->page = dma_page();
    hc->events = (volatile xhci_trb_t*)dma_page();
    hc->input = dma_page();
    if (!hc->page || !hc->events || !hc->input) return -ENOMEM;
    uint64_t base = V2P(hc->page);

    /* Memory the controller wants for itself */
    uint32_t scratch = ((p2 >> 21) & 31) << 5 | p2 >> 27;
    if (scratch) {
        uint32_t array_pages = (scratch * 8 + FRAME_SIZE - 1) / FRAME_SIZE;
        uint64_t array = pmm_alloc_contiguous_frames(array_pages);
        if (!array) return -ENOMEM;
        for (uint32_t i = 0; i < scratch; i++) {
            uint8_t* p = dma_page();
            if (!p) return -ENOMEM; /* the few pages stay allocated; the machine is out of memory anyway */
            ((volatile uint64_t*)P2V(array))[i] = V2P(p);
        }
        *(volatile uint64_t*)hc->page = array;
    }

    hc->cmd_ring = (volatile xhci_trb_t*)(hc->page + 2048);
    hc->cmd_cycle = hc->ev_cycle = 1;
    ring_init(hc->cmd_ring, base + 2048, CMD_TRBS);
    volatile uint64_t* table = (volatile uint64_t*)(hc->page + 2048 + CMD_TRBS * 16);
    table[0] = V2P(hc->events);
    table[1] = EVENTS;

    wr(hc->op, CONFIG, hc->slots);
    wr64(hc->op, DCBAAP, base);
    wr64(hc->op, CRCR, (base + 2048) | 1);
    wr(hc->rt, ERSTSZ, 1);
    wr64(hc->rt, ERDP, V2P(hc->events));
    wr64(hc->rt, ERSTBA, V2P(table));
    wr(hc->rt, IMOD, 160); /* at most one interrupt in 40 us */
    wr(hc->rt, IMAN, 3);
    kmutex_init(&hc->cmd_lock, "xhci_cmd");

    hc->next = s_controllers;
    s_controllers = hc;
    if (pci->irq_line > 0 && pci->irq_line < 16) register_interrupt_handler((uint8_t)(32 + pci->irq_line), xhci_irq);
    else hc->use_polling = 1;
    /* A level-triggered line without a handler would interrupt forever */
    wr(hc->op, USBCMD, CMD_RUN | (hc->use_polling ? 0 : CMD_INTE));
    if (wait_reg(hc->op, USBSTS, STS_HALT, 0, 10) != 0 || locked_command(hc, 0, TRB_TYPE(TRB_NOOP_CMD)) != 0) {
        hc_die(hc, "it does not start");
        return -EIO;
    }
    for (uint32_t port = 1; port <= hc->ports; port++) {
        uint32_t sc = rd(hc->op, PORTSC(port));
        if (!(sc & PORT_PP)) wr(hc->op, PORTSC(port), (sc & PORT_KEEP) | PORT_PP);
    }
    /* Devices that were there before the reset need not raise an event */
    for (int i = 0; i < 8; i++) hc->port_pending[i] = 0xFFFFFFFF;
    kprintf("[xhci] USB controller at %02x:%02x.%d: %u ports, %u slots, IRQ %d\n",
            pci->bus, pci->dev, pci->func, hc->ports, hc->slots, pci->irq_line);
    return 0;
}

static int xhci_init(void) {
    int found = 0;
    for (int i = 0; i < pci_device_count(); i++) {
        const pci_device_t* pci = pci_get_device(i);
        if (pci->class_code != 0x0C || pci->subclass != 0x03 || pci->prog_if != 0x30) continue;
        xhci_t* hc = kmalloc(sizeof(*hc));
        if (!hc) return -ENOMEM;
        memset(hc, 0, sizeof(*hc));
        int rc = start_controller(hc, pci);
        if (rc != 0) {
            /* hc and its pages are not freed: the hardware or the interrupt handler may know them */
            kprintf("[xhci] %02x:%02x.%d: cannot start the controller (%d)\n", pci->bus, pci->dev, pci->func, rc);
            continue;
        }
        usb_add_controller(hc);
        found = 1;
    }
    return found ? 0 : -ENODEV;
}
DRIVER_INIT(xhci_init);
