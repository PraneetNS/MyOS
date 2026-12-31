/* Reads /proc of processes that end at that moment. An old kernel crashed the reader (or itself). */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long s_reads;

static void slurp(const char* path) {
    char buf[1024];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    while (read(fd, buf, sizeof(buf)) > 0) s_reads++;
    close(fd);
}

int main(int argc, char** argv) {
    const int seconds = argc > 1 ? atoi(argv[1]) : 5;
    const time_t end = time(NULL) + seconds;
    /* Two of them make processes that live for a moment, the others look */
    pid_t makers[2], readers[2];
    for (int k = 0; k < 2; k++) {
        if ((makers[k] = fork()) != 0) continue;
        while (time(NULL) < end) {
            pid_t p = fork();
            if (p == 0) {
                for (volatile int i = 0; i < 20000 * (k + 1); i++) { }
                _exit(0);
            }
            if (p > 0) waitpid(p, NULL, 0);
        }
        _exit(0);
    }
    for (int k = 0; k < 2; k++) {
        if ((readers[k] = fork()) != 0) continue;
        while (time(NULL) < end) {
            DIR* d = opendir("/proc");
            struct dirent* e;
            while (d && (e = readdir(d)) != NULL) {
                if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
                char path[64];
                static const char* const files[] = { "status", "maps", "cmdline" };
                for (int i = 0; i < 3; i++) {
                    snprintf(path, sizeof(path), "/proc/%.12s/%s", e->d_name, files[i]);
                    slurp(path);
                }
/* The files in fd are not opened: they are the console, and reading that waits for a key */
                snprintf(path, sizeof(path), "/proc/%.12s/fd", e->d_name);
                DIR* fds = opendir(path);
                while (fds && readdir(fds)) s_reads++;
                if (fds) closedir(fds);
            }
            if (d) closedir(d);
        }
        _exit(s_reads > 100 ? 0 : 3);
    }
    int bad = 0, st;
    for (int k = 0; k < 2; k++) {
        if (waitpid(makers[k], &st, 0) < 0 || st != 0) bad++;
        if (waitpid(readers[k], &st, 0) < 0 || st != 0) {
            printf("reader %d ended with status 0x%x\n", k, st);
            bad++;
        }
    }
    printf(bad ? "PROCTEST FAILED\n" : "PROCTEST PASSED\n");
    return bad != 0;
}
