/* VT parser + screen model + pty. */
#include "asterm.h"
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

/* ------------------------------------------------------------------ lines */
static void line_fit(Line *l, int cols) {
    if (l->cols >= cols) return;
    l->c = xrealloc(l->c, cols * sizeof(Cell));
    memset(l->c + l->cols, 0, (cols - l->cols) * sizeof(Cell));
    l->cols = cols;
}
static Line *line_new(int cols) {
    Line *l = xcalloc(1, sizeof *l);
    line_fit(l, cols);
    l->dirty = 1;
    return l;
}
static void line_free(Line *l) {
    if (!l) return;
    free(l->c);
    free(l->sg);
    free(l);
}
static void line_clear(Line *l, int from, int to, uint32_t bg) {
    to = MIN(to, l->cols);
    for (int i = MAX(from, 0); i < to; i++) l->c[i] = (Cell){.bg = bg};
    l->dirty = 1;
}

static Line **lines_new(int rows, int cols) {
    Line **ls = xcalloc(rows, sizeof(Line *));
    for (int i = 0; i < rows; i++) ls[i] = line_new(cols);
    return ls;
}

/* ------------------------------------------------------------------ helpers */
void term_reset_colors(Term *t) {
    for (int i = 0; i < 16; i++) t->pal[i] = cfg.palette[i];
    static const uint8_t steps[6] = {0, 95, 135, 175, 215, 255};
    for (int i = 0; i < 216; i++)
        t->pal[16 + i] = 0xFF000000u | steps[i / 36] << 16 | steps[i / 6 % 6] << 8 | steps[i % 6];
    for (int i = 0; i < 24; i++) {
        uint32_t v = 8 + i * 10;
        t->pal[232 + i] = 0xFF000000u | v << 16 | v << 8 | v;
    }
    t->dfg = cfg.fg;
    t->dbg = cfg.bg;
    t->dcur = cfg.cursor;
}

uint32_t term_color(Term *t, uint32_t c, bool fg, uint16_t attr) {
    switch (C_KIND(c)) {
    case 1: {
        uint32_t i = c & 0xFF;
        if (fg && (attr & A_BOLD) && cfg.bold_is_bright && i < 8) i += 8;
        return t->pal[i];
    }
    case 2: return 0xFF000000u | (c & 0xFFFFFF);
    default: return fg ? t->dfg : t->dbg;
    }
}

static void mark_all(Term *t) {
    for (int i = 0; i < t->rows; i++) t->scr[i]->dirty = 1;
    t->dirty = true;
}

void term_write(Term *t, const char *s, size_t n) {
    if (t->exited) return;
    if (t->wlen + n > t->wcap) {
        t->wcap = MAX(t->wcap * 2, t->wlen + n + 256);
        t->wbuf = xrealloc(t->wbuf, t->wcap);
    }
    memcpy(t->wbuf + t->wlen, s, n);
    t->wlen += n;
    term_flush(t);
}

void term_flush(Term *t) {
    while (t->wlen) {
        ssize_t w = write(t->fd, t->wbuf, t->wlen);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            if (w < 0 && errno != EAGAIN) t->wlen = 0;
            return;
        }
        memmove(t->wbuf, t->wbuf + w, t->wlen - w);
        t->wlen -= w;
    }
}

static void respond(Term *t, const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    term_write(t, b, MIN(n, (int)sizeof b - 1));
}

/* ------------------------------------------------------------------ scrolling */
static Line *sb_push(Term *t, Line *l) {
    if (t->sb_cap <= 0) return l;
    if (t->sb_len < t->sb_cap) {
        t->sb[(t->sb_head + t->sb_len) % t->sb_cap] = l;
        t->sb_len++;
        return NULL;
    }
    Line *old = t->sb[t->sb_head];
    t->sb[t->sb_head] = l;
    t->sb_head = (t->sb_head + 1) % t->sb_cap;
    return old;
}

static void scroll_up(Term *t, int top, int bot, int n) {
    n = MIN(n, bot - top + 1);
    if (n <= 0) return;
    bool to_sb = top == 0 && !t->altscreen;
    for (int i = 0; i < n; i++) {
        Line *l = t->scr[top];
        if (to_sb) {
            l->dirty = 1;
            Line *ev = sb_push(t, l);
            l = ev ? ev : line_new(t->cols);
            t->scrolled++;
        }
        memmove(&t->scr[top], &t->scr[top + 1], (bot - top) * sizeof(Line *));
        line_fit(l, t->cols);
        line_clear(l, 0, l->cols, t->c.pen.bg);
        l->wrapped = 0;
        t->scr[bot] = l;
    }
    if (to_sb && t->view) t->view = MIN(t->view + n, t->sb_len);
    if (t->altscreen && top == 0 && bot == t->rows - 1) gfx_scroll(t, n);
    for (int i = top; i <= bot; i++) t->scr[i]->dirty = 1;
    t->dirty = true;
}

static void scroll_down(Term *t, int top, int bot, int n) {
    n = MIN(n, bot - top + 1);
    for (int i = 0; i < n; i++) {
        Line *l = t->scr[bot];
        memmove(&t->scr[top + 1], &t->scr[top], (bot - top) * sizeof(Line *));
        line_clear(l, 0, l->cols, t->c.pen.bg);
        l->wrapped = 0;
        t->scr[top] = l;
    }
    for (int i = top; i <= bot; i++) t->scr[i]->dirty = 1;
    t->dirty = true;
}

void term_scroll_view(Term *t, int delta) {
    if (t->altscreen) return;
    int v = CLAMP(t->view + delta, 0, t->sb_len);
    if (v != t->view) { t->view = v; t->dirty = true; }
}

int64_t term_abs_top(Term *t) { return t->scrolled - t->sb_len; }

Line *term_line_abs(Term *t, int64_t abs) {
    if (abs >= t->scrolled) {
        int64_t r = abs - t->scrolled;
        return r < t->rows ? t->scr[r] : NULL;
    }
    if (t->altscreen) return NULL;
    int64_t i = abs - (t->scrolled - t->sb_len);
    if (i < 0) return NULL;
    return t->sb[(t->sb_head + i) % t->sb_cap];
}

/* ------------------------------------------------------------------ cursor ops */
static void move_to(Term *t, int x, int y) {
    int top = 0, bot = t->rows - 1;
    if (t->c.origin) { top = t->top; bot = t->bot; y += t->top; }
    t->c.x = CLAMP(x, 0, t->cols - 1);
    t->c.y = CLAMP(y, top, bot);
    t->c.wrapnext = false;
}

static void newline(Term *t, bool cr) {
    if (t->c.y == t->bot) scroll_up(t, t->top, t->bot, 1);
    else if (t->c.y < t->rows - 1) t->c.y++;
    if (cr) t->c.x = 0;
    t->c.wrapnext = false;
}

static Cell blank(Term *t) { return (Cell){.bg = t->c.pen.bg}; }

static void erase_display(Term *t, int mode) {
    int y = t->c.y, x = t->c.x;
    Cell b = blank(t);
    if (mode == 0) {
        line_clear(t->scr[y], x, t->cols, b.bg);
        for (int i = y + 1; i < t->rows; i++) line_clear(t->scr[i], 0, t->cols, b.bg);
        gfx_clear_screen(t, t->altscreen, t->scrolled + y + 1, t->scrolled + t->rows);
    } else if (mode == 1) {
        for (int i = 0; i < y; i++) line_clear(t->scr[i], 0, t->cols, b.bg);
        line_clear(t->scr[y], 0, x + 1, b.bg);
        gfx_clear_screen(t, t->altscreen, t->scrolled, t->scrolled + y);
    } else if (mode == 2) {
        for (int i = 0; i < t->rows; i++) { line_clear(t->scr[i], 0, t->cols, b.bg); t->scr[i]->wrapped = 0; }
        gfx_clear_screen(t, t->altscreen, t->scrolled, t->scrolled + t->rows);
    } else if (mode == 3 && !t->altscreen) {
        for (int i = 0; i < t->sb_len; i++) line_free(t->sb[(t->sb_head + i) % t->sb_cap]);
        gfx_clear_screen(t, false, INT64_MIN, t->scrolled);
        t->sb_len = 0;
        t->sb_head = 0;
        t->view = 0;
    }
    t->dirty = true;
}

static void insert_chars(Term *t, int n) {
    Line *l = t->scr[t->c.y];
    int x = t->c.x;
    n = MIN(n, t->cols - x);
    memmove(&l->c[x + n], &l->c[x], (t->cols - x - n) * sizeof(Cell));
    line_clear(l, x, x + n, t->c.pen.bg);
}
static void delete_chars(Term *t, int n) {
    Line *l = t->scr[t->c.y];
    int x = t->c.x;
    n = MIN(n, t->cols - x);
    memmove(&l->c[x], &l->c[x + n], (t->cols - x - n) * sizeof(Cell));
    line_clear(l, t->cols - n, t->cols, t->c.pen.bg);
}

static void swap_screen(Term *t, bool alt) {
    if (alt == t->altscreen) return;
    t->altscreen = alt;
    t->scr = alt ? t->alt : t->main;
    t->view = 0;
    mark_all(t);
}

static void save_cursor(Term *t) {
    if (t->altscreen) t->saved_alt = t->c; else t->saved_main = t->c;
}
static void restore_cursor(Term *t) {
    t->c = t->altscreen ? t->saved_alt : t->saved_main;
    t->c.x = MIN(t->c.x, t->cols - 1);
    t->c.y = MIN(t->c.y, t->rows - 1);
}

static void reset(Term *t) {
    memset(&t->c, 0, sizeof t->c);
    t->saved_main = t->saved_alt = t->c;
    t->top = 0;
    t->bot = t->rows - 1;
    t->modes = M_AWM | M_SHOWCUR | M_ALTSCROLL;
    t->mouse_mode = 0;
    t->mouse_sgr = false;
    t->cursor_style = 0;
    t->kbd_sp = 0;
    t->kbd[0] = 0;
    for (int i = 0; i < t->cols; i++) t->tabs[i] = i % 8 == 0;
    term_reset_colors(t);
    swap_screen(t, false);
    for (int i = 0; i < t->rows; i++) line_clear(t->main[i], 0, t->main[i]->cols, 0);
    for (int i = 0; i < t->rows; i++) line_clear(t->alt[i], 0, t->alt[i]->cols, 0);
    mark_all(t);
}

/* ------------------------------------------------------------------ printing */
static const uint16_t dec_graphics[32] = { /* 0x5f..0x7e */
    0x00a0, 0x25c6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0x00b0, 0x00b1, 0x2424, 0x240b, 0x2518,
    0x2510, 0x250c, 0x2514, 0x253c, 0x23ba, 0x23bb, 0x2500, 0x23bc, 0x23bd, 0x251c, 0x2524, 0x2534,
    0x252c, 0x2502, 0x2264, 0x2265, 0x03c0, 0x2260, 0x00a3, 0x00b7};

static void put_char(Term *t, uint32_t cp) {
    int cs = t->c.gl ? t->c.g1 : t->c.g0;
    if (cs == 1 && cp >= 0x5f && cp <= 0x7e) cp = dec_graphics[cp - 0x5f];
    int w = cp < 0x7f ? 1 : cwidth(cp);
    if (w == 0) { /* combining: attach to previous cell */
        int x = t->c.wrapnext ? t->c.x : t->c.x - 1;
        if (x >= 0) {
            Line *l = t->scr[t->c.y];
            if (x > 0 && (l->c[x].attr & A_WCONT)) x--;
            if (!l->c[x].cc) l->c[x].cc = cp;
            l->dirty = 1;
            t->dirty = true;
        }
        return;
    }
    if (t->c.wrapnext) {
        if (t->modes & M_AWM) {
            t->scr[t->c.y]->wrapped = 1;
            newline(t, true);
        }
        t->c.wrapnext = false;
    }
    if (w == 2 && t->c.x == t->cols - 1) {
        if (t->modes & M_AWM) {
            t->scr[t->c.y]->c[t->c.x] = blank(t);
            t->scr[t->c.y]->wrapped = 1;
            newline(t, true);
        } else return;
    }
    if (t->modes & M_INSERT) insert_chars(t, w);
    Line *l = t->scr[t->c.y];
    Cell *c = &l->c[t->c.x];
    /* overwriting half of a wide char: clean the other half */
    if (c->attr & A_WCONT && t->c.x > 0) l->c[t->c.x - 1] = blank(t);
    if (c->attr & A_WIDE && t->c.x + 1 < t->cols) l->c[t->c.x + 1] = blank(t);
    *c = t->c.pen;
    c->ch = cp;
    c->cc = 0;
    c->attr &= ~(A_WIDE | A_WCONT);
    if (w == 2) {
        c->attr |= A_WIDE;
        Cell *n = &l->c[t->c.x + 1];
        if (n->attr & A_WIDE && t->c.x + 2 < t->cols) l->c[t->c.x + 2] = blank(t);
        *n = t->c.pen;
        n->ch = 0;
        n->attr = (n->attr & ~A_WIDE) | A_WCONT;
    }
    l->dirty = 1;
    t->dirty = true;
    t->lastch = cp;
    if (t->c.x + w >= t->cols) {
        t->c.x = t->cols - 1;
        t->c.wrapnext = true;
    } else t->c.x += w;
}

/* ------------------------------------------------------------------ SGR */
static int sgr_color(Term *t, int i, uint32_t *out) {
    /* 38;5;n  38;2;r;g;b  38:2::r:g:b  38:2:r:g:b */
    if (i + 1 >= t->npar) return i;
    int kind = t->par[i + 1];
    if (kind == 5 && i + 2 < t->npar) { *out = C_IDX(t->par[i + 2] & 255); return i + 2; }
    if (kind == 2) {
        bool colon = t->sub >> (i + 1) & 1;
        int base = i + 2;
        /* colon form may have a colorspace id: 38:2:cs:r:g:b */
        if (colon && i + 5 < t->npar && (t->sub >> (i + 5) & 1)) base = i + 3;
        if (base + 2 < t->npar) {
            *out = C_RGB(t->par[base] & 255, t->par[base + 1] & 255, t->par[base + 2] & 255);
            return base + 2;
        }
    }
    return t->npar;
}

static void sgr(Term *t) {
    Cell *p = &t->c.pen;
    if (t->npar == 0) { t->npar = 1; t->par[0] = 0; }
    for (int i = 0; i < t->npar; i++) {
        int v = t->par[i];
        switch (v) {
        case 0: p->attr = 0; p->fg = p->bg = p->ul = 0; break;
        case 1: p->attr |= A_BOLD; break;
        case 2: p->attr |= A_DIM; break;
        case 3: p->attr |= A_ITALIC; break;
        case 4: {
            int style = 1;
            if (i + 1 < t->npar && (t->sub >> (i + 1) & 1)) style = t->par[++i];
            p->attr = (p->attr & ~A_UL_MASK) | (CLAMP(style, 0, 5) << A_UL_SHIFT);
            break;
        }
        case 5: case 6: p->attr |= A_BLINK; break;
        case 7: p->attr |= A_REVERSE; break;
        case 8: p->attr |= A_INVIS; break;
        case 9: p->attr |= A_STRIKE; break;
        case 21: p->attr = (p->attr & ~A_UL_MASK) | (2 << A_UL_SHIFT); break;
        case 22: p->attr &= ~(A_BOLD | A_DIM); break;
        case 23: p->attr &= ~A_ITALIC; break;
        case 24: p->attr &= ~A_UL_MASK; break;
        case 25: p->attr &= ~A_BLINK; break;
        case 27: p->attr &= ~A_REVERSE; break;
        case 28: p->attr &= ~A_INVIS; break;
        case 29: p->attr &= ~A_STRIKE; break;
        case 38: i = sgr_color(t, i, &p->fg); break;
        case 39: p->fg = 0; break;
        case 48: i = sgr_color(t, i, &p->bg); break;
        case 49: p->bg = 0; break;
        case 53: p->attr |= A_OVERLINE; break;
        case 55: p->attr &= ~A_OVERLINE; break;
        case 58: i = sgr_color(t, i, &p->ul); break;
        case 59: p->ul = 0; break;
        default:
            if (v >= 30 && v <= 37) p->fg = C_IDX(v - 30);
            else if (v >= 40 && v <= 47) p->bg = C_IDX(v - 40);
            else if (v >= 90 && v <= 97) p->fg = C_IDX(v - 90 + 8);
            else if (v >= 100 && v <= 107) p->bg = C_IDX(v - 100 + 8);
        }
    }
}

/* ------------------------------------------------------------------ modes */
static void set_mode(Term *t, bool priv, int m, bool on) {
#define FLAG(f) (on ? (t->modes |= (f)) : (t->modes &= ~(f)))
    if (!priv) {
        if (m == 4) FLAG(M_INSERT);
        else if (m == 20) FLAG(M_LNM);
        return;
    }
    switch (m) {
    case 1: FLAG(M_CKM); break;
    case 5: FLAG(M_REVERSE); mark_all(t); break;
    case 6: t->c.origin = on; move_to(t, 0, 0); break;
    case 7: FLAG(M_AWM); break;
    case 12: break;
    case 25: FLAG(M_SHOWCUR); t->dirty = true; break;
    case 9: case 1000: case 1002: case 1003: t->mouse_mode = on ? m : 0; break;
    case 1004: FLAG(M_FOCUS); break;
    case 1006: t->mouse_sgr = on; break;
    case 1007: FLAG(M_ALTSCROLL); break;
    case 47: case 1047:
        if (!on && t->altscreen) erase_display(t, 2);
        swap_screen(t, on);
        break;
    case 1048: on ? save_cursor(t) : restore_cursor(t); break;
    case 1049:
        if (on) {
            save_cursor(t);
            swap_screen(t, true);
            Cursor c = t->c;
            erase_display(t, 2);
            t->c = c;
        } else {
            swap_screen(t, false);
            restore_cursor(t);
        }
        break;
    case 2004: FLAG(M_BPASTE); break;
    case 2026:
        FLAG(M_SYNC);
        if (on) t->sync_start = now_ms(); else t->dirty = true;
        break;
    }
#undef FLAG
}

static int mode_state(Term *t, bool priv, int m) {
    if (!priv) return m == 4 ? (t->modes & M_INSERT ? 1 : 2) : m == 20 ? (t->modes & M_LNM ? 1 : 2) : 0;
    switch (m) {
    case 1: return t->modes & M_CKM ? 1 : 2;
    case 7: return t->modes & M_AWM ? 1 : 2;
    case 25: return t->modes & M_SHOWCUR ? 1 : 2;
    case 1000: case 1002: case 1003: return t->mouse_mode == m ? 1 : 2;
    case 1004: return t->modes & M_FOCUS ? 1 : 2;
    case 1006: return t->mouse_sgr ? 1 : 2;
    case 1049: case 47: case 1047: return t->altscreen ? 1 : 2;
    case 2004: return t->modes & M_BPASTE ? 1 : 2;
    case 2026: return t->modes & M_SYNC ? 1 : 2;
    }
    return 0;
}

/* ------------------------------------------------------------------ CSI */
#define P(i, d) (t->npar > (i) && t->par[i] ? t->par[i] : (d))

static void csi(Term *t, char f) {
    bool priv = t->priv == '?';
    char in = t->ninter ? t->inter[0] : 0;
    int n = P(0, 1);
    switch (f) {
    case '@': if (!in) insert_chars(t, n); break;
    case 'A': move_to(t, t->c.x, t->c.y - n - (t->c.origin ? t->top : 0)); break;
    case 'B': case 'e': move_to(t, t->c.x, t->c.y + n - (t->c.origin ? t->top : 0)); break;
    case 'C': case 'a': move_to(t, t->c.x + n, t->c.y - (t->c.origin ? t->top : 0)); break;
    case 'D': move_to(t, t->c.x - n, t->c.y - (t->c.origin ? t->top : 0)); break;
    case 'E': move_to(t, 0, t->c.y + n - (t->c.origin ? t->top : 0)); break;
    case 'F': move_to(t, 0, t->c.y - n - (t->c.origin ? t->top : 0)); break;
    case 'G': case '`': move_to(t, n - 1, t->c.y - (t->c.origin ? t->top : 0)); break;
    case 'H': case 'f': move_to(t, P(1, 1) - 1, P(0, 1) - 1); break;
    case 'I': while (n--) { int x = t->c.x + 1; while (x < t->cols - 1 && !t->tabs[x]) x++; t->c.x = MIN(x, t->cols - 1); } break;
    case 'Z': while (n--) { int x = t->c.x - 1; while (x > 0 && !t->tabs[x]) x--; t->c.x = MAX(x, 0); } break;
    case 'J': erase_display(t, P(0, 0)); break;
    case 'K': {
        Line *l = t->scr[t->c.y];
        int m = P(0, 0);
        if (m == 0) line_clear(l, t->c.x, t->cols, t->c.pen.bg);
        else if (m == 1) line_clear(l, 0, t->c.x + 1, t->c.pen.bg);
        else line_clear(l, 0, t->cols, t->c.pen.bg);
        t->dirty = true;
        break;
    }
    case 'L': if (t->c.y >= t->top && t->c.y <= t->bot) { scroll_down(t, t->c.y, t->bot, n); t->c.x = 0; } break;
    case 'M': if (t->c.y >= t->top && t->c.y <= t->bot) { scroll_up(t, t->c.y, t->bot, n); t->c.x = 0; } break;
    case 'P': delete_chars(t, n); t->dirty = true; break;
    case 'S': if (!priv) scroll_up(t, t->top, t->bot, n); break;
    case 'T': if (!priv && t->npar <= 1) scroll_down(t, t->top, t->bot, n); break;
    case 'X': line_clear(t->scr[t->c.y], t->c.x, t->c.x + n, t->c.pen.bg); t->dirty = true; break;
    case 'b': if (t->lastch) for (int i = 0; i < MIN(n, 65535); i++) put_char(t, t->lastch); break;
    case 'c':
        if (t->priv == '>') respond(t, "\033[>1;4000;29c");
        else if (!t->priv) respond(t, "\033[?62;22;52c");
        break;
    case 'd': move_to(t, t->c.x, n - 1); break;
    case 'g': if (P(0, 0) == 0) t->tabs[t->c.x] = 0; else if (P(0, 0) == 3) memset(t->tabs, 0, t->cols); break;
    case 'h': case 'l':
        for (int i = 0; i < MAX(t->npar, 1); i++) set_mode(t, priv, t->par[i], f == 'h');
        break;
    case 'm':
        if (t->priv == '>') break; /* XTMODKEYS */
        if (!t->priv) sgr(t);
        break;
    case 'n':
        if (P(0, 0) == 5) respond(t, "\033[0n");
        else if (P(0, 0) == 6) respond(t, "\033[%s%d;%dR", priv ? "?" : "", t->c.y + 1 - (t->c.origin ? t->top : 0), t->c.x + 1);
        break;
    case 'p':
        if (in == '!') reset(t);
        else if (in == '$') respond(t, "\033[%s%d;%d$y", priv ? "?" : "", P(0, 0), mode_state(t, priv, P(0, 0)));
        break;
    case 'q':
        if (in == ' ') { t->cursor_style = P(0, 0); t->dirty = true; }
        else if (t->priv == '>') respond(t, "\033P>|asterm(0.1)\033\\");
        break;
    case 'r':
        if (!priv) {
            int top = P(0, 1) - 1, bot = P(1, t->rows) - 1;
            if (top < bot && bot < t->rows) { t->top = top; t->bot = bot; move_to(t, 0, 0); }
        }
        break;
    case 's': if (!priv) save_cursor(t); break;
    case 'u':
        if (t->priv == '?') respond(t, "\033[?%du", t->kbd[t->kbd_sp]);
        else if (t->priv == '>') { if (t->kbd_sp < 15) t->kbd_sp++; t->kbd[t->kbd_sp] = P(0, 0) & 1; }
        else if (t->priv == '<') { t->kbd_sp = MAX(0, t->kbd_sp - n); }
        else if (t->priv == '=') {
            int fl = P(0, 0) & 1, m = P(1, 1);
            t->kbd[t->kbd_sp] = m == 1 ? fl : m == 2 ? (t->kbd[t->kbd_sp] | fl) : (t->kbd[t->kbd_sp] & ~fl);
        } else restore_cursor(t);
        break;
    case 't':
        if (P(0, 0) == 14) respond(t, "\033[4;%d;%dt", t->rows * t->ch, t->cols * t->cw);
        else if (P(0, 0) == 16) respond(t, "\033[6;%d;%dt", t->ch, t->cw);
        else if (P(0, 0) == 18) respond(t, "\033[8;%d;%dt", t->rows, t->cols);
        break;
    }
}

/* ------------------------------------------------------------------ OSC */
static int parse_xcolor(const char *s, uint32_t *out) {
    unsigned r, g, b;
    if (!strncmp(s, "rgb:", 4)) {
        char rs[5] = {0}, gs[5] = {0}, bs[5] = {0};
        if (sscanf(s + 4, "%4[0-9a-fA-F]/%4[0-9a-fA-F]/%4[0-9a-fA-F]", rs, gs, bs) != 3) return 0;
        r = strtoul(rs, 0, 16); g = strtoul(gs, 0, 16); b = strtoul(bs, 0, 16);
        int sh = (int)strlen(rs) * 4 - 8;
        if (sh > 0) { r >>= sh; g >>= sh; b >>= sh; }
        else if (sh < 0) { r *= 17; g *= 17; b *= 17; }
    } else if (s[0] == '#' && strlen(s) == 7) {
        unsigned v = strtoul(s + 1, 0, 16);
        r = v >> 16; g = v >> 8 & 255; b = v & 255;
    } else return 0;
    *out = 0xFF000000u | (r & 255) << 16 | (g & 255) << 8 | (b & 255);
    return 1;
}

static void report_color(Term *t, const char *pre, uint32_t c) {
    unsigned r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255;
    respond(t, "\033]%s;rgb:%04x/%04x/%04x\033\\", pre, r * 257, g * 257, b * 257);
}

static size_t b64dec(const char *in, uint8_t *out) {
    static int8_t tbl[256];
    if (!tbl['B']) {
        memset(tbl, -1, sizeof tbl);
        for (int i = 0; i < 64; i++) tbl[(uint8_t)"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[i]] = i;
    }
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    for (; *in; in++) {
        int v = tbl[(uint8_t)*in];
        if (v < 0) continue;
        acc = acc << 6 | v;
        bits += 6;
        if (bits >= 8) { bits -= 8; out[n++] = acc >> bits; }
    }
    return n;
}

static void osc(Term *t) {
    char *s = t->s;
    s[t->slen] = 0;
    char *arg = strchr(s, ';');
    int cmd = atoi(s);
    if (arg) arg++; else arg = s + t->slen;
    switch (cmd) {
    case 0: case 2:
        snprintf(t->title, sizeof t->title, "%s", arg);
        app_event(t, EV_TITLE, t->title, NULL);
        break;
    case 4: {
        while (arg && *arg) {
            int idx = atoi(arg);
            char *spec = strchr(arg, ';');
            if (!spec) break;
            spec++;
            char *next = strchr(spec, ';');
            if (next) *next++ = 0;
            if (idx >= 0 && idx < 256) {
                if (!strcmp(spec, "?")) { char pre[16]; snprintf(pre, sizeof pre, "4;%d", idx); report_color(t, pre, t->pal[idx]); }
                else parse_xcolor(spec, &t->pal[idx]);
            }
            arg = next;
        }
        mark_all(t);
        break;
    }
    case 7: {
        const char *p = arg;
        if (!strncmp(p, "file://", 7)) { p += 7; p = strchr(p, '/'); }
        if (p) {
            char *o = t->cwd;
            for (; *p && o < t->cwd + sizeof t->cwd - 1; p++) {
                if (*p == '%' && p[1] && p[2]) { *o++ = (char)strtol((char[3]){p[1], p[2], 0}, NULL, 16); p += 2; }
                else *o++ = *p;
            }
            *o = 0;
            app_event(t, EV_CWD, t->cwd, NULL);
        }
        break;
    }
    case 9:
        if (strncmp(arg, "4;", 2)) app_event(t, EV_NOTIFY, arg, "");
        break;
    case 10: case 11: case 12: {
        uint32_t *tgt = cmd == 10 ? &t->dfg : cmd == 11 ? &t->dbg : &t->dcur;
        char pre[4];
        snprintf(pre, sizeof pre, "%d", cmd);
        if (!strcmp(arg, "?")) report_color(t, pre, *tgt);
        else { parse_xcolor(arg, tgt); mark_all(t); }
        break;
    }
    case 52: {
        char *data = strchr(arg, ';');
        if (data && strcmp(data + 1, "?")) {
            uint8_t *dec = xmalloc(strlen(data) + 1);
            size_t n = b64dec(data + 1, dec);
            dec[n] = 0;
            app_event(t, EV_CLIPBOARD, (char *)dec, NULL);
            free(dec);
        }
        break;
    }
    case 99: {
        char *payload = strchr(arg, ';');
        if (payload) app_event(t, EV_NOTIFY, payload + 1, "");
        break;
    }
    case 104:
        if (!*arg) term_reset_colors(t);
        else for (char *p = arg; p && *p; p = strchr(p, ';') ? strchr(p, ';') + 1 : NULL) {
            int i = atoi(p);
            if (i >= 0 && i < 16) t->pal[i] = cfg.palette[i];
        }
        mark_all(t);
        break;
    case 110: t->dfg = cfg.fg; mark_all(t); break;
    case 111: t->dbg = cfg.bg; mark_all(t); break;
    case 112: t->dcur = cfg.cursor; mark_all(t); break;
    case 777:
        if (!strncmp(arg, "notify;", 7)) {
            char *title = arg + 7, *body = strchr(title, ';');
            if (body) *body++ = 0;
            app_event(t, EV_NOTIFY, title, body ? body : "");
        }
        break;
    case 7501: app_event(t, EV_AGENT, arg, NULL); break;
    case 7700: video_osc(t, arg); break;
    }
}

/* ------------------------------------------------------------------ ESC */
static void esc(Term *t, uint8_t b) {
    char in = t->ninter ? t->inter[0] : 0;
    if (in == '(' || in == ')') {
        int cs = b == '0' ? 1 : 0;
        if (in == '(') t->c.g0 = cs; else t->c.g1 = cs;
        return;
    }
    if (in == '#') {
        if (b == '8') /* DECALN */
            for (int y = 0; y < t->rows; y++) for (int x = 0; x < t->cols; x++) t->scr[y]->c[x] = (Cell){.ch = 'E'};
        mark_all(t);
        return;
    }
    if (in) return;
    switch (b) {
    case '7': save_cursor(t); break;
    case '8': restore_cursor(t); break;
    case 'D': newline(t, false); break;
    case 'E': newline(t, true); break;
    case 'H': t->tabs[t->c.x] = 1; break;
    case 'M':
        if (t->c.y == t->top) scroll_down(t, t->top, t->bot, 1);
        else if (t->c.y > 0) t->c.y--;
        t->c.wrapnext = false;
        break;
    case 'c': reset(t); erase_display(t, 2); break;
    case '=': t->modes |= M_KPAM; break;
    case '>': t->modes &= ~M_KPAM; break;
    }
}

static void control(Term *t, uint8_t b) {
    switch (b) {
    case 7: app_event(t, EV_BELL, NULL, NULL); break;
    case 8: if (t->c.x > 0) t->c.x--; t->c.wrapnext = false; break;
    case 9: { int x = t->c.x + 1; while (x < t->cols - 1 && !t->tabs[x]) x++; t->c.x = MIN(x, t->cols - 1); t->c.wrapnext = false; break; }
    case 10: case 11: case 12: newline(t, t->modes & M_LNM); break;
    case 13: t->c.x = 0; t->c.wrapnext = false; break;
    case 14: t->c.gl = 1; break;
    case 15: t->c.gl = 0; break;
    }
}

static void str_put(Term *t, uint8_t b) {
    if (t->slen + 2 > t->scap) {
        size_t lim = t->str_kind == STR_APC ? (64u << 20) : (1u << 20);
        if (t->scap >= lim) return;
        t->scap = MAX(t->scap * 2, 4096);
        t->s = xrealloc(t->s, t->scap);
    }
    t->s[t->slen++] = b;
}

static void str_end(Term *t) {
    if (t->ps == PS_OSC || t->ps == PS_OSC_ESC) osc(t);
    else if (t->str_kind == STR_APC && t->slen > 0 && t->s[0] == 'G') {
        t->s[t->slen] = 0;
        gfx_apc(t, t->s + 1, t->slen - 1);
    }
    t->slen = 0;
    if (t->scap > (1u << 20)) { free(t->s); t->s = NULL; t->scap = 0; }
    t->ps = PS_GROUND;
}

void term_feed(Term *t, const uint8_t *buf, size_t n) {
    for (size_t i = 0; i < n; i++) {
        uint8_t b = buf[i];
        switch (t->ps) {
        case PS_GROUND:
            if (t->u8need) {
                if ((b & 0xC0) == 0x80) {
                    t->u8cp = t->u8cp << 6 | (b & 0x3F);
                    if (--t->u8need == 0) put_char(t, t->u8cp);
                    continue;
                }
                t->u8need = 0;
                put_char(t, 0xFFFD);
            }
            if (b >= 0x20 && b < 0x7f) {
                put_char(t, b);
            } else if (b == 0x1b) {
                t->ps = PS_ESC;
                t->ninter = 0;
            } else if (b < 0x20) {
                control(t, b);
            } else if (b >= 0xC2 && b <= 0xF4) {
                t->u8need = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : 1;
                t->u8cp = b & (b >= 0xF0 ? 7 : b >= 0xE0 ? 15 : 31);
            } else if (b >= 0x80) {
                put_char(t, 0xFFFD);
            }
            break;
        case PS_ESC:
            if (b == '[') {
                t->ps = PS_CSI;
                t->npar = 0; t->sub = 0; t->priv = 0; t->ninter = 0;
                t->par[0] = 0;
            } else if (b == ']') {
                t->ps = PS_OSC; t->slen = 0;
            } else if (b == 'P' || b == '_' || b == '^' || b == 'X') {
                t->ps = PS_STR; t->slen = 0;
                t->str_kind = b == 'P' ? STR_DCS : b == '_' ? STR_APC : STR_IGNORE;
            } else if (b >= 0x20 && b <= 0x2f) {
                if (t->ninter < 4) t->inter[t->ninter++] = b;
                t->ps = PS_ESC_INT;
            } else if (b < 0x20) {
                if (b == 0x1b) break;
                control(t, b);
            } else {
                esc(t, b);
                t->ps = PS_GROUND;
            }
            break;
        case PS_ESC_INT:
            if (b >= 0x20 && b <= 0x2f) { if (t->ninter < 4) t->inter[t->ninter++] = b; }
            else if (b < 0x20) control(t, b);
            else { esc(t, b); t->ps = PS_GROUND; }
            break;
        case PS_CSI:
            if (b >= '0' && b <= '9') {
                if (t->npar == 0) t->npar = 1;
                t->par[t->npar - 1] = MIN(t->par[t->npar - 1] * 10 + (b - '0'), 99999);
            } else if (b == ';' || b == ':') {
                if (t->npar == 0) t->npar = 1;
                if (t->npar < 32) {
                    if (b == ':') t->sub |= 1u << t->npar;
                    t->par[t->npar++] = 0;
                }
            } else if (b >= '<' && b <= '?') {
                t->priv = b;
            } else if (b >= 0x20 && b <= 0x2f) {
                if (t->ninter < 4) t->inter[t->ninter++] = b;
            } else if (b >= 0x40 && b <= 0x7e) {
                csi(t, b);
                t->ps = PS_GROUND;
            } else if (b == 0x1b) {
                t->ps = PS_ESC; t->ninter = 0;
            } else if (b < 0x20) control(t, b);
            break;
        case PS_OSC:
            if (b == 7) str_end(t);
            else if (b == 0x1b) t->ps = PS_OSC_ESC;
            else str_put(t, b);
            break;
        case PS_OSC_ESC:
            if (b == '\\') str_end(t);
            else { t->ps = PS_OSC; str_put(t, 0x1b); str_put(t, b); }
            break;
        case PS_STR:
            if (b == 0x1b) t->ps = PS_STR_ESC;
            else if (t->str_kind != STR_IGNORE) {
                /* fast path: copy a run of payload bytes */
                size_t j = i;
                while (j < n && buf[j] != 0x1b) j++;
                if (t->str_kind == STR_APC || t->slen < 4096)
                    for (size_t k = i; k < j; k++) str_put(t, buf[k]);
                i = j - 1;
            }
            break;
        case PS_STR_ESC:
            if (b == '\\') { t->ps = PS_STR; str_end(t); }
            else { t->ps = PS_STR; if (t->str_kind != STR_IGNORE) { str_put(t, 0x1b); str_put(t, b); } }
            break;
        }
    }
}

/* ------------------------------------------------------------------ pty */
Term *term_new(int cols, int rows, int cw, int ch, const char *cmd, const char *cwd, char **env) {
    Term *t = xcalloc(1, sizeof *t);
    t->cols = MAX(cols, 2);
    t->rows = MAX(rows, 1);
    t->cw = cw;
    t->ch = ch;
    t->main = lines_new(t->rows, t->cols);
    t->alt = lines_new(t->rows, t->cols);
    t->scr = t->main;
    t->sb_cap = cfg.scrollback;
    t->sb = xcalloc(MAX(t->sb_cap, 1), sizeof(Line *));
    t->tabs = xcalloc(t->cols, 1);
    reset(t);
    t->cursor_style = 0;

    struct winsize ws = {t->rows, t->cols, t->cols * cw, t->rows * ch};
    pid_t pid = forkpty(&t->fd, NULL, NULL, &ws);
    if (pid < 0) die("forkpty failed: %s", strerror(errno));
    if (pid == 0) {
        for (int s = 1; s < 32; s++) signal(s, SIG_DFL);
        sigset_t ss;
        sigemptyset(&ss);
        sigprocmask(SIG_SETMASK, &ss, NULL);
        setenv("TERM", cfg.term, 1);
        setenv("COLORTERM", "truecolor", 1);
        setenv("TERM_PROGRAM", "asterm", 1);
        unsetenv("COLUMNS");
        unsetenv("LINES");
        for (char **e = env; e && *e; e++) putenv(*e);
        if (cwd && *cwd && chdir(cwd) != 0) { const char *h = getenv("HOME"); if (h && chdir(h)) {} }
        if (cmd && *cmd) execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        else {
            const char *base = strrchr(cfg.shell, '/');
            char argv0[300];
            snprintf(argv0, sizeof argv0, "-%s", base ? base + 1 : cfg.shell);
            execl(cfg.shell, argv0, (char *)NULL);
        }
        _exit(127);
    }
    t->pid = pid;
    fcntl(t->fd, F_SETFL, fcntl(t->fd, F_GETFL) | O_NONBLOCK);
    fcntl(t->fd, F_SETFD, FD_CLOEXEC);
    if (cwd) snprintf(t->cwd, sizeof t->cwd, "%s", cwd);
    return t;
}

void term_free(Term *t) {
    video_term_closed(t);
    gfx_free(t);
    if (!t->exited && t->pid > 0) kill(t->pid, SIGHUP);
    if (t->fd >= 0) close(t->fd);
    if (t->pid > 0) waitpid(t->pid, NULL, WNOHANG);
    for (int i = 0; i < t->rows; i++) { line_free(t->main[i]); line_free(t->alt[i]); }
    for (int i = 0; i < t->sb_len; i++) line_free(t->sb[(t->sb_head + i) % t->sb_cap]);
    free(t->main); free(t->alt); free(t->sb); free(t->tabs); free(t->s); free(t->wbuf);
    free(t);
}

ssize_t term_read(Term *t) {
    static uint8_t buf[1 << 18];
    ssize_t total = 0;
    for (int iter = 0; iter < 16; iter++) {
        ssize_t n = read(t->fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) break;
            t->exited = true;
            return total ? total : -1;
        }
        if (n == 0) { t->exited = true; return total ? total : -1; }
        term_feed(t, buf, n);
        total += n;
        if (n < (ssize_t)sizeof buf) break;
    }
    if (total) t->last_output = now_ms();
    return total;
}

static void resize_lines(Term *t, Line ***ls, int oldrows, int rows, int cols, bool main, int *cy) {
    Line **old = *ls;
    Line **nl = xcalloc(rows, sizeof(Line *));
    int shift = 0;
    if (rows < oldrows) {
        /* drop lines from the top so the cursor stays visible, rest trimmed from bottom */
        shift = MAX(0, *cy - (rows - 1));
        for (int i = 0; i < shift; i++) {
            if (main && t->sb_cap > 0) { Line *ev = sb_push(t, old[i]); if (ev) line_free(ev); t->scrolled++; }
            else line_free(old[i]);
        }
        for (int i = 0; i < rows; i++) nl[i] = old[i + shift];
        for (int i = shift + rows; i < oldrows; i++) line_free(old[i]);
        *cy -= shift;
    } else {
        int pull = 0;
        if (main) {
            /* pull lines back from scrollback if the screen is full of content */
            int used = *cy + 1;
            pull = MIN(t->sb_len, rows - oldrows);
            if (used < oldrows) pull = 0;
        }
        for (int i = 0; i < pull; i++) {
            int idx = (t->sb_head + t->sb_len - pull + i) % t->sb_cap;
            nl[i] = t->sb[idx];
        }
        t->sb_len -= pull;
        t->scrolled -= pull;
        for (int i = 0; i < oldrows; i++) nl[pull + i] = old[i];
        for (int i = pull + oldrows; i < rows; i++) nl[i] = line_new(cols);
        *cy += pull;
    }
    for (int i = 0; i < rows; i++) { line_fit(nl[i], cols); nl[i]->dirty = 1; }
    free(old);
    *ls = nl;
}

void term_resize(Term *t, int cols, int rows, int cw, int ch) {
    cols = MAX(cols, 2);
    rows = MAX(rows, 1);
    t->cw = cw;
    t->ch = ch;
    if (cols != t->cols || rows != t->rows) {
        int cy_main = t->altscreen ? t->saved_main.y : t->c.y;
        int cy_alt = t->altscreen ? t->c.y : t->saved_alt.y;
        resize_lines(t, &t->main, t->rows, rows, cols, true, &cy_main);
        resize_lines(t, &t->alt, t->rows, rows, cols, false, &cy_alt);
        t->scr = t->altscreen ? t->alt : t->main;
        if (t->altscreen) { t->c.y = cy_alt; t->saved_main.y = cy_main; }
        else { t->c.y = cy_main; t->saved_alt.y = MIN(cy_alt, rows - 1); }
        t->tabs = xrealloc(t->tabs, cols);
        for (int i = t->cols; i < cols; i++) t->tabs[i] = i % 8 == 0;
        t->cols = cols;
        t->rows = rows;
        t->top = 0;
        t->bot = rows - 1;
        t->c.x = MIN(t->c.x, cols - 1);
        t->c.y = CLAMP(t->c.y, 0, rows - 1);
        t->c.wrapnext = false;
        t->view = MIN(t->view, t->sb_len);
    }
    struct winsize ws = {rows, cols, cols * cw, rows * ch};
    ioctl(t->fd, TIOCSWINSZ, &ws);
    mark_all(t);
}

/* ------------------------------------------------------------------ input */
static int modparam(uint32_t m) {
    return 1 + ((m & MOD_SHIFT) ? 1 : 0) + ((m & MOD_ALT) ? 2 : 0) + ((m & MOD_CTRL) ? 4 : 0) + ((m & MOD_SUPER) ? 8 : 0);
}

void term_key(Term *t, uint32_t sym, uint32_t mods, const char *utf8, bool release) {
    if (release) return;
    char out[64];
    int n = 0, mp = modparam(mods);
    bool kitty = t->kbd[t->kbd_sp] & 1;
    const char *ss3 = (t->modes & M_CKM) ? "\033O" : "\033[";
    char csifin = 0;
    int tilde = 0;
    switch (sym) {
    case XKB_KEY_Up: case XKB_KEY_KP_Up: csifin = 'A'; break;
    case XKB_KEY_Down: case XKB_KEY_KP_Down: csifin = 'B'; break;
    case XKB_KEY_Right: case XKB_KEY_KP_Right: csifin = 'C'; break;
    case XKB_KEY_Left: case XKB_KEY_KP_Left: csifin = 'D'; break;
    case XKB_KEY_Home: case XKB_KEY_KP_Home: csifin = 'H'; break;
    case XKB_KEY_End: case XKB_KEY_KP_End: csifin = 'F'; break;
    case XKB_KEY_F1: csifin = 'P'; break;
    case XKB_KEY_F2: csifin = 'Q'; break;
    case XKB_KEY_F3: csifin = 'R'; break;
    case XKB_KEY_F4: csifin = 'S'; break;
    case XKB_KEY_Insert: case XKB_KEY_KP_Insert: tilde = 2; break;
    case XKB_KEY_Delete: case XKB_KEY_KP_Delete: tilde = 3; break;
    case XKB_KEY_Prior: case XKB_KEY_KP_Prior: tilde = 5; break;
    case XKB_KEY_Next: case XKB_KEY_KP_Next: tilde = 6; break;
    case XKB_KEY_F5: tilde = 15; break;
    case XKB_KEY_F6: tilde = 17; break;
    case XKB_KEY_F7: tilde = 18; break;
    case XKB_KEY_F8: tilde = 19; break;
    case XKB_KEY_F9: tilde = 20; break;
    case XKB_KEY_F10: tilde = 21; break;
    case XKB_KEY_F11: tilde = 23; break;
    case XKB_KEY_F12: tilde = 24; break;
    }
    if (csifin) {
        bool fkey = csifin >= 'P';
        if (mp > 1) n = snprintf(out, sizeof out, "\033[1;%d%c", mp, csifin);
        else if (fkey) n = snprintf(out, sizeof out, "%s%c", kitty ? "\033[" : "\033O", csifin);
        else n = snprintf(out, sizeof out, "%s%c", ss3, csifin);
        term_write(t, out, n);
        return;
    }
    if (tilde) {
        n = mp > 1 ? snprintf(out, sizeof out, "\033[%d;%d~", tilde, mp) : snprintf(out, sizeof out, "\033[%d~", tilde);
        term_write(t, out, n);
        return;
    }
    uint32_t special = 0;
    switch (sym) {
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: special = 13; break;
    case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: special = 9; break;
    case XKB_KEY_BackSpace: special = 127; break;
    case XKB_KEY_Escape: special = 27; break;
    }
    if (special) {
        if (kitty && (special == 27 || (mods & ~MOD_SHIFT) || (mods && special != 9))) {
            if (special == 9 && mods == MOD_SHIFT) { term_write(t, "\033[Z", 3); return; }
            n = mp > 1 ? snprintf(out, sizeof out, "\033[%u;%du", special, mp) : snprintf(out, sizeof out, "\033[%uu", special);
            term_write(t, out, n);
            return;
        }
        if (mods & MOD_ALT) out[n++] = 27;
        if (special == 13) { out[n++] = '\r'; if (t->modes & M_LNM) out[n++] = '\n'; }
        else if (special == 9) { if (mods & MOD_SHIFT) { memcpy(out + n, "\033[Z", 3); n += 3; } else out[n++] = '\t'; }
        else if (special == 127) out[n++] = (mods & MOD_CTRL) ? 8 : 127;
        else out[n++] = 27;
        term_write(t, out, n);
        return;
    }
    /* text keys */
    if (kitty && (mods & (MOD_CTRL | MOD_ALT | MOD_SUPER))) {
        uint32_t cp = xkb_keysym_to_utf32(xkb_keysym_to_lower(sym));
        if (cp) {
            n = snprintf(out, sizeof out, "\033[%u;%du", cp, mp);
            term_write(t, out, n);
            return;
        }
    }
    char text[16];
    int tl = utf8 ? (int)strlen(utf8) : 0;
    if (tl > 15) tl = 15;
    memcpy(text, utf8 ? utf8 : "", tl);
    if ((mods & MOD_CTRL) && (tl == 0 || (tl == 1 && (uint8_t)text[0] >= 0x20))) {
        uint32_t s = xkb_keysym_to_lower(sym);
        int c = -1;
        if (s >= 'a' && s <= 'z') c = s - 'a' + 1;
        else if (s == ' ' || s == '2' || s == '@') c = 0;
        else if (s == '[' || s == '3') c = 27;
        else if (s == '\\' || s == '4') c = 28;
        else if (s == ']' || s == '5') c = 29;
        else if (s == '^' || s == '6') c = 30;
        else if (s == '_' || s == '/' || s == '7' || s == '-') c = 31;
        else if (s == '8' || s == '?') c = 127;
        if (c >= 0) { text[0] = c; tl = 1; }
    }
    if (!tl) return;
    if (mods & MOD_ALT) out[n++] = 27;
    memcpy(out + n, text, tl);
    n += tl;
    term_write(t, out, n);
}

void term_paste(Term *t, const char *s) {
    if (t->modes & M_BPASTE) term_write(t, "\033[200~", 6);
    /* strip ESC so pasted text cannot end bracketed paste early; LF -> CR */
    size_t n = strlen(s);
    char *c = xmalloc(n + 1);
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == 27) continue;
        c[j++] = s[i] == '\n' ? '\r' : s[i];
    }
    term_write(t, c, j);
    free(c);
    if (t->modes & M_BPASTE) term_write(t, "\033[201~", 6);
}

bool term_mouse(Term *t, int btn, int col, int row, uint32_t mods, int kind) {
    if (!t->mouse_mode) return false;
    if (kind == 2 && t->mouse_mode == 1000) return true;
    if (kind == 2 && t->mouse_mode == 1002 && btn < 0) return true;
    if (t->mouse_mode == 9 && kind != 0) return true;
    int b = btn < 0 ? 3 : btn;
    if (kind == 2) b += 32;
    if (mods & MOD_SHIFT) b += 4;
    if (mods & MOD_ALT) b += 8;
    if (mods & MOD_CTRL) b += 16;
    char out[64];
    int n;
    if (t->mouse_sgr) {
        n = snprintf(out, sizeof out, "\033[<%d;%d;%d%c", b, col + 1, row + 1, kind == 1 ? 'm' : 'M');
    } else {
        if (kind == 1) b = 3 + (b & ~3 & ~64);
        if (col > 222 || row > 222) return true;
        n = snprintf(out, sizeof out, "\033[M%c%c%c", 32 + b, 33 + col, 33 + row);
    }
    term_write(t, out, n);
    return true;
}

void term_focus(Term *t, bool in) {
    if (t->modes & M_FOCUS) term_write(t, in ? "\033[I" : "\033[O", 3);
}

char *term_text(Term *t, int64_t r0, int c0, int64_t r1, int c1, bool rect) {
    Buf b = {0};
    buf_put(&b, "", 0);
    for (int64_t r = r0; r <= r1; r++) {
        Line *l = term_line_abs(t, r);
        if (!l) continue;
        int cols = MIN(l->cols, t->cols);
        int from = (r == r0 || rect) ? c0 : 0;
        int to = (r == r1 || rect) ? c1 : cols - 1;
        to = MIN(to, cols - 1);
        int last = to;
        while (last >= from && !l->c[last].ch) last--;
        for (int x = from; x <= last; x++) {
            Cell *c = &l->c[x];
            if (c->attr & A_WCONT) continue;
            char u[8];
            buf_put(&b, u, utf8_encode(c->ch ? c->ch : ' ', u));
            if (c->cc) buf_put(&b, u, utf8_encode(c->cc, u));
        }
        if (r != r1 && (rect || !l->wrapped || last < to)) buf_put(&b, "\n", 1);
    }
    return b.s;
}

/* move the cursor past an image/video placement of cols x rows cells (kitty semantics) */
void term_advance(Term *t, int cols, int rows) {
    int x = t->c.x;
    for (int i = 1; i < rows; i++) newline(t, false);
    t->c.x = MIN(x + cols, t->cols - 1);
    t->c.wrapnext = x + cols >= t->cols;
    t->dirty = true;
}
