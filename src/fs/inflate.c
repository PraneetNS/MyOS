#include "inflate.h"
#include "errno.h"
#include <string.h>

/* After an error the reader supplies zero bits; every loop below checks s->error. */
static void need(inflate_t* s, uint32_t n) {
    while (s->have < n) {
        if (s->avail == 0) {
            int rc = s->error ? s->error : s->refill ? s->refill(s) : -EIO;
            if (rc != 0 || s->avail == 0) {
                s->error = rc ? rc : -EIO;
                s->have = 64;
                s->bits = 0;
                return;
            }
        }
        s->bits |= (uint64_t)*s->next++ << s->have;
        s->avail--;
        s->have += 8;
    }
}

static uint32_t take(inflate_t* s, uint32_t n) {
    if (n == 0) return 0;
    need(s, n);
    uint32_t v = (uint32_t)(s->bits & ((1ULL << n) - 1));
    s->bits >>= n;
    s->have -= n;
    return v;
}

/*
 * Build the decoding table for n code lengths. An incomplete code is only allowed
 * when it has at most one symbol, as in zlib.
 */
static int build(inflate_table_t* t, const uint8_t* len, uint32_t n) {
    uint16_t offset[16];
    memset(t, 0, sizeof(*t));
    for (uint32_t i = 0; i < n; i++) t->count[len[i]]++;
    uint32_t used = n - t->count[0];
    t->count[0] = 0;
    int left = 1;
    for (int l = 1; l < 16; l++) {
        left = (left << 1) - t->count[l];
        if (left < 0) return -EIO;
    }
    if (left > 0 && (used > 1 || (used == 1 && t->count[1] != 1))) return -EIO;
    offset[1] = 0;
    for (int l = 1; l < 15; l++) offset[l + 1] = (uint16_t)(offset[l] + t->count[l]);
    for (uint32_t i = 0; i < n; i++)
        if (len[i]) t->symbol[offset[len[i]]++] = (uint16_t)i;

    uint32_t code = 0, at = 0;
    for (uint32_t l = 1; l <= INFLATE_FAST_BITS; l++, code <<= 1) {
        for (uint32_t k = 0; k < t->count[l]; k++, code++, at++) {
            uint32_t rev = 0; /* codes come with their first bit lowest */
            for (uint32_t b = 0; b < l; b++) rev |= (code >> b & 1) << (l - 1 - b);
            for (; rev < 1u << INFLATE_FAST_BITS; rev += 1u << l) t->fast[rev] = (uint16_t)(t->symbol[at] << 4 | l);
        }
    }
    return 0;
}

static int decode(inflate_t* s, const inflate_table_t* t) {
    /* Near the end of the input fewer than 15 bits can be left, so take them one by one */
    while (s->have < 15 && s->avail > 0) {
        s->bits |= (uint64_t)*s->next++ << s->have;
        s->avail--;
        s->have += 8;
    }
    uint32_t f = t->fast[s->bits & ((1u << INFLATE_FAST_BITS) - 1)];
    if (f && (f & 15) <= s->have) {
        s->bits >>= f & 15;
        s->have -= f & 15;
        return (int)(f >> 4);
    }
    int code = 0, first = 0, index = 0;
    for (int l = 1; l < 16; l++) {
        code |= (int)take(s, 1);
        int count = t->count[l];
        if (code - count < first) return t->symbol[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    s->error = -EIO;
    return -EIO;
}

static int read_tables(inflate_t* s) {
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint32_t nlit = take(s, 5) + 257, ndist = take(s, 5) + 1, ncode = take(s, 4) + 4;
    if (s->error || nlit > 286 || ndist > 30) return -EIO;
    memset(s->lengths, 0, sizeof(s->lengths));
    for (uint32_t i = 0; i < ncode; i++) s->lengths[order[i]] = (uint8_t)take(s, 3);
    if (s->error || build(&s->lit, s->lengths, 19) != 0) return -EIO;
    memset(s->lengths, 0, sizeof(s->lengths));
    for (uint32_t i = 0; i < nlit + ndist;) {
        int sym = decode(s, &s->lit);
        if (s->error) return s->error;
        if (sym < 16) {
            s->lengths[i++] = (uint8_t)sym;
            continue;
        }
        uint8_t value = 0;
        uint32_t repeat;
        if (sym == 16) {
            if (i == 0) return -EIO;
            value = s->lengths[i - 1];
            repeat = 3 + take(s, 2);
        } else {
            repeat = sym == 17 ? 3 + take(s, 3) : 11 + take(s, 7);
        }
        if (s->error || repeat > nlit + ndist - i) return -EIO;
        while (repeat--) s->lengths[i++] = value;
    }
    if (s->lengths[256] == 0) return -EIO; /* no end of block */
    if (build(&s->lit, s->lengths, nlit) != 0) return -EIO;
    return build(&s->dist, s->lengths + nlit, ndist);
}

static int fixed_tables(inflate_t* s) {
    memset(s->lengths, 8, 144);
    memset(s->lengths + 144, 9, 112);
    memset(s->lengths + 256, 7, 24);
    memset(s->lengths + 280, 8, 8);
    int rc = build(&s->lit, s->lengths, 288);
    if (rc != 0) return rc;
    memset(s->lengths, 5, 32); /* 30 and 31 make the code complete, but are not valid */
    return build(&s->dist, s->lengths, 32);
}

static int read_codes(inflate_t* s, uint8_t* out, uint32_t* pos, uint32_t cap) {
    static const uint16_t len_base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                           35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
    static const uint8_t len_extra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static const uint16_t dist_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
                                            1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    uint32_t at = *pos;
    for (;;) {
        int sym = decode(s, &s->lit);
        if (s->error) return s->error;
        if (sym < 256) {
            if (at >= cap) return -EIO;
            out[at++] = (uint8_t)sym;
            continue;
        }
        if (sym == 256) break;
        sym -= 257;
        if (sym >= 29) return -EIO;
        uint32_t len = len_base[sym] + take(s, len_extra[sym]);
        sym = decode(s, &s->dist);
        if (s->error || sym >= 30) return -EIO;
        uint32_t dist = dist_base[sym] + take(s, sym < 2 ? 0 : (uint32_t)(sym / 2 - 1));
        if (s->error || dist > at || len > cap - at) return -EIO;
        for (const uint8_t* from = out + at - dist; len > 0; len--) out[at++] = *from++; /* may overlap */
    }
    *pos = at;
    return 0;
}

static int read_stored(inflate_t* s, uint8_t* out, uint32_t* pos, uint32_t cap) {
    take(s, s->have & 7);
    uint32_t len = take(s, 16), check = take(s, 16);
    if (s->error || (len ^ check) != 0xFFFF || len > cap - *pos) return -EIO;
    while (len > 0) {
        if (s->have > 0 || s->avail == 0) { /* bytes already in the bit buffer, or refill */
            out[(*pos)++] = (uint8_t)take(s, 8);
            if (s->error) return s->error;
            len--;
            continue;
        }
        uint32_t n = s->avail < len ? s->avail : len;
        memcpy(out + *pos, s->next, n);
        s->next += n;
        s->avail -= n;
        *pos += n;
        len -= n;
    }
    return 0;
}

int zlib_inflate(inflate_t* s, uint8_t* out, uint32_t cap) {
    s->bits = 0;
    s->have = 0;
    s->error = 0;
    if (cap > 0x7FFFFFFFU) return -EINVAL;
    uint32_t head = take(s, 8) << 8;
    head |= take(s, 8);
    /* Deflate, window up to 32 KB, no preset dictionary */
    if (s->error || (head >> 8 & 15) != 8 || head >> 12 > 7 || head % 31 != 0 || (head & 0x20)) return s->error ? s->error : -EIO;

    uint32_t pos = 0, last;
    do {
        last = take(s, 1);
        uint32_t type = take(s, 2);
        int rc = s->error ? s->error : type == 3 ? -EIO : 0;
        if (rc == 0 && type == 0) rc = read_stored(s, out, &pos, cap);
        if (rc == 0 && type != 0) {
            rc = type == 1 ? fixed_tables(s) : read_tables(s);
            if (rc == 0) rc = read_codes(s, out, &pos, cap);
        }
        if (rc != 0) return rc;
    } while (!last);

    take(s, s->have & 7);
    uint32_t want = 0, a = 1, b = 0;
    for (int i = 0; i < 4; i++) want = want << 8 | take(s, 8);
    if (s->error) return s->error;
    for (uint32_t i = 0; i < pos;) { /* Adler-32; 5552 bytes fit before the sums overflow */
        uint32_t end = pos - i > 5552 ? i + 5552 : pos;
        for (; i < end; i++) { a += out[i]; b += a; }
        a %= 65521;
        b %= 65521;
    }
    return (b << 16 | a) == want ? (int)pos : -EIO;
}
