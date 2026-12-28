/*
 * USB keyboards (boot protocol), mice and absolute pointers such as usb-tablet.
 * Reports arrive in the interrupt handler and go straight into the path of the
 * PS/2 devices, so programs cannot tell the difference.
 */
#include "usb.h"
#include "errno.h"
#include "fb.h"
#include "input.h"
#include "io.h"
#include "kheap.h"
#include "keyboard.h"
#include "serial.h"
#include "timer.h"
#include <string.h>

#define HID_SET_IDLE     0x0A
#define HID_SET_PROTOCOL 0x0B

/* What a PS/2 keyboard does by default: 500 ms, then about 11 characters a second */
#define REPEAT_DELAY 50
#define REPEAT_RATE  9
#define REHOME_TICKS 100

typedef struct {
    uint16_t bit;       /* position in the report */
    uint8_t size;       /* in bits, 0: not present */
    uint8_t relative;
    int32_t min, max;
} field_t;

typedef struct {
    uint8_t report_id;  /* 0: reports have no number */
    field_t x, y, wheel, button[3];
} pointer_t;

typedef struct hid {
    int is_keyboard;
    /* keyboard */
    uint8_t mods;
    uint8_t keys[6];
    volatile uint16_t repeat;   /* PS/2 code of the key to repeat, or 0 */
    uint32_t repeat_at;
    /* pointer */
    pointer_t ptr;
    uint8_t buttons;
    int homed;
    int32_t px, py;             /* where the screen pointer should be */
    uint32_t last_tick;
    struct hid* next;
} hid_t;

static hid_t* s_hids;

/* ---- keyboard ------------------------------------------------------------ */

#define E0 0x100
/* HID usage to PS/2 scan code set 1. Keys that the PS/2 driver does not know are 0. */
static const uint16_t s_scancode[0x66] = {
    [0x04] = 0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32, /* a to m */
             0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C, /* n to z */
    [0x1E] = 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,                   /* 1 to 0 */
    [0x28] = 0x1C, 0x01, 0x0E, 0x0F, 0x39, 0x0C, 0x0D, 0x1A, 0x1B, 0x2B, 0x2B,             /* enter to non-US # */
    [0x33] = 0x27, 0x28, 0x29, 0x33, 0x34, 0x35, 0x3A,                                     /* ; to caps lock */
    [0x3A] = 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x57, 0x58,       /* F1 to F12 */
    [0x47] = 0x46,                                                                         /* scroll lock */
    [0x49] = E0 | 0x52, E0 | 0x47, E0 | 0x49, E0 | 0x53, E0 | 0x4F, E0 | 0x51,             /* insert to page down */
             E0 | 0x4D, E0 | 0x4B, E0 | 0x50, E0 | 0x48,                                   /* right, left, down, up */
    [0x53] = 0x45, E0 | 0x35, 0x37, 0x4A, 0x4E, E0 | 0x1C,                                 /* num lock to keypad enter */
    [0x59] = 0x4F, 0x50, 0x51, 0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49, 0x52, 0x53,             /* keypad 1 to . */
};
/* Left control, shift, alt, GUI, then the right ones */
static const uint16_t s_modifier[8] = { 0x1D, 0x2A, 0x38, 0, E0 | 0x1D, 0x36, E0 | 0x38, 0 };

static void send_key(uint16_t code, int down) {
    if (code) keyboard_handle_scancode((code & E0) != 0, (uint8_t)((code & 0x7F) | (down ? 0 : 0x80)));
}

static int holds(const uint8_t* keys, int n, uint8_t key) {
    for (int i = 0; i < n; i++)
        if (keys[i] == key) return 1;
    return 0;
}

static uint16_t scancode_of(uint8_t usage) {
    return usage < sizeof(s_scancode) / sizeof(s_scancode[0]) ? s_scancode[usage] : 0;
}

/* Interrupts are off. An all-zero report releases everything. */
static void keyboard_report(hid_t* h, uint8_t mods, const uint8_t* keys) {
    if (holds(keys, 6, 1)) return; /* too many keys at once: the state is unknown */
    for (int i = 0; i < 8; i++)
        if ((mods ^ h->mods) & (1 << i)) send_key(s_modifier[i], (mods >> i) & 1);
    h->mods = mods;
    for (int i = 0; i < 6; i++) {
        uint8_t k = h->keys[i];
        if (!k || holds(keys, 6, k)) continue;
        uint16_t code = scancode_of(k);
        if (code && code == h->repeat) h->repeat = 0;
        send_key(code, 0);
    }
    for (int i = 0; i < 6; i++) {
        uint8_t k = keys[i];
        if (!k || holds(h->keys, 6, k) || holds(keys, i, k)) continue;
        uint16_t code = scancode_of(k);
        send_key(code, 1);
        /* Like PS/2, only the key pressed last repeats. Lock keys must not: they would toggle. */
        h->repeat = code == 0x3A || code == 0x45 || code == 0x46 ? 0 : code;
        h->repeat_at = timer_get_ticks() + REPEAT_DELAY;
        if (h->repeat) usb_wake_thread(); /* to set its alarm */
    }
    memcpy(h->keys, keys, 6);
}

static void keyboard_complete(usb_device_t* dev, void* ctx, const uint8_t* data, uint32_t len) {
    (void)dev;
    uint8_t keys[6] = { 0 };
    if (len < 3) return;
    memcpy(keys, data + 2, len - 2 < 6 ? len - 2 : 6);
    keyboard_report(ctx, data[0], keys);
}

static uint32_t hid_service(void) {
    uint32_t wait = 100;
    for (hid_t* h = s_hids; h; h = h->next) { /* only this thread changes the list */
        uint64_t f = irq_save();
        if (h->repeat) {
            int32_t left = (int32_t)(h->repeat_at - timer_get_ticks());
            if (left <= 0) {
                send_key(h->repeat, 1);
                h->repeat_at = timer_get_ticks() + REPEAT_RATE;
                left = REPEAT_RATE;
            }
            if ((uint32_t)left < wait) wait = (uint32_t)left;
        }
        irq_restore(f);
    }
    return wait;
}

/* ---- pointer ------------------------------------------------------------- */

static int64_t get_field(const field_t* fd, const uint8_t* data, uint32_t len) {
    if (fd->size == 0 || fd->size > 32 || (uint32_t)fd->bit + fd->size > len * 8) return 0;
    uint64_t v = 0;
    for (int i = 0; i < fd->size; i++)
        v |= (uint64_t)((data[(fd->bit + i) / 8] >> ((fd->bit + i) % 8)) & 1) << i;
    if (fd->min < 0 && (v >> (fd->size - 1))) return (int64_t)v - (1LL << fd->size);
    return (int64_t)v;
}

/* The input layer takes steps of at most 127 */
static void move_pointer(uint8_t buttons, int32_t dx, int32_t dy, int wheel) {
    if (wheel > 127) wheel = 127;
    if (wheel < -127) wheel = -127;
    do {
        int32_t x = dx > 127 ? 127 : dx < -127 ? -127 : dx, y = dy > 127 ? 127 : dy < -127 ? -127 : dy;
        dx -= x;
        dy -= y;
        input_push_mouse_raw(buttons, (int8_t)x, (int8_t)y);
        input_push_mouse_events(buttons, (int8_t)x, (int8_t)y, (int8_t)wheel);
        wheel = 0;
    } while (dx || dy);
}

static int32_t clamp(int64_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : (int32_t)v; }

static int32_t to_pixel(const field_t* fd, int64_t v, int32_t pixels) {
    v = clamp(v, fd->min, fd->max) - (int64_t)fd->min;
    return (int32_t)(v * (pixels - 1) / ((int64_t)fd->max - fd->min));
}

static void pointer_complete(usb_device_t* dev, void* ctx, const uint8_t* data, uint32_t len) {
    (void)dev;
    hid_t* h = ctx;
    const pointer_t* p = &h->ptr;
    if (p->report_id) {
        if (len < 1 || data[0] != p->report_id) return;
        data++;
        len--;
    }
    if ((uint32_t)p->x.bit + p->x.size > len * 8 || (uint32_t)p->y.bit + p->y.size > len * 8) return;
    int64_t x = get_field(&p->x, data, len), y = get_field(&p->y, data, len);
    int wheel = clamp(get_field(&p->wheel, data, len), -127, 127);
    uint8_t buttons = 0;
    for (int i = 0; i < 3; i++)
        if (get_field(&p->button[i], data, len)) buttons |= (uint8_t)(1 << i);

    if (p->x.relative) {
        move_pointer(buttons, clamp(x, -1024, 1024), clamp(y, -1024, 1024), wheel);
    } else {
        /*
         * An absolute position becomes motion from the last one. Whoever draws the pointer keeps
         * it on the screen, so pushing it into the top left corner tells us where it is. Do that
         * at first and after a pause, since a desktop may have started in the meantime.
         */
        int32_t w = g_fb_info.width ? clamp(g_fb_info.width, 2, 8192) : 1024;
        int32_t ht = g_fb_info.height ? clamp(g_fb_info.height, 2, 8192) : 768;
        int32_t nx = to_pixel(&p->x, x, w), ny = to_pixel(&p->y, y, ht);
        uint32_t now = timer_get_ticks();
        if (!h->homed || (now - h->last_tick > REHOME_TICKS && !h->buttons && (nx != h->px || ny != h->py))) {
            move_pointer(h->buttons, -w, -ht, 0);
            h->homed = 1;
            h->px = h->py = 0;
        }
        h->last_tick = now;
        /* Move first, so that a click lands on the new position */
        if (nx != h->px || ny != h->py) move_pointer(h->buttons, nx - h->px, ny - h->py, 0);
        if (buttons != h->buttons || wheel) move_pointer(buttons, 0, 0, wheel);
        h->px = nx;
        h->py = ny;
    }
    h->buttons = buttons;
}

/* Find X, Y, wheel and three buttons in a report descriptor. Returns 0 if it describes a pointer. */
static int parse_report(const uint8_t* d, uint32_t len, pointer_t* out) {
    struct { uint32_t page, size, count, id; int32_t min, max; } g = { 0, 0, 0, 0, 0, 0 }, stack[4];
    struct { uint8_t id; uint32_t bits; } reports[8] = { { 0, 0 } };
    uint32_t usage[16], nusage = 0, umin = 0, umax = 0, nstack = 0, nreports = 1, cur = 0;
    int depth = 0, pointer_depth = 0, found = 0;
    memset(out, 0, sizeof(*out));

    for (uint32_t at = 0; at < len;) {
        uint8_t item = d[at++];
        if (item == 0xFE) return -EINVAL; /* long items are not used in practice */
        uint32_t n = item & 3, v = 0;
        if (n == 3) n = 4;
        if (n > len - at) return -EINVAL;
        for (uint32_t i = 0; i < n; i++) v |= (uint32_t)d[at + i] << (8 * i);
        at += n;
        int32_t sv = n == 1 ? (int8_t)v : n == 2 ? (int16_t)v : (int32_t)v;

        switch (item & 0xFC) {
        case 0x04: g.page = v; break;
        case 0x14: g.min = sv; break;
        case 0x24: g.max = g.min >= 0 && sv < 0 && n < 4 ? (int32_t)v : sv; break;
        case 0x74: g.size = v; break;
        case 0x94: g.count = v; break;
        case 0x84:
            g.id = v & 0xFF;
            for (cur = 0; cur < nreports && reports[cur].id != g.id; cur++) { }
            if (cur == nreports) {
                if (nreports == 8) return -EINVAL;
                reports[nreports].id = (uint8_t)g.id;
                reports[nreports++].bits = 0;
            }
            break;
        case 0xA4:
            if (nstack == 4) return -EINVAL;
            stack[nstack++] = g;
            break;
        case 0xB4:
            if (nstack == 0) return -EINVAL;
            g = stack[--nstack];
            for (cur = 0; cur + 1 < nreports && reports[cur].id != g.id; cur++) { }
            break;
        case 0x08:
            if (nusage < 16) usage[nusage++] = n == 4 ? v : g.page << 16 | v;
            break;
        case 0x18: umin = g.page << 16 | (v & 0xFFFF); break;
        case 0x28: umax = g.page << 16 | (v & 0xFFFF); break;
        case 0xA0: /* collection */
            depth++;
            if (v == 1 && nusage && (usage[0] == 0x10001 || usage[0] == 0x10002) && !pointer_depth) pointer_depth = depth;
            nusage = umin = umax = 0;
            break;
        case 0xC0:
            if (depth == 0) return -EINVAL;
            if (depth-- == pointer_depth) pointer_depth = 0;
            nusage = umin = umax = 0;
            break;
        case 0x80: { /* input */
            if (g.size > 32 || g.count > USB_INT_MAX * 8) return -EINVAL;
            for (uint32_t i = 0; i < g.count; i++, reports[cur].bits += g.size) {
                if (reports[cur].bits + g.size > USB_INT_MAX * 8) return -EINVAL;
                if (!pointer_depth || (v & 3) != 2 || g.size == 0) continue; /* constant or an array */
                if (found && g.id != out->report_id) continue;
                uint32_t u = nusage ? usage[i < nusage ? i : nusage - 1] : umin + i <= umax ? umin + i : 0;
                field_t* f = u == 0x10030 ? &out->x : u == 0x10031 ? &out->y : u == 0x10038 ? &out->wheel :
                             u >= 0x90001 && u <= 0x90003 ? &out->button[u - 0x90001] : 0;
                if (!f || f->size) continue;
                f->bit = (uint16_t)reports[cur].bits;
                f->size = (uint8_t)g.size;
                f->relative = (v & 4) != 0;
                f->min = g.min;
                f->max = g.max;
                out->report_id = (uint8_t)g.id;
                found = 1;
            }
            nusage = umin = umax = 0;
            break;
        }
        case 0x90: case 0xB0: /* output, feature */
            nusage = umin = umax = 0;
            break;
        }
    }
    if (!out->x.size || !out->y.size || out->x.relative != out->y.relative) return -ENOTSUP;
    if (!out->x.relative && (out->x.max <= out->x.min || out->y.max <= out->y.min)) return -ENOTSUP;
    return 0;
}

static void boot_mouse(pointer_t* p) {
    memset(p, 0, sizeof(*p));
    for (int i = 0; i < 3; i++) p->button[i] = (field_t){ (uint16_t)i, 1, 0, 0, 1 };
    p->x = (field_t){ 8, 8, 1, -127, 127 };
    p->y = (field_t){ 16, 8, 1, -127, 127 };
}

/* ---- driver -------------------------------------------------------------- */

static int hid_match(const usb_interface_t* intf) { return intf->cls == USB_CLASS_HID; }

static int hid_probe(usb_device_t* dev, usb_interface_t* intf) {
    usb_endpoint_t* ep = usb_find_ep(dev, intf, USB_EP_INT, 1);
    if (!ep) return -EINVAL;
    hid_t* h = kmalloc(sizeof(*h));
    if (!h) return -ENOMEM;
    memset(h, 0, sizeof(*h));
    int boot = intf->subclass == 1, rc;
    const char* kind;

    if (boot && intf->protocol == 1) {
        h->is_keyboard = 1;
        kind = "keyboard";
        rc = usb_control(dev, 0x21, HID_SET_PROTOCOL, 0, intf->number, 0, 0);
        if (rc != 0) goto fail;
    } else {
        rc = -ENOTSUP;
        uint8_t* desc = intf->report_len && intf->report_len <= USB_CTRL_MAX ? kmalloc(intf->report_len) : 0;
        if (desc) {
            rc = usb_control(dev, 0x81, 6, 0x2200, intf->number, desc, intf->report_len);
            rc = rc == intf->report_len ? parse_report(desc, intf->report_len, &h->ptr) : rc < 0 ? rc : -EIO;
            kfree(desc);
        }
        if (boot && intf->protocol == 2) {
            int protocol = rc == 0; /* 1: as described, 0: the fixed boot layout */
            if (rc != 0) boot_mouse(&h->ptr);
            rc = usb_control(dev, 0x21, HID_SET_PROTOCOL, (uint16_t)protocol, intf->number, 0, 0);
        }
        if (rc != 0) goto fail;
        kind = h->ptr.x.relative ? "mouse" : "absolute pointer";
    }
    usb_control(dev, 0x21, HID_SET_IDLE, 0, intf->number, 0, 0); /* report changes only; optional */
    h->next = s_hids;
    s_hids = h;
    intf->priv = h;
    ep->ctx = h;
    ep->complete = h->is_keyboard ? keyboard_complete : pointer_complete;
    kprintf("[usb] %s ready\n", kind);
    return xhci_start_int(dev, ep);
fail:
    kfree(h);
    return rc;
}

static void hid_disconnect(usb_device_t* dev, usb_interface_t* intf) {
    (void)dev;
    hid_t* h = intf->priv;
    static const uint8_t none[6];
    /* The device is marked as gone, so no more reports come. Let go of what was held. */
    uint64_t f = irq_save();
    if (h->is_keyboard) keyboard_report(h, 0, none);
    else if (h->buttons) move_pointer(0, 0, 0, 0);
    irq_restore(f);
    for (hid_t** at = &s_hids; *at; at = &(*at)->next)
        if (*at == h) {
            *at = h->next;
            break;
        }
    intf->priv = 0;
    kfree(h);
}

const usb_driver_t usb_hid_driver = {
    .name = "HID", .match = hid_match, .probe = hid_probe, .disconnect = hid_disconnect, .service = hid_service,
};
