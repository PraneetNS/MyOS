#ifndef USB_H
#define USB_H

/*
 * USB stack: xhci.c (host controller) <- usb.c (enumeration, hubs, worker thread)
 * <- class drivers (usb_hid.c, usb_storage.c).
 *
 * Contexts: enumeration, disconnection and class probe/disconnect run in the USB
 * kernel thread. Transfer completions arrive in the interrupt handler; "complete"
 * callbacks of interrupt endpoints run there with interrupts off and must not sleep.
 * Bulk and control transfers sleep, so they need a process or the USB thread.
 *
 * Every endpoint has at most one transfer outstanding; whoever uses it serializes.
 */

#include <stdint.h>
#include "kmutex.h"

#define USB_MAX_EPS     3    /* besides endpoint 0; their rings share a page with the device context */
#define USB_MAX_INTFS   4
#define USB_CTRL_MAX    2048 /* largest control transfer, and so the largest configuration we read */
#define USB_INT_MAX     64   /* largest interrupt report */

/* Speeds as xHCI numbers them */
#define USB_SPEED_FULL  1
#define USB_SPEED_LOW   2
#define USB_SPEED_HIGH  3
#define USB_SPEED_SUPER 4

#define USB_EP_BULK 2
#define USB_EP_INT  3

#define USB_CLASS_HID     3
#define USB_CLASS_STORAGE 8
#define USB_CLASS_HUB     9

struct xhci;
struct usb_device;

typedef struct usb_endpoint {
    uint8_t addr;           /* bit 7: IN */
    uint8_t type;           /* USB_EP_* */
    uint8_t interval;
    uint8_t burst;
    uint16_t mps;
    uint8_t intf;           /* index into usb_device.intf */
    uint8_t dci;            /* device context index */

    /* Transfer ring */
    volatile struct xhci_trb* ring;
    uint64_t ring_phys;
    uint8_t next;
    uint8_t cycle;

    /* The outstanding transfer; changed with interrupts off */
    volatile int busy;
    volatile int done;
    int status;             /* 0 or a negative errno */
    uint32_t len;
    uint32_t actual;
    uint64_t data_trb;
    uint64_t last_trb;

    /* Interrupt endpoints: resubmitted until the device goes away */
    void (*complete)(struct usb_device* dev, void* ctx, const uint8_t* data, uint32_t len);
    void* ctx;
    uint8_t* buf;
    uint8_t errors;
    volatile uint8_t broken; /* halted, waits for the USB thread */
} usb_endpoint_t;

struct usb_driver;

typedef struct usb_interface {
    uint8_t number, cls, subclass, protocol;
    uint16_t report_len;    /* HID report descriptor */
    const struct usb_driver* driver;
    void* priv;
} usb_interface_t;

typedef struct usb_device {
    struct xhci* hc;
    struct usb_device* parent;  /* hub, or 0 on a root port */
    uint8_t slot, root_port, port, speed;
    volatile int gone;          /* unplugged: every transfer fails with -ENODEV */
    uint16_t vendor, product;
    kmutex_t ctrl_lock;
    usb_endpoint_t ep0;
    usb_endpoint_t ep[USB_MAX_EPS];
    int nep;
    usb_interface_t intf[USB_MAX_INTFS];
    int nintf;
    uint8_t* ctx_page;          /* device context and transfer rings */
    uint8_t* buf_page;          /* DMA buffers, see the USB_BUF_ offsets */
} usb_device_t;

#define USB_BUF_CTRL 0
#define USB_BUF_INT  USB_CTRL_MAX
#define USB_BUF_CBW  (USB_BUF_INT + USB_MAX_EPS * USB_INT_MAX)
#define USB_BUF_CSW  (USB_BUF_CBW + 64)

typedef struct usb_driver {
    const char* name;
    int (*match)(const usb_interface_t* intf);
    int (*probe)(usb_device_t* dev, usb_interface_t* intf);
    /* The device is already marked as gone. Wait for users, then free everything. */
    void (*disconnect)(usb_device_t* dev, usb_interface_t* intf);
    /* Optional periodic work in the USB thread. Returns the ticks until it is needed again. */
    uint32_t (*service)(void);
} usb_driver_t;

extern const usb_driver_t usb_hid_driver;
extern const usb_driver_t usb_storage_driver;

/* ---- usb.c ---- */
usb_endpoint_t* usb_find_ep(usb_device_t* dev, const usb_interface_t* intf, int type, int in);
/* Both return the number of data bytes or a negative errno; -EPIPE is a stall */
int  usb_control(usb_device_t* dev, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                 void* data, uint16_t len);
int  usb_clear_halt(usb_device_t* dev, usb_endpoint_t* ep);
void usb_wake_thread(void);         /* safe in interrupts */
void usb_msleep(uint32_t ms);
/* Sleep until *flag is set or the time is over. Returns *flag. */
int  usb_wait(struct xhci* hc, volatile int* flag, uint32_t ticks);
void usb_add_controller(struct xhci* hc);
usb_device_t* usb_new_device(struct xhci* hc, usb_device_t* parent, uint8_t root_port, uint8_t port, uint8_t speed);
void usb_disconnect(usb_device_t* dev);

/* ---- xhci.c ---- */
void xhci_poll(struct xhci* hc);        /* handle pending events */
int  xhci_service(struct xhci* hc);     /* USB thread: root ports, halted endpoints. Returns 1 if it must be polled fast */
usb_device_t* xhci_device_at(struct xhci* hc, int index); /* index 0 up to XHCI_SLOTS */
int  xhci_address(usb_device_t* dev);   /* assign a slot and an address */
int  xhci_update_mps0(usb_device_t* dev);
int  xhci_open_ep(usb_device_t* dev, usb_endpoint_t* ep);
int  xhci_set_hub(usb_device_t* dev, uint8_t ports, uint8_t think_time);
int  xhci_control(usb_device_t* dev, uint64_t setup, uint16_t len, int in);
int  xhci_bulk(usb_device_t* dev, usb_endpoint_t* ep, uint64_t phys, uint32_t len, uint32_t ticks);
int  xhci_start_int(usb_device_t* dev, usb_endpoint_t* ep);
int  xhci_reopen_ep(usb_device_t* dev, usb_endpoint_t* ep);
int  xhci_reset_ep(usb_device_t* dev, usb_endpoint_t* ep);
void xhci_mark_gone(usb_device_t* dev);
void xhci_free(usb_device_t* dev);      /* release the slot and its memory */

#define XHCI_SLOTS 32

#endif
