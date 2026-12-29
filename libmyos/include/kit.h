/*
 * kit.h - small immediate-mode UI kit for MyOS apps.
 *
 *   kit_t* k = kit_open("Hello", 400, 300, 0);
 *   while (kit_wait(1000)) {
 *       if (!kit_begin(k)) continue;
 *       if (kit_button(k, 20, 20, 120, 34, "Click me", KIT_PRIMARY)) clicks++;
 *       kit_end(k);
 *   }
 *
 * An app draws its whole window each time. Controls return 1 when used. Every
 * control is also listed in the window's accessibility tree, so agents with the
 * right capability can use the app too.
 */
#ifndef _MYOS_KIT_H_
#define _MYOS_KIT_H_

#include <stdint.h>
#include <stddef.h>
#include <gfx.h>
#include <win.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Palette */
#define KIT_BG      0xFF0E1422
#define KIT_CARD    0xFF161E30
#define KIT_RAISED  0xFF1F2940
#define KIT_LINE    0xFF2B3752
#define KIT_TEXT    0xFFE6EBF5
#define KIT_MUTED   0xFF93A0BA
#define KIT_ACCENT  0xFF4F6BED
#define KIT_OK      0xFF3DBB84
#define KIT_WARN    0xFFF5A524
#define KIT_BAD     0xFFE5484D

/* Button styles */
enum { KIT_PLAIN = 0, KIT_PRIMARY, KIT_DANGER, KIT_GHOST };

/* Text sizes */
enum { KIT_SMALL = 0, KIT_BODY, KIT_BOLD, KIT_TITLE, KIT_HUGE, KIT_FONTS };

typedef struct kit {
    win_t* win;
    gfx_surface_t* s;      /* valid between kit_begin and kit_end */
    int w, h;
    int mx, my;            /* pointer, or -1 when outside */
    int wheel;             /* wheel steps since the last frame */
    uint32_t key;          /* key code pressed this frame, or 0 */
    uint32_t key_char;     /* its Unicode character, or 0 */
    uint32_t key_mods;
    int closed;            /* the user asked to close this window */
    int focused;           /* this window has the keyboard */
    struct kit_priv* p;
} kit_t;

/* Windows. The first kit_open connects to the display. NULL when there is none. */
kit_t* kit_open(const char* title, int w, int h, uint32_t win_flags);
void   kit_close(kit_t* k);
int    kit_screen_w(void);
int    kit_screen_h(void);

/* Wait for input or timeout. Returns 0 when the first window closed or the display is gone. */
int    kit_wait(int timeout_ms);
/* Also wake when this descriptor is readable (-1 for none). */
void   kit_watch(int fd);
void   kit_redraw(kit_t* k);
/* Returns 1 when the window needs drawing. Always pair with kit_end. */
int    kit_begin(kit_t* k);
void   kit_end(kit_t* k);

/* Drawing */
int    kit_text(kit_t* k, int x, int y, int size, uint32_t color, const char* text); /* returns width */
int    kit_text_fit(kit_t* k, int x, int y, int max_w, int size, uint32_t color, const char* text);
int    kit_text_width(int size, const char* text);
int    kit_line_height(int size);
void   kit_card(kit_t* k, int x, int y, int w, int h);
void   kit_meter(kit_t* k, int x, int y, int w, int h, int percent, uint32_t color);
void   kit_app_icon(kit_t* k, int x, int y, int size, uint32_t color, const char* glyph);
/* Wrapped text. draw=0 only measures. Returns the height. */
int    kit_paragraph(kit_t* k, int x, int y, int w, int size, uint32_t color, const char* text, int draw);

/* Controls */
int    kit_button(kit_t* k, int x, int y, int w, int h, const char* label, int style);
int    kit_switch(kit_t* k, int x, int y, const char* label, int on);     /* returns 1 when toggled */
int    kit_input(kit_t* k, int x, int y, int w, int h, char* buf, size_t cap, const char* hint); /* 1 on Enter */
void   kit_input_focus(kit_t* k);                                         /* focus the next kit_input */
/* An invisible clickable area; hover (optional) tells whether the pointer is on it. */
int    kit_area(kit_t* k, int x, int y, int w, int h, const char* role, const char* name, int* hover);
/* Clips drawing and clicks to the view until kit_scroll_end. Returns the scroll offset for content of height total in a view of height h, moved by the wheel over it. */
int    kit_scroll(kit_t* k, int x, int y, int w, int h, int total, int offset);
void   kit_scroll_end(kit_t* k); /* draw outside the view again */

#ifdef __cplusplus
}
#endif

#endif /* _MYOS_KIT_H_ */
