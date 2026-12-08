/* Config: one "key value" per line, '#' comments. See asterm.conf. */
#include "asterm.h"
#include <ctype.h>
#include <strings.h>
#include <xkbcommon/xkbcommon.h>

Config cfg;

static const struct { const char *name; int act; } actions[] = {
    {"copy", ACT_COPY}, {"paste", ACT_PASTE}, {"new_tab", ACT_NEW_TAB}, {"close_tab", ACT_CLOSE_TAB},
    {"next_tab", ACT_NEXT_TAB}, {"prev_tab", ACT_PREV_TAB}, {"goto_tab", ACT_GOTO_TAB},
    {"split", ACT_SPLIT}, {"split_right", ACT_SPLIT_RIGHT}, {"split_down", ACT_SPLIT_DOWN},
    {"close_pane", ACT_CLOSE_PANE}, {"focus_left", ACT_FOCUS_LEFT}, {"focus_right", ACT_FOCUS_RIGHT},
    {"focus_up", ACT_FOCUS_UP}, {"focus_down", ACT_FOCUS_DOWN}, {"zoom", ACT_ZOOM},
    {"scroll_up", ACT_SCROLL_UP}, {"scroll_down", ACT_SCROLL_DOWN}, {"page_up", ACT_PAGE_UP},
    {"page_down", ACT_PAGE_DOWN}, {"scroll_top", ACT_SCROLL_TOP}, {"scroll_bottom", ACT_SCROLL_BOTTOM},
    {"font_inc", ACT_FONT_INC}, {"font_dec", ACT_FONT_DEC}, {"font_reset", ACT_FONT_RESET},
    {"reload", ACT_RELOAD}, {"send_text", ACT_SEND_TEXT}, {"next_agent", ACT_NEXT_AGENT},
    {"new_window", ACT_NEW_WINDOW}, {"opacity", ACT_OPACITY}, {"none", ACT_NONE},
};

static const char *default_maps[] = {
    "ctrl+shift+c copy", "ctrl+shift+v paste", "shift+insert paste",
    "ctrl+shift+t new_tab", "ctrl+shift+q close_tab",
    "ctrl+shift+right next_tab", "ctrl+shift+left prev_tab",
    "ctrl+shift+enter split", "ctrl+shift+d split_right", "ctrl+shift+e split_down",
    "ctrl+shift+w close_pane", "ctrl+shift+z zoom",
    "ctrl+shift+h focus_left", "ctrl+shift+l focus_right", "ctrl+shift+k focus_up", "ctrl+shift+j focus_down",
    "ctrl+shift+up scroll_up", "ctrl+shift+down scroll_down",
    "shift+page_up page_up", "shift+page_down page_down",
    "ctrl+shift+home scroll_top", "ctrl+shift+end scroll_bottom",
    "ctrl+shift+equal font_inc", "ctrl+shift+plus font_inc", "ctrl+shift+minus font_dec",
    "ctrl+shift+backspace font_reset", "ctrl+shift+f5 reload", "ctrl+shift+a next_agent",
    "ctrl+shift+n new_window",
    "ctrl+shift+period opacity +0.05", "ctrl+shift+comma opacity -0.05",
    "ctrl+shift+1 goto_tab 1", "ctrl+shift+2 goto_tab 2", "ctrl+shift+3 goto_tab 3",
    "ctrl+shift+4 goto_tab 4", "ctrl+shift+5 goto_tab 5", "ctrl+shift+6 goto_tab 6",
    "ctrl+shift+7 goto_tab 7", "ctrl+shift+8 goto_tab 8", "ctrl+shift+9 goto_tab 9",
};

static uint32_t parse_color(const char *s) {
    while (*s == ' ') s++;
    if (*s == '#') s++;
    unsigned long v = strtoul(s, NULL, 16);
    if (strlen(s) == 3) v = ((v >> 8 & 15) * 17) << 16 | ((v >> 4 & 15) * 17) << 8 | (v & 15) * 17;
    return 0xFF000000u | (uint32_t)v;
}

static bool parse_bool(const char *v) {
    return !strcasecmp(v, "yes") || !strcasecmp(v, "true") || !strcmp(v, "1") || !strcasecmp(v, "on");
}

static void add_map(const char *spec) {
    char keys[128], act[64] = "", rest[512] = "";
    if (sscanf(spec, "%127s %63s %511[^\n]", keys, act, rest) < 2) return;
    uint32_t mods = 0, sym = 0;
    char *save, *tok = strtok_r(keys, "+", &save);
    while (tok) {
        if (!strcasecmp(tok, "ctrl") || !strcasecmp(tok, "control")) mods |= MOD_CTRL;
        else if (!strcasecmp(tok, "shift")) mods |= MOD_SHIFT;
        else if (!strcasecmp(tok, "alt") || !strcasecmp(tok, "opt")) mods |= MOD_ALT;
        else if (!strcasecmp(tok, "super") || !strcasecmp(tok, "cmd")) mods |= MOD_SUPER;
        else {
            const char *alias = !strcasecmp(tok, "enter") ? "Return" : !strcasecmp(tok, "esc") ? "Escape"
                              : !strcasecmp(tok, "page_up") ? "Prior" : !strcasecmp(tok, "page_down") ? "Next"
                              : !strcasecmp(tok, "pgup") ? "Prior" : !strcasecmp(tok, "pgdn") ? "Next" : tok;
            sym = xkb_keysym_from_name(alias, XKB_KEYSYM_CASE_INSENSITIVE);
            if (sym) sym = xkb_keysym_to_lower(sym);
        }
        tok = strtok_r(NULL, "+", &save);
    }
    if (!sym) { fprintf(stderr, "asterm: bad key in map: %s\n", spec); return; }
    int a = -1;
    for (size_t i = 0; i < ARRLEN(actions); i++)
        if (!strcmp(actions[i].name, act)) a = actions[i].act;
    if (a < 0) { fprintf(stderr, "asterm: unknown action: %s\n", act); return; }
    /* override existing binding for same key */
    Bind *b = NULL;
    for (int i = 0; i < cfg.nbinds; i++)
        if (cfg.binds[i].mods == mods && cfg.binds[i].sym == sym) b = &cfg.binds[i];
    if (!b) {
        if (cfg.nbinds >= (int)ARRLEN(cfg.binds)) return;
        b = &cfg.binds[cfg.nbinds++];
    }
    free(b->text);
    *b = (Bind){mods, sym, a, atoi(rest), NULL};
    if (a == ACT_OPACITY) b->text = strdup(rest);
    if (a == ACT_SEND_TEXT) {
        /* unescape \e \n \r \t \xHH */
        char *o = xmalloc(strlen(rest) + 1), *d = o;
        for (char *p = rest; *p; p++) {
            if (*p == '\\' && p[1]) {
                p++;
                if (*p == 'e') *d++ = 27; else if (*p == 'n') *d++ = '\n'; else if (*p == 'r') *d++ = '\r';
                else if (*p == 't') *d++ = '\t';
                else if (*p == 'x' && isxdigit((unsigned char)p[1])) { *d++ = (char)strtol((char[3]){p[1], p[2], 0}, NULL, 16); p += 2; }
                else *d++ = *p;
            } else *d++ = *p;
        }
        *d = 0;
        b->text = o;
    }
}

void config_defaults(void) {
    for (int i = 0; i < cfg.nbinds; i++) free(cfg.binds[i].text);
    memset(&cfg, 0, sizeof cfg);
    strcpy(cfg.font_family, "monospace");
    cfg.font_size = 11;
    cfg.line_height = 1.0f;
    cfg.cell_width = 1.0f;
    cfg.fg = 0xFFDDDDDD; cfg.bg = 0xFF101014;
    cfg.cursor = 0xFFCCCCCC; cfg.cursor_text = 0xFF101014;
    cfg.sel_fg = 0xFF000000; cfg.sel_bg = 0xFFFFFACD;
    static const uint32_t pal[16] = {
        0x000000, 0xcc0403, 0x19cb00, 0xcecb00, 0x0d73cc, 0xcb1ed1, 0x0dcdcd, 0xdddddd,
        0x767676, 0xf2201f, 0x23fd00, 0xfffd00, 0x1a8fff, 0xfd28ff, 0x14ffff, 0xffffff};
    for (int i = 0; i < 16; i++) cfg.palette[i] = 0xFF000000u | pal[i];
    cfg.border = 0xFF303038; cfg.border_active = 0xFF5f87d7;
    cfg.tab_bg = 0xFF1c1c22; cfg.tab_fg = 0xFF909090;
    cfg.tab_active_bg = 0xFF2e3440; cfg.tab_active_fg = 0xFFEEEEEE;
    cfg.agent_working = 0xFFE5C07B; cfg.agent_blocked = 0xFFE06C75;
    cfg.agent_done = 0xFF98C379; cfg.agent_idle = 0xFF5C6370;
    cfg.opacity = cfg.opacity_cfg = 1.0f;
    cfg.padding = 4;
    cfg.scrollback = 10000;
    cfg.tab_bar = 1;
    cfg.vsync = 1;
    cfg.cursor_blink = true;
    cfg.blink_interval = 0.5f;
    cfg.trail_fast = 0.1f; cfg.trail_slow = 0.4f; cfg.trail_threshold = 2;
    cfg.agent_detect = true;
    const char *sh = getenv("SHELL");
    snprintf(cfg.shell, sizeof cfg.shell, "%s", sh && *sh ? sh : "/bin/sh");
    strcpy(cfg.term, "xterm-256color");
    strcpy(cfg.mpv_hwdec, "auto");
    for (size_t i = 0; i < ARRLEN(default_maps); i++) add_map(default_maps[i]);
}

const char *config_path(void) {
    static char p[512];
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (x && *x) snprintf(p, sizeof p, "%s/asterm/asterm.conf", x);
    else snprintf(p, sizeof p, "%s/.config/asterm/asterm.conf", h ? h : "");
    return p;
}

#define STR(k, f) else if (!strcmp(key, k)) snprintf(cfg.f, sizeof cfg.f, "%s", val)
#define COL(k, f) else if (!strcmp(key, k)) cfg.f = parse_color(val)

/* `include FILE`: relative to the including file, `~/` expanded. Included files may be
   kitty configs (e.g. a generated theme), so their unknown keys are skipped silently. */
char cfg_files[16][512];
int cfg_nfiles;

static void parse_file(const char *path, int depth) {
    if (cfg_nfiles < 16) snprintf(cfg_files[cfg_nfiles++], sizeof cfg_files[0], "%s", path);
    FILE *f = fopen(path, "r");
    if (!f) {
        if (depth) fprintf(stderr, "asterm: cannot include %s\n", path);
        return;
    }
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (isspace((unsigned char)*p)) p++;
        if (!*p || *p == '#') continue;
        char *e = p + strlen(p);
        while (e > p && isspace((unsigned char)e[-1])) *--e = 0;
        char *key = p, *val = p;
        while (*val && !isspace((unsigned char)*val)) val++;
        if (*val) *val++ = 0;
        while (isspace((unsigned char)*val)) val++;
        /* inline comment: whitespace followed by '#' (a value may itself start with '#') */
        for (char *c = val; *c; c++)
            if (*c == '#' && c > val && isspace((unsigned char)c[-1])) {
                *c = 0;
                for (char *t = c - 1; t >= val && isspace((unsigned char)*t); t--) *t = 0;
                break;
            }

        /* kitty-style quoted values: font_family "JetBrains Mono" */
        size_t vl = strlen(val);
        if (vl >= 2 && (val[0] == '"' || val[0] == '\'') && val[vl - 1] == val[0]) { val[vl - 1] = 0; val++; }

        if (!strcmp(key, "include")) {
            char inc[1024];
            const char *h = getenv("HOME"), *slash = strrchr(path, '/');
            if (!strncmp(val, "~/", 2)) snprintf(inc, sizeof inc, "%s/%s", h ? h : "", val + 2);
            else if (*val == '/' || !slash) snprintf(inc, sizeof inc, "%s", val);
            else snprintf(inc, sizeof inc, "%.*s/%s", (int)(slash - path), path, val);
            if (depth < 8) parse_file(inc, depth + 1);
        }
        else if (!strcmp(key, "map")) add_map(val);
        else if (!strncmp(key, "color", 5) && isdigit((unsigned char)key[5])) {
            int i = atoi(key + 5);
            if (i >= 0 && i < 16) cfg.palette[i] = parse_color(val);
        }
        STR("font_family", font_family); STR("bold_font", bold_font); STR("italic_font", italic_font);
        STR("bold_italic_font", bold_italic_font); STR("shell", shell); STR("term", term);
        STR("notify_command", notify_cmd); STR("hwdec", mpv_hwdec);
        COL("foreground", fg); COL("background", bg); COL("cursor", cursor); COL("cursor_text_color", cursor_text);
        COL("selection_foreground", sel_fg); COL("selection_background", sel_bg);
        COL("border_color", border); COL("active_border_color", border_active);
        COL("tab_bg", tab_bg); COL("tab_fg", tab_fg); COL("tab_active_bg", tab_active_bg); COL("tab_active_fg", tab_active_fg);
        /* kitty names */
        COL("inactive_tab_background", tab_bg); COL("inactive_tab_foreground", tab_fg);
        COL("active_tab_background", tab_active_bg); COL("active_tab_foreground", tab_active_fg);
        COL("inactive_border_color", border);
        COL("agent_working", agent_working); COL("agent_blocked", agent_blocked);
        COL("agent_done", agent_done); COL("agent_idle", agent_idle);
        else if (!strcmp(key, "font_size")) cfg.font_size = CLAMP(atof(val), 4, 200);
        else if (!strcmp(key, "line_height")) cfg.line_height = CLAMP(atof(val), 0.5, 3);
        else if (!strcmp(key, "cell_width")) cfg.cell_width = CLAMP(atof(val), 0.5, 3);
        else if (!strcmp(key, "opacity") || !strcmp(key, "background_opacity")) cfg.opacity = CLAMP(atof(val), 0, 1);
        else if (!strcmp(key, "background_blur")) cfg.blur = parse_bool(val) || atoi(val) > 0;
        else if (!strcmp(key, "padding")) cfg.padding = CLAMP(atoi(val), 0, 200);
        else if (!strcmp(key, "scrollback")) cfg.scrollback = CLAMP(atoi(val), 0, 1000000);
        else if (!strcmp(key, "vsync")) cfg.vsync = parse_bool(val);
        else if (!strcmp(key, "cursor_blink")) cfg.cursor_blink = parse_bool(val);
        else if (!strcmp(key, "copy_on_select")) cfg.copy_on_select = parse_bool(val);
        else if (!strcmp(key, "agent_detect")) cfg.agent_detect = parse_bool(val);
        else if (!strcmp(key, "bold_is_bright")) cfg.bold_is_bright = parse_bool(val);
        else if (!strcmp(key, "cursor_shape"))
            /* DECSCUSR blinking variants: whether it blinks is cursor_blink_interval's call */
            cfg.cursor_shape = !strcmp(val, "beam") ? 5 : !strcmp(val, "underline") ? 3 : 1;
        else if (!strcmp(key, "cursor_shape_unfocused"))
            cfg.cursor_unfocused = !strcmp(val, "unchanged") ? -1 : !strcmp(val, "beam") ? 6 :
                                   !strcmp(val, "underline") ? 4 : !strcmp(val, "block") ? 2 : 0;
        else if (!strcmp(key, "cursor_blink_interval")) {
            /* kitty: "0.5 [ease-in-out]"; negative = default */
            char *rest;
            float v = strtof(val, &rest);
            cfg.blink_interval = v < 0 ? 0.5f : v;
            cfg.cursor_blink = v != 0;
            while (isspace((unsigned char)*rest)) rest++;
            cfg.blink_ease = *rest != 0;
        }
        else if (!strcmp(key, "cursor_trail")) cfg.trail_ms = CLAMP(atoi(val), 0, 60000);
        else if (!strcmp(key, "cursor_trail_decay")) {
            float f = 0, s = 0;
            if (sscanf(val, "%f %f", &f, &s) == 2 && f > 0 && s >= f) { cfg.trail_fast = f; cfg.trail_slow = s; }
        }
        else if (!strcmp(key, "cursor_trail_start_threshold")) cfg.trail_threshold = CLAMP(atof(val), 0, 1000);
        else if (!strcmp(key, "tab_bar"))
            cfg.tab_bar = !strcmp(val, "never") ? 0 : !strcmp(val, "always") ? 2 : 1;
        else if (!depth) fprintf(stderr, "asterm: unknown config key: %s\n", key);
    }
    fclose(f);
}

void config_load(const char *path) {
    config_defaults();
    cfg_nfiles = 0;
    parse_file(path ? path : config_path(), 0);
    /* kitty's "auto" means: find the style of font_family */
    char *styles[] = {cfg.bold_font, cfg.italic_font, cfg.bold_italic_font};
    for (int i = 0; i < 3; i++) if (!strcmp(styles[i], "auto")) *styles[i] = 0;
    cfg.opacity_cfg = cfg.opacity;
}
