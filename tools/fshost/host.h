#ifndef FSHOST_H
#define FSHOST_H

#include "filesystem.h"
#include "kheap.h"
#include "kmutex.h"
#include "errno.h"
#include "sha256.h"
#include <string.h>

extern filesystem_t* g_filesystems[];   /* ends with 0; made by hwtest_fs.py */
extern uint32_t g_rand;

uint32_t rnd(uint32_t below);
void fail(const char* what, const char* detail) __attribute__((noreturn));
int vnodes_in_use(void);
long allocations(void);
void check_idle(const char* where, long allocs);
void write_test(filesystem_t* fs, block_device_t* dev, int ops, int tight);
void write_damaged(filesystem_t* fs, block_device_t* dev);
void overlay_test(int ops);

int printf(const char*, ...);
void* malloc(size_t);
void free(void*);

#endif
