#include "trace.h"
#if CONFIG_TRACE

#include "agent.h"
#include "errno.h"
#include "idt.h"
#include "io.h"
#include "ioremap.h"
#include "kmutex.h"
#include "paging.h"
#include "pmm.h"
#include "process.h"
#include "scheduler.h"
#include "serial.h"
#include "syscall_table.h"
#include "timer.h"
#include "vfs.h"
#include <string.h>

/* ---- switching the trace points ------------------------------------------ */

typedef struct { uint64_t at, on, key; } site_t;
extern const site_t __trace_sites_start[], __trace_sites_end[];

static kmutex_t s_lock;     /* for everything that changes the settings below */
static int s_ready;

static int count_sites(int key, int* active) {
    int n = 0;
    *active = 0;
    for (const site_t* s = __trace_sites_start; s < __trace_sites_end; s++) {
        if ((int)s->key != key) continue;
        n++;
        *active += *(const uint8_t*)s->at == 0xE9;
    }
    return n;
}

static void patch(int key, int on) {
    static const uint8_t nop[5] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };
    uint64_t cr0;
    uint32_t a = 0, b, c, d;
    const uint64_t f = irq_save(); /* one processor, so nobody runs the code while it changes */
    asm volatile ("mov %%cr0, %0" : "=r"(cr0));
    asm volatile ("mov %0, %%cr0" : : "r"(cr0 & ~(1ULL << 16)));
    for (const site_t* s = __trace_sites_start; s < __trace_sites_end; s++) {
        if ((int)s->key != key) continue;
        uint8_t code[5] = { 0xE9 };
        const int32_t distance = (int32_t)((int64_t)s->on - (int64_t)(s->at + 5));
        memcpy(code + 1, &distance, 4);
        if (memcmp((const void*)s->at, on ? nop : code, 5) == 0) memcpy((void*)s->at, on ? code : nop, 5);
    }
    asm volatile ("mov %0, %%cr0" : : "r"(cr0));
    asm volatile ("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d)); /* forget instructions that were read ahead */
    irq_restore(f);
}

static void set_key(int key, int on) {
    static int trace_on, stats_on;
    if (key == KEY_TRACE) trace_on = on;
    else stats_on = on;
    patch(key, on);
    patch(KEY_SYSCALL, trace_on || stats_on);
}

/* Cycles of the time stamp counter in a millisecond, against ten ticks of the timer. Measured once. */
static uint64_t tsc_khz(void) {
    static uint64_t khz;
    if (khz) return khz;
    uint32_t t = timer_get_ticks();
    while (timer_get_ticks() == t) asm volatile ("pause");
    const uint64_t start = rdtsc_cycles();
    t = timer_get_ticks();
    while (timer_get_ticks() - t < 10) asm volatile ("pause");
    khz = (rdtsc_cycles() - start) / 100;
    return khz;
}

/* ---- the ring buffer of events ------------------------------------------- */

typedef struct { uint64_t tsc; int32_t tid; uint32_t type; uint64_t a, b; } event_t;

typedef struct {
    void* data;
    uint32_t frames;
    uint32_t cap;           /* records */
    volatile uint64_t head; /* records written since the start */
} ring_t;

uint32_t g_trace_mask;
static ring_t s_events, s_samples;
static struct { int tid; uint64_t name[2]; } s_named[256];

static int make_ring(ring_t* r, uint32_t kb, uint32_t record) {
    uint32_t frames = kb / 4;
    if (frames < 16) frames = 16;
    if (frames > 8192) frames = 8192;
    if (r->frames != frames) {
        if (r->data) pmm_free_contiguous_frames(V2P(r->data), r->frames);
        r->data = 0;
        r->frames = r->cap = 0;
        const uint64_t phys = pmm_alloc_contiguous_frames(frames);
        if (!phys) return -ENOMEM;
        r->data = P2V(phys);
        r->frames = frames;
    }
    r->cap = frames * 4096U / record;
    r->head = 0;
    return 0;
}

static void put(uint32_t type, int tid, uint64_t a, uint64_t b) {
    if (!s_events.data) return;
    /* An interrupt can come between any two lines, but takes a place of its own */
    event_t* e = (event_t*)s_events.data + __atomic_fetch_add(&s_events.head, 1, __ATOMIC_RELAXED) % s_events.cap;
    e->tsc = rdtsc_cycles();
    e->tid = tid;
    e->type = type;
    e->a = a;
    e->b = b;
}

/* The first 16 characters. What is behind the end of a shorter name is of an older one, and must not get out. */
static void copy_name(void* to, const process_t* p) {
    char* c = to;
    int i = 0;
    for (; i < 16 && p->name[i]; i++) c[i] = p->name[i];
    for (; i < 16; i++) c[i] = '\0';
}

/* A name is recorded when a thread shows up for the first time or has got a new one */
static void check_name(const process_t* p) {
    uint64_t name[2];
    const unsigned at = (unsigned)p->tid % 256;
    copy_name(name, p);
    if (s_named[at].tid == p->tid && s_named[at].name[0] == name[0] && s_named[at].name[1] == name[1]) return;
    s_named[at].tid = p->tid;
    s_named[at].name[0] = name[0];
    s_named[at].name[1] = name[1];
    put(EV_NAME, p->tid, name[0], name[1]);
}

void trace_add(enum trace_event type, uint64_t a, uint64_t b) {
    const process_t* p = scheduler_current();
    if (p && type == EV_SYSCALL) check_name(p);
    put(type, p ? p->tid : 0, a, b);
}

void trace_switch(process_t* next) {
    check_name(next);
    put(EV_SWITCH, next->tid, (uint64_t)(int64_t)next->tid, 0);
}

uint64_t trace_text(const char* s) {
    uint64_t v = 0;
    for (int i = 0; s && s[i] && i < 8; i++) v |= (uint64_t)(uint8_t)s[i] << (8 * i);
    return v;
}

/* ---- system call statistics ---------------------------------------------- */

#define BUCKETS 24      /* the first: below 256 cycles; each further one twice as long */
#define NUMBERS 1100
typedef struct { uint64_t count, total, longest; uint32_t bucket[BUCKETS]; } stat_t;
static ring_t s_stats;

void trace_syscall_done(uint32_t nr, uint64_t cycles) {
    if (nr >= NUMBERS || !s_stats.data) return;
    stat_t* s = (stat_t*)s_stats.data + nr;
    int b = 63 - __builtin_clzll(cycles | 1) - 7;
    b = b < 0 ? 0 : b >= BUCKETS ? BUCKETS - 1 : b;
    const uint64_t f = irq_save();
    s->count++;
    s->total += cycles;
    if (cycles > s->longest) s->longest = cycles;
    s->bucket[b]++;
    irq_restore(f);
}

/* ---- the profiler -------------------------------------------------------- */

#define STACK 28
typedef struct { uint64_t tsc; int32_t tid; uint8_t kernel, user; uint8_t pad[2]; char name[16]; uint64_t ip[STACK]; } sample_t;

#define LAPIC           0xFEE00000ULL
#define LAPIC_SVR       0x0F0
#define LAPIC_LINT0     0x350
#define LAPIC_LVTPC     0x340
#define LVT_NMI         0x400U
#define LVT_MASKED      0x10000U
#define AMD_PERF_CTL0   0xC0010200U
#define AMD_PERF_CTR0   0xC0010201U
#define COUNTER_BITS    0xFFFFFFFFFFFFULL
#define CYCLES_NOT_HALTED 0x76U

static volatile uint32_t* s_lapic;
static volatile int s_sampling;     /* 1: with the hardware counter, 2: with the timer */
static uint64_t s_period;
static uint64_t s_nmis;

/* Read a word without ever causing a page fault, by looking it up in the page tables */
static int peek(uint64_t va, uint64_t* out) {
    if ((va & 7) || (va > 0x00007FFFFFFFFFFFULL && va < 0xFFFF800000000000ULL)) return 0;
    uint64_t entry;
    asm volatile ("mov %%cr3, %0" : "=r"(entry));
    for (int shift = 39;; shift -= 9) {
        const uint64_t table = entry & 0x000FFFFFFFFFF000ULL;
        if (!pmm_is_ram(table) && table >= 0x100000) return 0;
        entry = ((const uint64_t*)P2V(table))[(va >> shift) & 511];
        if (!(entry & PAGE_PRESENT)) return 0;
        if (shift == 12 || (shift < 39 && (entry & PAGE_PSE))) {
            const uint64_t mask = (1ULL << shift) - 1;
            const uint64_t phys = (entry & 0x000FFFFFFFFFF000ULL & ~mask) | (va & mask);
            if (!pmm_is_ram(phys) && phys >= 0x100000) return 0; /* reading a device could change it */
            *out = *(const uint64_t*)P2V(phys);
            return 1;
        }
    }
}

static int is_kernel(uint64_t p) { return p >= 0xFFFF800000000000ULL; }

/* Follow the frame pointers. Interrupt and system call entry leave a struct registers in the chain. */
static void sample(const struct registers* regs) {
    if (!s_samples.data) return;
    sample_t* s = (sample_t*)s_samples.data + __atomic_fetch_add(&s_samples.head, 1, __ATOMIC_RELAXED) % s_samples.cap;
    const process_t* p = scheduler_current();
    uint64_t ip = regs->rip, fp = regs->rbp;
    int n = 0;
    s->tsc = rdtsc_cycles();
    s->tid = p ? p->tid : 0;
    if (p) copy_name(s->name, p);
    else memset(s->name, 0, sizeof(s->name));
    for (int steps = 0; is_kernel(ip) && n < STACK - 8 && steps < 64; steps++) {
        uint64_t next, back;
        s->ip[n++] = ip;
        if (!is_kernel(fp) || !peek(fp, &next) || !peek(fp + 8, &back)) break;
        if (is_kernel(next) && is_kernel(back)) {
            if (next <= fp) break; /* stacks grow down, so callers are higher up */
            ip = back;
            fp = next;
            continue;
        }
        /* The entry code sets the frame pointer to the saved registers */
        uint64_t cs, rip, rbp;
        if (!peek(fp + __builtin_offsetof(struct registers, cs), &cs) || (cs != 0x08 && cs != 0x2B) ||
            !peek(fp + __builtin_offsetof(struct registers, rip), &rip) || !peek(fp + __builtin_offsetof(struct registers, rbp), &rbp)) break;
        ip = rip;
        fp = rbp;
    }
    s->kernel = (uint8_t)n;
    if (is_kernel(ip) && p && !p->is_kernel_task) {
        /* Without frame pointers (see PROFILE in the Makefile) the way back ends early. What the program did when it
         * came into the kernel is at the top of the kernel stack. */
        const uint64_t at = p->kernel_stack_top - sizeof(struct registers);
        uint64_t cs, rip, rbp;
        if (peek(at + __builtin_offsetof(struct registers, cs), &cs) && (cs & 3) == 3 &&
            peek(at + __builtin_offsetof(struct registers, rip), &rip) && peek(at + __builtin_offsetof(struct registers, rbp), &rbp)) {
            ip = rip;
            fp = rbp;
        }
    }
    if (!is_kernel(ip)) {
        for (int steps = 0; n < STACK && steps < STACK; steps++) {
            uint64_t next, back;
            s->ip[n++] = ip;
            if (is_kernel(fp) || !peek(fp, &next) || !peek(fp + 8, &back) || next <= fp || is_kernel(next) || back < 0x1000 || is_kernel(back)) break;
            ip = back;
            fp = next;
        }
    }
    s->user = (uint8_t)(n - s->kernel);
}

/* Runs on a stack of its own and can interrupt anything, also code that has switched interrupts off */
void trace_nmi(struct registers* regs) {
    s_nmis++;
    if (s_sampling != 1) return;
    if (rdmsr64(AMD_PERF_CTR0) & (1ULL << 47)) return; /* still counting up: not ours */
    sample(regs);
    wrmsr64(AMD_PERF_CTR0, (0 - s_period) & COUNTER_BITS);
    s_lapic[LAPIC_LVTPC / 4] = LVT_NMI;
}

void trace_timer(struct registers* regs) {
    if (s_sampling == 2) sample(regs);
}

/* The counter of AMD processors since family 15h. Others use the timer: they could not be tested. */
static int has_counter(void) {
    uint32_t a = 0x80000001U, b, c, d;
    asm volatile ("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    return (c & (1U << 23)) != 0;
}

static int start_counter(void) {
    if (!has_counter()) return 0;
    if (!s_lapic) s_lapic = ioremap(LAPIC, 4096, IOMAP_NOCACHE);
    if (!s_lapic) return 0;
    if (!(s_lapic[LAPIC_SVR / 4] & 0x100)) {
        s_lapic[LAPIC_LINT0 / 4] = 0x700; /* the old interrupt controller stays in charge */
        s_lapic[LAPIC_SVR / 4] = 0x1FF;
    }
    s_nmis = 0;
    s_sampling = 1;
    s_lapic[LAPIC_LVTPC / 4] = LVT_NMI;
    wrmsr64(AMD_PERF_CTL0, 0);
    wrmsr64(AMD_PERF_CTR0, (0 - s_period) & COUNTER_BITS);
    wrmsr64(AMD_PERF_CTL0, CYCLES_NOT_HALTED | (3ULL << 16) | (1ULL << 20) | (1ULL << 22)); /* user, kernel, interrupt, on */
    /* A virtual machine may offer the counter and never deliver its interrupt */
    const uint64_t t = rdtsc_cycles();
    while (s_nmis == 0 && rdtsc_cycles() - t < 20 * s_period + tsc_khz() * 20) asm volatile ("pause");
    return s_nmis != 0;
}

static void stop_sampling(void) {
    if (s_sampling == 1) {
        wrmsr64(AMD_PERF_CTL0, 0);
        s_lapic[LAPIC_LVTPC / 4] = LVT_NMI | LVT_MASKED;
    }
    s_sampling = 0;
    timer_set_speed(1);
}

static int start_sampling(uint32_t hz, uint32_t kb) {
    if (hz < 10 || hz > 20000) return -EINVAL;
    stop_sampling();
    const int rc = make_ring(&s_samples, kb, sizeof(sample_t));
    if (rc != 0) return rc;
    s_period = tsc_khz() * 1000 / hz;
    if (!start_counter()) {
        stop_sampling();
        s_sampling = 2;
        timer_set_speed(hz <= 100 ? 1 : hz >= 1000 ? 10 : hz / 100);
    }
    s_samples.head = 0;
    return 0;
}

/* ---- /proc/trace, /proc/profile, /proc/syscalls -------------------------- */

/* All lines of a file are equally long, so that a position says which record it is */
#define EVENT_LINE  70
#define SAMPLE_LINE (47 + STACK * 17)
#define STAT_LINE   (68 + BUCKETS * 9)
enum { F_TRACE, F_PROFILE, F_SYSCALLS, F_COUNT };
static const char* const s_file_name[F_COUNT] = { "trace", "profile", "syscalls" };
static const uint32_t s_line[F_COUNT] = { EVENT_LINE, SAMPLE_LINE, STAT_LINE };

static const char* const s_event_name[EV_COUNT] = {
    "name", "syscall", "sysret", "switch", "idle", "wake", "fault", "fault_end", "irq", "irq_end", "lock_wait", "lock_got",
    "block", "block_end", "net_tx", "net_done", "net_rx",
};

static uint64_t records(const ring_t* r) { return r->head < r->cap ? r->head : r->cap; }

/* Line number `n`, padded; 0 at the end. The first line describes the file. */
static int line(int file, uint64_t n, char* out) {
    const uint32_t width = s_line[file];
    int used, active, sites;
    if (file == F_TRACE) {
        if (n == 0) {
            sites = count_sites(KEY_TRACE, &active);
            used = ksnprintf(out, width, "TRACE khz=%lu lost=%lu sites=%d on=%d", tsc_khz(), s_events.head - records(&s_events), sites, active);
        } else {
            if (n > records(&s_events)) return 0;
            const event_t* e = (const event_t*)s_events.data + (s_events.head - records(&s_events) + n - 1) % s_events.cap;
            used = ksnprintf(out, width, "%016lx %6d %-10s %016lx %016lx", e->tsc, e->tid, e->type < EV_COUNT ? s_event_name[e->type] : "?", e->a, e->b);
        }
    } else if (file == F_PROFILE) {
        if (n == 0) {
            used = ksnprintf(out, width, "PROFILE khz=%lu lost=%lu by=%s period=%lu", tsc_khz(), s_samples.head - records(&s_samples),
                             s_nmis ? "counter" : "timer", s_period);
        } else {
            if (n > records(&s_samples)) return 0;
            const sample_t* s = (const sample_t*)s_samples.data + (s_samples.head - records(&s_samples) + n - 1) % s_samples.cap;
            char name[17];
            memcpy(name, s->name, 16);
            name[16] = '\0';
            for (int i = 0; name[i]; i++) if (name[i] <= ' ') name[i] = '_';
            used = ksnprintf(out, width, "%016lx %6d %2d %2d %-16s", s->tsc, s->tid, s->kernel, s->user, name[0] ? name : "?");
            for (int i = 0; i < s->kernel + s->user; i++) used += ksnprintf(out + used, width - (uint32_t)used, " %016lx", s->ip[i]);
        }
    } else {
        if (n == 0) {
            sites = count_sites(KEY_STATS, &active);
            used = ksnprintf(out, width, "SYSCALLS khz=%lu sites=%d on=%d  number name count cycles longest, then calls below 256 cycles, 512, 1024 ...",
                             tsc_khz(), sites, active);
        } else {
            /* Only those that were called; there are few enough to count again for each line */
            uint32_t nr = 0;
            if (!s_stats.data) return 0;
            for (uint64_t k = 0; nr < NUMBERS; nr++)
                if (((const stat_t*)s_stats.data)[nr].count && ++k == n) break;
            if (nr == NUMBERS) return 0;
            const stat_t* s = (const stat_t*)s_stats.data + nr;
            const syscall_policy_entry_t* p = syscall_policy_lookup(nr);
            char name[17];
            strncpy(name, p ? p->name : "?", 16);
            name[16] = '\0';
            used = ksnprintf(out, width, "%4u %-16s %10lu %16lu %14lu", nr, name, s->count, s->total, s->longest);
            for (int i = 0; i < BUCKETS; i++) used += ksnprintf(out + used, width - (uint32_t)used, " %8u", s->bucket[i]);
        }
    }
    if (used > (int)width - 1) used = (int)width - 1;
    memset(out + used, ' ', width - 1 - (uint32_t)used);
    out[width - 1] = '\n';
    return 1;
}

/* Agents must not see what others do */
static int allowed(void) {
    const process_t* me = scheduler_current();
#ifndef MYOS_MUTATE_TRACE_AGENT
    if (me && me->agent_id > 0) {
        agent_audit_log(me->agent_id, AUDIT_EVENT_DENIED, "kernel trace");
        return 0;
    }
#endif
    return me != 0;
}

static int file_read(vnode_t* vn, uint64_t offset, uint8_t* buf, uint32_t count) {
    const int file = (int)(uintptr_t)vn->fs_data;
    const uint32_t width = s_line[file];
    char text[SAMPLE_LINE + 1];
    uint32_t done = 0;
    if (!allowed()) return -EPERM;
    while (done < count) {
        const uint32_t skip = (uint32_t)((offset + done) % width);
        kmutex_lock(&s_lock);
        const int more = line(file, (offset + done) / width, text);
        kmutex_unlock(&s_lock);
        if (!more) break;
        const uint32_t n = width - skip < count - done ? width - skip : count - done;
        memcpy(buf + done, text + skip, n);
        done += n;
    }
    return (int)done;
}

/* The next number of a command, or `otherwise` */
static uint32_t number(const char** at, uint32_t otherwise) {
    uint32_t v = 0;
    while (**at == ' ') (*at)++;
    if (**at < '0' || **at > '9') return otherwise;
    while (**at >= '0' && **at <= '9' && v < 100000000U) v = v * 10 + (uint32_t)(*(*at)++ - '0');
    return v;
}

/*
 * trace:    start [MASK [KB]]     profile:  start [HZ [KB]]     syscalls: start
 * and for each: stop. A new start forgets what was recorded before.
 */
static int file_write(vnode_t* vn, uint64_t offset, const uint8_t* buf, uint32_t count) {
    const int file = (int)(uintptr_t)vn->fs_data;
    char text[64];
    int rc = 0;
    (void)offset;
    if (!allowed()) return -EPERM;
    if (count == 0 || count >= sizeof(text)) return -EINVAL;
    memcpy(text, buf, count);
    text[count] = '\0';
    const int start = strncmp(text, "start", 5) == 0;
    if (!start && strncmp(text, "stop", 4) != 0) return -EINVAL;
    const char* at = text + 5;
    const uint32_t first = start ? number(&at, 0) : 0, kb = start ? number(&at, 0) : 0;
    kmutex_lock(&s_lock);
    kmutex_begin_long_op(&s_lock); /* measuring the clock takes 0.1 s */
    if (file == F_TRACE) {
        g_trace_mask = 0;
        set_key(KEY_TRACE, 0);
        /* The names once more, because the first ones may have been overwritten */
        for (int i = 0; !start && i < 256; i++)
            if (s_named[i].name[0]) put(EV_NAME, s_named[i].tid, s_named[i].name[0], s_named[i].name[1]);
        memset(s_named, 0, sizeof(s_named));
        if (start) {
            tsc_khz();
            rc = make_ring(&s_events, kb ? kb : 2048, sizeof(event_t));
            if (rc == 0) {
                g_trace_mask = first ? first & TR_ALL : TR_ALL;
                set_key(KEY_TRACE, 1);
            }
        }
    } else if (file == F_PROFILE) {
        if (start) rc = start_sampling(first ? first : 1000, kb ? kb : 4096);
        else stop_sampling();
    } else {
        set_key(KEY_STATS, 0);
        if (start) {
            rc = make_ring(&s_stats, NUMBERS * sizeof(stat_t) / 1024 + 4, sizeof(stat_t));
            if (rc == 0) {
                memset(s_stats.data, 0, s_stats.frames * 4096U);
                set_key(KEY_STATS, 1);
            }
        }
    }
    kmutex_end_long_op(&s_lock);
    kmutex_unlock(&s_lock);
    return rc != 0 ? rc : (int)count;
}

static int file_stat(vnode_t* vn, struct stat* st) {
    memset(st, 0, sizeof(*st));
    st->st_ino = 9000 + (uint64_t)(uintptr_t)vn->fs_data;
    st->st_mode = S_IFREG | 0600;
    st->st_nlink = 1;
    st->st_blksize = 4096;
    return 0;
}

static int file_truncate(vnode_t* vn, uint64_t length) { /* for "echo stop > /proc/trace" */
    (void)vn;
    (void)length;
    return 0;
}

static const struct fs_ops s_ops = { .read = file_read, .write = file_write, .stat = file_stat, .truncate = file_truncate };
static vnode_t s_vnodes[F_COUNT];

const char* trace_proc_name(int index) { return index >= 0 && index < F_COUNT ? s_file_name[index] : 0; }

int trace_proc_lookup(const char* name, vnode_t** out) {
    for (int i = 0; i < F_COUNT; i++) {
        if (strcmp(name, s_file_name[i]) != 0) continue;
        if (!allowed()) return -ENOENT;
        if (!s_ready) {
            kmutex_init(&s_lock, "trace");
            s_ready = 1;
        }
        s_vnodes[i].type = VNODE_FILE;
        s_vnodes[i].ops = &s_ops;
        s_vnodes[i].fs_data = (void*)(uintptr_t)i;
        s_vnodes[i].refcount = 1000;
        *out = &s_vnodes[i];
        return 0;
    }
    return -ENOENT;
}

#endif
