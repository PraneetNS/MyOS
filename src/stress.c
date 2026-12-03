#include "stress.h"

#ifdef MYOS_STRESS

#include "io.h"
#include "idt.h"
#include "scheduler.h"
#include "process.h"
#include "serial.h"
#include "vga.h"
#include "vfs.h"
#include <string.h>

static uint64_t s_prng_state = 0x9e3779b97f4a7c15ULL;
static uint64_t s_initial_seed = 0;
static volatile int s_in_preempt = 0;

static uint64_t s_preempt_count = 0;
static uint64_t s_might_sleep_count = 0;
static uint64_t s_rand_slice_count = 0;
static uint64_t s_slept_cond_true = 0;
static uint64_t s_lockdep_checks = 0;
static uint64_t s_lockdep_inversions = 0;

#define LOCKDEP_MAX_CLASSES 32
static const char* s_lock_names[LOCKDEP_MAX_CLASSES];
static int s_num_classes = 0;
/* Directed adjacency bitmask: bit b in s_edges[a] means lock b was acquired while holding lock a */
static uint32_t s_edges[LOCKDEP_MAX_CLASSES];

static inline uint64_t read_rflags(void) {
    uint64_t rf;
    asm volatile ("pushfq; popq %0" : "=r"(rf));
    return rf;
}

static void stress_panic(const char* tag, const char* msg, const char* detail) {
    serial_printf("\n*** KERNEL PANIC [MYOS_STRESS/%s]: %s (%s) seed=%llu ***\n",
                  tag, msg, detail ? detail : "", (unsigned long long)s_initial_seed);
    terminal_writestring("\n*** KERNEL PANIC [MYOS_STRESS]: ");
    terminal_writestring(msg);
    terminal_writestring(" ***\n");
    /* Poor-man's backtrace: print kernel-text-looking words on the stack */
    uint64_t* sp;
    asm volatile ("movq %%rsp, %0" : "=r"(sp));
    int shown = 0;
    for (int i = 0; i < 256 && shown < 24; i++) {
        uint64_t w = sp[i];
        if (w >= 0xffffffff80100000ULL && w < 0xffffffff80800000ULL) {
            serial_printf("  [stress-bt] %lx\n", (unsigned long)w);
            shown++;
        }
    }
    asm volatile ("cli");
    for (;;) asm volatile ("hlt");
}

void stress_set_seed(uint64_t seed) {
    uint64_t f = irq_save();
    if (seed == 0) seed = 0x123456789abcdef1ULL;
    s_initial_seed = seed;
    s_prng_state = seed ^ 0x9e3779b97f4a7c15ULL;
    if (s_prng_state == 0) s_prng_state = 0xfeedfacecafebeefULL;
    irq_restore(f);
    serial_printf("[MYOS_STRESS] Active: seed=%llu (preempt injection, might_sleep, lockdep-lite, wait/wake check)\n",
                  (unsigned long long)s_initial_seed);
}

void stress_init(uint64_t seed) {
    stress_set_seed(seed);
}

void stress_load_seed_file(void) {
    vnode_t* vn = NULL;
    if (vfs_resolve_path("/etc/stress_seed", "/", &vn) != 0 || !vn) return;
    char buf[32];
    int n = (vn->ops && vn->ops->read) ? vn->ops->read(vn, 0, (uint8_t*)buf, sizeof(buf) - 1) : -1;
    vnode_unref(vn);
    if (n <= 0) return;
    buf[n] = '\0';
    uint64_t v = 0;
    int any = 0;
    for (int i = 0; i < n; i++) {
        if (buf[i] >= '0' && buf[i] <= '9') {
            v = v * 10ULL + (uint64_t)(buf[i] - '0');
            any = 1;
        } else if (any) {
            break;
        }
    }
    if (any) {
        stress_set_seed(v);
    }
}

uint64_t stress_get_seed(void) {
    return s_initial_seed;
}

uint64_t stress_next_u64(void) {
    uint64_t f = irq_save();
    uint64_t x = s_prng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    s_prng_state = x;
    uint64_t out = x * 2685821657736338717ULL;
    irq_restore(f);
    return out;
}

void stress_maybe_preempt(const char* site, uint32_t denom) {
    (void)site;
    if (denom == 0) denom = 16;
    if (!scheduler_is_started()) return;
    if (in_interrupt()) return;
    if ((read_rflags() & 0x200ULL) == 0) return;
    if (s_in_preempt) return;

    process_t* me = scheduler_current();
    if (!me || me->is_kernel_task || me->state != PROC_READY || me->exiting) return;

    /* Scale denominator gently if holding a mutex so spinner-convoy tests don't slow 50x,
       while still injecting lock-held preemptions */
    uint64_t eff_denom = (uint64_t)denom * 4ULL;
    if (me->kmutex_held_count > 0) eff_denom *= 4ULL;
    if ((stress_next_u64() % eff_denom) != 0) return;

    s_in_preempt = 1;
    s_preempt_count++;
    scheduler_yield();
    s_in_preempt = 0;
}

int stress_random_timeslice(void) {
    s_rand_slice_count++;
    return 2 + (int)(stress_next_u64() % 5ULL); /* 2..6 ticks (20..60ms) */
}

void stress_might_sleep(const char* site) {
    s_might_sleep_count++;
    if (!scheduler_is_started()) return;
    if (in_interrupt()) {
        stress_panic("might_sleep", "sleeping primitive called in interrupt/ISR context", site);
    }
    uint64_t rf = read_rflags();
    if ((rf & 0x200ULL) == 0) {
        stress_panic("might_sleep", "sleeping primitive called with interrupts disabled (IF=0)", site);
    }
}

static int lockdep_class_id_locked(const char* name) {
    if (!name) name = "unnamed";
    for (int i = 0; i < s_num_classes; i++) {
        if (s_lock_names[i] == name || strcmp(s_lock_names[i], name) == 0) {
            return i;
        }
    }
    if (s_num_classes >= LOCKDEP_MAX_CLASSES) return -1;
    int id = s_num_classes++;
    s_lock_names[id] = name;
    s_edges[id] = 0;
    return id;
}

static int lockdep_reachable_locked(int src, int dst) {
    if (src == dst) return 1;
    uint32_t visited = (1U << src);
    uint32_t frontier = s_edges[src];
    while (frontier) {
        if (frontier & (1U << dst)) return 1;
        uint32_t next = 0;
        for (int i = 0; i < s_num_classes; i++) {
            if (frontier & (1U << i)) {
                visited |= (1U << i);
                next |= (s_edges[i] & ~visited);
            }
        }
        frontier = next;
    }
    return 0;
}

void stress_lockdep_acquire(const char* lock_name) {
    process_t* me = scheduler_current();
    if (!me) return;

    uint64_t f = irq_save();
    int cls = lockdep_class_id_locked(lock_name);
    if (cls < 0) { irq_restore(f); return; }

    /* Skip if already held by this thread (re-entrant lock) */
    for (int i = 0; i < me->lockdep_depth; i++) {
        if (me->lockdep_classes[i] == cls) {
            irq_restore(f);
            return;
        }
    }

    s_lockdep_checks++;
    /* Check against every currently held lock: edge held -> cls must not create cycle */
    for (int i = 0; i < me->lockdep_depth; i++) {
        int held = me->lockdep_classes[i];
        if (held == cls) continue;
        if (lockdep_reachable_locked(cls, held)) {
            s_lockdep_inversions++;
            const char* held_name = s_lock_names[held];
            const char* new_name = s_lock_names[cls];
            irq_restore(f);
            serial_printf("[MYOS_STRESS/LOCKDEP] INVERSION: tid=%d acquired '%s' while holding '%s' (reverse order observed earlier!)\n",
                          me->tid ? me->tid : me->pid, new_name, held_name);
            stress_panic("lockdep", "kmutex lock-order inversion detected", new_name);
        }
        s_edges[held] |= (1U << cls);
    }

    if (me->lockdep_depth < 8) {
        me->lockdep_classes[me->lockdep_depth++] = (uint8_t)cls;
    }
    irq_restore(f);
}

void stress_lockdep_release(const char* lock_name) {
    process_t* me = scheduler_current();
    if (!me || me->lockdep_depth <= 0) return;

    uint64_t f = irq_save();
    int cls = lockdep_class_id_locked(lock_name);
    for (int i = me->lockdep_depth - 1; i >= 0; i--) {
        if (me->lockdep_classes[i] == cls) {
            for (int j = i; j < me->lockdep_depth - 1; j++) {
                me->lockdep_classes[j] = me->lockdep_classes[j + 1];
            }
            me->lockdep_depth--;
            break;
        }
    }
    irq_restore(f);
}

void stress_lockdep_clear_current(void) {
    process_t* me = scheduler_current();
    if (me) me->lockdep_depth = 0;
}

void stress_record_slept_cond_true(const char* site) {
    uint64_t f = irq_save();
    s_slept_cond_true++;
    uint64_t cnt = s_slept_cond_true;
    irq_restore(f);
    if (cnt <= 16) {
        serial_printf("[MYOS_STRESS/WAIT] slept with condition already true at '%s' (count=%llu)\n",
                      site ? site : "unknown", (unsigned long long)cnt);
    }
}

static void st_append_str(char* buf, size_t* pos, size_t cap, const char* s) {
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
    buf[*pos] = '\0';
}

static void st_append_u64(char* buf, size_t* pos, size_t cap, uint64_t v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else { while (v > 0 && n < 23) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; } }
    while (n > 0 && *pos + 1 < cap) buf[(*pos)++] = tmp[--n];
    buf[*pos] = '\0';
}

int stress_format_stats(char* buf, size_t cap) {
    if (!buf || cap < 2) return 0;
    size_t pos = 0;
    buf[0] = '\0';
    int edge_count = 0;
    uint64_t f = irq_save();
    for (int i = 0; i < s_num_classes; i++) {
        uint32_t m = s_edges[i];
        while (m) { edge_count += (int)(m & 1U); m >>= 1; }
    }
    irq_restore(f);

    st_append_str(buf, &pos, cap, "MYOS_STRESS=1\nseed: ");
    st_append_u64(buf, &pos, cap, s_initial_seed);
    st_append_str(buf, &pos, cap, "\npreempt_injections: ");
    st_append_u64(buf, &pos, cap, s_preempt_count);
    st_append_str(buf, &pos, cap, "\nrand_slices: ");
    st_append_u64(buf, &pos, cap, s_rand_slice_count);
    st_append_str(buf, &pos, cap, "\nmight_sleep_checks: ");
    st_append_u64(buf, &pos, cap, s_might_sleep_count);
    st_append_str(buf, &pos, cap, "\nlockdep_classes: ");
    st_append_u64(buf, &pos, cap, (uint64_t)s_num_classes);
    st_append_str(buf, &pos, cap, "\nlockdep_edges: ");
    st_append_u64(buf, &pos, cap, (uint64_t)edge_count);
    st_append_str(buf, &pos, cap, "\nlockdep_checks: ");
    st_append_u64(buf, &pos, cap, s_lockdep_checks);
    st_append_str(buf, &pos, cap, "\nlockdep_inversions: ");
    st_append_u64(buf, &pos, cap, s_lockdep_inversions);
    st_append_str(buf, &pos, cap, "\nslept_cond_true: ");
    st_append_u64(buf, &pos, cap, s_slept_cond_true);
    st_append_str(buf, &pos, cap, "\n");
    return (int)pos;
}

#endif /* MYOS_STRESS */
