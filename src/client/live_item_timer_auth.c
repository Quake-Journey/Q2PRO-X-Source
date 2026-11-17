/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * live_item_timer_auth.c — authorization layer for AUTOMATIC own-pickup item
 * timers.  See live_item_timer_auth.h + the binding TZ
 * (tz_2026-07-13_q2prox_1_5_live_timer_server_authorization.md).
 *
 * Owns only "may automatic own-pickup timers start on this connection?".  Never
 * gates manual it_start/bind timers, the tick/sound loop, or the HUD.  Precedence
 * (TZ §2): user off > auto-not-requested > loopback allow > server sv_allow_timers
 * (exact 0/1, else malformed deny) > signed website policy (force -1/0/1) >
 * fail-closed deny.  All network work is asynchronous and never delays the game
 * connection.
 *
 * Crypto is Windows CNG (ECDSA P-256/SHA-256, BCryptGenRandom).  On a non-Windows
 * or USE_CURL=0 build the website path fail-closes; loopback + server status still
 * work where possible.
 */

#include "client.h"
#include "live_item_timer_auth.h"
#include "client/live_item_timer_auth_protocol.h"

#if USE_CURL
#include <curl/curl.h>
#endif

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0)
#endif
#endif

/* Both public domains expose the same endpoint/policy/key set (contract). */
#define LIT_AUTH_URL_PRIMARY  "https://q2pro-x.com/api/q2prox/v1/live-item-timers/authorization"
#define LIT_AUTH_URL_FALLBACK "https://quake2.pro/api/q2prox/v1/live-item-timers/authorization"

/* Status probe timing (constants, not cvars — TZ §3.4). */
#define LIT_AUTH_STATUS_RETRY_MS   600
#define LIT_AUTH_STATUS_DEADLINE_MS 1500
/* HTTPS timing (TZ §4). */
#define LIT_AUTH_HTTP_CONNECT_MS   1200
#define LIT_AUTH_HTTP_TOTAL_MS     2500

/* ------------------------------------------------------------------ */
/* Embedded public keys (P-256).  key_id 1 is the current production key
 * published in TIMER_AUTHORIZATION_API_V1 / the key-1 fixture.  A `next` slot is
 * reserved for rotation: the backend switches ids only after the next public key
 * ships in a client (TZ §5.3). */

typedef struct {
    uint16_t key_id;
    bool     valid;
    uint8_t  x[32];
    uint8_t  y[32];
} lit_pubkey_t;

static const lit_pubkey_t lit_pubkeys[] = {
    { 1, true,
      { 0x58,0x84,0x42,0x91,0xe9,0x29,0x13,0xe7,0xa9,0xe3,0x14,0x37,0x0b,0xc1,0xdb,0x59,
        0x5e,0x34,0xed,0x51,0xdd,0x23,0x78,0x82,0x0e,0x94,0xb4,0x7a,0x76,0xae,0xbe,0x1a },
      { 0x78,0xcf,0x01,0x22,0xaf,0xf6,0xb3,0x80,0x69,0x52,0x4d,0x48,0x39,0x61,0xd8,0x56,
        0x74,0xbe,0xf6,0xd1,0xdd,0xa5,0x99,0xfe,0x3a,0x95,0xd0,0xde,0xbf,0xc9,0x8f,0xcd } },
    /* { 2, false, {0}, {0} },  next key — populate on rotation */
};

static const lit_pubkey_t *lit_find_key(uint16_t key_id)
{
    for (size_t i = 0; i < sizeof(lit_pubkeys) / sizeof(lit_pubkeys[0]); i++)
        if (lit_pubkeys[i].valid && lit_pubkeys[i].key_id == key_id)
            return &lit_pubkeys[i];
    return NULL;
}

/* ------------------------------------------------------------------ */
/* CNG crypto (Windows).  Fail-closed stubs elsewhere. */

#ifdef _WIN32
static bool cng_sha256(const uint8_t *a, size_t alen,
                       const uint8_t *b, size_t blen, uint8_t out[32])
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != STATUS_SUCCESS)
        goto done;
    if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) != STATUS_SUCCESS)
        goto done;
    if (alen && BCryptHashData(h, (PUCHAR)a, (ULONG)alen, 0) != STATUS_SUCCESS)
        goto done;
    if (blen && BCryptHashData(h, (PUCHAR)b, (ULONG)blen, 0) != STATUS_SUCCESS)
        goto done;
    ok = (BCryptFinishHash(h, out, 32, 0) == STATUS_SUCCESS);
done:
    if (h)   BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

static bool cng_verify_p256(const uint8_t x[32], const uint8_t y[32],
                            const uint8_t hash32[32], const uint8_t sig64[64])
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE key = NULL;
    bool ok = false;
    struct {
        BCRYPT_ECCKEY_BLOB hdr;
        uint8_t xy[64];
    } blob;
    blob.hdr.dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
    blob.hdr.cbKey = 32;
    memcpy(blob.xy, x, 32);
    memcpy(blob.xy + 32, y, 32);
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, NULL, 0) != STATUS_SUCCESS)
        goto done;
    if (BCryptImportKeyPair(alg, NULL, BCRYPT_ECCPUBLIC_BLOB, &key,
                            (PUCHAR)&blob, sizeof(blob), 0) != STATUS_SUCCESS)
        goto done;
    ok = (BCryptVerifySignature(key, NULL, (PUCHAR)hash32, 32,
                                (PUCHAR)sig64, 64, 0) == STATUS_SUCCESS);
done:
    if (key) BCryptDestroyKey(key);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

static bool cng_random(uint8_t *out, size_t n)
{
    return BCryptGenRandom(NULL, out, (ULONG)n,
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == STATUS_SUCCESS;
}
#else
static bool cng_sha256(const uint8_t *a, size_t alen, const uint8_t *b,
                       size_t blen, uint8_t out[32])
{ (void)a;(void)alen;(void)b;(void)blen;(void)out; return false; }
static bool cng_verify_p256(const uint8_t x[32], const uint8_t y[32],
                            const uint8_t h[32], const uint8_t s[64])
{ (void)x;(void)y;(void)h;(void)s; return false; }
static bool cng_random(uint8_t *out, size_t n) { (void)out;(void)n; return false; }
#endif

/* Signature-verify callback for the protocol parser: SHA-256(PREFIX||0x00||body)
 * then P-256 verify with the compiled-in key for key_id. */
static bool lit_auth_verify_cb(void *ctx, uint16_t key_id, const uint8_t *body,
                               size_t body_len, const uint8_t sig[64])
{
    (void)ctx;
    const lit_pubkey_t *k = lit_find_key(key_id);
    if (!k)
        return false;
    uint8_t prefix[40];
    size_t plen = strlen(LIT_AUTH_SIG_PREFIX);
    if (plen + 1 > sizeof(prefix))
        return false;
    memcpy(prefix, LIT_AUTH_SIG_PREFIX, plen);
    prefix[plen] = 0x00;
    plen += 1;
    uint8_t hash[32];
    if (!cng_sha256(prefix, plen, body, body_len, hash))
        return false;
    return cng_verify_p256(k->x, k->y, hash, sig);
}

/* ------------------------------------------------------------------ */
/* State */

typedef enum {
    LIT_S_IDLE = 0,             /* user off / auto not requested / not active */
    LIT_S_LOCAL_ALLOWED,        /* loopback */
    LIT_S_STATUS_WAIT,          /* probing server sv_allow_timers */
    LIT_S_SERVER_ALLOWED,
    LIT_S_SERVER_DENIED,
    LIT_S_SERVER_DENIED_MALFORMED,
    LIT_S_SITE_WAIT,            /* querying signed website policy */
    LIT_S_WEB_ALLOWED_FORCE,
    LIT_S_WEB_DENIED_FORCE,
    LIT_S_WEB_ALLOWED_LIST,
    LIT_S_WEB_DENIED_NOT_LISTED,
    LIT_S_FAILED_DENIED,
} lit_auth_state_t;

typedef struct {
    lit_auth_state_t state;
    bool     initialized;

    /* generations — an async result only applies if it still matches. */
    uint32_t conn_gen;          /* bumped on every ResetConnection */
    uint32_t master_gen;        /* bumped when cl_it / cl_it_auto_own change */
    bool     last_it, last_auto_own;

    /* the frozen endpoint for the current attempt */
    bool     have_endpoint, loopback;
    uint8_t  family;
    uint8_t  addr[16];
    uint16_t port;              /* host order */
    netadr_t endpoint;

    /* status probe */
    bool     status_active;
    unsigned status_started_ms;
    int      status_attempts;
    unsigned status_next_attempt_ms;

    /* site attempt */
    bool     site_active;
    bool     site_on_fallback;
    uint32_t attempt_gen;       /* bumped per HTTP attempt */
    uint8_t  req_nonce[16];
    uint8_t  req_sha256[32];
    unsigned site_started_ms;

    char     matched_desc[LIT_AUTH_MAX_DESC + 1];
    const char *decision_source;   /* user/local/server/site/failure */

#if USE_CURL
    CURLM   *multi;
    CURL    *easy;
    uint8_t *reqbuf;            /* LIT_AUTH_REQUEST_MAX */
    size_t   reqlen;
    uint8_t *respbuf;          /* LIT_AUTH_RESPONSE_MAX */
    size_t   resplen;
    struct curl_slist *headers;
#endif
} lit_auth_t;

static lit_auth_t la;

static cvar_t *au_cl_it;
static cvar_t *au_cl_it_auto_own;
static cvar_t *au_cl_it_debug;

static void au_start_site(void);   /* build + launch one signed-site attempt */

/* ------------------------------------------------------------------ */

static bool au_it_on(void)      { return au_cl_it && au_cl_it->integer; }
static bool au_auto_on(void)    { return au_cl_it_auto_own && au_cl_it_auto_own->integer; }
static bool au_debug(void)      { return au_cl_it_debug && au_cl_it_debug->integer; }
static bool au_ru(void)         { return CL_RussianDisplayEnabled(); }

static void au_print(const char *en, const char *ru)
{
    Com_Printf("%s", au_ru() ? ru : en);
}

static void au_status(const char *en, const char *ru)
{
    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_ITEM_TIMER_AUTH, "%s", au_ru() ? ru : en);
}

static const char *au_state_names[] = {
    "idle", "local_allowed", "status_wait", "server_allowed", "server_denied",
    "server_denied_malformed", "site_wait", "web_allowed_force",
    "web_denied_force", "web_allowed_list", "web_denied_not_listed",
    "failed_denied",
};

const char *LiveITAuth_StateName(void)
{
    if ((size_t)la.state < sizeof(au_state_names) / sizeof(au_state_names[0]))
        return au_state_names[la.state];
    return "?";
}

const char *LiveITAuth_DecisionSource(void)
{
    return la.decision_source ? la.decision_source : "user";
}

bool LiveITAuth_AutoAllowed(void)
{
    switch (la.state) {
    case LIT_S_LOCAL_ALLOWED:
    case LIT_S_SERVER_ALLOWED:
    case LIT_S_WEB_ALLOWED_FORCE:
    case LIT_S_WEB_ALLOWED_LIST:
        return true;
    default:
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* endpoint identity (TZ §3.5) */

static bool au_endpoint_from_netadr(const netadr_t *na, bool *loopback,
                                    uint8_t *family, uint8_t addr[16],
                                    uint16_t *port)
{
    *loopback = false;
    if (!na)
        return false;
    if (na->type == NA_LOOPBACK) { *loopback = true; return true; }
    if (na->type == NA_IP) {
        *family = LIT_AUTH_FAMILY_IPV4;
        memset(addr, 0, 16);
        memcpy(addr, na->ip.u8, 4);
        *port = BigShort(na->port);
        return true;
    }
    if (na->type == NA_IP6) {
        static const uint8_t v4mapped[12] =
            { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
        if (memcmp(na->ip.u8, v4mapped, 12) == 0) {   /* IPv4-mapped -> family 4 */
            *family = LIT_AUTH_FAMILY_IPV4;
            memset(addr, 0, 16);
            memcpy(addr, na->ip.u8 + 12, 4);
        } else {
            *family = LIT_AUTH_FAMILY_IPV6;
            memcpy(addr, na->ip.u8, 16);
        }
        *port = BigShort(na->port);
        return true;
    }
    return false;
}

/* Bounded exact-key presence scan of a validated infostring: Info_ValueForKey
 * cannot distinguish absent from present-empty (TZ §3.4). */
static bool au_info_get(const char *info, const char *key, char *out, size_t cap,
                        bool *present)
{
    *present = false;
    if (out && cap) out[0] = 0;
    size_t klen = strlen(key);
    const char *s = info;
    while (*s == '\\') {
        s++;
        const char *k = s;
        const char *ke = strchr(k, '\\');
        if (!ke) break;
        size_t this_klen = (size_t)(ke - k);
        const char *v = ke + 1;
        const char *ve = strchr(v, '\\');
        size_t vlen = ve ? (size_t)(ve - v) : strlen(v);
        if (this_klen == klen && memcmp(k, key, klen) == 0) {
            *present = true;
            if (out && cap) {
                size_t n = vlen < cap - 1 ? vlen : cap - 1;
                memcpy(out, v, n);
                out[n] = 0;
            }
            return true;
        }
        if (!ve) break;
        s = ve;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* transitions */

static void au_set_state(lit_auth_state_t st, const char *source)
{
    la.state = st;
    if (source)
        la.decision_source = source;
}

/* Cancel any active automatic timers when auth stops allowing.  Implemented in
 * live_item_timers.c so the collision-safe source scan lives with the core. */
extern void LiveIT_CancelAutoTimers(void);

static void au_stop_network(void)
{
    la.status_active = false;
    la.site_active = false;
#if USE_CURL
    if (la.multi && la.easy) {
        curl_multi_remove_handle(la.multi, la.easy);
        curl_easy_cleanup(la.easy);
        la.easy = NULL;
    }
    if (la.headers) { curl_slist_free_all(la.headers); la.headers = NULL; }
#endif
}

/* Move to a terminal deny/allow; if this removes an allow, cancel auto timers. */
static void au_finish(lit_auth_state_t st, const char *source)
{
    bool was_allowed = LiveITAuth_AutoAllowed();
    au_stop_network();
    au_set_state(st, source);
    if (was_allowed && !LiveITAuth_AutoAllowed())
        LiveIT_CancelAutoTimers();
}

static void au_send_status(void)
{
    la.status_attempts++;
    la.status_next_attempt_ms = cls.realtime + LIT_AUTH_STATUS_RETRY_MS;
    CL_TimerAuthSendStatus(&la.endpoint);
    if (au_debug())
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_ITEM_TIMER_AUTH, "status probe attempt %d -> %s\n",
                   la.status_attempts, NET_AdrToString(&la.endpoint));
}

/* Begin a fresh validation for the current connection when auto is requested. */
static void au_begin(void)
{
    au_stop_network();
    memset(la.matched_desc, 0, sizeof(la.matched_desc));

    if (!au_it_on()) { au_set_state(LIT_S_IDLE, "user"); return; }
    if (!au_auto_on()) { au_set_state(LIT_S_IDLE, "user"); return; }
    if (cls.state != ca_active) { au_set_state(LIT_S_IDLE, "user"); return; }
    if (cls.demo.playback) { au_set_state(LIT_S_IDLE, "user"); return; }

    bool loop = false;
    uint8_t fam = 0, addr[16] = { 0 };
    uint16_t port = 0;
    if (!au_endpoint_from_netadr(&cls.netchan.remote_address, &loop, &fam, addr, &port)) {
        au_finish(LIT_S_FAILED_DENIED, "failure");
        return;
    }
    la.endpoint = cls.netchan.remote_address;
    la.have_endpoint = true;
    la.loopback = loop;
    la.family = fam; la.port = port;
    memcpy(la.addr, addr, 16);

    if (loop) {   /* TZ §1.1: local server always allows auto starts */
        au_set_state(LIT_S_LOCAL_ALLOWED, "local");
        if (au_debug())
            au_status("local server: automatic timers allowed\n",
                     "локальный сервер: автотаймеры разрешены\n");
        return;
    }

    /* Remote: query server sv_allow_timers first. */
    la.status_active = true;
    la.status_started_ms = cls.realtime;
    la.status_attempts = 0;
    au_set_state(LIT_S_STATUS_WAIT, "server");
    au_send_status();
}

/* ------------------------------------------------------------------ */
/* server status result (fed from CL_ParsePrintMessage via main.c) */

void LiveITAuth_OnServerStatus(const netadr_t *from, const char *infostring)
{
    if (!la.status_active || la.state != LIT_S_STATUS_WAIT)
        return;
    if (!from || !NET_IsEqualBaseAdr(from, &la.endpoint))
        return;

    char val[32];
    bool present = false;
    au_info_get(infostring, "sv_allow_timers", val, sizeof(val), &present);
    if (!present) {
        /* key absent -> signed website policy */
        if (au_debug())
            au_status("server has no sv_allow_timers; checking site policy\n",
                     "сервер без sv_allow_timers; проверяю политику сайта\n");
        au_start_site();   /* fwd-declared below */
        return;
    }
    if (!strcmp(val, "1")) {
        au_finish(LIT_S_SERVER_ALLOWED, "server");
        au_status("server allows automatic item timers\n",
                 "сервер разрешает автоматические таймеры предметов\n");
    } else if (!strcmp(val, "0")) {
        au_finish(LIT_S_SERVER_DENIED, "server");
        au_status("server denies automatic item timers (manual it_start still works)\n",
                 "сервер запрещает автотаймеры (ручной it_start работает)\n");
    } else {
        au_finish(LIT_S_SERVER_DENIED_MALFORMED, "server");
        au_status("server sv_allow_timers is malformed; automatic timers denied\n",
                 "sv_allow_timers некорректен; автотаймеры запрещены\n");
    }
}

/* ------------------------------------------------------------------ */
/* website policy (async HTTPS) */

#if USE_CURL
static size_t au_write_cb(void *data, size_t size, size_t nmemb, void *user)
{
    lit_auth_t *p = user;
    size_t bytes = size * nmemb;
    if (p->resplen + bytes > LIT_AUTH_RESPONSE_MAX)
        return 0;   /* over cap -> abort transfer */
    memcpy(p->respbuf + p->resplen, data, bytes);
    p->resplen += bytes;
    return bytes;
}

static bool au_http_start(const char *url)
{
    if (!la.multi || !la.reqbuf || !la.respbuf)
        return false;
    la.resplen = 0;
    la.easy = curl_easy_init();
    if (!la.easy)
        return false;
    la.headers = curl_slist_append(NULL, "Content-Type: application/octet-stream");
    la.headers = curl_slist_append(la.headers, "Accept: application/octet-stream");
    curl_easy_setopt(la.easy, CURLOPT_URL, url);
    curl_easy_setopt(la.easy, CURLOPT_POST, 1L);
    curl_easy_setopt(la.easy, CURLOPT_POSTFIELDS, la.reqbuf);
    curl_easy_setopt(la.easy, CURLOPT_POSTFIELDSIZE, (long)la.reqlen);
    curl_easy_setopt(la.easy, CURLOPT_HTTPHEADER, la.headers);
    curl_easy_setopt(la.easy, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(la.easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(la.easy, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(la.easy, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(la.easy, CURLOPT_CONNECTTIMEOUT_MS, (long)LIT_AUTH_HTTP_CONNECT_MS);
    curl_easy_setopt(la.easy, CURLOPT_TIMEOUT_MS, (long)LIT_AUTH_HTTP_TOTAL_MS);
    curl_easy_setopt(la.easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(la.easy, CURLOPT_WRITEFUNCTION, au_write_cb);
    curl_easy_setopt(la.easy, CURLOPT_WRITEDATA, &la);
    curl_easy_setopt(la.easy, CURLOPT_USERAGENT, com_version->string);
    if (curl_multi_add_handle(la.multi, la.easy) != CURLM_OK) {
        curl_easy_cleanup(la.easy);
        la.easy = NULL;
        curl_slist_free_all(la.headers);
        la.headers = NULL;
        return false;
    }
    return true;
}
#endif   /* USE_CURL */

/* Build + launch one site attempt (primary, then fallback on technical fail). */
static void au_start_site(void)
{
#if USE_CURL
    if (!la.multi) { au_finish(LIT_S_FAILED_DENIED, "failure"); return; }

    la.attempt_gen++;
    if (!cng_random(la.req_nonce, sizeof(la.req_nonce))) {
        au_finish(LIT_S_FAILED_DENIED, "failure");   /* RNG failure is fail-closed */
        return;
    }
    int n = LiveITAuthProto_BuildRequest(la.family, la.addr, la.port,
                                         la.req_nonce, com_version->string,
                                         la.reqbuf, LIT_AUTH_REQUEST_MAX);
    if (n <= 0) { au_finish(LIT_S_FAILED_DENIED, "failure"); return; }
    la.reqlen = (size_t)n;
    if (!cng_sha256(la.reqbuf, la.reqlen, NULL, 0, la.req_sha256)) {
        au_finish(LIT_S_FAILED_DENIED, "failure");
        return;
    }

    const char *url = la.site_on_fallback ? LIT_AUTH_URL_FALLBACK : LIT_AUTH_URL_PRIMARY;
    la.status_active = false;
    la.site_active = true;
    la.site_started_ms = cls.realtime;
    au_set_state(LIT_S_SITE_WAIT, "site");
    if (!au_http_start(url)) {
        /* couldn't even start — try the mirror once, else fail closed */
        if (!la.site_on_fallback) { la.site_on_fallback = true; au_start_site(); }
        else au_finish(LIT_S_FAILED_DENIED, "failure");
        return;
    }
    if (au_debug())
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_ITEM_TIMER_AUTH, "site policy request -> %s\n", url);
#else
    /* No curl: local + explicit server policy only; website denies honestly. */
    au_finish(LIT_S_FAILED_DENIED, "failure");
    au_status("this build cannot check the online timer policy; automatic timers denied\n",
             "эта сборка не может проверить онлайн-политику; автотаймеры запрещены\n");
#endif
}

#if USE_CURL
static void au_site_technical_fail(const char *why)
{
    if (au_debug())
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_ITEM_TIMER_AUTH, "site attempt failed: %s\n", why);
    au_stop_network();
    if (!la.site_on_fallback) {
        la.site_on_fallback = true;
        au_start_site();          /* mirror */
    } else {
        au_finish(LIT_S_FAILED_DENIED, "failure");
        au_status("online timer policy unavailable; automatic timers denied (manual works)\n",
                 "онлайн-политика недоступна; автотаймеры запрещены (ручной работает)\n");
    }
}

static void au_site_apply(void)
{
    lit_auth_response_t resp;
    lit_auth_parse_result_t rc = LiveITAuthProto_ParseVerify(
        la.respbuf, la.resplen, la.family, la.addr, la.port,
        la.req_nonce, la.req_sha256, lit_auth_verify_cb, NULL, &resp);
    if (rc != LIT_AUTH_OK) {
        au_site_technical_fail("bad signed response");
        return;
    }
    /* Freshness is enforced WITHOUT trusting the local wall clock — players run
     * arbitrary, sometimes wildly-wrong clocks (off by -12h, +24h, even years),
     * so comparing the signed issued_at/accept_before against time(NULL) would
     * falsely deny them.  Instead the response is proven fresh by construction:
     * it echoes THIS request's fresh CSPRNG nonce (checked in ParseVerify), it
     * belongs to the current connection/attempt generation, and it arrived
     * inside the bounded HTTP window we just opened (~2.5 s) — a stale or
     * replayed signed body cannot satisfy the nonce echo and cannot be applied.
     * The signed 30 s validity SPAN (accept_before >= issued_at, span <= 30 s)
     * is still verified structurally by the parser (LIT_AUTH_ERR_WINDOW). */
    if (resp.force == -1) {
        au_finish(LIT_S_WEB_DENIED_FORCE, "site");
        au_status("site policy denies automatic timers here (manual it_start works)\n",
                 "политика сайта запрещает автотаймеры здесь (ручной it_start работает)\n");
    } else if (resp.force == 1) {
        au_finish(LIT_S_WEB_ALLOWED_FORCE, "site");
        au_status("site policy allows automatic timers\n",
                 "политика сайта разрешает автотаймеры\n");
    } else if (resp.target_listed) {
        Q_strlcpy(la.matched_desc, resp.matched_desc, sizeof(la.matched_desc));
        au_finish(LIT_S_WEB_ALLOWED_LIST, "site");
        Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_ITEM_TIMER_AUTH, au_ru() ? "сервер в списке сайта: %s\n"
                           : "server allowed by site list: %s\n",
                   resp.matched_desc);
    } else {
        au_finish(LIT_S_WEB_DENIED_NOT_LISTED, "site");
        au_status("server not in the site list; automatic timers denied (manual works)\n",
                 "сервера нет в списке сайта; автотаймеры запрещены (ручной работает)\n");
    }
}

static void au_http_pump(void)
{
    if (!la.multi || !la.site_active || !la.easy)
        return;
    int running = 0;
    if (curl_multi_perform(la.multi, &running) != CURLM_OK) {
        au_site_technical_fail("multi_perform");
        return;
    }
    int msgs = 0;
    CURLMsg *m;
    while ((m = curl_multi_info_read(la.multi, &msgs)) != NULL) {
        if (m->msg != CURLMSG_DONE || m->easy_handle != la.easy)
            continue;
        long code = 0;
        curl_easy_getinfo(la.easy, CURLINFO_RESPONSE_CODE, &code);
        CURLcode res = m->data.result;
        curl_multi_remove_handle(la.multi, la.easy);
        curl_easy_cleanup(la.easy);
        la.easy = NULL;
        if (la.headers) { curl_slist_free_all(la.headers); la.headers = NULL; }
        if (res != CURLE_OK) {
            au_site_technical_fail(curl_easy_strerror(res));
        } else if (code != 200) {
            au_site_technical_fail("non-200");   /* incl. 415/400/503/429 */
        } else {
            au_site_apply();
        }
        return;
    }
}
#endif   /* USE_CURL */

/* ------------------------------------------------------------------ */
/* frame pump + master/connection change detection */

void LiveITAuth_Frame(void)
{
    if (!la.initialized)
        return;

    /* detect cl_it / cl_it_auto_own transitions (no cvar changed callback). */
    bool it_now = au_it_on(), auto_now = au_auto_on();
    if (it_now != la.last_it || auto_now != la.last_auto_own) {
        la.master_gen++;
        la.last_it = it_now;
        la.last_auto_own = auto_now;
        if (!it_now || !auto_now) {
            /* user master or auto switch off: cancel pending auth + auto timers. */
            au_finish(LIT_S_IDLE, "user");
        } else if (cls.state == ca_active) {
            au_begin();           /* switched on while connected -> fresh check */
        }
    }

    /* start a check the first active frame after connect if requested. */
    if (la.state == LIT_S_IDLE && it_now && auto_now &&
        cls.state == ca_active && !cls.demo.playback && la.have_endpoint == false) {
        au_begin();
    }

    /* status probe timing */
    if (la.status_active && la.state == LIT_S_STATUS_WAIT) {
        unsigned el = cls.realtime - la.status_started_ms;
        if (el >= LIT_AUTH_STATUS_DEADLINE_MS) {
            if (au_debug())
                au_status("server status unavailable; checking site policy\n",
                         "статус сервера недоступен; проверяю политику сайта\n");
            au_start_site();
        } else if (la.status_attempts < 2 &&
                   (int)(cls.realtime - la.status_next_attempt_ms) >= 0) {
            au_send_status();
        }
    }

#if USE_CURL
    au_http_pump();
#endif
}

/* ------------------------------------------------------------------ */
/* lifecycle */

void LiveITAuth_ResetConnection(void)
{
    if (!la.initialized)
        return;
    au_stop_network();
    la.conn_gen++;
    la.have_endpoint = false;
    la.loopback = false;
    la.site_on_fallback = false;
    la.matched_desc[0] = 0;
    au_set_state(LIT_S_IDLE, "user");
    /* re-evaluate lazily on the next active frame. */
}

void LiveITAuth_Init(void)
{
    memset(&la, 0, sizeof(la));
    au_cl_it = Cvar_FindVar("cl_it");
    au_cl_it_auto_own = Cvar_FindVar("cl_it_auto_own");
    au_cl_it_debug = Cvar_FindVar("cl_it_debug");
#if USE_CURL
    la.multi = curl_multi_init();
    la.reqbuf = Z_Malloc(LIT_AUTH_REQUEST_MAX);
    la.respbuf = Z_Malloc(LIT_AUTH_RESPONSE_MAX);
#endif
    la.last_it = au_it_on();
    la.last_auto_own = au_auto_on();
    la.initialized = true;
}

void LiveITAuth_Shutdown(void)
{
    if (!la.initialized)
        return;
    au_stop_network();
#if USE_CURL
    if (la.multi) { curl_multi_cleanup(la.multi); la.multi = NULL; }
    if (la.reqbuf) { Z_Free(la.reqbuf); la.reqbuf = NULL; }
    if (la.respbuf) { Z_Free(la.respbuf); la.respbuf = NULL; }
#endif
    la.initialized = false;
}

/* ------------------------------------------------------------------ */

void LiveITAuth_PrintInfo(void)
{
    au_print("automatic own-pickup timers:\n", "автоматические таймеры подбора:\n");
    Com_Printf("  state:  %s\n", LiveITAuth_StateName());
    Com_Printf("  source: %s\n", LiveITAuth_DecisionSource());
    Com_Printf("  auto allowed: %s\n", LiveITAuth_AutoAllowed() ? "yes" : "no");
    if (la.have_endpoint)
        Com_Printf("  endpoint: %s%s\n", NET_AdrToString(&la.endpoint),
                   la.loopback ? " (local)" : "");
    Com_Printf("  connection generation: %u\n", la.conn_gen);
    if (la.matched_desc[0])
        Com_Printf("  site list match: %s\n", la.matched_desc);
    au_print("  manual it_start / bind timers work on every server regardless.\n",
             "  ручные таймеры it_start / bind работают на любом сервере.\n");
}
