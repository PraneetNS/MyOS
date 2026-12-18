#ifndef MYOS_FLOW_H
#define MYOS_FLOW_H

#include <stdint.h>

typedef uint32_t flow_labels_t;
#define FLOW_UNTRUSTED_NET      (1U << 0)
#define FLOW_UNTRUSTED_FILE     (1U << 1)
#define FLOW_UNTRUSTED_USER_APP (1U << 2)
#define FLOW_SECRET             (1U << 3)
#define FLOW_PII                (1U << 4)
#define FLOW_MODEL_OUTPUT       (1U << 5)
#define FLOW_UNTRUSTED (FLOW_UNTRUSTED_NET | FLOW_UNTRUSTED_FILE | FLOW_UNTRUSTED_USER_APP)

/* fd == -1 queries the calling thread group. Other fds query the object. */
int flow_query(int fd, flow_labels_t* labels);
/* Monotone self-labeling for producers. No operation clears labels. */
int flow_add(flow_labels_t labels);

#endif
