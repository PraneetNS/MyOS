/* The network configuration of the kernel, /proc/sys/net/address */
#ifndef NETCONF_H
#define NETCONF_H

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define NETCONF_PATH "/proc/sys/net/address"

struct netconf {
    char card[16], mac[18], ip[16], mask[16], gateway[16], dns[16];
};

/* 0, or -1 without a network card */
static inline int netconf_get(struct netconf* c) {
    char text[160];
    int fd = open(NETCONF_PATH, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);
    if (fd >= 0) close(fd);
    if (n <= 0) return -1;
    text[n] = '\0';
    return sscanf(text, "%15s %17s %15s %15s %15s %15s", c->card, c->mac, c->ip, c->mask, c->gateway, c->dns) == 6 ? 0 : -1;
}

/* Takes effect at once. 0, or -1 with errno. */
static inline int netconf_set(const char* ip, const char* mask, const char* gateway, const char* dns) {
    char text[80];
    int len = snprintf(text, sizeof(text), "%s %s %s %s\n", ip, mask, gateway, dns);
    if (len >= (int)sizeof(text)) { errno = EINVAL; return -1; }
    int fd = open(NETCONF_PATH, O_WRONLY);
    if (fd < 0) return -1;
    ssize_t n = write(fd, text, (size_t)len);
    int err = errno;
    close(fd);
    errno = err;
    return n == len ? 0 : -1;
}

/* Keeps the configuration for `netctl up`, and tells the resolver about the DNS server. 0, or -1 with errno. */
static inline int netconf_save(const char* method, const char* ip, const char* mask, const char* gateway, const char* dns) {
    FILE* f = fopen("/etc/network.conf", "w");
    if (!f) return -1;
    fprintf(f, "method=%s\nip=%s\nnetmask=%s\ngateway=%s\ndns=%s\n", method, ip, mask, gateway, dns);
    if (fclose(f) != 0) return -1;
    if (strcmp(dns, "0.0.0.0") == 0) return 0;
    f = fopen("/etc/resolv.conf", "w");
    if (!f) return -1;
    fprintf(f, "nameserver %s\n", dns);
    return fclose(f);
}

#endif
