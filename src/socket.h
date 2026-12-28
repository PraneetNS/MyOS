#ifndef SOCKET_H
#define SOCKET_H

#include <stdint.h>
#include <stddef.h>
#include "vfs.h"
#include "kmutex.h"

#define AF_UNSPEC   0
#define AF_UNIX     1
#define AF_LOCAL    1
#define AF_INET     2

#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_RAW    3

#define SOCK_NONBLOCK 0x4000
#define SOCK_CLOEXEC  0x80000

#define SHUT_RD     0
#define SHUT_WR     1
#define SHUT_RDWR   2

#define MSG_DONTWAIT  0x40
#define MSG_NOSIGNAL  0x4000

#define UNIX_PATH_MAX   108
#define UNIX_RING_SIZE  CONFIG_UNIX_RING
#define UNIX_BACKLOG_MAX 32

typedef unsigned short sa_family_t;
typedef uint32_t socklen_t;

struct sockaddr {
    sa_family_t sa_family;
    char        sa_data[14];
};

struct sockaddr_un {
    sa_family_t sun_family;
    char        sun_path[UNIX_PATH_MAX];
};

struct in_addr {
    uint32_t s_addr;
};

struct sockaddr_in {
    sa_family_t sin_family;
    uint16_t    sin_port;
    struct in_addr sin_addr;
    char        sin_zero[8];
};

#define SOL_SOCKET   1
#define SO_REUSEADDR 2
#define SO_TYPE      3
#define SO_ERROR     4
#define SO_RCVTIMEO  20
#define SO_SNDTIMEO  21

typedef enum {
    SS_FREE = 0,
    SS_UNCONNECTED,
    SS_LISTENING,
    SS_CONNECTED,
    SS_CLOSED
} socket_state_t;

typedef struct unix_ring {
    uint8_t* buffer;
    int buffer_agent_id;
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint32_t flow_labels;
    int read_wait;
    int write_wait;
} unix_ring_t;

struct socket;

struct socket_ops {
    int (*bind)(struct socket* sock, const struct sockaddr* addr, uint32_t addrlen);
    int (*listen)(struct socket* sock, int backlog);
    int (*accept)(struct socket* sock, struct sockaddr* addr, uint32_t* addrlen, int flags, struct socket** out);
    int (*connect)(struct socket* sock, const struct sockaddr* addr, uint32_t addrlen);
    int (*send)(struct socket* sock, const void* buf, uint32_t len, int flags);
    int (*recv)(struct socket* sock, void* buf, uint32_t len, int flags);
    int (*sendto)(struct socket* sock, const void* buf, uint32_t len, int flags, const struct sockaddr* dest_addr, uint32_t addrlen);
    int (*recvfrom)(struct socket* sock, void* buf, uint32_t len, int flags, struct sockaddr* src_addr, uint32_t* addrlen);
    int (*shutdown)(struct socket* sock, int how);
    short (*poll)(struct socket* sock, short events, void** chan_out);
    void (*close)(struct socket* sock);
    int (*getsockname)(struct socket* sock, struct sockaddr* addr, uint32_t* addrlen);
    int (*getpeername)(struct socket* sock, struct sockaddr* addr, uint32_t* addrlen);
    int (*setsockopt)(struct socket* sock, int level, int optname, const void* optval, uint32_t optlen);
    int (*getsockopt)(struct socket* sock, int level, int optname, void* optval, uint32_t* optlen);
};

typedef struct socket {
    int domain;
    int type;
    int protocol;
    socket_state_t state;
    int flags;
    int refcount;
    uint32_t inode;
    const struct socket_ops* ops;
    kmutex_t lock;

    /* AF_UNIX specific */
    char sun_path[UNIX_PATH_MAX];
    char peer_path[UNIX_PATH_MAX];
    vnode_t* bound_vn;

    /* AF_INET specific */
    uint32_t local_ip;
    uint16_t local_port;
    uint32_t remote_ip;
    uint16_t remote_port;
    uint32_t rcvtimeo_ms;
    uint32_t sndtimeo_ms;
    int reuseaddr;
    int so_error;
    void* inet_data;

    /* Connection */
    struct socket* peer;
    int peer_closed;
    int shutdown_rd;
    int shutdown_wr;
    int peer_shutdown_wr;

    /* Creator & Peer Identity */
    int creator_pid;
    int creator_agent_id;
    char creator_principal[32];
    int peer_pid;
    int peer_agent_id;
    char peer_principal[32];

    /* Buffer for incoming data on this socket */
    unix_ring_t rx_ring;

    /* Listening / accept queue */
    struct socket* accept_queue[UNIX_BACKLOG_MAX];
    int accept_head;
    int accept_tail;
    int accept_count;
    int accept_backlog;
    int accept_wait;

    struct socket* next_all;
    struct socket* prev_all;
} socket_t;

void socket_init(void);
socket_t* socket_alloc(int domain, int type, int protocol);
void socket_ref(socket_t* s);
void socket_unref(socket_t* s);

int socket_bind(socket_t* s, const struct sockaddr* addr, uint32_t addrlen);
int socket_listen(socket_t* s, int backlog);
int socket_accept(socket_t* s, struct sockaddr* addr, uint32_t* addrlen, int flags, socket_t** out);
int socket_connect(socket_t* s, const struct sockaddr* addr, uint32_t addrlen);
int socket_send(socket_t* s, const void* buf, uint32_t len, int flags);
int socket_recv(socket_t* s, void* buf, uint32_t len, int flags);
int socket_sendto(socket_t* s, const void* buf, uint32_t len, int flags, const struct sockaddr* dest_addr, uint32_t addrlen);
int socket_recvfrom(socket_t* s, void* buf, uint32_t len, int flags, struct sockaddr* src_addr, uint32_t* addrlen);
int socket_setsockopt(socket_t* s, int level, int optname, const void* optval, uint32_t optlen);
int socket_getsockopt(socket_t* s, int level, int optname, void* optval, uint32_t* optlen);
int socket_shutdown(socket_t* s, int how);
short socket_poll(socket_t* s, short events, void** chan_out);
int socket_pair(int domain, int type, int protocol, socket_t** s1_out, socket_t** s2_out);
int socket_getsockname(socket_t* s, struct sockaddr* addr, uint32_t* addrlen);
int socket_getpeername(socket_t* s, struct sockaddr* addr, uint32_t* addrlen);
int socket_get_peerinfo(socket_t* s, int* pid_out, int* agent_out, char* principal_out);
int socket_stat(socket_t* s, struct stat* st);
void socket_close(socket_t* s);

socket_t* socket_get_list_head(void);

#endif
