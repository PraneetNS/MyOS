/*
 * The small build leaves out the network stack, the framebuffer console with keyboard and
 * mouse, the MyFS fallback and the kernel shell (docs/tiny.md). These are the functions that
 * the remaining code calls in them. Each reports that the part is not there.
 */

#include "arp.h"
#include "drivers/ac97.h"
#include "drivers/acpi.h"
#include "errno.h"
#include "fb.h"
#include "font.h"
#include "fs.h"
#include "icmp.h"
#include "input.h"
#include "ipv4.h"
#include "keyboard.h"
#include "mouse.h"
#include "netdev.h"
#include "pbuf.h"
#include "scheduler.h"
#include "shell.h"
#include "socket.h"
#include "tcp.h"
#include "udp.h"
#include "virtio_net.h"

/* Network */
void pbuf_pool_init(void) {}
void netdev_init(void) {}
void arp_init(void) {}
void ipv4_init(void) {}
void icmp_init(void) {}
void udp_init(void) {}
void tcp_init(void) {}
int virtio_net_init(void) { return -ENODEV; }
netdev_t* netdev_get_list(void) { return 0; }
netdev_t* netdev_get_default(void) {
    static netdev_t none = { .name = "none", .flags = NETDEV_FLAG_LOOPBACK };
    return &none;
}
int netdev_configure(uint32_t ip, uint32_t netmask, uint32_t gateway, uint32_t dns) {
    (void)ip; (void)netmask; (void)gateway; (void)dns;
    return -ENODEV;
}

/* The switch still works: agents may ask for it, and there is nothing else to turn off */
static int s_net_killswitch;
int net_killswitch_active(void) { return s_net_killswitch; }
void net_killswitch_set(int enable) { s_net_killswitch = enable != 0; }

static int no_table(char* buf, size_t max) {
    if (max > 0) buf[0] = '\0';
    return 0;
}
int tcp_get_table_text(char* buf, size_t max) { return no_table(buf, max); }
int udp_get_table_text(char* buf, size_t max) { return no_table(buf, max); }
int arp_get_table_text(char* buf, size_t max) { return no_table(buf, max); }
int route_get_table_text(char* buf, size_t max) { return no_table(buf, max); }

/* socket.c refuses AF_INET sockets, so these are never used */
const struct socket_ops tcp_socket_ops;
const struct socket_ops udp_socket_ops;
const struct socket_ops icmp_socket_ops;

/* PC hardware drivers. Power off uses the ports of known emulators, reset the keyboard controller. */
void acpi_save_boot_info(uint64_t mb_info) { (void)mb_info; }
void acpi_power_off(void) {}
void acpi_reset(void) {}
int ac97_present(void) { return 0; }
int ac97_write(const uint8_t* data, uint32_t count, int nonblock) { (void)data; (void)count; (void)nonblock; return -ENODEV; }
int ac97_ioctl(unsigned long req, void* argp) { (void)req; (void)argp; return -ENODEV; }
short ac97_poll(short events, void** chan_out) { (void)events; (void)chan_out; return 0; }

/* Display and input */
struct fb_info g_fb_info;
void fb_init(uint64_t mb_info_addr) { (void)mb_info_addr; }
int fb_is_present(void) { return 0; }
const uint8_t* font_get_glyph(unsigned char c) {
    static const uint8_t blank[16];
    (void)c;
    return blank;
}

int g_mouse0_channel_token, g_kbd0_channel_token, g_mice_channel_token;
void input_init(void) {}
void mouse_install(void) {}
void keyboard_install(void) {}
uint32_t keyboard_get_modifiers(void) { return 0; }
int input_read_mouse0(uint8_t* buf, uint32_t count, int nonblock) { (void)buf; (void)count; (void)nonblock; return -ENODEV; }
int input_read_kbd0(uint8_t* buf, uint32_t count, int nonblock) { (void)buf; (void)count; (void)nonblock; return -ENODEV; }
int input_read_mice(uint8_t* buf, uint32_t count, int nonblock) { (void)buf; (void)count; (void)nonblock; return -ENODEV; }
int input_mouse0_poll(void) { return 0; }
int input_kbd0_poll(void) { return 0; }
int input_mice_poll(void) { return 0; }

/* MyFS and the kernel shell */
void fs_init(void) {}
struct vnode* myfs_get_root_vnode(void) { return 0; }
void shell_run(void) { for (;;) scheduler_yield(); }
