#define _GNU_SOURCE
#include <cpuid.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define EACH_YMM(op) \
    op(0, 0) op(1, 32) op(2, 64) op(3, 96) \
    op(4, 128) op(5, 160) op(6, 192) op(7, 224) \
    op(8, 256) op(9, 288) op(10, 320) op(11, 352) \
    op(12, 384) op(13, 416) op(14, 448) op(15, 480)
#define LOAD(reg, offset) "vmovdqu " #offset "(%[src]), %%ymm" #reg "\n"
#define STORE(reg, offset) "vmovdqu %%ymm" #reg ", " #offset "(%[dst])\n"
#define ADD(reg, offset) "vpaddd (%[ones]), %%ymm" #reg ", %%ymm" #reg "\n"
#define CLOBBER(reg, offset) "xmm" #reg,
#define THREAD_COUNT 4
#define ITERATIONS 8000000u     /* at least; see choose_iterations */
#define THREAD_MS 300           /* several time slices, so that threads are interrupted while the registers matter */

typedef struct {
    uint32_t words[16][8];
} registers_t;

static registers_t signal_input;
static volatile sig_atomic_t signal_ok;
static unsigned xsave_size;
static unsigned ymm_offset;
static pthread_barrier_t start;
static const uint32_t ones[8] = {1, 1, 1, 1, 1, 1, 1, 1};

static void fail(const char* which) {
    fprintf(stderr, "XSAVE_FAIL %s\n", which);
    exit(1);
}

static void prepare(registers_t* regs, uint32_t seed) {
    for (unsigned reg = 0; reg < 16; ++reg) {
        for (unsigned word = 0; word < 8; ++word) {
            regs->words[reg][word] = seed * 100003u + reg * 137u + word * 181u;
        }
    }
}

static unsigned s_iterations = ITERATIONS;

static void* hammer(void* arg) {
    unsigned id = *(unsigned*)arg;
    registers_t input, output;
    prepare(&input, id + 1);
    pthread_barrier_wait(&start);
    unsigned iterations = s_iterations;
    asm volatile (
        EACH_YMM(LOAD)
        "1:\n"
        EACH_YMM(ADD)
        "dec %[remaining]\n"
        "jnz 1b\n"
        EACH_YMM(STORE)
        "vzeroupper\n"
        : [remaining] "+&r"(iterations)
        : [src] "r"(&input), [dst] "r"(&output), [ones] "r"(ones)
        : EACH_YMM(CLOBBER) "cc", "memory");
    uint64_t sum = 0;
    for (unsigned reg = 0; reg < 16; ++reg) {
        for (unsigned word = 0; word < 8; ++word) {
            if (output.words[reg][word] != input.words[reg][word] + s_iterations) {
                fail("thread AVX2 register checksum");
            }
            sum += output.words[reg][word];
        }
    }
    printf("XSAVE_THREAD id=%u checksum=%llu\n", id, (unsigned long long)sum);
    return NULL;
}

/* A fast processor needs only 20 ms for ITERATIONS, less than a time slice */
static void choose_iterations(void) {
    struct timespec a, b;
    unsigned n = ITERATIONS;
    clock_gettime(CLOCK_MONOTONIC, &a);
    asm volatile ("1: vpaddd (%[ones]), %%ymm0, %%ymm0\n" "vpaddd (%[ones]), %%ymm0, %%ymm0\n" "vpaddd (%[ones]), %%ymm0, %%ymm0\n"
                  "dec %[n]\n" "jnz 1b\n" "vzeroupper\n" : [n] "+&r"(n) : [ones] "r"(ones) : "xmm0", "cc", "memory");
    clock_gettime(CLOCK_MONOTONIC, &b);
    long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    unsigned factor = ms < 1 ? 20 : ms >= THREAD_MS ? 1 : (unsigned)(THREAD_MS / ms);
    s_iterations = ITERATIONS * (factor > 20 ? 20 : factor);
}

static long syscall_with_ymm(long nr, long a, long b, long c,
                             const registers_t* input, registers_t* output) {
    asm volatile (
        EACH_YMM(LOAD)
        "syscall\n"
        EACH_YMM(STORE)
        "vzeroupper\n"
        : "+a"(nr)
        : "D"(a), "S"(b), "d"(c), [src] "r"(input), [dst] "r"(output)
        : EACH_YMM(CLOBBER) "rcx", "r11", "cc", "memory");
    return nr;
}

static void handle(int sig, siginfo_t* info, void* opaque) {
    ucontext_t* context = opaque;
    const uint8_t* state = (const uint8_t*)context->uc_mcontext.fpregs;
    if (sig == SIGUSR1 && info->si_signo == sig && state &&
        (context->uc_flags & 1) && (uintptr_t)state % 64 == 0) {
        uint32_t magic, trailer, size;
        uint64_t features;
        memcpy(&magic, state + 464, sizeof(magic));
        memcpy(&size, state + 480, sizeof(size));
        memcpy(&features, state + 512, sizeof(features));
        memcpy(&trailer, state + xsave_size, sizeof(trailer));
        int valid = magic == 0x46505853 && trailer == 0x46505845 && size == xsave_size &&
                    (features & 6) == 6;
        for (unsigned reg = 0; reg < 16 && valid; ++reg) {
            valid = memcmp(state + 160 + 16 * reg, signal_input.words[reg], 16) == 0 &&
                    memcmp(state + ymm_offset + 16 * reg, signal_input.words[reg] + 4, 16) == 0;
        }
        signal_ok = valid;
    }
    asm volatile ("vzeroall" : : : EACH_YMM(CLOBBER) "memory");
}

static void probe_cpu(void) {
    unsigned a, b, c, d, xcr0_lo, xcr0_hi;
    if (!__get_cpuid(1, &a, &b, &c, &d) || (c & 0x1c000000u) != 0x1c000000u ||
        !__get_cpuid_count(7, 0, &a, &b, &c, &d) || !(b & (1u << 5))) {
        fail("AVX2/XSAVE unavailable");
    }
    asm volatile ("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
    if (xcr0_lo != 7 || xcr0_hi != 0 ||
        !__get_cpuid_count(0xD, 0, &a, &xsave_size, &c, &d) ||
        !__get_cpuid_count(0xD, 2, &a, &ymm_offset, &c, &d) ||
        a != 256 || ymm_offset < 576 || ymm_offset + a != xsave_size) {
        fail("XCR0 or CPUID XSAVE layout");
    }
    printf("XSAVE_CPU xcr0=0x%x state_size=%u ymm_offset=%u\n", xcr0_lo, xsave_size, ymm_offset);
}

int main(int argc, char** argv) {
    probe_cpu();
    if (argc == 2 && !strcmp(argv[1], "--exec-child")) {
        registers_t output;
        asm volatile (EACH_YMM(STORE) : : [dst] "r"(&output) : "memory");
        for (unsigned reg = 0; reg < 16; ++reg) {
            for (unsigned word = 4; word < 8; ++word) {
                if (output.words[reg][word]) fail("exec retained YMM upper state");
            }
        }
        puts("XSAVE_EXEC_OK");
        return 0;
    }

    pthread_t threads[THREAD_COUNT];
    unsigned ids[THREAD_COUNT];
    choose_iterations();
    if (pthread_barrier_init(&start, NULL, THREAD_COUNT)) fail("barrier initialization");
    for (unsigned i = 0; i < THREAD_COUNT; ++i) {
        ids[i] = i;
        if (pthread_create(&threads[i], NULL, hammer, &ids[i])) fail("clone thread creation");
    }
    for (unsigned i = 0; i < THREAD_COUNT; ++i) {
        if (pthread_join(threads[i], NULL)) fail("thread join");
    }
    pthread_barrier_destroy(&start);
    puts("XSAVE_CLONE_PREEMPT_OK");

    struct sigaction action = {.sa_sigaction = handle, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL)) fail("sigaction");
    prepare(&signal_input, 101);
    registers_t output;
    if (syscall_with_ymm(SYS_kill, getpid(), SIGUSR1, 0, &signal_input, &output) != 0 ||
        !signal_ok || memcmp(&output, &signal_input, sizeof(output))) {
        fail("signal frame or sigreturn YMM state");
    }
    puts("XSAVE_SIGNAL_OK");

    volatile unsigned* cow = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (cow == MAP_FAILED) fail("fork COW mapping");
    *cow = 31;
    long child = syscall_with_ymm(SYS_fork, 0, 0, 0, &signal_input, &output);
    if (child < 0 || memcmp(&output, &signal_input, sizeof(output))) fail("fork YMM inheritance");
    if (child == 0) {
        *cow = 47;
        if (*cow != 47) _exit(1);
        char* const args[] = {argv[0], "--exec-child", NULL};
        char* const env[] = {NULL};
        syscall_with_ymm(SYS_execve, (long)argv[0], (long)args, (long)env, &signal_input, &output);
        _exit(2);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) ||
        *cow != 31) fail("fork COW or exec");
    munmap((void*)cow, 4096);
    puts("XSAVE_FORK_COW_OK");
    puts("XSAVE_ALL_TESTS_PASSED");
    return 0;
}
