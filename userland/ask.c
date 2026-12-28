/*
 * ask - talk to the computer in plain language.
 *
 *   ask what is using the most memory?     one question
 *   ask                                    a conversation
 *
 * ask itself stays outside the sandbox because it speaks for the person at the
 * keyboard. The model's side runs in agentrun as a confined kernel agent. When
 * the agent makes a sensitive call, ask shows it and waits for a yes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/wait.h>
#include <agent.h>
#include <intent.h>
#include <json.h>
#include "include/team.h"

#define MAX_DIRS 6
#define MAX_LINE 2048

static int s_bus = -1;
static int s_to = -1, s_from = -1;
static int s_agent_id = 0;

/* The kernel only reuses the slots of killed agents, so always retire ours */
static void on_signal(int sig) {
    if (s_agent_id > 0) agent_kill(s_agent_id);
    _exit(128 + sig);
}

static void usage(void) {
    printf("Usage: ask [options] [question]\n"
           "Without a question, ask starts a conversation. Leave with 'exit' or Ctrl-D.\n\n"
           "  --read <dir>     also let the assistant read files here\n"
           "  --write <dir>    also let it write files here (default: /home/out only)\n"
           "  --tokens <num>   token budget for this session (default: 200000)\n"
           "  --no-memory      do not use saved memories\n");
}

/* Is there a model that can use tools? Explains what to do when there is not. */
static bool model_ready(void) {
    static char res[2048];
    static json_doc_t doc;
    bool host = false, llama = false;
    if (intent_call(s_bus, "model.status", "{}", res, sizeof(res), 5000) == 0 &&
        json_parse(&doc, res, strlen(res)) == JSON_ERR_OK) {
        const json_val_t* b = json_obj_get_obj(doc.root, "backends");
        json_obj_get_bool(b, "host", &host);
        json_obj_get_bool(b, "llama", &llama);
    }
    if (host) return true;
    if (llama) {
        printf("No host bridge found. The local model can chat but cannot use tools.\n");
        return true;
    }
    printf("No model is connected.\n"
           "On the host, start the bridge and then boot MyOS with a second serial port:\n"
           "  python3 tools/hostbridge.py --backend anthropic\n"
           "  qemu-system-x86_64 ... -serial stdio -serial tcp:127.0.0.1:4445\n"
           "Or install a local model with modelctl.\n");
    return false;
}

static bool read_stdin_line(char* buf, size_t cap) {
    if (!fgets(buf, (int)cap, stdin)) return false;
    size_t n = strlen(buf);
    if (n > 0 && buf[n - 1] != '\n') {
        int c;
        while ((c = getchar()) != '\n' && c != EOF) { }
        printf("(only the first %u characters are used)\n", (unsigned int)n);
    }
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    return true;
}

/* Our agent or one of its helpers */
static bool is_ours(int agent) {
    static agent_info_t self, top;
    return agent == s_agent_id || (team_of(agent, &self, &top) && top.id == s_agent_id);
}

/* Show each pending sensitive call of our agent and pass on the decision. */
static void check_approvals(void) {
    static char buf[INTENT_MAX_MSG_LEN];
    static json_doc_t doc;
    if (intent_list_approvals(s_bus, buf, sizeof(buf)) != 0 ||
        json_parse(&doc, buf, strlen(buf)) != JSON_ERR_OK) return;
    const json_val_t* arr = json_obj_get_arr(doc.root, "approvals");
    for (const json_val_t* it = arr ? arr->u.arr.head : NULL; it; it = it->next) {
        int id = 0, caller = 0;
        bool cut = false;
        json_obj_get_int(it, "id", &id);
        json_obj_get_int(it, "caller_agent", &caller);
        json_obj_get_bool(it, "args_cut", &cut);
        if (!is_ours(caller)) continue;
        const char* skill = json_obj_get_str(it, "skill");
        const char* args = json_obj_get_str(it, "args");
        printf("\n%s wants to run: %s %s%s\nAllow it? [y/N] ", caller == s_agent_id ? "The assistant" : "A helper of the assistant",
               skill ? skill : "?", args ? args : "", cut ? "... (cut)" : "");
        fflush(stdout);
        char line[64];
        bool yes = read_stdin_line(line, sizeof(line)) && (line[0] == 'y' || line[0] == 'Y');
        char err[128];
        if (intent_resolve_approval(s_bus, (uint32_t)id, yes, err, sizeof(err)) != 0)
            printf("The request had already expired.\n");
        fflush(stdout);
    }
}

/* Next status line from the agent. Serves approvals while waiting. */
static bool next_status(char* buf, size_t cap) {
    size_t n = 0;
    for (;;) {
        struct pollfd pfd = { .fd = s_from, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, 250);
        if (rc == 0 && s_agent_id > 0) check_approvals();
        if (rc <= 0) continue;
        char c;
        ssize_t r = read(s_from, &c, 1);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        if (c == '\n') break;
        if (n + 1 < cap) buf[n++] = c;
    }
    buf[n] = '\0';
    return true;
}

static pid_t start_agent(char** extra, int num_extra) {
    int to[2], from[2];
    if (pipe(to) != 0 || pipe(from) != 0) return -1;
    pid_t pid = fork();
    if (pid != 0) {
        close(to[0]);
        close(from[1]);
        s_to = to[1];
        s_from = from[0];
        return pid;
    }
    close(to[1]);
    close(from[0]);
    intent_close(s_bus);
    char in_s[12], out_s[12];
    snprintf(in_s, sizeof(in_s), "%d", to[0]);
    snprintf(out_s, sizeof(out_s), "%d", from[1]);
    /* /etc is left out on purpose: it holds secrets a cloud model has no need to see */
    char* argv[48] = {
        "agentrun", "assistant", "--session", in_s, out_s,
        "--fs-read", "/home", "--fs-read", "/proc", "--fs-read", "/share", "--fs-read", "/tmp",
        "--fs-write", "/home/out",
        "--bus-call", "fs.", "--bus-call", "sys.", "--bus-call", "mem.", "--bus-call", "app.", "--helpers",
    };
    int n = 0;
    while (argv[n]) n++;
    for (int i = 0; i < num_extra; i++) argv[n++] = extra[i];
    argv[n] = NULL;
    execv("/bin/agentrun.elf", argv);
    fprintf(stderr, "ask: cannot start /bin/agentrun.elf: %s\n", strerror(errno));
    _exit(127);
}

static bool ask_once(const char* text) {
    char status[64];
    size_t len = strlen(text);
    if (write(s_to, text, len) != (ssize_t)len || write(s_to, "\n", 1) != 1 ||
        !next_status(status, sizeof(status))) {
        printf("The assistant stopped.\n");
        agent_kill(s_agent_id);
        exit(1);
    }
    return strcmp(status, "R ok") == 0;
}

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    static char question[MAX_LINE];
    char* extra[32];
    int num_extra = 0, reads = 0, writes = 0;
    char* tokens = "200000";
    size_t pos = 0;

    for (int i = 1; i < argc; i++) {
        if (pos == 0 && (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0)) {
            usage();
            return 0;
        } else if (pos == 0 && (strcmp(argv[i], "--read") == 0 || strcmp(argv[i], "--write") == 0)) {
            bool w = argv[i][2] == 'w';
            /* The kernel allows 8 path rules per kind; the defaults use some of them */
            if (i + 1 >= argc || argv[i + 1][0] != '/' || (w ? writes++ : reads++) >= 4) {
                fprintf(stderr, "ask: %s needs an absolute directory, at most 4 times\n", argv[i]);
                return 2;
            }
            extra[num_extra++] = w ? "--fs-write" : "--fs-read";
            extra[num_extra++] = argv[++i];
        } else if (pos == 0 && strcmp(argv[i], "--tokens") == 0 && i + 1 < argc) {
            tokens = argv[++i];
        } else if (pos == 0 && strcmp(argv[i], "--no-memory") == 0) {
            extra[num_extra++] = "--no-memory";
        } else if (pos == 0 && strncmp(argv[i], "--", 2) == 0) {
            fprintf(stderr, "ask: unknown option %s\n", argv[i]);
            usage();
            return 2;
        } else {
            int n = snprintf(question + pos, sizeof(question) - pos, "%s%s", pos ? " " : "", argv[i]);
            pos += (size_t)n;
            if (pos >= sizeof(question)) {
                fprintf(stderr, "ask: the question is too long\n");
                return 2;
            }
        }
    }
    extra[num_extra++] = "--tokens";
    extra[num_extra++] = tokens;

    s_bus = intent_connect();
    if (s_bus < 0) {
        fprintf(stderr, "ask: the intent bus is not running\n");
        return 1;
    }
    if (!model_ready()) return 1;

    pid_t pid = start_agent(extra, num_extra);
    char status[64];
    if (pid < 0 || !next_status(status, sizeof(status)) || strncmp(status, "A ", 2) != 0) {
        fprintf(stderr, "ask: the assistant could not start\n");
        return 1;
    }
    s_agent_id = atoi(status + 2);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);

    bool ok = true;
    if (question[0]) {
        ok = ask_once(question);
    } else {
        printf("MyOS assistant (agent %d). Type 'exit' to leave.\n", s_agent_id);
        static char line[MAX_LINE];
        for (;;) {
            printf("ask> ");
            fflush(stdout);
            if (!read_stdin_line(line, sizeof(line))) break;
            if (strcmp(line, "exit") == 0 || strcmp(line, "quit") == 0) break;
            if (line[0]) ask_once(line);
        }
    }
    close(s_to);
    waitpid(pid, NULL, 0);
    agent_kill(s_agent_id);
    intent_close(s_bus);
    return ok ? 0 : 1;
}
