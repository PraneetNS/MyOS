/*
 * Runs src/drivers/acpi.c on the host against tables in a fake physical memory, valid and damaged.
 * tools/hwtest_platform.py compiles it with the address sanitizer, which catches every read outside a table.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/paging.h"

static unsigned char mem[0x110000]; /* the first megabyte and some tables */
#undef P2V
#define P2V(phys) ((void*)(mem + (phys)))
#include "../src/drivers/acpi.c"

static void* maps[4096];
static int map_count;

/* Like the kernel's: whole pages. Memory outside of the fake one reads as 0xFF. */
void* ioremap(uint64_t phys, size_t size, uint32_t flags) {
    (void)flags;
    size_t offset = phys & 0xFFF, len = (offset + size + 4095) & ~4095ul;
    if (map_count == 4096) abort();
    unsigned char* p = maps[map_count++] = malloc(len);
    memset(p, 0xFF, len);
    for (size_t i = 0; i < len; i++)
        if (phys - offset + i < sizeof(mem)) p[i] = mem[phys - offset + i];
    return p + offset;
}
void kprintf(const char* fmt, ...) { (void)fmt; }
uint32_t timer_get_ticks(void) { static uint32_t t; return t++; }
void pci_write_config_byte(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint8_t e) { (void)a; (void)b; (void)c; (void)d; (void)e; }

static void fix(uint32_t at, uint32_t len, uint32_t sum_at) {
    if (at + len > sizeof(mem)) return;
    unsigned char s = 0;
    mem[at + sum_at] = 0;
    for (uint32_t i = 0; i < len; i++) s += mem[at + i];
    mem[at + sum_at] = -s;
}

static void table(uint32_t at, const char* name, const void* body, uint32_t len) {
    struct table* t = (struct table*)(mem + at);
    memset(t, 0, sizeof(*t));
    memcpy(t->signature, name, 4);
    t->length = sizeof(*t) + len;
    memcpy(t + 1, body, len);
    fix(at, t->length, 9);
}

static const unsigned char AML[] = "\x10\x05_SB_\x08_S5_\x12\x08\x04\x0A\x05\x0A\x06\x00\x00";

static void build(void) {
    memset(mem, 0, sizeof(mem));
    struct rsdp* r = (struct rsdp*)(mem + 0xF0010);
    memcpy(r->signature, "RSD PTR ", 8);
    r->rsdt = 0x100000;
    fix(0xF0010, 20, 8);
    uint32_t list[2] = { 0x101FF0, 0x103000 }; /* the first one crosses a page */
    table(0x100000, "RSDT", list, sizeof(list));
    struct fadt f;
    memset(&f, 0, sizeof(f));
    f.dsdt = 0x104000;
    f.pm1a_cnt = 0x604;
    table(0x101FF0, "FACP", (char*)&f + sizeof(struct table), 116 - sizeof(struct table));
    table(0x103000, "SSDT", "\0", 1);
    table(0x104000, "DSDT", AML, sizeof(AML) - 1);
}

static int run(void) {
    memset(&s_fadt, 0, sizeof(s_fadt));
    s_have_fadt = s_have_s5 = s_have_boot_rsdp = 0;
    s_reset_mem = s_sleep_mem = NULL;
    int rc = acpi_init();
    while (map_count) free(maps[--map_count]);
    return rc;
}

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void) {
    uint8_t t[2];
    build();
    CHECK(run() == 0 && s_have_s5 && s_s5[0] == 5 && s_s5[1] == 6 && s_fadt.pm1a_cnt == 0x604);

    build(); mem[0xF0015] ^= 1; /* RSDP */
    CHECK(run() != 0);
    build(); mem[0x100024]++; /* RSDT checksum */
    CHECK(run() != 0);
    build(); mem[0x102010]++; /* FADT checksum */
    CHECK(run() != 0 && !s_have_fadt);
    build(); mem[0x104030]++; /* DSDT checksum */
    CHECK(run() == 0 && !s_have_s5);
    build(); *(uint32_t*)(mem + 0x104004) = 0xFFFFFFF0; /* DSDT length */
    CHECK(run() == 0 && !s_have_s5);
    build(); *(uint32_t*)(mem + 0x100004) = 8; /* RSDT shorter than its header */
    CHECK(run() != 0);

    /* The package at every cut-off point: found only when it is complete */
    for (uint32_t len = 0; len <= sizeof(AML) - 1; len++) {
        uint8_t* p = malloc(len ? len : 1);
        memcpy(p, AML, len);
        CHECK((acpi_find_s5(p, len, t) == 0) == (len >= 20));
        free(p);
    }
    CHECK(acpi_find_s5((const uint8_t*)"\x08\\_S5_\x12\x06\x04\x01\x00\x00\x00", 13, t) == 0 && t[0] == 1 && t[1] == 0);
    CHECK(acpi_find_s5((const uint8_t*)"X_S5_\x12\x06\x04\x01\x00\x00\x00", 12, t) != 0); /* a use, not a definition */

    /* Random damage with corrected checksums, so that it gets past them */
    srand(1);
    static const uint32_t start[] = { 0x100000, 0x101FF0, 0x103000, 0x104000 };
    for (int round = 0; round < 3000; round++) {
        build();
        for (int k = rand() % 6; k >= 0; k--) {
            uint32_t at = start[rand() % 4];
            mem[at + rand() % 80] = rand() % 3 ? rand() : 0xFF;
        }
        for (int i = 0; i < 4; i++) {
            uint32_t len = *(uint32_t*)(mem + start[i] + 4);
            if (len >= 36 && len < 0x10000) fix(start[i], len, 9);
        }
        run();
    }
    puts("ok");
    return 0;
}
