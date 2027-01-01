#include "agent.h"
#include "kmutex.h"
#include "process.h"
#include "scheduler.h"
#include "timer.h"
#include "rtc.h"
#include "sha256.h"
#include "vfs.h"
#include "errno.h"
#include "serial.h"
#include "io.h"
#include "vga.h"
#include "signal.h"
#include "kheap.h"
#include "tmpfs.h"
#include "pagecache.h"
#include "stress.h"

static size_t kstrlen(const char* s) {
    size_t len = 0;
    while (s && s[len]) len++;
    return len;
}

static int kstrncmp(const char* s1, const char* s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)s1[i] != (unsigned char)s2[i])
            return (int)((unsigned char)s1[i] - (unsigned char)s2[i]);
        if (s1[i] == '\0') return 0;
    }
    return 0;
}

static void kstrncpy(char* dest, const char* src, size_t n) {
    if (!dest || n == 0) return;
    size_t i = 0;
    while (src && src[i] && i + 1 < n) {
        dest[i] = src[i];
        i++;
    }
    dest[i] = '\0';
}

static agent_t s_agents[MAX_AGENTS];
static kmutex_t s_agent_lock;
static int s_killswitch_active = 0;

/* Audit log ring buffer */
static audit_entry_t s_audit_entries[MAX_AUDIT_ENTRIES];
static uint32_t s_audit_head = 0;
static uint32_t s_audit_count = 0;
static uint32_t s_audit_seq = 1;
static uint8_t  s_current_hash[32];

static const char* const s_event_names[] = {
    "UNKNOWN",
    "SYSCALL_ALLOWED_SENSITIVE",
    "DENIED",
    "BUDGET_EXCEEDED",
    "SPAWN",
    "KILL",
    "APPROVAL_REQUEST",
    "APPROVAL_GRANT",
    "APPROVAL_DENY",
    "BUS_REGISTER",
    "BUS_CALL",
    "BUS_DENIED",
    "BUS_APPROVAL",
    "KILLSWITCH",
    "WINDOW_ACTION",
    "MEM_PUT",
    "MEM_SEARCH",
    "MEM_FORGET",
    "MEM_ADMIN"
};

const char* agent_event_name(uint32_t event_type) {
    if (event_type >= sizeof(s_event_names) / sizeof(s_event_names[0]))
        return "UNKNOWN";
    return s_event_names[event_type];
}

const char* agent_sc_profile_name(uint32_t profile) {
    switch (profile) {
        case AGENT_SC_PROFILE_STANDARD:          return "standard";
        case AGENT_SC_PROFILE_READONLY_RESEARCH: return "readonly-research";
        case AGENT_SC_PROFILE_NO_NETWORK:        return "no-network";
        case AGENT_SC_PROFILE_NO_EXEC:           return "no-exec";
        case AGENT_SC_PROFILE_STRICT:            return "strict";
        default:                                 return "unknown";
    }
}

static int agent_sc_profile_is_subset(uint32_t child, uint32_t parent) {
    if (child > AGENT_SC_PROFILE_MAX || parent > AGENT_SC_PROFILE_MAX) return 0;
    if (parent == AGENT_SC_PROFILE_STANDARD) return 1;
    if (child == AGENT_SC_PROFILE_STRICT) return 1; /* strict is subset of every profile */
    if (child == parent) return 1;
    /* readonly-research blocks writes & network, so it is narrower than no-network */
    if (parent == AGENT_SC_PROFILE_NO_NETWORK && child == AGENT_SC_PROFILE_READONLY_RESEARCH) return 1;
    return 0;
}

static void bin_to_hex(const uint8_t* bin, size_t len, char* hex) {
    const char hex_chars[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        hex[i * 2]     = hex_chars[(bin[i] >> 4) & 0x0F];
        hex[i * 2 + 1] = hex_chars[bin[i] & 0x0F];
    }
    hex[len * 2] = '\0';
}

void agent_init(void) {
    kmutex_init(&s_agent_lock, "agent");
    for (int i = 0; i < MAX_AGENTS; i++) {
        memset(&s_agents[i], 0, sizeof(agent_t));
        s_agents[i].id = i + 1;
        s_agents[i].state = AGENT_STATE_UNUSED;
    }
    memset(s_audit_entries, 0, sizeof(s_audit_entries));
    memset(s_current_hash, 0, sizeof(s_current_hash));
    s_audit_head = 0;
    s_audit_count = 0;
    s_audit_seq = 1;
}

agent_t* agent_get_by_id(int id) {
    if (id < 1 || id > MAX_AGENTS) return NULL;
    agent_t* ag = &s_agents[id - 1];
    if (!ag->in_use) return NULL;
    return ag;
}

int agent_is_runnable(int agent_id) {
    if (agent_id <= 0) return 1;
    if (agent_id > MAX_AGENTS) return 0;
    agent_t* ag = &s_agents[agent_id - 1];
    if (!ag->in_use) return 0;
    return (ag->state == AGENT_STATE_RUNNING);
}

static void agent_audit_log_locked(int agent_id, uint32_t event_type, const char* detail) {
    uint64_t af = irq_save();
    audit_entry_t* entry = &s_audit_entries[s_audit_head];
    memcpy(entry->prev_hash, s_current_hash, 32);

    entry->payload.seq = s_audit_seq++;
    entry->payload.agent_id = (uint32_t)agent_id;
    entry->payload.tick = timer_get_ticks();
    entry->payload.wall_time = rtc_get_epoch();
    entry->payload.event_type = event_type;

    memset(entry->payload.detail, 0, sizeof(entry->payload.detail));
    if (detail) {
        int i = 0;
        while (detail[i] && i < (int)(sizeof(entry->payload.detail) - 1)) {
            entry->payload.detail[i] = detail[i];
            i++;
        }
        entry->payload.detail[i] = '\0';
    }

    /* Compute hash: SHA256(prev_hash || payload) */
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, entry->prev_hash, 32);
    sha256_update(&ctx, (const uint8_t*)&entry->payload, sizeof(audit_payload_t));
    sha256_final(&ctx, entry->hash);

    memcpy(s_current_hash, entry->hash, 32);

    s_audit_head = (s_audit_head + 1) % MAX_AUDIT_ENTRIES;
    if (s_audit_count < MAX_AUDIT_ENTRIES)
        s_audit_count++;
    irq_restore(af);
}

void agent_audit_log(int agent_id, uint32_t event_type, const char* detail) {
    /* ISR-safe: uses irq_save() inside agent_audit_log_locked so timer IRQ0
       (agent_charge_cpu) can log BUDGET_EXCEEDED without calling sleeping kmutex_lock */
    agent_audit_log_locked(agent_id, event_type, detail);
}

static int path_matches_prefix(const char* path, const char* prefix) {
    if (!path || !prefix || !prefix[0]) return 0;
    if (prefix[0] == '/' && prefix[1] == '\0') return 1; /* "/" covers all */
    size_t plen = kstrlen(prefix);
    if (kstrncmp(path, prefix, plen) != 0) return 0;
    if (path[plen] == '\0' || path[plen] == '/' || prefix[plen - 1] == '/' || prefix[plen - 1] == '.') return 1;
    return 0;
}

/* Places that decide what agents may do or that can reverse what they did. No agent reaches
 * them, however wide its prefixes are. FAT names ignore case, so this match does too. */
static const struct { const char* path; int hide; } s_guarded[] = {
    { "/var/lib/undo", 1 },   /* copies of files from before agents changed them */
    { "/var/lib/agentd", 1 }, /* the user's approvals of standing agents */
    { "/etc/myos", 0 },       /* trusted apps and desktop settings */
};

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

/* Is path the guarded folder g (in small letters) or inside it? above: also match folders that
 * contain it, for calls that move or remove them */
static int inside_folder(const char* path, const char* g, int above) {
    size_t n = 0;
    while (g[n] && lower(path[n]) == g[n]) n++;
    if (!g[n]) return path[n] == '\0' || path[n] == '/';
    return above && path[n] == '\0' && (g[n] == '/' || n <= 1);
}

static int path_guarded(const char* path, int write, int above) {
    for (size_t i = 0; i < sizeof(s_guarded) / sizeof(s_guarded[0]); i++)
        if ((write || s_guarded[i].hide) && inside_folder(path, s_guarded[i].path, above)) return 1;
    return 0;
}

/* Budgets of a team are shared: what a helper uses also counts against every agent above it.
 * The parent links form no loops, because an ended agent's slot is only reused after its
 * helpers have ended and links to it are cleared. The bound is a second safety. */
static uint32_t chain_left(const agent_t* ag, int net) {
    uint32_t left = 0x7FFFFFFF;
    for (int i = 0; ag && i < AGENT_MAX_DEPTH; i++) {
        uint32_t max = net ? ag->budget.max_net_bytes : ag->budget.max_tokens;
        uint32_t used = net ? ag->usage.net_bytes_used : ag->usage.tokens_used;
        if (max > 0) {
            uint32_t l = used >= max ? 0 : max - used;
            if (l < left) left = l;
        }
        ag = agent_get_by_id(ag->parent_agent_id);
    }
    return left;
}

/* Returns 1 when the agent or one above it is now over its budget */
static int chain_charge(agent_t* ag, uint32_t n, int net, uint32_t* used_out, uint32_t* max_out) {
    int exceeded = 0;
    for (int i = 0; ag && i < AGENT_MAX_DEPTH; i++) {
        uint32_t* used = net ? &ag->usage.net_bytes_used : &ag->usage.tokens_used;
        uint32_t max = net ? ag->budget.max_net_bytes : ag->budget.max_tokens;
        *used = *used + n < *used ? UINT32_MAX : *used + n;
        if (max > 0 && *used > max && !exceeded) {
            exceeded = 1;
            *used_out = *used;
            *max_out = max;
        }
        ag = agent_get_by_id(ag->parent_agent_id);
    }
    return exceeded;
}

/* A helper gets no more of any resource than its parent has. 0 means unlimited. */
static int narrow_budget(agent_budget_t* b, const agent_t* parent) {
    uint32_t tokens = chain_left(parent, 0), net = chain_left(parent, 1);
    if (tokens == 0) return -EDQUOT;
    if (net == 0) net = 1;
    uint32_t* c = (uint32_t*)b;
    const uint32_t* p = (const uint32_t*)&parent->budget;
    for (size_t i = 0; i < sizeof(*b) / sizeof(uint32_t); i++)
        if (p[i] > 0 && (c[i] == 0 || c[i] > p[i])) c[i] = p[i];
    if (tokens < 0x7FFFFFFF && (b->max_tokens == 0 || b->max_tokens > tokens)) b->max_tokens = tokens;
    if (net < 0x7FFFFFFF && (b->max_net_bytes == 0 || b->max_net_bytes > net)) b->max_net_bytes = net;
    return 0;
}

/* Limits on how deep and how wide one agent's helpers may go */
static const char* team_limit(const agent_t* parent) {
    int depth = 1, helpers = 0;
    for (const agent_t* a = parent; a && a->parent_agent_id > 0 && depth < AGENT_MAX_DEPTH; depth++)
        a = agent_get_by_id(a->parent_agent_id);
    if (depth >= AGENT_MAX_DEPTH) return "agent_create: helpers nested too deep";
    for (int i = 0; i < MAX_AGENTS; i++)
        if (s_agents[i].in_use && s_agents[i].state != AGENT_STATE_KILLED && s_agents[i].parent_agent_id == parent->id)
            helpers++;
    return helpers >= AGENT_MAX_HELPERS ? "agent_create: too many helpers" : NULL;
}

int agent_create_kernel(const char* name, const agent_caps_t* caps, const agent_budget_t* budget, int owner_pid, int parent_agent_id) {
    if (!name || !caps || !budget) return -EINVAL;
    if (caps->syscall_profile > AGENT_SC_PROFILE_MAX) return -EINVAL;

    kmutex_lock(&s_agent_lock);

    agent_budget_t limits = *budget;

    /* Delegation check: if created by an agent, verify CAP_SPAWN and narrowing */
    if (parent_agent_id > 0) {
        agent_t* parent = agent_get_by_id(parent_agent_id);
        if (!parent || parent->state != AGENT_STATE_RUNNING) {
            kmutex_unlock(&s_agent_lock);
            return -EACCES;
        }

        if (!(parent->caps.mask & CAP_SPAWN)) {
            kmutex_unlock(&s_agent_lock);
            agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: missing CAP_SPAWN");
            serial_printf("[agent %d] DENIED: agent_create missing CAP_SPAWN\n", parent_agent_id);
            return -EACCES;
        }

        /* Child mask must be subset of parent mask */
        if ((caps->mask & ~parent->caps.mask) != 0) {
            kmutex_unlock(&s_agent_lock);
            agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: bitmask widening attempted");
            serial_printf("[agent %d] DENIED: capability bitmask widening attempted\n", parent_agent_id);
            return -EACCES;
        }

        /* Check that child prefixes are sub-prefixes of parent's allowed prefixes */
        for (uint32_t i = 0; i < caps->num_fs_read && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_fs_read && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->fs_read[i].prefix, parent->caps.fs_read[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: fs_read widening attempted");
                serial_printf("[agent %d] DENIED: fs_read prefix '%s' widening attempted\n", parent_agent_id, caps->fs_read[i].prefix);
                return -EACCES;
            }
        }

        for (uint32_t i = 0; i < caps->num_fs_write && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_fs_write && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->fs_write[i].prefix, parent->caps.fs_write[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: fs_write widening attempted");
                serial_printf("[agent %d] DENIED: fs_write prefix '%s' widening attempted\n", parent_agent_id, caps->fs_write[i].prefix);
                return -EACCES;
            }
        }

        for (uint32_t i = 0; i < caps->num_exec && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_exec && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->exec[i].prefix, parent->caps.exec[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: exec widening attempted");
                serial_printf("[agent %d] DENIED: exec prefix '%s' widening attempted\n", parent_agent_id, caps->exec[i].prefix);
                return -EACCES;
            }
        }

        for (uint32_t i = 0; i < caps->num_connect && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_connect && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->connect[i].prefix, parent->caps.connect[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: connect widening attempted");
                serial_printf("[agent %d] DENIED: connect prefix '%s' widening attempted\n", parent_agent_id, caps->connect[i].prefix);
                return -EACCES;
            }
        }

        for (uint32_t i = 0; i < caps->num_bus_call && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_bus_call && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->bus_call[i].prefix, parent->caps.bus_call[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: bus_call widening attempted");
                serial_printf("[agent %d] DENIED: bus_call prefix '%s' widening attempted\n", parent_agent_id, caps->bus_call[i].prefix);
                return -EACCES;
            }
        }

        for (uint32_t i = 0; i < caps->num_bus_provide && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_bus_provide && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->bus_provide[i].prefix, parent->caps.bus_provide[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: bus_provide widening attempted");
                serial_printf("[agent %d] DENIED: bus_provide prefix '%s' widening attempted\n", parent_agent_id, caps->bus_provide[i].prefix);
                return -EACCES;
            }
        }

        for (uint32_t i = 0; i < caps->num_window_observe && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_window_observe && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->window_observe[i].prefix, parent->caps.window_observe[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: window_observe widening attempted");
                serial_printf("[agent %d] DENIED: window_observe prefix '%s' widening attempted\n", parent_agent_id, caps->window_observe[i].prefix);
                return -EACCES;
            }
        }

        for (uint32_t i = 0; i < caps->num_window_act && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_window_act && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->window_act[i].prefix, parent->caps.window_act[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: window_act widening attempted");
                serial_printf("[agent %d] DENIED: window_act prefix '%s' widening attempted\n", parent_agent_id, caps->window_act[i].prefix);
                return -EACCES;
            }
        }

        for (uint32_t i = 0; i < caps->num_mem_read && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_mem_read && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->mem_read[i].prefix, parent->caps.mem_read[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: mem_read widening attempted");
                serial_printf("[agent %d] DENIED: mem_read prefix '%s' widening attempted\n", parent_agent_id, caps->mem_read[i].prefix);
                return -EACCES;
            }
        }

        for (uint32_t i = 0; i < caps->num_mem_write && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_mem_write && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->mem_write[i].prefix, parent->caps.mem_write[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: mem_write widening attempted");
                serial_printf("[agent %d] DENIED: mem_write prefix '%s' widening attempted\n", parent_agent_id, caps->mem_write[i].prefix);
                return -EACCES;
            }
        }

        for (uint32_t i = 0; i < caps->num_net_http && i < MAX_PATH_RULES; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < parent->caps.num_net_http && j < MAX_PATH_RULES; j++) {
                if (path_matches_prefix(caps->net_http[i].prefix, parent->caps.net_http[j].prefix)) {
                    ok = 1; break;
                }
            }
            if (!ok) {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: net_http widening attempted");
                serial_printf("[agent %d] DENIED: net_http prefix '%s' widening attempted\n", parent_agent_id, caps->net_http[i].prefix);
                return -EACCES;
            }
        }

        /* Check principal: child can only inherit or set <parent>/<subname> */
        if (caps->principal[0] != '\0') {
            int plen = 0;
            while (parent->principal[plen]) plen++;
            int match = 1;
            for (int k = 0; k < plen; k++) {
                if (caps->principal[k] != parent->principal[k]) { match = 0; break; }
            }
            if (!match || caps->principal[plen] != '/' || caps->principal[plen + 1] == '\0') {
                kmutex_unlock(&s_agent_lock);
                agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: principal widening attempted");
                serial_printf("[agent %d] DENIED: principal '%s' widening from '%s'\n", parent_agent_id, caps->principal, parent->principal);
                return -EACCES;
            }
        }

        /* Check model_backends narrowing */
        uint32_t p_mb = parent->caps.model_backends ? parent->caps.model_backends : MODEL_BACKEND_ALL;
        uint32_t c_mb = caps->model_backends ? caps->model_backends : p_mb;
        if ((c_mb & ~p_mb) != 0) {
            kmutex_unlock(&s_agent_lock);
            agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: model_backends widening attempted");
            serial_printf("[agent %d] DENIED: model_backends widening attempted\n", parent_agent_id);
            return -EACCES;
        }

        /* Check syscall_profile narrowing (cannot widen to less restrictive profile) */
        if (!agent_sc_profile_is_subset(caps->syscall_profile, parent->caps.syscall_profile)) {
            kmutex_unlock(&s_agent_lock);
            agent_audit_log(parent_agent_id, AUDIT_EVENT_DENIED, "agent_create: syscall_profile widening attempted");
            serial_printf("[agent %d] DENIED: syscall_profile '%s' widens parent '%s'\n",
                          parent_agent_id,
                          agent_sc_profile_name(caps->syscall_profile),
                          agent_sc_profile_name(parent->caps.syscall_profile));
            return -EACCES;
        }

        const char* limit = team_limit(parent);
        int berr = limit ? 0 : narrow_budget(&limits, parent);
        if (limit || berr < 0) {
            kmutex_unlock(&s_agent_lock);
            if (!limit) limit = "agent_create: no tokens left to share";
            agent_audit_log(parent_agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, limit);
            serial_printf("[agent %d] DENIED: %s\n", parent_agent_id, limit);
            return berr < 0 ? berr : -EAGAIN;
        }
    }

    int slot = -1;
    for (int i = 0; i < MAX_AGENTS; i++) {
        if (!s_agents[i].in_use) {
            slot = i;
            break;
        }
    }

    if (slot < 0) {
        static int s_next_reuse_slot = 0;
        for (int i = 0; i < MAX_AGENTS; i++) {
            int candidate = (s_next_reuse_slot + i) % MAX_AGENTS;
            if (s_agents[candidate].state == AGENT_STATE_KILLED &&
                !s_agents[candidate].reclaiming_memory &&
                s_agents[candidate].usage.procs_count == 0 &&
                s_agents[candidate].usage.mem_pages == 0) {
                slot = candidate;
                s_next_reuse_slot = (candidate + 1) % MAX_AGENTS;
                break;
            }
        }
    }

    if (slot < 0) {
        kmutex_unlock(&s_agent_lock);
        return -ENOMEM;
    }

    agent_t* ag = &s_agents[slot];
    memset(ag, 0, sizeof(agent_t));
    /* Ended helpers of the slot's last owner must not count as helpers of the new one */
    for (int i = 0; i < MAX_AGENTS; i++)
        if (s_agents[i].parent_agent_id == slot + 1) s_agents[i].parent_agent_id = 0;
    ag->id = slot + 1;
    kstrncpy(ag->name, name, AGENT_NAME_MAX - 1);
    ag->name[AGENT_NAME_MAX - 1] = '\0';
    ag->owner_pid = owner_pid;
    ag->parent_agent_id = parent_agent_id;
    /* During an emergency stop a new agent is suspended like all others: no process can join it
     * until the stop is lifted, or the user resumes this one agent */
#ifndef MYOS_MUTATE_KILLSWITCH_NEW
    ag->state = s_killswitch_active ? AGENT_STATE_SUSPENDED : AGENT_STATE_RUNNING;
#else
    ag->state = AGENT_STATE_RUNNING;
#endif
    ag->caps = *caps;
    if (caps->principal[0] != '\0') {
        kstrncpy(ag->principal, caps->principal, 31);
    } else if (parent_agent_id > 0) {
        agent_t* parent = agent_get_by_id(parent_agent_id);
        kstrncpy(ag->principal, parent ? parent->principal : ag->name, 31);
    } else {
        kstrncpy(ag->principal, ag->name, 31);
    }
    ag->principal[31] = '\0';
    if (ag->caps.model_backends == 0) {
        if (parent_agent_id > 0) {
            agent_t* parent = agent_get_by_id(parent_agent_id);
            ag->caps.model_backends = parent ? parent->caps.model_backends : MODEL_BACKEND_ALL;
        } else {
            ag->caps.model_backends = MODEL_BACKEND_ALL;
        }
    }
    ag->budget = limits;
    if (ag->budget.max_threads == 0) ag->budget.max_threads = 16;
    ag->usage.cpu_ticks = 0;
    ag->usage.mem_pages = 0;
    ag->usage.procs_count = 0;
    ag->usage.tokens_used = 0;
    ag->in_use = 1;

    int new_id = ag->id;
    kmutex_unlock(&s_agent_lock);

    char detail[64];
    detail[0] = '\0';
    int p = 0;
    for (int i = 0; name[i] && p < 40; i++) detail[p++] = name[i];
    detail[p] = '\0';
    agent_audit_log(new_id, AUDIT_EVENT_SPAWN, detail);
    serial_printf("[agent %d] Created agent '%s' (owner PID %d)\n", new_id, ag->name, owner_pid);

    return new_id;
}

int agent_attach_proc(int agent_id, process_t* p) {
    if (!p) return -EINVAL;

    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag || ag->state != AGENT_STATE_RUNNING) {
        int busy = ag && ag->state == AGENT_STATE_SUSPENDED;
        kmutex_unlock(&s_agent_lock);
        return busy ? -EBUSY : -EINVAL;
    }

    /* If process was already bound to an agent, decrement previous agent's proc count */
    if (p->agent_id > 0 && p->agent_id <= MAX_AGENTS) {
        agent_t* prev = &s_agents[p->agent_id - 1];
        if (prev->in_use && prev->usage.procs_count > 0)
            prev->usage.procs_count--;
    }

    p->agent_id = agent_id;
    p->as.agent_id = agent_id;
    if (p->group) {
        p->group->agent_id = agent_id;
        p->group->as.agent_id = agent_id;
    }
    ag->usage.procs_count++;
    ag->usage.threads_count++;
    kmutex_unlock(&s_agent_lock);

    /* Sanitize inherited file descriptors (fd >= 3):
     * Close non-standard descriptors pointing to vnodes outside allowed prefixes */
    if (p->fds) {
        for (int fd = 3; fd < MAX_FDS; fd++) {
            if (p->fds[fd]) {
                open_file_t* of = p->fds[fd];
                if (of->type == OPEN_FILE_VNODE && of->path[0]) {
                    int r_ok = (agent_check_access(p, CAP_FS_READ, of->path, "inherit_fd") == 0);
                    int w_ok = (agent_check_access(p, CAP_FS_WRITE, of->path, "inherit_fd") == 0);
                    if (!r_ok && !w_ok) {
                        p->fds[fd] = 0;
                        if (p->fd_flags) p->fd_flags[fd] = 0;
                        vfs_close(of);
                    }
                }
            }
        }
    }

    agent_audit_log(agent_id, AUDIT_EVENT_SYSCALL_ALLOWED_SENSITIVE, "attach_proc");
    return 0;
}

int agent_kill_kernel(int agent_id) {
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) {
        kmutex_unlock(&s_agent_lock);
        return -EINVAL;
    }

    if (ag->state == AGENT_STATE_KILLED) {
        kmutex_unlock(&s_agent_lock);
        return 0;
    }
    ag->state = AGENT_STATE_KILLED;
    ag->reclaiming_memory = 1;
    kmutex_unlock(&s_agent_lock);

    /* Terminate all processes in this agent */
    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t* proc = process_table_entry(i);
        if (proc && proc->state != PROC_UNUSED && proc->state != PROC_ZOMBIE && proc->agent_id == agent_id) {
            sig_send(proc, SIGKILL);
        }
    }

    /* Its helpers end with it. No new one can appear: creating needs a running parent. The
     * recursion is at most AGENT_MAX_DEPTH deep. */
    for (int i = 0; i < MAX_AGENTS; i++)
        if (s_agents[i].in_use && s_agents[i].state != AGENT_STATE_KILLED && s_agents[i].parent_agent_id == agent_id)
            agent_kill_kernel(s_agents[i].id);

    tmpfs_reclaim_agent(agent_id);
    pagecache_reclaim_agent(agent_id);
    kmutex_lock(&s_agent_lock);
    ag->reclaiming_memory = 0;
    agent_audit_log(agent_id, AUDIT_EVENT_KILL, "agent_kill");
    kmutex_unlock(&s_agent_lock);
    serial_printf("[agent %d] Killed\n", agent_id);
    return 0;
}

int agent_suspend_kernel(int agent_id) {
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag || !ag->in_use) {
        kmutex_unlock(&s_agent_lock);
        return -EINVAL;
    }
#ifndef MYOS_MUTATE_AGENT_KILLED_SUSPEND
    if (ag->state == AGENT_STATE_KILLED) {
        kmutex_unlock(&s_agent_lock);
        agent_audit_log(agent_id, AUDIT_EVENT_DENIED, "agent_suspend on killed agent denied");
        return -EINVAL;
    }
#endif

    ag->state = AGENT_STATE_SUSPENDED;
    kmutex_unlock(&s_agent_lock);

    agent_audit_log(agent_id, AUDIT_EVENT_SYSCALL_ALLOWED_SENSITIVE, "agent_suspend");
    serial_printf("[agent %d] Suspended\n", agent_id);
    return 0;
}

int agent_resume_kernel(int agent_id) {
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag || !ag->in_use) {
        kmutex_unlock(&s_agent_lock);
        return -EINVAL;
    }
#ifndef MYOS_MUTATE_AGENT_KILLED_SUSPEND
    if (ag->state == AGENT_STATE_KILLED) {
        kmutex_unlock(&s_agent_lock);
        agent_audit_log(agent_id, AUDIT_EVENT_DENIED, "agent_resume on killed agent denied");
        return -EINVAL;
    }
#endif

    ag->state = AGENT_STATE_RUNNING;
    kmutex_unlock(&s_agent_lock);

    agent_audit_log(agent_id, AUDIT_EVENT_SYSCALL_ALLOWED_SENSITIVE, "agent_resume");
    serial_printf("[agent %d] Resumed\n", agent_id);
    return 0;
}

int agent_get_info(int agent_id, agent_info_t* info) {
    if (!info) return -EINVAL;

    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) {
        kmutex_unlock(&s_agent_lock);
        return -ENOENT;
    }

    info->id = ag->id;
    kstrncpy(info->name, ag->name, AGENT_NAME_MAX - 1);
    info->name[AGENT_NAME_MAX - 1] = '\0';
    kstrncpy(info->principal, ag->principal, 31);
    info->principal[31] = '\0';
    info->owner_pid = ag->owner_pid;
    info->parent_agent_id = ag->parent_agent_id;
    info->state = ag->state;
    info->caps = ag->caps;
    info->budget = ag->budget;
    info->usage = ag->usage;

    kmutex_unlock(&s_agent_lock);
    return 0;
}

void agent_charge_cpu(int agent_id, uint32_t ticks) {
    if (agent_id <= 0 || agent_id > MAX_AGENTS) return;
    agent_t* ag = &s_agents[agent_id - 1];
    if (!ag->in_use) return;

    ag->usage.cpu_ticks += ticks;
    if (ag->budget.max_cpu_ticks > 0 && ag->usage.cpu_ticks >= ag->budget.max_cpu_ticks) {
        if (ag->state == AGENT_STATE_RUNNING) {
            ag->state = AGENT_STATE_SUSPENDED;
            agent_audit_log(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, "cpu limit exceeded; suspended");
            serial_printf("[agent %d] BUDGET EXCEEDED: cpu ticks %u >= limit %u; suspended\n",
                    agent_id, ag->usage.cpu_ticks, ag->budget.max_cpu_ticks);
        }
    }
}

static int agent_reserve_mem(int agent_id, uint32_t pages, const char* detail, int commit) {
    uint64_t flags = irq_save();
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) {
        irq_restore(flags);
        return 1;
    }
    if (ag->state == AGENT_STATE_KILLED) {
        irq_restore(flags);
        return 0;
    }
    uint64_t total = (uint64_t)ag->usage.mem_pages + pages;
    uint32_t limit = ag->budget.max_mem_pages;
    if (total > UINT32_MAX || (limit != 0 && total > limit)) {
        if (detail) { /* without: the caller has a way to do with less */
            agent_audit_log(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, detail);
            serial_printf("[agent %d] BUDGET EXCEEDED: mem pages %u + %u > limit %u\n",
                          agent_id, ag->usage.mem_pages, pages, limit);
        }
        irq_restore(flags);
        return 0;
    }
    if (commit) ag->usage.mem_pages = (uint32_t)total;
    irq_restore(flags);
    return 1;
}

int agent_check_mem(int agent_id, uint32_t pages) {
    return agent_reserve_mem(agent_id, pages, "mem limit exceeded at allocation request", 0);
}

int agent_try_charge_mem(int agent_id, uint32_t pages, const char* detail) {
    return agent_reserve_mem(agent_id, pages, detail, 1);
}

void agent_uncharge_mem(int agent_id, uint32_t pages) {
    uint64_t flags = irq_save();
    agent_t* ag = agent_get_by_id(agent_id);
    if (ag) {
        if (pages <= ag->usage.mem_pages) {
            ag->usage.mem_pages -= pages;
        } else {
            serial_printf("[agent %d] ASSERTION FAILED: invalid memory refund (%u > %u)\n",
                          agent_id, pages, ag->usage.mem_pages);
        }
    }
    irq_restore(flags);
}

int agent_can_fork(int agent_id) {
    if (agent_id <= 0 || agent_id > MAX_AGENTS) return 1;
    agent_t* ag = &s_agents[agent_id - 1];
    if (!ag->in_use) return 1;

    if (ag->budget.max_procs > 0 && ag->usage.procs_count >= ag->budget.max_procs) {
        agent_audit_log(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, "fork denied: max_procs exceeded");
        serial_printf("[agent %d] BUDGET EXCEEDED: fork denied, procs %u >= limit %u\n",
                agent_id, ag->usage.procs_count, ag->budget.max_procs);
        return 0;
    }
    ag->usage.procs_count++;
    return 1;
}

int agent_can_clone_thread(int agent_id) {
    if (agent_id <= 0 || agent_id > MAX_AGENTS) return 1;
    agent_t* ag = &s_agents[agent_id - 1];
    if (!ag->in_use) return 1;

    uint32_t limit = ag->budget.max_threads > 0 ? ag->budget.max_threads : 16;
    if (ag->usage.threads_count >= limit) {
        agent_audit_log(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, "clone denied: max_threads exceeded");
        serial_printf("[agent %d] BUDGET EXCEEDED: clone denied, threads %u >= limit %u\n",
                agent_id, ag->usage.threads_count, limit);
        return 0;
    }
    return 1;
}

void agent_thread_cloned(int agent_id) {
    if (agent_id <= 0 || agent_id > MAX_AGENTS) return;
    agent_t* ag = &s_agents[agent_id - 1];
    if (!ag->in_use) return;
    ag->usage.threads_count++;
}

void agent_thread_exited(int agent_id) {
    if (agent_id <= 0 || agent_id > MAX_AGENTS) return;
    agent_t* ag = &s_agents[agent_id - 1];
    if (!ag->in_use) return;
    if (ag->usage.threads_count > 0)
        ag->usage.threads_count--;
}

void agent_proc_exited(int agent_id) {
    if (agent_id <= 0 || agent_id > MAX_AGENTS) return;
    agent_t* ag = &s_agents[agent_id - 1];
    if (!ag->in_use) return;
    if (ag->usage.procs_count > 0)
        ag->usage.procs_count--;
    if (ag->usage.threads_count > 0)
        ag->usage.threads_count--;
}

int agent_check_access(process_t* p, uint32_t cap_bit, const char* path, const char* op_name) {
    if (!p || p->agent_id <= 0) return 0; /* Unconfined non-agent process */
#ifdef MYOS_CANARY_CAP_ALLOW
    (void)cap_bit; (void)path; (void)op_name;
    return 0; /* Deliberate canary bug: bypass capability enforcement */
#endif

    agent_t* ag = agent_get_by_id(p->agent_id);
    if (!ag || ag->state != AGENT_STATE_RUNNING) {
        agent_audit_log(p->agent_id, AUDIT_EVENT_DENIED, "process in non-running agent");
        serial_printf("[agent %d] DENIED: %s (agent not running)\n", p->agent_id, op_name ? op_name : "syscall");
        return -EACCES;
    }

    /* Bitmask check */
    if (!(ag->caps.mask & cap_bit)) {
        char detail[64];
        detail[0] = '\0';
        int d = 0;
        const char* s = op_name ? op_name : "op";
        while (*s && d < 30) detail[d++] = *s++;
        detail[d++] = ':'; detail[d++] = ' ';
        detail[d++] = 'n'; detail[d++] = 'o'; detail[d++] = ' '; detail[d++] = 'c'; detail[d++] = 'a'; detail[d++] = 'p';
        detail[d] = '\0';
        agent_audit_log(ag->id, AUDIT_EVENT_DENIED, detail);
        serial_printf("[agent %d] DENIED: %s (missing cap bit 0x%x)\n", ag->id, op_name ? op_name : "syscall", cap_bit);
        return -EACCES;
    }

    /* Path prefix allowlist check */
    if (path) {
        char canon[256];
        vfs_path_canonical(path, p->cwd, canon, sizeof(canon));

        int ok = 0;
        int above = op_name && (kstrncmp(op_name, "rename", 6) == 0 || kstrncmp(op_name, "rmdir", 6) == 0);
        if ((cap_bit == CAP_FS_READ || cap_bit == CAP_FS_WRITE) && path_guarded(canon, cap_bit == CAP_FS_WRITE, above)) {
            ok = 0;
        } else if (cap_bit == CAP_FS_READ) {
            for (uint32_t i = 0; i < ag->caps.num_fs_read && i < MAX_PATH_RULES; i++) {
                if (path_matches_prefix(canon, ag->caps.fs_read[i].prefix)) {
                    ok = 1; break;
                }
            }
        } else if (cap_bit == CAP_FS_WRITE) {
#ifndef MYOS_MUTATE_PKG_INSTALL
            if ((inside_folder(canon, "/var/lib/mpkg", above) || inside_folder(canon, "/etc/mpkg", above)) &&
                !(ag->caps.mask & CAP_PKG_INSTALL)) {
                agent_audit_log(ag->id, AUDIT_EVENT_DENIED, "pkg_install: missing CAP_PKG_INSTALL");
                return -EACCES;
            }
#endif
            for (uint32_t i = 0; i < ag->caps.num_fs_write && i < MAX_PATH_RULES; i++) {
                if (path_matches_prefix(canon, ag->caps.fs_write[i].prefix)) {
                    ok = 1; break;
                }
            }
        } else if (cap_bit == CAP_EXEC) {
            for (uint32_t i = 0; i < ag->caps.num_exec && i < MAX_PATH_RULES; i++) {
                if (path_matches_prefix(canon, ag->caps.exec[i].prefix)) {
                    ok = 1; break;
                }
            }
        } else if (cap_bit == CAP_SOCKET_CONNECT) {
            for (uint32_t i = 0; i < ag->caps.num_connect && i < MAX_PATH_RULES; i++) {
                if (path_matches_prefix(canon, ag->caps.connect[i].prefix)) {
                    ok = 1; break;
                }
            }
        } else {
            ok = 1;
        }

        if (!ok) {
            char detail[64];
            int d = 0;
            const char* op = op_name ? op_name : "denied";
            while (*op && d < 20) detail[d++] = *op++;
            detail[d++] = ':'; detail[d++] = ' ';
            const char* c = canon;
            while (*c && d < 63) detail[d++] = *c++;
            detail[d] = '\0';
            agent_audit_log(ag->id, AUDIT_EVENT_DENIED, detail);
            static uint32_t s_denied_serial_cnt = 0;
            s_denied_serial_cnt++;
            if (s_denied_serial_cnt <= 64 || (s_denied_serial_cnt % 1000) == 0) {
                serial_printf("[agent %d] DENIED: %s on '%s'\n", ag->id, op_name ? op_name : "access", canon);
            }
            return -EACCES;
        }
    }

    return 0;
}

/* Helper to render the entire audit log as text for /proc/agents/log */
static void append_uint_to_buf(char* buf, int* pos, int max, uint32_t val) {
    char tmp[16];
    int i = 0;
    if (val == 0) {
        if (*pos < max - 1) buf[(*pos)++] = '0';
        return;
    }
    while (val > 0) {
        tmp[i++] = (char)('0' + (val % 10));
        val /= 10;
    }
    /* Truncate when the buffer is full. (Previously `i` was only decremented
       inside the bounds check, so a full /proc/agents/log buffer spun forever
       in the kernel holding s_agent_lock -- found by MYOS_STRESS seed 1005.) */
    while (i > 0) {
        if (*pos >= max - 1) break;
        buf[(*pos)++] = tmp[--i];
    }
}

static void append_str_to_buf(char* buf, int* pos, int max, const char* s) {
    if (!s) return;
    while (*s && *pos < max - 1) {
        buf[(*pos)++] = *s++;
    }
    buf[*pos] = '\0';
}

uint32_t agent_audit_first(void) {
    kmutex_lock(&s_agent_lock);
    uint32_t first = (uint32_t)s_audit_seq - (s_audit_count > 260U ? 260U : s_audit_count);
    kmutex_unlock(&s_agent_lock);
    return first;
}

int agent_audit_read(uint32_t first, uint32_t offset, uint8_t* buf, uint32_t count) {
    kmutex_lock(&s_agent_lock);

    /* One entry at a time; `text` is static and protected by the lock */
    static char text[512];
    uint32_t at = 0, copied = 0; /* position in the whole log, bytes given to the caller */

    uint32_t start_idx = (s_audit_head + MAX_AUDIT_ENTRIES - s_audit_count) % MAX_AUDIT_ENTRIES;
    uint32_t behind = (uint32_t)s_audit_seq - first; /* how far back the reader began */
    uint32_t first_k = behind < s_audit_count ? s_audit_count - behind : 0U;
    for (uint32_t k = first_k; k < s_audit_count && copied < count; k++) {
        int pos = 0;
        uint32_t idx = (start_idx + k) % MAX_AUDIT_ENTRIES;
        audit_entry_t* e = &s_audit_entries[idx];

        char prev_hex[65];
        char hash_hex[65];
        bin_to_hex(e->prev_hash, 32, prev_hex);
        bin_to_hex(e->hash, 32, hash_hex);

        append_str_to_buf(text, &pos, sizeof(text), "ENTRY seq=");
        append_uint_to_buf(text, &pos, sizeof(text), e->payload.seq);
        append_str_to_buf(text, &pos, sizeof(text), " id=");
        append_uint_to_buf(text, &pos, sizeof(text), e->payload.agent_id);
        append_str_to_buf(text, &pos, sizeof(text), " tick=");
        append_uint_to_buf(text, &pos, sizeof(text), e->payload.tick);
        append_str_to_buf(text, &pos, sizeof(text), " time=");
        append_uint_to_buf(text, &pos, sizeof(text), e->payload.wall_time);
        append_str_to_buf(text, &pos, sizeof(text), " type=");
        append_uint_to_buf(text, &pos, sizeof(text), e->payload.event_type);
        append_str_to_buf(text, &pos, sizeof(text), "(");
        append_str_to_buf(text, &pos, sizeof(text), agent_event_name(e->payload.event_type));
        append_str_to_buf(text, &pos, sizeof(text), ")");
        append_str_to_buf(text, &pos, sizeof(text), " detail=\"");
        append_str_to_buf(text, &pos, sizeof(text), e->payload.detail);
        append_str_to_buf(text, &pos, sizeof(text), "\" prev=");
        append_str_to_buf(text, &pos, sizeof(text), prev_hex);
        append_str_to_buf(text, &pos, sizeof(text), " hash=");
        append_str_to_buf(text, &pos, sizeof(text), hash_hex);
        append_str_to_buf(text, &pos, sizeof(text), "\n");

        uint32_t len = (uint32_t)pos, want = offset + copied;
        if (want < at + len) {
            uint32_t n = at + len - want;
            if (n > count - copied) n = count - copied;
            memcpy(buf + copied, text + (want - at), n);
            copied += n;
        }
        at += len;
    }

    kmutex_unlock(&s_agent_lock);
    return copied;
}

uint32_t agent_audit_size(void) {
    kmutex_lock(&s_agent_lock);
    uint32_t approx = s_audit_count * 200;
    kmutex_unlock(&s_agent_lock);
    return approx;
}

static int s_bus_daemon_pid = -1;
static int s_model_daemon_pid = -1;
static int s_net_daemon_pid = -1;

static int is_init_tree_process(process_t* p) {
    if (!p) return 0;
    if (p->pid == 1) return 1;
    process_t* cur = p;
    for (int depth = 0; depth < 16; depth++) {
        if (cur->pid == 1) return 1;
        if (cur->ppid <= 0 || cur->ppid == cur->pid) break;
        cur = process_find_by_pid(cur->ppid);
        if (!cur) break;
    }
    return 0;
}

int agent_bus_daemon_register(process_t* p) {
    if (!p) return -EINVAL;
    if (p->agent_id != 0) return -EPERM; /* must be non-agent */
    if (!is_init_tree_process(p)) return -EPERM; /* must be in init tree */

    kmutex_lock(&s_agent_lock);
    s_bus_daemon_pid = p->pid;
    kmutex_unlock(&s_agent_lock);

    serial_printf("[bus] Registered PID %d as intent bus daemon\n", p->pid);
    return 0;
}

int agent_is_bus_daemon(process_t* p) {
    if (!p) return 0;
    return (s_bus_daemon_pid > 0 && p->pid == s_bus_daemon_pid);
}

int agent_model_daemon_register(process_t* p) {
    if (!p) return -EINVAL;
    if (p->agent_id != 0) return -EPERM; /* must be non-agent */
    if (!is_init_tree_process(p)) return -EPERM; /* must be in init tree */

    kmutex_lock(&s_agent_lock);
    s_model_daemon_pid = p->pid;
    kmutex_unlock(&s_agent_lock);

    serial_printf("[model] Registered PID %d as model daemon\n", p->pid);
    return 0;
}

int agent_is_model_daemon(process_t* p) {
    if (!p) return 0;
    return (s_model_daemon_pid > 0 && p->pid == s_model_daemon_pid);
}

int agent_net_daemon_register(process_t* p) {
    if (!p) return -EINVAL;
    if (p->agent_id != 0) return -EPERM; /* must be non-agent */
    if (!is_init_tree_process(p)) return -EPERM; /* must be in init tree */

    kmutex_lock(&s_agent_lock);
    s_net_daemon_pid = p->pid;
    kmutex_unlock(&s_agent_lock);

    serial_printf("[net] Registered PID %d as net daemon\n", p->pid);
    return 0;
}

int agent_is_net_daemon(process_t* p) {
    if (!p) return 0;
    return (s_net_daemon_pid > 0 && p->pid == s_net_daemon_pid);
}

int agent_audit_append(int agent_id, uint32_t event_type, const char* detail) {
    process_t* me = scheduler_current();
    if (!agent_is_bus_daemon(me) && !agent_is_model_daemon(me) && !agent_is_net_daemon(me) && (!is_init_tree_process(me) || me->agent_id != 0)) return -EPERM;

    agent_audit_log(agent_id, event_type, detail);
    serial_printf("[bus] AUDIT: agent %d event %u (%s): %s\n",
            agent_id, event_type, agent_event_name(event_type), detail ? detail : "");
    return 0;
}

int agent_charge_tokens(int agent_id, uint32_t tokens) {
    process_t* me = scheduler_current();
    if (!agent_is_bus_daemon(me) && !agent_is_model_daemon(me)) {
        return -EPERM;
    }

    if (agent_id <= 0) return 0; /* unconfined */

    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) {
        kmutex_unlock(&s_agent_lock);
        return -ENOENT;
    }

    uint32_t used = 0, max = 0;
    int exceeded = chain_charge(ag, tokens, 0, &used, &max);
    kmutex_unlock(&s_agent_lock);

    if (exceeded) {
        char detail[64];
        detail[0] = '\0';
        int pos = 0;
        append_str_to_buf(detail, &pos, sizeof(detail), "token limit exceeded: ");
        append_uint_to_buf(detail, &pos, sizeof(detail), used);
        append_str_to_buf(detail, &pos, sizeof(detail), " > ");
        append_uint_to_buf(detail, &pos, sizeof(detail), max);
        agent_audit_log(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, detail);
        serial_printf("[agent %d] BUDGET EXCEEDED: %s\n", agent_id, detail);
        return -EDQUOT;
    }

    return 0;
}

int agent_tokens_left(int agent_id) {
    if (agent_id <= 0) return 0x7FFFFFFF;

    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) {
        kmutex_unlock(&s_agent_lock);
        return -ENOENT;
    }

    int left = (int)chain_left(ag, 0);
    kmutex_unlock(&s_agent_lock);
    return left;
}

int agent_charge_net(int agent_id, uint32_t bytes) {
    process_t* me = scheduler_current();
    if (!agent_is_bus_daemon(me) && !agent_is_net_daemon(me) && (!is_init_tree_process(me) || me->agent_id != 0)) {
        return -EPERM;
    }

    if (agent_id <= 0) return 0; /* unconfined */

    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) {
        kmutex_unlock(&s_agent_lock);
        return -ENOENT;
    }

    uint32_t used = 0, max = 0;
    int exceeded = chain_charge(ag, bytes, 1, &used, &max);
    kmutex_unlock(&s_agent_lock);

    if (exceeded) {
        char detail[64];
        detail[0] = '\0';
        int pos = 0;
        append_str_to_buf(detail, &pos, sizeof(detail), "net quota exceeded: ");
        append_uint_to_buf(detail, &pos, sizeof(detail), used);
        append_str_to_buf(detail, &pos, sizeof(detail), " > ");
        append_uint_to_buf(detail, &pos, sizeof(detail), max);
        agent_audit_log(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, detail);
        serial_printf("[agent %d] BUDGET EXCEEDED: %s\n", agent_id, detail);
        return -EDQUOT;
    }

    return 0;
}

int agent_net_left(int agent_id) {
    if (agent_id <= 0) return 0x7FFFFFFF;

    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) {
        kmutex_unlock(&s_agent_lock);
        return -ENOENT;
    }

    int left = (int)chain_left(ag, 1);
    kmutex_unlock(&s_agent_lock);
    return left;
}

static volatile int s_killswitch_pending = 0;

int agent_killswitch_active(void) {
    return s_killswitch_active;
}

void agent_killswitch_request(void) {
    s_killswitch_pending = 1;
}

void agent_killswitch_check_deferred(void) {
    if (!s_killswitch_pending) return;
    STRESS_PREEMPT("killswitch_before_lock", 2);
#ifdef MYOS_CANARY_KILLSWITCH_TWICE
    /* Deliberate canary bug: the timer handles the request in between, and it is handled again */
    uint64_t flags;
    asm volatile ("pushfq; popq %0" : "=r"(flags));
    for (uint32_t t = timer_get_ticks(); (flags & 0x200) && timer_get_ticks() - t < 2; ) asm volatile ("pause");
#endif
    if (!kmutex_trylock(&s_agent_lock)) {
        return;
    }
#ifndef MYOS_CANARY_KILLSWITCH_TWICE
    /* The timer may have handled this request since the first look. A second time would undo it. */
    if (!s_killswitch_pending) {
        kmutex_unlock(&s_agent_lock);
        return;
    }
#endif
    s_killswitch_pending = 0;
    s_killswitch_active = !s_killswitch_active;
    int state = s_killswitch_active;
    if (state) {
        for (int i = 0; i < MAX_AGENTS; i++) {
            if (s_agents[i].in_use && s_agents[i].state == AGENT_STATE_RUNNING) {
                s_agents[i].state = AGENT_STATE_SUSPENDED;
            }
        }
        agent_audit_log_locked(0, AUDIT_EVENT_KILLSWITCH, "KILLSWITCH: all agents suspended");
    } else {
        for (int i = 0; i < MAX_AGENTS; i++) {
            if (s_agents[i].in_use && s_agents[i].state == AGENT_STATE_SUSPENDED) {
                s_agents[i].state = AGENT_STATE_RUNNING;
            }
        }
        agent_audit_log_locked(0, AUDIT_EVENT_KILLSWITCH, "KILLSWITCH: agents resumed");
    }
    kmutex_unlock(&s_agent_lock);

    if (state) {
        serial_printf("\n[KILLSWITCH] Agents paused, press Ctrl+Alt+Esc again to resume\n");
    } else {
        serial_printf("\n[KILLSWITCH] Agents resumed\n");
    }
}

int agent_killswitch_toggle(void) {
    agent_killswitch_request();
    /* check_deferred() only trylocks s_agent_lock; if another thread holds it the toggle stays
     * pending. Wait until it has been applied so the returned state reflects this toggle. */
    for (int spins = 0; s_killswitch_pending && spins < 2000; spins++) {
        agent_killswitch_check_deferred();
        if (s_killswitch_pending) scheduler_yield();
    }
    return s_killswitch_active;
}

int agent_charge_open_fd(int agent_id) {
    if (agent_id <= 0) return 0;
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) { kmutex_unlock(&s_agent_lock); return 0; }
    if (ag->budget.max_open_fds > 0 && ag->usage.open_fds_count >= ag->budget.max_open_fds) {
        agent_audit_log_locked(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, "open_fds limit exceeded (-EMFILE)");
        kmutex_unlock(&s_agent_lock);
        return -EMFILE;
    }
    ag->usage.open_fds_count++;
    kmutex_unlock(&s_agent_lock);
    return 0;
}

void agent_uncharge_open_fd(int agent_id) {
    if (agent_id <= 0) return;
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (ag && ag->usage.open_fds_count > 0) ag->usage.open_fds_count--;
    kmutex_unlock(&s_agent_lock);
}

int agent_charge_epoll_watch(int agent_id) {
    if (agent_id <= 0) return 0;
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) { kmutex_unlock(&s_agent_lock); return 0; }
    if (ag->budget.max_epoll_watches > 0 && ag->usage.epoll_watches_count >= ag->budget.max_epoll_watches) {
        agent_audit_log_locked(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, "epoll_watches limit exceeded (-ENOSPC)");
        kmutex_unlock(&s_agent_lock);
        return -ENOSPC;
    }
    ag->usage.epoll_watches_count++;
    kmutex_unlock(&s_agent_lock);
    return 0;
}

void agent_uncharge_epoll_watch(int agent_id) {
    if (agent_id <= 0) return;
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (ag && ag->usage.epoll_watches_count > 0) ag->usage.epoll_watches_count--;
    kmutex_unlock(&s_agent_lock);
}

int agent_charge_eventfd(int agent_id) {
    if (agent_id <= 0) return 0;
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) { kmutex_unlock(&s_agent_lock); return 0; }
    if (ag->budget.max_eventfds > 0 && ag->usage.eventfds_count >= ag->budget.max_eventfds) {
        agent_audit_log_locked(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, "eventfds limit exceeded (-EDQUOT)");
        kmutex_unlock(&s_agent_lock);
        return -EDQUOT;
    }
    ag->usage.eventfds_count++;
    kmutex_unlock(&s_agent_lock);
    return 0;
}

void agent_uncharge_eventfd(int agent_id) {
    if (agent_id <= 0) return;
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (ag && ag->usage.eventfds_count > 0) ag->usage.eventfds_count--;
    kmutex_unlock(&s_agent_lock);
}

int agent_charge_timerfd(int agent_id) {
    if (agent_id <= 0) return 0;
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) { kmutex_unlock(&s_agent_lock); return 0; }
    if (ag->budget.max_timerfds > 0 && ag->usage.timerfds_count >= ag->budget.max_timerfds) {
        agent_audit_log_locked(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, "timerfds limit exceeded (-EDQUOT)");
        kmutex_unlock(&s_agent_lock);
        return -EDQUOT;
    }
    ag->usage.timerfds_count++;
    kmutex_unlock(&s_agent_lock);
    return 0;
}

void agent_uncharge_timerfd(int agent_id) {
    if (agent_id <= 0) return;
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (ag && ag->usage.timerfds_count > 0) ag->usage.timerfds_count--;
    kmutex_unlock(&s_agent_lock);
}

int agent_charge_signalfd(int agent_id) {
    if (agent_id <= 0) return 0;
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (!ag) { kmutex_unlock(&s_agent_lock); return 0; }
    if (ag->budget.max_signalfds > 0 && ag->usage.signalfds_count >= ag->budget.max_signalfds) {
        agent_audit_log_locked(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, "signalfds limit exceeded (-EDQUOT)");
        kmutex_unlock(&s_agent_lock);
        return -EDQUOT;
    }
    ag->usage.signalfds_count++;
    kmutex_unlock(&s_agent_lock);
    return 0;
}

void agent_uncharge_signalfd(int agent_id) {
    if (agent_id <= 0) return;
    kmutex_lock(&s_agent_lock);
    agent_t* ag = agent_get_by_id(agent_id);
    if (ag && ag->usage.signalfds_count > 0) ag->usage.signalfds_count--;
    kmutex_unlock(&s_agent_lock);
}
