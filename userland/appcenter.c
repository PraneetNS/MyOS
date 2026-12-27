/* appcenter - see, open, add and remove apps, and install signed packages */
#include <kit.h>
#include "include/apps.h"

#define MAX_PKGS 64

typedef struct {
    char name[40], version[24], license[24];
    bool installed;
} pkg_t;

static int s_page, s_num_apps, s_num_pkgs, s_scroll;
static app_t s_apps[APPS_MAX];
static pkg_t s_pkgs[MAX_PKGS];
static char s_note[512], s_path[200] = "/home/", s_name[48], s_folder[64], s_confirm[32];
static bool s_window, s_network, s_pkgs_loaded;
static int s_job = -1;      /* output of a running command */
static pid_t s_job_pid;

/* Run a program to the end and collect what it prints */
static int run_text(char* const argv[], char* out, size_t cap) {
    int p[2], st = -1;
    size_t got = 0;
    if (pipe(p) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(p[1], 1);
        dup2(p[1], 2);
        for (int fd = 3; fd < 64; fd++) close(fd);
        execv(argv[0], argv);
        _exit(127);
    }
    close(p[1]);
    ssize_t n;
    char drop[256];
    while ((n = read(p[0], got + 1 < cap ? out + got : drop, got + 1 < cap ? cap - 1 - got : sizeof(drop))) > 0)
        if (got + 1 < cap) got += (size_t)n;
    out[got] = '\0';
    close(p[0]);
    if (pid > 0) waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Package installs can take a while, so they run beside the window */
static void start_job(const char* verb, const char* name) {
    int p[2];
    if (s_job >= 0 || pipe(p) != 0) return;
    s_job_pid = fork();
    if (s_job_pid == 0) {
        dup2(p[1], 1);
        dup2(p[1], 2);
        for (int fd = 3; fd < 64; fd++) close(fd);
        execl("/bin/mpkg", "mpkg", verb, name, (char*)NULL);
        _exit(127);
    }
    close(p[1]);
    s_job = p[0];
    fcntl(s_job, F_SETFL, O_NONBLOCK);
    kit_watch(s_job);
    snprintf(s_note, sizeof(s_note), "%s %s...", strcmp(verb, "install") == 0 ? "Installing" : "Removing", name);
}

static void load_packages(void) {
    static char text[8192];
    s_num_pkgs = 0;
    s_pkgs_loaded = true;
    char* search[] = { "/bin/mpkg", "search", NULL };
    char* list[] = { "/bin/mpkg", "list", NULL };
    if (access("/bin/mpkg", F_OK) != 0 || run_text(search, text, sizeof(text)) != 0) return;
    for (char* l = strtok(text, "\n"); l && s_num_pkgs < MAX_PKGS; l = strtok(NULL, "\n")) {
        pkg_t* p = &s_pkgs[s_num_pkgs];
        memset(p, 0, sizeof(*p));
        if (sscanf(l, "%39s %23s %23s", p->name, p->version, p->license) == 3) s_num_pkgs++;
    }
    if (run_text(list, text, sizeof(text)) != 0) return;
    for (char* l = strtok(text, "\n"); l; l = strtok(NULL, "\n")) {
        char name[40];
        if (sscanf(l, "%39s", name) != 1) continue;
        for (int i = 0; i < s_num_pkgs; i++) s_pkgs[i].installed |= strcmp(s_pkgs[i].name, name) == 0;
    }
}

static int poll_job(void) {
    static char text[512];
    static size_t got;
    if (s_job < 0) return 0;
    char buf[256];
    ssize_t n;
    while ((n = read(s_job, buf, sizeof(buf))) > 0)
        for (ssize_t i = 0; i < n; i++) if (got + 1 < sizeof(text)) text[got++] = buf[i];
    if (n < 0) return 0;
    int st;
    waitpid(s_job_pid, &st, 0);
    close(s_job);
    s_job = -1;
    kit_watch(-1);
    text[got] = '\0';
    got = 0;
    app_trim(text);
    const char* last = strrchr(text, '\n');
    snprintf(s_note, sizeof(s_note), "%s", last ? last + 1 : text);
    load_packages();
    return 1;
}

static void run_appctl(char* const argv[]) {
    run_text(argv, s_note, sizeof(s_note));
    app_trim(s_note);
    s_num_apps = apps_load(s_apps, APPS_MAX);
}

static void page_apps(kit_t* k, int x, int y, int w, int h) {
    int row = 66;
    s_scroll = kit_scroll(k, x, y, w, h, s_num_apps * row, s_scroll);
    for (int i = 0; i < s_num_apps; i++) {
        app_t* a = &s_apps[i];
        int ry = y + i * row - s_scroll;
        if (ry + row <= y || ry >= y + h) continue;
        kit_card(k, x, ry, w - 12, row - 8);
        kit_app_icon(k, x + 12, ry + 10, 38, a->color, a->glyph);
        kit_text_fit(k, x + 64, ry + 9, w - 300, KIT_BOLD, KIT_TEXT, a->name);
        char info[200], folder[80];
        app_folder(a, folder, sizeof(folder));
        if (a->system) snprintf(info, sizeof(info), "%s", a->about);
        else if (a->trusted) snprintf(info, sizeof(info), "No sandbox: has your full access");
        else snprintf(info, sizeof(info), "Sandboxed. May change %s. Network %s.", folder, a->network ? "on" : "off");
        kit_text_fit(k, x + 64, ry + 31, w - 260, KIT_SMALL, a->trusted && !a->system ? KIT_WARN : KIT_MUTED, info);
        int bx = x + w - 12 - 84;
        if (kit_button(k, bx, ry + 13, 72, 32, "Open", KIT_PRIMARY) && !app_launch(a))
            snprintf(s_note, sizeof(s_note), "Could not start %s", a->name);
        if (a->system) continue;
        bool sure = strcmp(s_confirm, a->id) == 0;
        if (kit_button(k, bx - 100, ry + 13, 90, 32, sure ? "Sure?" : "Remove", sure ? KIT_DANGER : KIT_PLAIN)) {
            if (sure) {
                char* argv[] = { "/bin/appctl.elf", "remove", a->id, NULL };
                run_appctl(argv);
                s_confirm[0] = '\0';
                break;
            }
            snprintf(s_confirm, sizeof(s_confirm), "%s", a->id);
        }
    }
    kit_scroll_end(k);
}

static void page_packages(kit_t* k, int x, int y, int w, int h) {
    if (!s_pkgs_loaded) load_packages();
    if (s_num_pkgs == 0) {
        kit_paragraph(k, x, y, w, KIT_BODY, KIT_MUTED, "No signed package repository was found in /var/cache/mpkg/repo.", 1);
        return;
    }
    int row = 52;
    s_scroll = kit_scroll(k, x, y, w, h, s_num_pkgs * row, s_scroll);
    for (int i = 0; i < s_num_pkgs; i++) {
        pkg_t* p = &s_pkgs[i];
        int ry = y + i * row - s_scroll;
        if (ry + row <= y || ry >= y + h) continue;
        kit_card(k, x, ry, w - 12, row - 8);
        kit_text(k, x + 16, ry + 12, KIT_BOLD, KIT_TEXT, p->name);
        char info[64];
        snprintf(info, sizeof(info), "%s   %s", p->version, p->license);
        kit_text(k, x + 200, ry + 13, KIT_SMALL, KIT_MUTED, info);
        if (s_job < 0 && kit_button(k, x + w - 112, ry + 6, 90, 32, p->installed ? "Remove" : "Install", p->installed ? KIT_PLAIN : KIT_PRIMARY))
            start_job(p->installed ? "remove" : "install", p->name);
    }
    kit_scroll_end(k);
}

static void page_add(kit_t* k, int x, int y, int w) {
    kit_paragraph(k, x, y, w, KIT_BODY, KIT_MUTED,
        "Add any Linux x86-64 program that is static or uses musl, or a script that starts with #!. It gets an icon and its own sandbox.", 1);
    y += 58;
    kit_text(k, x, y, KIT_SMALL, KIT_MUTED, "Program file");
    kit_input(k, x, y + 20, w, 38, s_path, sizeof(s_path), "/home/myprogram");
    y += 70;
    kit_text(k, x, y, KIT_SMALL, KIT_MUTED, "Name");
    kit_input(k, x, y + 20, w / 2 - 8, 38, s_name, sizeof(s_name), "My App");
    kit_text(k, x + w / 2 + 8, y, KIT_SMALL, KIT_MUTED, "Folder it may change (optional)");
    kit_input(k, x + w / 2 + 8, y + 20, w / 2 - 8, 38, s_folder, sizeof(s_folder), "/home/documents");
    y += 78;
    if (kit_switch(k, x, y, "Opens its own window", s_window)) s_window = !s_window;
    if (kit_switch(k, x + w / 2 + 8, y, "May use the network", s_network)) s_network = !s_network;
    if (kit_button(k, x, y + 44, 130, 38, "Add app", KIT_PRIMARY)) {
        char* argv[12] = { "/bin/appctl.elf", "install", s_path };
        int n = 3;
        if (s_name[0]) { argv[n++] = "--name"; argv[n++] = s_name; }
        if (s_folder[0]) { argv[n++] = "--folder"; argv[n++] = s_folder; }
        if (s_window) argv[n++] = "--window";
        if (s_network) argv[n++] = "--network";
        run_appctl(argv);
    }
}

int main(void) {
    static const char* pages[] = { "My apps", "Packages", "Add an app" };
    kit_t* k = kit_open("App Center", 720, 540, 0);
    if (!k) return 1;
    win_set_min_max_size(k->win, 640, 440, 0, 0);
    s_num_apps = apps_load(s_apps, APPS_MAX);
    while (kit_wait(1000)) {
        if (poll_job()) kit_redraw(k);
        if (!kit_begin(k)) continue;
        gfx_fill_rect(k->s, 0, 0, 160, k->h, KIT_CARD);
        for (int i = 0; i < 3; i++)
            if (kit_button(k, 12, 16 + i * 44, 136, 36, pages[i], i == s_page ? KIT_PLAIN : KIT_GHOST)) {
                s_page = i;
                s_scroll = 0;
                s_note[0] = s_confirm[0] = '\0';
            }
        int x = 184, y = 60, w = k->w - x - 20, h = k->h - y - 44;
        kit_text(k, x, 18, KIT_TITLE, KIT_TEXT, pages[s_page]);
        if (s_page == 0) page_apps(k, x, y, w, h);
        else if (s_page == 1) page_packages(k, x, y, w, h);
        else page_add(k, x, y, w);
        kit_text_fit(k, x, k->h - 32, w, KIT_SMALL, KIT_MUTED, s_note);
        kit_end(k);
    }
    return 0;
}
