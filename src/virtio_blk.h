#ifndef VIRTIO_BLK_H
#define VIRTIO_BLK_H

#include "blkdev.h"

/* Probe and initialize legacy virtio-blk PCI device (1AF4:1001).
   Returns 0 on success and populates *out_ops; returns -1 if not found. */
int virtio_blk_init(blkdev_ops_t* out_ops);

/* Statistics for diagnostics */
void virtio_blk_get_stats(uint64_t* reqs, uint64_t* irqs, uint64_t* sectors_rd, uint64_t* sectors_wr);

#endif
