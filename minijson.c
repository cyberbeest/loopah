#include "minijson.h"
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

struct JVal {
    enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } t;
    double num; int b; char *str;
    JVal **items; char **keys; int n;
};

static const char *skip(const char *p) { while (*p && isspace((unsigned char)*p)) p++; return p; }
static JVal *parse_value(const char **pp);

static char *parse_string(const char **pp) {
    const char *p = *pp;
    if (*p != '"') return NULL;
    p++;
    size_t cap = 64, n = 0;
    char *out = malloc(cap);
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\') {
            char e = *p++;
            switch (e) {
                case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break;
                case 'b': c = '\b'; break; case 'f': c = '\f'; break;
                case 'u': {                                   /* \uXXXX, written out as UTF-8 */
                    unsigned cp = 0;
                    for (int i = 0; i < 4 && isxdigit((unsigned char)*p); i++, p++) cp = cp * 16 + (unsigned)(isdigit((unsigned char)*p) ? *p - '0' : (tolower((unsigned char)*p) - 'a' + 10));
                    char u[4]; int k = 0;
                    if (cp < 0x80) u[k++] = (char)cp;
                    else if (cp < 0x800) { u[k++] = (char)(0xC0 | (cp >> 6)); u[k++] = (char)(0x80 | (cp & 0x3F)); }
                    else { u[k++] = (char)(0xE0 | (cp >> 12)); u[k++] = (char)(0x80 | ((cp >> 6) & 0x3F)); u[k++] = (char)(0x80 | (cp & 0x3F)); }
                    for (int i = 0; i < k; i++) { if (n + 2 > cap) out = realloc(out, cap *= 2); out[n++] = u[i]; }
                    continue;
                }
                default: c = e;
            }
        }
        if (n + 2 > cap) out = realloc(out, cap *= 2);
        out[n++] = c;
    }
    if (*p != '"') { free(out); return NULL; }
    out[n] = 0;
    *pp = p + 1;
    return out;
}

static JVal *parse_value(const char **pp) {
    const char *p = skip(*pp);
    JVal *v = calloc(1, sizeof *v);
    if (*p == '"') { v->t = J_STR; v->str = parse_string(&p); if (!v->str) { free(v); return NULL; } }
    else if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']';
        v->t = *p == '{' ? J_OBJ : J_ARR;
        p = skip(p + 1);
        int cap = 0;
        while (*p && *p != close) {
            char *key = NULL;
            if (v->t == J_OBJ) {
                key = parse_string(&p);
                if (!key) { json_free(v); return NULL; }
                p = skip(p);
                if (*p != ':') { free(key); json_free(v); return NULL; }
                p = skip(p + 1);
            }
            JVal *item = parse_value(&p);
            if (!item) { free(key); json_free(v); return NULL; }
            if (v->n == cap) { cap = cap ? cap * 2 : 8; v->items = realloc(v->items, cap * sizeof *v->items); v->keys = realloc(v->keys, cap * sizeof *v->keys); }
            v->items[v->n] = item; v->keys[v->n] = key; v->n++;
            p = skip(p);
            if (*p == ',') p = skip(p + 1);
            else if (*p != close) { json_free(v); return NULL; }
        }
        if (*p != close) { json_free(v); return NULL; }
        p++;
    }
    else if (!strncmp(p, "true", 4)) { v->t = J_BOOL; v->b = 1; p += 4; }
    else if (!strncmp(p, "false", 5)) { v->t = J_BOOL; v->b = 0; p += 5; }
    else if (!strncmp(p, "null", 4)) { v->t = J_NULL; p += 4; }
    else if (*p == '-' || isdigit((unsigned char)*p)) { char *end; v->t = J_NUM; v->num = strtod(p, &end); if (end == p) { free(v); return NULL; } p = end; }
    else { free(v); return NULL; }
    *pp = p;
    return v;
}

JVal *json_parse(const char *text) {
    const char *p = text;
    JVal *v = parse_value(&p);
    if (!v) return NULL;
    if (*skip(p)) { json_free(v); return NULL; }
    return v;
}

void json_free(JVal *v) {
    if (!v) return;
    for (int i = 0; i < v->n; i++) { json_free(v->items[i]); free(v->keys ? v->keys[i] : NULL); }
    free(v->items); free(v->keys); free(v->str); free(v);
}

JVal *json_get(const JVal *o, const char *key) {
    if (!o || o->t != J_OBJ) return NULL;
    for (int i = 0; i < o->n; i++) if (o->keys[i] && !strcmp(o->keys[i], key)) return o->items[i];
    return NULL;
}
JVal *json_at(const JVal *a, int i) { return (a && a->t == J_ARR && i >= 0 && i < a->n) ? a->items[i] : NULL; }
int json_len(const JVal *a) { return (a && a->t == J_ARR) ? a->n : 0; }
const char *json_str(const JVal *v, const char *def) { return (v && v->t == J_STR) ? v->str : def; }
double json_num(const JVal *v, double def) { return (v && v->t == J_NUM) ? v->num : def; }
int json_bool(const JVal *v, int def) { return (v && v->t == J_BOOL) ? v->b : def; }
