/*
 * assistant - chat with the computer in a window.
 *
 * The model's side is agentrun, a confined kernel agent, exactly as for the ask
 * command. This program only shows the conversation. Approvals appear in the
 * window manager's own dialog, which no agent can click.
 */
#include <signal.h>
#include <stdbool.h>
#include <sys/wait.h>
#include <errno.h>
#include <kit.h>
#include <agent.h>
#include "include/sysinfo.h"
#include "include/undo_client.h"

#define MAX_ITEMS 200
enum { USER, REPLY, ACTION, PROBLEM };

typedef struct {
    int kind;
    char* text;
} item_t;

static item_t s_items[MAX_ITEMS];
static int s_count, s_busy, s_agent, s_scroll, s_follow = 1;
static int s_to = -1, s_from = -1;   /* goals and status, see agentrun --session */
static int s_out = -1;               /* what agentrun prints */
static pid_t s_pid = -1;
static bool s_can_edit;
static int s_undo_agent, s_undo_owner; /* the run whose changes the undo button takes back */
static bool s_changed;                 /* it has changed files */
static char s_draft[1500];

static void add_item(int kind, const char* text) {
    if (s_count == MAX_ITEMS) {
        free(s_items[0].text);
        memmove(&s_items[0], &s_items[1], sizeof(item_t) * (MAX_ITEMS - 1));
        s_count--;
    }
    char* copy = strdup(text);
    if (!copy) return;
    s_items[s_count].kind = kind;
    s_items[s_count++].text = copy;
}

/* Reply text arrives line by line, so extend the last item of the same kind */
static void add_line(const char* line) {
    if (strncmp(line, "  > ", 4) == 0) {
        add_item(ACTION, line + 4);
        static const char* changing[] = { "fs.write", "fs.move", "fs.delete", "fs.mkdir", "agent.spawn" };
        for (size_t i = 0; i < sizeof(changing) / sizeof(changing[0]); i++)
            if (strncmp(line + 4, changing[i], strlen(changing[i])) == 0) s_changed = true;
        return;
    }
    if (strncmp(line, "    not done: ", 14) == 0) {
        add_item(PROBLEM, line + 4);
        return;
    }
    item_t* last = s_count ? &s_items[s_count - 1] : NULL;
    if (!last || last->kind != REPLY) {
        if (line[0]) add_item(REPLY, line);
        return;
    }
    size_t n = strlen(last->text);
    char* grown = realloc(last->text, n + strlen(line) + 2);
    if (!grown) return;
    last->text = grown;
    grown[n] = '\n';
    strcpy(grown + n + 1, line);
}

static void stop_agent(void) {
    if (s_agent > 0) agent_kill(s_agent);
    else if (s_pid > 0) kill(s_pid, SIGKILL);
    if (s_pid > 0) waitpid(s_pid, NULL, 0);
    if (s_to >= 0) close(s_to);
    if (s_from >= 0) close(s_from);
    if (s_out >= 0) close(s_out);
    s_to = s_from = s_out = -1;
    s_pid = -1;
    s_agent = s_busy = 0;
}

static void on_signal(int sig) {
    if (s_agent > 0) agent_kill(s_agent);
    _exit(128 + sig);
}

static bool start_agent(void) {
    int to[2], from[2], out[2];
    if (pipe(to) != 0 || pipe(from) != 0 || pipe(out) != 0) return false;
    s_pid = fork();
    if (s_pid == 0) {
        char in_s[12], out_s[12];
        dup2(out[1], 1);
        dup2(out[1], 2);
        for (int fd = 3; fd < 64; fd++) if (fd != to[0] && fd != from[1]) close(fd);
        snprintf(in_s, sizeof(in_s), "%d", to[0]);
        snprintf(out_s, sizeof(out_s), "%d", from[1]);
        execl("/bin/agentrun.elf", "agentrun", "assistant", "--session", in_s, out_s, "--tokens", "200000",
              "--fs-read", "/home", "--fs-read", "/proc", "--fs-read", "/share", "--fs-read", "/tmp",
              "--fs-write", s_can_edit ? "/home" : "/home/out",
              "--bus-call", "fs.", "--bus-call", "sys.", "--bus-call", "mem.", "--bus-call", "app.", "--helpers", (char*)NULL);
        _exit(127);
    }
    close(to[0]);
    close(from[1]);
    close(out[1]);
    s_to = to[1];
    s_from = from[0];
    s_out = out[0];
    fcntl(s_from, F_SETFL, O_NONBLOCK);
    fcntl(s_out, F_SETFL, O_NONBLOCK);
    kit_watch(s_out);
    return s_pid > 0;
}

static void send_question(void) {
    size_t n = strlen(s_draft);
    while (n > 0 && s_draft[n - 1] == ' ') s_draft[--n] = '\0';
    if (n == 0 || s_busy) return;
    if (s_pid <= 0 && !start_agent()) {
        add_item(PROBLEM, "The assistant could not start.");
        return;
    }
    add_item(USER, s_draft);
    s_draft[n] = '\n';
    if (write(s_to, s_draft, n + 1) != (ssize_t)n + 1) {
        add_item(PROBLEM, "The assistant stopped. Ask again to restart it.");
        stop_agent();
    } else {
        s_busy = 1;
        s_follow = 1;
    }
    s_draft[0] = '\0';
}

/* Returns 1 when something new arrived */
static int read_agent(void) {
    static char line[8192], status[64];
    static size_t len, slen;
    int news = 0;
    char buf[1024];
    ssize_t n;
    if (s_pid <= 0) {
        len = slen = 0;
        return 0;
    }
    /* Read the status before the text: the text of a finished answer is then complete */
    bool done = false, gone = false;
    while ((n = read(s_from, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] != '\n') {
                if (slen + 1 < sizeof(status)) status[slen++] = buf[i];
                continue;
            }
            status[slen] = '\0';
            slen = 0;
            if (status[0] == 'A') {
                s_agent = s_undo_agent = atoi(status + 2);
                s_undo_owner = (int)s_pid; /* agentrun creates its own kernel agent */
                s_changed = false;
            } else {
                done = true;
            }
        }
    }
    if (n == 0) gone = true;
    while ((n = read(s_out, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] != '\n' && len + 1 < sizeof(line)) {
                line[len++] = buf[i];
                continue;
            }
            line[len] = '\0';
            len = 0;
            add_line(line);
            news = 1;
        }
    }
    if (done) {
        s_busy = 0;
        news = 1;
    }
    if (gone) {
        add_item(PROBLEM, "The assistant stopped. Ask again to restart it.");
        stop_agent();
        news = 1;
    }
    return news;
}

static void undo_line(const undo_item_t* it, bool ok, const char* text, void* arg) {
    (void)arg;
    char line[700];
    if (ok) snprintf(line, sizeof(line), "Undone: %s %s", it->change, it->path);
    else snprintf(line, sizeof(line), "Not undone: %s %s (%.300s)", it->change, it->path, text);
    add_item(ok ? ACTION : PROBLEM, line);
}

/* Take back what this session and its helpers did to files, except where the user has worked since */
static void undo_changes(void) {
    char what[64], err[256] = "The system is not ready.";
    int done = 0, bus = intent_connect();
    snprintf(what, sizeof(what), "\"agent\":%d,\"owner\":%d", s_undo_agent, s_undo_owner);
    int failed = bus < 0 ? -1 : undo_all(bus, what, false, &done, undo_line, NULL, err, sizeof(err));
    if (bus >= 0) intent_close(bus);
    if (failed < 0) add_item(PROBLEM, err);
    else if (done + failed == 0) add_item(ACTION, "There is nothing to undo.");
    if (failed > 0) add_item(PROBLEM, "Files that changed since were left alone. To undo those too, run: undoctl undo last --force");
    s_changed = false;
    s_follow = 1;
}

static int draw_item(kit_t* k, const item_t* it, int x, int y, int w, int draw) {
    if (it->kind == USER) {
        int tw = kit_text_width(KIT_BODY, it->text), bw = tw + 28 > w * 3 / 4 ? w * 3 / 4 : tw + 28;
        int h = kit_paragraph(k, 0, 0, bw - 26, KIT_BODY, 0, it->text, 0) + 18;
        if (draw) {
            gfx_fill_round_rect(k->s, x + w - bw, y, bw, h, 12, 0xFF33488F);
            kit_paragraph(k, x + w - bw + 14, y + 9, bw - 26, KIT_BODY, 0xFFFFFFFF, it->text, 1);
        }
        return h + 14;
    }
    if (it->kind == REPLY) return kit_paragraph(k, x, y, w, KIT_BODY, KIT_TEXT, it->text, draw) + 14;
    if (draw) {
        uint32_t c = it->kind == ACTION ? KIT_MUTED : 0xFFFF9A9D;
        gfx_fill_round_rect(k->s, x, y, w, 26, 7, KIT_CARD);
        kit_text(k, x + 10, y + 5, KIT_SMALL, it->kind == ACTION ? KIT_OK : KIT_BAD, it->kind == ACTION ? "\u2699" : "\u2717");
        kit_text_fit(k, x + 30, y + 5, w - 40, KIT_SMALL, c, it->text);
    }
    return 32;
}

static void draw(kit_t* k) {
    int m = 20, w = k->w - 2 * m, top = 54, bottom = k->h - 66;
    kit_text(k, m, 17, KIT_BOLD, KIT_TEXT, "Assistant");
    char info[64];
    if (s_agent > 0) snprintf(info, sizeof(info), "Agent %d, %d tokens left", s_agent, agent_tokens_left(s_agent));
    else snprintf(info, sizeof(info), "Runs in a sandbox");
    kit_text(k, m + 90, 18, KIT_SMALL, KIT_MUTED, info);
    if (kit_switch(k, k->w - 196 - m, 14, "May edit /home", s_can_edit)) {
        s_can_edit = !s_can_edit;
        /* Rights are fixed when a kernel agent starts, so the change needs a new one */
        if (s_pid > 0) {
            stop_agent();
            add_item(ACTION, "New session with changed rights. Earlier messages are not remembered.");
        }
    }
    gfx_fill_rect(k->s, 0, top - 4, k->w, 1, KIT_LINE);

    int total = 0;
    for (int i = 0; i < s_count; i++) total += draw_item(k, &s_items[i], 0, 0, w, 0);
    if (s_busy) total += 26;
    bool can_undo = s_changed && !s_busy;
    if (can_undo) total += 42;
    int view = bottom - top, most = total + 10 > view ? total + 10 - view : 0;
    if (k->wheel > 0) s_follow = 0;
    if (s_follow) s_scroll = most;
    s_scroll = kit_scroll(k, 0, top, k->w, view, total + 10, s_scroll);
    if (s_scroll >= most) s_follow = 1;
    int y = top + 10 - s_scroll;
    for (int i = 0; i < s_count; i++) y += draw_item(k, &s_items[i], m, y, w, 1);
    if (s_busy) kit_text(k, m, y, KIT_SMALL, KIT_MUTED, "Working...");
    if (can_undo && kit_button(k, m, y, 130, 32, "Undo changes", KIT_PLAIN)) {
        undo_changes();
        kit_redraw(k);
    }
    kit_scroll_end(k);
    if (s_count == 0) {
        kit_text(k, m, top + 30, KIT_TITLE, KIT_TEXT, "What can I do for you?");
        kit_paragraph(k, m, top + 66, w, KIT_BODY, KIT_MUTED,
                      "I can look at your files, processes and memory, write files, and open apps. "
                      "Every step is shown here. Deleting a file always needs your approval.", 1);
    }

    int by = k->h - 54;
    int enter = kit_input(k, m, by, w - 96, 40, s_draft, sizeof(s_draft) - 1, "Message");
    if (s_busy) {
        if (kit_button(k, k->w - m - 86, by, 86, 40, "Stop", KIT_DANGER)) {
            stop_agent();
            add_item(PROBLEM, "Stopped.");
        }
    } else if (kit_button(k, k->w - m - 86, by, 86, 40, "Send", KIT_PRIMARY) || enter) {
        send_question();
        kit_redraw(k);
    }
}

int main(int argc, char** argv) {
    kit_t* k = kit_open("Assistant", 620, 540, 0);
    if (!k) return 1;
    win_set_min_max_size(k->win, 420, 320, 0, 0);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    if (argc > 1) {
        snprintf(s_draft, sizeof(s_draft) - 1, "%s", argv[1]);
        send_question();
    }
    while (kit_wait(s_busy ? 200 : 1000)) {
        if (read_agent()) kit_redraw(k);
        if (!kit_begin(k)) continue;
        draw(k);
        kit_end(k);
    }
    stop_agent();
    return 0;
}
