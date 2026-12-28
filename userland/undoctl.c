/*
 * undoctl - see and take back what agents did to files.
 *
 *   undoctl list [agent id]              all recorded changes, or those of one agent
 *   undoctl undo <agent id|last> [--force]
 *   undoctl clear
 *
 * An agent's id covers its helpers too. A file that has changed since is left alone unless
 * --force is given, and then the newer version is recorded so that it can be brought back.
 */
#include <stdlib.h>
#include "include/undo_client.h"

static void report(const undo_item_t* it, bool ok, const char* text, void* arg) {
    (void)arg;
    if (ok) printf("undone: %s %s%s%s\n", it->change, it->path, it->to[0] ? " to " : "", it->to);
    else printf("not undone: %s %s (%s)\n", it->change, it->path, text);
    fflush(stdout);
}

static int usage(void) {
    printf("Usage: undoctl list [agent id] | undo <agent id|last> [--force] | clear\n");
    return 2;
}

int main(int argc, char** argv) {
    static undo_item_t items[64];
    static char err[1024];
    char what[40] = "";
    bool force = false;
    const char *cmd = argc > 1 ? argv[1] : "", *who = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--force") == 0) force = true;
        else if (!who) who = argv[i];
        else return usage();
    }
    if (who && strcmp(who, "last") != 0) {
        if (atoi(who) <= 0) return usage();
        snprintf(what, sizeof(what), "\"agent\":%d", atoi(who));
    }
    bool list = strcmp(cmd, "list") == 0, undo = strcmp(cmd, "undo") == 0, clear = strcmp(cmd, "clear") == 0;
    if ((!list && !undo && !clear) || (undo && !who)) return usage();
    int bus = intent_connect();
    if (bus < 0) {
        fprintf(stderr, "undoctl: the intent bus is not running\n");
        return 1;
    }
    if (clear) {
        int rc = intent_call(bus, "undo.clear", "{}", err, sizeof(err), 40000);
        printf(rc == 0 ? "All recorded changes are forgotten.\n" : "undoctl: %s\n", err);
        return rc != 0;
    }
    if (list) {
        if (!who) snprintf(what, sizeof(what), "\"all\":true");
        int before = 0, total = 0, n = 0;
        bool more = true;
        while (more && (n = undo_page(bus, what, before, items, 64, &more, err, sizeof(err))) > 0) {
            for (int i = 0; i < n; i++)
                printf("%5d  %s  %s (%d)  %-7s %s%s%s%s%s\n", items[i].id, items[i].when, items[i].name, items[i].agent,
                       items[i].change, items[i].path, items[i].to[0] ? " to " : "", items[i].to,
                       strcmp(items[i].state, "done") == 0 ? "" : "  ", strcmp(items[i].state, "done") == 0 ? "" : items[i].state);
            total += n;
            before = items[n - 1].id;
        }
        if (n < 0) fprintf(stderr, "undoctl: %s\n", err);
        else if (total == 0) printf("No recorded changes.\n");
        return n < 0;
    }
    int done = 0, failed = undo_all(bus, what, force, &done, report, NULL, err, sizeof(err));
    if (failed < 0) {
        fprintf(stderr, "undoctl: %s\n", err);
        return 1;
    }
    if (done + failed == 0) printf("Nothing to undo.\n");
    else printf("%d undone, %d not undone%s\n", done, failed, failed && !force ? ". To replace newer versions, add --force" : "");
    return failed != 0;
}
