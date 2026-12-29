#include "breakout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>

#define RGB(r, g, b) ((u32)(r) | ((u32)(g) << 8) | ((u32)(b) << 16) | 0xFF000000u)
#define RGBA(r, g, b, a) ((u32)(r) | ((u32)(g) << 8) | ((u32)(b) << 16) | ((u32)(a) << 24))
#define HS_FILE "sdmc:/3ds/FireTVRemote/breakout.txt"

#define COLS 10
#define ROWS 6
#define BW 29
#define BH 10
#define BX0 6
#define BY0 28
#define PADY 222
#define BALLR 3.0f

static u8 bricks[ROWS][COLS];      // hits left (0 = gone)
static float px, pw, bx, by, vx, vy, speed;
static int score, hiscore, lives, level, left;
static bool stuck, paused, over, newhi;
static int shake, flash;
typedef struct { float x, y, vx, vy; int life; u32 c; } Bit;
static Bit bits[64];
static int frame;

static const u32 rowcol[ROWS] = {RGB(255, 80, 70), RGB(255, 140, 40), RGB(255, 190, 40), RGB(110, 210, 110), RGB(70, 170, 255), RGB(170, 110, 255)};

static void load_hi(void) {
    FILE *f = fopen(HS_FILE, "r");
    hiscore = 0;
    if (f) { if (fscanf(f, "%d", &hiscore) != 1) hiscore = 0; fclose(f); }
}
static void save_hi(void) {
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/FireTVRemote", 0777);
    FILE *f = fopen(HS_FILE, "w");
    if (f) { fprintf(f, "%d\n", hiscore); fclose(f); }
}

static void lay_level(void) {
    left = 0;
    for (int r = 0; r < ROWS; r++)
        for (int c = 0; c < COLS; c++) {
            u8 hits = 1;
            if (level >= 2 && r < 2) hits = 2;                 // tougher top rows from level 2
            if (level >= 3 && ((r + c + level) % 7 == 0)) hits = 0;   // gaps make later levels different
            if (level >= 4 && r == 0) hits = 3;
            bricks[r][c] = hits;
            if (hits) left++;
        }
}

static void serve(void) {
    stuck = true;
    pw = level >= 3 ? 44 : 52;
    bx = px; by = PADY - BALLR - 1;
    speed = 2.6f + 0.35f * (level - 1);
    vx = 0; vy = 0;
}

void bo_start(void) {
    load_hi();
    score = 0; lives = 3; level = 1; px = 160;
    paused = over = newhi = false;
    memset(bits, 0, sizeof bits);
    lay_level();
    serve();
}

static void burst(float x, float y, u32 c) {
    for (int k = 0, n = 0; k < 64 && n < 8; k++)
        if (bits[k].life <= 0) {
            float a = (rand() % 628) / 100.0f, s = 0.6f + (rand() % 100) / 60.0f;
            bits[k] = (Bit){x, y, cosf(a) * s, sinf(a) * s - 0.6f, 22 + rand() % 12, c};
            n++;
        }
}

static void launch(void) {
    stuck = false;
    float a = -M_PI / 2 + ((rand() % 60) - 30) / 100.0f;
    vx = cosf(a) * speed; vy = sinf(a) * speed;
}

static void lose_life(void) {
    lives--;
    shake = 12; flash = 10;
    if (lives <= 0) {
        over = true;
        if (score > hiscore) { hiscore = score; newhi = true; save_hi(); }
    } else serve();
}

static void step_ball(float f) {
    bx += vx * f; by += vy * f;
    if (bx < BALLR) { bx = BALLR; vx = fabsf(vx); }
    if (bx > 320 - BALLR) { bx = 320 - BALLR; vx = -fabsf(vx); }
    if (by < 18 + BALLR) { by = 18 + BALLR; vy = fabsf(vy); }
    // paddle: where it hits decides the angle
    if (vy > 0 && by + BALLR >= PADY && by - BALLR <= PADY + 6 && bx >= px - pw / 2 - BALLR && bx <= px + pw / 2 + BALLR) {
        float off = (bx - px) / (pw / 2);
        if (off < -1) off = -1;
        if (off > 1) off = 1;
        float a = -M_PI / 2 + off * 1.05f;
        vx = cosf(a) * speed; vy = sinf(a) * speed;
        by = PADY - BALLR;
    }
    if (by > 244) { lose_life(); return; }
    // bricks
    int c = (int)((bx - BX0) / (BW + 2)), r = (int)((by - BY0) / (BH + 2));
    for (int dr = -1; dr <= 1; dr++)
        for (int dc = -1; dc <= 1; dc++) {
            int rr = r + dr, cc = c + dc;
            if (rr < 0 || rr >= ROWS || cc < 0 || cc >= COLS || !bricks[rr][cc]) continue;
            float x0 = BX0 + cc * (BW + 2), y0 = BY0 + rr * (BH + 2), x1 = x0 + BW, y1 = y0 + BH;
            float nx = bx < x0 ? x0 : bx > x1 ? x1 : bx, ny = by < y0 ? y0 : by > y1 ? y1 : by;
            float dx = bx - nx, dy = by - ny;
            if (dx * dx + dy * dy > BALLR * BALLR) continue;
            if (fabsf(dx) > fabsf(dy)) vx = dx > 0 ? fabsf(vx) : -fabsf(vx);
            else vy = dy > 0 ? fabsf(vy) : -fabsf(vy);
            bricks[rr][cc]--;
            score += 10 * level;
            if (!bricks[rr][cc]) {
                left--;
                score += 5 * (ROWS - rr);
                burst((x0 + x1) / 2, (y0 + y1) / 2, rowcol[rr]);
                speed *= 1.004f;
                float s = sqrtf(vx * vx + vy * vy);
                vx *= speed / s; vy *= speed / s;
            }
            shake = 3;
            if (!left) { level++; score += 250; lay_level(); serve(); flash = 8; }
            return;
        }
}

bool bo_update(u32 kd, u32 kh, touchPosition tp) {
    frame++;
    if (over) {
        if (kd & (KEY_A | KEY_TOUCH)) bo_start();
        if (kd & (KEY_B | KEY_START)) return false;
        return true;
    }
    if (kd & KEY_B) {
        if (score > hiscore) { hiscore = score; save_hi(); }
        return false;
    }
    if (kd & KEY_START) paused = !paused;
    if (paused) return true;
    // paddle: stylus, circle pad or d-pad
    if (kh & KEY_TOUCH) px += (tp.px - px) * 0.5f;
    circlePosition cp; hidCircleRead(&cp);
    if (abs(cp.dx) > 20) px += cp.dx / 22.0f;
    if (kh & KEY_DLEFT) px -= 5;
    if (kh & KEY_DRIGHT) px += 5;
    if (px < pw / 2) px = pw / 2;
    if (px > 320 - pw / 2) px = 320 - pw / 2;
    if (stuck) {
        bx = px; by = PADY - BALLR - 1;
        if (kd & (KEY_A | KEY_DUP)) launch();
        else if ((kd & KEY_TOUCH) && tp.py < PADY - 20) launch();
    } else {
        // two half steps so a fast ball can't jump through a brick
        step_ball(0.5f);
        if (!stuck && !over) step_ball(0.5f);
    }
    for (int k = 0; k < 64; k++)
        if (bits[k].life > 0) { bits[k].x += bits[k].vx; bits[k].y += bits[k].vy; bits[k].vy += 0.08f; bits[k].life--; }
    if (shake) shake--;
    if (flash) flash--;
    return true;
}

static void text(C2D_TextBuf tb, const char *s, float x, float y, float sc, u32 col, bool centre) {
    C2D_Text t;
    C2D_TextParse(&t, tb, s);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor | (centre ? C2D_AlignCenter : 0), x, y, 0.5f, sc, sc, col);
}

void bo_draw_top(C2D_TextBuf tb) {
    // a starry backdrop with the score board
    for (int i = 0; i < 60; i++) {
        float x = (i * 97 + frame / (1 + i % 3)) % 400, y = (i * 53) % 240;
        C2D_DrawRectSolid(x, y, 0, 1 + i % 2, 1 + i % 2, RGBA(255, 255, 255, 60 + (i * 37) % 120));
    }
    float wob = sinf(frame / 20.0f) * 3;
    text(tb, "BREAKOUT", 200, 26 + wob, 1.6f, RGB(255, 153, 0), true);
    text(tb, "you found the secret game", 200, 72, 0.5f, RGB(150, 156, 168), true);
    char b[64];
    snprintf(b, sizeof b, "Score  %d", score); text(tb, b, 200, 100, 0.85f, RGB(240, 240, 240), true);
    snprintf(b, sizeof b, "Best  %d", hiscore); text(tb, b, 200, 128, 0.6f, newhi ? RGB(90, 210, 120) : RGB(200, 200, 200), true);
    snprintf(b, sizeof b, "Level %d", level); text(tb, b, 120, 156, 0.6f, RGB(200, 200, 200), true);
    for (int i = 0; i < lives; i++) C2D_DrawCircleSolid(250 + i * 16, 166, 0, 5, RGB(255, 153, 0));
    if (over) text(tb, newhi ? "GAME OVER - new best!" : "GAME OVER", 200, 186, 0.75f, RGB(255, 90, 80), true);
    else if (paused) text(tb, "PAUSED", 200, 186, 0.75f, RGB(255, 190, 40), true);
    text(tb, over ? "A: play again    B: back to the remote" : "Stylus / Circle Pad: move   A: launch   START: pause   B: quit",
         200, 214, 0.42f, RGB(150, 156, 168), true);
}

void bo_draw_bottom(void) {
    float sx = shake ? (rand() % 5) - 2 : 0, sy = shake ? (rand() % 5) - 2 : 0;
    C2D_DrawRectSolid(0, 0, 0, 320, 240, flash ? RGB(60, 24, 20) : RGB(14, 15, 20));
    C2D_DrawRectSolid(0, 16, 0, 320, 2, RGB(255, 153, 0));
    for (int r = 0; r < ROWS; r++)
        for (int c = 0; c < COLS; c++) {
            int h = bricks[r][c];
            if (!h) continue;
            float x = BX0 + c * (BW + 2) + sx, y = BY0 + r * (BH + 2) + sy;
            u32 col = rowcol[r];
            C2D_DrawRectSolid(x, y, 0, BW, BH, col);
            C2D_DrawRectSolid(x, y, 0, BW, 2, RGBA(255, 255, 255, 90));
            if (h > 1) C2D_DrawRectSolid(x + 3, y + 3, 0, BW - 6, BH - 6, RGBA(0, 0, 0, h > 2 ? 150 : 90));
        }
    for (int k = 0; k < 64; k++)
        if (bits[k].life > 0) C2D_DrawRectSolid(bits[k].x + sx, bits[k].y + sy, 0, 2, 2, (bits[k].c & 0xFFFFFF) | ((u32)(bits[k].life * 8 > 255 ? 255 : bits[k].life * 8) << 24));
    // paddle
    C2D_DrawRectSolid(px - pw / 2 + sx, PADY + sy, 0, pw, 6, RGB(240, 240, 240));
    C2D_DrawRectSolid(px - pw / 2 + sx, PADY + sy, 0, pw, 2, RGB(255, 153, 0));
    // ball and its glow
    C2D_DrawCircleSolid(bx + sx, by + sy, 0, BALLR + 3, RGBA(255, 200, 120, 50));
    C2D_DrawCircleSolid(bx + sx, by + sy, 0, BALLR, RGB(255, 255, 255));
}
