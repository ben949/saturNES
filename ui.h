/* ui.h - plain text screens on a 40x30 character grid */
#ifndef SATURNES_UI_H
#define SATURNES_UI_H
#include <stdint.h>

#define UI_COLS 40
#define UI_ROWS 30
#define UI_LIST_ROWS 19            /* games or saves on the screen at once */

typedef struct {
    uint8_t grid[UI_ROWS][UI_COLS];   /* characters; ' ' = empty */
} ui_target_t;

typedef struct {
    const char *(*item)(int k, int *is_folder);   /* the name of line k (valid until the next call) */
    const char *folder;            /* the folder shown, NULL: the first list */
    int count, cursor;
    int kind;                      /* of the line under the cursor: 2 is a folder */
    const char *message;           /* or NULL */
    const char *hint;              /* a line about the game under the cursor, or NULL */
} ui_menu_t;

typedef struct {
    const char *const *names;
    const uint16_t *blocks;
    int count, cursor;
    int confirm;
    uint32_t free_blocks;
    const char *device;            /* "internal" / "cartridge" */
    const char *message;
} ui_saves_t;

void ui_text(ui_target_t *t, int col, int row, const char *s);
void ui_draw_menu(ui_target_t *t, const ui_menu_t *m);
void ui_draw_saves(ui_target_t *t, const ui_saves_t *s);
void ui_draw_status(ui_target_t *t, const char *title, const char *line);
void ui_format_uint(char *out, uint32_t v);

#endif
