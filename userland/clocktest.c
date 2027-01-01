/*
 * clocktest - the clock that programs read themselves, and sleeps between two ticks.
 *   clocktest            all checks
 *   clocktest coarse     for a machine without a usable timer: sleeps may be up to 25 ms late
 *   clocktest where      print the address of the library
 */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int64_t s_late = 2000000; /* ns, for the best of several attempts */

static void fail(const char* what, long long a, long long b) {
    printf("CLOCK FAILED: %s (%lld, %lld)\n", what, a, b);
    fflush(stdout);
    _exit(1);
}

static int64_t ns(struct timespec t) { return t.tv_sec * 1000000000LL + t.tv_nsec; }

static int64_t now(int clock) {
    struct timespec t;
    if (clock_gettime(clock, &t) != 0) fail("clock_gettime", clock, errno);
    return ns(t);
}

static int64_t ask(int clock) {
    struct timespec t;
    if (syscall(SYS_clock_gettime, clock, &t) != 0) fail("clock_gettime system call", clock, errno);
    return ns(t);
}

static void clocks(void) {
    static const int all[] = { CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW, CLOCK_BOOTTIME };
    for (unsigned c = 0; c < sizeof(all) / sizeof(all[0]); c++)
        for (int i = 0; i < 2000; i++) {
            const int64_t before = ask(all[c]), here = now(all[c]), after = ask(all[c]);
            if (here < before || here > after) fail("program and kernel disagree about the time", here - before, after - here);
        }
    int64_t last = 0;
    for (int i = 0; i < 1000000; i++) {
        const int64_t t = now(CLOCK_MONOTONIC);
        if (t < last) fail("the time went back", last, t);
        last = t;
    }
    struct timeval v;
    gettimeofday(&v, NULL);
    const int64_t real = now(CLOCK_REALTIME);
    if (real / 1000 - (v.tv_sec * 1000000LL + v.tv_usec) > 100000 || time(NULL) - real / 1000000000 > 1)
        fail("gettimeofday or time", v.tv_sec, time(NULL));
}

/* The clock comes from the processor, this from the timer chip */
#define SYS_myos_ticks 1000

static void rate(void) {
    const long ticks = syscall(SYS_myos_ticks);
    const int64_t start = now(CLOCK_MONOTONIC);
    while (now(CLOCK_MONOTONIC) - start < 2000000000LL) usleep(10000);
    const long got = syscall(SYS_myos_ticks) - ticks;
    if (got < 190 || got > 210) fail("the clock runs too fast or too slowly: ticks in 2 s", got, 200);
}

/* ---- never early, and close */

static void* s_unused;
static pthread_mutex_t s_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cond = PTHREAD_COND_INITIALIZER;

static struct timespec after(int clock, int64_t d) {
    const int64_t t = now(clock) + d;
    return (struct timespec){ t / 1000000000, t % 1000000000 };
}

static void nap(int kind, int64_t d) {
    struct timespec t = { d / 1000000000, d % 1000000000 };
    struct timeval v = { d / 1000000000, d % 1000000000 / 1000 };
    struct epoll_event e;
    static int ep = -1;
    switch (kind) {
    case 0: nanosleep(&t, NULL); break;
    case 1: t = after(CLOCK_MONOTONIC, d); clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL); break;
    case 2: t = after(CLOCK_REALTIME, d); clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &t, NULL); break;
    case 3: poll(NULL, 0, (int)(d / 1000000)); break;
    case 4: select(0, NULL, NULL, NULL, &v); break;
    case 5: if (ep < 0) ep = epoll_create1(0); epoll_wait(ep, &e, 1, (int)(d / 1000000)); break;
    case 6:
        pthread_mutex_lock(&s_mutex);
        t = after(CLOCK_REALTIME, d);
        pthread_cond_timedwait(&s_cond, &s_mutex, &t);
        pthread_mutex_unlock(&s_mutex);
        break;
    }
}

static const char* const s_kinds[] = { "nanosleep", "clock_nanosleep monotonic", "clock_nanosleep time of day", "poll", "select", "epoll_wait", "pthread_cond_timedwait" };

static void sleeps(void) {
    for (int kind = 0; kind < 7; kind++) {
        int64_t best = INT64_MAX;
        for (int i = 0; i < 8; i++) {
            const int64_t d = 3000000, start = now(CLOCK_MONOTONIC);
            nap(kind, d);
            const int64_t late = now(CLOCK_MONOTONIC) - start - d;
            if (late < 0) fail(s_kinds[kind], late, d);
            if (late < best) best = late;
        }
        if (best > s_late) fail(s_kinds[kind], best, s_late);
    }
}

/* Several at once, so that the timer has to be set again for the next one */
static void* sleeper(void* arg) {
    const int64_t d = 1000000 + 700000 * (intptr_t)arg;
    int64_t best = INT64_MAX;
    for (int i = 0; i < 20; i++) {
        const int64_t start = now(CLOCK_MONOTONIC);
        nap(0, d);
        const int64_t late = now(CLOCK_MONOTONIC) - start - d;
        if (late < 0) fail("a thread woke up early", late, d);
        if (late < best) best = late;
    }
    if (best > s_late) fail("a thread woke up late", best, s_late);
    return s_unused;
}

static void crowd(void) {
    pthread_t t[8];
    for (intptr_t i = 0; i < 8; i++) if (pthread_create(&t[i], NULL, sleeper, (void*)i)) fail("pthread_create", i, errno);
    for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
}

static void interrupted(int sig) { (void)sig; }

static void signals(void) {
    struct sigaction sa = { .sa_handler = interrupted };
    sigaction(SIGUSR1, &sa, NULL);
    const pid_t parent = getpid(), child = fork();
    if (child == 0) {
        usleep(20000);
        kill(parent, SIGUSR1);
        _exit(0);
    }
    struct timespec t = { 5, 0 }, left = { 0, 0 };
    const int rc = nanosleep(&t, &left);
    if (rc != -1 || errno != EINTR || ns(left) < 4000000000LL || ns(left) > 4999000000LL) fail("sleep ended by a signal", rc, ns(left));
    waitpid(child, NULL, 0);
}

/* ---- nobody can change the page for the others */

static int ends_with_signal(void (*f)(volatile uint32_t*), volatile uint32_t* page) {
    int st = 0;
    const pid_t p = fork();
    if (p == 0) { f(page); _exit(0); }
    waitpid(p, &st, 0);
    return WIFSIGNALED(st) ? WTERMSIG(st) : 0;
}

static void write_it(volatile uint32_t* page) { page[10] = 77; }

static void make_writable(volatile uint32_t* page) {
    if (mprotect((void*)page, 4096, PROT_READ | PROT_WRITE) != 0) return;
    for (int i = 4; i < 12; i++) page[i] = 77;
}

static void tampering(void) {
    volatile uint32_t* page = (volatile uint32_t*)(getauxval(AT_SYSINFO_EHDR) - 4096);
    const int64_t before = now(CLOCK_REALTIME);
    if (ends_with_signal(write_it, page) != SIGSEGV) fail("a program could write to the clock", 0, 0);
    ends_with_signal(make_writable, page);
    const int64_t d = now(CLOCK_REALTIME) - before;
    if (d < 0 || d > 5000000000LL) fail("a program changed the clock of the others", before, d);
    for (int i = 0; i < 300; i++) { /* the pages are shared: many processes come and go */
        const pid_t p = fork();
        if (p == 0) _exit(now(CLOCK_MONOTONIC) > 0 ? 0 : 1);
        int st;
        waitpid(p, &st, 0);
        if (st != 0) fail("clock in a new process", i, st);
    }
}

int main(int argc, char** argv) {
    const unsigned long library = getauxval(AT_SYSINFO_EHDR);
    if (argc > 1 && strcmp(argv[1], "where") == 0) {
        printf("library at %lx\n", library);
        return 0;
    }
    if (!library || memcmp((void*)library, ELFMAG, SELFMAG) != 0) fail("no library from the kernel", (long long)library, 0);
    if (argc > 1 && strcmp(argv[1], "coarse") == 0) s_late = 25000000;
    clocks();
    rate();
    sleeps();
    crowd();
    signals();
    tampering();
    printf("CLOCK PASSED\n");
    return 0;
}
