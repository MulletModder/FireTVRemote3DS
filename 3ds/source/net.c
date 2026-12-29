// Fire TV Remote for 3DS - networking: sockets, TLS (mbedTLS) and a small HTTP/1.1 client
#include "net.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <mbedtls/ssl.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>

#define SOC_SIZE 0x100000
static u32 *soc_buf;
static bool ps_ok;
static mbedtls_entropy_context ent;
static mbedtls_ctr_drbg_context drbg;
static mbedtls_ssl_config conf;
static bool tls_ready;

static int hw_entropy(void *p, unsigned char *out, size_t len, size_t *olen) {
    (void)p;
    if (ps_ok && R_SUCCEEDED(PS_GenerateRandomBytes(out, len))) { *olen = len; return 0; }
    // fallback: timer jitter
    for (size_t i = 0; i < len; i++) out[i] = (u8)(svcGetSystemTick() >> (i % 7));
    *olen = len;
    return 0;
}

bool net_init(void) {
    soc_buf = (u32 *)memalign(0x1000, SOC_SIZE);
    if (!soc_buf || R_FAILED(socInit(soc_buf, SOC_SIZE))) return false;
    ps_ok = R_SUCCEEDED(psInit());
    mbedtls_entropy_init(&ent);
    mbedtls_entropy_add_source(&ent, hw_entropy, NULL, 32, MBEDTLS_ENTROPY_SOURCE_STRONG);
    mbedtls_ctr_drbg_init(&drbg);
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, (const u8 *)"3ds-ftv", 7)) return true;
    mbedtls_ssl_config_init(&conf);
    if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT)) return true;
    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);   // the TV signs its own certificate
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
    tls_ready = true;
    return true;
}

void net_exit(void) {
    http_drop_kept();
    if (ps_ok) psExit();
    socExit();
    free(soc_buf);
}

u32 net_my_ip(void) { return (u32)gethostid(); }

const char *ip_str(u32 ip) {
    static char b[4][16]; static int k;
    char *o = b[k++ & 3];
    u8 *p = (u8 *)&ip;
    snprintf(o, 16, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
    return o;
}

int tcp_connect(u32 ip, int port, int ms) {
    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (s < 0) return -1;
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = ip;
    int r = connect(s, (struct sockaddr *)&a, sizeof a);
    if (r < 0 && errno != EINPROGRESS && errno != EWOULDBLOCK) { close(s); return -1; }
    if (r < 0) {
        struct pollfd p = {s, POLLOUT, 0};
        if (poll(&p, 1, ms) <= 0 || !(p.revents & POLLOUT) || (p.revents & (POLLERR | POLLHUP))) { close(s); return -1; }
        int e = 0; socklen_t el = sizeof e;
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &el) == 0 && e) { close(s); return -1; }
    }
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) & ~O_NONBLOCK);
    return s;
}

// ---------------------------------------------------------------- connections (plain or TLS)
typedef struct {
    int fd; bool tls; u32 ip; int port;
    mbedtls_ssl_context ssl;
    int timeout;
} Conn;

static int bio_send(void *c, const unsigned char *b, size_t n) {
    Conn *k = c;
    int r = send(k->fd, b, n, 0);
    if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return r;
}
static int bio_recv(void *c, unsigned char *b, size_t n) {
    Conn *k = c;
    struct pollfd p = {k->fd, POLLIN, 0};
    int pr = poll(&p, 1, k->timeout);
    if (pr == 0) return MBEDTLS_ERR_SSL_TIMEOUT;
    if (pr < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    int r = recv(k->fd, b, n, 0);
    if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return r;   // 0 = closed
}

static void conn_close(Conn *k) {
    if (k->fd < 0) return;
    if (k->tls) { mbedtls_ssl_close_notify(&k->ssl); mbedtls_ssl_free(&k->ssl); }
    close(k->fd);
    k->fd = -1;
}

static int conn_open(Conn *k, u32 ip, int port, bool tls, int ms) {
    memset(k, 0, sizeof *k);
    k->fd = tcp_connect(ip, port, ms < 2500 ? ms : 2500);
    if (k->fd < 0) return NETERR_CONNECT;
    k->tls = tls; k->ip = ip; k->port = port; k->timeout = ms;
    if (!tls) return 0;
    if (!tls_ready) { close(k->fd); k->fd = -1; return NETERR_TLS; }
    mbedtls_ssl_init(&k->ssl);
    if (mbedtls_ssl_setup(&k->ssl, &conf)) { close(k->fd); k->fd = -1; return NETERR_TLS; }
    mbedtls_ssl_set_bio(&k->ssl, k, bio_send, bio_recv, NULL);
    int r;
    while ((r = mbedtls_ssl_handshake(&k->ssl)) != 0) {
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            mbedtls_ssl_free(&k->ssl); close(k->fd); k->fd = -1;
            return r == MBEDTLS_ERR_SSL_TIMEOUT ? NETERR_TIMEOUT : NETERR_TLS;
        }
    }
    return 0;
}

static int conn_write(Conn *k, const char *b, int n) {
    int off = 0;
    while (off < n) {
        int r = k->tls ? mbedtls_ssl_write(&k->ssl, (const u8 *)b + off, n - off) : send(k->fd, b + off, n - off, 0);
        if (k->tls && (r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_WANT_READ)) continue;
        if (r <= 0) return -1;
        off += r;
    }
    return 0;
}
// returns bytes, 0 closed, <0 error (-2 timeout)
static int conn_read(Conn *k, char *b, int n) {
    if (k->tls) {
        for (;;) {
            int r = mbedtls_ssl_read(&k->ssl, (u8 *)b, n);
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
            if (r == MBEDTLS_ERR_SSL_TIMEOUT) return -2;
            return r;
        }
    }
    struct pollfd p = {k->fd, POLLIN, 0};
    int pr = poll(&p, 1, k->timeout);
    if (pr == 0) return -2;
    if (pr < 0) return -1;
    return recv(k->fd, b, n, 0);
}

static Conn kept = {.fd = -1};
void http_drop_kept(void) { conn_close(&kept); }

void http_free(HttpAnswer *a) { free(a->body); a->body = NULL; }

static int ci_prefix(const char *s, const char *p) { while (*p) { if ((*s | 32) != (*p | 32)) return 0; s++; p++; } return 1; }

// read a whole response into a growing buffer; handles Content-Length, chunked and close-delimited
static int read_response(Conn *k, HttpAnswer *a, bool *reusable) {
    int cap = 8192, n = 0, hdr_end = -1;
    char *buf = malloc(cap + 1);
    long clen = -1; bool chunked = false, closes = false;
    *reusable = false;
    for (;;) {
        if (n == cap) { if (cap > 4 << 20) break; cap *= 2; buf = realloc(buf, cap + 1); }
        int r = conn_read(k, buf + n, cap - n);
        if (r == -2) { free(buf); return NETERR_TIMEOUT; }
        if (r < 0) { if (hdr_end < 0) { free(buf); return NETERR_PROTO; } break; }
        if (r == 0) break;
        n += r; buf[n] = 0;
        if (hdr_end < 0) {
            char *e = strstr(buf, "\r\n\r\n");
            if (!e) continue;
            hdr_end = (int)(e - buf) + 4;
            a->status = atoi(buf + 9);
            for (char *l = strstr(buf, "\r\n"); l && l < e; l = strstr(l + 2, "\r\n")) {
                char *h = l + 2;
                if (ci_prefix(h, "content-length:")) clen = atol(h + 15);
                else if (ci_prefix(h, "transfer-encoding:") && strstr(h, "chunked") && strstr(h, "chunked") < strstr(h, "\r\n")) chunked = true;
                else if (ci_prefix(h, "connection:") && (strstr(h, "close") && strstr(h, "close") < strstr(h, "\r\n"))) closes = true;
            }
        }
        if (hdr_end >= 0) {
            if (clen >= 0 && n - hdr_end >= clen) break;
            if (chunked && strstr(buf + hdr_end, "\r\n0\r\n\r\n")) break;
            if (chunked && n - hdr_end == 5 && !memcmp(buf + hdr_end, "0\r\n\r\n", 5)) break;
        }
    }
    if (hdr_end < 0) { free(buf); return NETERR_PROTO; }
    // body
    char *body = malloc(n - hdr_end + 1); int bl = 0;
    if (chunked) {
        char *p = buf + hdr_end, *end = buf + n;
        while (p < end) {
            long sz = strtol(p, NULL, 16);
            char *d = strstr(p, "\r\n"); if (!d) break;
            d += 2;
            if (sz <= 0 || d + sz > end) break;
            memcpy(body + bl, d, sz); bl += sz;
            p = d + sz + 2;
        }
    } else {
        bl = n - hdr_end;
        if (clen >= 0 && bl > clen) bl = clen;
        memcpy(body, buf + hdr_end, bl);
    }
    body[bl] = 0;
    free(buf);
    a->body = body; a->len = bl;
    *reusable = !closes && (clen >= 0 || chunked);
    return 0;
}

HttpAnswer http_request(const char *method, u32 ip, int port, bool tls, const char *path,
                        const char *headers, const char *body, int timeout_ms) {
    HttpAnswer a = {0};
    int blen = body ? (int)strlen(body) : 0;
    char *req = malloc(1024 + (headers ? strlen(headers) : 0) + blen);
    int rl = sprintf(req, "%s %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: 3DS-FireTVRemote\r\nAccept: */*\r\n%sContent-Length: %d\r\n%s\r\n",
                     method, path, ip_str(ip), port, headers ? headers : "", blen, tls ? "Connection: keep-alive\r\n" : "Connection: close\r\n");
    if (blen) { memcpy(req + rl, body, blen); rl += blen; }

    for (int attempt = 0; attempt < 2; attempt++) {
        Conn tmp = {.fd = -1}, *k = &tmp;
        bool reuse = tls && kept.fd >= 0 && kept.ip == ip && kept.port == port;
        if (reuse) { k = &kept; k->timeout = timeout_ms; }
        else {
            if (tls) { conn_close(&kept); k = &kept; }   // open TLS straight into the kept slot (TLS state must not be copied)
            int e = conn_open(k, ip, port, tls, timeout_ms);
            if (e) { a.err = e; break; }
        }
        if (conn_write(k, req, rl)) {
            conn_close(k);
            if (reuse) continue;          // the TV had hung up on the idle connection: try once on a fresh one
            a.err = NETERR_SEND; break;
        }
        a.sent = true;
        bool keep = false;
        int e = read_response(k, &a, &keep);
        if (e) {
            conn_close(k);
            if (reuse && e == NETERR_PROTO && attempt == 0) { a.sent = false; continue; }
            a.err = e; break;
        }
        if (!(tls && keep)) conn_close(k);
        break;
    }
    free(req);
    return a;
}

// ---------------------------------------------------------------- discovery
int ssdp_search(u32 *ips, char (*locs)[160], int max, int wait_ms) {
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s < 0) return 0;
    struct sockaddr_in me = {0};
    me.sin_family = AF_INET; me.sin_port = htons(51900); me.sin_addr.s_addr = INADDR_ANY;
    bind(s, (struct sockaddr *)&me, sizeof me);
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    static const char ask[] = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\n"
                              "ST: urn:dial-multiscreen-org:service:dial:1\r\n\r\n";
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET; to.sin_port = htons(1900); to.sin_addr.s_addr = inet_addr("239.255.255.250");
    for (int i = 0; i < 3; i++) sendto(s, ask, sizeof ask - 1, 0, (struct sockaddr *)&to, sizeof to);
    int n = 0;
    u64 end = osGetTime() + wait_ms;
    char b[2048];
    while (osGetTime() < end && n < max) {
        struct pollfd p = {s, POLLIN, 0};
        if (poll(&p, 1, 100) <= 0) continue;
        struct sockaddr_in who; socklen_t wl = sizeof who;
        int got = recvfrom(s, b, sizeof b - 1, 0, (struct sockaddr *)&who, &wl);
        if (got <= 0) continue;
        b[got] = 0;
        char *l = NULL;
        for (char *q = b; *q; q++) if ((q == b || q[-1] == '\n') && ci_prefix(q, "location:")) { l = q + 9; break; }
        if (!l) continue;
        while (*l == ' ') l++;
        bool dup = false;
        for (int i = 0; i < n; i++) dup |= ips[i] == who.sin_addr.s_addr;
        if (dup) continue;
        ips[n] = who.sin_addr.s_addr;
        int j = 0;
        while (l[j] && l[j] != '\r' && l[j] != '\n' && j < 159) { locs[n][j] = l[j]; j++; }
        locs[n][j] = 0;
        n++;
    }
    close(s);
    return n;
}

int scan_port(int port, u32 *ips, int max) {
    u32 me = net_my_ip();
    if (!me) return 0;
    int found = 0;
    // 16 at a time (the 3DS can't hold many sockets open), and keep listening for the whole wait:
    // a quick "no" from one address must not end the wait for the others
    for (int base = 1; base < 255 && found < max; base += 16) {
        int fds[16]; u32 who[16]; bool done[16]; int cnt = 0;
        for (int i = base; i < base + 16 && i < 255; i++) {
            u32 ip = (me & 0x00FFFFFF) | ((u32)i << 24);
            if (ip == me) continue;
            int s = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
            if (s < 0) continue;
            fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
            struct sockaddr_in a = {0};
            a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = ip;
            int r = connect(s, (struct sockaddr *)&a, sizeof a);
            fds[cnt] = s; who[cnt] = ip; done[cnt] = false;
            if (r == 0 && found < max) { ips[found++] = ip; done[cnt] = true; }
            cnt++;
        }
        u64 end = osGetTime() + 900;
        int left = cnt;
        while (left > 0 && osGetTime() < end && found < max) {
            struct pollfd p[16]; int map[16], n = 0;
            for (int i = 0; i < cnt; i++) if (!done[i]) { p[n].fd = fds[i]; p[n].events = POLLOUT; p[n].revents = 0; map[n++] = i; }
            int wait = (int)(end - osGetTime());
            if (poll(p, n, wait > 0 ? wait : 1) <= 0) break;
            for (int k = 0; k < n; k++) {
                if (!p[k].revents) continue;
                int i = map[k];
                done[i] = true; left--;
                int e = 0; socklen_t el = sizeof e;
                getsockopt(fds[i], SOL_SOCKET, SO_ERROR, &e, &el);
                if ((p[k].revents & POLLOUT) && !(p[k].revents & (POLLERR | POLLHUP)) && !e && found < max) ips[found++] = who[i];
            }
        }
        for (int i = 0; i < cnt; i++) close(fds[i]);
    }
    return found;
}
