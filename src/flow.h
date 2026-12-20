#ifndef KERNEL_FLOW_H
#define KERNEL_FLOW_H

#include "../libmyos/include/flow.h"

struct process;
struct open_file;
struct vnode;
flow_labels_t flow_process_labels(const struct process* p);
void flow_taint_process(struct process* p, flow_labels_t labels);
int flow_vnode_labels(struct vnode* node, flow_labels_t* labels);
int flow_object_labels(const struct open_file* of, flow_labels_t* labels);
flow_labels_t flow_agent_labels(int agent_id);
int flow_check_network(struct process* p, const char* operation);
int flow_check_exec(struct process* p, flow_labels_t object, const char* operation);

#endif
