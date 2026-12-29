// A secret: tap the little "VOL" label five times quickly.
#pragma once
#include <3ds.h>
#include <citro2d.h>
#include <stdbool.h>

void bo_start(void);
// returns false when the player quits
bool bo_update(u32 kd, u32 kh, touchPosition tp);
void bo_draw_top(C2D_TextBuf tb);
void bo_draw_bottom(void);
