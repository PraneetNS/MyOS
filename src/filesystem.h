#ifndef FILESYSTEM_H
#define FILESYSTEM_H

/*
 * File system drivers for mount(2). See fs/romfs.c for a small complete example.
 *
 * A driver turns a block device into a tree of vnodes (vfs.h). Rules:
 * - fs_ops get kernel buffers and may sleep. The driver does its own locking.
 * - lookup returns a new reference. It never sees "." or "..": the VFS resolves them.
 * - Do not use or set vnode->parent. The VFS keeps it without a reference, so it may dangle.
 * - Count your vnodes from vnode_alloc to cleanup, so that unmount can return -EBUSY.
 * - A NULL op means "not supported". On a read-only mount, writing ops return -EROFS.
 * - readdir(dir, index, entry) returns 0 at the end, -errno, or how far to advance index for the
 *   next entry (usually 1). Where files can be removed, an index must stay valid, or rm -r skips files.
 *   Instead, a driver can set entry->d_next to the index of the next entry and return 1.
 * - Positions and sizes have 64 bits. A driver with 32 starts its operations with FS_POS32 (vfs.h).
 * - A symbolic link is a VNODE_FILE whose stat has S_IFLNK and whose read gives the target.
 * - cleanup(node) runs when the last reference is gone; free fs_data there.
 * - Treat everything on the disk as hostile: check every offset, length and loop.
 */

#include "block.h"
#include "vfs.h"

typedef struct filesystem {
    const char* name;       /* as in mount -t */
    int needs_device;
    int can_write;          /* 0: always mounted read-only */
    /* 1 if the device holds this file system. Used when no type is given. */
    int (*probe)(block_device_t* dev);
    /* On success store the driver's state and a root vnode holding one reference. */
    int (*mount)(block_device_t* dev, const char* options, int read_only, void** state, vnode_t** root);
    int (*sync)(void* state);       /* optional */
    /* Free everything, the root vnode included. -EBUSY if other vnodes are still in use. */
    int (*unmount)(void* state, vnode_t* root);
    struct filesystem* next;
} filesystem_t;

void filesystem_register(filesystem_t* fs);
filesystem_t* filesystem_at(int index);
void filesystem_init(void);         /* registers the built-in drivers */

/* source: /dev/<name>, or a regular file, which gets a loop device. type may be NULL. */
int filesystem_mount(const char* source, const char* target, const char* type, int read_only, const char* options);
/* At the start of the system, before anything else is mounted */
int filesystem_mount_root(block_device_t* dev, const char* type, const char* options);
int root_mount_myfs(int any);       /* fs/root.c; any: also if the command line does not ask for it */
int filesystem_unmount(const char* target);
int filesystem_sync_all(void);

#endif
