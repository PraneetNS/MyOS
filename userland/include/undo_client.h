/* undo_client.h - take back an agent's changes through skilld. For programs of the user. */
#ifndef MYOS_UNDO_CLIENT_H
#define MYOS_UNDO_CLIENT_H

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <intent.h>
#include <json.h>

typedef struct {
    int id;
    int agent;
    bool can_undo;
    char name[32], change[16], state[16], when[24];
    char path[256], to[256];
} undo_item_t;

/* Called for each change with ok and a message, newest first */
typedef void (*undo_report_t)(const undo_item_t* it, bool ok, const char* text, void* arg);

static inline void undo_copy(char* out, size_t cap, const json_val_t* v, const char* key) {
    const char* s = json_obj_get_str(v, key);
    size_t n = 0;
    /* A model chose these names: no control codes for the terminal */
    for (; s && *s && n + 1 < cap; s++) out[n++] = (unsigned char)*s >= 0x20 && *s != 0x7F ? *s : '?';
    out[n] = '\0';
}

/* One page of changes, older than `before` (0: from the newest). Returns the count, or -1 with
 * a message in err. what is "" for the last agent, "\"all\":true" or "\"agent\":7". */
static inline int undo_page(int bus, const char* what, int before, undo_item_t* items, int max, bool* more,
                            char* err, size_t err_cap) {
    static char out[INTENT_MAX_MSG_LEN];
    static json_doc_t doc;
    char args[96];
    int n = 0;
    snprintf(args, sizeof(args), "{\"before\":%d%s%s}", before, what[0] ? "," : "", what);
    if (intent_call(bus, "undo.list", args, out, sizeof(out), 5000) != 0 || json_parse(&doc, out, strlen(out)) != JSON_ERR_OK) {
        snprintf(err, err_cap, "%s", out);
        return -1;
    }
    *more = false;
    json_obj_get_bool(doc.root, "more", more);
    const json_val_t* arr = json_obj_get_arr(doc.root, "changes");
    for (const json_val_t* v = arr ? arr->u.arr.head : NULL; v; v = v->next) {
        if (n == max) {
            *more = true;
            break;
        }
        undo_item_t* it = &items[n++];
        memset(it, 0, sizeof(*it));
        json_obj_get_int(v, "id", &it->id);
        json_obj_get_int(v, "agent", &it->agent);
        json_obj_get_bool(v, "can_undo", &it->can_undo);
        undo_copy(it->name, sizeof(it->name), v, "name");
        undo_copy(it->change, sizeof(it->change), v, "change");
        undo_copy(it->state, sizeof(it->state), v, "state");
        undo_copy(it->when, sizeof(it->when), v, "time");
        undo_copy(it->path, sizeof(it->path), v, "path");
        undo_copy(it->to, sizeof(it->to), v, "to");
    }
    return n;
}

/* Undo everything that `what` selects, newest first. Returns how many could not be undone,
 * or -1 with a message in err. *done counts the ones that were. */
static inline int undo_all(int bus, const char* what, bool force, int* done, undo_report_t report, void* arg,
                           char* err, size_t err_cap) {
    static undo_item_t items[64];
    static char out[1024];
    int before = 0, failed = 0, n;
    bool more = true;
    char args[64], fixed[40];
    *done = 0;
    while (more) {
        n = undo_page(bus, what, before, items, 64, &more, err, err_cap);
        if (n < 0) return -1;
        if (n == 0) break;
        /* "The last agent" must stay the same one while its changes disappear from the list */
        if (!what[0]) {
            snprintf(fixed, sizeof(fixed), "\"like\":%d", items[0].id);
            what = fixed;
        }
        for (int i = 0; i < n; i++) {
            snprintf(args, sizeof(args), "{\"id\":%d,\"force\":%s}", items[i].id, force ? "true" : "false");
            bool ok = intent_call(bus, "undo.apply", args, out, sizeof(out), 20000) == 0;
            if (ok) (*done)++;
            else failed++;
            report(&items[i], ok, out, arg);
            before = items[i].id;
            usleep(25000); /* the bus allows 50 calls a second */
        }
    }
    return failed;
}

#endif
