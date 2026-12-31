/* prof - where does the processor spend its time while a command runs? See docs/performance.md */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int control(const char* text) {
    int fd = open("/proc/profile", O_WRONLY);
    int ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    if (!ok) fprintf(stderr, "prof: /proc/profile: %s\n", strerror(errno));
    if (fd >= 0) close(fd);
    return ok;
}

int main(int argc, char** argv) {
    const char* out = "/home/prof.txt";
    int hz = 2000, kb = 8192, at = 1, st = 0;
    for (; at + 1 < argc && argv[at][0] == '-'; at += 2) {
        if (strcmp(argv[at], "-o") == 0) out = argv[at + 1];
        else if (strcmp(argv[at], "-F") == 0) hz = atoi(argv[at + 1]);
        else if (strcmp(argv[at], "-k") == 0) kb = atoi(argv[at + 1]);
        else break;
    }
    if (at >= argc || argv[at][0] == '-') {
        fprintf(stderr, "Usage: prof [-F HZ] [-k KB] [-o FILE] COMMAND...\n"
                        "Takes HZ samples (2000) in each second in which the processor works, of all processes,\n"
                        "and writes them to FILE (/home/prof.txt). On the host: tools/flamegraph.py FILE\n");
        return 2;
    }
    char text[64], line[1024];
    snprintf(text, sizeof(text), "start %d %d", hz, kb);
    if (!control(text)) return 1;
    pid_t p = fork();
    if (p == 0) {
        execvp(argv[at], argv + at);
        char name[256]; /* as the shell does it */
        snprintf(name, sizeof(name), "%s.elf", argv[at]);
        execvp(name, argv + at);
        fprintf(stderr, "prof: %s: %s\n", argv[at], strerror(errno));
        _exit(127);
    }
    if (p > 0) waitpid(p, &st, 0);
    control("stop");
    FILE *in = fopen("/proc/profile", "r"), *to = fopen(out, "w");
    long total = 0, kernel = 0;
    char by[16] = "?";
    if (!in || !to || !fgets(line, sizeof(line), in)) {
        fprintf(stderr, "prof: %s: %s\n", out, strerror(errno));
        return 1;
    }
    const char* b = strstr(line, "by=");
    if (b) sscanf(b, "by=%15s", by);
    do {
        size_t n = strlen(line);
        int k = 0;
        while (n > 0 && (line[n - 1] == ' ' || line[n - 1] == '\n')) n--;
        line[n] = '\0';
        fprintf(to, "%s\n", line);
        if (sscanf(line, "%*x %*d %d", &k) == 1) {
            total++;
            kernel += k > 0;
        }
    } while (fgets(line, sizeof(line), in));
    fclose(in);
    if (fclose(to) != 0 || p < 0) return 1;
    printf("prof: %ld samples by the %s in %s, %ld%% of them in the kernel\n", total, by, out, total ? kernel * 100 / total : 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
