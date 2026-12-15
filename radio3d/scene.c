/*
 * The 3D scene: a carousel of vinyl records (one per station, the label in the station's
 * colour, the front one spinning while it plays), a row of spectrum bars behind them on a
 * dark tiled floor, and a night sky. e3d draws it at half size and stretches it to the
 * 800x480 frame; the overlay (main.c) then draws sharp text on top.
 *
 * World axes are e3d's: x is depth (away from the camera), y up, z right.
 */
#include "app.h"

#include <math.h>
#include "e3d.h"

#define RENDER_SCALE 50
#define FOCAL        600.f          /* pixels per unit at depth 1, on the 800x480 frame */
#define CAM_Y        40.f
#define CAM_PITCH    (-8.f)
#define FLOOR_Y      (-70.f)

#define REC_R        46.f            /* record radius */
#define REC_HALF     2.6f            /* half thickness */
#define LABEL_R      17.f
#define CAR_CX       430.f           /* carousel centre (depth) */
#define CAR_R        150.f
#define CAR_ZS       1.45f           /* the carousel ellipse is wider than deep */
#define CAR_STEP     30.f            /* degrees between records */
#define REC_Y        (-13.f)         /* the front record's centre lands near row 270 */

#define BAR_X        640.f
#define BAR_SPAN     330.f
#define BAR_W        17.f

#define RAD          0.01745329f

static e3d_t *s_e;
static e3d_mesh *s_vinyl, *s_label, *s_dot, *s_bar, *s_floor, *s_ring;
static int s_horizon_full;           /* horizon row on the 800x480 frame */
static int s_fps, s_frames;
static int64_t s_fps_t0;

static uint16_t rgb565(uint32_t c)
{
    return (uint16_t)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F));
}

static uint32_t mix(uint32_t a, uint32_t b, float t)
{
    int r = (int)(((a >> 16) & 255) + (((int)((b >> 16) & 255) - (int)((a >> 16) & 255)) * t));
    int g = (int)(((a >> 8) & 255) + (((int)((b >> 8) & 255) - (int)((a >> 8) & 255)) * t));
    int bl = (int)((a & 255) + (((int)(b & 255) - (int)(a & 255)) * t));
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)bl;
}

/* ── meshes ────────────────────────────────────────────────────────────── */

#define SEG 40

/* A record facing -x (the camera): grooved rings from REC_R in to LABEL_R, a flat back,
 * the rim. The label is its own mesh so each record gets its station's colour. */
static e3d_mesh *make_vinyl(void)
{
    static const float frac[] = { 1.f, .945f, .855f, .8f, .71f, .655f, .565f, .51f, .43f };
    float rings[sizeof(frac) / sizeof(frac[0]) + 1];
    const int nr = (int)(sizeof(rings) / sizeof(rings[0]));
    for (int r = 0; r < nr - 1; r++)
        rings[r] = frac[r] * REC_R;
    rings[nr - 1] = LABEL_R;
    int nverts = nr * SEG + SEG + 1, ntris = (nr - 1) * SEG * 2 + SEG * 2 + SEG;
    e3d_mesh *m = e3d_mesh_create(nverts, ntris);
    if (!m)
        return NULL;
    int v = 0, t = 0;
    for (int r = 0; r < nr; r++)
        for (int s = 0; s < SEG; s++, v++) {
            float a = (float)s / SEG * 6.2831853f;
            m->pos[v][0] = -REC_HALF;
            m->pos[v][1] = cosf(a) * rings[r];
            m->pos[v][2] = sinf(a) * rings[r];
        }
    int back = v;
    for (int s = 0; s < SEG; s++, v++) {
        float a = (float)s / SEG * 6.2831853f;
        m->pos[v][0] = REC_HALF;
        m->pos[v][1] = cosf(a) * REC_R;
        m->pos[v][2] = sinf(a) * REC_R;
    }
    int center = v;
    m->pos[v][0] = REC_HALF;
    m->pos[v][1] = m->pos[v][2] = 0.f;
    for (int r = 0; r + 1 < nr; r++) {
        int shade = (r & 1) ? 38 : 20;          /* grooves: alternating rings */
        for (int s = 0; s < SEG; s++) {
            int a0 = r * SEG + s, a1 = r * SEG + (s + 1) % SEG;
            int b0 = (r + 1) * SEG + s, b1 = (r + 1) * SEG + (s + 1) % SEG;
            /* wound so (v0 - v1) x (v2 - v1) points at -x: the mesh has a hole (the label),
             * so e3d_mesh_finish can't turn it outward for us */
            e3d_tri *tr = &m->tris[t++];
            *tr = (e3d_tri){ .v = { (uint16_t)a0, (uint16_t)a1, (uint16_t)b0 }, .r = (uint8_t)shade,
                             .g = (uint8_t)shade, .b = (uint8_t)(shade + 6) };
            tr = &m->tris[t++];
            *tr = (e3d_tri){ .v = { (uint16_t)a1, (uint16_t)b1, (uint16_t)b0 }, .r = (uint8_t)shade,
                             .g = (uint8_t)shade, .b = (uint8_t)(shade + 6) };
        }
    }
    for (int s = 0; s < SEG; s++) {             /* rim */
        int f0 = s, f1 = (s + 1) % SEG, k0 = back + s, k1 = back + (s + 1) % SEG;
        m->tris[t++] = (e3d_tri){ .v = { (uint16_t)f0, (uint16_t)k0, (uint16_t)f1 }, .r = 60, .g = 60, .b = 70 };
        m->tris[t++] = (e3d_tri){ .v = { (uint16_t)f1, (uint16_t)k0, (uint16_t)k1 }, .r = 60, .g = 60, .b = 70 };
    }
    for (int s = 0; s < SEG; s++)               /* back */
        m->tris[t++] = (e3d_tri){ .v = { (uint16_t)center, (uint16_t)(back + (s + 1) % SEG), (uint16_t)(back + s) },
                                  .r = 24, .g = 24, .b = 28 };
    m->ntris = t;
    e3d_mesh_finish(m, 35.f);
    return m;
}

/* A flat disc facing -x at depth x, centre (y, z) */
static e3d_mesh *make_disc(float radius, float x, float y, float z, int seg)
{
    e3d_mesh *m = e3d_mesh_create(seg + 1, seg);
    if (!m)
        return NULL;
    m->pos[0][0] = x;
    m->pos[0][1] = y;
    m->pos[0][2] = z;
    for (int s = 0; s < seg; s++) {
        float a = (float)s / seg * 6.2831853f;
        m->pos[s + 1][0] = x;
        m->pos[s + 1][1] = y + cosf(a) * radius;
        m->pos[s + 1][2] = z + sinf(a) * radius;
        m->tris[s] = (e3d_tri){ .v = { 0, (uint16_t)(1 + s), (uint16_t)(1 + (s + 1) % seg) }, .r = 255, .g = 255,
                                .b = 255 };
    }
    e3d_mesh_finish(m, 10.f);
    return m;
}

/* A flat ring (annulus) lying on the floor plane, for the glow under the playing record */
static e3d_mesh *make_ring(float r0, float r1, int seg)
{
    e3d_mesh *m = e3d_mesh_create(seg * 2, seg * 2);
    if (!m)
        return NULL;
    for (int s = 0; s < seg; s++) {
        float a = (float)s / seg * 6.2831853f;
        m->pos[s][0] = cosf(a) * r0;
        m->pos[s][1] = 0.f;
        m->pos[s][2] = sinf(a) * r0;
        m->pos[seg + s][0] = cosf(a) * r1;
        m->pos[seg + s][1] = 0.f;
        m->pos[seg + s][2] = sinf(a) * r1;
    }
    for (int s = 0; s < seg; s++) {
        int a0 = s, a1 = (s + 1) % seg, b0 = seg + s, b1 = seg + (s + 1) % seg;
        m->tris[2 * s] = (e3d_tri){ .v = { (uint16_t)a0, (uint16_t)a1, (uint16_t)b0 }, .r = 255, .g = 255, .b = 255 };
        m->tris[2 * s + 1] = (e3d_tri){ .v = { (uint16_t)a1, (uint16_t)b1, (uint16_t)b0 }, .r = 255, .g = 255,
                                        .b = 255 };
    }
    e3d_mesh_finish(m, 10.f);
    return m;
}

/* A unit box: x, z in -0.5..0.5, y in 0..1 (its base on the floor) */
static e3d_mesh *make_box(void)
{
    static const signed char face[6][4][3] = {
        { { -1, 0, -1 }, { -1, 1, -1 }, { -1, 1, 1 }, { -1, 0, 1 } },
        { { 1, 0, 1 }, { 1, 1, 1 }, { 1, 1, -1 }, { 1, 0, -1 } },
        { { -1, 1, -1 }, { 1, 1, -1 }, { 1, 1, 1 }, { -1, 1, 1 } },
        { { -1, 0, 1 }, { 1, 0, 1 }, { 1, 0, -1 }, { -1, 0, -1 } },
        { { -1, 0, 1 }, { -1, 1, 1 }, { 1, 1, 1 }, { 1, 0, 1 } },
        { { 1, 0, -1 }, { 1, 1, -1 }, { -1, 1, -1 }, { -1, 0, -1 } },
    };
    e3d_mesh *m = e3d_mesh_create(24, 12);
    if (!m)
        return NULL;
    for (int f = 0; f < 6; f++) {
        for (int k = 0; k < 4; k++) {
            m->pos[f * 4 + k][0] = face[f][k][0] * 0.5f;
            m->pos[f * 4 + k][1] = (float)face[f][k][1];
            m->pos[f * 4 + k][2] = face[f][k][2] * 0.5f;
        }
        for (int t = 0; t < 2; t++)
            m->tris[f * 2 + t] = (e3d_tri){ .v = { (uint16_t)(f * 4), (uint16_t)(f * 4 + 1 + t),
                                                   (uint16_t)(f * 4 + 2 + t) },
                                            .r = 255, .g = 255, .b = 255 };
    }
    e3d_mesh_finish(m, 40.f);
    return m;
}

/* ── sky ───────────────────────────────────────────────────────────────── */

static uint16_t s_sky[SCREEN_H];
static uint16_t s_haze;

static void sky_row(uint16_t *row, int y, int w, void *ctx)
{
    /* rows are in render pixels: scale to the 800x480 frame's horizon */
    int fy = y * SCREEN_W / w;
    if (fy >= s_horizon_full) {
        for (int x = 0; x < w; x++)
            row[x] = s_haze;
        return;
    }
    uint16_t c = s_sky[fy];
    for (int x = 0; x < w; x++)
        row[x] = c;
    /* a few fixed stars */
    uint32_t h = (uint32_t)y * 2654435761u;
    for (int k = 0; k < 3; k++) {
        h = h * 1103515245u + 12345u;
        if ((h >> 28) < 3) {
            int x = (int)((h >> 8) % (uint32_t)w);
            row[x] = (h >> 20) & 1 ? 0xFFFF : 0xBDF7;
        }
    }
}

static void sky_setup(void)
{
    s_horizon_full = (int)(SCREEN_H * 0.5f - FOCAL * tanf(-CAM_PITCH * RAD) + 0.5f);
    for (int y = 0; y < SCREEN_H; y++) {
        float u = s_horizon_full > 0 ? (float)y / (float)s_horizon_full : 1.f;
        if (u > 1.f)
            u = 1.f;
        s_sky[y] = rgb565(mix(0x04050C, 0x2B1850, u * u));
    }
    s_haze = rgb565(0x1A1230);
}

/* ── public ────────────────────────────────────────────────────────────── */

/* e3d puts its tile buffers in internal SRAM while that leaves it 48 KB, but the launcher's
 * Wi-Fi and SD card drivers need more than that while a stream plays (TLS included). One
 * 800-wide tile (~92 KB) in SRAM is most of e3d's speed; a ballast block held while e3d is
 * made keeps the second one in PSRAM. */
#define TILE_SRAM     (92 * 1024)
#define SRAM_LEFT     (72 * 1024)   /* free after the first tile: under 48 KB + 25 KB = no second */

bool scene_init(void)
{
    size_t fr = papp_mem_free_size(PAPP_MEM_FAST);
    void *ballast = fr > TILE_SRAM + SRAM_LEFT + 4096 ? papp_alloc(fr - TILE_SRAM - SRAM_LEFT, PAPP_MEM_FAST, 0) : NULL;
    s_e = e3d_create(SCREEN_W, SCREEN_H, 2);
    papp_free(ballast);
    s_vinyl = make_vinyl();
    s_label = make_disc(LABEL_R, -REC_HALF - 0.6f, 0, 0, 28);
    s_dot = make_disc(2.6f, -REC_HALF - 1.2f, 0, 10.f, 10);
    s_bar = make_box();
    s_ring = make_ring(REC_R * 0.8f, REC_R * 1.25f, 40);
    s_floor = e3d_mesh_floor(-200, -900, 1600, 900, FLOOR_Y, 16, 0x161C34, 0x0E1224);
    if (!s_e || !s_vinyl || !s_label || !s_dot || !s_bar || !s_ring || !s_floor)
        return false;
    e3d_set_render_scale(s_e, RENDER_SCALE);
    e3d_set_focal(s_e, FOCAL);
    sky_setup();
    e3d_set_background_rows(s_e, sky_row, NULL);
    e3d_params *par = e3d_params_get(s_e);
    par->ambient = 0.42f;
    par->diffuse = 0.85f;
    par->specular = 0.9f;
    par->shininess = 24.f;
    par->shadows = true;
    par->shadow_y = FLOOR_Y + 0.5f;
    par->shadow_dark = 0.45f;
    par->fog_density = 0.0011f;
    par->fog_rgb565 = s_haze;
    par->fog_keep_bg = true;
    par->dither = true;
    *e3d_cam(s_e) = (e3d_camera){ .pos = { 0, CAM_Y, 0 }, .pitch = CAM_PITCH };
    s_fps_t0 = papp_time_us();
    return true;
}

void scene_destroy(void)
{
    if (s_e)
        e3d_destroy(s_e);
    e3d_mesh_free(s_vinyl);
    e3d_mesh_free(s_label);
    e3d_mesh_free(s_dot);
    e3d_mesh_free(s_bar);
    e3d_mesh_free(s_ring);
    e3d_mesh_free(s_floor);
}

static void record_pos(float k, float out[3], float *yaw)
{
    float a = k * CAR_STEP;
    out[0] = CAR_CX - CAR_R * cosf(a * RAD);
    out[1] = REC_Y;
    out[2] = CAR_R * CAR_ZS * sinf(a * RAD);
    *yaw = -a * 0.55f;
}

static bool project(const float p[3], float *sx, float *sy, float *depth)
{
    float cp = cosf(CAM_PITCH * RAD), sp = sinf(CAM_PITCH * RAD);
    float d[3] = { p[0], p[1] - CAM_Y, p[2] };
    float dep = d[0] * cp + d[1] * sp;
    if (dep < 1.f)
        return false;
    float up = -d[0] * sp + d[1] * cp;
    *sx = SCREEN_W * 0.5f + FOCAL * d[2] / dep;
    *sy = SCREEN_H * 0.5f - FOCAL * up / dep;
    *depth = dep;
    return true;
}

int scene_record_x(const scene_state_t *st, int k, int *radius)
{
    float frac = st->pos - floorf(st->pos + 0.5f);
    float p[3], yaw, sx, sy, dep;
    record_pos((float)k - frac, p, &yaw);
    if (!project(p, &sx, &sy, &dep))
        return -1;
    if (radius)
        *radius = (int)(REC_R * FOCAL / dep);
    return (int)sx;
}

void scene_draw(uint16_t *px, int stride, const scene_state_t *st, float t)
{
    e3d_t *e = s_e;
    float la = t * 0.25f;
    *e3d_light_get(e) = (e3d_light){ .pos = { 120.f + 60.f * cosf(la), 420.f, -260.f + 120.f * sinf(la) },
                                     .r = 255, .g = 246, .b = 236 };
    e3d_begin(e, px, stride);

    e3d_object o;
    e3d_object_init(&o, s_floor);
    o.flags = E3D_FLOOR;
    e3d_draw(e, &o);

    /* the glow ring under the front record while it plays */
    int centre = (int)floorf(st->pos + 0.5f);
    float frac = st->pos - (float)centre;
    if (st->playing >= 0 && st->count > 0) {
        float p[3], yaw;
        record_pos((float)(st->playing - centre) - frac, p, &yaw);
        float pulse = 0.55f + 0.45f * st->level;
        uint32_t c = st->colors[4 + (st->playing - centre < -4 ? -4 : st->playing - centre > 4 ? 4 : st->playing - centre)];
        e3d_object_init(&o, s_ring);
        e3d_move(&o.m, p[0], FLOOR_Y + 0.8f, p[2]);
        o.flags = E3D_UNLIT | E3D_NO_SHADOW | E3D_DOUBLE_SIDED;
        o.color = (int32_t)mix(0x101020, c, pulse);
        e3d_draw(e, &o);
    }

    /* spectrum bars along the back */
    for (int b = 0; b < SPECTRUM_BANDS; b++) {
        float z = -BAR_SPAN + (2.f * BAR_SPAN) * ((float)b + 0.5f) / SPECTRUM_BANDS;
        float x = BAR_X + 0.0009f * z * z * 0.6f;        /* a slight arc around the carousel */
        float h = 6.f + 190.f * st->bands[b];
        e3d_object_init(&o, s_bar);
        e3d_mat sc, mv;
        e3d_scale(&sc, BAR_W, h, BAR_W);
        e3d_move(&mv, x, FLOOR_Y, z);
        e3d_mul(&mv, &sc);
        o.m = mv;
        float hue = (float)b / (SPECTRUM_BANDS - 1);
        uint32_t base = hue < 0.5f ? mix(0x18D4F0, 0x7A4CFF, hue * 2.f) : mix(0x7A4CFF, 0xFF3FA4, hue * 2.f - 1.f);
        o.color = (int32_t)mix(mix(base, 0x000000, 0.45f), base, st->bands[b]);
        e3d_draw(e, &o);
    }

    /* records, back to front does not matter (depth buffer) */
    for (int k = -4; k <= 4; k++) {
        int idx = centre + k;
        if (st->count <= 0 || idx < 0 || idx >= st->count)
            continue;
        float p[3], yaw;
        record_pos((float)k - frac, p, &yaw);
        float spin = (idx == st->playing && st->spinning) ? -st->spin * 200.f : 0.f;   /* 33 rpm, give or take */
        e3d_mat place, turn, rot;
        e3d_move(&place, p[0], p[1], p[2]);
        e3d_rotate(&turn, 0, yaw, 0);
        e3d_rotate(&rot, spin, 0, 0);
        e3d_mul(&place, &turn);
        e3d_mul(&place, &rot);

        e3d_object_init(&o, s_vinyl);
        o.m = place;
        e3d_draw(e, &o);
        e3d_object_init(&o, s_label);
        o.m = place;
        o.flags = E3D_DOUBLE_SIDED | E3D_NO_SHADOW;
        o.color = (int32_t)st->colors[4 + k];
        e3d_draw(e, &o);
        e3d_object_init(&o, s_dot);
        o.m = place;
        o.flags = E3D_DOUBLE_SIDED | E3D_NO_SHADOW | E3D_UNLIT;
        o.color = 0xF4F4F4;
        e3d_draw(e, &o);
    }
    e3d_end(e);

    s_frames++;
    int64_t now = papp_time_us();
    if (now - s_fps_t0 >= 1000000) {
        s_fps = (int)(s_frames * 1000000LL / (now - s_fps_t0));
        s_frames = 0;
        s_fps_t0 = now;
    }
}

int scene_fps(void)
{
    return s_fps;
}

void scene_log_stats(void)
{
    const e3d_stats *st = e3d_get_stats(s_e);
    papp_log("radio3d: e3d tris %d/%d geo %d us raster %d us (bg %d tris %d copy %d) chunks %d/%d sram, tiles in psram %d\n",
             st->tris_drawn, st->tris_in, st->t_geom_us, st->t_raster_us, st->t_bg_us, st->t_tris_us, st->t_copy_us,
             st->prim_chunks_sram, st->prim_chunks, st->tile_bufs_psram);
}
