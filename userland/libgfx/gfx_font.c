#include "gfx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

/* --- Embedded 8x16 Bitmap Font --- */
/* Standard 8x16 IBM VGA / PSF font glyph table for ASCII 32..126 */
extern const uint8_t g_embedded_font8x16[128][16];

void gfx_draw_char(gfx_surface_t *s, int x, int y, char c, uint32_t fg, uint32_t bg) {
    if (!s || !s->pixels) return;
    unsigned char uc = (unsigned char) c;
    if (uc > 127) uc = '?';

    const uint8_t *glyph = g_embedded_font8x16[uc];

    for (int row = 0; row < 16; row++) {
        int py = y + row;
        if (py < s->clip.y0 || py >= s->clip.y1) continue;

        uint8_t bits = glyph[row];
        for (int col = 0; col < 8; col++) {
            int px = x + col;
            if (px < s->clip.x0 || px >= s->clip.x1) continue;

            uint32_t color = (bits & (0x80 >> col)) ? fg : bg;
            gfx_putpixel(s, px, py, color);
        }
    }
}

void gfx_draw_text(gfx_surface_t *s, int x, int y, const char *str, uint32_t fg, uint32_t bg) {
    if (!s || !str) return;
    int cx = x;
    int cy = y;

    while (*str) {
        if (*str == '\n') {
            cy += 16;
            cx = x;
        } else if (*str == '\t') {
            cx += 8 * 4;
        } else {
            gfx_draw_char(s, cx, cy, *str, fg, bg);
            cx += 8;
        }
        str++;
    }
}

void gfx_draw_text_transparent(gfx_surface_t *s, int x, int y, const char *str, uint32_t fg) {
    if (!s || !str) return;
    int cx = x;
    int cy = y;

    while (*str) {
        if (*str == '\n') {
            cy += 16;
            cx = x;
        } else if (*str == '\t') {
            cx += 8 * 4;
        } else {
            unsigned char uc = (unsigned char) *str;
            if (uc > 127) uc = '?';
            const uint8_t *glyph = g_embedded_font8x16[uc];

            for (int row = 0; row < 16; row++) {
                int py = cy + row;
                if (py < s->clip.y0 || py >= s->clip.y1) continue;
                uint8_t bits = glyph[row];
                for (int col = 0; col < 8; col++) {
                    int px = cx + col;
                    if (px < s->clip.x0 || px >= s->clip.x1) continue;
                    if (bits & (0x80 >> col)) {
                        gfx_putpixel(s, px, py, fg);
                    }
                }
            }
            cx += 8;
        }
        str++;
    }
}

/* --- TrueType Font Subsystem --- */

#define GLYPH_SLOTS 512

typedef struct {
    int cp;                /* -1 = empty */
    int advance;
    int x, y, w, h;        /* bitmap box relative to the pen position and baseline */
    unsigned char *alpha;
} glyph_t;

struct gfx_font {
    stbtt_fontinfo info;
    unsigned char *ttf_buffer; /* NULL when shared with a base font */
    float scale;
    int ascent;
    int descent;
    glyph_t glyphs[GLYPH_SLOTS];
};

/* Next code point of a UTF-8 string. Broken bytes become U+FFFD. */
static int next_codepoint(const char **p) {
    const unsigned char *s = (const unsigned char *) *p;
    int cp = *s, more = 0;
    if (cp < 0x80) { *p += 1; return cp; }
    if (cp >= 0xF0 && cp < 0xF8) { cp &= 0x07; more = 3; }
    else if (cp >= 0xE0 && cp < 0xF0) { cp &= 0x0F; more = 2; }
    else if (cp >= 0xC0 && cp < 0xE0) { cp &= 0x1F; more = 1; }
    if (more == 0) { *p += 1; return 0xFFFD; }
    for (int i = 1; i <= more; i++) {
        if ((s[i] & 0xC0) != 0x80) { *p += i; return 0xFFFD; }
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    *p += more + 1;
    return cp;
}

static const glyph_t *get_glyph(gfx_font_t *f, int cp) {
    glyph_t *g = &f->glyphs[(unsigned int) cp % GLYPH_SLOTS];
    if (g->cp == cp) return g;
    free(g->alpha);
    memset(g, 0, sizeof(*g));
    g->cp = cp;
    int adv, lsb, x1, y1, x2, y2;
    stbtt_GetCodepointHMetrics(&f->info, cp, &adv, &lsb);
    g->advance = (int) (adv * f->scale + 0.5f);
    stbtt_GetCodepointBitmapBox(&f->info, cp, f->scale, f->scale, &x1, &y1, &x2, &y2);
    if (x2 > x1 && y2 > y1) {
        g->alpha = (unsigned char *) calloc((size_t) (x2 - x1) * (size_t) (y2 - y1), 1);
        if (g->alpha) {
            g->x = x1; g->y = y1; g->w = x2 - x1; g->h = y2 - y1;
            stbtt_MakeCodepointBitmap(&f->info, g->alpha, g->w, g->h, g->w, f->scale, f->scale, cp);
        }
    }
    return g;
}

static void font_set_size(gfx_font_t *f, float px) {
    int gap;
    f->scale = stbtt_ScaleForPixelHeight(&f->info, px);
    stbtt_GetFontVMetrics(&f->info, &f->ascent, &f->descent, &gap);
    for (int i = 0; i < GLYPH_SLOTS; i++) f->glyphs[i].cp = -1;
}

gfx_font_t *gfx_load_font(const char *path, float pixel_height) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;

    off_t size = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    unsigned char *buf = size > 0 ? (unsigned char *) malloc((size_t) size) : NULL;
    size_t got = 0;
    while (buf && got < (size_t) size) {
        ssize_t rd = read(fd, buf + got, (size_t) size - got);
        if (rd <= 0) break;
        got += (size_t) rd;
    }
    close(fd);

    gfx_font_t *font = (gfx_font_t *) calloc(1, sizeof(gfx_font_t));
    if (!buf || !font || got != (size_t) size || !stbtt_InitFont(&font->info, buf, 0)) {
        free(buf);
        free(font);
        return NULL;
    }
    font->ttf_buffer = buf;
    font_set_size(font, pixel_height);
    return font;
}

gfx_font_t *gfx_font_at(const gfx_font_t *base, float pixel_height) {
    if (!base) return NULL;
    gfx_font_t *font = (gfx_font_t *) calloc(1, sizeof(gfx_font_t));
    if (!font) return NULL;
    font->info = base->info;
    font_set_size(font, pixel_height);
    return font;
}

void gfx_destroy_font(gfx_font_t *font) {
    if (!font) return;
    for (int i = 0; i < GLYPH_SLOTS; i++) free(font->glyphs[i].alpha);
    free(font->ttf_buffer);
    free(font);
}

int gfx_measure_text_ttf(gfx_font_t *font, const char *str, int *out_w, int *out_h) {
    if (!font || !str) return 0;
    int w = 0;
    while (*str) w += get_glyph(font, next_codepoint(&str))->advance;
    if (out_w) *out_w = w;
    if (out_h) *out_h = (int) ((font->ascent - font->descent) * font->scale);
    return w;
}

void gfx_draw_text_ttf(gfx_surface_t *s, gfx_font_t *font, int x, int y, const char *str, uint32_t color) {
    if (!s || !font || !str) return;
    int baseline = y + (int) (font->ascent * font->scale);
    int alpha = (int) GFX_GET_A(color);
    if (alpha == 0) alpha = 255; /* GFX_RGB() colors carry no alpha */
    color &= 0x00FFFFFF;

    while (*str) {
        const glyph_t *g = get_glyph(font, next_codepoint(&str));
        int gx = x + g->x, gy = baseline + g->y;
        for (int row = 0; g->alpha && row < g->h; row++) {
            if (gy + row < s->clip.y0 || gy + row >= s->clip.y1) continue;
            for (int col = 0; col < g->w; col++) {
                uint32_t a = g->alpha[row * g->w + col];
                if (a) gfx_putpixel_alpha(s, gx + col, gy + row, color | ((a * (uint32_t) alpha / 255) << 24));
            }
        }
        x += g->advance;
    }
}
