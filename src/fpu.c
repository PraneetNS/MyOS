#include "fpu.h"
#include "serial.h"
#include "vga.h"
#include <string.h>

static int has_fpu = 0;
static int has_fxsr = 0;
static int has_sse = 0;
static int has_sse2 = 0;
static int has_xsave = 0;
static int has_avx = 0;
static int has_avx2 = 0;

#define FXSAVE_SIZE 512
#define XSAVE_HEADER_SIZE 64
#define XFEATURE_LEGACY 0x3u
#define XFEATURE_AVX 0x4u

static uint32_t xfeatures;
static size_t state_size = FXSAVE_SIZE;
static uint32_t mxcsr_mask;
static uint8_t default_fpu_state[FPU_STATE_CAPACITY] __attribute__((aligned(FPU_STATE_ALIGNMENT)));

int fpu_has_fpu(void) { return has_fpu; }
int fpu_has_fxsr(void) { return has_fxsr; }
int fpu_has_sse(void) { return has_sse; }
int fpu_has_sse2(void) { return has_sse2; }
int fpu_has_avx(void) { return has_avx; }
int fpu_has_avx2(void) { return has_avx2; }
int fpu_has_xsave(void) { return has_xsave; }
size_t fpu_state_size(void) { return state_size; }
uint64_t fpu_xfeatures(void) { return xfeatures; }

static inline int has_cpuid_instruction(void) {
    return 1; /* Always present on x86-64 */
}

static inline void cpuid_count(uint32_t leaf, uint32_t subleaf, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    asm volatile (
        "cpuid"
        : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
        : "a"(leaf), "c"(subleaf)
    );
}

static inline void cpuid(uint32_t code, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    cpuid_count(code, 0, a, b, c, d);
}

static inline void xsetbv_val(uint32_t idx, uint64_t val) {
    uint32_t lo = (uint32_t)(val & 0xFFFFFFFFULL);
    uint32_t hi = (uint32_t)(val >> 32);
    asm volatile ("xsetbv" : : "c"(idx), "a"(lo), "d"(hi));
}

static inline uint8_t* process_fpu_state(process_t* p) {
    return (uint8_t*)(((uintptr_t)p->fpu_buffer + FPU_STATE_ALIGNMENT - 1)
                      & ~(uintptr_t)(FPU_STATE_ALIGNMENT - 1));
}

void fpu_init(void) {
    has_fpu = 0;
    has_fxsr = 0;
    has_sse = 0;
    has_sse2 = 0;
    has_xsave = 0;
    has_avx = 0;
    has_avx2 = 0;
    xfeatures = 0;
    state_size = FXSAVE_SIZE;

    if (has_cpuid_instruction()) {
        uint32_t max_leaf = 0, ebx = 0, ecx = 0, edx = 0, eax = 0;
        cpuid(0, &max_leaf, &ebx, &ecx, &edx);
        cpuid(1, &eax, &ebx, &ecx, &edx);
        has_fpu   = (edx & (1u << 0))  != 0;
        has_fxsr  = (edx & (1u << 24)) != 0;
        has_sse   = (edx & (1u << 25)) != 0;
        has_sse2  = (edx & (1u << 26)) != 0;
        has_xsave = max_leaf >= 0xD && (ecx & (1u << 26)) != 0;
        has_avx   = (ecx & (1u << 28)) != 0;
        if (max_leaf >= 7) {
            cpuid_count(7, 0, &eax, &ebx, &ecx, &edx);
            has_avx2 = (ebx & (1u << 5)) != 0;
        }
        if (has_xsave && has_avx) {
            cpuid_count(0xD, 0, &eax, &ebx, &ecx, &edx);
            xfeatures = XFEATURE_LEGACY | XFEATURE_AVX;
            if ((eax & xfeatures) != xfeatures) xfeatures = 0;
        }
    }

    /* Configure CR0 for x87 coprocessor */
    uint64_t cr0;
    asm volatile ("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~(1ULL << 2); /* Clear EM (coprocessor emulation) */
    cr0 |=  (1ULL << 1); /* Set MP (monitor coprocessor) */
    cr0 &= ~(1ULL << 3); /* Clear TS (task switched) */
    cr0 |=  (1ULL << 5); /* Set NE (native x87 exception handling on vector 16) */
    asm volatile ("mov %0, %%cr0" : : "r"(cr0));

    if (has_fpu) {
        asm volatile ("fninit");
    }

    /* Configure CR4 for FXSR, SSE, and XSAVE/AVX */
    if (has_fxsr) {
        uint64_t cr4;
        asm volatile ("mov %%cr4, %0" : "=r"(cr4));
        cr4 |= (1ULL << 9);  /* OSFXSR: enable FXSAVE / FXRSTOR */
        cr4 |= (1ULL << 10); /* OSXMMEXCPT: enable SIMD exceptions (#XM vector 19) */
        if (xfeatures) {
            cr4 |= (1ULL << 18); /* OSXSAVE: enable XGETBV / XSETBV / XSAVE / XRSTOR */
        }
        asm volatile ("mov %0, %%cr4" : : "r"(cr4));
        if (xfeatures) {
            uint32_t eax, ebx, ecx, edx;
            xsetbv_val(0, xfeatures);
            cpuid_count(0xD, 0, &eax, &ebx, &ecx, &edx);
            if (ebx >= FXSAVE_SIZE + XSAVE_HEADER_SIZE + 256 && ebx <= FPU_STATE_CAPACITY) {
                state_size = ebx;
            } else {
                xsetbv_val(0, XFEATURE_LEGACY);
                cr4 &= ~(1ULL << 18);
                asm volatile ("mov %0, %%cr4" : : "r"(cr4));
                xfeatures = 0;
            }
        }
    } else {
        xfeatures = 0;
    }
    has_xsave = has_avx = xfeatures != 0;
    has_avx2 &= has_avx;

    if (has_sse) {
        uint32_t mxcsr = 0x1F80; /* default MXCSR: mask all SIMD exceptions */
        asm volatile ("ldmxcsr %0" : : "m"(mxcsr));
    }

    memset(default_fpu_state, 0, sizeof(default_fpu_state));
    if (has_fxsr) {
        asm volatile ("fxsave64 (%0)" : : "r"(default_fpu_state) : "memory");
        memcpy(&mxcsr_mask, default_fpu_state + 28, sizeof(mxcsr_mask));
        if (!mxcsr_mask) mxcsr_mask = 0xffbfu;
        /* Clear x87 and XMM data captured at boot. A zero XSAVE header also
         * makes XRSTOR initialize all enabled components on exec. */
        memset(default_fpu_state + 32, 0, 384);
    } else if (has_fpu) {
        asm volatile ("fnsave (%0)" : : "r"(default_fpu_state) : "memory");
    }

    serial_printf("[fpu] Capabilities: FPU=%s, FXSR=%s, SSE=%s, SSE2=%s, XSAVE=%s, AVX=%s, AVX2=%s\n",
                  has_fpu ? "yes" : "no",
                  has_fxsr ? "yes" : "no",
                  has_sse ? "yes" : "no",
                  has_sse2 ? "yes" : "no",
                  has_xsave ? "yes" : "no",
                  has_avx ? "yes" : "no",
                  has_avx2 ? "yes" : "no");
    serial_printf("[fpu] XCR0=0x%x state_size=%lu alignment=%u\n",
                  xfeatures, (unsigned long)state_size, FPU_STATE_ALIGNMENT);
    kprintf("[ok] FPU/SSE initialized (FPU:%s FXSR:%s SSE:%s SSE2:%s AVX:%s AVX2:%s)\n",
            has_fpu ? "yes" : "no",
            has_fxsr ? "yes" : "no",
            has_sse ? "yes" : "no",
            has_sse2 ? "yes" : "no",
            has_avx ? "yes" : "no",
            has_avx2 ? "yes" : "no");
}

void fpu_init_proc(process_t* p) {
    if (!p) return;
    memcpy(process_fpu_state(p), default_fpu_state, state_size);
}

void fpu_copy(process_t* dst, process_t* src) {
    if (!dst || !src) return;
    memcpy(process_fpu_state(dst), process_fpu_state(src), state_size);
}

void fpu_save(process_t* p) {
    if (!p) return;
    uint8_t* area = process_fpu_state(p);
    if (has_xsave) {
        uint32_t save_features = xfeatures;
#ifdef MYOS_CANARY_XSAVE_SKIP_YMM
        save_features &= ~XFEATURE_AVX;
#endif
        asm volatile ("xsave64 (%0)" : : "r"(area), "a"(save_features), "d"(0u) : "memory");
    } else if (has_fxsr) {
        asm volatile ("fxsave64 (%0)" : : "r"(area) : "memory");
    } else if (has_fpu) {
        asm volatile ("fnsave (%0)" : : "r"(area) : "memory");
    }
}

void fpu_restore(process_t* p) {
    if (!p) return;
    uint8_t* area = process_fpu_state(p);
    if (has_xsave) {
        asm volatile ("xrstor64 (%0)" : : "r"(area), "a"(xfeatures), "d"(0u) : "memory");
    } else if (has_fxsr) {
        asm volatile ("fxrstor64 (%0)" : : "r"(area) : "memory");
    } else if (has_fpu) {
        asm volatile ("frstor (%0)" : : "r"(area) : "memory");
    }
}

void fpu_switch(process_t* prev, process_t* next) {
    if (prev == next) return;
    if (prev && !prev->is_kernel_task) {
        fpu_save(prev);
    }
    if (next && !next->is_kernel_task) {
        fpu_restore(next);
    }
}

void fpu_save_to(uint8_t* dst_512) {
    if (!dst_512) return;
    if (has_fxsr) {
        asm volatile ("fxsave (%0)" : : "r"(dst_512) : "memory");
    } else if (has_fpu) {
        asm volatile ("fnsave (%0)" : : "r"(dst_512) : "memory");
    }
}

void fpu_restore_from(const uint8_t* src_512) {
    if (!src_512) return;
    if (has_fxsr) {
        asm volatile ("fxrstor (%0)" : : "r"(src_512) : "memory");
    } else if (has_fpu) {
        asm volatile ("frstor (%0)" : : "r"(src_512) : "memory");
    }
}

void fpu_proc_set_state(process_t* p, const uint8_t* state_512) {
    if (!p || !state_512) return;
    memcpy(process_fpu_state(p), state_512, 512);
}

uint8_t* fpu_get_state_ptr(process_t* p) {
    if (!p) return 0;
    return process_fpu_state(p);
}

int fpu_set_signal_state(process_t* p, const uint8_t* state, size_t size) {
    uint32_t mxcsr;
    memcpy(&mxcsr, state + 24, sizeof(mxcsr));
    if (has_fxsr && (mxcsr & ~mxcsr_mask)) return -1;

    if (size > FXSAVE_SIZE) {
        uint64_t saved_features;
        memcpy(&saved_features, state + FXSAVE_SIZE, sizeof(saved_features));
        if (size != state_size || (saved_features & ~(uint64_t)xfeatures)) return -1;
        /* XRSTOR accepts only standard-format state and zero reserved bytes. */
        for (size_t i = FXSAVE_SIZE + sizeof(saved_features);
             i < FXSAVE_SIZE + XSAVE_HEADER_SIZE; ++i) {
            if (state[i]) return -1;
        }
    }

    uint8_t* area = process_fpu_state(p);
    memcpy(area, state, size);
    if (size == FXSAVE_SIZE && has_xsave) {
        uint64_t legacy = XFEATURE_LEGACY;
        memset(area + size, 0, state_size - size);
        memcpy(area + size, &legacy, sizeof(legacy));
    }
    fpu_restore(p);
    return 0;
}
