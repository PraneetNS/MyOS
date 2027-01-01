#ifndef KHEAP_H
#define KHEAP_H

#include <stddef.h>
#include <stdint.h>

#ifndef KHEAP_DEBUG
#define KHEAP_DEBUG 1
#endif

void kheap_init(void);
void* kmalloc(size_t size);
void kfree(void* ptr);

uint64_t kheap_get_max_kmalloc_cycles(void);
uint64_t kheap_get_max_kfree_cycles(void);
void kheap_patrol(void); /* check a few blocks for writes past their end */
int test_kmalloc_walk_bound(void);
int test_kmalloc_isr_context(void);

void* memset(void* dest, int c, size_t n);
void* memcpy(void* dest, const void* src, size_t n);
void* memmove(void* dest, const void* src, size_t n);
char* strcpy(char* dest, const char* src);
char* strncpy(char* dest, const char* src, size_t n);

#if KHEAP_DEBUG
void kheap_selftest(void);
#endif

#endif
