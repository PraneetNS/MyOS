#ifndef INFLATE_H
#define INFLATE_H

#include <stdint.h>

/*
 * Decompress zlib data (RFC 1950 and 1951) into one flat buffer. The input can come in
 * pieces: when it runs out, refill() sets next and avail and returns 0. It returns a
 * negative errno when there is no more. Safe on any input: a damaged stream gives -EIO.
 */
#define INFLATE_FAST_BITS 9

typedef struct {
    uint16_t fast[1 << INFLATE_FAST_BITS]; /* symbol << 4 | length, 0: a longer code */
    uint16_t count[16];                    /* codes of each length */
    uint16_t symbol[288];                  /* symbols in the order of their codes */
} inflate_table_t;

typedef struct inflate {
    const uint8_t* next;
    uint32_t avail;
    int (*refill)(struct inflate* s);
    void* user;

    /* Private. About 3 KB in all, so do not put it on the stack. */
    uint64_t bits;
    uint32_t have;
    int error;
    inflate_table_t lit, dist;
    uint8_t lengths[320];
} inflate_t;

/* Returns the number of bytes written, at most cap, or a negative errno. */
int zlib_inflate(inflate_t* s, uint8_t* out, uint32_t cap);

#endif
