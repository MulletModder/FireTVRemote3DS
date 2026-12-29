#include "stream.h"
#include "net.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/stat.h>

#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_SIMD
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define TCP_PORT 8095
#define UDP_PORT 8096
#define TW 512
#define TH 256
#define PW 400
#define PH 225
#define PC_FILE "sdmc:/3ds/FireTVRemote/pc.txt"

volatile int g_st_state = ST_OFF;
volatile float g_st_fps;
u32 g_st_pc;
char g_st_tvname[64];

static C3D_Tex tex;
static C2D_Image img;
static Tex3DS_SubTexture sub = {PW, PH, 0.0f, 1.0f, PW / (float)TW, 1.0f - PH / (float)TH};
static u16 *back;                 // newest picture, already in the texture's tile order
static volatile bool fresh, have_pic;
static LightLock lock;
static Thread th;
static volatile bool want;
static volatile int sock = -1;
static u16 morton[64];

void stream_init(void) {
    C3D_TexInit(&tex, TW, TH, GPU_RGB565);
    C3D_TexSetFilter(&tex, GPU_LINEAR, GPU_LINEAR);
    memset(tex.data, 0, tex.size);
    img.tex = &tex;
    img.subtex = &sub;
    back = calloc(TW * TH, 2);
    LightLock_Init(&lock);
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            morton[y * 8 + x] = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
    FILE *f = fopen(PC_FILE, "r");
    if (f) {
        char b[32] = {0};
        if (fgets(b, sizeof b, f)) { b[strcspn(b, "\r\n")] = 0; g_st_pc = inet_addr(b); if (g_st_pc == INADDR_NONE) g_st_pc = 0; }
        fclose(f);
    }
}

static void save_pc(void) {
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/FireTVRemote", 0777);
    FILE *f = fopen(PC_FILE, "w");
    if (f) { fprintf(f, "%s\n", ip_str(g_st_pc)); fclose(f); }
}

void stream_set_pc(const char *dotted) {
    u32 ip = inet_addr(dotted);
    if (ip == INADDR_NONE || !ip) return;
    g_st_pc = ip;
    save_pc();
}

// Calls out on the home network; "Fire TV Remote" on the PC answers with the TV's name.
static u32 find_pc(void) {
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s < 0) return 0;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes);
    struct sockaddr_in me = {0};
    me.sin_family = AF_INET; me.sin_port = htons(51961); me.sin_addr.s_addr = INADDR_ANY;
    bind(s, (struct sockaddr *)&me, sizeof me);
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    u32 mine = net_my_ip();
    u32 targets[2] = {0xFFFFFFFFu, mine | 0xFF000000u};   // everyone, and everyone on this /24 (network order)
    u32 found = 0;
    for (int round = 0; round < 3 && !found && want; round++) {
        for (int t = 0; t < 2; t++) {
            struct sockaddr_in to = {0};
            to.sin_family = AF_INET; to.sin_port = htons(UDP_PORT); to.sin_addr.s_addr = targets[t];
            sendto(s, "FTV3DS?", 7, 0, (struct sockaddr *)&to, sizeof to);
        }
        u64 end = osGetTime() + 700;
        while (osGetTime() < end && want) {
            struct pollfd p = {s, POLLIN, 0};
            if (poll(&p, 1, 100) <= 0) continue;
            char b[128];
            struct sockaddr_in who; socklen_t wl = sizeof who;
            int n = recvfrom(s, b, sizeof b - 1, 0, (struct sockaddr *)&who, &wl);
            if (n < 7) continue;
            b[n] = 0;
            if (strncmp(b, "FTV3DS!", 7)) continue;
            found = who.sin_addr.s_addr;
            if (n > 8) { int nl = strcspn(b + 8, "\r\n"); if (nl > 63) nl = 63; memcpy(g_st_tvname, b + 8, nl); g_st_tvname[nl] = 0; }
            break;
        }
    }
    close(s);
    return found;
}

static bool read_all(int s, void *to, int n, int ms) {
    u8 *p = to;
    while (n > 0 && want) {
        struct pollfd pf = {s, POLLIN, 0};
        int pr = poll(&pf, 1, ms);
        if (pr <= 0) return false;
        int k = recv(s, p, n, 0);
        if (k <= 0) return false;
        p += k; n -= k;
    }
    return n == 0;
}

static void to_texture(const u8 *rgb, int w, int h) {
    // centre the picture in 400x225, letterboxed if it isn't 16:9
    LightLock_Lock(&lock);
    int ox = (PW - w) / 2, oy = (PH - h) / 2;
    if (ox < 0) ox = 0;
    if (oy < 0) oy = 0;
    if (w > PW) w = PW;
    if (h > PH) h = PH;
    if (ox || oy) memset(back, 0, TW * TH * 2);
    for (int y = 0; y < h; y++) {
        int ty = y + oy;
        const u8 *src = rgb + (size_t)y * w * 3;   // rows were cut down to PW wide above only if w <= PW
        u16 *row = back + ((ty >> 3) * (TW >> 3)) * 64;
        const u16 *mo = morton + (ty & 7) * 8;
        for (int x = 0; x < w; x++, src += 3) {
            int tx = x + ox;
            row[((tx >> 3) << 6) + mo[tx & 7]] = (u16)(((src[0] >> 3) << 11) | ((src[1] >> 2) << 5) | (src[2] >> 3));
        }
    }
    fresh = true;
    LightLock_Unlock(&lock);
}

static void worker(void *arg) {
    (void)arg;
    u8 *jpeg = malloc(512 * 1024);
    while (want) {
        if (!g_st_pc) {
            g_st_state = ST_FINDING;
            u32 ip = find_pc();
            if (!want) break;
            if (!ip) { g_st_state = ST_NOPC; break; }
            g_st_pc = ip;
            save_pc();
        }
        g_st_state = ST_CONNECTING;
        int s = tcp_connect(g_st_pc, TCP_PORT, 3000);
        if (s < 0) {
            // the PC may have a new address: look again once
            u32 ip = find_pc();
            if (ip && ip != g_st_pc) { g_st_pc = ip; save_pc(); continue; }
            g_st_state = ST_NOPC;
            break;
        }
        sock = s;
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        static const char ask[] = "GET /3ds/stream HTTP/1.0\r\nUser-Agent: 3DS-FireTVRemote\r\n\r\n";
        send(s, ask, sizeof ask - 1, 0);
        g_st_state = ST_WAITING;
        // headers (the PC may wait for you to click Yes the first time, so allow a while)
        char head[1024]; int hl = 0;
        bool ok = false;
        while (hl < (int)sizeof head - 1 && want) {
            if (!read_all(s, head + hl, 1, 60000)) break;
            hl++;
            head[hl] = 0;
            if (hl >= 4 && !memcmp(head + hl - 4, "\r\n\r\n", 4)) { ok = true; break; }
        }
        if (!ok || strncmp(head + 9, "200", 3)) {
            close(s); sock = -1;
            g_st_state = ok && !strncmp(head + 9, "403", 3) ? ST_REFUSED : ST_LOST;
            break;
        }
        char *nm = strstr(head, "X-TV-Name: ");
        if (nm) { nm += 11; int n = strcspn(nm, "\r\n"); if (n > 63) n = 63; memcpy(g_st_tvname, nm, n); g_st_tvname[n] = 0; }
        u64 t0 = osGetTime(); int frames = 0;
        while (want) {
            u8 l4[4];
            if (!read_all(s, l4, 4, 8000)) break;
            u32 n = (u32)l4[0] << 24 | l4[1] << 16 | l4[2] << 8 | l4[3];
            if (!n) continue;                          // still there, nothing new
            if (n > 512 * 1024) break;
            if (!read_all(s, jpeg, n, 8000)) break;
            int w, h, c;
            u8 *rgb = stbi_load_from_memory(jpeg, n, &w, &h, &c, 3);
            if (!rgb) continue;
            if (w <= PW && h <= PH) to_texture(rgb, w, h);
            stbi_image_free(rgb);
            g_st_state = ST_LIVE;
            frames++;
            u64 now = osGetTime();
            if (now - t0 >= 1000) { g_st_fps = frames * 1000.0f / (now - t0); frames = 0; t0 = now; }
        }
        close(s); sock = -1;
        if (want) { g_st_state = ST_LOST; svcSleepThread(1000000000LL); }   // try again in a second
    }
    free(jpeg);
    if (!want) g_st_state = ST_OFF;
}

void stream_start(void) {
    if (th) {
        if (g_st_state != ST_NOPC && g_st_state != ST_REFUSED && g_st_state != ST_LOST && g_st_state != ST_OFF) return;
        stream_stop();
    }
    want = true;
    g_st_state = ST_FINDING;
    g_st_fps = 0;
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    // a little below the remote, so button presses always go first
    th = threadCreate(worker, NULL, 96 * 1024, prio + 1, -2, false);
}

void stream_stop(void) {
    want = false;
    int s = sock;
    if (s >= 0) shutdown(s, SHUT_RDWR);
    if (th) { threadJoin(th, 5000000000LL); threadFree(th); th = NULL; }
    g_st_state = ST_OFF;
}

bool stream_upload(void) {
    if (fresh) {
        LightLock_Lock(&lock);
        memcpy(tex.data, back, TW * TH * 2);
        fresh = false;
        LightLock_Unlock(&lock);
        C3D_TexFlush(&tex);
        have_pic = true;
    }
    return have_pic && g_st_state != ST_OFF;
}

void stream_draw(float x, float y) { C2D_DrawImageAt(img, x, y, 0.5f, NULL, 1.0f, 1.0f); }

void stream_exit(void) {
    stream_stop();
    C3D_TexDelete(&tex);
    free(back);
}
