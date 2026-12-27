/* files - file manager with previews */
#include <kit.h>
#include "include/apps.h"

#define MAX_ENTRIES 512
#define PREVIEW     4000

typedef struct {
    char name[256];
    bool dir;
    long size;
} entry_t;

static entry_t s_list[MAX_ENTRIES];
static int s_count, s_sel = -1, s_scroll;
static char s_dir[256] = "/home", s_note[256], s_new[64], s_preview[PREVIEW + 1];
static bool s_naming, s_cut, s_confirm;
static gfx_surface_t* s_image;
enum { NONE, TEXT, IMAGE, PROGRAM, OTHER } s_kind;

static int compare(const void* x, const void* y) {
    const entry_t *a = x, *b = y;
    return a->dir != b->dir ? (a->dir ? -1 : 1) : strcmp(a->name, b->name);
}

static void full_path(const char* name, char* out, size_t cap) {
    snprintf(out, cap, "%s%s%s", s_dir, strcmp(s_dir, "/") == 0 ? "" : "/", name);
}

static void load_dir(void) {
    s_count = 0;
    s_sel = -1;
    s_scroll = 0;
    s_kind = NONE;
    s_confirm = false;
    DIR* d = opendir(s_dir);
    if (!d) {
        snprintf(s_note, sizeof(s_note), "Cannot open %s: %s", s_dir, strerror(errno));
        return;
    }
    s_note[0] = '\0';
    struct dirent* de = NULL;
    while (s_count < MAX_ENTRIES && (de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        entry_t* e = &s_list[s_count++];
        char path[512];
        struct stat st;
        snprintf(e->name, sizeof(e->name), "%s", de->d_name);
        full_path(e->name, path, sizeof(path));
        bool ok = stat(path, &st) == 0;
        e->dir = ok && S_ISDIR(st.st_mode);
        e->size = ok ? (long)st.st_size : 0;
    }
    if (de) snprintf(s_note, sizeof(s_note), "Showing the first %d items", MAX_ENTRIES);
    closedir(d);
    qsort(s_list, (size_t)s_count, sizeof(entry_t), compare);
}

static void go(const char* dir) {
    if (strlen(dir) >= sizeof(s_dir)) {
        snprintf(s_note, sizeof(s_note), "The path is too long");
        return;
    }
    snprintf(s_dir, sizeof(s_dir), "%s", dir);
    load_dir();
}

static void select_entry(int i) {
    char path[512];
    s_sel = i;
    s_confirm = false;
    s_kind = NONE;
    if (s_image) gfx_destroy_surface(s_image);
    s_image = NULL;
    if (s_list[i].dir) return;
    full_path(s_list[i].name, path, sizeof(path));
    int fd = open(path, O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, s_preview, PREVIEW) : -1;
    if (fd >= 0) close(fd);
    if (n < 0) {
        snprintf(s_note, sizeof(s_note), "Cannot read %s: %s", s_list[i].name, strerror(errno));
        return;
    }
    s_preview[n] = '\0';
    s_cut = n == PREVIEW;
    if (n >= 4 && memcmp(s_preview, "\177ELF", 4) == 0) s_kind = PROGRAM;
    else if (n >= 4 && (memcmp(s_preview, "\x89PNG", 4) == 0 || memcmp(s_preview, "BM", 2) == 0 || memcmp(s_preview, "\xFF\xD8\xFF", 3) == 0) &&
             s_list[i].size < 8 * 1024 * 1024 && (s_image = gfx_load_image(path)) != NULL) s_kind = IMAGE;
    else s_kind = memchr(s_preview, '\0', (size_t)n) ? OTHER : TEXT;
}

static void size_text(long size, char* out, size_t cap) {
    if (size < 1024) snprintf(out, cap, "%ld B", size);
    else if (size < 1024 * 1024) snprintf(out, cap, "%ld KB", size / 1024);
    else snprintf(out, cap, "%ld.%ld MB", size / 1048576, size % 1048576 * 10 / 1048576);
}

static void start(const char* const argv[]) {
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        if (fork() != 0) _exit(0);
        for (int fd = 3; fd < 64; fd++) close(fd);
        execv(argv[0], (char* const*)argv);
        _exit(127);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

static void preview(kit_t* k, int x, int y, int w, int h) {
    entry_t* e = &s_list[s_sel];
    char path[512], t[600];
    full_path(e->name, path, sizeof(path));
    kit_card(k, x, y, w, h);
    kit_text_fit(k, x + 16, y + 14, w - 32, KIT_BOLD, KIT_TEXT, e->name);
    if (e->dir) {
        kit_text(k, x + 16, y + 38, KIT_SMALL, KIT_MUTED, "Folder");
    } else {
        size_text(e->size, t, sizeof(t));
        kit_text(k, x + 16, y + 38, KIT_SMALL, KIT_MUTED, t);
    }
    int by = y + h - 48, half = (w - 40) / 2;
    if (e->dir) {
        if (kit_button(k, x + 16, by, half, 34, "Open", KIT_PRIMARY)) go(path);
        return;
    }
    if (kit_button(k, x + 24 + half, by, half, 34, s_confirm ? "Really delete" : "Delete", s_confirm ? KIT_DANGER : KIT_PLAIN)) {
        if (s_confirm) {
            bool ok = unlink(path) == 0;
            int err = errno;
            load_dir();
            if (ok) snprintf(s_note, sizeof(s_note), "Deleted");
            else snprintf(s_note, sizeof(s_note), "Cannot delete: %s", strerror(err));
            return;
        }
        s_confirm = true;
    }
    if (s_kind == PROGRAM) {
        kit_paragraph(k, x + 16, y + 66, w - 32, KIT_SMALL, KIT_MUTED,
                      "This is a program. Add it as an app to give it an icon and run it in a sandbox.", 1);
        if (kit_button(k, x + 16, by, half, 34, "Add as app", KIT_PRIMARY)) {
            const char* argv[] = { "/bin/term.elf", "-T", "Add app", "-e", "/bin/appctl.elf", "install", path, NULL };
            start(argv);
        }
        return;
    }
    if (s_kind == TEXT) {
        if (kit_button(k, x + 16, by, half, 34, "Edit", KIT_PRIMARY)) {
            const char* argv[] = { "/bin/term.elf", "-T", e->name, "-e", "/bin/kilo.elf", path, NULL };
            start(argv);
        }
        if (kit_button(k, x + 16, by - 42, w - 32, 34, "\u2726 Ask about this file", KIT_PLAIN)) {
            snprintf(t, sizeof(t), "Read the file %s and tell me what is in it", path);
            const char* argv[] = { "/bin/assistant.elf", t, NULL };
            start(argv);
        }
        gfx_set_clip(k->s, x + 16, y + 64, x + w - 12, by - 52);
        kit_paragraph(k, x + 16, y + 66, w - 32, KIT_SMALL, 0xFFC3CDE0, s_preview, 1);
        gfx_reset_clip(k->s);
        if (s_cut) kit_text(k, x + 90, y + 38, KIT_SMALL, KIT_MUTED, "Start of the file");
        return;
    }
    if (s_kind == IMAGE) {
        int iw = s_image->width, ih = s_image->height, bw = w - 32, bh = by - y - 80;
        int dw = iw, dh = ih;
        if (dw > bw) { dh = dh * bw / dw; dw = bw; }
        if (dh > bh) { dw = dw * bh / dh; dh = bh; }
        for (int row = 0; row < dh; row++)
            for (int col = 0; col < dw; col++)
                gfx_putpixel(k->s, x + 16 + (bw - dw) / 2 + col, y + 66 + row,
                             0xFF000000 | gfx_getpixel(s_image, col * iw / dw, row * ih / dh));
        snprintf(t, sizeof(t), "%d x %d", iw, ih);
        kit_text(k, x + 90, y + 38, KIT_SMALL, KIT_MUTED, t);
        return;
    }
    kit_text(k, x + 16, y + 66, KIT_SMALL, KIT_MUTED, "No preview for this kind of file");
}

static void draw(kit_t* k) {
    static const struct { const char *name, *path; } places[] = {
        { "Home", "/home" }, { "Agent output", "/home/out" }, { "Apps", "/home/apps" }, { "Shared", "/share" }, { "Whole system", "/" },
    };
    gfx_fill_rect(k->s, 0, 0, 150, k->h, KIT_CARD);
    for (int i = 0; i < 5; i++)
        if (kit_button(k, 10, 14 + i * 42, 130, 34, places[i].name, strcmp(s_dir, places[i].path) == 0 ? KIT_PLAIN : KIT_GHOST)) go(places[i].path);

    int x = 166, w = k->w - x - 16;
    if (kit_button(k, x, 14, 44, 34, "\u2191", KIT_PLAIN) && strcmp(s_dir, "/") != 0) {
        char up[256];
        snprintf(up, sizeof(up), "%s", s_dir);
        char* slash = strrchr(up, '/');
        slash[slash == up ? 1 : 0] = '\0';
        go(up);
    }
    kit_text_fit(k, x + 58, 22, w - 180, KIT_BOLD, KIT_TEXT, s_dir);
    if (kit_button(k, k->w - 126, 14, 110, 34, "New folder", KIT_PLAIN)) {
        s_naming = !s_naming;
        s_new[0] = '\0';
        kit_input_focus(k);
        kit_redraw(k);
    }
    int y = 62;
    if (s_naming) {
        bool enter = kit_input(k, x, y, w - 100, 36, s_new, sizeof(s_new), "Folder name");
        if (kit_button(k, k->w - 106, y, 90, 36, "Create", KIT_PRIMARY) || enter) {
            char path[512];
            full_path(s_new, path, sizeof(path));
            if (!s_new[0] || strchr(s_new, '/')) {
                snprintf(s_note, sizeof(s_note), "Enter a name without /");
            } else if (mkdir(path, 0755) != 0) {
                snprintf(s_note, sizeof(s_note), "Cannot create it: %s", strerror(errno));
            } else {
                s_naming = false;
                load_dir();
            }
        }
        y += 46;
    }

    int pane = s_sel >= 0 ? 270 : 0, lw = w - (pane ? pane + 12 : 0), lh = k->h - y - 38, row = 30;
    s_scroll = kit_scroll(k, x, y, lw, lh, s_count * row, s_scroll);
    for (int i = 0; i < s_count; i++) {
        entry_t* e = &s_list[i];
        int ry = y + i * row - s_scroll, over;
        if (ry + row <= y || ry >= y + lh) continue;
        if (kit_area(k, x, ry, lw - 10, row, "listitem", e->name, &over)) {
            if (e->dir && s_sel == i) { /* a second click opens a folder */
                char path[512];
                full_path(e->name, path, sizeof(path));
                go(path);
                break;
            }
            select_entry(i);
        }
        if (i == s_sel || over) gfx_fill_round_rect(k->s, x, ry, lw - 10, row - 2, 7, i == s_sel ? 0xFF2F4278 : KIT_CARD);
        gfx_fill_round_rect(k->s, x + 10, ry + 8, e->dir ? 16 : 12, 13, 3, e->dir ? 0xFFC27C0E : 0xFF5B6785);
        kit_text_fit(k, x + 36, ry + 7, lw - 130, KIT_SMALL, KIT_TEXT, e->name);
        if (!e->dir) {
            char t[32];
            size_text(e->size, t, sizeof(t));
            kit_text(k, x + lw - 22 - kit_text_width(KIT_SMALL, t), ry + 7, KIT_SMALL, KIT_MUTED, t);
        }
    }
    kit_scroll_end(k);
    if (s_count == 0 && !s_note[0]) kit_text(k, x + 10, y + 10, KIT_BODY, KIT_MUTED, "This folder is empty");
    if (s_sel >= 0) preview(k, k->w - 16 - pane, y, pane, lh);
    char t[64];
    snprintf(t, sizeof(t), "%d item%s", s_count, s_count == 1 ? "" : "s");
    kit_text_fit(k, x, k->h - 28, w, KIT_SMALL, KIT_MUTED, s_note[0] ? s_note : t);
}

int main(int argc, char** argv) {
    kit_t* k = kit_open("Files", 780, 520, 0);
    if (!k) return 1;
    win_set_min_max_size(k->win, 620, 380, 0, 0);
    go(argc > 1 && argv[1][0] == '/' ? argv[1] : "/home");
    while (kit_wait(1000)) {
        if (!kit_begin(k)) continue;
        draw(k);
        kit_end(k);
    }
    return 0;
}
