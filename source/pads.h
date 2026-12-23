#pragma once
#include <windows.h>
#include <stddef.h>

#define HJ_MAX_PADS 8
#define HJ_UP 0x0001
#define HJ_DOWN 0x0002
#define HJ_LEFT 0x0004
#define HJ_RIGHT 0x0008
#define HJ_START 0x0010
#define HJ_BACK 0x0020
#define HJ_LTHUMB 0x0040
#define HJ_RTHUMB 0x0080
#define HJ_LB 0x0100
#define HJ_RB 0x0200
#define HJ_A 0x1000
#define HJ_B 0x2000
#define HJ_X 0x4000
#define HJ_Y 0x8000

// Same layout as XINPUT_GAMEPAD for the first 12 bytes.
typedef struct {
    WORD buttons;
    BYTE lt, rt;
    SHORT lx, ly, rx, ry;
    DWORD connected;
    DWORD packet;
} HJPadState;

// virtualMode: 0 auto (ignore virtual copies of real pads), 1 always use, 2 never use
void hj_pads_config(int virtualMode, int testRealPid);
void hj_pads_start(void (*logger)(const char *, ...));
int hj_pads_using_wgi(void);
int hj_pads_wait_ready(int ms);
int hj_pad_get(int index, HJPadState *out);
int hj_pad_rumble(int index, WORD left, WORD right);
