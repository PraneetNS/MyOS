/* sysmon - processes, CPU and memory */
#include <signal.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <kit.h>
#include "include/sysinfo.h"

#define MAX_PROCS 128
#define HISTORY   60

typedef struct {
    int pid, agent;
    long mem_kb, ticks, cpu;
    char name[48], state[24];
} proc_t;

static proc_t s_procs[MAX_PROCS], s_old[MAX_PROCS];
static int s_count, s_old_count, s_selected = -1, s_scroll, s_by_cpu;
static int s_cpu[HISTORY], s_mem[HISTORY];
static long s_total, s_free;
static char s_note[96], s_filter[40];

static int compare(const void* x, const void* y) {
    const proc_t *a = x, *b = y;
    long d = s_by_cpu ? b->cpu - a->cpu : b->mem_kb - a->mem_kb;
    return d ? (d > 0 ? 1 : -1) : a->pid - b->pid;
}

static void field(const char* text, const char* key, char* out, size_t cap) {
    const char* p = strstr(text, key);
    out[0] = '\0';
    if (!p) return;
    p += strlen(key);
    while (*p == ' ' || *p == '\t') p++;
    snprintf(out, cap, "%.*s", (int)strcspn(p, "\n"), p);
}

static void refresh(void) {
    memcpy(s_old, s_procs, sizeof(s_old));
    s_old_count = s_count;
    s_count = 0;
    DIR* d = opendir("/proc");
    struct dirent* de;
    while (d && s_count < MAX_PROCS && (de = readdir(d)) != NULL) {
        int pid = atoi(de->d_name);
        char path[64], text[1024], v[32];
        if (pid <= 0) continue;
        snprintf(path, sizeof(path), "/proc/%d/status", pid);
        if (si_read(path, text, sizeof(text)) <= 0) continue;
        proc_t* p = &s_procs[s_count++];
        memset(p, 0, sizeof(*p));
        p->pid = pid;
        field(text, "Name:", p->name, sizeof(p->name));
        field(text, "State:", p->state, sizeof(p->state));
        field(text, "VmPages:", v, sizeof(v));
        p->mem_kb = atol(v) * 4;
        field(text, "\nTicks:", v, sizeof(v));
        p->ticks = p->cpu = atol(v);
        for (int i = 0; i < s_old_count; i++)
            if (s_old[i].pid == pid) p->cpu = p->ticks - s_old[i].ticks;
        if (s_old_count == 0) p->cpu = 0;
    }
    if (d) closedir(d);
    qsort(s_procs, (size_t)s_count, sizeof(proc_t), compare);
    memmove(&s_cpu[0], &s_cpu[1], sizeof(int) * (HISTORY - 1));
    memmove(&s_mem[0], &s_mem[1], sizeof(int) * (HISTORY - 1));
    s_cpu[HISTORY - 1] = si_cpu_percent();
    si_memory(&s_total, &s_free);
    s_mem[HISTORY - 1] = s_total > 0 ? (int)((s_total - s_free) * 100 / s_total) : 0;
}

static void chart(kit_t* k, int x, int y, int w, int h, const char* title, const char* now, const int* data, uint32_t color) {
    kit_card(k, x, y, w, h);
    kit_text(k, x + 14, y + 10, KIT_SMALL, KIT_MUTED, title);
    kit_text(k, x + w - 14 - kit_text_width(KIT_BOLD, now), y + 9, KIT_BOLD, KIT_TEXT, now);
    int gx = x + 14, gy = y + 36, gw = w - 28, gh = h - 48;
    gfx_fill_rect(k->s, gx, gy + gh, gw, 1, KIT_LINE);
    for (int px = 0; px < gw; px++) {
        int pos = px * (HISTORY - 1), i = pos / gw, part = pos % gw;
        int next = i + 1 < HISTORY ? data[i + 1] : data[i];
        int v = (data[i] * (gw - part) + next * part) * gh / (100 * gw);
        gfx_fill_rect_alpha(k->s, gx + px, gy + gh - v, 1, v, (color & 0xFFFFFF) | 0x40000000);
        gfx_fill_rect(k->s, gx + px, gy + gh - v, 1, 2, color);
    }
}

static void draw(kit_t* k) {
    int m = 18, cw = (k->w - 3 * m) / 2;
    char t[96];
    snprintf(t, sizeof(t), "%d%%", s_cpu[HISTORY - 1]);
    chart(k, m, m, cw, 130, "Processor", t, s_cpu, KIT_ACCENT);
    snprintf(t, sizeof(t), "%ld of %ld MB", (s_total - s_free) / 1024, s_total / 1024);
    chart(k, 2 * m + cw, m, cw, 130, "Memory", t, s_mem, KIT_OK);

    int y = m + 130 + 14;
    snprintf(t, sizeof(t), "%d processes", s_count);
    kit_text(k, m, y + 6, KIT_BOLD, KIT_TEXT, t);
    if (kit_button(k, k->w - m - 230, y, 110, 30, "By memory", s_by_cpu ? KIT_GHOST : KIT_PLAIN)) s_by_cpu = 0;
    if (kit_button(k, k->w - m - 112, y, 112, 30, "By processor", s_by_cpu ? KIT_PLAIN : KIT_GHOST)) s_by_cpu = 1;
    kit_input(k, m + 140, y - 1, k->w - 2 * m - 380, 32, s_filter, sizeof(s_filter), "Filter");
    y += 40;
    int cols[5] = { m + 10, m + 70, k->w - 330, k->w - 220, k->w - 110 };
    static const char* heads[5] = { "ID", "Name", "State", "CPU time", "Memory" };
    for (int i = 0; i < 5; i++) kit_text(k, cols[i], y, KIT_SMALL, KIT_MUTED, heads[i]);
    y += 22;
    int bottom = k->h - 56, row = 26;
    int shown = 0, at = 0;
    for (int i = 0; i < s_count; i++) shown += strstr(s_procs[i].name, s_filter) != NULL;
    s_scroll = kit_scroll(k, m, y, k->w - 2 * m, bottom - y, shown * row, s_scroll);
    for (int i = 0; i < s_count; i++) {
        proc_t* p = &s_procs[i];
        if (!strstr(p->name, s_filter)) continue;
        int ry = y + at++ * row - s_scroll, over;
        if (ry + row <= y || ry >= bottom) continue;
        snprintf(t, sizeof(t), "%s (%d)", p->name, p->pid);
        if (kit_area(k, m, ry, k->w - 2 * m - 10, row, "listitem", t, &over)) {
            s_selected = p->pid;
            s_note[0] = '\0';
        }
        if (p->pid == s_selected || over)
            gfx_fill_round_rect(k->s, m, ry, k->w - 2 * m - 10, row - 2, 6, p->pid == s_selected ? 0xFF2F4278 : KIT_CARD);
        snprintf(t, sizeof(t), "%d", p->pid);
        kit_text(k, cols[0], ry + 4, KIT_SMALL, KIT_MUTED, t);
        kit_text_fit(k, cols[1], ry + 4, cols[2] - cols[1] - 10, KIT_SMALL, KIT_TEXT, p->name);
        kit_text_fit(k, cols[2], ry + 4, 100, KIT_SMALL, KIT_MUTED, p->state);
        snprintf(t, sizeof(t), "%ld.%02ld s", p->ticks / 100, p->ticks % 100);
        kit_text(k, cols[3], ry + 4, KIT_SMALL, KIT_TEXT, t);
        snprintf(t, sizeof(t), p->mem_kb >= 10240 ? "%ld MB" : "%ld KB", p->mem_kb >= 10240 ? p->mem_kb / 1024 : p->mem_kb);
        kit_text(k, cols[4], ry + 4, KIT_SMALL, KIT_TEXT, t);
    }
    kit_scroll_end(k);

    int by = k->h - 46;
    const proc_t* sel = NULL;
    for (int i = 0; i < s_count; i++) if (s_procs[i].pid == s_selected) sel = &s_procs[i];
    if (sel) {
        snprintf(t, sizeof(t), "Selected: %s (%d)", sel->name, sel->pid);
        if (!s_note[0]) kit_text_fit(k, m, by + 7, k->w - 280, KIT_SMALL, KIT_TEXT, t);
    }
    if (sel && sel->pid > 1) {
        if (kit_button(k, k->w - m - 100, by, 100, 32, "End", KIT_PLAIN))
            snprintf(s_note, sizeof(s_note), kill(sel->pid, SIGTERM) == 0 ? "Asked %s to end" : "Could not end %s", sel->name);
        if (kit_button(k, k->w - m - 220, by, 110, 32, "Force end", KIT_DANGER))
            snprintf(s_note, sizeof(s_note), kill(sel->pid, SIGKILL) == 0 ? "Ended %s" : "Could not end %s", sel->name);
    }
    if (s_note[0] || !sel)
        kit_text_fit(k, m, by + 7, k->w - 280, KIT_SMALL, KIT_MUTED, s_note[0] ? s_note : "Select a process to end it");
}

int main(void) {
    kit_t* k = kit_open("System Monitor", 680, 560, 0);
    if (!k) return 1;
    win_set_min_max_size(k->win, 560, 420, 0, 0);
    si_cpu_percent();
    refresh();
    time_t last = time(NULL);
    while (kit_wait(500)) {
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
