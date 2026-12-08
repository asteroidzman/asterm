/* Kitty graphics protocol. Images become GPU textures immediately; payloads are
 * base64-decoded chunk by chunk (never buffered as text), files/shm are mapped
 * and handed straight to the GPU staging buffer. */
#include "asterm.h"
#include <errno.h>
#include <fcntl.h>
#include <png.h>
#include <jpeglib.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

typedef struct {
    char a, t, o, d;
    int f, s, v, S, O, i, I, p, m, x, y, w, h, X, Y, c, r, z, C, q, U;
} GCmd;

static void parse_ctl(const char *s, GCmd *g) {
    memset(g, 0, sizeof *g);
    g->a = 't'; g->t = 'd'; g->f = 32;
    while (*s && *s != ';') {
        char k = *s;
        if (s[1] != '=') break;
        s += 2;
        const char *v = s;
        while (*s && *s != ',' && *s != ';') s++;
        long n = strtol(v, NULL, 10);
        switch (k) {
        case 'a': g->a = *v; break;
        case 't': g->t = *v; break;
        case 'o': g->o = *v; break;
        case 'd': g->d = *v; break;
        case 'f': g->f = n; break;
        case 's': g->s = n; break;
        case 'v': g->v = n; break;
        case 'S': g->S = n; break;
        case 'O': g->O = n; break;
        case 'i': g->i = (int)strtoul(v, NULL, 10); break;
        case 'I': g->I = n; break;
        case 'p': g->p = n; break;
        case 'm': g->m = n; break;
        case 'x': g->x = n; break;
        case 'y': g->y = n; break;
        case 'w': g->w = n; break;
        case 'h': g->h = n; break;
        case 'X': g->X = n; break;
        case 'Y': g->Y = n; break;
        case 'c': g->c = n; break;
        case 'r': g->r = n; break;
        case 'z': g->z = n; break;
        case 'C': g->C = n; break;
        case 'q': g->q = n; break;
        case 'U': g->U = n; break;
        }
        if (*s == ',') s++;
    }
}

static void reply(Term *t, GCmd *g, const char *msg) {
    if (!g->i && !g->I) return;
    bool ok = !strcmp(msg, "OK");
    if ((ok && g->q >= 1) || g->q >= 2) return;
    char b[300];
    int n = snprintf(b, sizeof b, "\033_G");
    if (g->i) n += snprintf(b + n, sizeof b - n, "i=%u", (unsigned)g->i);
    if (g->I) n += snprintf(b + n, sizeof b - n, "%sI=%d", g->i ? "," : "", g->I);
    if (g->p) n += snprintf(b + n, sizeof b - n, ",p=%d", g->p);
    n += snprintf(b + n, sizeof b - n, ";%s\033\\", msg);
    term_write(t, b, n);
}

/* ----------------------------------------------------------- base64 (streaming) */
static int8_t b64[256];
static void b64_init(void) {
    if (b64['B']) return;
    memset(b64, -1, sizeof b64);
    for (int i = 0; i < 64; i++) b64[(uint8_t)"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[i]] = i;
}

static void gfx_append_b64(Gfx *g, const char *s, size_t n) {
    b64_init();
    size_t need = g->len + n * 3 / 4 + 4;
    if (need > g->cap) {
        g->cap = MAX(need, g->cap * 2);
        g->data = xrealloc(g->data, g->cap);
    }
    uint8_t *o = g->data + g->len;
    uint32_t acc = g->b64_acc;
    int bits = g->b64_bits;
    for (size_t i = 0; i < n; i++) {
        int v = b64[(uint8_t)s[i]];
        if (v < 0) continue;
        acc = acc << 6 | v;
        bits += 6;
        if (bits >= 8) { bits -= 8; *o++ = acc >> bits; }
    }
    g->b64_acc = acc;
    g->b64_bits = bits;
    g->len = o - g->data;
}

/* ----------------------------------------------------------- decoding */
static bool decode_png(const uint8_t *d, size_t n, uint8_t **out, int *w, int *h) {
    png_image img = {.version = PNG_IMAGE_VERSION};
    if (!png_image_begin_read_from_memory(&img, d, n)) return false;
    img.format = PNG_FORMAT_RGBA;
    *out = xmalloc(PNG_IMAGE_SIZE(img));
    if (!png_image_finish_read(&img, NULL, *out, 0, NULL)) { free(*out); *out = NULL; return false; }
    *w = img.width;
    *h = img.height;
    return true;
}

struct jerr { struct jpeg_error_mgr m; jmp_buf jb; };
static void jerr_exit(j_common_ptr c) { longjmp(((struct jerr *)c->err)->jb, 1); }

static bool decode_jpeg(const uint8_t *d, size_t n, uint8_t **out, int *w, int *h) {
    struct jpeg_decompress_struct ci;
    struct jerr je;
    ci.err = jpeg_std_error(&je.m);
    je.m.error_exit = jerr_exit;
    uint8_t *volatile buf = NULL;
    if (setjmp(je.jb)) { jpeg_destroy_decompress(&ci); free(buf); return false; }
    jpeg_create_decompress(&ci);
    jpeg_mem_src(&ci, d, n);
    jpeg_read_header(&ci, TRUE);
    ci.out_color_space = JCS_EXT_RGBA;
    jpeg_start_decompress(&ci);
    buf = xmalloc((size_t)ci.output_width * ci.output_height * 4);
    while (ci.output_scanline < ci.output_height) {
        JSAMPROW row = buf + (size_t)ci.output_scanline * ci.output_width * 4;
        jpeg_read_scanlines(&ci, &row, 1);
    }
    *w = ci.output_width;
    *h = ci.output_height;
    jpeg_finish_decompress(&ci);
    jpeg_destroy_decompress(&ci);
    *out = buf;
    return true;
}

bool decode_image(const uint8_t *d, size_t n, uint8_t **rgba, int *w, int *h) {
    if (n > 8 && !memcmp(d, "\x89PNG", 4)) return decode_png(d, n, rgba, w, h);
    if (n > 3 && d[0] == 0xFF && d[1] == 0xD8) return decode_jpeg(d, n, rgba, w, h);
    return false;
}

static uint8_t *inflate_all(const uint8_t *d, size_t n, size_t *outn, size_t hint) {
    size_t cap = hint ? hint : n * 4 + 1024, len = 0;
    uint8_t *o = xmalloc(cap);
    z_stream zs = {0};
    if (inflateInit(&zs) != Z_OK) { free(o); return NULL; }
    zs.next_in = (uint8_t *)d;
    zs.avail_in = n;
    int r;
    do {
        if (len == cap) { cap *= 2; o = xrealloc(o, cap); }
        zs.next_out = o + len;
        zs.avail_out = cap - len;
        r = inflate(&zs, Z_NO_FLUSH);
        len = cap - zs.avail_out;
    } while (r == Z_OK);
    inflateEnd(&zs);
    if (r != Z_STREAM_END) { free(o); return NULL; }
    *outn = len;
    return o;
}

/* ----------------------------------------------------------- images */
Image *gfx_image(Term *t, uint32_t id) {
    for (Image *i = t->gfx.images; i; i = i->next)
        if (i->id == id) return i;
    return NULL;
}
static Image *image_by_number(Term *t, int num) {
    Image *best = NULL;
    for (Image *i = t->gfx.images; i; i = i->next)
        if (i->number == (uint32_t)num) best = i; /* newest wins (list is newest first) */
    return best && best->number == (uint32_t)num ? best : NULL;
}

static void image_free(Image *img) {
    if (img->video) video_free(img->video);
    if (img->tex) tex_destroy(img->tex);
    free(img);
}

Image *gfx_new_image(Term *t, uint32_t id) {
    Image *old = id ? gfx_image(t, id) : NULL;
    if (old) {
        if (old->video) { video_free(old->video); old->video = NULL; }
        if (old->tex) { tex_destroy(old->tex); old->tex = NULL; }
        return old;
    }
    Image *img = xcalloc(1, sizeof *img);
    if (!id) {
        do id = ++t->gfx.next_id | 0x80000000u; while (gfx_image(t, id));
    }
    img->id = id;
    img->next = t->gfx.images;
    t->gfx.images = img;
    /* cap number of stored images */
    int n = 0;
    for (Image **pp = &t->gfx.images; *pp;) {
        if (++n > 512) {
            Image *dead = *pp;
            *pp = dead->next;
            image_free(dead);
        } else pp = &(*pp)->next;
    }
    return img;
}

void gfx_remove_image(Term *t, Image *img) {
    for (Placement **pp = &t->gfx.places; *pp;) {
        if ((*pp)->image_id == img->id) { Placement *d = *pp; *pp = d->next; free(d); }
        else pp = &(*pp)->next;
    }
    for (Image **pp = &t->gfx.images; *pp; pp = &(*pp)->next)
        if (*pp == img) { *pp = img->next; break; }
    image_free(img);
    t->dirty = true;
}

static bool image_has_placements(Term *t, uint32_t id) {
    for (Placement *p = t->gfx.places; p; p = p->next)
        if (p->image_id == id) return true;
    return false;
}

/* ----------------------------------------------------------- placements */
static Placement *place(Term *t, Image *img, GCmd *g) {
    /* replace placement with same id */
    Placement *pl = NULL;
    if (g->p)
        for (Placement *p = t->gfx.places; p; p = p->next)
            if (p->image_id == img->id && p->id == (uint32_t)g->p) pl = p;
    if (!pl) {
        pl = xcalloc(1, sizeof *pl);
        pl->next = t->gfx.places;
        t->gfx.places = pl;
    }
    pl->image_id = img->id;
    pl->id = g->p;
    pl->row = t->scrolled + t->c.y;
    pl->col = t->c.x;
    pl->sx = g->x; pl->sy = g->y; pl->sw = g->w; pl->sh = g->h;
    pl->xoff = MIN(g->X, t->cw - 1);
    pl->yoff = MIN(g->Y, t->ch - 1);
    pl->z = g->z;
    pl->alt = t->altscreen;
    int sw = (g->w ? g->w : img->w - g->x), sh = (g->h ? g->h : img->h - g->y);
    if (sw <= 0) sw = img->w;
    if (sh <= 0) sh = img->h;
    pl->scaled = g->c || g->r;
    if (g->c && g->r) { pl->cols = g->c; pl->rows = g->r; }
    else if (g->c) { pl->cols = g->c; pl->rows = MAX(1, (int)((double)g->c * t->cw * sh / sw / t->ch + 0.999)); }
    else if (g->r) { pl->rows = g->r; pl->cols = MAX(1, (int)((double)g->r * t->ch * sw / sh / t->cw + 0.999)); }
    else {
        pl->cols = (pl->xoff + sw + t->cw - 1) / t->cw;
        pl->rows = (pl->yoff + sh + t->ch - 1) / t->ch;
    }
    if (!g->C) term_advance(t, pl->cols, pl->rows);
    /* drop placements that fell out of scrollback */
    int64_t top = term_abs_top(t);
    for (Placement **pp = &t->gfx.places; *pp;) {
        if (!(*pp)->alt && (*pp)->row + (*pp)->rows < top) { Placement *d = *pp; *pp = d->next; free(d); }
        else pp = &(*pp)->next;
    }
    t->dirty = true;
    return pl;
}

Placement *gfx_place(Term *t, uint32_t image_id, int cols, int rows, int z, bool move_cursor) {
    Image *img = gfx_image(t, image_id);
    if (!img) return NULL;
    GCmd g = {.c = cols, .r = rows, .z = z, .C = !move_cursor};
    return place(t, img, &g);
}

static bool intersects(Placement *p, int64_t row, int col) {
    return row >= p->row && row < p->row + p->rows && (col < 0 || (col >= p->col && col < p->col + p->cols));
}

static void delete_cmd(Term *t, GCmd *g) {
    char d = g->d ? g->d : 'a';
    bool free_data = d >= 'A' && d <= 'Z';
    char k = d | 0x20;
    Image *byn = k == 'n' ? image_by_number(t, g->I) : NULL;
    for (Placement **pp = &t->gfx.places; *pp;) {
        Placement *p = *pp;
        bool del = false;
        if (p->alt != t->altscreen && k != 'i' && k != 'n') { pp = &p->next; continue; }
        switch (k) {
        case 'a': del = p->row + p->rows > t->scrolled; break;
        case 'i': del = p->image_id == (uint32_t)g->i && (!g->p || p->id == (uint32_t)g->p); break;
        case 'n': del = byn && p->image_id == byn->id && (!g->p || p->id == (uint32_t)g->p); break;
        case 'c': del = intersects(p, t->scrolled + t->c.y, t->c.x); break;
        case 'p': del = intersects(p, t->scrolled + g->y - 1, g->x - 1); break;
        case 'x': del = g->x - 1 >= p->col && g->x - 1 < p->col + p->cols; break;
        case 'y': del = intersects(p, t->scrolled + g->y - 1, -1); break;
        case 'z': del = p->z == g->z; break;
        case 'r': del = p->image_id >= (uint32_t)g->x && p->image_id <= (uint32_t)g->y; break;
        }
        if (del) { *pp = p->next; free(p); }
        else pp = &p->next;
    }
    if (free_data) {
        for (Image **pp = &t->gfx.images; *pp;) {
            Image *img = *pp;
            bool target = k == 'i' ? img->id == (uint32_t)g->i : k == 'n' ? img == byn
                        : k == 'r' ? (img->id >= (uint32_t)g->x && img->id <= (uint32_t)g->y) : true;
            if (target && !image_has_placements(t, img->id)) { *pp = img->next; image_free(img); }
            else pp = &img->next;
        }
    }
    t->dirty = true;
}

void gfx_clear_screen(Term *t, bool alt, int64_t r0, int64_t r1) {
    for (Placement **pp = &t->gfx.places; *pp;) {
        Placement *p = *pp;
        if (p->alt == alt && p->row >= r0 && p->row < r1) { *pp = p->next; free(p); }
        else pp = &p->next;
    }
}

void gfx_scroll(Term *t, int n) {
    for (Placement **pp = &t->gfx.places; *pp;) {
        Placement *p = *pp;
        if (p->alt) {
            p->row -= n;
            if (p->row + p->rows <= t->scrolled) { *pp = p->next; free(p); continue; }
        }
        pp = &p->next;
    }
}

void gfx_free(Term *t) {
    while (t->gfx.places) { Placement *p = t->gfx.places; t->gfx.places = p->next; free(p); }
    while (t->gfx.images) { Image *i = t->gfx.images; t->gfx.images = i->next; image_free(i); }
    free(t->gfx.data);
    memset(&t->gfx, 0, sizeof t->gfx);
}

/* ----------------------------------------------------------- transmission */
static const uint8_t *load_medium(GCmd *g, const uint8_t *d, size_t n, size_t *outn, void **mapped, size_t *maplen,
                                  const char **err) {
    *mapped = NULL;
    if (g->t == 'd') { *outn = n; return d; }
    char path[4096];
    size_t pl = MIN(n, sizeof path - 1);
    memcpy(path, d, pl);
    path[pl] = 0;
    int fd;
    if (g->t == 's') fd = shm_open(path, O_RDONLY, 0);
    else fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { *err = "EBADF:cannot open"; return NULL; }
    struct stat st;
    fstat(fd, &st);
    size_t off = g->O, len = g->S ? (size_t)g->S : (size_t)st.st_size - off;
    if (off + len > (size_t)st.st_size || len == 0) { close(fd); *err = "EINVAL:bad size"; return NULL; }
    void *m = mmap(NULL, off + len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (g->t == 's') shm_unlink(path);
    else if (g->t == 't' && (strstr(path, "tty-graphics-protocol") || !strncmp(path, "/tmp/", 5) || !strncmp(path, "/dev/shm/", 9)))
        unlink(path);
    if (m == MAP_FAILED) { *err = "EBADF:mmap failed"; return NULL; }
    *mapped = m;
    *maplen = off + len;
    *outn = len;
    return (const uint8_t *)m + off;
}

static void transmit(Term *t, GCmd *g, const uint8_t *payload, size_t plen) {
    const char *err = NULL;
    void *mapped;
    size_t maplen = 0, n;
    uint8_t *tmp = NULL, *rgba = NULL;
    const uint8_t *d = load_medium(g, payload, plen, &n, &mapped, &maplen, &err);
    int w = g->s, h = g->v;
    if (!d) goto fail;
    if (g->o == 'z') {
        size_t outn;
        size_t hint = g->f == 100 ? 0 : (size_t)w * h * (g->f == 24 ? 3 : 4);
        tmp = inflate_all(d, n, &outn, hint);
        if (!tmp) { err = "EINVAL:inflate failed"; goto fail; }
        d = tmp;
        n = outn;
    }
    if (g->f == 100) {
        if (!decode_image(d, n, &rgba, &w, &h)) { err = "EINVAL:image decode failed"; goto fail; }
        d = rgba;
    } else if (g->f == 24) {
        if (w <= 0 || h <= 0 || n < (size_t)w * h * 3) { err = "ENODATA:insufficient data"; goto fail; }
        rgba = xmalloc((size_t)w * h * 4);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            rgba[i * 4] = d[i * 3]; rgba[i * 4 + 1] = d[i * 3 + 1]; rgba[i * 4 + 2] = d[i * 3 + 2]; rgba[i * 4 + 3] = 255;
        }
        d = rgba;
    } else if (g->f == 32) {
        if (w <= 0 || h <= 0 || n < (size_t)w * h * 4) { err = "ENODATA:insufficient data"; goto fail; }
    } else { err = "EINVAL:unknown format"; goto fail; }
    if (w > 16384 || h > 16384) { err = "EINVAL:image too large"; goto fail; }

    if (g->a == 'q') { reply(t, g, "OK"); goto done; }
    uint32_t id = g->i;
    Image *img = gfx_new_image(t, id);
    img->number = g->I;
    img->w = w;
    img->h = h;
    img->tex = tex_create(w, h, d, false);
    if (!g->i && g->I) g->i = img->id;
    reply(t, g, "OK");
    if (g->a == 'T') place(t, img, g);
    goto done;
fail:
    reply(t, g, err ? err : "EINVAL");
done:
    if (mapped) munmap(mapped, maplen);
    free(tmp);
    free(rgba);
}

static void handle(Term *t, GCmd *g, const uint8_t *data, size_t len) {
    switch (g->a) {
    case 't': case 'T': case 'q':
        transmit(t, g, data, len);
        break;
    case 'p': {
        Image *img = g->i ? gfx_image(t, g->i) : image_by_number(t, g->I);
        if (!img) { reply(t, g, "ENOENT:image not found"); break; }
        if (!g->i) g->i = img->id;
        place(t, img, g);
        reply(t, g, "OK");
        break;
    }
    case 'd': delete_cmd(t, g); break;
    default: break; /* animation (a=f/a/c) unsupported: ignored */
    }
}

void gfx_apc(Term *t, const char *s, size_t n) {
    Gfx *gx = &t->gfx;
    const char *semi = memchr(s, ';', n);
    const char *payload = semi ? semi + 1 : s + n;
    size_t plen = s + n - payload;
    GCmd g;
    if (gx->loading) {
        GCmd cont;
        parse_ctl(s, &cont);
        gfx_append_b64(gx, payload, plen);
        if (cont.m) return;
        gx->loading = false;
        parse_ctl(gx->ctl, &g);
        handle(t, &g, gx->data, gx->len);
    } else {
        parse_ctl(s, &g);
        gx->len = 0;
        gx->b64_acc = 0;
        gx->b64_bits = 0;
        gfx_append_b64(gx, payload, plen);
        if (g.m) {
            size_t cl = MIN((size_t)(semi ? semi - s : (long)n), sizeof gx->ctl - 1);
            memcpy(gx->ctl, s, cl);
            gx->ctl[cl] = 0;
            gx->loading = true;
            return;
        }
        handle(t, &g, gx->data, gx->len);
    }
    if (gx->cap > (8u << 20)) { free(gx->data); gx->data = NULL; gx->cap = 0; }
    gx->len = 0;
}
