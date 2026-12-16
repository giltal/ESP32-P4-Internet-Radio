/*
 * Anti-aliased text for the overlay: 8-bit alpha glyphs baked by tools/make_font.py,
 * blended into an RGB565 frame. Hebrew is laid out right to left (a small subset of
 * the Unicode bidi algorithm: Hebrew runs reversed, Latin and numbers kept in order).
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

typedef struct {
    uint16_t cp;
    uint8_t  w, h;
    int8_t   x, y;          /* top-left of the bitmap from the pen position on the baseline */
    uint8_t  adv;
    uint32_t off;           /* into bmp */
} font_glyph_t;

typedef struct {
    int size, ascent, descent, count;
    const font_glyph_t *glyphs;
    const uint8_t *bmp;
} font_t;

extern const font_t font_s, font_m, font_l, font_xl;   /* text, 20/26/34/46 px */
extern const font_t icon_m, icon_l;                    /* Font Awesome, 26/38 px */
extern const font_t icon_xl;                           /* the weather icons only, 72 px */

/* Font Awesome codepoints, as UTF-8 */
#define ICO_PLAY    "\xEF\x81\x8B"
#define ICO_PAUSE   "\xEF\x81\x8C"
#define ICO_STOP    "\xEF\x81\x8D"
#define ICO_PREV    "\xEF\x81\x88"
#define ICO_NEXT    "\xEF\x81\x91"
#define ICO_STAR    "\xEF\x80\x85"
#define ICO_LIST    "\xEF\x83\x8A"
#define ICO_CLOSE   "\xEF\x80\x8D"
#define ICO_VOL_UP  "\xEF\x80\xA8"
#define ICO_VOL_DN  "\xEF\x80\xA7"
#define ICO_WIFI    "\xEF\x87\xAB"
#define ICO_MUSIC   "\xEF\x80\x81"
#define ICO_REFRESH "\xEF\x80\xA1"
#define ICO_SEARCH  "\xEF\x80\x82"
#define ICO_BKSP    "\xEF\x95\x9A"
#define ICO_DROP    "\xEF\x81\x83"
#define ICO_WIND    "\xEF\x9C\xAE"
#define ICO_PIN     "\xEF\x8F\x85"
#define ICO_GLOBE   "\xEF\x82\xAC"
#define ICO_BACK    "\xEF\x81\x93"   /* chevron left */
#define ICO_FWD     "\xEF\x81\x94"   /* chevron right */

typedef struct {
    uint16_t *px;
    int stride, w, h;
    int cx0, cy0, cx1, cy1;     /* clip rectangle, x1/y1 exclusive */
} canvas_t;

enum { ALIGN_LEFT, ALIGN_CENTER, ALIGN_RIGHT };

/* Width in pixels of the text as it will be drawn */
int  text_width(const font_t *f, const char *utf8);
/* Draw one line; y is the baseline. Text wider than max_w (0 = no limit) is cut
 * with an ellipsis. Returns the drawn width. */
int  text_draw(canvas_t *c, const font_t *f, int x, int y, int max_w, int align, const char *utf8,
               uint16_t color);
/* Same, with a 1-pixel dark shadow under the text (readable over the 3D scene) */
int  text_draw_shadow(canvas_t *c, const font_t *f, int x, int y, int max_w, int align, const char *utf8,
                      uint16_t color);
/* True if the text starts with a right-to-left letter (Hebrew) */
bool text_is_rtl(const char *utf8);
