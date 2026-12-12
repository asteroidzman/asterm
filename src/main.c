/* asterm: app layer - tabs, split panes, rendering, input, agents, event loop. */
#include "asterm.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <signal.h>
#include <sys/inotify.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

/* ================================================================ model */
typedef struct Tab Tab;
struct Pane {
    int id;
    Term *t;
    Tab *tab;
    int x, y, w, h; /* pixel rect (incl. padding) */
    char astate[16], aname[48], amsg[256];
    bool explicit_agent;    /* reported via OSC 7501 / socket (wins over detection) */
    bool attention;
    uint64_t astate_since;
    /* cursor trail: four corners chasing the cursor rect (TL, TR, BL, BR) */
    float tr[4][2];
    int tr_cx, tr_cy;
    uint64_t tr_still, tr_last;
    bool tr_init, tr_on;
};

typedef struct Node {
    int kind; /* 0 leaf, 1 split left|right, 2 split top|bottom */
    float ratio;
    struct Node *a, *b, *parent;
    Pane *p;
    int x, y, w, h;
} Node;

struct Tab {
    int id;
    Node *root;
    Pane *focus, *zoom;
    char label[64];
};

typedef struct { char title[128], body[256]; uint64_t until; } Toast;

static struct {
    int W, H, scale;
    float font_pt;
    Tab *tabs[64];
    int ntabs, cur;
    int next_pane_id, next_tab_id;
    bool dirty, focused, quit;
    uint64_t last_input, blink_epoch;
    Toast toasts[4];
    int ntoasts;
    /* mouse */
    double mx, my;
    bool btn_down;
    int click_count;
    uint64_t last_click;
    Pane *mouse_pane;
    Node *resizing;
    double scroll_acc;
    /* selection (absolute rows) */
    Pane *sel_pane;
    int64_t sr0, sr1;
    int sc0, sc1;
    int sel_mode;
    bool sel_active;
    int wakefd;
    char cfgpath[512];
} A = {.scale = 1};

static void layout(void);

/* ================================================================ helpers */
void app_dirty(void) { A.dirty = true; }
static Tab *cur_tab(void) { return A.ntabs ? A.tabs[A.cur] : NULL; }
Term *pane_term(Pane *p) { return p->t; }
int pane_id(Pane *p) { return p->id; }
int pane_tab_id(Pane *p) { return p->tab->id; }
const char *pane_agent_state(Pane *p) { return *p->astate ? p->astate : "unknown"; }
const char *pane_agent_name(Pane *p) { return p->aname; }
const char *pane_agent_msg(Pane *p) { return p->amsg; }
bool pane_focused(Pane *p) { return cur_tab() && cur_tab()->focus == p; }
Pane *app_focused(void) { return cur_tab() ? cur_tab()->focus : NULL; }

static void collect(Node *n, Pane **out, int *k, int max) {
    if (!n) return;
    if (n->kind == 0) { if (*k < max) out[(*k)++] = n->p; return; }
    collect(n->a, out, k, max);
    collect(n->b, out, k, max);
}

int app_list_panes(Pane **out, int max) {
    int k = 0;
    for (int i = 0; i < A.ntabs; i++) collect(A.tabs[i]->root, out, &k, max);
    return k;
}

Pane *app_pane_by_id(int id) {
    Pane *ps[256];
    int n = app_list_panes(ps, 256);
    for (int i = 0; i < n; i++)
        if (ps[i]->id == id) return ps[i];
    return NULL;
}

int app_pane_id(Term *t) { return t->owner ? ((Pane *)t->owner)->id : 0; }

static Node *find_node(Node *n, Pane *p) {
    if (!n) return NULL;
    if (n->kind == 0) return n->p == p ? n : NULL;
    Node *r = find_node(n->a, p);
    return r ? r : find_node(n->b, p);
}

static void spawn_notify(const char *title, const char *body) {
    if (!*cfg.notify_cmd) return;
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        if (fork() == 0) {
            char cmd[400];
            snprintf(cmd, sizeof cmd, "%s \"$1\" \"$2\"", cfg.notify_cmd);
            execl("/bin/sh", "sh", "-c", cmd, "sh", title, body, (char *)NULL);
        }
        _exit(0);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

void app_notify(const char *title, const char *body) {
    if (A.ntoasts == (int)ARRLEN(A.toasts)) {
        memmove(A.toasts, A.toasts + 1, sizeof(Toast) * (ARRLEN(A.toasts) - 1));
        A.ntoasts--;
    }
    Toast *t = &A.toasts[A.ntoasts++];
    snprintf(t->title, sizeof t->title, "%s", title);
    snprintf(t->body, sizeof t->body, "%s", body);
    t->until = now_ms() + 5000;
    if (!A.focused) spawn_notify(title, body);
    A.dirty = true;
}

/* ================================================================ agents */
static void set_agent(Pane *p, const char *state, const char *agent, const char *msg);
/* explicit report (socket API / OSC 7501): wins over screen detection until reset to unknown */
void pane_report_agent(Pane *p, const char *state, const char *agent, const char *msg) {
    p->explicit_agent = *state && strcmp(state, "unknown") != 0;
    set_agent(p, state, agent, msg);
}

static void set_agent(Pane *p, const char *state, const char *agent, const char *msg) {
    bool changed = strcmp(p->astate, state) != 0;
    snprintf(p->astate, sizeof p->astate, "%s", state);
    if (agent && *agent) snprintf(p->aname, sizeof p->aname, "%s", agent);
    snprintf(p->amsg, sizeof p->amsg, "%s", msg ? msg : "");
    if (!changed) return;
    p->astate_since = now_ms();
    bool visible = pane_focused(p) && A.focused;
    if ((!strcmp(state, "blocked") || !strcmp(state, "done")) && !visible) {
        p->attention = true;
        char title[96];
        snprintf(title, sizeof title, "%s %s", *p->aname ? p->aname : "agent",
                 !strcmp(state, "blocked") ? "needs input" : "finished");
        char body[300];
        snprintf(body, sizeof body, "pane %d%s%s", p->id, *p->amsg ? ": " : "", p->amsg);
        app_notify(title, body);
    }
    ctl_agent_changed(p->id);
    A.dirty = true;
}

static void osc_agent(Pane *p, const char *s) {
    /* OSC 7501 ; state=blocked:app=my-agent[:message=...] */
    char state[16] = "", app[48] = "", msg[256] = "";
    char *copy = xstrdup(s), *save;
    for (char *kv = strtok_r(copy, ":;", &save); kv; kv = strtok_r(NULL, ":;", &save)) {
        char *eq = strchr(kv, '=');
        if (!eq) continue;
        *eq++ = 0;
        if (!strcmp(kv, "state")) snprintf(state, sizeof state, "%s", eq);
        else if (!strcmp(kv, "app") || !strcmp(kv, "agent")) snprintf(app, sizeof app, "%s", eq);
        else if (!strcmp(kv, "message") || !strcmp(kv, "msg")) snprintf(msg, sizeof msg, "%s", eq);
    }
    free(copy);
    if (!*state) return;
    pane_report_agent(p, state, app, msg);
}

static const char *known_agents[] = {"claude", "codex", "gemini", "aider", "opencode", "amp", "goose", "cursor-agent",
                                     "crush", "qwen", "kimi", "copilot", "droid", "kilo", "grok", NULL};

static bool fg_agent(Term *t, char *name, size_t n) {
    pid_t pg = tcgetpgrp(t->fd);
    if (pg <= 0) return false;
    char path[64], buf[4096];
    snprintf(path, sizeof path, "/proc/%d/cmdline", pg);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t r = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (r <= 0) return false;
    buf[r] = 0;
    /* check argv[0] and argv[1] basenames (node/python wrappers) */
    char *arg = buf;
    for (int i = 0; i < 3 && arg < buf + r; i++) {
        const char *base = strrchr(arg, '/');
        base = base ? base + 1 : arg;
        for (int k = 0; known_agents[k]; k++)
            if (!strncmp(base, known_agents[k], strlen(known_agents[k]))) {
                snprintf(name, n, "%s", known_agents[k]);
                return true;
            }
        arg += strlen(arg) + 1;
    }
    return false;
}

static void detect_agents(void) {
    if (!cfg.agent_detect) return;
    Pane *ps[256];
    int n = app_list_panes(ps, 256);
    uint64_t now = now_ms();
    for (int i = 0; i < n; i++) {
        Pane *p = ps[i];
        Term *t = p->t;
        if (p->explicit_agent) continue;
        char name[48];
        if (!fg_agent(t, name, sizeof name)) {
            if (*p->astate) { p->aname[0] = 0; set_agent(p, "", "", ""); }
            continue;
        }
        char *text = term_text(t, t->scrolled + MAX(0, t->rows - 20), 0, t->scrolled + t->rows - 1, t->cols - 1, false);
        const char *state;
        static const char *blocked_pat[] = {"Do you want", "(y/n)", "[y/N]", "[Y/n]", "Allow ", "Approve", "approve this",
                                            "Press enter to confirm", "Waiting for your", "Would you like", NULL};
        static const char *work_pat[] = {"esc to interrupt", "Esc to interrupt", "ctrl+c to interrupt", "to cancel)", NULL};
        bool blocked = false, working = now - t->last_output < 1500;
        for (int k = 0; blocked_pat[k] && !blocked; k++) blocked = strstr(text, blocked_pat[k]) != NULL;
        for (int k = 0; work_pat[k] && !working; k++) working = strstr(text, work_pat[k]) != NULL;
        free(text);
        if (blocked && !working) state = "blocked";
        else if (working) state = "working";
        else if (!strcmp(p->astate, "working")) state = "done";
        else if (!strcmp(p->astate, "done") && !pane_focused(p)) state = "done";
        else state = "idle";
        if (strcmp(state, p->astate) || strcmp(name, p->aname)) set_agent(p, state, name, "");
    }
}

/* ================================================================ panes */
static void pane_env(Pane *p, char **env, char *store, size_t n) {
    snprintf(store, n, "ASTERM_SOCKET=%s", ctl_path());
    size_t l = strlen(store) + 1;
    snprintf(store + l, n - l, "ASTERM_PANE_ID=%d", p->id);
    size_t l2 = l + strlen(store + l) + 1;
    snprintf(store + l2, n - l2, "ASTERM_TAB_ID=%d", p->tab->id);
    env[0] = store;
    env[1] = store + l;
    env[2] = store + l2;
    env[3] = NULL;
}

static void cwd_of(Pane *p, char *out, size_t n) {
    *out = 0;
    if (!p) return;
    pid_t pg = tcgetpgrp(p->t->fd);
    char link[64];
    snprintf(link, sizeof link, "/proc/%d/cwd", pg > 0 ? pg : p->t->pid);
    ssize_t r = readlink(link, out, n - 1);
    if (r > 0) out[r] = 0;
    else snprintf(out, n, "%s", p->t->cwd);
}

static Pane *pane_new(Tab *tab, const char *cmd, const char *cwd, int cols, int rows) {
    Pane *p = xcalloc(1, sizeof *p);
    p->id = ++A.next_pane_id;
    p->tab = tab;
    char *env[4], store[1024];
    pane_env(p, env, store, sizeof store);
    p->t = term_new(cols, rows, fm.cw, fm.ch, cmd, cwd, env);
    p->t->owner = p;
    ctl_emit("pane.created", p->id, NULL);
    return p;
}

static void pane_free(Pane *p) {
    if (A.sel_pane == p) { A.sel_pane = NULL; A.sel_active = false; }
    if (A.mouse_pane == p) A.mouse_pane = NULL;
    int id = p->id;
    term_free(p->t);
    free(p);
    ctl_emit("pane.closed", id, NULL);
    ctl_agent_changed(id);
}

static Tab *tab_new(const char *cmd, const char *cwd) {
    if (A.ntabs >= (int)ARRLEN(A.tabs)) return NULL;
    Tab *t = xcalloc(1, sizeof *t);
    t->id = ++A.next_tab_id;
    t->root = xcalloc(1, sizeof(Node));
    int cols = MAX(2, (A.W - 2 * cfg.padding) / fm.cw), rows = MAX(1, (A.H - 2 * cfg.padding - fm.ch) / fm.ch);
    t->root->p = pane_new(t, cmd, cwd, cols, rows);
    t->focus = t->root->p;
    A.tabs[A.ntabs++] = t;
    A.cur = A.ntabs - 1;
    layout();
    return t;
}

int app_new_tab(const char *cmd, const char *cwd, const char *label) {
    char dir[PATH_MAX];
    if (!cwd || !*cwd) { cwd_of(app_focused(), dir, sizeof dir); cwd = dir; }
    Tab *t = tab_new(cmd, cwd);
    if (!t) return -1;
    if (label) snprintf(t->label, sizeof t->label, "%s", label);
    return t->focus->id;
}

int app_split(Pane *p, int dir, const char *cmd, const char *cwd) {
    if (!p) p = app_focused();
    if (!p) return -1;
    Tab *tab = p->tab;
    Node *n = find_node(tab->root, p);
    if (!n) return -1;
    if (dir == 0) dir = p->w >= p->h * 1.2 ? 1 : 2;
    char d[PATH_MAX];
    if (!cwd || !*cwd) { cwd_of(p, d, sizeof d); cwd = d; }
    Node *a = xcalloc(1, sizeof *a), *b = xcalloc(1, sizeof *b);
    a->p = p;
    a->parent = b->parent = n;
    b->p = pane_new(tab, cmd, cwd, p->t->cols / (dir == 1 ? 2 : 1), p->t->rows / (dir == 2 ? 2 : 1));
    n->kind = dir;
    n->ratio = 0.5f;
    n->a = a;
    n->b = b;
    n->p = NULL;
    tab->focus = b->p;
    tab->zoom = NULL;
    layout();
    return b->p->id;
}

static void tab_close(int idx) {
    Tab *t = A.tabs[idx];
    Pane *ps[256];
    int k = 0;
    collect(t->root, ps, &k, 256);
    for (int i = 0; i < k; i++) pane_free(ps[i]);
    /* free nodes */
    Node *stack[512];
    int sp = 0;
    stack[sp++] = t->root;
    while (sp) {
        Node *n = stack[--sp];
        if (n->a) stack[sp++] = n->a;
        if (n->b) stack[sp++] = n->b;
        free(n);
    }
    free(t);
    memmove(&A.tabs[idx], &A.tabs[idx + 1], (A.ntabs - idx - 1) * sizeof(Tab *));
    A.ntabs--;
    if (A.cur >= A.ntabs) A.cur = A.ntabs - 1;
    if (A.ntabs == 0) A.quit = true;
    else layout();
}

void app_close_pane(Pane *p) {
    Tab *tab = p->tab;
    Node *n = find_node(tab->root, p);
    if (!n) return;
    if (n == tab->root) {
        for (int i = 0; i < A.ntabs; i++)
            if (A.tabs[i] == tab) { tab_close(i); return; }
        return;
    }
    Node *par = n->parent, *sib = par->a == n ? par->b : par->a;
    /* replace parent with sibling */
    par->kind = sib->kind;
    par->ratio = sib->ratio;
    par->a = sib->a;
    par->b = sib->b;
    par->p = sib->p;
    if (par->a) par->a->parent = par;
    if (par->b) par->b->parent = par;
    free(sib);
    free(n);
    if (tab->zoom == p) tab->zoom = NULL;
    if (tab->focus == p) {
        Pane *ps[1];
        int k = 0;
        collect(par, ps, &k, 1);
        tab->focus = ps[0];
    }
    pane_free(p);
    layout();
}

void app_focus_pane(Pane *p) {
    for (int i = 0; i < A.ntabs; i++)
        if (A.tabs[i] == p->tab) A.cur = i;
    Pane *old = p->tab->focus;
    if (old != p) {
        if (old && A.focused) term_focus(old->t, false);
        p->tab->focus = p;
        if (A.focused) term_focus(p->t, true);
    }
    p->attention = false;
    if (!strcmp(p->astate, "done") && !p->explicit_agent) set_agent(p, "idle", p->aname, "");
    if (p->tab->zoom && p->tab->zoom != p) p->tab->zoom = NULL;
    layout();
}

/* ================================================================ layout */
static int tabbar_h(void) {
    bool show = cfg.tab_bar == 2 || (cfg.tab_bar == 1 && A.ntabs > 1);
    return show ? fm.ch + 2 * A.scale : 0;
}

static void layout_node(Node *n, int x, int y, int w, int h) {
    n->x = x; n->y = y; n->w = w; n->h = h;
    if (n->kind == 0) {
        Pane *p = n->p;
        p->x = x; p->y = y; p->w = w; p->h = h;
        int cols = MAX(2, (w - 2 * cfg.padding * A.scale) / fm.cw);
        int rows = MAX(1, (h - 2 * cfg.padding * A.scale) / fm.ch);
        if (cols != p->t->cols || rows != p->t->rows || fm.cw != p->t->cw || fm.ch != p->t->ch)
            term_resize(p->t, cols, rows, fm.cw, fm.ch);
        return;
    }
    int bw = MAX(1, A.scale);
    if (n->kind == 1) {
        int aw = (int)((w - bw) * n->ratio);
        layout_node(n->a, x, y, aw, h);
        layout_node(n->b, x + aw + bw, y, w - aw - bw, h);
    } else {
        int ah = (int)((h - bw) * n->ratio);
        layout_node(n->a, x, y, w, ah);
        layout_node(n->b, x, y + ah + bw, w, h - ah - bw);
    }
}

static void layout(void) {
    int th = tabbar_h();
    for (int i = 0; i < A.ntabs; i++) {
        Tab *t = A.tabs[i];
        if (t->zoom) {
            layout_node(t->root, 0, 0, A.W, A.H - th); /* keep others sized */
            Node *z = find_node(t->root, t->zoom);
            if (z) layout_node(z, 0, 0, A.W, A.H - th);
        } else layout_node(t->root, 0, 0, A.W, A.H - th);
    }
    A.dirty = true;
}

static Pane *pane_at(double x, double y) {
    Tab *t = cur_tab();
    if (!t) return NULL;
    if (t->zoom) return t->zoom;
    Pane *ps[256];
    int k = 0;
    collect(t->root, ps, &k, 256);
    for (int i = 0; i < k; i++)
        if (x >= ps[i]->x && x < ps[i]->x + ps[i]->w && y >= ps[i]->y && y < ps[i]->y + ps[i]->h) return ps[i];
    return NULL;
}

static Node *divider_at(Node *n, double x, double y) {
    if (!n || n->kind == 0) return NULL;
    int tol = 4 * A.scale;
    if (n->kind == 1) {
        double dx = n->a->x + n->a->w;
        if (fabs(x - dx) <= tol && y >= n->y && y < n->y + n->h) return n;
    } else {
        double dy = n->a->y + n->a->h;
        if (fabs(y - dy) <= tol && x >= n->x && x < n->x + n->w) return n;
    }
    Node *r = divider_at(n->a, x, y);
    return r ? r : divider_at(n->b, x, y);
}

static void focus_dir(int dx, int dy) {
    Tab *t = cur_tab();
    if (!t || t->zoom) return;
    Pane *f = t->focus, *best = NULL;
    double bd = 1e18;
    Pane *ps[256];
    int k = 0;
    collect(t->root, ps, &k, 256);
    double fx = f->x + f->w / 2.0, fy = f->y + f->h / 2.0;
    for (int i = 0; i < k; i++) {
        Pane *p = ps[i];
        if (p == f) continue;
        bool ok = dx > 0 ? p->x >= f->x + f->w : dx < 0 ? p->x + p->w <= f->x : dy > 0 ? p->y >= f->y + f->h : p->y + p->h <= f->y;
        if (!ok) continue;
        bool overlap = dx ? (p->y < f->y + f->h && p->y + p->h > f->y) : (p->x < f->x + f->w && p->x + p->w > f->x);
        double d = fabs(p->x + p->w / 2.0 - fx) + fabs(p->y + p->h / 2.0 - fy) + (overlap ? 0 : 1e6);
        if (d < bd) { bd = d; best = p; }
    }
    if (best) app_focus_pane(best);
}

/* ================================================================ selection */
static void sel_norm(int64_t *r0, int *c0, int64_t *r1, int *c1) {
    *r0 = A.sr0; *c0 = A.sc0; *r1 = A.sr1; *c1 = A.sc1;
    if (*r0 > *r1 || (*r0 == *r1 && *c0 > *c1)) {
        int64_t tr = *r0; *r0 = *r1; *r1 = tr;
        int tc = *c0; *c0 = *c1; *c1 = tc;
    }
    if (A.sel_mode == 3) { *c0 = 0; *c1 = INT_MAX / 2; }
}

static bool in_sel(Pane *p, int64_t row, int col) {
    if (!A.sel_active || A.sel_pane != p) return false;
    int64_t r0, r1;
    int c0, c1;
    sel_norm(&r0, &c0, &r1, &c1);
    if (row < r0 || row > r1) return false;
    if (row == r0 && col < c0) return false;
    if (row == r1 && col > c1) return false;
    return true;
}

static bool is_word(uint32_t c) { return c && c != ' ' && !strchr("\t\"'`()[]{}<>|,;", (int)(c < 128 ? c : 'a')); }

static void sel_word(Term *t, int64_t row, int col, int *a, int *b) {
    Line *l = term_line_abs(t, row);
    *a = *b = col;
    if (!l || col >= l->cols) return;
    bool w = is_word(l->c[col].ch);
    while (*a > 0 && is_word(l->c[*a - 1].ch) == w && (w || !l->c[*a - 1].ch || l->c[*a - 1].ch == ' ')) (*a)--;
    while (*b < MIN(l->cols, t->cols) - 1 && is_word(l->c[*b + 1].ch) == w && (w || !l->c[*b + 1].ch || l->c[*b + 1].ch == ' ')) (*b)++;
}

static char *sel_text(void) {
    if (!A.sel_active || !A.sel_pane) return NULL;
    int64_t r0, r1;
    int c0, c1;
    sel_norm(&r0, &c0, &r1, &c1);
    return term_text(A.sel_pane->t, r0, c0, r1, MIN(c1, A.sel_pane->t->cols - 1), false);
}

/* ================================================================ rendering */
static uint32_t mix(uint32_t a, uint32_t b, float t) {
    uint32_t r = 0xFF000000u;
    for (int s = 0; s < 24; s += 8) {
        float va = (a >> s & 255), vb = (b >> s & 255);
        r |= (uint32_t)(va + (vb - va) * t) << s;
    }
    return r;
}

static float draw_text(int layer, float x, float y, const char *s, uint32_t fg, float maxx) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = *p;
        int len = 1;
        if (cp >= 0xF0) { cp = (cp & 7) << 18 | (p[1] & 63) << 12 | (p[2] & 63) << 6 | (p[3] & 63); len = 4; }
        else if (cp >= 0xE0) { cp = (cp & 15) << 12 | (p[1] & 63) << 6 | (p[2] & 63); len = 3; }
        else if (cp >= 0xC0) { cp = (cp & 31) << 6 | (p[1] & 63); len = 2; }
        for (int i = 1; i < len; i++) if (!p[i]) return x;
        p += len;
        int w = MAX(1, cwidth(cp));
        if (x + w * fm.cw > maxx) break;
        if (cp != ' ') {
            int face = font_face_for(cp, 0);
            const GlyphInfo *g = font_glyph(face, font_glyph_index(face, cp), w);
            if (g->valid == 1)
                r_quad(layer, x + g->left, y + fm.baseline - g->top, g->w, g->h, g->u0, g->v0, g->u1, g->v1,
                       g->colored ? 0xFFFFFFFF : fg, g->colored ? M_COLOR : M_MASK);
        }
        x += w * fm.cw;
    }
    return x;
}

static uint32_t agent_color(const char *st) {
    if (!strcmp(st, "blocked")) return cfg.agent_blocked;
    if (!strcmp(st, "working")) return cfg.agent_working;
    if (!strcmp(st, "done")) return cfg.agent_done;
    if (!strcmp(st, "idle")) return cfg.agent_idle;
    return 0;
}

static void draw_deco(int ul, float x, float y, float w, uint32_t col, int col_idx) {
    int th = fm.ul_thick;
    float uy = y + fm.ul_pos;
    switch (ul) {
    case 1: r_rect(L_TEXT, x, uy, w, th, col); break;
    case 2: r_rect(L_TEXT, x, uy, w, th, col); r_rect(L_TEXT, x, MIN(uy + th * 2, y + fm.ch - th), w, th, col); break;
    case 3: {
        float h = th * 4 + 1;
        float ph = col_idx * 3.14159265f, cells = w / fm.cw;
        r_quad(L_TEXT, x, MIN(uy - th, y + fm.ch - h), w, h, ph, 0, ph + cells * 3.14159265f, 1, col, M_CURLY);
        break;
    }
    case 4: for (float d = 0; d < w; d += th * 2) r_rect(L_TEXT, x + d, uy, th, th, col); break;
    case 5: r_rect(L_TEXT, x, uy, w * 0.4f, th, col); r_rect(L_TEXT, x + w * 0.55f, uy, w * 0.4f, th, col); break;
    }
}

/* kitty-style cursor trail. A jump (after the cursor sat still for cursor_trail ms, over
   more than cursor_trail_start_threshold cells) leaves the four corners behind; each
   chases its target with exponential decay, leading corners fast and trailing ones slow,
   so the quad stretches into a smear and collapses onto the cursor. */
static void cursor_trail(Pane *p, bool on, int cx, int cy, float x, float y, float w, float h, uint32_t col) {
    uint64_t now = now_ms();
    const float tg[4][2] = {{x, y}, {x + w, y}, {x, y + h}, {x + w, y + h}};
    if (!cfg.trail_ms || !on || !p->tr_init) {
        memcpy(p->tr, tg, sizeof tg);
        p->tr_on = false;
        p->tr_init = on;
        p->tr_cx = cx; p->tr_cy = cy;
        p->tr_still = p->tr_last = now;
        return;
    }
    if (cx != p->tr_cx || cy != p->tr_cy) {
        float d = hypotf(cx - p->tr_cx, cy - p->tr_cy);
        if (!p->tr_on && (now - p->tr_still < (uint64_t)cfg.trail_ms || d <= cfg.trail_threshold))
            memcpy(p->tr, tg, sizeof tg); /* small or rapid move: no trail */
        else if (!p->tr_on) { p->tr_on = true; p->tr_last = now; }
        p->tr_cx = cx; p->tr_cy = cy;
        p->tr_still = now;
    }
    if (!p->tr_on) return;
    float dt = MIN(now - p->tr_last, 100) / 1000.0f;
    p->tr_last = now;
    /* movement direction: from the trail's centre to the cursor's */
    float mx = x + w / 2 - (p->tr[0][0] + p->tr[3][0]) / 2, my = y + h / 2 - (p->tr[0][1] + p->tr[3][1]) / 2;
    float ml = hypotf(mx, my);
    bool done = true;
    for (int i = 0; i < 4; i++) {
        float ox = tg[i][0] - (x + w / 2), oy = tg[i][1] - (y + h / 2), ol = hypotf(ox, oy);
        float dot = ml > 0 && ol > 0 ? (ox * mx + oy * my) / (ol * ml) : 1; /* 1 = leading corner */
        float decay = cfg.trail_fast + (cfg.trail_slow - cfg.trail_fast) * (1 - dot) / 2;
        float k = 1 - exp2f(-10 * dt / decay);
        for (int a = 0; a < 2; a++) {
            p->tr[i][a] += (tg[i][a] - p->tr[i][a]) * k;
            if (fabsf(tg[i][a] - p->tr[i][a]) > 0.5f) done = false;
        }
    }
    if (done) { memcpy(p->tr, tg, sizeof tg); p->tr_on = false; return; }
    /* M_QUAD: corners TL, TR, BL, BR packed into the rect and uv slots */
    r_quad(L_BG, p->tr[0][0], p->tr[0][1], p->tr[1][0], p->tr[1][1], p->tr[2][0], p->tr[2][1], p->tr[3][0], p->tr[3][1], col, M_QUAD);
    A.dirty = true; /* keep animating */
}

static void draw_pane(Pane *p, bool focused) {
    Term *t = p->t;
    int pad = cfg.padding * A.scale;
    float ox = p->x + pad, oy = p->y + pad;
    float cx0 = p->x, cy0 = p->y, cx1 = p->x + p->w, cy1 = p->y + p->h;
    if (t->dbg != cfg.bg) r_rect(L_BG, p->x, p->y, p->w, p->h, translucent(t->dbg));
    int64_t base = t->scrolled - t->view;
    bool rev = t->modes & M_REVERSE;
    bool blink_on = true;
    float blink_a = 1; /* cursor visibility 0..1 (fading blink) */
    int cstyle = t->cursor_style ? t->cursor_style : (cfg.cursor_shape ? cfg.cursor_shape : 1);
    if (cfg.cursor_blink && (cstyle & 1) && focused && A.focused) {
        uint64_t since = now_ms() - A.blink_epoch;
        float ph = since / (cfg.blink_interval * 1000.0f); /* phase: even = on, odd = off */
        if (since <= 15000) {
            if (cfg.blink_ease) {
                blink_a = 0.5f + 0.5f * cosf((float)M_PI * fmodf(ph, 2.0f));
                blink_on = blink_a > 0.01f;
            } else blink_on = (int)ph % 2 == 0;
        }
    }
    bool show_cursor = t->view == 0 && (t->modes & M_SHOWCUR);
    int cur_x = t->c.x, cur_y = t->c.y;
    Line *cl = t->scr[cur_y];
    bool cur_wide = cl->c[cur_x].attr & A_WIDE;
    bool block_cursor = show_cursor && focused && A.focused && cstyle <= 2 && blink_on && blink_a > 0.5f;

    for (int y = 0; y < t->rows; y++) {
        int64_t row = base + y;
        Line *l = term_line_abs(t, row);
        if (!l) continue;
        if (l->dirty || l->font_gen != font_gen) font_shape_line(l, t->cols);
        int cols = MIN(t->cols, l->cols);
        float py = oy + y * fm.ch;
        /* backgrounds (merged runs) */
        int run_start = 0;
        uint32_t run_col = 0;
        bool run_on = false;
        for (int x = 0; x <= cols; x++) {
            uint32_t bg = 0;
            bool on = false;
            if (x < cols) {
                Cell *c = &l->c[x];
                bool r = ((c->attr & A_REVERSE) != 0) ^ rev;
                bool sel = in_sel(p, row, x);
                if (sel) { bg = cfg.sel_bg; on = true; }
                else if (r) { bg = term_color(t, c->fg, true, c->attr); on = true; }
                else if (c->bg) { bg = term_color(t, c->bg, false, c->attr); on = bg != t->dbg; }
            }
            if (run_on && (!on || bg != run_col || x == cols)) {
                r_rect(L_BG, ox + run_start * fm.cw, py, (x - run_start) * fm.cw, fm.ch, run_col);
                run_on = false;
            }
            if (on && !run_on) { run_on = true; run_start = x; run_col = bg; }
        }
        /* glyphs */
        for (int i = 0; i < l->nsg; i++) {
            SGlyph *g = &l->sg[i];
            if (g->col >= cols) continue;
            Cell *c = &l->c[g->col];
            if (c->attr & A_INVIS) continue;
            uint32_t fg;
            bool r = ((c->attr & A_REVERSE) != 0) ^ rev;
            if (in_sel(p, row, g->col)) fg = cfg.sel_fg;
            else if (r) fg = c->bg ? term_color(t, c->bg, false, c->attr) : t->dbg;
            else fg = term_color(t, c->fg, true, c->attr);
            if (c->attr & A_DIM) fg = mix(fg, t->dbg, 0.45f);
            if (block_cursor && y == cur_y && (g->col == cur_x || (cur_wide && g->col == cur_x + 1))) fg = cfg.cursor_text;
            int nc = g->face == FACE_BOX ? 1 : ((c->attr & A_WIDE) ? 2 : 1);
            const GlyphInfo *gi = font_glyph(g->face, g->glyph, nc);
            if (gi->valid != 1) continue;
            r_quad(L_TEXT, ox + g->col * fm.cw + gi->left + g->xoff, py + fm.baseline - gi->top - g->yoff, gi->w, gi->h,
                   gi->u0, gi->v0, gi->u1, gi->v1, gi->colored ? 0xFFFFFFFF : fg, gi->colored ? M_COLOR : M_MASK);
        }
        /* decorations */
        for (int x = 0; x < cols; x++) {
            Cell *c = &l->c[x];
            uint16_t a = c->attr;
            if (!(a & (A_UL_MASK | A_STRIKE | A_OVERLINE)) || (a & A_WCONT)) continue;
            uint32_t fg = term_color(t, c->fg, true, a);
            if (in_sel(p, row, x)) fg = cfg.sel_fg;
            float w = (a & A_WIDE) ? fm.cw * 2 : fm.cw, px = ox + x * fm.cw;
            if (A_UL(a)) draw_deco(A_UL(a), px, py, w, c->ul ? term_color(t, c->ul, true, 0) : fg, x);
            if (a & A_STRIKE) r_rect(L_TEXT, px, py + fm.strike_pos, w, fm.ul_thick, fg);
            if (a & A_OVERLINE) r_rect(L_TEXT, px, py, w, fm.ul_thick, fg);
        }
    }
    /* cursor */
    bool active = focused && A.focused;
    int shape = active || cfg.cursor_unfocused < 0 ? cstyle : cfg.cursor_unfocused; /* 0 = hollow */
    float x = ox + cur_x * fm.cw, y = oy + cur_y * fm.ch, w = cur_wide ? fm.cw * 2 : fm.cw;
    int th = MAX(1, fm.ul_thick) * (A.scale > 1 ? 1 : 2);
    float rx = x, ry = y, rw = w, rh = fm.ch; /* drawn rect: what the trail chases */
    if (shape >= 3 && shape <= 4) { ry = y + fm.ch - th; rh = th; }
    else if (shape >= 5) rw = th;
    if (show_cursor && blink_on) {
        uint32_t cc = t->dcur;
        if (blink_a < 1) cc = (cc & 0xFFFFFF) | (uint32_t)((cc >> 24) * blink_a) << 24;
        if (shape == 0) {
            r_rect(L_TEXT, x, y, w, 1 * A.scale, cc); r_rect(L_TEXT, x, y + fm.ch - A.scale, w, A.scale, cc);
            r_rect(L_TEXT, x, y, A.scale, fm.ch, cc); r_rect(L_TEXT, x + w - A.scale, y, A.scale, fm.ch, cc);
        } else r_rect(shape <= 2 ? L_BG : L_TEXT, rx, ry, rw, rh, cc);
    }
    cursor_trail(p, show_cursor && active, cur_x, cur_y, rx, ry, rw, rh, t->dcur);
    /* images & videos (sorted by z) */
    Placement *pl[512];
    int np = 0;
    for (Placement *q = t->gfx.places; q && np < 512; q = q->next)
        if (q->alt == t->altscreen) pl[np++] = q;
    for (int i = 1; i < np; i++)
        for (int j = i; j > 0 && pl[j - 1]->z > pl[j]->z; j--) { Placement *tmp = pl[j]; pl[j] = pl[j - 1]; pl[j - 1] = tmp; }
    for (int i = 0; i < np; i++) {
        Placement *q = pl[i];
        int64_t sr = q->row - base;
        if (sr + q->rows < 0 || sr >= t->rows) continue;
        Image *img = gfx_image(t, q->image_id);
        if (!img) continue;
        if (img->video) video_present(img->video); /* swaps in the newest GPU-rendered frame */
        if (!img->tex) continue;
        float sx = q->sx, sy = q->sy, sw = q->sw ? q->sw : img->w - sx, sh = q->sh ? q->sh : img->h - sy;
        float x = ox + q->col * fm.cw + q->xoff, y = oy + sr * fm.ch + q->yoff;
        float w = q->scaled ? q->cols * fm.cw - q->xoff : sw, h = q->scaled ? q->rows * fm.ch - q->yoff : sh;
        r_image(img->tex, q->z >= 0, x, y, w, h, sx / img->w, sy / img->h, (sx + sw) / img->w, (sy + sh) / img->h,
                img->video != NULL, cx0, cy0, cx1, cy1);
    }
    /* scrollback indicator */
    if (t->view) {
        float frac = (float)t->view / MAX(1, t->sb_len);
        float bh = MAX(fm.ch, p->h * t->rows / (float)(t->rows + t->sb_len));
        r_rect(L_UI, p->x + p->w - 3 * A.scale, p->y + (p->h - bh) * (1 - frac), 3 * A.scale, bh, 0xA0808080);
    }
}

static void draw_borders(Node *n) {
    if (!n || n->kind == 0) return;
    int bw = MAX(1, A.scale);
    if (n->kind == 1) r_rect(L_BG, n->a->x + n->a->w, n->y, bw, n->h, cfg.border);
    else r_rect(L_BG, n->x, n->a->y + n->a->h, n->w, bw, cfg.border);
    draw_borders(n->a);
    draw_borders(n->b);
}

static const char *tab_state(Tab *t) {
    Pane *ps[256];
    int k = 0;
    collect(t->root, ps, &k, 256);
    static const char *prio[] = {"blocked", "done", "working", "idle"};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < k; j++)
            if (!strcmp(ps[j]->astate, prio[i])) return prio[i];
    return "";
}

static void draw_tabbar(void) {
    int th = tabbar_h();
    if (!th) return;
    float y = A.H - th;
    r_rect(L_UI, 0, y, A.W, th, translucent(cfg.tab_bg));
    float x = 0, ty = y + A.scale;
    for (int i = 0; i < A.ntabs; i++) {
        Tab *t = A.tabs[i];
        bool act = i == A.cur;
        char label[160];
        const char *title = *t->label ? t->label : t->focus->t->title;
        if (!*title) title = "shell";
        snprintf(label, sizeof label, " %d %s ", i + 1, title);
        const char *st = tab_state(t);
        float tw = MIN((float)A.W / A.ntabs, (float)fm.cw * 28);
        if (act) r_rect(L_UI, x, y, tw - A.scale, th, cfg.tab_active_bg);
        float tx = x;
        if (*st) {
            uint32_t c = agent_color(st);
            float d = fm.ch * 0.4f;
            r_rect(L_UI, x + fm.cw * 0.5f, ty + (fm.ch - d) / 2, d, d, c);
            tx += fm.cw * 1.2f;
        }
        draw_text(L_UI, tx, ty, label, act ? cfg.tab_active_fg : cfg.tab_fg, x + tw - fm.cw);
        x += tw;
    }
}

static void draw_toasts(void) {
    uint64_t now = now_ms();
    int k = 0;
    for (int i = 0; i < A.ntoasts; i++)
        if (A.toasts[i].until > now) A.toasts[k++] = A.toasts[i];
    A.ntoasts = k;
    float y = 8 * A.scale;
    for (int i = 0; i < A.ntoasts; i++) {
        Toast *t = &A.toasts[i];
        int len = MAX((int)strlen(t->title), (int)strlen(t->body));
        float w = MIN(A.W - 16.0f * A.scale, (MIN(len, 60) + 2) * (float)fm.cw);
        float h = fm.ch * (*t->body ? 2 : 1) + 8 * A.scale;
        float x = A.W - w - 8 * A.scale;
        r_rect(L_UI, x, y, w, h, 0xF0202028);
        r_rect(L_UI, x, y, 3 * A.scale, h, cfg.border_active);
        draw_text(L_UI, x + fm.cw, y + 4 * A.scale, t->title, 0xFFFFFFFF, x + w);
        if (*t->body) draw_text(L_UI, x + fm.cw, y + 4 * A.scale + fm.ch, t->body, 0xFFB0B0B0, x + w);
        y += h + 6 * A.scale;
    }
}

static void render(void) {
    if (!r_begin(cfg.bg)) return;
    Tab *tab = cur_tab();
    if (tab) {
        if (tab->zoom) draw_pane(tab->zoom, true);
        else {
            Pane *ps[256];
            int k = 0;
            collect(tab->root, ps, &k, 256);
            for (int i = 0; i < k; i++) {
                Pane *p = ps[i];
                draw_pane(p, p == tab->focus);
                if (*p->astate && k > 1) {
                    uint32_t c = agent_color(p->astate);
                    if (c) r_rect(L_UI, p->x, p->y, p->w / 4.0f, 2 * A.scale, c);
                }
            }
            draw_borders(tab->root);
            if (k > 1) {
                Pane *f = tab->focus;
                int b = A.scale;
                r_rect(L_UI, f->x, f->y, f->w, b, cfg.border_active);
                r_rect(L_UI, f->x, f->y + f->h - b, f->w, b, cfg.border_active);
                r_rect(L_UI, f->x, f->y, b, f->h, cfg.border_active);
                r_rect(L_UI, f->x + f->w - b, f->y, b, f->h, cfg.border_active);
            }
        }
        Pane *ps[256];
        int k = 0;
        collect(tab->root, ps, &k, 256);
        for (int i = 0; i < k; i++) ps[i]->t->dirty = false;
    }
    draw_tabbar();
    draw_toasts();
    r_end();
}

/* ================================================================ actions */
static void set_font(float pt) {
    A.font_pt = CLAMP(pt, 4, 200);
    font_set_size(A.font_pt, A.scale);
    layout();
}

/* SIGUSR1 reloads the config, like kitty (theme generators such as matugen send it) */
static volatile sig_atomic_t reload_req;
static void on_sigusr1(int s) {
    (void)s;
    reload_req = 1;
    if (A.wakefd > 0) { uint64_t one = 1; ssize_t r = write(A.wakefd, &one, sizeof one); (void)r; }
}

/* ---- config file watching: themers (matugen, DMS, wallust...) rewrite included files;
   watch each file's directory (editors and generators replace by rename) and reload. */
static int cfg_ino = -1;
static uint64_t cfg_reload_at;

static void watch_config(void) {
    if (cfg_ino >= 0) close(cfg_ino); /* drops every old watch */
    cfg_ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (cfg_ino < 0) return;
    for (int i = 0; i < cfg_nfiles; i++) {
        char dir[512];
        snprintf(dir, sizeof dir, "%s", cfg_files[i]);
        char *sl = strrchr(dir, '/');
        if (!sl) strcpy(dir, ".");
        else *sl = 0;
        inotify_add_watch(cfg_ino, *dir ? dir : "/", IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
    }
}

static void config_changed(void) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t n;
    while ((n = read(cfg_ino, buf, sizeof buf)) > 0)
        for (char *p = buf; p < buf + n;) {
            struct inotify_event *e = (struct inotify_event *)p;
            p += sizeof *e + e->len;
            if (!e->len) continue;
            for (int i = 0; i < cfg_nfiles; i++) {
                const char *sl = strrchr(cfg_files[i], '/');
                if (!strcmp(sl ? sl + 1 : cfg_files[i], e->name)) cfg_reload_at = now_ms() + 150; /* debounce */
            }
        }
}

static void reload_config(void) {
    config_load(A.cfgpath);
    font_init(A.scale);
    A.font_pt = cfg.font_size;
    Pane *ps[256];
    int n = app_list_panes(ps, 256);
    for (int i = 0; i < n; i++) term_reset_colors(ps[i]->t);
    wl_update_effects();
    watch_config(); /* includes may have changed */
    layout();
    A.dirty = true;
}

static void next_agent(void) {
    Pane *ps[256];
    int n = app_list_panes(ps, 256);
    Pane *f = app_focused();
    int start = 0;
    for (int i = 0; i < n; i++) if (ps[i] == f) start = i;
    for (int pass = 0; pass < 2; pass++)
        for (int k = 1; k <= n; k++) {
            Pane *p = ps[(start + k) % n];
            if ((pass == 0 && !strcmp(p->astate, "blocked")) || (pass == 1 && (p->attention || !strcmp(p->astate, "done")))) {
                app_focus_pane(p);
                return;
            }
        }
}

static void new_window(void) {
    char cwd[PATH_MAX];
    cwd_of(app_focused(), cwd, sizeof cwd);
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        if (fork() == 0) {
            if (*cwd && chdir(cwd)) {}
            execl("/proc/self/exe", "asterm", (char *)NULL);
            _exit(1);
        }
        _exit(0);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
}

static void do_action(Bind *b) {
    Pane *f = app_focused();
    Tab *t = cur_tab();
    switch (b->action) {
    case ACT_COPY: { char *s = sel_text(); if (s && *s) wl_set_clipboard(s); free(s); break; }
    case ACT_PASTE: wl_request_paste(); break;
    case ACT_NEW_TAB: app_new_tab(NULL, NULL, NULL); break;
    case ACT_CLOSE_TAB: if (t) tab_close(A.cur); break;
    case ACT_NEXT_TAB: if (A.ntabs) { A.cur = (A.cur + 1) % A.ntabs; layout(); } break;
    case ACT_PREV_TAB: if (A.ntabs) { A.cur = (A.cur + A.ntabs - 1) % A.ntabs; layout(); } break;
    case ACT_GOTO_TAB: if (b->arg >= 1 && b->arg <= A.ntabs) { A.cur = b->arg - 1; layout(); } break;
    case ACT_SPLIT: app_split(f, 0, NULL, NULL); break;
    case ACT_SPLIT_RIGHT: app_split(f, 1, NULL, NULL); break;
    case ACT_SPLIT_DOWN: app_split(f, 2, NULL, NULL); break;
    case ACT_CLOSE_PANE: if (f) app_close_pane(f); break;
    case ACT_FOCUS_LEFT: focus_dir(-1, 0); break;
    case ACT_FOCUS_RIGHT: focus_dir(1, 0); break;
    case ACT_FOCUS_UP: focus_dir(0, -1); break;
    case ACT_FOCUS_DOWN: focus_dir(0, 1); break;
    case ACT_ZOOM: if (t) { t->zoom = t->zoom ? NULL : t->focus; layout(); } break;
    case ACT_SCROLL_UP: if (f) term_scroll_view(f->t, 1); break;
    case ACT_SCROLL_DOWN: if (f) term_scroll_view(f->t, -1); break;
    case ACT_PAGE_UP: if (f) term_scroll_view(f->t, f->t->rows - 1); break;
    case ACT_PAGE_DOWN: if (f) term_scroll_view(f->t, -(f->t->rows - 1)); break;
    case ACT_SCROLL_TOP: if (f) term_scroll_view(f->t, f->t->sb_len); break;
    case ACT_SCROLL_BOTTOM: if (f) term_scroll_view(f->t, -f->t->view); break;
    case ACT_FONT_INC: set_font(A.font_pt + 1); break;
    case ACT_FONT_DEC: set_font(A.font_pt - 1); break;
    case ACT_FONT_RESET: set_font(cfg.font_size); break;
    case ACT_RELOAD: reload_config(); app_notify("asterm", "configuration reloaded"); break;
    case ACT_SEND_TEXT: if (f && b->text) term_write(f->t, b->text, strlen(b->text)); break;
    case ACT_NEXT_AGENT: next_agent(); break;
    case ACT_NEW_WINDOW: new_window(); break;
    case ACT_OPACITY: {
        /* "+0.05" / "-0.05" relative, "0.8" absolute, "default" back to config */
        const char *s = b->text ? b->text : "";
        float v = !*s || !strcmp(s, "default") ? cfg.opacity_cfg :
                  (*s == '+' || *s == '-') ? cfg.opacity + (float)atof(s) : (float)atof(s);
        cfg.opacity = CLAMP(v, 0.05f, 1.0f);
        wl_update_effects();
        break;
    }
    }
    A.dirty = true;
}

/* ================================================================ input callbacks */
static void on_key(uint32_t sym, uint32_t mods, const char *utf8, bool release, uint32_t base) {
    Pane *f = app_focused();
    if (!release) {
        uint32_t ls = xkb_keysym_to_lower(sym), lb = xkb_keysym_to_lower(base);
        for (int i = 0; i < cfg.nbinds; i++) {
            Bind *b = &cfg.binds[i];
            if (b->mods == mods && (b->sym == lb || b->sym == ls)) {
                if (b->action != ACT_NONE) { do_action(b); return; }
                break;
            }
        }
    }
    if (!f) return;
    if (!release) {
        A.blink_epoch = now_ms();
        if (sym == XKB_KEY_Shift_L || sym == XKB_KEY_Shift_R || sym == XKB_KEY_Control_L || sym == XKB_KEY_Control_R ||
            sym == XKB_KEY_Alt_L || sym == XKB_KEY_Alt_R || sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R) return;
        if (f->t->view) { f->t->view = 0; f->t->dirty = true; }
        if (A.sel_active && A.sel_pane == f) A.sel_active = false;
        A.dirty = true;
    }
    term_key(f->t, sym, mods, utf8, release);
}

static bool cell_at(Pane *p, double x, double y, int *col, int *row) {
    int pad = cfg.padding * A.scale;
    *col = CLAMP((int)((x - p->x - pad) / fm.cw), 0, p->t->cols - 1);
    *row = CLAMP((int)((y - p->y - pad) / fm.ch), 0, p->t->rows - 1);
    return true;
}

static void on_button(int btn, bool pressed, double x, double y, uint32_t mods) {
    A.mx = x;
    A.my = y;
    if (!pressed && A.resizing) { A.resizing = NULL; return; }
    if (pressed && btn == 0) {
        Node *d = cur_tab() && !cur_tab()->zoom ? divider_at(cur_tab()->root, x, y) : NULL;
        if (d) { A.resizing = d; return; }
    }
    /* tab bar clicks */
    int th = tabbar_h();
    if (pressed && th && y >= A.H - th) {
        float tw = MIN((float)A.W / A.ntabs, (float)fm.cw * 28);
        int i = (int)(x / tw);
        if (i >= 0 && i < A.ntabs) {
            if (btn == 1) tab_close(i);
            else { A.cur = i; layout(); }
        }
        return;
    }
    Pane *p = pressed ? pane_at(x, y) : A.mouse_pane;
    if (!p) return;
    if (pressed && p != app_focused()) app_focus_pane(p);
    int col, row;
    cell_at(p, x, y, &col, &row);
    Term *t = p->t;
    if (!(mods & MOD_SHIFT) && term_mouse(t, btn, col, row, mods, pressed ? 0 : 1)) {
        A.mouse_pane = pressed ? p : NULL;
        A.btn_down = pressed;
        return;
    }
    if (btn == 1 && pressed) { wl_request_paste(); return; }
    if (btn != 0) return;
    A.btn_down = pressed;
    if (pressed) {
        uint64_t now = now_ms();
        A.click_count = now - A.last_click < 400 ? A.click_count % 3 + 1 : 1;
        A.last_click = now;
        A.mouse_pane = p;
        int64_t abs = t->scrolled - t->view + row;
        A.sel_pane = p;
        A.sel_mode = A.click_count;
        A.sr0 = A.sr1 = abs;
        A.sc0 = A.sc1 = col;
        if (A.click_count == 2) sel_word(t, abs, col, &A.sc0, &A.sc1);
        A.sel_active = A.click_count > 1;
    } else {
        if (A.sel_active && cfg.copy_on_select) {
            char *s = sel_text();
            if (s && *s) wl_set_clipboard(s);
            free(s);
        }
        A.mouse_pane = NULL;
    }
    A.dirty = true;
}

static void on_motion(double x, double y, uint32_t mods) {
    A.mx = x;
    A.my = y;
    if (A.resizing) {
        Node *n = A.resizing;
        float r = n->kind == 1 ? (x - n->x) / n->w : (y - n->y) / n->h;
        n->ratio = CLAMP(r, 0.05f, 0.95f);
        layout();
        return;
    }
    Node *d = cur_tab() && !cur_tab()->zoom ? divider_at(cur_tab()->root, x, y) : NULL;
    wl_set_cursor(d ? (d->kind == 1 ? 3 : 4) : 1);
    Pane *p = A.mouse_pane ? A.mouse_pane : pane_at(x, y);
    if (!p) return;
    int col, row;
    cell_at(p, x, y, &col, &row);
    Term *t = p->t;
    if (!(mods & MOD_SHIFT) && t->mouse_mode >= 1002) {
        term_mouse(t, A.btn_down ? 0 : -1, col, row, mods, 2);
        return;
    }
    if (A.btn_down && A.sel_pane == p) {
        /* autoscroll when dragging past edges */
        int pad = cfg.padding * A.scale;
        if (y < p->y + pad) term_scroll_view(t, 1);
        else if (y > p->y + p->h - pad) term_scroll_view(t, -1);
        int64_t abs = t->scrolled - t->view + row;
        if (A.sel_mode == 2) {
            int a, b;
            sel_word(t, abs, col, &a, &b);
            bool fwd = abs > A.sr0 || (abs == A.sr0 && col >= A.sc0);
            A.sr1 = abs;
            A.sc1 = fwd ? b : a;
        } else {
            A.sr1 = abs;
            A.sc1 = col;
        }
        A.sel_active = true;
        A.dirty = true;
    }
}

static void on_scroll(double dy, bool discrete, double x, double y, uint32_t mods) {
    Pane *p = pane_at(x, y);
    if (!p) return;
    Term *t = p->t;
    int lines;
    if (discrete) lines = (int)dy * 3;
    else {
        A.scroll_acc += dy / fm.ch;
        lines = (int)A.scroll_acc;
        A.scroll_acc -= lines;
    }
    if (!lines) return;
    int col, row;
    cell_at(p, x, y, &col, &row);
    if (t->mouse_mode && !(mods & MOD_SHIFT)) {
        int n = discrete ? abs((int)dy) : abs(lines);
        for (int i = 0; i < n; i++) term_mouse(t, lines < 0 ? 64 : 65, col, row, mods, 0);
    } else if (t->altscreen && (t->modes & M_ALTSCROLL)) {
        const char *seq = lines < 0 ? ((t->modes & M_CKM) ? "\033OA" : "\033[A") : ((t->modes & M_CKM) ? "\033OB" : "\033[B");
        for (int i = 0; i < abs(lines); i++) term_write(t, seq, 3);
    } else {
        term_scroll_view(t, -lines);
        A.dirty = true;
    }
}

static void on_resize(int w, int h, int scale) {
    bool sc = scale != A.scale && fm.cw;
    A.W = w;
    A.H = h;
    A.scale = scale;
    r_resize(w, h);
    if (sc) font_set_size(A.font_pt, scale);
    if (fm.cw) layout();
}

static void on_focus(bool in) {
    A.focused = in;
    Pane *f = app_focused();
    if (f) {
        term_focus(f->t, in);
        if (in) { f->attention = false; if (!strcmp(f->astate, "done") && !f->explicit_agent) set_agent(f, "idle", f->aname, ""); }
    }
    A.blink_epoch = now_ms();
    A.dirty = true;
}

static void on_close(void) { A.quit = true; }

static void on_paste(const char *text) {
    Pane *f = app_focused();
    if (f) term_paste(f->t, text);
}

/* term events */
void app_event(Term *t, int ev, const char *a, const char *b) {
    Pane *p = t->owner;
    switch (ev) {
    case EV_TITLE: if (p && pane_focused(p)) wl_set_title(a); A.dirty = true; break;
    case EV_BELL: if (p && !(pane_focused(p) && A.focused)) p->attention = true; A.dirty = true; break;
    case EV_NOTIFY: app_notify(a && *a ? a : "notification", b ? b : ""); break;
    case EV_AGENT: if (p) osc_agent(p, a); break;
    case EV_CLIPBOARD: wl_set_clipboard(a); break;
    case EV_CWD: break;
    }
}

/* ================================================================ client subcommands */
static bool tty_size(struct winsize *ws) { return ioctl(STDOUT_FILENO, TIOCGWINSZ, ws) == 0 && ws->ws_col; }

static int play_main(int argc, char **argv) {
    int cols = 0, rows = 0;
    bool loop = false, mute = false, detach = false;
    const char *file = NULL;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--cols") && i + 1 < argc) cols = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rows") && i + 1 < argc) rows = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--loop")) loop = true;
        else if (!strcmp(argv[i], "--mute")) mute = true;
        else if (!strcmp(argv[i], "--detach")) detach = true;
        else file = argv[i];
    }
    if (!file) {
        fputs("usage: asterm play [--cols N] [--rows N] [--loop] [--mute] [--detach] FILE|URL\n"
              "keys: space pause, q stop, left/right seek 5s, up/down seek 60s, m mute, +/- volume, [ ] speed\n", stderr);
        return 1;
    }
    struct winsize ws;
    if (!isatty(STDIN_FILENO) || !tty_size(&ws)) { fputs("asterm play: needs a terminal\n", stderr); return 1; }
    if (!cols) cols = ws.ws_col;
    if (!rows) rows = MAX(1, ws.ws_row - 2);
    char path[PATH_MAX];
    if (!strstr(file, "://") && realpath(file, path)) file = path;
    printf("\033]7700;play;cols=%d:rows=%d:loop=%d:mute=%d;%s\033\\", cols, rows, loop, mute, file);
    fflush(stdout);
    if (detach) { putchar('\n'); return 0; }
    struct termios old, raw;
    tcgetattr(STDIN_FILENO, &old);
    raw = old;
    cfmakeraw(&raw);
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    char buf[256];
    Buf in = {0};
    int rc = 0;
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
        if (n <= 0) break;
        buf_put(&in, buf, n);
        if (strstr(in.s, "\033]7700;ended")) break;
        char *hw = strstr(in.s, "\033]7700;hwdec;");
        if (hw && getenv("ASTERM_PLAY_VERBOSE")) {
            char *end = strstr(hw, "\033\\");
            if (end) { *end = 0; fprintf(stderr, "[hwdec: %s]\r\n", hw + 15); memmove(hw, end + 2, strlen(end + 2) + 1); in.n = strlen(in.s); }
        }
        char *e = strstr(in.s, "\033]7700;error;");
        if (e) {
            char *end = strstr(e, "\033\\");
            if (end) *end = 0;
            tcsetattr(STDIN_FILENO, TCSANOW, &old);
            fprintf(stderr, "\nasterm play: %s\n", e + 13);
            rc = 1;
            goto out;
        }
        const char *ctl = NULL;
        for (ssize_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == 27 && i + 2 < n && buf[i + 1] == '[') {
                char k = buf[i + 2];
                ctl = k == 'C' ? "seek=5" : k == 'D' ? "seek=-5" : k == 'A' ? "seek=60" : k == 'B' ? "seek=-60" : NULL;
                i += 2;
            } else if (c == 27 && i + 1 < n && buf[i + 1] == ']') break; /* a reply: handled above */
            else if (c == ' ' || c == 'p') ctl = "pause";
            else if (c == 'q' || c == 3 || (c == 27 && n == 1)) ctl = "stop";
            else if (c == 'm') ctl = "mute";
            else if (c == '+' || c == '=') ctl = "vol=5";
            else if (c == '-') ctl = "vol=-5";
            else if (c == ']') ctl = "speed=1.1";
            else if (c == '[') ctl = "speed=0.9091";
            if (ctl) { printf("\033]7700;ctl;%s\033\\", ctl); fflush(stdout); ctl = NULL; }
        }
        if (in.n > 4096) in.n = 0;
    }
    tcsetattr(STDIN_FILENO, TCSANOW, &old);
out:
    free(in.s);
    putchar('\n');
    return rc;
}

static bool image_dims(const uint8_t *d, size_t n, int *w, int *h) {
    if (n > 24 && !memcmp(d, "\x89PNG", 4)) {
        *w = d[16] << 24 | d[17] << 16 | d[18] << 8 | d[19];
        *h = d[20] << 24 | d[21] << 16 | d[22] << 8 | d[23];
        return true;
    }
    if (n > 4 && d[0] == 0xFF && d[1] == 0xD8) {
        size_t i = 2;
        while (i + 9 < n) {
            if (d[i] != 0xFF) { i++; continue; }
            uint8_t m = d[i + 1];
            if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
                *h = d[i + 5] << 8 | d[i + 6];
                *w = d[i + 7] << 8 | d[i + 8];
                return true;
            }
            i += 2 + (d[i + 2] << 8 | d[i + 3]);
        }
    }
    return false;
}

static int icat_main(int argc, char **argv) {
    struct winsize ws;
    if (!tty_size(&ws)) { fputs("asterm icat: needs a terminal\n", stderr); return 1; }
    int maxcols = 0;
    bool remote = getenv("SSH_CONNECTION") != NULL;
    int rc = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--cols") && i + 1 < argc) { maxcols = atoi(argv[++i]); continue; }
        FILE *f = fopen(argv[i], "rb");
        if (!f) { perror(argv[i]); rc = 1; continue; }
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *d = xmalloc(n > 0 ? n : 1);
        if (fread(d, 1, n, f) != (size_t)n) n = 0;
        fclose(f);
        int w, h;
        if (!image_dims(d, n, &w, &h)) {
            /* gif/webp/avif/...: let mpv render it */
            char path[PATH_MAX];
            const char *p = realpath(argv[i], path) ? path : argv[i];
            int cols = maxcols ? maxcols : ws.ws_col, rows = MAX(1, MIN(ws.ws_row - 2, 24));
            printf("\033]7700;play;cols=%d:rows=%d:loop=1:mute=1;%s\033\\\n", cols, rows, p);
            free(d);
            continue;
        }
        int cw = ws.ws_xpixel ? ws.ws_xpixel / ws.ws_col : 8;
        int lim = maxcols ? maxcols : ws.ws_col;
        int cols = (w + cw - 1) / cw;
        char sz[64] = "";
        if (cols > lim) snprintf(sz, sizeof sz, ",c=%d", lim);
        static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        const uint8_t *src = d;
        size_t len = n;
        char path[PATH_MAX];
        if (!remote && realpath(argv[i], path)) { src = (uint8_t *)path; len = strlen(path); }
        /* base64 encode and chunk at 4096 */
        size_t olen = (len + 2) / 3 * 4;
        char *enc = xmalloc(olen + 1);
        size_t o = 0;
        for (size_t k = 0; k < len; k += 3) {
            uint32_t v = src[k] << 16 | (k + 1 < len ? src[k + 1] << 8 : 0) | (k + 2 < len ? src[k + 2] : 0);
            enc[o++] = b64[v >> 18 & 63];
            enc[o++] = b64[v >> 12 & 63];
            enc[o++] = k + 1 < len ? b64[v >> 6 & 63] : '=';
            enc[o++] = k + 2 < len ? b64[v & 63] : '=';
        }
        for (size_t off = 0; off < o || off == 0; off += 4096) {
            size_t chunk = MIN(4096, o - off);
            bool more = off + chunk < o;
            if (off == 0) printf("\033_Ga=T,f=100,q=2,t=%c%s,m=%d;", src == d ? 'd' : 'f', sz, more);
            else printf("\033_Gm=%d;", more);
            fwrite(enc + off, 1, chunk, stdout);
            fputs("\033\\", stdout);
            if (!more) break;
        }
        putchar('\n');
        fflush(stdout);
        free(enc);
        free(d);
    }
    return rc;
}

/* ================================================================ main */
static void usage(void) {
    puts("asterm - lean GPU terminal\n"
         "usage: asterm [-e CMD...] [-d DIR] [-c CONFIG]\n"
         "       asterm ctl METHOD [key=value...]   control a running asterm (see asterm ctl --help)\n"
         "       asterm play FILE|URL [--loop]      play a video inline (libmpv)\n"
         "       asterm icat IMAGE...               show images inline (kitty graphics)");
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C"); /* required by libmpv */
    /* `pkill -USR1 -x asterm` must not kill helper invocations (play/icat/ctl) */
    if (argc > 1) signal(SIGUSR1, SIG_IGN);
    if (argc > 1 && !strcmp(argv[1], "ctl")) return ctl_client_main(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "play")) return play_main(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "icat")) return icat_main(argc - 2, argv + 2);

    const char *cmd = NULL, *dir = NULL;
    char cmdbuf[4096] = "";
    snprintf(A.cfgpath, sizeof A.cfgpath, "%s", config_path());
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-e") && i + 1 < argc) {
            for (int j = i + 1; j < argc; j++) {
                /* single-quote each arg for sh -c */
                strncat(cmdbuf, "'", sizeof cmdbuf - strlen(cmdbuf) - 1);
                for (const char *c = argv[j]; *c; c++) {
                    if (*c == '\'') strncat(cmdbuf, "'\\''", sizeof cmdbuf - strlen(cmdbuf) - 1);
                    else strncat(cmdbuf, (char[2]){*c, 0}, sizeof cmdbuf - strlen(cmdbuf) - 1);
                }
                strncat(cmdbuf, "' ", sizeof cmdbuf - strlen(cmdbuf) - 1);
            }
            cmd = cmdbuf;
            break;
        } else if (!strcmp(argv[i], "-d") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "-c") && i + 1 < argc) snprintf(A.cfgpath, sizeof A.cfgpath, "%s", argv[++i]);
        else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) { puts("asterm 0.1"); return 0; }
        else { usage(); return !strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") ? 0 : 1; }
    }
    config_load(A.cfgpath);
    A.font_pt = cfg.font_size;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);

    WlCallbacks cb = {on_key, on_button, on_motion, on_scroll, on_resize, on_focus, on_close, on_paste};
    A.W = 960;
    A.H = 600;
    if (!wl_setup("asterm", A.W, A.H, &cb)) die("cannot connect to a Wayland compositor");
    if (!r_init(wl_dpy(), wl_surf(), A.W, A.H)) die("vulkan init failed");
    font_init(A.scale);
    ctl_listen();
    A.wakefd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    video_init(A.wakefd);
    sigaction(SIGUSR1, &(struct sigaction){.sa_handler = on_sigusr1}, NULL);
    watch_config();
    A.focused = true;
    char cwd[PATH_MAX];
    if (!dir && getcwd(cwd, sizeof cwd)) dir = cwd;
    tab_new(cmd, dir);

    uint64_t last_tick = 0;
    struct pollfd pfd[512];
    Pane *pane_of_fd[512];
    while (!A.quit) {
        int n = 0;
        wl_prepare();
        pfd[n++] = (struct pollfd){wl_fd(), POLLIN, 0};
        pfd[n++] = (struct pollfd){wl_repeat_fd(), POLLIN, 0};
        pfd[n++] = (struct pollfd){A.wakefd, POLLIN, 0};
        pfd[n++] = (struct pollfd){wl_paste_fd(), POLLIN, 0};
        pfd[n++] = (struct pollfd){cfg_ino, POLLIN, 0};
        int pty0 = n;
        Pane *ps[256];
        int np = app_list_panes(ps, 256);
        bool syncing = false;
        for (int i = 0; i < np; i++) {
            Term *t = ps[i]->t;
            pane_of_fd[n] = ps[i];
            pfd[n++] = (struct pollfd){t->exited ? -1 : t->fd, POLLIN | (t->wlen ? POLLOUT : 0), 0};
            if ((t->modes & M_SYNC) && now_ms() - t->sync_start < 150) syncing = true;
        }
        int ctl0 = n;
        ctl_add_fds(pfd, &n, 512);

        /* timeout: render ASAP when dirty and the compositor wants a frame */
        uint64_t now = now_ms();
        int timeout = 500 - (int)MIN(500, now - last_tick);
        Tab *tab = cur_tab();
        if (tab) {
            Pane *vis[256];
            int k = 0;
            collect(tab->root, vis, &k, 256);
            for (int i = 0; i < k; i++) if (vis[i]->t->dirty) A.dirty = true;
        }
        if (A.ntoasts) timeout = MIN(timeout, 250);
        if (cfg_reload_at) timeout = MIN(timeout, (int)MAX(0, (int64_t)(cfg_reload_at - now)));
        if (cfg.cursor_blink && A.focused && now - A.blink_epoch < 15500) {
            int iv = MAX(1, (int)(cfg.blink_interval * 1000));
            timeout = MIN(timeout, cfg.blink_ease ? 16 : iv - (int)((now - A.blink_epoch) % iv) + 1);
        }
        if (A.dirty && wl_frame_ready()) timeout = syncing ? 10 : 0;
        if (poll(pfd, n, timeout) < 0 && errno != EINTR) { wl_cancel(); break; }
        if (pfd[0].revents & POLLIN) { if (!wl_dispatch()) break; }
        else wl_cancel();
        if (pfd[1].revents & POLLIN) wl_repeat_fire();
        if (pfd[2].revents & POLLIN) video_poll();
        if (reload_req) { reload_req = 0; reload_config(); }
        if (pfd[3].revents & (POLLIN | POLLHUP)) wl_paste_readable();
        if (pfd[4].revents & POLLIN) config_changed();
        if (cfg_reload_at && now_ms() >= cfg_reload_at) { cfg_reload_at = 0; reload_config(); }
        Pane *dead[256];
        int ndead = 0;
        for (int i = pty0; i < ctl0; i++) {
            Pane *p = pane_of_fd[i];
            if (pfd[i].revents & POLLOUT) term_flush(p->t);
            if (pfd[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (term_read(p->t) < 0 || p->t->exited) dead[ndead++] = p;
            }
        }
        for (int i = 0; i < ndead; i++) app_close_pane(dead[i]);
        ctl_handle(pfd + ctl0, n - ctl0);
        ctl_tick();
        now = now_ms();
        if (now - last_tick >= 500) {
            last_tick = now;
            detect_agents();
            if (cfg.cursor_blink) A.dirty = true;
            while (waitpid(-1, NULL, WNOHANG) > 0) {}
        }
        if (A.quit) break;
        bool sync_hold = false;
        tab = cur_tab(); /* the one fetched before poll may have been freed by a pane exiting */
        if (tab) {
            Pane *vis[256];
            int k = 0;
            collect(tab->root, vis, &k, 256);
            for (int i = 0; i < k; i++) {
                if (vis[i]->t->dirty) A.dirty = true;
                if ((vis[i]->t->modes & M_SYNC) && now - vis[i]->t->sync_start < 150) sync_hold = true;
            }
        }
        if (cfg.cursor_blink && A.focused && now - A.blink_epoch < 15500) {
            /* redraw on each blink phase change, or every frame while fading */
            static long last_phase = -1;
            long ph = (long)((now - A.blink_epoch) / MAX(1.0f, cfg.blink_interval * 1000));
            if (cfg.blink_ease || ph != last_phase) A.dirty = true;
            last_phase = ph;
        }
        if (A.dirty && wl_frame_ready() && !sync_hold) {
            A.dirty = false;
            render();
        }
    }
    while (A.ntabs) tab_close(A.ntabs - 1);
    r_shutdown();
    ctl_shutdown();
    return 0;
}
