#ifndef DAH2_INPUT_H
#define DAH2_INPUT_H
#include <stdint.h>

/* XINPUT_GAMEPAD.wButtons */
#define XPAD_DPAD_UP     0x0001
#define XPAD_DPAD_DOWN   0x0002
#define XPAD_DPAD_LEFT   0x0004
#define XPAD_DPAD_RIGHT  0x0008
#define XPAD_START       0x0010
#define XPAD_BACK        0x0020
#define XPAD_LEFT_THUMB  0x0040
#define XPAD_RIGHT_THUMB 0x0080

/* XINPUT_GAMEPAD.bAnalogButtons[] */
enum { XPAD_A, XPAD_B, XPAD_X, XPAD_Y, XPAD_BLACK, XPAD_WHITE, XPAD_LT, XPAD_RT };

typedef struct {
    uint16_t buttons;
    uint8_t  analog[8];
    int16_t  lx, ly, rx, ry;
    int      connected;
} dah2_pad_t;

void dah2_host_poll_pad(dah2_pad_t *p);
#endif
