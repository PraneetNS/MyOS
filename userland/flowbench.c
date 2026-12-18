#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <flow.h>

#define ITERATIONS 20000
#define REPEATS 5
#define CHECK(expr) do { if (!(expr)) { perror(#expr); exit(1); } } while (0)

static uint64_t ticks(void) {
    uint32_t low, high;
    asm volatile ("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) :: "memory");
    return ((uint64_t)high << 32) | low;
}

static void measure(const char* mode, const char* operation, int run,
                    uint64_t begin, uint64_t end) {
    printf("FLOW_BENCH %s %s run=%d iterations=%d cycles=%lu\n",
           mode, operation, run, ITERATIONS, (unsigned long)(end - begin));
    fflush(stdout);
}

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "clean";
    if (!strcmp(mode, "tainted")) CHECK(flow_add(FLOW_PII) == 0);
    else CHECK(!strcmp(mode, "clean"));

    int pipefd[2], sockets[2];
    CHECK(pipe(pipefd) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    int fd = open("/dev/shm/flowbench", O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(fd >= 0);
    char out = 'x', in;
    for (int run = 1; run <= REPEATS; ++run) {
        uint64_t begin = ticks();
        for (int i = 0; i < ITERATIONS; ++i) CHECK(getpid() > 0);
        measure(mode, "getpid", run, begin, ticks());

        begin = ticks();
        for (int i = 0; i < ITERATIONS; ++i) {
            CHECK(write(pipefd[1], &out, 1) == 1);
            CHECK(read(pipefd[0], &in, 1) == 1 && in == out);
        }
        measure(mode, "pipe_roundtrip", run, begin, ticks());

        begin = ticks();
        for (int i = 0; i < ITERATIONS; ++i) {
            CHECK(write(sockets[0], &out, 1) == 1);
            CHECK(read(sockets[1], &in, 1) == 1 && in == out);
        }
        measure(mode, "unix_roundtrip", run, begin, ticks());

        begin = ticks();
        for (int i = 0; i < ITERATIONS; ++i) {
            CHECK(lseek(fd, 0, SEEK_SET) == 0);
            CHECK(write(fd, &out, 1) == 1);
            CHECK(lseek(fd, 0, SEEK_SET) == 0);
            CHECK(read(fd, &in, 1) == 1 && in == out);
        }
        measure(mode, "tmpfs_roundtrip", run, begin, ticks());
    }
    close(fd);
    close(pipefd[0]); close(pipefd[1]);
    close(sockets[0]); close(sockets[1]);
    CHECK(unlink("/dev/shm/flowbench") == 0);
    printf("FLOW_BENCH_DONE %s\n", mode);
    return 0;
}
