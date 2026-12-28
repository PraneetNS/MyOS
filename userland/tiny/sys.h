/* System calls and the few library functions tinybox needs. No C library: it costs 80 KB per program. */
#ifndef TINY_SYS_H
#define TINY_SYS_H

#include <stddef.h>
#include <stdint.h>
#include "agent.h"
#include "myos_syscalls.h"

static inline long sys(long n, long a, long b, long c, long d) {
    register long r10 __asm__("r10") = d;
    long r;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10) : "rcx", "r11", "memory");
    return r;
}
#define P(x) ((long)(x))
#define read(fd, b, n)      sys(__NR_read, fd, P(b), n, 0)
#define write(fd, b, n)     sys(__NR_write, fd, P(b), n, 0)
#define open(p, f)          sys(__NR_open, P(p), f, 0644, 0)
#define close(fd)           sys(__NR_close, fd, 0, 0, 0)
#define dup2(a, b)          sys(__NR_dup2, a, b, 0, 0)
#define pipe(fds)           sys(__NR_pipe, P(fds), 0, 0, 0)
#define fork()              sys(__NR_fork, 0, 0, 0, 0)
#define execve(p, a, e)     sys(__NR_execve, P(p), P(a), P(e), 0)
#define wait4(pid, st)      sys(__NR_wait4, pid, P(st), 0, 0)
#define getpid()            sys(__NR_getpid, 0, 0, 0, 0)
#define chdir(p)            sys(__NR_chdir, P(p), 0, 0, 0)
#define unlink(p)           sys(__NR_unlink, P(p), 0, 0, 0)
#define poll(f, n, ms)      sys(__NR_poll, P(f), n, ms, 0)

#define O_RDONLY  0
#define O_WRONLY  1
#define O_RDWR    2
#define O_CREAT   0x40
#define O_TRUNC   0x200
#define O_APPEND  0x400
#define POLLIN    1

void* memset(void* d, int c, size_t n) {
    void* r = d;
    __asm__ volatile ("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}
void* memcpy(void* d, const void* s, size_t n) {
    void* r = d;
    __asm__ volatile ("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}
int memcmp(const void* a, const void* b, size_t n) {
    const unsigned char *x = a, *y = b;
    for (; n; n--, x++, y++) if (*x != *y) return *x - *y;
    return 0;
}
size_t strlen(const char* s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char* a, const char* b) {
    while (*a && *a == *b) a++, b++;
    return (unsigned char)*a - (unsigned char)*b;
}

/* Copies as much as fits, always terminated */
static void copy(char* d, const char* s, size_t max) {
    size_t i = 0;
    for (; s[i] && i + 1 < max; i++) d[i] = s[i];
    d[i] = 0;
}
static long number(const char* s) {
    long v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

/* Output through one small buffer */
static char out_buf[256];
static unsigned out_len;
static int out_fd = 1;
static void flush(void) {
    if (out_len) write(out_fd, out_buf, out_len);
    out_len = 0;
}
static void put(const char* s, size_t n) {
    while (n--) {
        if (out_len == sizeof(out_buf)) flush();
        out_buf[out_len++] = *s++;
    }
}
static void puts_(const char* s) { put(s, strlen(s)); }
static void putn(unsigned long v, int width) { /* right-aligned in width */
    char b[24];
    int i = sizeof(b);
    do b[--i] = '0' + v % 10; while (v /= 10);
    for (int n = sizeof(b) - i; n < width; n++) put(" ", 1);
    put(b + i, sizeof(b) - i);
}
static const char* error_text(long e) {
    switch (-e) {
        case 1: return "Operation not permitted";
        case 2: return "No such file or directory";
        case 5: return "Input/output error";
        case 7: return "Argument list too long";
        case 8: return "Not a program";
        case 9: return "Bad file descriptor";
        case 11: return "Out of processes";
        case 12: return "Out of memory";
        case 13: return "Permission denied";
        case 16: return "Busy";
        case 17: return "File exists";
        case 20: return "Not a directory";
        case 21: return "Is a directory";
        case 22: return "Invalid argument";
        case 28: return "No space left";
        case 30: return "Read-only file system";
        case 39: return "Directory not empty";
    }
    return "Error";
}
static int fail(const char* what, long e) {
    flush();
    out_fd = 2;
    puts_(what);
    puts_(": ");
    puts_(error_text(e));
    puts_("\n");
    flush();
    out_fd = 1;
    return 1;
}
__attribute__((noreturn)) static void quit(int code) {
    flush();
    for (;;) sys(__NR_exit_group, code, 0, 0, 0);
}
#endif
