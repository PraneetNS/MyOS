#ifndef EPOLL_H
#define EPOLL_H

#include <stdint.h>
#include <stddef.h>
#include "vfs.h"
#include "signal.h"

struct process;

/* Linux epoll constants */
#define EPOLL_CLOEXEC  0x80000

#define EPOLL_CTL_ADD  1
#define EPOLL_CTL_DEL  2
#define EPOLL_CTL_MOD  3

#define EPOLLIN        0x00000001u
#define EPOLLPRI       0x00000002u
#define EPOLLOUT       0x00000004u
#define EPOLLERR       0x00000008u
#define EPOLLHUP       0x00000010u
#define EPOLLRDNORM    0x00000040u
#define EPOLLWRNORM    0x00000100u
#define EPOLLRDHUP     0x00002000u
#define EPOLLEXCLUSIVE (1u << 28)
#define EPOLLWAKEUP    (1u << 29)
#define EPOLLONESHOT   (1u << 30)
#define EPOLLET        (1u << 31)

typedef union epoll_data {
    void*    ptr;
    int      fd;
    uint32_t u32;
    uint64_t u64;
} epoll_data_t;

/* On Linux x86-64, struct epoll_event is packed (12 bytes) */
struct epoll_event {
    uint32_t     events;
    epoll_data_t data;
} __attribute__((packed));

/* eventfd flags */
#define EFD_SEMAPHORE  0x00000001
#define EFD_NONBLOCK   0x00000800
#define EFD_CLOEXEC    0x00080000

/* timerfd flags */
#define TFD_NONBLOCK      0x00000800
#define TFD_CLOEXEC       0x00080000
#define TFD_TIMER_ABSTIME 0x00000001

struct itimerspec {
    struct timespec it_interval;
    struct timespec it_value;
};

/* signalfd flags */
#define SFD_NONBLOCK   0x00000800
#define SFD_CLOEXEC    0x00080000

/* Linux x86-64 signalfd_siginfo (128 bytes) */
struct signalfd_siginfo {
    uint32_t ssi_signo;
    int32_t  ssi_errno;
    int32_t  ssi_code;
    uint32_t ssi_pid;
    uint32_t ssi_uid;
    int32_t  ssi_fd;
    uint32_t ssi_tid;
    uint32_t ssi_band;
    uint32_t ssi_overrun;
    uint32_t ssi_trapno;
    int32_t  ssi_status;
    int32_t  ssi_int;
    uint64_t ssi_ptr;
    uint64_t ssi_utime;
    uint64_t ssi_stime;
    uint64_t ssi_addr;
    uint16_t ssi_addr_lsb;
    uint16_t __pad2;
    int32_t  ssi_syscall;
    uint64_t ssi_call_addr;
    uint32_t ssi_arch;
    uint8_t  __pad[28];
};

/* flock operations */
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

/* Init */
void epoll_subsystem_init(void);

/* Epoll operations */
int epoll_create_open_file(int flags, open_file_t** out_of);
int epoll_ctl_op(open_file_t* ep_of, int op, int target_fd, open_file_t* target_of, const struct epoll_event* ev);
int epoll_wait_op(open_file_t* ep_of, struct epoll_event* events, int maxevents, int timeout_ms);
short epoll_poll_of(open_file_t* ep_of, short events, void** chan_out);
void epoll_destroy_of(open_file_t* ep_of);
void epoll_notify_file_closed(open_file_t* closed_of);

/* Eventfd operations */
int eventfd_create_open_file(uint32_t initval, int flags, open_file_t** out_of);
int eventfd_read_of(open_file_t* of, void* buf, uint32_t count);
int eventfd_write_of(open_file_t* of, const void* buf, uint32_t count);
short eventfd_poll_of(open_file_t* of, short events, void** chan_out);
void eventfd_destroy_of(open_file_t* of);

/* Timerfd operations */
int timerfd_create_open_file(int clockid, int flags, open_file_t** out_of);
int timerfd_settime_of(open_file_t* of, int flags, const struct itimerspec* new_val, struct itimerspec* old_val);
int timerfd_gettime_of(open_file_t* of, struct itimerspec* cur_val);
int timerfd_read_of(open_file_t* of, void* buf, uint32_t count);
short timerfd_poll_of(open_file_t* of, short events, void** chan_out);
void timerfd_destroy_of(open_file_t* of);
void timerfd_tick(uint32_t now_ticks);

/* Signalfd operations */
int signalfd_create_open_file(sigset_t mask, int flags, open_file_t** out_of);
int signalfd_update_mask(open_file_t* of, sigset_t mask, int flags);
int signalfd_read_of(open_file_t* of, void* buf, uint32_t count);
short signalfd_poll_of(open_file_t* of, short events, void** chan_out);
void signalfd_destroy_of(open_file_t* of);
void signalfd_notify_signal(struct process* proc);

/* Flock and POSIX fcntl record-lock operations */
int flock_op(open_file_t* of, int operation);
int fcntl_flock_op(open_file_t* of, int cmd, struct linux_flock* fl);
void flock_release_file(open_file_t* of);

/* Leak & diagnostics counters */
int epoll_get_active_instances(void);
int epoll_get_active_items(void);
int eventfd_get_active_count(void);
int timerfd_get_active_count(void);
int timerfd_get_armed_count(void);
int signalfd_get_active_count(void);
int flock_get_active_count(void);

#endif
