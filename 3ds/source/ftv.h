// Fire TV Remote for 3DS - talking to a Fire TV (the local service Amazon's phone app uses)
#pragma once
#include <3ds.h>
#include <stdbool.h>

typedef struct { u32 ip; char name[64], model[24], udn[80]; } FoundTv;
typedef struct { char id[96], name[64]; } TvApp;

typedef struct {
    u32 ip;
    char name[64], model[24], udn[80], token[160];
} TvConfig;

extern TvConfig g_tv;
extern char g_err[128];               // last error, for the screen

void cfg_load(void);
void cfg_save(void);

int  ftv_find(FoundTv *out, int max);         // SSDP first, then a scan of the home network
bool ftv_describe(u32 ip, const char *loc, FoundTv *tv);
bool ftv_choose(const FoundTv *tv);           // asks the TV to show a PIN
bool ftv_pin(const char *digits);             // verify PIN, store token
bool ftv_press(const char *what);             // dpad_up, select, back, home, menu, play_pause, rewind, fast_forward, volume_up, volume_down, mute, sleep
bool ftv_type(const char *text);
int  ftv_apps(TvApp *out, int max);
bool ftv_open(const char *id);
bool ftv_wake(void);
u32  pc_ask_tv(void);                         // the TV address, from Fire TV Remote on a PC (0 if none)
extern char g_pc_tvname[64];
