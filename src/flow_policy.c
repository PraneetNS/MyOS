#include "flow_policy.h"
#include "fat16.h"
#include "tmpfs.h"
#include "vfs.h"
#include "serial.h"
#include "vga.h"
#include <string.h>

typedef struct {
    char magic[4];
    uint16_t version;
    uint16_t reserved;
    uint32_t source_count;
    uint32_t rule_count;
} flow_config_header_t;
typedef struct {
    flow_labels_t labels;
    char path[256];
} flow_source_t;
typedef struct {
    flow_labels_t match;
    flow_labels_t declassify;
    uint8_t effect;
    uint8_t kind;
    uint16_t reserved;
    char name[64];
} flow_rule_t;
_Static_assert(sizeof(flow_config_header_t) == 16, "flow header ABI");
_Static_assert(sizeof(flow_source_t) == 260, "flow source ABI");
_Static_assert(sizeof(flow_rule_t) == 76, "flow rule ABI");

static flow_rule_t rules[FLOW_MAX_RULES];
static uint32_t rule_count;
static int config_valid;

static int has_nul(const char* value, uint32_t size) {
    for (uint32_t i = 0; i < size; ++i) if (!value[i]) return 1;
    return 0;
}

static int read_exact(vnode_t* file, uint32_t offset, void* out, uint32_t len) {
    return file->ops && file->ops->read && file->ops->read(file, offset, out, len) == (int)len;
}

static void protect_path(const char* path) {
    vnode_t* node = NULL;
    if (vfs_resolve_path(path, "/", &node) == 0) {
        fat16_flow_protect(node);
        vnode_unref(node);
    }
}

static int mark_source(const flow_source_t* source) {
    vnode_t* node = NULL;
    if (vfs_resolve_path(source->path, "/", &node) != 0) return 0;
    int r;
    if (tmpfs_is_tmpfs_vnode(node)) {
        tmpfs_node_t* tmp = node->fs_data;
        __atomic_fetch_or(&tmp->flow_labels, source->labels, __ATOMIC_RELAXED);
        r = 0;
    } else {
        r = fat16_flow_mark(node, source->labels);
    }
    vnode_unref(node);
    return r == 0;
}

void flow_policy_init(void) {
    static const char* protected_paths[] = {
        "/etc", "/etc/flow.d", "/etc/flow.d/compiled.bin", "/etc/flow.d/sources.conf",
        "/etc/flow.d/tags.conf", "/etc/flow.d/default.policy", "/var", "/var/lib", "/var/lib/flow"
    };
    int store_error = fat16_flow_init();
    for (uint32_t i = 0; i < sizeof(protected_paths) / sizeof(protected_paths[0]); ++i)
        protect_path(protected_paths[i]);
    if (store_error != 0) {
        serial_printf("[flow] Persistent labels unavailable; labeled FAT writes fail closed\n");
        return;
    }

    vnode_t* file = NULL;
    if (vfs_resolve_path("/etc/flow.d/compiled.bin", "/", &file) != 0) goto fail;
    flow_config_header_t header;
    if (!read_exact(file, 0, &header, sizeof(header)) ||
        header.magic[0] != 'I' || header.magic[1] != 'F' || header.magic[2] != 'C' || header.magic[3] != '1' ||
        header.version != 1 || header.reserved || header.source_count > FLOW_MAX_SOURCES ||
        header.rule_count > FLOW_MAX_RULES) goto fail;
    uint32_t offset = sizeof(header);
    uint32_t rule_offset = offset + header.source_count * sizeof(flow_source_t);
    if (file->size != rule_offset + header.rule_count * sizeof(flow_rule_t)) goto fail;
    for (uint32_t i = 0; i < header.rule_count; ++i) {
        flow_rule_t* rule = &rules[i];
        if (!read_exact(file, rule_offset + i * sizeof(*rule), rule, sizeof(*rule)) ||
            !rule->match || rule->effect > FLOW_DENY || rule->kind > FLOW_SKILL || rule->reserved ||
            !rule->name[0] || !has_nul(rule->name, sizeof(rule->name)) ||
            (rule->declassify && rule->effect != FLOW_ALLOW)) goto fail;
    }
    for (uint32_t i = 0; i < header.source_count; ++i) {
        flow_source_t source;
        if (!read_exact(file, offset, &source, sizeof(source)) || !source.labels ||
            source.path[0] != '/' || !has_nul(source.path, sizeof(source.path)) || !mark_source(&source)) goto fail;
        offset += sizeof(source);
    }
    rule_count = header.rule_count;
    config_valid = 1;
    vnode_unref(file);
    serial_printf("[flow] Loaded %u source roots and %u policy rules\n", header.source_count, header.rule_count);
    return;

fail:
    if (file) vnode_unref(file);
    rule_count = 0;
    serial_printf("[flow] Invalid or missing configuration; conservative default policy active\n");
}

flow_decision_t flow_policy_check(flow_selector_t kind, const char* name, flow_labels_t labels) {
    if (!labels || !name) return FLOW_ALLOW;
    if (!config_valid) {
        if (kind == FLOW_CLASS && strcmp(name, "network") == 0)
            return (labels & FLOW_SECRET) ? FLOW_DENY : (labels & FLOW_UNTRUSTED) ? FLOW_REQUIRE_APPROVAL : FLOW_ALLOW;
        return (labels & (FLOW_SECRET | FLOW_UNTRUSTED)) ? FLOW_REQUIRE_APPROVAL : FLOW_ALLOW;
    }
    flow_decision_t decision = FLOW_ALLOW;
    for (uint32_t i = 0; i < rule_count; ++i) {
        const flow_rule_t* rule = &rules[i];
        if (rule->kind == kind && (rule->match & labels) && strcmp(rule->name, name) == 0 && rule->effect > decision)
            decision = (flow_decision_t)rule->effect;
    }
    return decision;
}

flow_labels_t flow_policy_declassify(flow_selector_t kind, const char* name, flow_labels_t labels) {
    flow_labels_t clear = 0;
    if (!config_valid || !name || flow_policy_check(kind, name, labels) != FLOW_ALLOW) return 0;
    for (uint32_t i = 0; i < rule_count; ++i) {
        const flow_rule_t* rule = &rules[i];
        if (rule->kind == kind && rule->effect == FLOW_ALLOW && (rule->match & labels) && strcmp(rule->name, name) == 0)
            clear |= rule->declassify;
    }
    return clear & labels;
}
