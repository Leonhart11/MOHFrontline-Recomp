/* Input: keyboard and mouse, and game controllers (Xbox through XInput; PlayStation, Nintendo and other pads
 * through DirectInput), all mapped onto the GameCube pad the game reads, with bindings the player can change.
 * The device used last is the "active" one: it decides whether the mouse cursor shows in menus. */
#ifndef MOHF_INPUT_H
#define MOHF_INPUT_H
#include <stdint.h>

/* what can be bound: the GameCube pad's buttons, then (keyboard only) movement */
enum { ACT_A, ACT_B, ACT_X, ACT_Y, ACT_Z, ACT_L, ACT_R, ACT_START, ACT_DUP, ACT_DDOWN, ACT_DLEFT, ACT_DRIGHT,
       ACT_PAD_N, ACT_FWD = ACT_PAD_N, ACT_BACK, ACT_LEFT, ACT_RIGHT, ACT_WALK, ACT_N };
enum { PAD_NONE = -1, PAD_XBOX, PAD_SONY, PAD_NINTENDO, PAD_GENERIC };

void input_pad(uint32_t *hi, uint32_t *lo, int gameplay);   /* the GameCube pad words for this poll */
const char *input_act_name(int act);                        /* "Fire (R)" ... */
int input_pad_family(void);                                 /* the connected controller's kind, or PAD_NONE */
const char *input_pad_family_name(void);
int input_active_kbm(void);                                 /* 1: keyboard/mouse used last, 0: a controller */
const char *input_key_name(int act);                        /* the key bound to an action */
const char *input_pad_name(int act);                        /* the controller button bound to an action */
void input_capture_begin(int pad);                          /* wait for the next key (0) or controller button (1) */
int input_capture_poll(int act);                            /* 1 bound, -1 cancelled (Esc / Start+Back), 0 still waiting */
void input_reset(int pad);                                  /* default bindings */
void input_save(void);                                      /* into launcher.ini [Controls] */
/* the mouse for the PC settings screen: position in the window, new clicks (1 left, 2 right) and wheel steps */
int input_mouse(int *x, int *y, int *clicks, int *wheel);
void input_devices_changed(void);                           /* a controller was plugged in or out */
void input_window_msg(unsigned msg, uintptr_t wp, intptr_t lp);   /* from the window procedure */
#endif
