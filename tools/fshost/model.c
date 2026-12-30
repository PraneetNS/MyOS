/*
 * Random operations on a file system driver and on memfs, a simple file system in memory
 * that serves as the model. Both must give the same results and end up with the same tree.
 * For the overlay, memfs also provides the two layers.
 */
#include "host.h"
#include "tmpfs.h"

typedef struct mnode {
    struct mnode *next, *child;     /* siblings, first child */
    struct mfs* fs;
    int is_dir, refs;
    uint32_t cookie, ino, mode;
    uint8_t* data;
    uint32_t size, cap;
    char name[NAME_MAX + 1];
} mnode_t;

typedef struct mfs {
    mnode_t* root;
    int nocase;
    uint32_t cookies, inos;
    int fail_one_in;                /* 0: never; else some operations fail with -EIO */
    int frozen;                     /* a write is an error in the test */
} mfs_t;

static const struct fs_ops mem_ops;

static char fold(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static int name_cmp(const char* a, const char* b, int nocase) {
    for (;; a++, b++) {
        int x = nocase ? fold(*a) : *a, y = nocase ? fold(*b) : *b;
        if (x != y || !x) return x - y;
    }
}

static int broken(mfs_t* fs) { return fs->fail_one_in && rnd((uint32_t)fs->fail_one_in) == 0; }

static mnode_t* new_node(mfs_t* fs, const char* name, int is_dir) {
    mnode_t* n = malloc(sizeof(*n));
    memset(n, 0, sizeof(*n));
    strcpy(n->name, name);
    n->fs = fs;
    n->is_dir = is_dir;
    n->refs = 1;
    n->ino = ++fs->inos;
    n->mode = is_dir ? 0755 : 0644;
    return n;
}

static void put(mnode_t* n) {
    if (--n->refs > 0) return;
    while (n->child) {
        mnode_t* c = n->child;
        n->child = c->next;
        put(c);
    }
    free(n->data);
    free(n);
}

static mnode_t** slot(mnode_t* dir, const char* name) {
    mnode_t** at = &dir->child;
    while (*at && name_cmp((*at)->name, name, dir->fs->nocase) != 0) at = &(*at)->next;
    return at;
}

static void attach(mnode_t* dir, mnode_t* n) {
    n->cookie = ++dir->fs->cookies + 1;
    n->next = dir->child;
    dir->child = n;
}

/* Like FAT and tmpfs, every lookup gives another vnode, with the size of that moment */
static vnode_t* vnode_for(mnode_t* n) {
    vnode_t* v = vnode_alloc(n->is_dir ? VNODE_DIR : VNODE_FILE, &mem_ops, n);
    if (!v) fail("out of vnodes", 0);
    n->refs++;
    v->size = n->size;
    return v;
}

static int mem_lookup(vnode_t* d, const char* name, vnode_t** out) {
    mnode_t* dir = d->fs_data;
    if (broken(dir->fs)) return -EIO;
    mnode_t* n = *slot(dir, name);
    if (!n) return -ENOENT;
    *out = vnode_for(n);
    return 0;
}

static int mem_read(vnode_t* v, uint64_t off, uint8_t* buf, uint32_t count) {
    mnode_t* n = v->fs_data;
    if (broken(n->fs)) return -EIO;
    if (off >= n->size) return 0;
    if (count > n->size - off) count = n->size - off;
    memcpy(buf, n->data + off, count);
    return (int)count;
}

static void resize(mnode_t* n, uint32_t size) {
    if (size > n->cap) {
        uint8_t* p = malloc(size * 2);
        memset(p, 0, size * 2);
        if (n->size) memcpy(p, n->data, n->size);
        free(n->data);
        n->data = p;
        n->cap = size * 2;
    }
    if (size < n->size) memset(n->data + size, 0, n->size - size);
    n->size = size;
}

static void changing(mfs_t* fs) { if (fs->frozen) fail("the lower layer was written to", 0); }

static int mem_write(vnode_t* v, uint64_t off, const uint8_t* buf, uint32_t count) {
    mnode_t* n = v->fs_data;
    changing(n->fs);
    if (count == 0) return 0;
    if (broken(n->fs)) return -ENOSPC;
    if (count > 1 && n->fs->fail_one_in && rnd(8) == 0) count /= 2;
    if (off > n->size && n->cap > off) memset(n->data + n->size, 0x77, off - n->size); /* FAT leaves garbage */
    if (off + count > n->size) resize(n, off + count);
    memcpy(n->data + off, buf, count);
    v->size = n->size;
    return (int)count;
}

static int mem_truncate(vnode_t* v, uint64_t size) {
    mnode_t* n = v->fs_data;
    changing(n->fs);
    if (broken(n->fs)) return -EIO;
    if (size > n->size && n->data && n->cap > n->size) memset(n->data + n->size, 0, n->cap - n->size);
    resize(n, size);
    v->size = size;
    return 0;
}

static int mem_make(vnode_t* d, const char* name, vnode_t** out, int is_dir) {
    mnode_t* dir = d->fs_data;
    changing(dir->fs);
    if (broken(dir->fs)) return -ENOSPC;
    if (*slot(dir, name)) return -EEXIST;
    mnode_t* n = new_node(dir->fs, name, is_dir);
    attach(dir, n);
    *out = vnode_for(n);
    return 0;
}

static int mem_create(vnode_t* d, const char* name, vnode_t** out) { return mem_make(d, name, out, 0); }
static int mem_mkdir(vnode_t* d, const char* name, vnode_t** out) { return mem_make(d, name, out, 1); }

static int mem_remove(vnode_t* d, const char* name, int is_dir) {
    mnode_t* dir = d->fs_data;
    changing(dir->fs);
    if (broken(dir->fs)) return -EIO;
    mnode_t **at = slot(dir, name), *n = *at;
    if (!n) return -ENOENT;
    if (n->is_dir != is_dir) return is_dir ? -ENOTDIR : -EISDIR;
    if (n->child) return -ENOTEMPTY;
    *at = n->next;
    put(n);
    return 0;
}

static int mem_unlink(vnode_t* d, const char* name) { return mem_remove(d, name, 0); }
static int mem_rmdir(vnode_t* d, const char* name) { return mem_remove(d, name, 1); }

static int contains(const mnode_t* top, const mnode_t* n) {
    if (top == n) return 1;
    for (const mnode_t* c = top->child; c; c = c->next)
        if (c->is_dir && contains(c, n)) return 1;
    return 0;
}

static int mem_rename(vnode_t* od, const char* old, vnode_t* nd, const char* new_name) {
    mnode_t *from = od->fs_data, *to = nd->fs_data;
    changing(from->fs);
    if (broken(from->fs)) return -EIO;
    mnode_t* n = *slot(from, old);
    if (!n) return -ENOENT;
    mnode_t* t = *slot(to, new_name);
    if (t == n) {
        strcpy(n->name, new_name);
        return 0;
    }
    if (n->is_dir && contains(n, to)) return -EINVAL;
    if (t) {
        if (n->is_dir && !t->is_dir) return -ENOTDIR;
        if (!n->is_dir && t->is_dir) return -EISDIR;
        if (t->child) return -ENOTEMPTY;
        *slot(to, new_name) = t->next;
        put(t);
    }
    *slot(from, old) = n->next;
    strcpy(n->name, new_name);
    attach(to, n);
    return 0;
}

static int mem_readdir(vnode_t* d, uint64_t index, struct dirent* e) {
    mnode_t *dir = d->fs_data, *best = 0;
    if (broken(dir->fs)) return -EIO;
    if (index < 2) {
        strcpy(e->d_name, index ? ".." : ".");
        e->d_type = 2;
        return 1;
    }
    for (mnode_t* c = dir->child; c; c = c->next)
        if (c->cookie >= index && (!best || c->cookie < best->cookie)) best = c;
    if (!best) return 0;
    strcpy(e->d_name, best->name);
    e->d_type = best->is_dir ? 2 : 1;
    e->d_ino = best->ino;
    e->d_size = best->size;
    return (int)(best->cookie - index + 1);
}

static int mem_stat(vnode_t* v, struct stat* st) {
    mnode_t* n = v->fs_data;
    st->st_ino = n->ino;
    st->st_mode = n->mode | (n->is_dir ? S_IFDIR : S_IFREG);
    st->st_size = n->size;
    return 0;
}

static int mem_chmod(vnode_t* v, uint32_t mode) {
    mnode_t* n = v->fs_data;
    changing(n->fs);
    n->mode = mode;
    return 0;
}

static int mem_cleanup(vnode_t* v) { put(v->fs_data); return 0; }

static const struct fs_ops mem_ops = {
    .lookup = mem_lookup, .read = mem_read, .write = mem_write, .create = mem_create, .mkdir = mem_mkdir,
    .unlink = mem_unlink, .rmdir = mem_rmdir, .rename = mem_rename, .readdir = mem_readdir,
    .truncate = mem_truncate, .stat = mem_stat, .chmod = mem_chmod, .cleanup = mem_cleanup,
};

/* ---- the VFS, as far as the overlay needs it ------------------------------ */

static vnode_t* s_layer[2];
static const char* s_type[2];

int vfs_resolve_path_ex(const char* path, const char* cwd, vnode_t** out, int follow, char* canon, int max) {
    (void)cwd; (void)follow; (void)max;
    int i = strcmp(path, "/upper") == 0;
    strcpy(canon, path);
    *out = s_layer[i];
    vnode_ref(*out);
    return 0;
}

int vfs_get_mount_info(int i, char* dev, char* path, char* type) {
    (void)dev;
    if (i > 1) return 0;
    strcpy(path, i ? "/upper" : "/lower");
    strcpy(type, s_type[i]);
    return 1;
}

int vfs_mount_is_read_only(int i) { (void)i; return 0; }

open_file_t* open_file_alloc(open_file_type_t type, vnode_t* v, int flags) {
    open_file_t* of = malloc(sizeof(*of));
    memset(of, 0, sizeof(*of));
    of->type = type;
    of->flags = flags;
    of->vnode = v;
    vnode_ref(v);
    return of;
}

void open_file_unref(open_file_t* of) {
    vnode_unref(of->vnode);
    free(of);
}

int tmpfs_is_tmpfs_vnode(vnode_t* v) { (void)v; return 0; }
int tmpfs_chmod_vnode(vnode_t* v, uint32_t m) { (void)v; (void)m; return 0; }
int tmpfs_link_vnode(vnode_t* a, vnode_t* b, const char* n) { (void)a; (void)b; (void)n; return -EPERM; }

/* ---- comparing trees ------------------------------------------------------ */

static int s_fold;  /* names may differ in case */

static uint32_t count_entries(vnode_t* d) {
    struct dirent e;
    uint32_t index = 0, n = 0;
    int rc;
    while ((rc = d->ops->readdir(d, index, &e)) > 0) {
        index += (uint32_t)rc;
        if (strcmp(e.d_name, ".") != 0 && strcmp(e.d_name, "..") != 0) n++;
    }
    if (rc < 0) fail("readdir failed", 0);
    return n;
}

static void same_file(vnode_t* a, vnode_t* b, const char* name) {
    static uint8_t x[70001], y[70001];
    struct stat sa, sb;
    memset(&sa, 0, sizeof(sa));
    memset(&sb, 0, sizeof(sb));
    a->ops->stat(a, &sa);
    b->ops->stat(b, &sb);
    if (sa.st_size != sb.st_size || a->size != sa.st_size) {
        printf("size %u (vnode %u), model %u\n", sa.st_size, a->size, sb.st_size);
        fail("sizes differ", name);
    }
    for (uint32_t pos = 0;;) {
        int n = a->ops->read(a, pos, x, sizeof(x)), m = b->ops->read(b, pos, y, sizeof(y));
        if (n != m || (n > 0 && memcmp(x, y, (size_t)n) != 0)) fail("contents differ", name);
        if (n <= 0) break;
        pos += (uint32_t)n;
    }
}

/* a is the tested one, b the model */
static void same_tree(vnode_t* a, vnode_t* b) {
    struct dirent e, seen;
    uint32_t index = 0;
    int rc;
    while ((rc = a->ops->readdir(a, index, &e)) > 0) {
        index += (uint32_t)rc;
        if (strcmp(e.d_name, ".") == 0 || strcmp(e.d_name, "..") == 0) continue;
        int r2, twice = 0; /* each name once */
        for (uint32_t k = 0; (r2 = a->ops->readdir(a, k, &seen)) > 0; k += (uint32_t)r2)
            twice += name_cmp(seen.d_name, e.d_name, s_fold) == 0;
        if (twice != 1) fail("a name is listed more than once", e.d_name);
        vnode_t *x, *y;
        if (a->ops->lookup(a, e.d_name, &x) != 0) fail("listed, but not found", e.d_name);
        if (b->ops->lookup(b, e.d_name, &y) != 0) fail("should not be there", e.d_name);
        if (x->type != y->type || (x->type == VNODE_DIR) != (e.d_type == 2)) fail("types differ", e.d_name);
        if (x->type == VNODE_DIR) same_tree(x, y);
        else same_file(x, y, e.d_name);
        vnode_unref(x);
        vnode_unref(y);
    }
    if (rc < 0) fail("readdir failed", 0);
    if (count_entries(a) != count_entries(b)) fail("files are missing", 0);
}

/* ---- random operations ---------------------------------------------------- */

static uint8_t s_noise[300000];
static int s_free_case;     /* use any case for a name; otherwise always the same */

static void random_name(char* out) {
    static const char* const stem[] = { "a", "b", "file.txt", "Data", "a longer name with spaces.txt", "x.y.z", "deep" };
    strcpy(out, stem[rnd(7)]);
    size_t n = strlen(out);
    if (rnd(3) == 0) { out[n] = (char)('0' + rnd(10)); out[n + 1] = 0; }
    if (s_free_case)
        for (char* p = out; *p; p++) if (rnd(3) == 0) *p = *p >= 'a' && *p <= 'z' ? (char)(*p - 32) : fold(*p);
}

/* The same random directory in both trees */
static void random_dir(vnode_t* a, vnode_t* b, vnode_t** x, vnode_t** y) {
    vnode_ref(a);
    vnode_ref(b);
    while (rnd(4)) {
        struct dirent e;
        uint32_t index = 0, dirs = 0;
        int rc;
        char pick[NAME_MAX + 1] = "";
        while ((rc = b->ops->readdir(b, index, &e)) > 0) {
            index += (uint32_t)rc;
            if (e.d_type == 2 && strcmp(e.d_name, ".") != 0 && strcmp(e.d_name, "..") != 0 && rnd(++dirs) == 0) strcpy(pick, e.d_name);
        }
        if (!pick[0]) break;
        vnode_t *u, *v;
        if (b->ops->lookup(b, pick, &v) != 0) fail("model lookup", pick);
        if (a->ops->lookup(a, pick, &u) != 0) fail("a directory is missing", pick);
        vnode_unref(a);
        vnode_unref(b);
        a = u;
        b = v;
    }
    *x = a;
    *y = b;
}

static void fill(vnode_t* dir, int depth) {
    for (uint32_t n = 3 + rnd(8); n > 0; n--) {
        char name[NAME_MAX + 1];
        vnode_t* v = 0;
        random_name(name);
        if (depth < 4 && rnd(3) == 0) {
            if (dir->ops->mkdir(dir, name, &v) == 0) fill(v, depth + 1);
        } else if (dir->ops->create(dir, name, &v) == 0) {
            uint32_t len = rnd(4) == 0 ? rnd(90000) : rnd(600);
            v->ops->write(v, 0, s_noise + rnd(1000), len);
        }
        if (v) vnode_unref(v);
    }
}

static void copy_tree(vnode_t* from, vnode_t* to) {
    struct dirent e;
    uint32_t index = 0;
    int rc;
    while ((rc = from->ops->readdir(from, index, &e)) > 0) {
        index += (uint32_t)rc;
        if (strcmp(e.d_name, ".") == 0 || strcmp(e.d_name, "..") == 0) continue;
        vnode_t *a, *b;
        from->ops->lookup(from, e.d_name, &a);
        if (a->type == VNODE_DIR) {
            to->ops->mkdir(to, e.d_name, &b);
            copy_tree(a, b);
        } else {
            to->ops->create(to, e.d_name, &b);
            uint32_t size = a->size;
            uint8_t* buf = malloc(size + 1);
            for (uint32_t pos = 0; pos < size;) pos += (uint32_t)a->ops->read(a, pos, buf + pos, size - pos);
            if (size) b->ops->write(b, 0, buf, size);
            free(buf);
        }
        vnode_unref(a);
        vnode_unref(b);
    }
}

#define HANDLES 6
static vnode_t *s_a[HANDLES], *s_b[HANDLES]; /* open files, in both trees */

static void close_handle(int h) {
    if (!s_a[h]) return;
    vnode_unref(s_a[h]);
    vnode_unref(s_b[h]);
    s_a[h] = s_b[h] = 0;
}

static int s_skipped, s_done, s_errors;

/* faults: the tested file system may fail with an I/O error; then only do not crash */
static void step(vnode_t* a, vnode_t* b, int faults) {
    vnode_t *x, *y, *x2, *y2, *u = 0, *v = 0;
    char name[NAME_MAX + 1], other[NAME_MAX + 1];
    int h = (int)rnd(HANDLES), op = (int)rnd(12), r = 0, m = 0;
    const char* what = "?";
    if (faults) {
        x = a;
        vnode_ref(x);
        for (int i = 0; i < 3 && rnd(3); i++) {
            random_name(name);
            if (x->ops->lookup(x, name, &u) != 0) continue;
            if (u->type != VNODE_DIR) { vnode_unref(u); continue; }
            vnode_unref(x);
            x = u;
        }
        u = 0;
        x2 = rnd(2) ? x : a;
        vnode_ref(x2);
        y = y2 = 0;
    } else {
        random_dir(a, b, &x, &y);
        random_dir(a, b, &x2, &y2);
    }
    random_name(name);
    random_name(other);
    if (op <= 1) {
        what = "create";
        r = x->ops->create(x, name, &u);
        if (y) m = y->ops->create(y, name, &v);
    } else if (op == 2) {
        what = "mkdir";
        r = x->ops->mkdir(x, name, &u);
        if (y) m = y->ops->mkdir(y, name, &v);
    } else if (op == 3 || op == 4) {
        what = "unlink";
        r = x->ops->unlink(x, name);
        if (y) m = y->ops->unlink(y, name);
    } else if (op == 5) {
        what = "rmdir";
        r = x->ops->rmdir(x, name);
        if (y) m = y->ops->rmdir(y, name);
    } else if (op == 6 || op == 7) {
        what = "rename";
        r = x->ops->rename(x, name, x2, other);
        if (r == -EXDEV) s_skipped++;
        else if (y) m = y->ops->rename(y, name, y2, other);
        if (r == -EXDEV) m = r;
    } else if (op == 8) {
        what = "open";
        r = x->ops->lookup(x, name, &u);
        if (y) m = y->ops->lookup(y, name, &v);
        if (r == 0 && m == 0 && y && u->type == VNODE_FILE) {
            close_handle(h);
            s_a[h] = u;
            s_b[h] = v;
            u = v = 0;
        }
    }
    if (r != m && !faults) {
        printf("%s %s %s: %d, model %d\n", what, name, other, r, m);
        fail("results differ", what);
    }
    if (faults && r < 0) s_errors++;
    /* Write into what was just made, or into an open file */
    vnode_t *f = u && u->type == VNODE_FILE ? u : s_a[h], *g = u && u->type == VNODE_FILE ? v : s_b[h];
    if (f && op != 8) {
        uint32_t off = rnd(3) ? 0 : rnd(f->size + 3000), len = rnd(5) == 0 ? rnd(200000) : rnd(700);
        if (rnd(4) == 0) {
            r = f->ops->truncate(f, off);
            if (g && r != -ESTALE) m = g->ops->truncate(g, off);
        } else {
            const uint8_t* src = s_noise + rnd(5000);
            r = f->ops->write(f, off, src, len);
            if (g && r != -ESTALE) { /* the model does it as POSIX says: a gap reads as zeros */
                struct stat st = { 0 };
                g->ops->stat(g, &st);
                if (off > st.st_size && len) g->ops->truncate(g, off);
                m = g->ops->write(g, off, src, len);
            }
        }
        if (r == -ESTALE) close_handle(h);  /* deleted, and never copied up */
        else if (!faults && r != m) fail("write or truncate", "results differ");
        else if (g) same_file(f, g, name);
    }
    if (u) vnode_unref(u);
    if (v) vnode_unref(v);
    vnode_unref(x);
    vnode_unref(x2);
    if (y) vnode_unref(y);
    if (y2) vnode_unref(y2);
    s_done++;
}

static mfs_t* new_mfs(int nocase, vnode_t** root) {
    mfs_t* fs = malloc(sizeof(*fs));
    memset(fs, 0, sizeof(*fs));
    fs->nocase = nocase;
    fs->root = new_node(fs, "", 1);
    *root = vnode_for(fs->root);
    return fs;
}

static void free_mfs(mfs_t* fs, vnode_t* root) {
    vnode_unref(root);
    put(fs->root);
    free(fs);
}

static void make_noise(void) {
    for (uint32_t i = 0; i < sizeof(s_noise); i++) s_noise[i] = (uint8_t)rnd(256);
}

/* Write to a damaged image: anything may fail, but nothing may crash, hang or leak */
void write_damaged(filesystem_t* fs, block_device_t* dev) {
    vnode_t* root;
    void* state;
    if (!s_noise[0] && !s_noise[1]) make_noise();
    if (fs->mount(dev, "", 0, &state, &root) != 0) return;
    for (int i = 0; i < 60; i++) step(root, 0, 1);
    for (int h = 0; h < HANDLES; h++) close_handle(h);
    if (fs->unmount(state, root) != 0) fail("unmount", fs->name);
}

extern filesystem_t* const get_overlay;

void overlay_test(int ops) {
    int nocase_low = (int)rnd(2), nocase_up = (int)rnd(2), faults = rnd(4) == 0;
    vnode_t *low, *up, *model, *orig, *root;
    make_noise();
    mfs_t *lfs = new_mfs(nocase_low, &low), *ufs = new_mfs(nocase_up, &up);
    mfs_t *mfs = new_mfs(nocase_low || nocase_up, &model), *ofs = new_mfs(nocase_low, &orig);
    s_fold = nocase_low || nocase_up;
    fill(low, 0);
    copy_tree(low, model);
    copy_tree(low, orig);
    /* With a case-sensitive upper layer, new names are case-sensitive too */
    s_free_case = nocase_up && nocase_low;
    s_layer[0] = low;
    s_layer[1] = up;
    s_type[0] = nocase_low ? "fat32" : "vfs";
    s_type[1] = nocase_up ? "exfat" : "vfs";
    lfs->frozen = 1;

    void* state;
    const char* options = "lowerdir=/lower,upperdir=/upper,workdir=/w";
    if (get_overlay->mount(0, options, 0, &state, &root) != 0) fail("overlay mount", 0);
    same_tree(root, model);
    if (faults) ufs->fail_one_in = 5 + (int)rnd(60);
    if (faults && rnd(2)) lfs->fail_one_in = 5 + (int)rnd(60);
    for (int i = 0; i < ops; i++) {
        step(root, model, faults);
        if (!faults && rnd(100) == 0) same_tree(root, model);
        if (rnd(400) == 0) { /* what is on the "disk" must give the same tree again */
            ufs->fail_one_in = lfs->fail_one_in = 0;
            for (int h = 0; h < HANDLES; h++) close_handle(h);
            vnode_t* v;
            if (root->ops->lookup(root, "a", &v) == 0) {
                if (get_overlay->unmount(state, root) != -EBUSY) fail("unmount with an open file", 0);
                vnode_unref(v);
            }
            if (get_overlay->unmount(state, root) != 0) fail("overlay unmount", 0);
            if (get_overlay->mount(0, options, 0, &state, &root) != 0) fail("overlay mount", 0);
            if (!faults) same_tree(root, model);
            if (faults) ufs->fail_one_in = 5 + (int)rnd(60);
        }
    }
    ufs->fail_one_in = lfs->fail_one_in = 0;
    if (!faults) same_tree(root, model);
    for (int h = 0; h < HANDLES; h++) close_handle(h);
    if (get_overlay->unmount(state, root) != 0) fail("overlay unmount", 0);
    s_fold = 0;
    same_tree(low, orig);
    printf("overlay: %d operations, %d EXDEV, %d errors, %s below, %s above%s\n", s_done, s_skipped, s_errors,
           nocase_low ? "FAT-like" : "tmpfs-like", nocase_up ? "FAT-like" : "tmpfs-like", faults ? ", with I/O errors" : "");
    free_mfs(lfs, low);
    free_mfs(ufs, up);
    free_mfs(mfs, model);
    free_mfs(ofs, orig);
}

/*
 * Random changes to an image with the driver. It must be large enough; with `tight` it is
 * not, and then operations may fail, and only the image is checked afterwards.
 */
void write_test(filesystem_t* fs, block_device_t* dev, int ops, int tight) {
    vnode_t *root, *model;
    void* state;
    make_noise();
    mfs_t* mfs = new_mfs(1, &model);
    s_fold = 1;
    s_free_case = 1;
    if (fs->mount(dev, "", 0, &state, &root) != 0) fail("mount", fs->name);
    if (!tight) copy_tree(root, model);
    for (int i = 0; i < ops; i++) {
        step(root, model, tight);
        if (!tight && rnd(100) == 0) same_tree(root, model);
        if (rnd(300) == 0) {
            for (int h = 0; h < HANDLES; h++) close_handle(h);
            if (fs->unmount(state, root) != 0) fail("unmount", fs->name);
            if (fs->mount(dev, "", 0, &state, &root) != 0) fail("mount", fs->name);
            if (!tight) same_tree(root, model);
        }
    }
    if (!tight) same_tree(root, model);
    for (int h = 0; h < HANDLES; h++) close_handle(h);
    if (fs->unmount(state, root) != 0) fail("unmount", fs->name);
    printf("%s: %d operations, %d errors\n", fs->name, s_done, s_errors);
    free_mfs(mfs, model);
}
