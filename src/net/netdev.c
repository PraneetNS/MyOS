#include "netdev.h"
#include "trace.h"
#include "arp.h"
#include "errno.h"
#include "io.h"
#include "serial.h"
#include <string.h>

static netdev_t* s_dev_list = NULL;
static netdev_t* s_default = NULL; /* the one Ethernet device that has the address and sends */
static int s_eth_count = 0;
static netdev_t s_loopback_dev;
static volatile int s_net_killswitch = 0;

int net_killswitch_active(void) {
    return s_net_killswitch;
}

void net_killswitch_set(int enable) {
    s_net_killswitch = enable ? 1 : 0;
}

extern void ethernet_rx(netdev_t* dev, pbuf_t* pbuf);

static int loopback_send(netdev_t* dev, pbuf_t* pbuf) {
    if (!dev || !pbuf) return -1;
    dev->tx_packets++;
    dev->tx_bytes += pbuf->len;

    /* Loop packet directly back to receive queue */
    pbuf_t* rx_pbuf = pbuf_alloc();
    if (!rx_pbuf) {
        dev->rx_dropped++;
        return -1;
    }
    memcpy(rx_pbuf->payload, pbuf->payload, pbuf->len);
    rx_pbuf->len = pbuf->len;
    rx_pbuf->offset = 0;
#ifndef MYOS_MUTATE_FLOW_LOOPBACK
    rx_pbuf->flow_labels = pbuf->flow_labels;
#endif

    dev->rx_packets++;
    dev->rx_bytes += rx_pbuf->len;

    ethernet_rx(dev, rx_pbuf);
    return 0;
}

void netdev_init(void) {
    s_dev_list = NULL;
    s_default = NULL;
    s_eth_count = 0;

    /* Initialize loopback device */
    memset(&s_loopback_dev, 0, sizeof(netdev_t));
    strcpy(s_loopback_dev.name, "lo");
    s_loopback_dev.ip = 0x0100007Fu;      /* 127.0.0.1 */
    s_loopback_dev.netmask = 0x000000FFu; /* 255.0.0.0 */
    s_loopback_dev.flags = NETDEV_FLAG_UP | NETDEV_FLAG_RUNNING | NETDEV_FLAG_LOOPBACK;
    s_loopback_dev.mtu = 16384;
    s_loopback_dev.send = loopback_send;

    netdev_register(&s_loopback_dev);
}

/* Two cards on one network must not both answer for the same address, so it moves with the default device */
static void set_default(netdev_t* dev) {
    netdev_t* old = s_default;
    if (old) {
        dev->ip = old->ip;
        dev->netmask = old->netmask;
        dev->gateway = old->gateway;
        dev->dns = old->dns;
        old->ip = old->netmask = old->gateway = old->dns = 0;
        arp_init(); /* the neighbours of the old network */
    } else {
        /* Default QEMU slirp network configuration */
        dev->ip = 0x0F02000Au;      /* 10.0.2.15 */
        dev->netmask = 0x00FFFFFFu; /* 255.255.255.0 */
        dev->gateway = 0x0202000Au; /* 10.0.2.2 */
        dev->dns = 0x0302000Au;     /* 10.0.2.3 */
    }
    s_default = dev;
    kprintf("[net] %s is the default network device\n", dev->name);
}

int netdev_configure(uint32_t ip, uint32_t netmask, uint32_t gateway, uint32_t dns) {
    uint32_t host = __builtin_bswap32(ip), mask = __builtin_bswap32(netmask), inverse = ~mask;
    if (!s_default) return -ENODEV;
    if ((host >> 24) == 0 || (host >> 24) == 127 || (host >> 24) >= 224) return -EINVAL;
    if (mask == 0 || (inverse & (inverse + 1)) != 0) return -EINVAL; /* ones, then zeros */
    if (inverse > 1 && ((host & inverse) == 0 || (host & inverse) == inverse)) return -EINVAL; /* the network, broadcast */
    uint64_t f = irq_save();
    s_default->ip = ip;
    s_default->netmask = netmask;
    s_default->gateway = gateway;
    s_default->dns = dns;
    arp_init(); /* the neighbours of the old network */
    irq_restore(f);
    return 0;
}

int netdev_register(netdev_t* dev) {
    if (!dev) return -1;
    if (!dev->name[0]) ksnprintf(dev->name, sizeof(dev->name), "eth%d", s_eth_count++);

    dev->next = NULL;
    netdev_t** tail = &s_dev_list;
    while (*tail) tail = &(*tail)->next;
    *tail = dev;

    if (dev->flags & NETDEV_FLAG_LOOPBACK) return 0;
    /* The first card, unless its cable is out and a later one is connected */
    if (!s_default || (!(s_default->flags & NETDEV_FLAG_RUNNING) && (dev->flags & NETDEV_FLAG_RUNNING)))
        set_default(dev);
    return 0;
}

void netdev_set_link(netdev_t* dev, int up) {
    uint64_t f = irq_save();
    int was_up = (dev->flags & NETDEV_FLAG_RUNNING) != 0;
    if (was_up != !!up) {
        if (up) dev->flags |= NETDEV_FLAG_RUNNING;
        else dev->flags &= ~NETDEV_FLAG_RUNNING;
        kprintf("[net] %s: link %s\n", dev->name, up ? "up" : "down");
        if (s_default && !(s_default->flags & NETDEV_FLAG_RUNNING)) {
            for (netdev_t* d = s_dev_list; d; d = d->next) {
                if (!(d->flags & NETDEV_FLAG_LOOPBACK) && (d->flags & NETDEV_FLAG_RUNNING)) {
                    set_default(d);
                    break;
                }
            }
        }
    }
    irq_restore(f);
}

void netdev_rx(netdev_t* dev, const void* frame, uint32_t len) {
    TRACE(TR_NET, EV_NET_RX, len, 0);
    if (net_killswitch_active()) {
        dev->rx_dropped++;
        return;
    }
    if (len > PBUF_PAYLOAD_SIZE) {
        dev->rx_errors++;
        return;
    }
    pbuf_t* p = pbuf_alloc();
    if (!p) {
        dev->rx_dropped++;
        return;
    }
    memcpy(p->payload, frame, len);
    p->len = (uint16_t)len;
    p->offset = 0;
    dev->rx_packets++;
    dev->rx_bytes += len;
    ethernet_rx(dev, p);
}

netdev_t* netdev_get_by_name(const char* name) {
    if (!name) return NULL;
    for (netdev_t* d = s_dev_list; d; d = d->next) {
        if (strcmp(d->name, name) == 0) return d;
    }
    return NULL;
}

netdev_t* netdev_get_default(void) {
    return s_default ? s_default : &s_loopback_dev;
}

netdev_t* netdev_get_loopback(void) {
    return &s_loopback_dev;
}

netdev_t* netdev_get_list(void) {
    return s_dev_list;
}
