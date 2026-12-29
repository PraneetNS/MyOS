/* kit.c - immediate-mode UI kit. See kit.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <kit.h>
#include <json.h>

#define MAX_KITS   8
#define MAX_NODES  96
#define KEY_QUEUE  32
#define A11Y_MAX   3900 /* window messages are limited to 4096 bytes */

typedef struct {
    int id; /* from role and name, so it stays with a control when lists are re-sorted */
    int x, y, w, h;
    char role[12];
    char name[64];
    char value[64];
} node_t;

struct kit_priv {
    char title[64];
    int dirty;
    int click, cx, cy;          /* a press waiting to be handled this frame */
    int caret;                  /* text position in the focused input */
    int input_focus;            /* order of the focused input in this window, or -1 */
    int inputs;                 /* inputs drawn so far this frame */
    int focus_next;
    int clip_y0, clip_y1;       /* pointer is ignored outside these rows */
    struct { uint32_t code, ch, mods; } keys[KEY_QUEUE];
    int num_keys;
    node_t nodes[MAX_NODES];    /* controls of the last finished frame */
    node_t next[MAX_NODES];
    int num_nodes, num_next;
    int act_id;                 /* control to press for an agent, or 0 */
    int act_done;               /* the app really handled it */
    char act_text[256];
    int act_set_text;
};

static win_conn_t* s_conn;
static kit_t* s_kits[MAX_KITS];
static int s_watch = -1;
static gfx_font_t* s_fonts[KIT_FONTS];

static void load_fonts(void) {
    static const float px[KIT_FONTS] = { 13, 15, 15, 20, 34 };
    gfx_font_t* reg = gfx_load_font("/share/fonts/dejavu.ttf", px[KIT_BODY]);
    gfx_font_t* bold = gfx_load_font("/share/fonts/dejavu-bold.ttf", px[KIT_BOLD]);
    s_fonts[KIT_BODY] = reg;
    s_fonts[KIT_SMALL] = gfx_font_at(reg, px[KIT_SMALL]);
    s_fonts[KIT_BOLD] = bold ? bold : reg;
    s_fonts[KIT_TITLE] = gfx_font_at(bold ? bold : reg, px[KIT_TITLE]);
    s_fonts[KIT_HUGE] = gfx_font_at(bold ? bold : reg, px[KIT_HUGE]);
}

/* ---- accessibility ------------------------------------------------------ */

static void node_json(json_buf_t* jb, int id, const char* role, const char* name, const char* value,
                      int x, int y, int w, int h) {
    int box[4] = { x, y, w, h };
    json_buf_obj_start(jb);
    json_buf_obj_key(jb, "id");
    json_buf_append_int(jb, id);
    json_buf_obj_key(jb, "role");
    json_buf_append_str(jb, role);
    json_buf_obj_key(jb, "name");
    json_buf_append_str(jb, name);
    if (value[0]) {
        json_buf_obj_key(jb, "value");
        json_buf_append_str(jb, value);
    }
    json_buf_obj_key(jb, "states");
    json_buf_append_raw(jb, "[\"enabled\"]", 11);
    json_buf_obj_key(jb, "bounds");
    json_buf_arr_start(jb);
    for (int i = 0; i < 4; i++) json_buf_append_int(jb, box[i]);
    json_buf_arr_end(jb);
    json_buf_obj_key(jb, "children");
    json_buf_arr_start(jb);
}

static void on_get_tree(win_t* win, uint32_t root, uint32_t depth, void* udata) {
    (void)root; (void)depth;
    kit_t* k = (kit_t*)udata;
    static char text[A11Y_MAX];
    json_buf_t jb;
    json_buf_init(&jb, text, sizeof(text) - 8); /* room to close the root node */
    node_json(&jb, 1, "window", k->p->title, "", 0, 0, k->w, k->h);
    int cut = 0;
    for (int i = 0; i < k->p->num_nodes; i++) {
        const node_t* n = &k->p->nodes[i];
        size_t mark = jb.len;
        node_json(&jb, n->id, n->role, n->name, n->value, n->x, n->y, n->w, n->h);
        json_buf_append_raw(&jb, "]}", 2);
        if (jb.error) {
            jb.error = 0;
            jb.len = mark;
            text[mark] = '\0';
            cut = 1;
            break;
        }
    }
    jb.cap = sizeof(text);
    json_buf_append_raw(&jb, "]}", 2);
    win_send_a11y_tree(win, text, cut);
}

static void on_action(win_t* win, uint32_t id, const char* action, const char* args, void* udata) {
    kit_t* k = (kit_t*)udata;
    struct kit_priv* p = k->p;
    int found = 0;
    for (int i = 0; i < p->num_nodes; i++) found |= p->nodes[i].id == (int)id;
    if (!found) {
        win_send_a11y_result(win, 0, "This control is no longer shown", "");
        return;
    }
    p->act_set_text = strcmp(action, "set_text") == 0;
    if (p->act_set_text) {
        static json_doc_t doc;
        const char* t = json_parse(&doc, args, strlen(args)) == JSON_ERR_OK ? json_obj_get_str(doc.root, "text") : NULL;
        snprintf(p->act_text, sizeof(p->act_text), "%s", t ? t : args);
    } else if (strcmp(action, "click") != 0 && strcmp(action, "toggle") != 0 && strcmp(action, "focus") != 0) {
        win_send_a11y_result(win, 0, "Unsupported action", "");
        return;
    }
    p->act_id = (int)id;
    p->act_done = 0;
    p->dirty = 1; /* kit_end answers once the app has drawn a frame with this action */
}

/* ---- windows ------------------------------------------------------------ */

static int connect_display(void) {
    if (s_conn) return 1;
    s_conn = win_connect();
    if (!s_conn) {
        fprintf(stderr, "No desktop is running. Boot the desktop entry or start it with: startdesktop\n");
        return 0;
    }
    load_fonts();
    return 1;
}

kit_t* kit_open(const char* title, int w, int h, uint32_t flags) {
    if (!connect_display()) return NULL;
    int slot = 0;
    while (slot < MAX_KITS && s_kits[slot]) slot++;
    kit_t* k = slot < MAX_KITS ? (kit_t*)calloc(1, sizeof(kit_t)) : NULL;
    struct kit_priv* p = k ? (struct kit_priv*)calloc(1, sizeof(*p)) : NULL;
    if (p) k->win = win_create(s_conn, w, h, flags, title);
    if (!p || !k->win) {
        free(p);
        free(k);
        return NULL;
    }
    k->p = p;
    k->w = w;
    k->h = h;
    k->mx = k->my = -1;
    p->dirty = 1;
    p->input_focus = 0;
    p->caret = 1 << 20; /* the first input starts at the end of its text */
    snprintf(p->title, sizeof(p->title), "%s", title);
    win_set_a11y_handlers(k->win, on_get_tree, on_action, k);
    s_kits[slot] = k;
    return k;
}

void kit_close(kit_t* k) {
    if (!k) return;
    for (int i = 0; i < MAX_KITS; i++)
        if (s_kits[i] == k) s_kits[i] = NULL;
    win_destroy(k->win);
    free(k->p);
    free(k);
}

int kit_screen_w(void) { return connect_display() ? (int)win_screen_width(s_conn) : 0; }
int kit_screen_h(void) { return connect_display() ? (int)win_screen_height(s_conn) : 0; }
void kit_watch(int fd) { s_watch = fd; }
void kit_redraw(kit_t* k) { if (k) k->p->dirty = 1; }

static void handle_event(const win_event_t* ev) {
    kit_t* k = NULL;
    for (int i = 0; i < MAX_KITS; i++)
        if (s_kits[i] && s_kits[i]->win == ev->window) k = s_kits[i];
    if (!k) return;
    struct kit_priv* p = k->p;
    switch (ev->type) {
        case WIN_EVENT_POINTER_ENTER:
        case WIN_EVENT_POINTER_MOVE:
            k->mx = ev->pointer.x;
            k->my = ev->pointer.y;
            break;
        case WIN_EVENT_POINTER_LEAVE:
            k->mx = k->my = -1;
            break;
        case WIN_EVENT_POINTER_BUTTON:
            if (ev->pointer.button != 1 || ev->pointer.state != 1) return;
            p->click = 1;
            p->cx = k->mx = ev->pointer.x;
            p->cy = k->my = ev->pointer.y;
            break;
        case WIN_EVENT_POINTER_WHEEL:
            k->wheel += ev->pointer.wheel;
            break;
        case WIN_EVENT_KEY:
            if (ev->key.action == WIN_KEY_RELEASE || p->num_keys == KEY_QUEUE) return;
            p->keys[p->num_keys].code = ev->key.keycode;
            p->keys[p->num_keys].ch = ev->key.unicode;
            p->keys[p->num_keys++].mods = ev->key.modifiers;
            break;
        case WIN_EVENT_FOCUS:
            k->focused = ev->focus.focused != 0;
            break;
        case WIN_EVENT_CONFIGURE:
            k->w = (int)ev->configure.width;
            k->h = (int)ev->configure.height;
            break;
        case WIN_EVENT_CLOSE_REQUEST:
            k->closed = 1;
            break;
        default:
            return;
    }
    p->dirty = 1;
}

int kit_wait(int timeout_ms) {
    if (!s_conn) return 0;
    /* A frame that still has clicks or keys to handle must not wait */
    for (int i = 0; i < MAX_KITS; i++)
        if (s_kits[i] && s_kits[i]->p->dirty) timeout_ms = 0;

    win_event_t ev;
    int rc = win_event_poll(s_conn, &ev);
    if (rc == 0 && timeout_ms > 0) {
        struct pollfd pfd[2] = { { .fd = win_fd(s_conn), .events = POLLIN }, { .fd = s_watch, .events = POLLIN } };
        poll(pfd, s_watch >= 0 ? 2 : 1, timeout_ms);
        rc = win_event_poll(s_conn, &ev);
    }
    while (rc > 0) {
        handle_event(&ev);
        /* Handle clicks one per frame, so none is lost when they come quickly */
        if (ev.type == WIN_EVENT_POINTER_BUTTON) break;
        rc = win_event_poll(s_conn, &ev);
    }
    if (rc < 0) return 0;
    return !(s_kits[0] && s_kits[0]->closed);
}

int kit_begin(kit_t* k) {
    struct kit_priv* p = k->p;
    if (!p->dirty) return 0;
    k->s = win_buffer(k->win);
    if (!k->s) return 0;
    p->dirty = 0;
    p->inputs = 0;
    p->num_next = 0;
    p->clip_y0 = 0;
    p->clip_y1 = k->h;
    k->key = k->key_char = k->key_mods = 0;
    if (p->num_keys > 0) {
        k->key = p->keys[0].code;
        k->key_char = p->keys[0].ch;
        k->key_mods = p->keys[0].mods;
        memmove(&p->keys[0], &p->keys[1], (size_t)--p->num_keys * sizeof(p->keys[0]));
    }
    gfx_reset_clip(k->s);
    gfx_fill_rect(k->s, 0, 0, k->w, k->h, KIT_BG);
    return 1;
}

void kit_end(kit_t* k) {
    struct kit_priv* p = k->p;
    memcpy(p->nodes, p->next, sizeof(node_t) * (size_t)p->num_next);
    p->num_nodes = p->num_next;
    win_damage(k->win, 0, 0, k->w, k->h);
    win_commit(k->win);
    /* Input may have changed what the app shows, so draw once more */
    if (p->click || k->key || k->wheel || p->num_keys || p->act_id) p->dirty = 1;
    p->click = 0;
    if (p->act_id && p->act_done) win_send_a11y_result(k->win, 1, "", "done");
    else if (p->act_id) win_send_a11y_result(k->win, 0, "This control is no longer shown", "");
    p->act_id = 0;
    p->act_set_text = 0;
    k->wheel = 0;
    k->s = NULL;
}

/* ---- drawing ------------------------------------------------------------ */

int kit_text_width(int size, const char* text) {
    return s_fonts[size] ? gfx_measure_text_ttf(s_fonts[size], text, NULL, NULL) : (int)strlen(text) * 8;
}

int kit_line_height(int size) {
    static const int lh[KIT_FONTS] = { 18, 21, 21, 27, 44 };
    return lh[size];
}

int kit_text(kit_t* k, int x, int y, int size, uint32_t color, const char* text) {
    if (s_fonts[size]) gfx_draw_text_ttf(k->s, s_fonts[size], x, y, text, color);
    else gfx_draw_text_transparent(k->s, x, y, text, color);
    return kit_text_width(size, text);
}

int kit_text_fit(kit_t* k, int x, int y, int max_w, int size, uint32_t color, const char* text) {
    if (kit_text_width(size, text) <= max_w) return kit_text(k, x, y, size, color, text);
    char buf[256];
    size_t n = strlen(text);
    if (n > sizeof(buf) - 4) n = sizeof(buf) - 4;
    memcpy(buf, text, n);
    int dots = kit_text_width(size, "...");
    do {
        while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
        buf[n] = '\0';
    } while (n > 0 && kit_text_width(size, buf) + dots > max_w && n--);
    strcat(buf, "...");
    return kit_text(k, x, y, size, color, buf);
}

void kit_card(kit_t* k, int x, int y, int w, int h) {
    gfx_fill_round_rect(k->s, x, y, w, h, 12, KIT_CARD);
    gfx_draw_round_rect(k->s, x, y, w, h, 12, KIT_LINE);
}

void kit_meter(kit_t* k, int x, int y, int w, int h, int percent, uint32_t color) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    gfx_fill_round_rect(k->s, x, y, w, h, h / 2, KIT_RAISED);
    if (percent > 0) gfx_fill_round_rect(k->s, x, y, w * percent / 100 < h ? h : w * percent / 100, h, h / 2, color);
}

void kit_app_icon(kit_t* k, int x, int y, int size, uint32_t color, const char* glyph) {
    gfx_fill_round_rect(k->s, x, y, size, size, size / 4, color);
    int f = size >= 44 ? KIT_TITLE : KIT_BOLD;
    kit_text(k, x + (size - kit_text_width(f, glyph)) / 2, y + (size - (f == KIT_TITLE ? 20 : 15)) / 2, f, 0xFFFFFFFF, glyph);
}

int kit_paragraph(kit_t* k, int x, int y, int w, int size, uint32_t color, const char* text, int draw) {
    int top = y, lh = kit_line_height(size);
    char line[512];
    while (*text) {
        /* Take as many characters as fit, preferring to break at a space */
        size_t n = 0, space = 0;
        while (text[n] && text[n] != '\n' && n < sizeof(line) - 5) {
            size_t step = 1;
            while (((unsigned char)text[n + step] & 0xC0) == 0x80 && step < 4) step++;
            memcpy(line + n, text + n, step);
            line[n + step] = '\0';
            if (n > 0 && kit_text_width(size, line) > w) break;
            if (text[n] == ' ') space = n;
            n += step;
        }
        int full = text[n] == '\0' || text[n] == '\n';
        if (!full && space > 0) n = space;
        line[n] = '\0';
        if (draw && y + lh > k->s->clip.y0 && y < k->s->clip.y1) kit_text(k, x, y, size, color, line);
        y += lh;
        text += n;
        if (*text == '\n' || (!full && *text == ' ')) text++;
    }
    return y - top;
}

/* ---- controls ----------------------------------------------------------- */

static int add_node(kit_t* k, int x, int y, int w, int h, const char* role, const char* name, const char* value) {
    struct kit_priv* p = k->p;
    if (p->num_next == MAX_NODES) return -1;
    node_t* n = &p->next[p->num_next];
    n->x = x; n->y = y; n->w = w; n->h = h;
    snprintf(n->role, sizeof(n->role), "%s", role);
    snprintf(n->name, sizeof(n->name), "%s", name);
    snprintf(n->value, sizeof(n->value), "%s", value);
    uint32_t hash = 2166136261u;
    for (const char* c = n->role; *c; c++) hash = (hash ^ (unsigned char)*c) * 16777619u;
    for (const char* c = n->name; *c; c++) hash = (hash ^ (unsigned char)*c) * 16777619u;
    n->id = (int)(hash % 900000) + 100; /* short, because models read and repeat these */
    for (int i = 0; i < p->num_next; i++) /* same name, or a rare clash: take the next number */
        if (p->next[i].id == n->id) {
            n->id++;
            i = -1;
        }
    return p->num_next++;
}

static int inside(int px, int py, int x, int y, int w, int h) {
    return px >= x && py >= y && px < x + w && py < y + h;
}

int kit_area(kit_t* k, int x, int y, int w, int h, const char* role, const char* name, int* hover) {
    struct kit_priv* p = k->p;
    int id = add_node(k, x, y, w, h, role, name, "");
    int over = inside(k->mx, k->my, x, y, w, h) && k->my >= p->clip_y0 && k->my < p->clip_y1;
    if (hover) *hover = over;
    if (id >= 0 && p->next[id].id == p->act_id && !p->act_set_text) {
        p->act_done = 1;
        return 1;
    }
    if (!p->click || !inside(p->cx, p->cy, x, y, w, h) || p->cy < p->clip_y0 || p->cy >= p->clip_y1) return 0;
    p->click = 0;
    p->dirty = 1;
    return 1;
}

int kit_button(kit_t* k, int x, int y, int w, int h, const char* label, int style) {
    static const uint32_t bg[4] = { KIT_RAISED, KIT_ACCENT, 0xFFB4363B, 0 };
    static const uint32_t hot[4] = { 0xFF2B3752, 0xFF6680F5, 0xFFCF474C, KIT_RAISED };
    int over;
    int hit = kit_area(k, x, y, w, h, "button", label, &over);
    uint32_t c = over ? hot[style] : bg[style];
    if (c) gfx_fill_round_rect(k->s, x, y, w, h, 8, c);
    int tw = kit_text_width(KIT_BODY, label);
    if (tw > w - 8) kit_text_fit(k, x + 4, y + (h - 16) / 2, w - 8, KIT_BODY, KIT_TEXT, label);
    else kit_text(k, x + (w - tw) / 2, y + (h - 16) / 2, KIT_BODY, style == KIT_GHOST && !over ? KIT_MUTED : 0xFFFFFFFF, label);
    return hit;
}

int kit_switch(kit_t* k, int x, int y, const char* label, int on) {
    int w = 54 + kit_text_width(KIT_BODY, label);
    int hit = kit_area(k, x, y, w, 24, "checkbox", label, NULL);
    if (k->p->num_next > 0) snprintf(k->p->next[k->p->num_next - 1].value, 8, "%s", on ? "on" : "off");
    gfx_fill_round_rect(k->s, x, y + 1, 42, 22, 11, on ? KIT_ACCENT : KIT_LINE);
    gfx_fill_round_rect(k->s, x + (on ? 23 : 3), y + 4, 16, 16, 8, 0xFFFFFFFF);
    kit_text(k, x + 54, y + 4, KIT_BODY, KIT_TEXT, label);
    return hit;
}

void kit_input_focus(kit_t* k) { k->p->focus_next = 1; }

static size_t char_before(const char* s, size_t pos) {
    if (pos == 0) return 0;
    do pos--; while (pos > 0 && ((unsigned char)s[pos] & 0xC0) == 0x80);
    return pos;
}

static size_t char_after(const char* s, size_t pos) {
    if (!s[pos]) return pos;
    do pos++; while (((unsigned char)s[pos] & 0xC0) == 0x80);
    return pos;
}

static void insert_text(char* buf, size_t cap, int* caret, const char* add) {
    size_t len = strlen(buf), n = strlen(add);
    if (len + n + 1 > cap) return;
    memmove(buf + *caret + n, buf + *caret, len - (size_t)*caret + 1);
    memcpy(buf + *caret, add, n);
    *caret += (int)n;
}

int kit_input(kit_t* k, int x, int y, int w, int h, char* buf, size_t cap, const char* hint) {
    struct kit_priv* p = k->p;
    int me = p->inputs++, enter = 0;
    int id = add_node(k, x, y, w, h, "textbox", hint, buf);
    size_t len = strlen(buf);

    if (p->focus_next || (p->click && inside(p->cx, p->cy, x, y, w, h))) {
        if (!p->focus_next) p->click = 0;
        p->focus_next = 0;
        p->input_focus = me;
        p->caret = (int)len;
        p->dirty = 1;
    }
    if (id >= 0 && p->next[id].id == p->act_id && p->act_set_text) {
        snprintf(buf, cap, "%s", p->act_text);
        p->act_done = 1;
        p->input_focus = me;
        p->caret = (int)strlen(buf);
    }
    int focus = p->input_focus == me;
    if (focus && p->caret > (int)strlen(buf)) p->caret = (int)strlen(buf);

    if (focus && k->key) {
        size_t pos = (size_t)p->caret;
        int used = 1;
        switch (k->key) {
            case 28: case 96: enter = 1; break;                                   /* Enter */
            case 14: {                                                            /* Backspace */
                size_t from = char_before(buf, pos);
                memmove(buf + from, buf + pos, strlen(buf + pos) + 1);
                p->caret = (int)from;
                break;
            }
            case 111: {                                                           /* Delete */
                size_t to = char_after(buf, pos);
                memmove(buf + pos, buf + to, strlen(buf + to) + 1);
                break;
            }
            case 105: p->caret = (int)char_before(buf, pos); break;               /* Left */
            case 106: p->caret = (int)char_after(buf, pos); break;                /* Right */
            case 102: p->caret = 0; break;                                        /* Home */
            case 107: p->caret = (int)strlen(buf); break;                         /* End */
            default:
                if (k->key_char >= 32 && k->key_char < 127) {
                    char one[2] = { (char)k->key_char, 0 };
                    insert_text(buf, cap, &p->caret, one);
                } else {
                    used = 0;
                }
        }
        if (used) k->key = 0;
    }

    gfx_fill_round_rect(k->s, x, y, w, h, 9, 0xFF0A0F1A);
    gfx_draw_round_rect(k->s, x, y, w, h, 9, focus && k->focused ? KIT_ACCENT : KIT_LINE);
    int ty = y + (h - 16) / 2, room = w - 24;
    if (!buf[0]) kit_text_fit(k, x + 12, ty, room, KIT_BODY, 0xFF66728C, hint);

    /* Scroll so that the caret stays visible */
    char head[512];
    size_t from = 0, caret = focus ? (size_t)p->caret : 0;
    if (caret >= sizeof(head)) from = caret - sizeof(head) + 1;
    int cw;
    for (;;) {
        memcpy(head, buf + from, caret - from);
        head[caret - from] = '\0';
        cw = kit_text_width(KIT_BODY, head);
        if (cw <= room - 4 || from >= caret) break;
        from = char_after(buf, from);
    }
    gfx_rect_t old = k->s->clip;
    gfx_set_clip(k->s, x + 10, y > old.y0 ? y : old.y0, x + w - 10, y + h < old.y1 ? y + h : old.y1);
    kit_text(k, x + 12, ty, KIT_BODY, KIT_TEXT, buf + from);
    if (focus && k->focused) gfx_fill_rect(k->s, x + 12 + cw, ty - 1, 2, 18, KIT_TEXT);
    k->s->clip = old;
    return enter;
}

int kit_scroll(kit_t* k, int x, int y, int w, int h, int total, int offset) {
    int most = total > h ? total - h : 0;
    if (inside(k->mx, k->my, x, y, w, h)) offset -= k->wheel * 48;
    if (offset > most) offset = most;
    if (offset < 0) offset = 0;
    if (most > 0) {
        int bar = h * h / total;
        if (bar < 24) bar = 24;
        gfx_fill_round_rect(k->s, x + w - 6, y + (h - bar) * offset / most, 4, bar, 2, KIT_LINE);
    }
    /* Controls scrolled out of view must not react */
    k->p->clip_y0 = y;
    k->p->clip_y1 = y + h;
    gfx_set_clip(k->s, x, y, x + w, y + h);
    return offset;
}

void kit_scroll_end(kit_t* k) {
    k->p->clip_y0 = 0;
    k->p->clip_y1 = k->h;
    gfx_reset_clip(k->s);
}
