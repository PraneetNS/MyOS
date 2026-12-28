/*
 * The kernel's side of the ext driver on the build machine: memory as the disk, no
 * processes. It makes long random tests fast and lets the compiler check memory use.
 *
 * It also cuts the power. A real disk may write what it was given since the last flush
 * in any order, page by page (block.c writes whole 4 KB pages). A crash state takes for
 * each page any version between the last flush and now. e2fsck then judges the states.
 */
#include "../src/fs/ext.h"
#include <stdarg.h>

/* Not from <stdlib.h>: that would bring in types which the kernel headers define too */
void* malloc(size_t n);
void* calloc(size_t n, size_t size);
void free(void* p);
char* getenv(const char* name);
int atoi(const char* s);
unsigned long strtoul(const char* s, char** end, int base);
void exit(int status) __attribute__((noreturn));
void abort(void) __attribute__((noreturn));

static uint8_t* disk;
static uint64_t disk_size;
static block_device_t dev;

typedef struct version { uint8_t data[BLOCK_PAGE]; struct version* older; } version_t;
static uint8_t* stable;          /* the disk at the last flush */
static version_t** unflushed;    /* per page, newest first */
static unsigned crash_seed, writes, states, max_states = 400;
static const char* crash_dir;
static int fail_every;           /* EXT_FAIL_EVERY: some writes return an error */

static unsigned rnd(void) {
    crash_seed = crash_seed * 1103515245U + 12345U;
    return crash_seed >> 12;
}

static void save_crash_state(void) {
    char name[512];
    snprintf(name, sizeof(name), "%s/crash%u.img", crash_dir, states++);
    FILE* f = fopen(name, "wb");
    for (uint64_t p = 0; p < disk_size / BLOCK_PAGE; p++) {
        int n = 0;
        for (version_t* v = unflushed[p]; v; v = v->older) n++;
        const uint8_t* data = stable + p * BLOCK_PAGE;
        if (n) {
            version_t* v = unflushed[p];
            for (int skip = rnd() % (n + 1); skip > 0 && v; skip--) v = v->older;
            if (v) data = v->data;
        }
        fwrite(data, 1, BLOCK_PAGE, f);
    }
    fclose(f);
}

int block_read(block_device_t* d, uint64_t off, void* buf, uint32_t len) {
    (void)d;
    if (off > disk_size || len > disk_size - off) return -EINVAL;
    memcpy(buf, disk + off, len);
    return 0;
}

int block_write(block_device_t* d, uint64_t off, const void* buf, uint32_t len) {
    if (off > disk_size || len > disk_size - off) return -EINVAL;
    if (d->read_only) { printf("WRITE ON A READ-ONLY DISK\n"); abort(); }
    if (fail_every && rnd() % fail_every == 0) return -EIO;
    writes++;
    while (len > 0) { /* page by page, as block.c does it */
        uint32_t n = BLOCK_PAGE - off % BLOCK_PAGE;
        if (n > len) n = len;
        memcpy(disk + off, buf, n);
        if (crash_dir) {
            uint64_t p = off / BLOCK_PAGE;
            version_t* v = malloc(sizeof(*v));
            memcpy(v->data, disk + p * BLOCK_PAGE, BLOCK_PAGE);
            v->older = unflushed[p];
            unflushed[p] = v;
            if (states < max_states && rnd() % 24 == 0) save_crash_state();
        }
        off += n;
        buf = (const uint8_t*)buf + n;
        len -= n;
    }
    return 0;
}

int block_flush(block_device_t* d) {
    (void)d;
    for (uint64_t p = 0; crash_dir && p < disk_size / BLOCK_PAGE; p++) {
        if (!unflushed[p]) continue;
        memcpy(stable + p * BLOCK_PAGE, unflushed[p]->data, BLOCK_PAGE);
        while (unflushed[p]) {
            version_t* v = unflushed[p];
            unflushed[p] = v->older;
            free(v);
        }
    }
    return 0;
}

void* kmalloc(size_t n) {
    void* p = fail_every && rnd() % (4 * fail_every) == 0 ? 0 : malloc(n);
    if (p) memset(p, 0xA5, n);
    return p;
}
void kfree(void* p) { free(p); }

/* The lock must never be taken twice */
void kmutex_init(kmutex_t* m, const char* name) { memset(m, 0, sizeof(*m)); m->name = name; }
void kmutex_destroy(kmutex_t* m) { if (m->locked) abort(); }
void kmutex_lock(kmutex_t* m) { if (m->locked++) { printf("LOCK TAKEN TWICE\n"); abort(); } }
void kmutex_unlock(kmutex_t* m) { if (m->locked-- != 1) abort(); }
void kmutex_begin_long_op(kmutex_t* m) { (void)m; }
uint32_t rtc_get_epoch(void) { return 1790000000U; }

void kprintf(const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    vprintf(format, ap);
    va_end(ap);
}

static int live_vnodes;

vnode_t* vnode_alloc(vnode_type_t type, const struct fs_ops* ops, void* data) {
    vnode_t* v = calloc(1, sizeof(*v));
    v->type = type;
    v->ops = ops;
    v->fs_data = data;
    v->refcount = 1;
    live_vnodes++;
    return v;
}

void vnode_unref(vnode_t* v) {
    if (--v->refcount > 0) return;
    v->refcount = -1;
    vnode_t copy = *v;
    v->ops->cleanup(&copy);
    live_vnodes--;
    free(v);
}

/* io.h has privileged instructions */
#define IO_H
static uint64_t irq_save(void) { return 0; }
static void irq_restore(uint64_t f) { (void)f; }
#include "../src/fs/ext_super.c"
#include "../src/fs/ext_alloc.c"
#include "../src/fs/ext_inode.c"
#define load load_dir
#include "../src/fs/ext_dir.c"
#include "../src/fs/ext.c"

static void* state;
static vnode_t *root, *held[HOLDS];
static const char* image;

/* As the VFS does it, but without following symbolic links */
static int walk(const char* path, vnode_t** dir, char* last, vnode_t** node) {
    vnode_t* at = root;
    at->refcount++;
    last[0] = 0;
    for (;;) {
        while (*path == '/') path++;
        size_t n = strcspn(path, "/");
        if (n > NAME_MAX) { vnode_unref(at); return -ENAMETOOLONG; }
        if (n == 0) break;
        memcpy(last, path, n);
        last[n] = 0;
        path += n;
        if (at->type != VNODE_DIR) { vnode_unref(at); return -ENOTDIR; }
        if (dir && !path[strspn(path, "/")]) { *dir = at; return 0; }
        vnode_t* next;
        int rc = at->ops->lookup(at, last, &next);
        vnode_unref(at);
        if (rc != 0) return rc;
        at = next;
    }
    if (dir) { vnode_unref(at); return -EBUSY; }
    *node = at;
    return 0;
}

#define WITH_NODE(path) vnode_t* v; int rc = walk(path, 0, (char[256]){0}, &v); if (rc != 0) return rc
#define WITH_DIR(path) vnode_t* d; char name[256]; int rc = walk(path, &d, name, 0); if (rc != 0) return rc

static int b_create(const char* path, int mode) {
    WITH_DIR(path);
    vnode_t* v;
    rc = d->ops->create(d, name, &v);
    vnode_unref(d);
    if (rc != 0) return rc;
    rc = v->ops->chmod(v, mode & ~022);
    vnode_unref(v);
    return rc;
}
static int b_mkdir(const char* path, int mode) {
    WITH_DIR(path);
    vnode_t* v;
    rc = d->ops->mkdir(d, name, &v);
    vnode_unref(d);
    if (rc != 0) return rc;
    rc = v->ops->chmod(v, mode & ~022);
    vnode_unref(v);
    return rc;
}
static int b_pwrite(const char* path, uint32_t off, const uint8_t* p, uint32_t n) {
    WITH_NODE(path);
    rc = v->type == VNODE_DIR ? -EISDIR : v->ops->write(v, off, p, n);
    vnode_unref(v);
    return rc;
}
static int b_append(const char* path, const uint8_t* p, uint32_t n) {
    WITH_NODE(path);
    rc = v->type == VNODE_DIR ? -EISDIR : v->ops->write(v, v->size, p, n);
    vnode_unref(v);
    return rc;
}
static int b_pread(const char* path, uint32_t off, uint8_t* p, uint32_t n) {
    WITH_NODE(path);
    rc = v->ops->read(v, off, p, n);
    vnode_unref(v);
    return rc;
}
static int b_trunc(const char* path, uint32_t n) { WITH_NODE(path); rc = v->ops->truncate(v, n); vnode_unref(v); return rc; }
static int b_chmod(const char* path, int mode) { WITH_NODE(path); rc = v->ops->chmod(v, mode); vnode_unref(v); return rc; }
static int b_rmdir(const char* path) { WITH_DIR(path); rc = d->ops->rmdir(d, name); vnode_unref(d); return rc; }
static int b_unlink(const char* path) { WITH_DIR(path); rc = d->ops->unlink(d, name); vnode_unref(d); return rc; }
static int b_symlink(const char* t, const char* path) { WITH_DIR(path); rc = d->ops->symlink(d, name, t); vnode_unref(d); return rc; }
static int b_link(const char* a, const char* b) {
    WITH_NODE(a);
    vnode_t* d;
    char name[256];
    rc = walk(b, &d, name, 0);
    if (rc == 0) {
        rc = d->ops->link(d, name, v);
        vnode_unref(d);
    }
    vnode_unref(v);
    return rc;
}
static int b_rename(const char* a, const char* b) {
    WITH_DIR(a);
    vnode_t* d2;
    char name2[256];
    rc = walk(b, &d2, name2, 0);
    if (rc == 0) {
        rc = d->ops->rename(d, name, d2, name2);
        vnode_unref(d2);
    }
    vnode_unref(d);
    return rc;
}
static int b_stat(const char* path, info_t* i) {
    WITH_NODE(path);
    struct stat st;
    v->ops->stat(v, &st);
    vnode_unref(v);
    i->mode = st.st_mode;
    i->links = st.st_nlink;
    i->size = st.st_size;
    return 0;
}
static int b_readlink(const char* path, char* text, int max) {
    WITH_NODE(path);
    rc = v->ops->read(v, 0, (uint8_t*)text, max - 1);
    vnode_unref(v);
    text[rc < 0 ? 0 : rc] = 0;
    return rc;
}
static int b_list(const char* path, list_fn fn, void* arg) {
    WITH_NODE(path);
    struct dirent e;
    uint32_t at = 0;
    while ((rc = v->ops->readdir(v, at, &e)) > 0) {
        at += rc;
        fn(e.d_name, arg);
    }
    vnode_unref(v);
    return rc;
}
static int b_hold(int slot, const char* path) { WITH_NODE(path); if (v->type == VNODE_DIR) { vnode_unref(v); return -EISDIR; } held[slot] = v; return 0; }
static int b_hold_io(int slot, uint32_t off, uint8_t* p, uint32_t n, int write_it) {
    vnode_t* v = held[slot];
    return write_it ? v->ops->write(v, off, p, n) : v->ops->read(v, off, p, n);
}
static int b_drop(int slot) { vnode_unref(held[slot]); held[slot] = 0; return 0; }
static int b_sync(void) { return ext_sync(state); }

static int b_start(int argc, char** argv, const char** script, const char** output) {
    if (argc < 4) return -1;
    setvbuf(stdout, 0, _IOLBF, 0);
    image = argv[1];
    *script = argv[2];
    *output = argv[3];
    int ro = argc > 4 && strcmp(argv[4], "ro") == 0;
    FILE* f = fopen(image, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    disk_size = ftell(f) & ~(uint64_t)(BLOCK_PAGE - 1);
    rewind(f);
    disk = malloc(disk_size);
    if (fread(disk, 1, disk_size, f) != disk_size) return -1;
    fclose(f);
    if (getenv("EXT_FAIL_EVERY")) fail_every = atoi(getenv("EXT_FAIL_EVERY"));
    crash_seed = argc > 5 ? atoi(argv[5]) : 1;
    if (argc > 6) {
        crash_dir = argv[6];
        stable = malloc(disk_size);
        memcpy(stable, disk, disk_size);
        unflushed = calloc(disk_size / BLOCK_PAGE, sizeof(*unflushed));
    }
    strcpy(dev.name, "host");
    dev.sectors = disk_size / 512;
    int type = ext_probe_type(&dev);
    if (type > 2) ro = 1;
    dev.read_only = ro;
    int rc = type ? mount_type(&dev, type, ro, &state, &root) : -EINVAL;
    if (rc != 0) {
        printf("mount %d\n", rc);
        exit(3);
    }
    return 0;
}

static int b_finish(void) {
    for (int i = 0; i < HOLDS; i++) if (held[i]) b_drop(i);
    if (live_vnodes != 1) { printf("VNODES LEFT: %d\n", live_vnodes); abort(); }
    int rc = ext_unmount(state, root);
    if (rc != 0) { printf("UNMOUNT %d\n", rc); abort(); }
    block_flush(&dev);
    if (!dev.read_only) {
        FILE* f = fopen(image, "r+b");
        fwrite(disk, 1, disk_size, f);
        fclose(f);
    }
    free(disk); free(stable); free(unflushed);
    printf("%u writes, %u crash states\n", writes, states);
    return 0;
}
