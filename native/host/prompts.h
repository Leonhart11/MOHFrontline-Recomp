/* PC button prompts in the game's menus (prompts.c): the game's GameCube button pictures, drawn for the device in use. */
#ifndef MOHF_PROMPTS_H
#define MOHF_PROMPTS_H
#include <stdint.h>
enum { PK_NONE, PK_A, PK_B, PK_X, PK_Y, PK_DPAD, PK_DUP, PK_DDOWN, PK_DLEFT, PK_DRIGHT,      /* the pictures replaced */
       PK_HUP, PK_HDOWN, PK_HLEFT, PK_HRIGHT, PK_N };                                       /* (the D-pad's lit arrows, drawn over it) */
enum { PS_KEYS, PS_XBOX, PS_SONY, PS_NINTENDO, PS_GENERIC };                                        /* styles */
typedef struct {
    int style;
    int ph[4];               /* controller: the physical button (input_win32.c PH_*) bound to A, B, X, Y */
    char pad[4][12];         /* ... and its short name, for buttons that aren't face buttons ("LB", "R2") */
    char key[4][16];         /* keyboard: the key shown for A, B, X, Y */
} PromptInfo;
int prompts_match(const uint8_t *src, int n, int fmt, int w, int h);   /* renderer: is this texture a button picture? (PK_*) */
int prompts_version(void);                                             /* changes when the pictures change; 0: off */
const uint8_t *prompts_rgba(int kind, int *w, int *h);                 /* renderer thread: the picture now */
void prompts_set(const PromptInfo *pi);                                /* input: the style in use */
void prompts_get(PromptInfo *pi);
#endif
