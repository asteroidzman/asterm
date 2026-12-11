/* Fonts: fontconfig lookup, FreeType raster, HarfBuzz shaping (ligatures),
 * fallback faces, color emoji, and pixel-exact box drawing. */
#include "asterm.h"
#include <math.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_SYNTHESIS_H
#include <hb.h>
#include <hb-ft.h>

FontMetrics fm;
uint32_t font_gen;

typedef struct {
    FT_Face face;
    hb_font_t *hb;
    char path[512];
    int index;
    bool synth_bold, synth_italic, scalable, color;
    float bscale; /* bitmap font scale */
} Face;

static FT_Library ft;
static Face faces[FACE_MAX];
static int nfaces;
static float cur_pt, cur_scale;

/* --------------------------------------------------------------- glyph cache */
typedef struct { uint32_t key; uint8_t ncells; GlyphInfo gi; } GEnt;
static GEnt *gcache;
static uint32_t gcap = 4096, gcount;

/* codepoint -> face cache (per style) */
typedef struct { uint32_t key; uint8_t face; } CEnt;
static CEnt ccache[8192];

static int atlas_x, atlas_y, atlas_h;

static uint32_t hash32(uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16;
    return x;
}

void font_atlas_reset(void) {
    memset(gcache, 0, gcap * sizeof(GEnt));
    gcount = 0;
    atlas_x = atlas_y = atlas_h = 0;
    r_atlas_clear();
    app_dirty();
}

static bool atlas_alloc(int w, int h, int *x, int *y) {
    int sz = r_atlas_size();
    if (w > sz || h > sz) return false;
    if (atlas_x + w + 1 > sz) { atlas_x = 0; atlas_y += atlas_h + 1; atlas_h = 0; }
    if (atlas_y + h + 1 > sz) return false;
    *x = atlas_x;
    *y = atlas_y;
    atlas_x += w + 1;
    atlas_h = MAX(atlas_h, h);
    return true;
}

/* --------------------------------------------------------------- faces */
static int load_face(const char *path, int index, bool sb, bool si) {
    for (int i = 0; i < nfaces; i++)
        if (!strcmp(faces[i].path, path) && faces[i].index == index && faces[i].synth_bold == sb && faces[i].synth_italic == si)
            return i;
    if (nfaces >= FACE_MAX) return -1;
    Face *f = &faces[nfaces];
    memset(f, 0, sizeof *f);
    if (FT_New_Face(ft, path, index, &f->face)) return -1;
    snprintf(f->path, sizeof f->path, "%s", path);
    f->index = index;
    f->synth_bold = sb;
    f->synth_italic = si;
    f->scalable = FT_IS_SCALABLE(f->face);
    f->color = FT_HAS_COLOR(f->face);
    f->hb = hb_ft_font_create_referenced(f->face);
    return nfaces++;
}

static void face_set_size(Face *f) {
    if (f->scalable) {
        FT_Set_Char_Size(f->face, 0, (FT_F26Dot6)(fm.px * 64), 72, 72);
        f->bscale = 1;
    } else {
        /* pick strike closest to cell height, scale later */
        int best = 0, bd = 1 << 30;
        for (int i = 0; i < f->face->num_fixed_sizes; i++) {
            int d = abs(f->face->available_sizes[i].height - fm.ch);
            if (d < bd) { bd = d; best = i; }
        }
        if (f->face->num_fixed_sizes) FT_Select_Size(f->face, best);
        int sh = f->face->num_fixed_sizes ? f->face->available_sizes[best].height : fm.ch;
        f->bscale = (float)fm.ch / MAX(sh, 1);
    }
    if (f->synth_italic) {
        FT_Matrix m = {0x10000, 0x0366A, 0, 0x10000};
        FT_Set_Transform(f->face, &m, NULL);
    }
    hb_ft_font_changed(f->hb);
}

/* fontconfig: resolve family + style to a file */
static bool match_file(const char *family, int weight, int slant, char *path, int *idx, bool *sb, bool *si) {
    FcPattern *p = FcNameParse((const FcChar8 *)family);
    FcPatternAddInteger(p, FC_WEIGHT, weight);
    FcPatternAddInteger(p, FC_SLANT, slant);
    FcConfigSubstitute(NULL, p, FcMatchPattern);
    FcDefaultSubstitute(p);
    FcResult r;
    FcPattern *m = FcFontMatch(NULL, p, &r);
    FcPatternDestroy(p);
    if (!m) return false;
    FcChar8 *file = NULL;
    int w = FC_WEIGHT_REGULAR, s = FC_SLANT_ROMAN;
    *idx = 0;
    FcPatternGetString(m, FC_FILE, 0, &file);
    FcPatternGetInteger(m, FC_INDEX, 0, idx);
    FcPatternGetInteger(m, FC_WEIGHT, 0, &w);
    FcPatternGetInteger(m, FC_SLANT, 0, &s);
    *sb = weight >= FC_WEIGHT_BOLD && w < FC_WEIGHT_DEMIBOLD;
    *si = slant != FC_SLANT_ROMAN && s == FC_SLANT_ROMAN;
    bool ok = file != NULL;
    if (ok) snprintf(path, 512, "%s", (const char *)file);
    FcPatternDestroy(m);
    return ok;
}

static bool load_slot(int slot, const char *family, int weight, int slant) {
    char path[512];
    int idx;
    bool sb, si;
    if (!match_file(family, weight, slant, path, &idx, &sb, &si)) return false;
    Face *f = &faces[slot];
    memset(f, 0, sizeof *f);
    if (FT_New_Face(ft, path, idx, &f->face)) return false;
    snprintf(f->path, sizeof f->path, "%s", path);
    f->index = idx;
    f->synth_bold = sb;
    f->synth_italic = si;
    f->scalable = FT_IS_SCALABLE(f->face);
    f->color = FT_HAS_COLOR(f->face);
    f->hb = hb_ft_font_create_referenced(f->face);
    return true;
}

static void compute_metrics(void) {
    FT_Face f = faces[FACE_REG].face;
    FT_Set_Char_Size(f, 0, (FT_F26Dot6)(fm.px * 64), 72, 72);
    double asc = f->size->metrics.ascender / 64.0, desc = -f->size->metrics.descender / 64.0;
    double height = f->size->metrics.height / 64.0;
    double adv = 0;
    FT_UInt gi = FT_Get_Char_Index(f, 'M');
    if (gi && !FT_Load_Glyph(f, gi, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT)) adv = f->glyph->advance.x / 64.0;
    if (adv <= 0) adv = fm.px * 0.6;
    fm.cw = MAX(1, (int)ceil(adv * cfg.cell_width));
    double h = MAX(height, asc + desc);
    fm.ch = MAX(1, (int)ceil(h * cfg.line_height));
    fm.baseline = (int)round(asc + (fm.ch - (asc + desc)) / 2.0);
    double us = (double)f->size->metrics.y_scale / 65536.0 / 64.0;
    fm.ul_thick = MAX(1, (int)round(f->underline_thickness * us));
    fm.ul_pos = CLAMP(fm.baseline - (int)round(f->underline_position * us), fm.baseline + 1, fm.ch - fm.ul_thick);
    fm.strike_pos = fm.baseline - (int)round(asc * 0.3);
}

void font_set_size(float pt, float scale) {
    cur_pt = pt;
    cur_scale = scale;
    font_gen++; /* font_init comes through here too, after freeing every face */
    fm.px = pt * 96.0f / 72.0f * scale;
    compute_metrics();
    for (int i = 0; i < nfaces; i++) face_set_size(&faces[i]);
    font_atlas_reset();
}

void font_init(float scale) {
    if (!ft) {
        if (FT_Init_FreeType(&ft)) die("FreeType init failed");
        FcInit();
        gcache = xcalloc(gcap, sizeof(GEnt));
    }
    for (int i = 0; i < nfaces; i++) {
        hb_font_destroy(faces[i].hb);
        FT_Done_Face(faces[i].face);
    }
    nfaces = 0;
    memset(ccache, 0, sizeof ccache);
    if (!load_slot(FACE_REG, cfg.font_family, FC_WEIGHT_REGULAR, FC_SLANT_ROMAN) &&
        !load_slot(FACE_REG, "monospace", FC_WEIGHT_REGULAR, FC_SLANT_ROMAN))
        die("no usable font for '%s'", cfg.font_family);
    const char *fam[3] = {*cfg.bold_font ? cfg.bold_font : cfg.font_family,
                          *cfg.italic_font ? cfg.italic_font : cfg.font_family,
                          *cfg.bold_italic_font ? cfg.bold_italic_font : cfg.font_family};
    int wt[3] = {FC_WEIGHT_BOLD, FC_WEIGHT_REGULAR, FC_WEIGHT_BOLD};
    int sl[3] = {FC_SLANT_ROMAN, FC_SLANT_ITALIC, FC_SLANT_ITALIC};
    for (int i = 0; i < 3; i++)
        if (!load_slot(1 + i, fam[i], wt[i], sl[i])) {
            /* fall back to regular file with synthesis */
            load_slot(1 + i, cfg.font_family, FC_WEIGHT_REGULAR, FC_SLANT_ROMAN);
            faces[1 + i].synth_bold = wt[i] == FC_WEIGHT_BOLD;
            faces[1 + i].synth_italic = sl[i] != FC_SLANT_ROMAN;
        }
    nfaces = FACE_FALLBACK0;
    font_set_size(cfg.font_size, scale);
}

static bool face_has(int fi, uint32_t cp) { return FT_Get_Char_Index(faces[fi].face, cp) != 0; }

static bool is_emoji(uint32_t cp) { return (cp >= 0x1F000 && cp <= 0x1FAFF) || (cp >= 0x2600 && cp <= 0x27BF); }

int font_face_for(uint32_t cp, int style) {
    if (face_has(style, cp)) return style;
    uint32_t key = cp << 2 | style;
    uint32_t h = hash32(key) & (ARRLEN(ccache) - 1);
    for (uint32_t i = 0; i < 16; i++) {
        CEnt *e = &ccache[(h + i) & (ARRLEN(ccache) - 1)];
        if (e->key == key + 1) return e->face;
        if (!e->key) break;
    }
    int found = -1;
    if (style && face_has(FACE_REG, cp)) found = FACE_REG;
    for (int i = FACE_FALLBACK0; found < 0 && i < nfaces; i++)
        if (face_has(i, cp)) found = i;
    if (found < 0) {
        FcPattern *p = FcPatternCreate();
        FcCharSet *cs = FcCharSetCreate();
        FcCharSetAddChar(cs, cp);
        FcPatternAddCharSet(p, FC_CHARSET, cs);
        if (is_emoji(cp)) FcPatternAddBool(p, FC_COLOR, FcTrue);
        FcPatternAddString(p, FC_FAMILY, (const FcChar8 *)cfg.font_family);
        FcConfigSubstitute(NULL, p, FcMatchPattern);
        FcDefaultSubstitute(p);
        FcResult r;
        FcFontSet *set = FcFontSort(NULL, p, FcTrue, NULL, &r);
        for (int i = 0; set && i < set->nfont && i < 64 && found < 0; i++) {
            FcCharSet *fcs = NULL;
            if (FcPatternGetCharSet(set->fonts[i], FC_CHARSET, 0, &fcs) != FcResultMatch || !FcCharSetHasChar(fcs, cp)) continue;
            FcChar8 *file = NULL;
            int idx = 0;
            FcPatternGetString(set->fonts[i], FC_FILE, 0, &file);
            FcPatternGetInteger(set->fonts[i], FC_INDEX, 0, &idx);
            if (!file) continue;
            int before = nfaces;
            int fi = load_face((const char *)file, idx, false, false);
            if (fi < 0) continue;
            if (fi >= before) face_set_size(&faces[fi]);
            if (face_has(fi, cp)) found = fi;
        }
        if (set) FcFontSetDestroy(set);
        FcCharSetDestroy(cs);
        FcPatternDestroy(p);
    }
    if (found < 0) found = style;
    for (uint32_t i = 0; i < 16; i++) {
        CEnt *e = &ccache[(h + i) & (ARRLEN(ccache) - 1)];
        if (!e->key) { e->key = key + 1; e->face = found; break; }
    }
    return found;
}

uint32_t font_glyph_index(int face, uint32_t cp) { return FT_Get_Char_Index(faces[face].face, cp); }

/* --------------------------------------------------------------- box drawing */
static const uint16_t box_tbl[128] = {
    0x1100, 0x2200, 0x0011, 0x0022, 0x1100, 0x2200, 0x0011, 0x0022, 0x1100, 0x2200, 0x0011, 0x0022,
    0x0101, 0x0201, 0x0102, 0x0202, 0x1001, 0x2001, 0x1002, 0x2002, 0x0110, 0x0210, 0x0120, 0x0220,
    0x1010, 0x2010, 0x1020, 0x2020, 0x0111, 0x0211, 0x0121, 0x0112, 0x0122, 0x0221, 0x0212, 0x0222,
    0x1011, 0x2011, 0x1021, 0x1012, 0x1022, 0x2021, 0x2012, 0x2022, 0x1101, 0x2101, 0x1201, 0x2201,
    0x1102, 0x2102, 0x1202, 0x2202, 0x1110, 0x2110, 0x1210, 0x2210, 0x1120, 0x2120, 0x1220, 0x2220,
    0x1111, 0x2111, 0x1211, 0x2211, 0x1121, 0x1112, 0x1122, 0x2121, 0x1221, 0x2112, 0x1212, 0x2221,
    0x2212, 0x2122, 0x1222, 0x2222, 0x1100, 0x2200, 0x0011, 0x0022, 0x3300, 0x0033, 0x0301, 0x0103,
    0x0303, 0x3001, 0x1003, 0x3003, 0x0310, 0x0130, 0x0330, 0x3010, 0x1030, 0x3030, 0x0311, 0x0133,
    0x0333, 0x3011, 0x1033, 0x3033, 0x3301, 0x1103, 0x3303, 0x3310, 0x1130, 0x3330, 0x3311, 0x1133,
    0x3333, 0, 0, 0, 0, 0, 0, 0, 0x1000, 0x0010, 0x0100, 0x0001,
    0x2000, 0x0020, 0x0200, 0x0002, 0x1200, 0x0012, 0x2100, 0x0021,
};

static bool is_box(uint32_t cp) {
    return (cp >= 0x2500 && cp <= 0x259F) || (cp >= 0xE0B0 && cp <= 0xE0B3);
}

static void fill(uint8_t *b, int w, int h, int x0, int y0, int x1, int y1, uint8_t a) {
    x0 = CLAMP(x0, 0, w); x1 = CLAMP(x1, 0, w); y0 = CLAMP(y0, 0, h); y1 = CLAMP(y1, 0, h);
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) b[y * w + x] = MAX(b[y * w + x], a);
}

static void box_lines(uint8_t *b, int w, int h, uint16_t spec) {
    int t1 = MAX(1, (int)round(fm.px / 13.0)), t2 = t1 * 2 + (t1 == 1);
    int cx = w / 2, cy = h / 2;
    int dir[4] = {spec >> 12 & 15, spec >> 8 & 15, spec >> 4 & 15, spec & 15}; /* L R U D */
    /* extent of the junction so segments meet cleanly */
    int hv = MAX(dir[2], dir[3]), hh = MAX(dir[0], dir[1]);
    int jx = (hv == 2 ? t2 : hv == 3 ? t1 * 3 : t1) / 2 + 1, jy = (hh == 2 ? t2 : hh == 3 ? t1 * 3 : t1) / 2 + 1;
    for (int d = 0; d < 4; d++) {
        int k = dir[d];
        if (!k) continue;
        int th = k == 2 ? t2 : t1;
        int offs[2] = {0, 0}, n = 1;
        if (k == 3) { offs[0] = -t1; offs[1] = t1; n = 2; }
        for (int i = 0; i < n; i++) {
            if (d < 2) { /* horizontal */
                int y0 = cy - th / 2 + offs[i];
                if (d == 0) fill(b, w, h, 0, y0, cx + jx, y0 + th, 255);
                else fill(b, w, h, cx - jx + (k == 3 ? 0 : 0), y0, w, y0 + th, 255);
            } else {
                int x0 = cx - th / 2 + offs[i];
                if (d == 2) fill(b, w, h, x0, 0, x0 + th, cy + jy, 255);
                else fill(b, w, h, x0, cy - jy, x0 + th, h, 255);
            }
        }
    }
}

static void box_arc(uint8_t *b, int w, int h, uint32_t cp) {
    int t = MAX(1, (int)round(fm.px / 13.0));
    double cx = w / 2 - t / 2 + t / 2.0, cy = h / 2 - t / 2 + t / 2.0;
    double r = MIN(w, h) / 2.0;
    /* sx/sy: direction the lines leave the corner: ╭ right+down */
    int sx = (cp == 0x256D || cp == 0x2570) ? 1 : -1;
    int sy = (cp == 0x256D || cp == 0x256E) ? 1 : -1;
    double ox = cx + sx * r, oy = cy + sy * r;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double px = x + 0.5, py = y + 0.5;
            double a = 0;
            bool inq = (px - ox) * sx <= 0 && (py - oy) * sy <= 0;
            if (inq) {
                double d = fabs(hypot(px - ox, py - oy) - r);
                a = CLAMP(t / 2.0 + 0.5 - d, 0, 1);
            }
            if (a > 0) b[y * w + x] = MAX(b[y * w + x], (uint8_t)(a * 255));
        }
    /* straight tails */
    int x0 = (int)(cx - t / 2.0), y0 = (int)(cy - t / 2.0);
    if (sx > 0) fill(b, w, h, (int)ox, y0, w, y0 + t, 255); else fill(b, w, h, 0, y0, (int)ox + 1, y0 + t, 255);
    if (sy > 0) fill(b, w, h, x0, (int)oy, x0 + t, h, 255); else fill(b, w, h, x0, 0, x0 + t, (int)oy + 1, 255);
}

static void aa_line(uint8_t *b, int w, int h, double x0, double y0, double x1, double y1, double th) {
    double dx = x1 - x0, dy = y1 - y0, len = hypot(dx, dy);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            double px = x + 0.5 - x0, py = y + 0.5 - y0;
            double tt = CLAMP((px * dx + py * dy) / (len * len), 0, 1);
            double d = hypot(px - tt * dx, py - tt * dy);
            double a = CLAMP(th / 2 + 0.5 - d, 0, 1);
            if (a > 0) b[y * w + x] = MAX(b[y * w + x], (uint8_t)(a * 255));
        }
}

static void render_box(uint32_t cp, int w, int h, uint8_t *b) {
    memset(b, 0, w * h);
    if (cp >= 0x2500 && cp <= 0x257F) {
        if (cp >= 0x256D && cp <= 0x2570) box_arc(b, w, h, cp);
        else if (cp >= 0x2571 && cp <= 0x2573) {
            double th = MAX(1, fm.px / 13.0);
            if (cp != 0x2572) aa_line(b, w, h, w, 0, 0, h, th);
            if (cp != 0x2571) aa_line(b, w, h, 0, 0, w, h, th);
        } else box_lines(b, w, h, box_tbl[cp - 0x2500]);
        return;
    }
    if (cp == 0x2580) fill(b, w, h, 0, 0, w, h / 2, 255);
    else if (cp >= 0x2581 && cp <= 0x2588) fill(b, w, h, 0, h - (int)round(h * (cp - 0x2580) / 8.0), w, h, 255);
    else if (cp >= 0x2589 && cp <= 0x258F) fill(b, w, h, 0, 0, (int)round(w * (0x2590 - cp) / 8.0), h, 255);
    else if (cp == 0x2590) fill(b, w, h, w / 2, 0, w, h, 255);
    else if (cp >= 0x2591 && cp <= 0x2593) fill(b, w, h, 0, 0, w, h, (uint8_t)(64 * (cp - 0x2590)));
    else if (cp == 0x2594) fill(b, w, h, 0, 0, w, MAX(1, h / 8), 255);
    else if (cp == 0x2595) fill(b, w, h, w - MAX(1, w / 8), 0, w, h, 255);
    else if (cp >= 0x2596 && cp <= 0x259F) {
        static const uint8_t q[10] = {4, 8, 1, 13, 9, 7, 11, 2, 6, 14}; /* bits: 1 UL 2 UR 4 LL 8 LR */
        uint8_t m = q[cp - 0x2596];
        if (m & 1) fill(b, w, h, 0, 0, w / 2, h / 2, 255);
        if (m & 2) fill(b, w, h, w / 2, 0, w, h / 2, 255);
        if (m & 4) fill(b, w, h, 0, h / 2, w / 2, h, 255);
        if (m & 8) fill(b, w, h, w / 2, h / 2, w, h, 255);
    } else if (cp == 0xE0B0 || cp == 0xE0B2) {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                int cov = 0;
                for (int s = 0; s < 16; s++) {
                    double px = x + (s % 4 + 0.5) / 4, py = y + (s / 4 + 0.5) / 4;
                    double lim = (1 - fabs(2 * py / h - 1)) * w;
                    if (cp == 0xE0B0 ? px <= lim : (w - px) <= lim) cov++;
                }
                b[y * w + x] = cov * 255 / 16;
            }
    } else if (cp == 0xE0B1) {
        double th = MAX(1, fm.px / 13.0);
        aa_line(b, w, h, 0, 0, w - th / 2, h / 2.0, th);
        aa_line(b, w, h, w - th / 2, h / 2.0, 0, h, th);
    } else if (cp == 0xE0B3) {
        double th = MAX(1, fm.px / 13.0);
        aa_line(b, w, h, w, 0, th / 2, h / 2.0, th);
        aa_line(b, w, h, th / 2, h / 2.0, w, h, th);
    }
}

/* --------------------------------------------------------------- rasterize */
static void put_atlas(GlyphInfo *gi, int w, int h, const uint8_t *rgba) {
    int x, y;
    if (!atlas_alloc(w, h, &x, &y)) {
        font_atlas_reset();
        if (!atlas_alloc(w, h, &x, &y)) { gi->valid = 0; return; }
    }
    r_atlas_upload(x, y, w, h, rgba);
    float s = (float)r_atlas_size();
    gi->u0 = x / s; gi->v0 = y / s;
    gi->u1 = (x + w) / s; gi->v1 = (y + h) / s;
    gi->w = w; gi->h = h;
    gi->valid = 1;
}

static void rasterize(int face, uint32_t glyph, int ncells, GlyphInfo *gi) {
    memset(gi, 0, sizeof *gi);
    if (face == FACE_BOX) {
        int w = fm.cw * MAX(ncells, 1), h = fm.ch;
        uint8_t *m = xmalloc(w * h), *rgba = xmalloc(w * h * 4);
        render_box(glyph, w, h, m);
        for (int i = 0; i < w * h; i++) { rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = 255; rgba[i * 4 + 3] = m[i]; }
        put_atlas(gi, w, h, rgba);
        gi->left = 0;
        gi->top = fm.baseline;
        free(m);
        free(rgba);
        return;
    }
    Face *f = &faces[face];
    FT_Int32 flags = FT_LOAD_DEFAULT | FT_LOAD_TARGET_LIGHT;
    if (f->color) flags |= FT_LOAD_COLOR;
    if (FT_Load_Glyph(f->face, glyph, flags)) { gi->valid = 2; return; }
    FT_GlyphSlot s = f->face->glyph;
    if (f->synth_bold && s->format == FT_GLYPH_FORMAT_OUTLINE) FT_Outline_Embolden(&s->outline, (FT_Pos)(fm.px * 64 / 24));
    if (s->format != FT_GLYPH_FORMAT_BITMAP && FT_Render_Glyph(s, FT_RENDER_MODE_NORMAL)) { gi->valid = 2; return; }
    FT_Bitmap *bm = &s->bitmap;
    int bw = bm->width, bh = bm->rows;
    if (!bw || !bh) { gi->valid = 2; return; }
    uint8_t *rgba;
    int w = bw, h = bh, left = s->bitmap_left, top = s->bitmap_top;
    if (bm->pixel_mode == FT_PIXEL_MODE_BGRA) {
        /* color emoji: scale to fit ncells x 1 cell, un-premultiply */
        float sc = f->bscale;
        float fit = MIN((float)fm.cw * MAX(ncells, 1) / bw, (float)fm.ch / bh);
        if (bw * sc > fm.cw * MAX(ncells, 1) || bh * sc > fm.ch) sc = fit;
        w = MAX(1, (int)round(bw * sc));
        h = MAX(1, (int)round(bh * sc));
        rgba = xmalloc(w * h * 4);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                /* box filter */
                int sx0 = x * bw / w, sx1 = MAX(sx0 + 1, (x + 1) * bw / w);
                int sy0 = y * bh / h, sy1 = MAX(sy0 + 1, (y + 1) * bh / h);
                uint32_t acc[4] = {0}, n = 0;
                for (int yy = sy0; yy < sy1 && yy < bh; yy++)
                    for (int xx = sx0; xx < sx1 && xx < bw; xx++) {
                        uint8_t *p = bm->buffer + yy * bm->pitch + xx * 4;
                        acc[0] += p[2]; acc[1] += p[1]; acc[2] += p[0]; acc[3] += p[3];
                        n++;
                    }
                uint8_t *o = rgba + (y * w + x) * 4;
                uint32_t a = n ? acc[3] / n : 0;
                for (int c = 0; c < 3; c++) o[c] = a ? (uint8_t)MIN(255, acc[c] * 255 / (a * n)) : 0;
                o[3] = a;
            }
        left = (int)round((fm.cw * MAX(ncells, 1) - w) / 2.0);
        top = fm.baseline - (fm.ch - h) / 2;
        gi->colored = 1;
    } else {
        rgba = xmalloc(w * h * 4);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                uint8_t a;
                if (bm->pixel_mode == FT_PIXEL_MODE_MONO) a = (bm->buffer[y * bm->pitch + x / 8] >> (7 - x % 8) & 1) ? 255 : 0;
                else a = bm->buffer[y * bm->pitch + x];
                uint8_t *o = rgba + (y * w + x) * 4;
                o[0] = o[1] = o[2] = 255;
                o[3] = a;
            }
    }
    put_atlas(gi, w, h, rgba);
    gi->left = left;
    gi->top = top;
    free(rgba);
}

const GlyphInfo *font_glyph(int face, uint32_t glyph, int ncells) {
    if (face != FACE_BOX) ncells = faces[face].color ? ncells : 1;
    uint32_t key = (uint32_t)face << 24 ^ glyph ^ (uint32_t)ncells << 21;
    key = key ? key : 1;
    if (gcount * 2 > gcap) {
        /* grow */
        GEnt *old = gcache;
        uint32_t oc = gcap;
        gcap *= 2;
        gcache = xcalloc(gcap, sizeof(GEnt));
        gcount = 0;
        for (uint32_t i = 0; i < oc; i++)
            if (old[i].key) {
                uint32_t h = hash32(old[i].key) & (gcap - 1);
                while (gcache[h].key) h = (h + 1) & (gcap - 1);
                gcache[h] = old[i];
                gcount++;
            }
        free(old);
    }
    uint32_t h = hash32(key) & (gcap - 1);
    while (gcache[h].key) {
        if (gcache[h].key == key && gcache[h].ncells == ncells) return &gcache[h].gi;
        h = (h + 1) & (gcap - 1);
    }
    GlyphInfo gi;
    uint32_t before = gcount;
    rasterize(face, glyph, ncells, &gi);
    if (gcount < before) { /* atlas was reset during rasterize: recompute slot */
        h = hash32(key) & (gcap - 1);
        while (gcache[h].key) h = (h + 1) & (gcap - 1);
    }
    gcache[h].key = key;
    gcache[h].ncells = ncells;
    gcache[h].gi = gi;
    gcount++;
    return &gcache[h].gi;
}

/* --------------------------------------------------------------- shaping */
static void sg_push(Line *l, SGlyph g) {
    if (l->nsg == l->capsg) {
        l->capsg = MAX(16, l->capsg * 2);
        l->sg = xrealloc(l->sg, l->capsg * sizeof(SGlyph));
    }
    l->sg[l->nsg++] = g;
}

static int style_of(const Cell *c) { return ((c->attr & A_BOLD) ? 1 : 0) | ((c->attr & A_ITALIC) ? 2 : 0); }

void font_shape_line(Line *l, int cols) {
    static hb_buffer_t *buf;
    if (!buf) buf = hb_buffer_create();
    l->nsg = 0;
    l->dirty = 0;
    l->font_gen = font_gen;
    cols = MIN(cols, l->cols);
    int x = 0;
    while (x < cols) {
        Cell *c = &l->c[x];
        if ((c->attr & A_WCONT) || !c->ch || (c->ch == ' ' && !c->cc)) { x++; continue; }
        int w = (c->attr & A_WIDE) ? 2 : 1;
        if (is_box(c->ch)) {
            sg_push(l, (SGlyph){.col = x, .face = FACE_BOX, .ncells = 1, .glyph = c->ch});
            x += w;
            continue;
        }
        int style = style_of(c);
        int face = font_face_for(c->ch, style);
        /* extend run while same face/style */
        int e = x;
        hb_buffer_clear_contents(buf);
        while (e < cols) {
            Cell *d = &l->c[e];
            if (d->attr & A_WCONT) { e++; continue; }
            if (!d->ch || is_box(d->ch) || style_of(d) != style) break;
            if (e != x && d->ch != ' ' && font_face_for(d->ch, style) != face) break;
            if (d->ch == ' ' && e != x) {
                /* spaces end runs unless followed by same-face text (keeps runs short) */
                if (e + 1 >= cols || !l->c[e + 1].ch || l->c[e + 1].ch == ' ') break;
            }
            hb_buffer_add(buf, d->ch, e);
            if (d->cc) hb_buffer_add(buf, d->cc, e);
            e++;
        }
        if (e == x) { x++; continue; }
        hb_buffer_set_content_type(buf, HB_BUFFER_CONTENT_TYPE_UNICODE);
        hb_buffer_guess_segment_properties(buf);
        hb_buffer_set_direction(buf, HB_DIRECTION_LTR);
        hb_shape(faces[face].hb, buf, NULL, 0);
        unsigned n;
        hb_glyph_info_t *gi = hb_buffer_get_glyph_infos(buf, &n);
        hb_glyph_position_t *gp = hb_buffer_get_glyph_positions(buf, &n);
        int pen = 0;
        for (unsigned i = 0; i < n; i++) {
            int col = gi[i].cluster;
            if (i > 0 && (int)gi[i - 1].cluster == col) pen += gp[i - 1].x_advance;
            else pen = 0;
            int next = e;
            for (unsigned j = i + 1; j < n; j++)
                if ((int)gi[j].cluster != col) { next = gi[j].cluster; break; }
            int span = MAX(1, MIN(next - col, 255));
            if (gi[i].codepoint == 0 && l->c[col].ch == ' ') continue;
            sg_push(l, (SGlyph){.col = col, .face = face, .ncells = span, .glyph = gi[i].codepoint,
                                .xoff = (pen + gp[i].x_offset) / 64, .yoff = gp[i].y_offset / 64});
        }
        x = e;
    }
}
