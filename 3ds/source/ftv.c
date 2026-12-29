// Fire TV Remote for 3DS - talking to a Fire TV (the local service Amazon's phone app uses)
#include "ftv.h"
#include "net.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>

TvConfig g_tv;
char g_err[128];
#define CFG_DIR "sdmc:/3ds/FireTVRemote"
#define CFG_PATH CFG_DIR "/config.txt"
#define TV_PORT 8080
#define DIAL_PORT 8009

// ---------------------------------------------------------------- config
void cfg_load(void) {
    memset(&g_tv, 0, sizeof g_tv);
    FILE *f = fopen(CFG_PATH, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "ip")) g_tv.ip = inet_addr(v);
        else if (!strcmp(line, "name")) snprintf(g_tv.name, sizeof g_tv.name, "%s", v);
        else if (!strcmp(line, "model")) snprintf(g_tv.model, sizeof g_tv.model, "%s", v);
        else if (!strcmp(line, "udn")) snprintf(g_tv.udn, sizeof g_tv.udn, "%s", v);
        else if (!strcmp(line, "token")) snprintf(g_tv.token, sizeof g_tv.token, "%s", v);
    }
    fclose(f);
}

void cfg_save(void) {
    mkdir("sdmc:/3ds", 0777);
    mkdir(CFG_DIR, 0777);
    FILE *f = fopen(CFG_PATH, "w");
    if (!f) return;
    fprintf(f, "ip=%s\nname=%s\nmodel=%s\nudn=%s\ntoken=%s\n", g_tv.ip ? ip_str(g_tv.ip) : "", g_tv.name, g_tv.model, g_tv.udn, g_tv.token);
    fclose(f);
}

// ---------------------------------------------------------------- tiny JSON helpers
static const char *skip_ws(const char *p) { while (*p && isspace((unsigned char)*p)) p++; return p; }

// copy the string value of "key" found in [p, end) into out; returns true if found
static bool json_str(const char *p, const char *end, const char *key, char *out, int n) {
    char k[48]; snprintf(k, sizeof k, "\"%s\"", key);
    int kl = strlen(k);
    for (const char *q = p; q && q + kl < end; q++) {
        q = strstr(q, k);
        if (!q || q >= end) return false;
        const char *v = skip_ws(q + kl);
        if (*v != ':') continue;
        v = skip_ws(v + 1);
        if (*v != '"') return false;
        v++;
        int o = 0;
        while (v < end && *v && *v != '"' && o < n - 1) {
            if (*v == '\\' && v[1]) {
                v++;
                char c = *v;
                if (c == 'u') { v += 4; out[o++] = '?'; }
                else out[o++] = c == 'n' ? ' ' : c == 't' ? ' ' : c;
                v++;
                continue;
            }
            out[o++] = *v++;
        }
        out[o] = 0;
        return true;
    }
    return false;
}
static int json_bool(const char *p, const char *end, const char *key) {   // 1 true, 0 false, -1 absent
    char k[48]; snprintf(k, sizeof k, "\"%s\"", key);
    const char *q = strstr(p, k);
    if (!q || q >= end) return -1;
    const char *v = skip_ws(q + strlen(k));
    if (*v != ':') return -1;
    v = skip_ws(v + 1);
    if (!strncmp(v, "true", 4)) return 1;
    if (!strncmp(v, "false", 5)) return 0;
    return -1;
}
static void json_quote(const char *s, char *out, int n) {
    int o = 0;
    out[o++] = '"';
    for (; *s && o < n - 8; s++) {
        unsigned char c = *s;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = c; }
        else if (c < 0x20) o += sprintf(out + o, "\\u%04x", c);
        else out[o++] = c;
    }
    out[o++] = '"'; out[o] = 0;
}

// ---------------------------------------------------------------- requests
static int call(const char *method, const char *path, const char *body, char **answer, bool auth, int ms) {
    if (!g_tv.ip || (auth && !g_tv.token[0])) { snprintf(g_err, sizeof g_err, "Connect to a Fire TV first."); return -1; }
    char hdr[320];
    snprintf(hdr, sizeof hdr, "X-Api-Key: 0987654321\r\nContent-Type: application/json; charset=utf-8\r\n%s%s%s",
             auth ? "X-Client-Token: " : "", auth ? g_tv.token : "", auth ? "\r\n" : "");
    bool woken = false;
    for (int tries = 0;; tries++) {
        HttpAnswer a = http_request(method, g_tv.ip, TV_PORT, true, path, hdr, body, ms);
        if (a.status) {
            if (auth && (a.status == 401 || a.status == 403)) {
                http_free(&a);
                snprintf(g_err, sizeof g_err, "The Fire TV no longer knows this 3DS. Pair again (TV button).");
                return -2;
            }
            if (answer) *answer = a.body; else http_free(&a);
            return a.status;
        }
        http_free(&a);
        if (!a.sent && (a.err == NETERR_CONNECT || a.err == NETERR_TIMEOUT || a.err == NETERR_TLS) && tries < 6) {
            if (!woken) { woken = true; ftv_wake(); }      // the TV's remote service sleeps when idle
            svcSleepThread(400 * 1000000LL);
            continue;
        }
        // it may already have acted, so never resend (power would flip twice)
        snprintf(g_err, sizeof g_err, a.err == NETERR_TIMEOUT ? "The Fire TV didn't answer in time." :
                 a.err == NETERR_TLS ? "Secure connection to the Fire TV failed." : "Can't reach the Fire TV. Same Wi-Fi?");
        return -1;
    }
}

bool ftv_wake(void) {
    HttpAnswer a = http_request("POST", g_tv.ip, DIAL_PORT, false, "/apps/FireTVRemote", "Content-Type: text/plain; charset=utf-8\r\n", "", 3000);
    int s = a.status;
    http_free(&a);
    return s == 200 || s == 201 || s == 204;
}

static bool act(const char *path, const char *body) {
    int s = call("POST", path, body, NULL, true, 6000);
    if (s < 0) return false;
    if (s == 200 || s == 201 || s == 202 || s == 204 || s == 500) return true;   // some older TVs answer 500 even though it worked
    snprintf(g_err, sizeof g_err, "The Fire TV refused that (%d).", s);
    return false;
}

bool ftv_press(const char *b) {
    if (!strcmp(b, "play_pause")) return act("/v1/media?action=play", "");
    if (!strcmp(b, "rewind") || !strcmp(b, "fast_forward")) {
        char body[128];
        snprintf(body, sizeof body, "{\"direction\": \"%s\", \"keyAction\": {\"keyActionType\": \"keyDownUp\"}}", !strcmp(b, "rewind") ? "back" : "forward");
        return act("/v1/media?action=scan", body);
    }
    char path[64];
    snprintf(path, sizeof path, "/v1/FireTV?action=%s", b);
    return act(path, "");
}

bool ftv_type(const char *text) {
    char q[600], body[640];
    json_quote(text, q, sizeof q);
    snprintf(body, sizeof body, "{\"text\": %s}", q);
    return act("/v1/FireTV/keyboard", body);
}

bool ftv_open(const char *id) {
    char path[160];
    snprintf(path, sizeof path, "/v1/FireTV/app/%s", id);
    return act(path, "");
}

static int app_cmp(const void *a, const void *b) { return strcasecmp(((const TvApp *)a)->name, ((const TvApp *)b)->name); }

int ftv_apps(TvApp *out, int max) {
    char *body = NULL;
    int s = call("GET", "/v1/FireTV/appsV2", "", &body, true, 12000);
    if (s != 200 || !body) { if (s > 0) snprintf(g_err, sizeof g_err, "The Fire TV wouldn't list its apps (%d).", s); free(body); return 0; }
    int n = 0;
    // walk objects; an app object has a name and an appId or packageName
    int depth = 0; const char *stack[32]; bool str = false;
    for (const char *p = body; *p && n < max; p++) {
        if (str) { if (*p == '\\') p++; else if (*p == '"') str = false; continue; }
        if (*p == '"') { str = true; continue; }
        if (*p == '{') { if (depth < 32) stack[depth] = p; depth++; }
        else if (*p == '}' && depth > 0) {
            depth--;
            if (depth >= 32) continue;
            const char *st = stack[depth], *en = p;
            TvApp a = {{0}};
            bool has = json_str(st, en, "appId", a.id, sizeof a.id) || json_str(st, en, "packageName", a.id, sizeof a.id);
            if (!has || !a.id[0]) continue;
            if (json_bool(st, en, "isInstalled") == 0) continue;
            bool plain = true;
            for (char *c = a.id; *c; c++) plain &= isalnum((unsigned char)*c) || *c == '.' || *c == '_' || *c == '-';
            if (!plain) continue;
            if (!json_str(st, en, "name", a.name, sizeof a.name) || !a.name[0]) snprintf(a.name, sizeof a.name, "%s", a.id);
            bool dup = false;
            for (int i = 0; i < n; i++) dup |= !strcmp(out[i].id, a.id);
            if (!dup) out[n++] = a;
        }
    }
    free(body);
    qsort(out, n, sizeof *out, app_cmp);
    return n;
}

// ---------------------------------------------------------------- finding and pairing
static bool tag(const char *xml, const char *name, char *out, int n) {
    char o[40], c[40];
    snprintf(o, sizeof o, "<%s>", name); snprintf(c, sizeof c, "</%s>", name);
    const char *a = strstr(xml, o), *b = a ? strstr(a, c) : NULL;
    if (!a || !b) return false;
    a += strlen(o);
    int l = b - a; if (l > n - 1) l = n - 1;
    memcpy(out, a, l); out[l] = 0;
    return true;
}

bool ftv_describe(u32 ip, const char *loc, FoundTv *tv) {
    // loc = http://ip:port/path
    const char *p = strstr(loc, "://");
    if (!p) return false;
    p += 3;
    const char *colon = strchr(p, ':'), *slash = strchr(p, '/');
    int port = 80;
    if (colon && (!slash || colon < slash)) port = atoi(colon + 1);
    const char *path = slash ? slash : "/";
    HttpAnswer a = http_request("GET", ip, port, false, path, "", NULL, 2500);
    bool ok = false;
    if (a.status == 200 && a.body) {
        char maker[64] = "";
        memset(tv, 0, sizeof *tv);
        tv->ip = ip;
        tag(a.body, "manufacturer", maker, sizeof maker);
        tag(a.body, "modelName", tv->model, sizeof tv->model);
        tag(a.body, "friendlyName", tv->name, sizeof tv->name);
        tag(a.body, "UDN", tv->udn, sizeof tv->udn);
        ok = strstr(maker, "mazon") || !strncmp(tv->model, "AFT", 3);
        if (!tv->name[0]) snprintf(tv->name, sizeof tv->name, "Fire TV");
    }
    http_free(&a);
    return ok;
}

char g_pc_tvname[64];
// Calls out to Fire TV Remote on a PC (UDP 8096); its answer can carry the TV's address.
u32 pc_ask_tv(void) {
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s < 0) return 0;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes);
    struct sockaddr_in me = {0};
    me.sin_family = AF_INET; me.sin_port = htons(51962); me.sin_addr.s_addr = INADDR_ANY;
    bind(s, (struct sockaddr *)&me, sizeof me);
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    u32 targets[2] = {0xFFFFFFFFu, net_my_ip() | 0xFF000000u};
    u32 tv = 0;
    for (int round = 0; round < 2 && !tv; round++) {
        for (int t = 0; t < 2; t++) {
            struct sockaddr_in to = {0};
            to.sin_family = AF_INET; to.sin_port = htons(8096); to.sin_addr.s_addr = targets[t];
            sendto(s, "FTV3DS?", 7, 0, (struct sockaddr *)&to, sizeof to);
        }
        u64 end = osGetTime() + 700;
        while (osGetTime() < end && !tv) {
            struct pollfd p = {s, POLLIN, 0};
            if (poll(&p, 1, 100) <= 0) continue;
            char b[160];
            int n = recv(s, b, sizeof b - 1, 0);
            if (n < 8) continue;
            b[n] = 0;
            if (strncmp(b, "FTV3DS!", 7)) continue;
            char *ipl = strstr(b, "\nip=");
            if (!ipl) continue;
            char ipt[20]; int il = strcspn(ipl + 4, "\r\n ");
            if (il > 15) continue;
            memcpy(ipt, ipl + 4, il); ipt[il] = 0;
            u32 ip = inet_addr(ipt);
            if (ip == INADDR_NONE || !ip) continue;
            int nl = strcspn(b + 8, "\n");
            if (nl > 63) nl = 63;
            memcpy(g_pc_tvname, b + 8, nl); g_pc_tvname[nl] = 0;
            tv = ip;
        }
    }
    close(s);
    return tv;
}

int ftv_find(FoundTv *out, int max) {
    u32 ips[16]; char locs[16][160];
    int n = ssdp_search(ips, locs, 16, 2500), found = 0;
    for (int i = 0; i < n && found < max; i++)
        if (ftv_describe(ips[i], locs[i], &out[found])) found++;
    if (found) return found;
    // the Fire TV Remote app on a PC knows the TV's address: ask it
    u32 pc_tv = pc_ask_tv();
    if (pc_tv) {
        HttpAnswer a = http_request("GET", pc_tv, DIAL_PORT, false, "/apps/FireTVRemote", "", NULL, 2500);
        int st = a.status;
        http_free(&a);
        if (st == 200 || st == 0) {   // even if the TV is asleep, it's worth trying
            memset(&out[0], 0, sizeof out[0]);
            out[0].ip = pc_tv;
            snprintf(out[0].name, sizeof out[0].name, "%s", g_pc_tvname[0] ? g_pc_tvname : "Fire TV");
            return 1;
        }
    }
    // some routers drop that question, so knock on every home address
    u32 open[16];
    int m = scan_port(DIAL_PORT, open, 16);
    for (int i = 0; i < m && found < max; i++) {
        HttpAnswer a = http_request("GET", open[i], DIAL_PORT, false, "/apps/FireTVRemote", "", NULL, 2000);
        if (a.status == 200) {
            memset(&out[found], 0, sizeof out[found]);
            out[found].ip = open[i];
            snprintf(out[found].name, sizeof out[found].name, "Fire TV (%s)", ip_str(open[i]));
            found++;
        }
        http_free(&a);
    }
    return found;
}

bool ftv_choose(const FoundTv *tv) {
    http_drop_kept();
    g_tv.ip = tv->ip;
    g_tv.token[0] = 0;
    snprintf(g_tv.name, sizeof g_tv.name, "%s", tv->name);
    snprintf(g_tv.model, sizeof g_tv.model, "%s", tv->model);
    snprintf(g_tv.udn, sizeof g_tv.udn, "%s", tv->udn);
    int s = call("POST", "/v1/FireTV/pin/display", "{\"friendlyName\": \"3DS Remote\"}", NULL, false, 10000);
    if (s != 200) { if (s > 0) snprintf(g_err, sizeof g_err, "The Fire TV wouldn't show a PIN (%d).", s); return false; }
    return true;
}

bool ftv_pin(const char *digits) {
    char body[64], *ans = NULL, token[160] = "";
    snprintf(body, sizeof body, "{\"pin\": \"%s\"}", digits);
    int s = call("POST", "/v1/FireTV/pin/verify", body, &ans, false, 10000);
    if (ans) { json_str(ans, ans + strlen(ans), "description", token, sizeof token); free(ans); }
    if (s != 200 || !token[0] || !strcmp(token, "OK") || !strcmp(token, "FAILED")) {
        if (s >= 0) snprintf(g_err, sizeof g_err, "That PIN didn't match. Check the TV and try again.");
        return false;
    }
    snprintf(g_tv.token, sizeof g_tv.token, "%s", token);
    cfg_save();
    return true;
}
