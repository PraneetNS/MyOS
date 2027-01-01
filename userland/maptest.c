/*
 * maptest - threads that change the memory of their program at the same time. Each maps, protects, splits and unmaps
 * areas of its own and checks that nobody else gets them and that files show their contents.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGE 4096
static atomic_int s_bad, s_done;
static int s_file;

static void bad(const char* what, int who, int round) {
    if (atomic_fetch_add(&s_bad, 1) == 0) printf("MAPS FAILED: %s (thread %d, round %d, %s)\n", what, who, round, strerror(errno));
}

static void* worker(void* arg) {
    const int me = (int)(intptr_t)arg;
    unsigned seed = (unsigned)me * 7919U;
    for (int r = 0; r < 600 && !s_bad; r++) {
        const int pages = 3 + (int)(rand_r(&seed) % 6);
        uint8_t* p = mmap(NULL, (size_t)pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) { bad("mmap", me, r); break; }
        for (int i = 0; i < pages; i++) {
            if (p[i * PAGE] != 0) bad("a new page is not empty", me, r);
            p[i * PAGE] = (uint8_t)(me + i + 1);
        }
        /* a hole, a part that may only be read, and the hole filled with a file */
        if (munmap(p + PAGE, PAGE) != 0) bad("munmap of the middle", me, r);
        if (mprotect(p + 2 * PAGE, PAGE, PROT_READ) != 0) bad("mprotect", me, r);
        uint8_t* f = mmap(NULL, 4 * PAGE, PROT_READ, MAP_PRIVATE, s_file, 0);
        if (f == MAP_FAILED) { bad("mmap of a file", me, r); break; }
        if (r % 7 == 0) usleep(rand_r(&seed) % 300);
        for (int i = 0; i < 4; i++) if (f[i * PAGE + 5] != 'a' + i) bad("wrong contents of a file", me, r);
        for (int i = 0; i < pages; i++)
            if (i != 1 && p[i * PAGE] != (uint8_t)(me + i + 1)) bad("somebody else wrote here", me, r);
        if (munmap(f, 4 * PAGE) != 0 || munmap(p, (size_t)pages * PAGE) != 0) bad("munmap", me, r);
    }
    s_done++;
    return NULL;
}

static void* nothing(void* arg) { return arg; }

/* What one thread maps in front of everything else, the others can use at once */
static pthread_barrier_t s_step;
static void* second(void* arg) {
    pthread_barrier_wait(&s_step);
    pthread_barrier_wait(&s_step);
    if (write(s_file, arg, 1) != 1) bad("a thread does not know what another one has mapped", 1, 0);
    return NULL;
}

static void in_front(void) {
    void* const low = (void*)0x200000;
    pthread_t t;
    pthread_barrier_init(&s_step, NULL, 2);
    if (pthread_create(&t, NULL, second, low) != 0) { bad("pthread_create", 0, 0); return; }
    pthread_barrier_wait(&s_step);
    if (mmap(low, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != low) bad("mmap in front", 0, 0);
    pthread_barrier_wait(&s_step);
    pthread_join(t, NULL);
    munmap(low, PAGE);
}

int main(void) {
    static char page[PAGE];
    pthread_t t[8];
    s_file = open("/tmp/maptest.dat", O_RDWR | O_CREAT | O_TRUNC, 0644);
    for (int i = 0; i < 4; i++) {
        memset(page, 'a' + i, PAGE);
        if (write(s_file, page, PAGE) != PAGE) return 1;
    }
    in_front();
    for (intptr_t i = 0; i < 8; i++) if (pthread_create(&t[i], NULL, worker, (void*)(i * 16))) { printf("MAPS FAILED: no thread\n"); return 1; }
    /* meanwhile threads that come and go by themselves; each gives its stack back as the last thing it does */
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    for (long made = 0; s_done < 8; made++) {
        pthread_t d;
        if (pthread_create(&d, &at, nothing, NULL) != 0) usleep(1000); /* all places are taken for the moment */
    }
    for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
    close(s_file);
    unlink("/tmp/maptest.dat");
    if (s_bad) return 1;
    printf("MAPS PASSED\n");
    return 0;
}
