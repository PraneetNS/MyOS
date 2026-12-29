#ifndef AGENT_H
#define AGENT_H

#include <stdint.h>
#include <stddef.h>
#include "config.h"

#define MAX_AGENTS CONFIG_AGENTS
#define MAX_PATH_RULES 8
#define MAX_PATH_PREFIX_LEN 64
#define AGENT_NAME_MAX 32
#define AGENT_MAX_DEPTH 3   /* an agent, its helpers, and their helpers */
#define AGENT_MAX_HELPERS 4 /* running helpers per agent */

/* Capability bitmask flags */
#define CAP_FS_READ         (1 << 0)
#define CAP_FS_WRITE        (1 << 1)
#define CAP_EXEC            (1 << 2)
#define CAP_SOCKET_CONNECT  (1 << 3)
#define CAP_WINDOW          (1 << 4)
#define CAP_SPAWN           (1 << 5)
#define CAP_NET_PROXY       (1 << 6)
#define CAP_BUS_CALL        (1 << 7)
#define CAP_BUS_PROVIDE     (1 << 8)
#define CAP_WINDOW_OBSERVE  (1 << 9)
#define CAP_WINDOW_ACT      (1 << 10)
#define CAP_WINDOW_SECRET   (1 << 11)
#define CAP_WINDOW_RAW      (1 << 12)
#define CAP_MEM_READ        (1 << 13)
#define CAP_MEM_WRITE       (1 << 14)
#define CAP_NET_RAW_INET    (1 << 15)
#define CAP_NET_HTTP        (1 << 16)
#define CAP_PKG_INSTALL     (1 << 17)

/* Model backend capability flags */
#define MODEL_BACKEND_LOCAL  (1 << 0)
#define MODEL_BACKEND_HOST   (1 << 1)
#define MODEL_BACKEND_ALL    (MODEL_BACKEND_LOCAL | MODEL_BACKEND_HOST)

/* Agent states */
typedef enum {
    AGENT_STATE_UNUSED = 0,
    AGENT_STATE_RUNNING = 1,
    AGENT_STATE_SUSPENDED = 2,
    AGENT_STATE_KILLED = 3
} agent_state_t;

/* Audit log event types */
#define AUDIT_EVENT_SYSCALL_ALLOWED_SENSITIVE 1
#define AUDIT_EVENT_DENIED                    2
#define AUDIT_EVENT_BUDGET_EXCEEDED           3
#define AUDIT_EVENT_SPAWN                     4
#define AUDIT_EVENT_KILL                      5
#define AUDIT_EVENT_APPROVAL_REQUEST          6
#define AUDIT_EVENT_APPROVAL_GRANT            7
#define AUDIT_EVENT_APPROVAL_DENY             8
#define AUDIT_EVENT_BUS_REGISTER              9
#define AUDIT_EVENT_BUS_CALL                  10
#define AUDIT_EVENT_BUS_DENIED                11
#define AUDIT_EVENT_BUS_APPROVAL              12
#define AUDIT_EVENT_KILLSWITCH                13
#define AUDIT_EVENT_WINDOW_ACTION             14
#define AUDIT_EVENT_MEM_PUT                   15
#define AUDIT_EVENT_MEM_SEARCH                16
#define AUDIT_EVENT_MEM_FORGET                17
#define AUDIT_EVENT_MEM_ADMIN                 18
#define AUDIT_EVENT_NET_HTTP                  19
#define AUDIT_EVENT_NET_DENIED                20

typedef struct {
    char prefix[MAX_PATH_PREFIX_LEN];
} agent_path_rule_t;

typedef struct {
    uint32_t mask; /* CAP_* bits */
    char principal[32]; /* Stable principal requested at creation */
    uint32_t num_fs_read;
    agent_path_rule_t fs_read[MAX_PATH_RULES];
    uint32_t num_fs_write;
    agent_path_rule_t fs_write[MAX_PATH_RULES];
    uint32_t num_exec;
    agent_path_rule_t exec[MAX_PATH_RULES];
    uint32_t num_connect;
    agent_path_rule_t connect[MAX_PATH_RULES];
    uint32_t num_bus_call;
    agent_path_rule_t bus_call[MAX_PATH_RULES];
    uint32_t num_bus_provide;
    agent_path_rule_t bus_provide[MAX_PATH_RULES];
    uint32_t num_window_observe;
    agent_path_rule_t window_observe[MAX_PATH_RULES];
    uint32_t num_window_act;
    agent_path_rule_t window_act[MAX_PATH_RULES];
    uint32_t num_mem_read;
    agent_path_rule_t mem_read[MAX_PATH_RULES];
    uint32_t num_mem_write;
    agent_path_rule_t mem_write[MAX_PATH_RULES];
    uint32_t num_net_http;
    agent_path_rule_t net_http[MAX_PATH_RULES];
    uint32_t model_backends; /* Bitmask of allowed backends: 0 = MODEL_BACKEND_ALL */
    uint32_t syscall_profile; /* AGENT_SC_PROFILE_* (0 = standard) */
} agent_caps_t;

/* Per-agent syscall allowlist profiles (seccomp-like, narrowing-only) */
typedef enum {
    AGENT_SC_PROFILE_STANDARD          = 0,
    AGENT_SC_PROFILE_READONLY_RESEARCH = 1,
    AGENT_SC_PROFILE_NO_NETWORK        = 2,
    AGENT_SC_PROFILE_NO_EXEC           = 3,
    AGENT_SC_PROFILE_STRICT            = 4
} agent_syscall_profile_t;
#define AGENT_SC_PROFILE_MAX 4

typedef struct {
    uint32_t max_cpu_ticks;     /* 0 = unlimited */
    uint32_t max_mem_pages;     /* 0 = unlimited */
    uint32_t max_procs;         /* 0 = unlimited */
    uint32_t max_threads;       /* 0 = default 16 */
    uint32_t max_tokens;        /* 0 = unlimited */
    uint32_t max_net_bytes;     /* 0 = unlimited */
    uint32_t max_open_fds;      /* 0 = unlimited */
    uint32_t max_epoll_watches; /* 0 = unlimited */
    uint32_t max_eventfds;      /* 0 = unlimited */
    uint32_t max_timerfds;      /* 0 = unlimited */
    uint32_t max_signalfds;     /* 0 = unlimited */
} agent_budget_t;

typedef struct {
    uint32_t cpu_ticks;          /* Total CPU ticks consumed */
    uint32_t mem_pages;          /* Allocated memory pages */
    uint32_t procs_count;        /* Active processes in this agent */
    uint32_t threads_count;      /* Active threads in this agent */
    uint32_t tokens_used;        /* Counter charged by model daemon */
    uint32_t net_bytes_used;     /* Counter charged by net daemon */
    uint32_t open_fds_count;     /* Active open files in this agent */
    uint32_t epoll_watches_count;/* Active epoll watches in this agent */
    uint32_t eventfds_count;     /* Active eventfds in this agent */
    uint32_t timerfds_count;     /* Active timerfds in this agent */
    uint32_t signalfds_count;    /* Active signalfds in this agent */
} agent_usage_t;

/* For SYS_AGENT_INFO query */
typedef struct {
    int id;
    char name[AGENT_NAME_MAX];
    char principal[32];
    int owner_pid;
    int parent_agent_id;
    agent_state_t state;
    agent_caps_t caps;
    agent_budget_t budget;
    agent_usage_t usage;
} agent_info_t;

/* Audit log structure */
typedef struct __attribute__((packed)) {
    uint32_t seq;
    uint32_t agent_id;
    uint32_t tick;
    uint32_t wall_time;
    uint32_t event_type;
    char detail[64];
} audit_payload_t;

typedef struct __attribute__((packed)) {
    uint8_t prev_hash[32];
    audit_payload_t payload;
    uint8_t hash[32];
} audit_entry_t;

#define AUDIT_RING_SIZE_BYTES CONFIG_AUDIT_RING
#define MAX_AUDIT_ENTRIES (AUDIT_RING_SIZE_BYTES / sizeof(audit_entry_t))

/* Kernel definitions */
struct process;

typedef struct {
    int id;                    /* 1 to 32 */
    char name[AGENT_NAME_MAX];
    char principal[32];
    int owner_pid;
    int parent_agent_id;
    agent_state_t state;
    agent_caps_t caps;
    agent_budget_t budget;
    agent_usage_t usage;
    int in_use;
    int reclaiming_memory;
} agent_t;

typedef struct {
    int pid;
    int agent_id;
    char principal[32];
} peerinfo_t;

void agent_init(void);
int agent_create_kernel(const char* name, const agent_caps_t* caps, const agent_budget_t* budget, int owner_pid, int parent_agent_id);
int agent_attach_proc(int agent_id, struct process* p);
int agent_kill_kernel(int agent_id);
int agent_suspend_kernel(int agent_id);
int agent_resume_kernel(int agent_id);
int agent_get_info(int agent_id, agent_info_t* info);
void agent_charge_cpu(int agent_id, uint32_t ticks);
int agent_check_mem(int agent_id, uint32_t additional_pages);
int agent_try_charge_mem(int agent_id, uint32_t pages, const char* detail);
void agent_uncharge_mem(int agent_id, uint32_t pages);
int agent_can_fork(int agent_id);
int agent_can_clone_thread(int agent_id);
void agent_thread_cloned(int agent_id);
void agent_thread_exited(int agent_id);
void agent_proc_exited(int agent_id);
int agent_check_access(struct process* p, uint32_t cap_bit, const char* path, const char* op_name);
int agent_is_runnable(int agent_id);
void agent_audit_log(int agent_id, uint32_t event_type, const char* detail);
/* The log as text, from entry number first on. A reader keeps the first it began with: newer
 * entries push older ones out, and a moving start would make it skip lines. */
uint32_t agent_audit_first(void);
int agent_audit_read(uint32_t first, uint32_t offset, uint8_t* buf, uint32_t count);
uint32_t agent_audit_size(void);
agent_t* agent_get_by_id(int id);
const char* agent_event_name(uint32_t event_type);
const char* agent_sc_profile_name(uint32_t profile);

int agent_bus_daemon_register(struct process* p);
int agent_is_bus_daemon(struct process* p);
int agent_model_daemon_register(struct process* p);
int agent_is_model_daemon(struct process* p);
int agent_net_daemon_register(struct process* p);
int agent_is_net_daemon(struct process* p);
int agent_audit_append(int agent_id, uint32_t event_type, const char* detail);
int agent_charge_tokens(int agent_id, uint32_t tokens);
int agent_tokens_left(int agent_id);
int agent_charge_net(int agent_id, uint32_t bytes);
int agent_net_left(int agent_id);
int agent_killswitch_toggle(void);
int agent_killswitch_active(void);
void agent_killswitch_request(void);
void agent_killswitch_check_deferred(void);

/* Stage B per-agent fd / event-io resource accounting */
int agent_charge_open_fd(int agent_id);
void agent_uncharge_open_fd(int agent_id);
int agent_charge_epoll_watch(int agent_id);
void agent_uncharge_epoll_watch(int agent_id);
int agent_charge_eventfd(int agent_id);
void agent_uncharge_eventfd(int agent_id);
int agent_charge_timerfd(int agent_id);
void agent_uncharge_timerfd(int agent_id);
int agent_charge_signalfd(int agent_id);
void agent_uncharge_signalfd(int agent_id);

#endif
