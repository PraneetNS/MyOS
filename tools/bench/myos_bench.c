/*
 * What only MyOS has: the intent bus, skills, agents, the audit log, flow control, the model server.
 *   myos_bench OUTPUT [NAME...]
 * The format of the output is that of bench.c. Built with tools/myos-gcc.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <agent.h>
#include <flow.h>
#include <intent.h>
#include "harness.h"

#define FILE_1K "/home/bench1k.txt"

/* ---- the bus: single calls with a pause, because it accepts 50 in a second from one client ---- */

#define CALLS 40
static void calls(const char* skill, const char* args) {
    static char result[INTENT_MAX_MSG_LEN];
    double v[CALLS];
    int fd = intent_connect();
    if (fd < 0) give_up("no bus");
    for (int i = -5; i < CALLS; i++) { /* five to warm up */
        uint64_t t = cycles();
        int rc = intent_call(fd, skill, args, result, sizeof(result), 20000);
        t = cycles() - t;
        if (rc != 0) give_up("%s: %.100s", skill, result);
        if (i >= 0) v[i] = (double)t;
        usleep(40000);
    }
    report("cycles", v, CALLS);
}

static int echo(const char* skill, const char* args, char* result, size_t cap, char* err, size_t err_cap, void* data) {
    (void)skill; (void)args; (void)err; (void)err_cap; (void)data;
    snprintf(result, cap, "{\"ok\":true}");
    return 0;
}
static void b_bus_echo(void) {
    pid_t p = fork();
    if (p == 0) {
        int fd = intent_connect();
        if (fd >= 0 && intent_register_skill(fd, "bench.echo", "Answers at once", "{\"type\":\"object\"}", NULL, false, echo, NULL) == 0) intent_serve(fd);
        _exit(1);
    }
    sleep(1);
    calls("bench.echo", "{}");
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
}
static void b_skill_time(void) { calls("sys.time", "{}"); }
static void b_skill_read(void) { calls("fs.read", "{\"path\":\"" FILE_1K "\"}"); }
static void b_model_status(void) { calls("model.status", "{}"); }
static void b_model_host(void) { calls("model.complete", "{\"backend\":\"host\",\"max_tokens\":16,\"messages\":[{\"role\":\"user\",\"content\":\"hello\"}]}"); }

/* The same file without the bus */
static uint64_t r_read_1k(uint64_t n) {
    char buf[2048];
    LOOP(n, int fd = open(FILE_1K, O_RDONLY); if (fd < 0 || read(fd, buf, sizeof(buf)) != 1024) give_up("read"); close(fd));
}
static void b_read_1k(void) { per_op(r_read_1k, 1 << 16, 1); }

/* ---- agents ---- */

static int new_agent(void) {
    static agent_caps_t c;
    static agent_budget_t b;
    memset(&c, 0, sizeof(c));
    c.mask = CAP_FS_READ | CAP_FS_WRITE;
    c.num_fs_read = c.num_fs_write = 2;
    strcpy(c.fs_read[0].prefix, "/share"); /* so that the rule that fits is not the first */
    strcpy(c.fs_read[1].prefix, "/home");
    strcpy(c.fs_write[0].prefix, "/share");
    strcpy(c.fs_write[1].prefix, "/home");
    return agent_create("bench", &c, &b);
}
static uint64_t r_agent(uint64_t n) {
    LOOP(n, int id = new_agent(); if (id <= 0 || agent_kill(id) != 0) give_up("agent: %s", strerror(errno)));
}
static void b_agent(void) { per_op(r_agent, 4096, 1); }
static uint64_t r_agent_run(uint64_t n) {
    LOOP(n, int st = 0; int id = new_agent(); pid_t p = fork(); if (p == 0) _exit(agent_attach(id) == 0 ? 0 : 1);
         if (id <= 0 || waitpid(p, &st, 0) != p || st != 0) give_up("agent: status 0x%x", st); agent_kill(id));
}
static void b_agent_run(void) { per_op(r_agent_run, 512, 1); }

/* ---- the same calls outside and inside an agent ---- */

static void become_agent(void) {
    int id = new_agent();
    if (id <= 0 || agent_attach(id) != 0) give_up("no agent: %s", strerror(errno));
}
static uint64_t r_null(uint64_t n) { LOOP(n, getppid()); }
static uint64_t r_open(uint64_t n) { LOOP(n, int fd = open(FILE_1K, O_RDONLY); if (fd < 0) give_up("open: %s", strerror(errno)); close(fd)); }
static uint64_t r_stat(uint64_t n) { struct stat st; LOOP(n, if (stat(FILE_1K, &st) != 0) give_up("stat: %s", strerror(errno))); }
static void b_null_out(void) { per_op(r_null, 1 << 20, 1); }
static void b_null_in(void) { become_agent(); per_op(r_null, 1 << 20, 1); }
static void b_open_out(void) { per_op(r_open, 1 << 18, 1); }
static void b_open_in(void) { become_agent(); per_op(r_open, 1 << 18, 1); }
static void b_stat_out(void) { per_op(r_stat, 1 << 18, 1); }
static void b_stat_in(void) { become_agent(); per_op(r_stat, 1 << 18, 1); }

static uint64_t r_audit(uint64_t n) { LOOP(n, if (audit_append(0, AUDIT_EVENT_SPAWN, "benchmark entry") != 0) give_up("audit: %s", strerror(errno))); }
static void b_audit(void) { per_op(r_audit, 1 << 16, 1); }

/* ---- flow control: one byte through a pipe, by a process without and with labels ---- */

static int s_pipe[2];
static uint64_t r_pipe(uint64_t n) { char c = 1; LOOP(n, if (write(s_pipe[1], &c, 1) != 1 || read(s_pipe[0], &c, 1) != 1) give_up("pipe")); }
static void b_flow_clean(void) { if (pipe(s_pipe) != 0) give_up("pipe"); per_op(r_pipe, 1 << 18, 1); }
static void b_flow_labels(void) { if (pipe(s_pipe) != 0 || flow_add(FLOW_PII) != 0) give_up("flow_add"); per_op(r_pipe, 1 << 18, 1); }

static const struct { const char* name; void (*run)(void); } s_all[] = {
    { "bus_echo", b_bus_echo }, { "skill_sys_time", b_skill_time }, { "skill_fs_read_1KB", b_skill_read }, { "read_1KB_directly", b_read_1k },
    { "model_status", b_model_status }, { "model_complete_host", b_model_host },
    { "agent_create_kill", b_agent }, { "agent_create_run_kill", b_agent_run },
    { "syscall_null_outside", b_null_out }, { "syscall_null_in_agent", b_null_in }, { "open_close_outside", b_open_out }, { "open_close_in_agent", b_open_in },
    { "stat_outside", b_stat_out }, { "stat_in_agent", b_stat_in }, { "audit_append", b_audit },
    { "pipe_byte_no_labels", b_flow_clean }, { "pipe_byte_labels", b_flow_labels },
};

int main(int argc, char** argv) {
    char text[1024];
    if (argc < 2 || !(s_out = fopen(argv[1], "w"))) return 2;
    memset(text, 'x', sizeof(text));
    int fd = open(FILE_1K, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, text, sizeof(text)) != (ssize_t)sizeof(text)) return 2;
    close(fd);
    for (size_t i = 0; i < sizeof(s_all) / sizeof(s_all[0]); i++) {
        int wanted = argc == 2, st = 0;
        for (int k = 2; k < argc; k++) wanted |= strcmp(argv[k], s_all[i].name) == 0;
        if (!wanted) continue;
        fprintf(s_out, "%s", s_all[i].name);
        fflush(s_out);
        const uint64_t t = cycles();
        pid_t p = fork();
        if (p == 0) {
            s_all[i].run();
            _exit(0);
        }
        if (p < 0 || waitpid(p, &st, 0) != p || st != 0) {
            fseek(s_out, 0, SEEK_END);
            fprintf(s_out, " error ended with status 0x%x\n", st);
        }
        fseek(s_out, 0, SEEK_END);
        printf("BENCH %s %lu\n", s_all[i].name, (unsigned long)((cycles() - t) / 3000000));
        fflush(stdout);
    }
    fclose(s_out);
    unlink(FILE_1K);
    sync();
    printf("BENCH-DONE\n");
    return 0;
}
