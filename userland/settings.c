/* settings - model connection, look, time zone, safety, about */
#include <signal.h>
#include <stdbool.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <errno.h>
#include <kit.h>
#include <intent.h>
#include <json.h>
#include <agent.h>
#include "include/sysinfo.h"

static int s_page;
static bool s_checked, s_host, s_llama;
static char s_local[128], s_note[96];

static void check_model(void) {
    static char res[2048];
    static json_doc_t doc;
    s_checked = true;
    s_host = s_llama = false;
    int bus = intent_connect();
    if (bus >= 0 && intent_call(bus, "model.status", "{}", res, sizeof(res), 5000) == 0 &&
        json_parse(&doc, res, strlen(res)) == JSON_ERR_OK) {
        const json_val_t* b = json_obj_get_obj(doc.root, "backends");
        json_obj_get_bool(b, "host", &s_host);
        json_obj_get_bool(b, "llama", &s_llama);
        const char* m = json_obj_get_str(doc.root, "local_model");
        snprintf(s_local, sizeof(s_local), "%s", m ? m : "");
    }
    intent_close(bus);
}

static bool save(const char* path, const char* text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    bool ok = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    if (fd >= 0 && close(fd) != 0) ok = false;
    snprintf(s_note, sizeof(s_note), ok ? "Saved" : "Could not save: %s", strerror(errno));
    return ok;
}

static int row(kit_t* k, int x, int y, const char* label, const char* value, uint32_t color) {
    kit_text(k, x, y, KIT_BODY, KIT_MUTED, label);
    kit_text_fit(k, x + 150, y, k->w - x - 170, KIT_BODY, color, value);
    return y + 28;
}

static void page_model(kit_t* k, int x, int y, int w) {
    y = row(k, x, y, "Host bridge", !s_checked ? "Checking..." : s_host ? "Connected" : "Not connected", s_host ? KIT_OK : KIT_WARN);
    y = row(k, x, y, "Local model", s_llama ? s_local : "None installed", KIT_TEXT);
    if (kit_button(k, x, y + 6, 120, 34, "Check again", KIT_PLAIN)) check_model();
    kit_paragraph(k, x, y + 62, w, KIT_BODY, KIT_TEXT,
        "To connect Claude or another model, start the bridge on the host computer. Your API key stays there and never enters MyOS.\n \n"
        "ANTHROPIC_API_KEY=... python3 tools/hostbridge.py --backend anthropic\n \n"
        "Start MyOS with a second serial port that points to it:\n \n"
        "-serial stdio -serial tcp:127.0.0.1:4445", 1);
}

static void page_look(kit_t* k, int x, int y) {
    int now = si_wallpaper();
    kit_text(k, x, y, KIT_BODY, KIT_MUTED, "Wallpaper");
    for (int i = 0; i < SI_WALLPAPERS; i++) {
        int bx = x + (i % 3) * 140, by = y + 32 + (i / 3) * 112, over;
        if (kit_area(k, bx, by, 126, 76, "radio", si_wallpapers[i].name, &over)) {
            char v[4];
            snprintf(v, sizeof(v), "%d", i);
            save("/etc/myos/wallpaper", v);
        }
        gfx_fill_gradient(k->s, bx, by, 126, 76, si_wallpapers[i].top, si_wallpapers[i].bottom);
        if (i == now || over) gfx_draw_round_rect(k->s, bx - 3, by - 3, 132, 82, 4, i == now ? KIT_ACCENT : KIT_LINE);
        kit_text(k, bx, by + 82, KIT_SMALL, i == now ? KIT_TEXT : KIT_MUTED, si_wallpapers[i].name);
    }
}

static void page_time(kit_t* k, int x, int y) {
    char buf[64];
    struct tm tm;
    int offset = si_read("/etc/timezone", buf, sizeof(buf)) > 0 ? atoi(buf) : 0, step = 0;
    si_local_time(&tm);
    strftime(buf, sizeof(buf), "%A %d %B %Y, %H:%M", &tm);
    y = row(k, x, y, "Local time", buf, KIT_TEXT);
    int a = offset < 0 ? -offset : offset;
    snprintf(buf, sizeof(buf), "UTC%c%02d:%02d", offset < 0 ? '-' : '+', a / 60, a % 60);
    y = row(k, x, y, "Time zone", buf, KIT_TEXT);
    if (kit_button(k, x + 150, y + 4, 90, 34, "- 30 min", KIT_PLAIN)) step = -30;
    if (kit_button(k, x + 250, y + 4, 90, 34, "+ 30 min", KIT_PLAIN)) step = 30;
    if (step && offset + step >= -720 && offset + step <= 840) {
        snprintf(buf, sizeof(buf), "%d\n", offset + step);
        save("/etc/timezone", buf);
    }
}

static void page_safety(kit_t* k, int x, int y, int w) {
    bool stopped = agent_killswitch_state() != 0;
    y = row(k, x, y, "Agents", stopped ? "All paused" : "Allowed to run", stopped ? KIT_WARN : KIT_OK);
    if (kit_button(k, x, y + 6, 170, 36, stopped ? "Resume all agents" : "Stop all agents", stopped ? KIT_PRIMARY : KIT_DANGER))
        agent_killswitch_toggle();
    kit_paragraph(k, x, y + 64, w, KIT_BODY, KIT_TEXT,
        "Ctrl+Alt+Esc does the same at any time, even when a program hangs.\n \n"
        "Each agent and each app you add runs in a sandbox that the kernel enforces. "
        "Sensitive actions, such as deleting a file, wait for your approval.\n \n"
        "The audit log in /proc/agents/log records what agents did. Its entries are chained, so a change to one is detectable.", 1);
}

static void page_about(kit_t* k, int x, int y) {
    struct utsname u;
    char buf[64];
    long total, spare;
    if (uname(&u) == 0) {
        y = row(k, x, y, "System", u.sysname, KIT_TEXT);
        y = row(k, x, y, "Version", u.release, KIT_TEXT);
        y = row(k, x, y, "Processor", u.machine, KIT_TEXT);
    }
    si_memory(&total, &spare);
    snprintf(buf, sizeof(buf), "%ld MB, %ld MB free", total / 1024, spare / 1024);
    y = row(k, x, y, "Memory", buf, KIT_TEXT);
    snprintf(buf, sizeof(buf), "%d x %d", kit_screen_w(), kit_screen_h());
    row(k, x, y, "Screen", buf, KIT_TEXT);
}

int main(void) {
    static const char* pages[] = { "Model", "Look", "Time", "Safety", "About" };
    kit_t* k = kit_open("Settings", 640, 460, 0);
    if (!k) return 1;
    win_set_min_max_size(k->win, 600, 420, 0, 0);
    int frames = 0;
    while (kit_wait(1000)) {
        /* Asking the model daemon can take a second, so show the window first */
        if (frames == 2 && !s_checked) {
            check_model();
            kit_redraw(k);
        }
        if (s_page == 2) kit_redraw(k);
        if (!kit_begin(k)) {
            if (frames < 2) frames = 2;
            continue;
        }
        gfx_fill_rect(k->s, 0, 0, 160, k->h, KIT_CARD);
        for (int i = 0; i < 5; i++)
            if (kit_button(k, 12, 16 + i * 44, 136, 36, pages[i], i == s_page ? KIT_PLAIN : KIT_GHOST)) {
                s_page = i;
                s_note[0] = '\0';
            }
        int x = 190, y = 66, w = k->w - x - 24;
        kit_text(k, x, 20, KIT_TITLE, KIT_TEXT, pages[s_page]);
        switch (s_page) {
            case 0: page_model(k, x, y, w); break;
            case 1: page_look(k, x, y); break;
            case 2: page_time(k, x, y); break;
            case 3: page_safety(k, x, y, w); break;
            default: page_about(k, x, y); break;
        }
        kit_text(k, x, k->h - 30, KIT_SMALL, KIT_MUTED, s_note);
        kit_end(k);
        frames++;
    }
    return 0;
}
