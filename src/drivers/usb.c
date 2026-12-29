/* USB core: enumeration, descriptor parsing, hubs, and the thread that does all of it. */
#include "usb.h"
#include "errno.h"
#include "io.h"
#include "kheap.h"
#include "process.h"
#include "scheduler.h"
#include "serial.h"
#include "timer.h"
#include <string.h>

#define REQ_GET_STATUS     0
#define REQ_CLEAR_FEATURE  1
#define REQ_SET_FEATURE    3
#define REQ_GET_DESCRIPTOR 6
#define REQ_SET_CONFIG     9

#define DESC_DEVICE        1
#define DESC_CONFIG        2
#define DESC_INTERFACE     4
#define DESC_ENDPOINT      5
#define DESC_HID           0x21
#define DESC_REPORT        0x22
#define DESC_HUB           0x29
#define DESC_SS_COMPANION  0x30

#define MAX_CONTROLLERS 4

static const usb_driver_t usb_hub_driver;
static const usb_driver_t* const s_drivers[] = { &usb_hub_driver, &usb_hid_driver, &usb_storage_driver };
#define NDRIVERS (sizeof(s_drivers) / sizeof(s_drivers[0]))

static struct xhci* s_hc[MAX_CONTROLLERS];
static int s_nhc;
static volatile int s_work;

/* ---- waiting ------------------------------------------------------------- */

static uint32_t ms_to_ticks(uint32_t ms) { return (ms + 9) / 10 + 1; }

/* Sleep until *flag is set, at most until the deadline. Can return earlier (signals). */
static void sleep_on(volatile int* flag, uint32_t deadline) {
    uint64_t f = irq_save();
    if (*flag) {
        irq_restore(f);
        return;
    }
    process_t* me = scheduler_current();
    timer_sleep_enqueue(me, deadline);
    scheduler_sleep_channel_irq((void*)flag, f);
    timer_sleep_dequeue(me);
}

int usb_wait(struct xhci* hc, volatile int* flag, uint32_t ticks) {
    uint32_t start = timer_get_ticks();
    for (int first = 1; !*flag; first = 0) {
        if (!first || !scheduler_is_started()) xhci_poll(hc); /* a lost interrupt only costs time */
        uint32_t spent = timer_get_ticks() - start;
        if (*flag || spent >= ticks) break;
        if (!scheduler_is_started()) {
            asm volatile ("pause");
            continue;
        }
        uint32_t left = ticks - spent;
        sleep_on(flag, timer_get_ticks() + (left < 5 ? left : 5));
    }
    return *flag;
}

void usb_msleep(uint32_t ms) {
    static volatile int never;
    uint32_t start = timer_get_ticks(), ticks = ms_to_ticks(ms);
    while (timer_get_ticks() - start < ticks) sleep_on(&never, start + ticks);
}

void usb_wake_thread(void) {
    s_work = 1;
    scheduler_wake_channel((void*)&s_work);
    scheduler_request_preempt();
}

/* ---- requests ------------------------------------------------------------ */

int usb_control(usb_device_t* dev, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                void* data, uint16_t len) {
    if (len > USB_CTRL_MAX) return -EINVAL;
    int in = type >> 7;
    uint64_t setup = type | (uint64_t)request << 8 | (uint64_t)value << 16 | (uint64_t)index << 32 | (uint64_t)len << 48;
    kmutex_lock(&dev->ctrl_lock);
    kmutex_begin_long_op(&dev->ctrl_lock);
    uint8_t* buf = dev->buf_page + USB_BUF_CTRL;
    if (len && !in) memcpy(buf, data, len);
    int rc = xhci_control(dev, setup, len, in);
    if (rc > 0 && in) memcpy(data, buf, (uint32_t)rc);
    kmutex_unlock(&dev->ctrl_lock);
    return rc;
}

/* Both sides of the endpoint start again. No transfer may be running on it. */
int usb_clear_halt(usb_device_t* dev, usb_endpoint_t* ep) {
    int rc = usb_control(dev, 0x02, REQ_CLEAR_FEATURE, 0, ep->addr, 0, 0);
    return rc != 0 ? rc : xhci_reopen_ep(dev, ep);
}

static int get_descriptor(usb_device_t* dev, uint8_t type, void* buf, uint16_t len) {
    return usb_control(dev, 0x80, REQ_GET_DESCRIPTOR, (uint16_t)(type << 8), 0, buf, len);
}

usb_endpoint_t* usb_find_ep(usb_device_t* dev, const usb_interface_t* intf, int type, int in) {
    for (int i = 0; i < dev->nep; i++) {
        usb_endpoint_t* ep = &dev->ep[i];
        if (&dev->intf[ep->intf] == intf && ep->type == type && (ep->addr >> 7) == in) return ep;
    }
    return 0;
}

/* ---- enumeration --------------------------------------------------------- */

static uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }

/* Read the interfaces (first setting only) and the endpoints that our drivers use */
static int parse_config(usb_device_t* dev, const uint8_t* p, uint32_t len) {
    int skip = 1;
    usb_endpoint_t* last = 0;
    for (uint32_t at = 0; at + 2 <= len; at += p[at]) {
        const uint8_t* d = p + at;
        uint32_t n = d[0];
        if (n < 2 || n > len - at) return -EINVAL;
        if (d[1] == DESC_INTERFACE) {
            if (n < 9) return -EINVAL;
            last = 0;
            skip = d[3] != 0 || dev->nintf == USB_MAX_INTFS;
            if (skip) continue;
            usb_interface_t* intf = &dev->intf[dev->nintf++];
            intf->number = d[2];
            intf->cls = d[5];
            intf->subclass = d[6];
            intf->protocol = d[7];
            for (uint32_t i = 0; i < NDRIVERS && !intf->driver; i++)
                if (s_drivers[i]->match(intf)) intf->driver = s_drivers[i];
        } else if (skip) {
            continue;
        } else if (d[1] == DESC_HID) {
            if (n < 9) return -EINVAL;
            if (d[6] == DESC_REPORT) dev->intf[dev->nintf - 1].report_len = le16(d + 7);
        } else if (d[1] == DESC_ENDPOINT) {
            if (n < 7) return -EINVAL;
            last = 0;
            int type = d[3] & 3, in = d[2] >> 7;
            if (!dev->intf[dev->nintf - 1].driver || (type != USB_EP_BULK && !(type == USB_EP_INT && in))) continue;
            uint16_t mps = le16(d + 4) & 0x7FF;
            if ((d[2] & 15) == 0 || mps == 0 || mps > 1024) return -EINVAL;
            if (dev->nep == USB_MAX_EPS) continue; /* its driver will not find it, and give up */
            for (int i = 0; i < dev->nep; i++)
                if (dev->ep[i].addr == d[2]) return -EINVAL;
            last = &dev->ep[dev->nep++];
            last->addr = d[2];
            last->type = (uint8_t)type;
            last->mps = mps;
            last->interval = d[6];
            last->intf = (uint8_t)(dev->nintf - 1);
        } else if (d[1] == DESC_SS_COMPANION && n >= 6 && last && dev->speed >= USB_SPEED_SUPER) {
            last->burst = d[2] > 15 ? 15 : d[2];
        }
    }
    return dev->nintf > 0 ? 0 : -EINVAL;
}

static int configure(usb_device_t* dev, uint8_t* buf) {
    int rc = xhci_address(dev);
    if (rc != 0) return rc;
    usb_msleep(2);
    rc = get_descriptor(dev, DESC_DEVICE, buf, 8);
    if (rc != 8 || buf[1] != DESC_DEVICE) return rc < 0 ? rc : -EIO;
    if (dev->speed <= USB_SPEED_LOW && buf[7] != dev->ep0.mps) {
        if (buf[7] != 16 && buf[7] != 32 && buf[7] != 64) return -EIO;
        dev->ep0.mps = buf[7];
        if ((rc = xhci_update_mps0(dev)) != 0) return rc;
    }
    rc = get_descriptor(dev, DESC_DEVICE, buf, 18);
    if (rc != 18 || buf[0] < 18 || buf[1] != DESC_DEVICE || buf[17] == 0) return rc < 0 ? rc : -EIO;
    dev->vendor = le16(buf + 8);
    dev->product = le16(buf + 10);

    rc = get_descriptor(dev, DESC_CONFIG, buf, 9);
    if (rc != 9 || buf[1] != DESC_CONFIG) return rc < 0 ? rc : -EIO;
    uint16_t total = le16(buf + 2);
    uint8_t value = buf[5];
    if (total < 9 || total > USB_CTRL_MAX) return -EIO;
    rc = get_descriptor(dev, DESC_CONFIG, buf, total);
    if (rc != total || buf[1] != DESC_CONFIG) return rc < 0 ? rc : -EIO;
    if ((rc = parse_config(dev, buf, total)) != 0) return rc;

    for (int i = 0; i < dev->nep; i++)
        if ((rc = xhci_open_ep(dev, &dev->ep[i])) != 0) return rc;
    return usb_control(dev, 0, REQ_SET_CONFIG, value, 0, 0, 0);
}

usb_device_t* usb_new_device(struct xhci* hc, usb_device_t* parent, uint8_t root_port, uint8_t port, uint8_t speed) {
    usb_device_t* dev = kmalloc(sizeof(*dev));
    uint8_t* buf = kmalloc(USB_CTRL_MAX);
    if (!dev || !buf) {
        kfree(dev);
        kfree(buf);
        return 0;
    }
    memset(dev, 0, sizeof(*dev));
    dev->hc = hc;
    dev->parent = parent;
    dev->root_port = root_port;
    dev->port = port;
    dev->speed = speed;
    kmutex_init(&dev->ctrl_lock, "usb_ctrl");
    int rc = configure(dev, buf);
    kfree(buf);
    if (rc != 0) {
        kprintf("[usb] port %d%s: device setup failed (%d)\n", root_port, parent ? " (hub)" : "", rc);
        usb_disconnect(dev);
        return 0;
    }
    static const char* const speeds[] = { "?", "full", "low", "high", "super" };
    if (parent) kprintf("[usb] port %d.%d: ", root_port, port);
    else kprintf("[usb] port %d: ", root_port);
    kprintf("device %04x:%04x, %s speed\n", dev->vendor, dev->product, speeds[speed < 5 ? speed : 4]);
    int used = 0;
    for (int i = 0; i < dev->nintf; i++) {
        usb_interface_t* intf = &dev->intf[i];
        if (!intf->driver) continue;
        rc = intf->driver->probe(dev, intf);
        if (rc == 0) used++;
        else {
            kprintf("[usb] %04x:%04x: %s driver failed (%d)\n", dev->vendor, dev->product, intf->driver->name, rc);
            intf->driver = 0;
        }
    }
    if (!used) kprintf("[usb] %04x:%04x: no driver for class %02x\n", dev->vendor, dev->product, dev->intf[0].cls);
    return dev; /* also without a driver, so that the port is known to be in use */
}

/* USB thread only */
void usb_disconnect(usb_device_t* dev) {
    xhci_mark_gone(dev);
    for (int i = 1; i <= XHCI_SLOTS; i++) {
        usb_device_t* child = xhci_device_at(dev->hc, i);
        if (child && child->parent == dev) usb_disconnect(child);
    }
    for (int i = 0; i < dev->nintf; i++)
        if (dev->intf[i].driver && dev->intf[i].priv) dev->intf[i].driver->disconnect(dev, &dev->intf[i]);
    if (dev->vendor) kprintf("[usb] device %04x:%04x removed\n", dev->vendor, dev->product);
    xhci_free(dev);
    kmutex_destroy(&dev->ctrl_lock);
    kfree(dev);
}

/* ---- hubs: one level, below a root port ---------------------------------- */

#define HUB_PORT_RESET        4
#define HUB_PORT_POWER        8
#define HUB_C_PORT_CONNECTION 16
#define HUB_C_PORT_RESET      20

typedef struct usb_hub {
    usb_device_t* dev;
    uint8_t ports;
    volatile uint32_t pending;  /* bit for each port, 1 = port 1 */
    uint32_t seen;
    struct usb_hub* next;
} usb_hub_t;

static usb_hub_t* s_hubs;

static int hub_match(const usb_interface_t* intf) { return intf->cls == USB_CLASS_HUB; }

static void hub_event(usb_device_t* dev, void* ctx, const uint8_t* data, uint32_t len) {
    (void)dev;
    usb_hub_t* hub = ctx;
    uint32_t bits = 0;
    for (uint32_t i = 0; i < len && i < 2; i++) bits |= (uint32_t)data[i] << (8 * i);
    hub->pending |= bits;
    usb_wake_thread();
}

static int hub_port_feature(usb_hub_t* hub, int request, uint16_t feature, int port) {
    return usb_control(hub->dev, 0x23, (uint8_t)request, feature, (uint16_t)port, 0, 0);
}

static int hub_port_status(usb_hub_t* hub, int port, uint16_t* status, uint16_t* change) {
    uint8_t b[4];
    int rc = usb_control(hub->dev, 0xA3, REQ_GET_STATUS, 0, (uint16_t)port, b, 4);
    if (rc != 4) return rc < 0 ? rc : -EIO;
    *status = le16(b);
    *change = le16(b + 2);
    return 0;
}

static int hub_probe(usb_device_t* dev, usb_interface_t* intf) {
    if (dev->parent) {
        kprintf("[usb] a hub behind a hub is not supported\n");
        return -ENOTSUP;
    }
    if (dev->speed >= USB_SPEED_SUPER) return -ENOTSUP; /* its USB 2 half appears as a device of its own */
    usb_endpoint_t* ep = usb_find_ep(dev, intf, USB_EP_INT, 1);
    if (!ep) return -EINVAL;
    uint8_t d[16];
    int rc = usb_control(dev, 0xA0, REQ_GET_DESCRIPTOR, DESC_HUB << 8, 0, d, sizeof(d));
    if (rc < 7 || d[1] != DESC_HUB || d[2] == 0) return rc < 0 ? rc : -EIO;
    usb_hub_t* hub = kmalloc(sizeof(*hub));
    if (!hub) return -ENOMEM;
    memset(hub, 0, sizeof(*hub));
    hub->dev = dev;
    hub->ports = d[2] > 15 ? 15 : d[2]; /* a route string has four bits for the port */
    rc = xhci_set_hub(dev, hub->ports, (d[3] >> 5) & 3);
    if (rc != 0) {
        kfree(hub);
        return rc;
    }
    for (int p = 1; p <= hub->ports; p++) hub_port_feature(hub, REQ_SET_FEATURE, HUB_PORT_POWER, p);
    usb_msleep(d[5] * 2u + 20);
    hub->pending = 0xFFFE;
    hub->next = s_hubs;
    s_hubs = hub;
    intf->priv = hub;
    ep->ctx = hub;
    ep->complete = hub_event;
    kprintf("[usb] hub with %d ports\n", hub->ports);
    usb_wake_thread();
    return xhci_start_int(dev, ep);
}

static void hub_disconnect(usb_device_t* dev, usb_interface_t* intf) {
    (void)dev;
    usb_hub_t* hub = intf->priv;
    for (usb_hub_t** at = &s_hubs; *at; at = &(*at)->next)
        if (*at == hub) {
            *at = hub->next;
            break;
        }
    intf->priv = 0;
    kfree(hub);
}

static int hub_reset_port(usb_hub_t* hub, int port, uint8_t* speed) {
    int rc = hub_port_feature(hub, REQ_SET_FEATURE, HUB_PORT_RESET, port);
    for (int i = 0; i < 50 && rc >= 0; i++) {
        uint16_t status, change;
        usb_msleep(10);
        rc = hub_port_status(hub, port, &status, &change);
        if (rc != 0 || !(change & (1 << (HUB_C_PORT_RESET - 16)))) continue;
        hub_port_feature(hub, REQ_CLEAR_FEATURE, HUB_C_PORT_RESET, port);
        usb_msleep(10);
        if ((status & 3) != 3) return -EIO; /* connected and enabled */
        *speed = status & (1 << 9) ? USB_SPEED_LOW : status & (1 << 10) ? USB_SPEED_HIGH : USB_SPEED_FULL;
        return 0;
    }
    return rc < 0 ? rc : -ETIMEDOUT;
}

static void hub_check_port(usb_hub_t* hub, int port) {
    usb_device_t* dev = hub->dev;
    uint16_t status, change;
    if (hub_port_status(hub, port, &status, &change) != 0) return;
    for (int bit = 0; bit < 5; bit++)
        if (change & (1 << bit)) hub_port_feature(hub, REQ_CLEAR_FEATURE, (uint16_t)(HUB_C_PORT_CONNECTION + bit), port);
    int changed = (change & 1) || !(hub->seen & (1u << port));
    hub->seen |= 1u << port;
    if (!changed) return;
    for (int i = 1; i <= XHCI_SLOTS; i++) {
        usb_device_t* child = xhci_device_at(dev->hc, i);
        if (child && child->parent == dev && child->port == port) usb_disconnect(child);
    }
    if (!(status & 1)) return;
    usb_msleep(100);
    for (int attempt = 0; attempt < 3 && !dev->gone; attempt++) {
        uint8_t speed;
        if (hub_reset_port(hub, port, &speed) != 0) continue;
        if (usb_new_device(dev->hc, dev, dev->root_port, (uint8_t)port, speed)) return;
    }
}

static uint32_t hub_service(void) {
    for (usb_hub_t* hub = s_hubs; hub; hub = hub->next) { /* only this thread changes the list */
        uint64_t f = irq_save();
        uint32_t pending = hub->pending;
        hub->pending = 0;
        irq_restore(f);
        if (pending & 1) { /* the hub itself: power and over-current, only to be acknowledged */
            usb_control(hub->dev, 0x20, REQ_CLEAR_FEATURE, 0, 0, 0, 0);
            usb_control(hub->dev, 0x20, REQ_CLEAR_FEATURE, 1, 0, 0, 0);
        }
        for (int p = 1; p <= hub->ports && !hub->dev->gone; p++)
            if (pending & (1u << p)) hub_check_port(hub, p);
    }
    return 100;
}

static const usb_driver_t usb_hub_driver = {
    .name = "hub", .match = hub_match, .probe = hub_probe, .disconnect = hub_disconnect, .service = hub_service,
};

/* ---- the thread ---------------------------------------------------------- */

static void usb_thread(void) {
    for (;;) {
        s_work = 0;
        uint32_t ticks = 100;
        for (int i = 0; i < s_nhc; i++)
            if (xhci_service(s_hc[i])) ticks = 1;
        for (uint32_t i = 0; i < NDRIVERS; i++) {
            uint32_t t = s_drivers[i]->service ? s_drivers[i]->service() : ticks;
            if (t < ticks) ticks = t;
        }
        sleep_on(&s_work, timer_get_ticks() + ticks);
    }
}

void usb_add_controller(struct xhci* hc) {
    if (s_nhc == MAX_CONTROLLERS) return;
    if (s_nhc == 0) kthread_at_boot("usb", usb_thread);
    s_hc[s_nhc++] = hc;
}
