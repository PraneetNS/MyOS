/*
 * skilld - built-in system skills on the Intent Bus.
 *
 * Agents see these as tools as soon as the system boots. skilld runs
 * unconfined, so it never touches a file on an agent's behalf itself. Every
 * call runs in a forked child that first attaches to the caller's agent. The
 * kernel then applies the caller's own capabilities, syscall profile and audit
 * trail, and skilld cannot be talked into reading what the caller may not.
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

static const char* arg_path(const json_val_t* args, char* err, size_t cap) {
    const char* path = json_obj_get_str(args, "path");
    if (!path || path[0] != '/') {
        snprintf(err, cap, "'path' must be an absolute path such as /home/notes.txt");
        return NULL;
    }
    return path;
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
    int flags = O_WRONLY | O_CREAT;
    if (strcmp(mode, "create") == 0) flags |= O_EXCL;
    else if (strcmp(mode, "overwrite") == 0) flags |= O_TRUNC;
    else if (strcmp(mode, "append") == 0) flags |= O_APPEND;
    else {
        snprintf(err, cap, "'mode' must be create, overwrite or append");
        return -1;
    }

    int fd = open(path, flags, 0644);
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
    if (mkdir(path, 0755) != 0) return fail_errno(err, cap, "create directory", path);
    json_buf_append_raw(out, "{\"created\":true}", 16);
    return 0;
}

static int op_delete(const json_val_t* args, json_buf_t* out, char* err, size_t cap) {
    const char* path = arg_path(args, err, cap);
    if (!path) return -1;
    if (unlink(path) != 0) return fail_errno(err, cap, "delete", path);
    json_buf_append_raw(out, "{\"deleted\":true}", 16);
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

/* Child: confine to the caller, run the op, send '+' result or '-' message. */
static void run_child(int wfd, int bus_fd, int caller, skill_op_t op, const char* args_json,
                      char* result, size_t cap) {
    close(bus_fd);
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

static int s_bus_fd = -1;

static int handle(const char* skill, const char* args_json, char* result, size_t result_cap,
                  char* err, size_t err_cap, void* udata) {
    (void)skill;
    int caller = intent_get_caller_agent();
    int p[2];
    if (pipe(p) != 0) {
        snprintf(err, err_cap, "Out of file descriptors");
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        snprintf(err, err_cap, "Out of processes");
        return -1;
    }
    if (pid == 0) {
        close(p[0]);
        run_child(p[1], s_bus_fd, caller, *(const skill_op_t*)udata, args_json, result, result_cap);
    }
    close(p[1]);

    uint64_t deadline = now_ms() + OP_TIMEOUT_MS;
    size_t got = 0;
    bool eof = false;
    while (!eof && got + 1 < result_cap) {
        uint64_t now = now_ms();
        if (now >= deadline) break;
        struct pollfd pfd = { .fd = p[0], .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, (int)(deadline - now)) <= 0) continue;
        ssize_t n = read(p[0], result + got, result_cap - 1 - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) eof = true;
        else got += (size_t)n;
    }
    close(p[0]);
    if (!eof) kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
    result[got] = '\0';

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

static const struct {
    const char* name;
    const char* desc;
    const char* schema;
    bool sensitive; /* a person must approve each call */
    skill_op_t op;
} s_table[] = {
    { "fs.list", "List a directory. Subdirectories end with /", S_PATH, false, op_list },
    { "fs.read", "Read a text file, up to 8000 bytes per call", S_READ, false, op_read },
    { "fs.write", "Write a text file. mode defaults to create, which fails if the file exists", S_WRITE, false, op_write },
    { "fs.mkdir", "Create a directory", S_PATH, false, op_mkdir },
    { "fs.delete", "Delete a file. The user is asked to approve it", S_PATH, true, op_delete },
    { "sys.meminfo", "Memory statistics", S_NONE, false, op_meminfo },
    { "sys.processes", "Running processes with memory and CPU use", S_NONE, false, op_processes },
    { "app.list", "Apps that can be opened on the desktop", S_NONE, false, op_app_list },
    { "app.open", "Open an app window for the user", S_APP, false, op_app_open },
    { "sys.time", "Current date, time and uptime", S_NONE, false, op_time },
};

int main(void) {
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
                                  s_table[i].sensitive, handle, (void*)&s_table[i].op) != 0) {
            fprintf(stderr, "skilld: failed to register %s\n", s_table[i].name);
            return 1; /* init restarts us */
        }
    }
    printf("skilld: serving\n");
    fflush(stdout);
    intent_serve(s_bus_fd);
    return 1;
}
