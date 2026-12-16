#include "app.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "cJSON.h"

#define MAX_STATIONS   300
#define MAX_FAVORITES  48
#define MAX_FOUND      160
#define MAX_COUNTRIES  240
#define FEW_FOUND      12             /* fewer in the country: the world's are added */
#define TLS_SRAM       (56 * 1024)    /* HTTPS only as a fallback, with this much free */
#define MAX_JSON_BYTES (1536 * 1024)
#define BLOB_VERSION   1

/* radio-browser.info asks clients to rotate between its mirrors */
static const char *const s_servers[] = {
    "all.api.radio-browser.info",
    "de1.api.radio-browser.info",
    "de2.api.radio-browser.info",
    "fi1.api.radio-browser.info",
    "nl1.api.radio-browser.info",
};

static station_t *s_all, *s_fav, *s_found;
static size_t s_all_n, s_fav_n, s_found_n;
static country_t *s_countries;
static size_t s_countries_n;
static papp_mutex_t *s_lock;
static volatile uint32_t s_rev;
static volatile bool s_busy, s_searching, s_countries_busy;
static char s_status[96];
static char s_cc[4] = "IL";
static char s_found_label[64];

static void set_status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    papp_mutex_lock(s_lock);
    vsnprintf(s_status, sizeof(s_status), fmt, ap);
    papp_mutex_unlock(s_lock);
    va_end(ap);
    s_rev++;
}

/* Lists are cached as a small header + raw array (the element size guards the layout) */
static void save_raw(const char *file, const void *list, size_t n, size_t el)
{
    size_t sz = 4 + n * el;
    uint8_t *buf = malloc(sz);
    if (!buf)
        return;
    buf[0] = BLOB_VERSION;
    buf[1] = el & 0xFF;
    buf[2] = (uint8_t)(el >> 8);
    buf[3] = 0;
    memcpy(buf + 4, list, n * el);
    file_save(file, buf, sz);
    free(buf);
}

static size_t load_raw(const char *file, void *list, size_t cap, size_t el)
{
    size_t sz = 0, n = 0;
    uint8_t *buf = file_load(file, &sz);
    if (buf && sz > 4 && buf[0] == BLOB_VERSION && (size_t)(buf[1] | (buf[2] << 8)) == el) {
        n = (sz - 4) / el;
        if (n > cap)
            n = cap;
        memcpy(list, buf + 4, n * el);
    }
    free(buf);
    return n;
}

static void save_blob(const char *file, const station_t *list, size_t n)
{
    save_raw(file, list, n, sizeof(station_t));
}

static size_t load_blob(const char *file, station_t *list, size_t cap)
{
    size_t n = load_raw(file, list, cap, sizeof(station_t));
    {
        for (size_t i = 0; i < n; i++) {
            list[i].name[sizeof(list[i].name) - 1] = 0;
            list[i].url[sizeof(list[i].url) - 1] = 0;
            list[i].codec[sizeof(list[i].codec) - 1] = 0;
        }
    }
    return n;
}

static void cache_file(char *out, size_t cap, const char *cc)
{
    snprintf(out, cap, "stations_%s.bin", cc);
}

/* cJSON's many small nodes would land in internal SRAM (the SDK's malloc keeps blocks
 * under 1 KB there), which the launcher's Wi-Fi driver needs: keep them in PSRAM */
static void *json_alloc(size_t n)
{
    return papp_alloc(n, PAPP_MEM_LARGE, 0);
}

void stations_init(void)
{
    static cJSON_Hooks hooks = { .malloc_fn = json_alloc, .free_fn = papp_free };
    cJSON_InitHooks(&hooks);
    s_lock = papp_mutex_create(false);
    s_all = calloc(MAX_STATIONS, sizeof(station_t));
    s_fav = calloc(MAX_FAVORITES, sizeof(station_t));
    s_found = calloc(MAX_FOUND, sizeof(station_t));
    s_countries = calloc(MAX_COUNTRIES, sizeof(country_t));
}

static void status_count(size_t n)
{
    if (n)
        set_status(TR("%u תחנות", "%u stations"), (unsigned)n);
    else
        set_status("%s", TR("אין תחנות עדיין", "No stations yet"));
}

void stations_set_country(const char *cc)
{
    char file[32];
    papp_mutex_lock(s_lock);
    snprintf(s_cc, sizeof(s_cc), "%s", cc && cc[0] ? cc : "IL");
    cache_file(file, sizeof(file), s_cc);
    s_all_n = load_blob(file, s_all, MAX_STATIONS);
    if (!s_all_n && strcmp(s_cc, "IL") == 0)       /* 1.0.x kept Israel's list here */
        s_all_n = load_blob("stations.bin", s_all, MAX_STATIONS);
    size_t n = s_all_n;
    papp_mutex_unlock(s_lock);
    status_count(n);
    papp_log("radio3d: country %s, %u stations cached\n", s_cc, (unsigned)n);
}

const char *stations_country(void)
{
    return s_cc;
}

void stations_load(const char *cc)
{
    papp_mutex_lock(s_lock);
    s_fav_n = load_blob("favorites.bin", s_fav, MAX_FAVORITES);
    s_countries_n = load_raw("countries.bin", s_countries, MAX_COUNTRIES, sizeof(country_t));
    for (size_t i = 0; i < s_countries_n; i++) {
        s_countries[i].name[sizeof(s_countries[i].name) - 1] = 0;
        s_countries[i].cc[sizeof(s_countries[i].cc) - 1] = 0;
    }
    papp_mutex_unlock(s_lock);
    stations_set_country(cc);
    papp_log("radio3d: %u favorites, %u countries cached\n", (unsigned)s_fav_n, (unsigned)s_countries_n);
}

static void trim_copy(char *dst, size_t cap, const char *src)
{
    while (*src && isspace((unsigned char)*src))
        src++;
    size_t n = strlen(src);
    while (n && isspace((unsigned char)src[n - 1]))
        n--;
    if (n >= cap) {
        n = cap - 1;          /* don't cut a UTF-8 sequence in half */
        while (n && ((unsigned char)src[n] & 0xC0) == 0x80)
            n--;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

static const char *json_str(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) && v->valuestring ? v->valuestring : "";
}

static int json_int(const cJSON *o, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(v) ? v->valueint : 0;
}

/* Adds the playable stations of a radio-browser reply after out[0..n); returns the new count */
static size_t parse_directory(const char *json, station_t *out, size_t n, size_t cap)
{
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return n;
    }
    const cJSON *it;
    cJSON_ArrayForEach(it, root) {
        if (n >= cap)
            break;
        if (json_int(it, "hls") != 0 || json_int(it, "lastcheckok") != 1)
            continue;
        const char *codec = json_str(it, "codec");
        const char *norm;
        if (strcasecmp(codec, "MP3") == 0)
            norm = "MP3";
        else if (strcasecmp(codec, "AAC") == 0 || strcasecmp(codec, "AAC+") == 0)
            norm = "AAC";
        else
            continue;          /* OGG, FLAC, unknown, video... */
        const char *url = json_str(it, "url_resolved");
        if (!*url)
            url = json_str(it, "url");
        if (strncmp(url, "http", 4) != 0 || strlen(url) >= sizeof(out[0].url) || strstr(url, ".m3u8"))
            continue;
        station_t st = { 0 };
        trim_copy(st.name, sizeof(st.name), json_str(it, "name"));
        if (!st.name[0])
            continue;
        bool dup = false;      /* radio-browser often lists a station several times */
        for (size_t i = 0; i < n && !dup; i++)
            dup = strcasecmp(out[i].name, st.name) == 0 || strcmp(out[i].url, url) == 0;
        if (dup)
            continue;
        snprintf(st.url, sizeof(st.url), "%s", url);
        snprintf(st.codec, sizeof(st.codec), "%s", norm);
        int br = json_int(it, "bitrate");
        st.bitrate = br > 0 && br < 2000 ? (uint16_t)br : 0;
        out[n++] = st;
    }
    cJSON_Delete(root);
    return n;
}

static volatile bool s_cancel;

void stations_cancel(void)
{
    s_cancel = true;
}

void stations_free(void)
{
    free(s_all);
    free(s_fav);
    free(s_found);
    free(s_countries);
    s_all = s_fav = s_found = NULL;
    s_countries = NULL;
    s_all_n = s_fav_n = s_found_n = s_countries_n = 0;
}

/* GET a radio-browser query (path and parameters), trying the mirrors in turn. Plain HTTP:
 * a TLS session needs internal SRAM a playing stream and the 3D engine leave little of, so
 * HTTPS is only the fallback when that much is free. */
static char *rb_get(const char *query, size_t *len)
{
    char url[400];
    for (size_t i = 0; i < sizeof(s_servers) / sizeof(s_servers[0]) && !papp_exit_requested() && !s_cancel; i++) {
        for (int tls = 0; tls < 2 && !s_cancel; tls++) {
            if (tls && papp_mem_free_size(PAPP_MEM_FAST) < TLS_SRAM)
                break;
            snprintf(url, sizeof(url), "%s://%s%s", tls ? "https" : "http", s_servers[i], query);
            int status = 0;
            *len = 0;
            char *json = http_get(url, NULL, MAX_JSON_BYTES, len, &status);
            papp_log("radio3d: GET %s -> %d, %u bytes\n", url, status, (unsigned)*len);
            if (json && status == 200)
                return json;
            free(json);
        }
    }
    return NULL;
}

/* One query into out (after n entries); false when no server answered */
static bool fetch_into(const char *query, station_t *out, size_t *n, size_t cap)
{
    size_t len;
    char *json = rb_get(query, &len);
    if (!json)
        return false;
    *n = parse_directory(json, out, *n, cap);
    free(json);
    return true;
}

static bool is_world(const char *cc)
{
    return strcmp(cc, COUNTRY_WORLD) == 0;
}

void stations_refresh(void)
{
    if (s_busy)
        return;
    s_busy = true;
    set_status("%s", TR("מעדכן את רשימת התחנות…", "Updating the station list…"));
    char cc[4];
    papp_mutex_lock(s_lock);
    snprintf(cc, sizeof(cc), "%s", s_cc);
    papp_mutex_unlock(s_lock);

    station_t *tmp = calloc(MAX_STATIONS, sizeof(station_t));
    size_t got = 0;
    char q[200], c[24] = "";
    if (!is_world(cc))
        snprintf(c, sizeof(c), "&countrycode=%s", cc);
    /* the reply comes in fast and big (1.2 KB a station): no more than the list needs after the
     * unplayable ones are dropped, so the Wi-Fi buffers the stream shares aren't swamped */
    snprintf(q, sizeof(q), "/json/stations/search?hidebroken=true&order=clickcount&reverse=true&limit=%d%s",
             c[0] ? MAX_STATIONS * 2 : MAX_STATIONS + MAX_STATIONS / 3, c);
    bool reached = tmp && fetch_into(q, tmp, &got, MAX_STATIONS);
    papp_mutex_lock(s_lock);
    bool same = strcmp(cc, s_cc) == 0;      /* the country may have changed meanwhile */
    if (got && same) {
        memcpy(s_all, tmp, got * sizeof(station_t));
        s_all_n = got;
    }
    size_t have = s_all_n;
    papp_mutex_unlock(s_lock);
    if (got && same) {
        char file[32];
        cache_file(file, sizeof(file), cc);
        save_blob(file, tmp, got);
        status_count(got);
    } else if (!same) {
        status_count(have);
    } else if (have) {
        set_status(TR("העדכון נכשל, %u תחנות שמורות", "Update failed, %u stations saved"), (unsigned)have);
    } else {
        set_status("%s", reached ? TR("אין תחנות שאפשר לנגן כאן", "No playable stations here")
                                 : TR("אין גישה ל-radio-browser.info", "radio-browser.info is unreachable"));
    }
    free(tmp);
    s_busy = false;
    s_rev++;
}

void stations_search(const char *tag, const char *name, const char *label)
{
    s_searching = true;
    papp_mutex_lock(s_lock);
    s_found_n = 0;
    snprintf(s_found_label, sizeof(s_found_label), "%s", label ? label : "");
    char cc[4];
    snprintf(cc, sizeof(cc), "%s", s_cc);
    papp_mutex_unlock(s_lock);
    set_status("%s", TR("מחפש…", "Searching…"));

    station_t *tmp = calloc(MAX_FOUND, sizeof(station_t));
    size_t n = 0;
    bool reached = false;
    char enc[160], q[320], c[24] = "";
    if (!is_world(cc))
        snprintf(c, sizeof(c), "&countrycode=%s", cc);
    url_encode(tag && tag[0] ? tag : name, enc, sizeof(enc));
    const char *key = tag && tag[0] ? "tag" : "name";
    const char *base = "/json/stations/search?hidebroken=true&order=clickcount&reverse=true&limit=100";
    if (tmp && c[0]) {                      /* the country first */
        snprintf(q, sizeof(q), "%s&%s=%s%s", base, key, enc, c);
        reached |= fetch_into(q, tmp, &n, MAX_FOUND);
    }
    if (tmp && n < FEW_FOUND && !s_cancel) {   /* then the world */
        snprintf(q, sizeof(q), "%s&%s=%s", base, key, enc);
        reached |= fetch_into(q, tmp, &n, MAX_FOUND);
    }
    if (tmp && n < FEW_FOUND && !(tag && tag[0]) && !s_cancel) {   /* a name that is also a genre */
        snprintf(q, sizeof(q), "%s&tag=%s", base, enc);
        reached |= fetch_into(q, tmp, &n, MAX_FOUND);
    }
    papp_mutex_lock(s_lock);
    if (tmp)
        memcpy(s_found, tmp, n * sizeof(station_t));
    s_found_n = n;
    papp_mutex_unlock(s_lock);
    papp_log("radio3d: search %s '%s' in %s: %u stations\n", key, tag && tag[0] ? tag : name, cc, (unsigned)n);
    if (n)
        status_count(n);
    else
        set_status("%s", reached ? TR("לא נמצאו תחנות", "No stations found")
                                 : TR("אין גישה ל-radio-browser.info", "radio-browser.info is unreachable"));
    free(tmp);
    s_searching = false;
    s_rev++;
}

void stations_found_label(char *buf, size_t len)
{
    papp_mutex_lock(s_lock);
    snprintf(buf, len, "%s", s_found_label);
    papp_mutex_unlock(s_lock);
}

bool stations_searching(void)
{
    return s_searching;
}

/* ── countries ─────────────────────────────────────────────────────────── */

/* radio-browser uses the formal ISO names: shorter ones for the list */
static void country_short(char *dst, size_t cap, const char *src)
{
    static const char *const fix[][2] = {
        { "United States Of America", "United States" },
        { "United Kingdom Of Great Britain And Northern Ireland", "United Kingdom" },
        { "Russian Federation", "Russia" },
        { "Bolivarian Republic Of Venezuela", "Venezuela" },
        { "Islamic Republic Of Iran", "Iran" },
        { "Republic Of Korea", "South Korea" },
        { "Plurinational State Of Bolivia", "Bolivia" },
        { "Republic Of Moldova", "Moldova" },
        { "United Republic Of Tanzania", "Tanzania" },
        { "Taiwan, Republic Of China", "Taiwan" },
        { "Syrian Arab Republic", "Syria" },
        { "Lao People's Democratic Republic", "Laos" },
        { "Democratic Republic Of The Congo", "DR Congo" },
        { "State Of Palestine", "Palestine" },
    };
    if (strncmp(src, "The ", 4) == 0)
        src += 4;
    for (size_t i = 0; i < sizeof(fix) / sizeof(fix[0]); i++)
        if (strcasecmp(src, fix[i][0]) == 0) {
            src = fix[i][1];
            break;
        }
    trim_copy(dst, cap, src);
}

void countries_refresh(void)
{
    if (s_countries_busy)
        return;
    s_countries_busy = true;
    s_rev++;
    size_t len;
    char *json = rb_get("/json/countries?hidebroken=true&order=stationcount&reverse=true", &len);
    cJSON *root = json ? cJSON_Parse(json) : NULL;
    free(json);
    country_t *tmp = calloc(MAX_COUNTRIES, sizeof(country_t));
    size_t n = 0;
    const cJSON *it;
    if (tmp && cJSON_IsArray(root))
        cJSON_ArrayForEach(it, root) {
            if (n >= MAX_COUNTRIES)
                break;
            const char *cc = json_str(it, "iso_3166_1");
            int count = json_int(it, "stationcount");
            if (strlen(cc) != 2 || count < 3)
                continue;
            country_t c = { 0 };
            country_short(c.name, sizeof(c.name), json_str(it, "name"));
            snprintf(c.cc, sizeof(c.cc), "%s", cc);
            c.stations = count > 65535 ? 65535 : (uint16_t)count;
            tmp[n++] = c;
        }
    cJSON_Delete(root);
    if (n) {
        papp_mutex_lock(s_lock);
        memcpy(s_countries, tmp, n * sizeof(country_t));
        s_countries_n = n;
        papp_mutex_unlock(s_lock);
        save_raw("countries.bin", tmp, n, sizeof(country_t));
    }
    papp_log("radio3d: %u countries\n", (unsigned)n);
    free(tmp);
    s_countries_busy = false;
    s_rev++;
}

size_t countries_count(void)
{
    return s_countries_n;
}

bool countries_get(size_t index, country_t *out)
{
    bool ok = false;
    papp_mutex_lock(s_lock);
    if (index < s_countries_n) {
        *out = s_countries[index];
        ok = true;
    }
    papp_mutex_unlock(s_lock);
    return ok;
}

bool countries_busy(void)
{
    return s_countries_busy;
}

const char *country_name(const char *cc)
{
    static char name[40];
    papp_mutex_lock(s_lock);
    snprintf(name, sizeof(name), "%s", cc);
    for (size_t i = 0; i < s_countries_n; i++)
        if (strcmp(s_countries[i].cc, cc) == 0) {
            snprintf(name, sizeof(name), "%s", s_countries[i].name);
            break;
        }
    papp_mutex_unlock(s_lock);
    return name;
}

bool stations_busy(void)
{
    return s_busy;
}

uint32_t stations_revision(void)
{
    return s_rev;
}

size_t stations_count(station_list_t list)
{
    return list == LIST_FAVORITES ? s_fav_n : list == LIST_FOUND ? s_found_n : s_all_n;
}

bool stations_get(station_list_t list, size_t index, station_t *out)
{
    bool ok = false;
    papp_mutex_lock(s_lock);
    if (list == LIST_FAVORITES && index < s_fav_n) {
        *out = s_fav[index];
        ok = true;
    } else if (list == LIST_ALL && index < s_all_n) {
        *out = s_all[index];
        ok = true;
    } else if (list == LIST_FOUND && index < s_found_n) {
        *out = s_found[index];
        ok = true;
    }
    papp_mutex_unlock(s_lock);
    return ok;
}

static int find_locked(const station_t *list, size_t n, const char *url)
{
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].url, url) == 0)
            return (int)i;
    return -1;
}

int stations_find(station_list_t list, const char *url)
{
    papp_mutex_lock(s_lock);
    int i = list == LIST_FAVORITES ? find_locked(s_fav, s_fav_n, url)
          : list == LIST_FOUND     ? find_locked(s_found, s_found_n, url)
                                   : find_locked(s_all, s_all_n, url);
    papp_mutex_unlock(s_lock);
    return i;
}

bool stations_is_favorite(const station_t *st)
{
    return stations_find(LIST_FAVORITES, st->url) >= 0;
}

void stations_set_favorite(const station_t *st, bool fav)
{
    papp_mutex_lock(s_lock);
    int idx = find_locked(s_fav, s_fav_n, st->url);
    bool changed = false;
    if (fav && idx < 0 && s_fav_n < MAX_FAVORITES) {
        s_fav[s_fav_n++] = *st;
        changed = true;
    } else if (!fav && idx >= 0) {
        memmove(&s_fav[idx], &s_fav[idx + 1], (s_fav_n - idx - 1) * sizeof(station_t));
        s_fav_n--;
        changed = true;
    }
    papp_mutex_unlock(s_lock);
    if (changed) {
        save_blob("favorites.bin", s_fav, s_fav_n);
        s_rev++;
    }
}

void stations_status(char *buf, size_t len)
{
    papp_mutex_lock(s_lock);
    snprintf(buf, len, "%s", s_status);
    papp_mutex_unlock(s_lock);
}

uint32_t station_color(const char *name)
{
    uint32_t h = 2166136261u;
    for (const char *p = name; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    /* a bright, saturated colour from the hash's hue */
    float hue = (float)(h % 360u);
    float c = 0.85f, x = c * (1.f - __builtin_fabsf(__builtin_fmodf(hue / 60.f, 2.f) - 1.f)), m = 0.12f;
    float r, g, b;
    if (hue < 60) { r = c; g = x; b = 0; }
    else if (hue < 120) { r = x; g = c; b = 0; }
    else if (hue < 180) { r = 0; g = c; b = x; }
    else if (hue < 240) { r = 0; g = x; b = c; }
    else if (hue < 300) { r = x; g = 0; b = c; }
    else { r = c; g = 0; b = x; }
    return ((uint32_t)((r + m) * 255) << 16) | ((uint32_t)((g + m) * 255) << 8) | (uint32_t)((b + m) * 255);
}
