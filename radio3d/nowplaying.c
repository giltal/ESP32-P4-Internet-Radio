/* Song titles for Kan stations, whose streams send none: kan.org.il's live-track API.
 * Cloudflare guards the site, so requests stay sparse and back off after a 403. */
#define _GNU_SOURCE             /* strcasestr */
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "cJSON.h"

#define MIN_POLL_MS    45000
#define MAX_POLL_MS    120000
#define BLOCKED_MIN_MS 60000
#define BLOCKED_MAX_MS (15 * 60 * 1000)
#define NP_TLS_SRAM    (56 * 1024)   /* free internal SRAM a request needs, with room to spare */

static const struct {
    const char *mount;
    int channel;
} s_kan[] = {
    { "KAN_KOL_HAMUSICA", 5 },
    { "KAN_GIMMEL", 9 },
    { "KAN_TARBUT", 7 },
    { "KAN_BET", 8 },
    { "KAN_88", 4 },
};

static papp_mutex_t *s_lock;
static papp_thread_t *s_thread;
static volatile bool s_quit;
static char s_url[sizeof(((station_t *)0)->url)];
static int s_channel;
static volatile uint32_t s_gen;
static uint32_t s_blocked_ms;

static int kan_channel(const char *url)
{
    for (size_t i = 0; i < sizeof(s_kan) / sizeof(s_kan[0]); i++) {
        const char *m = strcasestr(url, s_kan[i].mount);
        if (m) {
            char next = m[strlen(s_kan[i].mount)];
            if (next == '.' || next == '_' || next == '?' || next == 0)   /* KAN_BET is not KAN_BETxx */
                return s_kan[i].channel;
        }
    }
    return 0;
}

static uint32_t poll_kan(int channel, const char *station_url)
{
    char api[96];
    snprintf(api, sizeof(api), "https://www.kan.org.il/api/arc-cloud/get-live-track-data?channelId=%d", channel);
    int status = 0;
    char *body = http_get(api, "Accept: application/json\r\n", 4096, NULL, &status);
    if (!body) {
        if (status == 204) {
            s_blocked_ms = 0;
            player_set_web_title(station_url, "");
            return MAX_POLL_MS / 2;
        }
        if (status == 403) {
            s_blocked_ms = s_blocked_ms ? s_blocked_ms * 2 : BLOCKED_MIN_MS;
            if (s_blocked_ms > BLOCKED_MAX_MS)
                s_blocked_ms = BLOCKED_MAX_MS;
            papp_log("radio3d: Kan %d: blocked (403), retry in %lu s\n", channel, (unsigned long)(s_blocked_ms / 1000));
            return s_blocked_ms;
        }
        papp_log("radio3d: Kan %d: HTTP %d\n", channel, status);
        return MIN_POLL_MS * 2;
    }
    s_blocked_ms = 0;
    cJSON *root = cJSON_Parse(body);
    const cJSON *title = cJSON_GetObjectItem(root, "title");
    const cJSON *artists = cJSON_GetObjectItem(root, "artists");
    if (cJSON_IsString(title) && title->valuestring[0]) {
        char text[160] = "";
        const cJSON *a;
        cJSON_ArrayForEach(a, artists) {
            if (cJSON_IsString(a) && a->valuestring[0]) {
                if (text[0])
                    strncat(text, ", ", sizeof(text) - strlen(text) - 1);
                strncat(text, a->valuestring, sizeof(text) - strlen(text) - 1);
            }
        }
        if (text[0])
            strncat(text, " - ", sizeof(text) - strlen(text) - 1);
        strncat(text, title->valuestring, sizeof(text) - strlen(text) - 1);
        papp_log("radio3d: Kan %d: %s\n", channel, text);
        player_set_web_title(station_url, text);
    } else {
        player_set_web_title(station_url, "");
    }
    cJSON_Delete(root);
    free(body);
    return MAX_POLL_MS / 2;
}

static int nowplaying_thread(void *arg)
{
    uint32_t seen = 0;
    int64_t next_us = 0, last_req_us = -30000000LL;
    while (!s_quit && !papp_exit_requested()) {
        papp_delay_ms(100);
        papp_mutex_lock(s_lock);
        int channel = s_channel;
        uint32_t gen = s_gen;
        char url[sizeof(s_url)];
        snprintf(url, sizeof(url), "%s", s_url);
        papp_mutex_unlock(s_lock);
        if (!channel || net_state() != NET_UP)
            continue;
        int64_t now = papp_time_us();
        if (gen != seen) {
            /* 10 s after a station change, once the stream's own TLS connection is up (two at once
             * starve the Wi-Fi buffers), and at least 30 s after the last request */
            seen = gen;
            next_us = now + 10000000LL > last_req_us + 30000000LL ? now + 10000000LL : last_req_us + 30000000LL;
            if (s_blocked_ms)
                next_us = last_req_us + (int64_t)s_blocked_ms * 1000;
        }
        if (now < next_us)
            continue;
        if (papp_mem_free_size(PAPP_MEM_FAST) < NP_TLS_SRAM) {
            /* a second TLS session now would starve the Wi-Fi buffers and stall the stream */
            next_us = now + 10000000LL;
            continue;
        }
        last_req_us = now;
        uint32_t wait = poll_kan(channel, url);
        next_us = papp_time_us() + (int64_t)wait * 1000;
    }
    return 0;
}

void nowplaying_start(void)
{
    s_lock = papp_mutex_create(false);
    papp_thread_cfg_t cfg = { .name = "nowplaying", .stack_size = 12288, .prio = PAPP_PRIO_LOW, .core = 0,
                             .flags = PAPP_THREAD_STACK_PSRAM };
    s_thread = papp_thread_create(nowplaying_thread, NULL, &cfg);
}

void nowplaying_quit(void)
{
    s_quit = true;
}

void nowplaying_stop(void)
{
    s_quit = true;
    if (s_thread)
        papp_thread_join(s_thread, 12000, NULL);
}

void nowplaying_track(const station_t *st)
{
    if (!s_lock)
        return;
    papp_mutex_lock(s_lock);
    s_channel = st ? kan_channel(st->url) : 0;
    snprintf(s_url, sizeof(s_url), "%s", st ? st->url : "");
    s_gen++;
    papp_mutex_unlock(s_lock);
}
