/*
Copyright (C) 2026 Q2PRO-X

Small JSON tree and writer for the OpenTDM-X integration host.
*/

#include "otx_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JSMN_STATIC
#define JSMN_STRICT
#include "common/jsmn.h"

typedef struct {
    const char *js;
    jsmntok_t *t;
    int n, i;
    bool bad;
} oj_parse_t;

static char *oj_strndup(const char *s, size_t n)
{
    char *p = malloc(n + 1);
    if (p) {
        memcpy(p, s, n);
        p[n] = 0;
    }
    return p;
}

// JSON string body -> UTF-8; refuses NUL and unpaired surrogates.
static char *oj_decode(const char *s, const char *e)
{
    char *out = malloc((size_t)(e - s) * 3 + 1), *o = out;
    if (!out)
        return NULL;
    while (s < e) {
        unsigned c = (unsigned char)*s++;
        if (c == '\\') {
            if (s >= e)
                goto bad;
            c = (unsigned char)*s++;
            switch (c) {
            case '"': case '\\': case '/': break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                char hex[5];
                if (e - s < 4)
                    goto bad;
                memcpy(hex, s, 4);
                hex[4] = 0;
                s += 4;
                c = (unsigned)strtoul(hex, NULL, 16);
                if (c >= 0xd800 && c <= 0xdbff) {
                    unsigned lo;
                    if (e - s < 6 || s[0] != '\\' || s[1] != 'u')
                        goto bad;
                    memcpy(hex, s + 2, 4);
                    lo = (unsigned)strtoul(hex, NULL, 16);
                    if (lo < 0xdc00 || lo > 0xdfff)
                        goto bad;
                    s += 6;
                    c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
                } else if (c >= 0xdc00 && c <= 0xdfff) {
                    goto bad;
                }
                if (!c)
                    goto bad;
                if (c < 0x80) {
                    *o++ = (char)c;
                } else if (c < 0x800) {
                    *o++ = (char)(0xc0 | c >> 6);
                    *o++ = (char)(0x80 | (c & 63));
                } else if (c < 0x10000) {
                    *o++ = (char)(0xe0 | c >> 12);
                    *o++ = (char)(0x80 | (c >> 6 & 63));
                    *o++ = (char)(0x80 | (c & 63));
                } else {
                    *o++ = (char)(0xf0 | c >> 18);
                    *o++ = (char)(0x80 | (c >> 12 & 63));
                    *o++ = (char)(0x80 | (c >> 6 & 63));
                    *o++ = (char)(0x80 | (c & 63));
                }
                continue;
            }
            default:
                goto bad;
            }
        }
        *o++ = (char)c;
    }
    *o = 0;
    return out;
bad:
    free(out);
    return NULL;
}

static oj_node_t *oj_build(oj_parse_t *p)
{
    if (p->i >= p->n) {
        p->bad = true;
        return NULL;
    }
    const jsmntok_t *t = &p->t[p->i++];
    oj_node_t *n = calloc(1, sizeof(*n));
    if (!n) {
        p->bad = true;
        return NULL;
    }
    const char *s = p->js + t->start, *e = p->js + t->end;
    switch (t->type) {
    case JSMN_STRING:
        n->type = OJ_STRING;
        n->str = oj_decode(s, e);
        if (!n->str)
            p->bad = true;
        break;
    case JSMN_PRIMITIVE:
        n->type = *s == 't' || *s == 'f' ? OJ_BOOL : *s == 'n' ? OJ_NULL : OJ_NUMBER;
        n->str = oj_strndup(s, (size_t)(e - s));
        break;
    case JSMN_ARRAY:
    case JSMN_OBJECT:
        n->type = t->type == JSMN_ARRAY ? OJ_ARRAY : OJ_OBJECT;
        n->count = t->size;
        n->items = calloc(t->size ? t->size : 1, sizeof(*n->items));
        if (!n->items) {
            p->bad = true;
            break;
        }
        for (int k = 0; k < t->size && !p->bad; k++) {
            char *key = NULL;
            if (n->type == OJ_OBJECT) {
                if (p->i >= p->n || p->t[p->i].type != JSMN_STRING) {
                    p->bad = true;
                    break;
                }
                key = oj_decode(p->js + p->t[p->i].start, p->js + p->t[p->i].end);
                p->i++;
            }
            n->items[k] = oj_build(p);
            if (n->items[k])
                n->items[k]->key = key;
            else
                free(key);
        }
        break;
    default:
        p->bad = true;
    }
    return n;
}

oj_node_t *OJ_Parse(const char *text, size_t len, char *err, size_t errsize)
{
    jsmn_parser jp;
    oj_parse_t p = { text };
    int cap = 256;

    for (;;) {
        jsmntok_t *t = realloc(p.t, sizeof(*t) * cap);
        if (!t) {
            free(p.t);
            snprintf(err, errsize, "out of memory");
            return NULL;
        }
        p.t = t;
        jsmn_init(&jp);
        p.n = jsmn_parse(&jp, text, len, p.t, cap);
        if (p.n == JSMN_ERROR_NOMEM && cap < (1 << 22)) {
            cap *= 4;
            continue;
        }
        break;
    }
    if (p.n < 1) {
        free(p.t);
        snprintf(err, errsize, "malformed JSON");
        return NULL;
    }
    oj_node_t *root = oj_build(&p);
    free(p.t);
    if (p.bad || p.i != p.n) {
        OJ_Free(root);
        snprintf(err, errsize, "malformed JSON");
        return NULL;
    }
    return root;
}

oj_node_t *OJ_LoadFile(const char *ospath, size_t max_size, char *err, size_t errsize)
{
    FILE *f = fopen(ospath, "rb");
    char *data;
    long len;

    if (!f) {
        snprintf(err, errsize, "cannot open %s", ospath);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) || (len = ftell(f)) < 0 || (size_t)len > max_size || fseek(f, 0, SEEK_SET)) {
        fclose(f);
        snprintf(err, errsize, "%s is too large or unreadable", ospath);
        return NULL;
    }
    data = malloc((size_t)len + 1);
    if (!data || fread(data, 1, (size_t)len, f) != (size_t)len) {
        free(data);
        fclose(f);
        snprintf(err, errsize, "cannot read %s", ospath);
        return NULL;
    }
    fclose(f);
    data[len] = 0;
    oj_node_t *root = OJ_Parse(data, (size_t)len, err, errsize);
    free(data);
    return root;
}

void OJ_Free(oj_node_t *n)
{
    if (!n)
        return;
    for (int i = 0; i < n->count; i++)
        OJ_Free(n->items[i]);
    free(n->items);
    free(n->key);
    free(n->str);
    free(n);
}

oj_node_t *OJ_Get(const oj_node_t *obj, const char *key)
{
    if (!obj || obj->type != OJ_OBJECT)
        return NULL;
    for (int i = 0; i < obj->count; i++)
        if (obj->items[i] && obj->items[i]->key && !strcmp(obj->items[i]->key, key))
            return obj->items[i];
    return NULL;
}

int OJ_Len(const oj_node_t *n)
{
    return n && (n->type == OJ_ARRAY || n->type == OJ_OBJECT) ? n->count : 0;
}

oj_node_t *OJ_At(const oj_node_t *n, int i)
{
    return n && i >= 0 && i < OJ_Len(n) ? n->items[i] : NULL;
}

const char *OJ_Str(const oj_node_t *n, const char *def)
{
    return n && n->str && n->type != OJ_NULL ? n->str : def;
}

const char *OJ_GetStr(const oj_node_t *obj, const char *key, const char *def)
{
    return OJ_Str(OJ_Get(obj, key), def);
}

int OJ_GetInt(const oj_node_t *obj, const char *key, int def)
{
    const oj_node_t *n = OJ_Get(obj, key);
    return n && n->type == OJ_NUMBER ? atoi(n->str) : def;
}

bool OJ_GetBool(const oj_node_t *obj, const char *key, bool def)
{
    const oj_node_t *n = OJ_Get(obj, key);
    return n && n->type == OJ_BOOL ? n->str[0] == 't' : def;
}

const char *OJ_Lang(const oj_node_t *labels, bool ru, const char *def)
{
    const char *s;
    if (!labels)
        return def;
    if (labels->type == OJ_STRING)
        return labels->str;
    s = OJ_GetStr(labels, ru ? "ru" : "en", NULL);
    if (!s || !*s)
        s = OJ_GetStr(labels, ru ? "en" : "ru", NULL);
    return s && *s ? s : def;
}

// ---------------------------------------------------------------- writer

static void ojw_raw(oj_writer_t *w, const char *s, size_t n)
{
    if (w->bad)
        return;
    if (w->len + n + 1 > w->cap) {
        size_t cap = w->cap ? w->cap : 1024;
        while (w->len + n + 1 > cap)
            cap *= 2;
        char *p = realloc(w->buf, cap);
        if (!p) {
            w->bad = true;
            return;
        }
        w->buf = p;
        w->cap = cap;
    }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len] = 0;
}

static void ojw_sep(oj_writer_t *w)
{
    if (w->depth > 0) {
        if (!w->first[w->depth])
            ojw_raw(w, ",", 1);
        w->first[w->depth] = 0;
    }
}

static void ojw_quoted(oj_writer_t *w, const char *s)
{
    ojw_raw(w, "\"", 1);
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        char esc[8];
        if (c == '"' || c == '\\') {
            esc[0] = '\\';
            esc[1] = (char)c;
            ojw_raw(w, esc, 2);
        } else if (c < 0x20) {
            snprintf(esc, sizeof(esc), "\\u%04x", c);
            ojw_raw(w, esc, 6);
        } else {
            ojw_raw(w, s, 1);
        }
    }
    ojw_raw(w, "\"", 1);
}

void OJW_Open(oj_writer_t *w, char c)
{
    ojw_sep(w);
    ojw_raw(w, &c, 1);
    if (w->depth < 31)
        w->first[++w->depth] = 1;
    else
        w->bad = true;
}

void OJW_Close(oj_writer_t *w, char c)
{
    ojw_raw(w, &c, 1);
    if (w->depth > 0)
        w->depth--;
}

void OJW_Key(oj_writer_t *w, const char *key)
{
    ojw_sep(w);
    ojw_quoted(w, key);
    ojw_raw(w, ":", 1);
    w->first[w->depth] = 1;
}

void OJW_Str(oj_writer_t *w, const char *s)
{
    ojw_sep(w);
    ojw_quoted(w, s ? s : "");
}

void OJW_Int(oj_writer_t *w, long long v)
{
    char b[32];
    ojw_sep(w);
    snprintf(b, sizeof(b), "%lld", v);
    ojw_raw(w, b, strlen(b));
}

void OJW_Bool(oj_writer_t *w, bool v)
{
    ojw_sep(w);
    ojw_raw(w, v ? "true" : "false", v ? 4 : 5);
}

void OJW_Raw(oj_writer_t *w, const char *json)
{
    ojw_sep(w);
    ojw_raw(w, json, strlen(json));
}

void OJW_KeyStr(oj_writer_t *w, const char *key, const char *s)
{
    OJW_Key(w, key);
    OJW_Str(w, s);
}

void OJW_KeyInt(oj_writer_t *w, const char *key, long long v)
{
    OJW_Key(w, key);
    OJW_Int(w, v);
}

void OJW_Free(oj_writer_t *w)
{
    free(w->buf);
    memset(w, 0, sizeof(*w));
}
