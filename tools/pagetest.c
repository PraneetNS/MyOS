/* Contents of files through read, write and shared mappings, for hwtest_myfs_vm.py: pagetest <part> <folder> */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define P 4096
static char s_path[256];
static uint8_t s_buf[65536], s_got[65536];

static void fail(const char* what, long a) {
    printf("PAGES FAILED: %s (%ld, errno %d)\n", what, a, errno);
    fflush(stdout);
    _exit(1);
}
#define OK(x) do { if (!(x)) fail(#x, __LINE__); } while (0)

static int file(const char* dir, const char* name, int flags) {
    snprintf(s_path, sizeof(s_path), "%s/%s", dir, name);
    int fd = open(s_path, flags, 0644);
    if (fd < 0) fail(s_path, flags);
    return fd;
}

static void map_part(const char* dir) {
    int fd = file(dir, "map", O_RDWR | O_CREAT | O_TRUNC);
    memset(s_buf, 'a', sizeof(s_buf));
    OK(write(fd, s_buf, 3 * P + 100) == 3 * P + 100);
    volatile uint8_t* m = mmap(0, 4 * P, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    OK(m != MAP_FAILED);
    OK(m[0] == 'a' && m[3 * P + 99] == 'a' && m[3 * P + 100] == 0);
    /* written in the mapping, read with read */
    m[5] = 'b';
    m[P + 7] = 'c';
    OK(pread(fd, s_got, 2 * P, 0) == 2 * P && s_got[5] == 'b' && s_got[P + 7] == 'c' && s_got[6] == 'a');
    /* and the other way round */
    OK(pwrite(fd, "xyz", 3, 2 * P - 1) == 3);
    OK(m[2 * P - 1] == 'x' && m[2 * P] == 'y' && m[2 * P + 1] == 'z');
    /* After a commit the page is clean: the next write must be noticed again */
    for (int i = 0; i < 5; i++) {
        OK(fsync(fd) == 0);
        m[9] = (uint8_t)('0' + i);
        OK(pread(fd, s_got, 16, 0) == 16 && s_got[9] == '0' + i);
    }
    OK(msync((void*)m, 4 * P, MS_SYNC) == 0);
    OK(msync((void*)(m + 1), P, MS_SYNC) == -1 && errno == EINVAL);
    /* A child sees the same pages, and the parent what the child writes, also after a commit in between */
    pid_t c = fork();
    if (c == 0) {
        if (m[5] != 'b') _exit(2);
        m[P] = 'C';
        fsync(fd);
        m[P + 1] = 'D';
        _exit(0);
    }
    int st;
    OK(waitpid(c, &st, 0) == c && st == 0);
    OK(m[P] == 'C' && m[P + 1] == 'D');
    OK(pread(fd, s_got, 2, P) == 2 && s_got[1] == 'D');
    /* Private changes stay private */
    uint8_t* q = mmap(0, P, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    OK(q != MAP_FAILED && q[5] == 'b');
    q[5] = '!';
    OK(m[5] == 'b' && pread(fd, s_got, 6, 0) == 6 && s_got[5] == 'b');
    munmap(q, P);
    /* Behind the end is zero when the file grows, whatever a program wrote there */
    m[3 * P + 200] = 'j';
    OK(ftruncate(fd, 4 * P) == 0);
    OK(pread(fd, s_got, P, 3 * P) == P && s_got[99] == 'a' && s_got[100] == 0 && s_got[200] == 0);
    /* Shorter: the pages are gone from the mapping */
    OK(ftruncate(fd, P + 10) == 0);
    OK(m[P + 9] == 'a' && m[P + 10] == 0);
    c = fork();
    if (c == 0) {
        m[2 * P] = 1;
        _exit(0);
    }
    OK(waitpid(c, &st, 0) == c && WIFSIGNALED(st) && WTERMSIG(st) == SIGBUS);
    OK(ftruncate(fd, 3 * P) == 0);
    OK(m[2 * P] == 0 && m[P + 11] == 0 && m[P + 9] == 'a');
    m[2 * P + 1] = 'e';
    munmap((void*)m, 4 * P);
    close(fd);
    /* Everything is still there when nobody has it open */
    fd = file(dir, "map", O_RDONLY);
    OK(pread(fd, s_got, 2, 2 * P) == 2 && s_got[0] == 0 && s_got[1] == 'e');
    struct stat s;
    OK(fstat(fd, &s) == 0 && s.st_size == 3 * P);
    /* Read-only stays read-only */
    OK(mmap(0, P, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EACCES);
    void* r = mmap(0, P, PROT_READ, MAP_SHARED, fd, 0);
    OK(r != MAP_FAILED && mprotect(r, P, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    munmap(r, P);
    close(fd);
    /* Writable only after mprotect */
    fd = file(dir, "map", O_RDWR);
    m = mmap(0, P, PROT_READ, MAP_SHARED, fd, 0);
    OK(m != MAP_FAILED && m[5] == 'b' && mprotect((void*)m, P, PROT_READ | PROT_WRITE) == 0);
    OK(fsync(fd) == 0);
    m[6] = 'f';
    munmap((void*)m, P);
    close(fd);
    /* A deleted file works until it is closed */
    fd = file(dir, "gone", O_RDWR | O_CREAT);
    OK(unlink(s_path) == 0 && write(fd, s_buf, sizeof(s_buf)) == (long)sizeof(s_buf));
    m = mmap(0, P, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    OK(m != MAP_FAILED && m[1] == 'a');
    m[1] = 'g';
    OK(pread(fd, s_got, 2, 0) == 2 && s_got[1] == 'g');
    munmap((void*)m, P);
    close(fd);
}

static uint8_t value(uint32_t page, uint32_t at) { return (uint8_t)((page * 2654435761U >> 13) + at * 7 + 1); }

static void check_big(int fd, uint32_t pages) {
    for (uint32_t i = 0; i < pages; i++) {
        OK(pread(fd, s_got, P, (off_t)i * P) == P);
        for (uint32_t k = 0; k < P; k++) {
            const uint8_t want = i % 5 == 0 && k == i % P ? 0xEE : value(i, k);
            if (s_got[k] != want) fail("wrong contents in page", i);
        }
    }
}

static void big(const char* dir, uint32_t mb) {
    const uint32_t pages = mb * 256;
    int fd = file(dir, "big", O_RDWR | O_CREAT | O_TRUNC);
    for (uint32_t i = 0; i < pages; i += 16) {
        for (uint32_t p = 0; p < 16; p++)
            for (uint32_t k = 0; k < P; k++) s_buf[p * P + k] = value(i + p, k);
        OK(write(fd, s_buf, sizeof(s_buf)) == (long)sizeof(s_buf));
    }
    volatile uint8_t* m = mmap(0, (size_t)pages * P, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    OK(m != MAP_FAILED);
    /* backwards, so that nothing is read ahead */
    for (uint32_t i = pages; i-- > 0;) if (i % 5 == 0) m[(size_t)i * P + i % P] = 0xEE;
    munmap((void*)m, (size_t)pages * P);
    check_big(fd, pages);
    close(fd);
}

/* ENOSPC comes from write, and what was accepted is there */
static void full(const char* dir) {
    int fd = file(dir, "fill", O_RDWR | O_CREAT | O_TRUNC);
    uint64_t sum = 0;
    long n;
    memset(s_buf, 'F', sizeof(s_buf));
    while ((n = write(fd, s_buf, sizeof(s_buf))) > 0) sum += (uint64_t)n;
    OK(n == -1 && errno == ENOSPC);
    OK(fsync(fd) == 0);
    struct stat s;
    OK(fstat(fd, &s) == 0 && (uint64_t)s.st_size == sum && sum > 100U << 20);
    for (uint64_t at = 0; at < sum; at += sizeof(s_got)) {
        n = pread(fd, s_got, sizeof(s_got), (off_t)at);
        OK(n > 0 && s_got[0] == 'F' && s_got[n - 1] == 'F');
    }
    close(fd);
    OK(unlink(s_path) == 0);
    fd = file(dir, "fill2", O_RDWR | O_CREAT | O_TRUNC);
    OK(write(fd, s_buf, sizeof(s_buf)) == (long)sizeof(s_buf));
    close(fd);
}

static void after(const char* dir) {
    int fd = file(dir, "map", O_RDONLY);
    OK(read(fd, s_got, sizeof(s_got)) == 3 * P);
    OK(s_got[5] == 'b' && s_got[6] == 'f' && s_got[9] == '4' && s_got[P] == 'C' && s_got[P + 1] == 'D' && s_got[P + 11] == 0 && s_got[2 * P + 1] == 'e');
    close(fd);
    fd = file(dir, "big", O_RDONLY);
    struct stat s;
    OK(fstat(fd, &s) == 0 && s.st_size > 0);
    check_big(fd, (uint32_t)(s.st_size / P));
    close(fd);
}

static void sync_part(const char* dir, int check) {
    int fd = file(dir, "synced", check ? O_RDONLY : O_RDWR | O_CREAT | O_TRUNC);
    if (!check) OK(ftruncate(fd, 300 * P) == 0);
    volatile uint8_t* m = mmap(0, 300 * P, check ? PROT_READ : PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    OK(m != MAP_FAILED);
    for (int round = 0; round < (check ? 1 : 3); round++) {
        for (uint32_t i = 0; i < 300; i++) {
            if (check) OK(m[i * P + 3] == (uint8_t)(i + 2));
            else m[i * P + 3] = (uint8_t)(i + (uint32_t)round);
        }
        if (!check) OK(msync((void*)m, 300 * P, MS_SYNC) == 0);
    }
    close(fd);
}

/* Every page of a large file, mapped */
static void touch(const char* dir) {
    int fd = file(dir, "big", O_RDONLY);
    struct stat s;
    OK(fstat(fd, &s) == 0);
    volatile uint8_t* m = mmap(0, (size_t)s.st_size, PROT_READ, MAP_SHARED, fd, 0);
    OK(m != MAP_FAILED);
    uint32_t sum = 0;
    for (long i = 0; i < s.st_size; i += P) sum += m[i];
    OK(sum != 0);
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const char *part = argv[1], *dir = argv[2];
    if (!strcmp(part, "map")) map_part(dir);
    else if (!strcmp(part, "big")) big(dir, (uint32_t)atoi(argv[3]));
    else if (!strcmp(part, "full")) full(dir);
    else if (!strcmp(part, "touch")) touch(dir);
    else if (!strcmp(part, "after")) after(dir);
    else sync_part(dir, !strcmp(part, "synced"));
    printf("PAGES PASSED: %s\n", part);
    return 0;
}
