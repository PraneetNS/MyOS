#ifndef TMPFS_H
#define TMPFS_H

#include <stdint.h>
#include <stddef.h>
#include "vfs.h"
#include "kmutex.h"
#include "agent.h"

#define TMPFS_MAX_BLOCKS 16
#define TMPFS_PAGES_PER_BLOCK CONFIG_TMPFS_BLOCK /* times 16 blocks and 4 KB: the largest file */

typedef enum {
    TMPFS_NODE_REG = 1,
    TMPFS_NODE_DIR,
    TMPFS_NODE_SOCK
} tmpfs_node_type_t;

typedef struct tmpfs_dirent {
    char name[NAME_MAX + 1];
    uint32_t cookie;
    struct tmpfs_node* node;
    struct tmpfs_dirent* next;
} tmpfs_dirent_t;

typedef struct tmpfs_fs {
    uint32_t used_frames;
    uint32_t max_frames;
    uint32_t agent_frames[MAX_AGENTS];
    kmutex_t lock;
    struct tmpfs_node* root;
    struct tmpfs_node* files;
    struct tmpfs_fs* next;
} tmpfs_fs_t;

typedef struct tmpfs_node {
    tmpfs_node_type_t type;
    uint32_t size;
    uint32_t mode;
    uint32_t ino;
    uint32_t nlink;
    uint32_t flow_labels;
    int refcount;
    uint32_t atime;
    uint32_t mtime;
    uint32_t ctime;

    /* Parent directory node (for directory ancestor / rename loop check) */
    struct tmpfs_node* parent_node;

    /* Directory entries (if type == TMPFS_NODE_DIR) */
    tmpfs_dirent_t* children;
    uint32_t next_cookie;

    /* Sparse frame array: two-level table (if type == TMPFS_NODE_REG) */
    uint64_t* page_blocks[TMPFS_MAX_BLOCKS];
    struct tmpfs_node* prev_file;
    struct tmpfs_node* next_file;

    /* Socket pointer (if type == TMPFS_NODE_SOCK) */
    void* sock_data;

    /* Owning filesystem instance */
    tmpfs_fs_t* fs;
} tmpfs_node_t;

void tmpfs_init(void);
int tmpfs_mount(const char* mount_path);
void tmpfs_reclaim_agent(int agent_id);
int tmpfs_map_shared_page(tmpfs_node_t* node, uint64_t offset, address_space_t* as,
                          uint64_t address, uint64_t pte_flags);
void tmpfs_node_ref(tmpfs_node_t* node);
void tmpfs_node_unref(tmpfs_node_t* node);

extern const struct fs_ops tmpfs_ops;
int tmpfs_is_tmpfs_vnode(vnode_t* vn);
int tmpfs_create_socket_node(vnode_t* dir, const char* name, void* sock_ptr, vnode_t** out_vn);
int tmpfs_link_vnode(vnode_t* target_vn, vnode_t* new_dir, const char* new_name);
int tmpfs_chmod_vnode(vnode_t* vn, uint32_t mode);

#endif /* TMPFS_H */
