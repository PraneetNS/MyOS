#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <time.h>
#include <sys/wait.h>
#include <myos_syscalls.h>

static uint64_t get_ticks_now(void) {
    long ret;
    asm volatile ("syscall" : "=a"(ret) : "a"((uint64_t)SYS_TICKS) : "rcx", "r11", "memory");
    return (uint64_t)ret;
}

int main(void) {
    printf("[conbench] Starting 10,000-line console flood vs concurrent sleeper latency test...\n");
    fflush(stdout);

    int pipefd[2];
    if (pipe(pipefd) < 0) {
        printf("[conbench] pipe failed\n");
        return 1;
    }

    pid_t printer = fork();
    if (printer == 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        for (int i = 0; i < 10000; i++) {
            char line[64];
            int n = snprintf(line, sizeof(line), "[flood] line %05d ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789\n", i);
            write(1, line, n);
        }
        _exit(0);
    }

    /* Concurrent sleeper: sleep 20ms (2 ticks) repeatedly while printer runs */
    uint64_t t_start = get_ticks_now();
    uint64_t max_overshoot_ticks = 0;
    uint64_t total_overshoot_ticks = 0;
    int samples = 0;

    for (int s = 0; s < 20; s++) {
        /* Stop early if printer already exited */
        int st = 0;
        if (waitpid(printer, &st, 1 /* WNOHANG */) == printer) {
            printer = -1;
            break;
        }
        uint64_t t0 = get_ticks_now();
        struct timespec req = { 0, 20000000L }; /* 20ms = 2 ticks */
        nanosleep(&req, NULL);
        uint64_t t1 = get_ticks_now();
        uint64_t elapsed = (t1 >= t0) ? (t1 - t0) : 0;
        uint64_t overshoot = (elapsed > 2) ? (elapsed - 2) : 0;
        if (overshoot > max_overshoot_ticks) max_overshoot_ticks = overshoot;
        total_overshoot_ticks += overshoot;
        samples++;
    }

    if (printer > 0) {
        int st = 0;
        waitpid(printer, &st, 0);
    }
    uint64_t t_end = get_ticks_now();
    close(pipefd[0]);
    close(pipefd[1]);

    uint64_t total_ms = (t_end - t_start) * 10;
    uint64_t max_overshoot_ms = max_overshoot_ticks * 10;
    uint64_t mean_overshoot_ms = (samples > 0) ? ((total_overshoot_ticks * 10) / (uint64_t)samples) : 0;

    printf("\n[CONBENCH_RESULT] lines=10000 total_ms=%lu samples=%d max_sched_overshoot_ms=%lu mean_sched_overshoot_ms=%lu\n",
           (unsigned long)total_ms, samples, (unsigned long)max_overshoot_ms, (unsigned long)mean_overshoot_ms);
    return 0;
}
