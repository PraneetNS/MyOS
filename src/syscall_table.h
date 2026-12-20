#ifndef SYSCALL_TABLE_H
#define SYSCALL_TABLE_H

#include <stdint.h>
#include <stddef.h>
#include "../libmyos/include/myos_syscalls.h"

struct registers;

struct syscall_args {
    uint64_t eax;  /* Syscall number on entry, return value on exit */
    uint64_t ebx;  /* Arg 1 */
    uint64_t ecx;  /* Arg 2 */
    uint64_t edx;  /* Arg 3 */
    uint64_t esi;  /* Arg 4 */
    uint64_t edi;  /* Arg 5 */
    uint64_t ebp;  /* Arg 6 */
    uint64_t cs;
    uint64_t rflags;
    struct registers* raw;
    int unimpl;       /* Set to 1 if default branch hit (-ENOSYS) */
    int preserve_rax; /* Set to 1 by sys_sigreturn to skip sa.eax overwrite */
};

typedef void (*syscall_handler_fn_t)(struct syscall_args* regs);

/* Implemented in src/syscall.c */
void syscall_handler_internal(struct syscall_args* regs);

typedef enum {
    SC_POLICY_NONE = 0,
    SC_CLASS_FS_PATH,
    SC_CLASS_FS_FD,
    SC_CLASS_PROC,
    SC_CLASS_SIGNAL,
    SC_CLASS_MEM,
    SC_CLASS_NET,
    SC_CLASS_TIME,
    SC_CLASS_INFO,
    SC_CLASS_SCHED,
    SC_CLASS_EVENT,
    SC_CLASS_MYOS_PRIV
} syscall_policy_class_t;

_Static_assert(SC_POLICY_NONE == 0, "SC_POLICY_NONE must be 0");

/* Security hooks required per handler (cross-checked by tools/syscall_policy_audit.py) */
#define SC_HOOK_FS_CANON    (1U << 0)  /* Path canonicalization & symlink resolution */
#define SC_HOOK_FS_CAP      (1U << 1)  /* agent_check_access(...) capability check */
#define SC_HOOK_SANDBOX_VIS (1U << 2)  /* target->agent_id == me->agent_id / sandbox isolation */
#define SC_HOOK_NET_CAP     (1U << 3)  /* CAP_NET_* / CAP_SOCKET_CONNECT enforcement */
#define SC_HOOK_AGENT_GATE  (1U << 4)  /* Explicit me->agent_id > 0 restriction / host-only gate */
#define SC_HOOK_WX_CHECK    (1U << 5)  /* W^X / CAP_EXEC enforcement */
#define SC_HOOK_FD_CHECK    (1U << 6)  /* Per-process FD table / agent resource cap check */
#define SC_HOOK_FLOW_NET    (1U << 8)  /* Direct network IFC gate */
#define SC_HOOK_FLOW_QUERY  (1U << 9)  /* Current thread group / owned descriptor labels */
#define SC_HOOK_FLOW_ADD    (1U << 10) /* Monotonic self-taint operation */
#define SC_HOOK_FLOW_EXEC   (1U << 11) /* Executable mappings and image replacement */
#define SC_HOOK_SELF_ONLY   (1U << 7)  /* Self-only operation / audited stub (-ENOSYS/-EPERM) */

/* Allowed agent syscall allowlist profiles (aligned with AGENT_SC_PROFILE_* in agent.h) */
#define SC_PROF_STANDARD    (1U << 0)
#define SC_PROF_RO_RESEARCH (1U << 1)
#define SC_PROF_NO_NETWORK  (1U << 2)
#define SC_PROF_NO_EXEC     (1U << 3)
#define SC_PROF_STRICT      (1U << 4)
#define SC_PROF_ALL         (SC_PROF_STANDARD | SC_PROF_RO_RESEARCH | SC_PROF_NO_NETWORK | SC_PROF_NO_EXEC | SC_PROF_STRICT)
#define SC_PROF_DENIED_ALL  0U

typedef struct {
    uint32_t               nr;
    const char*            name;
    syscall_handler_fn_t   handler;
    syscall_policy_class_t policy_class;
    uint32_t               required_hooks;
    uint32_t               profile_mask;
} syscall_policy_entry_t;

const syscall_policy_entry_t* syscall_policy_lookup(uint32_t nr);
void syscall_table_validate_or_panic(void);
const char* syscall_policy_class_name(syscall_policy_class_t cls);
const syscall_policy_entry_t* syscall_policy_table_entries(size_t* count_out);

#endif /* SYSCALL_TABLE_H */
