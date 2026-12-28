/*
 * standing.h - the files that describe standing agents, and the user's approvals of them.
 *
 *   /home/agents/tidy.agent
 *     goal=Sort new files in /home/inbox into folders by type
 *     on=/home/inbox              or every=30m, or at=08:00 (local time)
 *     read=/home/inbox
 *     write=/home/inbox
 *     tokens=20000                per day
 *
 * /var/lib/agentd/tidy.ok holds the SHA-256 of the file as the user approved it. Agents can
 * change files in /home, but the kernel refuses them everything in /var/lib/agentd.
 */
#ifndef MYOS_STANDING_H
#define MYOS_STANDING_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <signal.h>
#include <time.h>
#include <sys/stat.h>
#include <agent.h>
#include "sha256.h"

#define STANDING_DIR      "/home/agents"
#define STANDING_STATE    "/var/lib/agentd"
#define STANDING_MAX      16
#define STANDING_NAME     20
#define STANDING_GOAL     2000
#define STANDING_FILE_MAX 4096

typedef struct {
    char name[STANDING_NAME + 1];
    char goal[STANDING_GOAL];
    uint32_t every;          /* seconds */
    int at;                  /* minute of the day, or -1 */
    char on[MAX_PATH_PREFIX_LEN];
    uint32_t num_read, num_write;
    agent_path_rule_t read[MAX_PATH_RULES], write[MAX_PATH_RULES];
    uint32_t tokens;
    char error[96];          /* why it cannot run, or "" */
} standing_t;

/* "tidy.agent" -> "tidy". Names become file names and part of a principal, so keep them plain. */
static inline bool standing_name(const char* file, char out[STANDING_NAME + 1]) {
    size_t n = strspn(file, "abcdefghijklmnopqrstuvwxyz0123456789-");
    if (n == 0 || n > STANDING_NAME || strcmp(file + n, ".agent") != 0) return false;
    memcpy(out, file, n);
    out[n] = '\0';
    return true;
}

static inline void standing_file(char* out, size_t cap, const char* name, const char* kind) {
    snprintf(out, cap, STANDING_STATE "/%s.%s", name, kind);
}

static inline void standing_dirs(void) {
    mkdir(STANDING_DIR, 0755);
    mkdir("/var", 0755);
    mkdir("/var/lib", 0755);
    mkdir(STANDING_STATE, 0700);
}

/* Whole file as text. Returns its length, or -1 when it cannot be read or does not fit. */
static inline int standing_read(const char* path, char* buf, size_t cap) {
    struct stat st;
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    size_t got = 0;
    ssize_t n = -1;
    if (fd < 0) return -1;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
        while (got < cap && (n = read(fd, buf + got, cap - got)) > 0) got += (size_t)n;
    close(fd);
    if (n < 0 || got >= cap) return -1;
    buf[got] = '\0';
    return (int)got;
}

static inline int standing_load(const char* name, char* text, size_t cap, char hash[65]) {
    char path[96];
    snprintf(path, sizeof(path), STANDING_DIR "/%s.agent", name);
    int n = standing_read(path, text, cap);
    if (n >= 0) sha256_hex(text, (size_t)n, hash);
    return n;
}

/* A folder that can be a kernel path rule: absolute, short, and without tricks */
static inline bool standing_path(const char* in, char out[MAX_PATH_PREFIX_LEN]) {
    size_t n = strlen(in);
    while (n > 1 && in[n - 1] == '/') n--;
    if (in[0] != '/' || n >= MAX_PATH_PREFIX_LEN || strstr(in, "//")) return false;
    for (const char* p = in; (p = strstr(p, "/.")) != NULL; p++)
        if (p[2] == '/' || p[2] == '\0' || (p[2] == '.' && (p[3] == '/' || p[3] == '\0'))) return false;
    memcpy(out, in, n);
    out[n] = '\0';
    return true;
}

static inline bool standing_paths(char* v, agent_path_rule_t* rules, uint32_t* num) {
    for (char* p = strtok(v, ","); p; p = strtok(NULL, ",")) {
        while (*p == ' ') p++;
        size_t n = strlen(p);
        while (n > 0 && p[n - 1] == ' ') p[--n] = '\0';
        if (*num >= MAX_PATH_RULES || !standing_path(p, rules[*num].prefix)) return false;
        (*num)++;
    }
    return true;
}

/* An unknown or repeated key is an error: the user must not approve less than what is meant */
static inline void standing_parse(const char* name, const char* text, standing_t* s) {
    static char copy[STANDING_FILE_MAX + 1];
    char *line, *rest = copy;
    int triggers = 0;
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%s", name);
    snprintf(copy, sizeof(copy), "%s", text);
    s->at = -1;
    s->tokens = 20000;
#define FAIL(...) do { snprintf(s->error, sizeof(s->error), __VA_ARGS__); return; } while (0)
    while (*rest) {
        line = rest;
        rest += strcspn(rest, "\n");
        if (*rest) *rest++ = '\0';
        size_t n = strlen(line);
        while (n > 0 && (unsigned char)line[n - 1] <= ' ') line[--n] = '\0';
        while (*line == ' ' || *line == '\t') line++;
        if (!*line || *line == '#') continue;
        char* v = strchr(line, '=');
        if (!v) FAIL("Not a key=value line: %.40s", line);
        *v++ = '\0';
        if (strcmp(line, "goal") == 0) {
            size_t have = strlen(s->goal);
            if (have + strlen(v) + 2 > sizeof(s->goal)) FAIL("The goal is too long");
            snprintf(s->goal + have, sizeof(s->goal) - have, "%s%s", have ? " " : "", v);
        } else if (strcmp(line, "every") == 0) {
            char* unit;
            unsigned long k = strtoul(v, &unit, 10);
            unsigned long mul = !strcmp(unit, "s") ? 1 : !strcmp(unit, "m") ? 60 : !strcmp(unit, "h") ? 3600 : !strcmp(unit, "d") ? 86400 : 0;
            if (v[0] < '0' || v[0] > '9' || mul == 0 || k > 10000 || k * mul < 10 || k * mul > 31 * 86400) FAIL("every= must be 10s to 31d, such as 30m");
            s->every = (uint32_t)(k * mul);
            triggers++;
        } else if (strcmp(line, "at") == 0) {
            int h = -1, m = -1;
            char extra;
            if (strlen(v) != 5 || sscanf(v, "%2d:%2d%c", &h, &m, &extra) != 2 || h < 0 || h > 23 || m < 0 || m > 59) FAIL("at= must be a time such as 08:00");
            s->at = h * 60 + m;
            triggers++;
        } else if (strcmp(line, "on") == 0) {
            if (!standing_path(v, s->on)) FAIL("on= must be an absolute path");
            triggers++;
        } else if (strcmp(line, "read") == 0) {
            if (!standing_paths(v, s->read, &s->num_read)) FAIL("read= takes up to 8 absolute folders");
        } else if (strcmp(line, "write") == 0) {
            if (!standing_paths(v, s->write, &s->num_write)) FAIL("write= takes up to 8 absolute folders");
        } else if (strcmp(line, "tokens") == 0) {
            char* end;
            unsigned long k = strtoul(v, &end, 10);
            if (v[0] < '0' || v[0] > '9' || *end || k < 1000 || k > 10000000) FAIL("tokens= must be 1000 to 10000000");
            s->tokens = (uint32_t)k;
        } else {
            FAIL("Unknown key: %.40s", line);
        }
    }
    if (!s->goal[0]) FAIL("goal= is missing");
    if (triggers != 1) FAIL("Give exactly one of every=, at= and on=");
    for (uint32_t i = 0; i < s->num_write; i++)
        if (strcmp(s->write[i].prefix, "/") == 0) FAIL("write=/ is not allowed");
#undef FAIL
}

static inline bool standing_has_approval(const char* name) {
    char path[96];
    standing_file(path, sizeof(path), name, "ok");
    return access(path, F_OK) == 0;
}

static inline bool standing_approved(const char* name, const char* hash) {
    char path[96], have[80];
    standing_file(path, sizeof(path), name, "ok");
    return standing_read(path, have, sizeof(have)) == 64 && strcmp(have, hash) == 0;
}

static inline bool standing_approve(const char* name, const char* hash) {
    char path[96], detail[64];
    standing_dirs();
    standing_file(path, sizeof(path), name, "ok");
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    bool ok = write(fd, hash, 64) == 64;
    ok = close(fd) == 0 && ok;
    if (!ok) {
        unlink(path);
        return false;
    }
    snprintf(detail, sizeof(detail), "standing %s approved %.12s", name, hash);
    audit_append(0, AUDIT_EVENT_APPROVAL_GRANT, detail);
    return true;
}

/* Seconds east of UTC, from the minutes in /etc/timezone */
static inline long standing_offset(void) {
    char t[32];
    return standing_read("/etc/timezone", t, sizeof(t)) > 0 ? atol(t) * 60 : 0;
}

static inline void standing_when(const standing_t* s, char* out, size_t cap) {
    uint32_t e = s->every;
    if (s->at >= 0) snprintf(out, cap, "every day at %02d:%02d", s->at / 60, s->at % 60);
    else if (s->on[0]) snprintf(out, cap, "when %s changes", s->on);
    else if (e == 86400 || e == 3600 || e == 60) snprintf(out, cap, "every %s", e == 86400 ? "day" : e == 3600 ? "hour" : "minute");
    else if (e % 86400 == 0) snprintf(out, cap, "every %u days", (unsigned)(e / 86400));
    else if (e % 3600 == 0) snprintf(out, cap, "every %u hours", (unsigned)(e / 3600));
    else if (e % 60 == 0) snprintf(out, cap, "every %u minutes", (unsigned)(e / 60));
    else snprintf(out, cap, "every %u seconds", (unsigned)e);
}

static inline void standing_rules(const agent_path_rule_t* r, uint32_t n, char* out, size_t cap) {
    size_t pos = 0;
    snprintf(out, cap, "nothing");
    for (uint32_t i = 0; i < n && pos < cap; i++) pos += (size_t)snprintf(out + pos, cap - pos, "%s%s", i ? ", " : "", r[i].prefix);
}

#endif
