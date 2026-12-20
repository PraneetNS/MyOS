#ifndef FAT16_H
#define FAT16_H

#include <stdint.h>
#include "vfs.h"
#include "flow.h"

int fat16_init(void);
int fat16_flow_init(void);
int fat16_flow_labels(vnode_t* node, flow_labels_t* labels);
int fat16_flow_mark(vnode_t* node, flow_labels_t labels);
int fat16_flow_protect(vnode_t* node);
vnode_t* fat16_get_root(void);
uint32_t fat16_total_sectors(void);
int fat16_is_fat32(void);
void fat16_sync_fsinfo(void);

#endif
