/*
 * desktop - the MyOS desktop shell: home screen, top bar, dock, app launcher.
 * startdesktop runs it together with the window manager.
 */
#include <ctype.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <kit.h>
#include <intent.h>
#include <json.h>
#include "include/apps.h"
#include "include/sysinfo.h"

#define BAR_H  36
#define DOCK_H 68
#define MAX_WINS 32
#define ACTIVITY 6

typedef struct {
    unsigned id;
    char title[128];
    char app[64];
    int focused, minimized;
} wininfo_t;

static kit_t *s_home, *s_bar, *s_dock, *s_launcher, *s_power;
static app_t s_apps[APPS_MAX];
static int s_num_apps;
static wininfo_t s_wins[MAX_WINS];
static int s_num_wins;
static char s_activity[ACTIVITY][96];
static int s_num_activity;
static int s_cpu, s_agents, s_model = -1; /* -1 unknown, 0 none, 1 host, 2 local */
static long s_mem_total, s_mem_free, s_tokens;
static char s_question[400], s_search[64], s_notice[96];

/* ---- window manager control socket -------------------------------------- */

/* One command per connection: the window manager answers and closes it */
static bool wm_command(const char* cmd, char* reply, size_t cap) {
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, "/run/wm.sock");
    reply[0] = '\0';
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    size_t got = 0, len = strlen(cmd);
    bool ok = connect(fd, (struct sockaddr*)&a, sizeof(a)) == 0 && write(fd, cmd, len) == (ssize_t)len;
    while (ok && got + 1 < cap) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 500) <= 0) ok = false;
        ssize_t n = ok ? read(fd, reply + got, cap - 1 - got) : 0;
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    reply[got] = '\0';
    return ok && got > 0;
}

static void wm_window(const char* verb, unsigned id) {
    char cmd[48], reply[128];
    snprintf(cmd, sizeof(cmd), "%s %u\n", verb, id);
    wm_command(cmd, reply, sizeof(reply));
}

static void load_windows(void) {
    static char text[64 * 320];
    static wininfo_t next[MAX_WINS];
    int n = 0;
    memset(next, 0, sizeof(next));
    if (!wm_command("LIST\n", text, sizeof(text))) return;
    for (char* line = strtok(text, "\n"); line && n < MAX_WINS; line = strtok(NULL, "\n")) {
        wininfo_t* w = &next[n];
        char state[32];
        int pid, x, y, focus;
        unsigned agent, ww, hh;
        /* The title is free text, so read the fixed part from its end */
        char* tail = NULL;
        for (char* p = line; (p = strstr(p, "\" APP \"")); p++) tail = p;
        int at = 0;
        if (!tail || sscanf(line, "ID %u PID %d TITLE \"%n", &w->id, &pid, &at) != 2 || at == 0 || line + at > tail) continue;
        snprintf(w->title, sizeof(w->title), "%.*s", (int)(tail - (line + at)), line + at);
        if (sscanf(tail, "\" APP \"%63[^\"]\" AGENT %u X %d Y %d W %u H %u STATE %31s FOCUS %d",
                   w->app, &agent, &x, &y, &ww, &hh, state, &focus) != 8) continue;
        if (strcmp(w->app, "desktop") == 0) continue;
        w->focused = focus;
        w->minimized = strcmp(state, "minimized") == 0;
        n++;
    }
    if (n != s_num_wins || memcmp(next, s_wins, sizeof(next)) != 0) {
        memcpy(s_wins, next, sizeof(next));
        s_num_wins = n;
        kit_redraw(s_dock);
        kit_redraw(s_bar);
    }
}

/* ---- live data ----------------------------------------------------------- */

/* model.status can take a second, so a helper process asks and reports one character */
static int start_model_watch(void) {
    int p[2];
    if (pipe(p) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        for (int fd = 3; fd < 64; fd++) if (fd != p[1]) close(fd);
        signal(SIGPIPE, SIG_DFL);
        for (;;) {
            char res[2048], c = '0';
            static json_doc_t doc;
            int bus = intent_connect();
            if (bus >= 0 && intent_call(bus, "model.status", "{}", res, sizeof(res), 5000) == 0 &&
                json_parse(&doc, res, strlen(res)) == JSON_ERR_OK) {
                const json_val_t* b = json_obj_get_obj(doc.root, "backends");
                bool host = false, llama = false;
                json_obj_get_bool(b, "host", &host);
                json_obj_get_bool(b, "llama", &llama);
                c = host ? '1' : (llama ? '2' : '0');
            }
            intent_close(bus);
            if (write(p[1], &c, 1) != 1) _exit(0);
            sleep(8);
        }
    }
    close(p[1]);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    return p[0];
}

/* The newest audit entries, in words */
static void load_activity(void) {
    static char log[131072]; /* all of it: the newest entries come last */
    int n = si_read("/proc/agents/log", log, sizeof(log));
    s_num_activity = 0;
    char* end = log + (n > 0 ? n : 0);
    while (end > log && s_num_activity < ACTIVITY) {
        *end = '\0';
        char* line = end;
        while (line > log && line[-1] != '\n') line--;
        end = line > log ? line - 1 : log;
        char* d = strstr(line, "detail=\"");
        char* t = strstr(line, "type=");
        if (!d || !t) continue;
        d += 8;
        d[strcspn(d, "\"")] = '\0';
        char* out = s_activity[s_num_activity];
        size_t cap = sizeof(s_activity[0]);
        char skill[64];
        unsigned caller = 0, prov = 0;
        int rc = 0, type = atoi(t + 5);
        if (type == 10 && sscanf(d, "c:%u p:%u %63s rc:%d", &caller, &prov, skill, &rc) == 4) {
            if (caller == 0 || strncmp(skill, "model.", 6) == 0) continue; /* the person or background work */
            snprintf(out, cap, "%s Agent %u used %s", rc == 0 ? "\u2713" : "\u2717", caller, skill);
        } else if (type == 2 || type == 11 || type == 20) {
            snprintf(out, cap, "\u2717 Blocked: %s", d);
        } else if (type == 12) {
            snprintf(out, cap, "\u25CF Approval %s", d + strcspn(d, " "));
        } else if (type == 4) {
            snprintf(out, cap, "\u25B8 Started agent %s", d);
        } else if (type == 13) {
            snprintf(out, cap, "\u25A0 Emergency stop: %s", d);
        } else {
            continue;
        }
        s_num_activity++;
    }
}

static void start_program(const char* path, const char* arg) {
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        if (fork() != 0) _exit(0);
        for (int fd = 3; fd < 64; fd++) close(fd);
        signal(SIGCHLD, SIG_DFL);
        execl(path, path, arg, (char*)NULL);
        _exit(127);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

static const app_t* app_by_id(const char* id) {
    for (int i = 0; i < s_num_apps; i++)
        if (strcmp(s_apps[i].id, id) == 0) return &s_apps[i];
    return NULL;
}

/* The app a window belongs to, by the program that opened it */
static const app_t* app_of_window(const wininfo_t* w) {
    for (int i = 0; i < s_num_apps; i++) {
        const app_t* a = &s_apps[i];
        if (a->terminal ? strcmp(w->app, "term") == 0 && strcmp(w->title, a->name) == 0
                        : strstr(a->exec, w->app) != NULL && w->app[0]) return a;
    }
    return NULL;
}

static void open_app(const app_t* a) {
    if (!app_launch(a)) snprintf(s_notice, sizeof(s_notice), "Could not start %s", a->name);
    if (s_launcher) s_launcher->closed = 1;
}

static void open_assistant(const char* question) {
    start_program("/bin/assistant.elf", question && question[0] ? question : NULL);
}

/* ---- home ---------------------------------------------------------------- */

static bool app_tile(kit_t* k, int x, int y, int w, const app_t* a) {
    int over;
    bool hit = kit_area(k, x, y, w, 92, "button", a->name, &over);
    if (over) gfx_fill_round_rect(k->s, x, y, w, 92, 12, 0x30FFFFFF);
    kit_app_icon(k, x + (w - 48) / 2, y + 10, 48, a->color, a->glyph);
    int tw = kit_text_width(KIT_SMALL, a->name);
    if (tw > w - 6) tw = w - 6;
    kit_text_fit(k, x + (w - tw) / 2, y + 66, w - 6, KIT_SMALL, KIT_TEXT, a->name);
    return hit;
}

static void stat_card(kit_t* k, int x, int y, int w, const char* title, const char* big, const char* small, int pct, uint32_t color) {
    gfx_fill_round_rect(k->s, x, y, w, 112, 14, 0xB0101828);
    gfx_draw_round_rect(k->s, x, y, w, 112, 14, 0x28FFFFFF);
    kit_text(k, x + 16, y + 13, KIT_SMALL, KIT_MUTED, title);
    kit_text_fit(k, x + 16, y + 34, w - 32, KIT_TITLE, KIT_TEXT, big);
    kit_text_fit(k, x + 16, y + 65, w - 32, KIT_SMALL, KIT_MUTED, small);
    if (pct >= 0) kit_meter(k, x + 16, y + 92, w - 32, 6, pct, color);
}

static void draw_home(void) {
    kit_t* k = s_home;
    int wp = si_wallpaper();
    gfx_fill_gradient(k->s, 0, 0, k->w, k->h, si_wallpapers[wp].top, si_wallpapers[wp].bottom);

    struct tm tm;
    si_local_time(&tm);
    const char* hello = tm.tm_hour < 5 ? "Good night" : tm.tm_hour < 12 ? "Good morning" : tm.tm_hour < 18 ? "Good afternoon" : "Good evening";
    int y = BAR_H + 34;
    kit_text(k, (k->w - kit_text_width(KIT_HUGE, hello)) / 2, y, KIT_HUGE, 0xFFFFFFFF, hello);

    int aw = 640, ax = (k->w - aw) / 2;
    y += 62;
    if (kit_input(k, ax, y, aw - 84, 46, s_question, sizeof(s_question), "Ask your computer anything, or tell it what to do") |
        kit_button(k, ax + aw - 74, y, 74, 46, "Ask", KIT_PRIMARY)) {
        if (s_question[0]) {
            open_assistant(s_question);
            s_question[0] = '\0';
        }
    }
    y += 56;
    static const char* ideas[3] = { "What is using the most memory?", "Summarize the files in my home folder", "What did my agents do today?" };
    int total = 0;
    for (int i = 0; i < 3; i++) total += kit_text_width(KIT_SMALL, ideas[i]) + 34;
    int cx = (k->w - total + 10) / 2;
    for (int i = 0; i < 3; i++) {
        int w = kit_text_width(KIT_SMALL, ideas[i]) + 24, over;
        if (kit_area(k, cx, y, w, 28, "button", ideas[i], &over)) open_assistant(ideas[i]);
        gfx_fill_round_rect(k->s, cx, y, w, 28, 14, over ? 0x50FFFFFF : 0x22FFFFFF);
        kit_text(k, cx + 12, y + 7, KIT_SMALL, KIT_TEXT, ideas[i]);
        cx += w + 10;
    }

    y += 52;
    int m = 40, gap = 16, cw = (k->w - 2 * m - 3 * gap) / 4;
    char big[48], small[96];
    snprintf(big, sizeof(big), "%d%%", s_cpu);
    stat_card(k, m, y, cw, "Processor", big, s_cpu < 70 ? "Running normally" : "Busy", s_cpu, s_cpu < 70 ? KIT_ACCENT : KIT_WARN);
    long used = s_mem_total - s_mem_free;
    int mp = s_mem_total > 0 ? (int)(used * 100 / s_mem_total) : 0;
    snprintf(big, sizeof(big), "%ld MB", used / 1024);
    snprintf(small, sizeof(small), "of %ld MB in use", s_mem_total / 1024);
    stat_card(k, m + (cw + gap), y, cw, "Memory", big, small, mp, mp < 85 ? KIT_OK : KIT_BAD);
    snprintf(big, sizeof(big), s_agents == 0 ? "None running" : "%d running", s_agents);
    snprintf(small, sizeof(small), "%ld tokens used", s_tokens);
    stat_card(k, m + 2 * (cw + gap), y, cw, "Agents", big, small, -1, 0);
    stat_card(k, m + 3 * (cw + gap), y, cw, "Model",
              s_model == 1 ? "Connected" : s_model == 2 ? "Local" : s_model == 0 ? "Not connected" : "Checking...",
              s_model == 1 ? "Through the host bridge" : s_model == 2 ? "Chat only, no tools" : s_model == 0 ? "Open Settings to see how" : "",
              -1, 0);

    y += 112 + 22;
    int act_w = 2 * cw + gap - 90, grid_w = k->w - 2 * m - act_w - gap;
    kit_text(k, m, y, KIT_BOLD, KIT_TEXT, "Apps");
    int ax2 = m + grid_w + gap;
    kit_text(k, ax2, y, KIT_BOLD, KIT_TEXT, "Agent activity");
    y += 28;
    int bottom = k->h - DOCK_H - 12, cols = grid_w / 88;
    for (int i = 0; i < s_num_apps; i++) {
        int ty = y + (i / cols) * 96;
        if (ty + 92 > bottom) break;
        if (app_tile(k, m + (i % cols) * (grid_w / cols), ty, grid_w / cols - 4, &s_apps[i])) open_app(&s_apps[i]);
    }
    gfx_fill_round_rect(k->s, ax2, y, act_w, bottom - y, 14, 0xB0101828);
    gfx_draw_round_rect(k->s, ax2, y, act_w, bottom - y, 14, 0x28FFFFFF);
    if (s_num_activity == 0) kit_text(k, ax2 + 16, y + 14, KIT_SMALL, KIT_MUTED, "Nothing yet. What agents do shows up here.");
    for (int i = 0; i < s_num_activity && y + 14 + (i + 1) * 24 < bottom; i++)
        kit_text_fit(k, ax2 + 16, y + 14 + i * 24, act_w - 32, KIT_SMALL,
                     strncmp(s_activity[i], "\u2717", 3) == 0 ? 0xFFFF9A9D : KIT_TEXT, s_activity[i]);
    if (s_notice[0]) kit_text(k, m, bottom - 4, KIT_SMALL, KIT_WARN, s_notice);
}

/* ---- bar, dock, popups --------------------------------------------------- */

static void toggle_popup(kit_t** slot, const char* title, int x, int y, int w, int h) {
    if (*slot) {
        (*slot)->closed = 1;
        return;
    }
    *slot = kit_open(title, w, h, WIN_FLAG_BORDERLESS | WIN_FLAG_ALWAYS_TOP | WIN_FLAG_POPUP);
    if (*slot) win_set_position((*slot)->win, x, y);
}

static void toggle_launcher(void) {
    s_search[0] = '\0';
    s_num_apps = apps_load(s_apps, APPS_MAX);
    toggle_popup(&s_launcher, "Apps", (kit_screen_w() - 660) / 2, BAR_H + 30, 660, 500);
}

static void draw_bar(void) {
    kit_t* k = s_bar;
    gfx_fill_rect(k->s, 0, 0, k->w, k->h, 0xFF0A0F1A);
    gfx_fill_rect(k->s, 0, k->h - 1, k->w, 1, 0xFF1F2940);
    if (kit_button(k, 8, 4, 84, 27, "\u25C6 MyOS", KIT_GHOST)) toggle_launcher();
    const wininfo_t* f = NULL;
    for (int i = 0; i < s_num_wins; i++) if (s_wins[i].focused) f = &s_wins[i];
    if (f) kit_text_fit(k, 106, 10, 360, KIT_BOLD, KIT_TEXT, f->title);

    int x = k->w - 42;
    int over;
    if (kit_area(k, x, 4, 34, 27, "button", "Power", &over)) toggle_popup(&s_power, "Power", k->w - 238, BAR_H + 6, 230, 176);
    if (over) gfx_fill_round_rect(k->s, x, 4, 34, 27, 8, KIT_RAISED);
    gfx_draw_round_rect(k->s, x + 10, 11, 14, 14, 7, KIT_MUTED);
    gfx_fill_rect(k->s, x + 14, 9, 6, 6, over ? KIT_RAISED : 0xFF0A0F1A);
    gfx_fill_rect(k->s, x + 16, 9, 2, 8, KIT_MUTED);
    struct tm tm;
    si_local_time(&tm);
    char t[48];
    strftime(t, sizeof(t), "%a %d %b  %H:%M", &tm);
    x -= kit_text_width(KIT_BODY, t) + 12;
    kit_text(k, x, 10, KIT_BODY, KIT_TEXT, t);
    snprintf(t, sizeof(t), "%d agent%s", s_agents, s_agents == 1 ? "" : "s");
    x -= kit_text_width(KIT_SMALL, t) + 26;
    kit_text(k, x, 11, KIT_SMALL, s_agents ? KIT_OK : KIT_MUTED, t);
    const char* m = s_model == 1 ? "Model connected" : s_model == 2 ? "Local model" : s_model == 0 ? "No model" : "";
    x -= kit_text_width(KIT_SMALL, m) + 26;
    kit_text(k, x, 11, KIT_SMALL, KIT_MUTED, m);
    if (m[0]) gfx_fill_circle(k->s, x - 10, 18, 3, s_model > 0 ? KIT_OK : KIT_WARN);
}

static void draw_dock(void) {
    static const char* pinned[] = { "assistant", "files", "terminal", "appcenter", "sysmon", "settings" };
    kit_t* k = s_dock;
    gfx_fill_rect(k->s, 0, 0, k->w, k->h, 0xFF0A0F1A);
    gfx_fill_rect(k->s, 0, 0, k->w, 1, 0xFF1F2940);
    int x = 16, over;
    for (size_t i = 0; i < sizeof(pinned) / sizeof(pinned[0]); i++) {
        const app_t* a = app_by_id(pinned[i]);
        if (!a) continue;
        if (kit_area(k, x, 10, 48, 48, "button", a->name, &over)) open_app(a);
        kit_app_icon(k, x + (over ? 0 : 2), over ? 8 : 12, over ? 48 : 44, a->color, a->glyph);
        x += 56;
    }
    gfx_fill_rect(k->s, x + 4, 16, 1, 36, KIT_LINE);
    x += 18;
    if (s_num_wins == 0) return;
    int w = (k->w - x - 16) / s_num_wins - 8;
    if (w > 170) w = 170;
    if (w < 44) w = 44;
    for (int i = 0; i < s_num_wins && x + w <= k->w; i++, x += w + 8) {
        wininfo_t* win = &s_wins[i];
        if (kit_area(k, x, 14, w, 40, "tab", win->title, &over)) {
            wm_window(win->focused && !win->minimized ? "MINIMIZE" : "FOCUS", win->id);
            load_windows();
            break;
        }
        gfx_fill_round_rect(k->s, x, 14, w, 40, 9, win->focused ? 0xFF2B3752 : over ? KIT_RAISED : KIT_CARD);
        const app_t* a = app_of_window(win);
        kit_app_icon(k, x + 8, 22, 24, a ? a->color : 0xFF5B6785, a ? a->glyph : "\u25A2");
        if (w > 70) kit_text_fit(k, x + 40, 27, w - 50, KIT_SMALL, win->minimized ? KIT_MUTED : KIT_TEXT, win->title);
        if (win->focused) gfx_fill_round_rect(k->s, x + w / 2 - 10, 58, 20, 3, 1, KIT_ACCENT);
    }
}

static bool contains(const char* text, const char* part) {
    size_t n = strlen(part);
    for (; *text; text++) {
        size_t i = 0;
        while (i < n && tolower((unsigned char)text[i]) == tolower((unsigned char)part[i])) i++;
        if (i == n) return true;
    }
    return n == 0;
}

static void draw_launcher(void) {
    kit_t* k = s_launcher;
    static bool fresh = true;
    if (fresh) kit_input_focus(k);
    fresh = false;
    if (k->key == 1) k->closed = 1; /* Esc */
    gfx_fill_rect(k->s, 0, 0, k->w, k->h, KIT_CARD);
    gfx_draw_rect(k->s, 0, 0, k->w, k->h, KIT_LINE);
    bool enter = kit_input(k, 20, 20, k->w - 40, 42, s_search, sizeof(s_search), "Search apps, or type a question and press Enter");
    int shown = 0, cols = 6, cw = (k->w - 40) / cols;
    const app_t* first = NULL;
    for (int i = 0; i < s_num_apps; i++) {
        const app_t* a = &s_apps[i];
        if (!contains(a->name, s_search) && !contains(a->about, s_search) && !contains(a->category, s_search)) continue;
        if (!first) first = a;
        int y = 82 + (shown / cols) * 98;
        if (y + 92 < k->h && app_tile(k, 20 + (shown % cols) * cw, y, cw - 4, a)) open_app(a);
        shown++;
    }
    if (!first) kit_text(k, 24, 88, KIT_BODY, KIT_MUTED, "No app matches. Press Enter to ask the assistant.");
    if (enter && s_search[0]) {
        if (first) open_app(first);
        else open_assistant(s_search);
        k->closed = 1;
    }
    if (k->closed) fresh = true;
}

static void draw_power(void) {
    kit_t* k = s_power;
    if (k->key == 1) k->closed = 1;
    gfx_fill_rect(k->s, 0, 0, k->w, k->h, KIT_CARD);
    gfx_draw_rect(k->s, 0, 0, k->w, k->h, KIT_LINE);
    bool stopped = agent_killswitch_state() != 0;
    if (kit_button(k, 12, 12, k->w - 24, 44, stopped ? "Resume all agents" : "Stop all agents", stopped ? KIT_PRIMARY : KIT_DANGER)) {
        agent_killswitch_toggle();
        k->closed = 1;
    }
    if (kit_button(k, 12, 66, k->w - 24, 44, "Restart", KIT_PLAIN)) start_program("/bin/reboot.elf", NULL);
    if (kit_button(k, 12, 120, k->w - 24, 44, "Shut down", KIT_PLAIN)) start_program("/bin/poweroff.elf", NULL);
}

static void close_if_done(kit_t** slot) {
    if (*slot && (*slot)->closed) {
        kit_close(*slot);
        *slot = NULL;
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    int sw = kit_screen_w(), sh = kit_screen_h();
    if (sw == 0) return 1;
    s_home = kit_open("Desktop", sw, sh, WIN_FLAG_BORDERLESS | WIN_FLAG_DESKTOP);
    s_bar = kit_open("Bar", sw, BAR_H, WIN_FLAG_BORDERLESS | WIN_FLAG_ALWAYS_TOP);
    s_dock = kit_open("Dock", sw, DOCK_H, WIN_FLAG_BORDERLESS | WIN_FLAG_ALWAYS_TOP);
    if (!s_home || !s_bar || !s_dock) return 1;
    win_set_position(s_dock->win, 0, sh - DOCK_H);

    s_num_apps = apps_load(s_apps, APPS_MAX);
    int model_fd = start_model_watch();
    time_t last = 0;
    int last_min = -1, tick = 0;
    printf("[desktop] ready\n");
    fflush(stdout);

    while (kit_wait(400)) {
        char c;
        while (model_fd >= 0 && read(model_fd, &c, 1) == 1) {
            if (s_model == c - '0') continue;
            s_model = c - '0';
            kit_redraw(s_home);
            kit_redraw(s_bar);
        }
        load_windows();
        time_t now = time(NULL);
        if (now >= last + 2 || now < last) {
            last = now;
            s_cpu = si_cpu_percent();
            si_memory(&s_mem_total, &s_mem_free);
            s_agents = si_agents(&s_tokens);
            if (tick++ % 2 == 0) load_activity();
            if (tick % 3 == 0 && !s_launcher) s_num_apps = apps_load(s_apps, APPS_MAX);
            kit_redraw(s_home);
            struct tm tm;
            si_local_time(&tm);
            static int bar_agents = -1;
            if (tm.tm_min != last_min || s_agents != bar_agents) kit_redraw(s_bar);
            last_min = tm.tm_min;
            bar_agents = s_agents;
        }
        if (kit_begin(s_home)) {
            /* The window manager sends the Super key here, wherever the focus is */
            if (s_home->key_mods == 0xFFFFFFFF && s_home->key == 125) toggle_launcher();
            else if (s_home->key_mods == 0xFFFFFFFF && s_home->key == 57) open_assistant(NULL);
            if (s_home->key_mods == 0xFFFFFFFF) s_home->key = s_home->key_char = 0;
            draw_home();
            kit_end(s_home);
        }
        if (kit_begin(s_bar)) { draw_bar(); kit_end(s_bar); }
        if (kit_begin(s_dock)) { draw_dock(); kit_end(s_dock); }
        if (s_launcher && kit_begin(s_launcher)) { draw_launcher(); kit_end(s_launcher); }
        if (s_power && kit_begin(s_power)) { draw_power(); kit_end(s_power); }
        close_if_done(&s_launcher);
        close_if_done(&s_power);
    }
    return 0;
}
