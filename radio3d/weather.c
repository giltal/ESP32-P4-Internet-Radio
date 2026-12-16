/*
 * Weather from Open-Meteo (free, no key): current conditions and a 6-day forecast for one
 * place. The place is found by a city search (OpenStreetMap Nominatim, Open-Meteo geocoding
 * as the fallback) and kept in weather.txt; the default is Tel Aviv. Ported from the
 * firmware's main/weather.c onto the launcher's threads and HTTP.
 *
 * Open-Meteo is fetched over plain HTTP: a TLS handshake needs ~40 KB of internal SRAM,
 * which isn't there while an HTTPS stream plays next to the 3D engine. Nominatim only
 * speaks HTTPS, so it is asked only when that much SRAM is free.
 */
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

#define REFRESH_US  (30LL * 60 * 1000000)
#define RETRY_US    (30LL * 1000000)
#define BODY_MAX    16384
#define TLS_SRAM    (48 * 1024)

static papp_mutex_t *s_lock;
static papp_thread_t *s_thread;
static volatile bool s_quit;
static volatile bool s_kick;            /* fetch now */
static weather_t s_wx;
static volatile uint32_t s_rev;
static char s_place[64] = "תל אביב";
static double s_lat = 32.0853, s_lon = 34.7818;
static char s_query[64];                /* pending city search, "" = none */
static char s_status[96];
static volatile bool s_busy;

/* ── codes ─────────────────────────────────────────────────────────────── */

const char *weather_text(int code)
{
    switch (code) {
    case 0: return TR("בהיר", "Clear");
    case 1: return TR("בהיר ברובו", "Mostly clear");
    case 2: return TR("מעונן חלקית", "Partly cloudy");
    case 3: return TR("מעונן", "Cloudy");
    case 45: case 48: return TR("ערפל", "Fog");
    case 51: case 53: case 55: case 56: case 57: return TR("טפטוף", "Drizzle");
    case 61: return TR("גשם קל", "Light rain");
    case 63: return TR("גשם", "Rain");
    case 65: return TR("גשם חזק", "Heavy rain");
    case 66: case 67: return TR("גשם קופא", "Freezing rain");
    case 71: case 73: case 75: case 77: return TR("שלג", "Snow");
    case 80: case 81: return TR("ממטרים", "Showers");
    case 82: return TR("ממטרים חזקים", "Heavy showers");
    case 85: case 86: return TR("ממטרי שלג", "Snow showers");
    case 95: return TR("סופת רעמים", "Thunderstorm");
    case 96: case 99: return TR("סופת רעמים וברד", "Thunderstorm with hail");
    default: return "";
    }
}

#define FA_SUN            "\xEF\x86\x85"   /* F185 */
#define FA_MOON           "\xEF\x86\x86"   /* F186 */
#define FA_CLOUD_SUN      "\xEF\x9B\x84"   /* F6C4 */
#define FA_CLOUD_MOON     "\xEF\x9B\x83"   /* F6C3 */
#define FA_CLOUD          "\xEF\x83\x82"   /* F0C2 */
#define FA_SMOG           "\xEF\x9D\x9F"   /* F75F */
#define FA_CLOUD_RAIN     "\xEF\x9C\xBD"   /* F73D */
#define FA_CLOUD_SHOWERS  "\xEF\x9D\x80"   /* F740 */
#define FA_CLOUD_SUN_RAIN "\xEF\x9D\x83"   /* F743 */
#define FA_SNOWFLAKE      "\xEF\x8B\x9C"   /* F2DC */
#define FA_BOLT           "\xEF\x83\xA7"   /* F0E7 */

const char *weather_icon(int code, bool is_day)
{
    if (code == 0) return is_day ? FA_SUN : FA_MOON;
    if (code == 1 || code == 2) return is_day ? FA_CLOUD_SUN : FA_CLOUD_MOON;
    if (code == 3) return FA_CLOUD;
    if (code == 45 || code == 48) return FA_SMOG;
    if (code >= 51 && code <= 61) return FA_CLOUD_RAIN;
    if (code >= 63 && code <= 67) return FA_CLOUD_SHOWERS;
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return FA_SNOWFLAKE;
    if (code >= 80 && code <= 82) return is_day ? FA_CLOUD_SUN_RAIN : FA_CLOUD_RAIN;
    if (code >= 95) return FA_BOLT;
    return FA_CLOUD;
}

uint32_t weather_icon_color(int code, bool is_day)
{
    if (code == 0) return is_day ? 0xFFB52E : 0xF2E6B8;                 /* warm sun / pale moon */
    if (code == 1 || code == 2) return is_day ? 0xFFCF6B : 0xB8C4E0;    /* sun through clouds / moonlit */
    if (code == 3) return 0xC9D1DC;                                     /* overcast grey */
    if (code == 45 || code == 48) return 0x9AA4B1;                      /* fog */
    if (code >= 51 && code <= 61) return 0x6CB4EE;                      /* drizzle, light rain */
    if (code >= 63 && code <= 67) return 0x3D84F5;                      /* heavy rain */
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return 0xBFE6FF;   /* icy snow */
    if (code >= 80 && code <= 82) return is_day ? 0x5FC6D8 : 0x6CB4EE;  /* sunny showers */
    if (code >= 95) return 0xFFE14D;                                    /* lightning */
    return 0xC9D1DC;
}

/* ── fetching ──────────────────────────────────────────────────────────── */

static void set_status(const char *s)
{
    papp_mutex_lock(s_lock);
    snprintf(s_status, sizeof(s_status), "%s", s ? s : "");
    papp_mutex_unlock(s_lock);
    s_rev++;
}

/* GET url -> parsed JSON (the caller deletes it); NULL when it failed (*reached false: no reply) */
static cJSON *get_json(const char *url, bool *reached)
{
    size_t len = 0;
    int status = 0;
    char *body = http_get(url, NULL, BODY_MAX, &len, &status);
    if (reached)
        *reached = status > 0;
    cJSON *root = body ? cJSON_Parse(body) : NULL;
    if (!root)
        papp_log("radio3d: weather GET %s -> %d\n", url, status);
    free(body);
    return root;
}

static double num(const cJSON *o, const char *key, double def)
{
    const cJSON *v = cJSON_GetObjectItem(o, key);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

static double arr_num(const cJSON *o, const char *key, int i, double def)
{
    const cJSON *v = cJSON_GetArrayItem(cJSON_GetObjectItem(o, key), i);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

static bool fetch_forecast(void)
{
    char url[400];
    papp_mutex_lock(s_lock);
    double lat = s_lat, lon = s_lon;
    papp_mutex_unlock(s_lock);
    snprintf(url, sizeof(url),
             "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m,is_day"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
             "&timezone=auto&forecast_days=%d", lat, lon, WEATHER_DAYS);
    cJSON *root = get_json(url, NULL);
    if (!root)
        return false;
    weather_t w = { 0 };
    const cJSON *cur = cJSON_GetObjectItem(root, "current");
    const cJSON *daily = cJSON_GetObjectItem(root, "daily");
    if (cur && daily) {
        w.temp = (float)num(cur, "temperature_2m", 0);
        w.code = (int)num(cur, "weather_code", 0);
        w.is_day = num(cur, "is_day", 1) != 0;
        w.humidity = (int)num(cur, "relative_humidity_2m", 0);
        w.wind_kmh = (float)num(cur, "wind_speed_10m", 0);
        const cJSON *dates = cJSON_GetObjectItem(daily, "time");
        int n = cJSON_GetArraySize(dates);
        for (int i = 0; i < n && i < WEATHER_DAYS; i++) {
            weather_day_t *d = &w.days[i];
            const cJSON *t = cJSON_GetArrayItem(dates, i);
            if (!cJSON_IsString(t) || sscanf(t->valuestring, "%d-%d-%d", &d->year, &d->month, &d->day) != 3)
                break;
            d->code = (int)arr_num(daily, "weather_code", i, 0);
            d->tmax = (float)arr_num(daily, "temperature_2m_max", i, 0);
            d->tmin = (float)arr_num(daily, "temperature_2m_min", i, 0);
            d->rain_pct = (int)arr_num(daily, "precipitation_probability_max", i, -1);
            w.ndays = i + 1;
        }
        w.valid = w.ndays > 0;
    }
    cJSON_Delete(root);
    if (!w.valid)
        return false;
    papp_mutex_lock(s_lock);
    snprintf(w.place, sizeof(w.place), "%s", s_place);
    s_wx = w;
    papp_mutex_unlock(s_lock);
    s_rev++;
    papp_log("radio3d: weather %s: %.1f C, code %d, %d days\n", w.place, (double)w.temp, w.code, w.ndays);
    return true;
}

static void save_location(void)
{
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "%s\n%.5f\n%.5f\n", s_place, s_lat, s_lon);
    file_save("weather.txt", buf, (size_t)n);
}

static void load_location(void)
{
    char *txt = file_load("weather.txt", NULL);
    if (!txt)
        return;
    char *save = NULL;
    char *name = strtok_r(txt, "\r\n", &save);
    char *lat = strtok_r(NULL, "\r\n", &save);
    char *lon = strtok_r(NULL, "\r\n", &save);
    if (name && lat && lon) {
        snprintf(s_place, sizeof(s_place), "%s", name);
        s_lat = atof(lat);
        s_lon = atof(lon);
    }
    free(txt);
}

typedef struct {
    char name[64];
    double lat, lon;
} place_t;

/* 1 found, 0 no such place, -1 the service didn't answer */
static int search_nominatim(const char *enc, place_t *out)
{
    /* settlements only, so "Even Yehuda" can't land on a street called "Ben Yehuda"; the
     * usage policy asks for an identifying User-Agent (http_get sends one) and at most one
     * request a second (a typed search is far below that) */
    char url[360];
    snprintf(url, sizeof(url), "https://nominatim.openstreetmap.org/search?q=%s"
             "&format=jsonv2&limit=1&accept-language=%s&featureType=settlement", enc, g_en ? "en" : "he");
    bool reached;
    cJSON *root = get_json(url, &reached);
    if (!root)
        return reached ? 0 : -1;
    const cJSON *r = cJSON_GetArrayItem(root, 0);
    const cJSON *name = cJSON_GetObjectItem(r, "name");
    const cJSON *lat = cJSON_GetObjectItem(r, "lat");
    const cJSON *lon = cJSON_GetObjectItem(r, "lon");
    int found = cJSON_IsString(name) && name->valuestring[0] && cJSON_IsString(lat) && cJSON_IsString(lon);
    if (found) {
        snprintf(out->name, sizeof(out->name), "%s", name->valuestring);
        out->lat = atof(lat->valuestring);
        out->lon = atof(lon->valuestring);
    }
    cJSON_Delete(root);
    return found;
}

/* Open-Meteo geocoding (GeoNames): the fallback, some Hebrew names are missing there */
static int search_open_meteo(const char *enc, const char *lang, place_t *out)
{
    char url[320];
    snprintf(url, sizeof(url),
             "http://geocoding-api.open-meteo.com/v1/search?name=%s&count=1&language=%s&format=json", enc, lang);
    bool reached;
    cJSON *root = get_json(url, &reached);
    if (!root)
        return reached ? 0 : -1;
    const cJSON *r = cJSON_GetArrayItem(cJSON_GetObjectItem(root, "results"), 0);
    const cJSON *name = cJSON_GetObjectItem(r, "name");
    int found = cJSON_IsString(name) && name->valuestring[0];
    if (found) {
        snprintf(out->name, sizeof(out->name), "%s", name->valuestring);
        out->lat = num(r, "latitude", 0);
        out->lon = num(r, "longitude", 0);
    }
    cJSON_Delete(root);
    return found;
}

static void do_search(const char *query)
{
    char q[sizeof(s_query)];
    while (*query == ' ')
        query++;
    snprintf(q, sizeof(q), "%s", query);
    for (size_t n = strlen(q); n && q[n - 1] == ' '; n--)
        q[n - 1] = 0;
    if (!q[0])
        return;
    char enc[200];
    url_encode(q, enc, sizeof(enc));
    set_status(TR("מחפש…", "Searching…"));

    /* Nominatim (OpenStreetMap) knows every Israeli town, but it is HTTPS only and a TLS
     * session needs internal SRAM a playing stream (often HTTPS itself) leaves too little of.
     * Then Open-Meteo (plain HTTP, GeoNames: big places, some Hebrew names missing) goes
     * first, and only if it has nothing the stream pauses for the few seconds the
     * Nominatim request takes. */
    place_t p = { 0 };
    int r = -1, r_om = -2;
    bool tls = papp_mem_free_size(PAPP_MEM_FAST) >= TLS_SRAM;
    if (!tls) {
        r_om = search_open_meteo(enc, g_en ? "en" : "he", &p);
        if (r_om != 1 && !s_quit)
            r_om = search_open_meteo(enc, g_en ? "he" : "en", &p);
    }
    if (r_om != 1 && !s_quit) {
        player_status_t ps;
        player_get_status(&ps);
        bool resume = false;
        if (!tls && ps.state != PLAYER_STOPPED && ps.state != PLAYER_ERROR) {
            papp_log("radio3d: city search pauses the stream for TLS\n");
            player_stop();
            resume = true;
            for (int t = 0; t < 4000 && !s_quit && papp_mem_free_size(PAPP_MEM_FAST) < TLS_SRAM; t += 100)
                papp_delay_ms(100);
        }
        size_t fr = papp_mem_free_size(PAPP_MEM_FAST);
        if (fr >= TLS_SRAM || resume)        /* paused: as free as it gets */
            r = search_nominatim(enc, &p);
        papp_log("radio3d: city search '%s': open-meteo %d, nominatim %d (sram %u%s)\n",
                 q, r_om, fr >= TLS_SRAM || resume ? r : -9, (unsigned)fr, resume ? ", stream paused" : "");
        if (resume && !s_quit)
            player_play(&ps.station);
        if (r != 1 && tls && !s_quit) {
            r_om = search_open_meteo(enc, g_en ? "en" : "he", &p);
            if (r_om != 1 && !s_quit)
                r_om = search_open_meteo(enc, g_en ? "he" : "en", &p);
        }
    }
    if (r_om == 1)
        r = 1;
    else if (r != 1)
        r = (r == -1 && r_om != 0) ? -1 : 0;
    if (r != 1) {
        set_status(r == -1 ? TR("אין חיבור לשירות החיפוש", "The search service is unreachable") : TR("העיר לא נמצאה", "City not found"));
        papp_log("radio3d: city search '%s': %s\n", q, r == -1 ? "unreachable" : "not found");
        return;
    }
    papp_mutex_lock(s_lock);
    snprintf(s_place, sizeof(s_place), "%s", p.name);
    s_lat = p.lat;
    s_lon = p.lon;
    papp_mutex_unlock(s_lock);
    save_location();
    papp_log("radio3d: weather location %s (%.4f, %.4f)\n", p.name, p.lat, p.lon);
    set_status("");
    if (!fetch_forecast())
        set_status(TR("אין חיבור לשירות מזג האוויר", "The weather service is unreachable"));
}

static int weather_thread(void *arg)
{
    int64_t next = 0;                   /* the first fetch once Wi-Fi is up */
    while (!s_quit && !papp_exit_requested()) {
        char q[sizeof(s_query)];
        papp_mutex_lock(s_lock);
        snprintf(q, sizeof(q), "%s", s_query);
        s_query[0] = 0;
        papp_mutex_unlock(s_lock);
        bool up = net_state() == NET_UP;
        if (q[0] && up) {
            s_busy = true;
            do_search(q);
            s_busy = false;
            next = papp_time_us() + REFRESH_US;
            continue;
        }
        if (q[0])
            set_status(TR("אין חיבור Wi-Fi", "No Wi-Fi connection"));
        if (up && (s_kick || papp_time_us() >= next)) {
            s_kick = false;
            s_busy = true;
            bool ok = fetch_forecast();
            s_busy = false;
            next = papp_time_us() + (ok ? REFRESH_US : RETRY_US);
            continue;
        }
        papp_delay_ms(100);
    }
    return 0;
}

/* ── public ────────────────────────────────────────────────────────────── */

void weather_start(void)
{
    s_lock = papp_mutex_create(false);
    if (!s_lock)
        return;
    if (g_en)
        snprintf(s_place, sizeof(s_place), "Tel Aviv");   /* the default, until a city is chosen */
    load_location();
    snprintf(s_wx.place, sizeof(s_wx.place), "%s", s_place);
    papp_thread_cfg_t cfg = { .name = "weather", .stack_size = 12288, .prio = PAPP_PRIO_LOW, .core = 0,
                              .flags = PAPP_THREAD_STACK_PSRAM };
    s_thread = papp_thread_create(weather_thread, NULL, &cfg);
}

void weather_quit(void)
{
    s_quit = true;
}

void weather_stop(void)
{
    s_quit = true;
    if (s_thread)
        papp_thread_join(s_thread, 12000, NULL);
    s_thread = NULL;
}

void weather_refresh(void)
{
    s_kick = true;
}

bool weather_busy(void)
{
    return s_busy;
}

uint32_t weather_revision(void)
{
    return s_rev;
}

void weather_get(weather_t *out)
{
    if (!s_lock) {
        memset(out, 0, sizeof(*out));
        snprintf(out->place, sizeof(out->place), "%s", s_place);
        return;
    }
    papp_mutex_lock(s_lock);
    *out = s_wx;
    if (!out->place[0])
        snprintf(out->place, sizeof(out->place), "%s", s_place);
    papp_mutex_unlock(s_lock);
}

void weather_search_city(const char *query)
{
    if (!s_lock || !query || !query[0])
        return;
    papp_mutex_lock(s_lock);
    snprintf(s_query, sizeof(s_query), "%s", query);
    papp_mutex_unlock(s_lock);
}

void weather_status(char *buf, size_t len)
{
    if (!s_lock) {
        buf[0] = 0;
        return;
    }
    papp_mutex_lock(s_lock);
    snprintf(buf, len, "%s", s_status);
    papp_mutex_unlock(s_lock);
}
