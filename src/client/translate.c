/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

/*
 * translate.c -- /en async translation command + provider abstraction.
 *
 * Per Phase 3 of the Russian console-input TZ. Functional providers in
 * v1: Google v2 (Cloud Translation Basic) and LibreTranslate. Selector
 * stubs: deepl, azure, custom (print "provider not implemented yet").
 *
 * Threading model: per-frame curl_multi_perform from
 * CL_ProcessEvents (no dedicated worker thread). Translate volume is
 * one short chat phrase per /en invocation, well within frame budget.
 *
 * Secret config: baseq2/q2pro-x/translate.local. Plain text key=value
 * pairs. Never archived, never autosaved, never echoed.
 *
 * Result handling: success replaces the originating prompt (console
 * or chat) with the English result via IF_Replace. The user must
 * press Enter again to send — translate never auto-sends. Failure
 * prints a local error and does not touch the prompt. No silent
 * fallback to transliteration on failure (PO Q2).
 */

#include "client.h"
#include "client/translate.h"
#include "client/ru_input.h"
#include "common/cvar.h"
#include "common/cmd.h"
#include "common/files.h"
#include "common/field.h"
#include "system/system.h"

#if USE_CURL
#include <curl/curl.h>
#endif

/* ============================================================ */
/* Cvars and secret state                                       */
/* ============================================================ */

static cvar_t *cl_translate_provider;
static cvar_t *cl_translate_google_url;
static cvar_t *cl_translate_deepl_url;
static cvar_t *cl_translate_azure_url;
static cvar_t *cl_translate_libre_url;
static cvar_t *cl_translate_custom_url;
static cvar_t *cl_translate_q2prox_url;
static cvar_t *cl_translate_azure_region;
static cvar_t *cl_translate_timeout_ms;
static cvar_t *cl_translate_debug;

/* Secret keys loaded from baseq2/q2pro-x/translate.local. NEVER echoed
 * (status command prints "configured"/"not configured" boolean only).
 * NEVER saved to autosave. */
typedef struct {
    char google[256];
    char deepl[256];
    char azure[256];
    char libre[256];
    char custom[256];
} translate_secrets_t;

static translate_secrets_t secrets;
static bool secrets_loaded;

/* ============================================================ */
/* Provider enum                                                */
/* ============================================================ */

typedef enum {
    TR_PROV_INVALID = 0,
    TR_PROV_GOOGLE,
    TR_PROV_DEEPL,
    TR_PROV_AZURE,
    TR_PROV_LIBRE,
    TR_PROV_CUSTOM,
    /* Q2PRO-X 2026-04-27 ChatGPT review §3.2 polish: explicit
     * Q2PRO-X-hosted proxy provider so /translate_status reads
     * honestly. Wire-shape compatible with LibreTranslate (POST
     * JSON body with `q`, response `{"translatedText":"..."}`),
     * but the proxy holds the upstream provider key server-side
     * — clients carry no credentials. */
    TR_PROV_Q2PROX,
} tr_provider_t;

static tr_provider_t parse_provider(const char *s)
{
    if (!s || !*s)
        return TR_PROV_INVALID;
    if (!Q_stricmp(s, "google"))        return TR_PROV_GOOGLE;
    if (!Q_stricmp(s, "deepl"))         return TR_PROV_DEEPL;
    if (!Q_stricmp(s, "azure"))         return TR_PROV_AZURE;
    if (!Q_stricmp(s, "libretranslate")) return TR_PROV_LIBRE;
    if (!Q_stricmp(s, "libre"))         return TR_PROV_LIBRE;
    if (!Q_stricmp(s, "custom"))        return TR_PROV_CUSTOM;
    if (!Q_stricmp(s, "q2prox"))        return TR_PROV_Q2PROX;
    if (!Q_stricmp(s, "proxy"))         return TR_PROV_Q2PROX;
    return TR_PROV_INVALID;
}

static const char *provider_name(tr_provider_t p)
{
    switch (p) {
    case TR_PROV_GOOGLE: return "google";
    case TR_PROV_DEEPL:  return "deepl";
    case TR_PROV_AZURE:  return "azure";
    case TR_PROV_LIBRE:  return "libretranslate";
    case TR_PROV_CUSTOM: return "custom";
    case TR_PROV_Q2PROX: return "q2prox";
    default:             return "(invalid)";
    }
}

static const char *provider_secret(tr_provider_t p)
{
    switch (p) {
    case TR_PROV_GOOGLE: return secrets.google;
    case TR_PROV_DEEPL:  return secrets.deepl;
    case TR_PROV_AZURE:  return secrets.azure;
    case TR_PROV_LIBRE:  return secrets.libre;
    case TR_PROV_CUSTOM: return secrets.custom;
    case TR_PROV_Q2PROX: return "";    /* server-side: no client key */
    default:             return "";
    }
}

static const char *provider_url(tr_provider_t p)
{
    switch (p) {
    case TR_PROV_GOOGLE: return cl_translate_google_url ? cl_translate_google_url->string : "";
    case TR_PROV_DEEPL:  return cl_translate_deepl_url  ? cl_translate_deepl_url->string  : "";
    case TR_PROV_AZURE:  return cl_translate_azure_url  ? cl_translate_azure_url->string  : "";
    case TR_PROV_LIBRE:  return cl_translate_libre_url  ? cl_translate_libre_url->string  : "";
    case TR_PROV_CUSTOM: return cl_translate_custom_url ? cl_translate_custom_url->string : "";
    case TR_PROV_Q2PROX: return cl_translate_q2prox_url ? cl_translate_q2prox_url->string : "";
    default:             return "";
    }
}

/* ============================================================ */
/* Pending request state                                        */
/* ============================================================ */

#if USE_CURL
typedef enum {
    REQ_IDLE = 0,
    REQ_IN_FLIGHT,
} req_state_t;

typedef enum {
    REQ_KIND_PROMPT = 0,
    REQ_KIND_BATCH,
} req_kind_t;

#define MAX_RESP_BYTES 65536

typedef struct {
    req_state_t state;
    req_kind_t kind;
    q2prox_tr_dest_t dest;
    char preserved_prefix[64];   /* e.g. "/say ", "/say_team ", or "" */
    char src_text[1024];         /* original CP1251 input the user typed */

    CURL *easy;
    char *post_body;             /* malloc'd; freed when easy is removed */
    struct curl_slist *headers;  /* malloc'd; freed when easy is removed */
    char resp_buf[MAX_RESP_BYTES + 1];
    size_t resp_len;
    char err_buf[CURL_ERROR_SIZE];
    int batch_count;
    q2prox_tr_batch_cb_t batch_cb;
    void *batch_user;
} pending_request_t;

static pending_request_t pending;
static CURLM *tr_multi;

static size_t recv_callback(void *data, size_t size, size_t nmemb, void *user)
{
    size_t bytes = size * nmemb;
    pending_request_t *p = (pending_request_t *)user;
    if (p->resp_len + bytes > MAX_RESP_BYTES)
        bytes = MAX_RESP_BYTES - p->resp_len;
    if (bytes == 0)
        return 0;
    memcpy(p->resp_buf + p->resp_len, data, bytes);
    p->resp_len += bytes;
    p->resp_buf[p->resp_len] = 0;
    return bytes;
}

/* Q2PRO-X 2026-04-27 P1-security fix per ChatGPT review §2: redact
 * key=... / Authorization: ... / api_key=... values from a debug
 * line so log captures and condumps cannot leak provider secrets.
 * Replaces value bytes in-place with '*'. Case-sensitive — matches
 * the canonical libcurl / HTTP header form. */
static void redact_pattern_value(char *buf, const char *needle)
{
    if (!buf || !needle)
        return;
    size_t nlen = strlen(needle);
    char *p = buf;
    while ((p = strstr(p, needle)) != NULL) {
        p += nlen;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '=' || *p == ':') {
            p++;
            while (*p == ' ' || *p == '\t')
                p++;
        }
        while (*p && *p != '\r' && *p != '\n' && *p != ' ' &&
               *p != '\t' && *p != '&' && *p != ';' && *p != '"') {
            *p++ = '*';
        }
    }
}

/* libcurl debug callback used in place of raw CURLOPT_VERBOSE.
 * Drops request/response body entirely (chat content + provider
 * payloads) and redacts known secret-bearing tokens from headers
 * and curl's own log lines. Only emits anything when
 * cl_translate_debug >= 1. */
static int tr_curl_debug_cb(CURL *handle, curl_infotype type,
                                char *data, size_t size, void *userptr)
{
    (void)handle; (void)userptr;
    if (!cl_translate_debug || cl_translate_debug->integer < 1)
        return 0;

    /* Body content omitted — protects chat text and any provider
     * key that might appear in an error response body. */
    if (type == CURLINFO_DATA_IN || type == CURLINFO_DATA_OUT)
        return 0;
    if (type == CURLINFO_SSL_DATA_IN || type == CURLINFO_SSL_DATA_OUT)
        return 0;

    char buf[1024];
    size_t n = size < sizeof(buf) - 1 ? size : sizeof(buf) - 1;
    memcpy(buf, data, n);
    buf[n] = 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = 0;

    redact_pattern_value(buf, "key=");
    redact_pattern_value(buf, "Authorization");
    redact_pattern_value(buf, "api_key");

    const char *tag;
    switch (type) {
    case CURLINFO_TEXT:       tag = "*";   break;
    case CURLINFO_HEADER_OUT: tag = ">";   break;
    case CURLINFO_HEADER_IN:  tag = "<";   break;
    default:                  tag = "?";   break;
    }
    Com_Printf("[translate] %s %s\n", tag, buf);
    return 0;
}
#endif

/* ============================================================ */
/* Secret config loader                                         */
/* ============================================================ */

static void clear_secrets(void)
{
    memset(&secrets, 0, sizeof(secrets));
    secrets_loaded = false;
}

static void set_secret_field(const char *key, const char *value)
{
    if (!Q_stricmp(key, "google_api_key") ||
        (!Q_stricmp(key, "api_key") && !Q_stricmp(cl_translate_provider->string, "google")))
        Q_strlcpy(secrets.google, value, sizeof(secrets.google));
    else if (!Q_stricmp(key, "deepl_api_key"))
        Q_strlcpy(secrets.deepl, value, sizeof(secrets.deepl));
    else if (!Q_stricmp(key, "azure_api_key"))
        Q_strlcpy(secrets.azure, value, sizeof(secrets.azure));
    else if (!Q_stricmp(key, "libretranslate_api_key") || !Q_stricmp(key, "libre_api_key"))
        Q_strlcpy(secrets.libre, value, sizeof(secrets.libre));
    else if (!Q_stricmp(key, "custom_api_key"))
        Q_strlcpy(secrets.custom, value, sizeof(secrets.custom));
    /* "provider <name>" lines are accepted but ignored — provider is
     * driven by cl_translate_provider so users can switch at runtime
     * without re-reading the file. */
}

static void load_secrets_file(void)
{
    clear_secrets();

    char *buf = NULL;
    int len = FS_LoadFile("q2pro-x/translate.local", (void **)&buf);
    if (len < 0 || !buf) {
        /* Missing file is not an error — user simply has not
         * configured translation yet. /en will report
         * "provider not configured" when invoked. */
        return;
    }

    /* Walk lines. Format: `key value` — single space separated.
     * Lines starting with '#' or ';' are comments. */
    char *line = buf;
    while (line < buf + len) {
        char *eol = strchr(line, '\n');
        if (eol)
            *eol = 0;
        /* trim trailing CR */
        size_t llen = strlen(line);
        if (llen && line[llen - 1] == '\r')
            line[llen - 1] = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p && *p != '#' && *p != ';') {
            char *space = strpbrk(p, " \t");
            if (space) {
                *space++ = 0;
                while (*space == ' ' || *space == '\t')
                    space++;
                if (*space)
                    set_secret_field(p, space);
            }
        }
        if (!eol)
            break;
        line = eol + 1;
    }

    FS_FreeFile(buf);
    secrets_loaded = true;
}

/* ============================================================ */
/* JSON helper: extract a quoted string by key                  */
/* ============================================================ */

/* Tiny JSON-ish scanner. Finds `"<key>"` then the next `"..."` value
 * after a colon, performs minimal backslash unescaping into out.
 * Returns true on success. Not a full parser — fine for the narrow
 * provider responses we handle. */
static bool json_extract_string_at(const char *src, const char *key,
                                    char *out, size_t outsz,
                                    const char **after)
{
    if (!src || !key || !out || outsz == 0)
        return false;
    if (after)
        *after = NULL;
    out[0] = 0;
    char needle[64];
    Q_snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(src, needle);
    if (!p)
        return false;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n')
        p++;
    if (*p != '"')
        return false;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            if (!*p)
                break;
            char c;
            switch (*p) {
            case '"':  c = '"';  break;
            case '\\': c = '\\'; break;
            case '/':  c = '/';  break;
            case 'n':  c = '\n'; break;
            case 't':  c = '\t'; break;
            case 'r':  c = '\r'; break;
            case 'b':  c = '\b'; break;
            case 'f':  c = '\f'; break;
            case 'u': {
                /* 4 hex digits -> UTF-8 (BMP only). */
                if (!isxdigit((unsigned char)p[1]) || !isxdigit((unsigned char)p[2]) ||
                    !isxdigit((unsigned char)p[3]) || !isxdigit((unsigned char)p[4])) {
                    p++;
                    continue;
                }
                unsigned cp = 0;
                for (int i = 1; i <= 4; i++) {
                    char d = p[i];
                    cp <<= 4;
                    if      (d >= '0' && d <= '9') cp |= (d - '0');
                    else if (d >= 'a' && d <= 'f') cp |= (d - 'a' + 10);
                    else if (d >= 'A' && d <= 'F') cp |= (d - 'A' + 10);
                }
                p += 5;
                if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' &&
                    p[1] == 'u' && isxdigit((unsigned char)p[2]) &&
                    isxdigit((unsigned char)p[3]) &&
                    isxdigit((unsigned char)p[4]) &&
                    isxdigit((unsigned char)p[5])) {
                    unsigned low = 0;
                    for (int i = 2; i <= 5; i++) {
                        char d = p[i];
                        low <<= 4;
                        if      (d >= '0' && d <= '9') low |= (d - '0');
                        else if (d >= 'a' && d <= 'f') low |= (d - 'a' + 10);
                        else if (d >= 'A' && d <= 'F') low |= (d - 'A' + 10);
                    }
                    if (low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) +
                             (low - 0xDC00);
                        p += 6;
                    }
                }
                if (cp < 0x80) {
                    if (n + 1 < outsz) out[n] = (char)cp;
                    n++;
                } else if (cp < 0x800) {
                    if (n + 2 < outsz) {
                        out[n]   = (char)(0xC0 | (cp >> 6));
                        out[n+1] = (char)(0x80 | (cp & 0x3F));
                    }
                    n += 2;
                } else {
                    if (cp < 0x10000) {
                        if (n + 3 < outsz) {
                            out[n]   = (char)(0xE0 | (cp >> 12));
                            out[n+1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            out[n+2] = (char)(0x80 | (cp & 0x3F));
                        }
                        n += 3;
                    } else {
                        if (n + 4 < outsz) {
                            out[n]   = (char)(0xF0 | (cp >> 18));
                            out[n+1] = (char)(0x80 | ((cp >> 12) & 0x3F));
                            out[n+2] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            out[n+3] = (char)(0x80 | (cp & 0x3F));
                        }
                        n += 4;
                    }
                }
                continue;
            }
            default: c = *p; break;
            }
            if (n + 1 < outsz)
                out[n] = c;
            n++;
            p++;
        } else {
            if (n + 1 < outsz)
                out[n] = *p;
            n++;
            p++;
        }
    }
    if (n >= outsz)
        n = outsz - 1;
    out[n] = 0;
    if (after)
        *after = *p == '"' ? p + 1 : p;
    return true;
}

static bool json_extract_string(const char *src, const char *key,
                                char *out, size_t outsz)
{
    return json_extract_string_at(src, key, out, outsz, NULL);
}

/* ============================================================ */
/* JSON string escape helper                                    */
/* ============================================================ */

/* Escape `src` as a JSON string body (without surrounding quotes).
 * Handles `"`, `\`, `/`, control chars (0x00..0x1F) and DEL (0x7F).
 * UTF-8 high bytes pass through unchanged — JSON allows them
 * directly. Truncates to outsz-1 bytes plus NUL. Returns bytes
 * written excluding NUL.
 *
 * Q2PRO-X 2026-04-27 P1 fix per ChatGPT review §2: the previous
 * LibreTranslate body was built with Q_snprintf and broke on any
 * chat text containing `"` or `\`. */
static size_t json_escape_into(const char *src, char *out, size_t outsz)
{
    if (!out || outsz == 0)
        return 0;
    size_t n = 0;
    for (const uint8_t *p = (const uint8_t *)(src ? src : ""); *p; p++) {
        uint8_t b = *p;
        const char *seq = NULL;
        char esc[8];
        switch (b) {
        case '"':  seq = "\\\""; break;
        case '\\': seq = "\\\\"; break;
        case '/':  seq = "\\/";  break;
        case '\b': seq = "\\b";  break;
        case '\f': seq = "\\f";  break;
        case '\n': seq = "\\n";  break;
        case '\r': seq = "\\r";  break;
        case '\t': seq = "\\t";  break;
        default:
            if (b < 0x20 || b == 0x7F) {
                Q_snprintf(esc, sizeof(esc), "\\u%04X", b);
                seq = esc;
            }
            break;
        }
        if (seq) {
            for (const char *s = seq; *s; s++) {
                if (n + 1 < outsz) out[n] = *s;
                n++;
            }
        } else {
            if (n + 1 < outsz) out[n] = (char)b;
            n++;
        }
    }
    if (n >= outsz)
        n = outsz - 1;
    out[n] = 0;
    return n;
}

/* ============================================================ */
/* URL-encode helper for Google form body                       */
/* ============================================================ */

#if USE_CURL
static char *build_form_body_google(CURL *easy, const char *src_utf8)
{
    /* q=<text>&source=ru&target=en&format=text */
    char *q = curl_easy_escape(easy, src_utf8, 0);
    if (!q)
        return NULL;
    size_t cap = strlen(q) + 64;
    char *body = Z_Malloc(cap);
    Q_snprintf(body, cap, "q=%s&source=ru&target=en&format=text", q);
    curl_free(q);
    return body;
}
#endif

/* ============================================================ */
/* Build URL with API key for Google                            */
/* ============================================================ */

#if USE_CURL
static void build_google_url(char *out, size_t outsz)
{
    const char *base = cl_translate_google_url->string;
    const char *key = secrets.google;
    Q_snprintf(out, outsz, "%s?key=%s", base, key);
}
#endif

/* ============================================================ */
/* Convert CP1251 input to UTF-8 for the wire                   */
/* ============================================================ */

/* Q2PRO-X 2026-04-28: shared CP1251 -> UTF-8 helper now lives in
 * ru_input.c (`Q2PROX_Cp1251ToUtf8`, declared in ru_input.h which is
 * included at the top of this file).  Local wrapper kept so the
 * existing call site stays a one-liner; the shared helper accepts
 * the same set of CP1251 punctuation bytes the input layer can
 * produce, which is a strict superset of the previous local
 * implementation. */

static size_t cp1251_to_utf8(const char *src, char *out, size_t outsz)
{
    return Q2PROX_Cp1251ToUtf8(src, out, outsz);
}

/* ============================================================ */
/* Convert UTF-8 result back to CP1251-safe ASCII for the prompt */
/* ============================================================ */

/* The prompt holds CP1251. Translation result is English ASCII in
 * practice, but provider may return Unicode punctuation (smart
 * quotes / em-dash etc.). Map a small set; drop anything else
 * non-ASCII. CR/LF stripped — chat doesn't carry newlines. */
static size_t utf8_result_to_promptbytes(const char *src,
                                          char *out, size_t outsz)
{
    extern uint32_t UTF8_ReadCodePoint(const char **src);
    extern uint8_t Q2PROX_Cp1251FromCodepoint(uint32_t codepoint);
    if (!out || outsz == 0)
        return 0;
    size_t n = 0;
    const char *p = src;
    while (*p) {
        uint32_t cp = UTF8_ReadCodePoint(&p);
        if (!cp)
            break;
        if (cp == '\r' || cp == '\n')
            continue;
        uint8_t b = Q2PROX_Cp1251FromCodepoint(cp);
        if (!b) {
            /* Common smart-punct fallbacks: drop or substitute ASCII. */
            switch (cp) {
            case 0x2018: case 0x2019:  b = '\''; break;
            case 0x201C: case 0x201D:  b = '"';  break;
            case 0x2013: case 0x2014:  b = '-';  break;
            case 0x2026: b = 0; break;       /* drop ellipsis */
            default:     b = 0; break;
            }
            if (!b)
                continue;
        }
        if (n + 1 < outsz)
            out[n] = (char)b;
        n++;
    }
    if (n >= outsz)
        n = outsz - 1;
    out[n] = 0;
    return n;
}

/* ============================================================ */
/* Result delivery to the originating prompt                    */
/* ============================================================ */

static void deliver_result(const char *english_utf8)
{
    /* Sanitize. Strip CR/LF, smart quotes etc. into CP1251-safe ASCII. */
    char prompt_bytes[1024];
    utf8_result_to_promptbytes(english_utf8, prompt_bytes, sizeof(prompt_bytes));

#if USE_CLIENT
    char final[MAX_FIELD_TEXT];
    Q_snprintf(final, sizeof(final), "%s%s",
               pending.preserved_prefix[0] ? pending.preserved_prefix : "",
               prompt_bytes);

    /* Q2PRO-X 2026-04-27 P1 fix per ChatGPT review §2: late-result
     * prompt overwrite guard. After /en submit, the originating
     * prompt was cleared by Prompt_Action() — the natural pre-state
     * is "empty". If the user typed something into the same prompt
     * while the HTTP round-trip was in flight, we must NOT clobber
     * that input. Replace only when the target prompt is still
     * empty; otherwise print the result to console as a fallback so
     * nothing is lost. Same rule for chat dest plus an extra check
     * that messagemode is still open — if the user closed it, fall
     * back to a console print rather than silently mutating a
     * chat prompt the user is no longer looking at. */
    inputField_t *target = NULL;
    bool ok_to_replace = false;

    if (pending.dest == Q2PROX_TR_DEST_CONSOLE) {
        target = Q2PROX_GetConsolePromptField();
        ok_to_replace = (target && target->text[0] == 0);
    } else {
        target = Q2PROX_GetChatPromptField();
        bool chat_open = (cls.key_dest & KEY_MESSAGE) != 0;
        ok_to_replace = chat_open && target && target->text[0] == 0;
    }

    if (ok_to_replace) {
        IF_Replace(target, final);
        if (pending.dest == Q2PROX_TR_DEST_CONSOLE)
            Con_Printf("(translation ready; press Enter to send)\n");
    } else {
        Com_Printf("Translation ready: %s\n", final);
        Com_Printf("(prompt unchanged because you have typed since /en;"
                   " copy from this line if you still want to send it)\n");
    }
#endif
    pending.state = REQ_IDLE;
}

static void deliver_error(const char *msg)
{
    Com_Printf("Translation failed: %s\n", msg);
    pending.state = REQ_IDLE;
}

/* ============================================================ */
/* Provider response parsing                                    */
/* ============================================================ */

static bool parse_provider_response(tr_provider_t prov,
                                     const char *body,
                                     char *out, size_t outsz)
{
    /* Both Google and LibreTranslate return JSON containing a
     * "translatedText" string. Google nests it inside
     * data.translations[0]; LibreTranslate places it at top level
     * (or sometimes nested under detectedLanguage). The tiny json
     * extractor finds the first occurrence of the key, which is
     * the right one for both providers. */
    (void)prov;
    return json_extract_string(body, "translatedText", out, outsz);
}

static const char *json_object_end(const char *start)
{
    bool quoted = false;
    bool escaped = false;
    int depth = 0;

    for (const char *p = start; p && *p; p++) {
        if (quoted) {
            if (escaped) {
                escaped = false;
            } else if (*p == '\\') {
                escaped = true;
            } else if (*p == '"') {
                quoted = false;
            }
            continue;
        }
        if (*p == '"') {
            quoted = true;
        } else if (*p == '{') {
            depth++;
        } else if (*p == '}' && --depth == 0) {
            return p;
        }
    }
    return NULL;
}

static bool parse_batch_response(const char *body,
                                 q2prox_tr_batch_item_t *items,
                                 int expected)
{
    if (!body || !items || expected <= 0 || expected > Q2PROX_TR_BATCH_MAX)
        return false;

    const char *p = strstr(body, "\"translations\"");
    if (!p || !(p = strchr(p, '[')))
        return false;
    p++;

    for (int i = 0; i < expected; i++) {
        while (*p && (isspace((unsigned char)*p) || *p == ','))
            p++;
        if (*p != '{')
            return false;
        const char *end = json_object_end(p);
        if (!end)
            return false;

        size_t object_len = (size_t)(end - p + 1);
        if (object_len >= 8192)
            return false;
        char object[8192];
        memcpy(object, p, object_len);
        object[object_len] = 0;

        memset(&items[i], 0, sizeof(items[i]));
        if (!json_extract_string(object, "text",
                                 items[i].text, sizeof(items[i].text)) ||
            !items[i].text[0])
            return false;
        (void)json_extract_string(object, "detectedLanguageCode",
                                  items[i].detected_language,
                                  sizeof(items[i].detected_language));
        p = end + 1;
    }

    while (*p && (isspace((unsigned char)*p) || *p == ','))
        p++;
    return *p == ']';
}

bool Q2PROX_Translate_RunBatchFixture(void)
{
    static const char json[] =
        "{\"translations\":["
        "{\"text\":\"\\u041f\\u0440\\u0438\\u0432\\u0435\\u0442\","
        "\"detectedLanguageCode\":\"en\"},"
        "{\"text\":\"ok \\uD83D\\uDE80\","
        "\"detectedLanguageCode\":\"de\"}]}";
    q2prox_tr_batch_item_t items[2];
    if (!parse_batch_response(json, items, 2))
        return false;
    if (strcmp(items[0].text,
               "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82") ||
        strcmp(items[0].detected_language, "en") ||
        strcmp(items[1].text, "ok \xF0\x9F\x9A\x80") ||
        strcmp(items[1].detected_language, "de"))
        return false;
    return !parse_batch_response(json, items, 1) &&
           !parse_batch_response(json, items, 3);
}

#if USE_CURL
static void cleanup_pending_http(bool remove_from_multi)
{
    if (pending.easy) {
        if (remove_from_multi && tr_multi)
            curl_multi_remove_handle(tr_multi, pending.easy);
        curl_easy_cleanup(pending.easy);
        pending.easy = NULL;
    }
    if (pending.headers) {
        curl_slist_free_all(pending.headers);
        pending.headers = NULL;
    }
    if (pending.post_body) {
        Z_Free(pending.post_body);
        pending.post_body = NULL;
    }
}

static void finish_pending_error(const char *message)
{
    if (pending.kind == REQ_KIND_BATCH) {
        q2prox_tr_batch_cb_t callback = pending.batch_cb;
        void *user = pending.batch_user;
        pending.state = REQ_IDLE;
        if (callback)
            callback(false, NULL, 0,
                     message && *message ? message : "translation failed", user);
    } else {
        deliver_error(message && *message ? message : "translation failed");
    }
}

static bool queue_pending_request(void)
{
    long timeout_ms = cl_translate_timeout_ms->integer;
    if (timeout_ms < 500) timeout_ms = 500;
    if (timeout_ms > 30000) timeout_ms = 30000;

    pending.err_buf[0] = 0;
    pending.resp_len = 0;
    pending.resp_buf[0] = 0;
    curl_easy_setopt(pending.easy, CURLOPT_WRITEFUNCTION, recv_callback);
    curl_easy_setopt(pending.easy, CURLOPT_WRITEDATA, &pending);
    curl_easy_setopt(pending.easy, CURLOPT_ERRORBUFFER, pending.err_buf);
    curl_easy_setopt(pending.easy, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(pending.easy, CURLOPT_USERAGENT, com_version->string);
    curl_easy_setopt(pending.easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(pending.easy, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(pending.easy, CURLOPT_PROTOCOLS_STR, "https,http");
    long verbose_on = (cl_translate_debug && cl_translate_debug->integer > 0) ? 1L : 0L;
    curl_easy_setopt(pending.easy, CURLOPT_DEBUGFUNCTION, tr_curl_debug_cb);
    curl_easy_setopt(pending.easy, CURLOPT_VERBOSE, verbose_on);

    if (curl_multi_add_handle(tr_multi, pending.easy) != CURLM_OK) {
        cleanup_pending_http(false);
        pending.state = REQ_IDLE;
        return false;
    }
    pending.state = REQ_IN_FLIGHT;
    return true;
}

static bool batch_language_allowed(const char *language, bool allow_auto)
{
    static const char *const allowed[] = {
        "en", "de", "fr", "es", "it", "pt", "nl", "pl", "cs",
        "sk", "hu", "ro", "hr", "sl", "tr", "sv", "no", "da",
        "fi", NULL
    };
    if (!language || !*language)
        return false;
    if (allow_auto && !Q_stricmp(language, "auto"))
        return true;
    for (int i = 0; allowed[i]; i++) {
        if (!Q_stricmp(language, allowed[i]))
            return true;
    }
    return false;
}
#endif

/* ============================================================ */
/* /en submission                                               */
/* ============================================================ */

bool Q2PROX_Translate_Submit(const char *user_text,
                             const char *preserved_prefix,
                             q2prox_tr_dest_t dest)
{
#if !USE_CURL
    Com_Printf("Translation is unavailable: this build has no libcurl.\n");
    return false;
#else
    if (!tr_multi) {
        Com_Printf("Translation: HTTP layer not initialized.\n");
        return false;
    }
    if (pending.state != REQ_IDLE) {
        Com_Printf("Translation: request already in flight; please wait.\n");
        return false;
    }
    if (!user_text || !*user_text) {
        Com_Printf("Usage: /en <Russian text>  (translates to English; press Enter again to send)\n");
        return false;
    }

    tr_provider_t prov = parse_provider(cl_translate_provider->string);
    if (prov == TR_PROV_INVALID) {
        Com_Printf("Translation: cl_translate_provider \"%s\" is not a valid provider name. "
                   "Use one of: google, deepl, azure, libretranslate, custom.\n",
                   cl_translate_provider->string);
        return false;
    }
    if (prov == TR_PROV_DEEPL || prov == TR_PROV_AZURE || prov == TR_PROV_CUSTOM) {
        Com_Printf("Translation: provider \"%s\" not implemented in this build. "
                   "Use cl_translate_provider q2prox (Q2PRO-X-hosted proxy) "
                   "or libretranslate / google.\n",
                   provider_name(prov));
        return false;
    }
    const char *url = provider_url(prov);
    if (!url || !*url) {
        Com_Printf("Translation: endpoint URL for \"%s\" is empty.\n",
                   provider_name(prov));
        return false;
    }
    const char *key = provider_secret(prov);
    bool needs_key = (prov == TR_PROV_GOOGLE);
    if (needs_key && (!key || !*key)) {
        Com_Printf("Translation: provider \"%s\" not configured. "
                   "Add the API key to baseq2/q2pro-x/translate.local "
                   "(line: \"google_api_key YOUR_KEY\") and run /translate_reload.\n",
                   provider_name(prov));
        return false;
    }
    /* TR_PROV_Q2PROX has no client-side credentials — the
     * Q2PRO-X-hosted proxy holds the upstream provider key server-
     * side. Just hit the URL. */

    /* Build pending request. */
    memset(&pending, 0, sizeof(pending));
    pending.kind = REQ_KIND_PROMPT;
    pending.dest = dest;
    Q_strlcpy(pending.preserved_prefix,
              preserved_prefix ? preserved_prefix : "",
              sizeof(pending.preserved_prefix));
    Q_strlcpy(pending.src_text, user_text, sizeof(pending.src_text));

    /* Convert input from CP1251 to UTF-8. */
    char src_utf8[2048];
    cp1251_to_utf8(user_text, src_utf8, sizeof(src_utf8));

    pending.easy = curl_easy_init();
    if (!pending.easy) {
        Com_Printf("Translation: curl_easy_init failed.\n");
        return false;
    }

    /* Build provider-specific request. */
    if (prov == TR_PROV_GOOGLE) {
        char real_url[1024];
        build_google_url(real_url, sizeof(real_url));
        pending.post_body = build_form_body_google(pending.easy, src_utf8);
        if (!pending.post_body) {
            curl_easy_cleanup(pending.easy);
            pending.easy = NULL;
            Com_Printf("Translation: failed to build request body.\n");
            return false;
        }
        curl_easy_setopt(pending.easy, CURLOPT_URL, real_url);
        curl_easy_setopt(pending.easy, CURLOPT_POSTFIELDS, pending.post_body);
        pending.headers = curl_slist_append(NULL,
            "Content-Type: application/x-www-form-urlencoded");
        curl_easy_setopt(pending.easy, CURLOPT_HTTPHEADER, pending.headers);
    } else if (prov == TR_PROV_LIBRE || prov == TR_PROV_Q2PROX) {
        /* LibreTranslate (and the Q2PRO-X-hosted proxy that mirrors
         * its shape) take a JSON body. JSON-escape both `q` and
         * `api_key` — without it, any chat text containing `"`, `\`
         * or a control byte would produce invalid JSON. The api_key
         * field is omitted entirely if the loaded secret is empty
         * (matches self-hosted LibreTranslate / Q2PRO-X proxy
         * defaults, where the proxy holds the real provider key
         * server-side and the client has nothing to send). */
        char q_esc[2048];
        char key_esc[512];
        json_escape_into(src_utf8, q_esc, sizeof(q_esc));
        size_t cap = strlen(q_esc) + 512;
        pending.post_body = Z_Malloc(cap);
        if (key && *key) {
            json_escape_into(key, key_esc, sizeof(key_esc));
            Q_snprintf(pending.post_body, cap,
                "{\"q\":\"%s\",\"source\":\"auto\",\"target\":\"en\","
                "\"format\":\"text\",\"api_key\":\"%s\"}",
                q_esc, key_esc);
        } else {
            Q_snprintf(pending.post_body, cap,
                "{\"q\":\"%s\",\"source\":\"auto\",\"target\":\"en\","
                "\"format\":\"text\"}",
                q_esc);
        }
        curl_easy_setopt(pending.easy, CURLOPT_URL, url);
        curl_easy_setopt(pending.easy, CURLOPT_POSTFIELDS, pending.post_body);
        pending.headers = curl_slist_append(NULL, "Content-Type: application/json");
        curl_easy_setopt(pending.easy, CURLOPT_HTTPHEADER, pending.headers);
    }

    if (!queue_pending_request()) {
        Com_Printf("Translation: failed to queue request.\n");
        return false;
    }

    Com_Printf("Translating to English...\n");
    return true;
#endif
}

bool Q2PROX_Translate_SubmitBatch(const char *const *texts, int count,
                                  const char *source_language,
                                  const char *target_language,
                                  q2prox_tr_batch_cb_t callback,
                                  void *user)
{
#if !USE_CURL
    (void)texts; (void)count; (void)source_language; (void)target_language;
    if (callback)
        callback(false, NULL, 0, "this build has no HTTP support", user);
    return false;
#else
    if (!tr_multi || !callback || !texts || count <= 0 ||
        count > Q2PROX_TR_BATCH_MAX)
        return false;
    if (pending.state != REQ_IDLE)
        return false;
    if (!batch_language_allowed(source_language, true) ||
        Q_stricmp(target_language, "ru")) {
        callback(false, NULL, 0, "unsupported language", user);
        return false;
    }
    const char *url = cl_translate_q2prox_url ? cl_translate_q2prox_url->string : "";
    if (!url[0]) {
        callback(false, NULL, 0, "translation endpoint is empty", user);
        return false;
    }

    size_t input_bytes = 0;
    for (int i = 0; i < count; i++) {
        if (!texts[i] || !texts[i][0]) {
            callback(false, NULL, 0, "empty translation item", user);
            return false;
        }
        size_t len = strlen(texts[i]);
        if (len >= Q2PROX_TR_BATCH_TEXT || input_bytes + len > 8000) {
            callback(false, NULL, 0, "translation batch is too large", user);
            return false;
        }
        input_bytes += len;
    }

    memset(&pending, 0, sizeof(pending));
    pending.kind = REQ_KIND_BATCH;
    pending.batch_count = count;
    pending.batch_cb = callback;
    pending.batch_user = user;
    pending.easy = curl_easy_init();
    if (!pending.easy) {
        pending.state = REQ_IDLE;
        callback(false, NULL, 0, "could not initialize HTTP request", user);
        return false;
    }

    size_t cap = input_bytes * 6 + 1024;
    pending.post_body = Z_Malloc(cap);
    size_t pos = (size_t)Q_snprintf(pending.post_body, cap,
        "{\"version\":2,\"texts\":[");
    for (int i = 0; i < count; i++) {
        char escaped[Q2PROX_TR_BATCH_TEXT * 6 + 1];
        json_escape_into(texts[i], escaped, sizeof(escaped));
        int wrote = Q_snprintf(pending.post_body + pos, cap - pos,
                               "%s\"%s\"", i ? "," : "", escaped);
        if (wrote < 0 || (size_t)wrote >= cap - pos) {
            cleanup_pending_http(false);
            pending.state = REQ_IDLE;
            callback(false, NULL, 0, "could not build translation request", user);
            return false;
        }
        pos += (size_t)wrote;
    }
    int wrote = Q_snprintf(pending.post_body + pos, cap - pos,
        "],\"source\":\"%s\",\"target\":\"%s\",\"format\":\"text\"}",
        source_language, target_language);
    if (wrote < 0 || (size_t)wrote >= cap - pos) {
        cleanup_pending_http(false);
        pending.state = REQ_IDLE;
        callback(false, NULL, 0, "could not build translation request", user);
        return false;
    }

    curl_easy_setopt(pending.easy, CURLOPT_URL, url);
    curl_easy_setopt(pending.easy, CURLOPT_POSTFIELDS, pending.post_body);
    pending.headers = curl_slist_append(NULL, "Content-Type: application/json");
    curl_easy_setopt(pending.easy, CURLOPT_HTTPHEADER, pending.headers);
    if (!queue_pending_request()) {
        callback(false, NULL, 0, "could not queue translation request", user);
        return false;
    }
    return true;
#endif
}

bool Q2PROX_Translate_IsBusy(void)
{
#if USE_CURL
    return pending.state == REQ_IN_FLIGHT;
#else
    return false;
#endif
}

/* ============================================================ */
/* Per-frame poll                                               */
/* ============================================================ */

void Q2PROX_Translate_Frame(void)
{
#if USE_CURL
    if (!tr_multi || pending.state != REQ_IN_FLIGHT)
        return;

    int still_running = 0;
    CURLMcode mc = curl_multi_perform(tr_multi, &still_running);
    if (mc != CURLM_OK) {
        char error[256];
        Q_snprintf(error, sizeof(error), "HTTP engine error: %s",
                   curl_multi_strerror(mc));
        cleanup_pending_http(true);
        finish_pending_error(error);
        return;
    }

    int msgs = 0;
    CURLMsg *msg;
    while ((msg = curl_multi_info_read(tr_multi, &msgs)) != NULL) {
        if (msg->msg != CURLMSG_DONE)
            continue;
        if (msg->easy_handle != pending.easy)
            continue;

        long http_code = 0;
        curl_easy_getinfo(pending.easy, CURLINFO_RESPONSE_CODE, &http_code);
        CURLcode rc = msg->data.result;

        curl_multi_remove_handle(tr_multi, pending.easy);

        if (rc != CURLE_OK) {
            char buf[256];
            Q_snprintf(buf, sizeof(buf), "%s%s%s",
                       curl_easy_strerror(rc),
                       pending.err_buf[0] ? " — " : "",
                       pending.err_buf[0] ? pending.err_buf : "");
            cleanup_pending_http(false);
            finish_pending_error(buf);
        } else if (http_code < 200 || http_code >= 300) {
            char buf[64];
            Q_snprintf(buf, sizeof(buf), "HTTP %ld", http_code);
            bool prompt_request = pending.kind == REQ_KIND_PROMPT;
            cleanup_pending_http(false);
            finish_pending_error(buf);
            if (prompt_request && cl_translate_debug && cl_translate_debug->integer)
                Com_Printf("[translate] body: %s\n", pending.resp_buf);
        } else if (pending.kind == REQ_KIND_BATCH) {
            q2prox_tr_batch_item_t items[Q2PROX_TR_BATCH_MAX];
            int count = pending.batch_count;
            q2prox_tr_batch_cb_t callback = pending.batch_cb;
            void *user = pending.batch_user;
            bool parsed = parse_batch_response(pending.resp_buf, items, count);
            cleanup_pending_http(false);
            pending.state = REQ_IDLE;
            if (parsed) {
                if (callback)
                    callback(true, items, count, NULL, user);
            } else if (callback) {
                callback(false, NULL, 0, "could not parse batch response", user);
            }
        } else {
            tr_provider_t prov = parse_provider(cl_translate_provider->string);
            char english[1024];
            if (parse_provider_response(prov, pending.resp_buf, english, sizeof(english))
                && english[0]) {
                cleanup_pending_http(false);
                deliver_result(english);
            } else {
                cleanup_pending_http(false);
                deliver_error("could not parse response");
                if (cl_translate_debug && cl_translate_debug->integer)
                    Com_Printf("[translate] body: %s\n", pending.resp_buf);
            }
        }
    }
#endif
}

/* ============================================================ */
/* Console commands                                             */
/* ============================================================ */

/* `/en` — strictly speaking the command parser receives the line with
 * "en" as Cmd_Argv(0) and the remainder split into argv. We rejoin
 * argv(1..) as a plain text phrase, then trigger Submit. The dest is
 * derived from key_dest at call time. */
static void Cmd_En_f(void)
{
    int argc = Cmd_Argc();
    if (argc < 2) {
        Com_Printf("Usage: /en <Russian text>\n");
        Com_Printf("       /en -team <Russian text>   (sends to team chat)\n");
        return;
    }

    int first = 1;
    q2prox_tr_dest_t dest;
    char preserved_prefix[64];
    preserved_prefix[0] = 0;

    /* Decide destination. If we're in messagemode/messagemode2, route
     * through the chat prompt with the matching target. */
    if (cls.key_dest & KEY_MESSAGE) {
        dest = (Q2PROX_GetChatTarget() == Q2PROX_CHAT_TEAM)
             ? Q2PROX_TR_DEST_CHAT_TEAM
             : Q2PROX_TR_DEST_CHAT_PUBLIC;
    } else {
        dest = Q2PROX_TR_DEST_CONSOLE;
    }

    /* `-team` flag overrides destination towards say_team and forces
     * a /say_team prefix in the prepared console line. */
    if (!Q_stricmp(Cmd_Argv(1), "-team")) {
        dest = (cls.key_dest & KEY_MESSAGE)
             ? Q2PROX_TR_DEST_CHAT_TEAM
             : Q2PROX_TR_DEST_CONSOLE;
        if (dest == Q2PROX_TR_DEST_CONSOLE)
            Q_strlcpy(preserved_prefix, "/say_team ", sizeof(preserved_prefix));
        first = 2;
        if (argc < 3) {
            Com_Printf("Usage: /en -team <Russian text>\n");
            return;
        }
    }

    /* Concatenate argv tokens with single spaces. */
    char joined[1024];
    joined[0] = 0;
    size_t pos = 0;
    for (int i = first; i < argc; i++) {
        const char *t = Cmd_Argv(i);
        size_t tl = strlen(t);
        if (pos && pos + 1 < sizeof(joined)) joined[pos++] = ' ';
        if (pos + tl >= sizeof(joined)) tl = sizeof(joined) - 1 - pos;
        memcpy(joined + pos, t, tl);
        pos += tl;
        joined[pos] = 0;
    }

    /* Detect leading explicit /say or /say_team after `-team` / first
     * regular token: e.g. `/en /say Привет` should preserve /say in
     * the prepared output. */
    if (preserved_prefix[0] == 0 && joined[0] == '/') {
        if (!Q_strncasecmp(joined, "/say_team ", 10)) {
            Q_strlcpy(preserved_prefix, "/say_team ", sizeof(preserved_prefix));
            memmove(joined, joined + 10, strlen(joined + 10) + 1);
        } else if (!Q_strncasecmp(joined, "/say ", 5)) {
            Q_strlcpy(preserved_prefix, "/say ", sizeof(preserved_prefix));
            memmove(joined, joined + 5, strlen(joined + 5) + 1);
        }
    }

    Q2PROX_Translate_Submit(joined, preserved_prefix, dest);
}

bool Q2PROX_Translate_TryHandle(const char *cmd)
{
    if (!cmd || !*cmd)
        return false;
    const char *p = cmd;
    if (*p == '/' || *p == '\\')
        p++;
    if (Q_strncasecmp(p, "en", 2) != 0)
        return false;
    p += 2;
    if (*p != ' ' && *p != '\t' && *p != 0)
        return false;       /* `enable`, `enter`, etc. — not /en */
    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p) {
        Com_Printf("Usage: /en <Russian text>\n");
        Com_Printf("       /en -team <Russian text>   (sends to team chat)\n");
        return true;
    }

    bool team = false;
    if (!Q_strncasecmp(p, "-team", 5) && (p[5] == ' ' || p[5] == '\t' || p[5] == 0)) {
        team = true;
        p += 5;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p) {
            Com_Printf("Usage: /en -team <Russian text>\n");
            return true;
        }
    }

    q2prox_tr_dest_t dest;
    char preserved_prefix[64];
    preserved_prefix[0] = 0;

    if (cls.key_dest & KEY_MESSAGE) {
        dest = (team || Q2PROX_GetChatTarget() == Q2PROX_CHAT_TEAM)
             ? Q2PROX_TR_DEST_CHAT_TEAM
             : Q2PROX_TR_DEST_CHAT_PUBLIC;
    } else {
        dest = Q2PROX_TR_DEST_CONSOLE;
        if (team)
            Q_strlcpy(preserved_prefix, "/say_team ", sizeof(preserved_prefix));
    }

    /* Explicit /say or /say_team payload prefix. */
    if (preserved_prefix[0] == 0) {
        if (!Q_strncasecmp(p, "/say_team ", 10)) {
            Q_strlcpy(preserved_prefix, "/say_team ", sizeof(preserved_prefix));
            p += 10;
        } else if (!Q_strncasecmp(p, "/say ", 5)) {
            Q_strlcpy(preserved_prefix, "/say ", sizeof(preserved_prefix));
            p += 5;
        }
    }

    Q2PROX_Translate_Submit(p, preserved_prefix, dest);
    return true;
}

static void Cmd_TranslateStatus_f(void)
{
    tr_provider_t prov = parse_provider(cl_translate_provider->string);
    Com_Printf("Translation status:\n");
    Com_Printf("  provider: %s\n", provider_name(prov));
    Com_Printf("  endpoint: %s\n", provider_url(prov));
    if (prov == TR_PROV_AZURE) {
        Com_Printf("  azure region: %s\n",
                   cl_translate_azure_region->string[0]
                   ? cl_translate_azure_region->string : "(empty)");
    }
    bool needs_key = (prov == TR_PROV_GOOGLE || prov == TR_PROV_DEEPL ||
                       prov == TR_PROV_AZURE || prov == TR_PROV_CUSTOM);
    if (needs_key) {
        const char *k = provider_secret(prov);
        Com_Printf("  api key: %s\n", (k && *k) ? "configured" : "NOT CONFIGURED");
    } else if (prov == TR_PROV_LIBRE) {
        const char *k = provider_secret(prov);
        Com_Printf("  api key: %s (optional for self-hosted)\n",
                   (k && *k) ? "configured" : "not set");
    } else if (prov == TR_PROV_Q2PROX) {
        Com_Printf("  api key: server-side (not stored on client)\n");
    }
    Com_Printf("  secrets file: baseq2/q2pro-x/translate.local (%s)\n",
               secrets_loaded ? "loaded" : "not loaded");
    if (prov == TR_PROV_DEEPL || prov == TR_PROV_AZURE || prov == TR_PROV_CUSTOM)
        Com_Printf("  NOTE: provider \"%s\" is a stub in this build.\n",
                   provider_name(prov));
}

static void Cmd_TranslateReload_f(void)
{
    load_secrets_file();
    Com_Printf("Translation: secrets reloaded.\n");
}

/* ============================================================ */
/* Init / shutdown                                              */
/* ============================================================ */

void Q2PROX_Translate_Init(void)
{
    /* Default provider = the Q2PRO-X-hosted proxy. End-user players
     * never configure anything: client posts to q2pro-x.com/api/translate,
     * proxy holds the Yandex API key + folder ID server-side. */
    cl_translate_provider = Cvar_Get("cl_translate_provider", "q2prox",
                                      CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_translate_q2prox_url = Cvar_Get("cl_translate_q2prox_url",
        "https://q2pro-x.com/api/translate",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_translate_google_url = Cvar_Get("cl_translate_google_url",
        "https://translation.googleapis.com/language/translate/v2",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_translate_deepl_url  = Cvar_Get("cl_translate_deepl_url",
        "https://api-free.deepl.com/v2/translate",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_translate_azure_url  = Cvar_Get("cl_translate_azure_url",
        "https://api.cognitive.microsofttranslator.com/translate",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_translate_libre_url  = Cvar_Get("cl_translate_libre_url",
        "http://127.0.0.1:5000/translate",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_translate_custom_url = Cvar_Get("cl_translate_custom_url", "",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_translate_azure_region = Cvar_Get("cl_translate_azure_region", "",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_translate_timeout_ms = Cvar_Get("cl_translate_timeout_ms", "3000",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_translate_debug = Cvar_Get("cl_translate_debug", "0", 0);

    Cmd_AddCommand("en",                Cmd_En_f);
    Cmd_AddCommand("translate_status",  Cmd_TranslateStatus_f);
    Cmd_AddCommand("translate_reload",  Cmd_TranslateReload_f);

#if USE_CURL
    if (!tr_multi)
        tr_multi = curl_multi_init();
#endif

    /* Initial secret-file load — quietly tolerated if missing. */
    load_secrets_file();
}

void Q2PROX_Translate_Shutdown(void)
{
#if USE_CURL
    cleanup_pending_http(pending.state == REQ_IN_FLIGHT);
    pending.state = REQ_IDLE;

    if (tr_multi) {
        curl_multi_cleanup(tr_multi);
        tr_multi = NULL;
    }
#endif
    clear_secrets();
}
