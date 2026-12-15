#include "font.h"

#include <string.h>

#define MAX_CPS 200

static const font_glyph_t *glyph(const font_t *f, uint32_t cp)
{
    int lo = 0, hi = f->count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->glyphs[mid].cp == cp)
            return &f->glyphs[mid];
        if (f->glyphs[mid].cp < cp)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return NULL;
}

static const font_glyph_t *glyph_or_fallback(const font_t *f, uint32_t cp)
{
    const font_glyph_t *g = glyph(f, cp);
    return g ? g : glyph(f, '?');
}

static int utf8_decode(const char *s, uint32_t *out, int max)
{
    int n = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p && n < max) {
        uint32_t c = *p++;
        int extra = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
        if (extra < 0) {
            out[n++] = '?';
            continue;
        }
        c &= extra == 0 ? 0x7F : extra == 1 ? 0x1F : extra == 2 ? 0x0F : 0x07;
        for (int k = 0; k < extra; k++) {
            if ((*p & 0xC0) != 0x80) {
                c = '?';
                break;
            }
            c = (c << 6) | (*p++ & 0x3F);
        }
        out[n++] = c;
    }
    return n;
}

/* ── bidi (enough for Hebrew station names and song titles) ───────────── */

enum { BT_N, BT_L, BT_R, BT_EN };

static int bidi_type(uint32_t c)
{
    if ((c >= 0x590 && c <= 0x5FF) || (c >= 0xFB1D && c <= 0xFB4F))
        return BT_R;
    if (c >= '0' && c <= '9')
        return BT_EN;
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= 0xC0 && c <= 0x24F && c != 0xD7 && c != 0xF7) ||
        (c >= 0x370 && c <= 0x4FF) || c == 0xAA || c == 0xB5 || c == 0xBA)
        return BT_L;
    return BT_N;
}

/* European terminators (bidi class ET) */
static bool is_et(uint32_t c)
{
    return c == '%' || c == '#' || c == '$' || c == 0xB0 || c == 0xB1 || (c >= 0xA2 && c <= 0xA5) ||
           c == 0x20AA || c == 0x20AC || c == 0x2030;
}

static uint32_t mirror(uint32_t c)
{
    switch (c) {
    case '(': return ')';
    case ')': return '(';
    case '[': return ']';
    case ']': return '[';
    case '{': return '}';
    case '}': return '{';
    case '<': return '>';
    case '>': return '<';
    case 0xAB: return 0xBB;
    case 0xBB: return 0xAB;
    default: return c;
    }
}

static int first_strong(const uint32_t *c, int n)
{
    for (int i = 0; i < n; i++) {
        int t = bidi_type(c[i]);
        if (t == BT_L || t == BT_R)
            return t;
    }
    return BT_L;
}

bool text_is_rtl(const char *utf8)
{
    uint32_t c[MAX_CPS];
    int n = utf8_decode(utf8, c, MAX_CPS);
    return first_strong(c, n) == BT_R;
}

/* Logical -> visual order, in place */
static void bidi_reorder(uint32_t *c, int n)
{
    int base = first_strong(c, n) == BT_R ? 1 : 0;
    uint8_t type[MAX_CPS], level[MAX_CPS];
    for (int i = 0; i < n; i++)
        type[i] = (uint8_t)bidi_type(c[i]);
    /* W4: one separator between digits is part of the number (12:30, 1.5, 3/4) */
    for (int i = 1; i + 1 < n; i++)
        if (type[i] == BT_N && type[i - 1] == BT_EN && type[i + 1] == BT_EN &&
            (c[i] == '.' || c[i] == ',' || c[i] == ':' || c[i] == '/' || c[i] == '+' || c[i] == '-'))
            type[i] = BT_EN;
    /* W5: terminators next to a number stick to it (57%, 18°, ₪20) */
    for (int i = 0; i < n;) {
        if (!is_et(c[i]) || type[i] != BT_N) {
            i++;
            continue;
        }
        int j = i;
        while (j < n && is_et(c[j]) && type[j] == BT_N)
            j++;
        if ((i > 0 && type[i - 1] == BT_EN) || (j < n && type[j] == BT_EN))
            for (int k = i; k < j; k++)
                type[k] = BT_EN;
        i = j;
    }
    int last_strong = base ? BT_R : BT_L;
    for (int i = 0; i < n; i++) {
        if (type[i] == BT_EN && last_strong == BT_L)
            type[i] = BT_L;                    /* W7: numbers after Latin are Latin */
        if (type[i] == BT_L || type[i] == BT_R)
            last_strong = type[i];
    }
    /* neutrals: the direction of both neighbours if they agree (numbers count as R), else the base */
    for (int i = 0; i < n;) {
        if (type[i] != BT_N) {
            i++;
            continue;
        }
        int j = i;
        while (j < n && type[j] == BT_N)
            j++;
        int before = i > 0 ? (type[i - 1] == BT_EN ? BT_R : type[i - 1]) : (base ? BT_R : BT_L);
        int after = j < n ? (type[j] == BT_EN ? BT_R : type[j]) : (base ? BT_R : BT_L);
        int t = before == after ? before : (base ? BT_R : BT_L);
        for (int k = i; k < j; k++)
            type[k] = (uint8_t)t;
        i = j;
    }
    int maxl = 0;
    for (int i = 0; i < n; i++) {
        if (base)
            level[i] = type[i] == BT_R ? 1 : 2;
        else
            level[i] = type[i] == BT_L ? 0 : type[i] == BT_R ? 1 : 2;
        if (level[i] > maxl)
            maxl = level[i];
        if (level[i] & 1)
            c[i] = mirror(c[i]);
    }
    for (int lv = maxl; lv >= 1; lv--) {
        for (int i = 0; i < n;) {
            if (level[i] < lv) {
                i++;
                continue;
            }
            int j = i;
            while (j < n && level[j] >= lv)
                j++;
            for (int a = i, b = j - 1; a < b; a++, b--) {
                uint32_t t = c[a];
                c[a] = c[b];
                c[b] = t;
                uint8_t l = level[a];
                level[a] = level[b];
                level[b] = l;
            }
            i = j;
        }
    }
}

static int width_cps(const font_t *f, const uint32_t *c, int n)
{
    int w = 0;
    for (int i = 0; i < n; i++) {
        const font_glyph_t *g = glyph_or_fallback(f, c[i]);
        if (g)
            w += g->adv;
    }
    return w;
}

/* Logical text -> visual codepoints that fit max_w (ellipsis if cut) */
static int layout(const font_t *f, const char *utf8, int max_w, uint32_t *c)
{
    int n = utf8_decode(utf8, c, MAX_CPS - 1);
    if (max_w > 0 && width_cps(f, c, n) > max_w) {
        const font_glyph_t *e = glyph_or_fallback(f, 0x2026);
        int ew = e ? e->adv : 0;
        while (n > 0 && width_cps(f, c, n) + ew > max_w)
            n--;
        while (n > 0 && c[n - 1] == ' ')
            n--;
        c[n++] = 0x2026;
    }
    bidi_reorder(c, n);
    return n;
}

int text_width(const font_t *f, const char *utf8)
{
    uint32_t c[MAX_CPS];
    int n = utf8_decode(utf8, c, MAX_CPS);
    return width_cps(f, c, n);
}

static inline uint16_t blend565(uint16_t d, uint16_t s, unsigned a)
{
    unsigned dr = d >> 11, dg = (d >> 5) & 63, db = d & 31;
    unsigned sr = s >> 11, sg = (s >> 5) & 63, sb = s & 31;
    dr += ((int)(sr - dr) * (int)a) >> 8;
    dg += ((int)(sg - dg) * (int)a) >> 8;
    db += ((int)(sb - db) * (int)a) >> 8;
    return (uint16_t)((dr << 11) | (dg << 5) | db);
}

static void draw_glyph(canvas_t *cv, const font_t *f, const font_glyph_t *g, int x, int y, uint16_t color)
{
    int gx = x + g->x, gy = y + g->y;
    const uint8_t *src = f->bmp + g->off;
    for (int r = 0; r < g->h; r++) {
        int py = gy + r;
        if (py < cv->cy0 || py >= cv->cy1)
            continue;
        uint16_t *row = cv->px + py * cv->stride;
        const uint8_t *s = src + r * g->w;
        for (int k = 0; k < g->w; k++) {
            int px = gx + k;
            unsigned a = s[k];
            if (!a || px < cv->cx0 || px >= cv->cx1)
                continue;
            row[px] = a >= 250 ? color : blend565(row[px], color, a + (a >> 7));
        }
    }
}

static int draw_cps(canvas_t *cv, const font_t *f, int x, int y, int align, const uint32_t *c, int n,
                    uint16_t color, int shadow)
{
    int w = width_cps(f, c, n);
    if (align == ALIGN_CENTER)
        x -= w / 2;
    else if (align == ALIGN_RIGHT)
        x -= w;
    int pen = x;
    for (int i = 0; i < n; i++) {
        const font_glyph_t *g = glyph_or_fallback(f, c[i]);
        if (!g)
            continue;
        if (shadow)
            draw_glyph(cv, f, g, pen + shadow, y + shadow, 0x0000);
        draw_glyph(cv, f, g, pen, y, color);
        pen += g->adv;
    }
    return w;
}

int text_draw(canvas_t *cv, const font_t *f, int x, int y, int max_w, int align, const char *utf8, uint16_t color)
{
    uint32_t c[MAX_CPS];
    int n = layout(f, utf8, max_w, c);
    return draw_cps(cv, f, x, y, align, c, n, color, 0);
}

int text_draw_shadow(canvas_t *cv, const font_t *f, int x, int y, int max_w, int align, const char *utf8,
                     uint16_t color)
{
    uint32_t c[MAX_CPS];
    int n = layout(f, utf8, max_w, c);
    return draw_cps(cv, f, x, y, align, c, n, color, f->size >= 30 ? 2 : 1);
}
