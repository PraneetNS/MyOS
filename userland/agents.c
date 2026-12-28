/* agents - see what every kernel agent may do and has used, and pause or end it. The second
 * list shows the standing agents that agentd runs, and lets the user approve them. */
#include <stdbool.h>
#include <signal.h>
#include <kit.h>
#include <intent.h>
#include <json.h>
#include "include/sysinfo.h"

static agent_info_t s_list[MAX_AGENTS];
static int s_count, s_sel, s_scroll;
static bool s_ended = true; /* also list agents that have ended */

typedef struct {
    char name[24], state[16], hash[65], when[96], read[600], write[600], goal[2000], last[96], error[96];
    int tokens, used;
} file_t;

static file_t s_files[16];
static int s_num_files, s_file_sel;
static bool s_standing;     /* show standing agents */
static bool s_no_daemon;

static void get(const json_val_t* v, const char* key, char* out, size_t cap) {
    const char* s = json_obj_get_str(v, key);
    snprintf(out, cap, "%s", s ? s : "");
}

static void refresh_standing(void) {
    static char out[INTENT_MAX_MSG_LEN];
    static json_doc_t doc;
    int bus = intent_connect();
    s_no_daemon = bus < 0 || intent_call(bus, "standing.list", "{}", out, sizeof(out), 2000) != 0 ||
                  json_parse(&doc, out, strlen(out)) != JSON_ERR_OK;
    if (bus >= 0) intent_close(bus);
    s_num_files = 0;
    if (s_no_daemon) return;
    const json_val_t* arr = json_obj_get_arr(doc.root, "agents");
    for (const json_val_t* v = arr ? arr->u.arr.head : NULL; v && s_num_files < 16; v = v->next) {
        file_t* f = &s_files[s_num_files++];
        memset(f, 0, sizeof(*f));
        get(v, "name", f->name, sizeof(f->name));
        get(v, "state", f->state, sizeof(f->state));
        get(v, "sha256", f->hash, sizeof(f->hash));
        get(v, "when", f->when, sizeof(f->when));
        get(v, "read", f->read, sizeof(f->read));
        get(v, "write", f->write, sizeof(f->write));
        get(v, "goal", f->goal, sizeof(f->goal));
        get(v, "last", f->last, sizeof(f->last));
        get(v, "error", f->error, sizeof(f->error));
        json_obj_get_int(v, "tokens", &f->tokens);
        json_obj_get_int(v, "used", &f->used);
    }
}

/* In a child process, because an approval waits for the user. This only asks for it: the
 * decision is made in the window manager's own dialog, where no program can click. */
static void control(const char* skill, const file_t* f) {
    if (fork() != 0) return;
    static char args[4096], out[1024];
    json_buf_t jb;
    char tokens[16];
    const char* pairs[][2] = { { "name", f->name }, { "may change", f->write }, { "may read", f->read }, { "tokens a day", tokens },
                               { "when", f->when }, { "goal", f->goal }, { "sha256", f->hash } };
    snprintf(tokens, sizeof(tokens), "%d", f->tokens);
    json_buf_init(&jb, args, sizeof(args));
    json_buf_obj_start(&jb);
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        json_buf_obj_key(&jb, pairs[i][0]);
        json_buf_append_str(&jb, pairs[i][1]);
    }
    json_buf_obj_end(&jb);
    int bus = intent_connect();
    if (bus >= 0 && !jb.error) intent_call(bus, skill, args, out, sizeof(out), 35000);
    _exit(0);
}

static bool live(const agent_info_t* a) {
    return a->state != AGENT_STATE_KILLED && a->usage.procs_count > 0;
}

static void refresh(void) {
    if (s_standing) refresh_standing();
    s_count = 0;
    for (int pass = 0; pass < 2; pass++) /* running ones first */
        for (int id = 1; id <= MAX_AGENTS; id++) {
            agent_info_t a;
            if (agent_info(id, &a) != 0 || a.state == AGENT_STATE_UNUSED) continue;
            if (live(&a) == (pass == 0) && (pass == 0 || s_ended)) s_list[s_count++] = a;
        }
}

static const char* state_name(const agent_info_t* a) {
    if (a->state == AGENT_STATE_SUSPENDED) return "Paused";
    return live(a) ? "Running" : "Ended";
}

static uint32_t state_color(const agent_info_t* a) {
    return a->state == AGENT_STATE_SUSPENDED ? KIT_WARN : live(a) ? KIT_OK : 0xFF5B6785;
}

static void join(char* out, size_t cap, const agent_path_rule_t* r, uint32_t n) {
    size_t pos = 0;
    snprintf(out, cap, "nothing");
    for (uint32_t i = 0; i < n && i < MAX_PATH_RULES && pos < cap; i++)
        pos += (size_t)snprintf(out + pos, cap - pos, "%s%s", i ? ", " : "", r[i].prefix);
}

static int fact(kit_t* k, int x, int y, int w, const char* label, const char* value) {
    kit_text(k, x, y, KIT_SMALL, KIT_MUTED, label);
    return y + (kit_paragraph(k, x + 110, y, w - 110, KIT_SMALL, KIT_TEXT, value, 1)) + 7;
}

static void detail(kit_t* k, const agent_info_t* a, int x, int y, int w, int h) {
    static char t[MAX_PATH_RULES * MAX_PATH_PREFIX_LEN + 32];
    kit_card(k, x, y, w, h);
    x += 18;
    w -= 36;
    kit_text_fit(k, x, y + 14, w - 110, KIT_TITLE, KIT_TEXT, a->name);
    gfx_fill_circle(k->s, x + w - 82, y + 28, 4, state_color(a));
    kit_text(k, x + w - 70, y + 20, KIT_SMALL, KIT_MUTED, state_name(a));
    y += 52;
    if (a->budget.max_tokens > 0) {
        snprintf(t, sizeof(t), "%u of %u tokens used", (unsigned)a->usage.tokens_used, (unsigned)a->budget.max_tokens);
        kit_text(k, x, y, KIT_SMALL, KIT_MUTED, t);
        kit_meter(k, x, y + 22, w, 6, (int)((uint64_t)a->usage.tokens_used * 100 / a->budget.max_tokens), KIT_ACCENT);
        y += 42;
    }
    const agent_caps_t* c = &a->caps;
    join(t, sizeof(t), c->fs_read, c->mask & CAP_FS_READ ? c->num_fs_read : 0);
    y = fact(k, x, y, w, "May read", t);
    join(t, sizeof(t), c->fs_write, c->mask & CAP_FS_WRITE ? c->num_fs_write : 0);
    y = fact(k, x, y, w, "May change", t);
    join(t, sizeof(t), c->bus_call, c->mask & CAP_BUS_CALL ? c->num_bus_call : 0);
    y = fact(k, x, y, w, "May call", t);
    y = fact(k, x, y, w, "Network", c->mask & CAP_NET_RAW_INET ? "direct" : c->mask & CAP_NET_HTTP ? "listed sites only" : "off");
    snprintf(t, sizeof(t), "%u processes, %u KB, %u.%02u s of CPU", (unsigned)a->usage.procs_count,
             (unsigned)a->usage.mem_pages * 4, (unsigned)a->usage.cpu_ticks / 100, (unsigned)a->usage.cpu_ticks % 100);
    fact(k, x, y, w, "Uses", t);
}

static void draw_standing(kit_t* k, int m, int lw, int top, int bottom) {
    if (s_num_files == 0) {
        kit_paragraph(k, m, top + 20, k->w - 2 * m, KIT_BODY, KIT_MUTED,
                      s_no_daemon ? "The agent service is not running."
                                  : "No standing agents. Describe one in a file /home/agents/<name>.agent: "
                                    "goal=, then every=, at= or on=, then read=, write= and tokens=.", 1);
        return;
    }
    if (s_file_sel >= s_num_files) s_file_sel = 0;
    for (int i = 0; i < s_num_files; i++) {
        const file_t* f = &s_files[i];
        int y = top + i * 54, over;
        if (y + 48 > bottom) break;
        if (kit_area(k, m, y, lw - 10, 48, "listitem", f->name, &over)) s_file_sel = i;
        gfx_fill_round_rect(k->s, m, y, lw - 10, 48, 9, i == s_file_sel ? 0xFF2F4278 : over ? KIT_RAISED : KIT_CARD);
        gfx_fill_circle(k->s, m + 16, y + 24, 4, f->error[0] ? KIT_BAD : f->state[0] == 'n' ? KIT_WARN : KIT_OK);
        kit_text_fit(k, m + 32, y + 7, lw - 56, KIT_BODY, KIT_TEXT, f->name);
        kit_text(k, m + 32, y + 27, KIT_SMALL, KIT_MUTED, f->state);
    }
    const file_t* f = &s_files[s_file_sel];
    int x = m + lw + 8, w = k->w - x - m, y = top + 52;
    char t[64];
    kit_card(k, x, top, w, bottom - top - 50);
    kit_text_fit(k, x + 18, top + 14, w - 36, KIT_TITLE, KIT_TEXT, f->name);
    if (f->error[0]) {
        kit_paragraph(k, x + 18, y, w - 36, KIT_BODY, KIT_BAD, f->error, 1);
        return;
    }
    snprintf(t, sizeof(t), "%d of %d used today", f->used, f->tokens);
    y = fact(k, x + 18, y, w - 36, "Runs", f->when);
    y = fact(k, x + 18, y, w - 36, "May read", f->read);
    y = fact(k, x + 18, y, w - 36, "May change", f->write);
    y = fact(k, x + 18, y, w - 36, "Tokens", t);
    y = fact(k, x + 18, y, w - 36, "Last run", f->last[0] ? f->last : "never");
    /* The goal comes last because it can be long */
    kit_scroll(k, x, y, w, bottom - 58 - y > 0 ? bottom - 58 - y : 1, 1, 0);
    fact(k, x + 18, y, w - 36, "Goal", f->goal);
    kit_scroll_end(k);
    if (f->state[0] == 'n') {
        if (kit_button(k, x, bottom - 38, 120, 38, "Approve", KIT_PRIMARY)) control("standing.approve", f);
        kit_text(k, x + 134, bottom - 28, KIT_SMALL, KIT_MUTED, "It will then work without asking you.");
        return;
    }
    if (kit_button(k, x, bottom - 38, 120, 38, "Run now", KIT_PLAIN)) control("standing.run", f);
    if (kit_button(k, x + 130, bottom - 38, 120, 38, "Withdraw", KIT_DANGER)) control("standing.deny", f);
}

static void draw(kit_t* k) {
    int m = 18, lw = 220, top = 62, bottom = k->h - 18;
    bool stopped = agent_killswitch_state() != 0;
    kit_text(k, m, 20, KIT_TITLE, KIT_TEXT, "Agents");
    if (kit_switch(k, 300, 21, "Standing", s_standing)) {
        s_standing = !s_standing;
        refresh();
    }
    if (!s_standing && kit_switch(k, 150, 21, "Show ended", s_ended)) {
        s_ended = !s_ended;
        refresh();
    }
    if (kit_button(k, k->w - m - 160, 14, 160, 36, stopped ? "Resume all agents" : "Stop all agents", stopped ? KIT_PRIMARY : KIT_DANGER))
        agent_killswitch_toggle();
    if (s_standing) {
        draw_standing(k, m, lw, top, bottom);
        return;
    }
    if (s_count == 0) {
        kit_paragraph(k, m, top + 20, k->w - 2 * m, KIT_BODY, KIT_MUTED,
                      "No agents. Ask the assistant something, or start one in a terminal with agentrun.", 1);
        return;
    }
    const agent_info_t* sel = NULL;
    for (int i = 0; i < s_count; i++) if (s_list[i].id == s_sel) sel = &s_list[i];
    if (!sel) {
        sel = &s_list[0];
        s_sel = sel->id;
    }
    s_scroll = kit_scroll(k, m, top, lw, bottom - top, s_count * 54, s_scroll);
    for (int i = 0; i < s_count; i++) {
        const agent_info_t* a = &s_list[i];
        int y = top + i * 54 - s_scroll, over;
        char t[64];
        if (y + 54 <= top || y >= bottom) continue;
        snprintf(t, sizeof(t), "%s (%d)", a->name, a->id);
        if (kit_area(k, m, y, lw - 10, 48, "listitem", t, &over)) s_sel = a->id;
        gfx_fill_round_rect(k->s, m, y, lw - 10, 48, 9, a->id == s_sel ? 0xFF2F4278 : over ? KIT_RAISED : KIT_CARD);
        gfx_fill_circle(k->s, m + 16, y + 24, 4, state_color(a));
        kit_text_fit(k, m + 32, y + 7, lw - 56, KIT_BODY, KIT_TEXT, a->name);
        snprintf(t, sizeof(t), "ID %d, %s", a->id, state_name(a));
        kit_text(k, m + 32, y + 27, KIT_SMALL, KIT_MUTED, t);
    }
    kit_scroll_end(k);
    int dx = m + lw + 8, dw = k->w - dx - m;
    detail(k, sel, dx, top, dw, bottom - top - 50);
    if (!live(sel)) return;
    bool paused = sel->state == AGENT_STATE_SUSPENDED;
    if (kit_button(k, dx, bottom - 38, 120, 38, paused ? "Resume" : "Pause", KIT_PLAIN)) {
        if (paused) agent_resume(sel->id);
        else agent_suspend(sel->id);
        refresh();
    }
    if (kit_button(k, dx + 130, bottom - 38, 120, 38, "End", KIT_DANGER)) {
        agent_kill(sel->id);
        refresh();
    }
}

int main(void) {
    signal(SIGCHLD, SIG_IGN); /* see control() */
    kit_t* k = kit_open("Agents", 740, 500, 0);
    if (!k) return 1;
    win_set_min_max_size(k->win, 640, 400, 0, 0);
    time_t last = 0;
    while (kit_wait(1000)) {
        if (time(NULL) != last) {
            last = time(NULL);
            refresh();
            kit_redraw(k);
        }
        if (!kit_begin(k)) continue;
        draw(k);
        kit_end(k);
    }
    return 0;
}
