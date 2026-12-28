/*
 * Run a list of file operations and print the result of each. For hwtest_ext.py.
 *
 * In MyOS (tools/myos-gcc) it uses system calls:  ext_ops <script> <output> [prefix for paths]
 * With -DEXT_HOST the driver itself is compiled in, see ext_host.h:
 *   ext_ops <image> <script> <output> [ro] [seed for crash states] [directory for crash states]
 *
 * One operation per line, paths without spaces. Data is a pattern of seed and offset.
 * Each answer is "<line> <result>": 0 or more, or -errno.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MAX_IO (256 * 1024)
#define HOLDS 8

typedef struct { uint32_t mode, links, size; } info_t;
typedef void (*list_fn)(const char* name, void* arg);

#ifdef EXT_HOST
#include "ext_host.h"
#else
#include <stdlib.h>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>

static int held[HOLDS];
static const char* prefix = "";

static const char* full(const char* path) {
    static char b[4][1200];
    static int n;
    n = (n + 1) % 4;
    snprintf(b[n], sizeof(b[n]), "%s%s", prefix, path);
    return b[n];
}
#define P(path) full(path)

/* System calls by number: libmyos lacks some, and its errno has other values than the kernel's */
static int sys(long nr, const void* a, long b, long c) {
    long rc;
    __asm__ volatile ("syscall" : "=a"(rc) : "a"(nr), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return (int)rc;
}
#define FD(f) ((const void*)(long)(f))
enum { RD = 0, WR = 1, RW = 2, CREATE_NEW = 0x40 | 0x80, APPEND = 0x400 }; /* open flags of the kernel */

static int b_open(const char* path, int flags, int mode) { return sys(2, P(path), flags, mode); }
static int io(int f, int at_offset, uint32_t off, uint8_t* p, uint32_t n, int write_it) {
    if (f < 0) return f;
    if (at_offset && lseek(f, off, SEEK_SET) < 0) return -EINVAL;
    return sys(write_it, FD(f), (long)p, n);
}
static int b_create(const char* path, int mode) { int f = b_open(path, WR | CREATE_NEW, mode); return f < 0 ? f : close(f); }
static int b_pwrite(const char* path, uint32_t off, uint8_t* p, uint32_t n) {
    int f = b_open(path, WR, 0), rc = io(f, 1, off, p, n, 1);
    if (f >= 0) close(f);
    return rc;
}
static int b_append(const char* path, uint8_t* p, uint32_t n) {
    int f = b_open(path, WR | APPEND, 0), rc = io(f, 0, 0, p, n, 1);
    if (f >= 0) close(f);
    return rc;
}
static int b_pread(const char* path, uint32_t off, uint8_t* p, uint32_t n) {
    static int f = -1;
    static char last[1200];
    if (off == 0 || strcmp(last, path) != 0) {
        if (f >= 0) close(f);
        f = b_open(path, RD, 0);
        if (f < 0) return f;
        snprintf(last, sizeof(last), "%s", path);
    }
    int rc = io(f, 1, off, p, n, 0);
    if (rc < (int)n) { close(f); f = -1; last[0] = 0; }
    return rc;
}
static int b_trunc(const char* path, uint32_t n) { return sys(76, P(path), n, 0); }
static int b_mkdir(const char* path, int mode) { return sys(83, P(path), mode, 0); }
static int b_rmdir(const char* path) { return sys(84, P(path), 0, 0); }
static int b_unlink(const char* path) { return sys(87, P(path), 0, 0); }
static int b_rename(const char* a, const char* b) { return sys(82, P(a), (long)P(b), 0); }
static int b_link(const char* a, const char* b) { return sys(86, P(a), (long)P(b), 0); }
static int b_symlink(const char* t, const char* path) { return sys(88, t, (long)P(path), 0); }
static int b_chmod(const char* path, int mode) { return sys(90, P(path), mode, 0); }
static int b_stat(const char* path, info_t* i) {
    uint64_t st[18]; /* struct stat of the system call */
    int rc = sys(6, P(path), (long)st, 0); /* lstat */
    if (rc != 0) return rc;
    i->links = (uint32_t)st[2];
    i->mode = (uint32_t)st[3];
    i->size = (uint32_t)st[6];
    return 0;
}
static int b_readlink(const char* path, char* text, int max) { int n = sys(89, P(path), (long)text, max - 1); if (n >= 0) text[n] = 0; return n; }
static int b_list(const char* path, list_fn fn, void* arg) {
    DIR* d = opendir(P(path));
    if (!d) return -EIO;
    struct dirent* e;
    while ((e = readdir(d))) fn(e->d_name, arg);
    closedir(d);
    return 0;
}
static int b_hold(int slot, const char* path) { int f = b_open(path, RW, 0); if (f < 0) return f; held[slot] = f; return 0; }
static int b_hold_io(int slot, uint32_t off, uint8_t* p, uint32_t n, int write_it) { return io(held[slot], 1, off, p, n, write_it); }
static int b_drop(int slot) { return close(held[slot]); }
static int b_sync(void) { return sys(162, 0, 0, 0); }
static int b_start(int argc, char** argv, const char** script, const char** output) {
    if (argc < 3) return -1;
    *script = argv[1];
    *output = argv[2];
    if (argc > 3) prefix = argv[3];
    return 0;
}
static int b_finish(void) { return 0; }
#endif

static uint8_t buf[MAX_IO];

static void fill(uint32_t off, uint32_t n, uint32_t seed) {
    for (uint32_t i = 0; i < n; i++) {
        uint32_t o = off + i;
        buf[i] = (uint8_t)(seed + o * 7 + (o >> 8) * 13);
    }
}

static uint32_t crc_table[256];

static uint32_t crc(uint32_t c, const uint8_t* p, uint32_t n) {
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v & 1 ? v >> 1 ^ 0xEDB88320U : v >> 1;
            crc_table[i] = v;
        }
    c = ~c;
    while (n--) c = c >> 8 ^ crc_table[(c ^ *p++) & 255];
    return ~c;
}

static int budget; /* entries and pieces of data that tree may still read: damaged disks can have loops */
static FILE* out;

struct child { char* name; struct child* next; };

static void add_child(const char* name, void* arg) {
    struct child** at = arg;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || budget-- <= 0) return;
    while (*at && strcmp((*at)->name, name) < 0) at = &(*at)->next;
    struct child* c = malloc(sizeof(*c));
    c->name = strdup(name);
    c->next = *at;
    *at = c;
}

/* path, type and permissions, links, size, checksum or link target */
static void tree(const char* path, int depth) {
    struct child* list = 0;
    int rc = b_list(path, add_child, &list);
    if (rc != 0) fprintf(out, "T %s error %d\n", path, rc);
    while (list) {
        char sub[1100];
        info_t i = {0, 0, 0};
        int fits = snprintf(sub, sizeof(sub), "%s/%s", strcmp(path, "/") ? path : "", list->name) < 1000;
        rc = fits ? b_stat(sub, &i) : -36;
        if (rc != 0) {
            fprintf(out, "T %s error %d\n", sub, rc);
        } else if ((i.mode & 0xF000) == 0x4000) {
            fprintf(out, "T %s %o %u dir\n", sub, i.mode, i.links);
            if (depth < 12 && budget > 0) tree(sub, depth + 1);
        } else if ((i.mode & 0xF000) == 0xA000) {
            char target[600];
            rc = b_readlink(sub, target, sizeof(target));
            fprintf(out, "T %s %o %u link %s\n", sub, i.mode, i.links, rc < 0 ? "?" : target);
        } else {
            uint32_t c = 0, off = 0;
            rc = 0;
            while ((i.mode & 0xF000) == 0x8000 && off < i.size && budget-- > 0) {
                rc = b_pread(sub, off, buf, 65536);
                if (rc <= 0) break;
                c = crc(c, buf, rc);
                off += rc;
            }
            fprintf(out, "T %s %o %u %u %08x%s\n", sub, i.mode, i.links, i.size, c, rc < 0 ? " error" : "");
        }
        struct child* next = list->next;
        free(list->name);
        free(list);
        list = next;
    }
}

int main(int argc, char** argv) {
    const char *script, *output;
    static char line[4096];
    if (b_start(argc, argv, &script, &output) != 0) return 2;
    FILE* in = fopen(script, "r");
    out = fopen(output, "w");
    if (!in || !out) return 2;
    for (int nr = 1; fgets(line, sizeof(line), in); nr++) {
        char* a[6] = {0};
        int n = 0, rc = -22;
        for (char* p = strtok(line, " \n"); p && n < 6; p = strtok(0, " \n")) a[n++] = p;
        if (n == 0) continue;
        for (int i = n; i < 6; i++) a[i] = "";
#define NUM(i) ((uint32_t)strtoul(a[i], 0, 0))
        const char* op = a[0];
        if (!strcmp(op, "create")) rc = b_create(a[1], NUM(2));
        else if (!strcmp(op, "write")) { fill(NUM(2), NUM(3), NUM(4)); rc = b_pwrite(a[1], NUM(2), buf, NUM(3)); }
        else if (!strcmp(op, "append")) { fill(0, NUM(2), NUM(3)); rc = b_append(a[1], buf, NUM(2)); }
        else if (!strcmp(op, "trunc")) rc = b_trunc(a[1], NUM(2));
        else if (!strcmp(op, "mkdir")) rc = b_mkdir(a[1], NUM(2));
        else if (!strcmp(op, "rmdir")) rc = b_rmdir(a[1]);
        else if (!strcmp(op, "unlink")) rc = b_unlink(a[1]);
        else if (!strcmp(op, "rename")) rc = b_rename(a[1], a[2]);
        else if (!strcmp(op, "link")) rc = b_link(a[1], a[2]);
        else if (!strcmp(op, "symlink")) rc = b_symlink(a[1], a[2]);
        else if (!strcmp(op, "chmod")) rc = b_chmod(a[1], NUM(2));
        else if (!strcmp(op, "hold")) rc = b_hold(NUM(1) % HOLDS, a[2]);
        else if (!strcmp(op, "drop")) rc = b_drop(NUM(1) % HOLDS);
        else if (!strcmp(op, "holdwrite")) { fill(NUM(2), NUM(3), NUM(4)); rc = b_hold_io(NUM(1) % HOLDS, NUM(2), buf, NUM(3), 1); }
        else if (!strcmp(op, "holdread")) {
            rc = b_hold_io(NUM(1) % HOLDS, NUM(2), buf, NUM(3), 0);
            fprintf(out, "H %08x\n", rc > 0 ? crc(0, buf, rc) : 0);
        } else if (!strcmp(op, "sync")) rc = b_sync();
        else if (!strcmp(op, "tree")) { budget = 6000; tree(a[1], 0); rc = 0; }
        else if (!strcmp(op, "fill")) { /* fill <directory> <size>: files until something fails */
            char name[64];
            int made = 0;
            fill(0, NUM(2), 1);
            for (;; made++) {
                snprintf(name, sizeof(name), "%s/f%d", a[1], made);
                rc = b_create(name, 0644);
                if (rc == 0 && NUM(2)) {
                    rc = b_pwrite(name, 0, buf, NUM(2));
                    if (rc == (int)NUM(2)) rc = 0;
                    else if (rc >= 0) rc = b_pwrite(name, rc, buf + rc, NUM(2) - rc); /* a short write, then the reason */
                }
                if (rc != 0) break;
            }
            fprintf(out, "F %d\n", made);
        }
        fprintf(out, "%d %d\n", nr, rc);
    }
    fclose(in);
    fclose(out);
    return b_finish();
}
