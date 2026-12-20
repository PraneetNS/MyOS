#ifndef FLOW_STORE_H
#define FLOW_STORE_H

#include "flow.h"

/* A backend provides fixed-size, durably committed records. All calls are
 * serialized by the owning filesystem lock. Device 0 is reserved for FAT. */
#define FLOW_STORE_RECORD_SIZE 512U
#define FLOW_STORE_MAX_RECORDS 2048U

typedef int (*flow_store_read_fn)(uint32_t slot, void* record);
typedef int (*flow_store_write_fn)(uint32_t slot, const void* record);
int flow_store_load(flow_store_read_fn read_record, flow_store_write_fn write_record);
flow_labels_t flow_store_get(uint32_t device, uint32_t inode);
int flow_store_join(uint32_t device, uint32_t inode, flow_labels_t labels);

#endif
