// Fire TV Remote for 3DS
// Bottom screen: a touch remote. Top screen: status, the button guide and your Fire TV's apps.
#include <3ds.h>
#include <citro2d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "net.h"
#include "ftv.h"
#include "stream.h"
#include "breakout.h"
#include <arpa/inet.h>

#define VERSION "1.1.1"

// ---------------------------------------------------------------- background worker
enum { J_PRESS, J_TYPE, J_APPS, J_OPEN, J_FIND, J_CHOOSE, J_PIN, J_MANUAL };
typedef struct { int kind; char arg[128]; } Job;
#define QN 24
static Job q[QN]; static int qh, qt;
static LightLock qlock;
static LightEvent qev;
static volatile bool running = true, busy;

static FoundTv found[8]; static volatile int nfound = -1;   // -1 = not searched
static TvApp apps[120]; static volatile int napps = -1;
static volatile int pair_state;   // 0 idle, 1 PIN on TV (enter it), 2 paired, -1 failed
static char toast[128]; static u64 toast_t; static bool toast_bad;

static void say(const char *s, bool bad) { snprintf(toast, sizeof toast, "%s", s); toast_t = osGetTime(); toast_bad = bad; }

static bool push(int kind, const char *arg) {
    LightLock_Lock(&qlock);
    int n = (qt + 1) % QN;
    bool ok = n != qh;
    if (ok) { q[qt].kind = kind; snprintf(q[qt].arg, sizeof q[qt].arg, "%s", arg ? arg : ""); qt = n; }
    LightLock_Unlock(&qlock);
    if (ok) LightEvent_Signal(&qev);
    return ok;
}

static const char *pretty(const char *w) {
    static const char *map[][2] = {{"dpad_up", "Up"}, {"dpad_down", "Down"}, {"dpad_left", "Left"}, {"dpad_right", "Right"}, {"select", "OK"},
        {"back", "Back"}, {"home", "Home"}, {"menu", "Menu"}, {"play_pause", "Play / Pause"}, {"rewind", "Rewind"}, {"fast_forward", "Fast forward"},
        {"volume_up", "Volume +"}, {"volume_down", "Volume -"}, {"mute", "Mute"}, {"sleep", "Sleep"}};
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++) if (!strcmp(map[i][0], w)) return map[i][1];
    return w;
}

static void worker(void *arg) {
    (void)arg;
    while (running) {
        LightEvent_Wait(&qev);
        for (;;) {
            Job j;
            LightLock_Lock(&qlock);
            bool have = qh != qt;
            if (have) { j = q[qh]; qh = (qh + 1) % QN; }
            LightLock_Unlock(&qlock);
            if (!have || !running) break;
            busy = true;
            g_err[0] = 0;
            switch (j.kind) {
            case J_PRESS: if (ftv_press(j.arg)) say(pretty(j.arg), false); else say(g_err, true); break;
            case J_TYPE: if (ftv_type(j.arg)) say("Text sent", false); else say(g_err, true); break;
            case J_OPEN: if (ftv_open(j.arg)) say("Opening app", false); else say(g_err, true); break;
            case J_APPS: { int n = ftv_apps(apps, 120); napps = n; if (!n) say(g_err[0] ? g_err : "No apps found", true); break; }
            case J_FIND: nfound = ftv_find(found, 8); if (!nfound) say("No Fire TV found. Press X to type its address.", true); break;
            case J_CHOOSE: pair_state = ftv_choose(&found[atoi(j.arg)]) ? 1 : -1; if (pair_state < 0) say(g_err, true); break;
            case J_MANUAL: {
                FoundTv t = {0}; t.ip = inet_addr(j.arg); snprintf(t.name, sizeof t.name, "Fire TV");
                found[0] = t; nfound = 1;
                pair_state = ftv_choose(&t) ? 1 : -1; if (pair_state < 0) say(g_err, true); break;
            }
            case J_PIN: if (ftv_pin(j.arg)) { pair_state = 2; say("Paired! Your 3DS is now a Fire TV remote.", false); } else { pair_state = -1; say(g_err, true); } break;
            }
            busy = false;
        }
    }
}

// ---------------------------------------------------------------- drawing helpers
static C2D_TextBuf tbuf;
#define RGB(r, g, b) ((u32)(r) | ((u32)(g) << 8) | ((u32)(b) << 16) | 0xFF000000u)
static const u32 BG = RGB(18, 20, 24), PANEL = RGB(34, 37, 43), KEY = RGB(48, 52, 60), KEYHI = RGB(72, 78, 90), INK = RGB(236, 238, 242),
                 DIM = RGB(140, 146, 158), ORANGE = RGB(255, 153, 0), GREEN = RGB(90, 210, 120), RGBA_DIM = 0xA0FFFFFFu;

static void text(const char *s, float x, float y, float sc, u32 col, int align) {
    C2D_Text t;
    C2D_TextParse(&t, tbuf, s);
    C2D_TextOptimize(&t);
    u32 f = C2D_WithColor | (align == 1 ? C2D_AlignCenter : align == 2 ? C2D_AlignRight : 0);
    C2D_DrawText(&t, f, x, y, 0.5f, sc, sc, col);
}
static void rrect(float x, float y, float w, float h, float r, u32 c) {
    if (r * 2 > h) r = h / 2;
    if (r * 2 > w) r = w / 2;
    C2D_DrawRectSolid(x + r, y, 0, w - 2 * r, h, c);
    C2D_DrawRectSolid(x, y + r, 0, w, h - 2 * r, c);
    C2D_DrawCircleSolid(x + r, y + r, 0, r, c);
    C2D_DrawCircleSolid(x + w - r, y + r, 0, r, c);
    C2D_DrawCircleSolid(x + r, y + h - r, 0, r, c);
    C2D_DrawCircleSolid(x + w - r, y + h - r, 0, r, c);
}
static void tri(float x0, float y0, float x1, float y1, float x2, float y2, u32 c) { C2D_DrawTriangle(x0, y0, c, x1, y1, c, x2, y2, c, 0); }

// ---------------------------------------------------------------- bottom-screen remote
typedef struct { const char *what; float x, y, w, h; int shape; const char *label; } Btn;   // shape 0 pill, 1 circle
enum { B_SLEEP, B_KBD, B_APPS, B_WATCH, B_TV, B_BACK, B_HOME, B_MENU, B_MUTE, B_VUP, B_VDN, B_REW, B_PLAY, B_FF, NB };
static Btn btns[NB] = {
    {"sleep", 4, 6, 54, 24, 0, "Sleep"}, {"kbd", 62, 6, 72, 24, 0, "Keyboard"}, {"apps", 138, 6, 52, 24, 0, "Apps"}, {"watch", 194, 6, 58, 24, 0, "Watch"}, {"tv", 256, 6, 60, 24, 0, "TV"},
    {"back", 204, 58, 36, 36, 1, NULL}, {"home", 246, 58, 36, 36, 1, NULL}, {"menu", 288, 58, 28, 36, 1, NULL},
    {"mute", 208, 128, 36, 36, 1, NULL}, {"volume_up", 256, 104, 52, 42, 0, "+"}, {"volume_down", 256, 148, 52, 42, 0, "-"},
    {"rewind", 30, 196, 40, 38, 1, NULL}, {"play_pause", 74, 196, 40, 38, 1, NULL}, {"fast_forward", 118, 196, 40, 38, 1, NULL},
};
#define DPX 92
#define DPY 120
#define DPR 64
#define OKR 25

static int pressed_btn = -1; static const char *pressed_dir = NULL;

static void draw_icon(int i, float cx, float cy, u32 c) {
    switch (i) {
    case B_BACK: tri(cx - 9, cy, cx + 1, cy - 8, cx + 1, cy + 8, c); C2D_DrawRectSolid(cx, cy - 3, 0, 9, 6, c); break;
    case B_HOME: tri(cx - 10, cy - 1, cx, cy - 10, cx + 10, cy - 1, c); C2D_DrawRectSolid(cx - 7, cy - 1, 0, 14, 10, c); C2D_DrawRectSolid(cx - 2, cy + 3, 0, 4, 6, PANEL); break;
    case B_MENU: for (int k = -1; k <= 1; k++) C2D_DrawRectSolid(cx - 8, cy + k * 6 - 1.5f, 0, 16, 3, c); break;
    case B_MUTE: C2D_DrawRectSolid(cx - 10, cy - 4, 0, 6, 8, c); tri(cx - 6, cy - 4, cx + 2, cy - 10, cx + 2, cy + 10, c); tri(cx - 6, cy - 4, cx + 2, cy + 10, cx - 6, cy + 4, c);
        C2D_DrawLine(cx + 5, cy - 5, c, cx + 12, cy + 5, c, 2.5f, 0); C2D_DrawLine(cx + 12, cy - 5, c, cx + 5, cy + 5, c, 2.5f, 0); break;
    case B_REW: tri(cx - 11, cy, cx - 1, cy - 7, cx - 1, cy + 7, c); tri(cx - 1, cy, cx + 9, cy - 7, cx + 9, cy + 7, c); break;
    case B_FF: tri(cx + 11, cy, cx + 1, cy - 7, cx + 1, cy + 7, c); tri(cx + 1, cy, cx - 9, cy - 7, cx - 9, cy + 7, c); break;
    case B_PLAY: tri(cx - 9, cy - 8, cx - 9, cy + 8, cx + 2, cy, c); C2D_DrawRectSolid(cx + 4, cy - 8, 0, 3, 16, c); C2D_DrawRectSolid(cx + 9, cy - 8, 0, 3, 16, c); break;
    }
}

static bool watching;
static void draw_remote(bool paired) {
    // body
    rrect(2, 36, 316, 202, 16, PANEL);
    for (int i = 0; i < NB; i++) {
        Btn *b = &btns[i];
        bool down = pressed_btn == i;
        u32 c = down ? KEYHI : KEY;
        if (i == B_TV && !paired) c = down ? KEYHI : RGB(120, 70, 10);
        if (i == B_WATCH && watching) c = down ? KEYHI : RGB(190, 110, 0);
        if (b->shape == 1) C2D_DrawCircleSolid(b->x + b->w / 2, b->y + b->h / 2, 0, fminf(b->w, b->h) / 2, c);
        else rrect(b->x, b->y, b->w, b->h, 10, c);
        if (b->label) text(b->label, b->x + b->w / 2, b->y + b->h / 2 - (strlen(b->label) == 1 ? 13 : 7), strlen(b->label) == 1 ? 0.95f : 0.5f, INK, 1);
        else draw_icon(i, b->x + b->w / 2, b->y + b->h / 2, INK);
    }
    // volume label
    text("VOL", 282, 192, 0.42f, DIM, 1);
    // d-pad ring
    C2D_DrawCircleSolid(DPX, DPY, 0, DPR, KEY);
    if (pressed_dir && strcmp(pressed_dir, "select")) {
        float a = !strcmp(pressed_dir, "dpad_up") ? -M_PI / 2 : !strcmp(pressed_dir, "dpad_down") ? M_PI / 2 : !strcmp(pressed_dir, "dpad_left") ? M_PI : 0;
        for (float d = -0.75f; d < 0.75f; d += 0.25f)
            tri(DPX, DPY, DPX + cosf(a + d) * DPR, DPY + sinf(a + d) * DPR, DPX + cosf(a + d + 0.25f) * DPR, DPY + sinf(a + d + 0.25f) * DPR, KEYHI);
    }
    C2D_DrawCircleSolid(DPX, DPY, 0, OKR + 6, PANEL);
    C2D_DrawCircleSolid(DPX, DPY, 0, OKR, pressed_dir && !strcmp(pressed_dir, "select") ? KEYHI : RGB(58, 63, 72));
    text("OK", DPX, DPY - 8, 0.6f, INK, 1);
    float m = DPR - 14;
    tri(DPX, DPY - m - 6, DPX - 7, DPY - m + 3, DPX + 7, DPY - m + 3, DIM);
    tri(DPX, DPY + m + 6, DPX - 7, DPY + m - 3, DPX + 7, DPY + m - 3, DIM);
    tri(DPX - m - 6, DPY, DPX - m + 3, DPY - 7, DPX - m + 3, DPY + 7, DIM);
    tri(DPX + m + 6, DPY, DPX + m - 3, DPY - 7, DPX + m - 3, DPY + 7, DIM);
    text("Back", 222, 96, 0.4f, DIM, 1); text("Home", 264, 96, 0.4f, DIM, 1); text("Menu", 302, 96, 0.4f, DIM, 1);
    text("Mute", 226, 166, 0.4f, DIM, 1);
}

static int hit_button(int x, int y) {
    for (int i = 0; i < NB; i++) {
        Btn *b = &btns[i];
        if (b->shape == 1) { float dx = x - (b->x + b->w / 2), dy = y - (b->y + b->h / 2), r = fminf(b->w, b->h) / 2 + 4; if (dx * dx + dy * dy <= r * r) return i; }
        else if (x >= b->x - 3 && x < b->x + b->w + 3 && y >= b->y - 3 && y < b->y + b->h + 3) return i;
    }
    return -1;
}
static const char *hit_dpad(int x, int y) {
    float dx = x - DPX, dy = y - DPY, d = sqrtf(dx * dx + dy * dy);
    if (d <= OKR + 4) return "select";
    if (d > DPR + 6) return NULL;
    if (fabsf(dx) > fabsf(dy)) return dx < 0 ? "dpad_left" : "dpad_right";
    return dy < 0 ? "dpad_up" : "dpad_down";
}

// ---------------------------------------------------------------- top screen
enum { V_REMOTE, V_APPS, V_SETUP, V_GAME };
static int view = V_REMOTE, app_sel, app_top, tv_sel;

static void draw_watch(void) {
    const char *a = "", *b = "";
    char pcl[80];
    snprintf(pcl, sizeof pcl, "PC at %s", ip_str(g_st_pc));
    switch (g_st_state) {
    case ST_FINDING: a = "Looking for Fire TV Remote on your PC..."; b = "It must be open on a PC on the same Wi-Fi."; break;
    case ST_CONNECTING: a = "Connecting to your PC..."; b = pcl; break;
    case ST_WAITING: a = "Waiting for the TV's picture..."; b = "First time? Click Yes on your PC to allow this 3DS."; break;
    case ST_LIVE: a = "Starting the picture..."; break;
    case ST_REFUSED: a = "Your PC said no."; b = "A: ask again"; break;
    case ST_NOPC: a = "Couldn't find Fire TV Remote on your PC."; b = "A: try again    X: type your PC's address"; break;
    case ST_LOST: a = "Lost the picture. Trying again..."; b = pcl; break;
    default: a = "Tap Watch to see the TV's screen here."; break;
    }
    text("WATCH THE TV", 10, 60, 0.45f, DIM, 0);
    text(a, 200, 96, 0.6f, INK, 1);
    text(b, 200, 122, 0.48f, DIM, 1);
    text("Needs Fire TV Remote open on your PC, with ADB debugging on the TV.", 200, 172, 0.42f, DIM, 1);
    text("Netflix and other protected shows show black.", 200, 188, 0.42f, DIM, 1);
}

static void draw_top(bool paired) {
    if (watching && view == V_REMOTE && stream_upload()) {
        stream_draw(0, 7);   // 400x225, centred on the 240-line screen
        static u64 lastfps; static char f[40];
        if (osGetTime() - lastfps > 1000) { lastfps = osGetTime(); if (g_st_fps >= 1) snprintf(f, sizeof f, "%d fps", (int)(g_st_fps + 0.5f)); else f[0] = 0; }
        text(f, 396, 226, 0.36f, RGBA_DIM, 2);
        if (toast[0] && osGetTime() - toast_t < 1500) { rrect(100, 212, 200, 20, 8, toast_bad ? RGB(90, 30, 28) : RGB(30, 70, 40)); text(toast, 200, 214, 0.45f, INK, 1); }
        return;
    }
    C2D_DrawRectSolid(0, 0, 0, 400, 30, PANEL);
    C2D_DrawRectSolid(0, 30, 0, 400, 2, ORANGE);
    text("Hotstick 3DS Remote", 10, 6, 0.62f, INK, 0);
    text("v" VERSION, 392, 9, 0.45f, DIM, 2);
    char line[160];
    if (paired) snprintf(line, sizeof line, "%s  -  %s", g_tv.name[0] ? g_tv.name : "Fire TV", ip_str(g_tv.ip));
    else snprintf(line, sizeof line, "Not paired yet - tap TV setup below");
    text(line, 10, 38, 0.5f, paired ? GREEN : ORANGE, 0);
    if (busy) { float a = osGetTime() / 120.0f; C2D_DrawCircleSolid(388 + cosf(a) * 5, 46 + sinf(a) * 5, 0, 2.5f, ORANGE); }

    if (view == V_APPS) {
        text("APPS  (A open, B close, Up/Down scroll)", 10, 60, 0.45f, DIM, 0);
        if (napps < 0) text("Loading your apps...", 200, 120, 0.6f, INK, 1);
        else if (napps == 0) text("No apps listed.", 200, 120, 0.6f, INK, 1);
        else for (int i = 0; i < 8 && app_top + i < napps; i++) {
            int k = app_top + i;
            float y = 78 + i * 19;
            if (k == app_sel) rrect(6, y - 1, 388, 18, 5, KEY);
            text(apps[k].name, 14, y, 0.5f, k == app_sel ? INK : DIM, 0);
        }
    } else if (view == V_SETUP) {
        text("CONNECT TO YOUR FIRE TV", 10, 60, 0.45f, DIM, 0);
        if (pair_state == 1) {
            text("A PIN is showing on your TV.", 200, 92, 0.6f, INK, 1);
            text("Press A to type it in.", 200, 116, 0.6f, ORANGE, 1);
        } else if (nfound < 0) {
            text(busy ? "Searching your Wi-Fi for Fire TVs..." : "Press A to search for Fire TVs", 200, 100, 0.6f, INK, 1);
            text("X: type the TV's address instead", 200, 128, 0.5f, DIM, 1);
        } else if (nfound == 0) {
            text("No Fire TV found on this Wi-Fi.", 200, 92, 0.6f, INK, 1);
            text("A: search again   X: type its address", 200, 118, 0.5f, DIM, 1);
            text("Fire TV: Settings > My Fire TV > About > Network", 200, 138, 0.45f, DIM, 1);
        } else {
            for (int i = 0; i < nfound; i++) {
                float y = 82 + i * 22;
                if (i == tv_sel) rrect(6, y - 2, 388, 20, 6, KEY);
                snprintf(line, sizeof line, "%s   %s", found[i].name, ip_str(found[i].ip));
                text(line, 14, y, 0.52f, i == tv_sel ? INK : DIM, 0);
            }
            text("A: pair with this TV   X: type an address   B: back", 200, 214, 0.45f, DIM, 1);
        }
    } else if (watching) {
        draw_watch();
    } else {
        static const char *guide[][2] = {{"D-Pad / Circle Pad", "Navigate"}, {"A", "OK"}, {"B", "Back"}, {"X", "Home"}, {"Y", "Menu"},
            {"L / R", "Rewind / Fast forward"}, {"START", "Play / Pause"}, {"ZL / ZR  or  C-stick", "Volume - / +"}, {"SELECT", "Keyboard (type text)"}};
        for (unsigned i = 0; i < sizeof guide / sizeof *guide; i++) {
            float y = 62 + i * 17;
            text(guide[i][0], 150, y, 0.48f, ORANGE, 2);
            text(guide[i][1], 162, y, 0.48f, INK, 0);
        }
    }
    if (toast[0] && osGetTime() - toast_t < 3500) {
        rrect(10, 214, 380, 22, 8, toast_bad ? RGB(90, 30, 28) : RGB(30, 70, 40));
        text(toast, 200, 217, 0.48f, INK, 1);
    }
}

// ---------------------------------------------------------------- input helpers
static bool keyboard(const char *hint, char *out, int n, bool numpad, int maxlen) {
#ifdef TEST_KBD
    snprintf(out, n, "%s", maxlen == 4 ? "1234" : maxlen == 15 ? "127.0.0.1" : "hello tv"); (void)hint; (void)numpad; return true;
#endif
    SwkbdState kb;
    swkbdInit(&kb, numpad ? SWKBD_TYPE_NUMPAD : SWKBD_TYPE_NORMAL, 2, maxlen);
    swkbdSetHintText(&kb, hint);
    if (numpad && maxlen > 6) swkbdSetNumpadKeys(&kb, '.', 0);
    swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    out[0] = 0;
    return swkbdInputText(&kb, out, n) == SWKBD_BUTTON_CONFIRM && out[0];
}

int main(void) {
    osSetSpeedupEnable(true);   // New 3DS: full speed, for a smoother picture
    gfxInitDefault();
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS * 2);
    C2D_Prepare();
    C3D_RenderTarget *top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT), *bot = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    tbuf = C2D_TextBufNew(4096);
    stream_init();
    romfsInit();
    bool net = net_init();
    cfg_load();
    if (!net) say("Couldn't start networking. Is Wi-Fi on?", true);
    bool paired = g_tv.ip && g_tv.token[0];
    if (!paired) view = V_SETUP;

    LightLock_Init(&qlock);
    LightEvent_Init(&qev, RESET_ONESHOT);
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    Thread th = threadCreate(worker, NULL, 64 * 1024, prio - 1, -2, false);

    u64 rep_t = 0; const char *rep_what = NULL; int rep_n = 0;
    while (aptMainLoop()) {
        hidScanInput();
        u32 kd = hidKeysDown(), kh = hidKeysHeld(), ku = hidKeysUp();
        if ((kh & KEY_START) && (kh & KEY_SELECT)) break;
        paired = g_tv.ip && g_tv.token[0];
        if (pair_state == 2) { pair_state = 0; view = V_REMOTE; }

        static u64 secret_t; static int secret_n;
        if (view == V_GAME) {
            touchPosition gt; hidTouchRead(&gt);
            if (!bo_update(kd, kh, gt)) view = V_REMOTE;
            C2D_TextBufClear(tbuf);
            C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
            C2D_TargetClear(top, RGB(8, 9, 14)); C2D_TargetClear(bot, BG);
            C2D_SceneBegin(top); bo_draw_top(tbuf);
            C2D_SceneBegin(bot); bo_draw_bottom();
            C3D_FrameEnd(0);
            continue;
        }
        bool watch_stuck = watching && view == V_REMOTE && (g_st_state == ST_NOPC || g_st_state == ST_REFUSED);
        if (watch_stuck && (kd & KEY_A)) { stream_start(); kd &= ~KEY_A; }
        if (watch_stuck && (kd & KEY_X)) {
            char ip[20];
            if (keyboard("Your PC's address, e.g. 192.168.1.20", ip, sizeof ip, true, 15)) { stream_set_pc(ip); stream_start(); }
            kd &= ~KEY_X;
        }
        if (view == V_SETUP) {
            if (pair_state == 1 && (kd & KEY_A)) {
                char pin[8];
                if (keyboard("PIN shown on your TV", pin, sizeof pin, true, 4)) push(J_PIN, pin);
            } else if (nfound > 0 && pair_state != 1) {
                if (kd & KEY_DOWN) tv_sel = (tv_sel + 1) % nfound;
                if (kd & KEY_UP) tv_sel = (tv_sel + nfound - 1) % nfound;
                if (kd & KEY_A) { char a[8]; snprintf(a, sizeof a, "%d", tv_sel); push(J_CHOOSE, a); }
            } else if ((kd & KEY_A) && !busy) { nfound = -1; push(J_FIND, NULL); }
            if (kd & KEY_X) {
                char ip[20];
                if (keyboard("Fire TV address, e.g. 192.168.1.50", ip, sizeof ip, true, 15)) push(J_MANUAL, ip);
            }
            if ((kd & KEY_B) && paired) { view = V_REMOTE; pair_state = 0; }
        } else if (view == V_APPS) {
            if (napps > 0) {
                if (kd & (KEY_DOWN | KEY_CPAD_DOWN)) app_sel = (app_sel + 1) % napps;
                if (kd & (KEY_UP | KEY_CPAD_UP)) app_sel = (app_sel + napps - 1) % napps;
                if (kd & (KEY_RIGHT | KEY_R)) app_sel = app_sel + 8 < napps ? app_sel + 8 : napps - 1;
                if (kd & (KEY_LEFT | KEY_L)) app_sel = app_sel > 8 ? app_sel - 8 : 0;
                if (app_sel < app_top) app_top = app_sel;
                if (app_sel >= app_top + 8) app_top = app_sel - 7;
                if (kd & KEY_A) { push(J_OPEN, apps[app_sel].id); view = V_REMOTE; }
            }
            if (kd & KEY_B) view = V_REMOTE;
        } else if (paired) {
            // physical buttons -> remote
            static const struct { u32 key; const char *what; bool repeat; } map[] = {
                {KEY_DUP | KEY_CPAD_UP, "dpad_up", true}, {KEY_DDOWN | KEY_CPAD_DOWN, "dpad_down", true}, {KEY_DLEFT | KEY_CPAD_LEFT, "dpad_left", true},
                {KEY_DRIGHT | KEY_CPAD_RIGHT, "dpad_right", true}, {KEY_A, "select", false}, {KEY_B, "back", false}, {KEY_X, "home", false},
                {KEY_Y, "menu", false}, {KEY_L, "rewind", true}, {KEY_R, "fast_forward", true}, {KEY_START, "play_pause", false},
                {KEY_ZL | KEY_CSTICK_DOWN, "volume_down", true}, {KEY_ZR | KEY_CSTICK_UP, "volume_up", true}};
            for (unsigned i = 0; i < sizeof map / sizeof *map; i++) {
                if (kd & map[i].key) { push(J_PRESS, map[i].what); if (map[i].repeat) { rep_what = map[i].what; rep_t = osGetTime() + 380; rep_n = 0; } }
                if (rep_what == map[i].what && !(kh & map[i].key)) rep_what = NULL;
            }
            if (kd & KEY_SELECT) { char t[200]; if (keyboard("Text to type on the TV", t, sizeof t, false, 190)) push(J_TYPE, t); }
        }
        // touch remote (works in every view; buttons that need pairing are ignored until then)
        touchPosition tp; hidTouchRead(&tp);
        if ((kd & KEY_TOUCH) && tp.px >= 256 && tp.px < 310 && tp.py >= 194 && tp.py < 216) {   // the "VOL" label
            if (osGetTime() - secret_t > 3000) secret_n = 0;
            secret_t = osGetTime();
            if (++secret_n >= 5) { secret_n = 0; rep_what = NULL; bo_start(); view = V_GAME; continue; }
        } else if (kd & KEY_TOUCH) {
            int b = hit_button(tp.px, tp.py);
            const char *d = b < 0 ? hit_dpad(tp.px, tp.py) : NULL;
            pressed_btn = b; pressed_dir = d;
            if (b == B_WATCH) {
                watching = !watching;
                if (watching) { view = V_REMOTE; stream_start(); say("Watch: the TV's screen comes up top", false); }
                else stream_stop();
            } else if (b == B_TV) { view = V_SETUP; pair_state = 0; nfound = -1; tv_sel = 0; push(J_FIND, NULL); }
            else if (!paired && (b >= 0 || d)) say("Pair with your Fire TV first (TV setup).", true);
            else if (b == B_APPS) { view = V_APPS; napps = -1; app_sel = app_top = 0; push(J_APPS, NULL); }
            else if (b == B_KBD) { char t[200]; if (keyboard("Text to type on the TV", t, sizeof t, false, 190)) push(J_TYPE, t); pressed_btn = -1; }
            else if (b >= 0) {
                push(J_PRESS, btns[b].what);
                if (b == B_VUP || b == B_VDN || b == B_REW || b == B_FF) { rep_what = btns[b].what; rep_t = osGetTime() + 380; rep_n = 0; }
            } else if (d) {
                push(J_PRESS, d);
                if (strcmp(d, "select")) { rep_what = d; rep_t = osGetTime() + 380; rep_n = 0; }
            }
        }
        if (ku & KEY_TOUCH) { pressed_btn = -1; pressed_dir = NULL; if (!(kh & ~KEY_TOUCH)) rep_what = NULL; }
        // hold to repeat (only while the queue isn't backing up)
        if (rep_what && osGetTime() >= rep_t && paired && view == V_REMOTE) {
            LightLock_Lock(&qlock); int queued = (qt - qh + QN) % QN; LightLock_Unlock(&qlock);
            if (queued < 2) push(J_PRESS, rep_what);
            rep_t = osGetTime() + (rep_n++ > 6 ? 90 : 140);
        }

        C2D_TextBufClear(tbuf);
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C2D_TargetClear(top, BG); C2D_TargetClear(bot, BG);
        C2D_SceneBegin(top); draw_top(paired);
        C2D_SceneBegin(bot); draw_remote(paired);
        C3D_FrameEnd(0);
    }
    running = false;
    LightEvent_Signal(&qev);
    threadJoin(th, 2000000000LL);
    threadFree(th);
    stream_exit();
    net_exit();
    C2D_TextBufDelete(tbuf);
    C2D_Fini(); C3D_Fini(); gfxExit();
    return 0;
}
