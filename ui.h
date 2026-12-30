/* ui.h - what the menus look like: 320 x 240 dots of 256 colours, made in a picture in low work RAM (UI_PICTURE bytes).
 * What was changed is noted: main.c takes it with ui_changed and copies it to the screen. */
#ifndef SATURNES_UI_H
#define SATURNES_UI_H
#include <stdint.h>

#define UI_W 320
#define UI_H 240
#define UI_PICTURE (UI_W * UI_H)
#define UI_LIST_ROWS 15            /* games or saves on the screen at once */

/* the pad's buttons, for ui_press */
enum { UI_A = 1, UI_B = 2, UI_C = 4, UI_X = 8, UI_Y = 16, UI_Z = 32, UI_L = 64, UI_R = 128 };

typedef enum { UI_GAMES, UI_SETTINGS, UI_SAVES, UI_WAIT } ui_kind_t;

extern const uint16_t *const ui_colours;      /* 256 */
extern const int8_t *const ui_click;          /* a sound: 8 bits, 22 kHz */
#define UI_CLICK_N 600

/* A whole screen: UI_GAMES a list over all of it, UI_SETTINGS and UI_SAVES a list and a box of text at its right,
 * UI_WAIT one box in the middle. `picture`: where it is made */
void ui_screen(uint8_t *picture, ui_kind_t kind);
void ui_wait(uint8_t *picture, const char *title, const char *line);

/* The row of buttons: "APlay|CSaves": a button's letter, then what it does */
void ui_buttons(const char *row);
/* These go down (those of them that are on the screen: comes back with them), or up again (down = 0) */
int ui_press(int which, int down);

/* The list: line k's name, *right = what stands at its right end (NULL: nothing) */
typedef const char *(*ui_name_t)(int k, const char **right);
void ui_list(ui_name_t name, int count, int cursor);
int ui_list_to(int cursor);        /* the cursor there; 1: that was another page */
void ui_foot(const char *note);    /* under it: the page, and a note at the right (or NULL) */
void ui_tick(void);                /* each field: a name that is too long goes round */

/* The box at the right: the text over it, and what is in it */
void ui_info(const char *head, const char *text);

/* The places that have changed, one after the other, in the order they were drawn; 0: that was all. Ask until then */
int ui_changed(int *x, int *y, int *w, int *h);

/* Over a game: a small dark box, up to UI_PANEL_W x UI_PANEL_H cells of 16 colours (video_panel shows them): the statistics
 * (fit 0: all of the width), or a message (fit 1: as wide as its text). Returns how many cells wide it is. In the text
 * \1 is the colour of words, \2 of numbers, \3 of what is wrong, \t the next column */
#define UI_PANEL_W 22
#define UI_PANEL_H 2
extern const uint16_t ui_panel_colours[16];
int ui_panel(uint32_t *cells, const char *text, int fit);

char *ui_add(char *to, const char *s);        /* s behind `to` -> its new end */
char *ui_add_uint(char *to, uint32_t v);

#endif
