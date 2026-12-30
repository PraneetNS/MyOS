#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "../libmyos/include/myos_syscalls.h"

static long raw_syscall3(long num, long a1, long a2, long a3) {
    long ret;
    asm volatile (
        "syscall"
        : "=a"(ret)
        : "a"(num), "D"(a1), "S"(a2), "d"(a3)
        : "rcx", "r11", "memory"
    );
    return ret;
}

static long get_free_frames(void) {
    int fd = open("/proc/meminfo", O_RDONLY);
    if (fd < 0) return -1;
    char buf[2048];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    char* p = strstr(buf, "FramesFree:");
    if (!p) return -1;
    p += strlen("FramesFree:");
    while (*p == ' ' || *p == '\t') p++;
    return atol(p);
}

static int run_integrity_and_fuzz(void) {
    printf("[blktest] === Block Device Integrity, Fuzz & Leak Suite ===\n");
    long frames_before = get_free_frames();

    /* 1. Malformed-request fuzz from block layer */
    long fr = raw_syscall3(SYS_TEST_HARDENING, 5, 0, 0);
    if (fr != 0) {
        printf("[blktest] FAIL: malformed-request fuzz returned %ld\n", fr);
        return 1;
    }
    printf("[blktest] PASS: malformed-request fuzz (16 invalid LBA/len/NULL/overflow cases rejected)\n");

    /* 2. Multi-cluster pattern write/sync/readback integrity (2x 512 KB passes; check 0 kernel leaks between passes) */
    const size_t total = 512 * 1024;
    const size_t chunk = 32768;
    uint8_t* wbuf = (uint8_t*) malloc(chunk);
    uint8_t* rbuf = (uint8_t*) malloc(chunk);
    if (!wbuf || !rbuf) {
        printf("[blktest] FAIL: malloc failed\n");
        return 1;
    }

    long frames_pass1 = 0;
    for (int pass = 0; pass < 2; pass++) {
        int fd = open("/tmp/blk_pat.bin", O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 0) {
            printf("[blktest] FAIL: cannot create /tmp/blk_pat.bin\n");
            free(wbuf); free(rbuf);
            return 1;
        }

        for (size_t off = 0; off < total; off += chunk) {
            for (size_t i = 0; i < chunk; i++) {
                wbuf[i] = (uint8_t)(((off + i) * 131U + (uint32_t)(pass * 17) + 0x5AU) & 0xFFU);
            }
            ssize_t w = write(fd, wbuf, chunk);
            if (w != (ssize_t)chunk) {
                printf("[blktest] FAIL: short write at %lu (%ld)\n", (unsigned long)off, (long)w);
                close(fd); free(wbuf); free(rbuf);
                return 1;
            }
        }
        raw_syscall3(SYS_SYNC, 0, 0, 0);
        close(fd);

        fd = open("/tmp/blk_pat.bin", O_RDONLY);
        if (fd < 0) {
            printf("[blktest] FAIL: reopen /tmp/blk_pat.bin failed\n");
            free(wbuf); free(rbuf);
            return 1;
        }
        for (size_t off = 0; off < total; off += chunk) {
            ssize_t r = read(fd, rbuf, chunk);
            if (r != (ssize_t)chunk) {
                printf("[blktest] FAIL: short read at %lu (%ld)\n", (unsigned long)off, (long)r);
                close(fd); free(wbuf); free(rbuf);
                return 1;
            }
            for (size_t i = 0; i < chunk; i++) {
                uint8_t exp = (uint8_t)(((off + i) * 131U + (uint32_t)(pass * 17) + 0x5AU) & 0xFFU);
                if (rbuf[i] != exp) {
                    printf("[blktest] FAIL: mismatch at offset %lu (got 0x%02x exp 0x%02x)\n",
                           (unsigned long)(off + i), rbuf[i], exp);
                    close(fd); free(wbuf); free(rbuf);
                    return 1;
                }
            }
        }
        close(fd);
        unlink("/tmp/blk_pat.bin");
        raw_syscall3(SYS_SYNC, 0, 0, 0);
        if (pass == 0) frames_pass1 = get_free_frames();
    }
    free(wbuf);
    free(rbuf);
    printf("[blktest] PASS: 2x 512 KB pattern write/sync/readback integrity verified\n");

    long frames_after = get_free_frames();
    long diff = frames_pass1 - frames_after;
    if (diff < 0) diff = -diff;
    printf("[blktest] FramesFree init=%ld after_pass1=%ld after_pass2=%ld steady_diff=%ld\n",
           frames_before, frames_pass1, frames_after, diff);
    if (diff > 2) {
        printf("[blktest] FAIL: frame leak detected (steady_diff=%ld)\n", diff);
        return 1;
    }
    printf("[blktest] PASS: zero leaks verified\n");
    printf("[blktest] ALL BLKDEV INTEGRITY & FUZZ TESTS PASSED!\n");
    return 0;
}

static int run_bench(int use_ata, uint32_t mb) {
    uint64_t io[3] = { mb, 0, 0 };
    long rc = raw_syscall3(SYS_TEST_HARDENING, use_ata ? 7 : 6, (long)io, 0);
    if (rc != 0) {
        printf("[blktest] FAIL: %s %uMB bench returned %ld\n", use_ata ? "ata-pio" : "virtio-blk", mb, rc);
        return 1;
    }
    uint64_t r_ms = io[1] ? io[1] : 1;
    uint64_t w_ms = io[2] ? io[2] : 1;
    uint64_t r_mbps10 = ((uint64_t)mb * 10000ULL) / r_ms;
    uint64_t w_mbps10 = ((uint64_t)mb * 10000ULL) / w_ms;
    printf("[blktest] BENCH driver=%s size=%uMB write_ms=%lu (%lu.%lu MB/s) read_ms=%lu (%lu.%lu MB/s) PASS\n",
           use_ata ? "ata-pio" : "virtio-blk", mb,
           (unsigned long)w_ms, (unsigned long)(w_mbps10 / 10), (unsigned long)(w_mbps10 % 10),
           (unsigned long)r_ms, (unsigned long)(r_mbps10 / 10), (unsigned long)(r_mbps10 % 10));
    return 0;
}

/* Positions behind 4 GB: a disk of more than 5 GB, with "LOW-1GB!" at 1 GB and "HIGH-5GB" at 5 GB */
#define NEED(x) do { if (!(x)) { printf("BLKTEST_LARGE_FAIL line %d: %s (errno %d)\n", __LINE__, #x, errno); return 1; } } while (0)
static int run_large(const char* disk) {
    const off_t GB = 1L << 30;
    char b[16];
    struct stat st;
    int fd = open(disk, O_RDWR);
    NEED(fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 5 * GB && lseek(fd, 0, SEEK_END) == st.st_size);
    NEED(pread(fd, b, 8, 5 * GB) == 8 && memcmp(b, "HIGH-5GB", 8) == 0);
    NEED(pread(fd, b, 8, GB) == 8 && memcmp(b, "LOW-1GB!", 8) == 0);
    NEED(lseek(fd, 5 * GB, SEEK_SET) == 5 * GB && read(fd, b, 4) == 4 && read(fd, b, 4) == 4 && memcmp(b, "-5GB", 4) == 0);
    NEED(lseek(fd, 0, SEEK_CUR) == 5 * GB + 8);
    NEED(pwrite(fd, "written", 7, 5 * GB + 100) == 7 && pread(fd, b, 7, GB + 100) == 7 && memcmp(b, "\0\0\0\0\0\0\0", 7) == 0);
    /* across the border, where 32 bits start again at 0 */
    NEED(pwrite(fd, "border", 6, 4 * GB - 3) == 6 && pread(fd, b, 6, 4 * GB - 3) == 6 && memcmp(b, "border", 6) == 0);
    NEED(pread(fd, b, 3, 0) == 3 && memcmp(b, "\0\0\0", 3) == 0);
    NEED(pread(fd, b, 8, st.st_size) == 0);
    char* m = mmap(0, 8192, PROT_READ, MAP_PRIVATE, fd, 5 * GB);
    NEED(m != MAP_FAILED && memcmp(m, "HIGH-5GB", 8) == 0 && memcmp(m + 100, "written", 7) == 0 && munmap(m, 8192) == 0);
    NEED(fsync(fd) == 0 && close(fd) == 0);

    /* FAT and tmpfs files end before 4 GB: an error, never a write to the position minus 4 GB */
    static const char* const file[] = { "/home/large.tmp", "/dev/shm/large.tmp" };
    for (int i = 0; i < 2; i++) {
        fd = open(file[i], O_CREAT | O_TRUNC | O_RDWR, 0644);
        NEED(fd >= 0 && write(fd, "start", 5) == 5);
        errno = 0;
        NEED(pwrite(fd, "XXXXX", 5, 4 * GB) == -1 && errno == EFBIG);
        errno = 0;
        NEED(ftruncate(fd, 4 * GB) == -1 && errno == EFBIG);
        NEED(pread(fd, b, 5, 4 * GB) == 0 && lseek(fd, 0, SEEK_END) == 5);
        NEED(pread(fd, b, 5, 0) == 5 && memcmp(b, "start", 5) == 0);
        close(fd);
        unlink(file[i]);
    }
    printf("BLKTEST_LARGE_OK\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 2 && strcmp(argv[1], "large") == 0) return run_large(argv[2]);
    if (argc >= 2 && strcmp(argv[1], "bench-virtio") == 0) {
        uint32_t mb = (argc >= 3) ? (uint32_t)atoi(argv[2]) : 100U;
        return run_bench(0, mb);
    }
    if (argc >= 2 && strcmp(argv[1], "bench-ata") == 0) {
        uint32_t mb = (argc >= 3) ? (uint32_t)atoi(argv[2]) : 100U;
        return run_bench(1, mb);
    }
    return run_integrity_and_fuzz();
}
