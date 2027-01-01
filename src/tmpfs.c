#include "tmpfs.h"
#include "flow.h"
#include "io.h"
#include "kheap.h"
#include "pmm.h"
#include "paging.h"
#include "rtc.h"
#include "serial.h"
#include "vfs.h"
#include "process.h"
#include "vmm.h"
#include "vma.h"
#include "scheduler.h"

static int tmpfs_strcmp(const char* s1, const char* s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const unsigned char*)s1 - *(const unsigned char*)s2;
}

static char* tmpfs_strncpy(char* dest, const char* src, uint32_t n) {
    uint32_t i;
    for (i = 0; i < n && src[i] != '\0'; i++)
        dest[i] = src[i];
    for (; i < n; i++)
        dest[i] = '\0';
    return dest;
}

#define strcmp tmpfs_strcmp
#define strncpy tmpfs_strncpy

static uint32_t next_tmpfs_ino = 1000;
static tmpfs_fs_t* mounts;

static void tmpfs_release_frame(tmpfs_fs_t* fs, uint64_t phys) {
    uint64_t flags = irq_save();
    int agent_id = pmm_frame_agent_id(phys);
    if (agent_id > 0) fs->agent_frames[agent_id - 1]--;
    fs->used_frames--;
    pmm_unref(phys);
    irq_restore(flags);
}

static void tmpfs_free_page_blocks(tmpfs_node_t* node) {
    if (!node || !node->fs) return;
    for (int b = 0; b < TMPFS_MAX_BLOCKS; b++) {
        if (node->page_blocks[b]) {
            for (int p = 0; p < TMPFS_PAGES_PER_BLOCK; p++) {
                uint64_t phys = node->page_blocks[b][p];
                if (phys != 0) {
                    tmpfs_release_frame(node->fs, phys);
                    node->page_blocks[b][p] = 0;
                }
            }
            kfree(node->page_blocks[b]);
            node->page_blocks[b] = NULL;
        }
    }
}

void tmpfs_node_ref(tmpfs_node_t* node) {
    if (node) {
        uint64_t f = irq_save();
        node->refcount++;
        irq_restore(f);
    }
}

void tmpfs_node_unref(tmpfs_node_t* node) {
    if (!node) return;
    uint64_t f = irq_save();
    node->refcount--;
    int free_now = (node->refcount <= 0);
    if (free_now && node->type == TMPFS_NODE_REG) {
        if (node->prev_file) node->prev_file->next_file = node->next_file;
        else node->fs->files = node->next_file;
        if (node->next_file) node->next_file->prev_file = node->prev_file;
    }
    irq_restore(f);
    if (free_now) {
        if (node->type == TMPFS_NODE_REG) {
            tmpfs_free_page_blocks(node);
        } else if (node->type == TMPFS_NODE_DIR) {
            tmpfs_dirent_t* curr = node->children;
            while (curr) {
                tmpfs_dirent_t* next = curr->next;
                tmpfs_node_unref(curr->node);
                kfree(curr);
                curr = next;
            }
            node->children = NULL;
        }
        kfree(node);
    }
}

static uint64_t tmpfs_get_or_alloc_frame(tmpfs_node_t* node, uint32_t page_idx, int allocate, int* err_out) {
    if (!node || !node->fs) {
        if (err_out) *err_out = -EINVAL;
        return 0;
    }

    uint32_t block_idx = page_idx / TMPFS_PAGES_PER_BLOCK;
    uint32_t page_in_block = page_idx % TMPFS_PAGES_PER_BLOCK;

    if (block_idx >= TMPFS_MAX_BLOCKS) {
        if (err_out) *err_out = -EFBIG;
        return 0;
    }

    uint64_t* block = node->page_blocks[block_idx];
    uint64_t phys = block ? block[page_in_block] : 0;
    if (phys != 0) {
        if (err_out) *err_out = 0;
        return phys;
    }

    if (!allocate) {
        if (err_out) *err_out = 0;
        return 0; /* Hole */
    }

    process_t* me = scheduler_current();
    int agent_id = me ? me->agent_id : 0;
    /* Check size cap */
    if (node->fs->used_frames >= node->fs->max_frames) {
        if (agent_id > 0) agent_audit_log(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, "memory: tmpfs mount full");
        if (err_out) *err_out = -ENOSPC;
        return 0;
    }

#ifdef MYOS_MUTATE_MEM_TMPFS
    agent_id = 0;
#endif
    uint32_t quota = node->fs->max_frames / MAX_AGENTS;
    if (agent_id > 0 && node->fs->agent_frames[agent_id - 1] >= quota) {
        agent_audit_log(agent_id, AUDIT_EVENT_BUDGET_EXCEEDED, "memory: tmpfs quota");
        if (err_out) *err_out = -EDQUOT;
        return 0;
    }
    phys = pmm_alloc_agent_frame(agent_id, "memory: tmpfs page");
    if (phys == 0) {
        if (err_out) *err_out = -ENOMEM;
        return 0;
    }
    if (!block) {
        block = (uint64_t*)kmalloc(TMPFS_PAGES_PER_BLOCK * sizeof(uint64_t));
        if (!block) {
            pmm_unref(phys);
            if (err_out) *err_out = -ENOMEM;
            return 0;
        }
        memset(block, 0, TMPFS_PAGES_PER_BLOCK * sizeof(uint64_t));
        node->page_blocks[block_idx] = block;
    }

    /* Zero the newly allocated page */
    memset(P2V(phys), 0, FRAME_SIZE);
    block[page_in_block] = phys;
    uint64_t flags = irq_save();
    node->fs->used_frames++;
    if (agent_id > 0) node->fs->agent_frames[agent_id - 1]++;
    irq_restore(flags);

    if (err_out) *err_out = 0;
    return phys;
}

int tmpfs_map_shared_page(tmpfs_node_t* node, uint64_t offset, address_space_t* as,
                          uint64_t address, uint64_t pte_flags) {
    if (!node) return -EINVAL;
    kmutex_lock(&node->fs->lock);
    int error = -EFAULT;
    if (offset < node->size) {
        uint64_t frame = tmpfs_get_or_alloc_frame(node, offset / FRAME_SIZE, 1, &error);
        if (frame) {
            uint64_t flags = irq_save();
            if (!vmm_virt_to_phys(as, address)) {
                pmm_ref(frame);
                if (vmm_map_page(as, address, frame, pte_flags) != 0) {
                    pmm_unref(frame);
                    error = -ENOMEM;
                }
            }
            irq_restore(flags);
        }
    }
    kmutex_unlock(&node->fs->lock);
    return error;
}

static tmpfs_node_t* tmpfs_alloc_node(tmpfs_fs_t* fs, tmpfs_node_type_t type, uint32_t mode) {
    tmpfs_node_t* node = (tmpfs_node_t*) kmalloc(sizeof(tmpfs_node_t));
    if (!node) return NULL;
    memset(node, 0, sizeof(tmpfs_node_t));

    node->type = type;
    node->mode = mode;
    node->ino = next_tmpfs_ino++;
    node->nlink = (type == TMPFS_NODE_DIR) ? 2U : 1U;
    node->refcount = 1;
    node->parent_node = NULL;
    node->fs = fs;

    uint32_t now = (uint32_t) rtc_get_boot_epoch();
    node->atime = now;
    node->mtime = now;
    node->ctime = now;

    if (type == TMPFS_NODE_REG) {
        uint64_t flags = irq_save();
        node->next_file = fs->files;
        if (fs->files) fs->files->prev_file = node;
        fs->files = node;
        irq_restore(flags);
    }

    return node;
}

static void tmpfs_discard_shared_page(tmpfs_node_t* node, uint64_t offset, uint64_t phys) {
    uint64_t flags = irq_save();
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        process_t* proc = process_table_entry(i);
        if (!proc || proc->state == PROC_UNUSED || proc->state == PROC_EMBRYO ||
            proc->state == PROC_ZOMBIE || proc->exiting) continue;
        for (vma_t* v = vma_head(proc); v; v = v->next) {
            if (!(v->flags & VMA_FLAG_SHARED) || !v->file || v->file->fs_data != node ||
                offset < v->offset || offset - v->offset >= v->end - v->start) continue;
            uint64_t address = v->start + offset - v->offset;
            if (vmm_virt_to_phys(&proc->as, address) == phys) {
                vmm_unmap_user_page(&proc->as, address);
            }
        }
    }
    irq_restore(flags);
}

void tmpfs_reclaim_agent(int agent_id) {
    for (tmpfs_fs_t* fs = mounts; fs; fs = fs->next) {
        kmutex_lock(&fs->lock);
        if (!fs->agent_frames[agent_id - 1]) {
            kmutex_unlock(&fs->lock);
            continue;
        }
        uint64_t flags = irq_save();
        tmpfs_node_t* file = fs->files;
        tmpfs_node_ref(file);
        irq_restore(flags);
        while (file) {
            for (unsigned b = 0; b < TMPFS_MAX_BLOCKS; ++b) {
                uint64_t* block = file->page_blocks[b];
                if (!block) continue;
                for (unsigned p = 0; p < TMPFS_PAGES_PER_BLOCK; ++p) {
                    uint64_t frame = block[p];
                    if (!frame || pmm_frame_agent_id(frame) != agent_id) continue;
                    uint64_t offset = ((uint64_t)b * TMPFS_PAGES_PER_BLOCK + p) * FRAME_SIZE;
                    tmpfs_discard_shared_page(file, offset, frame);
                    block[p] = 0;
                    tmpfs_release_frame(fs, frame);
                }
            }
            flags = irq_save();
            tmpfs_node_t* next = file->next_file;
            tmpfs_node_ref(next);
            irq_restore(flags);
            tmpfs_node_unref(file);
            file = next;
        }
        kmutex_unlock(&fs->lock);
    }
}

/* VFS Operations */

static int tmpfs_op_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    if (!dir || !dir->fs_data || !name || !out) return -EINVAL;
    tmpfs_node_t* dir_node = (tmpfs_node_t*) dir->fs_data;
    tmpfs_fs_t* fs = dir_node->fs;

    kmutex_lock(&fs->lock);

    if (strcmp(name, ".") == 0) {
        *out = dir;
        vnode_ref(dir);
        kmutex_unlock(&fs->lock);
        return 0;
    }
    if (strcmp(name, "..") == 0) {
        vnode_t* parent = dir->parent ? dir->parent : dir;
        *out = parent;
        vnode_ref(parent);
        kmutex_unlock(&fs->lock);
        return 0;
    }

    tmpfs_dirent_t* curr = dir_node->children;
    while (curr) {
        if (strcmp(curr->name, name) == 0) {
            vnode_type_t vn_type = (curr->node->type == TMPFS_NODE_DIR) ? VNODE_DIR : VNODE_FILE;
            vnode_t* vn = vnode_alloc(vn_type, &tmpfs_ops, curr->node);
            if (!vn) {
                kmutex_unlock(&fs->lock);
                return -ENOMEM;
            }
            tmpfs_node_ref(curr->node);
            vn->size = curr->node->size;
            vn->parent = dir;
            vnode_ref(dir);
            *out = vn;
            kmutex_unlock(&fs->lock);
            return 0;
        }
        curr = curr->next;
    }

    kmutex_unlock(&fs->lock);
    return -ENOENT;
}

static int tmpfs_op_read(vnode_t* node, uint64_t offset64, uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, 0);
    if (!node || !node->fs_data || !buf) return -EINVAL;
    tmpfs_node_t* tnode = (tmpfs_node_t*) node->fs_data;
    tmpfs_fs_t* fs = tnode->fs;

    kmutex_lock(&fs->lock);

    if (offset >= tnode->size) {
        kmutex_unlock(&fs->lock);
        return 0;
    }

    if (count > tnode->size - offset) {
        count = tnode->size - offset;
    }

    uint32_t bytes_read = 0;
    while (bytes_read < count) {
        uint32_t cur_off = offset + bytes_read;
        uint32_t page_idx = cur_off / FRAME_SIZE;
        uint32_t page_off = cur_off % FRAME_SIZE;
        uint32_t chunk = FRAME_SIZE - page_off;
        if (chunk > count - bytes_read) {
            chunk = count - bytes_read;
        }

        uint64_t phys = tmpfs_get_or_alloc_frame(tnode, page_idx, 0, NULL);
        if (phys == 0) {
            /* Sparse hole: read as zeroes */
            memset(buf + bytes_read, 0, chunk);
        } else {
            memcpy(buf + bytes_read, (const uint8_t*)P2V(phys) + page_off, chunk);
        }
        bytes_read += chunk;
    }

#ifndef MYOS_MUTATE_FLOW_TMPFS_READ
    if (bytes_read) flow_taint_process(scheduler_current(), tnode->flow_labels);
#endif
    kmutex_unlock(&fs->lock);
    return (int) bytes_read;
}

static int tmpfs_op_write(vnode_t* node, uint64_t offset64, const uint8_t* buf, uint32_t count) {
    FS_POS32(offset, offset64, -EFBIG);
    if (!node || !node->fs_data || !buf) return -EINVAL;
    tmpfs_node_t* tnode = (tmpfs_node_t*) node->fs_data;
    tmpfs_fs_t* fs = tnode->fs;

    kmutex_lock(&fs->lock);

    uint32_t bytes_written = 0;
    int error = 0;
    while (bytes_written < count) {
        uint32_t cur_off = offset + bytes_written;
        uint32_t page_idx = cur_off / FRAME_SIZE;
        uint32_t page_off = cur_off % FRAME_SIZE;
        uint32_t chunk = FRAME_SIZE - page_off;
        if (chunk > count - bytes_written) {
            chunk = count - bytes_written;
        }

        uint64_t phys = tmpfs_get_or_alloc_frame(tnode, page_idx, 1, &error);
        if (phys == 0) break;

        memcpy((uint8_t*)P2V(phys) + page_off, buf + bytes_written, chunk);
        bytes_written += chunk;
    }

    if (bytes_written > 0 && offset + bytes_written > tnode->size) {
        tnode->size = offset + bytes_written;
        node->size = tnode->size;
    }

    if (bytes_written)
        __atomic_fetch_or(&tnode->flow_labels, flow_process_labels(scheduler_current()), __ATOMIC_RELAXED);
    kmutex_unlock(&fs->lock);
    return bytes_written ? (int)bytes_written : error;
}

static int tmpfs_op_create(vnode_t* dir, const char* name, vnode_t** out) {
    if (!dir || !dir->fs_data || !name || !out) return -EINVAL;
    tmpfs_node_t* dir_node = (tmpfs_node_t*) dir->fs_data;
    tmpfs_fs_t* fs = dir_node->fs;

    kmutex_lock(&fs->lock);

    /* Check if already exists */
    tmpfs_dirent_t* curr = dir_node->children;
    while (curr) {
        if (strcmp(curr->name, name) == 0) {
            kmutex_unlock(&fs->lock);
            return -EEXIST;
        }
        curr = curr->next;
    }

    tmpfs_node_t* new_node = tmpfs_alloc_node(fs, TMPFS_NODE_REG, S_IFREG | 0644);
    if (!new_node) {
        kmutex_unlock(&fs->lock);
        return -ENOMEM;
    }

    tmpfs_dirent_t* ent = (tmpfs_dirent_t*) kmalloc(sizeof(tmpfs_dirent_t));
    if (!ent) {
        tmpfs_node_unref(new_node);
        kmutex_unlock(&fs->lock);
        return -ENOMEM;
    }
    strncpy(ent->name, name, NAME_MAX);
    ent->name[NAME_MAX] = '\0';
    if (dir_node->next_cookie < 2) dir_node->next_cookie = 2;
    ent->cookie = dir_node->next_cookie++;
    ent->node = new_node;
    ent->next = dir_node->children;
    dir_node->children = ent;

    vnode_t* vn = vnode_alloc(VNODE_FILE, &tmpfs_ops, new_node);
    if (!vn) {
        kmutex_unlock(&fs->lock);
        return -ENOMEM;
    }
    tmpfs_node_ref(new_node);
    vn->parent = dir;
    vnode_ref(dir);
    *out = vn;

    kmutex_unlock(&fs->lock);
    return 0;
}

static int tmpfs_op_mkdir(vnode_t* dir, const char* name, vnode_t** out) {
    if (!dir || !dir->fs_data || !name || !out) return -EINVAL;
    tmpfs_node_t* dir_node = (tmpfs_node_t*) dir->fs_data;
    tmpfs_fs_t* fs = dir_node->fs;

    kmutex_lock(&fs->lock);

    tmpfs_dirent_t* curr = dir_node->children;
    while (curr) {
        if (strcmp(curr->name, name) == 0) {
            kmutex_unlock(&fs->lock);
            return -EEXIST;
        }
        curr = curr->next;
    }

    tmpfs_node_t* new_node = tmpfs_alloc_node(fs, TMPFS_NODE_DIR, S_IFDIR | 0755);
    if (!new_node) {
        kmutex_unlock(&fs->lock);
        return -ENOMEM;
    }
    new_node->parent_node = dir_node;
    dir_node->nlink++;

    tmpfs_dirent_t* ent = (tmpfs_dirent_t*) kmalloc(sizeof(tmpfs_dirent_t));
    if (!ent) {
        tmpfs_node_unref(new_node);
        kmutex_unlock(&fs->lock);
        return -ENOMEM;
    }
    strncpy(ent->name, name, NAME_MAX);
    ent->name[NAME_MAX] = '\0';
    if (dir_node->next_cookie < 2) dir_node->next_cookie = 2;
    ent->cookie = dir_node->next_cookie++;
    ent->node = new_node;
    ent->next = dir_node->children;
    dir_node->children = ent;

    vnode_t* vn = vnode_alloc(VNODE_DIR, &tmpfs_ops, new_node);
    if (!vn) {
        kmutex_unlock(&fs->lock);
        return -ENOMEM;
    }
    tmpfs_node_ref(new_node);
    vn->parent = dir;
    vnode_ref(dir);
    *out = vn;

    kmutex_unlock(&fs->lock);
    return 0;
}

int tmpfs_create_socket_node(vnode_t* dir, const char* name, void* sock_ptr, vnode_t** out_vn) {
    if (!dir || !dir->fs_data || !name || !out_vn) return -EINVAL;
    tmpfs_node_t* dir_node = (tmpfs_node_t*) dir->fs_data;
    if (dir_node->type != TMPFS_NODE_DIR) return -ENOTDIR;
    tmpfs_fs_t* fs = dir_node->fs;

    kmutex_lock(&fs->lock);

    tmpfs_dirent_t* curr = dir_node->children;
    while (curr) {
        if (strcmp(curr->name, name) == 0) {
            kmutex_unlock(&fs->lock);
            return -EADDRINUSE;
        }
        curr = curr->next;
    }

    tmpfs_node_t* new_node = tmpfs_alloc_node(fs, TMPFS_NODE_SOCK, S_IFSOCK | 0777);
    if (!new_node) {
        kmutex_unlock(&fs->lock);
        return -ENOMEM;
    }
    new_node->sock_data = sock_ptr;

    tmpfs_dirent_t* ent = (tmpfs_dirent_t*) kmalloc(sizeof(tmpfs_dirent_t));
    if (!ent) {
        tmpfs_node_unref(new_node);
        kmutex_unlock(&fs->lock);
        return -ENOMEM;
    }
    strncpy(ent->name, name, NAME_MAX);
    ent->name[NAME_MAX] = '\0';
    if (dir_node->next_cookie < 2) dir_node->next_cookie = 2;
    ent->cookie = dir_node->next_cookie++;
    ent->node = new_node;
    ent->next = dir_node->children;
    dir_node->children = ent;

    vnode_t* vn = vnode_alloc(VNODE_FILE, &tmpfs_ops, new_node);
    if (!vn) {
        kmutex_unlock(&fs->lock);
        return -ENOMEM;
    }
    tmpfs_node_ref(new_node);
    vn->parent = dir;
    vnode_ref(dir);
    *out_vn = vn;

    kmutex_unlock(&fs->lock);
    return 0;
}

static int tmpfs_op_unlink(vnode_t* dir, const char* name) {
    if (!dir || !dir->fs_data || !name) return -EINVAL;
    tmpfs_node_t* dir_node = (tmpfs_node_t*) dir->fs_data;
    tmpfs_fs_t* fs = dir_node->fs;

    kmutex_lock(&fs->lock);

    tmpfs_dirent_t* prev = NULL;
    tmpfs_dirent_t* curr = dir_node->children;
    while (curr) {
        if (strcmp(curr->name, name) == 0) {
            if (curr->node->type == TMPFS_NODE_DIR) {
                kmutex_unlock(&fs->lock);
                return -EISDIR;
            }
            if (prev) {
                prev->next = curr->next;
            } else {
                dir_node->children = curr->next;
            }
            tmpfs_node_t* target = curr->node;
            if (target->nlink > 0) target->nlink--;
            kfree(curr);
            tmpfs_node_unref(target);
            kmutex_unlock(&fs->lock);
            return 0;
        }
        prev = curr;
        curr = curr->next;
    }

    kmutex_unlock(&fs->lock);
    return -ENOENT;
}

static int tmpfs_op_rmdir(vnode_t* dir, const char* name) {
    if (!dir || !dir->fs_data || !name) return -EINVAL;
    tmpfs_node_t* dir_node = (tmpfs_node_t*) dir->fs_data;
    tmpfs_fs_t* fs = dir_node->fs;

    kmutex_lock(&fs->lock);

    tmpfs_dirent_t* prev = NULL;
    tmpfs_dirent_t* curr = dir_node->children;
    while (curr) {
        if (strcmp(curr->name, name) == 0) {
            if (curr->node->type != TMPFS_NODE_DIR) {
                kmutex_unlock(&fs->lock);
                return -ENOTDIR;
            }
            if (curr->node->children != NULL) {
                kmutex_unlock(&fs->lock);
                return -ENOTEMPTY;
            }
            if (prev) {
                prev->next = curr->next;
            } else {
                dir_node->children = curr->next;
            }
            tmpfs_node_t* target = curr->node;
            if (target->nlink > 0) target->nlink--;
            kfree(curr);
            tmpfs_node_unref(target);
            kmutex_unlock(&fs->lock);
            return 0;
        }
        prev = curr;
        curr = curr->next;
    }

    kmutex_unlock(&fs->lock);
    return -ENOENT;
}

static int tmpfs_op_rename(vnode_t* old_dir, const char* old_name, vnode_t* new_dir, const char* new_name) {
    if (!old_dir || !old_dir->fs_data || !new_dir || !new_dir->fs_data || !old_name || !new_name) return -EINVAL;
    tmpfs_node_t* old_dnode = (tmpfs_node_t*) old_dir->fs_data;
    tmpfs_node_t* new_dnode = (tmpfs_node_t*) new_dir->fs_data;
    tmpfs_fs_t* fs = old_dnode->fs;
    if (new_dnode->fs != fs) return -EXDEV;

    kmutex_lock(&fs->lock);

    /* Locate old entry */
    tmpfs_dirent_t* prev_old = NULL;
    tmpfs_dirent_t* curr_old = old_dnode->children;
    while (curr_old && strcmp(curr_old->name, old_name) != 0) {
        prev_old = curr_old;
        curr_old = curr_old->next;
    }
    if (!curr_old) {
        kmutex_unlock(&fs->lock);
        return -ENOENT;
    }

    /* Reject moving a directory into itself or any of its own descendants */
    if (curr_old->node->type == TMPFS_NODE_DIR) {
        tmpfs_node_t* anc = new_dnode;
        while (anc) {
            if (anc == curr_old->node) {
                kmutex_unlock(&fs->lock);
                return -EINVAL;
            }
            anc = anc->parent_node;
        }
    }

    /* Check if destination exists in new_dir and replace it */
    tmpfs_dirent_t* prev_new = NULL;
    tmpfs_dirent_t* curr_new = new_dnode->children;
    while (curr_new && strcmp(curr_new->name, new_name) != 0) {
        prev_new = curr_new;
        curr_new = curr_new->next;
    }

    if (curr_new) {
        if (curr_new->node->type == TMPFS_NODE_DIR && curr_new->node->children != NULL) {
            kmutex_unlock(&fs->lock);
            return -ENOTEMPTY;
        }
        if (prev_new) {
            prev_new->next = curr_new->next;
        } else {
            new_dnode->children = curr_new->next;
        }
        tmpfs_node_unref(curr_new->node);
        kfree(curr_new);
    }

    /* Remove from old_dir */
    if (prev_old) {
        prev_old->next = curr_old->next;
    } else {
        old_dnode->children = curr_old->next;
    }

    /* Update name and insert into new_dir */
    strncpy(curr_old->name, new_name, NAME_MAX);
    curr_old->name[NAME_MAX] = '\0';
    if (new_dnode->next_cookie < 2) new_dnode->next_cookie = 2;
    curr_old->cookie = new_dnode->next_cookie++;
    curr_old->next = new_dnode->children;
    new_dnode->children = curr_old;
    if (curr_old->node->type == TMPFS_NODE_DIR) {
        curr_old->node->parent_node = new_dnode;
    }

    kmutex_unlock(&fs->lock);
    return 0;
}

static int tmpfs_op_readdir(vnode_t* dir, uint64_t index64, struct dirent* entry) {
    FS_POS32(index, index64, 0);
    if (!dir || !dir->fs_data || !entry) return -EINVAL;
    tmpfs_node_t* dir_node = (tmpfs_node_t*) dir->fs_data;
    tmpfs_fs_t* fs = dir_node->fs;

    kmutex_lock(&fs->lock);

    if (index == 0) {
        entry->d_ino = dir_node->ino;
        entry->d_type = 2; /* directory */
        entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '\0';
        kmutex_unlock(&fs->lock);
        return 1;
    }
    if (index == 1) {
        entry->d_ino = dir->parent ? ((tmpfs_node_t*)dir->parent->fs_data)->ino : dir_node->ino;
        entry->d_type = 2; /* directory */
        entry->d_size = 0;
        entry->d_name[0] = '.'; entry->d_name[1] = '.'; entry->d_name[2] = '\0';
        kmutex_unlock(&fs->lock);
        return 1;
    }

    tmpfs_dirent_t* best = NULL;
    tmpfs_dirent_t* curr = dir_node->children;
    while (curr) {
        if (curr->cookie >= index) {
            if (!best || curr->cookie < best->cookie) {
                best = curr;
            }
        }
        curr = curr->next;
    }

    if (best) {
        entry->d_ino = best->node->ino;
        entry->d_type = (best->node->type == TMPFS_NODE_DIR) ? 2 : 1;
        entry->d_size = best->node->size;
        strncpy(entry->d_name, best->name, NAME_MAX);
        entry->d_name[NAME_MAX] = '\0';
        uint32_t advance = (best->cookie - index) + 1;
        kmutex_unlock(&fs->lock);
        return (int) advance;
    }

    kmutex_unlock(&fs->lock);
    return 0;
}

static int tmpfs_op_truncate(vnode_t* node, uint64_t length64) {
    FS_POS32(length, length64, -EFBIG);
    if (!node || !node->fs_data) return -EINVAL;
    tmpfs_node_t* tnode = (tmpfs_node_t*) node->fs_data;
    tmpfs_fs_t* fs = tnode->fs;

    kmutex_lock(&fs->lock);

    if (length < tnode->size) {
        /* Unmap any pages at or beyond length in live processes mapping this vnode */
        for (int i = 0; i < MAX_PROCESSES; i++) {
            process_t* proc = process_table_entry(i);
            if (!proc || proc->state == PROC_UNUSED || proc->state == PROC_ZOMBIE) continue;
            const uint64_t vf = irq_save();
            vma_t* v = vma_head(proc);
            while (v) {
                if (v->file && v->file->fs_data == tnode) {
                    for (uint64_t va = v->start; va < v->end; va += FRAME_SIZE) {
                        uint64_t off_in_vma = va - v->start;
                        uint64_t file_offset = v->offset + off_in_vma;
                        if (file_offset >= length) {
                            vmm_unmap_user_page(&proc->as, va);
                            if (proc == scheduler_current()) {
                                asm volatile ("invlpg (%0)" :: "r"(va) : "memory");
                            }
                        }
                    }
                }
                v = v->next;
            }
            irq_restore(vf);
        }

        /* Free pages beyond length */
        uint32_t first_dead_page = (length + FRAME_SIZE - 1) / FRAME_SIZE;
        uint32_t total_pages = (tnode->size + FRAME_SIZE - 1) / FRAME_SIZE;

        for (uint32_t p = first_dead_page; p < total_pages; p++) {
            uint32_t b = p / TMPFS_PAGES_PER_BLOCK;
            uint32_t o = p % TMPFS_PAGES_PER_BLOCK;
            if (b < TMPFS_MAX_BLOCKS && tnode->page_blocks[b]) {
                uint64_t phys = tnode->page_blocks[b][o];
                if (phys != 0) {
                    tmpfs_release_frame(fs, phys);
                    tnode->page_blocks[b][o] = 0;
                }
            }
        }

        /* Zero remainder of boundary page if truncated mid-page */
        uint32_t boundary_page = length / FRAME_SIZE;
        uint32_t boundary_off = length % FRAME_SIZE;
        if (boundary_off != 0) {
            uint64_t phys = tmpfs_get_or_alloc_frame(tnode, boundary_page, 0, NULL);
            if (phys != 0) {
                memset((uint8_t*)P2V(phys) + boundary_off, 0, FRAME_SIZE - boundary_off);
            }
        }
    }

    tnode->size = length;
    node->size = length;

    kmutex_unlock(&fs->lock);
    return 0;
}

static int tmpfs_op_stat(vnode_t* node, struct stat* st) {
    if (!node || !node->fs_data || !st) return -EINVAL;
    tmpfs_node_t* tnode = (tmpfs_node_t*) node->fs_data;

    st->st_dev = 0;
    st->st_ino = tnode->ino;
    st->st_mode = tnode->mode;
    st->st_nlink = tnode->nlink ? tnode->nlink : 1U;
    st->st_size = tnode->size;
    st->st_blksize = FRAME_SIZE;
    st->st_blocks = (tnode->size + 511) / 512;
    st->st_atime = tnode->atime;
    st->st_mtime = tnode->mtime;
    st->st_ctime = tnode->ctime;

    return 0;
}

static int tmpfs_op_cleanup(vnode_t* node) {
    if (!node) return 0;
    if (node->fs_data) {
        tmpfs_node_t* tnode = (tmpfs_node_t*) node->fs_data;
        tmpfs_node_unref(tnode);
    }
    if (node->parent) {
        vnode_unref(node->parent);
    }
    return 0;
}

const struct fs_ops tmpfs_ops = {
    .lookup   = tmpfs_op_lookup,
    .read     = tmpfs_op_read,
    .write    = tmpfs_op_write,
    .create   = tmpfs_op_create,
    .mkdir    = tmpfs_op_mkdir,
    .unlink   = tmpfs_op_unlink,
    .rmdir    = tmpfs_op_rmdir,
    .rename   = tmpfs_op_rename,
    .readdir  = tmpfs_op_readdir,
    .truncate = tmpfs_op_truncate,
    .stat     = tmpfs_op_stat,
    .cleanup  = tmpfs_op_cleanup
};

int tmpfs_is_tmpfs_vnode(vnode_t* vn) {
    if (!vn) return 0;
    return vn->ops == &tmpfs_ops;
}

int tmpfs_link_vnode(vnode_t* target_vn, vnode_t* new_dir, const char* new_name) {
    if (!target_vn || !new_dir || !new_name || !*new_name) return -EINVAL;
    if (!tmpfs_is_tmpfs_vnode(target_vn) || !tmpfs_is_tmpfs_vnode(new_dir)) return -EXDEV;
    tmpfs_node_t* tnode = (tmpfs_node_t*) target_vn->fs_data;
    tmpfs_node_t* dnode = (tmpfs_node_t*) new_dir->fs_data;
    if (!tnode || !dnode || dnode->type != TMPFS_NODE_DIR) return -ENOTDIR;
    if (tnode->type == TMPFS_NODE_DIR) return -EPERM;
    if (tnode->fs != dnode->fs) return -EXDEV;

    tmpfs_fs_t* fs = dnode->fs;
    kmutex_lock(&fs->lock);

    tmpfs_dirent_t* curr = dnode->children;
    while (curr) {
        if (strcmp(curr->name, new_name) == 0) {
            kmutex_unlock(&fs->lock);
            return -EEXIST;
        }
        curr = curr->next;
    }

    tmpfs_dirent_t* ent = (tmpfs_dirent_t*) kmalloc(sizeof(tmpfs_dirent_t));
    if (!ent) {
        kmutex_unlock(&fs->lock);
        return -ENOMEM;
    }
    strncpy(ent->name, new_name, NAME_MAX);
    ent->name[NAME_MAX] = '\0';
    if (dnode->next_cookie < 2) dnode->next_cookie = 2;
    ent->cookie = dnode->next_cookie++;
    ent->node = tnode;
    tmpfs_node_ref(tnode);
    tnode->nlink++;
    ent->next = dnode->children;
    dnode->children = ent;

    kmutex_unlock(&fs->lock);
    return 0;
}

int tmpfs_chmod_vnode(vnode_t* vn, uint32_t mode) {
    if (!vn || !tmpfs_is_tmpfs_vnode(vn) || !vn->fs_data) return 0;
    tmpfs_node_t* tnode = (tmpfs_node_t*) vn->fs_data;
    tmpfs_fs_t* fs = tnode->fs;
    kmutex_lock(&fs->lock);
    tnode->mode = (tnode->mode & S_IFMT) | (mode & 07777U);
    kmutex_unlock(&fs->lock);
    return 0;
}

int tmpfs_mount(const char* mount_path) {
    tmpfs_fs_t* fs = (tmpfs_fs_t*) kmalloc(sizeof(tmpfs_fs_t));
    if (!fs) return -ENOMEM;
    memset(fs, 0, sizeof(tmpfs_fs_t));

    kmutex_init(&fs->lock, "tmpfs");
    fs->used_frames = 0;
    /* Size cap: default 25% of total RAM frames */
    fs->max_frames = pmm_total_count() / 4;
    if (fs->max_frames == 0) fs->max_frames = 1024;

    tmpfs_node_t* root = tmpfs_alloc_node(fs, TMPFS_NODE_DIR, S_IFDIR | 0777);
    if (!root) {
        kmutex_destroy(&fs->lock);
        kfree(fs);
        return -ENOMEM;
    }
    fs->root = root;

    vnode_t* vn = vnode_alloc(VNODE_DIR, &tmpfs_ops, root);
    if (!vn) {
        tmpfs_node_unref(root);
        kmutex_destroy(&fs->lock);
        kfree(fs);
        return -ENOMEM;
    }
    vn->refcount = 1000;
    tmpfs_node_ref(root);

    int ret = vfs_mount(mount_path, vn);
    if (ret != 0) {
        vnode_unref(vn);
        return ret;
    }

    fs->next = mounts;
    mounts = fs;
    kprintf("[tmpfs] Mounted tmpfs on %s (cap: %u MB / %u frames)\n",
            mount_path, (fs->max_frames * 4) / 1024, fs->max_frames);
    return 0;
}

void tmpfs_init(void) {
    /* Ready for mounting */
}
