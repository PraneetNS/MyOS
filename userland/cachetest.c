/*
 * cachetest - the block cache takes memory that nobody needs and gives it back.
 * A file fills the cache; then a program needs most of the memory while another one reads and writes files.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define BLOCK 65536
static uint32_t s_buf[BLOCK / 4];

static void fail(const char* what, long a, long b) {
    printf("CACHE FAILED: %s (%ld, %ld)\n", what, a, b);
    fflush(stdout);
    _exit(1);
}

static long meminfo(const char* name) {
    char text[2048];
    int fd = open("/proc/meminfo", O_RDONLY);
    int n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0) fail("/proc/meminfo", n, errno);
    text[n] = 0;
    char* p = strstr(text, name);
    return p ? strtol(p + strlen(name) + 1, NULL, 10) : -1;
}

static void fill(uint32_t seed, int block) {
    for (unsigned i = 0; i < BLOCK / 4; i++) s_buf[i] = (seed + block * 16384U + i) * 2654435761U;
}

static void put(const char* path, uint32_t seed, int blocks) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) fail("open for writing", fd, errno);
    for (int b = 0; b < blocks; b++) {
        fill(seed, b);
        /* small pieces go through the cache, large ones around it */
        const int step = b % 3 ? BLOCK : 4096;
        for (int at = 0; at < BLOCK; at += step)
            if (write(fd, (char*)s_buf + at, step) != step) fail("write", b, errno);
    }
    close(fd);
}

static void verify(const char* path, uint32_t seed, int blocks) {
    static uint32_t got[BLOCK / 4];
    int fd = open(path, O_RDONLY);
    if (fd < 0) fail("open for reading", fd, errno);
    for (int b = 0; b < blocks; b++) {
        const int step = b % 5 ? BLOCK : 4096;
        for (int at = 0; at < BLOCK; at += step)
            if (read(fd, (char*)got + at, step) != step) fail("read", b, errno);
        fill(seed, b);
        if (memcmp(got, s_buf, BLOCK) != 0) fail("wrong contents in block", b, 0);
    }
    close(fd);
}

int main(void) {
    const long total = meminfo("MemTotal:"), free_before = meminfo("MemFree:");
    const int blocks = (int)(total / 9 / 64); /* larger files are not kept as a whole */
    put("/home/cache.a", 1, blocks);
    verify("/home/cache.a", 1, blocks);
    verify("/home/cache.a", 1, blocks);
    const long cached = meminfo("Cached:"), free_full = meminfo("MemFree:");
    if (cached < total / 10) fail("the cache did not grow", cached, total);
    if (free_before - free_full > total / 32) fail("the cache counts as used memory", free_before, free_full);

    const pid_t files = fork();
    if (files == 0) {
        for (uint32_t round = 0;; round++) {
            put("/home/cache.b", 100 + round, 48);
            verify("/home/cache.b", 100 + round, 48);
        }
    }
    for (int round = 0; round < 4; round++) {
        const size_t bytes = (size_t)(meminfo("MemFree:") * 9 / 10) * 1024; /* most of it is what the cache has */
        const pid_t p = fork();
        if (p == 0) {
            uint32_t* m = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) fail("mmap", (long)(bytes >> 20), errno);
            for (size_t i = 0; i < bytes / 4; i += 1024) m[i] = (uint32_t)i ^ 0x5A5A5A5A;
            for (size_t i = 0; i < bytes / 4; i += 1024) if (m[i] != ((uint32_t)i ^ 0x5A5A5A5A)) fail("memory changed", (long)i, m[i]);
            _exit(0);
        }
        int st = 0;
        waitpid(p, &st, 0);
        if (st != 0) fail("a program did not get the memory of the cache", (long)(bytes >> 20), st);
        verify("/home/cache.a", 1, blocks);
    }
    int st = 0;
    if (waitpid(files, &st, WNOHANG) != 0) fail("the program with the files ended", st, 0);
    kill(files, SIGKILL);
    waitpid(files, &st, 0);
    verify("/home/cache.a", 1, blocks);
    unlink("/home/cache.a");
    unlink("/home/cache.b");
    printf("CACHE PASSED cached=%ld of %ld kB\n", cached, total);
    return 0;
}
