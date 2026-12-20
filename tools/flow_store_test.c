#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../src/flow_store.h"
#include "../src/errno.h"

static unsigned char slots[FLOW_STORE_MAX_RECORDS][FLOW_STORE_RECORD_SIZE];
static int fail_write;

#define CHECK(condition) do { \
    if (!(condition)) { fprintf(stderr, "FLOW_STORE_FAIL line=%d %s\n", __LINE__, #condition); exit(1); } \
} while (0)

static int read_record(uint32_t slot, void* record) {
    if (slot >= FLOW_STORE_MAX_RECORDS) return -EIO;
    memcpy(record, slots[slot], sizeof(slots[slot]));
    return 0;
}

static int write_record(uint32_t slot, const void* record) {
    if (slot >= FLOW_STORE_MAX_RECORDS) return -ENOSPC;
    if (fail_write) {
        memcpy(slots[slot], record, 24);
        return -EIO;
    }
    memcpy(slots[slot], record, sizeof(slots[slot]));
    return 0;
}

int main(void) {
    CHECK(flow_store_load(read_record, write_record) == 0);
    CHECK(flow_store_join(0, 42, FLOW_SECRET) == 0);
    CHECK(flow_store_join(0, 42, FLOW_UNTRUSTED_FILE) == 0);
    CHECK(flow_store_join(1, 42, FLOW_PII) == 0);
    CHECK(flow_store_load(read_record, write_record) == 0);
    CHECK(flow_store_get(0, 42) == (FLOW_SECRET | FLOW_UNTRUSTED_FILE));
    CHECK(flow_store_get(1, 42) == FLOW_PII);
    CHECK(flow_store_get(0, 43) == 0);
    puts("FLOW_STORE_REPLAY_MONOTONE_PASS");

    fail_write = 1;
    CHECK(flow_store_join(0, 43, FLOW_SECRET) == -EIO);
    CHECK(flow_store_join(0, 44, FLOW_SECRET) == -EIO);
    CHECK(flow_store_load(read_record, write_record) == -EIO);
    CHECK(flow_store_get(0, 42) == UINT32_MAX);
    CHECK(flow_store_get(0, 43) == UINT32_MAX);
    CHECK(flow_store_join(0, 44, FLOW_SECRET) == -EIO);
    puts("FLOW_STORE_TORN_RECORD_FAIL_CLOSED_PASS");

    fail_write = 0;
    memset(slots, 0, sizeof(slots));
    CHECK(flow_store_load(read_record, write_record) == 0);
    for (uint32_t i = 1; i <= FLOW_STORE_MAX_RECORDS; ++i)
        CHECK(flow_store_join(0, i, FLOW_SECRET) == 0);
    CHECK(flow_store_join(0, FLOW_STORE_MAX_RECORDS + 1, FLOW_SECRET) == -ENOSPC);
    CHECK(flow_store_join(0, 1, FLOW_SECRET) == 0);
    CHECK(flow_store_load(read_record, write_record) == 0);
    CHECK(flow_store_get(0, FLOW_STORE_MAX_RECORDS) == FLOW_SECRET);
    CHECK(flow_store_join(0, 1, FLOW_PII) == -ENOSPC);
    puts("FLOW_STORE_FULL_FAIL_CLOSED_PASS");
    return 0;
}
