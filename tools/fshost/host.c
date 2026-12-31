/*
 * Runs MyOS file system drivers (src/fs) as a normal Linux program, so that they can
 * be tested and fuzzed with the address and undefined behaviour sanitizers.
 * Built and used by tools/hwtest_fs.py.
 *
 *   fshost dump TYPE IMAGE [OPTIONS]         one line for each file
 *   fshost fuzz TYPE IMAGE SEED COUNT        mount and walk COUNT damaged copies
 *   fshost write TYPE IMAGE SEED OPS [tight] random writes, checked against a model
 *   fshost overlay SEED OPS                  random operations on overlayfs, same
 *
 * The kernel headers clash with those of the C library, hence the prototypes here.
 */
#include "host.h"

int fflush(void*);
void abort(void) __attribute__((noreturn));
int atoi(const char*);
unsigned alarm(unsigned);
void* fopen(const char*, const char*);
size_t fread(void*, size_t, size_t, void*);
size_t fwrite(const void*, size_t, size_t, void*);
int fseek(void*, long, int);
long ftell(void*);
int fclose(void*);

void fail(const char* what, const char* detail) {
    printf("FAILED: %s: %s\n", what, detail ? detail : "");
    fflush(0);
    abort();
}

/* ---- what the kernel provides ------------------------------------------- */

static long s_allocs;

void* kmalloc(size_t n) {
    if (n == 0 || n > (64u << 20)) return 0;
    void* p = malloc(n);
    if (p) {
        memset(p, 0xA5, n); /* like the kernel heap, not zeroed */
        s_allocs++;
    }
    return p;
}

void kfree(void* p) {
    if (p) s_allocs--;
    free(p);
}

void kprintf(const char* fmt, ...) { (void)fmt; }
void serial_printf(const char* fmt, ...) { (void)fmt; }
uint32_t timer_get_ticks(void) { static uint32_t t; return t++ / 64; }
uint32_t rtc_get_epoch(void) { return 1700000000; }

static int s_locks;
void kmutex_init(kmutex_t* m, const char* name) { memset(m, 0, sizeof(*m)); m->name = name; }
void kmutex_destroy(kmutex_t* m) { if (m->depth) fail("destroyed while locked", m->name); }
void kmutex_lock(kmutex_t* m) { m->depth++; s_locks++; }
void kmutex_unlock(kmutex_t* m) { if (--m->depth < 0) fail("unlocked twice", m->name); s_locks--; }
void kmutex_begin_long_op(kmutex_t* m) { (void)m; }
void kmutex_end_long_op(kmutex_t* m) { (void)m; }

#define VNODES 512
static vnode_t s_vnodes[VNODES];

vnode_t* vnode_alloc(vnode_type_t type, const struct fs_ops* ops, void* data) {
    for (int i = 0; i < VNODES; i++) {
        if (s_vnodes[i].refcount != 0) continue;
        s_vnodes[i] = (vnode_t){ .type = type, .ops = ops, .fs_data = data, .refcount = 1 };
        return &s_vnodes[i];
    }
    return 0;
}

int vfs_readdir_at(vnode_t* dir, uint64_t* pos, struct dirent* entry) {
    entry->d_next = 0;
    int rc = dir->ops->readdir(dir, *pos, entry);
    if (rc <= 0) return rc;
    *pos = entry->d_next ? entry->d_next : *pos + (uint32_t)rc;
    return 1;
}

void vnode_ref(vnode_t* v) {
    if (v->refcount <= 0) fail("reference to a dead vnode", 0);
    v->refcount++;
}

void vnode_unref(vnode_t* v) {
    if (!v) return;
    if (v->refcount <= 0) fail("too many unrefs", 0);
    if (--v->refcount) return;
    v->refcount = -1;
    vnode_t copy = *v;
    v->fs_data = 0;
    if (copy.ops->cleanup) copy.ops->cleanup(&copy);
    v->refcount = 0;
}

int vnodes_in_use(void) {
    int n = 0;
    for (int i = 0; i < VNODES; i++) n += s_vnodes[i].refcount != 0;
    return n;
}

void check_idle(const char* where, long allocs) {
    if (vnodes_in_use()) fail("vnodes leaked", where);
    if (s_locks) fail("a mutex is still held", where);
    if (s_allocs != allocs) fail("memory leaked", where);
}

long allocations(void) { return s_allocs; }

/* A block device in memory */
static uint8_t* s_image;
static uint64_t s_size;

static int in_range(uint64_t off, uint32_t len) { return off <= s_size && len <= s_size - off; }

int block_read(block_device_t* d, uint64_t off, void* buf, uint32_t len) {
    (void)d;
    if (!in_range(off, len)) return -EINVAL;
    memcpy(buf, s_image + off, len);
    return 0;
}

int block_write(block_device_t* d, uint64_t off, const void* buf, uint32_t len) {
    if (!in_range(off, len)) return -EINVAL;
    if (d->read_only) fail("write to a read-only device", 0);
    memcpy(s_image + off, buf, len);
    return 0;
}

int block_flush(block_device_t* d) { (void)d; return 0; }

/* ---- helpers ------------------------------------------------------------- */

uint32_t g_rand;
uint32_t rnd(uint32_t below) {
    g_rand ^= g_rand << 13;
    g_rand ^= g_rand >> 17;
    g_rand ^= g_rand << 5;
    return below ? g_rand % below : 0;
}

static filesystem_t* find_fs(const char* name) {
    for (int i = 0; g_filesystems[i]; i++)
        if (strcmp(g_filesystems[i]->name, name) == 0) return g_filesystems[i];
    fail("no such file system", name);
}

static void load(const char* path) {
    void* f = fopen(path, "rb");
    if (!f) fail("cannot open", path);
    fseek(f, 0, 2);
    s_size = (uint64_t)ftell(f) / 512 * 512;
    fseek(f, 0, 0);
    s_image = malloc(s_size + 1);
    if (fread(s_image, 1, s_size, f) != s_size) fail("cannot read", path);
    fclose(f);
}

static void read_file(vnode_t* v, const char* path, int print) {
    struct stat st;
    memset(&st, 0, sizeof(st));
    v->ops->stat(v, &st);
    sha256_ctx_t sha;
    sha256_init(&sha);
    uint32_t cap = 1 + rnd(200000), pos = 0, stop = print || v->size < 1000000 ? v->size : 1000000;
    uint8_t* buf = malloc(cap);
    char target[1100] = "";
    for (;;) {
        int got = v->ops->read(v, pos, buf, cap);
        if (got < 0) {
            if (print) printf("E %d %s\n", got, path);
            break;
        }
        if ((uint32_t)got > cap) fail("read too much", path);
        if (got == 0) {
            if (print && pos != stop) fail("short file", path);
            break;
        }
        if (S_ISLNK(st.st_mode) && pos + (uint32_t)got < sizeof(target)) memcpy(target + pos, buf, (size_t)got);
        sha256_update(&sha, buf, (size_t)got);
        pos += (uint32_t)got;
        if (!print && pos >= stop) break;
    }
    /* A few reads at other places, also past the end */
    for (int i = 0; i < 3; i++) (void)v->ops->read(v, rnd(v->size) + rnd(5000), buf, 1 + rnd(cap));
    (void)v->ops->read(v, 0xFFFFFFF0U, buf, cap);
    free(buf);
    if (!print) return;
    if (S_ISLNK(st.st_mode)) {
        printf("l %s -> %s\n", path, target);
        return;
    }
    uint8_t digest[32];
    sha256_final(&sha, digest);
    printf("f %o %u %u ", st.st_mode & 07777, v->size, st.st_mtime);
    for (int i = 0; i < 32; i++) printf("%02x", digest[i]);
    printf(" %s\n", path);
}

/* Print or just exercise a tree. budget bounds the work on damaged images with loops. */
static void walk(vnode_t* dir, const char* path, int depth, int print, int* budget) {
    struct dirent e;
    uint32_t index = 0;
    while (--*budget >= 0) {
        memset(&e, 0xEE, sizeof(e));
        int rc = dir->ops->readdir(dir, index, &e);
        if (rc <= 0) {
            if (print && rc < 0) printf("E %d %s\n", rc, path);
            return;
        }
        index += (uint32_t)rc;
        size_t n = 0;
        while (n < sizeof(e.d_name) && e.d_name[n]) n++;
        if (n == 0 || n > NAME_MAX) fail("bad name from readdir", path);
        if (strcmp(e.d_name, ".") == 0 || strcmp(e.d_name, "..") == 0) continue;
        vnode_t* v = 0;
        rc = dir->ops->lookup(dir, e.d_name, &v);
        if (rc != 0) {
            if (print) printf("E %d %s/%s\n", rc, path, e.d_name);
            continue;
        }
        char* sub = malloc(strlen(path) + n + 2);
        strcpy(sub, path);
        memcpy(sub + strlen(path), "/", 2);
        memcpy(sub + strlen(path) + 1, e.d_name, n + 1);
        /* With duplicate names in a damaged directory these can differ */
        if (print && (v->type == VNODE_DIR) != (e.d_type == 2)) fail("readdir and lookup differ in type", sub);
        if (v->type == VNODE_DIR) {
            struct stat st;
            memset(&st, 0, sizeof(st));
            v->ops->stat(v, &st);
            if (print) printf("d %o %u %s\n", st.st_mode & 07777, st.st_mtime, sub);
            if (depth < 40) walk(v, sub, depth + 1, print, budget);
        } else {
            read_file(v, sub, print);
        }
        free(sub);
        vnode_unref(v);
    }
}

static int mount_walk(filesystem_t* fs, block_device_t* dev, const char* options, int print) {
    void* state = 0;
    vnode_t* root = 0;
    fs->probe(dev);
    int rc = fs->mount(dev, options, 1, &state, &root);
    if (rc != 0) {
        if (print) printf("mount: %d\n", rc);
        return rc;
    }
    int budget = print ? 10000000 : 400;
    walk(root, "", 0, print, &budget);
    vnode_t* none;
    if (root->ops->lookup(root, "no such name", &none) == 0) fail("found a file that is not there", 0);
    rc = fs->unmount(state, root);
    if (rc != 0) fail("unmount", "busy");
    return 0;
}

static void fuzz(filesystem_t* fs, block_device_t* dev, int seed, int count) {
    uint8_t* good = malloc(s_size);
    memcpy(good, s_image, s_size);
    uint32_t size = (uint32_t)s_size, edge = size < 70000 ? size : 70000;
    int mounted = 0;
    for (int i = 0; i < count; i++) {
        g_rand = (uint32_t)(seed + i) * 2654435761u | 1;
        memcpy(s_image, good, s_size);
        for (uint32_t hits = 1 + rnd(12); hits > 0; hits--) {
            /* Metadata is near the start or the end, and mostly not zero */
            uint32_t at = 0;
            for (int t = 0; t < 200; t++) {
                at = rnd(3) == 0 ? rnd(size) : rnd(2) ? size - 1 - rnd(edge) : rnd(edge);
                if (s_image[at]) break;
            }
            for (uint32_t len = 1 + rnd(4); len > 0 && at < size; len--, at++)
                s_image[at] = rnd(3) == 0 ? 0xFF : rnd(3) == 0 ? 0 : (uint8_t)rnd(256);
        }
        alarm(20); /* a hang ends the program */
        if (mount_walk(fs, dev, "", 0) == 0) mounted++;
        check_idle("fuzz", 0);
        if (fs->can_write) {
            dev->read_only = 0;
            write_damaged(fs, dev);
            dev->read_only = 1;
            check_idle("fuzz with writes", 0);
        }
    }
    free(good);
    printf("fuzzed %d, mounted %d\n", count, mounted);
}

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    if (strcmp(argv[1], "overlay") == 0) {
        g_rand = (uint32_t)atoi(argv[2]) * 2654435761u | 1;
        overlay_test(atoi(argv[3]));
        check_idle("overlay", 0);
        return 0;
    }
    filesystem_t* fs = find_fs(argv[2]);
    load(argv[3]);
    block_device_t dev = { .name = "test", .sectors = s_size / 512, .read_only = 1 };
    g_rand = 12345;
    if (strcmp(argv[1], "dump") == 0) {
        int rc = mount_walk(fs, &dev, argc > 4 ? argv[4] : "", 1);
        check_idle("dump", 0);
        return rc != 0;
    }
    if (argc < 6) return 2;
    if (strcmp(argv[1], "fuzz") == 0) {
        fuzz(fs, &dev, atoi(argv[4]), atoi(argv[5]));
        return 0;
    }
    g_rand = (uint32_t)atoi(argv[4]) * 2654435761u | 1;
    dev.read_only = 0;
    write_test(fs, &dev, atoi(argv[5]), argc > 6);
    check_idle("write", 0);
    void* f = fopen(argv[3], "wb");
    fwrite(s_image, 1, s_size, f);
    fclose(f);
    return 0;
}
