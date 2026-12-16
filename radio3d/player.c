#include "app.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"
#define ESP_PLATFORM            /* Helix: the portable C build */
#include "aacdec.h"
#undef ESP_PLATFORM

#define RING_BYTES       (6 * 1024 * 1024)    /* stream + pause buffer, PSRAM */
#define PREBUFFER_BYTES  (32 * 1024)
#define NET_CHUNK        4096
#define IN_BUF           (16 * 1024)
#define PCM_MAX          (2048 * 2)           /* HE-AAC: 2048 frames x 2 channels */
#define MAX_RETRIES      6
#define SCOPE_LEN        8192                 /* mono history for the spectrum */
#define FFT_N            512

enum { DEC_NONE, DEC_MP3, DEC_AAC };

typedef enum { STREAM_LOST, STREAM_FATAL, STREAM_CANCELLED } stream_result_t;

/* ── byte ring (PSRAM) ─────────────────────────────────────────────────── */

static struct {
    uint8_t *buf;
    size_t size, head, count;
    uint64_t total_in, total_out;
    papp_mutex_t *lock;
} R;

static size_t ring_filled(void)
{
    return R.count;
}

static size_t ring_write(const uint8_t *p, size_t n)
{
    papp_mutex_lock(R.lock);
    size_t space = R.size - R.count;
    if (n > space)
        n = space;
    size_t tail = (R.head + R.count) % R.size;
    size_t first = R.size - tail < n ? R.size - tail : n;
    memcpy(R.buf + tail, p, first);
    memcpy(R.buf, p + first, n - first);
    R.count += n;
    R.total_in += n;
    papp_mutex_unlock(R.lock);
    return n;
}

static size_t ring_read(uint8_t *p, size_t n)
{
    papp_mutex_lock(R.lock);
    if (n > R.count)
        n = R.count;
    size_t first = R.size - R.head < n ? R.size - R.head : n;
    memcpy(p, R.buf + R.head, first);
    memcpy(p + first, R.buf, n - first);
    R.head = (R.head + n) % R.size;
    R.count -= n;
    R.total_out += n;
    papp_mutex_unlock(R.lock);
    return n;
}

static void ring_drop(size_t n)
{
    papp_mutex_lock(R.lock);
    if (n > R.count)
        n = R.count;
    R.head = (R.head + n) % R.size;
    R.count -= n;
    R.total_out += n;
    papp_mutex_unlock(R.lock);
}

static void ring_reset(void)
{
    papp_mutex_lock(R.lock);
    R.head = R.count = 0;
    R.total_out = R.total_in;
    papp_mutex_unlock(R.lock);
}

static void ring_totals(uint64_t *in, uint64_t *out)
{
    papp_mutex_lock(R.lock);
    *in = R.total_in;
    *out = R.total_out;
    papp_mutex_unlock(R.lock);
}

/* ── state ─────────────────────────────────────────────────────────────── */

static papp_mutex_t *s_lock;
static player_status_t s_st;
static station_t s_req;
static volatile bool s_req_play;
static volatile uint32_t s_session;          /* bumped on every play / stop */
static volatile uint32_t s_data_session;     /* the session whose data the ring holds */
static volatile int s_dec_type;
static volatile bool s_quit;
static volatile bool s_icy_has_title;
static volatile bool s_paused;
static volatile bool s_go_live;
/* Timeshift: the ring's fill when the listener paused while live. The server's first burst
 * (often several seconds) also sits in the ring, so "behind live" is only what pausing
 * added to it, and only after a pause. */
static bool s_shifted;
static uint64_t s_base_fill;
static int s_volume = 70;
static papp_thread_t *s_reader, *s_decoder;
static papp_audio_stream_t *s_audio;

/* titles wait until playback reaches the stream position they arrived at (pause buffer) */
#define TITLE_QUEUE 16
static struct {
    uint64_t at;
    char title[sizeof(((player_status_t *)0)->title)];
} s_titles[TITLE_QUEUE];
static int s_title_count;

/* spectrum source: mono samples in the order they were queued to the audio stream */
static int16_t s_scope[SCOPE_LEN];
static volatile uint32_t s_scope_w;
static volatile uint32_t s_rate;

static void status_set_state(uint32_t sess, player_state_t state, const char *err)
{
    papp_mutex_lock(s_lock);
    /* the decoder may still drain audio after the reader gave up: keep the error visible */
    bool keep_error = s_st.state == PLAYER_ERROR && (state == PLAYER_BUFFERING || state == PLAYER_PLAYING);
    if (sess == s_session && !keep_error) {
        s_st.state = state;
        snprintf(s_st.error, sizeof(s_st.error), "%s", err ? err : "");
    }
    papp_mutex_unlock(s_lock);
}

static void status_set_title(uint32_t sess, const char *title)
{
    uint64_t in, out;
    ring_totals(&in, &out);
    papp_mutex_lock(s_lock);
    const char *last = s_title_count ? s_titles[s_title_count - 1].title : s_st.title;
    if (sess == s_session && strcmp(last, title) != 0) {
        if (s_title_count == TITLE_QUEUE) {
            memmove(&s_titles[0], &s_titles[1], sizeof(s_titles[0]) * (TITLE_QUEUE - 1));
            s_title_count--;
        }
        s_titles[s_title_count].at = in;
        snprintf(s_titles[s_title_count].title, sizeof(s_titles[0].title), "%s", title);
        s_title_count++;
    }
    papp_mutex_unlock(s_lock);
}

static void titles_apply_locked(uint64_t played)
{
    int due = 0;
    while (due < s_title_count && s_titles[due].at <= played)
        due++;
    if (!due)
        return;
    snprintf(s_st.title, sizeof(s_st.title), "%s", s_titles[due - 1].title);
    memmove(&s_titles[0], &s_titles[due], sizeof(s_titles[0]) * (s_title_count - due));
    s_title_count -= due;
}

static void status_set_format(uint32_t sess, const char *codec, int kbps, uint32_t rate, int ch)
{
    papp_mutex_lock(s_lock);
    if (sess == s_session) {
        if (codec)
            snprintf(s_st.codec, sizeof(s_st.codec), "%s", codec);
        if (kbps > 0)
            s_st.bitrate_kbps = (uint16_t)kbps;
        if (rate) {
            s_st.sample_rate = rate;
            s_st.channels = (uint8_t)ch;
        }
    }
    papp_mutex_unlock(s_lock);
}

/* ── ICY metadata ──────────────────────────────────────────────────────── */

static bool utf8_valid(const uint8_t *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        int extra = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
        if (extra < 0)
            return false;
        for (int k = 1; k <= extra; k++)
            if (i + k >= n || (s[i + k] & 0xC0) != 0x80)
                return false;
        i += extra + 1;
    }
    return true;
}

/* Israeli Shoutcast servers often send Windows-1255 (Hebrew), Russian ones Windows-1251 */
static void legacy_to_utf8(const uint8_t *in, size_t n, char *out, size_t cap)
{
    bool cyrillic = false;
    for (size_t i = 0; i < n && !cyrillic; i++)
        cyrillic = in[i] >= 0xC0 && in[i] <= 0xDF;   /* cp1255 has no letters there */
    size_t o = 0;
    for (size_t i = 0; i < n && o + 3 < cap; i++) {
        uint8_t c = in[i];
        uint32_t cp;
        if (c < 0x80)
            cp = c;
        else if (cyrillic && c >= 0xC0)
            cp = 0x0410 + (c - 0xC0);
        else if (!cyrillic && c >= 0xE0 && c <= 0xFA)
            cp = 0x05D0 + (c - 0xE0);
        else
            cp = '?';
        if (cp < 0x80) {
            out[o++] = (char)cp;
        } else {
            out[o++] = (char)(0xC0 | (cp >> 6));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[o] = 0;
}

static void handle_icy_metadata(uint32_t sess, const char *meta, size_t len)
{
    const char *key = "StreamTitle='";
    const char *p = strstr(meta, key);
    if (!p)
        return;
    p += strlen(key);
    const char *end = strstr(p, "';");
    if (!end)
        end = strrchr(p, '\'');
    if (!end || end < p)
        end = meta + len;
    size_t n = (size_t)(end - p);
    char title[sizeof(s_st.title)];
    if (utf8_valid((const uint8_t *)p, n)) {
        if (n >= sizeof(title)) {
            n = sizeof(title) - 1;
            while (n && ((uint8_t)p[n] & 0xC0) == 0x80)
                n--;
        }
        memcpy(title, p, n);
        title[n] = 0;
    } else {
        legacy_to_utf8((const uint8_t *)p, n, title, sizeof(title));
    }
    char *t = title;
    while (*t == ' ' || *t == '-')
        t++;
    size_t tl = strlen(t);
    while (tl && (t[tl - 1] == ' ' || t[tl - 1] == '-'))
        t[--tl] = 0;
    static char s_logged[128];
    if (strncmp(s_logged, t, sizeof(s_logged) - 1) != 0) {     /* stations repeat it every block */
        snprintf(s_logged, sizeof(s_logged), "%s", t);
        papp_log("radio3d: title: %s\n", t);
    }
    s_icy_has_title = t[0] != 0;
    if (!t[0] && s_st.title[0])
        return;   /* empty StreamTitle: keep a title from the station's website */
    status_set_title(sess, t);
}

/* ── reader ────────────────────────────────────────────────────────────── */

static bool is_playlist(const char *url, const char *ctype)
{
    if (strstr(ctype, "mpegurl") || strstr(ctype, "scpls") || strstr(ctype, "x-ms-asf"))
        return true;
    const char *q = strchr(url, '?');
    size_t len = q ? (size_t)(q - url) : strlen(url);
    return len > 4 && (strncasecmp(url + len - 4, ".m3u", 4) == 0 || strncasecmp(url + len - 4, ".pls", 4) == 0);
}

static bool playlist_first_url(const char *body, char *out, size_t cap)
{
    const char *p = body;
    while ((p = strstr(p, "http")) != NULL) {
        if (p[4] == ':' || (p[4] == 's' && p[5] == ':')) {
            size_t n = strcspn(p, "\r\n\"' <");
            if (n < cap) {
                memcpy(out, p, n);
                out[n] = 0;
                return true;
            }
        }
        p += 4;
    }
    return false;
}

/* StreamTheWorld (Kan and others) pins dead edge nodes in directory URLs: ask the
 * provisioning API for the current pool and rotate through it on reconnects */
#define STW_HOST_SUFFIX ".live.streamtheworld.com"
static bool stw_resolve(char *url, size_t cap)
{
    static unsigned s_rot;
    const char *host = strstr(url, "://");
    if (!host)
        return false;
    host += 3;
    const char *path = strchr(host, '/');
    size_t sl = strlen(STW_HOST_SUFFIX);
    if (!path || (size_t)(path - host) <= sl || strncasecmp(path - sl, STW_HOST_SUFFIX, sl) != 0)
        return false;
    char mount[64];
    size_t ml = strcspn(path + 1, "./?");
    if (ml == 0 || ml >= sizeof(mount))
        return false;
    memcpy(mount, path + 1, ml);
    mount[ml] = 0;
    char api[160];
    snprintf(api, sizeof(api), "https://playerservices.streamtheworld.com/api/livestream?version=1.9&mount=%s&lang=en",
             mount);
    char *body = http_get(api, NULL, 12 * 1024, NULL, NULL);
    if (!body)
        return false;
    char nodes[8][64];
    int count = 0;
    for (const char *p = body; count < 8 && (p = strstr(p, "<ip>")) != NULL;) {
        p += 4;
        const char *e = strstr(p, "</ip>");
        if (!e)
            break;
        if (e > p && (size_t)(e - p) < sizeof(nodes[0])) {
            memcpy(nodes[count], p, (size_t)(e - p));
            nodes[count][e - p] = 0;
            count++;
        }
        p = e;
    }
    free(body);
    if (!count)
        return false;
    char resolved[sizeof(((station_t *)0)->url)];
    int n = snprintf(resolved, sizeof(resolved), "https://%s%s", nodes[s_rot++ % count], path);
    if (n <= 0 || (size_t)n >= sizeof(resolved) || (size_t)n >= cap)
        return false;
    snprintf(url, cap, "%s", resolved);
    papp_log("radio3d: StreamTheWorld %s: %d servers, using %s\n", mount, count, url);
    return true;
}

static int pick_decoder(const char *ctype, const char *station_codec, const uint8_t *peek, size_t peek_len)
{
    if (strstr(ctype, "aac"))
        return DEC_AAC;
    if (strstr(ctype, "mpeg") || strstr(ctype, "mp3"))
        return DEC_MP3;
    if (peek_len >= 3 && memcmp(peek, "ID3", 3) == 0)
        return DEC_MP3;
    for (size_t i = 0; i + 1 < peek_len && i < 1024; i++) {
        if (peek[i] == 0xFF && (peek[i + 1] & 0xF6) == 0xF0)
            return DEC_AAC;    /* ADTS sync */
        if (peek[i] == 0xFF && (peek[i + 1] & 0xE6) == 0xE2)
            return DEC_MP3;    /* MPEG layer III sync */
    }
    if (strcasecmp(station_codec, "AAC") == 0)
        return DEC_AAC;
    if (strcasecmp(station_codec, "MP3") == 0)
        return DEC_MP3;
    return DEC_NONE;
}

static bool push_audio(uint32_t sess, const uint8_t *p, size_t n)
{
    while (n) {
        if (sess != s_session || s_quit)
            return false;
        if (s_paused) {
            /* pause buffer full: it becomes a FIFO, the oldest audio makes room */
            size_t space = R.size - ring_filled();
            if (space < n)
                ring_drop(n - space);
        }
        size_t w = ring_write(p, n);
        p += w;
        n -= w;
        if (n)
            papp_delay_ms(20);
    }
    return true;
}

static stream_result_t stream_once(uint32_t sess, const station_t *st, bool *reached_audio)
{
    static uint8_t buf[NET_CHUNK];
    static char meta[16 * 255 + 1];
    char url[sizeof(st->url)];
    snprintf(url, sizeof(url), "%s", st->url);
    stw_resolve(url, sizeof(url));

    for (int hop = 0; hop < 3; hop++) {      /* playlist -> stream */
        int status = 0;
        stream_t *s = stream_open(url, &status);
        if (sess != s_session || s_quit) {
            stream_close(s);
            return STREAM_CANCELLED;
        }
        if (!s) {
            papp_log("radio3d: %s -> %d\n", url, status);
            if (status == 404 || status == 403 || status == 410) {
                status_set_state(sess, PLAYER_ERROR, status == 404 ? TR("השידור לא נמצא (404)", "Stream not found (404)") : TR("השרת חסם את הגישה", "The server refused access"));
                return STREAM_FATAL;
            }
            if (status == PAPP_E_NOT_CONNECTED) {
                status_set_state(sess, PLAYER_ERROR, TR("אין חיבור Wi-Fi", "No Wi-Fi connection"));
                return STREAM_FATAL;
            }
            return STREAM_LOST;
        }
        char ctype[64] = "", tmp[16];
        stream_header(s, "Content-Type", ctype, sizeof(ctype));
        for (char *c = ctype; *c; c++)
            *c = (char)tolower((unsigned char)*c);
        int metaint = stream_header(s, "icy-metaint", tmp, sizeof(tmp)) > 0 ? atoi(tmp) : 0;
        int bitrate = stream_header(s, "icy-br", tmp, sizeof(tmp)) > 0 ? atoi(tmp) : 0;

        if (is_playlist(url, ctype)) {
            int n = 0, r;
            while (n < (int)sizeof(buf) - 1 && (r = stream_read(s, buf + n, sizeof(buf) - 1 - n, 5000)) > 0)
                n += r;
            buf[n] = 0;
            stream_close(s);
            if (strstr((char *)buf, "#EXT-X-")) {
                status_set_state(sess, PLAYER_ERROR, TR("שידור HLS אינו נתמך", "HLS streams are not supported"));
                return STREAM_FATAL;
            }
            if (!playlist_first_url((char *)buf, url, sizeof(url))) {
                status_set_state(sess, PLAYER_ERROR, TR("רשימת השמעה ריקה", "Empty playlist"));
                return STREAM_FATAL;
            }
            papp_log("radio3d: playlist -> %s\n", url);
            continue;
        }

        int peek = stream_read(s, buf, metaint > 0 && metaint < NET_CHUNK ? (size_t)metaint : NET_CHUNK, 8000);
        if (peek <= 0) {
            stream_close(s);
            return STREAM_LOST;
        }
        int type = pick_decoder(ctype, st->codec, buf, (size_t)peek);
        if (type == DEC_NONE) {
            stream_close(s);
            status_set_state(sess, PLAYER_ERROR, TR("פורמט שמע לא נתמך", "Unsupported audio format"));
            return STREAM_FATAL;
        }
        const char *codec_name = type == DEC_AAC ? "AAC" : "MP3";
        papp_log("radio3d: streaming %s (%s, %d kbps, metaint %d)\n", url, codec_name, bitrate, metaint);
        status_set_format(sess, codec_name, bitrate > 0 ? bitrate : st->bitrate, 0, 0);

        /* a new station drops the old audio; a reconnect keeps what is buffered */
        if (s_data_session != sess || s_dec_type != type) {
            ring_reset();
            s_dec_type = type;
            s_data_session = sess;
        }
        *reached_audio = true;

        int until_meta = metaint, meta_len = 0, meta_got = 0;
        bool meta_len_pending = false;
        int timeouts = 0, n = peek;
        stream_result_t result = STREAM_LOST;
        for (;;) {
            int i = 0;
            while (i < n) {
                if (metaint <= 0) {
                    if (!push_audio(sess, buf + i, (size_t)(n - i)))
                        result = STREAM_CANCELLED;
                    i = n;
                } else if (meta_len_pending) {
                    meta_len = buf[i++] * 16;
                    meta_got = 0;
                    meta_len_pending = false;
                    if (meta_len == 0)
                        until_meta = metaint;
                } else if (meta_len > 0) {
                    int take = n - i < meta_len - meta_got ? n - i : meta_len - meta_got;
                    memcpy(meta + meta_got, buf + i, (size_t)take);
                    meta_got += take;
                    i += take;
                    if (meta_got == meta_len) {
                        meta[meta_len] = 0;
                        handle_icy_metadata(sess, meta, (size_t)meta_len);
                        meta_len = 0;
                        until_meta = metaint;
                    }
                } else {
                    int take = n - i < until_meta ? n - i : until_meta;
                    if (!push_audio(sess, buf + i, (size_t)take)) {
                        result = STREAM_CANCELLED;
                        break;
                    }
                    i += take;
                    until_meta -= take;
                    if (until_meta == 0)
                        meta_len_pending = true;
                }
            }
            if (result == STREAM_CANCELLED || sess != s_session || s_quit) {
                result = STREAM_CANCELLED;
                break;
            }
            n = stream_read(s, buf, sizeof(buf), 500);     /* short: Exit and Stop are seen soon */
            if (n == PAPP_E_TIMEOUT) {
                if (++timeouts > 24) {
                    papp_log("radio3d: stream stalled\n");
                    break;
                }
                n = 0;
                continue;
            }
            if (n <= 0) {
                papp_log("radio3d: stream ended (%d)\n", n);
                if (n == PAPP_E_EXIT)
                    result = STREAM_CANCELLED;
                break;
            }
            timeouts = 0;
        }
        stream_close(s);
        return result;
    }
    status_set_state(sess, PLAYER_ERROR, TR("רשימת השמעה מקוננת מדי", "Playlist nested too deep"));
    return STREAM_FATAL;
}

static void wait_or_session(uint32_t sess, uint32_t ms)
{
    for (uint32_t t = 0; t < ms && sess == s_session && !s_quit; t += 20)
        papp_delay_ms(20);
}

static int reader_thread(void *arg)
{
    uint32_t handled = 0;
    while (!s_quit && !papp_exit_requested()) {
        uint32_t sess = s_session;
        if (sess == handled) {
            papp_delay_ms(20);
            continue;
        }
        handled = sess;
        papp_mutex_lock(s_lock);
        station_t st = s_req;
        bool play = s_req_play;
        papp_mutex_unlock(s_lock);
        if (!play)
            continue;
        int attempt = 0;
        while (sess == s_session && !s_quit) {
            if (net_state() != NET_UP) {     /* Wi-Fi still coming up */
                status_set_state(sess, PLAYER_CONNECTING, net_state() == NET_DOWN ? TR("אין חיבור Wi-Fi", "No Wi-Fi connection") : NULL);
                wait_or_session(sess, 200);
                continue;
            }
            status_set_state(sess, PLAYER_CONNECTING, attempt ? TR("מתחבר מחדש…", "Reconnecting…") : NULL);
            bool reached_audio = false;
            stream_result_t r = stream_once(sess, &st, &reached_audio);
            if (r == STREAM_CANCELLED || r == STREAM_FATAL || sess != s_session)
                break;
            attempt = reached_audio ? 1 : attempt + 1;
            if (attempt > MAX_RETRIES) {
                status_set_state(sess, PLAYER_ERROR, TR("אין חיבור לתחנה הזו", "Cannot reach this station"));
                break;
            }
            wait_or_session(sess, 500u * attempt * attempt);
        }
    }
    return 0;
}

/* ── decoder ───────────────────────────────────────────────────────────── */

void *helix_malloc(int size)      /* PSRAM: keep internal SRAM for the launcher's Wi-Fi */
{
    return papp_alloc((size_t)size, PAPP_MEM_LARGE, 0);
}

void helix_free(void *ptr)
{
    papp_free(ptr);
}

static void audio_out(uint32_t sess, int16_t *pcm, int frames, int ch, int rate)
{
    static int open_rate, open_ch;
    if (!s_audio || rate != open_rate || ch != open_ch) {
        if (s_audio)
            papp_audio_close(s_audio);
        papp_audio_cfg_t cfg = { .rate = (uint32_t)rate, .channels = (uint8_t)ch, .format = PAPP_AUDIO_S16,
                                 .latency_ms = 250 };
        s_audio = papp_audio_open(&cfg);
        open_rate = rate;
        open_ch = ch;
        s_rate = (uint32_t)rate;
        if (s_audio)
            papp_audio_set_gain(s_audio, s_volume);
        papp_log("radio3d: audio %d Hz, %d ch\n", rate, ch);
    }
    int peak = 0;
    uint32_t w = s_scope_w;
    for (int f = 0; f < frames; f++) {
        int v = ch == 2 ? (pcm[2 * f] + pcm[2 * f + 1]) / 2 : pcm[f];
        s_scope[(w + (uint32_t)f) % SCOPE_LEN] = (int16_t)v;
        int a = v < 0 ? -v : v;
        if (a > peak)
            peak = a;
    }
    s_scope_w = w + (uint32_t)frames;
    s_st.level = (uint8_t)(peak * 100 / 32768);
    int done = 0;
    while (s_audio && done < frames && sess == s_session && !s_quit && !s_paused && !s_go_live) {
        size_t k = papp_audio_write(s_audio, pcm + done * ch, (size_t)(frames - done), 50);
        done += (int)k;
    }
}

static void decode_session(uint32_t sess)
{
    status_set_state(sess, PLAYER_BUFFERING, NULL);
    while (sess == s_session && !s_quit && ring_filled() < PREBUFFER_BYTES)
        papp_delay_ms(20);
    if (sess != s_session || s_quit)
        return;

    static mp3dec_t mp3;
    static uint8_t in[IN_BUF];
    static int16_t pcm[PCM_MAX];
    int type = s_dec_type;
    HAACDecoder aac = NULL;
    if (type == DEC_MP3) {
        mp3dec_init(&mp3);
    } else {
        aac = AACInitDecoder();
        if (!aac) {
            status_set_state(sess, PLAYER_ERROR, TR("אין זיכרון למפענח", "No memory for the decoder"));
            return;
        }
    }
    int fill = 0, rate = 0, ch = 0, errors = 0, empty = 0;
    bool playing = false, rebuffering = false, was_paused = false;
    while (sess == s_session && !s_quit && s_dec_type == type) {
        if (s_go_live) {
            /* keep a prebuffer's worth of the newest audio; the cut lands mid-frame */
            size_t f = ring_filled();
            if (f > PREBUFFER_BYTES)
                ring_drop(f - PREBUFFER_BYTES);
            fill = 0;
            if (s_audio)
                papp_audio_clear(s_audio);
            if (type == DEC_MP3)
                mp3dec_init(&mp3);
            s_go_live = false;
        }
        if (s_paused) {
            if (!was_paused && s_audio)
                papp_audio_pause(s_audio, true);
            was_paused = true;
            s_st.level = 0;
            papp_delay_ms(20);
            continue;
        }
        if (was_paused) {
            was_paused = false;
            if (s_audio)
                papp_audio_pause(s_audio, false);
        }
        if (rebuffering) {
            if (ring_filled() < PREBUFFER_BYTES / 2) {
                papp_delay_ms(20);
                continue;
            }
            rebuffering = false;
        }
        if (fill < IN_BUF)
            fill += (int)ring_read(in + fill, (size_t)(IN_BUF - fill));
        if (fill < 2048 && ring_filled() == 0) {
            if (++empty >= 10 && playing) {
                status_set_state(sess, PLAYER_BUFFERING, NULL);
                playing = false;
                rebuffering = true;
            }
            papp_delay_ms(20);
            if (fill == 0)
                continue;
        } else {
            empty = 0;
        }

        int frames = 0, fch = 0, frate = 0, consumed = 0;
        bool need_more = false;
        if (type == DEC_MP3) {
            mp3dec_frame_info_t info;
            frames = mp3dec_decode_frame(&mp3, in, fill, pcm, &info);
            consumed = info.frame_bytes;
            fch = info.channels;
            frate = info.hz;
            if (frames && info.bitrate_kbps)
                s_st.bitrate_kbps = (uint16_t)info.bitrate_kbps;
            if (!consumed)
                need_more = true;
        } else {
            int off = AACFindSyncWord(in, fill);
            if (off < 0) {
                consumed = fill > 1 ? fill - 1 : 0;
                need_more = true;
            } else if (off > 0) {
                consumed = off;
            } else {
                unsigned char *p = in;
                int left = fill;
                int err = AACDecode(aac, &p, &left, pcm);
                if (err == ERR_AAC_INDATA_UNDERFLOW) {
                    need_more = true;
                } else if (err) {
                    consumed = 1;            /* corrupt frame: resync on the next sync word */
                    if (++errors > 50) {
                        AACFlushCodec(aac);
                        errors = 0;
                    }
                } else {
                    AACFrameInfo fi;
                    AACGetLastFrameInfo(aac, &fi);
                    consumed = fill - left;
                    fch = fi.nChans;
                    frate = fi.sampRateOut;
                    frames = fch ? fi.outputSamps / fch : 0;
                    if (fi.bitRate)
                        s_st.bitrate_kbps = (uint16_t)(fi.bitRate / 1000);
                    errors = 0;
                }
            }
        }
        if (consumed > 0) {
            if (consumed > fill)
                consumed = fill;
            memmove(in, in + consumed, (size_t)(fill - consumed));
            fill -= consumed;
        } else if (need_more && fill >= IN_BUF) {
            fill = 0;                       /* full of junk: start over */
        }
        if (frames > 0 && fch >= 1 && fch <= 2 && frate > 0) {
            if (frate != rate || fch != ch) {
                rate = frate;
                ch = fch;
                status_set_format(sess, NULL, 0, (uint32_t)rate, ch);
            }
            if (!playing) {
                playing = true;
                status_set_state(sess, PLAYER_PLAYING, NULL);
            }
            audio_out(sess, pcm, frames, ch, rate);
        } else if (need_more) {
            if (ring_filled() == 0)
                papp_delay_ms(10);
        }
    }
    if (aac)
        AACFreeDecoder(aac);
    s_st.level = 0;
}

static int decoder_thread(void *arg)
{
    while (!s_quit && !papp_exit_requested()) {
        uint32_t sess = s_data_session;
        if (sess == 0 || sess != s_session || !s_req_play) {
            if (!s_req_play && s_audio) {
                papp_audio_close(s_audio);
                s_audio = NULL;
            }
            papp_delay_ms(20);
            continue;
        }
        decode_session(sess);
    }
    return 0;
}

/* ── public ────────────────────────────────────────────────────────────── */

bool player_init(void)
{
    s_lock = papp_mutex_create(false);
    R.lock = papp_mutex_create(false);
    R.size = RING_BYTES;
    R.buf = papp_alloc(RING_BYTES, PAPP_MEM_LARGE, 64);
    if (!s_lock || !R.lock || !R.buf)
        return false;
    s_volume = setting_int("volume.txt", 70);
    papp_thread_cfg_t rc = { .name = "radio_net", .stack_size = 16384, .prio = PAPP_PRIO_NORMAL, .core = 0,
                             .flags = PAPP_THREAD_STACK_PSRAM };
    papp_thread_cfg_t dc = { .name = "radio_dec", .stack_size = 24576, .prio = PAPP_PRIO_HIGH, .core = 1 };
    s_reader = papp_thread_create(reader_thread, NULL, &rc);
    s_decoder = papp_thread_create(decoder_thread, NULL, &dc);
    return s_reader && s_decoder;
}

void player_quit(void)
{
    s_quit = true;
    s_session++;
}

void player_shutdown(void)
{
    s_quit = true;
    s_session++;
    if (s_reader)
        papp_thread_join(s_reader, 5000, NULL);
    if (s_decoder)
        papp_thread_join(s_decoder, 3000, NULL);
    if (s_audio)
        papp_audio_close(s_audio);
    s_audio = NULL;
    setting_set_int("volume.txt", s_volume);
    papp_free(R.buf);
    R.buf = NULL;
}

void player_play(const station_t *st)
{
    papp_mutex_lock(s_lock);
    s_req = *st;
    s_req_play = true;
    s_session++;
    memset(&s_st, 0, sizeof(s_st));
    s_st.station = *st;
    s_st.state = PLAYER_CONNECTING;
    snprintf(s_st.codec, sizeof(s_st.codec), "%s", st->codec);
    s_st.bitrate_kbps = st->bitrate;
    s_icy_has_title = false;
    s_paused = false;
    s_go_live = false;
    s_shifted = false;
    s_title_count = 0;
    papp_mutex_unlock(s_lock);
    if (s_audio)
        papp_audio_clear(s_audio);
    nowplaying_track(st);
    file_save("last.bin", st, sizeof(*st));
}

void player_set_web_title(const char *station_url, const char *title)
{
    if (s_icy_has_title)
        return;           /* in-stream metadata is more precise */
    papp_mutex_lock(s_lock);
    bool same = s_req_play && strcmp(s_req.url, station_url) == 0;
    papp_mutex_unlock(s_lock);
    if (same)
        status_set_title(s_session, title);
}

void player_stop(void)
{
    papp_mutex_lock(s_lock);
    s_req_play = false;
    s_session++;
    s_st.state = PLAYER_STOPPED;
    s_st.title[0] = 0;
    s_st.error[0] = 0;
    s_st.level = 0;
    s_paused = false;
    s_go_live = false;
    s_shifted = false;
    s_title_count = 0;
    papp_mutex_unlock(s_lock);
    nowplaying_track(NULL);
}

void player_pause(bool pause)
{
    uint64_t in, played;
    ring_totals(&in, &played);
    papp_mutex_lock(s_lock);
    if (s_req_play) {
        if (pause && !s_shifted) {
            s_shifted = true;
            s_base_fill = in - played;
        }
        s_paused = pause;
    }
    papp_mutex_unlock(s_lock);
}

void player_go_live(void)
{
    papp_mutex_lock(s_lock);
    if (s_req_play) {
        s_go_live = true;
        s_paused = false;
        s_shifted = false;
    }
    papp_mutex_unlock(s_lock);
}

void player_set_volume(int volume)
{
    s_volume = volume < 0 ? 0 : volume > 100 ? 100 : volume;
    if (s_audio)
        papp_audio_set_gain(s_audio, s_volume);
}

int player_get_volume(void)
{
    return s_volume;
}

void player_get_status(player_status_t *out)
{
    uint64_t in, played;
    ring_totals(&in, &played);
    size_t fill = (size_t)(in - played);
    papp_mutex_lock(s_lock);
    if (!s_go_live)
        titles_apply_locked(played);
    *out = s_st;
    out->paused = s_paused;
    uint64_t base = s_shifted ? s_base_fill : (uint64_t)-1;
    papp_mutex_unlock(s_lock);
    out->buffer_pct = (uint8_t)(fill * 100 / R.size);
    uint32_t bytes_per_s = out->bitrate_kbps ? out->bitrate_kbps * 125u : 16000u;
    out->behind_s = fill > base ? (uint32_t)((fill - base) / bytes_per_s) : 0;
}

bool player_last_station(station_t *out)
{
    size_t sz = 0;
    station_t *st = file_load("last.bin", &sz);
    bool ok = st && sz == sizeof(*out);
    if (ok) {
        *out = *st;
        out->name[sizeof(out->name) - 1] = 0;
        out->url[sizeof(out->url) - 1] = 0;
        out->codec[sizeof(out->codec) - 1] = 0;
    }
    free(st);
    return ok;
}

/* ── spectrum ──────────────────────────────────────────────────────────── */

static void fft(float *re, float *im, int n)
{
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        float ang = -2.f * 3.14159265f / (float)len;
        float wr = cosf(ang), wi = sinf(ang);
        for (int i = 0; i < n; i += len) {
            float cr = 1.f, ci = 0.f;
            for (int k = 0; k < len / 2; k++) {
                int a = i + k, b = a + len / 2;
                float xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr;
                re[b] = re[a] - xr;
                im[b] = im[a] - xi;
                re[a] += xr;
                im[a] += xi;
                float t = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = t;
            }
        }
    }
}

void player_spectrum(float *bands)
{
    static float smooth[SPECTRUM_BANDS];
    static float re[FFT_N], im[FFT_N], window[FFT_N];
    if (window[1] == 0.f)
        for (int i = 0; i < FFT_N; i++)
            window[i] = 0.5f - 0.5f * cosf(2.f * 3.14159265f * (float)i / (FFT_N - 1));
    bool live = s_audio && !s_paused && s_st.state == PLAYER_PLAYING;
    float raw[SPECTRUM_BANDS] = { 0 };
    if (live) {
        /* what is being heard now: the newest samples minus what still waits in the audio ring */
        papp_audio_stats_t as = { 0 };
        papp_audio_stats(s_audio, &as);
        uint32_t end = s_scope_w - (as.queued_frames < SCOPE_LEN - FFT_N ? as.queued_frames : 0);
        for (int i = 0; i < FFT_N; i++) {
            re[i] = s_scope[(end - FFT_N + (uint32_t)i) % SCOPE_LEN] * (1.f / 32768.f) * window[i];
            im[i] = 0.f;
        }
        fft(re, im, FFT_N);
        float rate = s_rate ? (float)s_rate : 44100.f;
        float hz_per_bin = rate / FFT_N;
        float lo = 60.f, hi = rate * 0.45f < 14000.f ? rate * 0.45f : 14000.f;
        for (int b = 0; b < SPECTRUM_BANDS; b++) {
            float f0 = lo * powf(hi / lo, (float)b / SPECTRUM_BANDS);
            float f1 = lo * powf(hi / lo, (float)(b + 1) / SPECTRUM_BANDS);
            int k0 = (int)(f0 / hz_per_bin), k1 = (int)(f1 / hz_per_bin);
            if (k1 <= k0)
                k1 = k0 + 1;
            float e = 0.f;
            for (int k = k0; k < k1 && k < FFT_N / 2; k++)
                e += re[k] * re[k] + im[k] * im[k];
            e /= (float)(k1 - k0);
            float db = 10.f * log10f(e + 1e-9f);          /* about -90 .. +10 */
            float v = (db + 62.f) / 52.f;
            raw[b] = v < 0.f ? 0.f : v > 1.f ? 1.f : v;
        }
    }
    for (int b = 0; b < SPECTRUM_BANDS; b++) {
        float target = raw[b];
        smooth[b] += (target - smooth[b]) * (target > smooth[b] ? 0.55f : 0.12f);
        bands[b] = smooth[b];
    }
}
