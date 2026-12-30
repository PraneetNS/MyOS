/*
 * overlay - a writable view of a directory that leaves the directory alone.
 *
 *   mount -t overlay -o lowerdir=/home/project,upperdir=/run/changes none /mnt
 *
 * Reads see the lower tree with the upper tree on top. The first write to a file copies it
 * to the upper directory. So an agent can work in /mnt, and afterwards the user keeps the
 * changes (upperdir has them all) or throws them away. Without upperdir the view is
 * read-only. The options workdir= and ro are accepted as on Linux; workdir is not needed.
 *
 * Whiteouts. FAT has no device nodes or attributes, so a deletion is recorded as Docker and
 * OCI image layers do it: an empty file ".wh.NAME" in the upper directory means "the lower
 * NAME does not exist". It says nothing about an upper NAME, which always wins. A whiteout
 * stays when NAME is made again; therefore a new directory in place of a deleted one does not
 * show the old contents, without a separate "opaque" mark. Names starting with ".wh." are
 * reserved: they are hidden in both layers and cannot be created. To apply the changes to the
 * lower directory: first delete what the whiteouts name, then copy everything else.
 *
 * Nodes. Every file in use has one node, shared by all who have it open, so all of them see
 * a copy-up at once. A node refers to its parent node, and to the vnodes of the file in the
 * two layers. fs->lock guards all of that; it is taken before the locks of the layers and is
 * not held while file contents are read or written for the caller.
 *
 * Limits: a directory that (also) exists below cannot be renamed (EXDEV, as on Linux; mv then
 * copies). Writing to one of several hard links in the lower layer separates it from the others.
 * A name longer than 251 bytes cannot be deleted if it exists below. Changing the
 * layers behind the back of a mounted overlay is not supported, but does no harm to them.
 * FAT compares names without case: over a FAT lower layer names are mapped to the ones on the
 * disk; with a FAT upper layer over a case-sensitive one, "a" and "A" are the same file.
 */
#include "config.h"
#include "driver.h"
#include "filesystem.h"
#include "kheap.h"
#include "kmutex.h"
#include "serial.h"
#include "timer.h"
#include "tmpfs.h"
#include "io.h"
#include "errno.h"
#include <string.h>

#define WH_PREFIX   ".wh."
#define WH_LEN      4
#define COPY_TEMP   ".wh..wh.copy"  /* a file on its way up; cannot be a whiteout: ".wh.*" has none */
#define MAX_ENTRIES (1U << 20)      /* bounds a layer whose readdir never ends */
#define KEPT_DIRS   4
#define LIST_TICKS  100             /* re-read listings older than this (1 s) */

/* Names in a directory. An entry keeps its position for its lifetime, so that readdir can go on after changes. */
typedef struct {
    uint32_t hash;
    uint32_t name;          /* offset in text */
    uint64_t ino, size;
    uint8_t dir, dead, seen;
} name_t;

typedef struct {
    name_t* e;
    char* text;
    uint32_t count, cap;
    uint32_t used, text_cap;
    uint32_t dead;
    uint32_t read_at, cost; /* when it was read, and how long that took, in ticks */
    int valid;
} list_t;

typedef struct ovl_fs ovl_fs_t;

typedef struct ovl_node {
    ovl_fs_t* fs;
    struct ovl_node *next, *prev;   /* all nodes with a place in the tree */
    struct ovl_node* parent;        /* holds a reference */
    int refs;                       /* one for each vnode and child node, and for fs->kept */
    int is_dir;
    int gone;                       /* removed: no longer in the tree */
    vnode_t *lower, *upper;         /* referenced; lower is 0 if it is hidden */
    vnode_t* vn;                    /* the live vnode, not referenced */
    uint64_t ino;
    list_t merged;                  /* what readdir gives */
    list_t below;                   /* names of the lower layer, if it ignores case */
    char name[];
} ovl_node_t;

struct ovl_fs {
    kmutex_t lock;
    int read_only;
    int lower_nocase, upper_nocase;
    int live;                       /* vnodes */
    ovl_node_t* nodes;
    ovl_node_t* root;
    ovl_node_t* kept[KEPT_DIRS];    /* directories used last: their listings are worth keeping */
    open_file_t* pins[2];           /* keep the mounts of the layers busy */
};

static const struct fs_ops ovl_ops;

static ovl_node_t* node_of(vnode_t* vn) { return vn->fs_data; }

/* ---- names --------------------------------------------------------------- */

static char fold(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static int same_name(const char* a, const char* b, int nocase) {
    if (!nocase) return strcmp(a, b) == 0;
    while (*a && fold(*a) == fold(*b)) { a++; b++; }
    return *a == *b;
}

static uint32_t hash_name(const char* s) {
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (uint8_t)fold(*s++)) * 16777619u;
    return h;
}

static int is_reserved(const char* name) { return strncmp(name, WH_PREFIX, WH_LEN) == 0; }
static int is_dots(const char* n) { return n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2])); }

static void list_free(list_t* l) {
    kfree(l->e);
    kfree(l->text);
    memset(l, 0, sizeof(*l));
}

static int list_find(const list_t* l, const char* name, int nocase) {
    uint32_t h = hash_name(name);
    for (uint32_t i = 0; i < l->count; i++)
        if (l->e[i].hash == h && !l->e[i].dead && same_name(l->text + l->e[i].name, name, nocase)) return (int)i;
    return -1;
}

static void* grow(void* old, uint32_t used, uint32_t* cap, uint32_t need, uint32_t first) {
    uint32_t want = *cap ? *cap : first;
    while (want < need) want *= 2;
    uint8_t* p = kmalloc(want);
    if (!p) return 0;
    if (used) memcpy(p, old, used);
    kfree(old);
    *cap = want;
    return p;
}

static int list_append(list_t* l, const char* name, int dir, uint64_t ino, uint64_t size) {
    uint32_t len = strlen(name) + 1;
    if (l->count >= MAX_ENTRIES) return -EFBIG;
    if (l->count == l->cap) {
        uint32_t bytes = l->cap * sizeof(name_t);
        void* p = grow(l->e, bytes, &bytes, bytes + sizeof(name_t), 32 * sizeof(name_t));
        if (!p) return -ENOMEM;
        l->e = p;
        l->cap = bytes / sizeof(name_t);
    }
    if (l->used + len > l->text_cap) {
        void* p = grow(l->text, l->used, &l->text_cap, l->used + len, 512);
        if (!p) return -ENOMEM;
        l->text = p;
    }
    memcpy(l->text + l->used, name, len);
    l->e[l->count++] = (name_t){ .hash = hash_name(name), .name = l->used, .ino = ino, .size = size, .dir = (uint8_t)dir, .seen = 1 };
    l->used += len;
    return 0;
}

static void list_remove(list_t* l, int i) {
    if (i < 0) return;
    l->e[i].dead = 1;
    l->dead++;
}

/* ---- the layers ---------------------------------------------------------- */

/* 0 with a reference in *out, -ENOENT, or an error that must not be taken for "not there" */
static int layer_lookup(vnode_t* dir, const char* name, vnode_t** out) {
    *out = 0;
    if (!dir->ops || !dir->ops->lookup) return -EIO;
    int rc = dir->ops->lookup(dir, name, out);
    if (rc == 0 && !*out) return -ENOENT;
    return rc;
}

static int whiteout_name(const char* name, char* out) {
    uint32_t n = strlen(name);
    if (n + WH_LEN > NAME_MAX) return -ENAMETOOLONG;
    memcpy(out, WH_PREFIX, WH_LEN);
    memcpy(out + WH_LEN, name, n + 1);
    return 0;
}

/* 1 if the lower `name` is deleted, 0, or -errno */
static int has_whiteout(vnode_t* upper, const char* name) {
    char wh[NAME_MAX + 1];
    vnode_t* v;
    if (whiteout_name(name, wh) != 0) return 0; /* too long, so there cannot be one */
    int rc = layer_lookup(upper, wh, &v);
    if (rc == -ENOENT) return 0;
    if (rc != 0) return rc;
    vnode_unref(v);
    return 1;
}

static int make_whiteout(vnode_t* upper, const char* name) {
    char wh[NAME_MAX + 1];
    vnode_t* v = 0;
    int rc = whiteout_name(name, wh);
    if (rc != 0) return rc;
    if (!upper->ops->create) return -EROFS;
    rc = upper->ops->create(upper, wh, &v);
    if (v) vnode_unref(v);
    return rc == -EEXIST ? 0 : rc;
}

static uint32_t mode_of(vnode_t* v) {
    struct stat st;
    memset(&st, 0, sizeof(st));
    if (!v->ops->stat || v->ops->stat(v, &st) != 0) return v->type == VNODE_DIR ? S_IFDIR | 0755 : S_IFREG | 0644;
    return st.st_mode;
}

static int set_mode(vnode_t* v, uint32_t mode) {
    if (tmpfs_is_tmpfs_vnode(v)) return tmpfs_chmod_vnode(v, mode & 07777);
    return v->ops->chmod ? v->ops->chmod(v, mode & 07777) : 0; /* FAT has no modes */
}

/* Not simply v->size: through another vnode of the file (a hard link) it can have changed */
static uint64_t size_of(vnode_t* v) {
    struct stat st;
    memset(&st, 0, sizeof(st));
    return v->ops->stat && v->ops->stat(v, &st) == 0 ? st.st_size : v->size;
}

/* Native drivers supply 32-bit inode numbers. Each overlay pins its layers and
 * adds one tag bit, so the mount table bounds the number of bits added. */
_Static_assert(CONFIG_MOUNTS <= 32, "overlay inode tags must fit in 64 bits");

static uint64_t make_ino(uint64_t ino, int upper) {
    return (ino << 1) | (uint64_t)upper;
}

static uint64_t ino_of(vnode_t* v, int upper) {
    struct stat st;
    memset(&st, 0, sizeof(st));
    if (v->ops->stat) v->ops->stat(v, &st);
    return make_ino(st.st_ino, upper);
}

/* ---- nodes --------------------------------------------------------------- */

static ovl_node_t* node_new(ovl_fs_t* fs, ovl_node_t* parent, const char* name, vnode_t* lower, vnode_t* upper) {
    uint32_t len = strlen(name) + 1;
    /* Room for the longest name, because a rename changes it in place */
    ovl_node_t* n = kmalloc(sizeof(*n) + NAME_MAX + 1);
    if (!n) return 0;
    memset(n, 0, sizeof(*n));
    memcpy(n->name, name, len);
    n->fs = fs;
    n->lower = lower;
    n->upper = upper;
    n->is_dir = (upper ? upper : lower)->type == VNODE_DIR;
    n->ino = upper ? ino_of(upper, 1) : ino_of(lower, 0);
    n->refs = 1;
    n->parent = parent;
    if (parent) parent->refs++;
    n->next = fs->nodes;
    if (fs->nodes) fs->nodes->prev = n;
    fs->nodes = n;
    return n;
}

static void node_unlink(ovl_node_t* n) {
    if (n->next) n->next->prev = n->prev;
    if (n->prev) n->prev->next = n->next;
    else if (n->fs->nodes == n) n->fs->nodes = n->next;
    n->next = n->prev = 0;
}

static void node_put(ovl_node_t* n) {
    while (n && --n->refs == 0) { /* a loop, not recursion: paths can be deep */
        ovl_node_t* parent = n->parent;
        if (!n->gone) node_unlink(n);
        if (n->lower) vnode_unref(n->lower);
        if (n->upper) vnode_unref(n->upper);
        list_free(&n->merged);
        list_free(&n->below);
        kfree(n);
        n = parent;
    }
}

static void drop_kept(ovl_fs_t* fs, ovl_node_t* n) {
    for (int i = 0; i < KEPT_DIRS; i++)
        if (fs->kept[i] && (!n || fs->kept[i] == n)) {
            ovl_node_t* k = fs->kept[i];
            fs->kept[i] = 0;
            node_put(k);
        }
}

/* Keep a directory that has a listing for a while, also when nobody has it open */
static void keep(ovl_node_t* n) {
    ovl_fs_t* fs = n->fs;
    int at = 0;
    if (n->gone) return;
    while (at < KEPT_DIRS - 1 && fs->kept[at] != n) at++;
    if (fs->kept[at] != n) {
        ovl_node_t* old = fs->kept[at];
        n->refs++;
        fs->kept[at] = n;
        node_put(old);
    }
    for (; at > 0; at--) fs->kept[at] = fs->kept[at - 1];
    fs->kept[0] = n;
}

/* The node left the tree. Open files go on with what they have. */
static void node_gone(ovl_node_t* n) {
    if (n->gone) return;
    node_unlink(n);
    n->gone = 1;
    if (!n->is_dir) return;
    /* A removed directory is empty, and some file systems free it at once: do not touch it again */
    if (n->lower) vnode_unref(n->lower);
    if (n->upper) vnode_unref(n->upper);
    n->lower = n->upper = 0;
    list_free(&n->merged);
    list_free(&n->below);
    n->refs++; /* so that n outlives drop_kept */
    drop_kept(n->fs, n);
    node_put(n);
}

/* Give out a vnode for n, the live one if there is one. Takes over the caller's reference to n. */
static int node_vnode(ovl_node_t* n, vnode_t** out) {
    ovl_fs_t* fs = n->fs;
    int live = 0;
    uint64_t f = irq_save();
    if (n->vn && n->vn->refcount > 0) { /* below 0 its cleanup is on the way */
        n->vn->refcount++;
        live = 1;
    }
    irq_restore(f);
    if (live) {
        *out = n->vn;
        node_put(n);
        return 0;
    }
    vnode_t* v = vnode_alloc(n->is_dir ? VNODE_DIR : VNODE_FILE, &ovl_ops, n);
    if (!v) {
        node_put(n);
        return -ENFILE;
    }
    v->size = n->is_dir ? 0 : (n->upper ? n->upper : n->lower)->size;
    n->vn = v;
    fs->live++;
    *out = v;
    return 0;
}

static int ovl_cleanup(vnode_t* vn) {
    ovl_node_t* n = node_of(vn);
    ovl_fs_t* fs = n->fs;
    kmutex_lock(&fs->lock);
    /* vn is a copy, so compare the state: a newer vnode of the node is alive */
    if (n->vn && n->vn->refcount <= 0) n->vn = 0;
    node_put(n);
    fs->live--;
    kmutex_unlock(&fs->lock);
    return 0;
}

/* ---- listings ------------------------------------------------------------ */

/* Read the names of one layer into l. With hide, names there or whited out in that directory are left out. */
static int list_layer(list_t* l, vnode_t* dir, int upper, vnode_t* hide, int nocase) {
    struct dirent* d = kmalloc(sizeof(*d));
    if (!d) return -ENOMEM;
    uint64_t index = 0;
    int rc = 0;
    if (!dir->ops->readdir) rc = -EIO;
    for (uint32_t steps = 0; rc == 0; steps++) {
        if (steps > MAX_ENTRIES) { rc = -EIO; break; }
        memset(d, 0, sizeof(*d));
        int r = vfs_readdir_at(dir, &index, d);
        if (r <= 0) { rc = r; break; }
        d->d_name[NAME_MAX] = '\0';
        if (!d->d_name[0] || is_dots(d->d_name) || is_reserved(d->d_name)) continue;
        if (hide) {
            vnode_t* v;
            int found = layer_lookup(hide, d->d_name, &v);
            if (found == 0) vnode_unref(v);
            else if (found == -ENOENT) found = has_whiteout(hide, d->d_name) - 1; /* 0: hidden, -1: not */
            else { rc = found; break; }
            if (found == 0) continue;
            if (found < -1) { rc = found + 1; break; }
        }
        int at = list_find(l, d->d_name, nocase);
        if (at >= 0) {
            l->e[at].seen = 1;
            l->e[at].dir = d->d_type == 2;
            l->e[at].size = d->d_size;
        } else {
            rc = list_append(l, d->d_name, d->d_type == 2, make_ino(d->d_ino, upper), d->d_size);
        }
    }
    kfree(d);
    return rc;
}

/*
 * Bring a listing up to date. Known names keep their position, so a reader in the middle of
 * it is not confused. merged: both layers; otherwise the plain names of the lower one.
 */
static int list_refresh(ovl_node_t* n, list_t* l, int merged) {
    uint32_t now = timer_get_ticks();
    /* Reading a large directory can be slow, so do it less often then */
    if (l->valid && now - l->read_at < LIST_TICKS + 20 * l->cost) return 0;
    for (uint32_t i = 0; i < l->count; i++) l->e[i].seen = 0;
    int rc = 0, nocase = merged ? n->fs->upper_nocase : 0;
    if (merged && n->upper) rc = list_layer(l, n->upper, 1, 0, nocase);
    if (rc == 0 && n->lower) rc = list_layer(l, n->lower, 0, merged ? n->upper : 0, nocase);
    if (rc != 0) {
        list_free(l);
        return rc;
    }
    for (uint32_t i = 0; i < l->count; i++)
        if (!l->e[i].seen && !l->e[i].dead) list_remove(l, (int)i);
    l->valid = 1;
    l->read_at = timer_get_ticks();
    l->cost = l->read_at - now;
    keep(n);
    return 0;
}

static void merged_add(ovl_node_t* dir, const char* name, int is_dir, uint64_t ino) {
    if (!dir->merged.valid) return;
    list_remove(&dir->merged, list_find(&dir->merged, name, dir->fs->upper_nocase));
    if (list_append(&dir->merged, name, is_dir, ino, 0) != 0) list_free(&dir->merged); /* read again when needed */
}

static void merged_remove(ovl_node_t* dir, const char* name) {
    if (dir->merged.valid) list_remove(&dir->merged, list_find(&dir->merged, name, dir->fs->upper_nocase));
}

/* ---- lookup -------------------------------------------------------------- */

/*
 * Over a lower layer that ignores case, "README" and "readme" must also be one file in the
 * upper layer and for whiteouts. So use the name as the lower layer has it: *known is 1 and
 * real has that name, or 0 if there is none.
 */
static int lower_name(ovl_node_t* dir, const char* name, const char** real, int* known) {
    *real = name;
    *known = dir->lower != 0;
    if (!dir->lower || !dir->fs->lower_nocase) return 0;
    int rc = list_refresh(dir, &dir->below, 0);
    if (rc != 0) return rc;
    int at = list_find(&dir->below, name, 1);
    *known = at >= 0;
    if (at >= 0) *real = dir->below.text + dir->below.e[at].name;
    return 0;
}

/* Find a file in a directory. 0 with a reference to its node, -ENOENT, or an error. */
static int find_node(ovl_node_t* dir, const char* asked, ovl_node_t** out) {
    ovl_fs_t* fs = dir->fs;
    if (!dir->is_dir) return -ENOTDIR;
    if (dir->gone || is_reserved(asked)) return -ENOENT;
    if (strlen(asked) > NAME_MAX) return -ENAMETOOLONG;
    const char* name;
    int below;
    int rc = lower_name(dir, asked, &name, &below);
    if (rc != 0) return rc;

    for (ovl_node_t* n = fs->nodes; n; n = n->next)
        if (n->parent == dir && same_name(n->name, name, fs->upper_nocase)) {
            n->refs++;
            *out = n;
            return 0;
        }

    vnode_t *u = 0, *l = 0;
    if (dir->upper) {
        rc = layer_lookup(dir->upper, name, &u);
        if (rc != 0 && rc != -ENOENT) return rc;
    }
    if (below && (!u || u->type == VNODE_DIR)) {
        rc = dir->upper ? has_whiteout(dir->upper, name) : 0;
        if (rc == 0) {
            rc = layer_lookup(dir->lower, name, &l);
            if (rc == -ENOENT) rc = 0;
        } else if (rc == 1) {
            rc = 0;
        }
        if (rc != 0) goto fail;
        if (l && u && l->type != VNODE_DIR) { /* an upper directory hides a lower file */
            vnode_unref(l);
            l = 0;
        }
    }
    rc = -ENOENT;
    if (!u && !l) goto fail;
    ovl_node_t* n = node_new(fs, dir, name, l, u);
    if (n) {
        *out = n;
        return 0;
    }
    rc = -ENOMEM;
fail:
    if (u) vnode_unref(u);
    if (l) vnode_unref(l);
    return rc;
}

/* 1 if `name` would show the lower file when there is none in the upper layer */
static int shows_lower(ovl_node_t* dir, const char* asked) {
    const char* name;
    int below;
    int rc = lower_name(dir, asked, &name, &below);
    if (rc != 0 || !below) return rc;
    if (dir->upper) {
        rc = has_whiteout(dir->upper, name);
        if (rc != 0) return rc == 1 ? 0 : rc;
    }
    vnode_t* v;
    rc = layer_lookup(dir->lower, name, &v);
    if (rc == -ENOENT) return 0;
    if (rc != 0) return rc;
    vnode_unref(v);
    return 1;
}

static int ovl_lookup(vnode_t* dirv, const char* name, vnode_t** out) {
    ovl_node_t *dir = node_of(dirv), *n;
    kmutex_lock(&dir->fs->lock);
    kmutex_begin_long_op(&dir->fs->lock);
    int rc = find_node(dir, name, &n);
    if (rc == 0) rc = node_vnode(n, out);
    kmutex_unlock(&dir->fs->lock);
    return rc;
}

static int ovl_readdir(vnode_t* dirv, uint64_t index64, struct dirent* e) {
    FS_POS32(index, index64, 0);
    ovl_node_t* dir = node_of(dirv);
    list_t* l = &dir->merged;
    if (!dir->is_dir) return -ENOTDIR;
    if (index < 2) {
        e->d_name[0] = '.';
        e->d_name[1] = index ? '.' : '\0';
        e->d_name[2] = '\0';
        e->d_ino = dir->ino;
        e->d_type = 2;
        e->d_size = 0;
        return 1;
    }
    uint32_t at = index - 2;
    int rc = 0;
    kmutex_lock(&dir->fs->lock);
    kmutex_begin_long_op(&dir->fs->lock);
    if (dir->gone) goto out;
    if (at == 0) {
        if (l->dead > 256 && l->dead > l->count / 2) list_free(l); /* mostly holes: start over */
        rc = list_refresh(dir, l, 1);
    } else if (!l->valid) {
        rc = list_refresh(dir, l, 1);
    }
    if (rc != 0) goto out;
    while (at < l->count && l->e[at].dead) at++;
    if (at < l->count) {
        const char* name = l->text + l->e[at].name;
        memcpy(e->d_name, name, strlen(name) + 1);
        e->d_ino = l->e[at].ino;
        e->d_type = l->e[at].dir ? 2 : 1;
        e->d_size = l->e[at].size;
        rc = (int)(at + 2 - index + 1);
    }
out:
    kmutex_unlock(&dir->fs->lock);
    return rc;
}

/* ---- copy up ------------------------------------------------------------- */

/* Make sure that a directory and all its parents exist in the upper layer */
static int copy_up_dir(ovl_node_t* dir) {
    if (dir->fs->read_only) return -EROFS;
    if (dir->gone) return -ENOENT;
    while (!dir->upper) {
        ovl_node_t* n = dir; /* the highest one without; the root always has one */
        while (!n->parent->upper) n = n->parent;
        vnode_t *up = n->parent->upper, *made = 0;
        if (!up->ops->mkdir) return -EROFS;
        int rc = up->ops->mkdir(up, n->name, &made);
        if (rc == 0 && !made) rc = layer_lookup(up, n->name, &made);
        if (rc != 0) return rc;
        set_mode(made, mode_of(n->lower));
        n->upper = made;
    }
    return 0;
}

static int copy_data(vnode_t* from, vnode_t* to, uint64_t len) {
    uint32_t cap = 32768;
    uint64_t pos = 0;
    uint8_t* buf = kmalloc(cap);
    if (!buf) buf = kmalloc(cap = 2048);
    if (!buf) return -ENOMEM;
    int rc = 0;
    while (pos < len) {
        uint32_t want = len - pos < cap ? (uint32_t)(len - pos) : cap;
        int n = from->ops->read(from, pos, buf, want);
        if (n <= 0) { rc = n ? n : -EIO; break; } /* shorter than its size: damaged, do not lose the rest silently */
        for (int done = 0; done < n;) {
            int w = to->ops->write(to, pos + (uint32_t)done, buf + done, (uint32_t)(n - done));
            if (w <= 0) { rc = w ? w : -ENOSPC; break; }
            done += w;
        }
        if (rc != 0) break;
        pos += (uint32_t)n;
    }
    kfree(buf);
    return rc;
}

/* A symbolic link where the file system has none: a small file, as the VFS makes it */
static int make_link_file(vnode_t* dir, const char* name, const char* target) {
    vnode_t* v = 0;
    uint32_t len = strlen(target);
    if (len > 503) return -ENAMETOOLONG; /* the VFS reads 512 bytes */
    char* text = kmalloc(len + 9);
    if (!text) return -ENOMEM;
    memcpy(text, "MYOSLNK\n", 8);
    memcpy(text + 8, target, len + 1);
    int rc = dir->ops->create ? dir->ops->create(dir, name, &v) : -EROFS;
    if (rc == 0) {
        int w = v->ops->write(v, 0, (const uint8_t*)text, len + 8);
        vnode_unref(v);
        if (w != (int)len + 8) {
            dir->ops->unlink(dir, name);
            rc = w < 0 ? w : -ENOSPC;
        }
    }
    kfree(text);
    return rc;
}

static int make_link(vnode_t* dir, const char* name, const char* target) {
    return dir->ops->symlink ? dir->ops->symlink(dir, name, target) : make_link_file(dir, name, target);
}

/*
 * Copy a file to the upper layer, at most `keep_len` bytes of it (for truncate). It gets its
 * name only when it is complete, so that a full disk or a crash never leaves half a file
 * that hides the good one.
 */
static int copy_up(ovl_node_t* n, uint64_t keep_len) {
    if (n->upper) return 0;
    if (n->fs->read_only) return -EROFS;
    if (n->gone) return -ESTALE; /* deleted, and only the lower layer had it */
    uint32_t mode = mode_of(n->lower);
    uint64_t size = size_of(n->lower);
    if (S_ISLNK(mode)) return -EINVAL; /* nobody writes to a link */
    if (!S_ISREG(mode)) return -EOPNOTSUPP;
    int rc = copy_up_dir(n->parent);
    if (rc != 0) return rc;
    vnode_t *dir = n->parent->upper, *v = 0;
    if (!dir->ops->create || !dir->ops->rename || !dir->ops->unlink) return -EROFS;
    rc = dir->ops->create(dir, COPY_TEMP, &v);
    if (rc == -EEXIST) { /* left over from a crash */
        rc = dir->ops->unlink(dir, COPY_TEMP);
        if (rc == 0) rc = dir->ops->create(dir, COPY_TEMP, &v);
    }
    if (rc != 0) return rc;
    if (!v->ops->write) rc = -EROFS;
    if (rc == 0) rc = copy_data(n->lower, v, size < keep_len ? size : keep_len);
    if (rc == 0) set_mode(v, mode);
    if (rc == 0) rc = dir->ops->rename(dir, COPY_TEMP, dir, n->name);
    if (rc != 0) {
        vnode_unref(v);
        dir->ops->unlink(dir, COPY_TEMP);
        return rc;
    }
    n->upper = v;
    return 0;
}

/* Copy up a link, for rename. The target is read through the VFS rules for both kinds. */
static int copy_up_link(ovl_node_t* n) {
    if (n->upper) return 0;
    int rc = copy_up_dir(n->parent);
    if (rc != 0) return rc;
    char* target = kmalloc(PATH_MAX);
    if (!target) return -ENOMEM;
    int len = n->lower->ops->read(n->lower, 0, (uint8_t*)target, PATH_MAX - 1);
    rc = len <= 0 ? (len ? len : -EIO) : 0;
    if (rc == 0) {
        target[len] = '\0';
        rc = make_link(n->parent->upper, n->name, target);
    }
    if (rc == 0) rc = layer_lookup(n->parent->upper, n->name, &n->upper);
    kfree(target);
    return rc;
}

/* ---- file operations ----------------------------------------------------- */

static int ovl_read(vnode_t* vn, uint64_t offset, uint8_t* buf, uint32_t count) {
    ovl_node_t* n = node_of(vn);
    if (n->is_dir) return -EISDIR;
    kmutex_lock(&n->fs->lock);
    vnode_t* from = n->upper ? n->upper : n->lower;
    vnode_ref(from); /* a copy-up can replace it */
    kmutex_unlock(&n->fs->lock);
    int rc = from->ops->read ? from->ops->read(from, offset, buf, count) : -EINVAL;
    vnode_unref(from);
    return rc;
}

static int ovl_write(vnode_t* vn, uint64_t offset, const uint8_t* buf, uint32_t count) {
    ovl_node_t* n = node_of(vn);
    ovl_fs_t* fs = n->fs;
    if (n->is_dir) return -EISDIR;
    kmutex_lock(&fs->lock);
    kmutex_begin_long_op(&fs->lock);
    int rc = copy_up(n, ~0ULL);
    vnode_t* to = n->upper;
    /* Not every file system clears the gap when a write starts behind the end */
    if (rc == 0 && count > 0 && offset > size_of(to)) rc = to->ops->truncate ? to->ops->truncate(to, offset) : -EINVAL;
    kmutex_unlock(&fs->lock);
    if (rc != 0) return rc;
    /* n->upper never changes again, and n lives as long as vn */
    rc = to->ops->write(to, offset, buf, count);
    vn->size = size_of(to);
    return rc;
}

static int ovl_truncate(vnode_t* vn, uint64_t length) {
    ovl_node_t* n = node_of(vn);
    if (n->is_dir) return -EISDIR;
    kmutex_lock(&n->fs->lock);
    kmutex_begin_long_op(&n->fs->lock);
    int rc = copy_up(n, length);
    if (rc == 0) {
        rc = !n->upper->ops->truncate ? -EINVAL : size_of(n->upper) == length ? 0 : n->upper->ops->truncate(n->upper, length);
        vn->size = size_of(n->upper);
    }
    kmutex_unlock(&n->fs->lock);
    return rc;
}

static int ovl_chmod(vnode_t* vn, uint32_t mode) {
    ovl_node_t* n = node_of(vn);
    kmutex_lock(&n->fs->lock);
    kmutex_begin_long_op(&n->fs->lock);
    int rc = n->is_dir ? copy_up_dir(n) : copy_up(n, ~0ULL);
    if (rc == 0) rc = set_mode(n->upper, mode);
    kmutex_unlock(&n->fs->lock);
    return rc;
}

static int ovl_stat(vnode_t* vn, struct stat* st) {
    ovl_node_t* n = node_of(vn);
    int rc = 0;
    memset(st, 0, sizeof(*st));
    kmutex_lock(&n->fs->lock);
    vnode_t* v = n->upper ? n->upper : n->lower;
    if (!v) st->st_mode = S_IFDIR | 0755; /* a removed directory */
    else rc = v->ops->stat ? v->ops->stat(v, st) : -EINVAL;
    if (rc == 0) {
        st->st_ino = n->ino; /* stays the same when the file is copied up */
        if (!n->is_dir) vn->size = st->st_size;
    }
    kmutex_unlock(&n->fs->lock);
    return rc;
}

/* ---- directory operations ------------------------------------------------ */

/* kind 0: file, 1: directory, 2: symbolic link */
static int make(vnode_t* dirv, const char* name, int kind, const char* target, vnode_t** out) {
    ovl_node_t *dir = node_of(dirv), *n;
    if (is_reserved(name)) return -EINVAL;
    kmutex_lock(&dir->fs->lock);
    kmutex_begin_long_op(&dir->fs->lock);
    int rc = find_node(dir, name, &n);
    if (rc == 0) {
        node_put(n);
        rc = -EEXIST;
    }
    if (rc == -ENOENT) rc = copy_up_dir(dir);
    const char* real = name;
    int below;
    if (rc == 0) rc = lower_name(dir, name, &real, &below);
    if (rc != 0) goto out;

    /* If there is a lower file, then a whiteout hides it (else the lookup had found it), and stays */
    vnode_t *up = dir->upper, *v = 0;
    if (kind == 2) rc = make_link(up, real, target);
    else if (kind == 1) rc = up->ops->mkdir ? up->ops->mkdir(up, real, &v) : -EROFS;
    else rc = up->ops->create ? up->ops->create(up, real, &v) : -EROFS;
    if (rc == 0 && !v) rc = layer_lookup(up, real, &v);
    if (rc != 0) goto out;
    n = node_new(dir->fs, dir, real, 0, v);
    if (!n) {
        vnode_unref(v);
        rc = -ENOMEM;
        goto out;
    }
    merged_add(dir, real, kind == 1, n->ino);
    if (out) rc = node_vnode(n, out);
    else node_put(n);
out:
    kmutex_unlock(&dir->fs->lock);
    return rc;
}

static int ovl_create(vnode_t* dir, const char* name, vnode_t** out) { return make(dir, name, 0, 0, out); }
static int ovl_mkdir(vnode_t* dir, const char* name, vnode_t** out) { return make(dir, name, 1, 0, out); }
static int ovl_symlink(vnode_t* dir, const char* name, const char* target) { return make(dir, name, 2, target, 0); }

/* Hide the lower file of that name, if one would show up */
static int hide_lower(ovl_node_t* dir, const char* name) {
    int rc = shows_lower(dir, name);
    if (rc <= 0) return rc;
    rc = copy_up_dir(dir);
    return rc != 0 ? rc : make_whiteout(dir->upper, name);
}

static int ovl_unlink(vnode_t* dirv, const char* name) {
    ovl_node_t *dir = node_of(dirv), *n;
    if (dir->fs->read_only) return -EROFS;
    kmutex_lock(&dir->fs->lock);
    kmutex_begin_long_op(&dir->fs->lock);
    int rc = find_node(dir, name, &n);
    if (rc != 0) goto out;
    rc = n->is_dir ? -EISDIR : hide_lower(dir, n->name); /* first, so that a failure loses nothing */
    if (rc == 0 && n->upper) rc = dir->upper->ops->unlink ? dir->upper->ops->unlink(dir->upper, n->name) : -EROFS;
    if (rc == 0) {
        merged_remove(dir, n->name);
        node_gone(n);
    }
    node_put(n);
out:
    kmutex_unlock(&dir->fs->lock);
    return rc;
}

/* Delete the whiteouts in an upper directory, so that it can be removed */
static int clear_whiteouts(vnode_t* dir) {
    struct dirent* d = kmalloc(sizeof(*d));
    if (!d) return -ENOMEM;
    uint64_t index = 0;
    int rc = 0;
    for (uint32_t steps = 0; steps < MAX_ENTRIES; steps++) {
        memset(d, 0, sizeof(*d));
        int r = vfs_readdir_at(dir, &index, d);
        if (r <= 0) { rc = r; break; }
        if (is_reserved(d->d_name)) {
            rc = dir->ops->unlink(dir, d->d_name);
            if (rc != 0) break;
        }
    }
    kfree(d);
    return rc;
}

/* Remove an empty directory from the tree and from the upper layer */
static int remove_dir(ovl_node_t* dir, ovl_node_t* n) {
    n->merged.valid = 0; /* look at the disk, not at a listing up to a second old */
    int rc = list_refresh(n, &n->merged, 1);
    if (rc != 0) return rc;
    if (n->merged.count > n->merged.dead) return -ENOTEMPTY;
    rc = hide_lower(dir, n->name);
    if (rc != 0) return rc;
    if (n->upper) {
        rc = clear_whiteouts(n->upper);
        if (rc == 0) rc = dir->upper->ops->rmdir ? dir->upper->ops->rmdir(dir->upper, n->name) : -EROFS;
        if (rc != 0) { /* still there, but without the lower one that is hidden now */
            if (n->lower) vnode_unref(n->lower);
            n->lower = 0;
            list_free(&n->merged);
            list_free(&n->below);
            return rc;
        }
    }
    merged_remove(dir, n->name);
    node_gone(n);
    return 0;
}

static int ovl_rmdir(vnode_t* dirv, const char* name) {
    ovl_node_t *dir = node_of(dirv), *n;
    if (dir->fs->read_only) return -EROFS;
    kmutex_lock(&dir->fs->lock);
    kmutex_begin_long_op(&dir->fs->lock);
    int rc = find_node(dir, name, &n);
    if (rc == 0) {
        rc = n->is_dir ? remove_dir(dir, n) : -ENOTDIR;
        node_put(n);
    }
    kmutex_unlock(&dir->fs->lock);
    return rc;
}

static int rename_locked(ovl_node_t* od, const char* old_name, ovl_node_t* nd, const char* new_name) {
    ovl_node_t *s, *t = 0;
    const char* real;
    int below;
    int rc = find_node(od, old_name, &s);
    if (rc != 0) return rc;
    rc = find_node(nd, new_name, &t);
    if (rc == -ENOENT) rc = 0;
    if (rc == 0) rc = lower_name(nd, new_name, &real, &below);
    if (rc != 0) goto out;
    if (t == s) { /* the same name, or it differs only in case */
        if (below && nd->fs->lower_nocase) goto out; /* the lower layer decides how it is written */
        if (strcmp(s->name, new_name) == 0 || !s->upper) goto out;
    }
    if (s->is_dir) {
        for (ovl_node_t* p = nd; p; p = p->parent)
            if (p == s) { rc = -EINVAL; goto out; }
        if (t && !t->is_dir) { rc = -ENOTDIR; goto out; }
        if (s->lower) { rc = -EXDEV; goto out; }
    } else if (t && t->is_dir) {
        rc = -EISDIR;
        goto out;
    }
    rc = copy_up_dir(nd);
    if (rc == 0 && !s->is_dir) rc = !s->upper && S_ISLNK(mode_of(s->lower)) ? copy_up_link(s) : copy_up(s, ~0ULL);
    if (rc == 0) rc = od->upper->ops->rename ? 0 : -EROFS;
    /* Keep the name: `real` points into a listing that can be read again below */
    char* name = rc == 0 ? kmalloc(NAME_MAX + 1) : 0;
    if (rc == 0 && !name) rc = -ENOMEM;
    if (rc != 0) goto out;
    memcpy(name, real, strlen(real) + 1);
    if (t && t->is_dir && t != s) rc = remove_dir(nd, t);
    /* An upper directory would be merged with a lower one; an upper file hides it anyway */
    if (rc == 0 && s->is_dir) rc = hide_lower(nd, name);
    if (rc == 0 && t != s) rc = hide_lower(od, s->name); /* before the file leaves */
    if (rc == 0) rc = od->upper->ops->rename(od->upper, s->name, nd->upper, name);
    if (rc == 0) {
        if (t && t != s && !t->is_dir) node_gone(t);
        merged_remove(od, s->name);
        merged_add(nd, name, s->is_dir, s->ino);
        memcpy(s->name, name, strlen(name) + 1);
        if (s->parent != nd) {
            ovl_node_t* old = s->parent;
            nd->refs++;
            s->parent = nd;
            node_put(old);
        }
    }
    kfree(name);
out:
    node_put(s);
    if (t) node_put(t);
    return rc;
}

static int ovl_rename(vnode_t* old_dir, const char* old_name, vnode_t* new_dir, const char* new_name) {
    ovl_node_t *od = node_of(old_dir), *nd = node_of(new_dir);
    if (new_dir->ops != &ovl_ops || nd->fs != od->fs) return -EXDEV;
    if (od->fs->read_only) return -EROFS;
    if (is_reserved(new_name)) return -EINVAL;
    kmutex_lock(&od->fs->lock);
    kmutex_begin_long_op(&od->fs->lock);
    int rc = rename_locked(od, old_name, nd, new_name);
    kmutex_unlock(&od->fs->lock);
    return rc;
}

static int ovl_link(vnode_t* dirv, const char* name, vnode_t* filev) {
    ovl_node_t *dir = node_of(dirv), *file = node_of(filev), *n;
    if (filev->ops != &ovl_ops || file->fs != dir->fs) return -EXDEV;
    if (dir->fs->read_only) return -EROFS;
    if (file->is_dir) return -EPERM;
    if (is_reserved(name)) return -EINVAL;
    kmutex_lock(&dir->fs->lock);
    kmutex_begin_long_op(&dir->fs->lock);
    int rc = find_node(dir, name, &n);
    if (rc == 0) {
        node_put(n);
        rc = -EEXIST;
    }
    if (rc == -ENOENT) rc = copy_up_dir(dir);
    /* Ask first whether the upper layer has hard links, to save the copy */
    if (rc == 0 && !tmpfs_is_tmpfs_vnode(dir->upper) && !dir->upper->ops->link) rc = -EPERM;
    if (rc == 0) rc = copy_up(file, ~0ULL);
    const char* real;
    int below;
    if (rc == 0) rc = lower_name(dir, name, &real, &below);
    if (rc == 0) rc = tmpfs_is_tmpfs_vnode(dir->upper) ? tmpfs_link_vnode(file->upper, dir->upper, real)
                                                       : dir->upper->ops->link(dir->upper, real, file->upper);
    if (rc == 0) merged_add(dir, real, 0, ino_of(file->upper, 1));
    kmutex_unlock(&dir->fs->lock);
    return rc;
}

static const struct fs_ops ovl_ops = {
    .lookup = ovl_lookup, .read = ovl_read, .write = ovl_write, .create = ovl_create, .mkdir = ovl_mkdir,
    .unlink = ovl_unlink, .rmdir = ovl_rmdir, .rename = ovl_rename, .readdir = ovl_readdir, .truncate = ovl_truncate,
    .stat = ovl_stat, .cleanup = ovl_cleanup, .symlink = ovl_symlink, .link = ovl_link, .chmod = ovl_chmod,
};

/* ---- mount --------------------------------------------------------------- */

/* Copy the value of an option. 1 if it is there, 0, or -errno. */
static int option(const char* options, const char* key, char* out, uint32_t cap) {
    uint32_t klen = strlen(key);
    for (const char* o = options; *o;) {
        uint32_t len = 0;
        while (o[len] && o[len] != ',') len++;
        if (len > klen && o[klen] == '=' && strncmp(o, key, klen) == 0) {
            len -= klen + 1;
            if (len == 0 || len >= cap || o[klen + 1] != '/') return -EINVAL;
            memcpy(out, o + klen + 1, len);
            out[len] = '\0';
            return 1;
        }
        o += len + (o[len] == ',');
    }
    return 0;
}

static int path_below(const char* path, const char* top) {
    uint32_t n = strlen(top);
    if (n == 1) return 1; /* the root */
    return strncmp(path, top, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

/* The mount that a path is on: its number, name of the type, and path */
static int mount_of(const char* path, char* type, char* where) {
    char t[16], p[64];
    int best = -1, len = -1;
    for (int i = 0; i < 64; i++) {
        if (!vfs_get_mount_info(i, 0, p, t) || !path_below(path, p) || (int)strlen(p) <= len) continue;
        best = i;
        len = (int)strlen(p);
        memcpy(type, t, sizeof(t));
        memcpy(where, p, sizeof(p));
    }
    return best;
}

/* Open one layer. The open file on its mount makes unmounting that fail with -EBUSY, not leave us dangling. */
static int open_layer(ovl_fs_t* fs, int i, const char* path, char* real, int* mount, int* nocase, vnode_t** out) {
    static const char* const ignore_case[] = { "fat16", "fat32", "vfat", "msdos", "exfat", "ntfs" };
    char type[16] = "", where[64] = "/";
    int rc = vfs_resolve_path_ex(path, "/", out, 1, real, PATH_MAX);
    if (rc != 0) return rc;
    vnode_t* v = *out;
    if (v->type != VNODE_DIR || !v->ops || !v->ops->lookup || !v->ops->readdir) {
        vnode_unref(v);
        *out = 0;
        return -ENOTDIR;
    }
    *mount = mount_of(real, type, where);
    for (uint32_t k = 0; k < sizeof(ignore_case) / sizeof(ignore_case[0]); k++)
        if (strcmp(type, ignore_case[k]) == 0) *nocase = 1;
    if (v->ops == &ovl_ops) *nocase = node_of(v)->fs->lower_nocase || node_of(v)->fs->upper_nocase;
    fs->pins[i] = open_file_alloc(OPEN_FILE_VNODE, v, O_RDONLY);
    if (!fs->pins[i]) return -ENFILE;
    memcpy(fs->pins[i]->path, where, strlen(where) + 1);
    return 0;
}

static int ovl_mount(block_device_t* dev, const char* options, int read_only, void** state, vnode_t** root) {
    (void)dev;
    char* path = kmalloc(3 * PATH_MAX);
    ovl_fs_t* fs = kmalloc(sizeof(*fs));
    vnode_t *lower = 0, *upper = 0;
    int rc = -ENOMEM, lower_mount = -1, upper_mount = -2;
    if (!path || !fs) {
        kfree(path);
        kfree(fs);
        return rc;
    }
    char *lower_path = path + PATH_MAX, *upper_path = path + 2 * PATH_MAX;
    memset(fs, 0, sizeof(*fs));
    kmutex_init(&fs->lock, "overlay");
    fs->read_only = read_only;

    rc = option(options, "lowerdir", path, PATH_MAX);
    if (rc == 0) rc = -EINVAL;
    if (rc > 0) rc = open_layer(fs, 0, path, lower_path, &lower_mount, &fs->lower_nocase, &lower);
    if (rc != 0) goto fail;
    rc = option(options, "upperdir", path, PATH_MAX);
    if (rc < 0) goto fail;
    if (rc == 0) {
        fs->read_only = 1;
    } else {
        rc = open_layer(fs, 1, path, upper_path, &upper_mount, &fs->upper_nocase, &upper);
        if (rc != 0) goto fail;
        /* A layer inside the other one would show up in itself */
        rc = -EINVAL;
        if (lower_mount == upper_mount && (path_below(lower_path, upper_path) || path_below(upper_path, lower_path))) goto fail;
        if (!fs->read_only && (!upper->ops->create || !upper->ops->mkdir || vfs_mount_is_read_only(upper_mount))) {
            rc = -EROFS;
            goto fail;
        }
    }
    rc = -ENOMEM;
    ovl_node_t* n = node_new(fs, 0, "", lower, upper);
    if (!n) goto fail;
    lower = upper = 0; /* the node has them now */
    n->refs++;
    fs->root = n;
    rc = node_vnode(n, root);
    if (rc != 0) goto fail;
    *state = fs;
    kfree(path);
    return 0;
fail:
    if (fs->root) node_put(fs->root);
    if (lower) vnode_unref(lower);
    if (upper) vnode_unref(upper);
    for (int i = 0; i < 2; i++) if (fs->pins[i]) open_file_unref(fs->pins[i]);
    kmutex_destroy(&fs->lock);
    kfree(fs);
    kfree(path);
    return rc;
}

static int ovl_unmount(void* state, vnode_t* root) {
    ovl_fs_t* fs = state;
    if (fs->live > 1) return -EBUSY;
    vnode_unref(root);
    kmutex_lock(&fs->lock);
    drop_kept(fs, 0);
    node_put(fs->root);
    kmutex_unlock(&fs->lock);
    for (int i = 0; i < 2; i++) if (fs->pins[i]) open_file_unref(fs->pins[i]);
    kmutex_destroy(&fs->lock);
    kfree(fs);
    return 0;
}

static filesystem_t ovl_filesystem = {
    .name = "overlay", .needs_device = 0, .can_write = 1, .mount = ovl_mount, .unmount = ovl_unmount,
};
FILESYSTEM(ovl_filesystem);
