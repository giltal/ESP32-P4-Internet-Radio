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

static station_t *s_all, *s_fav;
static size_t s_all_n, s_fav_n;
static papp_mutex_t *s_lock;
static volatile uint32_t s_rev;
static volatile bool s_busy;
static char s_status[96] = "אין תחנות עדיין";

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

/* Lists are cached as a small header + raw station_t array */
static void save_blob(const char *file, const station_t *list, size_t n)
{
    size_t sz = 4 + n * sizeof(station_t);
    uint8_t *buf = malloc(sz);
    if (!buf)
        return;
    buf[0] = BLOB_VERSION;
    buf[1] = sizeof(station_t) & 0xFF;
    buf[2] = sizeof(station_t) >> 8;
    buf[3] = 0;
    memcpy(buf + 4, list, n * sizeof(station_t));
    file_save(file, buf, sz);
    free(buf);
}

static size_t load_blob(const char *file, station_t *list, size_t cap)
{
    size_t sz = 0, n = 0;
    uint8_t *buf = file_load(file, &sz);
    if (buf && sz > 4 && buf[0] == BLOB_VERSION && (buf[1] | (buf[2] << 8)) == sizeof(station_t)) {
        n = (sz - 4) / sizeof(station_t);
        if (n > cap)
            n = cap;
        memcpy(list, buf + 4, n * sizeof(station_t));
        for (size_t i = 0; i < n; i++) {
            list[i].name[sizeof(list[i].name) - 1] = 0;
            list[i].url[sizeof(list[i].url) - 1] = 0;
            list[i].codec[sizeof(list[i].codec) - 1] = 0;
        }
    }
    free(buf);
    return n;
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
}

void stations_load(void)
{
    papp_mutex_lock(s_lock);
    s_all_n = load_blob("stations.bin", s_all, MAX_STATIONS);
    s_fav_n = load_blob("favorites.bin", s_fav, MAX_FAVORITES);
    papp_mutex_unlock(s_lock);
    if (s_all_n)
        set_status("%u תחנות", (unsigned)s_all_n);
    papp_log("radio3d: %u stations, %u favorites cached\n", (unsigned)s_all_n, (unsigned)s_fav_n);
    s_rev++;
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

static size_t parse_directory(const char *json, station_t *out, size_t cap)
{
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return 0;
    }
    size_t n = 0;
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
    s_all = s_fav = NULL;
    s_all_n = s_fav_n = 0;
}

void stations_refresh(void)
{
    if (s_busy)
        return;
    s_busy = true;
    set_status("מעדכן את רשימת התחנות…");
    char country[8];
    setting_str("country.txt", country, sizeof(country), "IL");

    station_t *tmp = calloc(MAX_STATIONS, sizeof(station_t));
    size_t got = 0;
    char url[256];
    for (size_t i = 0; tmp && i < sizeof(s_servers) / sizeof(s_servers[0]) && !got && !papp_exit_requested() && !s_cancel; i++) {
        for (int scheme = 0; scheme < 2 && !got && !s_cancel; scheme++) {
            snprintf(url, sizeof(url),
                     "%s://%s/json/stations/bycountrycodeexact/%s?hidebroken=true&order=clickcount&reverse=true&limit=%d",
                     scheme == 0 ? "https" : "http", s_servers[i], country, MAX_STATIONS * 2);
            size_t len = 0;
            int status = 0;
            char *json = http_get(url, NULL, MAX_JSON_BYTES, &len, &status);
            papp_log("radio3d: GET %s -> %d, %u bytes\n", url, status, (unsigned)len);
            if (json) {
                got = parse_directory(json, tmp, MAX_STATIONS);
                free(json);
            }
        }
    }
    if (got) {
        papp_mutex_lock(s_lock);
        memcpy(s_all, tmp, got * sizeof(station_t));
        s_all_n = got;
        papp_mutex_unlock(s_lock);
        save_blob("stations.bin", tmp, got);
        set_status("%u תחנות", (unsigned)got);
    } else if (s_all_n) {
        set_status("העדכון נכשל, %u תחנות שמורות", (unsigned)s_all_n);
    } else {
        set_status("אין גישה ל-radio-browser.info");
    }
    free(tmp);
    s_busy = false;
    s_rev++;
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
    return list == LIST_FAVORITES ? s_fav_n : s_all_n;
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
    int i = list == LIST_FAVORITES ? find_locked(s_fav, s_fav_n, url) : find_locked(s_all, s_all_n, url);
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
