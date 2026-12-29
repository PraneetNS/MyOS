/*
 * apps.h - the MyOS app registry.
 *
 * An app is a text file <id>.app in /usr/share/apps (part of the system) or
 * /home/apps (added by the user):
 *
 *   name=Notes                 required
 *   exec=/bin/notes.elf --new  required; absolute path, then arguments
 *   about=Write things down
 *   glyph=N                    one character for the icon
 *   color=#4F6BED
 *   category=Tools
 *   terminal=yes               run inside a terminal window
 *   folder=/home/notes         the one folder it may read and change
 *   network=yes                may open network connections
 *
 * System apps run with the user's rights. User apps always run as a confined
 * kernel agent, unless their id is in /etc/myos/trusted-apps. That list is kept
 * outside /home so that a program or assistant with access to /home cannot
 * give an app more rights by editing its manifest.
 */
#ifndef MYOS_APPS_H
#define MYOS_APPS_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <agent.h>

#define APPS_SYSTEM  "/usr/share/apps"
#define APPS_USER    "/home/apps"
#define APPS_TRUSTED "/etc/myos/trusted-apps"
#define APPS_MAX     64
#define APP_ARGS_MAX 16

typedef struct {
    char id[32];
    char name[48];
    char exec[200];
    char about[128];
    char glyph[8];
    char category[24];
    char folder[64];
    uint32_t color;
    bool terminal;
    bool network;
    bool system;   /* from APPS_SYSTEM */
    bool trusted;  /* runs without a sandbox */
} app_t;

/* Ids become file names, so keep them plain */
static inline bool app_id_ok(const char* id) {
    size_t n = strlen(id);
    if (n == 0 || n >= sizeof(((app_t*)0)->id)) return false;
    for (; *id; id++)
        if (!((*id >= 'a' && *id <= 'z') || (*id >= '0' && *id <= '9') || *id == '-')) return false;
    return true;
}

/* An absolute path with no "..", so a prefix check on it means what it says */
static inline bool app_path_ok(const char* p) {
    if (p[0] != '/') return false;
    for (const char* s = p; (s = strstr(s, "/..")) != NULL; s++)
        if (s[3] == '\0' || s[3] == '/') return false;
    return true;
}

static inline void app_trim(char* s) {
    size_t n = strlen(s);
    while (n > 0 && (unsigned char)s[n - 1] <= ' ') s[--n] = '\0';
}

static inline bool app_is_trusted(const char* id) {
    FILE* f = fopen(APPS_TRUSTED, "r");
    if (!f) return false;
    char line[64];
    bool found = false;
    while (!found && fgets(line, sizeof(line), f)) {
        app_trim(line);
        found = strcmp(line, id) == 0;
    }
    fclose(f);
    return found;
}

static inline bool app_load(const char* dir, const char* id, app_t* a) {
    char path[128], line[256];
    memset(a, 0, sizeof(*a));
    if (!app_id_ok(id)) return false;
    snprintf(path, sizeof(path), "%s/%s.app", dir, id);
    FILE* f = fopen(path, "r");
    if (!f) return false;
    snprintf(a->id, sizeof(a->id), "%s", id);
    snprintf(a->category, sizeof(a->category), "Apps");
    a->color = 0xFF4F6BED;
    a->system = strcmp(dir, APPS_SYSTEM) == 0;
    while (fgets(line, sizeof(line), f)) {
        app_trim(line);
        char* v = strchr(line, '=');
        if (line[0] == '#' || !v) continue;
        *v++ = '\0';
        bool yes = strcmp(v, "yes") == 0;
        if (strcmp(line, "name") == 0) snprintf(a->name, sizeof(a->name), "%s", v);
        else if (strcmp(line, "exec") == 0) snprintf(a->exec, sizeof(a->exec), "%s", v);
        else if (strcmp(line, "about") == 0) snprintf(a->about, sizeof(a->about), "%s", v);
        else if (strcmp(line, "glyph") == 0) snprintf(a->glyph, sizeof(a->glyph), "%s", v);
        else if (strcmp(line, "category") == 0) snprintf(a->category, sizeof(a->category), "%s", v);
        else if (strcmp(line, "folder") == 0) snprintf(a->folder, sizeof(a->folder), "%s", v);
        else if (strcmp(line, "color") == 0 && v[0] == '#') a->color = 0xFF000000 | ((uint32_t)strtoul(v + 1, NULL, 16) & 0xFFFFFF);
        else if (strcmp(line, "terminal") == 0) a->terminal = yes;
        else if (strcmp(line, "network") == 0) a->network = yes;
    }
    fclose(f);
    if (!a->glyph[0]) snprintf(a->glyph, sizeof(a->glyph), "%c", a->name[0]);
    a->trusted = a->system || app_is_trusted(id);
    return a->name[0] && app_path_ok(a->exec);
}

static inline bool app_find(const char* id, app_t* a) {
    return app_load(APPS_SYSTEM, id, a) || app_load(APPS_USER, id, a);
}

static inline int app_compare(const void* x, const void* y) {
    const app_t *a = (const app_t*)x, *b = (const app_t*)y;
    if (a->system != b->system) return a->system ? -1 : 1;
    return strcmp(a->name, b->name);
}

static inline int apps_load(app_t* list, int max) {
    static const char* dirs[2] = { APPS_SYSTEM, APPS_USER };
    int n = 0;
    for (int d = 0; d < 2; d++) {
        DIR* dir = opendir(dirs[d]);
        struct dirent* de;
        while (dir && n < max && (de = readdir(dir)) != NULL) {
            size_t len = strlen(de->d_name);
            char id[40];
            if (len <= 4 || len >= sizeof(id) || strcmp(de->d_name + len - 4, ".app") != 0) continue;
            memcpy(id, de->d_name, len - 4);
            id[len - 4] = '\0';
            bool seen = false;
            for (int i = 0; i < n; i++) seen |= strcmp(list[i].id, id) == 0;
            if (seen || !app_load(dirs[d], id, &list[n])) continue;
            /* Optional system programs are not part of every build */
            char bin[200];
            snprintf(bin, sizeof(bin), "%s", list[n].exec);
            bin[strcspn(bin, " ")] = '\0';
            if (access(bin, F_OK) == 0) n++;
        }
        if (dir) closedir(dir);
    }
    qsort(list, (size_t)n, sizeof(app_t), app_compare);
    return n;
}

/* The folder a sandboxed app may change. Its own one unless the manifest names another. */
static inline void app_folder(const app_t* a, char* out, size_t cap) {
    /* Naming /home itself would let an app rewrite other apps and their manifests */
    bool ok = app_path_ok(a->folder) && strncmp(a->folder, "/home/", 6) == 0 && a->folder[6] &&
              strncmp(a->folder, APPS_USER, strlen(APPS_USER)) != 0;
    if (ok) snprintf(out, cap, "%s", a->folder);
    else snprintf(out, cap, "%s/%s", APPS_USER, a->id);
}

static inline void app_rule(agent_path_rule_t* rules, uint32_t* n, const char* prefix) {
    if (*n < MAX_PATH_RULES) snprintf(rules[(*n)++].prefix, MAX_PATH_PREFIX_LEN, "%s", prefix);
}

/* Create the kernel agent that confines this app. Returns its id. */
static inline int app_make_agent(const app_t* a, const char* binary) {
    agent_caps_t c;
    agent_budget_t b;
    memset(&c, 0, sizeof(c));
    memset(&b, 0, sizeof(b));
    char folder[80];
    app_folder(a, folder, sizeof(folder));
    c.mask = CAP_FS_READ | CAP_FS_WRITE | CAP_EXEC | CAP_SOCKET_CONNECT | CAP_WINDOW;
    if (a->network) c.mask |= CAP_NET_RAW_INET;
    static const char* readable[] = { "/bin", "/lib", "/usr", "/dev", "/proc", "/share" };
    for (size_t i = 0; i < sizeof(readable) / sizeof(readable[0]); i++) app_rule(c.fs_read, &c.num_fs_read, readable[i]);
    app_rule(c.fs_read, &c.num_fs_read, folder);
    app_rule(c.fs_read, &c.num_fs_read, binary);
    app_rule(c.fs_write, &c.num_fs_write, folder);
    app_rule(c.fs_write, &c.num_fs_write, "/dev");
    app_rule(c.exec, &c.num_exec, binary);
    app_rule(c.exec, &c.num_exec, "/bin");
    app_rule(c.exec, &c.num_exec, "/usr/bin");
    app_rule(c.exec, &c.num_exec, "/lib");
    app_rule(c.connect, &c.num_connect, "/run/display.sock");
    snprintf(c.principal, sizeof(c.principal), "app-%.27s", a->id);
    c.syscall_profile = a->network ? AGENT_SC_PROFILE_STANDARD : AGENT_SC_PROFILE_NO_NETWORK;
    b.max_procs = 16;
    b.max_mem_pages = 65536; /* 256 MB */
    return agent_create(a->id, &c, &b);
}

/* Run the app and wait for it. Returns its exit status, or 126/127 on failure. */
static inline int app_run(const app_t* a) {
    char cmd[200];
    char* argv[APP_ARGS_MAX + 1];
    int argc = 0;
    snprintf(cmd, sizeof(cmd), "%s", a->exec);
    for (char* t = strtok(cmd, " "); t && argc < APP_ARGS_MAX; t = strtok(NULL, " ")) argv[argc++] = t;
    argv[argc] = NULL;
    if (argc == 0) return 127;

    if (a->trusted) {
        chdir("/home");
        execv(argv[0], argv);
        fprintf(stderr, "%s: cannot start %s: %s\n", a->name, argv[0], strerror(errno));
        return 127;
    }

    char folder[80];
    app_folder(a, folder, sizeof(folder));
    mkdir(folder, 0755);
    int agent = app_make_agent(a, argv[0]);
    if (agent <= 0) {
        fprintf(stderr, "%s: cannot create a sandbox: %s\n", a->name, strerror(errno));
        return 126;
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (chdir(folder) != 0 || agent_attach(agent) != 0) _exit(126);
        setenv("HOME", folder, 1);
        execv(argv[0], argv);
        fprintf(stderr, "%s: cannot start %s: %s\n", a->name, argv[0], strerror(errno));
        _exit(127);
    }
    int st = 0;
    while (pid > 0 && waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
    agent_kill(agent); /* ends leftover children and frees the slot */
    return pid > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : 126;
}

/* Start the app in the background, in a terminal window if it needs one. */
static inline bool app_launch(const app_t* a) {
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid > 0) {
        waitpid(pid, NULL, 0);
        return true;
    }
    /* Fork again so that init, not the launcher, collects the app */
    setsid();
    if (fork() != 0) _exit(0);
    for (int fd = 3; fd < 64; fd++) close(fd);
    signal(SIGCHLD, SIG_DFL);
    if (a->terminal)
        execl("/bin/term.elf", "term", "-T", a->name, "-e", "/bin/appctl.elf", "run", a->id, (char*)NULL);
    else
        execl("/bin/appctl.elf", "appctl", "run", a->id, (char*)NULL);
    _exit(127);
}

#endif
