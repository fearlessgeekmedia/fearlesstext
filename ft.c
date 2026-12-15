/* FearlessText - a tiny modal graphical text editor with Helix-style keys.
 *
 * Build (FreeBSD/GhostBSD):
 *   cc -O2 -Wall -Wextra -I/usr/local/include ft.c -o ft \
 *      -L/usr/local/lib -lX11 -lXft
 *   or: make
 *
 * Needs only X11 and Xft. No toolkit, no Electron, no Rust.
 * Usage: ft [file...]
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/Xrender.h>
#include <X11/Xft/Xft.h>

#include <ctype.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VERSION "0.1.0"
#define TABSTOP 4
#define UNDO_MAX 100

/* ---------------- buffer ---------------- */
typedef struct { char *s; int len, cap; } Line;
static Line *lines;
static int nlines, aline;
static int row, col;          /* cursor, col in bytes, 0..len */
static int top;               /* first visible row */
static int xoff;              /* horizontal scroll, pixels */
static int modified;
static char filename[1024];

/* selection: anchor is the fixed end, cursor (row,col) the live end */
static int sel;               /* 0 = point, 1 = selecting */
static int arow, acol;
static int linewise;          /* selection covers whole lines (from x) */

/* yank buffer */
static char *ytext;
static int ylen, ylinewise;

/* find (f/F/t/T) state */
static char fch[8];
static int flen, fdir, ftill, fvalid;

/* search state */
static char query[256];

/* count prefix, g prefix, await states */
static int cnt, pend_g, pend_m;
static int awaiting;          /* 0 none, 1 find-char, 2 replace-char */
static int await_find_dir, await_find_till;

/* modes */
enum { M_NORMAL, M_INSERT, M_SELECT };
static int mode = M_NORMAL;

/* prompt (: or /) */
static int prompt;            /* 0 none, ':' or '/' */
static char pbuf[512];
static int plen;

static char msg[256];

/* view options: line numbers show by default */
static int show_numbers = 1;

/* ---------------- undo ---------------- */
typedef struct { Line *ls; int n, row, col, top; } Snap;
static Snap *ust, *rst;
static int un, ucap, rn, rcap;

static void snap_free(Snap *s)
{
    for (int i = 0; i < s->n; i++)
        free(s->ls[i].s);
    free(s->ls);
}

static void snap_take(Snap *s)
{
    s->n = nlines;
    s->row = row;
    s->col = col;
    s->top = top;
    s->ls = malloc(sizeof(Line) * (size_t)nlines);
    for (int i = 0; i < nlines; i++) {
        s->ls[i].len = lines[i].len;
        s->ls[i].cap = lines[i].len + 1;
        s->ls[i].s = malloc((size_t)lines[i].len + 1);
        memcpy(s->ls[i].s, lines[i].s, (size_t)lines[i].len + 1);
    }
}

static void snap_restore(Snap *s)
{
    for (int i = 0; i < nlines; i++)
        free(lines[i].s);
    free(lines);
    lines = s->ls;
    nlines = s->n;
    aline = s->n;
    row = s->row;
    col = s->col;
    top = s->top;
    sel = 0;
    linewise = 0;
    if (row >= nlines) row = nlines - 1;
    if (row < 0) row = 0;
    if (col > lines[row].len) col = lines[row].len;
    modified = 1;
}

static void push_undo(void)
{
    Snap s;
    snap_take(&s);
    if (un == ucap) {
        ucap = ucap ? ucap * 2 : 16;
        ust = realloc(ust, sizeof(Snap) * (size_t)ucap);
    }
    if (un == UNDO_MAX) {
        snap_free(&ust[0]);
        memmove(ust, ust + 1, sizeof(Snap) * (UNDO_MAX - 1));
        un--;
    }
    ust[un++] = s;
    for (int i = 0; i < rn; i++)
        snap_free(&rst[i]);
    rn = 0;
}

static void do_undo(void)
{
    Snap cur;
    if (!un) {
        snprintf(msg, sizeof msg, "nothing to undo");
        return;
    }
    snap_take(&cur);
    if (rn == rcap) {
        rcap = rcap ? rcap * 2 : 16;
        rst = realloc(rst, sizeof(Snap) * (size_t)rcap);
    }
    rst[rn++] = cur;
    Snap s = ust[--un];
    snap_restore(&s);
    free(s.ls);
    snprintf(msg, sizeof msg, "undo");
}

static void do_redo(void)
{
    Snap cur;
    if (!rn) {
        snprintf(msg, sizeof msg, "nothing to redo");
        return;
    }
    snap_take(&cur);
    if (un == ucap) {
        ucap = ucap ? ucap * 2 : 16;
        ust = realloc(ust, sizeof(Snap) * (size_t)ucap);
    }
    ust[un++] = cur;
    Snap s = rst[--rn];
    snap_restore(&s);
    free(s.ls);
    snprintf(msg, sizeof msg, "redo");
}

static void undo_clear(void)
{
    int i;
    for (i = 0; i < un; i++)
        snap_free(&ust[i]);
    for (i = 0; i < rn; i++)
        snap_free(&rst[i]);
    free(ust);
    free(rst);
    ust = rst = NULL;
    un = ucap = rn = rcap = 0;
}

/* ---------------- buffers ----------------
 * The globals above are the live state of the current buffer.
 * bufs[] holds the saved state of every open buffer. */
typedef struct {
    Line *lines;
    int nlines, aline;
    int row, col, top, xoff;
    int sel, arow, acol, linewise;
    int modified;
    char filename[1024];
    Snap *ust, *rst;
    int un, ucap, rn, rcap;
} Buf;
static Buf *bufs;
static int nbufs, abufs, cur;

static void clamp(void);
static void ensure_vis(void);
static void set_title(void);
static int tab_h(void);
static void draw_tabs(void);

static void bufs_reserve(int n)
{
    if (n > abufs) {
        abufs = n + 8;
        bufs = realloc(bufs, sizeof(Buf) * (size_t)abufs);
    }
}

/* save live state into bufs[cur] */
static void buf_save(void)
{
    Buf *b = &bufs[cur];
    b->lines = lines;
    b->nlines = nlines;
    b->aline = aline;
    b->row = row;
    b->col = col;
    b->top = top;
    b->xoff = xoff;
    b->sel = sel;
    b->arow = arow;
    b->acol = acol;
    b->linewise = linewise;
    b->modified = modified;
    memcpy(b->filename, filename, sizeof b->filename);
    b->ust = ust;
    b->rst = rst;
    b->un = un;
    b->ucap = ucap;
    b->rn = rn;
    b->rcap = rcap;
}

/* load bufs[cur] into the live globals */
static void buf_load(void)
{
    Buf *b = &bufs[cur];
    lines = b->lines;
    nlines = b->nlines;
    aline = b->aline;
    row = b->row;
    col = b->col;
    top = b->top;
    xoff = b->xoff;
    sel = b->sel;
    arow = b->arow;
    acol = b->acol;
    linewise = b->linewise;
    modified = b->modified;
    memcpy(filename, b->filename, sizeof filename);
    ust = b->ust;
    rst = b->rst;
    un = b->un;
    ucap = b->ucap;
    rn = b->rn;
    rcap = b->rcap;
}

/* open a fresh buffer and make it current; caller loads a file into it */
static void buf_new_buffer(void)
{
    buf_save();
    bufs_reserve(nbufs + 1);
    memset(&bufs[nbufs], 0, sizeof bufs[0]);
    cur = nbufs++;
    lines = NULL;
    nlines = aline = 0;
    row = col = top = xoff = 0;
    sel = 0;
    arow = acol = 0;
    linewise = 0;
    modified = 0;
    filename[0] = 0;
    ust = rst = NULL;
    un = ucap = rn = rcap = 0;
}

static void buf_goto(int n)
{
    if (n < 0 || n >= nbufs || n == cur) {
        if (nbufs <= 1)
            snprintf(msg, sizeof msg, "only one buffer");
        return;
    }
    buf_save();
    cur = n;
    buf_load();
    mode = M_NORMAL;
    awaiting = 0;
    pend_g = 0;
    pend_m = 0;
    cnt = 0;
    prompt = 0;
    clamp();
    ensure_vis();
    set_title();
    snprintf(msg, sizeof msg, "buffer %d/%d: %s", cur + 1, nbufs,
        filename[0] ? filename : "[No name]");
}

/* read a file into a line array; returns 1 on success */
static int load_lines(const char *path, Line **lsp, int *np)
{
    FILE *f = fopen(path, "r");
    char *data = NULL;
    size_t n = 0, cap = 0, i, s;
    size_t got;
    Line *ls = NULL;
    int nn = 0, an = 0;
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    {
        long sz = ftell(f);
        if (sz < 0)
            sz = 0;
        cap = (size_t)sz + 1;
    }
    fseek(f, 0, SEEK_SET);
    data = malloc(cap + 1);
    got = fread(data, 1, cap, f);
    fclose(f);
    n = got;
    s = 0;
    for (i = 0; i <= n; i++) {
        if (i == n || data[i] == '\n') {
            size_t len = i - s;
            if (len && data[i - 1] == '\r')
                len--;
            if (nn + 1 > an) {
                an = nn + 16;
                ls = realloc(ls, sizeof(Line) * (size_t)an);
            }
            ls[nn].s = malloc(len + 16);
            memcpy(ls[nn].s, data + s, len);
            ls[nn].s[len] = 0;
            ls[nn].len = (int)len;
            ls[nn].cap = (int)len + 16;
            nn++;
            s = i + 1;
        }
    }
    free(data);
    *lsp = ls;
    *np = nn;
    return 1;
}

/* 1 if this buffer holds changes not yet written to its file */
static int buf_dirty(Buf *b)
{
    Line *ls = NULL;
    int n = 0, i, dirty;
    if (!b->filename[0]) {
        if (!b->modified)
            return 0;
        if (!b->lines)
            return 1;
        return !(b->nlines == 1 && b->lines[0].len == 0);
    }
    if (!b->modified)
        return 0;
    if (!load_lines(b->filename, &ls, &n))
        return 1;
    dirty = 1;
    if (n == b->nlines && b->lines) {
        dirty = 0;
        for (i = 0; i < n; i++) {
            if (ls[i].len != b->lines[i].len ||
                memcmp(ls[i].s, b->lines[i].s, (size_t)ls[i].len)) {
                dirty = 1;
                break;
            }
        }
    }
    for (i = 0; i < n; i++)
        free(ls[i].s);
    free(ls);
    return dirty;
}

/* 1 if the current buffer holds unwritten changes */
static int cur_dirty(void)
{
    buf_save();
    return buf_dirty(&bufs[cur]);
}

/* ---------------- lines ---------------- */
static void line_reserve(Line *l, int n)
{
    if (n + 1 > l->cap) {
        l->cap = n + 16;
        l->s = realloc(l->s, (size_t)l->cap);
    }
}

static void lines_reserve(int n)
{
    if (n > aline) {
        aline = n + 16;
        lines = realloc(lines, sizeof(Line) * (size_t)aline);
    }
}

static void line_insert(Line *l, int at, const char *t, int n)
{
    line_reserve(l, l->len + n);
    memmove(l->s + at + n, l->s + at, (size_t)(l->len - at + 1));
    memcpy(l->s + at, t, (size_t)n);
    l->len += n;
}

static void line_delete(Line *l, int at, int n)
{
    if (n <= 0 || at >= l->len)
        return;
    if (at + n > l->len)
        n = l->len - at;
    memmove(l->s + at, l->s + at + n, (size_t)(l->len - at - n + 1));
    l->len -= n;
}

/* ---------------- utf-8 ---------------- */
static int utf8_len(unsigned char c)
{
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static int step_next(Line *l, int i)
{
    if (i >= l->len)
        return l->len;
    return i + utf8_len((unsigned char)l->s[i]);
}

static int step_prev(Line *l, int i)
{
    int j;
    if (i <= 0)
        return 0;
    j = i - 1;
    while (j > 0 && ((unsigned char)l->s[j] & 0xC0) == 0x80)
        j--;
    return j;
}

/* snap a byte index back to a char start */
static int snap_col(Line *l, int i)
{
    if (i > l->len)
        i = l->len;
    while (i > 0 && i < l->len && ((unsigned char)l->s[i] & 0xC0) == 0x80)
        i--;
    return i;
}

static void clamp(void)
{
    if (row < 0) row = 0;
    if (row >= nlines) row = nlines - 1;
    col = snap_col(&lines[row], col);
}

/* ---------------- positions ---------------- */
static int at_eof(int r, int c)
{
    return r == nlines - 1 && c >= lines[r].len;
}

/* advance one char, crossing lines. 0 if stuck at EOF. */
static int pos_adv(int *r, int *c)
{
    if (*c < lines[*r].len) {
        *c = step_next(&lines[*r], *c);
        return 1;
    }
    if (*r + 1 < nlines) {
        (*r)++;
        *c = 0;
        return 1;
    }
    return 0;
}

static int pos_ret(int *r, int *c)
{
    if (*c > 0) {
        *c = step_prev(&lines[*r], *c);
        return 1;
    }
    if (*r > 0) {
        (*r)--;
        *c = lines[*r].len;
        return 1;
    }
    return 0;
}

/* char class: 0 space (incl newline), 1 punct, 2 word */
static int cls_at(int r, int c, int big)
{
    unsigned char ch;
    if (c >= lines[r].len)
        return 0;
    ch = (unsigned char)lines[r].s[c];
    if (isspace(ch))
        return 0;
    if (big)
        return 1;
    if (isalnum(ch) || ch == '_')
        return 2;
    return 1;
}

/* ---------------- X ---------------- */
static Display *dpy;
static int scr;
static Window win;
static Atom wm_del;
static GC gc;
static XftDraw *draw;
static XftFont *font;
static int cell_w, line_h, t_ascent, t_descent;
static int WW = 800, WH = 600;
static XftColor c_bg, c_fg, c_dim, c_selbg, c_gutter;
static XftColor c_normal, c_insert, c_select;
static int font_ok;

static void die(const char *m)
{
    fprintf(stderr, "ft: %s\n", m);
    exit(1);
}

static void xcolor(XftColor *c, const char *name)
{
    if (!XftColorAllocName(dpy, DefaultVisual(dpy, scr),
            DefaultColormap(dpy, scr), name, c))
        die("cannot alloc color");
}

/* ---------------- view ---------------- */
static int gutter_w(void)
{
    int d = 1, n = nlines, w;
    if (!show_numbers)
        return 4;
    while (n >= 10) {
        d++;
        n /= 10;
    }
    w = d * cell_w + 8;
    return w;
}

static int text_x(void)
{
    return gutter_w() + 4;
}

static int rows_vis(void)
{
    int h = WH - tab_h() - (line_h + 6);
    return h > line_h ? h / line_h : 1;
}

static int row_y(int r)
{
    return tab_h() + (r - top) * line_h + t_ascent + 2;
}

/* width in pixels of line bytes [a,b), tabs expanded */
static int adv_range(Line *l, int a, int b)
{
    int x = 0, i = a, tab = TABSTOP * cell_w, n;
    XGlyphInfo e;
    if (a < 0) a = 0;
    if (b > l->len) b = l->len;
    i = a;
    while (i < b) {
        if (l->s[i] == '\t') {
            x = (x / tab + 1) * tab;
            i++;
        } else {
            n = utf8_len((unsigned char)l->s[i]);
            if (i + n > b)
                n = b - i;
            XftTextExtentsUtf8(dpy, font, (FcChar8 *)l->s + i, n, &e);
            x += e.xOff;
            i += n;
        }
    }
    return x;
}

static int cursor_x(void)
{
    return text_x() - xoff + adv_range(&lines[row], 0, col);
}

static void ensure_vis(void)
{
    int rv = rows_vis(), cx, vw;
    clamp();
    if (row < top)
        top = row;
    if (row >= top + rv)
        top = row - rv + 1;
    cx = cursor_x();
    vw = WW - text_x() - cell_w;
    if (cx < text_x())
        xoff -= text_x() - cx;
    else if (cx > text_x() + vw)
        xoff += cx - (text_x() + vw);
    if (xoff < 0)
        xoff = 0;
}

/* draw one line's text at screen x, honoring tabs */
static void draw_text(int x, int y, Line *l, XftColor *c)
{
    int i = 0, xx = x, tab = TABSTOP * cell_w;
    int xstart = text_x() - xoff, rel, j;
    XGlyphInfo e;
    while (i < l->len) {
        if (l->s[i] == '\t') {
            rel = xx - xstart;
            xx = xstart + (rel / tab + 1) * tab;
            i++;
        } else {
            j = i;
            while (j < l->len && l->s[j] != '\t')
                j += utf8_len((unsigned char)l->s[j]);
            XftDrawStringUtf8(draw, c, font, xx, y,
                (FcChar8 *)l->s + i, j - i);
            XftTextExtentsUtf8(dpy, font, (FcChar8 *)l->s + i, j - i, &e);
            xx += e.xOff;
            i = j;
        }
    }
}

/* byte column from a screen x */
static int col_from_x(Line *l, int px)
{
    int rel = px - (text_x() - xoff), x = 0, i = 0;
    int tab = TABSTOP * cell_w, n;
    XGlyphInfo e;
    if (rel <= 0)
        return 0;
    while (i < l->len) {
        int w;
        if (l->s[i] == '\t') {
            w = (x / tab + 1) * tab - x;
            n = 1;
        } else {
            n = utf8_len((unsigned char)l->s[i]);
            XftTextExtentsUtf8(dpy, font, (FcChar8 *)l->s + i, n, &e);
            w = e.xOff;
        }
        if (x + w / 2 >= rel)
            break;
        x += w;
        i += n;
    }
    return i;
}

/* ordered selection rows/cols */
static void sel_range(int *r0, int *c0, int *r1, int *c1)
{
    if (!sel) {
        *r0 = *r1 = row;
        *c0 = *c1 = col;
        return;
    }
    if (arow < row || (arow == row && acol <= col)) {
        *r0 = arow;
        *c0 = acol;
        *r1 = row;
        *c1 = col;
    } else {
        *r0 = row;
        *c0 = col;
        *r1 = arow;
        *c1 = acol;
    }
}

static XftColor *mode_color(void)
{
    if (mode == M_INSERT)
        return &c_insert;
    if (mode == M_SELECT)
        return &c_select;
    return &c_normal;
}

static const char *mode_name(void)
{
    if (mode == M_INSERT)
        return "INSERT";
    if (mode == M_SELECT)
        return "SELECT";
    return "NORMAL";
}

static void redraw(void)
{
    int rv = rows_vis(), r, y, tx = text_x();
    int r0, c0, r1, c1, sc, ec;
    char sb[128], pos[64], num[32];
    XftColor *mc = mode_color();
    XRectangle clip;
    XGlyphInfo e;

    XSetForeground(dpy, gc, c_bg.pixel);
    XFillRectangle(dpy, win, gc, 0, 0, (unsigned)WW, (unsigned)WH);

    buf_save();
    draw_tabs();

    clip.x = (short)tx;
    clip.y = (short)tab_h();
    clip.width = (unsigned short)(WW - tx > 0 ? WW - tx : 0);
    {
        int chh = WH - tab_h() - line_h - 6;
        clip.height = (unsigned short)(chh > 0 ? chh : 0);
    }
    XftDrawSetClipRectangles(draw, 0, 0, &clip, 1);

    sel_range(&r0, &c0, &r1, &c1);
    for (r = top; r < top + rv && r < nlines; r++) {
        y = row_y(r);
        /* gutter: line numbers show by default.
         * Draw with the text clip off: the clip starts
         * at text_x, so it would hide the gutter. */
        if (show_numbers) {
            snprintf(num, sizeof num, "%d", r + 1);
            XftTextExtentsUtf8(dpy, font, (FcChar8 *)num, (int)strlen(num), &e);
            XftDrawSetClip(draw, 0);
            XftDrawStringUtf8(draw, r == row ? &c_fg : &c_dim, font,
                gutter_w() - 4 - e.xOff, y, (FcChar8 *)num, (int)strlen(num));
            XftDrawSetClipRectangles(draw, 0, 0, &clip, 1);
        }
        /* selection highlight */
        if (sel && r >= r0 && r <= r1) {
            if (linewise) {
                sc = 0;
                ec = lines[r].len;
            } else {
                sc = (r == r0) ? c0 : 0;
                ec = (r == r1) ? c1 : lines[r].len;
                if (r < r1)
                    ec = lines[r].len;
            }
            if (ec > sc || (linewise && r <= r1)) {
                int x0 = tx - xoff + adv_range(&lines[r], 0, sc);
                int x1 = tx - xoff + adv_range(&lines[r], 0, ec);
                if (linewise || r < r1)
                    x1 += cell_w; /* include newline */
                XSetForeground(dpy, gc, c_selbg.pixel);
                XFillRectangle(dpy, win, gc, x0, y - t_ascent - 1,
                    (unsigned)(x1 - x0 > 2 ? x1 - x0 : 2),
                    (unsigned)(line_h - 1));
            }
        }
        draw_text(tx - xoff, y, &lines[r], &c_fg);
    }
    /* tildes after EOF */
    for (r = nlines; r < top + rv; r++) {
        y = row_y(r);
        if (y > WH - line_h - 6)
            break;
        XftDrawStringUtf8(draw, &c_dim, font, tx - xoff, y,
            (FcChar8 *)"~", 1);
    }
    XftDrawSetClip(draw, 0);

    /* cursor */
    if (!prompt) {
        int cx = cursor_x(), cy = row_y(row), cw;
        Line *l = &lines[row];
        if (col < l->len && l->s[col] != '\t') {
            int n = utf8_len((unsigned char)l->s[col]);
            XftTextExtentsUtf8(dpy, font, (FcChar8 *)l->s + col, n, &e);
            cw = e.xOff;
        } else if (col < l->len) {
            cw = (adv_range(l, 0, col) / (TABSTOP * cell_w) + 1) *
                TABSTOP * cell_w - adv_range(l, 0, col);
        } else {
            cw = cell_w;
        }
        if (mode == M_INSERT) {
            XSetForeground(dpy, gc, mc->pixel);
            XFillRectangle(dpy, win, gc, cx, cy - t_ascent - 1, 2,
                (unsigned)(line_h - 1));
        } else {
            XSetForeground(dpy, gc, mc->pixel);
            XFillRectangle(dpy, win, gc, cx, cy - t_ascent - 1,
                (unsigned)(cw > 0 ? cw : cell_w),
                (unsigned)(line_h - 1));
            if (col < l->len && l->s[col] != '\t') {
                int n = utf8_len((unsigned char)l->s[col]);
                XftDrawStringUtf8(draw, &c_bg, font, cx, cy,
                    (FcChar8 *)l->s + col, n);
            }
        }
    }

    /* status line */
    {
        int sy = WH - line_h - 6, sh = line_h + 6;
        XSetForeground(dpy, gc, mc->pixel);
        XFillRectangle(dpy, win, gc, 0, sy, (unsigned)WW, 2);
        XSetForeground(dpy, gc, c_bg.pixel);
        XFillRectangle(dpy, win, gc, 0, sy + 2, (unsigned)WW,
            (unsigned)(sh - 2));
        if (prompt) {
            char tmp[600];
            snprintf(tmp, sizeof tmp, "%c%s", prompt, pbuf);
            XftDrawStringUtf8(draw, &c_fg, font, 4,
                sy + 2 + t_ascent + 2, (FcChar8 *)tmp, (int)strlen(tmp));
            XftTextExtentsUtf8(dpy, font, (FcChar8 *)tmp,
                (int)strlen(tmp), &e);
            XSetForeground(dpy, gc, c_fg.pixel);
            XFillRectangle(dpy, win, gc, 4 + e.xOff,
                sy + 2 + 2, 2, (unsigned)(line_h - 2));
        } else {
            const char *fn = filename[0] ? filename : "[No name]";
            if (nbufs > 1)
                snprintf(sb, sizeof sb, "%s  %s%s [%d/%d]",
                    mode_name(), fn, modified ? " [+]" : "",
                    cur + 1, nbufs);
            else
                snprintf(sb, sizeof sb, "%s  %s%s", mode_name(), fn,
                    modified ? " [+]" : "");
            XftDrawStringUtf8(draw, &c_fg, font, 4, sy + 2 + t_ascent + 2,
                (FcChar8 *)sb, (int)strlen(sb));
            if (msg[0]) {
                XftDrawStringUtf8(draw, &c_dim, font,
                    4 + (int)strlen(sb) * cell_w + cell_w * 2,
                    sy + 2 + t_ascent + 2, (FcChar8 *)msg,
                    (int)strlen(msg));
            }
            snprintf(pos, sizeof pos, "Ln %d, Col %d",
                row + 1, col + 1);
            XftTextExtentsUtf8(dpy, font, (FcChar8 *)pos,
                (int)strlen(pos), &e);
            XftDrawStringUtf8(draw, &c_dim, font, WW - e.xOff - 6,
                sy + 2 + t_ascent + 2, (FcChar8 *)pos,
                (int)strlen(pos));
        }
    }
    XFlush(dpy);
}

/* ---------------- title + tabs ---------------- */
static void set_title(void)
{
    char title[1100];
    snprintf(title, sizeof title, "FearlessText - %s",
        filename[0] ? filename : "[No name]");
    XStoreName(dpy, win, title);
}

static int tab_h(void)
{
    return nbufs > 1 ? line_h + 4 : 0;
}

static int tab_xs[258];
static int tab_n;

/* tab bar: one tab per buffer, current one highlighted */
static void draw_tabs(void)
{
    int th = tab_h(), x = 0, i;
    char label[300];
    XGlyphInfo e;
    tab_n = 0;
    if (!th)
        return;
    XSetForeground(dpy, gc, c_selbg.pixel);
    XFillRectangle(dpy, win, gc, 0, 0, (unsigned)WW, (unsigned)th);
    tab_xs[0] = 0;
    for (i = 0; i < nbufs && i < 256; i++) {
        const char *fn = bufs[i].filename[0] ? bufs[i].filename : "[No name]";
        const char *slash = strrchr(fn, '/');
        if (slash)
            fn = slash + 1;
        snprintf(label, sizeof label, " %s%s ", fn,
            bufs[i].modified ? "+" : "");
        XftTextExtentsUtf8(dpy, font, (FcChar8 *)label,
            (int)strlen(label), &e);
        if (i == cur) {
            XSetForeground(dpy, gc, c_bg.pixel);
            XFillRectangle(dpy, win, gc, x, 0,
                (unsigned)(e.xOff + 8), (unsigned)th);
        }
        XftDrawStringUtf8(draw, i == cur ? &c_fg : &c_dim, font,
            x + 4, t_ascent + 2, (FcChar8 *)label, (int)strlen(label));
        x += e.xOff + 8;
        tab_xs[i + 1] = x;
    }
    tab_n = i;
}

/* ---------------- edits ---------------- */
static void delete_range(int r0, int c0, int r1, int c1)
{
    int i;
    if (r0 == r1) {
        line_delete(&lines[r0], c0, c1 - c0);
        return;
    }
    lines[r0].len = c0;
    lines[r0].s[c0] = 0;
    line_insert(&lines[r0], c0, lines[r1].s + c1, lines[r1].len - c1);
    for (i = r0 + 1; i <= r1; i++)
        free(lines[i].s);
    memmove(lines + r0 + 1, lines + r1 + 1,
        sizeof(Line) * (size_t)(nlines - r1 - 1));
    nlines -= r1 - r0;
}

static void delete_lines(int r0, int r1)
{
    int i, n;
    if (r0 > r1) {
        i = r0;
        r0 = r1;
        r1 = i;
    }
    n = r1 - r0 + 1;
    for (i = r0; i <= r1; i++)
        free(lines[i].s);
    memmove(lines + r0, lines + r1 + 1,
        sizeof(Line) * (size_t)(nlines - r1 - 1));
    nlines -= n;
    if (!nlines) {
        lines_reserve(1);
        nlines = 1;
        lines[0].s = malloc(16);
        lines[0].s[0] = 0;
        lines[0].len = 0;
        lines[0].cap = 16;
    }
    row = r0 < nlines ? r0 : nlines - 1;
    col = 0;
}

/* delete current selection (or char under cursor). returns 1 if changed */
static int op_delete(void)
{
    int r0, c0, r1, c1;
    sel_range(&r0, &c0, &r1, &c1);
    if (!linewise && !sel) {
        /* point: delete char, or join with next line at EOL */
        Line *l = &lines[row];
        if (col >= l->len && row + 1 >= nlines) {
            snprintf(msg, sizeof msg, "nothing to delete");
            return 0;
        }
    }
    push_undo();
    if (linewise) {
        delete_lines(r0, r1);
    } else if (sel && (r0 != r1 || c0 != c1)) {
        delete_range(r0, c0, r1, c1);
        row = r0;
        col = c0;
    } else {
        Line *l = &lines[row];
        if (col >= l->len) {
            /* join with next line */
            line_insert(l, col, lines[row + 1].s,
                lines[row + 1].len);
            free(lines[row + 1].s);
            memmove(lines + row + 1, lines + row + 2,
                sizeof(Line) * (size_t)(nlines - row - 2));
            nlines--;
        } else {
            line_delete(l, col, step_next(l, col) - col);
        }
    }
    sel = 0;
    linewise = 0;
    modified = 1;
    clamp();
    ensure_vis();
    return 1;
}

static void op_yank(void)
{
    int r0, c0, r1, c1, i, n = 0;
    free(ytext);
    ytext = NULL;
    ylen = 0;
    ylinewise = 0;
    sel_range(&r0, &c0, &r1, &c1);
    if (linewise) {
        for (i = r0; i <= r1; i++)
            n += lines[i].len + 1;
        ytext = malloc((size_t)n + 1);
        for (i = r0; i <= r1; i++) {
            memcpy(ytext + ylen, lines[i].s, (size_t)lines[i].len);
            ylen += lines[i].len;
            ytext[ylen++] = '\n';
        }
        ytext[ylen] = 0;
        ylinewise = 1;
        snprintf(msg, sizeof msg, "yanked %d line%s", r1 - r0 + 1,
            r1 == r0 ? "" : "s");
        return;
    }
    if (!sel || (r0 == r1 && c0 == c1)) {
        /* yank char under cursor (or whole line with Y) */
        Line *l = &lines[row];
        if (col >= l->len) {
            snprintf(msg, sizeof msg, "nothing to yank");
            return;
        }
        n = step_next(l, col) - col;
        ytext = malloc((size_t)n + 1);
        memcpy(ytext, l->s + col, (size_t)n);
        ytext[n] = 0;
        ylen = n;
        snprintf(msg, sizeof msg, "yanked 1 char");
        return;
    }
    for (i = r0; i <= r1; i++)
        n += (i == r0 ? (i == r1 ? c1 - c0 : lines[i].len - c0)
                      : (i == r1 ? c1 : lines[i].len)) + (i < r1 ? 1 : 0);
    ytext = malloc((size_t)n + 1);
    for (i = r0; i <= r1; i++) {
        int a = (i == r0) ? c0 : 0;
        int b = (i == r1) ? c1 : lines[i].len;
        memcpy(ytext + ylen, lines[i].s + a, (size_t)(b - a));
        ylen += b - a;
        if (i < r1)
            ytext[ylen++] = '\n';
    }
    ytext[ylen] = 0;
    snprintf(msg, sizeof msg, "yanked %d chars", ylen);
}

static void yank_line(void)
{
    free(ytext);
    ylen = lines[row].len + 1;
    ytext = malloc((size_t)ylen + 1);
    memcpy(ytext, lines[row].s, (size_t)lines[row].len);
    ytext[lines[row].len] = '\n';
    ytext[ylen] = 0;
    ylinewise = 1;
    snprintf(msg, sizeof msg, "yanked 1 line");
}

static void op_paste(int after)
{
    int i, nr = 0, idx;
    char **parts;
    if (!ytext) {
        snprintf(msg, sizeof msg, "nothing to paste");
        return;
    }
    push_undo();
    if (ylinewise) {
        /* split, drop trailing empty from final newline */
        parts = malloc(sizeof(char *) * (size_t)(ylen + 1));
        i = 0;
        {
            int s = 0;
            for (i = 0; i <= ylen; i++) {
                if (i == ylen || ytext[i] == '\n') {
                    if (i == ylen && i == s)
                        break;
                    parts[nr] = malloc((size_t)(i - s) + 1);
                    memcpy(parts[nr], ytext + s, (size_t)(i - s));
                    parts[nr][i - s] = 0;
                    nr++;
                    s = i + 1;
                }
            }
        }
        idx = after ? row + 1 : row;
        lines_reserve(nlines + nr);
        memmove(lines + idx + nr, lines + idx,
            sizeof(Line) * (size_t)(nlines - idx));
        for (i = 0; i < nr; i++) {
            lines[idx + i].s = parts[i];
            lines[idx + i].len = (int)strlen(parts[i]);
            lines[idx + i].cap = lines[idx + i].len + 1;
        }
        free(parts);
        nlines += nr;
        row = idx;
        col = 0;
    } else {
        int at = col;
        if (after && col < lines[row].len)
            at = step_next(&lines[row], col);
        line_insert(&lines[row], at, ytext, ylen);
        col = at + ylen;
    }
    sel = 0;
    linewise = 0;
    modified = 1;
    clamp();
    ensure_vis();
}

static void op_replace(const char *t, int n)
{
    Line *l = &lines[row];
    int w;
    if (col >= l->len)
        return;
    push_undo();
    w = step_next(l, col) - col;
    line_delete(l, col, w);
    line_insert(l, col, t, n);
    modified = 1;
    clamp();
}

static void op_join(void)
{
    int r0, c0, r1, c1, r;
    sel_range(&r0, &c0, &r1, &c1);
    if (!sel || r0 == r1) {
        r0 = row;
        r1 = row;
    }
    if (r1 >= nlines - 1 && r0 == r1) {
        snprintf(msg, sizeof msg, "no next line to join");
        return;
    }
    if (r1 >= nlines - 1)
        r1 = nlines - 2;
    push_undo();
    for (r = r1; r >= r0; r--) {
        Line *a = &lines[r], *b = &lines[r + 1];
        int s = 0;
        while (s < b->len && (b->s[s] == ' ' || b->s[s] == '\t'))
            s++;
        if (a->len && s < b->len)
            line_insert(a, a->len, " ", 1);
        if (s < b->len)
            line_insert(a, a->len, b->s + s, b->len - s);
        free(b->s);
        memmove(lines + r + 1, lines + r + 2,
            sizeof(Line) * (size_t)(nlines - r - 2));
        nlines--;
    }
    row = r0;
    col = lines[r0].len;
    sel = 0;
    linewise = 0;
    modified = 1;
    clamp();
    ensure_vis();
}

static void op_indent(int dir)
{
    int r0, c0, r1, c1, r;
    sel_range(&r0, &c0, &r1, &c1);
    if (!sel)
        r0 = r1 = row;
    push_undo();
    for (r = r0; r <= r1; r++) {
        if (dir > 0) {
            line_insert(&lines[r], 0, "\t", 1);
        } else {
            if (lines[r].len && lines[r].s[0] == '\t')
                line_delete(&lines[r], 0, 1);
            else {
                int k = 0;
                while (k < lines[r].len && k < TABSTOP &&
                        lines[r].s[k] == ' ')
                    k++;
                if (k)
                    line_delete(&lines[r], 0, k);
            }
        }
    }
    modified = 1;
    ensure_vis();
}

static void op_case(void)
{
    int r0, c0, r1, c1, r, i;
    sel_range(&r0, &c0, &r1, &c1);
    push_undo();
    if (!sel || (r0 == r1 && c0 == c1)) {
        Line *l = &lines[row];
        if (col < l->len && isalpha((unsigned char)l->s[col])) {
            l->s[col] ^= 32;
        } else {
            un--; /* nothing changed */
            return;
        }
    } else {
        for (r = r0; r <= r1; r++) {
            int a = (r == r0) ? c0 : 0;
            int b = (r == r1) ? c1 : lines[r].len;
            for (i = a; i < b; i++)
                if (isalpha((unsigned char)lines[r].s[i]))
                    lines[r].s[i] ^= 32;
        }
    }
    modified = 1;
}

/* Helix: % = select entire file */
static void select_all(void)
{
    mode = M_SELECT;
    sel = 1;
    linewise = 0;
    arow = 0;
    acol = 0;
    row = nlines - 1;
    col = lines[row].len;
    ensure_vis();
    snprintf(msg, sizeof msg, "selected %d lines", nlines);
}

/* Helix: X = extend selection to line bounds */
static void extend_to_line_bounds(void)
{
    int r0, c0, r1, c1;
    if (!sel) {
        mode = M_SELECT;
        sel = 1;
        linewise = 1;
        arow = row;
        acol = 0;
        col = lines[row].len;
        ensure_vis();
        return;
    }
    sel_range(&r0, &c0, &r1, &c1);
    linewise = 1;
    mode = M_SELECT;
    /* keep live end, move anchor to cover full lines */
    if (arow <= row) {
        acol = 0;
        col = lines[row].len;
    } else {
        acol = lines[arow].len;
        col = 0;
    }
    ensure_vis();
}

/* Helix: C = copy selection onto the next line */
static void copy_selection_next_line(void)
{
    int r0, c0, r1, c1, i, n = 0;
    if (linewise || !sel) {
        if (!sel) {
            r0 = r1 = row;
        } else {
            sel_range(&r0, &c0, &r1, &c1);
        }
        push_undo();
        n = r1 - r0 + 1;
        lines_reserve(nlines + n);
        memmove(lines + r1 + 1 + n, lines + r1 + 1,
            sizeof(Line) * (size_t)(nlines - r1 - 1));
        for (i = 0; i < n; i++) {
            int s = r0 + i;
            lines[r1 + 1 + i].len = lines[s].len;
            lines[r1 + 1 + i].cap = lines[s].len + 1;
            lines[r1 + 1 + i].s = malloc((size_t)lines[s].len + 1);
            memcpy(lines[r1 + 1 + i].s, lines[s].s,
                (size_t)lines[s].len + 1);
        }
        nlines += n;
        row = r1 + 1;
        col = 0;
        modified = 1;
        ensure_vis();
        snprintf(msg, sizeof msg, "copied %d line%s below", n,
            n == 1 ? "" : "s");
        return;
    }
    /* charwise: duplicate selected text after it */
    sel_range(&r0, &c0, &r1, &c1);
    op_yank();
    if (!ytext || ylinewise)
        return;
    push_undo();
    /* re-fetch range: yank does not move cursor */
    sel_range(&r0, &c0, &r1, &c1);
    if (r0 == r1) {
        line_insert(&lines[r1], c1, ytext, ylen);
    } else {
        /* multi-line charwise: insert at end of selection */
        line_insert(&lines[r1], c1, ytext, ylen);
    }
    row = r1;
    col = c1 + ylen;
    if (col > lines[row].len)
        col = lines[row].len;
    sel = 0;
    linewise = 0;
    modified = 1;
    clamp();
    ensure_vis();
    snprintf(msg, sizeof msg, "copied selection below");
}

/* Helix: R = replace with yanked text */
static void replace_with_yanked(void)
{
    int r0, c0, r1, c1;
    if (!ytext) {
        snprintf(msg, sizeof msg, "nothing yanked yet");
        return;
    }
    if (ylinewise) {
        op_paste(0);
        return;
    }
    push_undo();
    sel_range(&r0, &c0, &r1, &c1);
    if (sel && (r0 != r1 || c0 != c1))
        delete_range(r0, c0, r1, c1);
    else if (!sel && col < lines[row].len)
        line_delete(&lines[row], col,
            step_next(&lines[row], col) - col);
    else if (!sel) {
        un--; /* nothing to replace */
        snprintf(msg, sizeof msg, "nothing to replace");
        return;
    }
    row = r0;
    col = c0;
    line_insert(&lines[row], col, ytext, ylen);
    col += ylen;
    sel = 0;
    linewise = 0;
    modified = 1;
    clamp();
    ensure_vis();
}

/* ---------------- motions ---------------- */
static int rep(void)
{
    return cnt ? cnt : 1;
}

static void m_up(void)
{
    row -= rep();
    if (row < 0)
        row = 0;
    clamp();
    ensure_vis();
}

static void m_down(void)
{
    row += rep();
    if (row >= nlines)
        row = nlines - 1;
    clamp();
    ensure_vis();
}

static void m_left(void)
{
    for (int k = 0; k < rep(); k++) {
        if (!pos_ret(&row, &col))
            break;
    }
    ensure_vis();
}

static void m_right(void)
{
    for (int k = 0; k < rep(); k++) {
        if (!pos_adv(&row, &col))
            break;
    }
    ensure_vis();
}

static void m_w(int big)
{
    for (int k = 0; k < rep(); k++) {
        int r = row, c = col, cls;
        if (at_eof(r, c))
            break;
        cls = cls_at(r, c, big);
        pos_adv(&r, &c);
        if (cls == 2) {
            while (!at_eof(r, c) && cls_at(r, c, big) == 2)
                pos_adv(&r, &c);
        } else if (cls == 1) {
            while (!at_eof(r, c) && cls_at(r, c, big) == 1)
                pos_adv(&r, &c);
        }
        while (!at_eof(r, c) && cls_at(r, c, big) == 0)
            pos_adv(&r, &c);
        row = r;
        col = c;
    }
    ensure_vis();
}

static void m_e(int big)
{
    for (int k = 0; k < rep(); k++) {
        int r = row, c = col, cls, ncls;
        if (at_eof(r, c))
            break;
        cls = cls_at(r, c, big);
        if (cls == 0) {
            while (!at_eof(r, c) && cls_at(r, c, big) == 0)
                pos_adv(&r, &c);
        } else {
            pos_adv(&r, &c);
            ncls = cls_at(r, c, big);
            if (ncls == 0) {
                while (!at_eof(r, c) && cls_at(r, c, big) == 0)
                    pos_adv(&r, &c);
                ncls = cls_at(r, c, big);
            }
            while (!at_eof(r, c) && cls_at(r, c, big) == ncls)
                pos_adv(&r, &c);
            /* step back to last char of the run */
            if (!(r == row && c == col))
                pos_ret(&r, &c);
        }
        row = r;
        col = c;
    }
    ensure_vis();
}

static void m_b(int big)
{
    for (int k = 0; k < rep(); k++) {
        int r = row, c = col, cls, pr, pc;
        if (r == 0 && c == 0)
            break;
        pos_ret(&r, &c);
        while (!(r == 0 && c == 0) && cls_at(r, c, big) == 0)
            pos_ret(&r, &c);
        cls = cls_at(r, c, big);
        if (cls != 0) {
            for (;;) {
                if (r == 0 && c == 0)
                    break;
                pr = r;
                pc = c;
                pos_ret(&pr, &pc);
                if (cls_at(pr, pc, big) != cls)
                    break;
                r = pr;
                c = pc;
            }
        }
        row = r;
        col = c;
    }
    ensure_vis();
}

/* f/F/t/T on the current line */
static void m_find_mem(int dir, int till)
{
    Line *l = &lines[row];
    int i;
    if (!fvalid)
        return;
    if (dir > 0) {
        for (i = col + 1; i + flen <= l->len; i++) {
            if (!memcmp(l->s + i, fch, (size_t)flen)) {
                col = till ? step_prev(l, i) : i;
                ensure_vis();
                return;
            }
        }
    } else {
        for (i = col - 1; i >= 0; i--) {
            if (i + flen <= l->len &&
                    !memcmp(l->s + i, fch, (size_t)flen)) {
                col = till ? step_next(l, i) : i;
                ensure_vis();
                return;
            }
        }
    }
    snprintf(msg, sizeof msg, "not found");
}

static void m_find_cur(int dir, int till, const char *t, int n)
{
    memcpy(fch, t, (size_t)(n > 8 ? 8 : n));
    flen = n > 8 ? 8 : n;
    fdir = dir;
    ftill = till;
    fvalid = 1;
    m_find_mem(dir, till);
}

/* bracket match under cursor */
static void m_match(void)
{
    static const char *op = "([{", *cl = ")]}";
    Line *l = &lines[row];
    char ch, mate;
    const char *p;
    int fwd, depth, r, c;
    if (col >= l->len) {
        snprintf(msg, sizeof msg, "no bracket under cursor");
        return;
    }
    ch = l->s[col];
    p = strchr(op, ch);
    if (p) {
        mate = cl[p - op];
        fwd = 1;
    } else {
        p = strchr(cl, ch);
        if (!p) {
            snprintf(msg, sizeof msg, "no bracket under cursor");
            return;
        }
        mate = op[p - cl];
        fwd = 0;
    }
    depth = 0;
    r = row;
    c = col;
    for (;;) {
        if (fwd) {
            if (!pos_adv(&r, &c))
                break;
        } else {
            if (!pos_ret(&r, &c))
                break;
        }
        if (c >= lines[r].len)
            continue;
        if (lines[r].s[c] == ch)
            depth++;
        else if (lines[r].s[c] == mate) {
            if (!depth) {
                row = r;
                col = c;
                ensure_vis();
                return;
            }
            depth--;
        }
    }
    snprintf(msg, sizeof msg, "no match");
}

/* ---------------- search ---------------- */
static int search_from(int r0, int c0, int dir)
{
    size_t ql = strlen(query);
    int r;
    if (!ql)
        return 0;
    if (dir > 0) {
        for (r = r0; r < nlines; r++) {
            char *s = lines[r].s + (r == r0 ? c0 : 0);
            char *f = strstr(s, query);
            if (f) {
                row = r;
                col = (int)(f - lines[r].s);
                ensure_vis();
                return 1;
            }
        }
    } else {
        for (r = r0; r >= 0; r--) {
            int end = (r == r0) ? c0 : lines[r].len;
            char *last = NULL, *f = lines[r].s;
            char save = 0;
            int se = end <= lines[r].len ? end : lines[r].len;
            save = lines[r].s[se];
            lines[r].s[se] = 0;
            while ((f = strstr(f, query)) && f - lines[r].s < se) {
                last = f;
                f++;
            }
            lines[r].s[se] = save;
            if (last) {
                row = r;
                col = (int)(last - lines[r].s);
                ensure_vis();
                return 1;
            }
        }
    }
    return 0;
}

static void do_search(int dir)
{
    int c = col;
    if (dir > 0)
        pos_adv(&row, &c);
    else
        pos_ret(&row, &c);
    col = c;
    if (search_from(row, col, dir))
        return;
    /* wrap */
    if (dir > 0) {
        row = 0;
        col = 0;
    } else {
        row = nlines - 1;
        col = lines[row].len;
    }
    if (search_from(row, col, dir)) {
        snprintf(msg, sizeof msg, "wrapped");
        return;
    }
    snprintf(msg, sizeof msg, "not found: %s", query);
}

/* ---------------- file ---------------- */
static void buf_clear(void)
{
    for (int i = 0; i < nlines; i++)
        free(lines[i].s);
    free(lines);
    lines = NULL;
    nlines = aline = 0;
}

static void buf_new(void)
{
    buf_clear();
    lines_reserve(1);
    nlines = 1;
    lines[0].s = malloc(16);
    lines[0].s[0] = 0;
    lines[0].len = 0;
    lines[0].cap = 16;
    row = col = top = 0;
    sel = 0;
    linewise = 0;
    modified = 0;
}

/* expand a leading ~/ to $HOME */
static void expand_path(const char *in, char *out, size_t n)
{
    if (in[0] == '~' && (in[1] == '/' || in[1] == 0)) {
        const char *home = getenv("HOME");
        if (!home)
            home = "";
        snprintf(out, n, "%s%s", home, in + 1);
    } else {
        snprintf(out, n, "%s", in);
    }
}

static void file_load(const char *path)
{
    Line *ls = NULL;
    int n = 0;
    char full[1024];
    expand_path(path, full, sizeof full);
    undo_clear();
    if (!load_lines(full, &ls, &n)) {
        buf_new();
        snprintf(filename, sizeof filename, "%s", full);
        modified = 0;
        snprintf(msg, sizeof msg, "new file");
        set_title();
        return;
    }
    buf_clear();
    lines = ls;
    nlines = aline = n;
    row = col = top = 0;
    sel = 0;
    linewise = 0;
    modified = 0;
    snprintf(filename, sizeof filename, "%s", full);
    snprintf(msg, sizeof msg, "read %d line%s", nlines,
        nlines == 1 ? "" : "s");
    set_title();
}

static int file_save(const char *path)
{
    char full[1024];
    FILE *f;
    int i;
    expand_path(path, full, sizeof full);
    f = fopen(full, "w");
    if (!f) {
        snprintf(msg, sizeof msg, "cannot write %s", full);
        return 0;
    }
    for (i = 0; i < nlines; i++) {
        fwrite(lines[i].s, 1, (size_t)lines[i].len, f);
        fputc('\n', f);
    }
    fclose(f);
    snprintf(filename, sizeof filename, "%s", full);
    modified = 0;
    snprintf(msg, sizeof msg, "wrote %d line%s", nlines,
        nlines == 1 ? "" : "s");
    return 1;
}

/* ---------------- commands ---------------- */
/* :e opens the file in a new buffer (or jumps to it if open) */
static void open_file_buffer(const char *path)
{
    char full[1024];
    int i;
    expand_path(path, full, sizeof full);
    buf_save();
    for (i = 0; i < nbufs; i++) {
        if (!strcmp(bufs[i].filename, full)) {
            if (i == cur)
                file_load(full); /* reload */
            else
                buf_goto(i);
            return;
        }
    }
    buf_new_buffer();
    file_load(full);
}
static int try_quit(int force)
{
    int i;
    if (force)
        return 1;
    buf_save();
    for (i = 0; i < nbufs; i++) {
        if (buf_dirty(&bufs[i])) {
            snprintf(msg, sizeof msg, "unsaved changes in %s (:q! to quit)",
                bufs[i].filename[0] ? bufs[i].filename : "[No name]");
            return 0;
        }
    }
    return 1;
}

/* returns 1 to quit */
static int cmd_exec(void)
{
    char *p = pbuf;
    while (*p == ' ' || *p == '\t')
        p++;
    if (!strcmp(p, "q"))
        return try_quit(0);
    if (!strcmp(p, "q!"))
        return 1;
    if (!strcmp(p, "w")) {
        if (!filename[0])
            snprintf(msg, sizeof msg, "no file name (:w file)");
        else
            file_save(filename);
        return 0;
    }
    if (!strncmp(p, "w ", 2) && p[2]) {
        file_save(p + 2);
        return 0;
    }
    if (!strcmp(p, "wq")) {
        if (!filename[0]) {
            snprintf(msg, sizeof msg, "no file name (:w file)");
            return 0;
        }
        file_save(filename);
        return try_quit(0);
    }
    if (!strncmp(p, "e ", 2) && p[2]) {
        if (cur_dirty()) {
            snprintf(msg, sizeof msg,
                "unsaved changes (open anyway? use :e! file)");
            return 0;
        }
        open_file_buffer(p + 2);
        return 0;
    }
    if (!strncmp(p, "e! ", 3) && p[3]) {
        open_file_buffer(p + 3);
        return 0;
    }
    if (!strcmp(p, "e")) {
        if (filename[0])
            file_load(filename);
        return 0;
    }
    if (!strcmp(p, "set number")) {
        show_numbers = 1;
        snprintf(msg, sizeof msg, "line numbers on");
        return 0;
    }
    if (!strcmp(p, "set nonumber")) {
        show_numbers = 0;
        snprintf(msg, sizeof msg, "line numbers off");
        return 0;
    }
    if (!strcmp(p, "bn")) {
        buf_goto((cur + 1) % nbufs);
        return 0;
    }
    if (!strcmp(p, "bp")) {
        buf_goto((cur - 1 + nbufs) % nbufs);
        return 0;
    }
    {
        char *end;
        long ln = strtol(p, &end, 10);
        if (end != p && !*end && ln >= 1) {
            row = (int)(ln - 1 >= nlines ? nlines - 1 : ln - 1);
            col = 0;
            /* first non-blank */
            while (col < lines[row].len &&
                    (lines[row].s[col] == ' ' ||
                     lines[row].s[col] == '\t'))
                col++;
            ensure_vis();
            return 0;
        }
    }
    snprintf(msg, sizeof msg, "unknown command: %s", p);
    return 0;
}

/* ---------------- insert mode ---------------- */
static void insert_at(int at_row, int at_col)
{
    push_undo();
    row = at_row;
    col = snap_col(&lines[at_row], at_col);
    sel = 0;
    linewise = 0;
    mode = M_INSERT;
    msg[0] = 0;
    ensure_vis();
}

static void open_line(int below)
{
    Line nl;
    push_undo();
    nl.s = malloc(16);
    nl.s[0] = 0;
    nl.len = 0;
    nl.cap = 16;
    lines_reserve(nlines + 1);
    if (below) {
        memmove(lines + row + 2, lines + row + 1,
            sizeof(Line) * (size_t)(nlines - row - 1));
        lines[row + 1] = nl;
        row++;
    } else {
        memmove(lines + row + 1, lines + row,
            sizeof(Line) * (size_t)(nlines - row));
        lines[row] = nl;
    }
    nlines++;
    col = 0;
    sel = 0;
    linewise = 0;
    mode = M_INSERT;
    msg[0] = 0;
    modified = 1;
    ensure_vis();
}

/* ---------------- key handling ---------------- */
static void to_select(void)
{
    if (mode == M_NORMAL) {
        mode = M_SELECT;
        sel = 1;
        arow = row;
        acol = col;
        linewise = 0;
    } else if (mode == M_SELECT) {
        mode = M_NORMAL;
        sel = 0;
        linewise = 0;
    }
    msg[0] = 0;
}

static void select_line(void)
{
    if (mode == M_NORMAL) {
        mode = M_SELECT;
        sel = 1;
        linewise = 1;
        arow = row;
        acol = 0;
    } else if (mode == M_SELECT && linewise) {
        /* extend one line down, like Helix x */
        if (row < nlines - 1) {
            row++;
            col = lines[row].len;
            ensure_vis();
            return;
        }
    } else if (mode == M_SELECT) {
        linewise = 1;
        arow = row;
        acol = 0;
    }
    col = lines[row].len;
    ensure_vis();
}

/* normal/select-mode key. returns 1 to quit. */
static int normal_key(char *buf, int len)
{
    int r = rep();
    (void)r;

    if (awaiting == 1) {
        awaiting = 0;
        if (len > 0)
            m_find_cur(await_find_dir, await_find_till, buf, len);
        cnt = 0;
        pend_g = 0;
        pend_m = 0;
        return 0;
    }
    if (awaiting == 2) {
        awaiting = 0;
        if (len > 0)
            op_replace(buf, len);
        cnt = 0;
        pend_g = 0;
        pend_m = 0;
        return 0;
    }

    if (pend_m && len == 1) {
        pend_m = 0;
        if (buf[0] == 'm') {
            m_match();
            cnt = 0;
            return 0;
        }
        snprintf(msg, sizeof msg, "no such match key");
        cnt = 0;
        return 0;
    }

    if (len == 1 && !pend_g && !pend_m) {
        char ch = buf[0];
        if (ch >= '0' && ch <= '9') {
            if (cnt == 0 && ch == '0') {
                col = 0;
                ensure_vis();
            } else {
                cnt = cnt * 10 + (ch - '0');
                if (cnt > 10000)
                    cnt = 10000;
            }
            return 0;
        }
    }

    if (pend_g && len == 1) {
        pend_g = 0;
        if (buf[0] == 'g') {
            row = cnt ? cnt - 1 : 0;
            if (row >= nlines)
                row = nlines - 1;
            col = 0;
            while (col < lines[row].len &&
                    (lines[row].s[col] == ' ' ||
                     lines[row].s[col] == '\t'))
                col++;
            cnt = 0;
            ensure_vis();
            return 0;
        }
        if (buf[0] == 'e') {
            row = cnt ? cnt - 1 : nlines - 1;
            if (row >= nlines)
                row = nlines - 1;
            col = 0;
            while (col < lines[row].len &&
                    (lines[row].s[col] == ' ' ||
                     lines[row].s[col] == '\t'))
                col++;
            cnt = 0;
            ensure_vis();
            return 0;
        }
        /* fall through otherwise */
    }

    if (len == 1) {
        switch (buf[0]) {
        case 'h': m_left(); break;
        case 'j': m_down(); break;
        case 'k': m_up(); break;
        case 'l': m_right(); break;
        case 'w': m_w(0); break;
        case 'W': m_w(1); break;
        case 'e': m_e(0); break;
        case 'E': m_e(1); break;
        case 'b': m_b(0); break;
        case 'B': m_b(1); break;
        case '0': col = 0; ensure_vis(); break;
        case '^': {
            int i = 0;
            while (i < lines[row].len &&
                    (lines[row].s[i] == ' ' || lines[row].s[i] == '\t'))
                i++;
            col = i;
            ensure_vis();
            break;
        }
        case '$':
            col = lines[row].len;
            ensure_vis();
            break;
        case 'G':
            row = cnt ? cnt - 1 : nlines - 1;
            if (row >= nlines)
                row = nlines - 1;
            if (row < 0)
                row = 0;
            col = 0;
            while (col < lines[row].len &&
                    (lines[row].s[col] == ' ' ||
                     lines[row].s[col] == '\t'))
                col++;
            cnt = 0;
            ensure_vis();
            break;
        case 'g': pend_g = 1; return 0;
        case 'f': awaiting = 1; await_find_dir = 1; await_find_till = 0;
            return 0;
        case 'F': awaiting = 1; await_find_dir = -1; await_find_till = 0;
            return 0;
        case 't': awaiting = 1; await_find_dir = 1; await_find_till = 1;
            return 0;
        case 'T': awaiting = 1; await_find_dir = -1; await_find_till = 1;
            return 0;
        case ';':
            if (fvalid)
                m_find_mem(fdir, ftill);
            else {
                /* Helix ; = collapse onto cursor */
                sel = 0;
                linewise = 0;
                if (mode == M_SELECT)
                    mode = M_NORMAL;
            }
            break;
        case ',':
            if (fvalid)
                m_find_mem(-fdir, ftill);
            else {
                /* Helix , = keep primary (single cursor: collapse) */
                sel = 0;
                linewise = 0;
                if (mode == M_SELECT)
                    mode = M_NORMAL;
            }
            break;
        case '%': select_all(); break;
        case 'm': pend_m = 1; return 0;
        case '/':
            prompt = '/';
            plen = 0;
            pbuf[0] = 0;
            break;
        case 'n': do_search(1); break;
        case 'N': do_search(-1); break;
        case 'v': to_select(); break;
        case 'x': select_line(); break;
        case 'X': extend_to_line_bounds(); break;
        case 'C': copy_selection_next_line(); break;
        case 'R': replace_with_yanked(); break;
        case 'd': op_delete(); break;
        case 'c':
            op_delete();
            mode = M_INSERT;
            msg[0] = 0;
            break;
        case 'y': op_yank(); break;
        case 'Y': yank_line(); break;
        case 'p': op_paste(1); break;
        case 'P': op_paste(0); break;
        case 'r': awaiting = 2; return 0;
        case 'u': do_undo(); break;
        case 'J': op_join(); break;
        case '>': op_indent(1); break;
        case '<': op_indent(-1); break;
        case '~': op_case(); break;
        case 'i': insert_at(row, col); break;
        case 'a': insert_at(row, step_next(&lines[row], col)); break;
        case 'I': insert_at(row, 0); break;
        case 'A': insert_at(row, lines[row].len); break;
        case 'o': open_line(1); break;
        case 'O': open_line(0); break;
        case ':':
            prompt = ':';
            plen = 0;
            pbuf[0] = 0;
            break;
        default:
            snprintf(msg, sizeof msg, "no such key");
            break;
        }
        cnt = 0;
        return 0;
    }
    cnt = 0;
    return 0;
}

static int handle_key(XKeyEvent *ev)
{
    char buf[32];
    KeySym k;
    int len = XLookupString(ev, buf, (int)sizeof(buf) - 1, &k, NULL);
    int ctrl = (ev->state & ControlMask) != 0;

    msg[0] = 0;

    /* prompt mode */
    if (prompt) {
        if (k == XK_Escape) {
            prompt = 0;
        } else if (k == XK_Return || k == XK_KP_Enter) {
            int p = prompt;
            char cmd[512];
            prompt = 0;
            memcpy(cmd, pbuf, (size_t)plen + 1);
            if (p == ':') {
                memcpy(pbuf, cmd, (size_t)plen + 1);
                return cmd_exec();
            }
            snprintf(query, sizeof query, "%s", cmd);
            if (query[0])
                do_search(1);
        } else if (k == XK_BackSpace) {
            if (plen > 0) {
                int i = plen - 1;
                while (i > 0 &&
                        ((unsigned char)pbuf[i] & 0xC0) == 0x80)
                    i--;
                plen = i;
                pbuf[plen] = 0;
            }
        } else if (len > 0 && !ctrl && (unsigned char)buf[0] >= 32) {
            if (plen + len < (int)sizeof(pbuf) - 1) {
                memcpy(pbuf + plen, buf, (size_t)len);
                plen += len;
                pbuf[plen] = 0;
            }
        }
        return 0;
    }

    /* ctrl keys */
    if (ctrl) {
        char ch = 0;
        if (k >= XK_a && k <= XK_z)
            ch = (char)k;
        else if (k >= XK_A && k <= XK_Z)
            ch = (char)(k - XK_A + 'a');
        else if (len == 1 && buf[0] >= 1 && buf[0] <= 26)
            ch = (char)('a' + buf[0] - 1);
        switch (ch) {
        case 'u': {
            int h = rows_vis() / 2;
            row -= h;
            if (row < 0)
                row = 0;
            clamp();
            ensure_vis();
            return 0;
        }
        case 'd': {
            int h = rows_vis() / 2;
            row += h;
            if (row >= nlines)
                row = nlines - 1;
            clamp();
            ensure_vis();
            return 0;
        }
        case 'f':
            row += rows_vis() - 1;
            if (row >= nlines)
                row = nlines - 1;
            clamp();
            ensure_vis();
            return 0;
        case 'b':
            row -= rows_vis() - 1;
            if (row < 0)
                row = 0;
            clamp();
            ensure_vis();
            return 0;
        case 'r': do_redo(); return 0;
        case 's':
            if (filename[0])
                file_save(filename);
            else
                snprintf(msg, sizeof msg, "no file name (:w file)");
            return 0;
        }
        return 0;
    }

    if (k == XK_Escape) {
        if (mode == M_INSERT) {
            mode = M_NORMAL;
            if (col > 0)
                col = step_prev(&lines[row], col);
            ensure_vis();
        } else if (mode == M_SELECT) {
            mode = M_NORMAL;
            sel = 0;
            linewise = 0;
        }
        awaiting = 0;
        pend_g = 0;
        pend_m = 0;
        cnt = 0;
        return 0;
    }

    /* navigation keys work in every mode */
    switch (k) {
    case XK_Left:
        if (mode == M_INSERT) {
            if (!pos_ret(&row, &col))
                ;
            ensure_vis();
        } else
            m_left();
        return 0;
    case XK_Right:
        if (mode == M_INSERT) {
            if (!pos_adv(&row, &col))
                ;
            ensure_vis();
        } else
            m_right();
        return 0;
    case XK_Up:
        if (mode == M_INSERT) {
            if (row > 0)
                row--;
            clamp();
            ensure_vis();
        } else
            m_up();
        return 0;
    case XK_Down:
        if (mode == M_INSERT) {
            if (row + 1 < nlines)
                row++;
            clamp();
            ensure_vis();
        } else
            m_down();
        return 0;
    case XK_Home:
        col = 0;
        ensure_vis();
        return 0;
    case XK_End:
        col = lines[row].len;
        ensure_vis();
        return 0;
    case XK_Page_Up:
        row -= rows_vis() - 1;
        if (row < 0)
            row = 0;
        clamp();
        ensure_vis();
        return 0;
    case XK_Page_Down:
        row += rows_vis() - 1;
        if (row >= nlines)
            row = nlines - 1;
        clamp();
        ensure_vis();
        return 0;
    default:
        break;
    }

    /* insert mode text */
    if (mode == M_INSERT) {
        if (k == XK_Return || k == XK_KP_Enter) {
            Line nl;
            Line *l = &lines[row];
            push_undo();
            nl.cap = l->len - col + 16;
            nl.len = l->len - col;
            nl.s = malloc((size_t)nl.cap);
            memcpy(nl.s, l->s + col, (size_t)nl.len + 1);
            l->len = col;
            l->s[col] = 0;
            lines_reserve(nlines + 1);
            memmove(lines + row + 2, lines + row + 1,
                sizeof(Line) * (size_t)(nlines - row - 1));
            lines[row + 1] = nl;
            nlines++;
            row++;
            col = 0;
            modified = 1;
            ensure_vis();
            return 0;
        }
        if (k == XK_BackSpace) {
            Line *l = &lines[row];
            if (col > 0) {
                int p = step_prev(l, col);
                line_delete(l, p, col - p);
                col = p;
                modified = 1;
            } else if (row > 0) {
                int pr = row - 1;
                col = lines[pr].len;
                line_insert(&lines[pr], col, l->s, l->len);
                free(l->s);
                memmove(lines + row, lines + row + 1,
                    sizeof(Line) * (size_t)(nlines - row - 1));
                nlines--;
                row = pr;
                modified = 1;
            }
            clamp();
            ensure_vis();
            return 0;
        }
        if (k == XK_Delete) {
            Line *l = &lines[row];
            if (col < l->len) {
                line_delete(l, col, step_next(l, col) - col);
                modified = 1;
            } else if (row + 1 < nlines) {
                line_insert(l, col, lines[row + 1].s,
                    lines[row + 1].len);
                free(lines[row + 1].s);
                memmove(lines + row + 1, lines + row + 2,
                    sizeof(Line) * (size_t)(nlines - row - 2));
                nlines--;
                modified = 1;
            }
            ensure_vis();
            return 0;
        }
        if (k == XK_Tab) {
            line_insert(&lines[row], col, "\t", 1);
            col++;
            modified = 1;
            ensure_vis();
            return 0;
        }
        if (len > 0 && (unsigned char)buf[0] >= 32) {
            buf[len] = 0;
            line_insert(&lines[row], col, buf, len);
            col += len;
            modified = 1;
            ensure_vis();
        }
        return 0;
    }

    /* normal / select */
    if (len == 1 && buf[0] == 'U') {
        do_redo();
        cnt = 0;
        return 0;
    }
    return normal_key(buf, len);
}

/* ---------------- main ---------------- */
int main(int argc, char **argv)
{
    XEvent ev;
    XSetWindowAttributes at;
    XSizeHints *hint;
    char *files[256];
    int nf = 0;

    setlocale(LC_ALL, "");

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("FearlessText %s - tiny modal editor (Helix-style keys)\n"
                "usage: ft [file...]\n\n"
                "modes: NORMAL, INSERT, SELECT (v). "
                "i/a/I/A/o/O enter insert, Esc goes back.\n"
                "move: h j k l w W e E b B 0 ^ $ gg ge G fFtT ; , / n N\n"
                "select: v select, x line, X to bounds, %% all, mm match\n"
                "act: d delete, c change, y yank, C copy below, "
                "R replace w/ yank\n"
                "p/P paste, r replace, u undo, U redo, J join, "
                ">/< indent, ~ case\n"
                                ":w :q :q! :wq :12 goto line, :e file opens buffer, "
                ":set number/:set nonumber, :bn :bp switch buffer, "
                "Ctrl-S save, Ctrl-R redo\n",
                VERSION);
            return 0;
        }
        if (!strcmp(argv[i], "--version")) {
            printf("FearlessText %s\n", VERSION);
            return 0;
        }
        if (argv[i][0] == '-') {
            fprintf(stderr, "ft: unknown flag %s\n", argv[i]);
            return 1;
        }
        if (nf < 256)
            files[nf++] = argv[i];
    }

    dpy = XOpenDisplay(NULL);
    if (!dpy)
        die("cannot open display (set DISPLAY)");
    scr = DefaultScreen(dpy);

    font = XftFontOpenName(dpy, scr, "monospace:size=11");
    if (!font)
        font = XftFontOpenName(dpy, scr, "fixed");
    if (!font)
        die("cannot open a monospace font");
    font_ok = 1;
    cell_w = font->max_advance_width;
    if (cell_w <= 0)
        cell_w = 8;
    t_ascent = font->ascent;
    t_descent = font->descent;
    line_h = t_ascent + t_descent + 4;

    xcolor(&c_bg, "#282c34");
    xcolor(&c_fg, "#abb2bf");
    xcolor(&c_dim, "#5c6370");
    xcolor(&c_selbg, "#3e4451");
    xcolor(&c_gutter, "#4b5263");
    xcolor(&c_normal, "#61afef");
    xcolor(&c_insert, "#98c379");
    xcolor(&c_select, "#c678dd");

    at.background_pixel = c_bg.pixel;
    at.event_mask = ExposureMask | KeyPressMask | StructureNotifyMask |
        ButtonPressMask;
    win = XCreateWindow(dpy, RootWindow(dpy, scr), 0, 0, (unsigned)WW,
        (unsigned)WH, 0, DefaultDepth(dpy, scr), InputOutput,
        DefaultVisual(dpy, scr),
        CWBackPixel | CWEventMask, &at);
    XStoreName(dpy, win, "FearlessText");
    hint = XAllocSizeHints();
    hint->flags = PSize;
    hint->width = WW;
    hint->height = WH;
    XSetWMNormalHints(dpy, win, hint);
    XFree(hint);
    wm_del = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, win, &wm_del, 1);
    XMapWindow(dpy, win);

    gc = XCreateGC(dpy, win, 0, NULL);
    draw = XftDrawCreate(dpy, win, DefaultVisual(dpy, scr),
        DefaultColormap(dpy, scr));
    if (!draw)
        die("cannot create Xft draw");

    bufs_reserve(1);
    nbufs = 1;
    cur = 0;
    memset(&bufs[0], 0, sizeof bufs[0]);
    if (nf) {
        for (int i = 0; i < nf; i++) {
            if (i)
                buf_new_buffer();
            file_load(files[i]);
        }
    } else {
        buf_new();
        filename[0] = 0;
    }
    buf_save();
    set_title();

    for (;;) {
        XNextEvent(dpy, &ev);
        if (ev.type == Expose && ev.xexpose.count == 0) {
            redraw();
        } else if (ev.type == ConfigureNotify) {
            WW = ev.xconfigure.width;
            WH = ev.xconfigure.height;
            ensure_vis();
            redraw();
        } else if (ev.type == KeyPress) {
            if (handle_key(&ev.xkey))
                break;
            redraw();
        } else if (ev.type == ButtonPress) {
            if (ev.xbutton.button == Button1 && !prompt &&
                    ev.xbutton.y < tab_h() && nbufs > 1) {
                int i;
                for (i = 0; i < tab_n; i++) {
                    if (ev.xbutton.x < tab_xs[i + 1]) {
                        buf_goto(i);
                        break;
                    }
                }
                redraw();
            } else if (ev.xbutton.button == Button1 && !prompt) {
                int r = top + (ev.xbutton.y - tab_h()) / line_h;
                if (r >= nlines)
                    r = nlines - 1;
                if (r < 0)
                    r = 0;
                row = r;
                col = snap_col(&lines[row],
                    col_from_x(&lines[row], ev.xbutton.x));
                if (mode == M_SELECT) {
                    /* keep anchor, move live end */
                } else {
                    sel = 0;
                    linewise = 0;
                }
                ensure_vis();
                redraw();
            } else if (ev.xbutton.button == Button4) {
                top -= 3;
                if (top < 0)
                    top = 0;
                redraw();
            } else if (ev.xbutton.button == Button5) {
                top += 3;
                redraw();
            }
        } else if (ev.type == ClientMessage) {
            if ((Atom)ev.xclient.data.l[0] == wm_del &&
                    try_quit(0))
                break;
        }
    }

    XftDrawDestroy(draw);
    XFreeGC(dpy, gc);
    XCloseDisplay(dpy);
    return 0;
}
