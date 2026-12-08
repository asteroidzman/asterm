#include "asterm.h"
#include <stdarg.h>
#include <time.h>
#include <wchar.h>
#include <ctype.h>

void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("asterm: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) die("out of memory"); return p; }
void *xcalloc(size_t n, size_t sz) { void *p = calloc(n ? n : 1, sz ? sz : 1); if (!p) die("out of memory"); return p; }
void *xrealloc(void *p, size_t n) { p = realloc(p, n ? n : 1); if (!p) die("out of memory"); return p; }
char *xstrdup(const char *s) { char *p = strdup(s ? s : ""); if (!p) die("out of memory"); return p; }

uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int utf8_encode(uint32_t cp, char *o) {
    if (cp < 0x80) { o[0] = cp; return 1; }
    if (cp < 0x800) { o[0] = 0xC0 | cp >> 6; o[1] = 0x80 | (cp & 63); return 2; }
    if (cp < 0x10000) { o[0] = 0xE0 | cp >> 12; o[1] = 0x80 | (cp >> 6 & 63); o[2] = 0x80 | (cp & 63); return 3; }
    o[0] = 0xF0 | cp >> 18; o[1] = 0x80 | (cp >> 12 & 63); o[2] = 0x80 | (cp >> 6 & 63); o[3] = 0x80 | (cp & 63);
    return 4;
}

int cwidth(uint32_t cp) {
    if (cp < 0x7f) return cp >= 0x20 ? 1 : 0;
    if (cp >= 0x1F300 && cp <= 0x1FAFF) return 2;          /* emoji / pictographs */
    if (cp >= 0xE000 && cp <= 0xF8FF) return 1;            /* private use (nerd fonts) */
    if (cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F)) return 0;
    int w = wcwidth((wchar_t)cp);
    return w < 0 ? 1 : w;
}

/* ---------------- Buf ---------------- */
void buf_put(Buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        b->cap = MAX(b->cap * 2, b->n + n + 64);
        b->s = xrealloc(b->s, b->cap);
    }
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = 0;
}
void buf_puts(Buf *b, const char *s) { buf_put(b, s, strlen(s)); }
void buf_printf(Buf *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < (int)sizeof tmp) { buf_put(b, tmp, n); return; }
    char *big = xmalloc(n + 1);
    va_start(ap, fmt);
    vsnprintf(big, n + 1, fmt, ap);
    va_end(ap);
    buf_put(b, big, n);
    free(big);
}
void buf_json_str(Buf *b, const char *s) {
    buf_put(b, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        char e[8];
        switch (*p) {
        case '"': buf_put(b, "\\\"", 2); break;
        case '\\': buf_put(b, "\\\\", 2); break;
        case '\n': buf_put(b, "\\n", 2); break;
        case '\r': buf_put(b, "\\r", 2); break;
        case '\t': buf_put(b, "\\t", 2); break;
        default:
            if (*p < 0x20) { snprintf(e, sizeof e, "\\u%04x", *p); buf_puts(b, e); }
            else buf_put(b, (const char *)p, 1);
        }
    }
    buf_put(b, "\"", 1);
}

/* ---------------- tiny JSON parser ---------------- */
static const char *jp;
static JVal *jparse_val(void);
static void jws(void) { while (*jp && isspace((unsigned char)*jp)) jp++; }

static char *jparse_str(void) {
    if (*jp != '"') return NULL;
    jp++;
    Buf b = {0};
    buf_put(&b, "", 0);
    while (*jp && *jp != '"') {
        if (*jp == '\\' && jp[1]) {
            jp++;
            char c = *jp++, o[4];
            switch (c) {
            case 'n': buf_put(&b, "\n", 1); break;
            case 't': buf_put(&b, "\t", 1); break;
            case 'r': buf_put(&b, "\r", 1); break;
            case 'b': buf_put(&b, "\b", 1); break;
            case 'f': buf_put(&b, "\f", 1); break;
            case 'u': {
                uint32_t cp = (uint32_t)strtoul((char[5]){jp[0], jp[1], jp[2], jp[3], 0}, NULL, 16);
                jp += 4;
                if (cp >= 0xD800 && cp < 0xDC00 && jp[0] == '\\' && jp[1] == 'u') {
                    uint32_t lo = (uint32_t)strtoul((char[5]){jp[2], jp[3], jp[4], jp[5], 0}, NULL, 16);
                    jp += 6;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                buf_put(&b, o, utf8_encode(cp, o));
                break;
            }
            default: buf_put(&b, &c, 1);
            }
        } else buf_put(&b, jp++, 1);
    }
    if (*jp == '"') jp++;
    return b.s;
}

static JVal *jparse_val(void) {
    jws();
    JVal *v = xcalloc(1, sizeof *v);
    if (*jp == '{' || *jp == '[') {
        bool obj = *jp == '{';
        v->type = obj ? J_OBJ : J_ARR;
        jp++;
        JVal **tail = &v->kids;
        for (;;) {
            jws();
            if (*jp == (obj ? '}' : ']')) { jp++; break; }
            if (!*jp) break;
            char *key = NULL;
            if (obj) {
                key = jparse_str();
                if (!key) break;
                jws();
                if (*jp == ':') jp++;
            }
            JVal *k = jparse_val();
            k->key = key;
            *tail = k;
            tail = &k->next;
            jws();
            if (*jp == ',') jp++;
        }
    } else if (*jp == '"') {
        v->type = J_STR;
        v->str = jparse_str();
    } else if (!strncmp(jp, "true", 4)) { v->type = J_BOOL; v->num = 1; jp += 4; }
    else if (!strncmp(jp, "false", 5)) { v->type = J_BOOL; jp += 5; }
    else if (!strncmp(jp, "null", 4)) { jp += 4; }
    else {
        char *end;
        v->type = J_NUM;
        v->num = strtod(jp, &end);
        if (end == jp) jp++; else jp = end;
    }
    return v;
}

JVal *json_parse(const char *s) { jp = s; return jparse_val(); }

void json_free(JVal *v) {
    while (v) {
        JVal *n = v->next;
        json_free(v->kids);
        free(v->str);
        free(v->key);
        free(v);
        v = n;
    }
}

JVal *json_get(JVal *o, const char *key) {
    if (!o || o->type != J_OBJ) return NULL;
    for (JVal *k = o->kids; k; k = k->next)
        if (k->key && !strcmp(k->key, key)) return k;
    return NULL;
}
const char *json_str(JVal *o, const char *key, const char *def) {
    JVal *v = json_get(o, key);
    return v && v->type == J_STR ? v->str : def;
}
double json_num(JVal *o, const char *key, double def) {
    JVal *v = json_get(o, key);
    if (!v) return def;
    if (v->type == J_NUM || v->type == J_BOOL) return v->num;
    if (v->type == J_STR) return atof(v->str);
    return def;
}
