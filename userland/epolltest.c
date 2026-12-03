#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#ifndef EPOLLEXCLUSIVE
#define EPOLLEXCLUSIVE (1U << 28)
#endif

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("[epolltest] PASS: %s\n", msg); } \
    else { g_fail++; printf("[epolltest] FAIL: %s (errno=%d)\n", msg, errno); } \
} while (0)

/* 1. AF_INET TCP sockets over loopback (127.0.0.1) */
static void test_tcp_loopback(void) {
    int srv = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(srv >= 0, "TCP socket() created");
    if (srv < 0) return;

    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(18765);

    int br = bind(srv, (struct sockaddr*)&addr, sizeof(addr));
    int lr = listen(srv, 4);
    CHECK(br == 0 && lr == 0, "TCP bind/listen on 127.0.0.1:18765");

    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = srv;
    epoll_ctl(ep, EPOLL_CTL_ADD, srv, &ev);

    int cli = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int cr = connect(cli, (struct sockaddr*)&addr, sizeof(addr));
    CHECK(cr == 0 || errno == EINPROGRESS, "TCP loopback connect() initiated");

    struct epoll_event out[4];
    int n = epoll_wait(ep, out, 4, 2000);
    CHECK(n >= 1 && out[0].data.fd == srv && (out[0].events & EPOLLIN), "epoll_wait saw TCP listening socket EPOLLIN");

    int acc = accept4(srv, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    CHECK(acc >= 0, "accept4(SOCK_NONBLOCK|SOCK_CLOEXEC) accepted TCP client");

    if (acc >= 0) {
        ev.events = EPOLLIN;
        ev.data.fd = acc;
        epoll_ctl(ep, EPOLL_CTL_ADD, acc, &ev);

        const char* msg = "EPOLL_TCP_LOOPBACK_OK";
        ssize_t wn = write(cli, msg, strlen(msg));
        CHECK(wn == (ssize_t)strlen(msg), "TCP client wrote payload over 127.0.0.1");

        n = epoll_wait(ep, out, 4, 2000);
        CHECK(n >= 1 && out[0].data.fd == acc && (out[0].events & EPOLLIN), "epoll_wait saw TCP server peer EPOLLIN");

        char rbuf[64];
        memset(rbuf, 0, sizeof(rbuf));
        ssize_t rn = read(acc, rbuf, sizeof(rbuf) - 1);
        CHECK(rn == (ssize_t)strlen(msg) && strcmp(rbuf, msg) == 0, "TCP loopback payload integrity verified");
        close(acc);
    }
    close(cli);
    close(srv);
    close(ep);
}

/* 2. PTY / TTY inside epoll */
static void test_pty_epoll(void) {
    int master = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_NONBLOCK);
    CHECK(master >= 0, "open(/dev/ptmx) succeeded");
    if (master < 0) return;

    int unlock = 0;
    ioctl(master, TIOCSPTLCK, &unlock);
    int ptn = -1;
    ioctl(master, TIOCGPTN, &ptn);
    char slave_path[64];
    snprintf(slave_path, sizeof(slave_path), "/dev/pts/%d", ptn);
    int slave = open(slave_path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    CHECK(slave >= 0, "open(/dev/pts/N) slave TTY succeeded");

    if (slave >= 0) {
        int ep = epoll_create1(0);
        struct epoll_event ev, out[2];
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.fd = master;
        CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, master, &ev) == 0, "epoll_ctl ADD PTY master succeeded");

        /* Write to slave -> master becomes EPOLLIN */
        const char* tmsg = "PTY_EPOLL_PING\n";
        ssize_t wn = write(slave, tmsg, strlen(tmsg));
        CHECK(wn == (ssize_t)strlen(tmsg), "write to PTY slave succeeded");

        int n = epoll_wait(ep, out, 2, 1000);
        CHECK(n == 1 && out[0].data.fd == master && (out[0].events & EPOLLIN), "epoll_wait saw PTY master EPOLLIN");

        char buf[64];
        memset(buf, 0, sizeof(buf));
        ssize_t rn = read(master, buf, sizeof(buf) - 1);
        CHECK(rn > 0 && strstr(buf, "PTY_EPOLL_PING") != NULL, "read from PTY master matched payload");
        close(ep);
        close(slave);
    }
    close(master);
}

/* 3. Multithreaded eventfd + timerfd inside epoll */
struct mt_ev_arg {
    int ep;
    int efd;
    int tfd;
    volatile int got_efd;
    volatile int got_tfd;
};

static void* mt_epoll_waiter(void* arg) {
    struct mt_ev_arg* a = (struct mt_ev_arg*)arg;
    struct epoll_event evs[4];
    for (int iter = 0; iter < 10 && (!a->got_efd || !a->got_tfd); iter++) {
        int n = epoll_wait(a->ep, evs, 4, 1500);
        for (int i = 0; i < n; i++) {
            uint64_t v = 0;
            if (evs[i].data.fd == a->efd) {
                if (read(a->efd, &v, sizeof(v)) == 8 && v > 0) a->got_efd = 1;
            } else if (evs[i].data.fd == a->tfd) {
                if (read(a->tfd, &v, sizeof(v)) == 8 && v > 0) a->got_tfd = 1;
            }
        }
    }
    return NULL;
}

static void test_mt_eventfd_timerfd(void) {
    int ep = epoll_create1(0);
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    CHECK(ep >= 0 && efd >= 0 && tfd >= 0, "created epoll + eventfd + timerfd");

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = efd;
    epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev);
    ev.data.fd = tfd;
    epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev);

    struct mt_ev_arg a = { ep, efd, tfd, 0, 0 };
    pthread_t th1, th2;
    pthread_create(&th1, NULL, mt_epoll_waiter, &a);
    pthread_create(&th2, NULL, mt_epoll_waiter, &a);

    usleep(50000);
    /* Arm timerfd for 80ms */
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_nsec = 80000000;
    timerfd_settime(tfd, 0, &its, NULL);

    /* Signal eventfd */
    uint64_t one = 1;
    write(efd, &one, sizeof(one));

    pthread_join(th1, NULL);
    pthread_join(th2, NULL);
    CHECK(a.got_efd == 1 && a.got_tfd == 1, "multithreaded epoll received both eventfd and timerfd");

    close(tfd);
    close(efd);
    close(ep);
}

/* 4. Thundering herd: N=4 threads on 1 epoll, M=20 events, exact-once delivery with EPOLLONESHOT|EPOLLET */
#define HERD_THREADS 4
#define HERD_EVENTS  20

struct herd_ctx {
    int ep;
    int efds[HERD_EVENTS];
    int counts[HERD_EVENTS];
    volatile int total_delivered;
    volatile int stop;
    pthread_mutex_t mu;
};

static void* herd_worker(void* arg) {
    struct herd_ctx* c = (struct herd_ctx*)arg;
    struct epoll_event evs[4];
    while (!c->stop) {
        int n = epoll_wait(c->ep, evs, 4, 100);
        if (n <= 0) continue;
        for (int i = 0; i < n; i++) {
            int idx = (int)evs[i].data.u32;
            if (idx >= 0 && idx < HERD_EVENTS) {
                uint64_t v = 0;
                read(c->efds[idx], &v, sizeof(v));
                pthread_mutex_lock(&c->mu);
                c->counts[idx]++;
                c->total_delivered++;
                if (c->total_delivered >= HERD_EVENTS) c->stop = 1;
                pthread_mutex_unlock(&c->mu);
            }
        }
    }
    return NULL;
}

static void test_thundering_herd(void) {
    struct herd_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    pthread_mutex_init(&ctx.mu, NULL);
    ctx.ep = epoll_create1(0);

    for (int i = 0; i < HERD_EVENTS; i++) {
        ctx.efds[i] = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN | EPOLLONESHOT | EPOLLET;
        ev.data.u32 = (uint32_t)i;
        epoll_ctl(ctx.ep, EPOLL_CTL_ADD, ctx.efds[i], &ev);
    }

    pthread_t th[HERD_THREADS];
    for (int t = 0; t < HERD_THREADS; t++) {
        pthread_create(&th[t], NULL, herd_worker, &ctx);
    }

    usleep(50000);
    uint64_t one = 1;
    for (int i = 0; i < HERD_EVENTS; i++) {
        write(ctx.efds[i], &one, sizeof(one));
    }

    for (int w = 0; w < 50 && ctx.total_delivered < HERD_EVENTS; w++) {
        usleep(50000);
    }
    ctx.stop = 1;
    for (int t = 0; t < HERD_THREADS; t++) {
        pthread_join(th[t], NULL);
    }

    int exact_once = (ctx.total_delivered == HERD_EVENTS);
    for (int i = 0; i < HERD_EVENTS; i++) {
        if (ctx.counts[i] != 1) exact_once = 0;
        close(ctx.efds[i]);
    }
    close(ctx.ep);
    CHECK(exact_once, "thundering herd (4 threads, 20 events, EPOLLONESHOT|EPOLLET) exact-once delivery");
}

/* 5. Nested epoll & loop detection (-ELOOP) */
static void test_nested_epoll(void) {
    int ep1 = epoll_create1(0);
    int ep2 = epoll_create1(0);
    int efd = eventfd(0, EFD_NONBLOCK);
    struct epoll_event ev, out[2];
    memset(&ev, 0, sizeof(ev));

    /* Self-loop must fail with EINVAL */
    ev.events = EPOLLIN;
    ev.data.fd = ep1;
    int r_self = epoll_ctl(ep1, EPOLL_CTL_ADD, ep1, &ev);
    CHECK(r_self < 0 && errno == EINVAL, "epoll_ctl self-watch rejected with EINVAL");

    /* ep2 watches efd; ep1 watches ep2 */
    ev.data.fd = efd;
    CHECK(epoll_ctl(ep2, EPOLL_CTL_ADD, efd, &ev) == 0, "ep2 watches eventfd");
    ev.data.fd = ep2;
    CHECK(epoll_ctl(ep1, EPOLL_CTL_ADD, ep2, &ev) == 0, "ep1 watches nested ep2");

    /* Closing loop: ep2 watches ep1 -> MUST return -ELOOP */
    ev.data.fd = ep1;
    int r_loop = epoll_ctl(ep2, EPOLL_CTL_ADD, ep1, &ev);
    CHECK(r_loop < 0 && errno == ELOOP, "nested epoll loop (ep1->ep2->ep1) rejected with ELOOP");

    /* Event propagation through nested epoll: signal efd -> ep1 wakes with ep2 ready */
    uint64_t one = 1;
    write(efd, &one, sizeof(one));
    int n = epoll_wait(ep1, out, 2, 1000);
    CHECK(n == 1 && out[0].data.fd == ep2 && (out[0].events & EPOLLIN), "nested epoll propagated eventfd readiness to outer ep1");

    close(efd);
    close(ep2);
    close(ep1);
}

/* 6. Closing fd while another thread is in epoll_wait + epoll_ctl on closed fd */
struct close_race_ctx {
    int ep;
    int pfd[2];
    volatile int entered;
    volatile int exited;
    int wait_rc;
};

static void* close_race_waiter(void* arg) {
    struct close_race_ctx* c = (struct close_race_ctx*)arg;
    struct epoll_event out[2];
    c->entered = 1;
    c->wait_rc = epoll_wait(c->ep, out, 2, 400);
    c->exited = 1;
    return NULL;
}

static void test_close_while_waiting_and_badf(void) {
    struct close_race_ctx c;
    memset(&c, 0, sizeof(c));
    c.ep = epoll_create1(0);
    pipe2(c.pfd, O_NONBLOCK | O_CLOEXEC);

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = c.pfd[0];
    epoll_ctl(c.ep, EPOLL_CTL_ADD, c.pfd[0], &ev);

    pthread_t th;
    pthread_create(&th, NULL, close_race_waiter, &c);
    while (!c.entered) usleep(10000);
    usleep(50000);

    /* Close watched pipe read end AND write end while waiter is inside epoll_wait */
    int closed_fd = c.pfd[0];
    close(c.pfd[0]);
    close(c.pfd[1]);

    pthread_join(th, NULL);
    CHECK(c.exited == 1 && c.wait_rc >= 0, "closing watched fd while another thread in epoll_wait exited cleanly");

    /* epoll_ctl on closed fd -> MUST return EBADF */
    int r_bad = epoll_ctl(c.ep, EPOLL_CTL_MOD, closed_fd, &ev);
    CHECK(r_bad < 0 && errno == EBADF, "epoll_ctl on closed fd rejected with EBADF");

    close(c.ep);
}

/* 7. EPOLLEXCLUSIVE semantics (supported + Linux EINVAL restrictions verified) */
static void test_epollexclusive(void) {
    int ep1 = epoll_create1(0);
    int ep2 = epoll_create1(0);
    int efd = eventfd(0, EFD_NONBLOCK);
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));

    /* EPOLLEXCLUSIVE | EPOLLONESHOT -> EINVAL */
    ev.events = EPOLLIN | EPOLLEXCLUSIVE | EPOLLONESHOT;
    ev.data.fd = efd;
    int r1 = epoll_ctl(ep1, EPOLL_CTL_ADD, efd, &ev);
    CHECK(r1 < 0 && errno == EINVAL, "EPOLLEXCLUSIVE|EPOLLONESHOT rejected with EINVAL");

    /* Nested epoll with EPOLLEXCLUSIVE -> EINVAL */
    ev.events = EPOLLIN | EPOLLEXCLUSIVE;
    ev.data.fd = ep2;
    int r2 = epoll_ctl(ep1, EPOLL_CTL_ADD, ep2, &ev);
    CHECK(r2 < 0 && errno == EINVAL, "EPOLLEXCLUSIVE on nested epoll fd rejected with EINVAL");

    /* Valid ADD with EPOLLEXCLUSIVE succeeds */
    ev.events = EPOLLIN | EPOLLEXCLUSIVE;
    ev.data.fd = efd;
    int r3 = epoll_ctl(ep1, EPOLL_CTL_ADD, efd, &ev);
    CHECK(r3 == 0, "EPOLLEXCLUSIVE valid ADD succeeded");

    /* MOD on EPOLLEXCLUSIVE item -> EINVAL */
    int r4 = epoll_ctl(ep1, EPOLL_CTL_MOD, efd, &ev);
    CHECK(r4 < 0 && errno == EINVAL, "EPOLLEXCLUSIVE EPOLL_CTL_MOD rejected with EINVAL");

    close(efd);
    close(ep2);
    close(ep1);
}

/* 8. epoll_pwait atomic signal-mask semantics */
static volatile int g_usr1_count = 0;
static void usr1_handler(int sig) {
    (void)sig;
    g_usr1_count++;
}

static void test_epoll_pwait_sigmask(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = usr1_handler;
    sigaction(SIGUSR1, &sa, NULL);

    /* Block SIGUSR1 in normal execution */
    sigset_t blk, oldmask, empty, cur;
    sigemptyset(&blk);
    sigaddset(&blk, SIGUSR1);
    sigprocmask(SIG_BLOCK, &blk, &oldmask);

    g_usr1_count = 0;
    kill(getpid(), SIGUSR1);
    /* Must NOT be delivered yet because SIGUSR1 is blocked */
    int blocked_ok = (g_usr1_count == 0);

    int ep = epoll_create1(0);
    int pfd[2];
    pipe2(pfd, O_NONBLOCK);
    struct epoll_event ev, out[2];
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = pfd[0];
    epoll_ctl(ep, EPOLL_CTL_ADD, pfd[0], &ev);

    /* epoll_pwait with empty sigmask atomically unblocks SIGUSR1 -> returns -1/EINTR & runs handler */
    sigemptyset(&empty);
    int r = epoll_pwait(ep, out, 2, 1000, &empty);
    int eintr_ok = (r == -1 && errno == EINTR && g_usr1_count == 1);

    /* Verify SIGUSR1 is STILL blocked after epoll_pwait returns! */
    sigemptyset(&cur);
    sigprocmask(SIG_SETMASK, NULL, &cur);
    int restored_ok = (sigismember(&cur, SIGUSR1) == 1);

    CHECK(blocked_ok && eintr_ok && restored_ok, "epoll_pwait atomic sigmask unmask/EINTR/restore semantics");

    sigprocmask(SIG_SETMASK, &oldmask, NULL);
    close(pfd[0]);
    close(pfd[1]);
    close(ep);
}

int main(void) {
    printf("=== [epolltest] Stage B.2 Comprehensive Epoll Coverage Suite ===\n");
    test_tcp_loopback();
    test_pty_epoll();
    test_mt_eventfd_timerfd();
    test_thundering_herd();
    test_nested_epoll();
    test_close_while_waiting_and_badf();
    test_epollexclusive();
    test_epoll_pwait_sigmask();
    printf("=== [epolltest] Summary: %d passed, %d failed ===\n", g_pass, g_fail);
    if (g_fail == 0) {
        printf("ALL EPOLL COVERAGE TESTS PASSED!\n");
        return 0;
    }
    return 1;
}
