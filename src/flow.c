#include "flow.h"
#include "process.h"
#include "pipe.h"
#include "socket.h"
#include "tmpfs.h"
#include "fat16.h"
#include "flow_policy.h"
#include "agent.h"
#include "io.h"
#include "serial.h"
#include "errno.h"
#include "syscall_table.h"
#include <string.h>

flow_labels_t flow_process_labels(const process_t* p) {
    return p && p->group && p->group->in_use ? __atomic_load_n(&p->group->flow_taint, __ATOMIC_RELAXED) : 0;
}

void flow_taint_process(process_t* p, flow_labels_t labels) {
    if (p && p->group && labels)
        __atomic_fetch_or(&p->group->flow_taint, labels, __ATOMIC_RELAXED);
}

int flow_vnode_labels(vnode_t* node, flow_labels_t* labels) {
    if (tmpfs_is_tmpfs_vnode(node)) {
        *labels = __atomic_load_n(&((tmpfs_node_t*)node->fs_data)->flow_labels, __ATOMIC_RELAXED);
        return 0;
    }
    return fat16_flow_labels(node, labels);
}

int flow_object_labels(const open_file_t* of, flow_labels_t* labels) {
    if (of->type == OPEN_FILE_PIPE && of->pipe)
        *labels = __atomic_load_n(&((pipe_t*)of->pipe)->flow_labels, __ATOMIC_RELAXED);
    else if (of->type == OPEN_FILE_SOCKET && of->sock)
        *labels = __atomic_load_n(&((socket_t*)of->sock)->rx_ring.flow_labels, __ATOMIC_RELAXED);
    else if (of->type == OPEN_FILE_VNODE)
        return flow_vnode_labels(of->vnode, labels);
    else
        return -EOPNOTSUPP;
    return 0;
}

flow_labels_t flow_agent_labels(int agent_id) {
    flow_labels_t labels = 0;
    uint64_t flags = irq_save();
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        process_t* p = process_table_entry(i);
        if (p && p->state != PROC_UNUSED && p->state != PROC_EXITED && p->agent_id == agent_id)
            labels |= flow_process_labels(p);
    }
    irq_restore(flags);
    return labels;
}

static flow_decision_t flow_sink_decision(const process_t* p, const char* sink, flow_labels_t labels) {
    flow_decision_t decision = flow_policy_check(FLOW_CLASS, sink, labels);
    const syscall_policy_entry_t* syscall = syscall_policy_lookup((uint32_t)p->current_syscall);
    if (syscall) {
        flow_decision_t specific = flow_policy_check(FLOW_SYSCALL, syscall->name, labels);
        if (specific > decision) decision = specific;
    }
    return decision;
}

static int flow_log_decision(process_t* p, const char* sink, const char* operation,
                             flow_labels_t labels, flow_decision_t decision) {
    const char* result = decision == FLOW_ALLOW ? "allow" : "deny";
    char detail[64];
    ksnprintf(detail, sizeof(detail), "flow %s %s.%s labels=%08x", result, sink, operation, labels);
    agent_audit_log(p->agent_id, decision == FLOW_ALLOW ? AUDIT_EVENT_SYSCALL_ALLOWED_SENSITIVE : AUDIT_EVENT_DENIED, detail);
    return decision == FLOW_ALLOW ? 0 : -EACCES;
}

int flow_check_network(process_t* p, const char* operation) {
    flow_labels_t labels = flow_process_labels(p);
    if (!p || p->agent_id <= 0 || !labels) return 0;
    flow_decision_t decision = flow_sink_decision(p, "network", labels);
#ifdef MYOS_MUTATE_FLOW_NET
    decision = FLOW_ALLOW;
#endif
    return flow_log_decision(p, "net", operation, labels, decision);
}

int flow_check_exec(process_t* p, flow_labels_t object, const char* operation) {
    flow_labels_t labels = flow_process_labels(p) | object;
    if (!p || p->agent_id <= 0 || !labels) return 0;
    flow_decision_t decision = flow_sink_decision(p, "exec", labels);
#ifdef MYOS_MUTATE_FLOW_EXECVE
    if (strcmp(operation, "execve") == 0) decision = FLOW_ALLOW;
#endif
#ifdef MYOS_MUTATE_FLOW_EXEC_MMAP
    if (strcmp(operation, "mmap") == 0) decision = FLOW_ALLOW;
#endif
#ifdef MYOS_MUTATE_FLOW_EXEC_MPROTECT
    if (strcmp(operation, "mprotect") == 0) decision = FLOW_ALLOW;
#endif
    return flow_log_decision(p, "exec", operation, labels, decision);
}
