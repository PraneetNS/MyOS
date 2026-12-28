R='/root/swarm/agentic/'
def ed(p,*subs):
    s=open(R+p).read()
    for a,b in subs:
        assert s.count(a)==1,(p,a[:80],s.count(a))
        s=s.replace(a,b)
    open(R+p,'w').write(s)
ed('userland/agents.c',
('/* agents - see what every kernel agent may do and has used, and pause or end it */\n#include <stdbool.h>\n#include <kit.h>\n',
'''/* agents - see what every kernel agent may do and has used, and pause or end it. The second
 * list shows the standing agents that agentd runs, and lets the user approve them. */
#include <stdbool.h>
#include <signal.h>
#include <kit.h>
#include <intent.h>
#include <json.h>
'''),
('static bool s_ended = true; /* also list agents that have ended */\n','''static bool s_ended = true; /* also list agents that have ended */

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
'''),
('static void refresh(void) {\n','static void refresh(void) {\n    if (s_standing) refresh_standing();\n'),
('static void draw(kit_t* k) {\n','''static void draw_standing(kit_t* k, int m, int lw, int top, int bottom) {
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
'''),
('''    if (kit_switch(k, 150, 21, "Show ended", s_ended)) {''','''    if (kit_switch(k, 300, 21, "Standing", s_standing)) {
        s_standing = !s_standing;
        refresh();
    }
    if (!s_standing && kit_switch(k, 150, 21, "Show ended", s_ended)) {'''),
('''        agent_killswitch_toggle();
''','''        agent_killswitch_toggle();
    if (s_standing) {
        draw_standing(k, m, lw, top, bottom);
        return;
    }
'''),
('int main(void) {\n','int main(void) {\n    signal(SIGCHLD, SIG_IGN); /* see control() */\n'))
ed('tools/test_desktop.py',('''        # Closing the window ends its agent
''','''        # A standing agent: the app only asks, and the trusted dialog approves
        d.run("mkdir /home/agents; echo 'goal=do nothing' > /home/agents/idle.agent; echo 'every=1h' >> /home/agents/idle.agent; "
              "echo 'read=/home/data' >> /home/agents/idle.agent")
        d.act("agents", "Standing")
        d.until("standing agent listed", lambda: '"idle"' in d.tree("agents") and '"Approve"' in d.tree("agents"))
        d.shot("c3-standing")
        d.act("agents", "Approve")
        d.until("approval", lambda: "standing.approve" in d.run("intentctl approvals"))
        d.settle(0.8)
        d.shot("c4-standing-approval")
        check("needs approval" in d.run("agentd list"), "approved before the user agreed")
        d.click((sw - 460) // 2 + 215, (sh - 240) // 2 + 197)
        d.until("approved", lambda: "waiting" in d.run("agentd list") and '"Withdraw"' in d.tree("agents"))
        d.shot("c5-approved")

        # Closing the window ends its agent
'''))
