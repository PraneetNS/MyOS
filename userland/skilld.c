/*
 * skilld - built-in system skills on the Intent Bus.
 *
 * Agents see these as tools as soon as the system boots. skilld runs
 * unconfined, so it never touches a file on an agent's behalf itself. Every
 * call runs in a forked child that first attaches to the caller's agent. The
 * kernel then applies the caller's own capabilities, syscall profile and audit
 * trail, and skilld cannot be talked into reading what the caller may not.
 *
 * Calls that change files are recorded first, see include/undo_store.h, so that
 * the user can take them back with undoctl or in the Assistant window.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <agent.h>
#include <intent.h>
#include <json.h>
#include "include/apps.h"
#include "include/undo_store.h"

#define OP_TIMEOUT_MS 4000 /* below the bus default of 5 s */
#define READ_MAX      8000
#define LIST_MAX      200
#define PROC_MAX      64

/* Runs in the child, already confined. Returns 0, or -1 with a message in err. */
typedef int (*skill_op_t)(const json_val_t* args, json_buf_t* out, char* err, size_t err_cap);

#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
int clock_gettime(clockid_t clk, struct timespec* ts);
#endif

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static const char* arg_named(const json_val_t* args, const char* key, char* err, size_t cap) {
    const char* path = json_obj_get_str(args, key);
    if (!path || path[0] != '/') {
        snprintf(err, cap, "'%s' must be an absolute path such as /home/notes.txt", key);
        return NULL;
    }
    return path;
}

static const char* arg_path(const json_val_t* args, char* err, size_t cap) {
    return arg_named(args, "path", err, cap);
}

/* Set in the child of a call that changes files: skilld waits for the announcement on the
 * first and allows the change on the second, once it can be undone. */
static int s_tell = -1, s_go = -1;
static int s_bus_fd = -1;

/* Tell skilld what is about to change. fd is the open file, or -1 when there is none yet.
 * False means that it must not happen; skilld already has the reason. */
static bool announce(int fd) {
    if (s_tell < 0) return true; /* called by the user, not by an agent */
    undo_probe_t probe;
    struct stat st;
    char go = 'n';
    memset(&probe, 0, sizeof(probe));
    if (fd >= 0 && fstat(fd, &st) == 0) {
        probe.exists = 1;
        probe.ino = st.st_ino;
        probe.size = (uint32_t)st.st_size;
    }
    return undo_io(s_tell, "?", 1, true) && undo_io(s_tell, &probe, sizeof(probe), true) &&
           undo_io(s_go, &go, 1, false) && go == 'y';
}

/* Open an existing plain file for writing, which also proves that the caller may change it.
 * Returns -1 with errno, ENOENT included. */
static int open_to_change(const char* path, int flags) {
    struct stat st;
    int fd = open(path, O_WRONLY | flags);
    if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    return fd;
}

static int fail_errno(char* err, size_t cap, const char* what, const char* path) {
    snprintf(err, cap, "Cannot %s '%s': %s", what, path, strerror(errno));
    return -1;
}

static int op_list(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    const char* path = arg_path(args, err, cap);
    if (!path) return -1;
    DIR* dir = opendir(path);
    if (!dir) return fail_errno(err, cap, "open directory", path);

    int count = 0;
    bool more = false;
    json_buf_obj_start(out);
    json_buf_obj_key(out, "entries");
    json_buf_arr_start(out);
    struct dirent* de;
    while ((de = readdir(dir)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (count == LIST_MAX) {
            more = true;
            break;
        }
        char full[512], shown[300];
        struct stat st;
        snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
        bool is_dir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
        snprintf(shown, sizeof(shown), "%s%s", de->d_name, is_dir ? "/" : "");
        json_buf_append_str(out, shown);
        count++;
    }
    closedir(dir);
    json_buf_arr_end(out);
    json_buf_obj_key(out, "truncated");
    json_buf_append_bool(out, more);
    json_buf_obj_end(out);
    return 0;
}

static int op_read(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    const char* path = arg_path(args, err, cap);
    if (!path) return -1;
    int offset = 0;
    json_obj_get_int(args, "offset", &offset);
    if (offset < 0) offset = 0;

    int fd = open(path, O_RDONLY);
    if (fd < 0) return fail_errno(err, cap, "open", path);
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
        close(fd);
        snprintf(err, cap, "'%s' is a directory; use fs.list", path);
        return -1;
    }
    static char buf[READ_MAX + 1];
    if (offset > 0 && lseek(fd, offset, SEEK_SET) < 0) {
        close(fd);
        return fail_errno(err, cap, "seek in", path);
    }
    size_t got = 0;
    while (got < sizeof(buf)) {
        ssize_t n = read(fd, buf + got, sizeof(buf) - got);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            close(fd);
            return fail_errno(err, cap, "read", path);
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (memchr(buf, '\0', got)) {
        snprintf(err, cap, "'%s' is a binary file", path);
        return -1;
    }
    bool more = got > READ_MAX;
    if (more) got = READ_MAX;

    json_buf_obj_start(out);
    json_buf_obj_key(out, "content");
    json_buf_append_str_n(out, buf, got);
    json_buf_obj_key(out, "more");
    json_buf_append_bool(out, more);
    if (more) {
        json_buf_obj_key(out, "next_offset");
        json_buf_append_int(out, offset + (int)got);
    }
    json_buf_obj_end(out);
    return 0;
}

static int op_write(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    const char* path = arg_path(args, err, cap);
    if (!path) return -1;
    const json_val_t* content = json_obj_get(args, "content");
    if (!content || content->type != JSON_TYPE_STRING) {
        snprintf(err, cap, "'content' must be a string");
        return -1;
    }
    const char* mode = json_obj_get_str(args, "mode");
    if (!mode) mode = "create";
    bool create = strcmp(mode, "create") == 0, append = strcmp(mode, "append") == 0;
    if (!create && !append && strcmp(mode, "overwrite") != 0) {
        snprintf(err, cap, "'mode' must be create, overwrite or append");
        return -1;
    }

    int fd = create ? -1 : open_to_change(path, append ? O_APPEND : 0);
    if (fd < 0 && !create && errno != ENOENT) return fail_errno(err, cap, "write", path);
    if (!announce(fd)) return -1;
    if (fd < 0) fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    else if (!append && ftruncate(fd, 0) != 0) {
        fail_errno(err, cap, "write", path);
        close(fd);
        return -1;
    }
    if (fd < 0 && errno == EEXIST) {
        snprintf(err, cap, "'%s' already exists; set mode to overwrite or append", path);
        return -1;
    }
    if (fd < 0) return fail_errno(err, cap, "write", path);
    size_t done = 0;
    while (done < content->u.str.len) {
        ssize_t n = write(fd, content->u.str.ptr + done, content->u.str.len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            fail_errno(err, cap, "write", path);
            close(fd);
            return -1;
        }
        done += (size_t)n;
    }
    if (close(fd) != 0) return fail_errno(err, cap, "write", path);

    json_buf_obj_start(out);
    json_buf_obj_key(out, "written");
    json_buf_append_int(out, (int64_t)done);
    json_buf_obj_key(out, "path");
    json_buf_append_str(out, path);
    json_buf_obj_end(out);
    return 0;
}

static int op_mkdir(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    const char* path = arg_path(args, err, cap);
    if (!path) return -1;
    if (!announce(-1)) return -1;
    if (mkdir(path, 0755) != 0) return fail_errno(err, cap, "create directory", path);
    json_buf_append_raw(out, "{\"created\":true}", 16);
    return 0;
}

static int op_delete(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    const char* path = arg_path(args, err, cap);
    if (!path) return -1;
    int fd = open_to_change(path, O_NOFOLLOW);
    if (fd < 0) return fail_errno(err, cap, "delete", path);
    bool ok = announce(fd);
    close(fd);
    if (!ok) return -1;
    if (unlink(path) != 0) return fail_errno(err, cap, "delete", path);
    json_buf_append_raw(out, "{\"deleted\":true}", 16);
    return 0;
}

/* Moves one file. Never replaces another one, and needs the right to read it: a move into
 * a readable folder would otherwise reveal it. */
static int op_move(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    const char* from = arg_named(args, "from", err, cap);
    const char* to = from ? arg_named(args, "to", err, cap) : NULL;
    if (!to) return -1;
    int fd = open_to_change(from, O_NOFOLLOW);
    if (fd < 0) return fail_errno(err, cap, "move", from);
    bool ok = false;
    int there;
    if (access(from, R_OK) != 0) {
        fail_errno(err, cap, "read", from);
    } else if ((there = open(to, O_WRONLY | O_NOFOLLOW)) >= 0 || (errno != ENOENT && errno != EACCES)) {
        if (there >= 0) close(there);
        snprintf(err, cap, "'%s' already exists", to);
    } else if (errno == EACCES) {
        fail_errno(err, cap, "move to", to);
    } else {
        ok = announce(fd);
    }
    close(fd);
    if (!ok) return -1;
    if (rename(from, to) != 0) return fail_errno(err, cap, "move", from);
    json_buf_append_raw(out, "{\"moved\":true}", 14);
    return 0;
}

/* Reads a small text file into buf. Returns false when it cannot be read. */
static bool slurp(const char* path, char* buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0) return false;
    buf[n] = '\0';
    return true;
}

static int op_meminfo(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    (void)args;
    char text[1024];
    if (!slurp("/proc/meminfo", text, sizeof(text))) return fail_errno(err, cap, "read", "/proc/meminfo");
    json_buf_obj_start(out);
    json_buf_obj_key(out, "meminfo");
    json_buf_append_str(out, text);
    json_buf_obj_end(out);
    return 0;
}

static int op_time(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    (void)args; (void)err; (void)cap;
    char text[64];
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S UTC", &tm);
    json_buf_obj_start(out);
    json_buf_obj_key(out, "time");
    json_buf_append_str(out, text);
    json_buf_obj_key(out, "weekday");
    strftime(text, sizeof(text), "%A", &tm);
    json_buf_append_str(out, text);
    json_buf_obj_key(out, "uptime_seconds");
    json_buf_append_int(out, (int64_t)(now_ms() / 1000));
    json_buf_obj_end(out);
    return 0;
}

/* Value of "Key:\tvalue\n" in a /proc status text */
static void status_field(const char* text, const char* key, char* val, size_t cap) {
    val[0] = '\0';
    size_t klen = strlen(key);
    for (const char* line = text; line && *line; line = strchr(line, '\n'), line = line ? line + 1 : NULL) {
        if (strncmp(line, key, klen) != 0 || line[klen] != ':') continue;
        const char* v = line + klen + 1;
        while (*v == ' ' || *v == '\t') v++;
        size_t n = strcspn(v, "\n");
        if (n >= cap) n = cap - 1;
        memcpy(val, v, n);
        val[n] = '\0';
        return;
    }
}

static int op_processes(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    (void)args;
    DIR* dir = opendir("/proc");
    if (!dir) return fail_errno(err, cap, "open directory", "/proc");
    int count = 0;
    json_buf_obj_start(out);
    json_buf_obj_key(out, "processes");
    json_buf_arr_start(out);
    struct dirent* de;
    while ((de = readdir(dir)) != NULL && count < PROC_MAX) {
        int pid = atoi(de->d_name);
        if (pid <= 0) continue;
        char path[64], text[1024], v[64];
        snprintf(path, sizeof(path), "/proc/%d/status", pid);
        if (!slurp(path, text, sizeof(text))) continue; /* it exited meanwhile */
        json_buf_obj_start(out);
        json_buf_obj_key(out, "pid");
        json_buf_append_int(out, pid);
        status_field(text, "Name", v, sizeof(v));
        json_buf_obj_key(out, "name");
        json_buf_append_str(out, v);
        status_field(text, "State", v, sizeof(v));
        json_buf_obj_key(out, "state");
        json_buf_append_str(out, v);
        status_field(text, "VmPages", v, sizeof(v));
        json_buf_obj_key(out, "memory_kb");
        json_buf_append_int(out, atoi(v) * 4);
        status_field(text, "Ticks", v, sizeof(v));
        json_buf_obj_key(out, "cpu_ticks");
        json_buf_append_int(out, atoi(v));
        json_buf_obj_end(out);
        count++;
    }
    closedir(dir);
    json_buf_arr_end(out);
    json_buf_obj_end(out);
    return 0;
}

static int op_app_list(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    (void)args; (void)err; (void)cap;
    static app_t list[APPS_MAX];
    int n = apps_load(list, APPS_MAX);
    json_buf_obj_start(out);
    json_buf_obj_key(out, "apps");
    json_buf_arr_start(out);
    for (int i = 0; i < n; i++) {
        json_buf_obj_start(out);
        json_buf_obj_key(out, "id");
        json_buf_append_str(out, list[i].id);
        json_buf_obj_key(out, "name");
        json_buf_append_str(out, list[i].name);
        json_buf_obj_key(out, "about");
        json_buf_append_str(out, list[i].about);
        json_buf_obj_end(out);
    }
    json_buf_arr_end(out);
    json_buf_obj_end(out);
    return 0;
}

/* Only opens the window. The app keeps its own rights and the agent gains no control over it. */
static int op_app_open(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    const char* id = json_obj_get_str(args, "id");
    app_t a;
    if (!id || !app_find(id, &a)) {
        snprintf(err, cap, "No such app. Use app.list to see the ids");
        return -1;
    }
    if (access("/run/display.sock", F_OK) != 0) {
        snprintf(err, cap, "The desktop is not running");
        return -1;
    }
    if (!app_launch(&a)) return fail_errno(err, cap, "start", a.name);
    json_buf_append_raw(out, "{\"opened\":true}", 15);
    return 0;
}

/* ---- Undo. These run in skilld itself and never in the name of an agent. ---- */

static const char* change_name(uint32_t op) {
    static const char* names[] = { "?", "created", "changed", "deleted", "moved", "made folder" };
    return names[op <= UNDO_MKDIR ? op : 0];
}

static bool can_undo(const undo_rec_t* r) {
    if (r->state != UNDO_DONE && r->state != UNDO_PENDING) return false;
    return (r->op != UNDO_WRITE && r->op != UNDO_DELETE) || r->stored == r->before.size;
}

/* Newest first. team or agent limits the list to one run of an agent. */
static void list_changes(const who_t* team, const who_t* agent, uint32_t boot,
                         uint32_t before, bool open_only, json_buf_t* out) {
    static undo_rec_t r;
    bool more = false;
    uint32_t last = before;
    json_buf_obj_start(out);
    json_buf_obj_key(out, "changes");
    json_buf_arr_start(out);
    for (;;) {
        int slot = -1;
        for (int i = 0; i < UNDO_RECS; i++) {
            const undo_key_t* k = &s_undo[i];
            if (k->state == UNDO_FREE || k->seq >= last || (slot >= 0 && k->seq < s_undo[slot].seq)) continue;
            if (open_only && k->state == UNDO_REVERTED) continue;
            if (team && !(k->boot == boot && who_same(k->team, *team))) continue;
            if (agent && !(k->boot == boot && who_same(k->agent, *agent))) continue;
            slot = i;
        }
        if (slot < 0) break;
        if (out->len > 20000) { /* the reply must fit in one bus message; the caller asks again */
            more = true;
            break;
        }
        last = s_undo[slot].seq;
        if (!undo_load(slot, &r)) continue;
        char text[32];
        time_t when = (time_t)r.when;
        struct tm tm;
        gmtime_r(&when, &tm);
        strftime(text, sizeof(text), "%Y-%m-%d %H:%M UTC", &tm);
        json_buf_obj_start(out);
        json_buf_obj_key(out, "id");
        json_buf_append_int(out, r.seq);
        json_buf_obj_key(out, "agent");
        json_buf_append_int(out, r.agent.id);
        json_buf_obj_key(out, "name");
        json_buf_append_str(out, r.name);
        json_buf_obj_key(out, "change");
        json_buf_append_str(out, change_name(r.op));
        json_buf_obj_key(out, "path");
        json_buf_append_str(out, r.path);
        if (r.op == UNDO_MOVE) {
            json_buf_obj_key(out, "to");
            json_buf_append_str(out, r.to);
        }
        json_buf_obj_key(out, "time");
        json_buf_append_str(out, text);
        json_buf_obj_key(out, "state");
        json_buf_append_str(out, r.state == UNDO_DONE ? "done" : r.state == UNDO_PENDING ? "interrupted" : "undone");
        json_buf_obj_key(out, "can_undo");
        json_buf_append_bool(out, can_undo(&r));
        json_buf_obj_end(out);
    }
    json_buf_arr_end(out);
    json_buf_obj_key(out, "more");
    json_buf_append_bool(out, more);
    json_buf_obj_end(out);
}

static int sys_history(int caller, const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    static undo_rec_t me;
    int before = 0;
    json_obj_get_int(args, "before", &before);
    if (caller > 0 && !undo_identify(caller, &me)) {
        snprintf(err, cap, "The calling agent is not running");
        return -1;
    }
    /* An agent sees its own team's changes only; other names are not its business */
    list_changes(caller > 0 ? &me.team : NULL, NULL, s_undo_boot, before > 0 ? (uint32_t)before : UINT32_MAX, false, out);
    return 0;
}

static bool only_user(int caller, const char* what, char* err, size_t cap) {
    if (caller == 0) return true;
    char detail[64];
    snprintf(detail, sizeof(detail), "denied %s by agent", what);
    audit_append(caller, AUDIT_EVENT_BUS_DENIED, detail);
    snprintf(err, cap, "Only the user can do this");
    return false;
}

/* args: agent (a kernel agent id) or nothing for the last agent that changed something.
 * owner, the pid of agentrun, is given by programs that know which run they mean. */
static int sys_undo_list(int caller, const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    int agent = 0, owner = 0, before = 0, like = 0;
    bool all = false;
    if (!only_user(caller, "undo.list", err, cap)) return -1;
    json_obj_get_int(args, "agent", &agent);
    json_obj_get_int(args, "owner", &owner);
    json_obj_get_int(args, "before", &before);
    json_obj_get_int(args, "like", &like); /* the team that made this change */
    json_obj_get_bool(args, "all", &all);
    uint32_t from = before > 0 ? (uint32_t)before : UINT32_MAX;
    if (all) {
        list_changes(NULL, NULL, 0, from, false, out);
        return 0;
    }
    int hit = -1;
    bool as_team = true;
    for (int i = 0; i < UNDO_RECS; i++) {
        const undo_key_t* k = &s_undo[i];
        if (k->state == UNDO_FREE || k->team.id == 0 || (hit >= 0 && k->seq < s_undo[hit].seq)) continue;
        bool team = like != 0 ? k->seq == (uint32_t)like : agent == 0 ? k->state != UNDO_REVERTED : k->team.id == agent && (owner == 0 || k->team.owner == owner);
        bool one = agent != 0 && k->agent.id == agent && (owner == 0 || k->agent.owner == owner);
        if (!team && !one) continue;
        hit = i;
        as_team = team;
    }
    if (hit < 0) {
        json_buf_append_raw(out, "{\"changes\":[],\"more\":false}", 28);
        return 0;
    }
    undo_key_t k = s_undo[hit];
    list_changes(as_team ? &k.team : NULL, as_team ? NULL : &k.agent, k.boot, from, true, out);
    return 0;
}

/* The file work of an undo, inside a sandbox that reaches exactly as far as the agent's own
 * did. A folder that was swapped for a link to a system folder thus leads nowhere. */
static int undo_in_sandbox(const undo_rec_t* r, int data_fd, char* err, size_t cap) {
    static agent_caps_t caps;
    agent_budget_t budget;
    static char buf[16384];
    int p[2];
    memset(&caps, 0, sizeof(caps));
    memset(&budget, 0, sizeof(budget));
    caps.mask = CAP_FS_READ | CAP_FS_WRITE;
    caps.num_fs_read = caps.num_fs_write = r->num_write;
    memcpy(caps.fs_read, r->write, sizeof(r->write));
    memcpy(caps.fs_write, r->write, sizeof(r->write));
    caps.syscall_profile = AGENT_SC_PROFILE_NO_NETWORK;
    int box = agent_create("undo", &caps, &budget);
    if (box <= 0 || pipe(p) != 0) {
        if (box > 0) agent_kill(box);
        snprintf(err, cap, "No free agent slot to undo this in");
        return -1;
    }
    agent_resume(box); /* the user undoes this, so it also works during an emergency stop */
    pid_t pid = fork();
    if (pid == 0) {
        close(p[1]);
        close(s_bus_fd);
        close(s_undo_fd);
        if (data_fd >= 0) close(data_fd);
        if (agent_attach(box) != 0) _exit(EPERM);
        int rc = 0;
        if (r->op == UNDO_CREATE) rc = unlink(r->path);
        else if (r->op == UNDO_MKDIR) rc = rmdir(r->path);
        else if (r->op == UNDO_MOVE) rc = rename(r->to, r->path);
        else {
            int fd = open(r->path, O_WRONLY | O_CREAT, 0644);
            rc = fd < 0 ? -1 : ftruncate(fd, 0);
            uint32_t left = r->stored;
            while (rc == 0 && left > 0) {
                size_t n = left < sizeof(buf) ? left : sizeof(buf);
                if (!undo_io(p[0], buf, n, false) || !undo_io(fd, buf, n, true)) rc = -1;
                left -= (uint32_t)n;
            }
            if (rc == 0) rc = fsync(fd);
        }
        _exit(rc == 0 ? 0 : errno > 0 && errno < 256 ? errno : EIO);
    }
    close(p[0]);
    ssize_t n;
    while (pid > 0 && data_fd >= 0 && (n = read(data_fd, buf, sizeof(buf))) > 0)
        if (!undo_io(p[1], buf, (size_t)n, true)) break;
    close(p[1]);
    int st = 0;
    while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
    agent_kill(box);
    if (pid > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0) return 0;
    snprintf(err, cap, "Cannot restore '%s': %s", r->path, pid > 0 && WIFEXITED(st) ? strerror(WEXITSTATUS(st)) : "stopped");
    return -1;
}

static int sys_undo_apply(int caller, const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    static undo_rec_t r, kept;
    undo_sum_t cur;
    struct stat st;
    int id = 0;
    bool force = false;
    if (!only_user(caller, "undo.apply", err, cap)) return -1;
    json_obj_get_int(args, "id", &id);
    json_obj_get_bool(args, "force", &force);
    int slot = undo_find((uint32_t)id);
    if (id <= 0 || slot < 0 || !undo_load(slot, &r)) {
        snprintf(err, cap, "No such change");
        return -1;
    }
    if (r.state == UNDO_REVERTED) {
        snprintf(err, cap, "Already undone");
        return -1;
    }
    if (!can_undo(&r)) {
        snprintf(err, cap, "'%s' was too large to keep a copy of", r.path);
        return -1;
    }

    /* Is everything still as the agent left it? */
    bool content = r.op == UNDO_WRITE || r.op == UNDO_DELETE;
    bool as_left = false, already = false;
    int now = r.op == UNDO_MKDIR ? 1 : undo_sum(r.op == UNDO_MOVE ? r.to : r.path, &cur);
    if (r.op == UNDO_CREATE) {
        already = now == 0;
        as_left = now == 1 && r.state == UNDO_DONE && undo_sum_eq(&cur, &r.after);
    } else if (r.op == UNDO_DELETE) {
        already = now == 1 && undo_sum_eq(&cur, &r.before);
        as_left = now == 0;
    } else if (r.op == UNDO_WRITE) {
        already = now == 1 && undo_sum_eq(&cur, &r.before);
        as_left = now == 1 && r.state == UNDO_DONE && undo_sum_eq(&cur, &r.after);
    } else if (r.op == UNDO_MOVE) {
        if (now != 1 || !undo_gone(r.path)) {
            snprintf(err, cap, now != 1 ? "'%s' is no longer there" : "Its old place is taken: %s", now != 1 ? r.to : r.path);
            return -1;
        }
        as_left = undo_sum_eq(&cur, &r.before);
    } else {
        already = undo_gone(r.path);
        as_left = true; /* rmdir refuses a folder that is not empty */
    }
    if (now < 0) {
        snprintf(err, cap, "'%s' cannot be read, or is not a file any more", r.path);
        return -1;
    }
    if (!already && !as_left && !force) {
        snprintf(err, cap, "'%s' has changed since then; nothing was done to it", r.op == UNDO_MOVE ? r.to : r.path);
        return -1;
    }

    /* Forced over newer content: keep that too, so this can be undone in turn */
    int keep = -1;
    if (!already && !as_left && r.op != UNDO_MOVE && now == 1) {
        undo_probe_t probe = { 1, cur.size, 0 };
        if (stat(r.path, &st) == 0) probe.ino = st.st_ino;
        kept = r;
        kept.op = content ? UNDO_WRITE : UNDO_DELETE;
        kept.agent = kept.team = (who_t){ 0, 0 };
        kept.boot = s_undo_boot;
        memset(&kept.after, 0, sizeof(kept.after));
        snprintf(kept.name, sizeof(kept.name), "undo --force");
        if (cur.size > UNDO_FILE_MAX) {
            snprintf(err, cap, "'%s' has changed and is now too large to keep a copy of", r.path);
            return -1;
        }
        keep = undo_begin(&kept, &probe, err, cap);
        if (keep < 0) return -1;
        slot = undo_find(r.seq); /* making room may have dropped old records */
        if (slot < 0) {
            snprintf(err, cap, "The undo store is full");
            return -1;
        }
    }

    if (!already) {
        int data = -1;
        if (content) {
            char path[40];
            undo_sum_t have;
            undo_data_path(slot, path);
            if (undo_sum(path, &have) != 1 || !undo_sum_eq(&have, &r.before) || (data = open(path, O_RDONLY)) < 0) {
                if (keep >= 0) undo_drop(keep);
                snprintf(err, cap, "The saved copy of '%s' is damaged", r.path);
                return -1;
            }
        }
        int rc = undo_in_sandbox(&r, data, err, cap);
        if (data >= 0) close(data);
        if (keep >= 0) undo_finish(keep, &kept);
        if (rc != 0) return -1;
    }
    char path[40], detail[64];
    r.state = UNDO_REVERTED;
    r.stored = 0;
    undo_save(slot, &r);
    undo_data_path(slot, path);
    unlink(path);
    snprintf(detail, sizeof(detail), "undo %d by user%s", id, force ? " (forced)" : "");
    audit_append(r.agent.id, AUDIT_EVENT_BUS_CALL, detail);
    json_buf_append_raw(out, already ? "{\"undone\":true,\"note\":\"it was already as before\"}" : "{\"undone\":true}",
                        already ? 51 : 15);
    return 0;
}

/* Forget everything. Frees the space, and nothing can be undone after it. */
static int sys_undo_clear(int caller, const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    (void)args;
    if (!only_user(caller, "undo.clear", err, cap)) return -1;
    for (int i = 0; i < UNDO_RECS; i++) if (s_undo[i].state != UNDO_FREE) undo_drop(i);
    json_buf_append_raw(out, "{\"cleared\":true}", 16);
    return 0;
}

typedef int (*system_op_t)(int caller, const json_val_t* args, json_buf_t* out, char* err, size_t cap);

typedef struct {
    const char* name;
    const char* desc;
    const char* schema;
    bool sensitive;      /* a person must approve each call */
    skill_op_t op;       /* runs in a child with the caller's rights */
    system_op_t system;  /* or runs here */
    uint32_t change;     /* UNDO_* when op changes files */
} skill_t;

/* Resolve "." and ".." the way the kernel does, so the undo record names one file only */
static bool plain_path(const char* in, char* out, size_t cap) {
    size_t n = 0;
    out[0] = '\0';
    while (*in) {
        while (*in == '/') in++;
        size_t len = strcspn(in, "/");
        if (len == 0) break;
        if (len == 2 && in[0] == '.' && in[1] == '.') {
            while (n > 0 && out[--n] != '/') { }
            out[n] = '\0';
        } else if (!(len == 1 && in[0] == '.')) {
            if (n + len + 2 > cap) return false;
            out[n++] = '/';
            memcpy(out + n, in, len);
            n += len;
            out[n] = '\0';
        }
        in += len;
    }
    return n > 0;
}

/* Fill in the record for this call. False when the arguments are no good; the child says why. */
static bool describe_change(const skill_t* sk, int caller, const char* args_json, undo_rec_t* r) {
    static json_doc_t doc;
    memset(r, 0, sizeof(*r));
    if (json_parse(&doc, args_json, strlen(args_json)) != JSON_ERR_OK) return false;
    r->op = sk->change;
    const char* path = json_obj_get_str(doc.root, r->op == UNDO_MOVE ? "from" : "path");
    const char* to = r->op == UNDO_MOVE ? json_obj_get_str(doc.root, "to") : "/x";
    return path && to && path[0] == '/' && to[0] == '/' && plain_path(path, r->path, sizeof(r->path)) &&
           plain_path(to, r->to, sizeof(r->to)) && undo_identify(caller, r);
}

/* Child: confine to the caller, run the op, send '+' result or '-' message. */
static void run_child(int wfd, int bus_fd, int caller, skill_op_t op, const char* args_json,
                      char* result, size_t cap) {
    close(bus_fd);
    close(s_undo_fd);
    char err[256] = "";
    json_buf_t out;
    json_buf_init(&out, result, cap);
    static json_doc_t doc;
    int rc = -1;
    bool as_system = op == op_app_list || op == op_app_open;
    if (caller > 0 && !as_system && agent_attach(caller) != 0) {
        snprintf(err, sizeof(err), "The calling agent is not running");
    } else if (json_parse(&doc, args_json, strlen(args_json)) != JSON_ERR_OK) {
        snprintf(err, sizeof(err), "Invalid JSON arguments");
    } else {
        rc = op(doc.root, &out, err, sizeof(err));
        if (rc == 0 && out.error) {
            rc = -1;
            snprintf(err, sizeof(err), "Result too large");
        }
    }
    const char* text = rc == 0 ? result : err;
    size_t len = strlen(text), done = 0;
    if (write(wfd, rc == 0 ? "+" : "-", 1) != 1) _exit(1);
    while (done < len) {
        ssize_t n = write(wfd, text + done, len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) _exit(1);
        done += (size_t)n;
    }
    _exit(0);
}

/* Read what the child sends until the deadline. Returns false when it had to be given up. */
static bool from_child(int fd, char* buf, size_t* got, size_t cap, size_t want, uint64_t deadline, bool* eof) {
    while (!*eof && *got < want && *got < cap) {
        uint64_t now = now_ms();
        if (now >= deadline) return false;
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, (int)(deadline - now)) <= 0) continue;
        ssize_t n = read(fd, buf + *got, (want < cap ? want : cap) - *got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) *eof = true;
        else *got += (size_t)n;
    }
    return true;
}

static int handle(const char* skill, const char* args_json, char* result, size_t result_cap,
                  char* err, size_t err_cap, void* udata) {
    (void)skill;
    const skill_t* sk = (const skill_t*)udata;
    int caller = intent_get_caller_agent();

    if (sk->system) {
        static json_doc_t doc;
        json_buf_t out;
        json_buf_init(&out, result, result_cap);
        if (json_parse(&doc, args_json, strlen(args_json)) != JSON_ERR_OK) {
            snprintf(err, err_cap, "Invalid JSON arguments");
            return -1;
        }
        if (sk->system(caller, doc.root, &out, err, err_cap) != 0) return -1;
        if (out.error) snprintf(err, err_cap, "Result too large");
        return out.error ? -1 : 0;
    }

    static undo_rec_t rec;
    bool record = sk->change != 0 && caller > 0;
    if (record && !describe_change(sk, caller, args_json, &rec)) {
        snprintf(err, err_cap, "Paths must be absolute, such as /home/notes.txt, and shorter than %d characters", UNDO_PATH);
        return -1;
    }

    int p[2], go[2] = { -1, -1 };
    if (pipe(p) != 0) {
        snprintf(err, err_cap, "Out of file descriptors");
        return -1;
    }
    if (record && pipe(go) != 0) {
        close(p[0]);
        close(p[1]);
        snprintf(err, err_cap, "Out of file descriptors");
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        if (record) close(go[0]);
        if (record) close(go[1]);
        snprintf(err, err_cap, "Out of processes");
        return -1;
    }
    if (pid == 0) {
        close(p[0]);
        if (record) {
            close(go[1]);
            s_tell = p[1];
            s_go = go[0];
        }
        run_child(p[1], s_bus_fd, caller, sk->op, args_json, result, result_cap);
    }
    close(p[1]);
    if (record) close(go[0]);

    uint64_t deadline = now_ms() + OP_TIMEOUT_MS;
    size_t got = 0;
    bool eof = false, in_time = true, refused = false;
    int slot = -1;
    if (record) {
        /* The child first shows that the caller may do this, and what file it found */
        undo_probe_t probe;
        in_time = from_child(p[0], result, &got, result_cap - 1, 1, deadline, &eof);
        if (got == 1 && result[0] == '?') {
            size_t have = 0;
            got = 0;
            in_time = from_child(p[0], (char*)&probe, &have, sizeof(probe), sizeof(probe), deadline, &eof);
            if (have == sizeof(probe)) {
                if (rec.op == UNDO_WRITE && !probe.exists) rec.op = UNDO_CREATE;
                slot = undo_begin(&rec, &probe, err, err_cap);
                refused = slot < 0;
                deadline = now_ms() + OP_TIMEOUT_MS; /* a slow disk is not the child's fault */
                undo_io(go[1], refused ? "n" : "y", 1, true);
            }
        }
        close(go[1]);
    }
    if (in_time) in_time = from_child(p[0], result, &got, result_cap - 1, result_cap - 1, deadline, &eof);
    close(p[0]);
    if (!eof) kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
    if (slot >= 0) undo_finish(slot, &rec);
    result[got] = '\0';
    if (refused) {
        result[0] = '\0';
        return -1;
    }

    bool clean = eof && got > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
    if (clean && result[0] == '+') {
        memmove(result, result + 1, got);
        return 0;
    }
    if (clean) snprintf(err, err_cap, "%s", result + 1);
    else snprintf(err, err_cap, eof ? "The operation was stopped" : "The operation timed out");
    result[0] = '\0';
    return -1;
}

#define PATH_PROP "\"path\":{\"type\":\"string\",\"description\":\"Absolute path\"}"
#define S_PATH "{\"type\":\"object\",\"properties\":{" PATH_PROP "},\"required\":[\"path\"]}"
#define S_APP "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}"
#define S_NONE "{\"type\":\"object\",\"properties\":{}}"
#define S_READ "{\"type\":\"object\",\"properties\":{" PATH_PROP \
               ",\"offset\":{\"type\":\"integer\",\"description\":\"Byte to start at\"}},\"required\":[\"path\"]}"
#define S_WRITE "{\"type\":\"object\",\"properties\":{" PATH_PROP ",\"content\":{\"type\":\"string\"}," \
                "\"mode\":{\"type\":\"string\",\"enum\":[\"create\",\"overwrite\",\"append\"]}}," \
                "\"required\":[\"path\",\"content\"]}"

#define S_MOVE "{\"type\":\"object\",\"properties\":{\"from\":{\"type\":\"string\"}," \
               "\"to\":{\"type\":\"string\",\"description\":\"New absolute path, file name included\"}}," \
               "\"required\":[\"from\",\"to\"]}"
#define S_HISTORY "{\"type\":\"object\",\"properties\":{\"before\":{\"type\":\"integer\"," \
                  "\"description\":\"Only changes with a smaller id\"}}}"

static const skill_t s_table[] = {
    { "fs.list", "List a directory. Subdirectories end with /", S_PATH, .op = op_list },
    { "fs.read", "Read a text file, up to 8000 bytes per call", S_READ, .op = op_read },
    { "fs.write", "Write a text file. mode defaults to create, which fails if the file exists", S_WRITE, .op = op_write, .change = UNDO_WRITE },
    { "fs.mkdir", "Create a directory", S_PATH, .op = op_mkdir, .change = UNDO_MKDIR },
    { "fs.move", "Move or rename one file. Never replaces another file", S_MOVE, .op = op_move, .change = UNDO_MOVE },
    { "fs.delete", "Delete a file. The user is asked to approve it", S_PATH, .sensitive = true, .op = op_delete, .change = UNDO_DELETE },
    { "fs.history", "Files you and your helpers changed, newest first. The user can undo them", S_HISTORY, .system = sys_history },
    { "undo.list", "Changes that the user can undo", S_NONE, .system = sys_undo_list },
    { "undo.apply", "Undo one change for the user", S_NONE, .system = sys_undo_apply },
    { "undo.clear", "Forget all recorded changes", S_NONE, .system = sys_undo_clear },
    { "sys.meminfo", "Memory statistics", S_NONE, .op = op_meminfo },
    { "sys.processes", "Running processes with memory and CPU use", S_NONE, .op = op_processes },
    { "app.list", "Apps that can be opened on the desktop", S_NONE, .op = op_app_list },
    { "app.open", "Open an app window for the user", S_APP, .op = op_app_open },
    { "sys.time", "Current date, time and uptime", S_NONE, .op = op_time },
};

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    if (!undo_open()) {
        /* Without the store every change by an agent would be final */
        fprintf(stderr, "skilld: cannot open %s: %s\n", UNDO_DIR, strerror(errno));
        return 1;
    }
    for (int i = 0; i < 100 && s_bus_fd < 0; i++) {
        s_bus_fd = intent_connect();
        if (s_bus_fd < 0) usleep(100000);
    }
    if (s_bus_fd < 0) {
        fprintf(stderr, "skilld: cannot connect to the intent bus\n");
        return 1;
    }
    for (size_t i = 0; i < sizeof(s_table) / sizeof(s_table[0]); i++) {
        if (intent_register_skill(s_bus_fd, s_table[i].name, s_table[i].desc, s_table[i].schema, NULL,
                                  s_table[i].sensitive, handle, (void*)&s_table[i]) != 0) {
            fprintf(stderr, "skilld: failed to register %s\n", s_table[i].name);
            return 1; /* init restarts us */
        }
    }
    printf("skilld: serving\n");
    fflush(stdout);
    time_t cleaned = time(NULL);
    for (;;) {
        int rc = intent_serve_one(s_bus_fd, 60000);
        if (rc < 0 && rc != -ETIMEDOUT) return 1;
        if (time(NULL) - cleaned > 3600 || time(NULL) < cleaned) {
            cleaned = time(NULL);
            undo_expire();
        }
    }
}
