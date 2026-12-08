#ifndef FAT16_H
#define FAT16_H

#include <stdint.h>
#include "vfs.h"

int fat16_init(void);
vnode_t* fat16_get_root(void);
uint32_t fat16_total_sectors(void);
int fat16_is_fat32(void);
void fat16_sync_fsinfo(void);

#endif
