#include "icmp.h"
#include "ipv4.h"
#include "timer.h"
#include "agent.h"
#include "errno.h"
#include "flow.h"
#include "io.h"
#include "kheap.h"
#include "pmm.h"
#include "scheduler.h"
#include "signal.h"
#include <string.h>

/* --- Echo sockets, for ping --- */

#define ICMP_MAX_SOCKETS 8
#define ICMP_RING 8
#define ICMP_PACKET_PAGES ((sizeof(pbuf_t) + FRAME_SIZE - 1) / FRAME_SIZE)

typedef struct {
    pbuf_t* ring[ICMP_RING]; /* offset and len cover the IP header too */
    uint32_t head;
    uint32_t count;
} icmp_queue_t;

static socket_t* s_sockets[ICMP_MAX_SOCKETS];

void icmp_init(void) {
    memset(s_sockets, 0, sizeof(s_sockets));
}

/* Gives every echo socket the reply; each program looks for its own id. May run in an interrupt. */
static void deliver_reply(pbuf_t* pbuf, const struct ip_hdr* ip) {
    uint16_t hdr_len = ip->ihl * 4;
    uint64_t f = irq_save();
    pbuf->offset -= hdr_len;
    pbuf->len += hdr_len;
    for (int i = 0; i < ICMP_MAX_SOCKETS; i++) {
        socket_t* s = s_sockets[i];
        icmp_queue_t* q = s ? s->inet_data : NULL;
        if (!q || q->count >= ICMP_RING ||
            !agent_try_charge_mem(s->creator_agent_id, ICMP_PACKET_PAGES, "memory: queued ICMP reply")) continue;
        q->ring[(q->head + q->count++) % ICMP_RING] = pbuf_ref(pbuf);
        s->rx_ring.flow_labels |= pbuf->flow_labels;
        scheduler_wake_channel(&s->rx_ring.read_wait);
    }
    irq_restore(f);
}

/* Called with sock->lock held */
static icmp_queue_t* open_queue(socket_t* sock) {
    if (sock->inet_data) return sock->inet_data;
    icmp_queue_t* q = kmalloc(sizeof(*q));
    if (!q) return NULL;
    memset(q, 0, sizeof(*q));
    uint64_t f = irq_save();
    for (int i = 0; i < ICMP_MAX_SOCKETS; i++) {
        if (s_sockets[i]) continue;
        sock->inet_data = q;
        s_sockets[i] = sock;
        irq_restore(f);
        return q;
    }
    irq_restore(f);
    kfree(q);
    return NULL;
}

static int icmp_sendto(socket_t* sock, const void* buf, uint32_t len, int flags, const struct sockaddr* addr, uint32_t addrlen) {
    (void)flags;
    if (!sock || !buf) return -EINVAL;
    if (!addr) return -EDESTADDRREQ;
    const struct sockaddr_in* sin = (const struct sockaddr_in*)addr;
    if (addrlen < sizeof(*sin)) return -EINVAL;
    if (sin->sin_family != AF_INET) return -EAFNOSUPPORT;
    if (len < sizeof(struct icmp_hdr)) return -EINVAL;
    if (len > 1500 - sizeof(struct ip_hdr)) return -EMSGSIZE;

    kmutex_lock(&sock->lock);
    icmp_queue_t* q = open_queue(sock);
    kmutex_unlock(&sock->lock);
    if (!q) return -ENOBUFS;

    pbuf_t* p = pbuf_alloc();
    if (!p) return -ENOBUFS;
    memcpy(p->payload, buf, len);
    p->len = (uint16_t)len;
    if (p->payload[0] != ICMP_TYPE_ECHO_REQUEST) { /* no forged redirects and the like */
        pbuf_free(p);
        return -EPERM;
    }
    p->flow_labels = flow_process_labels(scheduler_current());
    int ret = ipv4_send(p, sin->sin_addr.s_addr, IPPROTO_ICMP);
    pbuf_free(p);
    return ret == 0 ? (int)len : -EHOSTUNREACH;
}

static int icmp_recvfrom(socket_t* sock, void* buf, uint32_t len, int flags, struct sockaddr* addr, uint32_t* addrlen) {
    if (!sock || !buf) return -EINVAL;
    kmutex_lock(&sock->lock);
    icmp_queue_t* q = open_queue(sock);
    uint32_t timeout = sock->rcvtimeo_ms ? sock->rcvtimeo_ms / 10 + 1 : 0;
    kmutex_unlock(&sock->lock);
    if (!q) return -ENOBUFS;

    process_t* me = scheduler_current();
    uint32_t start = timer_get_ticks();
    uint64_t f = irq_save();
    while (q->count == 0) {
        int err = 0;
        if ((flags & MSG_DONTWAIT) || (sock->flags & SOCK_NONBLOCK)) err = -EAGAIN;
        else if (timeout && timer_get_ticks() - start >= timeout) err = -EAGAIN;
        else if (signal_has_deliverable(me)) err = -EINTR;
        if (err) {
            irq_restore(f);
            return err;
        }
        if (timeout) timer_sleep_enqueue(me, start + timeout);
        scheduler_sleep_channel_irq(&sock->rx_ring.read_wait, f);
        if (timeout) timer_sleep_dequeue(me);
        f = irq_save();
    }
    pbuf_t* p = q->ring[q->head];
    q->head = (q->head + 1) % ICMP_RING;
    q->count--;
    irq_restore(f);

    const struct ip_hdr* ip = (const struct ip_hdr*)(p->payload + p->offset);
    if (addr && addrlen && *addrlen >= sizeof(struct sockaddr_in)) {
        struct sockaddr_in* sin = (struct sockaddr_in*)addr;
        memset(sin, 0, sizeof(*sin));
        sin->sin_family = AF_INET;
        sin->sin_addr.s_addr = ip->src_ip;
        *addrlen = sizeof(*sin);
    }
    uint32_t n = p->len < len ? p->len : len;
    memcpy(buf, p->payload + p->offset, n);
    pbuf_free(p);
    agent_uncharge_mem(sock->creator_agent_id, ICMP_PACKET_PAGES);
    return (int)n;
}

static int icmp_recv(socket_t* sock, void* buf, uint32_t len, int flags) {
    return icmp_recvfrom(sock, buf, len, flags, NULL, NULL);
}

static short icmp_poll(socket_t* sock, short events, void** chan_out) {
    icmp_queue_t* q = sock->inet_data;
    short ready = events & POLLOUT;
    if (events & POLLIN) {
        if (q && q->count) ready |= POLLIN;
        else if (chan_out) *chan_out = &sock->rx_ring.read_wait;
    }
    return ready;
}

static void icmp_close(socket_t* sock) {
    uint64_t f = irq_save();
    for (int i = 0; i < ICMP_MAX_SOCKETS; i++) if (s_sockets[i] == sock) s_sockets[i] = NULL;
    icmp_queue_t* q = sock->inet_data;
    sock->inet_data = NULL;
    irq_restore(f);
    if (!q) return;
    for (; q->count; q->count--, q->head = (q->head + 1) % ICMP_RING) {
        pbuf_free(q->ring[q->head]);
        agent_uncharge_mem(sock->creator_agent_id, ICMP_PACKET_PAGES);
    }
    kfree(q);
}

static int icmp_setsockopt(socket_t* sock, int level, int optname, const void* optval, uint32_t optlen) {
    if (level == SOL_SOCKET && optname == SO_RCVTIMEO && optlen >= sizeof(struct timeval)) {
        const struct timeval* tv = optval;
        sock->rcvtimeo_ms = (uint32_t)(tv->tv_sec * 1000 + tv->tv_usec / 1000);
        return 0;
    }
    return -ENOPROTOOPT;
}

const struct socket_ops icmp_socket_ops = {
    .sendto = icmp_sendto, .recvfrom = icmp_recvfrom, .recv = icmp_recv,
    .poll = icmp_poll, .close = icmp_close, .setsockopt = icmp_setsockopt,
};

/* --- Protocol --- */

void icmp_rx(netdev_t* dev, pbuf_t* pbuf, const struct ip_hdr* ip) {
    if (!dev || !pbuf || !ip) return;

    if (pbuf->len < sizeof(struct icmp_hdr)) {
        pbuf_free(pbuf);
        return;
    }

    struct icmp_hdr* icmp = (struct icmp_hdr*)(pbuf->payload + pbuf->offset);

    /* Verify checksum */
    uint16_t orig_csum = icmp->checksum;
    icmp->checksum = 0;
    uint16_t calc_csum = net_checksum(icmp, pbuf->len);
    icmp->checksum = orig_csum;
    if (orig_csum != calc_csum) {
        pbuf_free(pbuf);
        return;
    }

    if (icmp->type == ICMP_TYPE_ECHO_REQUEST) {
        /* Generate echo reply */
        pbuf_t* reply = pbuf_alloc();
        if (reply) {
            memcpy(reply->payload, pbuf->payload + pbuf->offset, pbuf->len);
            struct icmp_hdr* rep_hdr = (struct icmp_hdr*) reply->payload;
            rep_hdr->type = ICMP_TYPE_ECHO_REPLY;
            rep_hdr->code = 0;
            rep_hdr->checksum = 0;
            rep_hdr->checksum = net_checksum(rep_hdr, pbuf->len);

            reply->len = pbuf->len;
            reply->offset = 0;

            ipv4_send(reply, ip->src_ip, IPPROTO_ICMP);
            pbuf_free(reply);
        }
    } else if (icmp->type == ICMP_TYPE_ECHO_REPLY) {
        deliver_reply(pbuf, ip);
    }

    pbuf_free(pbuf);
}

int icmp_send_echo(uint32_t dst_ip, uint16_t id, uint16_t seq, const void* data, size_t len) {
    size_t total_len = sizeof(struct icmp_hdr) + len;
    if (total_len > PBUF_PAYLOAD_SIZE) return -1;

    pbuf_t* p = pbuf_alloc();
    if (!p) return -1;

    struct icmp_hdr* hdr = (struct icmp_hdr*) p->payload;
    hdr->type = ICMP_TYPE_ECHO_REQUEST;
    hdr->code = 0;
    hdr->checksum = 0;
    hdr->id = htons(id);
    hdr->seq = htons(seq);

    if (data && len > 0) {
        memcpy(p->payload + sizeof(struct icmp_hdr), data, len);
    }

    hdr->checksum = net_checksum(hdr, total_len);
    p->len = total_len;
    p->offset = 0;

    int ret = ipv4_send(p, dst_ip, IPPROTO_ICMP);
    pbuf_free(p);
    return ret;
}

