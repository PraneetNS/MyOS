/* trace - record what the kernel does while a command runs. See docs/performance.md */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static const struct { const char* name; int bit; } s_kinds[] = {
    { "syscall", 0x01 }, { "sched", 0x02 }, { "fault", 0x04 }, { "irq", 0x08 }, { "lock", 0x10 }, { "block", 0x20 }, { "net", 0x40 }, { "all", 0x7F },
};

static int usage(void) {
    fprintf(stderr, "Usage: trace [-e KINDS] [-k KB] [-o FILE] COMMAND...   record events to FILE (/home/trace.txt)\n"
                    "       trace -c COMMAND...                             count system calls and their time\n"
                    "KINDS: syscall,sched,fault,irq,lock,block,net or all. KB: size of the buffer, 2048;\n"
                    "the oldest events are lost when it is full. On the host: tools/trace_view.py FILE\n");
    return 2;
}

static int control(const char* file, const char* text) {
    int fd = open(file, O_WRONLY);
    int ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    if (!ok) fprintf(stderr, "trace: %s: %s\n", file, strerror(errno));
    if (fd >= 0) close(fd);
    return ok;
}

static int run(char** argv) {
    int st = 0;
    pid_t p = fork();
    if (p == 0) {
        execvp(argv[0], argv);
        char name[256]; /* as the shell does it */
        snprintf(name, sizeof(name), "%s.elf", argv[0]);
        execvp(name, argv);
        fprintf(stderr, "trace: %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    if (p < 0 || waitpid(p, &st, 0) != p) return 1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

typedef struct { char name[24]; unsigned long count, total, longest; } call_t;
static int by_total(const void* a, const void* b) {
    const call_t *x = a, *y = b;
    return x->total < y->total ? 1 : x->total > y->total ? -1 : 0;
}

static int count_calls(char** argv) {
    static call_t c[400];
    char line[512];
    unsigned long khz = 0, sum = 0;
    int n = 0, nr;
    if (!control("/proc/syscalls", "start")) return 1;
    const int rc = run(argv);
    control("/proc/syscalls", "stop");
    FILE* f = fopen("/proc/syscalls", "r");
    if (!f || !fgets(line, sizeof(line), f) || sscanf(line, "SYSCALLS khz=%lu", &khz) != 1 || khz == 0) return 1;
    while (n < 400 && fgets(line, sizeof(line), f))
        if (sscanf(line, "%d %23s %lu %lu %lu", &nr, c[n].name, &c[n].count, &c[n].total, &c[n].longest) == 5) sum += c[n++].total;
    fclose(f);
    qsort(c, (size_t)n, sizeof(c[0]), by_total);
    printf("%-18s %10s %12s %12s %12s %6s\n", "CALL", "COUNT", "TOTAL us", "AVERAGE us", "LONGEST us", "SHARE");
    for (int i = 0; i < n; i++)
        printf("%-18s %10lu %12lu %12.2f %12lu %5lu%%\n", c[i].name, c[i].count, c[i].total * 1000 / khz,
               (double)c[i].total * 1000 / (double)khz / (double)c[i].count, c[i].longest * 1000 / khz, sum ? c[i].total * 100 / sum : 0);
    printf("Time in calls contains waiting. All processes are counted, not only the command.\n");
    return rc;
}

int main(int argc, char** argv) {
    const char* out = "/home/trace.txt";
    int mask = 0x7F, kb = 0, at = 1;
    if (argc > 2 && strcmp(argv[1], "-c") == 0) return count_calls(argv + 2);
    for (; at + 1 < argc && argv[at][0] == '-'; at += 2) {
        if (strcmp(argv[at], "-o") == 0) out = argv[at + 1];
        else if (strcmp(argv[at], "-k") == 0) kb = atoi(argv[at + 1]);
        else if (strcmp(argv[at], "-e") == 0) {
            mask = 0;
            for (char* k = strtok(argv[at + 1], ","); k; k = strtok(NULL, ",")) {
                size_t i = 0;
                while (i < 8 && strcmp(k, s_kinds[i].name) != 0) i++;
                if (i == 8) return usage();
                mask |= s_kinds[i].bit;
            }
        } else return usage();
    }
    if (at >= argc || argv[at][0] == '-') return usage();
    static char buf[70 * 512];
    snprintf(buf, sizeof(buf), "start %d %d", mask, kb ? kb : 2048);
    if (!control("/proc/trace", buf)) return 1;
    const int rc = run(argv + at);
    control("/proc/trace", "stop");
    int in = open("/proc/trace", O_RDONLY), to = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    long size = 0;
    ssize_t n = 0;
    while (in >= 0 && to >= 0 && (n = read(in, buf, sizeof(buf))) > 0) {
        if (write(to, buf, (size_t)n) != n) { n = -1; break; }
        size += n;
    }
    if (in < 0 || to < 0 || n < 0 || close(to) != 0) {
        fprintf(stderr, "trace: %s: %s\n", out, strerror(errno));
        return 1;
    }
    close(in);
    printf("trace: %ld events in %s, the command ended with %d\n", size / 70 - 1, out, rc);
    return rc;
}
