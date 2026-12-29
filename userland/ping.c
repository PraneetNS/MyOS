/*
 * userland/ping.c - ICMP network echo and latency measurement utility.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <time.h>
#include <errno.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif

typedef struct {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    uint16_t id;
    uint16_t seq;
    char     payload[32];
} icmp_echo_pkt_t;

static uint16_t in_cksum(const void* data, size_t len) {
    const uint16_t* ptr = data;
    uint32_t sum = 0;
    while (len > 1) {
        sum += *ptr++;
        len -= 2;
    }
    if (len == 1) {
        sum += *(const uint8_t*)ptr;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("Usage: ping [-c count] <destination>\n");
        return 1;
    }

    int count = 4;
    const char* dest = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            count = atoi(argv[++i]);
        } else {
            dest = argv[i];
        }
    }

    if (!dest) {
        printf("Error: missing destination host or IP\n");
        return 1;
    }

    struct hostent* he = gethostbyname(dest);
    char ip_str[INET_ADDRSTRLEN];
    uint32_t target_ip = 0;

    if (he && he->h_addr_list && he->h_addr_list[0]) {
        target_ip = *(uint32_t*)he->h_addr_list[0];
        inet_ntop(AF_INET, &target_ip, ip_str, sizeof(ip_str));
    } else {
        if (inet_pton(AF_INET, dest, &target_ip) != 1) {
            printf("ping: cannot resolve %s: Unknown host\n", dest);
            return 1;
        }
        strncpy(ip_str, dest, sizeof(ip_str) - 1);
    }

    printf("PING %s (%s) 56(84) bytes of data.\n", dest, ip_str);

    int sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (sock < 0) {
        perror("ping: socket");
        return 1;
    }
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    int transmitted = 0;
    int received = 0;
    double rtt_min = 0, rtt_max = 0, rtt_sum = 0;
    uint16_t pid_id = (uint16_t)(getpid() & 0xFFFF);

    for (int seq = 1; seq <= count; seq++) {
        icmp_echo_pkt_t pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.type = 8; /* Echo Request */
        pkt.code = 0;
        pkt.id = htons(pid_id);
        pkt.seq = htons((uint16_t)seq);
        memset(pkt.payload, 0xA5, sizeof(pkt.payload));
        pkt.checksum = in_cksum(&pkt, sizeof(pkt));

        struct sockaddr_in sin;
        memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = target_ip;

        double start = now_ms();
        transmitted++;
        if (sendto(sock, &pkt, sizeof(pkt), 0, (struct sockaddr*)&sin, sizeof(sin)) < 0) {
            printf("ping: %s unreachable: %s\n", ip_str, strerror(errno));
        } else {
            /* Other programs' replies arrive here too */
            while (now_ms() - start < 1000) {
                uint8_t reply[1500];
                ssize_t n = recvfrom(sock, reply, sizeof(reply), 0, NULL, NULL);
                if (n < 0) break;
                size_t hdr = (size_t)(reply[0] & 15) * 4;
                if ((size_t)n < hdr + sizeof(pkt)) continue;
                const icmp_echo_pkt_t* r = (const icmp_echo_pkt_t*)(reply + hdr);
                uint32_t from;
                memcpy(&from, reply + 12, 4);
                if (r->type != 0 || r->id != pkt.id || r->seq != pkt.seq || from != target_ip) continue;
                if (memcmp(r->payload, pkt.payload, sizeof(pkt.payload)) != 0) continue;
                double rtt = now_ms() - start;
                if (!received || rtt < rtt_min) rtt_min = rtt;
                if (rtt > rtt_max) rtt_max = rtt;
                rtt_sum += rtt;
                received++;
                printf("%d bytes from %s: icmp_seq=%d ttl=%d time=%.2f ms\n", (int)(n - (ssize_t)hdr), ip_str, seq, reply[8], rtt);
                break;
            }
        }

        if (seq < count) sleep(1);
    }
    close(sock);

    printf("\n--- %s ping statistics ---\n", dest);
    printf("%d packets transmitted, %d received, %d%% packet loss\n",
           transmitted, received, transmitted ? (transmitted - received) * 100 / transmitted : 0);
    if (received) printf("rtt min/avg/max = %.2f/%.2f/%.2f ms\n", rtt_min, rtt_sum / received, rtt_max);
    return received ? 0 : 1;
}
