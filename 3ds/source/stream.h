// The TV's screen on the 3DS's top screen, sent by "Fire TV Remote" running on your PC.
#pragma once
#include <3ds.h>
#include <citro2d.h>
#include <stdbool.h>

enum { ST_OFF, ST_FINDING, ST_CONNECTING, ST_WAITING, ST_LIVE, ST_NOPC, ST_REFUSED, ST_LOST };

extern volatile int g_st_state;
extern volatile float g_st_fps;
extern u32 g_st_pc;            // the PC's address (network order), 0 if unknown
extern char g_st_tvname[64];

void stream_init(void);
void stream_start(void);       // find the PC (if needed) and start receiving
void stream_stop(void);
void stream_set_pc(const char *dotted);
bool stream_upload(void);      // main thread: put the newest picture in the texture; true if there is one
void stream_draw(float x, float y);   // 400x225 picture
void stream_exit(void);
