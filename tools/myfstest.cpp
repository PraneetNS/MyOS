/*
 * Tests of the MyFS core on the build machine, against a model in memory.
 *
 *   myfstest crash SEED OPS STATES WORKLOAD   power cuts
 *   myfstest model SEED OPS MB                random operations, snapshots and clones
 *   myfstest rot SEED                         flipped bits
 *   myfstest space SEED                       full disk, quotas, large files, aging
 *
 * Power cuts: the disk below the core records each write and flush. A disk may finish the writes since the last
 * flush in any order, or only some of them, or parts of a block. For each such state the file system must mount
 * without repair, pass the check, and have exactly the contents of the last commit that is on the disk (or of the
 * one that was running). The model is copied at each commit, so "exactly" means every name, byte and attribute.
 * The state before that one must be whole too (mount -o rollback).
 *
 * MYFS_BUG=1,2,4,8,16 puts a bug into the core on purpose; then this program has to fail.
 */
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>
#include "../src/myfs/myfs_core.h"

typedef std::array<uint8_t, MF_BLOCK> Block;
static bool s_quiet;
static std::string s_last_log;
static std::mt19937_64 rng;
static uint64_t rnd(uint64_t n) { return n ? rng() % n : 0; }

extern "C" void* mf_malloc(size_t n) { return malloc(n); }
extern "C" void mf_free(void* p) { free(p); }
extern "C" void mf_log(const char* f, ...) {
    char b[400];
    va_list ap;
    va_start(ap, f);
    vsnprintf(b, sizeof(b), f, ap);
    va_end(ap);
    s_last_log += b;
    if (s_last_log.size() > 4000) s_last_log.erase(0, 2000);
    if (!s_quiet) fputs(b, stdout);
}

[[noreturn]] static void fail(const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    printf("MYFSTEST FAILED: ");
    vprintf(f, ap);
    printf("\n");
    va_end(ap);
    fflush(stdout);
    _Exit(1);
}
#define NEED(x) do { if (!(x)) fail("line %d: %s", __LINE__, #x); } while (0)

/* ---- the disk ---- */

struct Write { uint64_t block; const uint8_t* data; };
struct Epoch { std::vector<Write> writes; uint64_t durable; }; /* durable: last commit on the disk when it began */

struct Disk {
    std::vector<const uint8_t*> at;
    std::deque<Block> arena;
    std::map<uint64_t, uint8_t*> own;   /* without a record: written in place */
    bool record = false;
    std::vector<Epoch> log;
    uint64_t last_super = 0, writes = 0, flushes = 0;
    int64_t clock = 1000;

    explicit Disk(uint64_t blocks) {
        static const Block zero{};
        at.assign(blocks, zero.data());
    }
    Disk(const std::vector<const uint8_t*>& from) : at(from) {}
    static int read(void* c, uint64_t b, uint32_t n, void* buf) {
        Disk* d = (Disk*)c;
        if (b + n > d->at.size()) fail("read behind the end of the disk");
        for (uint32_t i = 0; i < n; i++) memcpy((uint8_t*)buf + i * (size_t)MF_BLOCK, d->at[b + i], MF_BLOCK);
        return 0;
    }
    static int write(void* c, uint64_t b, uint32_t n, const void* buf) {
        Disk* d = (Disk*)c;
        if (b + n > d->at.size()) fail("write behind the end of the disk");
        for (uint32_t i = 0; i < n; i++, b++) {
            const uint8_t* from = (const uint8_t*)buf + i * (size_t)MF_BLOCK;
            d->writes++;
            if (!d->record) {
                uint8_t*& p = d->own[b];
                if (!p) { d->arena.emplace_back(); p = d->arena.back().data(); }
                memcpy(p, from, MF_BLOCK);
                d->at[b] = p;
                continue;
            }
            d->arena.emplace_back();
            memcpy(d->arena.back().data(), from, MF_BLOCK);
            d->at[b] = d->arena.back().data();
            d->log.back().writes.push_back({ b, d->at[b] });
            if (b >= MF_FIRST_SUPER && b < MF_FIRST_DATA) d->last_super = ((const mf_super_t*)d->at[b])->gen;
        }
        return 0;
    }
    static int flush(void* c) {
        Disk* d = (Disk*)c;
        d->flushes++;
        if (d->record) d->log.push_back({ {}, d->last_super });
        return 0;
    }
    static mf_time_t now(void* c) { return { ((Disk*)c)->clock++, 5, 0 }; }
    mf_dev_t dev() { return { this, at.size(), read, write, flush, now, discard }; }
    /* The worst that a disk may do with blocks that nobody needs */
    static int discard(void* c, uint64_t b, uint32_t n) {
        static const Block junk = [] { Block x; x.fill(0xDB); return x; }();
        for (uint32_t i = 0; i < n; i++) write(c, b + i, 1, junk.data());
        return 0;
    }
    void start_record(uint64_t gen) {
        for (auto& p : at) { /* later writes must not change what is there now */
            arena.emplace_back();
            memcpy(arena.back().data(), p, MF_BLOCK);
            p = arena.back().data();
        }
        own.clear();
        record = true;
        last_super = gen;
        log.assign(1, Epoch{ {}, gen });
    }
};

static uint32_t s_bugs;
static mf_fs_t* mount(Disk& d, uint32_t flags = 0, int want = 0) {
    mf_dev_t dev = d.dev();
    mf_fs_t* fs = nullptr;
    int rc = mf_mount(&dev, flags, &fs);
    if (rc != want) fail("mount: %d instead of %d; %s", rc, want, s_last_log.c_str());
    if (fs) fs->test_flags = s_bugs;
    return fs;
}

static void mkfs(Disk& d) {
    mf_dev_t dev = d.dev();
    mf_mkfs_t how{};
    for (int i = 0; i < 16; i++) { how.uuid[i] = (uint8_t)rnd(256); how.hash_key[i] = (uint8_t)rnd(256); }
    int rc = mf_mkfs(&dev, &how);
    if (rc) fail("mkfs: %d", rc);
}

/* ---- the model ---- */

enum { D = 0040000, F = 0100000, L = 0120000 };
struct Node {
    uint32_t mode = 0, uid = 0, gid = 0, links = 0;
    uint64_t size = 0, parent = 0;
    std::map<uint64_t, std::shared_ptr<const Block>> data;
    std::string target;
    std::map<std::string, std::string> attr;
    std::map<std::string, uint64_t> names;
};
struct Tree { std::map<uint64_t, std::shared_ptr<const Node>> n; };
struct Vol { std::string name; Tree t; bool ro = false; };
typedef std::map<uint64_t, Vol> World;  /* copying it copies no contents */

static Node& edit(Tree& t, uint64_t ino) {
    auto& p = t.n.at(ino);
    auto q = std::make_shared<Node>(*p);
    p = q;
    return *q;
}
static World fresh_world() {
    World w;
    auto top = std::make_shared<Node>();
    top->mode = D | 0755;
    top->links = 2;
    top->parent = MF_ROOT_INO;
    w[1].name = "root";
    w[1].t.n[MF_ROOT_INO] = top;
    return w;
}

static void same_node(mf_fs_t* fs, mf_sub_t* s, const Tree& t, uint64_t ino, const std::string& path, std::vector<uint8_t>& buf) {
    const Node& m = *t.n.at(ino);
    mf_inode_t i;
    int rc = mf_getattr(fs, s, ino, &i);
    if (rc) fail("%s: getattr %d; %s", path.c_str(), rc, s_last_log.c_str());
    const uint64_t size = (m.mode & 0170000) == D ? m.names.size() : (m.mode & 0170000) == L ? m.target.size() : m.size;
    if (i.mode != m.mode || i.uid != m.uid || i.gid != m.gid || i.links != m.links || i.size != size)
        fail("%s: mode %o/%o uid %u/%u links %u/%u size %llu/%llu", path.c_str(), i.mode, m.mode, i.uid, m.uid, i.links, m.links,
             (unsigned long long)i.size, (unsigned long long)size);
    uint64_t pos = 0;
    char name[256];
    size_t attrs = 0;
    while ((rc = mf_listxattr(fs, s, ino, &pos, name)) == 1) {
        attrs++;
        char v[2000];
        int n = mf_getxattr(fs, s, ino, name, v, sizeof(v));
        auto a = m.attr.find(name);
        if (a == m.attr.end() || n < 0 || a->second != std::string(v, (size_t)n)) fail("%s: attribute %s differs", path.c_str(), name);
    }
    if (rc || attrs != m.attr.size()) fail("%s: %zu attributes and not %zu (%d)", path.c_str(), attrs, m.attr.size(), rc);
    if ((m.mode & 0170000) == L) {
        char b[2000];
        int n = mf_readlink(fs, s, ino, b, sizeof(b));
        if (n < 0 || m.target != std::string(b, (size_t)n)) fail("%s: wrong target", path.c_str());
    } else if ((m.mode & 0170000) == F) {
        /* All of a small file. Of a large one the parts with contents and what is next to them. */
        std::set<uint64_t> parts;
        const uint64_t chunk = 64;
        if (m.size <= 8 << 20) for (uint64_t b = 0; b * MF_BLOCK < m.size; b += chunk) parts.insert(b / chunk);
        for (auto& b : m.data) for (int k = -1; k <= 1; k++) parts.insert(b.first / chunk + (uint64_t)(k + (b.first < chunk && k < 0)));
        for (uint64_t part : parts) {
            const uint64_t off = part * chunk * MF_BLOCK;
            const uint64_t want = off >= m.size ? 0 : std::min<uint64_t>(chunk * MF_BLOCK, m.size - off);
            buf.assign(chunk * MF_BLOCK, 0xEE);
            int64_t n = mf_read(fs, s, ino, off, buf.data(), (uint32_t)buf.size());
            if (n != (int64_t)want) fail("%s: read at %llu gives %lld and not %llu; %s", path.c_str(), (unsigned long long)off, (long long)n,
                                         (unsigned long long)want, s_last_log.c_str());
            for (uint64_t b = 0; b * MF_BLOCK < want; b++) {
                static const Block zero{};
                auto d = m.data.find(part * chunk + b);
                const uint8_t* w = d == m.data.end() ? zero.data() : d->second->data();
                if (memcmp(buf.data() + b * MF_BLOCK, w, std::min<uint64_t>(MF_BLOCK, want - b * MF_BLOCK)))
                    fail("%s: contents differ in block %llu", path.c_str(), (unsigned long long)(part * chunk + b));
            }
        }
    } else {
        mf_dirent_t e;
        size_t n = 0;
        for (uint64_t p = 0; (rc = mf_readdir(fs, s, ino, p, &e)) == 1; p = e.next, n++) {
            auto a = m.names.find(e.name);
            if (a == m.names.end()) fail("%s/%s should not be there", path.c_str(), e.name);
            if (a->second != e.ino) fail("%s/%s is another file", path.c_str(), e.name);
            uint64_t ino2 = 0;
            if (mf_lookup(fs, s, ino, e.name, &ino2, nullptr) || ino2 != e.ino) fail("%s/%s: listed, not found", path.c_str(), e.name);
            same_node(fs, s, t, e.ino, path + "/" + e.name, buf);
        }
        if (rc || n != m.names.size()) fail("%s: %zu names and not %zu (%d); %s", path.c_str(), n, m.names.size(), rc, s_last_log.c_str());
    }
}

static void same_world(mf_fs_t* fs, const World& w, bool clean_up) {
    std::vector<uint8_t> buf;
    uint64_t id = 0;
    mf_subvol_item_t item;
    size_t n = 0;
    int rc;
    while ((rc = mf_sub_next(fs, id, &id, &item)) == 0) {
        n++;
        auto v = w.find(id);
        if (v == w.end()) fail("subvolume %llu should not be there", (unsigned long long)id);
        if (v->second.name != std::string(item.name, item.name_len)) fail("wrong name of a subvolume");
        mf_sub_t* s;
        rc = mf_sub_get(fs, id, &s);
        if (rc == 0 && clean_up) rc = mf_orphans(fs, s);
        if (rc) fail("subvolume %llu: %d", (unsigned long long)id, rc);
        same_node(fs, s, v->second.t, MF_ROOT_INO, item.name, buf);
    }
    if (rc != -ENOENT || n != w.size()) fail("%zu subvolumes and not %zu (%d)", n, w.size(), rc);
}

static void must_check(mf_fs_t* fs, bool data, const char* when) {
    s_last_log.clear();
    int bad = mf_check(fs, data);
    if (bad) fail("%d problems %s:\n%s", bad, when, s_last_log.c_str());
}

/* ---- random operations on both ---- */

struct Mix { const char* name; int create, write, trunc, unlink, rename, link, symlink, mkdir, rmdir, attr, mode, snap, clone, drop, commit; };
static const Mix s_mix[] = {
    /*            cr  wr  tr  un  re  li  sy  md  rd  at  mo  sn  cl  dr  co */
    { "create",   40, 10,  0, 10,  0,  0,  0,  5,  0,  0,  0,  0,  0,  0,  6 },
    { "write",     5, 60,  2,  2,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  6 },
    { "rename",   12, 10,  0,  4, 45,  2,  2,  6,  2,  0,  0,  0,  0,  0,  6 },
    { "unlink",   30, 20,  0, 35,  0,  4,  2,  0,  0,  0,  0,  0,  0,  0,  6 },
    { "truncate",  6, 30, 40,  4,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  6 },
    { "link",     12,  8,  2, 15,  6, 35, 10,  2,  0,  0,  0,  0,  0,  0,  6 },
    { "symlink",   6,  4,  0, 15, 10,  4, 35,  2,  0,  0,  0,  0,  0,  0,  6 },
    { "mkdir",     4,  2,  0,  2, 12,  0,  0, 40, 30,  0,  0,  0,  0,  0,  6 },
    { "snapshot", 12, 30,  6,  8,  6,  2,  2,  4,  2,  4,  2,  6,  4,  6,  4 },
    { "attr",      8,  4,  0,  6,  4,  2,  2,  2,  0, 45, 15,  0,  0,  0,  6 },
    { "mixed",    14, 24,  8, 10, 10,  5,  4,  6,  4,  6,  4,  1,  1,  1,  3 },
    { "long",     14, 24,  8, 22, 10,  4,  3,  5,  6,  6,  4,  1,  1,  2,  2 }, /* as many go as come */
};

struct Tester {
    mf_fs_t* fs = nullptr;
    World w = fresh_world();
    std::map<uint64_t, std::vector<World>> states; /* what may be on the disk after commit n */
    std::vector<uint64_t> touched;                 /* commits during the running operation */
    std::vector<std::pair<uint64_t, uint64_t>> open;    /* deleted, but not evicted yet */
    bool keep_states = false, small = false;
    uint64_t done = 0, refused = 0, no_space = 0, name_no = 0;

    static void committing(mf_fs_t* fs, uint64_t gen, int finished) {
        Tester* t = (Tester*)fs->user;
        if (finished || !t->keep_states) return;
        t->states[gen].push_back(t->w);
        t->touched.push_back(gen);
    }
    void attach(mf_fs_t* f) {
        fs = f;
        fs->user = this;
        fs->on_commit = committing;
    }
    std::string any_name() {
        static const char* const stem[] = { "a", "b", "file", "Data", "x", "node", "tmp" };
        std::string n = stem[rnd(7)] + std::to_string(rnd(small ? 6 : 40));
        if (rnd(40) == 0) n += std::string(200 + rnd(40), 'l');
        return n;
    }
    uint64_t any_dir(const Tree& t) {
        uint64_t at = MF_ROOT_INO;
        while (rnd(3)) {
            std::vector<uint64_t> sub;
            for (auto& e : t.n.at(at)->names) if ((t.n.at(e.second)->mode & 0170000) == D) sub.push_back(e.second);
            if (sub.empty()) break;
            at = sub[rnd(sub.size())];
        }
        return at;
    }
    /* An existing name in this folder most of the time */
    std::string some_name(const Node& d) {
        if (d.names.empty() || rnd(12) == 0) return any_name();
        auto it = d.names.begin();
        std::advance(it, (long)rnd(d.names.size()));
        return it->first;
    }
    uint64_t any_file(const Tree& t) {
        for (int i = 0; i < 6; i++) {
            const Node& d = *t.n.at(any_dir(t));
            if (d.names.empty()) continue;
            uint64_t ino = d.names.at(some_name_in(d));
            if ((t.n.at(ino)->mode & 0170000) == F) return ino;
        }
        return 0;
    }
    std::string some_name_in(const Node& d) {
        auto it = d.names.begin();
        std::advance(it, (long)rnd(d.names.size()));
        return it->first;
    }
    /* true: go on and change the model. No space is always a possible answer; then nothing may have changed. */
    bool agree(int rc, int want, const char* what) {
        done++;
        if (fs->broken) fail("%s left a half change: %d; %s", what, rc, s_last_log.c_str());
        if (rc == -ENOSPC || rc == -EDQUOT) { no_space++; return false; }
        if (rc != want) fail("%s: %d instead of %d; %s", what, rc, want, s_last_log.c_str());
        if (rc) refused++;
        return rc == 0;
    }
    void gone(uint64_t vol, uint64_t ino) {
        w[vol].t.n.erase(ino);
        open.push_back({ vol, ino });
    }
    void evict_some(bool all) {
        while (!open.empty() && (all || rnd(3) == 0)) {
            auto o = open.back();
            mf_sub_t* s;
            if (w.count(o.first)) {
                NEED(mf_sub_get(fs, o.first, &s) == 0);
                int rc = mf_evict(fs, s, o.second);
                if (rc == -ENOSPC) return; /* later */
                if (rc) fail("evict: %d; %s", rc, s_last_log.c_str());
            }
            open.pop_back();
        }
    }
    static bool below(const Tree& t, uint64_t dir, uint64_t ino) {
        for (;; dir = t.n.at(dir)->parent) {
            if (dir == ino) return true;
            if (dir == MF_ROOT_INO) return false;
        }
    }

    void write(Tree& t, mf_sub_t* s, uint64_t ino) {
        static std::vector<uint8_t> noise;
        if (noise.empty()) for (int i = 0; i < 1 << 20; i++) noise.push_back((uint8_t)rng());
        const Node& m = *t.n.at(ino);
        uint64_t off = 0, len;
        switch (rnd(8)) {
        case 0: off = 0; len = 1 + rnd(1900); break;                                        /* small */
        case 1: off = m.size; len = 1 + rnd(3000); break;                                   /* append */
        case 2: off = m.size; len = 1 + rnd(small ? 40000 : 300000); break;
        case 3: off = rnd(m.size + 1); len = 1 + rnd(9000); break;                          /* in the middle */
        case 4: off = rnd(m.size / MF_BLOCK + 1) * MF_BLOCK; len = MF_BLOCK * (1 + rnd(8)); break;
        case 5: off = m.size + rnd(100000); len = 1 + rnd(5000); break;                     /* leaves a hole */
        case 6: off = rnd(20) ? rnd(200000) : (1ULL << 32) + rnd(1 << 20); len = 1 + rnd(6000); break;
        default: off = rnd(60000); len = 1 + rnd(20000); break;
        }
        if (m.data.size() > (small ? 60U : 400U)) off = rnd(m.size < 100000 ? m.size + 1 : 100000), len = 1 + rnd(6000); /* not without end */
        if (len > 500000) len = 500000;
        const uint8_t* from = noise.data() + rnd(noise.size() - len);
        int64_t rc = mf_write(fs, s, ino, off, from, (uint32_t)len);
        if (rc > 0 && rc < (int64_t)len) no_space++;
        else if (!agree(rc < 0 ? (int)rc : 0, 0, "write")) return;
        wrote(t, ino, off, from, (uint64_t)rc);
    }
    static void wrote(Tree& t, uint64_t ino, uint64_t off, const uint8_t* from, uint64_t len) {
        Node& n = edit(t, ino);
        n.size = std::max(n.size, off + len);
        for (uint64_t p = off; p < off + len;) {
            const uint64_t b = p / MF_BLOCK, k = p % MF_BLOCK, c = std::min<uint64_t>(MF_BLOCK - k, off + len - p);
            auto& old = n.data[b];
            auto q = old ? std::make_shared<Block>(*old) : std::make_shared<Block>();
            memcpy(q->data() + k, from + (p - off), c);
            old = q;
            p += c;
        }
    }

    /* One more large file that leaves next to no space. The others may be gone by now. */
    void fill_disk() {
        mf_sub_t* s;
        uint64_t ino;
        static const uint8_t some[100000] = { 1, 2, 3 };
        const std::string name = "filler" + std::to_string(name_no++);
        NEED(mf_sub_get(fs, 1, &s) == 0);
        int made = mf_create(fs, s, MF_ROOT_INO, name.c_str(), F | 0600, 0, 0, nullptr, &ino);
        if (made == -ENOSPC) return;
        NEED(made == 0);
        auto n = std::make_shared<Node>();
        n->mode = F | 0600;
        n->links = 1;
        w[1].t.n[ino] = n;
        edit(w[1].t, MF_ROOT_INO).names[name] = ino;
        for (uint32_t len = sizeof(some); len > 1000;) {
            const uint64_t at = w[1].t.n.at(ino)->size;
            int64_t rc = mf_write(fs, s, ino, at, some, len);
            if (rc < 0 && rc != -ENOSPC) fail("filling the disk: %d", (int)rc);
            if (rc > 0) wrote(w[1].t, ino, at, some, (uint64_t)rc);
            else len /= 2;
        }
        NEED(mf_commit(fs) == 0);
    }

    void truncate(Tree& t, mf_sub_t* s, uint64_t ino) {
        const Node& m = *t.n.at(ino);
        uint64_t size = rnd(4) == 0 ? 0 : rnd(3) ? rnd(m.size + 1) : m.size + rnd(rnd(2) ? 3000 : 200000);
        if (!agree(mf_truncate(fs, s, ino, size), 0, "truncate")) return;
        Node& n = edit(t, ino);
        if (size < n.size) {
            n.data.erase(n.data.lower_bound((size + MF_BLOCK - 1) / MF_BLOCK), n.data.end());
            auto d = n.data.find(size / MF_BLOCK);
            if (size % MF_BLOCK && d != n.data.end()) {
                auto q = std::make_shared<Block>(*d->second);
                memset(q->data() + size % MF_BLOCK, 0, MF_BLOCK - size % MF_BLOCK);
                d->second = q;
            }
        }
        n.size = size;
    }

    void create(uint64_t vol, mf_sub_t* s, uint32_t kind) {
        Tree& t = w[vol].t;
        const uint64_t dir = any_dir(t);
        const std::string name = any_name(), target = kind == L ? "../" + std::string(1 + rnd(rnd(9) ? 40 : 1800), 't') : "";
        const uint32_t mode = kind | (uint32_t)rnd(01000), uid = (uint32_t)rnd(3), gid = (uint32_t)rnd(3);
        uint64_t ino = 0;
        int rc = mf_create(fs, s, dir, name.c_str(), mode, uid, gid, kind == L ? target.c_str() : nullptr, &ino);
        if (!agree(rc, t.n.at(dir)->names.count(name) ? -EEXIST : 0, "create")) return;
        NEED(!t.n.count(ino));
        auto n = std::make_shared<Node>();
        n->mode = mode;
        n->uid = uid;
        n->gid = gid;
        n->links = kind == D ? 2 : 1;
        n->target = target;
        n->parent = dir;
        t.n[ino] = n;
        Node& d = edit(t, dir);
        d.names[name] = ino;
        if (kind == D) d.links++;
    }

    void unlink(uint64_t vol, mf_sub_t* s, bool dirs) {
        Tree& t = w[vol].t;
        const uint64_t dir = any_dir(t);
        const std::string name = some_name(*t.n.at(dir));
        auto e = t.n.at(dir)->names.find(name);
        int want = -ENOENT;
        uint64_t ino = 0, out;
        if (e != t.n.at(dir)->names.end()) {
            ino = e->second;
            const bool is_dir = (t.n.at(ino)->mode & 0170000) == D;
            want = dirs ? !is_dir ? -ENOTDIR : t.n.at(ino)->names.empty() ? 0 : -ENOTEMPTY : is_dir ? -EISDIR : 0;
        }
        if (!agree(mf_unlink(fs, s, dir, name.c_str(), dirs, &out), want, "unlink")) return;
        edit(t, dir).names.erase(name);
        if (dirs) edit(t, dir).links--;
        remove_link(vol, ino, out);
    }
    void remove_link(uint64_t vol, uint64_t ino, uint64_t reported) {
        Tree& t = w[vol].t;
        const bool last = (t.n.at(ino)->mode & 0170000) == D || t.n.at(ino)->links == 1;
        if (reported != (last ? ino : 0)) fail("wrong report of the last link");
        if (last) gone(vol, ino);
        else edit(t, ino).links--;
    }

    void rename(uint64_t vol, mf_sub_t* s) {
        Tree& t = w[vol].t;
        const uint64_t d1 = any_dir(t), d2 = rnd(2) ? d1 : any_dir(t);
        const std::string n1 = some_name(*t.n.at(d1)), n2 = rnd(2) ? any_name() : some_name(*t.n.at(d2));
        auto e1 = t.n.at(d1)->names.find(n1), e2 = t.n.at(d2)->names.find(n2);
        const bool there = e2 != t.n.at(d2)->names.end();
        uint64_t ino = 0, old = there ? e2->second : 0, out;
        int want = -ENOENT;
        bool nothing = false, dir = false;
        if (e1 != t.n.at(d1)->names.end()) {
            ino = e1->second;
            dir = (t.n.at(ino)->mode & 0170000) == D;
            const bool old_dir = there && (t.n.at(old)->mode & 0170000) == D;
            if (there && old == ino) want = 0, nothing = true;
            else if (dir && below(t, d2, ino)) want = -EINVAL;
            else if (!there) want = 0;
            else if (old_dir) want = !dir ? -EISDIR : t.n.at(old)->names.empty() ? 0 : -ENOTEMPTY;
            else want = dir ? -ENOTDIR : 0;
        }
        int rc = mf_rename(fs, s, d1, n1.c_str(), d2, n2.c_str(), &out);
        if (!agree(rc, want, "rename") || nothing) return;
        edit(t, d1).names.erase(n1);
        edit(t, d2).names[n2] = ino;
        if (dir) {
            edit(t, d1).links--;
            edit(t, d2).links++;
            edit(t, ino).parent = d2;
        }
        if (there) {
            if (dir) edit(t, d2).links--;
            remove_link(vol, old, out);
        }
    }

    void link(Tree& t, mf_sub_t* s) {
        const uint64_t dir = any_dir(t), from = any_dir(t);
        if (t.n.at(from)->names.empty()) return;
        const uint64_t ino = t.n.at(from)->names.at(some_name_in(*t.n.at(from)));
        const std::string name = any_name();
        const bool is_dir = (t.n.at(ino)->mode & 0170000) == D;
        if (!agree(mf_link(fs, s, ino, dir, name.c_str()), is_dir ? -EPERM : t.n.at(dir)->names.count(name) ? -EEXIST : 0, "link")) return;
        edit(t, dir).names[name] = ino;
        edit(t, ino).links++;
    }

    void attr(Tree& t, mf_sub_t* s) {
        const uint64_t dir = any_dir(t);
        const uint64_t ino = t.n.at(dir)->names.empty() || rnd(4) == 0 ? dir : t.n.at(dir)->names.at(some_name_in(*t.n.at(dir)));
        const std::string name = "user.k" + std::to_string(rnd(8));
        if (rnd(3) == 0) {
            if (agree(mf_removexattr(fs, s, ino, name.c_str()), t.n.at(ino)->attr.count(name) ? 0 : -ENODATA, "removexattr")) edit(t, ino).attr.erase(name);
            return;
        }
        const std::string v(rnd(rnd(6) ? 60 : 1900), (char)('a' + rnd(26)));
        if (agree(mf_setxattr(fs, s, ino, name.c_str(), v.data(), (uint32_t)v.size()), 0, "setxattr")) edit(t, ino).attr[name] = v;
    }

    void set_mode(Tree& t, mf_sub_t* s) {
        const uint64_t dir = any_dir(t);
        const uint64_t ino = t.n.at(dir)->names.empty() ? dir : t.n.at(dir)->names.at(some_name_in(*t.n.at(dir)));
        mf_inode_t i{};
        i.mode = (uint32_t)rnd(010000);
        i.uid = (uint32_t)rnd(1000);
        i.gid = (uint32_t)rnd(1000);
        if (!agree(mf_setattr(fs, s, ino, &i, MF_SET_MODE | MF_SET_UID | MF_SET_GID), 0, "setattr")) return;
        Node& n = edit(t, ino);
        n.mode = (n.mode & 0170000) | i.mode;
        n.uid = i.uid;
        n.gid = i.gid;
    }

    void snapshot(uint64_t from, bool ro) {
        if (w.size() >= 8) return;
        const std::string name = "snap" + std::to_string(name_no++);
        uint64_t id;
        if (!agree(mf_snapshot(fs, from, name.c_str(), ro ? MF_SUB_READONLY : 0, &id), 0, "snapshot")) return;
        NEED(!w.count(id));
        Vol v = w[from];
        v.name = name;
        v.ro = ro;
        w[id] = v;
    }

    uint64_t any_vol() {
        auto it = w.begin();
        if (rnd(3) == 0) std::advance(it, (long)rnd(w.size()));
        return it->first;
    }

    unsigned steps = 0;
    uint64_t trim_at = 0;
    void step(const Mix& m) {
        touched.clear();
        /* A part at a time, as in the kernel: others change things in between */
        uint64_t blocks = 0;
        if (++steps % 60 == 0 || trim_at) if (mf_trim(fs, &trim_at, 1, &blocks) != 1) trim_at = 0;
        const uint64_t vol = any_vol();
        mf_sub_t* s;
        NEED(mf_sub_get(fs, vol, &s) == 0);
        Tree& t = w[vol].t;
        int total = 0;
        for (const int* p = &m.create; p <= &m.commit; p++) total += *p;
        int k = (int)rnd((uint64_t)total);
        auto is = [&](int weight) { return (k -= weight) < 0; };
        const bool ro = w[vol].ro;
        if (is(m.create + m.write + m.trunc + m.unlink + m.rename + m.link + m.symlink + m.mkdir + m.rmdir + m.attr + m.mode)) {
            k += m.create + m.write + m.trunc + m.unlink + m.rename + m.link + m.symlink + m.mkdir + m.rmdir + m.attr + m.mode;
            if (ro) { /* everything is refused there */
                uint64_t x;
                NEED(mf_create(fs, s, MF_ROOT_INO, "no", F | 0644, 0, 0, nullptr, &x) == -EROFS);
                NEED(mf_unlink(fs, s, MF_ROOT_INO, "no", 0, &x) == -EROFS);
                return;
            }
            if (is(m.create)) create(vol, s, F);
            else if (is(m.write)) { if (uint64_t f = any_file(t)) write(t, s, f); }
            else if (is(m.trunc)) { if (uint64_t f = any_file(t)) truncate(t, s, f); }
            else if (is(m.unlink)) unlink(vol, s, false);
            else if (is(m.rename)) rename(vol, s);
            else if (is(m.link)) link(t, s);
            else if (is(m.symlink)) create(vol, s, L);
            else if (is(m.mkdir)) create(vol, s, D);
            else if (is(m.rmdir)) unlink(vol, s, true);
            else if (is(m.attr)) attr(t, s);
            else set_mode(t, s);
        } else if (is(m.snap)) snapshot(vol, true);
        else if (is(m.clone)) snapshot(vol, false);
        else if (is(m.drop)) {
            if (vol != 1 && agree(mf_sub_delete(fs, vol), 0, "delete subvolume")) w.erase(vol);
            int rc = mf_sub_reap(fs, 1 + (uint32_t)rnd(20));
            if (rc < 0 && rc != -ENOSPC) fail("reap: %d; %s", rc, s_last_log.c_str());
        } else {
            int rc = mf_commit(fs);
            if (rc) fail("commit: %d; %s", rc, s_last_log.c_str());
        }
        /* A commit in the middle of the operation may have its first half or all of it (freeing takes several steps) */
        for (uint64_t g : touched) states[g].push_back(w);
        touched.clear();
        evict_some(false);
        if (rnd(10) == 0) mf_sub_reap(fs, 5);
    }
};

/* ---- power cuts ---- */

static uint64_t s_checked, s_rolled_back, s_torn;

static void look_at_state(const std::vector<const uint8_t*>& image, uint64_t durable, const Tester& t, const std::string& what) {
    Disk d(image);
    s_last_log.clear();
    mf_fs_t* fs = mount(d);
    const uint64_t gen = fs->old[0].gen;
    if (gen != durable && gen != durable + 1) fail("%s: commit %llu is on the disk, mounted %llu", what.c_str(), (unsigned long long)durable, (unsigned long long)gen);
    must_check(fs, true, what.c_str());
    auto& ok = t.states.at(gen);
    /* One or two trees are possible; if the first differs, try the second in a way that reports */
    size_t pick = 0;
    if (ok.size() > 1) {
        for (size_t i = 0; i < ok.size(); i++) { /* a cheap comparison: sizes and names in the model against the disk */
            fflush(stdout);
            bool same = true;
            for (auto& v : ok[i]) {
                mf_sub_t* s;
                if (mf_sub_get(fs, v.first, &s)) { same = false; break; }
                for (auto& n : v.second.t.n) {
                    mf_inode_t x;
                    const Node& m = *n.second;
                    if (mf_getattr(fs, s, n.first, &x) || ((m.mode & 0170000) == F && x.size != m.size) || x.links != m.links ||
                        ((m.mode & 0170000) == D && x.size != m.names.size())) { same = false; break; }
                }
                if (!same) break;
            }
            if (same) { pick = i; break; }
        }
    }
    same_world(fs, ok[pick], true);
    /* Life goes on: finish what was interrupted, change something, commit, and look again */
    mf_sub_t* s;
    uint64_t ino;
    while (mf_sub_reap(fs, 50) == 1) { }
    NEED(mf_sub_get(fs, 1, &s) == 0);
    int rc = mf_create(fs, s, MF_ROOT_INO, "after the crash", F | 0600, 0, 0, nullptr, &ino);
    if (rc == 0) rc = (int)std::min<int64_t>(0, mf_write(fs, s, ino, 0, image[0], MF_BLOCK));
    if (rc && rc != -ENOSPC) fail("%s: going on: %d; %s", what.c_str(), rc, s_last_log.c_str());
    NEED(mf_commit(fs) == 0);
    must_check(fs, true, "after going on");
    mf_unmount(fs);
    s_checked++;

    if (rnd(4) == 0 && t.states.count(gen - 1)) {
        Disk e(image);
        fs = mount(e, MF_MOUNT_RO | MF_MOUNT_ROLLBACK);
        if (fs->old[0].gen != gen - 1) fail("%s: rollback gives %llu", what.c_str(), (unsigned long long)fs->old[0].gen);
        must_check(fs, true, "after a rollback");
        mf_unmount(fs);
        s_rolled_back++;
    }
}

static uint64_t s_reordered;

/* WORKLOAD:full uses a disk of 4 MB, on which space runs out all the time */
static int crash(uint64_t seed, int ops, int states, std::string workload) {
    const bool full = workload.find(":full") != std::string::npos;
    if (full) workload.resize(workload.find(':'));
    const Mix* m = nullptr;
    for (auto& x : s_mix) if (workload == x.name) m = &x;
    if (!m) fail("no such workload");
    rng.seed(seed);
    s_quiet = true;
    Disk d(full ? 1024 : 4096); /* small, so that space is used again and again */
    mkfs(d);
    Tester t;
    t.small = true;
    t.attach(mount(d));
    if (full) t.fill_disk();
    const uint64_t start = t.fs->old[0].gen;
    t.keep_states = true;
    t.states[start].push_back(t.w);
    d.start_record(start);
    const auto base = d.at;
    for (int i = 0; i < ops; i++) {
        if (full && i % 60 == 59) t.fill_disk();
        t.step(*m);
    }
    NEED(mf_commit(t.fs) == 0);
    d.log.push_back({ {}, d.last_super });
    same_world(t.fs, t.w, false);
    mf_unmount(t.fs);

    size_t total = 0;
    for (auto& e : d.log) total += e.writes.size();
    auto now = base;
    size_t weight = 0;
    for (auto& e : d.log) weight += std::min<size_t>(e.writes.size(), 40);
    for (size_t k = 0; k < d.log.size(); k++) {
        const Epoch& e = d.log[k];
        const std::string at = workload + " seed " + std::to_string(seed) + " after flush " + std::to_string(k);
        /* Two simple states for each flush, and the others where there is something to mix */
        const int here = e.writes.empty() ? 1 : 2 + (int)((uint64_t)std::max(0, states) * std::min<size_t>(e.writes.size(), 40) / weight);
        for (int n = 0; n < here; n++) {
            auto image = now;
            std::deque<Block> torn;
            std::string how = at;
            if (e.writes.empty() || n == 0) {
                how += ", nothing";                              /* only what was flushed */
            } else if (n == 1) {
                const size_t cut = rnd(e.writes.size() + 1);
                for (size_t i = 0; i < cut; i++) image[e.writes[i].block] = e.writes[i].data;
                how += ", the first " + std::to_string(cut);
            } else {                                             /* any of them */
                const uint64_t keep = 1 + rnd(9);
                for (auto& w : e.writes) {
                    if (rnd(10) >= keep) continue;
                    if (rnd(12) == 0) { /* half written, in sectors */
                        torn.emplace_back();
                        memcpy(torn.back().data(), image[w.block], MF_BLOCK);
                        for (int s = 0; s < 8; s++) if (rnd(2)) memcpy(torn.back().data() + s * 512, w.data + s * 512, 512);
                        image[w.block] = torn.back().data();
                        s_torn++;
                    } else {
                        image[w.block] = w.data;
                    }
                }
                s_reordered++;
                how += ", a random part";
            }
            look_at_state(image, e.durable, t, how);
        }
        for (auto& w : e.writes) now[w.block] = w.data;
    }
    if (full && t.no_space < 20) fail("the disk was never full");
    printf("crash %-9s seed %llu: %llu operations (%llu refused, %llu without space), %zu commits, %zu writes, %llu states checked, "
           "%llu of them with random writes, %llu torn blocks, %llu rolled back\n", (workload + (full ? ":full" : "")).c_str(), (unsigned long long)seed, (unsigned long long)t.done,
           (unsigned long long)t.refused, (unsigned long long)t.no_space, t.states.size(), total, (unsigned long long)s_checked,
           (unsigned long long)s_reordered, (unsigned long long)s_torn, (unsigned long long)s_rolled_back);
    return 0;
}

/* ---- the model ---- */

static int model(uint64_t seed, uint64_t ops, uint64_t mb) {
    rng.seed(seed);
    s_quiet = true;
    Disk d(mb * 256);
    mkfs(d);
    Tester t;
    t.attach(mount(d));
    uint64_t compared = 0, remounts = 0;
    if (rnd(2)) t.fs->clean_max = 16; /* little memory for nodes */
    while (t.done - t.refused - t.no_space < ops) { /* only what changed something counts */
        t.step(s_mix[11]);
        if (rnd(4000) == 0) {
            same_world(t.fs, t.w, false);
            compared++;
        }
        if (rnd(8000) == 0) { /* unmount and mount: nothing may depend on what is only in memory */
            t.evict_some(true);
            NEED(mf_commit(t.fs) == 0);
            mf_unmount(t.fs);
            t.attach(mount(d));
            for (auto& v : t.w) {
                mf_sub_t* s;
                NEED(mf_sub_get(t.fs, v.first, &s) == 0 && mf_orphans(t.fs, s) == 0);
            }
            NEED(mf_commit(t.fs) == 0);
            t.open.clear();
            must_check(t.fs, true, "after a mount");
            same_world(t.fs, t.w, false);
            remounts++;
        }
    }
    NEED(mf_commit(t.fs) == 0);
    must_check(t.fs, true, "at the end");
    same_world(t.fs, t.w, false);
    size_t files = 0;
    for (auto& v : t.w) files += v.second.t.n.size();
    mf_unmount(t.fs);
    printf("model seed %llu: %llu changes (and %llu refused, %llu without space), %llu comparisons, %llu mounts, %zu inodes in %zu subvolumes at the end\n",
           (unsigned long long)seed, (unsigned long long)(t.done - t.refused - t.no_space), (unsigned long long)t.refused, (unsigned long long)t.no_space,
           (unsigned long long)compared, (unsigned long long)remounts, files, t.w.size());
    return 0;
}

/* ---- damaged blocks ---- */

static void read_all(mf_fs_t* fs, mf_sub_t* s, uint64_t ino, int depth) { /* errors are fine, crashes are not */
    mf_dirent_t e;
    static uint8_t buf[70000];
    for (uint64_t p = 0; depth < 40 && mf_readdir(fs, s, ino, p, &e) == 1; p = e.next) {
        if (e.type == MF_DT_DIR) read_all(fs, s, e.ino, depth + 1);
        else for (uint64_t off = 0; off < 1 << 20; off += sizeof(buf)) if (mf_read(fs, s, e.ino, off, buf, sizeof(buf)) <= 0) break;
    }
}

static int rot(uint64_t seed) {
    rng.seed(seed);
    s_quiet = true;
    Disk d(4096);
    mkfs(d);
    Tester t;
    t.small = true;
    t.attach(mount(d));
    for (int i = 0; i < 1500; i++) t.step(s_mix[11]);
    t.evict_some(true);
    NEED(mf_commit(t.fs) == 0);
    must_check(t.fs, true, "before the damage");
    mf_scrub_t whole = {};
    NEED(mf_scrub(t.fs, &whole, ~0U) == 0 && whole.bad == 0 && whole.blocks > 0);
    std::vector<uint64_t> used;
    for (uint64_t b = MF_FIRST_DATA; b < d.at.size() - MF_SLOTS; b++) {
        uint32_t n;
        NEED(mf_ref_count(t.fs, b, &n) == 0);
        if (n) used.push_back(b);
    }
    const uint64_t gen = t.fs->old[0].gen;
    mf_unmount(t.fs);
    uint64_t found = 0, unmountable = 0;
    for (uint64_t b : used) {
        Disk e(d.at);
        Block x;
        memcpy(x.data(), d.at[b], MF_BLOCK);
        for (uint64_t k = 1 + rnd(3); k > 0; k--) x[rnd(MF_BLOCK)] ^= (uint8_t)(1 << rnd(8));
        if (!memcmp(x.data(), d.at[b], MF_BLOCK)) x[7] ^= 1;
        e.at[b] = x.data();
        mf_dev_t dev = e.dev();
        mf_fs_t* fs = nullptr;
        if (mf_mount(&dev, MF_MOUNT_RO, &fs)) { unmountable++; found++; continue; }
        fs->test_flags = s_bugs;
        int bad = mf_check(fs, true);
        if (bad == 0) fail("damage in block %llu was not found", (unsigned long long)b);
        found++;
        /* The scrub of a mounted one has to find it too, in steps of any size, and the same number each time */
        mf_scrub_t a = {}, c = {};
        int rc;
        while ((rc = mf_scrub(fs, &a, 1 + (uint32_t)rnd(40))) == 1) {}
        NEED(rc == 0 && a.bad > 0);
        while ((rc = mf_scrub(fs, &c, ~0U)) == 1) {}
        NEED(rc == 0 && c.bad == a.bad);
        mf_sub_t* s;
        if (mf_sub_get(fs, 1, &s) == 0) read_all(fs, s, MF_ROOT_INO, 0);
        mf_unmount(fs);
        /* and with writing: any error, but no crash and no second damage to the committed state */
        if (rnd(4) == 0 && mf_mount(&dev, 0, &fs) == 0) {
            uint64_t ino, out;
            if (mf_sub_get(fs, 1, &s) == 0) {
                for (int i = 0; i < 20; i++) {
                    if (mf_create(fs, s, MF_ROOT_INO, ("n" + std::to_string(i)).c_str(), F | 0644, 0, 0, nullptr, &ino) == 0) mf_write(fs, s, ino, 0, x.data(), 3000);
                    mf_unlink(fs, s, MF_ROOT_INO, ("a" + std::to_string(i)).c_str(), 0, &out);
                }
            }
            mf_commit(fs);
            mf_unmount(fs);
        }
    }
    /* Superblocks: any seven of the eight may be gone, as long as the copy of the newest is there */
    for (uint32_t i = 0; i < 2 * MF_SLOTS; i++) {
        Disk e(d.at);
        static const Block zero{};
        for (uint32_t k = 0; k < MF_SLOTS; k++) {
            e.at[MF_FIRST_SUPER + k] = zero.data();
            e.at[d.at.size() - MF_SLOTS + k] = zero.data();
        }
        const uint64_t at = i < MF_SLOTS ? MF_FIRST_SUPER + i : d.at.size() - 2 * MF_SLOTS + i;
        e.at[at] = d.at[at];
        if (i % MF_SLOTS != gen % MF_SLOTS) continue;
        mf_fs_t* fs = mount(e, MF_MOUNT_RO);
        NEED(fs->old[0].gen == gen);
        must_check(fs, true, "with one superblock");
        mf_unmount(fs);
    }
    printf("rot seed %llu: %zu blocks damaged one at a time, %llu found (%llu at the mount)\n", (unsigned long long)seed, used.size(),
           (unsigned long long)found, (unsigned long long)unmountable);
    return 0;
}

/* ---- repair ---- */

/* Repair, then everything must be as before. A power cut during the repair must leave something that can be repaired. */
static void repaired(Disk& d, const World& w, const char* what) {
    mf_fs_t* fs = mount(d, MF_MOUNT_RO);
    if (mf_check(fs, false) <= 0) fail("%s: no problem was found", what);
    mf_unmount(fs);
    const std::vector<const uint8_t*> before = d.at;
    d.start_record(0);
    fs = mount(d, MF_MOUNT_RO);
    int rc = mf_repair(fs);
    if (rc <= 0) fail("%s: repair gives %d; %s", what, rc, s_last_log.c_str());
    mf_unmount(fs);
    fs = mount(d);
    must_check(fs, true, what);
    same_world(fs, w, false);
    mf_unmount(fs);
    std::vector<Write> all;
    for (auto& e : d.log) all.insert(all.end(), e.writes.begin(), e.writes.end());
    for (size_t cut = 0; cut < all.size(); cut += 1 + rnd(all.size() / 6 + 1)) {
        Disk e(before);
        for (size_t k = 0; k < cut; k++) e.at[all[k].block] = all[k].data;
        fs = mount(e, MF_MOUNT_RO);
        rc = mf_repair(fs);
        if (rc < 0) fail("%s, cut after %zu writes: repair gives %d; %s", what, cut, rc, s_last_log.c_str());
        mf_unmount(fs);
        fs = mount(e);
        must_check(fs, true, what);
        same_world(fs, w, false);
        mf_unmount(fs);
        s_checked++;
    }
    d.record = false;
}

static int repair(uint64_t seed) {
    rng.seed(seed);
    s_quiet = true;
    Disk d(4096);
    mkfs(d);
    Tester t;
    t.small = true;
    t.attach(mount(d));
    for (int i = 0; i < 1500; i++) t.step(s_mix[11]);
    t.evict_some(true);
    NEED(mf_commit(t.fs) == 0);
    std::vector<uint64_t> used, unused, table, nodes;
    for (uint64_t b = MF_FIRST_DATA; b < d.at.size() - MF_SLOTS; b++) {
        uint32_t n, magic;
        NEED(mf_ref_count(t.fs, b, &n) == 0);
        (n ? used : unused).push_back(b);
        memcpy(&magic, d.at[b], 4);
        if (n && (magic == MF_REFS_MAGIC || magic == MF_RIDX_MAGIC)) table.push_back(b);
        if (n && magic == MF_NODE_MAGIC) nodes.push_back(b);
    }
    mf_unmount(t.fs);
    NEED(table.size() >= 3 && !nodes.empty());

    for (uint64_t b : table) { /* the table cannot be read */
        Disk e(d.at);
        Block x;
        memcpy(x.data(), d.at[b], MF_BLOCK);
        x[rnd(MF_BLOCK)] ^= 4;
        e.at[b] = x.data();
        repaired(e, t.w, "damaged table");
    }
    { /* it can be read and is wrong */
        Disk e(d.at);
        mf_fs_t* fs = mount(e);
        for (int i = 0; i < 40; i++) {
            mf_buf_t* b;
            const uint64_t at = i % 2 ? used[rnd(used.size())] : unused[rnd(unused.size())];
            NEED(mf_refs_change(fs, 0, at / MF_COUNTS, &b) == 0);
            ((uint32_t*)(b->data + sizeof(mf_refs_t)))[at % MF_COUNTS] = i % 4 == 1 ? 0 : (uint32_t)rnd(5) + 7;
        }
        NEED(mf_commit(fs) == 0);
        mf_unmount(fs);
        repaired(e, t.w, "wrong counts");
    }
    for (auto& v : t.w) { /* numbers in inodes and in the subvolume */
        Disk e(d.at);
        mf_fs_t* fs = mount(e);
        mf_sub_t* s;
        NEED(mf_sub_get(fs, v.first, &s) == 0);
        const uint32_t flags = s->item.flags;
        s->item.flags = 0;
        int k = 0;
        for (auto& n : v.second.t.n) {
            mf_inode_t i;
            if (k++ % 3 || mf_getattr(fs, s, n.first, &i)) continue;
            i.links += 1 + (uint32_t)rnd(3);
            i.blocks += rnd(9);
            if ((i.mode & 0170000) == D) i.size += 5;
            NEED(mf_begin(fs, s, 0, 1) == 0 && mf_end(fs, mf_replace(fs, mf_sub_tree(s), mf_key(n.first, MF_T_INODE, 0), &i, sizeof(i))) == 0);
        }
        s->item.used += 77;
        s->item.fresh += 3;
        s->item.next_ino = MF_FIRST_INO;
        s->item.flags = flags;
        s->dirty = 1;
        NEED(mf_commit(fs) == 0);
        mf_unmount(fs);
        repaired(e, t.w, "wrong numbers");
    }
    for (int i = 0; i < 20; i++) { /* a part of a tree is gone: say so, and write nothing */
        Disk e(d.at);
        Block x{};
        e.at[nodes[rnd(nodes.size())]] = x.data();
        mf_dev_t dev = e.dev();
        mf_fs_t* fs = nullptr;
        if (mf_mount(&dev, MF_MOUNT_RO, &fs)) continue;
        const uint64_t writes = e.writes;
        int rc = mf_repair(fs);
        if (rc != -EIO || e.writes != writes) fail("lost node: repair gives %d", rc);
        mf_unmount(fs);
    }
    printf("repair seed %llu: %zu damaged tables, wrong counts, wrong numbers in %zu subvolumes, %llu power cuts during the repair\n",
           (unsigned long long)seed, table.size(), t.w.size(), (unsigned long long)s_checked);
    return 0;
}

/* ---- space ---- */

static int space(uint64_t seed) {
    rng.seed(seed);
    s_quiet = true;
    std::vector<uint8_t> buf(1 << 20);
    for (auto& b : buf) b = (uint8_t)rng();
    Disk d(8192);
    mkfs(d);
    mf_fs_t* fs = mount(d);
    mf_sub_t* s;
    NEED(mf_sub_get(fs, 1, &s) == 0);
    uint64_t start = 0;
    /* Fill the disk and empty it, again and again: each time as much must fit as the first time */
    uint64_t first = 0, last = 0;
    for (int turn = 0; turn < 12; turn++) {
        uint64_t total = 0, ino, out;
        int n = 0, rc = 0;
        for (;; n++) {
            rc = mf_create(fs, s, MF_ROOT_INO, ("f" + std::to_string(n)).c_str(), F | 0644, 0, 0, nullptr, &ino);
            if (rc) break;
            int64_t w = mf_write(fs, s, ino, 0, buf.data(), 1 + (uint32_t)rnd(200000));
            if (w < 0) { rc = (int)w; n++; break; }
            total += (uint64_t)w;
        }
        if (rc != -ENOSPC || fs->broken) fail("full disk: %d; %s", rc, s_last_log.c_str());
        if (turn == 0) first = total;
        last = total;
        NEED(mf_commit(fs) == 0);
        if (turn % 4 == 0) must_check(fs, true, "on a full disk");
        std::vector<int> order;
        for (int i = 0; i < n; i++) order.push_back(i);
        std::shuffle(order.begin(), order.end(), rng);
        for (int i : order) {
            rc = mf_unlink(fs, s, MF_ROOT_INO, ("f" + std::to_string(i)).c_str(), 0, &out);
            if (rc == 0) rc = mf_evict(fs, s, out);
            if (rc) fail("deleting on a full disk: %d; %s", rc, s_last_log.c_str());
        }
        NEED(mf_commit(fs) == 0 && s->item.used < 10);
        if (turn == 0) start = fs->old[0].free;
        else if (fs->old[0].free + 8 < start) fail("blocks are lost: %llu, then %llu", (unsigned long long)start, (unsigned long long)fs->old[0].free);
    }
    if (last < first * 95 / 100) fail("only %llu of %llu bytes fit after aging", (unsigned long long)last, (unsigned long long)first);

    /* Quotas: of all blocks, and of new blocks in a clone */
    uint64_t ino, id;
    NEED(mf_create(fs, s, MF_ROOT_INO, "big", F | 0644, 0, 0, nullptr, &ino) == 0);
    NEED(mf_write(fs, s, ino, 0, buf.data(), 1 << 20) == 1 << 20);
    NEED(mf_snapshot(fs, 1, "clone", 0, &id) == 0);
    NEED(mf_sub_set_quota(fs, id, 0, 100) == 0);
    mf_sub_t* c;
    NEED(mf_sub_get(fs, id, &c) == 0);
    int64_t w = 0;
    uint64_t wrote = 0;
    for (int i = 0; i < 1000 && w >= 0; i++) {
        w = mf_write(fs, c, ino, (uint64_t)i * 8192 % (1 << 20), buf.data() + i, 8192);
        if (w > 0) wrote += (uint64_t)w;
        if (w > 0 && i % 7 == 0) NEED(mf_commit(fs) == 0);
        if (i > 200) break; /* overwriting its own new blocks needs no more of them */
    }
    if (w != -EDQUOT || c->item.fresh > 105) fail("quota of a clone: %lld, %llu new blocks", (long long)w, (unsigned long long)c->item.fresh);
    NEED(mf_write(fs, s, ino, 0, buf.data(), 8192) == 8192); /* the original has none */
    NEED(mf_sub_set_quota(fs, id, c->item.used + 3, 0) == 0);
    w = mf_write(fs, c, ino, 2 << 20, buf.data(), 1 << 20);
    if (w != -EDQUOT) fail("quota: %lld", (long long)w);
    NEED(mf_commit(fs) == 0);
    must_check(fs, true, "with quotas");
    mf_unmount(fs);

    /* Around and far behind 4 GB */
    fs = mount(d);
    NEED(mf_sub_get(fs, 1, &s) == 0);
    uint8_t x[8];
    for (uint64_t at : { (1ULL << 32) - 3, (1ULL << 40) + 5, MF_MAX_SIZE - 6 }) {
        NEED(mf_write(fs, s, ino, at, "border", 6) == 6);
        NEED(mf_read(fs, s, ino, at, x, 6) == 6 && !memcmp(x, "border", 6));
    }
    NEED(mf_write(fs, s, ino, MF_MAX_SIZE, "x", 1) == -EFBIG && mf_write(fs, s, ino, MF_MAX_SIZE - 2, "xyz", 3) == 2);
    NEED(mf_read(fs, s, ino, 1ULL << 39, x, 8) == 8 && !memcmp(x, "\0\0\0\0\0\0\0\0", 8));
    mf_inode_t i;
    NEED(mf_getattr(fs, s, ino, &i) == 0 && i.size == MF_MAX_SIZE && i.blocks < 270);
    NEED(mf_commit(fs) == 0);
    must_check(fs, true, "with a sparse file of 16 TB");
    NEED(mf_truncate(fs, s, ino, 5) == 0 && mf_read(fs, s, ino, 0, x, 8) == 5);
    NEED(mf_commit(fs) == 0);
    must_check(fs, true, "after cutting it");
    mf_unmount(fs);
    printf("space seed %llu: %llu bytes fit at first, %llu after 12 times filling and deleting; quotas and 16 TB offsets are right (%llu KB written to the clone)\n",
           (unsigned long long)seed, (unsigned long long)first, (unsigned long long)last, (unsigned long long)wrote / 1024);
    return 0;
}

int main(int argc, char** argv) {
    if (const char* b = getenv("MYFS_BUG")) s_bugs = (uint32_t)atoi(b);
    const std::string what = argc > 1 ? argv[1] : "";
    auto num = [&](int i, uint64_t d) { return argc > i ? strtoull(argv[i], nullptr, 0) : d; };
    if (what == "crash") return crash(num(2, 1), (int)num(3, 400), (int)num(4, 300), argc > 5 ? argv[5] : "mixed");
    if (what == "model") return model(num(2, 1), num(3, 50000), num(4, 64));
    if (what == "rot") return rot(num(2, 1));
    if (what == "repair") return repair(num(2, 1));
    if (what == "space") return space(num(2, 1));
    fprintf(stderr, "usage: myfstest crash|model|rot|repair|space SEED ...\n");
    return 2;
}
