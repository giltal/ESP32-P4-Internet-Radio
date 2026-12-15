/*
 * Radio 3D — the ESP32-P4 Internet Radio as a launcher app, drawn with the e3d engine.
 *
 * Touch: the buttons; swipe the records or tap a side record to change station; drag the
 * volume bar; the list button opens the station list (drag to scroll, tap to play).
 * The weather in the top bar opens the forecast, where "search city" brings up a Hebrew /
 * English keyboard.
 * Pad: LEFT / RIGHT station, A play / stop, Y pause, X favourite, L1 / R1 volume,
 * START list (UP / DOWN / A / LEFT-RIGHT tabs), UP weather (A search, X refresh),
 * B closes what is open or exits.
 */
#include "app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "font.h"

PAPP_MANIFEST(.id = APP_ID, .name = "Radio 3D", .version = PAPP_APP_VERSION, .main_stack = 16384);

/* ── colours ───────────────────────────────────────────────────────────── */

#define C_TEXT    0xFFFF
#define C_DIM     PAPP_RGB565(150, 160, 180)
#define C_ACCENT  PAPP_RGB565(245, 165, 36)
#define C_RED     PAPP_RGB565(220, 54, 54)
#define C_GLASS   PAPP_RGB565(10, 13, 26)
#define C_CARD    PAPP_RGB565(34, 40, 60)
#define C_LINE    PAPP_RGB565(70, 80, 110)

/* ── layout ────────────────────────────────────────────────────────────── */

#define BAR_Y     392                /* bottom control bar */
#define CTL_Y     436
#define EXIT_X    36                 /* top left, far from the volume (top right) */
#define EXIT_Y    36
#define VOL_X0    608
#define VOL_X1    738
#define VOL_Y     36
#define LIST_X0   400
#define LIST_X1   792
#define LIST_Y0   72
#define LIST_Y1   384
#define LIST_HEAD 50
#define ROW_H     52

enum {
    HIT_NONE, HIT_EXIT, HIT_PLAY, HIT_PREV, HIT_NEXT, HIT_PAUSE, HIT_LIVE, HIT_FAV, HIT_LIST,
    HIT_VOL, HIT_VOL_DN, HIT_VOL_UP, HIT_TAB_FAV, HIT_TAB_ALL, HIT_REFRESH, HIT_ROWS, HIT_WIFI, HIT_STAGE,
    HIT_WX, HIT_WX_SEARCH, HIT_WX_REFRESH, HIT_WX_CLOSE, HIT_WX_PANEL, HIT_KB,
};

/* ── state ─────────────────────────────────────────────────────────────── */

static station_list_t s_list;
static int s_sel;                   /* carousel / list selection in s_list */
static float s_pos;                 /* carousel position, eases to s_sel */
static bool s_list_open;
static float s_list_anim;           /* 0 closed .. 1 open */
static float s_scroll;              /* list scroll in pixels */
static int64_t s_play_at;           /* deferred play after stepping through stations */
static char s_toast[96];
static int64_t s_toast_until;
static papp_thread_t *s_worker;
static volatile bool s_worker_busy;
static bool s_quit;

static papp_surface_t *s_surf;
static uint8_t *s_solid;            /* SCREEN_W x SOLID_H of alpha 255: panels drawn by the PPA */
static uint8_t *s_fade;             /* SCREEN_W x 74: alpha fading out downwards (the top bar) */
#define SOLID_H 400
#define FADE_H  74

/* A translucent rectangle drawn by the PPA (before the CPU draws over it) */
static void ppa_panel(int x, int y, int w, int h, uint16_t col, int alpha)
{
    papp_blit_t b = { .pixels = s_solid, .w = (uint16_t)w, .h = (uint16_t)(h > SOLID_H ? SOLID_H : h),
                      .stride = SCREEN_W, .format = PAPP_BLIT_A8, .flags = PAPP_BLIT_ALPHA, .x = (int16_t)x,
                      .y = (int16_t)y, .color = col, .alpha = (uint8_t)alpha };
    if (w > 0 && h > 0)
        papp_disp_blit(s_surf, &b);
}

static bool overlay_init(void)
{
    s_solid = papp_alloc(SCREEN_W * SOLID_H, PAPP_MEM_LARGE | PAPP_MEM_DMA, 64);
    s_fade = papp_alloc(SCREEN_W * FADE_H, PAPP_MEM_LARGE | PAPP_MEM_DMA, 64);
    if (!s_solid || !s_fade)
        return false;
    memset(s_solid, 255, SCREEN_W * SOLID_H);
    for (int y = 0; y < FADE_H; y++)
        memset(s_fade + y * SCREEN_W, 200 - 200 * y / (FADE_H - 1), SCREEN_W);
    return true;
}

static void toast(const char *msg)
{
    snprintf(s_toast, sizeof(s_toast), "%s", msg);
    s_toast_until = papp_time_us() + 2000000;
}

/* ── drawing helpers ───────────────────────────────────────────────────── */

static inline uint16_t blend(uint16_t d, uint16_t s, unsigned a)
{
    unsigned dr = d >> 11, dg = (d >> 5) & 63, db = d & 31;
    unsigned sr = s >> 11, sg = (s >> 5) & 63, sb = s & 31;
    dr += ((int)(sr - dr) * (int)a) >> 8;
    dg += ((int)(sg - dg) * (int)a) >> 8;
    db += ((int)(sb - db) * (int)a) >> 8;
    return (uint16_t)((dr << 11) | (dg << 5) | db);
}

static void fill_rect(canvas_t *c, int x, int y, int w, int h, uint16_t col, unsigned a)
{
    int x0 = x < c->cx0 ? c->cx0 : x, y0 = y < c->cy0 ? c->cy0 : y;
    int x1 = x + w > c->cx1 ? c->cx1 : x + w, y1 = y + h > c->cy1 ? c->cy1 : y + h;
    for (int py = y0; py < y1; py++) {
        uint16_t *row = c->px + py * c->stride;
        if (a >= 255)
            for (int px = x0; px < x1; px++)
                row[px] = col;
        else
            for (int px = x0; px < x1; px++)
                row[px] = blend(row[px], col, a);
    }
}

/* anti-aliased filled circle (or ring when inner > 0): solid spans inside, coverage only
 * worked out for the pixels near an edge */
static void circle(canvas_t *c, float cx, float cy, float r, float inner, uint16_t col, unsigned a)
{
    int y0 = (int)(cy - r - 1), y1 = (int)(cy + r + 2);
    if (y0 < c->cy0) y0 = c->cy0;
    if (y1 > c->cy1) y1 = c->cy1;
    for (int py = y0; py < y1; py++) {
        uint16_t *row = c->px + py * c->stride;
        float dy = (float)py + 0.5f - cy;
        float oo = (r + 1.f) * (r + 1.f) - dy * dy;
        if (oo <= 0.f)
            continue;
        float ho = sqrtf(oo);                                   /* past this: nothing */
        float ii = (r - 1.f) * (r - 1.f) - dy * dy;
        float hi = ii > 0.f ? sqrtf(ii) : -1.f;                 /* inside this: solid */
        float ri = inner > 0.f ? (inner + 1.f) * (inner + 1.f) - dy * dy : -1.f;
        float hr = ri > 0.f ? sqrtf(ri) : -1.f;                 /* ring: the hole's edge zone */
        int xa = (int)(cx - ho), xb = (int)(cx + ho) + 1;
        if (xa < c->cx0) xa = c->cx0;
        if (xb > c->cx1) xb = c->cx1;
        for (int px = xa; px < xb; px++) {
            float dx = (float)px + 0.5f - cx;
            float adx = dx < 0 ? -dx : dx;
            float cov;
            if (adx < hi && adx > hr) {
                cov = 1.f;
            } else {
                float d = sqrtf(dx * dx + dy * dy);
                cov = r + 0.5f - d;
                if (inner > 0.f && d - (inner - 0.5f) < cov)
                    cov = d - (inner - 0.5f);
                if (cov <= 0.f)
                    continue;
            }
            unsigned aa = cov >= 1.f ? a : (unsigned)(a * cov);
            row[px] = aa >= 255 ? col : blend(row[px], col, aa);
        }
    }
}

static void pill(canvas_t *c, int x, int y, int w, int h, uint16_t col, unsigned a)
{
    float r = h * 0.5f;
    fill_rect(c, x + (int)r, y, w - 2 * (int)r, h, col, a);
    canvas_t cl = *c;               /* the two ends: half circles, clipped */
    if (cl.cx1 > x + (int)r) cl.cx1 = x + (int)r;
    circle(&cl, x + r, y + r, r, 0, col, a);
    cl = *c;
    if (cl.cx0 < x + w - (int)r) cl.cx0 = x + w - (int)r;
    circle(&cl, x + w - r, y + r, r, 0, col, a);
}

static void icon(canvas_t *c, const font_t *f, int cx, int cy, const char *ico, uint16_t col)
{
    /* centred on (cx, cy): baseline from the font's ascent */
    text_draw(c, f, cx, cy + (f->ascent - f->descent) / 2 - 1, 0, ALIGN_CENTER, ico, col);
}

/* ── station helpers ───────────────────────────────────────────────────── */

static int list_count(void)
{
    return (int)stations_count(s_list);
}

static void play_index(int i)
{
    station_t st;
    if (stations_get(s_list, (size_t)i, &st))
        player_play(&st);
    s_play_at = 0;
}

static void step(int d)
{
    int n = list_count();
    if (n <= 0)
        return;
    s_sel = ((s_sel + d) % n + n) % n;
    if (fabsf(s_pos - (float)s_sel) > 5.f)
        s_pos = (float)s_sel - (float)(d > 0 ? 1 : -1);     /* wrapped: turn in from the near side */
    s_play_at = papp_time_us() + 700000;                    /* play once the user stops stepping */
}

static void select_list(station_list_t l, const player_status_t *ps)
{
    s_list = l;
    int i = ps->state != PLAYER_STOPPED ? stations_find(l, ps->station.url) : -1;
    s_sel = i >= 0 ? i : 0;
    s_pos = (float)s_sel;
    s_scroll = 0;
}

static int worker(void *arg)
{
    if (net_state() != NET_UP) {
        const papp_if_net_t *net = net_if();
        int r = net ? net->up(20000) : PAPP_E_UNSUPPORTED;
        net_set_state(r == PAPP_E_OK ? NET_UP : NET_DOWN);
        papp_log("radio3d: wifi %s (%d)\n", r == PAPP_E_OK ? "up" : "down", r);
    }
    if (net_state() == NET_UP && (arg || stations_count(LIST_ALL) == 0))
        stations_refresh();
    s_worker_busy = false;
    return 0;
}

static void start_worker(bool refresh)
{
    if (s_worker_busy)
        return;
    if (s_worker)
        papp_thread_join(s_worker, 0, NULL);
    s_worker_busy = true;
    papp_thread_cfg_t cfg = { .name = "radio_work", .stack_size = 16384, .prio = PAPP_PRIO_LOW, .core = 0,
                             .flags = PAPP_THREAD_STACK_PSRAM };
    s_worker = papp_thread_create(worker, refresh ? (void *)1 : NULL, &cfg);
    if (!s_worker)
        s_worker_busy = false;
}

/* ── overlay ───────────────────────────────────────────────────────────── */

static void fmt_behind(char *out, size_t cap, uint32_t s)
{
    if (s >= 3600)
        snprintf(out, cap, "-%u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    else
        snprintf(out, cap, "-%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
}

static const char *state_text(const player_status_t *ps)
{
    switch (ps->state) {
    case PLAYER_CONNECTING: return ps->error[0] ? ps->error : "מתחבר…";
    case PLAYER_BUFFERING: return "טוען…";
    case PLAYER_PLAYING: return ps->paused ? "מושהה" : ps->behind_s >= 1 ? "מנגן באיחור" : "שידור חי";
    case PLAYER_ERROR: return ps->error[0] ? ps->error : "שגיאה";
    default: return "עצור";
    }
}

/* ── weather ───────────────────────────────────────────────────────────── */

#define WX_X0     40                 /* the forecast panel */
#define WX_X1     760
#define WX_Y0     72
#define WX_Y1     384
#define WX_TOP_X0 220                /* the header readout (a tap opens the panel) */
#define WX_TOP_X1 (VOL_X0 - 50)
#define KB_Y0     120                /* the keyboard panel */
#define KB_KEY_H  58
#define KB_ROW_Y  200
#define KB_U      64
#define KB_GAP    6

static bool s_wx_open;
static float s_wx_anim;

static uint16_t rgb565(uint32_t c)
{
    return (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x1F));
}

static void fmt_temp(char *out, size_t cap, float t)
{
    snprintf(out, cap, "%d°", (int)lroundf(t));
}

/* 0 = Sunday */
static int weekday(int y, int m, int d)
{
    static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3)
        y--;
    return (y + y / 4 - y / 100 + y / 400 + t[(m - 1) % 12] + d) % 7;
}

static void draw_weather_top(canvas_t *c)
{
    weather_t w;
    weather_get(&w);
    if (!w.valid)
        return;
    const char *ico = weather_icon(w.code, w.is_day);
    icon(c, &icon_l, WX_TOP_X0 + 26, 38, ico, rgb565(weather_icon_color(w.code, w.is_day)));
    char t[16];
    fmt_temp(t, sizeof(t), w.temp);
    int tw = text_draw_shadow(c, &font_l, WX_TOP_X0 + 54, 50, 0, ALIGN_LEFT, t, C_TEXT);
    int x = WX_TOP_X0 + 54 + tw + 12, maxw = WX_TOP_X1 - x;
    char line[96];
    snprintf(line, sizeof(line), "%s · %s", w.place, weather_text(w.code));
    text_draw_shadow(c, &font_s, x, 32, maxw, ALIGN_LEFT, line, C_TEXT);
    const weather_day_t *d = &w.days[0];
    char hi[16], lo[16];
    fmt_temp(hi, sizeof(hi), d->tmax);
    fmt_temp(lo, sizeof(lo), d->tmin);
    if (d->rain_pct >= 0)
        snprintf(line, sizeof(line), "%s / %s · גשם %d%%", hi, lo, d->rain_pct);
    else
        snprintf(line, sizeof(line), "%s / %s", hi, lo);
    text_draw_shadow(c, &font_s, x, 56, maxw, ALIGN_LEFT, line, C_DIM);
}

static void draw_weather_panel(canvas_t *c)
{
    if (s_wx_anim < 0.5f)
        return;
    weather_t w;
    weather_get(&w);
    char status[96], buf[96];
    weather_status(status, sizeof(status));

    /* header: the place on the right, search / refresh / close on the left */
    icon(c, &icon_m, WX_X1 - 26, WX_Y0 + 30, ICO_PIN, C_ACCENT);
    text_draw(c, &font_l, WX_X1 - 48, WX_Y0 + 42, 360, ALIGN_RIGHT, w.place, C_TEXT);
    circle(c, WX_X0 + 34, WX_Y0 + 30, 22, 0, C_CARD, 255);
    icon(c, &icon_m, WX_X0 + 34, WX_Y0 + 30, ICO_CLOSE, C_TEXT);
    pill(c, WX_X0 + 70, WX_Y0 + 10, 130, 40, C_ACCENT, 255);
    icon(c, &icon_m, WX_X0 + 92, WX_Y0 + 30, ICO_SEARCH, C_GLASS);
    text_draw(c, &font_s, WX_X0 + 160, WX_Y0 + 37, 80, ALIGN_CENTER, "חפש עיר", C_GLASS);
    circle(c, WX_X0 + 232, WX_Y0 + 30, 22, 0, C_CARD, 255);
    icon(c, &icon_m, WX_X0 + 232, WX_Y0 + 30, ICO_REFRESH, weather_busy() ? C_ACCENT : C_TEXT);
    if (status[0])
        text_draw(c, &font_s, WX_X0 + 280, WX_Y0 + 38, 200, ALIGN_LEFT, status, C_ACCENT);

    if (!w.valid) {
        text_draw(c, &font_m, 400, 240, 600, ALIGN_CENTER,
                  net_state() == NET_UP ? "טוען את התחזית…" : "אין חיבור Wi-Fi", C_DIM);
        return;
    }
    /* now: big icon, temperature, description, humidity and wind */
    icon(c, &icon_xl, WX_X1 - 70, 166, weather_icon(w.code, w.is_day), rgb565(weather_icon_color(w.code, w.is_day)));
    fmt_temp(buf, sizeof(buf), w.temp);
    text_draw(c, &font_xl, WX_X1 - 128, 184, 0, ALIGN_RIGHT, buf, C_TEXT);
    text_draw(c, &font_m, WX_X1 - 240, 160, 300, ALIGN_RIGHT, weather_text(w.code), C_TEXT);
    snprintf(buf, sizeof(buf), "לחות %d%%  ·  רוח %d קמ\"ש", w.humidity, (int)lroundf(w.wind_kmh));
    text_draw(c, &font_s, WX_X1 - 240, 190, 300, ALIGN_RIGHT, buf, C_DIM);

    /* the days, today on the right */
    static const char *const names[] = { "ראשון", "שני", "שלישי", "רביעי", "חמישי", "שישי", "שבת" };
    for (int i = 0; i < w.ndays && i < WEATHER_DAYS; i++) {
        const weather_day_t *d = &w.days[i];
        int cx = WX_X1 - 60 - i * 120;
        fill_rect(c, cx - 54, 222, 108, 150, C_CARD, i == 0 ? 255 : 170);
        text_draw(c, &font_s, cx, 246, 104, ALIGN_CENTER, i == 0 ? "היום" : names[weekday(d->year, d->month, d->day)],
                  i == 0 ? C_ACCENT : C_TEXT);
        icon(c, &icon_l, cx, 284, weather_icon(d->code, true), rgb565(weather_icon_color(d->code, true)));
        char hi[16], lo[16];
        fmt_temp(hi, sizeof(hi), d->tmax);
        fmt_temp(lo, sizeof(lo), d->tmin);
        text_draw(c, &font_m, cx + 2, 336, 0, ALIGN_LEFT, hi, C_TEXT);
        text_draw(c, &font_m, cx - 2, 336, 0, ALIGN_RIGHT, lo, C_DIM);
        if (d->rain_pct >= 0) {
            snprintf(buf, sizeof(buf), "%d%%", d->rain_pct);
            uint16_t rc = d->rain_pct >= 50 ? PAPP_RGB565(90, 160, 250) : C_DIM;
            int bw = text_width(&font_s, buf);
            icon(c, &icon_m, cx - bw / 2 - 12, 356, ICO_DROP, rc);
            text_draw(c, &font_s, cx + 6, 363, 0, ALIGN_CENTER, buf, rc);
        }
    }
}

/* ── on-screen keyboard (the city search) ── */

enum { K_CHAR, K_BKSP, K_SPACE, K_LANG, K_CANCEL, K_OK };
typedef struct {
    const char *label;
    float w;
    int kind;
} kb_key_t;

#define KB_ROWS 4
static const kb_key_t KB_HE[KB_ROWS][11] = {
    { {"ק",1}, {"ר",1}, {"א",1}, {"ט",1}, {"ו",1}, {"ן",1}, {"ם",1}, {"פ",1}, {"",1.6f,K_BKSP} },
    { {"ש",1}, {"ד",1}, {"ג",1}, {"כ",1}, {"ע",1}, {"י",1}, {"ח",1}, {"ל",1}, {"ך",1}, {"ף",1} },
    { {"ז",1}, {"ס",1}, {"ב",1}, {"ה",1}, {"נ",1}, {"מ",1}, {"צ",1}, {"ת",1}, {"ץ",1}, {"-",1} },
    { {"ABC",1.6f,K_LANG}, {"רווח",5,K_SPACE}, {"ביטול",1.6f,K_CANCEL}, {"חפש",2,K_OK} },
};
static const kb_key_t KB_EN[KB_ROWS][11] = {
    { {"q",1}, {"w",1}, {"e",1}, {"r",1}, {"t",1}, {"y",1}, {"u",1}, {"i",1}, {"o",1}, {"p",1}, {"",1.6f,K_BKSP} },
    { {"a",1}, {"s",1}, {"d",1}, {"f",1}, {"g",1}, {"h",1}, {"j",1}, {"k",1}, {"l",1} },
    { {"z",1}, {"x",1}, {"c",1}, {"v",1}, {"b",1}, {"n",1}, {"m",1}, {"-",1}, {"'",1} },
    { {"עב",1.6f,K_LANG}, {"space",5,K_SPACE}, {"cancel",1.6f,K_CANCEL}, {"search",2,K_OK} },
};

static bool s_kb_open;
static bool s_kb_en;
static bool s_kb_pad;               /* the pad moved the cursor: show it */
static int s_kb_row, s_kb_col;
static char s_kb_text[64];
static int s_kb_down_r = -1, s_kb_down_i = -1;   /* the key under the finger */

static const kb_key_t *kb_row(int r, int *n)
{
    const kb_key_t *row = s_kb_en ? KB_EN[r] : KB_HE[r];
    int k = 0;
    while (k < 11 && row[k].w > 0)
        k++;
    *n = k;
    return row;
}

static void kb_key_rect(int r, int i, int *x, int *y, int *w)
{
    int n;
    const kb_key_t *row = kb_row(r, &n);
    float total = 0;
    for (int k = 0; k < n; k++)
        total += row[k].w;
    int tw = (int)(total * KB_U) + (n - 1) * KB_GAP;
    int px = (SCREEN_W - tw) / 2;
    for (int k = 0; k < i; k++)
        px += (int)(row[k].w * KB_U) + KB_GAP;
    *x = px;
    *w = (int)(row[i].w * KB_U);
    *y = KB_ROW_Y + r * (KB_KEY_H + 8);
}

static bool kb_hit(int x, int y, int *r, int *i)
{
    for (int rr = 0; rr < KB_ROWS; rr++) {
        int n;
        kb_row(rr, &n);
        for (int k = 0; k < n; k++) {
            int kx, ky, kw;
            kb_key_rect(rr, k, &kx, &ky, &kw);
            if (x >= kx - KB_GAP / 2 && x < kx + kw + KB_GAP / 2 && y >= ky - 4 && y < ky + KB_KEY_H + 4) {
                *r = rr;
                *i = k;
                return true;
            }
        }
    }
    return false;
}

static void kb_open(void)
{
    s_kb_open = true;
    s_kb_text[0] = 0;
    s_kb_row = 1;
    s_kb_col = 4;
    s_kb_pad = false;
}

static void kb_press(int r, int i)
{
    int n;
    const kb_key_t *row = kb_row(r, &n);
    if (i < 0 || i >= n)
        return;
    const kb_key_t *k = &row[i];
    size_t len = strlen(s_kb_text);
    switch (k->kind) {
    case K_CHAR:
    case K_SPACE: {
        const char *add = k->kind == K_SPACE ? " " : k->label;
        if (len + strlen(add) < sizeof(s_kb_text) && !(k->kind == K_SPACE && (!len || s_kb_text[len - 1] == ' ')))
            strcat(s_kb_text, add);
        break;
    }
    case K_BKSP:
        if (len) {
            len--;
            while (len && ((unsigned char)s_kb_text[len] & 0xC0) == 0x80)
                len--;
            s_kb_text[len] = 0;
        }
        break;
    case K_LANG:
        s_kb_en = !s_kb_en;
        kb_row(s_kb_row, &n);
        if (s_kb_col >= n)
            s_kb_col = n - 1;
        break;
    case K_CANCEL:
        s_kb_open = false;
        break;
    case K_OK:
        if (s_kb_text[0]) {
            weather_search_city(s_kb_text);
            setting_set_int("kb_en.txt", s_kb_en);
        }
        s_kb_open = false;
        break;
    }
}

static void draw_keyboard(canvas_t *c)
{
    /* the text field */
    pill(c, 120, 136, 560, 50, C_CARD, 255);
    icon(c, &icon_m, 650, 161, ICO_SEARCH, C_DIM);
    bool blink = (papp_time_us() / 500000) & 1;
    if (s_kb_text[0]) {
        bool rtl = text_is_rtl(s_kb_text);
        int tw = text_draw(c, &font_m, rtl ? 620 : 150, 170, 460, rtl ? ALIGN_RIGHT : ALIGN_LEFT, s_kb_text, C_TEXT);
        if (blink) {
            int cx = rtl ? 620 - tw - 4 : 150 + tw + 3;
            fill_rect(c, cx, 146, 2, 30, C_ACCENT, 255);
        }
    } else {
        text_draw(c, &font_m, 620, 170, 460, ALIGN_RIGHT, s_kb_en ? "City name" : "שם העיר", C_DIM);
        if (blink)
            fill_rect(c, s_kb_en ? 150 : 624, 146, 2, 30, C_ACCENT, 255);
    }
    for (int r = 0; r < KB_ROWS; r++) {
        int n;
        const kb_key_t *row = kb_row(r, &n);
        for (int i = 0; i < n; i++) {
            int x, y, w;
            kb_key_rect(r, i, &x, &y, &w);
            const kb_key_t *k = &row[i];
            bool hot = k->kind == K_OK;
            bool focus = s_kb_pad && r == s_kb_row && i == s_kb_col;
            uint16_t bg = hot ? C_ACCENT : k->kind == K_CHAR || k->kind == K_SPACE ? PAPP_RGB565(52, 60, 86) : C_CARD;
            bool pressed = s_kb_down_r == r && s_kb_down_i == i;
            if (pressed)
                bg = C_LINE;
            fill_rect(c, x + 3, y, w - 6, KB_KEY_H, bg, 255);
            fill_rect(c, x, y + 3, 3, KB_KEY_H - 6, bg, 255);
            fill_rect(c, x + w - 3, y + 3, 3, KB_KEY_H - 6, bg, 255);
            if (focus) {
                fill_rect(c, x, y - 3, w, 3, C_ACCENT, 255);
                fill_rect(c, x, y + KB_KEY_H, w, 3, C_ACCENT, 255);
            }
            uint16_t fg = hot ? C_GLASS : C_TEXT;
            if (k->kind == K_BKSP)
                icon(c, &icon_m, x + w / 2, y + KB_KEY_H / 2, ICO_BKSP, fg);
            else
                text_draw(c, k->kind == K_CHAR ? &font_l : &font_s, x + w / 2, y + (k->kind == K_CHAR ? 40 : 37),
                          w - 8, ALIGN_CENTER, k->label, fg);
        }
    }
}

static void draw_top(canvas_t *c, const player_status_t *ps)
{
    papp_datetime_t dt;
    if (papp_local_time(&dt)) {
        char clk[8];
        snprintf(clk, sizeof(clk), "%02d:%02d", dt.hour, dt.minute);
        text_draw_shadow(c, &font_l, 76, 48, 0, ALIGN_LEFT, clk, C_TEXT);
    }
    net_state_t ns = net_state();
    icon(c, &icon_m, 192, 37, ICO_WIFI, ns == NET_UP ? C_TEXT : ns == NET_DOWN ? C_RED : C_DIM);
    draw_weather_top(c);

    /* volume */
    int vol = player_get_volume();
    icon(c, &icon_m, VOL_X0 - 26, VOL_Y, ICO_VOL_DN, C_DIM);
    icon(c, &icon_m, VOL_X1 + 28, VOL_Y, ICO_VOL_UP, C_DIM);
    pill(c, VOL_X0, VOL_Y - 4, VOL_X1 - VOL_X0, 8, C_CARD, 230);
    int vx = VOL_X0 + (VOL_X1 - VOL_X0) * vol / 100;
    pill(c, VOL_X0, VOL_Y - 4, vx - VOL_X0 < 8 ? 8 : vx - VOL_X0, 8, C_ACCENT, 255);
    circle(c, (float)vx, VOL_Y, 9, 0, C_TEXT, 255);

    /* exit */
    circle(c, EXIT_X, EXIT_Y, 25, 0, PAPP_RGB565(120, 24, 30), 210);
    circle(c, EXIT_X, EXIT_Y, 25, 23, PAPP_RGB565(240, 110, 110), 200);
    icon(c, &icon_m, EXIT_X, EXIT_Y, ICO_CLOSE, C_TEXT);
}

static void draw_now_playing(canvas_t *c, const player_status_t *ps)
{
    station_t st;
    const char *name = NULL;
    bool have = false;
    int n = list_count();
    /* while stepping, show the station under the cursor; else what plays */
    if (n > 0 && (s_play_at || ps->state == PLAYER_STOPPED) && stations_get(s_list, (size_t)s_sel, &st)) {
        name = st.name;
        have = true;
    } else if (ps->state != PLAYER_STOPPED) {
        name = ps->station.name;
        have = true;
    }
    if (!have) {
        char status[96];
        stations_status(status, sizeof(status));
        text_draw_shadow(c, &font_l, SCREEN_W / 2, 110, 700, ALIGN_CENTER,
                         stations_busy() ? status : n ? "בחר תחנה" : status, C_TEXT);
        return;
    }
    int w = 540;
    text_draw_shadow(c, &font_xl, SCREEN_W / 2, 100, w + 160, ALIGN_CENTER, name, C_TEXT);
    bool same = ps->state != PLAYER_STOPPED && !s_play_at;
    if (same && ps->title[0])
        text_draw_shadow(c, &font_m, SCREEN_W / 2, 138, w + 160, ALIGN_CENTER, ps->title, C_ACCENT);
    char line[128];
    if (same) {
        const char *stt = state_text(ps);
        if (ps->codec[0] && ps->state == PLAYER_PLAYING)
            snprintf(line, sizeof(line), "%s  ·  %s %u kbps", stt, ps->codec, ps->bitrate_kbps);
        else
            snprintf(line, sizeof(line), "%s", stt);
        text_draw_shadow(c, &font_s, SCREEN_W / 2, ps->title[0] ? 166 : 140, w, ALIGN_CENTER, line,
                         ps->state == PLAYER_ERROR ? C_RED : C_DIM);
    } else if (s_play_at) {
        text_draw_shadow(c, &font_s, SCREEN_W / 2, 140, w, ALIGN_CENTER, "עוד רגע…", C_DIM);
    }
}

static void draw_controls(canvas_t *c, const player_status_t *ps, bool fav)
{
    fill_rect(c, 0, BAR_Y, SCREEN_W, 1, C_LINE, 255);

    bool active = ps->state != PLAYER_STOPPED;
    icon(c, &icon_m, 60, CTL_Y, ICO_LIST, s_list_open ? C_ACCENT : C_TEXT);
    icon(c, &icon_m, 140, CTL_Y, ICO_STAR, fav ? C_ACCENT : C_DIM);

    circle(c, 300, CTL_Y, 28, 0, C_CARD, 220);
    icon(c, &icon_m, 300, CTL_Y, ICO_PREV, C_TEXT);
    circle(c, 500, CTL_Y, 28, 0, C_CARD, 220);
    icon(c, &icon_m, 500, CTL_Y, ICO_NEXT, C_TEXT);
    /* play / stop: the accent disc with a soft halo while playing */
    if (ps->state == PLAYER_PLAYING && !ps->paused)
        circle(c, 400, CTL_Y, 44 + ps->level * 0.06f, 39, C_ACCENT, 90);
    circle(c, 400, CTL_Y, 38, 0, C_ACCENT, 255);
    icon(c, &icon_l, active ? 400 : 404, CTL_Y, active ? ICO_STOP : ICO_PLAY, C_GLASS);

    bool can_pause = ps->state == PLAYER_PLAYING;
    circle(c, 592, CTL_Y, 26, 0, ps->paused ? C_ACCENT : C_CARD, 220);
    icon(c, &icon_m, ps->paused ? 595 : 592, CTL_Y, ps->paused ? ICO_PLAY : ICO_PAUSE,
         ps->paused ? C_GLASS : can_pause ? C_TEXT : C_DIM);

    /* LIVE: red when live, the delay when behind */
    char live[16] = "LIVE";
    uint16_t bg = C_CARD, fg = C_DIM;
    if (ps->state == PLAYER_PLAYING && !ps->paused && ps->behind_s < 1) {
        bg = C_RED;
        fg = C_TEXT;
    } else if (ps->state == PLAYER_PLAYING && (ps->paused || ps->behind_s >= 1)) {
        fmt_behind(live, sizeof(live), ps->behind_s);
        fg = C_ACCENT;
    }
    pill(c, 640, CTL_Y - 22, 120, 44, bg, 230);
    text_draw(c, &font_m, 700, CTL_Y + 9, 110, ALIGN_CENTER, live, fg);
}

static void list_geometry(int *x0, int *rows_y0, int *rows_y1)
{
    int w = LIST_X1 - LIST_X0;
    *x0 = LIST_X0 + (int)((1.f - s_list_anim) * (w + 20));
    *rows_y0 = LIST_Y0 + LIST_HEAD;
    *rows_y1 = LIST_Y1 - 26;
}

static void draw_list(canvas_t *c, const player_status_t *ps)
{
    if (s_list_anim <= 0.01f)
        return;
    int x0, ry0, ry1;
    list_geometry(&x0, &ry0, &ry1);
    int x1 = x0 + (LIST_X1 - LIST_X0);
    fill_rect(c, x0, LIST_Y0, 1, LIST_Y1 - LIST_Y0, C_LINE, 255);

    /* tabs: favourites on the right (Hebrew reads from the right) */
    int tw = 150;
    bool fav_tab = s_list == LIST_FAVORITES;
    pill(c, x1 - tw - 10, LIST_Y0 + 8, tw, 34, fav_tab ? C_ACCENT : C_CARD, 255);
    text_draw(c, &font_s, x1 - 10 - tw / 2, LIST_Y0 + 32, tw - 16, ALIGN_CENTER, "מועדפים", fav_tab ? C_GLASS : C_TEXT);
    pill(c, x1 - 2 * tw - 20, LIST_Y0 + 8, tw, 34, !fav_tab ? C_ACCENT : C_CARD, 255);
    text_draw(c, &font_s, x1 - 20 - tw - tw / 2, LIST_Y0 + 32, tw - 16, ALIGN_CENTER, "כל התחנות",
              !fav_tab ? C_GLASS : C_TEXT);
    icon(c, &icon_m, x0 + 28, LIST_Y0 + 25, ICO_REFRESH, stations_busy() ? C_ACCENT : C_DIM);

    canvas_t rc = *c;
    rc.cx0 = x0 > c->cx0 ? x0 : c->cx0;
    rc.cy0 = ry0;
    rc.cy1 = ry1;
    int n = list_count();
    int playing = ps->state != PLAYER_STOPPED ? stations_find(s_list, ps->station.url) : -1;
    int first = (int)(s_scroll / ROW_H);
    for (int i = first; i < n && i <= first + (ry1 - ry0) / ROW_H + 1; i++) {
        station_t st;
        if (!stations_get(s_list, (size_t)i, &st))
            break;
        int y = ry0 + i * ROW_H - (int)s_scroll;
        if (i == s_sel)
            fill_rect(&rc, x0 + 6, y + 2, x1 - x0 - 12, ROW_H - 4, C_CARD, 255);
        if (i == playing)
            fill_rect(&rc, x1 - 10, y + 8, 4, ROW_H - 16, C_ACCENT, 255);
        circle(&rc, (float)(x1 - 30), (float)(y + ROW_H / 2), 9, 0, (uint16_t)(
               ((station_color(st.name) >> 8) & 0xF800) | ((station_color(st.name) >> 5) & 0x07E0) |
               ((station_color(st.name) >> 3) & 0x1F)), 255);
        text_draw(&rc, &font_m, x1 - 50, y + 34, x1 - x0 - 150, ALIGN_RIGHT, st.name,
                  i == playing ? C_ACCENT : C_TEXT);
        char meta[24];
        snprintf(meta, sizeof(meta), st.bitrate ? "%s %u" : "%s", st.codec, st.bitrate);
        text_draw(&rc, &font_s, x0 + 16, y + 33, 90, ALIGN_LEFT, meta, C_DIM);
        if (stations_is_favorite(&st))
            icon(&rc, &icon_m, x0 + 110, y + ROW_H / 2, ICO_STAR, C_ACCENT);
    }
    if (n == 0)
        text_draw(&rc, &font_m, (x0 + x1) / 2, ry0 + 60, x1 - x0 - 30, ALIGN_CENTER,
                  s_list == LIST_FAVORITES ? "אין מועדפים עדיין" : "אין תחנות", C_DIM);
    char status[96];
    stations_status(status, sizeof(status));
    text_draw(c, &font_s, x1 - 14, LIST_Y1 - 6, x1 - x0 - 28, ALIGN_RIGHT, status, C_DIM);
}

static void draw_overlay(canvas_t *c, const player_status_t *ps)
{
    /* the PPA's panels first: it works in memory, under what the CPU draws next */
    papp_blit_t fb = { .pixels = s_fade, .w = SCREEN_W, .h = FADE_H, .format = PAPP_BLIT_A8, .color = 0x0000 };
    papp_disp_blit(s_surf, &fb);
    ppa_panel(0, BAR_Y, SCREEN_W, SCREEN_H - BAR_Y, C_GLASS, 175);
    if (s_list_anim > 0.01f) {
        int x0, ry0, ry1;
        list_geometry(&x0, &ry0, &ry1);
        ppa_panel(x0, LIST_Y0, SCREEN_W - x0, LIST_Y1 - LIST_Y0, C_GLASS, 215);
    }
    if (s_wx_anim > 0.01f)
        ppa_panel(WX_X0, WX_Y0, WX_X1 - WX_X0, WX_Y1 - WX_Y0, C_GLASS, (int)(225 * s_wx_anim));

    station_t cur;
    bool fav = false;
    if (ps->state != PLAYER_STOPPED)
        fav = stations_is_favorite(&ps->station);
    else if (stations_get(s_list, (size_t)s_sel, &cur))
        fav = stations_is_favorite(&cur);
    draw_top(c, ps);
    if (s_wx_anim <= 0.01f)
        draw_now_playing(c, ps);
    draw_list(c, ps);
    draw_weather_panel(c);
    draw_controls(c, ps, fav);

    if (net_state() == NET_DOWN) {
        pill(c, 150, 200, 500, 64, PAPP_RGB565(60, 16, 20), 235);
        text_draw(c, &font_m, 400, 241, 470, ALIGN_CENTER, "אין חיבור Wi-Fi · הקש כאן להגדרה", C_TEXT);
    }
    if (s_toast_until > papp_time_us()) {
        int w = text_width(&font_m, s_toast) + 48;
        pill(c, 400 - w / 2, 330, w, 44, C_CARD, 235);
        text_draw(c, &font_m, 400, 360, 0, ALIGN_CENTER, s_toast, C_TEXT);
    }
    if (s_kb_open) {
        ppa_panel(0, KB_Y0, SCREEN_W, SCREEN_H - KB_Y0, C_GLASS, 245);   /* PPA, then the CPU on top */
        draw_keyboard(c);
    }
}

/* ── input ─────────────────────────────────────────────────────────────── */

static int hit_test(int x, int y)
{
    float dx = x - EXIT_X, dy = y - EXIT_Y;
    if (dx * dx + dy * dy < 32 * 32)
        return HIT_EXIT;
    if (s_kb_open)
        return HIT_KB;
    if (net_state() == NET_DOWN && x >= 150 && x < 650 && y >= 200 && y < 264)
        return HIT_WIFI;
    if (y < 72) {
        if (x >= WX_TOP_X0 && x < WX_TOP_X1)
            return HIT_WX;
        if (x >= VOL_X0 - 6 && x <= VOL_X1 + 6)
            return HIT_VOL;
        if (x >= VOL_X0 - 50 && x < VOL_X0 - 6)
            return HIT_VOL_DN;
        if (x > VOL_X1 + 6 && x < VOL_X1 + 52)
            return HIT_VOL_UP;
        return HIT_NONE;
    }
    if (y >= BAR_Y) {
        static const struct { int x, r, hit; } b[] = {
            { 60, 36, HIT_LIST }, { 140, 36, HIT_FAV }, { 300, 40, HIT_PREV }, { 400, 48, HIT_PLAY },
            { 500, 40, HIT_NEXT }, { 592, 38, HIT_PAUSE }, { 700, 64, HIT_LIVE },
        };
        for (size_t i = 0; i < sizeof(b) / sizeof(b[0]); i++)
            if (x >= b[i].x - b[i].r && x <= b[i].x + b[i].r)
                return b[i].hit;
        return HIT_NONE;
    }
    if (s_wx_open && x >= WX_X0 && x < WX_X1 && y >= WX_Y0 && y < WX_Y1) {
        float cx = x - (WX_X0 + 34), cy = y - (WX_Y0 + 30);
        if (cx * cx + cy * cy < 30 * 30)
            return HIT_WX_CLOSE;
        if (x >= WX_X0 + 66 && x < WX_X0 + 204 && y < WX_Y0 + 56)
            return HIT_WX_SEARCH;
        cx = x - (WX_X0 + 232);
        if (cx * cx + cy * cy < 30 * 30)
            return HIT_WX_REFRESH;
        return HIT_WX_PANEL;
    }
    if (s_list_open) {
        int x0, ry0, ry1;
        list_geometry(&x0, &ry0, &ry1);
        if (x >= x0 && y >= LIST_Y0 && y < LIST_Y1) {
            int x1 = x0 + (LIST_X1 - LIST_X0);
            if (y < ry0) {
                if (x >= x1 - 160)
                    return HIT_TAB_FAV;
                if (x >= x1 - 320)
                    return HIT_TAB_ALL;
                if (x < x0 + 60)
                    return HIT_REFRESH;
                return HIT_NONE;
            }
            return HIT_ROWS;
        }
    }
    return HIT_STAGE;
}

static void toggle_fav(const player_status_t *ps)
{
    station_t st;
    bool have = ps->state != PLAYER_STOPPED && !s_play_at ? (st = ps->station, true)
                                                        : stations_get(s_list, (size_t)s_sel, &st);
    if (!have)
        return;
    bool fav = !stations_is_favorite(&st);
    stations_set_favorite(&st, fav);
    toast(fav ? "נוסף למועדפים" : "הוסר מהמועדפים");
    if (s_list == LIST_FAVORITES) {
        int n = list_count();
        if (s_sel >= n)
            s_sel = n ? n - 1 : 0;
    }
}

static void press(int hit, const player_status_t *ps)
{
    switch (hit) {
    case HIT_EXIT:
        s_quit = true;
        break;
    case HIT_PLAY:
        if (ps->state != PLAYER_STOPPED && !s_play_at)
            player_stop();
        else
            play_index(s_sel);
        break;
    case HIT_PREV:
        step(-1);
        break;
    case HIT_NEXT:
        step(1);
        break;
    case HIT_PAUSE:
        if (ps->paused)
            player_pause(false);
        else if (ps->state == PLAYER_PLAYING)
            player_pause(true);
        break;
    case HIT_LIVE:
        player_go_live();
        break;
    case HIT_FAV:
        toggle_fav(ps);
        break;
    case HIT_WX:
        s_wx_open = !s_wx_open;
        if (s_wx_open)
            s_list_open = false;
        break;
    case HIT_WX_CLOSE:
        s_wx_open = false;
        break;
    case HIT_WX_SEARCH:
        kb_open();
        break;
    case HIT_WX_REFRESH:
        weather_refresh();
        break;
    case HIT_LIST:
        s_list_open = !s_list_open;
        if (s_list_open) {
            s_wx_open = false;
            float y = (float)(s_sel * ROW_H) - 2 * ROW_H;   /* bring the selection into view */
            s_scroll = y < 0 ? 0 : y;
        }
        break;
    case HIT_VOL_DN:
        player_set_volume(player_get_volume() - 5);
        break;
    case HIT_VOL_UP:
        player_set_volume(player_get_volume() + 5);
        break;
    case HIT_TAB_FAV:
        select_list(LIST_FAVORITES, ps);
        break;
    case HIT_TAB_ALL:
        select_list(LIST_ALL, ps);
        break;
    case HIT_REFRESH:
        start_worker(true);
        break;
    case HIT_WIFI:
        if (papp_ui_wifi() == 1) {
            net_set_state(NET_UP);
            if (stations_count(LIST_ALL) == 0)
                start_worker(false);
        }
        break;
    default:
        break;
    }
}

static struct {
    bool down;
    int x0, y0, x, y, hit;
    float scroll0;
    bool dragging;
} T;

static void touch_input(const player_status_t *ps, papp_surface_t *surf)
{
    papp_touch_point_t pts[2];
    int n = papp_disp_touch(surf, pts, 2);
    if (n > 0) {
        int x = pts[0].x, y = pts[0].y;
        if (!T.down) {
            T.down = true;
            T.x0 = T.x = x;
            T.y0 = T.y = y;
            T.hit = hit_test(x, y);
            T.scroll0 = s_scroll;
            T.dragging = false;
        }
        T.x = x;
        T.y = y;
        if (T.hit == HIT_KB) {
            if (!kb_hit(x, y, &s_kb_down_r, &s_kb_down_i))
                s_kb_down_r = s_kb_down_i = -1;
            return;
        }
        if (abs(T.x - T.x0) > 14 || abs(T.y - T.y0) > 14)
            T.dragging = true;
        if (T.hit == HIT_VOL) {
            int v = (x - VOL_X0) * 100 / (VOL_X1 - VOL_X0);
            player_set_volume(v);
        } else if (T.hit == HIT_ROWS && T.dragging) {
            int x0, ry0, ry1;
            list_geometry(&x0, &ry0, &ry1);
            float maxs = (float)(list_count() * ROW_H - (ry1 - ry0));
            s_scroll = T.scroll0 - (float)(T.y - T.y0);
            if (s_scroll > maxs)
                s_scroll = maxs;
            if (s_scroll < 0)
                s_scroll = 0;
        }
        return;
    }
    if (!T.down)
        return;
    T.down = false;
    int dx = T.x - T.x0;
    if (T.hit == HIT_KB) {
        int r, i;
        s_kb_down_r = s_kb_down_i = -1;
        s_kb_pad = false;
        if (kb_hit(T.x, T.y, &r, &i))
            kb_press(r, i);
        return;
    }
    if (T.hit == HIT_VOL)
        return;
    if (!T.dragging) {
        if (T.hit == HIT_ROWS) {
            int x0, ry0, ry1;
            list_geometry(&x0, &ry0, &ry1);
            int i = (int)((T.y0 - ry0 + s_scroll) / ROW_H);
            if (i >= 0 && i < list_count()) {
                s_sel = i;
                s_pos = (float)i;
                play_index(i);
            }
        } else if (T.hit == HIT_STAGE) {
            if (s_wx_open) {
                s_wx_open = false;             /* a tap beside the forecast closes it */
                return;
            }
            if (s_list_open) {
                s_list_open = false;           /* a tap beside the list closes it */
                return;
            }
            /* a tap on a side record plays it */
            scene_state_t tmp = { .pos = s_pos };
            for (int k = -3; k <= 3; k++) {
                if (!k)
                    continue;
                int r, sx = scene_record_x(&tmp, k, &r);
                if (sx >= 0 && abs(T.x0 - sx) < r && T.y0 > 170 && T.y0 < 380) {
                    int n2 = list_count();
                    int i = (int)floorf(s_pos + 0.5f) + k;
                    if (i >= 0 && i < n2) {
                        s_sel = i;
                        play_index(i);
                    }
                    return;
                }
            }
        } else {
            press(T.hit, ps);
        }
    } else if (T.hit == HIT_STAGE && abs(dx) > 60 && abs(dx) > abs(T.y - T.y0)) {
        step(dx < 0 ? 1 : -1);               /* swipe left: the next record comes in from the right */
    }
}

static uint32_t s_prev_buttons;
static int64_t s_repeat_at;

static void pad_input(const player_status_t *ps)
{
    papp_gamepad_t pad;
    uint32_t b = papp_input_gamepad(0, &pad) ? pad.buttons : 0;
    uint32_t edge = b & ~s_prev_buttons;
    int64_t now = papp_time_us();
    uint32_t rep = PAPP_BTN_UP | PAPP_BTN_DOWN | PAPP_BTN_LEFT | PAPP_BTN_RIGHT | PAPP_BTN_L1 | PAPP_BTN_R1;
    if (edge & rep)
        s_repeat_at = now + 400000;
    else if ((b & rep) && now >= s_repeat_at) {
        edge |= b & rep;
        s_repeat_at = now + 110000;
    }
    s_prev_buttons = b;
    if (!edge)
        return;
    if (s_kb_open) {
        int n;
        s_kb_pad = true;
        if (edge & PAPP_BTN_UP && s_kb_row > 0)
            s_kb_row--;
        if (edge & PAPP_BTN_DOWN && s_kb_row + 1 < KB_ROWS)
            s_kb_row++;
        kb_row(s_kb_row, &n);
        if (edge & PAPP_BTN_LEFT && s_kb_col > 0)
            s_kb_col--;
        if (edge & PAPP_BTN_RIGHT)
            s_kb_col++;
        if (s_kb_col >= n)
            s_kb_col = n - 1;
        if (edge & PAPP_BTN_A)
            kb_press(s_kb_row, s_kb_col);
        else if (edge & PAPP_BTN_X)
            kb_press(0, s_kb_en ? 10 : 8);          /* backspace */
        else if (edge & PAPP_BTN_START)
            kb_press(3, 3);                          /* search */
        else if (edge & PAPP_BTN_B)
            s_kb_open = false;
        return;
    }
    if (s_wx_open) {
        if (edge & (PAPP_BTN_B | PAPP_BTN_UP))
            s_wx_open = false;
        if (edge & PAPP_BTN_A)
            kb_open();
        if (edge & PAPP_BTN_X)
            weather_refresh();
        if (edge & PAPP_BTN_L1)
            player_set_volume(player_get_volume() - 5);
        if (edge & PAPP_BTN_R1)
            player_set_volume(player_get_volume() + 5);
        return;
    }
    if (s_list_open) {
        int n = list_count();
        if (edge & PAPP_BTN_UP && s_sel > 0)
            s_sel--;
        if (edge & PAPP_BTN_DOWN && s_sel + 1 < n)
            s_sel++;
        if (edge & (PAPP_BTN_LEFT | PAPP_BTN_RIGHT))
            select_list(s_list == LIST_FAVORITES ? LIST_ALL : LIST_FAVORITES, ps);
        if (edge & PAPP_BTN_A && n) {
            s_pos = (float)s_sel;
            play_index(s_sel);
        }
        if (edge & (PAPP_BTN_B | PAPP_BTN_START))
            s_list_open = false;
        /* keep the selection in view */
        int x0, ry0, ry1;
        list_geometry(&x0, &ry0, &ry1);
        float top = (float)(s_sel * ROW_H), bottom = top + ROW_H;
        if (top < s_scroll)
            s_scroll = top;
        if (bottom > s_scroll + (ry1 - ry0))
            s_scroll = bottom - (ry1 - ry0);
    } else {
        if (edge & PAPP_BTN_LEFT)
            step(-1);
        if (edge & PAPP_BTN_RIGHT)
            step(1);
        if (edge & PAPP_BTN_A)
            press(HIT_PLAY, ps);
        if (edge & PAPP_BTN_START)
            press(HIT_LIST, ps);
        if (edge & PAPP_BTN_UP)
            press(HIT_WX, ps);
        if (edge & PAPP_BTN_B)
            s_quit = true;
    }
    if (edge & PAPP_BTN_X)
        toggle_fav(ps);
    if (edge & PAPP_BTN_Y)
        press(HIT_PAUSE, ps);
    if (edge & PAPP_BTN_SELECT)
        press(HIT_LIVE, ps);
    if (edge & PAPP_BTN_L1)
        player_set_volume(player_get_volume() - 5);
    if (edge & PAPP_BTN_R1)
        player_set_volume(player_get_volume() + 5);
}

/* ── main ──────────────────────────────────────────────────────────────── */

int main(int argc, char **argv)
{
    papp_surface_cfg_t cfg = { .width = SCREEN_W, .height = SCREEN_H, .format = PAPP_PIXFMT_RGB565,
                               .scale = PAPP_SCALE_FIT_ASPECT, .buffers = 2 };
    papp_surface_t *surf = papp_disp_surface_create(&cfg);
    if (!surf) {
        papp_log("radio3d: no display\n");
        return 1;
    }
#define SRAM_LOG(what) papp_log("radio3d: sram %u after " what "\n", (unsigned)papp_mem_free_size(PAPP_MEM_FAST))
    SRAM_LOG("surface");
    data_dir_make();
    stations_init();
    stations_load();
    SRAM_LOG("stations");
    s_surf = surf;
    bool ok = scene_init();
    SRAM_LOG("scene");
    ok = ok && overlay_init() && player_init();
    SRAM_LOG("player");
    if (!ok) {
        papp_log("radio3d: out of memory\n");
        papp_ui_message("Radio 3D", "Not enough memory");
        return 1;
    }
    nowplaying_start();
    weather_start();
    s_kb_en = setting_int("kb_en.txt", 0) != 0;
    start_worker(false);
    SRAM_LOG("threads");

    s_list = stations_count(LIST_FAVORITES) ? LIST_FAVORITES : LIST_ALL;
    station_t last;
    if (player_last_station(&last)) {
        int i = stations_find(s_list, last.url);
        if (i < 0 && s_list == LIST_FAVORITES && stations_find(LIST_ALL, last.url) >= 0)
            s_list = LIST_ALL;
        i = stations_find(s_list, last.url);
        s_sel = i >= 0 ? i : 0;
        player_play(&last);
    }
    s_pos = (float)s_sel;

    int64_t t0 = papp_time_us(), last_t = t0;
    float spin = 0.f;
    while (!s_quit && !papp_exit_requested()) {
        player_status_t ps;
        player_get_status(&ps);
        touch_input(&ps, surf);
        pad_input(&ps);
        if (s_play_at && papp_time_us() >= s_play_at)
            play_index(s_sel);

        int64_t now = papp_time_us();
        float dt = (float)(now - last_t) * 1e-6f;
        last_t = now;
        if (dt > 0.1f)
            dt = 0.1f;
        int n = list_count();
        if (n && s_sel >= n)
            s_sel = n - 1;
        s_pos += ((float)s_sel - s_pos) * (dt * 9.f > 1.f ? 1.f : dt * 9.f);
        s_list_anim += ((s_list_open ? 1.f : 0.f) - s_list_anim) * (dt * 12.f > 1.f ? 1.f : dt * 12.f);
        s_wx_anim += ((s_wx_open ? 1.f : 0.f) - s_wx_anim) * (dt * 14.f > 1.f ? 1.f : dt * 14.f);

        scene_state_t sc = { .count = n, .pos = s_pos, .playing = -1 };
        if (ps.state != PLAYER_STOPPED)
            sc.playing = stations_find(s_list, ps.station.url);
        sc.spinning = ps.state == PLAYER_PLAYING && !ps.paused;
        if (sc.spinning)
            spin += dt;
        int centre = (int)floorf(s_pos + 0.5f);
        for (int k = -4; k <= 4; k++) {
            station_t st;
            sc.colors[k + 4] = stations_get(s_list, (size_t)(centre + k), &st) && centre + k >= 0
                                   ? station_color(st.name) : 0x404040;
        }
        sc.spin = spin;
        player_spectrum(sc.bands);
        sc.level = ps.level / 100.f;

        int stride;
        int64_t ta = papp_time_us();
        uint16_t *px = papp_disp_lock(surf, &stride);
        int64_t tb = papp_time_us();
        scene_draw(px, stride, &sc, (float)(now - t0) * 1e-6f);
        int64_t tc = papp_time_us();
        canvas_t c = { px, stride, SCREEN_W, SCREEN_H, 0, 0, SCREEN_W, SCREEN_H };
        draw_overlay(&c, &ps);
        int64_t td = papp_time_us();
        papp_disp_present(surf);
        int64_t te = papp_time_us();
        static int64_t s_t[5], s_log_at;
        s_t[0] += tb - ta, s_t[1] += tc - tb, s_t[2] += td - tc, s_t[3] += te - td, s_t[4]++;
        if (te >= s_log_at) {
            if (s_t[4])
                papp_log("radio3d: sram %u, %d fps; ms lock %.1f scene %.1f overlay %.1f present %.1f; %s, ring %u%%\n",
                         (unsigned)papp_mem_free_size(PAPP_MEM_FAST), scene_fps(), s_t[0] / 1000.0 / s_t[4], s_t[1] / 1000.0 / s_t[4], s_t[2] / 1000.0 / s_t[4],
                         s_t[3] / 1000.0 / s_t[4], state_text(&ps), ps.buffer_pct);
            scene_log_stats();
            memset(s_t, 0, sizeof(s_t));
            s_log_at = te + 5000000;
        }
    }

    papp_log("radio3d: exit, %d fps\n", scene_fps());
    int64_t tq = papp_time_us();
    player_stop();
    player_quit();                  /* all threads told first, then joined: they end together */
    nowplaying_quit();
    weather_quit();
    stations_cancel();
    nowplaying_stop();
    weather_stop();
    player_shutdown();
    if (s_worker)
        papp_thread_join(s_worker, 25000, NULL);
    scene_destroy();
    stations_free();
    papp_free(s_solid);
    papp_free(s_fade);
    papp_disp_surface_destroy(surf);
    papp_log("radio3d: shut down in %d ms\n", (int)((papp_time_us() - tq) / 1000));
    return 0;
}
