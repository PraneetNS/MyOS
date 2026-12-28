/*
 * agentd - runs agents that work without a person in front of them.
 *
 * Helpers: an agent calls agent.spawn to give part of its work to another agent. The helper
 * is created by a process that is confined to the caller, so the kernel itself checks that
 * it gets no right and no budget that the caller lacks.
 *
 * Standing agents: files in /home/agents say what to do, when, and with which folders. One
 * runs only while the user's approval of exactly that file is on record in /var/lib/agentd,
 * which the kernel closes to every agent.
 *
 *   agentd --daemon      started by init
 *   agentd list | approve <name> | deny <name> | run <name> | log <name>
 */
#include <stdarg.h>
#include <sys/wait.h>
#include <poll.h>
#include <intent.h>
#include <json.h>
#include "include/standing.h"
#include "include/team.h"

#define MAX_RUNS 24
#define MAX_STANDING_RUNS 2
#define RUN_SECS 600            /* nothing works longer than this in one go */
#define RESULT_SECS 600         /* a result that nobody fetches is dropped after this */
#define RESULT_MAX 6000
#define WAIT_MAX 35             /* agentrun gives a tool call 40 s */
#define SCAN_MS 2000
#define EVENT_GAP 10            /* seconds between two runs started by changes */
#define MIN_TOKENS 1000         /* not worth starting with less */

enum { RUNNING = 1, DONE, FAILED, STOPPED };

typedef struct {
    int state;                  /* 0: free */
    int serial;                 /* how callers name a helper; never reused, unlike agent ids */
    bool helper;
    who_t who, caller;
    char name[AGENT_NAME_MAX];
    pid_t pid;
    int fd;                     /* the answer, from agentrun --result */
    char text[RESULT_MAX + 1];
    size_t len;
    uint32_t tokens;
    uint64_t started, ended;
    uint32_t waiting;           /* call id of an agent.wait, or 0 */
    uint64_t wait_until;
} run_t;

typedef struct {
    bool used, seen, approved;
    standing_t def;
    run_t* run;
    char hash[65];
    int64_t last_run;           /* wall clock, seconds */
    long day;                   /* the local day that used counts for */
    uint32_t used_tokens, run_base;
    uint64_t snap, snap_seen;   /* the watched files at the last run, and at the last scan */
    bool changed;
    int last_agent;
    char status[96];
} agent_file_t;

static run_t s_runs[MAX_RUNS];
static agent_file_t s_files[STANDING_MAX];
static int s_bus = -1, s_serial;

#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
int clock_gettime(clockid_t clk, struct timespec* ts);
#endif

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static const char* state_text(int state) {
    static const char* names[] = { "?", "running", "done", "failed", "stopped" };
    return names[state >= RUNNING && state <= STOPPED ? state : 0];
}

/* ---- Runs ---- */

static run_t* new_run(void) {
    run_t* old = NULL;
    for (int i = 0; i < MAX_RUNS; i++) {
        run_t* r = &s_runs[i];
        if (r->state == 0) return r;
        if (r->state != RUNNING && !r->waiting && (!old || r->ended < old->ended)) old = r;
    }
    return old; /* the oldest result nobody has fetched, or NULL */
}

/* Start agentrun for an agent that exists already. It attaches itself before it does anything. */
static run_t* start_run(int agent, const char* name, const char* goal, bool helper) {
    static agent_info_t info;
    int p[2];
    run_t* r = new_run();
    if (!r || agent_info(agent, &info) != 0 || pipe(p) != 0) return NULL;
    pid_t pid = fork();
    if (pid == 0) {
        char id_s[12], fd_s[12];
        /* The bus connection is the system's own identity and must not reach the agent */
        int null = open("/dev/null", O_RDWR);
        for (int fd = 0; fd < 3; fd++) dup2(null, fd);
        for (int fd = 3; fd < 64; fd++) if (fd != p[1]) close(fd);
        setsid();
        snprintf(id_s, sizeof(id_s), "%d", agent);
        snprintf(fd_s, sizeof(fd_s), "%d", p[1]);
        execl("/bin/agentrun.elf", "agentrun", name, "--attach", id_s, "--result", fd_s, "--no-memory",
              "--goal", goal, (char*)NULL);
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) {
        close(p[0]);
        return NULL;
    }
    memset(r, 0, sizeof(*r));
    r->state = RUNNING;
    r->serial = ++s_serial;
    r->helper = helper;
    r->who = who_of(&info);
    r->pid = pid;
    r->fd = p[0];
    r->started = now_ms();
    snprintf(r->name, sizeof(r->name), "%s", name);
    fcntl(r->fd, F_SETFL, O_NONBLOCK);
    fcntl(r->fd, F_SETFD, FD_CLOEXEC);
    return r;
}

static void append_text(run_t* r, const char* text) {
    size_t n = strlen(text);
    if (n > RESULT_MAX - r->len) n = RESULT_MAX - r->len;
    memcpy(r->text + r->len, text, n);
    r->len += n;
    r->text[r->len] = '\0';
}

/* Take the answer that has arrived. Returns true at its end. */
static bool read_run(run_t* r) {
    char buf[512];
    ssize_t n;
    while ((n = read(r->fd, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = '\0';
        append_text(r, buf);
    }
    return n == 0;
}

static uint32_t run_tokens(const run_t* r) {
    static agent_info_t a;
    return agent_info(r->who.id, &a) == 0 && who_same(who_of(&a), r->who) ? a.usage.tokens_used : r->tokens;
}

static bool agent_is(who_t who, agent_info_t* a) {
    return agent_info(who.id, a) == 0 && who_same(who_of(a), who) && a->state != AGENT_STATE_KILLED;
}

/* End the agent, which also frees its slot in the kernel, and keep its answer */
static void end_run(run_t* r, int state, const char* why) {
    static agent_info_t a;
    int st = 0;
    r->tokens = run_tokens(r);
    if (agent_is(r->who, &a)) agent_kill(r->who.id);
    /* It may not have attached yet */
    if (state == STOPPED) kill(r->pid, SIGKILL);
    waitpid(r->pid, &st, 0);
    if (state != STOPPED) state = WIFEXITED(st) && WEXITSTATUS(st) == 0 ? DONE : FAILED;
    close(r->fd);
    r->fd = -1;
    r->state = state;
    r->ended = now_ms();
    if (why) {
        if (r->len) append_text(r, "\n");
        append_text(r, why);
    }
}

static void describe_run(const run_t* r, char* out, size_t cap) {
    json_buf_t jb;
    json_buf_init(&jb, out, cap);
    json_buf_obj_start(&jb);
    json_buf_obj_key(&jb, "helper");
    json_buf_append_int(&jb, r->serial);
    json_buf_obj_key(&jb, "name");
    json_buf_append_str(&jb, r->name);
    json_buf_obj_key(&jb, "state");
    json_buf_append_str(&jb, state_text(r->state));
    json_buf_obj_key(&jb, "tokens_used");
    json_buf_append_int(&jb, r->state == RUNNING ? run_tokens(r) : r->tokens);
    if (r->state != RUNNING) {
        json_buf_obj_key(&jb, "result");
        json_buf_append_str(&jb, r->text[0] ? r->text : "(no answer)");
    }
    json_buf_obj_end(&jb);
    if (jb.error) snprintf(out, cap, "{\"helper\":%d,\"state\":\"%s\",\"result\":\"(the answer cannot be shown)\"}",
                           r->serial, state_text(r->state));
}

static void answer_wait(run_t* r) {
    static char out[INTENT_MAX_MSG_LEN - 256];
    if (!r->waiting) return;
    describe_run(r, out, sizeof(out));
    intent_reply(s_bus, r->waiting, true, out);
    r->waiting = 0;
}

/* ---- Helpers ---- */

static bool has_prefix(const agent_caps_t* c, const char* skill) {
    for (uint32_t i = 0; i < c->num_bus_call && i < MAX_PATH_RULES; i++) {
        const char* p = c->bus_call[i].prefix;
        size_t n = strlen(p);
        if (n > 0 && strncmp(skill, p, n) == 0 && (p[n - 1] == '.' || skill[n] == '\0' || skill[n] == '.')) return true;
    }
    return false;
}

static bool rules_from(const json_val_t* args, const char* key, agent_path_rule_t* rules, uint32_t* num) {
    const json_val_t* arr = json_obj_get_arr(args, key);
    for (const json_val_t* it = arr ? arr->u.arr.head : NULL; it; it = it->next) {
        if (it->type != JSON_TYPE_STRING || *num >= MAX_PATH_RULES || !standing_path(it->u.str.ptr, rules[*num].prefix)) return false;
        (*num)++;
    }
    return true;
}

typedef struct {
    int agent;       /* the new agent, or 0 */
    uint32_t tokens; /* what it may use */
    char err[120];
} made_t;

/* Runs in a child. After the attach it is the caller as far as the kernel is concerned, so
 * agent_create() refuses every right that the caller does not have. */
static void make_helper(int caller, const json_val_t* args, const char* name, made_t* m) {
    static agent_info_t me, made;
    static agent_caps_t c;
    agent_budget_t b;
    bool helpers = false;
    int tokens = 0;
    memset(&b, 0, sizeof(b));
    if (agent_attach(caller) != 0 || agent_info(caller, &me) != 0) {
        snprintf(m->err, sizeof(m->err), "The calling agent is not running");
        return;
    }
    json_obj_get_bool(args, "helpers", &helpers);
    json_obj_get_int(args, "tokens", &tokens);
    if (!rules_from(args, "read", c.fs_read, &c.num_fs_read) || !rules_from(args, "write", c.fs_write, &c.num_fs_write)) {
        snprintf(m->err, sizeof(m->err), "'read' and 'write' list up to %d absolute folders of at most %d characters",
                 MAX_PATH_RULES, MAX_PATH_PREFIX_LEN - 1);
        return;
    }
    if (c.num_fs_read == 0 && me.caps.mask & CAP_FS_READ) {
        c.num_fs_read = me.caps.num_fs_read;
        memcpy(c.fs_read, me.caps.fs_read, sizeof(c.fs_read));
    }
    c.mask = (me.caps.mask & (CAP_SOCKET_CONNECT | CAP_BUS_CALL)) | (c.num_fs_read ? CAP_FS_READ : 0) |
             (c.num_fs_write ? CAP_FS_WRITE : 0) | (helpers ? CAP_SPAWN : 0);
    c.num_connect = me.caps.num_connect;
    memcpy(c.connect, me.caps.connect, sizeof(c.connect));
    static const char* skills[] = { "model.", "fs.", "sys.", "agent." };
    for (int i = 0; i < (helpers ? 4 : 3); i++)
        if (has_prefix(&me.caps, skills[i])) snprintf(c.bus_call[c.num_bus_call++].prefix, MAX_PATH_PREFIX_LEN, "%s", skills[i]);
    /* The memory of "a/b" is separate from that of "a" */
    if (snprintf(c.principal, sizeof(c.principal), "%s/%s", me.principal, name) >= (int)sizeof(c.principal)) c.principal[0] = '\0';
    c.model_backends = me.caps.model_backends;
    c.syscall_profile = me.caps.syscall_profile;
    int left = agent_tokens_left(caller);
    b.max_tokens = tokens > 0 ? (uint32_t)tokens : left / 4 > 50000 ? 50000 : left / 4 < MIN_TOKENS ? MIN_TOKENS : (uint32_t)left / 4;
    b.max_procs = 8;
    int id = agent_create(name, &c, &b);
    if (id <= 0) {
        snprintf(m->err, sizeof(m->err), "%s",
                 errno == EACCES ? "Refused: a helper cannot have more rights than you have" :
                 errno == EAGAIN ? "Refused: too many running helpers, or helpers nested too deep" :
                 errno == EDQUOT ? "Refused: you have no tokens left to share" : "No free agent slot");
        return;
    }
    m->agent = id;
    m->tokens = agent_info(id, &made) == 0 ? made.budget.max_tokens : 0;
}

static bool name_ok(const char* s) {
    size_t n = strlen(s);
    return n <= STANDING_NAME && strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789-") == n;
}

static int on_spawn(const char* skill, const char* args_json, char* result, size_t cap, char* err, size_t err_cap, void* u) {
    (void)skill; (void)u;
    static json_doc_t doc;
    static agent_info_t me;
    int caller = intent_get_caller_agent(), p[2];
    made_t m;
    memset(&m, 0, sizeof(m));
    if (caller <= 0 || agent_info(caller, &me) != 0) {
        snprintf(err, err_cap, "Only a running agent can have helpers");
        return -1;
    }
    const char* goal = json_parse(&doc, args_json, strlen(args_json)) == JSON_ERR_OK ? json_obj_get_str(doc.root, "goal") : NULL;
    const char* name = goal ? json_obj_get_str(doc.root, "name") : NULL;
    if (!goal || !goal[0] || strlen(goal) > 4000) {
        snprintf(err, err_cap, "'goal' must be a text of at most 4000 characters");
        return -1;
    }
    if (!name || !name[0]) name = "helper";
    if (!name_ok(name)) {
        snprintf(err, err_cap, "'name' may have up to %d small letters, digits and -", STANDING_NAME);
        return -1;
    }
    if (!new_run() || pipe(p) != 0) {
        snprintf(err, err_cap, "Too many agents are running");
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        close(s_bus);
        make_helper(caller, doc.root, name, &m);
        _exit(write(p[1], &m, sizeof(m)) == (ssize_t)sizeof(m) ? 0 : 1);
    }
    close(p[1]);
    struct pollfd pfd = { .fd = p[0], .events = POLLIN };
    bool got = pid > 0 && poll(&pfd, 1, 3000) > 0 && read(p[0], &m, sizeof(m)) == (ssize_t)sizeof(m);
    close(p[0]);
    if (pid > 0 && !got) kill(pid, SIGKILL);
    if (pid > 0) waitpid(pid, NULL, 0);
    m.err[sizeof(m.err) - 1] = '\0';

    /* Do not take the child's word for whose helper this is */
    static agent_info_t made;
    if (!got || m.agent <= 0 || agent_info(m.agent, &made) != 0 || made.parent_agent_id != caller) {
        snprintf(err, err_cap, "%s", got && m.err[0] ? m.err : "The helper could not be created");
        return -1;
    }
    run_t* r = start_run(m.agent, name, goal, true);
    if (!r) {
        agent_kill(m.agent);
        snprintf(err, err_cap, "The helper could not start");
        return -1;
    }
    r->caller = who_of(&me);
    snprintf(result, cap, "{\"helper\":%d,\"state\":\"running\",\"tokens\":%u}", r->serial, (unsigned)m.tokens);
    return 0;
}

/* agent.wait and agent.result; udata is non-NULL for waiting */
static int on_result(const char* skill, const char* args_json, char* result, size_t cap, char* err, size_t err_cap, void* wait) {
    (void)skill;
    static json_doc_t doc;
    static agent_info_t me;
    int caller = intent_get_caller_agent(), serial = 0, seconds = 30;
    if (json_parse(&doc, args_json, strlen(args_json)) == JSON_ERR_OK) {
        json_obj_get_int(doc.root, "helper", &serial);
        json_obj_get_int(doc.root, "seconds", &seconds);
    }
    run_t* r = NULL;
    for (int i = 0; i < MAX_RUNS; i++) if (s_runs[i].state && s_runs[i].helper && s_runs[i].serial == serial) r = &s_runs[i];
    /* The same answer for "not yours" and "does not exist" */
    if (!r || caller <= 0 || agent_info(caller, &me) != 0 || !who_same(who_of(&me), r->caller)) {
        snprintf(err, err_cap, "You have no helper %d", serial);
        return -1;
    }
    if (r->state != RUNNING || !wait) {
        describe_run(r, result, cap);
        return 0;
    }
    answer_wait(r); /* an earlier wait for the same helper ends */
    r->waiting = intent_current_call();
    r->wait_until = now_ms() + (uint64_t)(seconds < 1 ? 1 : seconds > WAIT_MAX ? WAIT_MAX : seconds) * 1000;
    return INTENT_DEFERRED;
}

/* ---- Standing agents ---- */

static long local_day(int64_t t) {
    return (long)((t + standing_offset()) / 86400);
}

static void save_day(const agent_file_t* f) {
    char path[96], text[96];
    standing_file(path, sizeof(path), f->def.name, "day");
    int n = snprintf(text, sizeof(text), "%ld %u %lld\n", f->day, (unsigned)f->used_tokens, (long long)f->last_run);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    if (write(fd, text, (size_t)n) != n) f = NULL; /* read back as damaged, which counts as used up */
    close(fd);
}

static void load_day(agent_file_t* f) {
    char path[96], text[96];
    long day = 0;
    unsigned used = 0;
    long long last = 0;
    standing_file(path, sizeof(path), f->def.name, "day");
    if (access(path, F_OK) != 0) return;
    if (standing_read(path, text, sizeof(text)) <= 0 || sscanf(text, "%ld %u %lld", &day, &used, &last) != 3) {
        day = local_day(time(NULL));
        used = UINT32_MAX;
        last = time(NULL);
    }
    f->day = day;
    f->used_tokens = used;
    f->last_run = last;
}

/* A number that changes when a file in the folder, or the file itself, changes */
static uint64_t snapshot(const char* path) {
    uint64_t h = 1469598103934665603ULL;
    struct stat st;
    if (!path[0] || stat(path, &st) != 0) return 0;
#define MIX(v) h = (h ^ (uint64_t)(v)) * 1099511628211ULL
    if (!S_ISDIR(st.st_mode)) {
        MIX(st.st_size);
        MIX(st.st_mtime);
        MIX(st.st_ino);
        return h;
    }
    DIR* d = opendir(path);
    struct dirent* de;
    for (int i = 0; d && i < 512 && (de = readdir(d)) != NULL; i++) {
        char full[400];
        snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
        if (de->d_name[0] == '.' || stat(full, &st) != 0) continue;
        for (const char* c = de->d_name; *c; c++) MIX(*c);
        MIX(st.st_size);
        MIX(st.st_mtime);
    }
    if (d) closedir(d);
#undef MIX
    return h;
}

/* Could the agent itself have made the change it is watching for? */
static bool writes_what_it_watches(const standing_t* s) {
    for (uint32_t i = 0; i < s->num_write; i++) {
        const char *w = s->write[i].prefix, *o = s->on;
        size_t a = strlen(w), b = strlen(o), n = a < b ? a : b;
        if (strncmp(w, o, n) == 0 && (a == b || (a > b ? w[n] : o[n]) == '/')) return true;
    }
    return false;
}

static void withdraw(agent_file_t* f, const char* why) {
    char path[96], detail[64];
    standing_file(path, sizeof(path), f->def.name, "ok");
    if (unlink(path) == 0 || f->approved) {
        snprintf(detail, sizeof(detail), "standing %s withdrawn: %s", f->def.name, why);
        audit_append(0, AUDIT_EVENT_APPROVAL_DENY, detail);
    }
    f->approved = false;
}

static void stop_standing(agent_file_t* f, const char* why) {
    if (f->run) end_run(f->run, STOPPED, why);
}

/* Look at every file in /home/agents. The bytes that are hashed here are the ones that are used. */
static void scan_files(void) {
    static char text[STANDING_FILE_MAX + 1];
    for (int i = 0; i < STANDING_MAX; i++) s_files[i].seen = false;
    DIR* d = opendir(STANDING_DIR);
    struct dirent* de;
    while (d && (de = readdir(d)) != NULL) {
        char name[STANDING_NAME + 1], hash[65];
        if (!standing_name(de->d_name, name)) continue;
        agent_file_t *f = NULL, *idle = NULL;
        for (int i = 0; i < STANDING_MAX; i++) {
            if (!s_files[i].used) idle = idle ? idle : &s_files[i];
            else if (strcmp(s_files[i].def.name, name) == 0) f = &s_files[i];
        }
        if (standing_load(name, text, sizeof(text), hash) < 0) continue; /* gone or unreadable: not seen */
        if (!f) {
            if (!idle) continue;
            f = idle;
            memset(f, 0, sizeof(*f));
            f->used = true;
            standing_parse(name, text, &f->def);
            snprintf(f->hash, sizeof(f->hash), "%s", hash);
            load_day(f);
        } else if (strcmp(f->hash, hash) != 0) {
            withdraw(f, "file changed");
            stop_standing(f, "Its file was changed.");
            run_t* run = f->run;
            standing_parse(name, text, &f->def);
            f->run = run;
            snprintf(f->hash, sizeof(f->hash), "%s", hash);
        }
        f->seen = true;
        bool ok = standing_approved(name, f->hash) && !f->def.error[0];
        if (ok && !f->approved) {
            /* The schedule starts now, unless this is only a restart of the system */
            char path[96];
            struct stat st;
            standing_file(path, sizeof(path), name, "ok");
            if (stat(path, &st) != 0 || f->last_run < (int64_t)st.st_mtime) f->last_run = time(NULL);
            f->snap = f->snap_seen = snapshot(f->def.on);
            f->changed = false;
            save_day(f);
        }
        if (!ok && f->approved) stop_standing(f, "The approval was withdrawn.");
        if (!ok && standing_has_approval(name)) withdraw(f, "file changed");
        f->approved = ok;
    }
    if (d) closedir(d);
    for (int i = 0; i < STANDING_MAX; i++) {
        agent_file_t* f = &s_files[i];
        if (!f->used || f->seen) continue;
        stop_standing(f, "Its file was removed.");
        withdraw(f, "file removed");
        if (!f->run) f->used = false;
    }
}

static bool run_standing(agent_file_t* f, const char* why) {
    static agent_caps_t c;
    static char goal[STANDING_GOAL + 200];
    agent_budget_t b;
    const standing_t* s = &f->def;
    int running = 0;
    int64_t now = time(NULL);
    if (f->run) return false;
    for (int i = 0; i < MAX_RUNS; i++) running += s_runs[i].state == RUNNING && !s_runs[i].helper;
    if (running >= MAX_STANDING_RUNS) return false; /* still due at the next look */
    if (local_day(now) > f->day) {
        f->day = local_day(now);
        f->used_tokens = 0;
    }
    f->last_run = now;
    f->changed = false;
    f->snap = f->snap_seen = snapshot(s->on);
    save_day(f);
    if (f->used_tokens >= s->tokens || s->tokens - f->used_tokens < MIN_TOKENS) {
        snprintf(f->status, sizeof(f->status), "Skipped: today's tokens are used up");
        return false;
    }

    memset(&c, 0, sizeof(c));
    memset(&b, 0, sizeof(b));
    c.mask = CAP_SOCKET_CONNECT | CAP_BUS_CALL | (s->num_read ? CAP_FS_READ : 0) | (s->num_write ? CAP_FS_WRITE : 0);
    c.num_fs_read = s->num_read;
    c.num_fs_write = s->num_write;
    memcpy(c.fs_read, s->read, sizeof(c.fs_read));
    memcpy(c.fs_write, s->write, sizeof(c.fs_write));
    static const char* skills[] = { "model.", "fs.", "sys." };
    for (int i = 0; i < 3; i++) snprintf(c.bus_call[c.num_bus_call++].prefix, MAX_PATH_PREFIX_LEN, "%s", skills[i]);
    snprintf(c.connect[c.num_connect++].prefix, MAX_PATH_PREFIX_LEN, "%s", INTENT_SOCK_PATH);
    snprintf(c.principal, sizeof(c.principal), "standing/%s", s->name); /* modeld serves these last */
    c.syscall_profile = AGENT_SC_PROFILE_NO_NETWORK;
    b.max_tokens = s->tokens - f->used_tokens;
    b.max_procs = 8;
    int id = agent_create(s->name, &c, &b);
    snprintf(goal, sizeof(goal), "%s\n(You were started automatically: %s. No person is present to answer questions.)", s->goal, why);
    run_t* r = id > 0 ? start_run(id, s->name, goal, false) : NULL;
    if (!r) {
        if (id > 0) agent_kill(id);
        snprintf(f->status, sizeof(f->status), "Could not start");
        return false;
    }
    f->run = r;
    f->run_base = f->used_tokens;
    f->last_agent = id;
    snprintf(f->status, sizeof(f->status), "Running: %s", why);
    return true;
}

static void check_schedule(agent_file_t* f) {
    const standing_t* s = &f->def;
    int64_t now = time(NULL);
    if (!f->approved || f->run) return;
    if (f->last_run > now) f->last_run = now; /* the clock was set back */
    if (s->every && now - f->last_run >= s->every) {
        run_standing(f, "its time has come");
    } else if (s->at >= 0) {
        int64_t local = now + standing_offset(), due = local - local % 86400 + s->at * 60;
        if (due > local) due -= 86400;
        if (f->last_run + standing_offset() < due) run_standing(f, "its time has come");
    } else if (s->on[0]) {
        uint64_t snap = snapshot(s->on);
        if (snap != f->snap_seen) f->changed = true;
        else if (f->changed && snap == f->snap) f->changed = false;             /* changed and changed back */
        else if (f->changed && now - f->last_run >= EVENT_GAP) run_standing(f, "its files changed"); /* and settled */
        if (!f->run) f->snap_seen = snap;
    }
}

/* A standing agent's run has ended: count its tokens and keep its answer for the user */
static void finish_standing(agent_file_t* f) {
    run_t* r = f->run;
    char path[96], head[160], when[32];
    time_t t = time(NULL) + standing_offset();
    struct tm tm;
    f->used_tokens = f->run_base + r->tokens;
    /* Changes it may have made itself must not start it again */
    if (writes_what_it_watches(&f->def)) f->snap = f->snap_seen = snapshot(f->def.on);
    save_day(f);
    gmtime_r(&t, &tm);
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
    snprintf(f->status, sizeof(f->status), "%s at %s, %u tokens", r->state == DONE ? "Done" : r->state == FAILED ? "Failed" : "Stopped",
             when, (unsigned)r->tokens);
    int n = snprintf(head, sizeof(head), "%s (agent %d)\n\n", f->status, r->who.id);
    standing_file(path, sizeof(path), f->def.name, "out");
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        if (write(fd, head, (size_t)n) != n || write(fd, r->text, r->len) != (ssize_t)r->len)
            fprintf(stderr, "agentd: cannot save the answer of %s\n", f->def.name);
        close(fd);
    }
    r->state = 0;
    f->run = NULL;
}

/* ---- Skills for the user's own programs ---- */

static bool user_only(char* err, size_t cap) {
    int caller = intent_get_caller_agent();
    if (caller == 0) return true;
    audit_append(caller, AUDIT_EVENT_BUS_DENIED, "denied standing agent control by agent");
    snprintf(err, cap, "Only the user can do this");
    return false;
}

static void put(json_buf_t* jb, const char* key, const char* value) {
    json_buf_obj_key(jb, key);
    json_buf_append_str(jb, value);
}

static int on_list(const char* skill, const char* args_json, char* result, size_t cap, char* err, size_t err_cap, void* u) {
    (void)skill; (void)args_json; (void)u;
    char t[600];
    json_buf_t jb;
    if (!user_only(err, err_cap)) return -1;
    json_buf_init(&jb, result, cap);
    json_buf_obj_start(&jb);
    json_buf_obj_key(&jb, "agents");
    json_buf_arr_start(&jb);
    for (int i = 0; i < STANDING_MAX; i++) {
        const agent_file_t* f = &s_files[i];
        const standing_t* s = &f->def;
        if (!f->used) continue;
        json_buf_obj_start(&jb);
        put(&jb, "name", s->name);
        put(&jb, "state", s->error[0] ? "error" : !f->approved ? "needs approval" : f->run ? "running" : "waiting");
        put(&jb, "sha256", f->hash);
        if (s->error[0]) {
            put(&jb, "error", s->error);
        } else {
            standing_when(s, t, sizeof(t));
            put(&jb, "when", t);
            standing_rules(s->read, s->num_read, t, sizeof(t));
            put(&jb, "read", t);
            standing_rules(s->write, s->num_write, t, sizeof(t));
            put(&jb, "write", t);
            json_buf_obj_key(&jb, "tokens");
            json_buf_append_int(&jb, s->tokens);
            json_buf_obj_key(&jb, "used");
            json_buf_append_int(&jb, f->day != local_day(time(NULL)) ? 0 : f->used_tokens > s->tokens ? s->tokens : f->used_tokens);
            put(&jb, "goal", s->goal);
        }
        put(&jb, "last", f->status);
        json_buf_obj_key(&jb, "agent");
        json_buf_append_int(&jb, f->last_agent);
        json_buf_obj_end(&jb);
    }
    json_buf_arr_end(&jb);
    json_buf_obj_end(&jb);
    if (jb.error) snprintf(err, err_cap, "The list is too long");
    return jb.error ? -1 : 0;
}

/* standing.approve (after the user said yes in the system's own dialog), .deny and .run */
static int on_control(const char* skill, const char* args_json, char* result, size_t cap, char* err, size_t err_cap, void* u) {
    (void)u;
    static json_doc_t doc;
    if (!user_only(err, err_cap)) return -1;
    const char* name = json_parse(&doc, args_json, strlen(args_json)) == JSON_ERR_OK ? json_obj_get_str(doc.root, "name") : NULL;
    agent_file_t* f = NULL;
    scan_files();
    for (int i = 0; name && i < STANDING_MAX; i++) if (s_files[i].used && strcmp(s_files[i].def.name, name) == 0) f = &s_files[i];
    if (!f) {
        snprintf(err, err_cap, "No such standing agent");
        return -1;
    }
    if (strcmp(skill, "standing.approve") == 0) {
        const char* hash = json_obj_get_str(doc.root, "sha256");
        if (!hash || strcmp(hash, f->hash) != 0) {
            snprintf(err, err_cap, "The file was changed meanwhile; look at it again");
            return -1;
        }
        if (f->def.error[0] || !standing_approve(f->def.name, f->hash)) {
            snprintf(err, err_cap, "%s", f->def.error[0] ? f->def.error : "The approval could not be saved");
            return -1;
        }
        scan_files();
    } else if (strcmp(skill, "standing.deny") == 0) {
        stop_standing(f, "The approval was withdrawn.");
        withdraw(f, "by the user");
    } else {
        if (!f->approved) {
            snprintf(err, err_cap, "It needs your approval first");
            return -1;
        }
        if (!run_standing(f, "the user asked for it")) {
            snprintf(err, err_cap, "%s", f->run ? "It is running already" : f->status[0] ? f->status : "Other agents are running; try again");
            return -1;
        }
    }
    snprintf(result, cap, "{\"ok\":true}");
    return 0;
}

/* ---- The daemon ---- */

/* Helpers without anyone to work for are ended, so that their slots can be used again */
static void check_runs(void) {
    static agent_info_t a;
    uint64_t now = now_ms();
    for (int i = 0; i < MAX_RUNS; i++) {
        run_t* r = &s_runs[i];
        if (r->state == RUNNING) {
            bool wanted = !r->helper || (agent_is(r->caller, &a) && a.usage.procs_count > 0);
            if (read_run(r)) end_run(r, DONE, NULL);
            else if (!wanted) end_run(r, STOPPED, "The agent it worked for has ended.");
            else if (now - r->started > RUN_SECS * 1000ULL) end_run(r, STOPPED, "Stopped after 10 minutes.");
        }
        if (r->state == 0) continue;
        if (r->state != RUNNING || (r->waiting && now >= r->wait_until)) answer_wait(r);
        if (r->helper && r->state != RUNNING && (now - r->ended > RESULT_SECS * 1000ULL || !agent_is(r->caller, &a))) r->state = 0;
    }
    for (int i = 0; i < STANDING_MAX; i++) {
        agent_file_t* f = &s_files[i];
        if (!f->run) continue;
        if (f->run->state != RUNNING) {
            finish_standing(f);
        } else if (f->run_base + run_tokens(f->run) != f->used_tokens) {
            f->used_tokens = f->run_base + run_tokens(f->run); /* survives a crash or power loss */
            save_day(f);
        }
    }
}

/* Helpers whose creator is gone and that agentd does not know. At the start that includes
 * everything a previous agentd was running. */
static void end_strays(bool at_start) {
    static agent_info_t a;
    for (int id = 1; id <= MAX_AGENTS; id++) {
        bool known = false;
        if (agent_info(id, &a) != 0 || a.state == AGENT_STATE_KILLED || a.state == AGENT_STATE_UNUSED) continue;
        for (int i = 0; i < MAX_RUNS; i++) known |= s_runs[i].state == RUNNING && who_same(s_runs[i].who, who_of(&a));
        bool ours = a.parent_agent_id > 0 || (at_start && strncmp(a.principal, "standing/", 9) == 0);
        if (known || !ours || (kill(a.owner_pid, 0) == 0 || errno != ESRCH)) continue;
        if (at_start || a.usage.procs_count == 0) agent_kill(id);
    }
}

#define S_SPAWN "{\"type\":\"object\",\"properties\":{" \
    "\"goal\":{\"type\":\"string\",\"description\":\"The complete task. The helper knows nothing else\"}," \
    "\"name\":{\"type\":\"string\"}," \
    "\"read\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Folders it may read. Default: yours\"}," \
    "\"write\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Folders it may change. Default: none\"}," \
    "\"tokens\":{\"type\":\"integer\",\"description\":\"Its share of your token budget\"}," \
    "\"helpers\":{\"type\":\"boolean\",\"description\":\"It may start helpers too\"}},\"required\":[\"goal\"]}"
#define S_HELPER "{\"type\":\"object\",\"properties\":{\"helper\":{\"type\":\"integer\"}},\"required\":[\"helper\"]}"
#define S_WAIT "{\"type\":\"object\",\"properties\":{\"helper\":{\"type\":\"integer\"}," \
    "\"seconds\":{\"type\":\"integer\",\"description\":\"At most 35\"}},\"required\":[\"helper\"]}"
#define S_NAME "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}"
#define S_NONE "{\"type\":\"object\",\"properties\":{}}"

static int daemon_main(void) {
    static const struct {
        const char* name;
        const char* desc;
        const char* schema;
        bool sensitive;
        intent_skill_handler_t fn;
        void* arg;
    } skills[] = {
        { "agent.spawn", "Start a helper agent for part of your task. Returns its number", S_SPAWN, false, on_spawn, NULL },
        { "agent.wait", "Wait until a helper is finished and get its result", S_WAIT, false, on_result, "wait" },
        { "agent.result", "State or result of a helper, without waiting", S_HELPER, false, on_result, NULL },
        { "standing.list", "Standing agents", S_NONE, false, on_list, NULL },
        { "standing.approve", "Let a standing agent run by itself", S_NAME, true, on_control, NULL },
        { "standing.deny", "Withdraw an approval", S_NAME, false, on_control, NULL },
        { "standing.run", "Run a standing agent now", S_NAME, false, on_control, NULL },
    };
    signal(SIGPIPE, SIG_IGN);
    standing_dirs();
    for (int i = 0; i < 100 && s_bus < 0; i++) {
        s_bus = intent_connect();
        if (s_bus < 0) usleep(100000);
    }
    if (s_bus < 0) return 1;
    end_strays(true);
    scan_files(); /* so that the first question about them gets a full answer */
    for (size_t i = 0; i < sizeof(skills) / sizeof(skills[0]); i++)
        if (intent_register_skill(s_bus, skills[i].name, skills[i].desc, skills[i].schema, NULL, skills[i].sensitive,
                                  skills[i].fn, skills[i].arg) != 0) return 1; /* init restarts us */

    while (intent_pending() > 0) intent_serve_one(s_bus, 0);
    uint64_t scanned = 0;
    for (;;) {
        struct pollfd fds[MAX_RUNS + 1] = { { .fd = s_bus, .events = POLLIN } };
        int n = 1;
        for (int i = 0; i < MAX_RUNS; i++)
            if (s_runs[i].state == RUNNING) fds[n++] = (struct pollfd){ .fd = s_runs[i].fd, .events = POLLIN };
        if (poll(fds, (nfds_t)n, n > 1 ? 500 : SCAN_MS) < 0 && errno != EINTR) return 1;
        if (fds[0].revents && intent_serve_one(s_bus, 0) == -1) return 1;
        check_runs();
        if (now_ms() - scanned < SCAN_MS) continue;
        scanned = now_ms();
        scan_files();
        for (int i = 0; i < STANDING_MAX; i++) if (s_files[i].used) check_schedule(&s_files[i]);
        end_strays(false);
    }
}

/* ---- The command ---- */

/* Text from files and models must not send control codes to the terminal */
static void print_clean(const char* text) {
    for (; *text; text++) {
        unsigned char c = (unsigned char)*text;
        if (c >= 0x20 ? c != 0x7F : (c == '\n' || c == '\t')) putchar(c);
    }
}

static int call(const char* skill, const char* args, char* out, size_t cap) {
    int bus = intent_connect();
    snprintf(out, cap, "agentd is not running");
    int rc = bus < 0 ? -1 : intent_call(bus, skill, args, out, cap, 40000);
    if (bus >= 0) intent_close(bus);
    return rc;
}

static int cmd_list(void) {
    static char out[INTENT_MAX_MSG_LEN];
    static json_doc_t doc;
    if (call("standing.list", "{}", out, sizeof(out)) != 0 || json_parse(&doc, out, strlen(out)) != JSON_ERR_OK) {
        fprintf(stderr, "agentd: %s\n", out);
        return 1;
    }
    const json_val_t* arr = json_obj_get_arr(doc.root, "agents");
    if (!arr || !arr->u.arr.head) printf("No standing agents. Describe one in " STANDING_DIR "/<name>.agent\n");
    for (const json_val_t* it = arr ? arr->u.arr.head : NULL; it; it = it->next) {
        const char* keys[] = { "error", "when", "read", "write", "last" };
        const char* labels[] = { "error", "when", "may read", "may change", "last run" };
        int tokens = 0, used = 0;
        printf("%s: %s\n", json_obj_get_str(it, "name"), json_obj_get_str(it, "state"));
        for (int i = 0; i < 5; i++) {
            const char* v = json_obj_get_str(it, keys[i]);
            if (!v || !v[0]) continue;
            printf("  %-11s ", labels[i]);
            print_clean(v);
            putchar('\n');
        }
        if (json_obj_get_int(it, "tokens", &tokens) == 0 && json_obj_get_int(it, "used", &used) == 0)
            printf("  %-11s %d of %d today\n", "tokens", used, tokens);
    }
    return 0;
}

static int cmd_approve(const char* name) {
    static char text[STANDING_FILE_MAX + 1], t[600];
    static standing_t s;
    char hash[65], line[16];
    if (standing_load(name, text, sizeof(text), hash) < 0) {
        fprintf(stderr, "agentd: cannot read " STANDING_DIR "/%s.agent\n", name);
        return 1;
    }
    standing_parse(name, text, &s);
    if (s.error[0]) {
        fprintf(stderr, "agentd: %s\n", s.error);
        return 1;
    }
    printf("%s will work by itself, without asking you:\n  goal        ", name);
    print_clean(s.goal);
    standing_when(&s, t, sizeof(t));
    printf("\n  when        ");
    print_clean(t);
    standing_rules(s.read, s.num_read, t, sizeof(t));
    printf("\n  may read    ");
    print_clean(t);
    standing_rules(s.write, s.num_write, t, sizeof(t));
    printf("\n  may change  ");
    print_clean(t);
    printf("\n  tokens      %u a day\nWhat it reads is sent to the connected model. Approve this? [y/N] ", (unsigned)s.tokens);
    fflush(stdout);
    if (!fgets(line, sizeof(line), stdin) || (line[0] != 'y' && line[0] != 'Y')) {
        printf("Not approved.\n");
        return 1;
    }
    /* The kernel refuses this write in every agent, so an agent that runs this command gets nowhere */
    if (!standing_approve(name, hash)) {
        fprintf(stderr, "agentd: cannot record the approval: %s\n", strerror(errno));
        return 1;
    }
    printf("Approved. Any change to the file withdraws this.\n");
    return 0;
}

static int cmd_log(const char* name) {
    static char text[RESULT_MAX + 512];
    char path[96];
    standing_file(path, sizeof(path), name, "out");
    if (standing_read(path, text, sizeof(text)) < 0) {
        printf("%s has not run yet.\n", name);
        return 1;
    }
    print_clean(text);
    putchar('\n');
    return 0;
}

int main(int argc, char** argv) {
    const char* cmd = argc > 1 ? argv[1] : "";
    static char out[1024];
    char args[64], file[STANDING_NAME + 8], name[STANDING_NAME + 1];
    if (strcmp(cmd, "--daemon") == 0) return daemon_main();
    if (strcmp(cmd, "list") == 0) return cmd_list();
    if (argc == 3) {
        snprintf(file, sizeof(file), "%s.agent", argv[2]);
        if (strlen(argv[2]) > STANDING_NAME || !standing_name(file, name)) {
            fprintf(stderr, "agentd: names have up to %d small letters, digits and -\n", STANDING_NAME);
            return 2;
        }
        snprintf(args, sizeof(args), "{\"name\":\"%s\"}", name);
        if (strcmp(cmd, "approve") == 0) return cmd_approve(name);
        if (strcmp(cmd, "log") == 0) return cmd_log(name);
        if (strcmp(cmd, "deny") == 0 || strcmp(cmd, "run") == 0) {
            int rc = call(cmd[0] == 'd' ? "standing.deny" : "standing.run", args, out, sizeof(out));
            if (rc != 0) fprintf(stderr, "agentd: %s\n", out);
            else printf(cmd[0] == 'd' ? "The approval is withdrawn.\n" : "Started. See: agentd log %s\n", name);
            return rc != 0;
        }
    }
    printf("Usage: agentd list | approve <name> | deny <name> | run <name> | log <name>\n"
           "Standing agents are described in " STANDING_DIR "/<name>.agent, see docs/agentic.md.\n");
    return 2;
}
