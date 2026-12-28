#ifndef ACPI_S5_H
#define ACPI_S5_H

/*
 * Finds the \_S5 package in AML without an interpreter: Name (_S5, Package () { a, b, ... }) is
 * 08 [5C] '_S5_' 12 PkgLength Count a b, and firmware writes it with constants.
 * A separate file without other kernel headers, so that tools/hwtest_platform.py can test it on the host.
 */
#include <stdint.h>

/* One integer constant. Returns the bytes used, 0 if it is something else or does not fit. */
static uint32_t acpi_aml_integer(const uint8_t* p, uint32_t left, uint32_t* out) {
    if (left < 1) return 0;
    uint32_t bytes;
    switch (p[0]) {
        case 0x00: *out = 0; return 1;
        case 0x01: *out = 1; return 1;
        case 0x0A: bytes = 1; break;
        case 0x0B: bytes = 2; break;
        case 0x0C: bytes = 4; break;
        default: return 0;
    }
    if (left < 1 + bytes) return 0;
    *out = 0;
    for (uint32_t i = 0; i < bytes; i++) *out |= (uint32_t)p[1 + i] << (8 * i);
    return 1 + bytes;
}

/* 0 and the sleep types for the two PM1 control registers, or -1 */
static int acpi_find_s5(const uint8_t* aml, uint32_t len, uint8_t types[2]) {
    for (uint32_t i = 1; i < len && len - i >= 4; i++) {
        if (aml[i] != '_' || aml[i + 1] != 'S' || aml[i + 2] != '5' || aml[i + 3] != '_') continue;
        if (aml[i - 1] != 0x08 && !(i >= 2 && aml[i - 1] == '\\' && aml[i - 2] == 0x08)) continue;
        uint32_t p = i + 4;
        if (len - p < 2 || aml[p] != 0x12) continue;
        p++;
        /* PkgLength counts from its own first byte. The top two bits say how many bytes follow. */
        uint32_t start = p, extra = aml[p] >> 6;
        if (len - p < 1 + extra) continue;
        uint32_t size = extra ? aml[p] & 0x0F : aml[p] & 0x3F;
        for (uint32_t k = 0; k < extra; k++) size |= (uint32_t)aml[p + 1 + k] << (4 + 8 * k);
        if (size > len - start || size < 2 + extra) continue;
        uint32_t end = start + size;
        p += 1 + extra;
        uint32_t count = aml[p++], a = 0, b = 0;
        uint32_t used = count ? acpi_aml_integer(aml + p, end - p, &a) : 0;
        if (!used) continue;
        p += used;
        if (count >= 2 && !acpi_aml_integer(aml + p, end - p, &b)) continue;
        if (count == 1) b = a >> 8; /* some firmware packs both into one number */
        types[0] = a & 7;
        types[1] = b & 7;
        return 0;
    }
    return -1;
}

#endif
