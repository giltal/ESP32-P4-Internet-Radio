#include "app.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define USER_AGENT   "ESP32-P4-Internet-Radio/1.0"
#define HDR_MAX      4096
#define BUF_SIZE     8192
#define MAX_REDIRECTS 6

static volatile net_state_t s_state = NET_STARTING;

const papp_if_net_t *net_if(void)
{
    return papp_net();
}

net_state_t net_state(void)
{
    return s_state;
}

void net_set_state(net_state_t s)
{
    s_state = s;
}

char *http_get(const char *url, const char *headers, size_t max, size_t *len, int *status)
{
    const papp_if_net_t *net = net_if();
    int st = PAPP_E_UNSUPPORTED;
    char *body = NULL;
    if (len)
        *len = 0;
    if (net) {
        char hdr[256];
        snprintf(hdr, sizeof(hdr), "User-Agent: %s\r\n%s", USER_AGENT, headers ? headers : "");
        papp_http_req_t req = { .url = url, .headers = hdr, .timeout_ms = 10000 };
        papp_http_t *h = net->http_open(&req, &st);
        if (h) {
            if (st == 200 && (body = malloc(max + 1)) != NULL) {
                size_t n = 0;
                int r;
                while (n < max && (r = net->http_read(h, body + n, max - n)) > 0)
                    n += (size_t)r;
                body[n] = 0;
                if (len)
                    *len = n;
            }
            net->http_close(h);
        }
    }
    if (status)
        *status = st;
    return body;
}

void url_encode(const char *in, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < cap; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
            *p == '-' || *p == '_' || *p == '.') {
            out[o++] = (char)*p;
        } else {
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = 0;
}

/* ── audio streams: HTTP/1.0 so the body is never chunked; "ICY 200 OK" accepted ── */

struct stream {
    papp_sock_t *sock;
    char hdr[HDR_MAX];
    uint8_t buf[BUF_SIZE];
    int pos, len;
};

static int parse_url(const char *url, bool *tls, char *host, size_t host_cap, uint16_t *port, const char **path)
{
    if (!strncasecmp(url, "https://", 8)) {
        *tls = true;
        *port = 443;
        url += 8;
    } else if (!strncasecmp(url, "http://", 7)) {
        *tls = false;
        *port = 80;
        url += 7;
    } else {
        return PAPP_E_ARG;
    }
    size_t n = strcspn(url, ":/?#");
    if (!n || n >= host_cap)
        return PAPP_E_ARG;
    memcpy(host, url, n);
    host[n] = 0;
    url += n;
    if (*url == ':') {
        *port = (uint16_t)atoi(url + 1);
        url += 1 + strspn(url + 1, "0123456789");
        if (!*port)
            return PAPP_E_ARG;
    }
    *path = *url ? url : "/";
    return PAPP_E_OK;
}

static const char *find_header(const char *hdr, const char *name, int *len)
{
    size_t nl = strlen(name);
    const char *p = strstr(hdr, "\r\n");
    while (p && p[2] && !(p[2] == '\r' && p[3] == '\n')) {
        p += 2;
        if (!strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ' || *v == '\t')
                v++;
            const char *e = strstr(v, "\r\n");
            *len = e ? (int)(e - v) : (int)strlen(v);
            return v;
        }
        p = strstr(p, "\r\n");
    }
    return NULL;
}

static int request_once(stream_t *s, const char *url, char *location, size_t loc_cap)
{
    const papp_if_net_t *net = net_if();
    bool tls;
    char host[128];
    uint16_t port;
    const char *path;
    int r = parse_url(url, &tls, host, sizeof(host), &port, &path);
    if (r)
        return r;
    if (tls) {
        papp_tls_cfg_t tc = { .timeout_ms = 10000 };
        s->sock = net->tls_connect(host, port, &tc, &r);
    } else {
        papp_addr_t a;
        r = net->resolve(host, &a, 8000);
        if (!r) {
            a.port = port;
            s->sock = net->socket(PAPP_SOCK_TCP, &r);
            if (s->sock && (r = net->connect(s->sock, &a, 8000)) != 0) {
                net->close(s->sock);
                s->sock = NULL;
            }
        }
    }
    if (!s->sock)
        return r ? r : PAPP_E_IO;

    char q[512 + 256];
    bool std_port = port == (tls ? 443 : 80);
    char port_s[8] = "";
    if (!std_port)
        snprintf(port_s, sizeof(port_s), ":%u", port);
    int n = snprintf(q, sizeof(q),
                     "GET %s HTTP/1.0\r\nHost: %s%s\r\nUser-Agent: " USER_AGENT "\r\n"
                     "Icy-MetaData: 1\r\nAccept: */*\r\nConnection: close\r\n\r\n",
                     path, host, port_s);
    if (n <= 0 || n >= (int)sizeof(q))
        return PAPP_E_ARG;
    for (int sent = 0; sent < n;) {
        int k = net->send(s->sock, q + sent, (size_t)(n - sent), 8000);
        if (k <= 0)
            return k < 0 ? k : PAPP_E_RESET;
        sent += k;
    }

    int got = 0;
    char *end = NULL;
    while (!end) {
        if (got >= HDR_MAX - 1)
            return PAPP_E_HTTP;
        int k = net->recv(s->sock, s->hdr + got, (size_t)(HDR_MAX - 1 - got), 8000);
        if (k < 0)
            return k;
        if (k == 0)
            return PAPP_E_HTTP;
        got += k;
        s->hdr[got] = 0;
        end = strstr(s->hdr, "\r\n\r\n");
        if (!end && !strncmp(s->hdr, "ICY", 3))
            end = strstr(s->hdr, "\n\n");   /* very old Shoutcast */
    }
    int head = (int)(end - s->hdr) + (end[0] == '\r' ? 4 : 2);
    s->len = got - head;
    s->pos = 0;
    memcpy(s->buf, s->hdr + head, (size_t)s->len);
    s->hdr[head] = 0;

    int status;
    if (!strncmp(s->hdr, "HTTP/1.", 7) && isdigit((unsigned char)s->hdr[9]))
        status = atoi(s->hdr + 9);
    else if (!strncmp(s->hdr, "ICY ", 4))
        status = atoi(s->hdr + 4);
    else
        return PAPP_E_HTTP;

    location[0] = 0;
    int vl;
    const char *v = find_header(s->hdr, "Location", &vl);
    if (v && vl > 0 && (size_t)vl < loc_cap - 140) {
        if (!strncasecmp(v, "http://", 7) || !strncasecmp(v, "https://", 8)) {
            memcpy(location, v, (size_t)vl);
            location[vl] = 0;
        } else {
            int k = snprintf(location, loc_cap, "%s://%s%s", tls ? "https" : "http", host, port_s);
            snprintf(location + k, loc_cap - k, "%s%.*s", *v == '/' ? "" : "/", vl, v);
        }
    }
    return status;
}

stream_t *stream_open(const char *url, int *status)
{
    const papp_if_net_t *net = net_if();
    if (!net) {
        *status = PAPP_E_UNSUPPORTED;
        return NULL;
    }
    stream_t *s = calloc(1, sizeof(*s));
    char *cur = malloc(512), *loc = malloc(512);
    int st = PAPP_E_NOMEM;
    if (s && cur && loc) {
        snprintf(cur, 512, "%s", url);
        for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
            st = request_once(s, cur, loc, 512);
            bool redirect = (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) && loc[0];
            if (!redirect)
                break;
            if (s->sock)
                net->close(s->sock);
            s->sock = NULL;
            snprintf(cur, 512, "%s", loc);
        }
    }
    free(cur);
    free(loc);
    if (st != 200) {
        if (s && s->sock)
            net->close(s->sock);
        free(s);
        s = NULL;
    }
    *status = st;
    return s;
}

int stream_header(stream_t *s, const char *name, char *out, size_t cap)
{
    int vl;
    const char *v = find_header(s->hdr, name, &vl);
    if (!v)
        return -1;
    size_t k = (size_t)vl < cap - 1 ? (size_t)vl : cap - 1;
    memcpy(out, v, k);
    out[k] = 0;
    return vl;
}

int stream_read(stream_t *s, void *buf, size_t len, uint32_t timeout_ms)
{
    if (s->pos < s->len) {
        int k = s->len - s->pos < (int)len ? s->len - s->pos : (int)len;
        memcpy(buf, s->buf + s->pos, (size_t)k);
        s->pos += k;
        return k;
    }
    return net_if()->recv(s->sock, buf, len, timeout_ms);
}

void stream_close(stream_t *s)
{
    if (!s)
        return;
    if (s->sock)
        net_if()->close(s->sock);
    free(s);
}
