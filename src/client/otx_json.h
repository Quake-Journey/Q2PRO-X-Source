/*
Copyright (C) 2026 Q2PRO-X

Small JSON tree and writer for the OpenTDM-X integration host (catalog, menu,
presets, manifests, IPC messages). Parsing is jsmn-based; every string is
decoded to UTF-8 once. Trees are malloc-owned and freed with OJ_Free.
*/

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { OJ_NULL, OJ_BOOL, OJ_NUMBER, OJ_STRING, OJ_ARRAY, OJ_OBJECT } oj_type_t;

typedef struct oj_node_s {
    oj_type_t type;
    char *key;      // member name inside an object, else NULL
    char *str;      // decoded string; literal text for numbers/bools
    int count;
    struct oj_node_s **items;
} oj_node_t;

oj_node_t *OJ_Parse(const char *text, size_t len, char *err, size_t errsize);
oj_node_t *OJ_LoadFile(const char *ospath, size_t max_size, char *err, size_t errsize);
void OJ_Free(oj_node_t *n);

oj_node_t *OJ_Get(const oj_node_t *obj, const char *key);
int OJ_Len(const oj_node_t *n);
oj_node_t *OJ_At(const oj_node_t *n, int i);
const char *OJ_Str(const oj_node_t *n, const char *def);     // string, number or bool text
const char *OJ_GetStr(const oj_node_t *obj, const char *key, const char *def);
int OJ_GetInt(const oj_node_t *obj, const char *key, int def);
bool OJ_GetBool(const oj_node_t *obj, const char *key, bool def);
// {"en": "...", "ru": "..."} -> the requested language, falling back to the other
const char *OJ_Lang(const oj_node_t *labels, bool ru, const char *def);

typedef struct {
    char *buf;
    size_t len, cap;
    int depth;
    uint8_t first[32];
    bool bad;
} oj_writer_t;

void OJW_Open(oj_writer_t *w, char c);      // '{' or '['
void OJW_Close(oj_writer_t *w, char c);
void OJW_Key(oj_writer_t *w, const char *key);
void OJW_Str(oj_writer_t *w, const char *s);
void OJW_Int(oj_writer_t *w, long long v);
void OJW_Bool(oj_writer_t *w, bool v);
void OJW_Raw(oj_writer_t *w, const char *json);    // a complete JSON value
void OJW_KeyStr(oj_writer_t *w, const char *key, const char *s);
void OJW_KeyInt(oj_writer_t *w, const char *key, long long v);
void OJW_Free(oj_writer_t *w);
