#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/syscall.h>
#include <linux/futex.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("[PASS] %s\n", msg); g_pass++; } \
    else { printf("[FAIL] %s (errno=%d)\n", msg, errno); g_fail++; } \
} while (0)

static long raw_sc3(long nr, long a1, long a2, long a3) {
    long ret;
    asm volatile ("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}

static void test_mkdir_root_and_mountpoint(void) {

    int r1 = mkdir("/", 0755);
    CHECK(r1 == -1 && errno == EEXIST, "mkdir('/') returns EEXIST");
    int r2 = mkdir("/tmp", 0755);
    CHECK(r2 == -1 && errno == EEXIST, "mkdir('/tmp') mount point returns EEXIST");

}

static void test_tmpfs_vnode_refcount_leak(void) {

    mkdir("/tmp/refleak", 0755);
    int ok = 1;
    for (int i = 0; i < 60; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/tmp/refleak/f%d", i);
        int fd = open(p, O_CREAT | O_RDWR, 0644);
        if (fd < 0) { ok = 0; break; }
        close(fd);
        if (unlink(p) != 0) { ok = 0; break; }
    }
    if (rmdir("/tmp/refleak") != 0) ok = 0;
    CHECK(ok, "tmpfs create/unlink/rmdir 60 cycles without parent vnode leak");

}

static void test_tmpfs_readdir_unlink_all(void) {

    mkdir("/tmp/rmrf_cook", 0755);
    for (int i = 0; i < 32; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/tmp/rmrf_cook/item_%02d", i);
        int fd = open(p, O_CREAT | O_WRONLY, 0644);
        if (fd >= 0) close(fd);
    }
    DIR* d = opendir("/tmp/rmrf_cook");
    int unlinked = 0;
    if (d) {
        struct dirent* de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            char p[128];
            snprintf(p, sizeof(p), "/tmp/rmrf_cook/%s", de->d_name);
            if (unlink(p) == 0) unlinked++;
        }
        closedir(d);
    }
    int r = rmdir("/tmp/rmrf_cook");
    CHECK(unlinked == 32 && r == 0, "tmpfs monotonic dirent cookies unlink all 32 entries during readdir");

}

int main(void) {
    printf("=== MyOS Bugfix Regression Suite ===\n");

    test_mkdir_root_and_mountpoint();

    test_tmpfs_vnode_refcount_leak();

    test_tmpfs_readdir_unlink_all();

    printf("=== BUGFIX REGRESS: %d passed, %d failed ===\n", g_pass, g_fail);

    if (g_fail == 0) printf("ALL BUGFIX REGRESSION TESTS PASSED!\n");

    return g_fail ? 1 : 0;
}
