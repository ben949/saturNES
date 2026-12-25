/*
 * ui.c - the game list and saves screens: white lowercase text on black,
 * libyaul's default 8x8 font, 40 x 30 characters (a character grid shown
 * on the text layer).
 */
#include "ui.h"

/* Runs in menus, at load and in save jobs only: compiled for size */
#pragma GCC optimize ("Os")

#define COLS     40
#define LEFT     2
#define TOP      2
#define LIST     4
#define ROWS     UI_LIST_ROWS
#define HINT_ROW 24
#define MSG_ROW  25
#define PAGE_ROW 26
#define KEY_ROW  27

void ui_text(ui_target_t *t, int col, int row, const char *s)
{
    if (row < 0 || row >= UI_ROWS)
        return;
    for (; *s && col < COLS; s++, col++) {
        int c = (uint8_t)*s;
        t->grid[row][col] = (uint8_t)c;
    }
}

void ui_format_uint(char *out, uint32_t v)
{
    char tmp[12];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        *out++ = tmp[--n];
    *out = 0;
}

static int len(const char *s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

/* "> name" or "  name", cut to fit; a folder has a / behind its name */
static void item(ui_target_t *t, int row, const char *name, int sel, int folder, int max)
{
    char line[COLS + 1];
    int n = 0, i;
    line[n++] = sel ? '>' : ' ';
    line[n++] = ' ';
    for (i = 0; name[i] && i < max; i++)
        line[n++] = name[i];
    if (folder) {
        if (i == max)
            n--;
        line[n++] = '/';
    }
    line[n] = 0;
    ui_text(t, LEFT, row, line);
}

static int first_row(int cursor, int count)
{
    int top = cursor - ROWS / 2;
    if (top > count - ROWS)
        top = count - ROWS;
    return top < 0 ? 0 : top;
}

void ui_draw_menu(ui_target_t *t, const ui_menu_t *m)
{
    int top = m->cursor / ROWS * ROWS, i;    /* whole pages: nothing scrolls */

    if (m->folder)
        ui_text(t, LEFT, TOP, m->folder);
    if (m->count == 0)
        ui_text(t, LEFT, LIST, "no games on this disc");
    for (i = 0; i < ROWS && top + i < m->count; i++) {
        const int k = top + i;
        int folder;
        const char *const name = m->item(k, &folder);
        item(t, LIST + i, name, k == m->cursor,
             folder, COLS - LEFT - 2);      /* names may run to the edge */
    }
    if (m->hint)
        ui_text(t, LEFT, HINT_ROW, m->hint);
    if (m->message)
        ui_text(t, LEFT, MSG_ROW, m->message);
    if (m->count > ROWS) {
        char num[12];
        int col = LEFT + 9;
        ui_text(t, LEFT, PAGE_ROW, "l/r page");
        ui_format_uint(num, (uint32_t)(top / ROWS + 1));
        ui_text(t, col, PAGE_ROW, num);
        col += len(num);
        ui_text(t, col, PAGE_ROW, "/");
        ui_format_uint(num, (uint32_t)((m->count + ROWS - 1) / ROWS));
        ui_text(t, col + 1, PAGE_ROW, num);
    }
    if (m->count) {
        ui_text(t, LEFT, KEY_ROW, m->kind == 2 ? "a open" : "a play");
        if (m->folder)
            ui_text(t, LEFT + 8, KEY_ROW, "b back");
        ui_text(t, LEFT + (m->folder ? 16 : 9), KEY_ROW, m->folder ? "c saves  x settings" : "c saves   x settings");
    } else {
        ui_text(t, LEFT, KEY_ROW, "c saves   x settings");
    }
}

void ui_draw_saves(ui_target_t *t, const ui_saves_t *s)
{
    char head[40], num[12];
    int top = first_row(s->cursor, s->count), i, n;

    n = 0;
    for (i = 0; "saves ("[i]; i++)
        head[n++] = "saves ("[i];
    if (s->device) {
        for (i = 0; s->device[i]; i++)
            head[n++] = s->device[i];
        head[n++] = ',';
        head[n++] = ' ';
    }
    ui_format_uint(num, s->free_blocks);
    for (i = 0; num[i]; i++)
        head[n++] = num[i];
    for (i = 0; " free)"[i]; i++)
        head[n++] = " free)"[i];
    head[n] = 0;
    ui_text(t, LEFT, TOP, head);

    if (s->count == 0)
        ui_text(t, LEFT, LIST, "no saves");
    for (i = 0; i < ROWS && top + i < s->count; i++) {
        const int k = top + i;
        item(t, LIST + i, s->names[k], k == s->cursor, 0, COLS - LEFT * 2 - 7);
        ui_format_uint(num, s->blocks[k]);
        ui_text(t, COLS - LEFT - len(num), LIST + i, num);
    }
    if (s->message)
        ui_text(t, LEFT, MSG_ROW, s->message);
    if (s->confirm && s->count > 0) {
        char q[COLS + 1];
        const char *nm = s->names[s->cursor];
        n = 0;
        for (i = 0; "delete "[i]; i++)
            q[n++] = "delete "[i];
        for (i = 0; nm[i] && n < COLS - LEFT * 2 - 1; i++)
            q[n++] = nm[i];
        q[n++] = '?';
        q[n] = 0;
        ui_text(t, LEFT, MSG_ROW, q);
        ui_text(t, LEFT, KEY_ROW, "a yes   b no");
    } else {
        if (s->count > ROWS)
            ui_text(t, LEFT, PAGE_ROW, "l/r page");
        ui_text(t, LEFT, KEY_ROW, s->count ? "a delete   b back" : "b back");
    }
}

void ui_draw_status(ui_target_t *t, const char *title, const char *line)
{
    ui_text(t, LEFT, TOP, title);
    if (line)
        ui_text(t, LEFT, LIST, line);
}
