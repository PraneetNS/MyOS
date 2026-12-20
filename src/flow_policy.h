#ifndef FLOW_POLICY_H
#define FLOW_POLICY_H

#include "flow.h"

#define FLOW_MAX_SOURCES 32U
#define FLOW_MAX_RULES 128U

typedef enum { FLOW_ALLOW = 0, FLOW_REQUIRE_APPROVAL = 1, FLOW_DENY = 2 } flow_decision_t;
typedef enum { FLOW_CLASS = 0, FLOW_SYSCALL = 1, FLOW_SKILL = 2 } flow_selector_t;

/* Configuration is compiled on the host; the kernel never parses rule text. */
void flow_policy_init(void);
flow_decision_t flow_policy_check(flow_selector_t kind, const char* name, flow_labels_t labels);
flow_labels_t flow_policy_declassify(flow_selector_t kind, const char* name, flow_labels_t labels);

#endif
