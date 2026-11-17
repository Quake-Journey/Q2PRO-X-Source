/*
 * Copyright (C) 2026 Q2PRO-X contributors
 *
 * RECON-1 persistence authority.  The file is deliberately global to baseq2,
 * contains only typed numeric endpoints plus bounded metadata, and is never
 * passed through the command buffer.
 */

#include "client.h"
#include "reconnect_history.h"

#define JSMN_STATIC
#define JSMN_STRICT
#define JSMN_PARENT_LINKS
#include "common/jsmn.h"

#define RH_PATH       "q2pro-x/reconnect_history.json"
#define RH_TEMP_PATH  "q2pro-x/reconnect_history.json.tmp"
#define RH_MAX_BYTES  (64 * 1024)
#define RH_TOKENS     1024

typedef struct {
    rh_context_t context;
    int count;
    rh_entry_t entries[RH_MAX_ENTRIES];
} rh_state_t;

/* Private storage/time Seam. Production uses Q2PRO filesystem and UTC; the
 * fixture below supplies a bounded in-memory Adapter with injected failures. */
typedef struct {
    void *opaque;
    bool (*read)(void *opaque, const char *path, rh_state_t *out,
                 char *reason, size_t reason_size);
    bool (*persist)(void *opaque, const rh_state_t *state, const char *why);
    bool (*remove)(void *opaque);
    bool (*make_utc)(void *opaque, char out[RH_UTC_SIZE]);
} rh_adapter_t;

typedef enum {
    RH_PLAN_REFUSED = -1,
    RH_PLAN_UNCHANGED,
    RH_PLAN_CHANGED
} rh_plan_result_t;

static bool rh_read_production_(void *opaque, const char *path, rh_state_t *out,
                                char *reason, size_t reason_size);
static bool rh_persist_production_(void *opaque, const rh_state_t *state,
                                   const char *why);
static bool rh_remove_production_(void *opaque);
static bool rh_make_utc_production_(void *opaque, char out[RH_UTC_SIZE]);
static rh_plan_result_t rh_plan_observation_(const rh_state_t *current,
                                             rh_context_t context,
                                             const netadr_t *address,
                                             const char *gamedir, int limit,
                                             const rh_adapter_t *adapter,
                                             rh_state_t *next,
                                             char *reason, size_t reason_size);

static const rh_adapter_t rh_production_adapter = {
    NULL, rh_read_production_, rh_persist_production_,
    rh_remove_production_, rh_make_utc_production_
};
static const rh_adapter_t *rh_adapter = &rh_production_adapter;

static rh_state_t rh_state;
static uint64_t rh_revision;
static bool rh_authoritative;
static bool rh_initialized;
static bool rh_limit_callback;
static bool rh_pending_startup;
static bool rh_cold_start_selected;
static rh_entry_t rh_pending_entry;
static cvar_t *rh_auto;
static cvar_t *rh_limit;

static const char *rh_context_name_(rh_context_t context)
{
    switch (context) {
    case RH_CONTEXT_NONE:   return "none";
    case RH_CONTEXT_REMOTE: return "remote";
    case RH_CONTEXT_LOCAL:  return "local";
    case RH_CONTEXT_DEMO:   return "demo";
    default:                return "invalid";
    }
}

const char *RH_ContextName(rh_context_t context)
{
    return rh_context_name_(context);
}

static bool rh_context_parse_(const char *s, rh_context_t *out)
{
    if (!strcmp(s, "none")) *out = RH_CONTEXT_NONE;
    else if (!strcmp(s, "remote")) *out = RH_CONTEXT_REMOTE;
    else if (!strcmp(s, "local")) *out = RH_CONTEXT_LOCAL;
    else if (!strcmp(s, "demo")) *out = RH_CONTEXT_DEMO;
    else return false;
    return true;
}

static bool rh_remote_address_(const netadr_t *a)
{
    if (!a || (a->type != NA_IP && a->type != NA_IP6) || !a->port)
        return false;
    if (a->type == NA_IP) {
        if (a->ip.u8[0] == 127 || a->ip.u32[0] == 0 ||
            (a->ip.u8[0] == 255 && a->ip.u8[1] == 255 &&
             a->ip.u8[2] == 255 && a->ip.u8[3] == 255))
            return false;
    } else {
        static const byte zero[16];
        static const byte loopback[16] = { 0, 0, 0, 0, 0, 0, 0, 0,
                                           0, 0, 0, 0, 0, 0, 0, 1 };
        if (!memcmp(a->ip.u8, zero, sizeof(zero)) ||
            !memcmp(a->ip.u8, loopback, sizeof(loopback)))
            return false;
    }
    return true;
}

static bool rh_normalize_address_(const netadr_t *in, rh_entry_t *entry)
{
    const char *normalized;
    if (!rh_remote_address_(in))
        return false;
    entry->address = *in;
    normalized = NET_AdrToString(in);
    if (!normalized || !*normalized || strlen(normalized) >= sizeof(entry->endpoint))
        return false;
    Q_strlcpy(entry->endpoint, normalized, sizeof(entry->endpoint));
    return true;
}

static bool rh_parse_endpoint_(const char *text, rh_entry_t *entry)
{
    netadr_t address;
    const char *normalized;
    if (!text || !*text || !NET_StringToAdrNumeric(text, &address, PORT_SERVER) ||
        !rh_remote_address_(&address))
        return false;
    normalized = NET_AdrToString(&address);
    if (!normalized || strcmp(text, normalized))
        return false;
    entry->address = address;
    Q_strlcpy(entry->endpoint, normalized, sizeof(entry->endpoint));
    return true;
}

static bool rh_valid_gamedir_(const char *s)
{
    size_t n = strlen(s);
    if (n >= MAX_QPATH || !strcmp(s, ".") || !strcmp(s, ".."))
        return false;
    for (size_t i = 0; i < n; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return false;
    }
    return true;
}

static bool rh_leap_(int y)
{
    return !(y % 4) && ((y % 100) || !(y % 400));
}

static bool rh_valid_utc_(const char *s)
{
    int y, mo, d, h, mi, sec;
    int days;
    char tail;
    if (strlen(s) != 20 ||
        sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2dZ%c",
               &y, &mo, &d, &h, &mi, &sec, &tail) != 6)
        return false;
    if (y < 1970 || y > 9999 || mo < 1 || mo > 12 || d < 1 ||
        h < 0 || h > 23 || mi < 0 || mi > 59 || sec < 0 || sec > 60)
        return false;
    static const byte month_days[12] =
        { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    days = month_days[mo - 1] + (mo == 2 && rh_leap_(y));
    return d <= days;
}

static void rh_format_local_(rh_entry_t *entry)
{
    int y, mo, d, h, mi, sec;
    struct tm utc = { 0 }, local;
    time_t value;
    entry->last_played_local[0] = 0;
    if (!rh_valid_utc_(entry->last_played_utc) ||
        sscanf(entry->last_played_utc, "%4d-%2d-%2dT%2d:%2d:%2dZ",
               &y, &mo, &d, &h, &mi, &sec) != 6)
        return;
    utc.tm_year = y - 1900;
    utc.tm_mon = mo - 1;
    utc.tm_mday = d;
    utc.tm_hour = h;
    utc.tm_min = mi;
    utc.tm_sec = sec > 59 ? 59 : sec;
#ifdef _WIN32
    value = _mkgmtime(&utc);
    if (value == (time_t)-1 || localtime_s(&local, &value))
        return;
#else
    value = timegm(&utc);
    if (value == (time_t)-1 || !localtime_r(&value, &local))
        return;
#endif
    strftime(entry->last_played_local, sizeof(entry->last_played_local),
             "%Y-%m-%d %H:%M", &local);
}

static bool rh_make_utc_production_(void *opaque, char out[RH_UTC_SIZE])
{
    (void)opaque;
    time_t now = time(NULL);
    struct tm utc;
#ifdef _WIN32
    if (gmtime_s(&utc, &now))
        return false;
#else
    if (!gmtime_r(&now, &utc))
        return false;
#endif
    return strftime(out, RH_UTC_SIZE, "%Y-%m-%dT%H:%M:%SZ", &utc) == 20;
}

static int rh_tok_skip_(const jsmntok_t *tokens, int index)
{
    int next = index + 1;
    for (int i = 0; i < tokens[index].size; i++)
        next = rh_tok_skip_(tokens, next);
    return next;
}

static bool rh_tok_eq_(const char *json, const jsmntok_t *tok, const char *s)
{
    size_t n = strlen(s);
    return tok->type == JSMN_STRING && tok->end - tok->start == (int)n &&
           !memcmp(json + tok->start, s, n);
}

static bool rh_tok_string_(const char *json, const jsmntok_t *tok,
                           char *out, size_t out_size)
{
    int n;
    if (tok->type != JSMN_STRING || tok->start < 0 || tok->end < tok->start)
        return false;
    n = tok->end - tok->start;
    if ((size_t)n >= out_size)
        return false;
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)json[tok->start + i];
        if (c == '\\' || c < 32 || c >= 127)
            return false;
    }
    memcpy(out, json + tok->start, n);
    out[n] = 0;
    return true;
}

static bool rh_object_unique_keys_(const char *json, const jsmntok_t *tokens,
                                   int object_index)
{
    int key_index[8];
    int count = 0;
    int cursor = object_index + 1;
    const jsmntok_t *object = &tokens[object_index];
    if (object->type != JSMN_OBJECT || object->size > (int)q_countof(key_index))
        return false;
    for (int i = 0; i < object->size; i++) {
        const jsmntok_t *key = &tokens[cursor];
        if (key->type != JSMN_STRING || key->size != 1)
            return false;
        for (int j = 0; j < count; j++) {
            const jsmntok_t *old = &tokens[key_index[j]];
            int oldn = old->end - old->start;
            int newn = key->end - key->start;
            if (oldn == newn && !memcmp(json + old->start, json + key->start, oldn))
                return false;
        }
        key_index[count++] = cursor;
        cursor = rh_tok_skip_(tokens, cursor);
    }
    return true;
}

static bool rh_parse_server_(const char *json, const jsmntok_t *tokens,
                             int object_index, rh_entry_t *out,
                             char *reason, size_t reason_size)
{
    bool have_endpoint = false, have_gamedir = false, have_time = false;
    int cursor = object_index + 1;
    char endpoint[MAX_QPATH];
    memset(out, 0, sizeof(*out));
    if (!rh_object_unique_keys_(json, tokens, object_index)) {
        Q_strlcpy(reason, "duplicate or invalid server object keys", reason_size);
        return false;
    }
    for (int i = 0; i < tokens[object_index].size; i++) {
        const jsmntok_t *key = &tokens[cursor];
        const jsmntok_t *value = &tokens[cursor + 1];
        if (rh_tok_eq_(json, key, "endpoint")) {
            if (!rh_tok_string_(json, value, endpoint, sizeof(endpoint)) ||
                !rh_parse_endpoint_(endpoint, out)) {
                Q_strlcpy(reason, "invalid or non-canonical remote endpoint", reason_size);
                return false;
            }
            have_endpoint = true;
        } else if (rh_tok_eq_(json, key, "gamedir")) {
            if (!rh_tok_string_(json, value, out->gamedir, sizeof(out->gamedir)) ||
                !rh_valid_gamedir_(out->gamedir)) {
                Q_strlcpy(reason, "invalid gamedir metadata", reason_size);
                return false;
            }
            have_gamedir = true;
        } else if (rh_tok_eq_(json, key, "last_played_utc")) {
            if (!rh_tok_string_(json, value, out->last_played_utc,
                                sizeof(out->last_played_utc)) ||
                !rh_valid_utc_(out->last_played_utc)) {
                Q_strlcpy(reason, "invalid last_played_utc", reason_size);
                return false;
            }
            have_time = true;
        } else {
            Q_strlcpy(reason, "unknown server object key", reason_size);
            return false;
        }
        cursor = rh_tok_skip_(tokens, cursor);
    }
    if (!have_endpoint || !have_gamedir || !have_time) {
        Q_strlcpy(reason, "incomplete server object", reason_size);
        return false;
    }
    rh_format_local_(out);
    return true;
}

static bool rh_parse_(const char *json, size_t len, rh_state_t *out,
                      char *reason, size_t reason_size)
{
    jsmn_parser parser;
    jsmntok_t tokens[RH_TOKENS];
    int ntokens, cursor;
    bool have_schema = false, have_context = false, have_servers = false;
    char context[16];
    memset(out, 0, sizeof(*out));
    if (!json || !len || len > RH_MAX_BYTES) {
        Q_strlcpy(reason, len > RH_MAX_BYTES ? "file exceeds 64 KiB" : "empty file",
                  reason_size);
        return false;
    }
    jsmn_init(&parser);
    ntokens = jsmn_parse(&parser, json, len, tokens, q_countof(tokens));
    if (ntokens < 1 || tokens[0].type != JSMN_OBJECT ||
        rh_tok_skip_(tokens, 0) != ntokens) {
        Q_strlcpy(reason, "malformed JSON or trailing data", reason_size);
        return false;
    }
    if (!rh_object_unique_keys_(json, tokens, 0)) {
        Q_strlcpy(reason, "duplicate or invalid top-level keys", reason_size);
        return false;
    }
    cursor = 1;
    for (int i = 0; i < tokens[0].size; i++) {
        const jsmntok_t *key = &tokens[cursor];
        const jsmntok_t *value = &tokens[cursor + 1];
        if (rh_tok_eq_(json, key, "schema")) {
            if (value->type != JSMN_PRIMITIVE || value->end - value->start != 1 ||
                json[value->start] != '1') {
                Q_strlcpy(reason, "unsupported schema", reason_size);
                return false;
            }
            have_schema = true;
        } else if (rh_tok_eq_(json, key, "last_play_context")) {
            if (!rh_tok_string_(json, value, context, sizeof(context)) ||
                !rh_context_parse_(context, &out->context)) {
                Q_strlcpy(reason, "invalid last_play_context", reason_size);
                return false;
            }
            have_context = true;
        } else if (rh_tok_eq_(json, key, "servers")) {
            int item;
            if (value->type != JSMN_ARRAY || value->size > RH_MAX_ENTRIES) {
                Q_strlcpy(reason, "servers array exceeds 100 records", reason_size);
                return false;
            }
            item = cursor + 2;
            for (int j = 0; j < value->size; j++) {
                rh_entry_t entry;
                if (tokens[item].type != JSMN_OBJECT ||
                    !rh_parse_server_(json, tokens, item, &entry, reason, reason_size))
                    return false;
                for (int k = 0; k < out->count; k++) {
                    if (NET_IsEqualAdr(&entry.address, &out->entries[k].address)) {
                        Q_strlcpy(reason, "duplicate server endpoint", reason_size);
                        return false;
                    }
                }
                out->entries[out->count++] = entry;
                item = rh_tok_skip_(tokens, item);
            }
            have_servers = true;
        } else {
            Q_strlcpy(reason, "unknown top-level key", reason_size);
            return false;
        }
        cursor = rh_tok_skip_(tokens, cursor);
    }
    if (!have_schema || !have_context || !have_servers) {
        Q_strlcpy(reason, "incomplete document", reason_size);
        return false;
    }
    if ((out->context == RH_CONTEXT_REMOTE && out->count == 0) ||
        (out->context == RH_CONTEXT_NONE && out->count != 0)) {
        Q_strlcpy(reason, "last_play_context contradicts servers array", reason_size);
        return false;
    }
    Q_strlcpy(reason, "ok", reason_size);
    return true;
}

static bool rh_state_equal_(const rh_state_t *a, const rh_state_t *b)
{
    if (a->context != b->context || a->count != b->count)
        return false;
    for (int i = 0; i < a->count; i++) {
        if (!NET_IsEqualAdr(&a->entries[i].address, &b->entries[i].address) ||
            strcmp(a->entries[i].gamedir, b->entries[i].gamedir) ||
            strcmp(a->entries[i].last_played_utc, b->entries[i].last_played_utc))
            return false;
    }
    return true;
}

static bool rh_read_(const char *path, rh_state_t *out,
                     char *reason, size_t reason_size)
{
    qhandle_t f = 0;
    int64_t length = FS_OpenFile(path, &f,
        FS_MODE_READ | FS_TYPE_REAL | FS_PATH_BASE);
    char *data;
    int got;
    bool ok;
    if (length == Q_ERR(ENOENT)) {
        Q_strlcpy(reason, "not found", reason_size);
        return false;
    }
    if (length < 0 || !f) {
        Q_snprintf(reason, reason_size, "open failed: %s", Q_ErrorString((int)length));
        return false;
    }
    if (length <= 0 || length > RH_MAX_BYTES) {
        FS_CloseFile(f);
        Q_strlcpy(reason, length > RH_MAX_BYTES ? "file exceeds 64 KiB" : "empty file",
                  reason_size);
        return false;
    }
    data = Z_TagMalloc((size_t)length + 1, TAG_GENERAL);
    got = FS_Read(data, (size_t)length, f);
    FS_CloseFile(f);
    if (got != length) {
        Z_Free(data);
        Q_strlcpy(reason, "short read", reason_size);
        return false;
    }
    data[length] = 0;
    ok = rh_parse_(data, (size_t)length, out, reason, reason_size);
    Z_Free(data);
    return ok;
}

static bool rh_read_production_(void *opaque, const char *path, rh_state_t *out,
                                char *reason, size_t reason_size)
{
    (void)opaque;
    return rh_read_(path, out, reason, reason_size);
}

static bool rh_append_(char *buffer, size_t capacity, size_t *used,
                       const char *format, ...) q_printf(4, 5);
static bool rh_append_(char *buffer, size_t capacity, size_t *used,
                       const char *format, ...)
{
    va_list ap;
    int n;
    if (*used >= capacity)
        return false;
    va_start(ap, format);
    n = Q_vsnprintf(buffer + *used, capacity - *used, format, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= capacity - *used)
        return false;
    *used += (size_t)n;
    return true;
}

static bool rh_serialize_(const rh_state_t *state, char *buffer,
                          size_t capacity, size_t *length)
{
    size_t used = 0;
    if (!rh_append_(buffer, capacity, &used,
        "{\n  \"schema\": 1,\n  \"last_play_context\": \"%s\",\n  \"servers\": [",
        rh_context_name_(state->context)))
        return false;
    for (int i = 0; i < state->count; i++) {
        const rh_entry_t *e = &state->entries[i];
        if (!rh_append_(buffer, capacity, &used,
            "%s\n    {\"endpoint\": \"%s\", \"gamedir\": \"%s\", "
            "\"last_played_utc\": \"%s\"}",
            i ? "," : "", e->endpoint, e->gamedir, e->last_played_utc))
            return false;
    }
    if (!rh_append_(buffer, capacity, &used, "\n  ]\n}\n"))
        return false;
    *length = used;
    return true;
}

static bool rh_persist_production_(void *opaque, const rh_state_t *state,
                                   const char *why)
{
    (void)opaque;
    char *document = Z_TagMalloc(RH_MAX_BYTES + 1, TAG_GENERAL);
    size_t length = 0;
    qhandle_t f = 0;
    int ret;
    rh_state_t verified;
    char reason[128];
    bool ok = false;
    if (!rh_serialize_(state, document, RH_MAX_BYTES + 1, &length)) {
        Com_WPrintf("Reconnect history: bounded serialization failed (%s).\n", why);
        goto done;
    }
    ret = (int)FS_OpenFile(RH_TEMP_PATH, &f,
        FS_MODE_WRITE | FS_FLAG_TEXT | FS_PATH_BASE);
    if (ret < 0 || !f) {
        Com_WPrintf("Reconnect history: could not open temporary file: %s.\n",
                    Q_ErrorString(ret));
        goto done;
    }
    ret = FS_Write(document, length, f);
    {
        int close_ret = FS_CloseFile(f);
        f = 0;
        if (ret != (int)length || close_ret < 0) {
            Com_WPrintf("Reconnect history: temporary write failed.\n");
            goto cleanup_temp;
        }
    }
    if (!rh_read_(RH_TEMP_PATH, &verified, reason, sizeof(reason)) ||
        !rh_state_equal_(state, &verified)) {
        Com_WPrintf("Reconnect history: temporary verification failed (%s).\n", reason);
        goto cleanup_temp;
    }
    ret = FS_ReplaceFileEx(RH_TEMP_PATH, RH_PATH, FS_PATH_BASE);
    if (ret != Q_ERR_SUCCESS) {
        Com_WPrintf("Reconnect history: atomic replace failed: %s.\n",
                    Q_ErrorString(ret));
        goto cleanup_temp;
    }
    ok = true;
    goto done;

cleanup_temp:
    FS_RemoveFileEx(RH_TEMP_PATH, FS_PATH_BASE);
done:
    if (f)
        FS_CloseFile(f);
    Z_Free(document);
    return ok;
}

static bool rh_remove_production_(void *opaque)
{
    (void)opaque;
    int primary = FS_RemoveFileEx(RH_PATH, FS_PATH_BASE);
    int temporary = FS_RemoveFileEx(RH_TEMP_PATH, FS_PATH_BASE);
    bool ok_primary = primary == Q_ERR_SUCCESS || primary == Q_ERR(ENOENT);
    bool ok_temp = temporary == Q_ERR_SUCCESS || temporary == Q_ERR(ENOENT);
    if (!ok_primary || !ok_temp) {
        Com_WPrintf("Reconnect history: history disabled in memory, but removal "
                    "failed (primary=%s, temporary=%s).\n",
                    Q_ErrorString(primary), Q_ErrorString(temporary));
    }
    return ok_primary && ok_temp;
}

static int rh_effective_limit_(void)
{
    int value = rh_limit ? rh_limit->integer : 1;
    return Q_clip(value, 0, RH_MAX_ENTRIES);
}

static void rh_publish_(const rh_state_t *next, const char *why)
{
    rh_state = *next;
    rh_revision++;
    if (rh_effective_limit_() == 0) {
        rh_adapter->remove(rh_adapter->opaque);
        rh_authoritative = false;
    } else if (rh_adapter->persist(rh_adapter->opaque, &rh_state, why))
        rh_authoritative = true;
    else {
        rh_authoritative = false;
        Com_WPrintf("Reconnect history: state changed in memory but was not persisted.\n");
    }
}

static void rh_apply_limit_(int limit)
{
    rh_state_t next = rh_state;
    if (limit < 0) limit = 0;
    if (limit > RH_MAX_ENTRIES) limit = RH_MAX_ENTRIES;
    if (next.count > limit)
        next.count = limit;
    if (limit == 0 && next.context == RH_CONTEXT_REMOTE)
        next.context = RH_CONTEXT_NONE;
    if (!rh_state_equal_(&rh_state, &next))
        rh_publish_(&next, limit ? "history limit pruning" : "history disabled");
    else if (limit == 0) {
        rh_adapter->remove(rh_adapter->opaque);
        rh_authoritative = false;
    }
}

static void rh_limit_changed_(cvar_t *self)
{
    int clamped;
    if (rh_limit_callback)
        return;
    rh_limit_callback = true;
    clamped = Cvar_ClampInteger(self, 0, RH_MAX_ENTRIES);
    rh_limit_callback = false;
    if (rh_initialized)
        rh_apply_limit_(clamped);
}

static void rh_print_f_(void)
{
    const char *eligibility;
    if (!rh_auto || !rh_auto->integer)
        eligibility = "disabled by cl_reconnect_last_server_auto";
    else if (rh_effective_limit_() == 0)
        eligibility = "disabled by cl_reconnect_history_limit 0";
    else if (!rh_authoritative)
        eligibility = "refused: history is not authoritative";
    else if (rh_state.context != RH_CONTEXT_REMOTE)
        eligibility = "ineligible: last play context is not remote";
    else if (rh_state.count < 1)
        eligibility = "ineligible: no retained remote server";
    else
        eligibility = "eligible on an otherwise idle cold start";
    Com_Printf("Reconnect history: schema=1 path=baseq2/%s limit=%d "
               "context=%s entries=%d revision=%" PRIu64 " authoritative=%s\n"
               "Automatic reconnect: %s\n",
               RH_PATH, rh_effective_limit_(), rh_context_name_(rh_state.context),
               rh_state.count, rh_revision, rh_authoritative ? "yes" : "no",
               eligibility);
    for (int i = 0; i < rh_state.count; i++) {
        const rh_entry_t *e = &rh_state.entries[i];
        Com_Printf("%3d. %s  mod=%s  last=%s local (%s UTC)\n",
                   i + 1, e->endpoint,
                   e->gamedir[0] ? e->gamedir : "baseq2",
                   e->last_played_local[0] ? e->last_played_local : "unavailable",
                   e->last_played_utc);
    }
}

static void rh_clear_f_(void)
{
    rh_state_t next;
    if (Cmd_From() == FROM_STUFFTEXT || Cmd_From() == FROM_RCON) {
        Com_Printf("reconnect_history_clear is local-only.\n");
        return;
    }
    memset(&next, 0, sizeof(next));
    if (!rh_state_equal_(&rh_state, &next)) {
        rh_state = next;
        rh_revision++;
    }
    if (rh_adapter->remove(rh_adapter->opaque))
        Com_Printf("Reconnect history cleared.\n");
    else
        Com_Printf("Reconnect history cleared in memory; disk removal failed.\n");
    rh_authoritative = false;
}

typedef struct {
    char primary[RH_MAX_BYTES + 1];
    char temporary[RH_MAX_BYTES + 1];
    size_t primary_len;
    size_t temporary_len;
    char utc[RH_UTC_SIZE];
    unsigned read_calls, persist_calls, remove_calls, clock_calls;
    bool fail_write, fail_readback, fail_replace, fail_remove;
} rh_memory_adapter_t;

static bool rh_memory_read_(void *opaque, const char *path, rh_state_t *out,
                            char *reason, size_t reason_size)
{
    rh_memory_adapter_t *memory = opaque;
    const char *data;
    size_t length;
    memory->read_calls++;
    if (!strcmp(path, RH_TEMP_PATH)) {
        data = memory->temporary;
        length = memory->temporary_len;
    } else {
        data = memory->primary;
        length = memory->primary_len;
    }
    if (!length) {
        Q_strlcpy(reason, "not found", reason_size);
        return false;
    }
    return rh_parse_(data, length, out, reason, reason_size);
}

static bool rh_memory_persist_(void *opaque, const rh_state_t *state,
                               const char *why)
{
    rh_memory_adapter_t *memory = opaque;
    rh_state_t verified;
    char reason[64];
    (void)why;
    memory->persist_calls++;
    memory->temporary_len = 0;
    if (memory->fail_write ||
        !rh_serialize_(state, memory->temporary, sizeof(memory->temporary),
                       &memory->temporary_len))
        return false;
    if (memory->fail_readback) {
        memory->temporary[0] = '[';
        return false;
    }
    if (!rh_memory_read_(memory, RH_TEMP_PATH, &verified,
                         reason, sizeof(reason)) ||
        !rh_state_equal_(state, &verified))
        return false;
    if (memory->fail_replace)
        return false;
    memcpy(memory->primary, memory->temporary, memory->temporary_len + 1);
    memory->primary_len = memory->temporary_len;
    memory->temporary_len = 0;
    memory->temporary[0] = 0;
    return true;
}

static bool rh_memory_remove_(void *opaque)
{
    rh_memory_adapter_t *memory = opaque;
    memory->remove_calls++;
    if (memory->fail_remove)
        return false;
    memory->primary_len = memory->temporary_len = 0;
    memory->primary[0] = memory->temporary[0] = 0;
    return true;
}

static bool rh_memory_utc_(void *opaque, char out[RH_UTC_SIZE])
{
    rh_memory_adapter_t *memory = opaque;
    memory->clock_calls++;
    if (!rh_valid_utc_(memory->utc))
        return false;
    Q_strlcpy(out, memory->utc, RH_UTC_SIZE);
    return true;
}

static rh_adapter_t rh_make_memory_adapter_(rh_memory_adapter_t *memory)
{
    const rh_adapter_t result = {
        memory, rh_memory_read_, rh_memory_persist_,
        rh_memory_remove_, rh_memory_utc_
    };
    return result;
}

static void rh_fixture_check_(bool ok, const char *label, int *passed, int *total)
{
    (*total)++;
    if (ok)
        (*passed)++;
    else
        Com_Printf("RECONNECT_HISTORY_FIXTURE failed: %s\n", label);
}

static void rh_fixture_f_(void)
{
    static const char valid[] =
        "{\"schema\":1,\"last_play_context\":\"remote\",\"servers\":["
        "{\"endpoint\":\"203.0.113.7:27910\",\"gamedir\":\"opentdm\","
        "\"last_played_utc\":\"2026-09-02T13:42:11Z\"}]}";
    static const char *invalid[] = {
        "{\"schema\":1,\"schema\":1,\"last_play_context\":\"none\",\"servers\":[]}",
        "{\"schema\":2,\"last_play_context\":\"none\",\"servers\":[]}",
        "{\"schema\":1,\"last_play_context\":\"remote\",\"servers\":["
          "{\"endpoint\":\"203.0.113.7:27910;quit\",\"gamedir\":\"opentdm\","
          "\"last_played_utc\":\"2026-09-02T13:42:11Z\"}]}",
        "{\"schema\":1,\"last_play_context\":\"remote\",\"servers\":["
          "{\"endpoint\":\"203.0.113.7:27910\",\"gamedir\":\"../evil\","
          "\"last_played_utc\":\"2026-09-02T13:42:11Z\"}]}",
        "{\"schema\":1,\"last_play_context\":\"none\",\"servers\":[]} trailing",
        "{\"schema\":1,\"last_play_context\":\"remote\",\"servers\":["
          "{\"endpoint\":\"203.0.113.7:27910\",\"gamedir\":\"opentdm\","
          "\"last_played_utc\":\"2026-09-02T13:42:11Z\"},"
          "{\"endpoint\":\"203.0.113.7:27910\",\"gamedir\":\"openffa\","
          "\"last_played_utc\":\"2026-09-03T13:42:11Z\"}]}",
        "{\"schema\":1,\"last_play_context\":\"remote\",\"servers\":[]}",
        "{\"schema\":1,\"last_play_context\":\"none\",\"servers\":["
          "{\"endpoint\":\"203.0.113.7:27910\",\"gamedir\":\"opentdm\","
          "\"last_played_utc\":\"2026-09-02T13:42:11Z\"}]}",
        "{\"schema\":1,\"last_play_context\":\"remote\",\"servers\":["
          "{\"endpoint\":\"203.0.113.7:27910\",\"gamedir\":\"open\\\\ffa\","
          "\"last_played_utc\":\"2026-09-02T13:42:11Z\"}]}",
        "{\"schema\":1,\"last_play_context\":\"remote\",\"servers\":["
          "{\"endpoint\":\"203.0.113.7:27910\",\"gamedir\":\"opentdm\","
          "\"last_played_utc\":\"2026-02-30T13:42:11Z\"}]}"
    };
    rh_state_t parsed, reparsed, state, next, hundred;
    rh_memory_adapter_t memory;
    rh_adapter_t adapter;
    rh_entry_t endpoint;
    netadr_t address_a, address_b;
    char reason[128];
    char *serialized = Z_TagMalloc(RH_MAX_BYTES + 1, TAG_GENERAL);
    char primary_before[2048];
    size_t serialized_len = 0;
    int passed = 0, total = 0;
    bool valid_ok;

    valid_ok = rh_parse_(valid, strlen(valid), &parsed, reason, sizeof(reason)) &&
        parsed.context == RH_CONTEXT_REMOTE && parsed.count == 1 &&
        !strcmp(parsed.entries[0].endpoint, "203.0.113.7:27910") &&
        !strcmp(parsed.entries[0].gamedir, "opentdm");
    rh_fixture_check_(valid_ok, "valid schema-1 document", &passed, &total);

    rh_fixture_check_(valid_ok &&
        rh_serialize_(&parsed, serialized, RH_MAX_BYTES + 1, &serialized_len) &&
        rh_parse_(serialized, serialized_len, &reparsed, reason, sizeof(reason)) &&
        rh_state_equal_(&parsed, &reparsed), "schema roundtrip", &passed, &total);

    for (int i = 0; i < (int)q_countof(invalid); i++) {
        char label[48];
        Q_snprintf(label, sizeof(label), "invalid document %d rejected", i);
        rh_fixture_check_(!rh_parse_(invalid[i], strlen(invalid[i]), &reparsed,
                                    reason, sizeof(reason)),
                          label, &passed, &total);
    }

    {
        bool all_truncated_rejected = true;
        for (size_t i = 1; i < strlen(valid); i++) {
            if (rh_parse_(valid, i, &reparsed, reason, sizeof(reason))) {
                all_truncated_rejected = false;
                break;
            }
        }
        rh_fixture_check_(all_truncated_rejected, "every structural truncation rejected",
                          &passed, &total);
    }
    rh_fixture_check_(!rh_parse_(valid, RH_MAX_BYTES + 1, &reparsed,
                                reason, sizeof(reason)),
                      "oversized file rejected before access", &passed, &total);
    rh_fixture_check_(rh_parse_endpoint_("[2001:db8::1]:27910", &endpoint),
                      "canonical bracketed IPv6 accepted", &passed, &total);
    rh_fixture_check_(!rh_parse_endpoint_("203.0.113.7", &endpoint) &&
                      !rh_parse_endpoint_("example.com:27910", &endpoint) &&
                      !rh_parse_endpoint_("127.0.0.1:27910", &endpoint) &&
                      !rh_parse_endpoint_("0.0.0.0:27910", &endpoint) &&
                      !rh_parse_endpoint_("255.255.255.255:27910", &endpoint),
                      "implicit-port and non-remote endpoints rejected", &passed, &total);

    memset(&hundred, 0, sizeof(hundred));
    hundred.context = RH_CONTEXT_REMOTE;
    hundred.count = RH_MAX_ENTRIES;
    for (int i = 0; i < hundred.count; i++) {
        char text[64];
        Q_snprintf(text, sizeof(text), "198.51.100.%d:%d", i + 1, 28000 + i);
        rh_parse_endpoint_(text, &hundred.entries[i]);
        Q_strlcpy(hundred.entries[i].gamedir, "openffa",
                  sizeof(hundred.entries[i].gamedir));
        Q_strlcpy(hundred.entries[i].last_played_utc, "2026-09-02T13:42:11Z",
                  sizeof(hundred.entries[i].last_played_utc));
    }
    rh_fixture_check_(rh_serialize_(&hundred, serialized, RH_MAX_BYTES + 1,
                                    &serialized_len) &&
                      rh_parse_(serialized, serialized_len, &reparsed,
                                reason, sizeof(reason)) && reparsed.count == 100,
                      "100-entry hard-bound document accepted", &passed, &total);
    {
        size_t used = 0;
        bool built = rh_append_(serialized, RH_MAX_BYTES + 1, &used,
            "{\"schema\":1,\"last_play_context\":\"remote\",\"servers\":[");
        for (int i = 0; built && i < 101; i++) {
            built = rh_append_(serialized, RH_MAX_BYTES + 1, &used,
                "%s{\"endpoint\":\"198.51.100.%d:%d\",\"gamedir\":\"\","
                "\"last_played_utc\":\"2026-09-02T13:42:11Z\"}",
                i ? "," : "", i + 1, 28000 + i);
        }
        built = built && rh_append_(serialized, RH_MAX_BYTES + 1, &used, "]}");
        rh_fixture_check_(built && !rh_parse_(serialized, used, &reparsed,
                                              reason, sizeof(reason)),
                          "101-entry document rejected", &passed, &total);
    }

    memset(&memory, 0, sizeof(memory));
    Q_strlcpy(memory.utc, "2026-09-04T10:00:00Z", sizeof(memory.utc));
    adapter = rh_make_memory_adapter_(&memory);
    memset(&state, 0, sizeof(state));
    NET_StringToAdr("203.0.113.10:27910", &address_a, PORT_SERVER);
    NET_StringToAdr("203.0.113.11:27911", &address_b, PORT_SERVER);
    rh_fixture_check_(rh_plan_observation_(&state, RH_CONTEXT_REMOTE,
                                           &address_a, "opentdm", 2, &adapter,
                                           &next, reason, sizeof(reason)) == RH_PLAN_CHANGED &&
                      next.count == 1 && next.context == RH_CONTEXT_REMOTE &&
                      memory.clock_calls == 1,
                      "first active remote frame plans one MRU insertion",
                      &passed, &total);
    state = next;
    rh_fixture_check_(adapter.persist(adapter.opaque, &state, "fixture") &&
                      memory.primary_len > 0 && memory.temporary_len == 0,
                      "memory Adapter write-readback-replace transaction",
                      &passed, &total);
    rh_fixture_check_(rh_plan_observation_(&state, RH_CONTEXT_REMOTE,
                                           &address_a, "opentdm", 2, &adapter,
                                           &next, reason, sizeof(reason)) == RH_PLAN_UNCHANGED &&
                      memory.clock_calls == 1,
                      "same-top no-op does not request a timestamp", &passed, &total);

    Q_strlcpy(memory.utc, "2026-09-04T10:01:00Z", sizeof(memory.utc));
    rh_fixture_check_(rh_plan_observation_(&state, RH_CONTEXT_REMOTE,
                                           &address_b, "openffa", 2, &adapter,
                                           &next, reason, sizeof(reason)) == RH_PLAN_CHANGED &&
                      next.count == 2 && NET_IsEqualAdr(&next.entries[0].address, &address_b) &&
                      NET_IsEqualAdr(&next.entries[1].address, &address_a),
                      "remote B enters ahead of A", &passed, &total);
    state = next;
    Q_strlcpy(memory.utc, "2026-09-03T09:00:00Z", sizeof(memory.utc));
    rh_fixture_check_(rh_plan_observation_(&state, RH_CONTEXT_REMOTE,
                                           &address_a, "opentdm", 2, &adapter,
                                           &next, reason, sizeof(reason)) == RH_PLAN_CHANGED &&
                      next.count == 2 && NET_IsEqualAdr(&next.entries[0].address, &address_a) &&
                      NET_IsEqualAdr(&next.entries[1].address, &address_b) &&
                      !strcmp(next.entries[0].last_played_utc, memory.utc),
                      "A promotion is unique and order wins over backward clock",
                      &passed, &total);
    state = next;
    rh_fixture_check_(rh_plan_observation_(&state, RH_CONTEXT_LOCAL,
                                           NULL, "", 2, &adapter, &next,
                                           reason, sizeof(reason)) == RH_PLAN_CHANGED &&
                      next.context == RH_CONTEXT_LOCAL && next.count == 2,
                      "local context preserves remote MRU", &passed, &total);
    state = next;
    rh_fixture_check_(rh_plan_observation_(&state, RH_CONTEXT_DEMO,
                                           NULL, "", 2, &adapter, &next,
                                           reason, sizeof(reason)) == RH_PLAN_CHANGED &&
                      next.context == RH_CONTEXT_DEMO && next.count == 2,
                      "demo context preserves remote MRU", &passed, &total);
    rh_fixture_check_(rh_plan_observation_(&state, RH_CONTEXT_REMOTE,
                                           &address_b, "openffa", 0, &adapter,
                                           &next, reason, sizeof(reason)) == RH_PLAN_REFUSED,
                      "limit zero refuses cross-process capture", &passed, &total);

    if (memory.primary_len < sizeof(primary_before)) {
        memcpy(primary_before, memory.primary, memory.primary_len + 1);
        memory.fail_write = true;
        rh_fixture_check_(!adapter.persist(adapter.opaque, &state, "write fault") &&
                          !memcmp(primary_before, memory.primary, memory.primary_len + 1),
                          "write fault preserves old primary", &passed, &total);
        memory.fail_write = false;
        memory.fail_readback = true;
        rh_fixture_check_(!adapter.persist(adapter.opaque, &state, "readback fault") &&
                          !memcmp(primary_before, memory.primary, memory.primary_len + 1),
                          "readback fault preserves old primary", &passed, &total);
        memory.fail_readback = false;
        memory.fail_replace = true;
        rh_fixture_check_(!adapter.persist(adapter.opaque, &state, "replace fault") &&
                          !memcmp(primary_before, memory.primary, memory.primary_len + 1),
                          "replace fault preserves old primary", &passed, &total);
        memory.fail_replace = false;
        memory.fail_remove = true;
        rh_fixture_check_(!adapter.remove(adapter.opaque) && memory.primary_len > 0,
                          "failed clear reports retained bytes", &passed, &total);
        memory.fail_remove = false;
        rh_fixture_check_(adapter.remove(adapter.opaque) &&
                          memory.primary_len == 0 && memory.temporary_len == 0,
                          "successful clear removes primary and temp", &passed, &total);
    } else {
        rh_fixture_check_(false, "fixture primary exceeds comparison buffer", &passed, &total);
    }

    Com_Printf("RECONNECT_HISTORY_FIXTURE %s %d/%d\n",
               passed == total ? "PASS" : "FAIL", passed, total);
    Z_Free(serialized);
}

static void rh_startup_probe_f_(void)
{
    const char *menu = UI_GetActiveMenuName();
    Com_Printf("RECONNECT_STARTUP_PROBE selected=%s menu=%s key_dest=%d "
               "intro_active=%s intro_starts=%u main_menu_opens=%u\n",
               rh_cold_start_selected ? "yes" : "no",
               menu && *menu ? menu : "none", cls.key_dest,
               CL_StartupIntro_IsActive() ? "yes" : "no",
               CL_StartupIntro_GetStartCount(),
               UI_GetMainMenuOpenCount());
}

static const cmdreg_t rh_commands[] = {
    { "reconnect_history", rh_print_f_ },
    { "reconnect_history_clear", rh_clear_f_ },
    { "reconnect_history_fixture", rh_fixture_f_ },
    { "reconnect_startup_probe", rh_startup_probe_f_ },
    { NULL }
};

void RH_Init(void)
{
    char reason[128];
    rh_state_t loaded;
    if (rh_initialized)
        return;
    rh_auto = Cvar_Get("cl_reconnect_last_server_auto", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    rh_limit = Cvar_Get("cl_reconnect_history_limit", "10",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    rh_limit->changed = rh_limit_changed_;
    rh_limit_changed_(rh_limit);
    memset(&rh_state, 0, sizeof(rh_state));
    rh_adapter = &rh_production_adapter;
    if (rh_effective_limit_() > 0 &&
        rh_adapter->read(rh_adapter->opaque, RH_PATH, &loaded,
                         reason, sizeof(reason))) {
        rh_state = loaded;
        rh_authoritative = true;
        if (rh_state.count > rh_effective_limit_()) {
            rh_state.count = rh_effective_limit_();
            rh_revision++;
            if (!rh_adapter->persist(rh_adapter->opaque, &rh_state,
                                     "startup limit pruning"))
                rh_authoritative = false;
        }
    } else if (rh_effective_limit_() > 0 && strcmp(reason, "not found")) {
        Com_WPrintf("Reconnect history ignored: %s. Automatic reconnect suppressed.\n",
                    reason);
    } else if (rh_effective_limit_() == 0) {
        rh_adapter->remove(rh_adapter->opaque);
    }
    rh_initialized = true;
    Cmd_Register(rh_commands);
}

void RH_Shutdown(void)
{
    if (!rh_initialized)
        return;
    Cmd_Deregister(rh_commands);
    rh_initialized = false;
    rh_pending_startup = false;
    rh_cold_start_selected = false;
}

void RH_GetSnapshot(rh_snapshot_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->revision = rh_revision;
    out->last_context = rh_state.context;
    out->limit = rh_effective_limit_();
    out->count = rh_state.count;
    out->authoritative = rh_authoritative;
    memcpy(out->entries, rh_state.entries,
           (size_t)rh_state.count * sizeof(rh_state.entries[0]));
}

bool RH_GetNewestRemote(netadr_t *address, char *endpoint, size_t endpoint_size)
{
    if (rh_effective_limit_() == 0 || !rh_authoritative || rh_state.count < 1)
        return false;
    if (address)
        *address = rh_state.entries[0].address;
    if (endpoint && endpoint_size)
        Q_strlcpy(endpoint, rh_state.entries[0].endpoint, endpoint_size);
    return true;
}

static rh_plan_result_t rh_plan_observation_(const rh_state_t *current,
                                             rh_context_t context,
                                             const netadr_t *address,
                                             const char *gamedir, int limit,
                                             const rh_adapter_t *adapter,
                                             rh_state_t *next,
                                             char *reason, size_t reason_size)
{
    *next = *current;
    if (context != RH_CONTEXT_REMOTE) {
        if (next->context == context)
            return RH_PLAN_UNCHANGED;
        next->context = context;
        return RH_PLAN_CHANGED;
    }
    if (!rh_remote_address_(address) || limit == 0) {
        Q_strlcpy(reason, limit == 0 ? "history disabled" : "non-remote endpoint",
                  reason_size);
        return RH_PLAN_REFUSED;
    }
    rh_entry_t candidate;
    memset(&candidate, 0, sizeof(candidate));
    if (!rh_normalize_address_(address, &candidate) ||
        !rh_valid_gamedir_(gamedir ? gamedir : "")) {
        Q_strlcpy(reason, "invalid active-session metadata", reason_size);
        return RH_PLAN_REFUSED;
    }
    Q_strlcpy(candidate.gamedir, gamedir ? gamedir : "", sizeof(candidate.gamedir));
    if (next->context == RH_CONTEXT_REMOTE && next->count > 0 &&
        NET_IsEqualAdr(&candidate.address, &next->entries[0].address) &&
        !strcmp(candidate.gamedir, next->entries[0].gamedir))
        return RH_PLAN_UNCHANGED;
    if (!adapter->make_utc(adapter->opaque, candidate.last_played_utc)) {
        Q_strlcpy(reason, "UTC clock unavailable", reason_size);
        return RH_PLAN_REFUSED;
    }
    rh_format_local_(&candidate);
    int found = -1;
    for (int i = 0; i < next->count; i++) {
        if (NET_IsEqualAdr(&candidate.address, &next->entries[i].address)) {
            found = i;
            break;
        }
    }
    if (found >= 0) {
        memmove(&next->entries[1], &next->entries[0],
                (size_t)found * sizeof(next->entries[0]));
    } else {
        int move = next->count < limit - 1 ? next->count : limit - 1;
        if (move > 0)
            memmove(&next->entries[1], &next->entries[0],
                    (size_t)move * sizeof(next->entries[0]));
        if (next->count < limit)
            next->count++;
    }
    next->entries[0] = candidate;
    next->context = RH_CONTEXT_REMOTE;
    if (next->count > limit)
        next->count = limit;
    return RH_PLAN_CHANGED;
}

void RH_ObserveActiveSession(bool demo, bool local, const netadr_t *address,
                             const char *gamedir)
{
    rh_state_t next;
    rh_context_t context = demo ? RH_CONTEXT_DEMO
                                : local ? RH_CONTEXT_LOCAL : RH_CONTEXT_REMOTE;
    char reason[64];
    rh_plan_result_t result = rh_plan_observation_(
        &rh_state, context, address, gamedir, rh_effective_limit_(), rh_adapter,
        &next, reason, sizeof(reason));
    if (result == RH_PLAN_CHANGED) {
        rh_publish_(&next, context == RH_CONTEXT_DEMO ? "demo became active" :
                           context == RH_CONTEXT_LOCAL ? "local play became active" :
                           "remote server became active");
    } else if (result == RH_PLAN_REFUSED && strcmp(reason, "history disabled")) {
        Com_WPrintf("Reconnect history: active session not stored (%s).\n", reason);
    }
}

bool RH_ResolveColdStart(void)
{
    rh_pending_startup = false;
    if (!rh_initialized || !rh_auto || !rh_auto->integer ||
        rh_effective_limit_() == 0 || !rh_authoritative ||
        rh_state.context != RH_CONTEXT_REMOTE || rh_state.count < 1)
        return false;
    rh_pending_entry = rh_state.entries[0];
    rh_pending_startup = true;
    rh_cold_start_selected = true;
    return true;
}

bool RH_TakePendingColdStart(netadr_t *address, char *endpoint,
                             size_t endpoint_size)
{
    if (!rh_pending_startup)
        return false;
    rh_pending_startup = false;
    if (address)
        *address = rh_pending_entry.address;
    if (endpoint && endpoint_size)
        Q_strlcpy(endpoint, rh_pending_entry.endpoint, endpoint_size);
    return true;
}
