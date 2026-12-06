#include "epoll.h"
#include "kheap.h"
#include "kmutex.h"
#include "scheduler.h"
#include "process.h"
#include "timer.h"
#include "rtc.h"
#include "signal.h"
#include "agent.h"
#include "stress.h"
#include "io.h"
#include "errno.h"
#include "serial.h"
#include "uaccess.h"
#include <string.h>

/* ========================================================================= */
/*                              DATA STRUCTURES                              */
/* ========================================================================= */

#define EPOLL_MAX_DEPTH 5
#define EPOLL_MAX_ITEMS_PER_INSTANCE 256

typedef struct epoll_item {
    int fd;
    open_file_t* file;           /* Non-owning; removed by epoll_notify_file_closed */
    uint32_t events;             /* Registered event mask + EPOLLET/EPOLLONESHOT/EPOLLEXCLUSIVE */
    uint64_t data;               /* Opaque user epoll_data_t */
    uint32_t last_revents;       /* For EPOLLET state tracking */
    uint32_t last_edge_gen;      /* For EPOLLET edge generation tracking */
    int disabled;                /* Set to 1 after delivery when EPOLLONESHOT is set */
    int owner_agent_id;          /* Agent charged for this watch */
    struct epoll_item* next;
} epoll_item_t;

typedef struct epoll_inst {
    epoll_item_t* items;
    int item_count;
    int wait_chan;               /* Woken on ctl add/mod or watched file close */
    struct epoll_inst* next_all;
} epoll_inst_t;

typedef struct eventfd_obj {
    uint64_t count;
    int semaphore;
    int read_wait;
    int write_wait;
    uint32_t edge_gen;
    int owner_agent_id;
} eventfd_obj_t;

typedef struct timerfd_obj {
    int clockid;
    int armed;
    uint32_t next_tick;
    uint32_t interval_ticks;
    uint64_t expirations;
    int read_wait;
    uint32_t edge_gen;
    int owner_agent_id;
    struct timerfd_obj* next_all;
} timerfd_obj_t;

typedef struct signalfd_obj {
    sigset_t mask;
    int owner_agent_id;
} signalfd_obj_t;

typedef struct flock_entry {
    vnode_t* vn;
    open_file_t* of;
    int is_exclusive;
    struct flock_entry* next;
} flock_entry_t;

typedef struct posix_lock_entry {
    vnode_t* vn;
    open_file_t* of;
    int owner_pid;
    int is_ofd;
    int is_exclusive;
    uint64_t start;
    uint64_t end; /* inclusive; UINT64_MAX = to EOF */
    struct posix_lock_entry* next;
} posix_lock_entry_t;

/* Global registries and locks */
static kmutex_t s_epoll_lock;
static epoll_inst_t* s_epoll_list = NULL;
static int s_active_epoll_instances = 0;
static int s_active_epoll_items = 0;

static kmutex_t s_eventfd_lock;
static int s_active_eventfds = 0;

static timerfd_obj_t* s_timerfd_list = NULL;
static int s_active_timerfds = 0;

static int s_active_signalfds = 0;

static kmutex_t s_flock_lock;
static flock_entry_t* s_flock_list = NULL;
static posix_lock_entry_t* s_posix_locks = NULL;
static int s_flock_wait = 0;
static int s_active_flocks = 0;

void epoll_subsystem_init(void) {
    kmutex_init(&s_epoll_lock, "epoll");
    kmutex_init(&s_eventfd_lock, "eventfd");
    kmutex_init(&s_flock_lock, "flock");
    s_epoll_list = NULL;
    s_timerfd_list = NULL;
    s_flock_list = NULL;
    s_posix_locks = NULL;
    s_active_epoll_instances = 0;
    s_active_epoll_items = 0;
    s_active_eventfds = 0;
    s_active_timerfds = 0;
    s_active_signalfds = 0;
    s_active_flocks = 0;
}

int epoll_get_active_instances(void) { return s_active_epoll_instances; }
int epoll_get_active_items(void)     { return s_active_epoll_items; }
int eventfd_get_active_count(void)   { return s_active_eventfds; }
int timerfd_get_active_count(void)   { return s_active_timerfds; }
int signalfd_get_active_count(void)  { return s_active_signalfds; }
int flock_get_active_count(void)     { return s_active_flocks; }

int timerfd_get_armed_count(void) {
    uint64_t f = irq_save();
    int c = 0;
    timerfd_obj_t* t = s_timerfd_list;
    while (t) {
        if (t->armed) c++;
        t = t->next_all;
    }
    irq_restore(f);
    return c;
}

/* ========================================================================= */
/*                                  EVENTFD                                  */
/* ========================================================================= */

int eventfd_create_open_file(uint32_t initval, int flags, open_file_t** out_of) {
    if (!out_of) return -EINVAL;
    if (flags & ~(EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC | O_NONBLOCK)) {
        return -EINVAL;
    }

    process_t* me = scheduler_current();
    int agent_id = me ? me->agent_id : 0;
    if (agent_id > 0) {
        int r = agent_charge_eventfd(agent_id);
        if (r < 0) return r;
    }

    eventfd_obj_t* efd = (eventfd_obj_t*) kmalloc(sizeof(eventfd_obj_t));
    if (!efd) {
        if (agent_id > 0) agent_uncharge_eventfd(agent_id);
        return -ENOMEM;
    }
    memset(efd, 0, sizeof(*efd));
    efd->count = initval;
    efd->semaphore = (flags & EFD_SEMAPHORE) ? 1 : 0;
    efd->edge_gen = (initval > 0) ? 1 : 0;
    efd->owner_agent_id = agent_id;

    int of_flags = O_RDWR;
    if (flags & (EFD_NONBLOCK | O_NONBLOCK)) of_flags |= O_NONBLOCK;
    open_file_t* of = open_file_alloc(OPEN_FILE_EVENTFD, NULL, of_flags);
    if (!of) {
        kfree(efd);
        if (agent_id > 0) agent_uncharge_eventfd(agent_id);
        return -ENFILE;
    }
    of->priv = efd;
    of->owner_agent_id = agent_id;
    s_active_eventfds++;
    *out_of = of;
    return 0;
}

int eventfd_read_of(open_file_t* of, void* buf, uint32_t count) {
    if (!of || of->type != OPEN_FILE_EVENTFD || !of->priv) return -EINVAL;
    if (count < sizeof(uint64_t)) return -EINVAL;
    eventfd_obj_t* efd = (eventfd_obj_t*) of->priv;
    int nonblock = (of->flags & (O_NONBLOCK | O_NONBLOCK_LINUX)) != 0;
    process_t* me = scheduler_current();

    for (;;) {
        kmutex_lock(&s_eventfd_lock);
        if (efd->count > 0) {
            uint64_t val = efd->semaphore ? 1ULL : efd->count;
            efd->count -= val;
            kmutex_unlock(&s_eventfd_lock);
            memcpy(buf, &val, sizeof(uint64_t));
            scheduler_wake_channel(&efd->write_wait);
            return (int)sizeof(uint64_t);
        }
        kmutex_unlock(&s_eventfd_lock);

        if (nonblock) return -EAGAIN;
        if (me && signal_has_deliverable(me)) return -EINTR;
        scheduler_wait_channel(&efd->read_wait);
    }
}

int eventfd_write_of(open_file_t* of, const void* buf, uint32_t count) {
    if (!of || of->type != OPEN_FILE_EVENTFD || !of->priv) return -EINVAL;
    if (count < sizeof(uint64_t)) return -EINVAL;
    uint64_t val = 0;
    memcpy(&val, buf, sizeof(uint64_t));
    if (val == 0xFFFFFFFFFFFFFFFFULL) return -EINVAL;

    eventfd_obj_t* efd = (eventfd_obj_t*) of->priv;
    int nonblock = (of->flags & (O_NONBLOCK | O_NONBLOCK_LINUX)) != 0;
    process_t* me = scheduler_current();

    for (;;) {
        kmutex_lock(&s_eventfd_lock);
        if (val <= (0xFFFFFFFFFFFFFFFEULL - efd->count)) {
            efd->count += val;
            if (val > 0) efd->edge_gen++;
            kmutex_unlock(&s_eventfd_lock);
            if (val > 0) scheduler_wake_channel(&efd->read_wait);
            return (int)sizeof(uint64_t);
        }
        kmutex_unlock(&s_eventfd_lock);

        if (nonblock) return -EAGAIN;
        if (me && signal_has_deliverable(me)) return -EINTR;
        scheduler_wait_channel(&efd->write_wait);
    }
}

short eventfd_poll_of(open_file_t* of, short events, void** chan_out) {
    if (!of || of->type != OPEN_FILE_EVENTFD || !of->priv) return POLLNVAL;
    eventfd_obj_t* efd = (eventfd_obj_t*) of->priv;
    short rev = 0;
    if (efd->count > 0) rev |= POLLIN;
    if (efd->count < 0xFFFFFFFFFFFFFFFEULL) rev |= POLLOUT;
    if (chan_out) {
        if ((events & POLLIN) && !(rev & POLLIN)) *chan_out = &efd->read_wait;
        else if ((events & POLLOUT) && !(rev & POLLOUT)) *chan_out = &efd->write_wait;
        else *chan_out = &efd->read_wait;
    }
    return rev & (events | POLLERR | POLLHUP);
}

void eventfd_destroy_of(open_file_t* of) {
    if (!of || !of->priv) return;
    eventfd_obj_t* efd = (eventfd_obj_t*) of->priv;
    of->priv = NULL;
    scheduler_wake_channel(&efd->read_wait);
    scheduler_wake_channel(&efd->write_wait);
    if (efd->owner_agent_id > 0) agent_uncharge_eventfd(efd->owner_agent_id);
    kfree(efd);
    if (s_active_eventfds > 0) s_active_eventfds--;
}

/* ========================================================================= */
/*                                  TIMERFD                                  */
/* ========================================================================= */

static uint32_t timespec_to_ticks_ceil(const struct timespec* ts) {
    if (!ts || ts->tv_sec < 0 || ts->tv_nsec < 0) return 0;
    if (ts->tv_sec == 0 && ts->tv_nsec == 0) return 0;
    uint64_t sec_ticks = (uint64_t)ts->tv_sec * 100ULL;
    uint64_t nsec_ticks = ((uint64_t)ts->tv_nsec + 9999999ULL) / 10000000ULL;
    uint64_t total = sec_ticks + nsec_ticks;
    if (total == 0) total = 1;
    if (total > 0x7FFFFFFFULL) total = 0x7FFFFFFFULL;
    return (uint32_t)total;
}

static void ticks_to_timespec(uint32_t ticks, struct timespec* ts) {
    ts->tv_sec = (int64_t)(ticks / 100U);
    ts->tv_nsec = (int64_t)((ticks % 100U) * 10000000ULL);
}

int timerfd_create_open_file(int clockid, int flags, open_file_t** out_of) {
    if (!out_of) return -EINVAL;
    if (clockid != CLOCK_REALTIME && clockid != CLOCK_MONOTONIC) return -EINVAL;
    if (flags & ~(TFD_NONBLOCK | TFD_CLOEXEC | O_NONBLOCK)) return -EINVAL;

    process_t* me = scheduler_current();
    int agent_id = me ? me->agent_id : 0;
    if (agent_id > 0) {
        int r = agent_charge_timerfd(agent_id);
        if (r < 0) return r;
    }

    timerfd_obj_t* tfd = (timerfd_obj_t*) kmalloc(sizeof(timerfd_obj_t));
    if (!tfd) {
        if (agent_id > 0) agent_uncharge_timerfd(agent_id);
        return -ENOMEM;
    }
    memset(tfd, 0, sizeof(*tfd));
    tfd->clockid = clockid;
    tfd->owner_agent_id = agent_id;

    int of_flags = O_RDONLY;
    if (flags & (TFD_NONBLOCK | O_NONBLOCK)) of_flags |= O_NONBLOCK;
    open_file_t* of = open_file_alloc(OPEN_FILE_TIMERFD, NULL, of_flags);
    if (!of) {
        kfree(tfd);
        if (agent_id > 0) agent_uncharge_timerfd(agent_id);
        return -ENFILE;
    }
    of->priv = tfd;
    of->owner_agent_id = agent_id;

    uint64_t f = irq_save();
    tfd->next_all = s_timerfd_list;
    s_timerfd_list = tfd;
    s_active_timerfds++;
    irq_restore(f);

    *out_of = of;
    return 0;
}

int timerfd_settime_of(open_file_t* of, int flags, const struct itimerspec* new_val, struct itimerspec* old_val) {
    if (!of || of->type != OPEN_FILE_TIMERFD || !of->priv || !new_val) return -EINVAL;
    if (flags & ~TFD_TIMER_ABSTIME) return -EINVAL;
    if (new_val->it_value.tv_sec < 0 || new_val->it_value.tv_nsec < 0 || new_val->it_value.tv_nsec >= 1000000000L)
        return -EINVAL;
    if (new_val->it_interval.tv_sec < 0 || new_val->it_interval.tv_nsec < 0 || new_val->it_interval.tv_nsec >= 1000000000L)
        return -EINVAL;

    timerfd_obj_t* tfd = (timerfd_obj_t*) of->priv;
    uint32_t now = timer_get_ticks();

    uint64_t f = irq_save();
    if (old_val) {
        if (tfd->armed && (int32_t)(tfd->next_tick - now) > 0) {
            ticks_to_timespec(tfd->next_tick - now, &old_val->it_value);
        } else {
            old_val->it_value.tv_sec = 0;
            old_val->it_value.tv_nsec = 0;
        }
        ticks_to_timespec(tfd->interval_ticks, &old_val->it_interval);
    }

    tfd->expirations = 0;
    tfd->interval_ticks = timespec_to_ticks_ceil(&new_val->it_interval);

    if (new_val->it_value.tv_sec == 0 && new_val->it_value.tv_nsec == 0) {
        tfd->armed = 0;
        tfd->next_tick = 0;
    } else if (flags & TFD_TIMER_ABSTIME) {
        uint64_t target_sec = (uint64_t)new_val->it_value.tv_sec;
        uint64_t cur_sec = (tfd->clockid == CLOCK_REALTIME) ? (uint64_t)rtc_get_epoch() : (uint64_t)(now / 100U);
        uint32_t cur_sub = now % 100U;
        uint32_t target_sub = (uint32_t)((new_val->it_value.tv_nsec + 9999999L) / 10000000L);
        int64_t diff = ((int64_t)target_sec - (int64_t)cur_sec) * 100 + ((int64_t)target_sub - (int64_t)cur_sub);
        if (diff <= 0) {
            tfd->expirations = 1;
            tfd->edge_gen++;
            if (tfd->interval_ticks > 0) {
                tfd->armed = 1;
                tfd->next_tick = now + tfd->interval_ticks;
            } else {
                tfd->armed = 0;
            }
            irq_restore(f);
            scheduler_wake_channel(&tfd->read_wait);
            return 0;
        }
        tfd->armed = 1;
        tfd->next_tick = now + (uint32_t)diff;
    } else {
        uint32_t delta = timespec_to_ticks_ceil(&new_val->it_value);
        tfd->armed = 1;
        tfd->next_tick = now + delta;
    }
    irq_restore(f);
    return 0;
}

int timerfd_gettime_of(open_file_t* of, struct itimerspec* cur_val) {
    if (!of || of->type != OPEN_FILE_TIMERFD || !of->priv || !cur_val) return -EINVAL;
    timerfd_obj_t* tfd = (timerfd_obj_t*) of->priv;
    uint32_t now = timer_get_ticks();

    uint64_t f = irq_save();
    if (tfd->armed && (int32_t)(tfd->next_tick - now) > 0) {
        ticks_to_timespec(tfd->next_tick - now, &cur_val->it_value);
    } else {
        cur_val->it_value.tv_sec = 0;
        cur_val->it_value.tv_nsec = 0;
    }
    ticks_to_timespec(tfd->interval_ticks, &cur_val->it_interval);
    irq_restore(f);
    return 0;
}

int timerfd_read_of(open_file_t* of, void* buf, uint32_t count) {
    if (!of || of->type != OPEN_FILE_TIMERFD || !of->priv) return -EINVAL;
    if (count < sizeof(uint64_t)) return -EINVAL;
    timerfd_obj_t* tfd = (timerfd_obj_t*) of->priv;
    int nonblock = (of->flags & (O_NONBLOCK | O_NONBLOCK_LINUX)) != 0;
    process_t* me = scheduler_current();

    for (;;) {
        uint64_t f = irq_save();
        if (tfd->expirations > 0) {
            uint64_t exp = tfd->expirations;
            tfd->expirations = 0;
            irq_restore(f);
            memcpy(buf, &exp, sizeof(uint64_t));
            return (int)sizeof(uint64_t);
        }
        irq_restore(f);

        if (nonblock) return -EAGAIN;
        if (me && signal_has_deliverable(me)) return -EINTR;
        scheduler_wait_channel(&tfd->read_wait);
    }
}

short timerfd_poll_of(open_file_t* of, short events, void** chan_out) {
    if (!of || of->type != OPEN_FILE_TIMERFD || !of->priv) return POLLNVAL;
    timerfd_obj_t* tfd = (timerfd_obj_t*) of->priv;
    short rev = 0;
    if (tfd->expirations > 0) rev |= POLLIN;
    if (chan_out) *chan_out = &tfd->read_wait;
    return rev & (events | POLLERR | POLLHUP);
}

void timerfd_tick(uint32_t now_ticks) {
    timerfd_obj_t* t = s_timerfd_list;
    while (t) {
        if (t->armed && (int32_t)(now_ticks - t->next_tick) >= 0) {
            t->expirations++;
            t->edge_gen++;
            if (t->interval_ticks > 0) {
                t->next_tick += t->interval_ticks;
                if ((int32_t)(now_ticks - t->next_tick) >= 0) {
                    uint32_t missed = (now_ticks - t->next_tick) / t->interval_ticks + 1;
                    t->expirations += missed;
                    t->next_tick += missed * t->interval_ticks;
                }
            } else {
                t->armed = 0;
            }
            scheduler_wake_channel(&t->read_wait);
        }
        t = t->next_all;
    }
}

void timerfd_destroy_of(open_file_t* of) {
    if (!of || !of->priv) return;
    timerfd_obj_t* tfd = (timerfd_obj_t*) of->priv;
    of->priv = NULL;

    uint64_t f = irq_save();
    tfd->armed = 0;
    timerfd_obj_t** pp = &s_timerfd_list;
    while (*pp) {
        if (*pp == tfd) {
            *pp = tfd->next_all;
            break;
        }
        pp = &(*pp)->next_all;
    }
    if (s_active_timerfds > 0) s_active_timerfds--;
    irq_restore(f);

    scheduler_wake_channel(&tfd->read_wait);
    if (tfd->owner_agent_id > 0) agent_uncharge_timerfd(tfd->owner_agent_id);
    kfree(tfd);
}

/* ========================================================================= */
/*                                  SIGNALFD                                 */
/* ========================================================================= */

int signalfd_create_open_file(sigset_t mask, int flags, open_file_t** out_of) {
    if (!out_of) return -EINVAL;
    if (flags & ~(SFD_NONBLOCK | SFD_CLOEXEC | O_NONBLOCK)) return -EINVAL;

    process_t* me = scheduler_current();
    int agent_id = me ? me->agent_id : 0;
    if (agent_id > 0) {
        int r = agent_charge_signalfd(agent_id);
        if (r < 0) return r;
    }

    signalfd_obj_t* sfd = (signalfd_obj_t*) kmalloc(sizeof(signalfd_obj_t));
    if (!sfd) {
        if (agent_id > 0) agent_uncharge_signalfd(agent_id);
        return -ENOMEM;
    }
    sfd->mask = mask & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
    sfd->owner_agent_id = agent_id;

    int of_flags = O_RDONLY;
    if (flags & (SFD_NONBLOCK | O_NONBLOCK)) of_flags |= O_NONBLOCK;
    open_file_t* of = open_file_alloc(OPEN_FILE_SIGNALFD, NULL, of_flags);
    if (!of) {
        kfree(sfd);
        if (agent_id > 0) agent_uncharge_signalfd(agent_id);
        return -ENFILE;
    }
    of->priv = sfd;
    of->owner_agent_id = agent_id;
    s_active_signalfds++;
    *out_of = of;
    return 0;
}

int signalfd_update_mask(open_file_t* of, sigset_t mask, int flags) {
    if (!of || of->type != OPEN_FILE_SIGNALFD || !of->priv) return -EINVAL;
    if (flags & ~(SFD_NONBLOCK | SFD_CLOEXEC | O_NONBLOCK)) return -EINVAL;
    signalfd_obj_t* sfd = (signalfd_obj_t*) of->priv;
    sfd->mask = mask & ~(sigmask(SIGKILL) | sigmask(SIGSTOP));
    if (flags & (SFD_NONBLOCK | O_NONBLOCK)) of->flags |= O_NONBLOCK;
    else of->flags &= ~(O_NONBLOCK | O_NONBLOCK_LINUX);
    return 0;
}

static int signalfd_dequeue_one(process_t* me, sigset_t mask) {
    if (!me) return 0;
    uint64_t f = irq_save();
    sigset_t avail = me->sig_pending & mask;
    if (avail) {
        for (int sig = 1; sig < NSIG; sig++) {
            if (avail & sigmask(sig)) {
                me->sig_pending &= ~sigmask(sig);
                irq_restore(f);
                return sig;
            }
        }
    }
    if (me->group) {
        avail = me->group->sig_pending_group & mask;
        if (avail) {
            for (int sig = 1; sig < NSIG; sig++) {
                if (avail & sigmask(sig)) {
                    me->group->sig_pending_group &= ~sigmask(sig);
                    irq_restore(f);
                    return sig;
                }
            }
        }
    }
    irq_restore(f);
    return 0;
}

int signalfd_read_of(open_file_t* of, void* buf, uint32_t count) {
    if (!of || of->type != OPEN_FILE_SIGNALFD || !of->priv) return -EINVAL;
    if (count < sizeof(struct signalfd_siginfo)) return -EINVAL;
    signalfd_obj_t* sfd = (signalfd_obj_t*) of->priv;
    process_t* me = scheduler_current();
    if (!me) return -EINVAL;
    int nonblock = (of->flags & (O_NONBLOCK | O_NONBLOCK_LINUX)) != 0;

    uint32_t written = 0;
    while (written + sizeof(struct signalfd_siginfo) <= count) {
        int sig = signalfd_dequeue_one(me, sfd->mask);
        if (sig > 0) {
            struct signalfd_siginfo info;
            memset(&info, 0, sizeof(info));
            info.ssi_signo = (uint32_t)sig;
            info.ssi_pid = (uint32_t)me->pid;
            info.ssi_tid = (uint32_t)me->tid;
            memcpy((uint8_t*)buf + written, &info, sizeof(info));
            written += (uint32_t)sizeof(info);
            continue;
        }
        if (written > 0) break;
        if (nonblock) return -EAGAIN;
        if (signal_has_deliverable(me)) return -EINTR;
        if (me->group) {
            scheduler_wait_channel(&me->group->signalfd_wait);
        } else {
            scheduler_yield();
        }
    }
    return (int)written;
}

short signalfd_poll_of(open_file_t* of, short events, void** chan_out) {
    if (!of || of->type != OPEN_FILE_SIGNALFD || !of->priv) return POLLNVAL;
    signalfd_obj_t* sfd = (signalfd_obj_t*) of->priv;
    process_t* me = scheduler_current();
    short rev = 0;
    if (me) {
        sigset_t pend = me->sig_pending | (me->group ? me->group->sig_pending_group : 0);
        if (pend & sfd->mask) rev |= POLLIN;
        if (chan_out && me->group) *chan_out = &me->group->signalfd_wait;
    }
    return rev & (events | POLLERR | POLLHUP);
}

void signalfd_notify_signal(process_t* proc) {
    if (proc && proc->group) {
        scheduler_wake_channel(&proc->group->signalfd_wait);
    }
}

void signalfd_destroy_of(open_file_t* of) {
    if (!of || !of->priv) return;
    signalfd_obj_t* sfd = (signalfd_obj_t*) of->priv;
    of->priv = NULL;
    if (sfd->owner_agent_id > 0) agent_uncharge_signalfd(sfd->owner_agent_id);
    kfree(sfd);
    if (s_active_signalfds > 0) s_active_signalfds--;
}

/* ========================================================================= */
/*                                   FLOCK                                   */
/* ========================================================================= */

int flock_op(open_file_t* of, int operation) {
    if (!of || of->type != OPEN_FILE_VNODE || !of->vnode) return -EINVAL;
    int nonblock = (operation & LOCK_NB) != 0;
    int cmd = operation & ~LOCK_NB;
    if (cmd != LOCK_SH && cmd != LOCK_EX && cmd != LOCK_UN) return -EINVAL;

    vnode_t* vn = of->vnode;
    process_t* me = scheduler_current();

    if (cmd == LOCK_UN) {
        flock_release_file(of);
        return 0;
    }

    int want_ex = (cmd == LOCK_EX);

    for (;;) {
        kmutex_lock(&s_flock_lock);
        int conflict = 0;
        flock_entry_t* mine = NULL;
        for (flock_entry_t* e = s_flock_list; e; e = e->next) {
            if (e->vn != vn) continue;
            if (e->of == of) {
                mine = e;
                continue;
            }
            if (want_ex || e->is_exclusive) {
                conflict = 1;
                break;
            }
        }
        if (!conflict) {
            if (mine) {
                mine->is_exclusive = want_ex;
            } else {
                flock_entry_t* ne = (flock_entry_t*) kmalloc(sizeof(flock_entry_t));
                if (!ne) {
                    kmutex_unlock(&s_flock_lock);
                    return -ENOMEM;
                }
                ne->vn = vn;
                ne->of = of;
                ne->is_exclusive = want_ex;
                ne->next = s_flock_list;
                s_flock_list = ne;
                s_active_flocks++;
            }
            kmutex_unlock(&s_flock_lock);
            return 0;
        }
        kmutex_unlock(&s_flock_lock);

        if (nonblock) return -EAGAIN; /* EWOULDBLOCK == EAGAIN */
        if (me && signal_has_deliverable(me)) return -EINTR;
        scheduler_wait_channel(&s_flock_wait);
    }
}

void flock_release_file(open_file_t* of) {
    if (!of) return;
    int released = 0;
    kmutex_lock(&s_flock_lock);
    flock_entry_t** pp = &s_flock_list;
    while (*pp) {
        if ((*pp)->of == of) {
            flock_entry_t* dead = *pp;
            *pp = dead->next;
            kfree(dead);
            if (s_active_flocks > 0) s_active_flocks--;
            released = 1;
            continue;
        }
        pp = &(*pp)->next;
    }
    posix_lock_entry_t** pp2 = &s_posix_locks;
    while (*pp2) {
        if ((*pp2)->of == of) {
            posix_lock_entry_t* dead2 = *pp2;
            *pp2 = dead2->next;
            kfree(dead2);
            released = 1;
            continue;
        }
        pp2 = &(*pp2)->next;
    }
    kmutex_unlock(&s_flock_lock);
    if (released) {
        scheduler_wake_channel(&s_flock_wait);
    }
}

static void posix_lock_carve_locked(vnode_t* vn, open_file_t* of, int pid, int is_ofd, uint64_t rstart, uint64_t rend) {
    posix_lock_entry_t** pp = &s_posix_locks;
    while (*pp) {
        posix_lock_entry_t* e = *pp;
        int same_owner = is_ofd ? (e->is_ofd && e->of == of) : (!e->is_ofd && e->owner_pid == pid);
        if (e->vn == vn && same_owner && e->start <= rend && rstart <= e->end) {
            if (e->start >= rstart && e->end <= rend) {
                *pp = e->next;
                kfree(e);
                continue;
            }
            if (e->start < rstart && e->end > rend) {
                posix_lock_entry_t* tail = (posix_lock_entry_t*) kmalloc(sizeof(posix_lock_entry_t));
                if (tail) {
                    *tail = *e;
                    tail->start = rend + 1;
                    tail->next = e->next;
                    e->next = tail;
                }
                e->end = rstart - 1;
            } else if (e->start < rstart) {
                e->end = rstart - 1;
            } else {
                e->start = rend + 1;
            }
        }
        pp = &(*pp)->next;
    }
}

int fcntl_flock_op(open_file_t* of, int cmd, struct linux_flock* fl) {
    if (!of || of->type != OPEN_FILE_VNODE || !of->vnode || !fl) return -EINVAL;
    int is_ofd = (cmd == F_OFD_GETLK || cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW);
    int is_get = (cmd == F_GETLK || cmd == F_OFD_GETLK);
    int is_wait = (cmd == F_SETLKW || cmd == F_OFD_SETLKW);
    if (!is_get && !is_wait && cmd != F_SETLK && cmd != F_OFD_SETLK) return -EINVAL;

    if (fl->l_type != F_RDLCK && fl->l_type != F_WRLCK && fl->l_type != F_UNLCK) return -EINVAL;
    if (is_get && fl->l_type == F_UNLCK) return -EINVAL;

    int64_t base = 0;
    if (fl->l_whence == SEEK_SET) base = 0;
    else if (fl->l_whence == SEEK_CUR) base = (int64_t)of->offset;
    else if (fl->l_whence == SEEK_END) base = (int64_t)of->vnode->size;
    else return -EINVAL;

    int64_t start_s = base + fl->l_start;
    if (start_s < 0) return -EINVAL;

    uint64_t rstart = (uint64_t)start_s;
    uint64_t rend;
    if (fl->l_len == 0) {
        rend = 0xFFFFFFFFFFFFFFFFULL;
    } else if (fl->l_len > 0) {
        rend = rstart + (uint64_t)fl->l_len - 1ULL;
    } else {
        int64_t s2 = start_s + fl->l_len;
        if (s2 < 0) return -EINVAL;
        rstart = (uint64_t)s2;
        rend = (uint64_t)start_s - 1ULL;
    }

    process_t* me = scheduler_current();
    int pid = me ? me->pid : 0;
    vnode_t* vn = of->vnode;

    if (fl->l_type == F_UNLCK) {
        kmutex_lock(&s_flock_lock);
        posix_lock_carve_locked(vn, of, pid, is_ofd, rstart, rend);
        kmutex_unlock(&s_flock_lock);
        scheduler_wake_channel(&s_flock_wait);
        return 0;
    }

    int want_ex = (fl->l_type == F_WRLCK);
    for (;;) {
        kmutex_lock(&s_flock_lock);
        posix_lock_entry_t* blocker = NULL;
        for (posix_lock_entry_t* e = s_posix_locks; e; e = e->next) {
            if (e->vn != vn) continue;
            int same_owner = is_ofd ? (e->is_ofd && e->of == of) : (!e->is_ofd && e->owner_pid == pid);
            if (same_owner) continue;
            if ((want_ex || e->is_exclusive) && e->start <= rend && rstart <= e->end) {
                blocker = e;
                break;
            }
        }
        if (is_get) {
            if (blocker) {
                fl->l_type = blocker->is_exclusive ? F_WRLCK : F_RDLCK;
                fl->l_whence = SEEK_SET;
                fl->l_start = (int64_t)blocker->start;
                fl->l_len = (blocker->end == 0xFFFFFFFFFFFFFFFFULL) ? 0 : (int64_t)(blocker->end - blocker->start + 1ULL);
                fl->l_pid = blocker->is_ofd ? -1 : blocker->owner_pid;
            } else {
                fl->l_type = F_UNLCK;
            }
            kmutex_unlock(&s_flock_lock);
            return 0;
        }
        if (!blocker) {
            posix_lock_carve_locked(vn, of, pid, is_ofd, rstart, rend);
            posix_lock_entry_t* ne = (posix_lock_entry_t*) kmalloc(sizeof(posix_lock_entry_t));
            if (!ne) {
                kmutex_unlock(&s_flock_lock);
                return -ENOMEM;
            }
            ne->vn = vn;
            ne->of = of;
            ne->owner_pid = pid;
            ne->is_ofd = is_ofd;
            ne->is_exclusive = want_ex;
            ne->start = rstart;
            ne->end = rend;
            ne->next = s_posix_locks;
            s_posix_locks = ne;
            kmutex_unlock(&s_flock_lock);
            return 0;
        }
        kmutex_unlock(&s_flock_lock);
        if (!is_wait) return -EAGAIN;
        if (me && signal_has_deliverable(me)) return -EINTR;
        scheduler_wait_channel(&s_flock_wait);
    }
}

/* ========================================================================= */
/*                                   EPOLL                                   */
/* ========================================================================= */

static uint32_t file_edge_gen(open_file_t* of) {
    if (!of) return 0;
    if (of->type == OPEN_FILE_EVENTFD && of->priv) return ((eventfd_obj_t*)of->priv)->edge_gen;
    if (of->type == OPEN_FILE_TIMERFD && of->priv) return ((timerfd_obj_t*)of->priv)->edge_gen;
    return 0;
}

static uint32_t epoll_poll_item_events(open_file_t* of, uint32_t ep_mask) {
    if (!of) return EPOLLERR;
    short want = 0;
    if (ep_mask & (EPOLLIN | EPOLLRDNORM)) want |= POLLIN;
    if (ep_mask & EPOLLPRI) want |= POLLPRI;
    if (ep_mask & (EPOLLOUT | EPOLLWRNORM)) want |= POLLOUT;

    short rev = vfs_poll(of, want, NULL);
    uint32_t out = 0;
    if (rev & POLLIN)  out |= (ep_mask & EPOLLRDNORM) ? (EPOLLIN | EPOLLRDNORM) : EPOLLIN;
    if (rev & POLLPRI) out |= EPOLLPRI;
    if (rev & POLLOUT) out |= (ep_mask & EPOLLWRNORM) ? (EPOLLOUT | EPOLLWRNORM) : EPOLLOUT;
    if (rev & POLLERR) out |= EPOLLERR;
    if (rev & POLLHUP) {
        out |= EPOLLHUP;
        if (ep_mask & EPOLLRDHUP) out |= EPOLLRDHUP;
    }
    return out & (ep_mask | EPOLLERR | EPOLLHUP);
}

/* Cycle & nesting depth check for nested epoll (caller holds s_epoll_lock) */
static int epoll_check_loop_locked(epoll_inst_t* target, epoll_inst_t* origin, int depth) {
    if (depth > EPOLL_MAX_DEPTH) return -ELOOP;
    if (target == origin) return -ELOOP;
    for (epoll_item_t* it = target->items; it; it = it->next) {
        if (it->file && it->file->type == OPEN_FILE_EPOLL && it->file->priv) {
            int r = epoll_check_loop_locked((epoll_inst_t*)it->file->priv, origin, depth + 1);
            if (r < 0) return r;
        }
    }
    return 0;
}

static void add_poll_channel_unique(process_t* me, void* chan) {
    if (!me || !chan || me->num_poll_channels >= MAX_POLL_CHANNELS) return;
    for (int i = 0; i < me->num_poll_channels; i++) {
        if (me->poll_channels[i] == chan) return;
    }
    me->poll_channels[me->num_poll_channels++] = chan;
}

static void epoll_collect_channels_locked(epoll_inst_t* ep, process_t* me, int depth) {
    if (!ep || !me || depth > EPOLL_MAX_DEPTH) return;
    add_poll_channel_unique(me, &ep->wait_chan);
    for (epoll_item_t* it = ep->items; it; it = it->next) {
        if (it->disabled || !it->file) continue;
        if (it->file->type == OPEN_FILE_EPOLL && it->file->priv) {
            epoll_collect_channels_locked((epoll_inst_t*)it->file->priv, me, depth + 1);
            continue;
        }
        if (it->events & (EPOLLIN | EPOLLRDNORM | EPOLLPRI | EPOLLRDHUP)) {
            void* ch = NULL;
            vfs_poll(it->file, POLLIN, &ch);
            if (ch) add_poll_channel_unique(me, ch);
        }
        if (it->events & (EPOLLOUT | EPOLLWRNORM)) {
            void* ch = NULL;
            vfs_poll(it->file, POLLOUT, &ch);
            if (ch) add_poll_channel_unique(me, ch);
        }
    }
}

int epoll_create_open_file(int flags, open_file_t** out_of) {
    if (!out_of) return -EINVAL;
    if (flags & ~EPOLL_CLOEXEC) return -EINVAL;

    epoll_inst_t* ep = (epoll_inst_t*) kmalloc(sizeof(epoll_inst_t));
    if (!ep) return -ENOMEM;
    memset(ep, 0, sizeof(*ep));

    open_file_t* of = open_file_alloc(OPEN_FILE_EPOLL, NULL, O_RDWR);
    if (!of) {
        kfree(ep);
        return -ENFILE;
    }
    of->priv = ep;
    process_t* me = scheduler_current();
    of->owner_agent_id = me ? me->agent_id : 0;

    kmutex_lock(&s_epoll_lock);
    ep->next_all = s_epoll_list;
    s_epoll_list = ep;
    s_active_epoll_instances++;
    kmutex_unlock(&s_epoll_lock);

    *out_of = of;
    return 0;
}

int epoll_ctl_op(open_file_t* ep_of, int op, int target_fd, open_file_t* target_of, const struct epoll_event* ev) {
    if (!ep_of || ep_of->type != OPEN_FILE_EPOLL || !ep_of->priv) return -EINVAL;
    if (!target_of) return -EBADF;
    if (ep_of == target_of) return -EINVAL;
    if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_DEL && op != EPOLL_CTL_MOD) return -EINVAL;
    if (op != EPOLL_CTL_DEL && !ev) return -EFAULT;

    /* Regular files / dirs do not support epoll on Linux (return -EPERM) */
    if (target_of->type == OPEN_FILE_VNODE && target_of->vnode &&
        (!target_of->vnode->ops || !target_of->vnode->ops->poll)) {
        return -EPERM;
    }

    epoll_inst_t* ep = (epoll_inst_t*) ep_of->priv;
    process_t* me = scheduler_current();
    int agent_id = me ? me->agent_id : 0;

    kmutex_lock(&s_epoll_lock);

    /* Find existing entry matching (target_fd, target_of) */
    epoll_item_t* prev = NULL;
    epoll_item_t* cur = ep->items;
    while (cur) {
        if (cur->fd == target_fd && cur->file == target_of) break;
        prev = cur;
        cur = cur->next;
    }

    if (op == EPOLL_CTL_ADD) {
        if (cur) {
            kmutex_unlock(&s_epoll_lock);
            return -EEXIST;
        }
        if (ep->item_count >= EPOLL_MAX_ITEMS_PER_INSTANCE) {
            kmutex_unlock(&s_epoll_lock);
            return -ENOSPC;
        }
        /* EPOLLEXCLUSIVE validation per Linux ABI */
        if (ev->events & EPOLLEXCLUSIVE) {
            if ((ev->events & EPOLLONESHOT) || target_of->type == OPEN_FILE_EPOLL) {
                kmutex_unlock(&s_epoll_lock);
                return -EINVAL;
            }
        }
        /* Nested epoll loop and depth check */
        if (target_of->type == OPEN_FILE_EPOLL && target_of->priv) {
            int lr = epoll_check_loop_locked((epoll_inst_t*)target_of->priv, ep, 1);
            if (lr < 0) {
                kmutex_unlock(&s_epoll_lock);
                return lr;
            }
        }
        /* Per-agent epoll watch budget */
        if (agent_id > 0) {
            int br = agent_charge_epoll_watch(agent_id);
            if (br < 0) {
                kmutex_unlock(&s_epoll_lock);
                return br;
            }
        }

        epoll_item_t* item = (epoll_item_t*) kmalloc(sizeof(epoll_item_t));
        if (!item) {
            if (agent_id > 0) agent_uncharge_epoll_watch(agent_id);
            kmutex_unlock(&s_epoll_lock);
            return -ENOMEM;
        }
        item->fd = target_fd;
        item->file = target_of;
        item->events = ev->events | EPOLLERR | EPOLLHUP;
        item->data = ev->data.u64;
        item->last_revents = 0;
        item->last_edge_gen = 0;
        item->disabled = 0;
        item->owner_agent_id = agent_id;
        item->next = ep->items;
        ep->items = item;
        ep->item_count++;
        s_active_epoll_items++;

        kmutex_unlock(&s_epoll_lock);
        scheduler_wake_channel(&ep->wait_chan);
        return 0;
    }

    if (op == EPOLL_CTL_MOD) {
        if (!cur) {
            kmutex_unlock(&s_epoll_lock);
            return -ENOENT;
        }
        /* Linux forbids EPOLL_CTL_MOD with EPOLLEXCLUSIVE or modifying an EPOLLEXCLUSIVE watch */
        if ((ev->events & EPOLLEXCLUSIVE) || (cur->events & EPOLLEXCLUSIVE)) {
            kmutex_unlock(&s_epoll_lock);
            return -EINVAL;
        }
        cur->events = ev->events | EPOLLERR | EPOLLHUP;
        cur->data = ev->data.u64;
        cur->last_revents = 0;
        cur->last_edge_gen = 0;
        cur->disabled = 0;
        kmutex_unlock(&s_epoll_lock);
        scheduler_wake_channel(&ep->wait_chan);
        return 0;
    }

    /* EPOLL_CTL_DEL */
    if (!cur) {
        kmutex_unlock(&s_epoll_lock);
        return -ENOENT;
    }
    if (prev) prev->next = cur->next;
    else ep->items = cur->next;
    ep->item_count--;
    if (s_active_epoll_items > 0) s_active_epoll_items--;
    int item_agent = cur->owner_agent_id;
    kfree(cur);
    kmutex_unlock(&s_epoll_lock);
    if (item_agent > 0) agent_uncharge_epoll_watch(item_agent);
    scheduler_wake_channel(&ep->wait_chan);
    return 0;
}

int epoll_wait_op(open_file_t* ep_of, struct epoll_event* out_events, int maxevents, int timeout_ms) {
    if (!ep_of || ep_of->type != OPEN_FILE_EPOLL || !ep_of->priv) return -EINVAL;
    if (!out_events || maxevents <= 0 || maxevents > 256) return -EINVAL;

    process_t* me = scheduler_current();
    if (!me) return -EINVAL;

    /* Hold a reference to ep_of across blocking wait so another thread closing epfd
       cannot free ep out from under us; track on me->active_wait_of for force-exit cleanup */
    open_file_ref(ep_of);
    me->active_wait_of = ep_of;

    epoll_inst_t* ep = (epoll_inst_t*) ep_of->priv;
    uint32_t deadline = 0;
    if (timeout_ms > 0) {
        uint32_t wait_ticks = (uint32_t)((timeout_ms + 9) / 10);
        if (wait_ticks == 0) wait_ticks = 1;
        deadline = timer_get_ticks() + wait_ticks;
    }

    int ready_count = 0;
    int ret_val = 0;

    for (;;) {
        if (signal_has_deliverable(me)) {
            ret_val = -EINTR;
            break;
        }

        uint64_t ep_wake_seq = scheduler_wake_epoch();
        kmutex_lock(&s_epoll_lock);
        ready_count = 0;
        for (epoll_item_t* it = ep->items; it && ready_count < maxevents; it = it->next) {
            if (it->disabled || !it->file) continue;
            uint32_t rev = epoll_poll_item_events(it->file, it->events);
            if (rev == 0) {
                it->last_revents = 0;
                continue;
            }
            if (it->events & EPOLLET) {
                uint32_t cur_gen = file_edge_gen(it->file);
                uint32_t new_bits = rev & ~it->last_revents;
                int gen_changed = (cur_gen != 0 && cur_gen != it->last_edge_gen);
                if (new_bits == 0 && !gen_changed) {
                    continue;
                }
                it->last_revents = rev;
                it->last_edge_gen = cur_gen;
            }
            if (it->events & EPOLLONESHOT) {
                it->disabled = 1;
            }
            out_events[ready_count].events = rev;
            out_events[ready_count].data.u64 = it->data;
            ready_count++;
        }

        if (ready_count > 0) {
            kmutex_unlock(&s_epoll_lock);
            ret_val = ready_count;
            break;
        }

        if (timeout_ms == 0) {
            kmutex_unlock(&s_epoll_lock);
            ret_val = 0;
            break;
        }

        if (timeout_ms > 0 && (int32_t)(timer_get_ticks() - deadline) >= 0) {
            kmutex_unlock(&s_epoll_lock);
            ret_val = 0;
            break;
        }

        /* Collect wait channels under s_epoll_lock, then release BEFORE sleeping */
        me->num_poll_channels = 0;
        epoll_collect_channels_locked(ep, me, 0);
        kmutex_unlock(&s_epoll_lock);

        MIGHT_SLEEP("sys_epoll_wait");
        STRESS_PREEMPT("epoll_before_sleep", 8);
        uint64_t ef = irq_save();
        if (scheduler_wake_epoch() != ep_wake_seq || signal_has_deliverable(me)) {
            irq_restore(ef);
            continue;
        }
        if (timeout_ms > 0) {
            if ((int32_t)(timer_get_ticks() - deadline) >= 0) {
                irq_restore(ef);
                ret_val = 0;
                break;
            }
            timer_sleep_enqueue(me, deadline);
            add_poll_channel_unique(me, &me->sleep_deadline);
        }

        scheduler_sleep_poll_irq(ef);

        if (timeout_ms > 0) {
            timer_sleep_dequeue(me);
        }
    }

    me->num_poll_channels = 0;
    me->active_wait_of = NULL;
    open_file_unref(ep_of);
    return ret_val;
}

short epoll_poll_of(open_file_t* ep_of, short events, void** chan_out) {
    if (!ep_of || ep_of->type != OPEN_FILE_EPOLL || !ep_of->priv) return POLLNVAL;
    epoll_inst_t* ep = (epoll_inst_t*) ep_of->priv;
    short rev = 0;
    /* Note: may be called while s_epoll_lock is already held (nested epoll_wait)
       or unlocked (from poll()). Avoid recursive lock deadlock. */
    for (epoll_item_t* it = ep->items; it; it = it->next) {
        if (it->disabled || !it->file) continue;
        if (epoll_poll_item_events(it->file, it->events) != 0) {
            rev |= POLLIN;
            break;
        }
    }
    if (chan_out) *chan_out = &ep->wait_chan;
    return rev & (events | POLLERR | POLLHUP);
}

void epoll_notify_file_closed(open_file_t* closed_of) {
    if (!closed_of) return;
    kmutex_lock(&s_epoll_lock);
    for (epoll_inst_t* ep = s_epoll_list; ep; ep = ep->next_all) {
        int removed = 0;
        epoll_item_t** pp = &ep->items;
        while (*pp) {
            if ((*pp)->file == closed_of) {
                epoll_item_t* dead = *pp;
                *pp = dead->next;
                ep->item_count--;
                if (s_active_epoll_items > 0) s_active_epoll_items--;
                int item_agent = dead->owner_agent_id;
                kfree(dead);
                if (item_agent > 0) agent_uncharge_epoll_watch(item_agent);
                removed = 1;
                continue;
            }
            pp = &(*pp)->next;
        }
        if (removed) {
            scheduler_wake_channel(&ep->wait_chan);
        }
    }
    kmutex_unlock(&s_epoll_lock);
}

void epoll_destroy_of(open_file_t* ep_of) {
    if (!ep_of || !ep_of->priv) return;
    epoll_inst_t* ep = (epoll_inst_t*) ep_of->priv;
    ep_of->priv = NULL;

    kmutex_lock(&s_epoll_lock);
    epoll_inst_t** pp = &s_epoll_list;
    while (*pp) {
        if (*pp == ep) {
            *pp = ep->next_all;
            break;
        }
        pp = &(*pp)->next_all;
    }

    epoll_item_t* it = ep->items;
    ep->items = NULL;
    ep->item_count = 0;
    while (it) {
        epoll_item_t* next = it->next;
        if (s_active_epoll_items > 0) s_active_epoll_items--;
        if (it->owner_agent_id > 0) agent_uncharge_epoll_watch(it->owner_agent_id);
        kfree(it);
        it = next;
    }
    if (s_active_epoll_instances > 0) s_active_epoll_instances--;
    kmutex_unlock(&s_epoll_lock);

    scheduler_wake_channel(&ep->wait_chan);
    kfree(ep);
}
