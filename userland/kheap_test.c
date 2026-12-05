#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>

static inline long invoke_syscall3(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3) {
    long ret;
    asm volatile (
        "syscall\n\t"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3)
        : "rcx", "r11", "memory"
    );
    return ret;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--isr") == 0) {
        printf("[kheap_test] Triggering kmalloc from ISR context via syscall 1018 type 4...\n");
        long r = invoke_syscall3(1018 /* SYS_TEST_HARDENING */, 4 /* ISR context */, 0x4B485034ULL, 0);
        printf("[kheap_test] Syscall returned %ld\n", r);
        return (int)r;
    }

    printf("[kheap_test] Running kmalloc free-list walk bound fallback test (syscall 1018 type 3)...\n");
    long r = invoke_syscall3(1018 /* SYS_TEST_HARDENING */, 3 /* walk bound fallback */, 0, 0);
    if (r == 0) {
        printf("[kheap_test] KMALLOC_WALK_BOUND_OK\n");
        return 0;
    } else {
        printf("[kheap_test] KMALLOC_WALK_BOUND_FAILED (%ld)\n", r);
        return 1;
    }
}
