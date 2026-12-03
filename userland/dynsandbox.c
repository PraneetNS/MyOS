#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <link.h>
#include <sys/mman.h>

static uintptr_t g_relro_addr = 0;

static int find_relro_cb(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size;
    (void)data;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type == PT_GNU_RELRO && info->dlpi_phdr[i].p_memsz > 0) {
            g_relro_addr = info->dlpi_addr + info->dlpi_phdr[i].p_vaddr;
            return 1;
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2 || strcmp(argv[1], "marker") == 0) {
        const char* lp = getenv("LD_PRELOAD");
        const char* ll = getenv("LD_LIBRARY_PATH");
        printf("DYNSANDBOX_MAIN_OK LD_PRELOAD=%s LD_LIBRARY_PATH=%s\n",
               lp ? lp : "<unset>", ll ? ll : "<unset>");
        fflush(stdout);
        return 0;
    }

    if (strcmp(argv[1], "dlopen") == 0 && argc >= 3) {
        errno = 0;
        void* h = dlopen(argv[2], RTLD_NOW);
        if (h) {
            printf("DLOPEN_SUCCEEDED %s\n", argv[2]);
            dlclose(h);
            return 0;
        }
        int e = errno ? errno : EACCES;
        printf("DLOPEN_DENIED path=%s errno=%d err=%s\n", argv[2], e, dlerror() ? dlerror() : "none");
        return e;
    }

    if (strcmp(argv[1], "relro") == 0) {
        dl_iterate_phdr(find_relro_cb, NULL);
        if (!g_relro_addr) {
            printf("RELRO_NOT_FOUND\n");
            return 2;
        }
        printf("RELRO_WRITING addr=0x%lx\n", (unsigned long)g_relro_addr);
        fflush(stdout);
        volatile uint8_t* p = (volatile uint8_t*)g_relro_addr;
        *p = 0x42; /* MUST fault with SIGSEGV if GNU_RELRO mprotect PTEs are enforced */
        printf("RELRO_WRITE_UNEXPECTEDLY_SUCCEEDED\n");
        return 1;
    }

    if (strcmp(argv[1], "wx") == 0) {
        void* p1 = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int e1 = (p1 == MAP_FAILED) ? errno : 0;
        if (p1 != MAP_FAILED) munmap(p1, 4096);

        void* p2 = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int e2 = 0, e3 = 0;
        if (p2 != MAP_FAILED) {
            errno = 0;
            int r2 = mprotect(p2, 4096, PROT_READ | PROT_WRITE | PROT_EXEC);
            e2 = (r2 < 0) ? errno : 0;
            /* Clean W^X transition RW -> RX must succeed */
            errno = 0;
            int r3 = mprotect(p2, 4096, PROT_READ | PROT_EXEC);
            e3 = (r3 < 0) ? errno : 0;
            munmap(p2, 4096);
        }
        printf("WX_TEST mmap_rwx_errno=%d mprotect_rwx_errno=%d mprotect_rx_errno=%d\n", e1, e2, e3);
        return (e1 == EACCES && e2 == EACCES && e3 == 0) ? 0 : 1;
    }

    if (strcmp(argv[1], "exec_mmap_fd") == 0 && argc >= 3) {
        int fd = atoi(argv[2]);
        errno = 0;
        void* p = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
        if (p != MAP_FAILED) {
            munmap(p, 4096);
            printf("EXEC_MMAP_FD_SUCCEEDED fd=%d\n", fd);
            return 0;
        }
        int e = errno;
        printf("EXEC_MMAP_FD_DENIED fd=%d errno=%d\n", fd, e);
        return e;
    }

    return 1;
}
