#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static void cpuid_ex(uint32_t leaf, uint32_t subleaf, uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d) {
    __asm__ __volatile__("cpuid"
                         : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                         : "a"(leaf), "c"(subleaf));
}

static uint64_t xgetbv0(void) {
    uint32_t lo = 0, hi = 0;
    __asm__ __volatile__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static int cpu_supports_avx2_fma_f16c(void) {
    uint32_t max_leaf = 0, a = 0, b = 0, c = 0, d = 0;
    cpuid_ex(0, 0, &max_leaf, &b, &c, &d);
    if (max_leaf < 7) return 0;

    cpuid_ex(1, 0, &a, &b, &c, &d);
    int osxsave = (c & (1u << 27)) != 0;
    int avx     = (c & (1u << 28)) != 0;
    int fma     = (c & (1u << 12)) != 0;
    int f16c    = (c & (1u << 29)) != 0;
    if (!osxsave || !avx || !fma || !f16c) return 0;

    uint64_t xcr0 = xgetbv0();
    if ((xcr0 & 0x6ULL) != 0x6ULL) return 0; /* SSE + AVX state enabled by OS */

    cpuid_ex(7, 0, &a, &b, &c, &d);
    int avx2 = (b & (1u << 5)) != 0;
    return avx2;
}

int main(int argc, char** argv) {
    const char* prog = argv[0] ? argv[0] : "llama-cli";
    const char* slash = strrchr(prog, '/');
    const char* base = slash ? (slash + 1) : prog;

    int is_myos_worker = (strstr(base, "llama-myos") != NULL);
    int use_avx2 = cpu_supports_avx2_fma_f16c();

    const char* override = getenv("MYOS_LLAMA_VARIANT");
    if (override) {
        if (strcmp(override, "sse2") == 0) use_avx2 = 0;
        else if (strcmp(override, "avx2") == 0) use_avx2 = 1;
    }

    const char* target;
    if (is_myos_worker) {
        target = use_avx2 ? "/bin/llama-myos-avx2" : "/bin/llama-myos-sse2";
    } else {
        target = use_avx2 ? "/bin/llama-cli-avx2" : "/bin/llama-cli-sse2";
    }

    if (argc > 1 && strcmp(argv[1], "--which-variant") == 0) {
        printf("%s -> %s (avx2=%d)\n", base, target, use_avx2);
        return 0;
    }

    argv[0] = (char*)target;
    execv(target, argv);
    perror(target);
    return 127;
}
