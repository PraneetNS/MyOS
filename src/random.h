#ifndef RANDOM_H
#define RANDOM_H

#include <stdint.h>
#include <stddef.h>

void random_init(void);
/* Safe in interrupts and before random_init() */
void random_add_entropy(const void* data, size_t len);
/* fn is called before each new key and may add entropy. It must not wait. */
void random_set_source(void (*fn)(void));
void random_get_bytes(void* buf, size_t len);
uint32_t random_u32(void);
void random_save_seed(void);

#endif

