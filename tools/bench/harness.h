/* What the benchmark programs share: timing with the cycle counter, samples, and the lines of the output */
#ifndef BENCH_HARNESS_H
#define BENCH_HARNESS_H
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SAMPLES 31
#define PAGE    4096
#define TARGET  25000000ULL     /* cycles per sample, about 8 ms */
#define TOO_LONG 30000000000ULL /* no further samples after about 10 s */

static FILE* s_out;

static inline uint64_t cycles(void) {
    uint32_t lo, hi;
    __asm__ volatile ("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

__attribute__((format(printf, 1, 2), noreturn)) static void give_up(const char* f, ...) {
    va_list a;
    va_start(a, f);
    fprintf(s_out, " error ");
    vfprintf(s_out, f, a);
    fprintf(s_out, "\n");
    fflush(s_out);
    _exit(0);
}
#define MUST(x) do { if (!(x)) give_up("line %d: %s: %s", __LINE__, #x, strerror(errno)); } while (0)

/* What is measured: n rounds. May keep state between calls. Returns the cycles spent. */
typedef uint64_t (*round_t)(uint64_t n);

static void report(const char* unit, const double* v, int n) {
    fprintf(s_out, " %s", unit);
    for (int i = 0; i < n; i++) fprintf(s_out, " %.2f", v[i]);
    fprintf(s_out, "\n");
    fflush(s_out);
}

static int gather(round_t f, uint64_t min, uint64_t max, double* v, uint64_t* rounds) {
    const uint64_t begin = cycles();
    uint64_t n = min, t;
    while ((t = f(n)) < TARGET / 2 && n < max) {
        uint64_t next = t < TARGET / 64 ? n * 16 : n * TARGET / (t + 1) + 1;
        n = next > max ? max : next;
    }
    int k = 0;
    while (k < SAMPLES && (k == 0 || cycles() - begin < TOO_LONG)) v[k++] = (double)f(n);
    *rounds = n;
    return k;
}

static void per_op(round_t f, uint64_t max, double ops_per_round) {
    double v[SAMPLES];
    uint64_t n;
    int k = gather(f, 1, max, v, &n);
    for (int i = 0; i < k; i++) v[i] /= (double)n * ops_per_round;
    report("cycles", v, k);
}

__attribute__((unused)) static void rate(round_t f, uint64_t max, double bytes_per_round) {
    double v[SAMPLES];
    uint64_t n;
    int k = gather(f, 1, max, v, &n);
    for (int i = 0; i < k; i++) v[i] = (double)n * bytes_per_round * 1000 / v[i];
    report("bytes/kcycle", v, k);
}

#define LOOP(n, body) do { uint64_t t0_ = cycles(); for (uint64_t i_ = 0; i_ < (n); i_++) { body; } return cycles() - t0_; } while (0)

#endif
