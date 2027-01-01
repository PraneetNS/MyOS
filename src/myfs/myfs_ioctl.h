#ifndef MYFS_IOCTL_H
#define MYFS_IOCTL_H
/* ioctl on any file or folder of a mounted MyFS. Agents may only use MYFS_IOC_INFO. */
#include <stdint.h>

/* One step each. Start with zeros, go on while it returns 1. */
typedef struct { uint64_t cursor[5]; uint64_t blocks, bad; } myfs_scrub_arg_t;
typedef struct { uint64_t cursor; uint64_t blocks; } myfs_trim_arg_t;
/* MYFS_IOC_INFO: the next subvolume after `id` (-ENOENT: none), and numbers of the file system */
typedef struct {
    uint64_t id, used, fresh, flags;
    uint64_t blocks, free, commit, errors;
    char name[72];
} myfs_info_arg_t;
typedef struct { char from[72], name[72]; uint64_t flags; } myfs_snapshot_arg_t; /* flags 1: cannot be changed */

#define MYFS_IOC_INFO     0x4D01
#define MYFS_IOC_SCRUB    0x4D02
#define MYFS_IOC_TRIM     0x4D03
#define MYFS_IOC_SNAPSHOT 0x4D04
#define MYFS_IOC_DELETE   0x4D05    /* the argument is a myfs_snapshot_arg_t, with only the name */
#endif
