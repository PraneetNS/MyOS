/* Reads /proc of processes that end at that moment. An old kernel crashed the reader (or itself). */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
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

/* A program that waits for the network must end at once when it is killed. what: 0 accept, 1 TCP data, 2 UDP data */
static int wait_forever(int what) {
    struct sockaddr_in a;
    char c;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(4100 + what);
    a.sin_addr.s_addr = htonl(0x7F000001);
    int s = socket(AF_INET, what == 2 ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (s < 0 || bind(s, (struct sockaddr*)&a, sizeof(a)) != 0) return 4;
    if (what == 2) return (int)recv(s, &c, 1, 0) + 5;
    if (listen(s, 1) != 0) return 4;
    if (what == 1) {
        int t = socket(AF_INET, SOCK_STREAM, 0);
        if (t < 0 || connect(t, (struct sockaddr*)&a, sizeof(a)) != 0) return 4;
        return (int)recv(t, &c, 1, 0) + 5;
    }
    return accept(s, NULL, NULL) + 5;
}

static int kill_waiting(void) {
    static const char* const name[] = { "accept", "TCP data", "UDP data" };
    static const int with[] = { SIGKILL, SIGTERM };
    int bad = 0;
    for (int k = 0; k < 6; k++) {
        int st = 0;
        pid_t p = fork(), got = 0;
        if (p == 0) _exit(wait_forever(k / 2));
        usleep(300000);
        kill(p, with[k % 2]);
        for (int i = 0; i < 20 && (got = waitpid(p, &st, WNOHANG)) == 0; i++) usleep(100000);
        if (got != p || !WIFSIGNALED(st) || WTERMSIG(st) != with[k % 2]) {
            printf("waiting for %s: signal %d did not end it (waitpid %d, status 0x%x)\n", name[k / 2], with[k % 2], (int)got, st);
            bad++;
        }
    }
    printf(bad ? "KILLTEST FAILED\n" : "KILLTEST PASSED\n");
    return bad != 0;
}

/* Several parents whose children only begin and end: the kernel uses their memory again and again */
static int fork_storm(void) {
    pid_t parents[8];
    for (int k = 0; k < 8; k++) {
        parents[k] = fork();
        if (parents[k] == 0) {
            for (int i = 0; i < 400; i++) {
                int st = -1;
                pid_t p = fork();
                if (p == 0) _exit(i & 63);
                if (p < 0 || waitpid(p, &st, 0) != p || st != (i & 63) << 8) _exit(1);
            }
            _exit(0);
        }
    }
    int bad = 0;
    for (int k = 0; k < 8; k++) {
        int st = -1;
        if (waitpid(parents[k], &st, 0) != parents[k] || st != 0) bad++;
    }
    printf(bad ? "FORKTEST FAILED: %d parents\n" : "FORKTEST PASSED\n", bad);
    return bad != 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "fork") == 0) return fork_storm();
    if (argc > 1 && strcmp(argv[1], "kill") == 0) return kill_waiting();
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
