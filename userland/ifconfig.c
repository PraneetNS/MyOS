/* ifconfig - show the network configuration, or give the network card an address */
#include <stdio.h>
#include <string.h>
#include "include/netconf.h"

int main(int argc, char** argv) {
    struct netconf c;
    int have = netconf_get(&c) == 0;
    if (argc == 1) {
        if (have) {
            printf("%s: Link encap:Ethernet  HWaddr %s\n", c.card, c.mac);
            printf("      inet addr:%s  Mask:%s  Gateway:%s  DNS:%s\n", c.ip, c.mask, c.gateway, c.dns);
        }
        char buf[1024];
        int fd = open("/proc/net/dev", O_RDONLY);
        ssize_t n;
        while (fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0) fwrite(buf, 1, (size_t)n, stdout);
        if (fd >= 0) close(fd);
        return 0;
    }
    if (argc == 3 || (argc == 5 && strcmp(argv[3], "netmask") == 0)) {
        if (!have || strcmp(argv[1], c.card) != 0) {
            fprintf(stderr, "ifconfig: %s is not the network card in use\n", argv[1]);
            return 1;
        }
        if (netconf_set(argv[2], argc == 5 ? argv[4] : "255.255.255.0", c.gateway, c.dns) != 0) {
            perror("ifconfig");
            return 1;
        }
        return 0;
    }
    fprintf(stderr, "Usage: ifconfig [<card> <ip> [netmask <mask>]]\nThe address is lost at the next start; `netctl static` keeps it.\n");
    return 1;
}
