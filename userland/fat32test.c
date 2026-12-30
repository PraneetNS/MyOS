#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/syscall.h>

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

typedef struct {
    long frames_free;
    long open_files;
    long active_vnodes;
    unsigned long bc_hits;
    unsigned long bc_misses;
    unsigned long bc_evictions;
    unsigned long bc_bypass;
} meminfo_t;

static int read_meminfo(meminfo_t* out) {
    memset(out, 0, sizeof(*out));
    FILE* f = fopen("/proc/meminfo", "r");
    if (!f) return -1;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        long v = 0;
        unsigned long uv = 0;
        if (sscanf(line, "FramesFree: %ld", &v) == 1) out->frames_free = v;
        else if (sscanf(line, "OpenFiles: %ld", &v) == 1) out->open_files = v;
        else if (sscanf(line, "ActiveVnodes: %ld", &v) == 1) out->active_vnodes = v;
        else if (sscanf(line, "BcacheHits: %lu", &uv) == 1) out->bc_hits = uv;
        else if (sscanf(line, "BcacheMisses: %lu", &uv) == 1) out->bc_misses = uv;
        else if (sscanf(line, "BcacheEvictions: %lu", &uv) == 1) out->bc_evictions = uv;
        else if (sscanf(line, "BcacheBypass: %lu", &uv) == 1) out->bc_bypass = uv;
    }
    fclose(f);
    return 0;
}

static inline uint64_t pattern_word(uint32_t chunk, uint32_t word_idx) {
    return (((uint64_t)chunk + 1ULL) << 32) ^ ((uint64_t)word_idx * 0x9E3779B97F4A7C15ULL) ^ 0xA55A123456789ABCULL;
}

static uint64_t hash_mix(uint64_t h, uint64_t v) {
    h ^= v;
    h = (h << 13) | (h >> 51);
    h *= 0x100000001B3ULL;
    return h;
}

static int test_bigfile(int mb) {
    const char* path = "/tmp/big15g.bin";
    const size_t chunk_sz = 1024U * 1024U;
    const uint32_t words_per_chunk = (uint32_t)(chunk_sz / sizeof(uint64_t));
    uint64_t* buf = (uint64_t*)malloc(chunk_sz);
    if (!buf) {
        fprintf(stderr, "FAIL: malloc 1MB failed\n");
        return 1;
    }

    unlink(path);
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "FAIL: open %s failed: %s\n", path, strerror(errno));
        free(buf);
        return 1;
    }

    uint64_t write_hash = 0xCBF29CE484222325ULL;
    uint64_t t0 = now_ms();
    for (int c = 0; c < mb; c++) {
        for (uint32_t w = 0; w < words_per_chunk; w++) {
            buf[w] = pattern_word((uint32_t)c, w);
        }
        write_hash = hash_mix(write_hash, buf[0]);
        write_hash = hash_mix(write_hash, buf[words_per_chunk / 2]);
        write_hash = hash_mix(write_hash, buf[words_per_chunk - 1]);

        size_t off = 0;
        const uint8_t* p = (const uint8_t*)buf;
        while (off < chunk_sz) {
            ssize_t n = write(fd, p + off, chunk_sz - off);
            if (n <= 0) {
                fprintf(stderr, "FAIL: write chunk %d off=%zu failed: %s\n", c, off, strerror(errno));
                close(fd);
                free(buf);
                return 1;
            }
            off += (size_t)n;
        }
    }
    fsync(fd);
    uint64_t write_ms = now_ms() - t0;
    if (write_ms == 0) write_ms = 1;

    off_t expected_sz = (off_t)mb * (off_t)chunk_sz;
    off_t actual_sz = lseek(fd, 0, SEEK_END);
    if (actual_sz != expected_sz) {
        fprintf(stderr, "FAIL: lseek SEEK_END got %lld expected %lld\n",
                (long long)actual_sz, (long long)expected_sz);
        close(fd);
        free(buf);
        return 1;
    }

    /* Verify random 64-bit seek beyond 1 GiB when mb >= 1025 */
    if (mb >= 1025) {
        uint32_t probe_chunk = 1024;
        uint32_t probe_word = 4096;
        off_t probe_off = (off_t)probe_chunk * (off_t)chunk_sz + (off_t)probe_word * 8LL;
        if (lseek(fd, probe_off, SEEK_SET) != probe_off) {
            fprintf(stderr, "FAIL: 64-bit lseek to %lld failed\n", (long long)probe_off);
            close(fd);
            free(buf);
            return 1;
        }
        uint64_t got = 0;
        if (read(fd, &got, sizeof(got)) != (ssize_t)sizeof(got)) {
            fprintf(stderr, "FAIL: read at 64-bit offset failed\n");
            close(fd);
            free(buf);
            return 1;
        }
        uint64_t exp = pattern_word(probe_chunk, probe_word);
        if (got != exp) {
            fprintf(stderr, "FAIL: 64-bit seek mismatch got=%llx exp=%llx\n",
                    (unsigned long long)got, (unsigned long long)exp);
            close(fd);
            free(buf);
            return 1;
        }
    }
    close(fd);

    meminfo_t mi_before, mi_after;
    read_meminfo(&mi_before);

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "FAIL: reopen %s failed: %s\n", path, strerror(errno));
        free(buf);
        return 1;
    }
    uint64_t read_hash = 0xCBF29CE484222325ULL;
    uint64_t r0 = now_ms();
    for (int c = 0; c < mb; c++) {
        size_t off = 0;
        uint8_t* p = (uint8_t*)buf;
        while (off < chunk_sz) {
            ssize_t n = read(fd, p + off, chunk_sz - off);
            if (n <= 0) {
                fprintf(stderr, "FAIL: read chunk %d off=%zu failed: %s\n", c, off, strerror(errno));
                close(fd);
                free(buf);
                return 1;
            }
            off += (size_t)n;
        }
        for (uint32_t w = 0; w < words_per_chunk; w++) {
            uint64_t exp = pattern_word((uint32_t)c, w);
            if (buf[w] != exp) {
                fprintf(stderr, "FAIL: data mismatch chunk=%d word=%u got=%llx exp=%llx\n",
                        c, w, (unsigned long long)buf[w], (unsigned long long)exp);
                close(fd);
                free(buf);
                return 1;
            }
        }
        read_hash = hash_mix(read_hash, buf[0]);
        read_hash = hash_mix(read_hash, buf[words_per_chunk / 2]);
        read_hash = hash_mix(read_hash, buf[words_per_chunk - 1]);
    }
    uint64_t read_ms = now_ms() - r0;
    if (read_ms == 0) read_ms = 1;
    close(fd);
    free(buf);

    read_meminfo(&mi_after);

    if (read_hash != write_hash) {
        fprintf(stderr, "FAIL: hash mismatch write=%llx read=%llx\n",
                (unsigned long long)write_hash, (unsigned long long)read_hash);
        return 1;
    }

    double write_mbps = ((double)mb * 1000.0) / (double)write_ms;
    double read_mbps = ((double)mb * 1000.0) / (double)read_ms;
    unsigned long evict_delta = mi_after.bc_evictions - mi_before.bc_evictions;
    unsigned long bypass_delta = mi_after.bc_bypass - mi_before.bc_bypass;

    printf("FAT32_BIGFILE_OK mb=%d bytes=%lld hash=%016llx write_ms=%llu write_mbps=%.1f read_ms=%llu read_mbps=%.1f evict_delta=%lu bypass_delta=%lu\n",
           mb, (long long)expected_sz, (unsigned long long)read_hash,
           (unsigned long long)write_ms, write_mbps,
           (unsigned long long)read_ms, read_mbps,
           evict_delta, bypass_delta);
    return 0;
}

static int test_seq1g(void) {
    const char* path = "/tmp/big15g.bin";
    const int mb = 1024;
    const size_t chunk_sz = 1024U * 1024U;
    uint8_t* buf = (uint8_t*)malloc(chunk_sz);
    if (!buf) return 1;

    meminfo_t mi_before, mi_after;
    read_meminfo(&mi_before);

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "FAIL: seq1g open %s failed: %s\n", path, strerror(errno));
        free(buf);
        return 1;
    }

    uint64_t t0 = now_ms();
    uint64_t checksum = 0;
    for (int c = 0; c < mb; c++) {
        size_t off = 0;
        while (off < chunk_sz) {
            ssize_t n = read(fd, buf + off, chunk_sz - off);
            if (n <= 0) {
                fprintf(stderr, "FAIL: seq1g read chunk %d failed\n", c);
                close(fd);
                free(buf);
                return 1;
            }
            off += (size_t)n;
        }
        checksum ^= ((uint64_t*)buf)[0];
    }
    uint64_t ms = now_ms() - t0;
    if (ms == 0) ms = 1;
    close(fd);
    free(buf);

    read_meminfo(&mi_after);
    double mbps = ((double)mb * 1000.0) / (double)ms;
    unsigned long evict_delta = mi_after.bc_evictions - mi_before.bc_evictions;
    unsigned long bypass_delta = mi_after.bc_bypass - mi_before.bc_bypass;

    printf("FAT32_SEQ1G_OK mb=%d ms=%llu mbps=%.1f checksum=%016llx evict_delta=%lu bypass_delta=%lu\n",
           mb, (unsigned long long)ms, mbps, (unsigned long long)checksum, evict_delta, bypass_delta);
    return 0;
}

static int count_dir_entries(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return -1;
    int cnt = 0;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        cnt++;
    }
    closedir(d);
    return cnt;
}

static int test_dir5000(void) {
    const char* dir = "/tmp/dir5k";
    mkdir(dir, 0755);

    uint64_t t0 = now_ms();
    char path[64];
    char payload[32];
    for (int i = 0; i < 5000; i++) {
        snprintf(path, sizeof(path), "%s/f_%04d.txt", dir, i);
        int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (fd < 0) {
            fprintf(stderr, "FAIL: create %s failed: %s\n", path, strerror(errno));
            return 1;
        }
        int len = snprintf(payload, sizeof(payload), "idx=%04d\n", i);
        if (write(fd, payload, (size_t)len) != len) {
            fprintf(stderr, "FAIL: write %s failed\n", path);
            close(fd);
            return 1;
        }
        close(fd);
    }

    int cnt = count_dir_entries(dir);
    if (cnt != 5000) {
        fprintf(stderr, "FAIL: dir5k initial count=%d expected=5000\n", cnt);
        return 1;
    }

    /* Spot-check files across the 5000 entries */
    int checks[4] = {0, 1234, 2500, 4999};
    for (int k = 0; k < 4; k++) {
        int idx = checks[k];
        snprintf(path, sizeof(path), "%s/f_%04d.txt", dir, idx);
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "FAIL: spot-check open %s failed\n", path);
            return 1;
        }
        char buf[32] = {0};
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        snprintf(payload, sizeof(payload), "idx=%04d\n", idx);
        if (n != (ssize_t)strlen(payload) || strcmp(buf, payload) != 0) {
            fprintf(stderr, "FAIL: spot-check %s got '%s' exp '%s'\n", path, buf, payload);
            return 1;
        }
    }

    /* Delete 100 entries and recreate them to exercise free-slot reuse in large dirs */
    for (int i = 100; i < 200; i++) {
        snprintf(path, sizeof(path), "%s/f_%04d.txt", dir, i);
        if (unlink(path) != 0) {
            fprintf(stderr, "FAIL: unlink %s failed\n", path);
            return 1;
        }
    }
    cnt = count_dir_entries(dir);
    if (cnt != 4900) {
        fprintf(stderr, "FAIL: dir5k after unlink count=%d expected=4900\n", cnt);
        return 1;
    }
    for (int i = 100; i < 200; i++) {
        snprintf(path, sizeof(path), "%s/f_%04d.txt", dir, i);
        int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        if (fd < 0) {
            fprintf(stderr, "FAIL: recreate %s failed\n", path);
            return 1;
        }
        int len = snprintf(payload, sizeof(payload), "idx=%04d\n", i);
        write(fd, payload, (size_t)len);
        close(fd);
    }
    cnt = count_dir_entries(dir);
    if (cnt != 5000) {
        fprintf(stderr, "FAIL: dir5k after recreate count=%d expected=5000\n", cnt);
        return 1;
    }

    uint64_t ms = now_ms() - t0;
    printf("FAT32_DIR5000_OK count=%d ms=%llu\n", cnt, (unsigned long long)ms);
    return 0;
}

/* Small writes into new and old sectors, a deleted file that is open twice, links in a listing */
static int test_edges(void) {
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL: edges line %d: %s (errno %d)\n", __LINE__, #x, errno); return 1; } } while (0)
    static char a[8192], b[8192], want[8192];
    const char* dir = "/home/edges";
    CHECK(mkdir(dir, 0755) == 0 && chdir(dir) == 0);

    /* Leave recognizable data on the disk where new files will go */
    memset(a, 'S', sizeof(a));
    int fd = open("old", O_CREAT | O_RDWR | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, a, sizeof(a)) == (ssize_t)sizeof(a));
    close(fd);
    sync();
    CHECK(unlink("old") == 0);

    fd = open("new", O_CREAT | O_RDWR | O_TRUNC, 0644);
    CHECK(fd >= 0);
    static const struct { int at, len; char c; } w[] = {
        {0, 5, 'a'}, {3, 4, 'b'}, {7, 600, 'c'}, {607, 1, 'd'}, {1023, 2, 'e'}, {100, 900, 'f'}, {5000, 3, 'g'}, {4096, 10, 'h'}
    };
    int size = 0;
    for (unsigned i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
        memset(a, w[i].c, (size_t)w[i].len);
        memset(want + w[i].at, w[i].c, (size_t)w[i].len);
        CHECK(pwrite(fd, a, (size_t)w[i].len, w[i].at) == w[i].len);
        if (w[i].at + w[i].len > size) size = w[i].at + w[i].len;
        CHECK(pread(fd, b, sizeof(b), 0) == size);
        CHECK(memcmp(b, want, (size_t)size) == 0);
    }
    close(fd);

    int f1 = open("new", O_RDWR | O_TRUNC), f2;
    CHECK(f1 >= 0 && write(f1, "12345", 5) == 5);
    CHECK((f2 = open("new", O_RDWR)) >= 0 && unlink("new") == 0);
    memset(a, 'A', 1000);
    CHECK(pwrite(f1, a, 1000, 0) == 1000 && pwrite(f2, "B", 1, 600) == 1);
    CHECK(pread(f1, b, 1000, 0) == 1000 && b[599] == 'A' && b[600] == 'B' && b[601] == 'A' && b[999] == 'A');
    /* Its size is shared too, and a gap in it reads as zeros */
    CHECK(pwrite(f2, "C", 1, 3000) == 1 && pread(f1, b, sizeof(b), 0) == 3001);
    CHECK(b[999] == 'A' && b[3000] == 'C');
    for (int i = 1000; i < 3000; i++) CHECK(b[i] == 0);
    CHECK(ftruncate(f1, 0) == 0 && pread(f2, b, sizeof(b), 0) == 0);
    close(f1);
    close(f2);

    /* Lengths have 64 bits: a negative one is not a large one. A file that grows a lot is zeros. */
    CHECK((fd = open("long", O_CREAT | O_RDWR, 0644)) >= 0 && write(fd, "start", 5) == 5);
    errno = 0;
    CHECK(syscall(SYS_truncate, "long", 0xf25aaa347cc8b9f3L) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(syscall(SYS_ftruncate, fd, 0xf25aaa347cc8b9f3L) == -1 && errno == EINVAL);
    CHECK(ftruncate(fd, 40000001) == 0 && pwrite(fd, "end", 3, 70000000) == 3);
    memset(want, 0, sizeof(want));
    for (long at = 5; at + (long)sizeof(b) < 70000000; at += 999983)
        CHECK(pread(fd, b, sizeof(b), at) == (ssize_t)sizeof(b) && memcmp(b, want, sizeof(b)) == 0);
    CHECK(pread(fd, b, sizeof(b), 0) > 5 && memcmp(b, "start", 6) == 0);
    CHECK(pread(fd, b, sizeof(b), 69999999) == 4 && memcmp(b, "\0end", 4) == 0);
    close(fd);
    CHECK(unlink("long") == 0);

    CHECK((fd = open("plain", O_CREAT | O_WRONLY, 0644)) >= 0 && write(fd, "MYOSLINK\nnot a link", 19) == 19);
    close(fd);
    CHECK(symlink("plain", "link") == 0 && symlink("/nowhere", "dangling") == 0 && mkdir("sub", 0755) == 0);
    DIR* d = opendir(".");
    CHECK(d);
    int seen = 0;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        int type = !strcmp(de->d_name, "plain") ? DT_REG : !strcmp(de->d_name, "sub") ? DT_DIR :
                   !strcmp(de->d_name, "link") || !strcmp(de->d_name, "dangling") ? DT_LNK : -1;
        if (type < 0) continue;
        CHECK(de->d_type == type);
        seen++;
    }
    closedir(d);
    CHECK(seen == 4);
    CHECK(unlink("plain") == 0 && unlink("link") == 0 && unlink("dangling") == 0 && rmdir("sub") == 0);
    CHECK(chdir("/") == 0 && rmdir(dir) == 0);
    printf("FAT32_EDGES_OK\n");
    return 0;
}

static int test_leaks(void) {
    meminfo_t before, after;
    /* Warm up once */
    int fd = open("/tmp/leak_warm.tmp", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd >= 0) { write(fd, "warm", 4); close(fd); unlink("/tmp/leak_warm.tmp"); }

    read_meminfo(&before);

    char path[64];
    char data[4096];
    memset(data, 'L', sizeof(data));
    for (int i = 0; i < 200; i++) {
        snprintf(path, sizeof(path), "/tmp/leak_%d.tmp", i);
        fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
        if (fd < 0) { fprintf(stderr, "FAIL: leak open %s\n", path); return 1; }
        write(fd, data, sizeof(data));
        lseek(fd, 0, SEEK_SET);
        char rbuf[64];
        read(fd, rbuf, sizeof(rbuf));
        close(fd);
        unlink(path);
    }
    for (int i = 0; i < 10; i++) {
        snprintf(path, sizeof(path), "/tmp/leakdir_%d", i);
        if (mkdir(path, 0755) != 0) { fprintf(stderr, "FAIL: leak mkdir\n"); return 1; }
        if (rmdir(path) != 0) { fprintf(stderr, "FAIL: leak rmdir\n"); return 1; }
    }

    read_meminfo(&after);
    long df_frames = before.frames_free - after.frames_free;
    long df_vnodes = after.active_vnodes - before.active_vnodes;
    long df_open   = after.open_files - before.open_files;

    if (df_open != 0 || df_vnodes != 0 || df_frames > 4) {
        fprintf(stderr, "FAIL: leak detected frames_delta=%ld vnodes_delta=%ld open_delta=%ld\n",
                df_frames, df_vnodes, df_open);
        return 1;
    }
    printf("FAT32_LEAKS_OK frames_delta=%ld vnodes_delta=%ld open_delta=%ld\n",
           df_frames, df_vnodes, df_open);
    return 0;
}

int main(int argc, char** argv) {
    const char* mode = (argc > 1) ? argv[1] : "all";
    if (strcmp(mode, "bigfile") == 0) {
        int mb = (argc > 2) ? atoi(argv[2]) : 1536;
        return test_bigfile(mb);
    } else if (strcmp(mode, "seq1g") == 0) {
        return test_seq1g();
    } else if (strcmp(mode, "edges") == 0) {
        return test_edges();
    } else if (strcmp(mode, "dir5000") == 0) {
        return test_dir5000();
    } else if (strcmp(mode, "leaks") == 0) {
        return test_leaks();
    } else if (strcmp(mode, "all") == 0) {
        if (test_leaks() != 0) return 1;
        if (test_dir5000() != 0) return 1;
        if (test_bigfile(1536) != 0) return 1;
        if (test_seq1g() != 0) return 1;
        printf("FAT32_ALL_OK\n");
        return 0;
    }
    fprintf(stderr, "Usage: fat32test [all|bigfile [mb]|seq1g|dir5000|edges|leaks]\n");
    return 1;
}
