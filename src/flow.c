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

int flow_check_network(process_t* p, const char* operation) {
    flow_labels_t labels = flow_process_labels(p);
    if (!p || p->agent_id <= 0 || !labels) return 0;
    int denied = flow_policy_check(FLOW_CLASS, "network", labels) != FLOW_ALLOW;
#ifdef MYOS_MUTATE_FLOW_NET
    denied = 0;
#endif
    char detail[64];
    ksnprintf(detail, sizeof(detail), "flow %s net.%s labels=%08x",
              denied ? "deny" : "allow", operation, labels);
    agent_audit_log(p->agent_id, denied ? AUDIT_EVENT_DENIED : AUDIT_EVENT_SYSCALL_ALLOWED_SENSITIVE, detail);
    return denied ? -EACCES : 0;
}
