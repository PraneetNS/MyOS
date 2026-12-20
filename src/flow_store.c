#include "flow_store.h"
#include "errno.h"
#include <string.h>
#include "sha256.h"

#define FLOW_STORE_MAGIC 0x314c464dU /* MFL1 */
#define FLOW_STORE_SLOTS (FLOW_STORE_MAX_RECORDS * 2U)

typedef struct {
    uint32_t magic;
    uint32_t sequence;
    uint32_t device;
    uint32_t inode;
    flow_labels_t labels;
    uint8_t digest[32];
    uint8_t padding[FLOW_STORE_RECORD_SIZE - 52];
} flow_record_t;
_Static_assert(sizeof(flow_record_t) == FLOW_STORE_RECORD_SIZE, "flow record size");

typedef struct {
    uint32_t device;
    uint32_t inode;
    flow_labels_t labels;
} flow_entry_t;

static flow_entry_t entries[FLOW_STORE_SLOTS];
static flow_store_write_fn store_write;
static uint32_t next_record;
static int corrupt;

static flow_entry_t* find_entry(uint32_t device, uint32_t inode) {
    uint32_t pos = ((inode * 2654435761U) ^ device) & (FLOW_STORE_SLOTS - 1U);
    for (uint32_t n = 0; n < FLOW_STORE_SLOTS; ++n) {
        flow_entry_t* entry = &entries[pos];
        if (!entry->inode || (entry->inode == inode && entry->device == device)) return entry;
        pos = (pos + 1) & (FLOW_STORE_SLOTS - 1U);
    }
    return NULL;
}

static void record_digest(const flow_record_t* record, uint8_t digest[32]) {
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, (const uint8_t*)record, 5 * sizeof(uint32_t));
    sha256_final(&ctx, digest);
}

int flow_store_load(flow_store_read_fn read_record, flow_store_write_fn write_record) {
    memset(entries, 0, sizeof(entries));
    store_write = NULL;
    next_record = 0;
    corrupt = 0;
    if (!read_record || !write_record) return -EIO;

    for (uint32_t i = 0; i < FLOW_STORE_MAX_RECORDS; ++i) {
        flow_record_t record;
        if (read_record(i, &record) != 0) { corrupt = 1; return -EIO; }
        if (!record.magic) {
            const uint8_t* bytes = (const uint8_t*)&record;
            for (uint32_t b = 0; b < sizeof(record); ++b) {
                if (bytes[b]) { corrupt = 1; return -EIO; }
            }
            next_record = i;
            store_write = write_record;
            return 0;
        }
        uint8_t digest[32];
        record_digest(&record, digest);
        int valid = 1;
        for (uint32_t b = 0; b < sizeof(digest); ++b)
            if (digest[b] != record.digest[b]) valid = 0;
        if (record.magic != FLOW_STORE_MAGIC || record.sequence != i + 1 || !record.inode ||
            !record.labels || !valid) {
            corrupt = 1;
            return -EIO;
        }
        flow_entry_t* entry = find_entry(record.device, record.inode);
        if (!entry) { corrupt = 1; return -EIO; }
        entry->device = record.device;
        entry->inode = record.inode;
        entry->labels |= record.labels;
    }
    next_record = FLOW_STORE_MAX_RECORDS;
    store_write = write_record;
    return 0;
}

flow_labels_t flow_store_get(uint32_t device, uint32_t inode) {
    if (corrupt) return UINT32_MAX;
    flow_entry_t* entry = find_entry(device, inode);
    return entry && entry->inode ? entry->labels : 0;
}

int flow_store_join(uint32_t device, uint32_t inode, flow_labels_t labels) {
    if (!labels) return 0;
    if (!inode || corrupt || !store_write) return -EIO;
    flow_entry_t* entry = find_entry(device, inode);
    if (!entry) return -ENOSPC;
    flow_labels_t merged = entry->labels | labels;
    if (merged == entry->labels) return 0;
    if (next_record >= FLOW_STORE_MAX_RECORDS) return -ENOSPC;

    flow_record_t record;
    memset(&record, 0, sizeof(record));
    record.magic = FLOW_STORE_MAGIC;
    record.sequence = next_record + 1;
    record.device = device;
    record.inode = inode;
    record.labels = merged;
    record_digest(&record, record.digest);
    /* The backend flushes this record before any labeled data is published.
     * After a failed write, do not reuse a potentially torn on-disk slot. */
    if (store_write(next_record, &record) != 0) { corrupt = 1; return -EIO; }
    ++next_record;
    entry->device = device;
    entry->inode = inode;
    entry->labels = merged;
    return 0;
}
