/* Times of ordinary work on files, for fs_compare.py: fsbench <folder> */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BLOCK 65536
#define SIZE (128L << 20)
#define PAGES (SIZE / 4096)
static char s_buf[BLOCK], s_path[256];
static double s_start;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000 + (double)t.tv_nsec / 1e6;
}
static void begin(void) { s_start = now(); }
static void end(const char* name, int rate) {
    const double ms = now() - s_start;
    printf("FSBENCH %s %.2f\n", name, rate ? (double)(SIZE >> 20) * 1000 / ms : ms);
    fflush(stdout);
}
static void need(int ok, const char* what) {
    if (ok) return;
    printf("FSBENCH FAILED: %s\n", what);
    exit(1);
}
static int file(const char* dir, const char* name, int flags) {
    snprintf(s_path, sizeof(s_path), "%s/%s", dir, name);
    int fd = open(s_path, flags, 0644);
    need(fd >= 0, s_path);
    return fd;
}
static uint32_t s_rnd = 1;
static uint32_t rnd(void) { return s_rnd = s_rnd * 1103515245U + 12345U, s_rnd >> 8; }

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const char* dir = argv[1];
    char name[64];
    struct stat st;
    for (int i = 0; i < BLOCK; i++) s_buf[i] = (char)(i * 7 + i / 251);
    int fd = file(dir, "big", O_RDWR | O_CREAT | O_TRUNC);
    begin();
    for (long at = 0; at < SIZE; at += BLOCK) need(write(fd, s_buf, BLOCK) == BLOCK, "write");
    need(fsync(fd) == 0, "fsync");
    end("seqwrite", 1);
    /* Push it out of the memory: 512 MB of RAM, half of it in use afterwards */
    char* hog = malloc(400L << 20);
    for (long i = 0; hog && i < 400L << 20; i += 4096) hog[i] = 1;
    free(hog);
    begin();
    lseek(fd, 0, SEEK_SET);
    for (long at = 0; at < SIZE; at += BLOCK) need(read(fd, s_buf, BLOCK) == BLOCK, "read");
    end("seqread", 1);
    begin();
    lseek(fd, 0, SEEK_SET);
    for (long at = 0; at < SIZE; at += BLOCK) need(read(fd, s_buf, BLOCK) == BLOCK, "read");
    end("reread", 1);
    begin();
    for (int i = 0; i < 8000; i++) need(pwrite(fd, s_buf, 4096, (off_t)(rnd() % PAGES) * 4096) == 4096, "pwrite");
    need(fsync(fd) == 0, "fsync");
    end("randwrite", 0);
    begin();
    for (int i = 0; i < 8000; i++) need(pread(fd, s_buf, 4096, (off_t)(rnd() % PAGES) * 4096) == 4096, "pread");
    end("randread", 0);
    close(fd);
    fd = file(dir, "log", O_WRONLY | O_CREAT | O_APPEND);
    begin();
    for (int i = 0; i < 200; i++) need(write(fd, s_buf, 100) == 100 && fsync(fd) == 0, "append");
    end("fsync", 0);
    close(fd);
    snprintf(s_path, sizeof(s_path), "%s/many", dir);
    need(mkdir(s_path, 0755) == 0, "mkdir");
    begin();
    for (int i = 0; i < 2000; i++) {
        snprintf(name, sizeof(name), "many/f%d", i);
        fd = file(dir, name, O_WRONLY | O_CREAT);
        need(write(fd, s_buf, 2048) == 2048, "write");
        close(fd);
    }
    sync();
    end("create", 0);
    begin();
    for (int i = 0; i < 2000; i++) {
        snprintf(s_path, sizeof(s_path), "%s/many/f%d", dir, i);
        need(stat(s_path, &st) == 0 && st.st_size == 2048, "stat");
    }
    end("stat", 0);
    begin();
    for (int i = 0; i < 2000; i++) {
        snprintf(name, sizeof(name), "many/f%d", i);
        fd = file(dir, name, O_RDONLY);
        need(read(fd, s_buf, BLOCK) == 2048, "read");
        close(fd);
    }
    end("readall", 0);
    begin();
    for (int i = 0; i < 2000; i++) {
        snprintf(s_path, sizeof(s_path), "%s/many/f%d", dir, i);
        need(unlink(s_path) == 0, "unlink");
    }
    sync();
    end("unlink", 0);
    printf("FSBENCH DONE\n");
    return 0;
}
