/* dhcp - ask the network for an address (RFC 2131) and use it. The lease is not renewed. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <time.h>
#include "include/netconf.h"

enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK };
enum { OPT_MASK = 1, OPT_ROUTER = 3, OPT_DNS = 6, OPT_ADDRESS = 50, OPT_LEASE = 51, OPT_TYPE = 53,
       OPT_SERVER = 54, OPT_WANTED = 55, OPT_END = 255 };
#define COOKIE 0x63825363u
#define HEADER 240 /* up to the options */

struct packet {
    uint8_t op, htype, hlen, hops;
    uint32_t xid;
    uint16_t secs, flags;
    uint32_t ciaddr, yiaddr, siaddr, giaddr;
    uint8_t chaddr[16], sname[64], file[128];
    uint32_t cookie;
    uint8_t options[312];
} __attribute__((packed));

struct lease { /* addresses in network byte order, 0 if the server gave none */
    uint32_t ip, mask, router, dns, server, seconds;
};

static int random_id(uint32_t* id) {
    int fd = open("/dev/urandom", O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, id, sizeof(*id));
    if (fd >= 0) close(fd);
    return n == (ssize_t)sizeof(*id) ? 0 : -1;
}

/* The message type, or 0 if this is not an answer to our request */
static int parse(const struct packet* p, ssize_t n, uint32_t xid, const uint8_t mac[6], struct lease* l) {
    if (n < HEADER || p->op != 2 || p->xid != xid || p->cookie != htonl(COOKIE) || memcmp(p->chaddr, mac, 6)) return 0;
    int type = 0, size = (int)n - HEADER;
    memset(l, 0, sizeof(*l));
    l->ip = p->yiaddr;
    for (int i = 0; i < size && p->options[i] != OPT_END;) {
        int tag = p->options[i++];
        if (tag == 0) continue;
        if (i >= size) break;
        int len = p->options[i++];
        if (len > size - i) break;
        const uint8_t* v = p->options + i;
        if (tag == OPT_TYPE && len == 1) type = v[0];
        else if (len >= 4) { /* of several routers or DNS servers the first one is the best */
            uint32_t* to = tag == OPT_MASK ? &l->mask : tag == OPT_ROUTER ? &l->router : tag == OPT_DNS ? &l->dns
                         : tag == OPT_SERVER ? &l->server : tag == OPT_LEASE ? &l->seconds : NULL;
            if (to) memcpy(to, v, 4);
        }
        i += len;
    }
    return type;
}

/* Send a message until an answer comes; its type, or 0 */
static int ask(int fd, uint32_t xid, const uint8_t mac[6], int type, const struct lease* offer, struct lease* answer) {
    struct packet p = { .op = 1, .htype = 1, .hlen = 6, .xid = xid, .flags = htons(0x8000), .cookie = htonl(COOKIE) };
    memcpy(p.chaddr, mac, 6);
    uint8_t* o = p.options;
    *o++ = OPT_TYPE; *o++ = 1; *o++ = (uint8_t)type;
    if (offer) {
        *o++ = OPT_ADDRESS; *o++ = 4; memcpy(o, &offer->ip, 4); o += 4;
        *o++ = OPT_SERVER; *o++ = 4; memcpy(o, &offer->server, 4); o += 4;
    }
    *o++ = OPT_WANTED; *o++ = 3; *o++ = OPT_MASK; *o++ = OPT_ROUTER; *o++ = OPT_DNS;
    *o = OPT_END;
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(67), .sin_addr.s_addr = 0xFFFFFFFFu };

    for (int attempt = 0; attempt < 4; attempt++) {
        if (sendto(fd, &p, sizeof(p), 0, (struct sockaddr*)&to, sizeof(to)) < 0) {
            perror("dhcp: send");
            return 0;
        }
        for (time_t end = time(NULL) + 2; time(NULL) <= end;) {
            struct packet r;
            ssize_t n = recv(fd, &r, sizeof(r), 0);
            if (n < 0) break;
            int got = parse(&r, n, xid, mac, answer);
            if (type == DISCOVER ? got == OFFER && answer->ip && answer->server
                                 : (got == ACK || got == NAK) && answer->server == offer->server) return got;
        }
    }
    return 0;
}

static void text(uint32_t address, char out[16]) {
    inet_ntop(AF_INET, &address, out, 16);
}

int main(void) {
    struct netconf now;
    unsigned m[6];
    uint8_t mac[6];
    if (netconf_get(&now) != 0) {
        fprintf(stderr, "dhcp: there is no network card\n");
        return 1;
    }
    if (sscanf(now.mac, "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) return 1;
    for (int i = 0; i < 6; i++) mac[i] = (uint8_t)m[i];

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in me = { .sin_family = AF_INET, .sin_port = htons(68) };
    struct timeval wait = { .tv_sec = 2 };
    uint32_t xid;
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait)) != 0 ||
        bind(fd, (struct sockaddr*)&me, sizeof(me)) != 0 || random_id(&xid) != 0) {
        perror("dhcp");
        return 1;
    }

    printf("[dhcp] Asking for an address on %s (%s)\n", now.card, now.mac);
    struct lease offer, lease;
    if (ask(fd, xid, mac, DISCOVER, NULL, &offer) != OFFER) {
        fprintf(stderr, "dhcp: no DHCP server answered, the address stays %s\n", now.ip);
        return 1;
    }
    int answer = ask(fd, xid, mac, REQUEST, &offer, &lease);
    if (answer != ACK || lease.ip == 0) {
        fprintf(stderr, "dhcp: the server %s, the address stays %s\n", answer == NAK ? "refused" : "did not confirm", now.ip);
        return 1;
    }
    if (lease.mask == 0) lease.mask = htonl(0xFFFFFF00u);
    char ip[16], mask[16], router[16], dns[16];
    text(lease.ip, ip);
    text(lease.mask, mask);
    text(lease.router, router);
    text(lease.dns, dns);
    if (netconf_set(ip, mask, router, dns) != 0) {
        perror("dhcp: cannot use the address");
        return 1;
    }
    printf("[dhcp] Lease acquired: IP=%s Mask=%s GW=%s DNS=%s for %u s\n", ip, mask, router, dns, (unsigned)ntohl(lease.seconds));
    if (netconf_save("dhcp", ip, mask, router, dns) != 0) perror("dhcp: cannot save the configuration");
    return 0;
}
