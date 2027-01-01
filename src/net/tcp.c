#include "tcp.h"
#include "ipv4.h"
#include "kheap.h"
#include "scheduler.h"
#include "timer.h"
#include "errno.h"
#include "console.h"
#include "serial.h"
#include "signal.h"
#include "io.h"
#include "idt.h"
#include "agent.h"
#include "flow.h"
#include "pmm.h"
#include <string.h>

#define TCP_MAX_SOCKETS 64
#define TCP_RX_BUF_SIZE (32 * 1024)
#define TCP_RX_PAGES ((TCP_RX_BUF_SIZE + FRAME_SIZE - 1) / FRAME_SIZE)
#define TCP_MSS         1460

enum tcp_state {
    TCP_STATE_CLOSED = 0,
    TCP_STATE_LISTEN,
    TCP_STATE_SYN_SENT,
    TCP_STATE_SYN_RECEIVED,
    TCP_STATE_ESTABLISHED,
    TCP_STATE_FIN_WAIT_1,
    TCP_STATE_FIN_WAIT_2,
    TCP_STATE_CLOSE_WAIT,
    TCP_STATE_CLOSING,
    TCP_STATE_LAST_ACK,
    TCP_STATE_TIME_WAIT
};

typedef struct tcp_cb {
    int state;
    uint32_t snd_una;     /* Oldest unacknowledged sequence number */
    uint32_t snd_nxt;     /* Next sequence number to send */
    uint32_t snd_wnd;     /* Peer's receive window */
    uint32_t rcv_nxt;     /* Next sequence number we expect to receive */
    uint32_t rcv_wnd;     /* Our receive window */
    uint32_t iss;         /* Initial send sequence number */
    uint32_t irs;         /* Initial receive sequence number */

    /* RTT estimation and RTO backoff */
    uint32_t srtt;
    uint32_t rttvar;
    uint32_t rto;             /* in ticks (1 tick = 10ms) */
    uint32_t rto_backoff;
    uint32_t rtt_seq;
    uint32_t rtt_start_tick;

    /* Congestion control */
    uint32_t cwnd;
    uint32_t ssthresh;

    /* TIME_WAIT tracking */
    uint32_t time_wait_start;

    int connect_wait;
    int connect_status;

    socket_t* parent;     /* For accepted sockets */

    uint8_t* rx_buf;
    int rx_agent_id;
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t rx_count;
} tcp_cb_t;

static socket_t* s_tcp_sockets[TCP_MAX_SOCKETS];
static uint16_t s_next_ephemeral = 49152;

void tcp_init(void) {
    memset(s_tcp_sockets, 0, sizeof(s_tcp_sockets));
}

static uint16_t alloc_ephemeral_port(void) {
    for (int i = 0; i < 16384; i++) {
        uint16_t port = s_next_ephemeral++;
        if (s_next_ephemeral >= 65535) s_next_ephemeral = 49152;

        int used = 0;
        for (int j = 0; j < TCP_MAX_SOCKETS; j++) {
            if (s_tcp_sockets[j] && s_tcp_sockets[j]->local_port == port) {
                used = 1;
                break;
            }
        }
        if (!used) return port;
    }
    return 0;
}

static tcp_cb_t* get_or_create_tcb(socket_t* sock, int agent_id) {
    if (!sock->inet_data) {
        tcp_cb_t* tcb = (tcp_cb_t*) kmalloc(sizeof(tcp_cb_t));
        if (!tcb) return NULL;
        memset(tcb, 0, sizeof(tcp_cb_t));
        tcb->state = TCP_STATE_CLOSED;
        tcb->rcv_wnd = TCP_RX_BUF_SIZE;
        tcb->snd_wnd = 8192;
        tcb->rto = 20; /* 200 ms */
        tcb->rto_backoff = 1;
        tcb->cwnd = TCP_MSS;
        tcb->ssthresh = 65535;
        if (!agent_try_charge_mem(agent_id, TCP_RX_PAGES, "memory: TCP receive buffer")) {
            kfree(tcb);
            return NULL;
        }
        tcb->rx_agent_id = agent_id;
        tcb->rx_buf = (uint8_t*) kmalloc(TCP_RX_BUF_SIZE);
        if (!tcb->rx_buf) {
            agent_uncharge_mem(agent_id, TCP_RX_PAGES);
            kfree(tcb);
            return NULL;
        }
        sock->inet_data = tcb;
    }
    return (tcp_cb_t*) sock->inet_data;
}

/* The other side may have said that it sends nothing more (CLOSE_WAIT); it still listens */
static int can_send(const tcp_cb_t* tcb) {
    return tcb->state == TCP_STATE_ESTABLISHED || tcb->state == TCP_STATE_CLOSE_WAIT;
}

static int tcp_send_segment(socket_t* sock, uint8_t flags, uint32_t seq, uint32_t ack, const void* data, uint32_t len) {
    if (!sock) return -1;

    pbuf_t* p = pbuf_alloc();
    if (!p) return -ENOBUFS;

    struct tcp_hdr* hdr = (struct tcp_hdr*) p->payload;
    hdr->src_port = htons(sock->local_port);
    hdr->dst_port = htons(sock->remote_port);
    hdr->seq = htonl(seq);
    hdr->ack = htonl(ack);
    hdr->data_offset = (5 << 4); /* 5 32-bit words = 20 bytes */
    hdr->flags = flags;
    tcp_cb_t* tcb = (tcp_cb_t*) sock->inet_data;
    uint32_t free_rx = tcb ? (TCP_RX_BUF_SIZE - tcb->rx_count) : 8192;
    hdr->window = htons((uint16_t)(free_rx > 65535 ? 65535 : free_rx));
    hdr->checksum = 0;
    hdr->urgent_ptr = 0;

    if (data && len > 0) {
        memcpy(p->payload + sizeof(struct tcp_hdr), data, len);
        p->flow_labels = flow_process_labels(scheduler_current());
    }

    uint32_t total_tcp_len = sizeof(struct tcp_hdr) + len;
    hdr->checksum = net_checksum_pseudo(hdr, total_tcp_len, sock->local_ip, sock->remote_ip, IPPROTO_TCP);

    p->len = total_tcp_len;
    p->offset = 0;

    int ret = ipv4_send(p, sock->remote_ip, IPPROTO_TCP);
    pbuf_free(p);
    return ret;
}

/*
 * No lock of a connection may be held while a packet is sent: inside the machine the packet is received within
 * this call, which takes the lock of the other end, and the other end may be doing the same towards us.
 * The caller has to look again at what the lock protects.
 */
static int send_unlocked(socket_t* sock, uint8_t flags, uint32_t seq, uint32_t ack, const void* data, uint32_t len) {
    kmutex_unlock(&sock->lock);
    int ret = tcp_send_segment(sock, flags, seq, ack, data, len);
    kmutex_lock(&sock->lock);
    return ret;
}

static int tcp_bind(socket_t* sock, const struct sockaddr* addr, uint32_t addrlen) {
    if (!sock || !addr || addrlen < sizeof(struct sockaddr_in)) return -EINVAL;
    const struct sockaddr_in* sin = (const struct sockaddr_in*) addr;
    if (sin->sin_family != AF_INET) return -EAFNOSUPPORT;

    uint16_t port = ntohs(sin->sin_port);
    kmutex_lock(&sock->lock);

    if (sock->local_port != 0) {
        kmutex_unlock(&sock->lock);
        return -EINVAL;
    }

    if (port != 0 && !sock->reuseaddr) {
        for (int i = 0; i < TCP_MAX_SOCKETS; i++) {
            if (s_tcp_sockets[i] && s_tcp_sockets[i] != sock && s_tcp_sockets[i]->local_port == port) {
                kmutex_unlock(&sock->lock);
                return -EADDRINUSE;
            }
        }
    }

    if (port == 0) {
        port = alloc_ephemeral_port();
        if (port == 0) {
            kmutex_unlock(&sock->lock);
            return -EADDRINUSE;
        }
    }

    int slot = -1;
    for (int i = 0; i < TCP_MAX_SOCKETS; i++) {
        if (!s_tcp_sockets[i] || s_tcp_sockets[i] == sock) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        kmutex_unlock(&sock->lock);
        return -ENOMEM;
    }

    if (!get_or_create_tcb(sock, sock->creator_agent_id)) {
        kmutex_unlock(&sock->lock);
        return -ENOMEM;
    }
    sock->local_ip = sin->sin_addr.s_addr;
    if (sock->local_ip == 0) {
        netdev_t* def = netdev_get_default();
        if (def) sock->local_ip = def->ip;
    }
    sock->local_port = port;
    s_tcp_sockets[slot] = sock;

    kmutex_unlock(&sock->lock);
    return 0;
}

static int tcp_listen(socket_t* sock, int backlog) {
    if (!sock) return -EINVAL;
    kmutex_lock(&sock->lock);

    if (sock->local_port == 0) {
        kmutex_unlock(&sock->lock);
        return -EINVAL;
    }

    tcp_cb_t* tcb = get_or_create_tcb(sock, sock->creator_agent_id);
    if (!tcb) {
        kmutex_unlock(&sock->lock);
        return -ENOMEM;
    }

    tcb->state = TCP_STATE_LISTEN;
    sock->state = SS_LISTENING;
    sock->accept_head = 0;
    sock->accept_tail = 0;
    sock->accept_count = 0;
    sock->accept_backlog = (backlog > 0 && backlog <= UNIX_BACKLOG_MAX) ? backlog : 5;

    kmutex_unlock(&sock->lock);
    return 0;
}

static int tcp_accept(socket_t* sock, struct sockaddr* addr, uint32_t* addrlen, int flags, socket_t** out) {
    if (!sock || !out) return -EINVAL;

    kmutex_lock(&sock->lock);
    if (sock->state != SS_LISTENING) {
        kmutex_unlock(&sock->lock);
        return -EINVAL;
    }

    int nonblock = (flags & (SOCK_NONBLOCK | O_NONBLOCK_LINUX)) ||
                   (sock->flags & (SOCK_NONBLOCK | O_NONBLOCK_LINUX));

    for (;;) {
        uint64_t f = irq_save();
        if (sock->accept_count > 0) {
            socket_t* client = sock->accept_queue[sock->accept_head];
            ((tcp_cb_t*)client->inet_data)->parent = NULL;
            sock->accept_head = (sock->accept_head + 1) % UNIX_BACKLOG_MAX;
            sock->accept_count--;
            irq_restore(f);

            if (addr && addrlen && *addrlen >= sizeof(struct sockaddr_in)) {
                struct sockaddr_in* sin = (struct sockaddr_in*) addr;
                sin->sin_family = AF_INET;
                sin->sin_port = htons(client->remote_port);
                sin->sin_addr.s_addr = client->remote_ip;
                memset(sin->sin_zero, 0, sizeof(sin->sin_zero));
                *addrlen = sizeof(struct sockaddr_in);
            }

            *out = client;
            kmutex_unlock(&sock->lock);
            return 0;
        }
        int shut = sock->shutdown_rd || (sock->state != SS_LISTENING);
        irq_restore(f);

        if (shut) {
            kmutex_unlock(&sock->lock);
            return -EINVAL;
        }
        if (nonblock) {
            kmutex_unlock(&sock->lock);
            return -EAGAIN;
        }
        if (signal_has_deliverable(scheduler_current())) {
            kmutex_unlock(&sock->lock);
            return -EINTR;
        }

        kmutex_unlock(&sock->lock);
        uint64_t wait_f = irq_save();
        if (sock->accept_count == 0 && !sock->shutdown_rd && sock->state == SS_LISTENING) {
            process_t* me = scheduler_current();
            if (me) {
                me->state = PROC_WAITING;
                me->wait_channel = &sock->accept_wait;
                scheduler_wait_or_idle(me);
                me->wait_channel = 0;
                me->num_poll_channels = 0;
            }
        }
        irq_restore(wait_f);
        kmutex_lock(&sock->lock);
        if (sock->state != SS_LISTENING) {
            kmutex_unlock(&sock->lock);
            return -EINVAL;
        }
    }
}

static int tcp_connect(socket_t* sock, const struct sockaddr* addr, uint32_t addrlen) {
    if (!sock || !addr || addrlen < sizeof(struct sockaddr_in)) return -EINVAL;
    const struct sockaddr_in* sin = (const struct sockaddr_in*) addr;
    if (sin->sin_family != AF_INET) return -EAFNOSUPPORT;

    if (sock->local_port == 0) {
        struct sockaddr_in local_sin;
        local_sin.sin_family = AF_INET;
        local_sin.sin_port = 0;
        local_sin.sin_addr.s_addr = 0;
        int err = tcp_bind(sock, (struct sockaddr*)&local_sin, sizeof(local_sin));
        if (err < 0) return err;
    }

    kmutex_lock(&sock->lock);

    sock->remote_ip = sin->sin_addr.s_addr;
    sock->remote_port = ntohs(sin->sin_port);

    if (sock->local_ip == 0) {
        if (sock->remote_ip == 0x0100007Fu) {
            sock->local_ip = 0x0100007Fu;
        } else {
            netdev_t* def = netdev_get_default();
            if (def) sock->local_ip = def->ip;
        }
    }

    tcp_cb_t* tcb = get_or_create_tcb(sock, sock->creator_agent_id);
    if (!tcb) {
        kmutex_unlock(&sock->lock);
        return -ENOMEM;
    }

    uint64_t cf = irq_save();
    tcb->iss = timer_get_ticks() * 1000 + (uint32_t)(uintptr_t)sock;
    tcb->snd_una = tcb->iss;
    tcb->snd_nxt = tcb->iss + 1;
    tcb->state = TCP_STATE_SYN_SENT;
    tcb->connect_status = 0;
    uint32_t syn_seq = tcb->iss;
    irq_restore(cf);

    /* Send SYN */
    int sret = send_unlocked(sock, TCP_SYN, syn_seq, 0, NULL, 0);

    process_t* caller = scheduler_current();
    int is_nb = (sock->flags & (SOCK_NONBLOCK | O_NONBLOCK_LINUX)) ||
                (caller && (caller->current_op_flags & (O_NONBLOCK | O_NONBLOCK_LINUX)));
    if (is_nb) {
        cf = irq_save();
        int cur_state = (sock->inet_data == tcb) ? tcb->state : TCP_STATE_CLOSED;
        irq_restore(cf);
        if (cur_state == TCP_STATE_ESTABLISHED || cur_state == TCP_STATE_CLOSE_WAIT) {
            sock->state = SS_CONNECTED;
            kmutex_unlock(&sock->lock);
            return 0;
        }
        if (cur_state == TCP_STATE_SYN_SENT) {
            kmutex_unlock(&sock->lock);
            return -EINPROGRESS;
        }
    }

    /* Wait for 3-way handshake completion */
    uint32_t start_time = timer_get_ticks();
    uint32_t timeout_ticks = 300; /* 3 seconds */
    uint32_t last_syn_tick = start_time;

    for (;;) {
        cf = irq_save();
        int cur_state = sock->inet_data == tcb ? tcb->state : TCP_STATE_CLOSED;
        irq_restore(cf);

        if (cur_state != TCP_STATE_SYN_SENT) break;

        if (timer_get_ticks() - start_time > timeout_ticks) {
            cf = irq_save();
            if (sock->inet_data == tcb) tcb->state = TCP_STATE_CLOSED;
            irq_restore(cf);
            kmutex_unlock(&sock->lock);
            return -ETIMEDOUT;
        }

        if (signal_has_deliverable(scheduler_current())) {
            kmutex_unlock(&sock->lock);
            return -EINTR;
        }

        /* Retransmit SYN if unacknowledged (every 500ms or immediately if first attempt failed) */
        if (sret < 0 || (timer_get_ticks() - last_syn_tick >= 50)) {
            sret = send_unlocked(sock, TCP_SYN, syn_seq, 0, NULL, 0);
            last_syn_tick = timer_get_ticks();
        }

        kmutex_unlock(&sock->lock);
        uint64_t wait_f = irq_save();
        if (sock->inet_data == tcb && tcb->state == TCP_STATE_SYN_SENT) {
            process_t* me = scheduler_current();
            if (me) {
                me->state = PROC_WAITING;
                me->wait_channel = &tcb->connect_wait;
                timer_sleep_enqueue(me, timer_get_ticks() + 25);
                scheduler_wait_or_idle(me);
                timer_sleep_dequeue(me);
                me->wait_channel = 0;
                me->num_poll_channels = 0;
            }
        }
        irq_restore(wait_f);
        kmutex_lock(&sock->lock);
        tcb = (tcp_cb_t*) sock->inet_data;
        if (!tcb) {
            kmutex_unlock(&sock->lock);
            return -ECONNRESET;
        }
    }

    cf = irq_save();
    int established = can_send(tcb); /* the other side can have said already that it sends nothing more */
    irq_restore(cf);
    if (!established) {
        kmutex_unlock(&sock->lock);
        return -ECONNREFUSED;
    }

    sock->state = SS_CONNECTED;
    kmutex_unlock(&sock->lock);
    return 0;
}

static int tcp_send(socket_t* sock, const void* buf, uint32_t len, int flags) {
    (void)flags;
    if (!sock || !buf) return -EINVAL;

    kmutex_lock(&sock->lock);
    tcp_cb_t* tcb = (tcp_cb_t*) sock->inet_data;

    if (tcb && tcb->state == TCP_STATE_TIME_WAIT) {
        if (timer_get_ticks() - tcb->time_wait_start >= 40) {
            tcb->state = TCP_STATE_CLOSED;
        }
    }
    if (!tcb || !can_send(tcb)) {
        kmutex_unlock(&sock->lock);
        return -ENOTCONN;
    }

    const uint8_t* ptr = (const uint8_t*) buf;
    uint32_t remaining = len;
    int failures = 0;
    /* What the other side has is never reported as an error: the program would send it a second time */
#ifdef MYOS_MUTATE_TCP_RESEND
    #define SENT_OR(error) (error)
#else
    #define SENT_OR(error) (ptr != (const uint8_t*) buf ? (int)(ptr - (const uint8_t*) buf) : (error))
#endif

    while (remaining > 0) {
        uint32_t chunk = (remaining > TCP_MSS) ? TCP_MSS : remaining;
        uint64_t sf = irq_save();
        /* Not more than the other side has room for. Without room, wait until it reports some, and ask now and then
         * with a single byte, because that report can get lost. */
#ifndef MYOS_MUTATE_TCP_OVERLAP
        const uint32_t room_asked = timer_get_ticks();
        while (sock->inet_data == tcb && can_send(tcb) && tcb->snd_wnd == 0) {
            process_t* me = scheduler_current();
            if (timer_get_ticks() - room_asked >= 50) break;
            if (me && (me->sig_pending & sigmask(SIGKILL))) {
                irq_restore(sf);
                kmutex_unlock(&sock->lock);
                return SENT_OR(-EINTR);
            }
            irq_restore(sf);
            kmutex_unlock(&sock->lock);
            sf = irq_save();
            if (sock->inet_data == tcb && tcb->snd_wnd == 0 && me) {
                me->state = PROC_WAITING;
                me->wait_channel = &sock->rx_ring.write_wait;
                timer_sleep_enqueue(me, timer_get_ticks() + 10);
                scheduler_wait_or_idle(me);
                timer_sleep_dequeue(me);
                me->wait_channel = 0;
                me->num_poll_channels = 0;
            }
            irq_restore(sf);
            kmutex_lock(&sock->lock);
            sf = irq_save();
        }
        if (sock->inet_data == tcb && chunk > tcb->snd_wnd) chunk = tcb->snd_wnd ? tcb->snd_wnd : 1;
#endif
        if (sock->inet_data != tcb || !can_send(tcb)) {
            irq_restore(sf);
            kmutex_unlock(&sock->lock);
            return SENT_OR(-ENOTCONN);
        }
        uint32_t seq = tcb->snd_nxt;
        uint32_t expected_ack = seq + chunk;
        uint32_t cur_rcv_nxt = tcb->rcv_nxt;
        tcb->snd_nxt = expected_ack;
        if (tcb->rtt_seq == 0) {
            tcb->rtt_seq = expected_ack;
            tcb->rtt_start_tick = timer_get_ticks();
        }
        irq_restore(sf);

        int ret = send_unlocked(sock, TCP_ACK | TCP_PSH, seq, cur_rcv_nxt, ptr, chunk);
#ifdef MYOS_MUTATE_TCP_RESEND
        if (ret < 0) {
#else
        if (ret < 0 && net_killswitch_active()) {
#endif
            sf = irq_save();
            if (sock->inet_data == tcb && tcb->snd_nxt == expected_ack) {
                tcb->snd_nxt = seq;
            }
            irq_restore(sf);
            kmutex_unlock(&sock->lock);
            return SENT_OR(ret);
        }
        /* Any other failure, such as no free buffer for a moment, is like a packet that got lost: it is sent again below */

        /* Wait for ACK or retransmit with exponential backoff */
        uint32_t send_tick = timer_get_ticks();
        for (;;) {
            sf = irq_save();
            if (sock->inet_data != tcb) {
                irq_restore(sf);
                kmutex_unlock(&sock->lock);
                return SENT_OR(-ENOTCONN);
            }
            if ((int32_t)(tcb->snd_una - expected_ack) >= 0) { /* arrived, whatever became of the connection since */
                irq_restore(sf);
                break;
            }
            if (!can_send(tcb)) {
                irq_restore(sf);
                kmutex_unlock(&sock->lock);
                return SENT_OR(-EPIPE);
            }
            uint32_t current_rto = (tcb->rto > 0 ? tcb->rto : 20) * (tcb->rto_backoff > 0 ? tcb->rto_backoff : 1);
            if (current_rto > 300) current_rto = 300;
            uint32_t rtx_ack = tcb->rcv_nxt;
            uint32_t have = tcb->snd_una - seq; /* a part of it can have arrived */
            if (have > chunk) have = 0;
#ifdef MYOS_MUTATE_TCP_OVERLAP
            have = 0;
#endif
            irq_restore(sf);

            if (timer_get_ticks() - send_tick > current_rto) {
                if (send_unlocked(sock, TCP_ACK | TCP_PSH, seq + have, rtx_ack, ptr + have, chunk - have) < 0 && ++failures > 8) {
                    kmutex_unlock(&sock->lock); /* the network is gone, not only busy */
                    return SENT_OR(-ETIMEDOUT);
                }
                sf = irq_save();
                if (sock->inet_data == tcb) {
                    tcb->rto_backoff = (tcb->rto_backoff < 8) ? (tcb->rto_backoff * 2) : 16;
                    tcb->ssthresh = (tcb->cwnd / 2 < 2 * TCP_MSS) ? 2 * TCP_MSS : tcb->cwnd / 2;
                    tcb->cwnd = TCP_MSS;
                }
                irq_restore(sf);
                send_tick = timer_get_ticks();
            }

            /* Other signals wait: this packet is on its way, and the program could not know whether it arrived */
            if (scheduler_current() && (scheduler_current()->sig_pending & sigmask(SIGKILL))) {
                kmutex_unlock(&sock->lock);
                return SENT_OR(-EINTR);
            }
            kmutex_unlock(&sock->lock);
            uint64_t wait_f = irq_save();
            if (sock->inet_data == tcb &&
                can_send(tcb) &&
                (int32_t)(tcb->snd_una - expected_ack) < 0) {
                process_t* me = scheduler_current();
                if (me) {
                    me->state = PROC_WAITING;
                    me->wait_channel = &sock->rx_ring.write_wait;
                    timer_sleep_enqueue(me, timer_get_ticks() + 10);
                    scheduler_wait_or_idle(me);
                    timer_sleep_dequeue(me);
                    me->wait_channel = 0;
                    me->num_poll_channels = 0;
                }
            }
            irq_restore(wait_f);
            kmutex_lock(&sock->lock);
        }

        ptr += chunk;
        remaining -= chunk;
        failures = 0;
    }
    #undef SENT_OR

    kmutex_unlock(&sock->lock);
    return (int)len;
}

static int tcp_recv(socket_t* sock, void* buf, uint32_t len, int flags) {
    if (!sock || !buf) return -EINVAL;

    kmutex_lock(&sock->lock);
    tcp_cb_t* tcb = (tcp_cb_t*) sock->inet_data;

    if (tcb && tcb->state == TCP_STATE_TIME_WAIT) {
        if (timer_get_ticks() - tcb->time_wait_start >= 40) {
            tcb->state = TCP_STATE_CLOSED;
        }
    }
    if (!tcb) {
        kmutex_unlock(&sock->lock);
        return -ENOTCONN;
    }

    process_t* caller = scheduler_current();
    int nonblock = (flags & MSG_DONTWAIT) ||
                   (sock->flags & (SOCK_NONBLOCK | O_NONBLOCK_LINUX)) ||
                   (caller && (caller->current_op_flags & (O_NONBLOCK | O_NONBLOCK_LINUX)));
    uint32_t start_time = timer_get_ticks();
    uint32_t timeout_ticks = sock->rcvtimeo_ms ? (sock->rcvtimeo_ms / 10 + 1) : 0;

    for (;;) {
        uint64_t rf = irq_save();
        uint32_t avail = tcb->rx_count;
        int cur_state = tcb->state;
        int shut = sock->shutdown_rd;
        irq_restore(rf);

        if (avail > 0) break;

        if (cur_state == TCP_STATE_CLOSE_WAIT || cur_state == TCP_STATE_CLOSED || shut) {
            kmutex_unlock(&sock->lock);
            return 0; /* EOF */
        }
        if (nonblock) {
            kmutex_unlock(&sock->lock);
            return -EAGAIN;
        }
        if (timeout_ticks > 0 && (timer_get_ticks() - start_time >= timeout_ticks)) {
            kmutex_unlock(&sock->lock);
            return -ETIMEDOUT;
        }

        if (signal_has_deliverable(scheduler_current())) {
            kmutex_unlock(&sock->lock);
            return -EINTR;
        }

        uint32_t wait_ticks = (timeout_ticks > 0) ? (timeout_ticks - (timer_get_ticks() - start_time)) : 50;
        if (wait_ticks > 50) wait_ticks = 50;
        if (wait_ticks == 0) wait_ticks = 1;

        kmutex_unlock(&sock->lock);
        uint64_t wait_f = irq_save();
        if (sock->inet_data == tcb &&
            tcb->rx_count == 0 &&
            tcb->state != TCP_STATE_CLOSE_WAIT &&
            tcb->state != TCP_STATE_CLOSED &&
            !sock->shutdown_rd) {
            process_t* me = scheduler_current();
            if (me) {
                me->state = PROC_WAITING;
                me->wait_channel = &sock->rx_ring.read_wait;
                timer_sleep_enqueue(me, timer_get_ticks() + wait_ticks);
                scheduler_wait_or_idle(me);
                timer_sleep_dequeue(me);
                me->wait_channel = 0;
                me->num_poll_channels = 0;
            }
        }
        irq_restore(wait_f);
        kmutex_lock(&sock->lock);
        tcb = (tcp_cb_t*) sock->inet_data;
        if (!tcb) {
            kmutex_unlock(&sock->lock);
            return 0;
        }
    }

    uint64_t rf = irq_save();
    uint32_t avail = tcb->rx_count;
    irq_restore(rf);

    uint32_t to_copy = (avail < len) ? avail : len;
    uint32_t head = tcb->rx_head;
    uint32_t part = TCP_RX_BUF_SIZE - head;
    if (part > to_copy) part = to_copy;
    memcpy(buf, tcb->rx_buf + head, part);
    memcpy((uint8_t*)buf + part, tcb->rx_buf, to_copy - part);
    head = (head + to_copy) % TCP_RX_BUF_SIZE;

    rf = irq_save();
    tcb->rx_head = head;
    tcb->rx_count -= to_copy;
    int send_win_ack = (tcb->state == TCP_STATE_ESTABLISHED && (TCP_RX_BUF_SIZE - tcb->rx_count >= TCP_MSS));
    uint32_t win_seq = tcb->snd_nxt;
    uint32_t win_ack = tcb->rcv_nxt;
    irq_restore(rf);

    kmutex_unlock(&sock->lock);
    /* If window was small and now opened, send an update ACK */
    if (send_win_ack) {
        tcp_send_segment(sock, TCP_ACK, win_seq, win_ack, NULL, 0);
    }
    return (int)to_copy;
}

static int tcp_shutdown(socket_t* sock, int how) {
    if (!sock) return -EINVAL;
    kmutex_lock(&sock->lock);
    tcp_cb_t* tcb = (tcp_cb_t*) sock->inet_data;

    if (tcb && tcb->state == TCP_STATE_TIME_WAIT) {
        if (timer_get_ticks() - tcb->time_wait_start >= 40) {
            tcb->state = TCP_STATE_CLOSED;
        }
    }
    if (tcb && tcb->state == TCP_STATE_ESTABLISHED) {
        if (how == SHUT_WR || how == SHUT_RDWR) {
            tcb->state = TCP_STATE_FIN_WAIT_1; /* before the answer can come */
            tcb->snd_nxt++;
            send_unlocked(sock, TCP_FIN | TCP_ACK, tcb->snd_nxt - 1, tcb->rcv_nxt, NULL, 0);
        }
        if (how == SHUT_RD || how == SHUT_RDWR) {
            sock->shutdown_rd = 1;
            scheduler_wake_channel(&sock->rx_ring.read_wait);
        }
    }
    kmutex_unlock(&sock->lock);
    return 0;
}

static short tcp_poll(socket_t* sock, short events, void** chan_out) {
    if (!sock) return 0;
    short revents = 0;

    kmutex_lock(&sock->lock);
    tcp_cb_t* tcb = (tcp_cb_t*) sock->inet_data;

    if (tcb && tcb->state == TCP_STATE_TIME_WAIT) {
        if (timer_get_ticks() - tcb->time_wait_start >= 40) {
            tcb->state = TCP_STATE_CLOSED;
        }
    }

    if (sock->state == SS_LISTENING) {
        if (sock->accept_count > 0) {
            revents |= 1; /* POLLIN */
        } else if (chan_out) {
            *chan_out = &sock->accept_wait;
        }
        kmutex_unlock(&sock->lock);
        return revents;
    }

    if ((events & 1) /* POLLIN */) {
        if ((tcb && tcb->rx_count > 0) || sock->shutdown_rd || (tcb && tcb->state == TCP_STATE_CLOSE_WAIT)) {
            revents |= 1;
        } else if (chan_out) {
            *chan_out = &sock->rx_ring.read_wait;
        }
    }
    if ((events & 4) /* POLLOUT */) {
        if (tcb && tcb->state == TCP_STATE_ESTABLISHED) {
            revents |= 4;
        } else if (tcb && tcb->state == TCP_STATE_SYN_SENT && chan_out && !*chan_out) {
            *chan_out = &tcb->connect_wait;
        }
    }
    kmutex_unlock(&sock->lock);
    return revents;
}

static void tcp_close(socket_t* sock) {
    if (!sock) return;

    kmutex_lock(&sock->lock);
    tcp_cb_t* tcb = (tcp_cb_t*) sock->inet_data;
    socket_t* pending[TCP_MAX_SOCKETS];
    size_t pending_count = 0;
    uint64_t f = irq_save();
    if (sock->state == SS_LISTENING) {
        for (int i = 0; i < TCP_MAX_SOCKETS; ++i) {
            socket_t* child = s_tcp_sockets[i];
            tcp_cb_t* connection = child ? child->inet_data : NULL;
            if (connection && connection->parent == sock) {
                connection->parent = NULL;
                pending[pending_count++] = child;
                s_tcp_sockets[i] = NULL;
            }
        }
        sock->accept_count = 0;
        if (tcb) tcb->state = TCP_STATE_CLOSED;
    }
    sock->state = SS_CLOSED;
    irq_restore(f);

    if (tcb && tcb->state == TCP_STATE_TIME_WAIT) {
        if (timer_get_ticks() - tcb->time_wait_start >= 40) {
            tcb->state = TCP_STATE_CLOSED;
        }
    }
    if (tcb) {
        if (tcb->state == TCP_STATE_ESTABLISHED) {
            tcb->state = TCP_STATE_FIN_WAIT_1; /* before the answer can come */
            tcb->snd_nxt++;
            send_unlocked(sock, TCP_FIN | TCP_ACK, tcb->snd_nxt - 1, tcb->rcv_nxt, NULL, 0);
        } else if (tcb->state == TCP_STATE_CLOSE_WAIT) {
            tcb->state = TCP_STATE_LAST_ACK;
            tcb->snd_nxt++;
            send_unlocked(sock, TCP_FIN | TCP_ACK, tcb->snd_nxt - 1, tcb->rcv_nxt, NULL, 0);
        }
    }

    for (int i = 0; i < TCP_MAX_SOCKETS; i++) {
        if (s_tcp_sockets[i] == sock) {
            uint64_t cf = irq_save();
            s_tcp_sockets[i] = NULL;
            irq_restore(cf);
            break;
        }
    }

    if (tcb) {
        uint64_t cf = irq_save();
        void* rbuf = tcb->rx_buf;
        sock->inet_data = NULL;
        irq_restore(cf);
        if (rbuf) {
            kfree(rbuf);
            agent_uncharge_mem(tcb->rx_agent_id, TCP_RX_PAGES);
        }
        kfree(tcb);
    }
    kmutex_unlock(&sock->lock);
    for (size_t i = 0; i < pending_count; ++i) {
        tcp_close(pending[i]);
        socket_unref(pending[i]);
    }
}

static int tcp_getsockname(socket_t* sock, struct sockaddr* addr, uint32_t* addrlen) {
    if (!sock || !addr || !addrlen || *addrlen < sizeof(struct sockaddr_in)) return -EINVAL;
    struct sockaddr_in* sin = (struct sockaddr_in*) addr;
    sin->sin_family = AF_INET;
    sin->sin_port = htons(sock->local_port);
    sin->sin_addr.s_addr = sock->local_ip;
    memset(sin->sin_zero, 0, sizeof(sin->sin_zero));
    *addrlen = sizeof(struct sockaddr_in);
    return 0;
}

static int tcp_getpeername(socket_t* sock, struct sockaddr* addr, uint32_t* addrlen) {
    if (!sock || !addr || !addrlen || *addrlen < sizeof(struct sockaddr_in)) return -EINVAL;
    if (sock->state != SS_CONNECTED && sock->remote_ip == 0) return -ENOTCONN;
    struct sockaddr_in* sin = (struct sockaddr_in*) addr;
    sin->sin_family = AF_INET;
    sin->sin_port = htons(sock->remote_port);
    sin->sin_addr.s_addr = sock->remote_ip;
    memset(sin->sin_zero, 0, sizeof(sin->sin_zero));
    *addrlen = sizeof(struct sockaddr_in);
    return 0;
}

static int tcp_setsockopt(socket_t* sock, int level, int optname, const void* optval, uint32_t optlen) {
    if (!sock || !optval) return -EINVAL;
    if (level == SOL_SOCKET) {
        if (optname == SO_REUSEADDR && optlen >= sizeof(int)) {
            sock->reuseaddr = *(const int*)optval;
            return 0;
        }
        if ((optname == 9 /* SO_KEEPALIVE */ || optname == 7 /* SO_SNDBUF */ ||
             optname == 8 /* SO_RCVBUF */ || optname == 30 /* SO_LINGER? no 13 */ || optname == 15 /* SO_REUSEPORT */)) {
            return 0;
        }
        if (optname == SO_RCVTIMEO && optlen >= sizeof(struct timeval)) {
            const struct timeval* tv = (const struct timeval*) optval;
            sock->rcvtimeo_ms = (uint32_t)(tv->tv_sec * 1000 + tv->tv_usec / 1000);
            return 0;
        }
    } else if (level == 6 /* SOL_TCP / IPPROTO_TCP */) {
        return 0;
    }
    return -ENOPROTOOPT;
}

static int tcp_getsockopt(socket_t* sock, int level, int optname, void* optval, uint32_t* optlen) {
    if (!sock || !optval || !optlen) return -EINVAL;
    if (level == SOL_SOCKET) {
        if (optname == SO_REUSEADDR && *optlen >= sizeof(int)) {
            *(int*)optval = sock->reuseaddr;
            *optlen = sizeof(int);
            return 0;
        }
        if (optname == SO_TYPE && *optlen >= sizeof(int)) {
            *(int*)optval = SOCK_STREAM;
            *optlen = sizeof(int);
            return 0;
        }
        if (optname == SO_ERROR && *optlen >= sizeof(int)) {
            tcp_cb_t* tcb = (tcp_cb_t*) sock->inet_data;
            int err = 0;
            if (tcb && tcb->connect_status < 0) {
                err = -tcb->connect_status;
                tcb->connect_status = 0;
            }
            *(int*)optval = err;
            *optlen = sizeof(int);
            return 0;
        }
        if ((optname == 7 /* SO_SNDBUF */ || optname == 8 /* SO_RCVBUF */) && *optlen >= sizeof(int)) {
            *(int*)optval = 65536;
            *optlen = sizeof(int);
            return 0;
        }
        if (optname == 30 /* SO_ACCEPTCONN */ && *optlen >= sizeof(int)) {
            *(int*)optval = (sock->state == SS_LISTENING) ? 1 : 0;
            *optlen = sizeof(int);
            return 0;
        }
        if (optname == 38 /* SO_PROTOCOL */ && *optlen >= sizeof(int)) {
            *(int*)optval = sock->protocol ? sock->protocol : 6 /* IPPROTO_TCP */;
            *optlen = sizeof(int);
            return 0;
        }
        if (optname == 39 /* SO_DOMAIN */ && *optlen >= sizeof(int)) {
            *(int*)optval = sock->domain;
            *optlen = sizeof(int);
            return 0;
        }
    }
    return -ENOPROTOOPT;
}

const struct socket_ops tcp_socket_ops = {
    .bind = tcp_bind,
    .listen = tcp_listen,
    .accept = tcp_accept,
    .connect = tcp_connect,
    .send = tcp_send,
    .recv = tcp_recv,
    .sendto = NULL,
    .recvfrom = NULL,
    .shutdown = tcp_shutdown,
    .poll = tcp_poll,
    .close = tcp_close,
    .getsockname = tcp_getsockname,
    .getpeername = tcp_getpeername,
    .setsockopt = tcp_setsockopt,
    .getsockopt = tcp_getsockopt
};

void tcp_rx(netdev_t* dev, pbuf_t* pbuf, const struct ip_hdr* ip) {
    (void)dev;
    if (!pbuf || !ip) return;

    if (pbuf->len < sizeof(struct tcp_hdr)) {
        pbuf_free(pbuf);
        return;
    }

    struct tcp_hdr* tcp = (struct tcp_hdr*)(pbuf->payload + pbuf->offset);
    uint16_t src_port = ntohs(tcp->src_port);
    uint16_t dst_port = ntohs(tcp->dst_port);
    uint32_t seq = ntohl(tcp->seq);
    uint32_t ack = ntohl(tcp->ack);
    uint8_t flags = tcp->flags;
    uint32_t hdr_len = (tcp->data_offset >> 4) * 4;

    if (hdr_len < sizeof(struct tcp_hdr) || hdr_len > pbuf->len) {
        pbuf_free(pbuf);
        return;
    }

    uint32_t payload_len = pbuf->len - hdr_len;
    const uint8_t* payload = pbuf->payload + pbuf->offset + hdr_len;

    /* 1. Look for connected socket match */
    socket_t* sock = NULL;
    for (int i = 0; i < TCP_MAX_SOCKETS; i++) {
        socket_t* s = s_tcp_sockets[i];
        if (s && s->local_port == dst_port && s->remote_port == src_port && s->remote_ip == ip->src_ip) {
            sock = s;
            break;
        }
    }

    /* 2. Look for listening socket match if not connected */
    if (!sock) {
        for (int i = 0; i < TCP_MAX_SOCKETS; i++) {
            socket_t* s = s_tcp_sockets[i];
            if (s && s->local_port == dst_port && s->state == SS_LISTENING) {
                sock = s;
                break;
            }
        }
    }

    if (!sock) {
        /* Send RST if not listening or connected */
        if (!(flags & TCP_RST)) {
            pbuf_t* rst = pbuf_alloc();
            if (rst) {
                struct tcp_hdr* r = (struct tcp_hdr*) rst->payload;
                r->src_port = htons(dst_port);
                r->dst_port = htons(src_port);
                r->seq = htonl(flags & TCP_ACK ? ack : 0);
                r->ack = htonl(seq + payload_len + ((flags & (TCP_SYN | TCP_FIN)) ? 1 : 0));
                r->data_offset = (5 << 4);
                r->flags = TCP_RST | (flags & TCP_ACK ? 0 : TCP_ACK);
                r->window = 0;
                r->checksum = 0;
                r->urgent_ptr = 0;
                r->checksum = net_checksum_pseudo(r, sizeof(struct tcp_hdr), ip->dst_ip, ip->src_ip, IPPROTO_TCP);
                rst->len = sizeof(struct tcp_hdr);
                rst->offset = 0;
                ipv4_send(rst, ip->src_ip, IPPROTO_TCP);
                pbuf_free(rst);
            }
        }
        pbuf_free(pbuf);
        return;
    }

    int is_isr = in_interrupt();
    if (!is_isr) kmutex_lock(&sock->lock);
    uint64_t rx_irq_f = irq_save();
    tcp_cb_t* tcb = (tcp_cb_t*) sock->inet_data;

    if (tcb && tcb->state == TCP_STATE_TIME_WAIT) {
        if (timer_get_ticks() - tcb->time_wait_start >= 40) {
            tcb->state = TCP_STATE_CLOSED;
        }
    }

    /* How much the other side can take. A larger window lets a waiting sender go on. */
    const uint32_t window = ntohs(tcp->window);
    int window_grew = 0;
    if (tcb && (flags & TCP_ACK) && !(flags & TCP_RST)) {
        window_grew = window > tcb->snd_wnd;
        tcb->snd_wnd = window;
    }

    /* 2. Handle RST flag on matching socket */
    if (flags & TCP_RST) {
        if (tcb && tcb->state != TCP_STATE_CLOSED && tcb->state != TCP_STATE_LISTEN) {
            tcb->state = TCP_STATE_CLOSED;
            sock->state = SS_UNCONNECTED;
            sock->so_error = ECONNRESET;
            scheduler_wake_channel(&tcb->connect_wait);
            scheduler_wake_channel(&sock->rx_ring.read_wait);
            scheduler_wake_channel(&sock->rx_ring.write_wait);
        }
        irq_restore(rx_irq_f);
        if (!is_isr) kmutex_unlock(&sock->lock);
        pbuf_free(pbuf);
        return;
    }

    /* Listening socket receiving SYN */
    if (sock->state == SS_LISTENING && (flags & TCP_SYN) && !(flags & TCP_ACK)) {
        /* Bounded SYN backlog & SYN flood defense: limit half-open connections */
        int pending_syns = 0;
        for (int i = 0; i < TCP_MAX_SOCKETS; i++) {
            if (s_tcp_sockets[i] && s_tcp_sockets[i]->inet_data) {
                tcp_cb_t* c = (tcp_cb_t*) s_tcp_sockets[i]->inet_data;
                if (c->parent == sock && c->state == TCP_STATE_SYN_RECEIVED) {
                    pending_syns++;
                }
            }
        }
        if (pending_syns >= sock->accept_backlog * 2 || pending_syns >= 8) {
            irq_restore(rx_irq_f);
            if (!is_isr) kmutex_unlock(&sock->lock);
            pbuf_free(pbuf);
            return;
        }

        if (sock->accept_count < sock->accept_backlog) {
            /* Find slot in s_tcp_sockets for child */
            int child_slot = -1;
            for (int i = 0; i < TCP_MAX_SOCKETS; i++) {
                if (!s_tcp_sockets[i]) {
                    child_slot = i;
                    break;
                }
            }
            if (child_slot >= 0) {
                if (!is_isr) irq_restore(rx_irq_f);
                socket_t* child = socket_alloc(AF_INET, SOCK_STREAM, 0);
                if (!is_isr) rx_irq_f = irq_save();
                if (child) {
                    child->local_ip = ip->dst_ip;
                    child->local_port = dst_port;
                    child->remote_ip = ip->src_ip;
                    child->remote_port = src_port;
                    child->ops = &tcp_socket_ops;
                    s_tcp_sockets[child_slot] = child;

                    if (!is_isr) irq_restore(rx_irq_f);
                    tcp_cb_t* c_tcb = get_or_create_tcb(child, sock->creator_agent_id);
                    if (!is_isr) rx_irq_f = irq_save();
                    if (c_tcb) {
                        c_tcb->parent = sock;
                        c_tcb->irs = seq;
                        c_tcb->rcv_nxt = seq + 1;
                        c_tcb->iss = timer_get_ticks() * 1000 + (uint32_t)(uintptr_t)child;
                        c_tcb->snd_nxt = c_tcb->iss;
                        c_tcb->snd_una = c_tcb->iss;
                        c_tcb->snd_wnd = window;
                        c_tcb->state = TCP_STATE_SYN_RECEIVED;
                        uint32_t send_seq = c_tcb->snd_nxt;
                        uint32_t send_ack = c_tcb->rcv_nxt;
                        c_tcb->snd_nxt++;

                        irq_restore(rx_irq_f);
                        socket_ref(child);
                        if (!is_isr) kmutex_unlock(&sock->lock);
                        tcp_send_segment(child, TCP_SYN | TCP_ACK, send_seq, send_ack, NULL, 0);
                        socket_unref(child);
                        pbuf_free(pbuf);
                        return;
                    } else {
                        s_tcp_sockets[child_slot] = NULL;
                        socket_unref(child);
                    }
                }
            }
        }
        irq_restore(rx_irq_f);
        if (!is_isr) kmutex_unlock(&sock->lock);
        pbuf_free(pbuf);
        return;
    }

    if (!tcb) {
        irq_restore(rx_irq_f);
        if (!is_isr) kmutex_unlock(&sock->lock);
        pbuf_free(pbuf);
        return;
    }

    /* Handshake processing */
    if (tcb->state == TCP_STATE_SYN_SENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            tcb->irs = seq;
            tcb->rcv_nxt = seq + 1;
            tcb->snd_una = ack;
            tcb->state = TCP_STATE_ESTABLISHED;
            sock->state = SS_CONNECTED;
            uint32_t send_seq = tcb->snd_nxt;
            uint32_t send_ack = tcb->rcv_nxt;

            scheduler_wake_channel(&tcb->connect_wait);
            scheduler_wake_channel(&sock->rx_ring.write_wait);
            irq_restore(rx_irq_f);
            if (!is_isr) kmutex_unlock(&sock->lock);
            tcp_send_segment(sock, TCP_ACK, send_seq, send_ack, NULL, 0);
            pbuf_free(pbuf);
            return;
        }
        irq_restore(rx_irq_f);
        if (!is_isr) kmutex_unlock(&sock->lock);
        pbuf_free(pbuf);
        return;
    }

    if (tcb->state == TCP_STATE_SYN_RECEIVED) {
        if (flags & TCP_ACK) {
            tcb->snd_una = ack;
            tcb->state = TCP_STATE_ESTABLISHED;
            sock->state = SS_CONNECTED;

            socket_t* listener = tcb->parent;
            if (listener) {
                socket_ref(listener);
                if (!is_isr) {
                    irq_restore(rx_irq_f);
                    kmutex_lock(&listener->lock);
                    rx_irq_f = irq_save();
                }
                if (tcb->parent == listener && listener->state == SS_LISTENING &&
                    listener->accept_count < UNIX_BACKLOG_MAX) {
                    listener->accept_queue[listener->accept_tail] = sock;
                    listener->accept_tail = (listener->accept_tail + 1) % UNIX_BACKLOG_MAX;
                    listener->accept_count++;
                    scheduler_wake_channel(&listener->accept_wait);
                }
                if (!is_isr) {
                    irq_restore(rx_irq_f);
                    kmutex_unlock(&listener->lock);
                    rx_irq_f = irq_save();
                }
                socket_unref(listener);
            }
        }
        irq_restore(rx_irq_f);
        if (!is_isr) kmutex_unlock(&sock->lock);
        pbuf_free(pbuf);
        return;
    }

    if (window_grew) scheduler_wake_channel(&sock->rx_ring.write_wait);

    /* Data and ACK processing in ESTABLISHED or teardown */
    if (flags & TCP_ACK) {
        if ((int32_t)(ack - tcb->snd_una) > 0 && (int32_t)(ack - tcb->snd_nxt) <= 0) {
            tcb->snd_una = ack;

            /* Update RTT estimation */
            if (tcb->rtt_seq && (int32_t)(ack - tcb->rtt_seq) >= 0) {
                uint32_t m = timer_get_ticks() - tcb->rtt_start_tick;
                if (tcb->srtt == 0) {
                    tcb->srtt = m;
                    tcb->rttvar = m / 2;
                } else {
                    uint32_t diff = (m > tcb->srtt) ? (m - tcb->srtt) : (tcb->srtt - m);
                    tcb->rttvar = (3 * tcb->rttvar + diff) / 4;
                    tcb->srtt = (7 * tcb->srtt + m) / 8;
                }
                tcb->rto = tcb->srtt + 4 * tcb->rttvar;
                if (tcb->rto < 10) tcb->rto = 10;
                if (tcb->rto > 300) tcb->rto = 300;
                tcb->rto_backoff = 1;
                tcb->rtt_seq = 0;
            }

            /* Congestion control AIMD */
            if (tcb->state == TCP_STATE_ESTABLISHED) {
                if (tcb->cwnd < tcb->ssthresh) {
                    tcb->cwnd += TCP_MSS;
                } else {
                    tcb->cwnd += (TCP_MSS * TCP_MSS) / tcb->cwnd;
                }
            }

            scheduler_wake_channel(&sock->rx_ring.write_wait);
        }
    }

    int answer = 0;
    if (tcb->state == TCP_STATE_ESTABLISHED || tcb->state == TCP_STATE_FIN_WAIT_1 || tcb->state == TCP_STATE_FIN_WAIT_2) {
        if (payload_len > 0) {
            /* A repeated packet can begin with data that is here already: when there was no room for all of it, or
             * when the answer got lost. What is new in it counts, and it is always answered. */
            const int32_t known = (int32_t)(tcb->rcv_nxt - seq);
#ifdef MYOS_MUTATE_TCP_OVERLAP
            if (known == 0) {
#else
            {
#endif
                uint32_t accepted = 0;
                if (known >= 0 && (uint32_t)known < payload_len) {
                    const uint8_t* fresh = payload + known;
                    accepted = payload_len - (uint32_t)known;
                    if (accepted > TCP_RX_BUF_SIZE - tcb->rx_count) accepted = TCP_RX_BUF_SIZE - tcb->rx_count;
                    uint32_t part = TCP_RX_BUF_SIZE - tcb->rx_tail;
                    if (part > accepted) part = accepted;
                    memcpy(tcb->rx_buf + tcb->rx_tail, fresh, part);
                    memcpy(tcb->rx_buf, fresh + part, accepted - part);
                    tcb->rx_tail = (tcb->rx_tail + accepted) % TCP_RX_BUF_SIZE;
                    tcb->rx_count += accepted;
                }
                tcb->rcv_nxt += accepted;
                if (accepted > 0) {
                    sock->rx_ring.flow_labels |= pbuf->flow_labels;
                    scheduler_wake_channel(&sock->rx_ring.read_wait);
                }
                answer = 1;
            }
        }

        if ((flags & TCP_FIN) && seq + payload_len == tcb->rcv_nxt) { /* and nothing before it is missing */
            tcb->rcv_nxt++;
            answer = 1;
            if (tcb->state == TCP_STATE_ESTABLISHED) {
                tcb->state = TCP_STATE_CLOSE_WAIT;
            } else if (tcb->state == TCP_STATE_FIN_WAIT_1 || tcb->state == TCP_STATE_FIN_WAIT_2) {
                tcb->state = TCP_STATE_TIME_WAIT;
                tcb->time_wait_start = timer_get_ticks();
            }
            sock->shutdown_rd = 1;
            scheduler_wake_channel(&sock->rx_ring.read_wait);
        }
    }

    const uint32_t answer_seq = tcb->snd_nxt, answer_ack = tcb->rcv_nxt;
    if (answer && !is_isr) socket_ref(sock);
    irq_restore(rx_irq_f);
    if (!is_isr) kmutex_unlock(&sock->lock);
    if (answer) tcp_send_segment(sock, TCP_ACK, answer_seq, answer_ack, NULL, 0);
    if (answer && !is_isr) socket_unref(sock);
    pbuf_free(pbuf);
}

int tcp_get_table_text(char* buf, size_t max_len) {
    if (!buf || max_len == 0) return 0;
    size_t off = 0;

    int n = ksnprintf(buf + off, max_len - off,
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
    if (n > 0) off += (size_t)n;

    int sl = 0;
    for (int i = 0; i < TCP_MAX_SOCKETS; i++) {
        socket_t* s = s_tcp_sockets[i];
        if (!s) continue;

        tcp_cb_t* tcb = (tcp_cb_t*) s->inet_data;
        int st = tcb ? tcb->state : 0;
        char loc[32], rem[32];
        ksnprintf(loc, sizeof(loc), "%08X:%04X", s->local_ip, s->local_port);
        ksnprintf(rem, sizeof(rem), "%08X:%04X", s->remote_ip, s->remote_port);

        n = ksnprintf(buf + off, max_len - off,
            "%4d: %-13s %-13s %02X 00000000:%08X 00:00000000 00000000     0        0 %u 1 0\n",
            sl++, loc, rem, st, tcb ? tcb->rx_count : 0, s->inode);
        if (n > 0) off += (size_t)n;
    }

    return (int)off;
}
