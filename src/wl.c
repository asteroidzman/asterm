/* Wayland window, input, clipboard. */
#include "asterm.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "cursor-shape-v1-client-protocol.h"
#include "ext-background-effect-v1-client-protocol.h"

static struct {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_compositor *comp;
    struct xdg_wm_base *wm;
    struct wl_seat *seat;
    struct wl_surface *surf;
    struct xdg_surface *xs;
    struct xdg_toplevel *top;
    struct zxdg_decoration_manager_v1 *decm;
    struct wl_keyboard *kbd;
    struct wl_pointer *ptr;
    struct wl_data_device_manager *ddm;
    struct wl_data_device *dd;
    struct wl_data_offer *sel_offer;
    struct wl_data_source *src;
    char *clip;
    struct wp_cursor_shape_manager_v1 *csm;
    struct wp_cursor_shape_device_v1 *csd;
    struct ext_background_effect_manager_v1 *bem;
    struct ext_background_effect_surface_v1 *bes;
    bool can_blur;
    struct xkb_context *xkb;
    struct xkb_keymap *km;
    struct xkb_state *st;
    struct xkb_compose_table *ct;
    struct xkb_compose_state *cs;
    uint32_t mods, serial, ptr_serial;
    int w, h, scale, pend_w, pend_h;
    bool configured;
    WlCallbacks *cb;
    int repfd, rep_rate, rep_delay;
    uint32_t rep_key;
    struct wl_callback *frame_cb;
    int paste_fd;
    Buf paste;
    double px, py, axis;
    int axis_discrete;
    bool axis_has_discrete;
    int cursor;
} W = {.paste_fd = -1, .scale = 1, .rep_rate = 25, .rep_delay = 400, .cursor = -1};

/* ------------------------------------------------------------ helpers */
static void notify_size(void) {
    if (W.cb && W.cb->resize) W.cb->resize(W.w * W.scale, W.h * W.scale, W.scale);
}

/* ------------------------------------------------------------ xdg */
static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t s) { (void)d; xdg_wm_base_pong(wm, s); }
static const struct xdg_wm_base_listener wm_l = {wm_ping};

static void xs_configure(void *d, struct xdg_surface *xs, uint32_t serial) {
    (void)d;
    xdg_surface_ack_configure(xs, serial);
    int nw = W.pend_w > 0 ? W.pend_w : W.w, nh = W.pend_h > 0 ? W.pend_h : W.h;
    if (!W.configured || nw != W.w || nh != W.h) {
        W.w = nw;
        W.h = nh;
        W.configured = true;
        notify_size();
        wl_update_effects();
    }
}
static const struct xdg_surface_listener xs_l = {xs_configure};

static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *st) {
    (void)d; (void)t; (void)st;
    W.pend_w = w;
    W.pend_h = h;
}
static void top_close(void *d, struct xdg_toplevel *t) { (void)d; (void)t; if (W.cb->close) W.cb->close(); }
static void top_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h) { (void)d; (void)t; (void)w; (void)h; }
static void top_caps(void *d, struct xdg_toplevel *t, struct wl_array *c) { (void)d; (void)t; (void)c; }
static const struct xdg_toplevel_listener top_l = {top_configure, top_close, top_bounds, top_caps};

/* ------------------------------------------------------------ surface (scale) */
static void s_enter(void *d, struct wl_surface *s, struct wl_output *o) { (void)d; (void)s; (void)o; }
static void s_leave(void *d, struct wl_surface *s, struct wl_output *o) { (void)d; (void)s; (void)o; }
static void s_scale(void *d, struct wl_surface *s, int32_t factor) {
    (void)d;
    if (factor == W.scale || factor < 1) return;
    W.scale = factor;
    wl_surface_set_buffer_scale(s, factor);
    if (W.configured) notify_size();
}
static void s_transform(void *d, struct wl_surface *s, uint32_t t) { (void)d; (void)s; (void)t; }
static const struct wl_surface_listener surf_l = {s_enter, s_leave, s_scale, s_transform};

/* ------------------------------------------------------------ keyboard */
static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int32_t fd, uint32_t size) {
    (void)d; (void)k;
    if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    struct xkb_keymap *km = xkb_keymap_new_from_string(W.xkb, map, XKB_KEYMAP_FORMAT_TEXT_V1, 0);
    munmap(map, size);
    if (!km) return;
    if (W.st) xkb_state_unref(W.st);
    if (W.km) xkb_keymap_unref(W.km);
    W.km = km;
    W.st = xkb_state_new(km);
}

static void kb_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys) {
    (void)d; (void)k; (void)s; (void)keys;
    W.serial = serial;
    if (W.cb->focus) W.cb->focus(true);
}
static void kb_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
    (void)d; (void)k; (void)serial; (void)s;
    W.rep_key = 0;
    timerfd_settime(W.repfd, 0, &(struct itimerspec){0}, NULL);
    if (W.cb->focus) W.cb->focus(false);
}

static void handle_key(uint32_t code, bool release) {
    if (!W.st) return;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(W.st, code);
    char utf8[64] = "";
    const xkb_keysym_t *syms;
    xkb_layout_index_t layout = xkb_state_key_get_layout(W.st, code);
    uint32_t base = sym;
    if (xkb_keymap_key_get_syms_by_level(W.km, code, layout, 0, &syms) > 0) base = syms[0];
    if (!release && W.cs) {
        xkb_compose_state_feed(W.cs, sym);
        switch (xkb_compose_state_get_status(W.cs)) {
        case XKB_COMPOSE_COMPOSING: return;
        case XKB_COMPOSE_COMPOSED:
            xkb_compose_state_get_utf8(W.cs, utf8, sizeof utf8);
            sym = xkb_compose_state_get_one_sym(W.cs);
            xkb_compose_state_reset(W.cs);
            W.cb->key(sym, W.mods, utf8, false, base);
            return;
        case XKB_COMPOSE_CANCELLED: xkb_compose_state_reset(W.cs); return;
        default: break;
        }
    }
    if (!release) xkb_state_key_get_utf8(W.st, code, utf8, sizeof utf8);
    W.cb->key(sym, W.mods, utf8, release, base);
}

static void kb_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
    (void)d; (void)k; (void)time;
    W.serial = serial;
    uint32_t code = key + 8;
    bool release = state == WL_KEYBOARD_KEY_STATE_RELEASED;
    handle_key(code, release);
    if (!release && W.km && xkb_keymap_key_repeats(W.km, code) && W.rep_rate > 0) {
        W.rep_key = code;
        struct itimerspec ts = {{0, 1000000000L / W.rep_rate}, {W.rep_delay / 1000, (W.rep_delay % 1000) * 1000000L}};
        timerfd_settime(W.repfd, 0, &ts, NULL);
    } else if (release && code == W.rep_key) {
        W.rep_key = 0;
        timerfd_settime(W.repfd, 0, &(struct itimerspec){0}, NULL);
    }
}

static void kb_mods(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
    (void)d; (void)k; (void)serial;
    if (!W.st) return;
    xkb_state_update_mask(W.st, dep, lat, lock, 0, 0, grp);
    W.mods = 0;
    if (xkb_state_mod_name_is_active(W.st, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) W.mods |= MOD_SHIFT;
    if (xkb_state_mod_name_is_active(W.st, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0) W.mods |= MOD_CTRL;
    if (xkb_state_mod_name_is_active(W.st, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0) W.mods |= MOD_ALT;
    if (xkb_state_mod_name_is_active(W.st, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0) W.mods |= MOD_SUPER;
}

static void kb_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {
    (void)d; (void)k;
    W.rep_rate = rate;
    W.rep_delay = delay;
}
static const struct wl_keyboard_listener kb_l = {kb_keymap, kb_enter, kb_leave, kb_key, kb_mods, kb_repeat};

int wl_repeat_fd(void) { return W.repfd; }
void wl_repeat_fire(void) {
    uint64_t n;
    if (read(W.repfd, &n, sizeof n) != sizeof n) return;
    if (W.rep_key) handle_key(W.rep_key, false);
}

/* ------------------------------------------------------------ pointer */
void wl_set_cursor(int shape) {
    if (!W.csd || shape == W.cursor) return;
    W.cursor = shape;
    wp_cursor_shape_device_v1_set_shape(W.csd, W.ptr_serial,
        shape == 1 ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT : shape == 2 ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER
                   : shape == 3 ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE : shape == 4 ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE
                   : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
}

static void p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)s;
    W.ptr_serial = serial;
    W.cursor = -1;
    wl_set_cursor(1);
    W.px = wl_fixed_to_double(x) * W.scale;
    W.py = wl_fixed_to_double(y) * W.scale;
}
static void p_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) { (void)d; (void)p; (void)serial; (void)s; }
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)t;
    W.px = wl_fixed_to_double(x) * W.scale;
    W.py = wl_fixed_to_double(y) * W.scale;
    if (W.cb->motion) W.cb->motion(W.px, W.py, W.mods);
}
static void p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t button, uint32_t state) {
    (void)d; (void)p; (void)t;
    W.serial = serial;
    int b = button == BTN_LEFT ? 0 : button == BTN_MIDDLE ? 1 : button == BTN_RIGHT ? 2 : -1;
    if (b >= 0 && W.cb->button) W.cb->button(b, state == WL_POINTER_BUTTON_STATE_PRESSED, W.px, W.py, W.mods);
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v) {
    (void)d; (void)p; (void)t;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) W.axis += wl_fixed_to_double(v);
}
static void p_frame(void *d, struct wl_pointer *p) {
    (void)d; (void)p;
    if (W.axis_has_discrete && W.axis_discrete) W.cb->scroll(W.axis_discrete, true, W.px, W.py, W.mods);
    else if (W.axis != 0) W.cb->scroll(W.axis * W.scale, false, W.px, W.py, W.mods);
    W.axis = 0;
    W.axis_discrete = 0;
    W.axis_has_discrete = false;
}
static void p_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_axis_discrete(void *d, struct wl_pointer *p, uint32_t axis, int32_t v) {
    (void)d; (void)p;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) { W.axis_discrete += v; W.axis_has_discrete = true; }
}
static const struct wl_pointer_listener ptr_l = {p_enter, p_leave, p_motion, p_button, p_axis, p_frame,
                                                 p_axis_source, p_axis_stop, p_axis_discrete};

/* ------------------------------------------------------------ clipboard */
static void offer_offer(void *d, struct wl_data_offer *o, const char *mime) { (void)d; (void)o; (void)mime; }
static void offer_actions(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }
static void offer_action(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }
static const struct wl_data_offer_listener offer_l = {offer_offer, offer_actions, offer_action};

static void dd_offer(void *d, struct wl_data_device *dd, struct wl_data_offer *o) {
    (void)d; (void)dd;
    wl_data_offer_add_listener(o, &offer_l, NULL);
}
static void dd_enter(void *d, struct wl_data_device *dd, uint32_t s, struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *o) {
    (void)d; (void)dd; (void)s; (void)sf; (void)x; (void)y; (void)o;
}
static void dd_leave(void *d, struct wl_data_device *dd) { (void)d; (void)dd; }
static void dd_motion(void *d, struct wl_data_device *dd, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)dd; (void)t; (void)x; (void)y; }
static void dd_drop(void *d, struct wl_data_device *dd) { (void)d; (void)dd; }
static void dd_selection(void *d, struct wl_data_device *dd, struct wl_data_offer *o) {
    (void)d; (void)dd;
    if (W.sel_offer && W.sel_offer != o) wl_data_offer_destroy(W.sel_offer);
    W.sel_offer = o;
}
static const struct wl_data_device_listener dd_l = {dd_offer, dd_enter, dd_leave, dd_motion, dd_drop, dd_selection};

static void src_target(void *d, struct wl_data_source *s, const char *m) { (void)d; (void)s; (void)m; }
static void src_send(void *d, struct wl_data_source *s, const char *mime, int32_t fd) {
    (void)d; (void)s; (void)mime;
    if (W.clip) {
        size_t n = strlen(W.clip), off = 0;
        while (off < n) {
            ssize_t w = write(fd, W.clip + off, n - off);
            if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; }
            off += w;
        }
    }
    close(fd);
}
static void src_cancelled(void *d, struct wl_data_source *s) {
    (void)d;
    wl_data_source_destroy(s);
    if (W.src == s) W.src = NULL;
}
static const struct wl_data_source_listener src_l = {src_target, src_send, src_cancelled};

void wl_set_clipboard(const char *text) {
    if (!W.ddm || !W.dd) return;
    free(W.clip);
    W.clip = xstrdup(text);
    if (W.src) wl_data_source_destroy(W.src);
    W.src = wl_data_device_manager_create_data_source(W.ddm);
    wl_data_source_add_listener(W.src, &src_l, NULL);
    static const char *mimes[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING"};
    for (size_t i = 0; i < ARRLEN(mimes); i++) wl_data_source_offer(W.src, mimes[i]);
    wl_data_device_set_selection(W.dd, W.src, W.serial);
}

void wl_request_paste(void) {
    if (W.src && W.clip) { W.cb->paste(W.clip); return; } /* we own it: no round trip */
    if (!W.sel_offer || W.paste_fd >= 0) return;
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return;
    wl_data_offer_receive(W.sel_offer, "text/plain;charset=utf-8", p[1]);
    close(p[1]);
    wl_display_flush(W.dpy);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    W.paste_fd = p[0];
    W.paste.n = 0;
}

int wl_paste_fd(void) { return W.paste_fd; }

void wl_paste_readable(void) {
    char b[65536];
    for (;;) {
        ssize_t n = read(W.paste_fd, b, sizeof b);
        if (n > 0) { buf_put(&W.paste, b, n); continue; }
        if (n < 0 && errno == EAGAIN) return;
        break;
    }
    close(W.paste_fd);
    W.paste_fd = -1;
    if (W.paste.n) W.cb->paste(W.paste.s);
    W.paste.n = 0;
}

/* ------------------------------------------------------------ seat / registry */
static void seat_caps(void *d, struct wl_seat *s, uint32_t caps) {
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !W.kbd) {
        W.kbd = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(W.kbd, &kb_l, NULL);
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !W.ptr) {
        W.ptr = wl_seat_get_pointer(s);
        wl_pointer_add_listener(W.ptr, &ptr_l, NULL);
        if (W.csm) W.csd = wp_cursor_shape_manager_v1_get_pointer(W.csm, W.ptr);
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_l = {seat_caps, seat_name};

static void bem_caps(void *d, struct ext_background_effect_manager_v1 *m, uint32_t flags) {
    (void)d; (void)m;
    W.can_blur = flags & EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR;
}
static const struct ext_background_effect_manager_v1_listener bem_l = {bem_caps};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    (void)d;
    if (!strcmp(iface, wl_compositor_interface.name))
        W.comp = wl_registry_bind(r, name, &wl_compositor_interface, MIN(ver, 6));
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        W.wm = wl_registry_bind(r, name, &xdg_wm_base_interface, MIN(ver, 5));
        xdg_wm_base_add_listener(W.wm, &wm_l, NULL);
    } else if (!strcmp(iface, wl_seat_interface.name) && !W.seat) {
        W.seat = wl_registry_bind(r, name, &wl_seat_interface, MIN(ver, 7));
        wl_seat_add_listener(W.seat, &seat_l, NULL);
    } else if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name))
        W.decm = wl_registry_bind(r, name, &zxdg_decoration_manager_v1_interface, 1);
    else if (!strcmp(iface, wl_data_device_manager_interface.name))
        W.ddm = wl_registry_bind(r, name, &wl_data_device_manager_interface, MIN(ver, 3));
    else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name))
        W.csm = wl_registry_bind(r, name, &wp_cursor_shape_manager_v1_interface, 1);
    else if (!strcmp(iface, ext_background_effect_manager_v1_interface.name)) {
        W.bem = wl_registry_bind(r, name, &ext_background_effect_manager_v1_interface, 1);
        ext_background_effect_manager_v1_add_listener(W.bem, &bem_l, NULL);
    }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) { (void)d; (void)r; (void)name; }
static const struct wl_registry_listener reg_l = {reg_global, reg_remove};

/* ------------------------------------------------------------ frame pacing */
static void frame_done(void *d, struct wl_callback *cb, uint32_t t) {
    (void)d; (void)t;
    wl_callback_destroy(cb);
    W.frame_cb = NULL;
    /* not app_dirty(): a frame callback means the compositor can take another
       frame, not that anything changed. Marking dirty here re-rendered every
       vblank forever; pending dirt survives until the next render anyway. */
}
static const struct wl_callback_listener frame_l = {frame_done};

void wl_frame_request(void) {
    if (W.frame_cb) return;
    W.frame_cb = wl_surface_frame(W.surf);
    wl_callback_add_listener(W.frame_cb, &frame_l, NULL);
}
bool wl_frame_ready(void) { return !W.frame_cb; }

/* ------------------------------------------------------------ translucency */
/* The window's real logical size: not an "infinite" rect, which some compositors
   translate to screen space unclipped and overflow into an empty region. */
static struct wl_region *whole_region(void) {
    struct wl_region *r = wl_compositor_create_region(W.comp);
    wl_region_add(r, 0, 0, W.w, W.h);
    return r;
}

void wl_update_effects(void) {
    if (!W.surf) return;
    bool solid = cfg.opacity >= 1;
    struct wl_region *r = solid ? whole_region() : NULL;
    wl_surface_set_opaque_region(W.surf, r);
    if (r) wl_region_destroy(r);
    if (W.bem && W.can_blur && (cfg.blur || W.bes)) {
        if (!W.bes) W.bes = ext_background_effect_manager_v1_get_background_effect(W.bem, W.surf);
        r = cfg.blur && !solid ? whole_region() : NULL;
        ext_background_effect_surface_v1_set_blur_region(W.bes, r);
        if (r) wl_region_destroy(r);
    }
    /* double-buffered: applied with the next frame's commit (vkQueuePresent) */
    app_dirty();
}

/* ------------------------------------------------------------ public */
bool wl_setup(const char *title, int w, int h, WlCallbacks *cb) {
    W.cb = cb;
    W.w = w;
    W.h = h;
    W.dpy = wl_display_connect(NULL);
    if (!W.dpy) return false;
    W.xkb = xkb_context_new(0);
    const char *loc = getenv("LC_ALL");
    if (!loc || !*loc) loc = getenv("LC_CTYPE");
    if (!loc || !*loc) loc = getenv("LANG");
    if (!loc || !*loc) loc = "C";
    W.ct = xkb_compose_table_new_from_locale(W.xkb, loc, 0);
    if (W.ct) W.cs = xkb_compose_state_new(W.ct, 0);
    W.repfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    W.reg = wl_display_get_registry(W.dpy);
    wl_registry_add_listener(W.reg, &reg_l, NULL);
    wl_display_roundtrip(W.dpy);
    if (!W.comp || !W.wm) die("compositor lacks wl_compositor/xdg_wm_base");
    if (W.csm && W.ptr && !W.csd) W.csd = wp_cursor_shape_manager_v1_get_pointer(W.csm, W.ptr);
    if (W.ddm && W.seat) {
        W.dd = wl_data_device_manager_get_data_device(W.ddm, W.seat);
        wl_data_device_add_listener(W.dd, &dd_l, NULL);
    }
    W.surf = wl_compositor_create_surface(W.comp);
    wl_surface_add_listener(W.surf, &surf_l, NULL);
    W.xs = xdg_wm_base_get_xdg_surface(W.wm, W.surf);
    xdg_surface_add_listener(W.xs, &xs_l, NULL);
    W.top = xdg_surface_get_toplevel(W.xs);
    xdg_toplevel_add_listener(W.top, &top_l, NULL);
    xdg_toplevel_set_title(W.top, title);
    xdg_toplevel_set_app_id(W.top, "asterm");
    if (W.decm) {
        struct zxdg_toplevel_decoration_v1 *dec = zxdg_decoration_manager_v1_get_toplevel_decoration(W.decm, W.top);
        zxdg_toplevel_decoration_v1_set_mode(dec, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    wl_surface_commit(W.surf);
    while (!W.configured && wl_display_dispatch(W.dpy) >= 0) {}
    wl_display_roundtrip(W.dpy);
    if (cfg.blur && cfg.opacity < 1 && !W.can_blur)
        fprintf(stderr, "asterm: compositor has no ext-background-effect blur; background_blur ignored\n");
    wl_update_effects();
    return W.configured;
}

int wl_fd(void) { return wl_display_get_fd(W.dpy); }
struct wl_display *wl_dpy(void) { return W.dpy; }
struct wl_surface *wl_surf(void) { return W.surf; }

void wl_prepare(void) {
    while (wl_display_prepare_read(W.dpy) != 0) wl_display_dispatch_pending(W.dpy);
    wl_display_flush(W.dpy);
}
void wl_cancel(void) { wl_display_cancel_read(W.dpy); }

bool wl_dispatch(void) {
    if (wl_display_read_events(W.dpy) < 0) return false;
    return wl_display_dispatch_pending(W.dpy) >= 0;
}

void wl_set_title(const char *t) { if (W.top) xdg_toplevel_set_title(W.top, t); }
