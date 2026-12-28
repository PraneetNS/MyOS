/*
 * undo_store.h - what skilld keeps so that a person can take back an agent's changes.
 *
 * /var/lib/undo/log holds a fixed number of records, one per change. NNNN.dat holds the
 * old content of the file in record NNNN. The kernel refuses every agent access to that
 * folder, so only the system and the user can read, use or clear it.
 *
 * A record is written before the change is made and completed after it. An agent cannot
 * push its own older records out: when a team of agents has used its share, its further
 * changes to files are refused.
 */
#ifndef MYOS_UNDO_STORE_H
#define MYOS_UNDO_STORE_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/stat.h>
#include <agent.h>
#include "sha256.h"
#include "team.h"

#define UNDO_DIR        "/var/lib/undo"
#define UNDO_BOOT       "/run/undo.boot"  /* tmpfs: gone after a reboot */
#define UNDO_FILE_MAX   (4u << 20)        /* a larger file is not changed by fs.write */
#define UNDO_TEAM_MAX   (16u << 20)
#define UNDO_TOTAL_MAX  (64u << 20)
#define UNDO_TEAM_RECS  256
#define UNDO_RECS       1024
#define UNDO_KEEP_SECS  (7 * 24 * 3600)
#define UNDO_PATH       256
#define UNDO_MAGIC      0x31444e55u       /* "UND1" */

enum { UNDO_CREATE = 1, UNDO_WRITE, UNDO_DELETE, UNDO_MOVE, UNDO_MKDIR };
enum { UNDO_FREE = 0, UNDO_PENDING, UNDO_DONE, UNDO_REVERTED };

typedef struct {
    uint32_t size;
    uint8_t hash[32]; /* of the first UNDO_FILE_MAX bytes */
} undo_sum_t;

typedef struct {
    uint32_t magic, state, seq, op;
    int64_t when;
    uint32_t boot;
    who_t agent, team;    /* team: the agent at the top, started by a person or the system */
    char name[32];
    uint32_t stored;           /* bytes in the .dat file */
    undo_sum_t before, after;
    char path[UNDO_PATH];
    char to[UNDO_PATH];        /* UNDO_MOVE */
    uint32_t num_write;        /* where the agent could write: undoing goes no further */
    agent_path_rule_t write[MAX_PATH_RULES];
} undo_rec_t;

/* The part that searches need, kept in memory */
typedef struct {
    uint32_t state, seq, stored, boot;
    int64_t when;
    who_t agent, team;
} undo_key_t;

static undo_key_t s_undo[UNDO_RECS];
static uint32_t s_undo_next = 1, s_undo_boot;
static int s_undo_fd = -1;

static void undo_data_path(int slot, char out[40]) {
    snprintf(out, 40, UNDO_DIR "/%04d.dat", slot);
}

static bool undo_io(int fd, void* buf, size_t len, bool w) {
    char* p = (char*)buf;
    while (len > 0) {
        ssize_t n = w ? write(fd, p, len) : read(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool undo_load(int slot, undo_rec_t* r) {
    if (lseek(s_undo_fd, (off_t)slot * (off_t)sizeof(*r), SEEK_SET) < 0 || !undo_io(s_undo_fd, r, sizeof(*r), false))
        return false;
    if (r->magic != UNDO_MAGIC || r->state > UNDO_REVERTED || r->op < UNDO_CREATE || r->op > UNDO_MKDIR) return false;
    r->name[sizeof(r->name) - 1] = r->path[UNDO_PATH - 1] = r->to[UNDO_PATH - 1] = '\0';
    if (r->num_write > MAX_PATH_RULES) r->num_write = MAX_PATH_RULES;
    return true;
}

static bool undo_save(int slot, undo_rec_t* r) {
    if (lseek(s_undo_fd, (off_t)slot * (off_t)sizeof(*r), SEEK_SET) < 0 || !undo_io(s_undo_fd, r, sizeof(*r), true))
        return false;
    s_undo[slot] = (undo_key_t){ r->state, r->seq, r->stored, r->boot, r->when, r->agent, r->team };
    return true;
}

static void undo_drop(int slot) {
    undo_rec_t r;
    char data[40];
    memset(&r, 0, sizeof(r));
    undo_save(slot, &r);
    undo_data_path(slot, data);
    unlink(data);
}

/* Is the agent that made this change still able to make more? */
static bool undo_team_alive(const undo_key_t* k) {
    agent_info_t a;
    return k->boot == s_undo_boot && k->team.id > 0 && agent_info(k->team.id, &a) == 0 &&
           a.owner_pid == k->team.owner && a.state != AGENT_STATE_KILLED && a.usage.procs_count > 0;
}

static void undo_expire(void) {
    int64_t now = time(NULL);
    for (int i = 0; i < UNDO_RECS; i++)
        if (s_undo[i].state != UNDO_FREE && now - s_undo[i].when > UNDO_KEEP_SECS) undo_drop(i);
}

static bool undo_open(void) {
    mkdir("/var", 0755);
    mkdir("/var/lib", 0755);
    mkdir(UNDO_DIR, 0700);
    s_undo_fd = open(UNDO_DIR "/log", O_RDWR | O_CREAT, 0600);
    if (s_undo_fd < 0) return false;
    fcntl(s_undo_fd, F_SETFD, FD_CLOEXEC);

    int fd = open(UNDO_BOOT, O_RDONLY);
    if (fd < 0 || !undo_io(fd, &s_undo_boot, sizeof(s_undo_boot), false)) {
        int rnd = open("/dev/urandom", O_RDONLY);
        if (rnd < 0 || !undo_io(rnd, &s_undo_boot, sizeof(s_undo_boot), false)) s_undo_boot = (uint32_t)time(NULL);
        if (rnd >= 0) close(rnd);
        int out = open(UNDO_BOOT, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (out >= 0) {
            undo_io(out, &s_undo_boot, sizeof(s_undo_boot), true);
            close(out);
        }
    }
    if (fd >= 0) close(fd);

    undo_rec_t r;
    off_t len = lseek(s_undo_fd, 0, SEEK_END);
    for (int i = 0; i < UNDO_RECS && (off_t)(i + 1) * (off_t)sizeof(r) <= len; i++) {
        if (!undo_load(i, &r) || r.state == UNDO_FREE) continue;
        s_undo[i] = (undo_key_t){ r.state, r.seq, r.stored, r.boot, r.when, r.agent, r.team };
        if (r.seq >= s_undo_next) s_undo_next = r.seq + 1;
    }
    undo_expire();
    return true;
}

/* Fill in who is making the change. False when the agent is gone. */
static bool undo_identify(int agent, undo_rec_t* r) {
    static agent_info_t a, top;
    if (!team_of(agent, &a, &top)) return false;
    r->boot = s_undo_boot;
    r->agent = who_of(&a);
    r->team = who_of(&top);
    snprintf(r->name, sizeof(r->name), "%s", a.name);
    r->num_write = a.caps.mask & CAP_FS_WRITE ? a.caps.num_fs_write : 0;
    if (r->num_write > MAX_PATH_RULES) r->num_write = MAX_PATH_RULES;
    memcpy(r->write, a.caps.fs_write, sizeof(r->write));
    return true;
}

/* A slot for this record, or -1 with the reason */
static int undo_slot(const undo_rec_t* r, uint32_t need, char* err, size_t cap) {
    for (;;) {
        uint32_t bytes = 0, team_bytes = 0;
        int count = 0, team = 0, idle = -1, oldest = -1, used_up = -1;
        for (int i = 0; i < UNDO_RECS; i++) {
            const undo_key_t* k = &s_undo[i];
            if (k->state == UNDO_FREE) {
                if (idle < 0) idle = i;
                continue;
            }
            count++;
            bytes += k->stored;
            if (k->boot == r->boot && who_same(k->team, r->team)) {
                if (k->state == UNDO_REVERTED && (used_up < 0 || k->seq < s_undo[used_up].seq)) used_up = i;
                team++;
                team_bytes += k->stored;
            } else if ((oldest < 0 || k->seq < s_undo[oldest].seq) && !undo_team_alive(k)) {
                oldest = i;
            }
        }
        if (team >= UNDO_TEAM_RECS && used_up >= 0) {
            undo_drop(used_up);
            continue;
        }
        if (team >= UNDO_TEAM_RECS || team_bytes + need > UNDO_TEAM_MAX) {
            snprintf(err, cap, "Refused: this session has changed so many files that further changes could not be undone");
            return -1;
        }
        if (idle >= 0 && count < UNDO_RECS && bytes + need <= UNDO_TOTAL_MAX) return idle;
        if (oldest < 0) {
            snprintf(err, cap, "Refused: the undo store is full, so the change could not be undone");
            return -1;
        }
        undo_drop(oldest);
    }
}

/* Size and hash of a file as it is now. Returns 1, 0 when it does not exist, -1 when unreadable. */
static int undo_sum(const char* path, undo_sum_t* s) {
    static char buf[16384];
    struct stat st;
    sha256_t c;
    uint32_t left = UNDO_FILE_MAX;
    memset(s, 0, sizeof(*s));
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT || errno == ENOTDIR ? 0 : -1;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }
    sha256_start(&c);
    ssize_t n = 0;
    while (left > 0 && (n = read(fd, buf, left < sizeof(buf) ? left : sizeof(buf))) > 0) {
        sha256_add(&c, buf, (size_t)n);
        left -= (uint32_t)n;
    }
    close(fd);
    if (n < 0) return -1;
    s->size = (uint32_t)st.st_size;
    sha256_end(&c, s->hash);
    return 1;
}

/* Nothing at all at this path, not even a dangling link */
static bool undo_gone(const char* path) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) close(fd);
    return fd < 0 && (errno == ENOENT || errno == ENOTDIR);
}

static bool undo_sum_eq(const undo_sum_t* a, const undo_sum_t* b) {
    return a->size == b->size && memcmp(a->hash, b->hash, 32) == 0;
}

/* What the confined child has open, so that we copy the same file and not another one that
 * was put at the path in between */
typedef struct {
    uint32_t exists;
    uint32_t size;
    uint64_t ino;
} undo_probe_t;

/* Record a change that is about to happen. Returns its slot, or -1 with the reason. */
static int undo_begin(undo_rec_t* r, const undo_probe_t* probe, char* err, size_t cap) {
    static char buf[16384];
    char data[40];
    bool content = r->op == UNDO_WRITE || r->op == UNDO_DELETE;
    if (content && probe->size > UNDO_FILE_MAX) {
        if (r->op == UNDO_WRITE) {
            snprintf(err, cap, "Refused: the file is over %u MB, so the change could not be undone", UNDO_FILE_MAX >> 20);
            return -1;
        }
        content = false; /* a person approved this delete; it is listed as one that cannot be undone */
    }
    r->magic = UNDO_MAGIC;
    r->state = UNDO_PENDING;
    r->when = time(NULL);
    r->stored = content ? probe->size : 0;
    int slot = undo_slot(r, r->stored, err, cap);
    if (slot < 0) return -1;
    r->seq = s_undo_next++;

    if (r->op == UNDO_MOVE) {
        if (undo_sum(r->path, &r->before) != 1) {
            snprintf(err, cap, "Cannot read '%s'", r->path);
            return -1;
        }
    } else if (r->op == UNDO_WRITE || r->op == UNDO_DELETE) {
        struct stat st;
        sha256_t c;
        undo_data_path(slot, data);
        int in = open(r->path, O_RDONLY | O_NONBLOCK);
        int out = content ? open(data, O_WRONLY | O_CREAT | O_TRUNC, 0600) : -1;
        bool ok = in >= 0 && (out >= 0 || !content) && fstat(in, &st) == 0 && S_ISREG(st.st_mode) &&
                  (uint64_t)st.st_ino == probe->ino && (uint32_t)st.st_size == probe->size;
        uint32_t left = probe->size;
        sha256_start(&c);
        while (ok && content && left > 0) {
            size_t n = left < sizeof(buf) ? left : sizeof(buf);
            ok = undo_io(in, buf, n, false) && undo_io(out, buf, n, true);
            sha256_add(&c, buf, n);
            left -= (uint32_t)n;
        }
        if (in >= 0) close(in);
        if (out >= 0) close(out);
        if (!ok) {
            if (content) unlink(data);
            snprintf(err, cap, "Refused: the old content of '%s' could not be saved", r->path);
            return -1;
        }
        r->before.size = probe->size;
        sha256_end(&c, r->before.hash);
    }
    /* On the disk before the change is. One flush per change: it writes out all files at once. */
    if (!undo_save(slot, r) || fsync(s_undo_fd) != 0) {
        undo_drop(slot);
        snprintf(err, cap, "Refused: the undo record could not be written");
        return -1;
    }
    return slot;
}

/* The change was tried. Look at what is there now instead of trusting a report. */
static void undo_finish(int slot, undo_rec_t* r) {
    struct stat st;
    int now = r->op == UNDO_MKDIR ? 0 : undo_sum(r->op == UNDO_MOVE ? r->to : r->path, &r->after);
    bool changed;
    if (r->op == UNDO_MKDIR) changed = stat(r->path, &st) == 0 && S_ISDIR(st.st_mode);
    else if (r->op == UNDO_DELETE) changed = now != 1 || !undo_sum_eq(&r->before, &r->after);
    else if (r->op == UNDO_MOVE) changed = now == 1 && undo_gone(r->path);
    else if (r->op == UNDO_WRITE) changed = now != 1 || !undo_sum_eq(&r->before, &r->after);
    else changed = now != 0;
    if (!changed) {
        undo_drop(slot);
        return;
    }
    r->state = UNDO_DONE;
    undo_save(slot, r);
}

static int undo_find(uint32_t seq) {
    for (int i = 0; i < UNDO_RECS; i++) if (s_undo[i].state != UNDO_FREE && s_undo[i].seq == seq) return i;
    return -1;
}

#endif
