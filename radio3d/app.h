/*
 * Radio 3D: the ESP32-P4 Internet Radio as a PAPP for the ESP32-P4 Launcher.
 *
 *   net.c         stream connections (own HTTP/ICY client over the launcher's sockets / TLS)
 *                 and small HTTPS GETs (the launcher's HTTP client)
 *   player.c      reader thread -> PSRAM ring -> decoder thread (minimp3 / Helix AAC) -> audio
 *   stations.c    radio-browser.info directory, favorites, cache on the SD card
 *   nowplaying.c  song titles from kan.org.il for Kan stations (no ICY titles there)
 *   weather.c     Open-Meteo forecast for one place, found by a city search
 *   scene.c       the e3d scene: record carousel, spectrum bars, floor, sky
 *   ui.c          overlay (text, buttons, station list) and input
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "papp/papp.h"

#define APP_ID    "gil.radio3d"
#define DATA_DIR  "/sd/data/" APP_ID

#define SCREEN_W  800
#define SCREEN_H  480

/* The region: Israel (Hebrew screens, Israeli stations) or International (English screens,
 * one country's stations or the worldwide favourites). Set in main.c from region.txt. */
extern volatile bool g_en;
#define TR(he, en) (g_en ? (en) : (he))

/* ── stations ─────────────────────────────────────────────────────────── */

typedef struct {
    char name[64];
    char url[256];
    char codec[8];          /* "MP3" / "AAC" */
    uint16_t bitrate;       /* kbps, 0 = unknown */
} station_t;

/* ALL: the chosen country's (or the world's) most popular stations; FOUND: a genre or a search */
typedef enum { LIST_FAVORITES = 0, LIST_ALL = 1, LIST_FOUND = 2 } station_list_t;

#define COUNTRY_WORLD "WW"                  /* the country code that means worldwide */

void   stations_init(void);
void   stations_load(const char *cc);       /* favourites and the country's cached list */
void   stations_set_country(const char *cc);   /* swaps LIST_ALL to that country's cache */
const char *stations_country(void);         /* "IL", "DE", ... or COUNTRY_WORLD */
void   stations_refresh(void);              /* download (blocking; call from a worker) */
/* Genre (tag) or name search into LIST_FOUND: the country first, the world added when it
 * has few (blocking; call from a worker). label is what the list shows as its title. */
void   stations_search(const char *tag, const char *name, const char *label);
void   stations_found_label(char *buf, size_t len);
bool   stations_searching(void);
void   stations_free(void);                 /* at exit, after the threads have ended */
void   stations_cancel(void);               /* a refresh under way ends after its current request */
bool   stations_busy(void);
size_t stations_count(station_list_t list);
bool   stations_get(station_list_t list, size_t index, station_t *out);
int    stations_find(station_list_t list, const char *url);   /* index or -1 */
bool   stations_is_favorite(const station_t *st);
void   stations_set_favorite(const station_t *st, bool fav);
void   stations_status(char *buf, size_t len);
uint32_t stations_revision(void);          /* changes when a list or the status changes */

/* Countries in the directory, most stations first (cached on the card) */
typedef struct {
    char name[40];          /* English */
    char cc[4];             /* ISO 3166-1 alpha-2 */
    uint16_t stations;
} country_t;

void   countries_refresh(void);             /* download (blocking; call from a worker) */
size_t countries_count(void);
bool   countries_get(size_t index, country_t *out);
bool   countries_busy(void);
const char *country_name(const char *cc);   /* a known country's name, else cc */

/* ── player ───────────────────────────────────────────────────────────── */

typedef enum {
    PLAYER_STOPPED = 0,
    PLAYER_CONNECTING,
    PLAYER_BUFFERING,
    PLAYER_PLAYING,
    PLAYER_ERROR,
} player_state_t;

typedef struct {
    player_state_t state;
    station_t station;
    char title[160];        /* "Artist - Title", UTF-8 */
    char error[80];
    char codec[8];
    uint32_t sample_rate;
    uint8_t channels;
    uint16_t bitrate_kbps;
    uint8_t buffer_pct;
    uint8_t level;          /* output peak 0..100 */
    bool paused;
    uint32_t behind_s;      /* how far playback trails live (pause buffer) */
} player_status_t;

#define SPECTRUM_BANDS 24

bool player_init(void);
void player_quit(void);        /* tell the threads to end (no wait) */
void player_shutdown(void);
void player_play(const station_t *st);
void player_stop(void);
void player_pause(bool pause);
void player_go_live(void);
void player_set_volume(int volume);
int  player_get_volume(void);
void player_get_status(player_status_t *out);
bool player_last_station(station_t *out);
/* 0..1 per band, smoothed; from the audio being played */
void player_spectrum(float *bands);
/* Song title from the station's website; ignored if the stream sends its own */
void player_set_web_title(const char *station_url, const char *title);

/* ── now playing (Kan) ────────────────────────────────────────────────── */

void nowplaying_start(void);
void nowplaying_quit(void);
void nowplaying_stop(void);
void nowplaying_track(const station_t *st);   /* NULL = nothing to follow */

/* ── weather (weather.c) ── */
#define WEATHER_DAYS 6

typedef struct {
    int year, month, day;
    int code;                       /* WMO weather code */
    float tmax, tmin;
    int rain_pct;                   /* max precipitation probability, -1 = unknown */
} weather_day_t;

typedef struct {
    bool valid;
    float temp;
    int code;
    bool is_day;
    int humidity;
    float wind_kmh;
    int ndays;
    weather_day_t days[WEATHER_DAYS];   /* days[0] = today */
    char place[64];
} weather_t;

void weather_start(void);           /* loads the saved place; fetches once Wi-Fi is up, then every 30 min */
void weather_quit(void);
void weather_stop(void);
void weather_refresh(void);
bool weather_busy(void);
uint32_t weather_revision(void);
void weather_get(weather_t *out);
void weather_search_city(const char *query);   /* Hebrew or English; the best match becomes the place */
void weather_status(char *buf, size_t len);    /* search / fetch trouble (Hebrew), "" when fine */
const char *weather_text(int code);
const char *weather_icon(int code, bool is_day);
uint32_t weather_icon_color(int code, bool is_day);   /* 0xRRGGBB */

/* ── network ──────────────────────────────────────────────────────────── */

typedef enum { NET_STARTING, NET_UP, NET_DOWN } net_state_t;

const papp_if_net_t *net_if(void);
net_state_t net_state(void);
void net_set_state(net_state_t s);
/* GET a URL into a 0-terminated malloc'd buffer (at most max bytes); NULL on failure */
char *http_get(const char *url, const char *headers, size_t max, size_t *len, int *status);
void  url_encode(const char *in, char *out, size_t cap);    /* for a query parameter */

typedef struct stream stream_t;
/* Open an audio stream (follows redirects, sends Icy-MetaData). status = HTTP status or PAPP_E_* */
stream_t *stream_open(const char *url, int *status);
int  stream_read(stream_t *s, void *buf, size_t len, uint32_t timeout_ms);   /* 0 = closed, < 0 error */
int  stream_header(stream_t *s, const char *name, char *out, size_t cap);    /* length or -1 */
void stream_close(stream_t *s);

/* ── settings and files ───────────────────────────────────────────────── */

void  data_dir_make(void);
void *file_load(const char *name, size_t *size);            /* in DATA_DIR; malloc'd */
bool  file_save(const char *name, const void *data, size_t size);
int   setting_int(const char *name, int def);
void  setting_set_int(const char *name, int value);
void  setting_str(const char *name, char *out, size_t cap, const char *def);

/* ── scene / UI ───────────────────────────────────────────────────────── */

typedef struct {
    int    count;           /* stations in the carousel's list */
    float  pos;             /* carousel position (fractional while it turns) */
    int    playing;         /* index of the playing station, -1 = none */
    bool   spinning;        /* the playing record turns */
    float  spin;            /* seconds of spinning so far */
    uint32_t colors[9];     /* label colours of the records around pos: pos-4 .. pos+4 */
    float  bands[SPECTRUM_BANDS];
    float  level;
} scene_state_t;

bool scene_init(void);
void scene_destroy(void);
/* Draws the 3D frame into px (SCREEN_W x SCREEN_H, stride in pixels) */
void scene_draw(uint16_t *px, int stride, const scene_state_t *st, float t);
void scene_log_stats(void);
/* Screen x of the record at carousel offset k (-4..4) from the front, for touch; -1 = hidden */
int  scene_record_x(const scene_state_t *st, int k, int *radius);
int  scene_fps(void);

uint32_t station_color(const char *name);
