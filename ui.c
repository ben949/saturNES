/*
 * ui.c - what the menus look like. The frame is an NES's light grey, darker towards its edges, with black boxes in it, and the
 * chosen line is red. The buttons and titles are pictures (menuart.h, made by tools/mkmenu.py), all else is drawn here.
 * The colours have 15 bits, eight levels too few for smooth shades: two neighbours are mixed dot by dot (_mix).
 */
#include <string.h>
#include "ui.h"
#include "menuart.h"

/* Runs in menus, at load and in save jobs only: compiled for size */
#pragma GCC optimize ("Os")

const uint16_t *const ui_colours = art_colour;
const int8_t *const ui_click = art_click;
typedef char click_size[sizeof art_click == UI_CLICK_N ? 1 : -1];

#define TOP      8                 /* rows above and below that a TV may not show: black, as around a game */
#define BOX_X    12                /* the list */
#define BOX_Y    36
#define BOX_H    167
#define ROW_X    15                /* its lines: the red bar's left end, */
#define ROW_Y    39
#define MARK_X   18                /* the ">", the name */
#define NAME_X   27
#define FOOT_Y   189
#define FOOT_H   14
#define INFO_X   180               /* the box at the right */
#define INFO_Y   55
#define INFO_W   128
#define INFO_H   (BOX_Y + BOX_H - INFO_Y)
#define HEAD_Y   34                /* the dark bar over it, */
#define HEAD_H   17                /* from HEAD_X to the frame's right edge */
#define HEAD_X   166
#define WAIT_X   40
#define WAIT_Y   84
#define WAIT_W   240
#define WAIT_H   64
#define KEYS_Y   207
#define GAP      28                /* a long name comes again so far behind its end */

static uint8_t *_to;               /* the picture */
static int _clip0, _clip1 = UI_W;  /* text is only drawn between these */
static struct { int16_t x, y, w, h; } _new[16];
static int _new_n, _new_out;       /* how many, and how many of them were asked for */

static struct {
    ui_name_t name;
    int count, cursor, first;
    int right;                     /* where its lines end */
    int games;                     /* the list of games: over the whole screen, with its own letters */
    int gone, round;               /* the chosen name goes round: dots gone by, after how many it begins anew (0: it fits) */
    int paged;                     /* L and R are on the screen */
} _list;

static struct { uint8_t key, art, x; } _keys[4];
static int _keys_n;

/* ---- places ---- */

static void _changed(int x, int y, int w, int h)
{
    int i;
    for (i = 0; i < _new_n; i++)
        if (x >= _new[i].x && y >= _new[i].y && x + w <= _new[i].x + _new[i].w && y + h <= _new[i].y + _new[i].h)
            return;
    if (_new_n == 16) {            /* (never that many: then all of it) */
        x = y = _new_n = 0;
        w = UI_W;
        h = UI_H;
    }
    _new[_new_n].x = (int16_t)x;
    _new[_new_n].y = (int16_t)y;
    _new[_new_n].w = (int16_t)w;
    _new[_new_n].h = (int16_t)h;
    _new_n++;
}

int ui_changed(int *x, int *y, int *w, int *h)
{
    if (_new_out >= _new_n) {
        _new_n = _new_out = 0;
        return 0;
    }
    *x = _new[_new_out].x;
    *y = _new[_new_out].y;
    *w = _new[_new_out].w;
    *h = _new[_new_out].h;
    _new_out++;
    return 1;
}

static void _fill(int x, int y, int w, int h, int c)
{
    for (; h > 0; h--, y++)
        memset(_to + y * UI_W + x, c, (size_t)w);
}

/* ---- shades ---- */

/* Shade v / 16 of the colours from `base` on, for one dot: some dots the darker neighbour, some the lighter one */
static int _mix(int base, int v, int x, int y)
{
    static const uint8_t order[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
    return base + ((v + order[y & 3][x & 3]) >> 4);
}

static int _root(int v)
{
    int r = 0, b;
    for (b = 256; b; b >>= 1)
        if ((r + b) * (r + b) <= v)
            r += b;
    return r;
}

/* The frame, or a dark part of it. Its shade is a matter of the distance to the edge, up to 22 dots; its corners are round */
static void _body(int x0, int y0, int w, int h, int dark)
{
    int x, y;

    _changed(x0, y0, w, h);
    for (y = y0; y < y0 + h; y++) {
        uint8_t *const row = _to + y * UI_W;
        const int up = y - TOP, down = UI_H - TOP - 1 - y, dy = up < down ? up : down;
        for (x = x0; x < x0 + w; x++) {
            const int dx = x < UI_W / 2 ? x : UI_W - 1 - x;
            int d = dx < dy ? dx : dy, v;          /* in 1/16 of a dot, below */
            if (x > 28 && x >= x0 + 4 && x < UI_W - 32) {     /* (in the middle a row is the same four dots) */
                for (; x < UI_W - 32 && x < x0 + w; x++)
                    row[x] = row[x - 4];
                if (x == x0 + w)
                    break;
                x--;
                continue;
            }
            if (dy < 0) {
                row[x] = C_BLACK;
                continue;
            }
            d *= 16;
            if (dx < 26 && dy < 26)
                d = 26 * 16 - _root(((26 - dx) * (26 - dx) + (26 - dy) * (26 - dy)) * 256);
            v = d < 0 ? -1 : d < 22 * 16 ? (22 * 16 - d) * (22 * 16 - d) / 596 : 0;
            if (v < 0)
                row[x] = C_BLACK;
            else if (dark)
                row[x] = (uint8_t)_mix(C_DARK, v > 128 ? 16 : 48 - v / 4, x, y);
            else
                row[x] = (uint8_t)_mix(C_BODY, (C_BODYN - 1) * 16 - v, x, y);
        }
    }
}

/* A box's inside: nearly black, a little lighter towards its foot. y, h: this part of it, by0, bh: all of it */
static void _grade(int x, int y, int w, int h, int by0, int bh)
{
    for (; h > 0; h--, y++) {
        const int v = (y - by0) * (C_PANN - 1) * 16 / bh;
        uint8_t *const row = _to + y * UI_W;
        int i;
        for (i = x; i < x + w; i++)
            row[i] = (uint8_t)_mix(C_PAN, v, i, y);
    }
}

static void _inside(int x, int y, int w, int h, int by0, int bh)
{
    _changed(x, y, w, h);
    _grade(x, y, w, h, by0, bh);
}

static void _round(int x, int y, int w, int h, int c)
{
    static const uint8_t in[4] = { 4, 2, 1, 1 };
    int j;
    for (j = 0; j < h; j++) {
        const int k = j < h - 1 - j ? j : h - 1 - j, i = k < 4 ? in[k] : 0;
        if (c >= 0)
            _fill(x + i, y + j, w - 2 * i, 1, c);
        else
            _grade(x + i, y + j, w - 2 * i, 1, y, h);
    }
}

static void _box(int x, int y, int w, int h)
{
    _changed(x - 2, y - 2, w + 4, h + 4);
    _round(x - 1, y - 1, w + 3, h + 3, C_HI);
    _round(x - 2, y - 2, w + 3, h + 3, C_LO);
    _round(x - 1, y - 1, w + 2, h + 2, C_BLACK);
    _round(x, y, w, h, -1);
}

/* ---- pictures and text ---- */

static void _art(int n, int x, int y)
{
    const art_t *const a = &art[n];
    const uint8_t *d = art_dots + a->at;
    int i, j;

    _changed(x, y, a->w, a->h);
    for (j = 0; j < a->h; j++) {
        uint8_t *const row = _to + (y + j) * UI_W + x;
        for (i = 0; i < a->w; i++) {
            const int c = (i & 1) ? *d++ & 15 : *d >> 4;
            if (c)
                row[i] = (uint8_t)(a->colours + c);
        }
        if (a->w & 1)
            d++;
    }
}

static int _glyph(char ch)
{
    const int c = (uint8_t)ch;
    return (c < 32 || c > 126 ? '?' : c) - 32;
}

static int _width(const char *s, int games)
{
    int w = 0;
    for (; *s; s++)
        w += (games ? font_list[_glyph(*s)][0] : font_text[_glyph(*s)][0]) + 1;
    return w ? w - 1 : 0;
}

static void _dot(int x, int y, int c)
{
    if (x >= _clip0 && x < _clip1)
        _to[y * UI_W + x] = (uint8_t)c;
}

/* In colour c (C_WHITE, C_TXT, C_DIM: with a shadow; C_INK: none). games: the list's letters, not smooth. -> x behind it */
static int _text(int x, int y, const char *s, int c, int games)
{
    for (; *s; s++) {
        const int g = _glyph(*s), w = games ? font_list[g][0] : font_text[g][0];
        int shadow, i, j;
        if (x >= _clip1)
            break;
        if (x + w >= _clip0) {
            for (shadow = c != C_INK; shadow >= 0; shadow--) {
                for (j = 0; j < 9; j++) {
                    unsigned bits = games ? (j < 8 ? font_list[g][j + 1] : 0u) : font_text[g][j + 1];
                    for (i = x + shadow; bits; i++, bits >>= games ? 1 : 2) {
                        const unsigned part = games ? (bits & 1u) * 3u : bits & 3u;    /* thirds */
                        if (part == 0)
                            continue;
                        if (!shadow)
                            _dot(i, y + j, part == 3u ? c : C_TONE + (c - C_WHITE) * 2 + (int)part - 1);
                        else if (part > 1u)
                            _dot(i, y + j + 1, C_BLACK);
                    }
                }
            }
        }
        x += w + 1;
    }
    return x;
}

char *ui_add(char *to, const char *s)
{
    while ((*to = *s++) != 0)
        to++;
    return to;
}

char *ui_add_uint(char *to, uint32_t v)
{
    char d[12];
    int n = 11;
    d[n] = 0;
    do {
        d[--n] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    return ui_add(to, d + n);
}

/* ---- screens ---- */

#define EXIT_Y   13
#define EXIT_YX  210
#define EXIT_ZX  239

void ui_screen(uint8_t *picture, ui_kind_t kind)
{
    static const uint8_t title[4] = { ART_NAME, ART_SETTINGS, ART_SAVES, ART_NAME };

    _to = picture;
    _clip0 = 0;
    _clip1 = UI_W;
    _new_n = _new_out = 0;
    _keys_n = 0;
    _list.count = _list.round = _list.paged = 0;
    _list.games = kind == UI_GAMES;
    _list.right = _list.games ? 303 : 161;
    _changed(0, 0, UI_W, UI_H);
    _body(0, 0, UI_W, UI_H, 0);
    _art(title[kind], art[title[kind]].x, art[title[kind]].y);
    if (kind == UI_WAIT) {
        _box(WAIT_X, WAIT_Y, WAIT_W, WAIT_H);
        return;
    }
    _art(ART_Y, EXIT_YX, EXIT_Y);
    _text(229, 17, "+", C_INK, 0);
    _art(ART_Z, EXIT_ZX, EXIT_Y);
    _text(259, 17, "Exit", C_INK, 0);
    _box(BOX_X, BOX_Y, _list.games ? UI_W - 2 * BOX_X : 152, BOX_H);
    if (!_list.games) {
        _body(HEAD_X, HEAD_Y, UI_W - HEAD_X, HEAD_H, 1);
        _box(INFO_X, INFO_Y, INFO_W, INFO_H);
    }
}

void ui_wait(uint8_t *picture, const char *title, const char *line)
{
    ui_screen(picture, UI_WAIT);
    _clip1 = WAIT_X + WAIT_W - 10;
    _text(54, 98, title, C_DIM, 0);
    if (line)
        _text(54, 116, line, C_TXT, 1);
    _clip1 = UI_W;
}

void ui_buttons(const char *row)
{
    static const char letters[] = "ABCX";
    char word[16];
    const char *s;
    int x, w = -14, n = 0;

    for (s = row; *s; n++) {       /* how wide is it? */
        const int big = *s++ != 'X';
        int i = 0;
        while (*s && *s != '|')
            word[i++] = *s++;
        word[i] = 0;
        if (*s)
            s++;
        w += (big ? 17 : 15) + 4 + _width(word, 0) + 14;
    }
    _body(0, KEYS_Y, UI_W, UI_H - TOP - KEYS_Y, 0);
    x = (UI_W - w) / 2;
    _keys_n = 0;
    for (s = row; *s; ) {
        const int k = (int)(strchr(letters, *s) - letters);    /* (ART_A ... ART_X, UI_A ... UI_X) */
        int i = 0;
        s++;
        while (*s && *s != '|')
            word[i++] = *s++;
        word[i] = 0;
        if (*s)
            s++;
        _keys[_keys_n].key = (uint8_t)(1 << k);
        _keys[_keys_n].art = (uint8_t)(ART_A + k);
        _keys[_keys_n].x = (uint8_t)x;
        _keys_n++;
        _art(ART_A + k, x, art[ART_A + k].y);
        x = _text(x + (k == 3 ? 15 : 17) + 4, 215, word, C_INK, 0) + 13;
    }
}

int ui_press(int which, int down)
{
    const int more = down ? UI_DOWN : 0;
    int i, got = 0;

    for (i = 0; i < _keys_n; i++) {
        if (which & _keys[i].key) {
            _art(_keys[i].art + more, _keys[i].x, art[_keys[i].art].y);
            got |= _keys[i].key;
        }
    }
    if ((which & (UI_Y | UI_Z)) == (UI_Y | UI_Z)) {        /* (they only do something together) */
        _art(ART_Y + more, EXIT_YX, EXIT_Y);
        _art(ART_Z + more, EXIT_ZX, EXIT_Y);
        got |= UI_Y | UI_Z;
    }
    if (_list.paged) {
        if (which & UI_L)
            _art(ART_L + more, MARK_X, FOOT_Y + 1);
        if (which & UI_R)
            _art(ART_R + more, MARK_X + 23, FOOT_Y + 1);
        got |= which & (UI_L | UI_R);
    }
    return got;
}

/* ---- the list ---- */

/* line k (nothing if the list ends before it) */
static void _line(int k)
{
    const int y = ROW_Y + (k - _list.first) * 10, chosen = k == _list.cursor, games = _list.games;
    const char *right = NULL, *name;
    int end = _list.right, x = NAME_X, i;

    _inside(ROW_X, y, _list.right + 3 - ROW_X, 11, BOX_Y, BOX_H);
    if (k >= _list.count)
        return;
    name = _list.name(k, &right);
    if (chosen) {
        for (i = 0; i < 10; i++)
            _fill(ROW_X, y + i, _list.right + 3 - ROW_X, 1, C_SEL + i);
        _text(MARK_X, y + 1, ">", C_WHITE, games);
    }
    if (right) {
        end -= _width(right, 0);
        _text(end, y + 1, right, chosen ? C_WHITE : C_DIM, 0);
        end -= 5;
    }
    _clip0 = NAME_X - 1;
    _clip1 = end;
    if (chosen) {
        i = _width(name, games);
        _list.round = NAME_X - 1 + i > end ? i + GAP : 0;
        if (_list.round) {
            x -= _list.gone;
            _text(x + _list.round, y + 1, name, C_WHITE, games);
        }
    }
    _text(x, y + 1, name, chosen ? C_WHITE : C_TXT, games);
    _clip0 = 0;
    _clip1 = UI_W;
}

void ui_list(ui_name_t name, int count, int cursor)
{
    int i;

    _list.name = name;
    _list.count = count;
    _list.cursor = cursor;
    _list.first = cursor / UI_LIST_ROWS * UI_LIST_ROWS;    /* whole pages: nothing scrolls */
    _list.gone = _list.round = 0;
    _changed(ROW_X, ROW_Y, _list.right + 3 - ROW_X, UI_LIST_ROWS * 10 + 1);
    for (i = 0; i < UI_LIST_ROWS; i++)
        _line(_list.first + i);
}

int ui_list_to(int cursor)
{
    const int was = _list.cursor;

    if (cursor / UI_LIST_ROWS * UI_LIST_ROWS != _list.first) {
        ui_list(_list.name, _list.count, cursor);
        return 1;
    }
    _list.cursor = cursor;
    _list.gone = _list.round = 0;
    _line(was);
    _line(cursor);
    return 0;
}

void ui_tick(void)
{
    if (_list.round == 0)
        return;
    if (++_list.gone >= _list.round)
        _list.gone = 0;
    _line(_list.cursor);
}

void ui_foot(const char *note)
{
    char page[24] = "";
    int x, i;

    _inside(ROW_X, FOOT_Y, _list.right + 3 - ROW_X, FOOT_H, BOX_Y, BOX_H);
    _list.paged = _list.count > UI_LIST_ROWS;
    if (_list.paged) {
        _art(ART_L, MARK_X, FOOT_Y + 1);
        _art(ART_R, MARK_X + 23, FOOT_Y + 1);
        (void)ui_add_uint(ui_add(ui_add_uint(page, (uint32_t)(_list.first / UI_LIST_ROWS + 1)), "/"),
                          (uint32_t)((_list.count + UI_LIST_ROWS - 1) / UI_LIST_ROWS));
        _text(70, FOOT_Y + 4, page, C_DIM, 0);
    }
    if (note) {
        x = _list.right - _width(note, 0);
        i = _list.paged ? 104 : MARK_X;
        if (x < i)
            x = i;
        _clip1 = _list.right + 1;
        _text(x, FOOT_Y + 4, note, C_TXT, 0);
        _clip1 = UI_W;
    }
}

/* ---- the box at the right ---- */

void ui_info(const char *head, const char *text)
{
    char line[48];
    int y = INFO_Y + 6;

    _body(HEAD_X, HEAD_Y, UI_W - HEAD_X, HEAD_H, 1);
    _text(INFO_X + (INFO_W - _width(head, 1)) / 2, HEAD_Y + 5, head, C_TXT, 1);
    _inside(INFO_X + 4, INFO_Y + 4, INFO_W - 8, INFO_H - 8, INFO_Y, INFO_H);
    while (*text && y < INFO_Y + INFO_H - 12) {            /* cut into lines, at spaces if there are any */
        int n = 0, cut = 0;
        while (text[n] && n < 46) {
            line[n] = text[n];
            line[n + 1] = 0;
            if (_width(line, 0) > INFO_W - 14)
                break;
            n++;
            if (text[n] == ' ' || text[n] == 0)
                cut = n;
        }
        if (cut == 0)
            cut = n ? n : 1;
        line[cut] = 0;
        _text(INFO_X + 7, y, line, C_TXT, 0);
        text += cut;
        while (*text == ' ')
            text++;
        y += 10;
    }
}

/* ---- the statistics and messages over a game ---- */

/* 0 nothing, 1-3 words, numbers, what is wrong, 4 their shadow, 5 the box, 6 its edge */
#define RGB15(r, g, b) (uint16_t)((b) << 10 | (g) << 5 | (r))
const uint16_t ui_panel_colours[16] = {
    0, RGB15(21, 21, 21), RGB15(30, 30, 30), RGB15(31, 7, 5), RGB15(0, 0, 0), RGB15(1, 1, 1), RGB15(13, 13, 13)
};

static void _panel_dot(uint32_t *cells, int x, int y, uint32_t c)
{
    uint32_t *const row = &cells[((y >> 3) * UI_PANEL_W + (x >> 3)) * 8 + (y & 7)];
    const int s = (7 - (x & 7)) * 4;
    *row = (*row & ~(15u << s)) | c << s;
}

int ui_panel(uint32_t *cells, const char *text, int fit)
{
    static const uint8_t column[4] = { 6, 45, 102, 136 };
    const int h = 14;
    int w = UI_PANEL_W * 8, x, y, i, j, n = 0;
    uint32_t c = fit ? 2 : 1;

    if (fit) {
        const char *p;
        for (x = column[0] + 5, p = text; *p; p++)
            if (*p >= 4)
                x += font_list[_glyph(*p)][0] + 1;
        if (x < w)
            w = (x + 7) & ~7;
    }

    memset(cells, 0, UI_PANEL_W * UI_PANEL_H * 32);
    for (y = 0; y < h; y++) {
        const int k = y < h - 1 - y ? y : h - 1 - y, in = k == 0 ? 2 : k == 1 ? 1 : 0;      /* round corners */
        for (x = in; x < w - in; x++)
            _panel_dot(cells, x, y, k == 0 || x == in || x == w - 1 - in ? 6 : 5);
    }
    for (x = column[0]; *text; text++) {
        const uint8_t *g;
        if (*text < 4) {
            c = (uint32_t)*text;
            continue;
        }
        if (*text == '\t') {
            if (n < 3)
                x = column[++n];
            continue;
        }
        g = font_list[_glyph(*text)];
        if (x + g[0] >= w - 3)
            break;
        for (j = 0; j < 8; j++)
            for (i = 0; i < g[0]; i++)
                if (g[j + 1] >> i & 1) {
                    _panel_dot(cells, x + i, 3 + j, c);
                    if (j < 7 && !(g[j + 2] >> i & 1))
                        _panel_dot(cells, x + i, 4 + j, 4);
                }
        x += g[0] + 1;
    }
    return w >> 3;
}
