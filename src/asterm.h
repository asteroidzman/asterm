/* asterm - lean GPU terminal. Shared declarations. */
#pragma once
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <poll.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))
#define ARRLEN(a) (sizeof(a) / sizeof((a)[0]))

void die(const char *fmt, ...);
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t sz);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
uint64_t now_ms(void);

/* ---------- colors ---------- */
/* Cell colors: top byte = kind (0 default, 1 palette index, 2 rgb). */
#define C_DEFAULT 0u
#define C_IDX(i) (0x01000000u | (uint32_t)(i))
#define C_RGB(r, g, b) (0x02000000u | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))
#define C_KIND(c) ((c) >> 24)

/* ---------- cells ---------- */
enum {
    A_BOLD = 1 << 0, A_DIM = 1 << 1, A_ITALIC = 1 << 2,
    /* bits 3..5: underline style 0 none 1 single 2 double 3 curly 4 dotted 5 dashed */
    A_BLINK = 1 << 6, A_REVERSE = 1 << 7, A_INVIS = 1 << 8, A_STRIKE = 1 << 9,
    A_WIDE = 1 << 10, A_WCONT = 1 << 11, A_OVERLINE = 1 << 12,
};
#define A_UL_SHIFT 3
#define A_UL_MASK (7u << A_UL_SHIFT)
#define A_UL(a) (((a) & A_UL_MASK) >> A_UL_SHIFT)

typedef struct {
    uint32_t ch;     /* 0 = empty */
    uint32_t cc;     /* one combining char, 0 if none */
    uint32_t fg, bg, ul;
    uint16_t attr;
    uint16_t pad;
} Cell;

/* shaped glyph cache entry for a line */
typedef struct {
    int16_t col;
    uint8_t face;      /* font face index, FACE_BOX for drawn box chars */
    uint8_t ncells;    /* cells the glyph's cluster covers */
    uint32_t glyph;    /* glyph id (or codepoint for FACE_BOX) */
    int16_t xoff, yoff;
} SGlyph;

typedef struct {
    Cell *c;
    SGlyph *sg;
    int nsg, capsg;
    int cols;           /* allocated cells */
    uint8_t dirty;      /* shaping cache invalid */
    uint32_t font_gen;  /* font_gen the cached glyphs were shaped with */
    uint8_t wrapped;    /* line continues on next */
} Line;

/* ---------- config ---------- */
enum {
    ACT_NONE, ACT_COPY, ACT_PASTE, ACT_NEW_TAB, ACT_CLOSE_TAB, ACT_NEXT_TAB, ACT_PREV_TAB,
    ACT_GOTO_TAB, ACT_SPLIT, ACT_SPLIT_RIGHT, ACT_SPLIT_DOWN, ACT_CLOSE_PANE,
    ACT_FOCUS_LEFT, ACT_FOCUS_RIGHT, ACT_FOCUS_UP, ACT_FOCUS_DOWN, ACT_ZOOM,
    ACT_SCROLL_UP, ACT_SCROLL_DOWN, ACT_PAGE_UP, ACT_PAGE_DOWN, ACT_SCROLL_TOP, ACT_SCROLL_BOTTOM,
    ACT_FONT_INC, ACT_FONT_DEC, ACT_FONT_RESET, ACT_RELOAD, ACT_SEND_TEXT, ACT_NEXT_AGENT,
    ACT_NEW_WINDOW, ACT_OPACITY, ACT_COUNT
};

enum { MOD_SHIFT = 1, MOD_ALT = 2, MOD_CTRL = 4, MOD_SUPER = 8 };

typedef struct {
    uint32_t mods, sym;
    int action, arg;
    char *text;
} Bind;

typedef struct {
    char font_family[128], bold_font[128], italic_font[128], bold_italic_font[128];
    float font_size, line_height, cell_width;
    uint32_t fg, bg, cursor, cursor_text, sel_fg, sel_bg, palette[16];
    uint32_t border, border_active, tab_bg, tab_fg, tab_active_bg, tab_active_fg;
    uint32_t agent_working, agent_blocked, agent_done, agent_idle;
    float opacity, opacity_cfg; /* live value, value from the config file */
    bool blur;
    int padding, scrollback, cursor_shape, tab_bar, vsync;
    float blink_interval;   /* seconds per on/off phase, 0 = steady */
    bool blink_ease;        /* fade instead of switching */
    int cursor_unfocused;   /* 0 hollow, else a cursor_shape value; -1 unchanged */
    int trail_ms;           /* cursor_trail: 0 off */
    float trail_fast, trail_slow, trail_threshold;
    bool cursor_blink, copy_on_select, agent_detect, bold_is_bright;
    char shell[256], term[64], notify_cmd[256], mpv_hwdec[32];
    Bind binds[160];
    int nbinds;
} Config;
extern Config cfg;
void config_defaults(void);
void config_load(const char *path);
extern char cfg_files[16][512]; /* every file the last load read (config + includes) */
extern int cfg_nfiles;
const char *config_path(void);

/* ---------- fonts ---------- */
enum { FACE_REG, FACE_BOLD, FACE_ITALIC, FACE_BI, FACE_FALLBACK0, FACE_MAX = 64, FACE_BOX = 255 };

typedef struct {
    float u0, v0, u1, v1;
    int16_t w, h, left, top; /* pixel size and bearing (top = from baseline, up) */
    uint8_t colored;
    uint8_t valid;
} GlyphInfo;

typedef struct {
    int cw, ch, baseline, ul_pos, ul_thick, strike_pos;
    float px;
} FontMetrics;
extern FontMetrics fm;

extern uint32_t font_gen; /* bumped when faces or size change; older shaped lines are stale */
void font_init(float scale);
void font_set_size(float pt, float scale);
void font_shape_line(Line *l, int cols);
const GlyphInfo *font_glyph(int face, uint32_t glyph, int ncells);
int font_face_for(uint32_t cp, int style);
uint32_t font_glyph_index(int face, uint32_t cp);
void font_atlas_reset(void);

/* ---------- renderer (Vulkan) ---------- */
typedef struct Tex Tex;
enum { L_BG, L_TEXT, L_UI, L_COUNT };
enum { M_SOLID = 0, M_MASK = 1, M_COLOR = 2, M_IMAGE = 3, M_OPAQUE = 4, M_CURLY = 5, M_QUAD = 6 };

struct wl_display;
struct wl_surface;
bool r_init(struct wl_display *dpy, struct wl_surface *surf, int w, int h);
void r_shutdown(void);
void r_resize(int w, int h);
bool r_begin(uint32_t clear);
void r_quad(int layer, float x, float y, float w, float h, float u0, float v0, float u1, float v1,
            uint32_t rgba, int mode);
void r_rect(int layer, float x, float y, float w, float h, uint32_t rgba);
void r_image(Tex *t, bool above, float x, float y, float w, float h, float u0, float v0, float u1,
             float v1, bool opaque, float cx0, float cy0, float cx1, float cy1);
void r_end(void);
void r_atlas_upload(int x, int y, int w, int h, const uint8_t *rgba);
void r_atlas_clear(void);
int r_atlas_size(void);
Tex *tex_create(int w, int h, const uint8_t *rgba, bool bgra);
void tex_upload(Tex *t, const uint8_t *rgba);
void tex_destroy(Tex *t);
/* GL interop for hardware video: Vulkan-owned memory + semaphores exported as fds */
bool r_gpu_info(uint8_t uuid[16], char *render_node, size_t n);
Tex *tex_create_shared(int w, int h, int *memfd, uint64_t *memsize, int *gl_done_fd, int *vk_done_fd);
void tex_shared_acquire(Tex *t);
void tex_shared_release(Tex *t, void (*done)(void *), void *ud);
uint32_t rgba_of(uint32_t c); /* color -> 0xAARRGGBB, opaque */
uint32_t translucent(uint32_t c); /* apply background opacity */

/* ---------- kitty graphics ---------- */
typedef struct Video Video;
typedef struct Image {
    uint32_t id, number;
    int w, h;
    Tex *tex;
    Video *video;
    struct Image *next;
} Image;

typedef struct Placement {
    uint32_t image_id, id;
    int64_t row;            /* absolute row (see term) */
    int col, cols, rows;    /* cell box */
    int xoff, yoff;         /* pixel offset in first cell */
    int sx, sy, sw, sh;     /* source rect, 0 = full */
    int z;
    bool alt, scaled;
    struct Placement *next;
} Placement;

typedef struct {
    Image *images;
    Placement *places;
    uint32_t next_id;
    /* chunked transmission */
    char ctl[512];
    uint8_t *data;
    size_t len, cap;
    bool loading;
    uint32_t b64_acc;
    int b64_bits;
} Gfx;

/* ---------- terminal ---------- */
typedef struct {
    int x, y;
    Cell pen;
    bool wrapnext, origin;
    int g0, g1, gl; /* charsets: 0 ascii, 1 dec graphics */
} Cursor;

enum { // mode bits
    M_INSERT = 1 << 0, M_CKM = 1 << 1, M_AWM = 1 << 2, M_ORIGIN = 1 << 3, M_SHOWCUR = 1 << 4,
    M_BPASTE = 1 << 5, M_FOCUS = 1 << 6, M_LNM = 1 << 7, M_KPAM = 1 << 8, M_SYNC = 1 << 9,
    M_ALTSCROLL = 1 << 10, M_REVERSE = 1 << 11,
};

enum { PS_GROUND, PS_ESC, PS_ESC_INT, PS_CSI, PS_OSC, PS_STR, PS_STR_ESC, PS_OSC_ESC };
enum { STR_DCS, STR_APC, STR_IGNORE };

typedef struct Term {
    int rows, cols, cw, ch;
    Line **scr, **main, **alt;
    bool altscreen;
    Line **sb;
    int sb_cap, sb_len, sb_head;
    int64_t scrolled;     /* lines scrolled off the top of main screen ever */
    int view;             /* scrollback view offset */
    Cursor c, saved_main, saved_alt;
    int top, bot;
    uint8_t *tabs;
    uint32_t modes;
    int mouse_mode;       /* 0, 1000, 1002, 1003 */
    bool mouse_sgr;
    int cursor_style;     /* 0 default, 1..6 DECSCUSR */
    uint32_t pal[256], dfg, dbg, dcur;
    int kbd[16], kbd_sp;
    /* parser */
    int ps, str_kind;
    uint32_t u8cp;
    int u8need;
    int par[32], npar;
    uint32_t sub;         /* params that were ':' sub-params */
    char inter[4], priv;
    int ninter;
    char *s;
    size_t slen, scap;
    uint32_t lastch;
    Gfx gfx;
    /* io */
    int fd;
    pid_t pid;
    char *wbuf;
    size_t wlen, wcap;
    char title[256], cwd[512];
    bool dirty, exited;
    uint64_t sync_start, last_output;
    void *owner;
} Term;

Term *term_new(int cols, int rows, int cw, int ch, const char *cmd, const char *cwd, char **env);
void term_free(Term *t);
void term_resize(Term *t, int cols, int rows, int cw, int ch);
ssize_t term_read(Term *t);
void term_write(Term *t, const char *s, size_t n);
void term_flush(Term *t);
void term_feed(Term *t, const uint8_t *buf, size_t n);
void term_key(Term *t, uint32_t sym, uint32_t mods, const char *utf8, bool release);
void term_paste(Term *t, const char *s);
bool term_mouse(Term *t, int btn, int col, int row, uint32_t mods, int kind); /* kind 0 press 1 release 2 motion */
void term_focus(Term *t, bool in);
Line *term_line_abs(Term *t, int64_t abs);
int64_t term_abs_top(Term *t); /* oldest available absolute row */
char *term_text(Term *t, int64_t r0, int c0, int64_t r1, int c1, bool rect);
uint32_t term_color(Term *t, uint32_t c, bool fg, uint16_t attr);
void term_scroll_view(Term *t, int delta);
void term_reset_colors(Term *t);

/* graphics.c */
void gfx_apc(Term *t, const char *s, size_t n);
void gfx_free(Term *t);
void gfx_clear_screen(Term *t, bool alt, int64_t r0, int64_t r1);
Image *gfx_image(Term *t, uint32_t id);
Image *gfx_new_image(Term *t, uint32_t id);
Placement *gfx_place(Term *t, uint32_t image_id, int cols, int rows, int z, bool move_cursor);
void gfx_scroll(Term *t, int n);
void term_advance(Term *t, int cols, int rows);
void gfx_remove_image(Term *t, Image *img);
bool decode_image(const uint8_t *d, size_t n, uint8_t **rgba, int *w, int *h);

/* video.c */
void video_init(int wakefd);
void video_osc(Term *t, const char *s);
void video_poll(void);
Tex *video_present(Video *v); /* newest frame's texture (or current one) */
void video_free(Video *v);
void video_term_closed(Term *t);

/* app callbacks (main.c) */
enum { EV_TITLE, EV_BELL, EV_NOTIFY, EV_AGENT, EV_CLIPBOARD, EV_CWD };
void app_event(Term *t, int ev, const char *a, const char *b);
void app_dirty(void);
int app_pane_id(Term *t);

/* ---------- wayland ---------- */
typedef struct {
    void (*key)(uint32_t sym, uint32_t mods, const char *utf8, bool release, uint32_t base_sym);
    void (*button)(int btn, bool pressed, double x, double y, uint32_t mods);
    void (*motion)(double x, double y, uint32_t mods);
    void (*scroll)(double dy, bool discrete, double x, double y, uint32_t mods);
    void (*resize)(int w, int h, int scale);
    void (*focus)(bool in);
    void (*close)(void);
    void (*paste)(const char *text);
} WlCallbacks;

bool wl_setup(const char *title, int w, int h, WlCallbacks *cb);
int wl_fd(void);
bool wl_dispatch(void); /* call when fd readable; false on disconnect */
void wl_prepare(void);  /* flush before poll */
void wl_cancel(void);
struct wl_display *wl_dpy(void);
struct wl_surface *wl_surf(void);
void wl_set_title(const char *t);
void wl_set_clipboard(const char *text);
void wl_request_paste(void);
int wl_paste_fd(void);
void wl_paste_readable(void);
int wl_repeat_fd(void);
void wl_repeat_fire(void);
void wl_update_effects(void); /* opaque/blur regions after opacity changes */
void wl_frame_request(void);
bool wl_frame_ready(void);
void wl_set_cursor(int text);

/* ---------- control socket (ctl.c) ---------- */
int ctl_listen(void);
const char *ctl_path(void);
void ctl_accept(void);
void ctl_add_fds(struct pollfd *pfd, int *n, int max);
void ctl_handle(struct pollfd *pfd, int n);
void ctl_emit(const char *type, int pane, const char *json_extra);
void ctl_agent_changed(int pane_id);
int ctl_client_main(int argc, char **argv);
void ctl_shutdown(void);
void ctl_tick(void);

/* app api used by ctl.c */
typedef struct Pane Pane;
Pane *app_pane_by_id(int id);
Pane *app_focused(void);
Term *pane_term(Pane *p);
int pane_id(Pane *p);
int pane_tab_id(Pane *p);
const char *pane_agent_state(Pane *p);
const char *pane_agent_name(Pane *p);
const char *pane_agent_msg(Pane *p);
void pane_report_agent(Pane *p, const char *state, const char *agent, const char *msg);
int app_split(Pane *p, int dir, const char *cmd, const char *cwd); /* dir 0 auto 1 right 2 down */
int app_new_tab(const char *cmd, const char *cwd, const char *label);
void app_close_pane(Pane *p);
void app_focus_pane(Pane *p);
void app_notify(const char *title, const char *body);
int app_list_panes(Pane **out, int max);
bool pane_focused(Pane *p);

/* json.c - tiny JSON */
typedef struct JVal JVal;
enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };
struct JVal {
    int type;
    double num;
    char *str;           /* string, or key for object members */
    JVal *kids;          /* first child */
    JVal *next;
    char *key;
};
JVal *json_parse(const char *s);
void json_free(JVal *v);
JVal *json_get(JVal *obj, const char *key);
const char *json_str(JVal *obj, const char *key, const char *def);
double json_num(JVal *obj, const char *key, double def);
typedef struct { char *s; size_t n, cap; } Buf;
void buf_put(Buf *b, const char *s, size_t n);
void buf_puts(Buf *b, const char *s);
void buf_printf(Buf *b, const char *fmt, ...);
void buf_json_str(Buf *b, const char *s);

/* utf8 */
int utf8_encode(uint32_t cp, char *out);
int cwidth(uint32_t cp);
