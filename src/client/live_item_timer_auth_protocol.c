/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * live_item_timer_auth_protocol.c — pure, side-effect-free codec for the frozen
 * live item timer authorization API v1 (see the header + TIMER_AUTHORIZATION_API_V1.md).
 *
 * No engine, crypto, network or platform dependency: the ECDSA/SHA-256
 * verification is an injected callback.  This is what makes the byte-for-byte
 * decode unit-testable against the published key-1 fixture before any build.
 */

#include "client/live_item_timer_auth_protocol.h"

#include <string.h>

/* ---- big-endian readers (bounds are checked by the caller before use) ---- */

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8  | (uint32_t)p[3];
}

static uint64_t rd64(const uint8_t *p)
{
    uint64_t hi = rd32(p);
    uint64_t lo = rd32(p + 4);
    return hi << 32 | lo;
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* ---- request builder ---- */

int LiveITAuthProto_BuildRequest(uint8_t family,
                                 const uint8_t addr[LIT_AUTH_ADDR_LEN],
                                 uint16_t port,
                                 const uint8_t nonce[LIT_AUTH_NONCE_LEN],
                                 const char *build_str,
                                 uint8_t *out, size_t cap)
{
    if (!addr || !nonce || !out)
        return -1;
    if (family != LIT_AUTH_FAMILY_IPV4 && family != LIT_AUTH_FAMILY_IPV6)
        return -1;
    if (port == 0)
        return -1;

    size_t blen = build_str ? strlen(build_str) : 0;
    if (blen > LIT_AUTH_MAX_BUILDSTR)
        blen = LIT_AUTH_MAX_BUILDSTR;

    /* magic(8) ver(1) feat(1) family(1) reserved(1) port(2) addr(16) nonce(16)
     * hostlen(2) buildlen(2) [host omitted] build(blen) */
    size_t need = LIT_AUTH_MAGIC_LEN + 1 + 1 + 1 + 1 + 2 + LIT_AUTH_ADDR_LEN +
                  LIT_AUTH_NONCE_LEN + 2 + 2 + blen;
    if (need > cap || need > LIT_AUTH_REQUEST_MAX)
        return -1;

    uint8_t *p = out;
    memcpy(p, LIT_AUTH_REQ_MAGIC, LIT_AUTH_MAGIC_LEN); p += LIT_AUTH_MAGIC_LEN;
    *p++ = LIT_AUTH_PROTO_VERSION;
    *p++ = LIT_AUTH_FEATURE_ID;
    *p++ = family;
    *p++ = 0;                                  /* reserved */
    wr16(p, port); p += 2;
    memcpy(p, addr, LIT_AUTH_ADDR_LEN); p += LIT_AUTH_ADDR_LEN;
    memcpy(p, nonce, LIT_AUTH_NONCE_LEN); p += LIT_AUTH_NONCE_LEN;
    wr16(p, 0); p += 2;                         /* hostname length = 0 (optional) */
    wr16(p, (uint16_t)blen); p += 2;
    if (blen) { memcpy(p, build_str, blen); p += blen; }

    return (int)(p - out);
}

/* ---- response parser + verifier ---- */

/* A bounded cursor over the signed body. */
typedef struct { const uint8_t *p; size_t len, off; } cur_t;

static bool cur_need(const cur_t *c, size_t n)
{
    return n <= c->len && c->off <= c->len - n;
}

lit_auth_parse_result_t LiveITAuthProto_ParseVerify(
    const uint8_t *envelope, size_t len,
    uint8_t want_family, const uint8_t want_addr[LIT_AUTH_ADDR_LEN],
    uint16_t want_port, const uint8_t want_client_nonce[LIT_AUTH_NONCE_LEN],
    const uint8_t want_request_sha256[LIT_AUTH_SHA256_LEN],
    lit_auth_verify_fn verify, void *verify_ctx,
    lit_auth_response_t *out)
{
    if (!envelope || !out || !verify)
        return LIT_AUTH_ERR_FORMAT;
    memset(out, 0, sizeof(*out));

    /* --- envelope: magic(8) bodylen(4) body(bodylen) siglen(2) sig(64) --- */
    if (len < LIT_AUTH_MAGIC_LEN + 4)
        return LIT_AUTH_ERR_FORMAT;
    if (memcmp(envelope, LIT_AUTH_ENV_MAGIC, LIT_AUTH_MAGIC_LEN) != 0)
        return LIT_AUTH_ERR_FORMAT;
    uint32_t body_len = rd32(envelope + LIT_AUTH_MAGIC_LEN);
    if (body_len > LIT_AUTH_RESPONSE_MAX)
        return LIT_AUTH_ERR_FORMAT;
    /* exact total, no trailing bytes */
    size_t total = (size_t)LIT_AUTH_MAGIC_LEN + 4 + body_len + 2 + LIT_AUTH_SIG_LEN;
    if (total != len)
        return LIT_AUTH_ERR_FORMAT;
    const uint8_t *body = envelope + LIT_AUTH_MAGIC_LEN + 4;
    const uint8_t *sigp = body + body_len;
    uint16_t sig_len = rd16(sigp);
    if (sig_len != LIT_AUTH_SIG_LEN)
        return LIT_AUTH_ERR_FORMAT;
    const uint8_t *sig = sigp + 2;

    /* --- body header: magic(8) ver(1) feat(1) key_id(2) force(1) family(1)
     *     port(2) addr(16) cnonce(16) snonce(16) reqhash(32) cfghash(32)
     *     issued(8) accept(8) entry_count(2) --- */
    const size_t HDR = 8 + 1 + 1 + 2 + 1 + 1 + 2 + LIT_AUTH_ADDR_LEN +
                       LIT_AUTH_NONCE_LEN + LIT_AUTH_NONCE_LEN +
                       LIT_AUTH_SHA256_LEN + LIT_AUTH_SHA256_LEN + 8 + 8 + 2;
    if (body_len < HDR)
        return LIT_AUTH_ERR_FORMAT;
    if (memcmp(body, LIT_AUTH_RESP_MAGIC, LIT_AUTH_MAGIC_LEN) != 0)
        return LIT_AUTH_ERR_FORMAT;
    if (body[8] != LIT_AUTH_PROTO_VERSION || body[9] != LIT_AUTH_FEATURE_ID)
        return LIT_AUTH_ERR_FORMAT;

    uint16_t key_id = rd16(body + 10);

    /* --- verify the signature over PREFIX||0x00||body BEFORE using any field --- */
    if (!verify(verify_ctx, key_id, body, body_len, sig))
        return LIT_AUTH_ERR_SIG;   /* callback distinguishes unknown key internally */

    /* --- decode header fields --- */
    const uint8_t *q = body + 12;
    uint8_t force_b = *q++;
    int force;
    if (force_b == 0x00) force = 0;
    else if (force_b == 0x01) force = 1;
    else if (force_b == 0xff) force = -1;
    else return LIT_AUTH_ERR_FORMAT;

    uint8_t family = *q++;
    if (family != LIT_AUTH_FAMILY_IPV4 && family != LIT_AUTH_FAMILY_IPV6)
        return LIT_AUTH_ERR_FORMAT;
    uint16_t port = rd16(q); q += 2;
    const uint8_t *addr = q; q += LIT_AUTH_ADDR_LEN;
    const uint8_t *cnonce = q; q += LIT_AUTH_NONCE_LEN;
    const uint8_t *snonce = q; q += LIT_AUTH_NONCE_LEN;
    const uint8_t *reqhash = q; q += LIT_AUTH_SHA256_LEN;
    const uint8_t *cfghash = q; q += LIT_AUTH_SHA256_LEN;
    uint64_t issued = rd64(q); q += 8;
    uint64_t accept = rd64(q); q += 8;
    uint16_t entry_count = rd16(q); q += 2;
    if (entry_count > LIT_AUTH_MAX_ENTRIES)
        return LIT_AUTH_ERR_FORMAT;

    /* --- echo / target binding (contract acceptance step 6) --- */
    if (want_addr && want_client_nonce && want_request_sha256) {
        if (family != want_family || port != want_port ||
            memcmp(addr, want_addr, LIT_AUTH_ADDR_LEN) != 0 ||
            memcmp(cnonce, want_client_nonce, LIT_AUTH_NONCE_LEN) != 0 ||
            memcmp(reqhash, want_request_sha256, LIT_AUTH_SHA256_LEN) != 0)
            return LIT_AUTH_ERR_TARGET;
    }

    /* --- validity window structure (caller still checks "not expired" vs now) --- */
    if (accept < issued || (accept - issued) > LIT_AUTH_VALIDITY_MAX_S)
        return LIT_AUTH_ERR_WINDOW;

    /* --- entries: parse every one for bounds + trailing; match for force:0 --- */
    cur_t c = { body, body_len, (size_t)(q - body) };
    bool listed = false;
    char matched_desc[LIT_AUTH_MAX_DESC + 1];
    matched_desc[0] = 0;

    for (uint16_t e = 0; e < entry_count; e++) {
        if (!cur_need(&c, 2 + 2 + 2 + 1 + 1))
            return LIT_AUTH_ERR_FORMAT;
        const uint8_t *ep = c.p + c.off;
        uint16_t hlen = rd16(ep);
        uint16_t eport = rd16(ep + 2);
        uint16_t dlen = rd16(ep + 4);
        uint8_t  naddr = ep[6];
        /* uint8_t eflags = ep[7]; -- decoded but not needed for matching */
        c.off += 8;
        if (hlen < 1 || hlen > LIT_AUTH_MAX_HOST) return LIT_AUTH_ERR_FORMAT;
        if (dlen < 1 || dlen > LIT_AUTH_MAX_DESC) return LIT_AUTH_ERR_FORMAT;
        if (naddr > LIT_AUTH_MAX_ADDRS) return LIT_AUTH_ERR_FORMAT;
        if (!cur_need(&c, (size_t)hlen + dlen))
            return LIT_AUTH_ERR_FORMAT;
        c.off += hlen;                         /* host bytes (not needed here) */
        const uint8_t *desc = c.p + c.off;
        c.off += dlen;
        if (!cur_need(&c, (size_t)naddr * (1 + LIT_AUTH_ADDR_LEN)))
            return LIT_AUTH_ERR_FORMAT;
        for (uint8_t a = 0; a < naddr; a++) {
            const uint8_t *ap = c.p + c.off;
            uint8_t afam = ap[0];
            const uint8_t *aaddr = ap + 1;
            c.off += 1 + LIT_AUTH_ADDR_LEN;
            /* force:0 exact match: same port, same family + 16-byte address */
            if (force == 0 && !listed && want_addr &&
                eport == want_port && afam == want_family &&
                memcmp(aaddr, want_addr, LIT_AUTH_ADDR_LEN) == 0) {
                listed = true;
                size_t n = dlen < LIT_AUTH_MAX_DESC ? dlen : LIT_AUTH_MAX_DESC;
                memcpy(matched_desc, desc, n);
                matched_desc[n] = 0;
            }
        }
    }
    if (c.off != c.len)                        /* trailing bytes */
        return LIT_AUTH_ERR_FORMAT;

    /* --- fill result --- */
    out->force = force;
    out->key_id = key_id;
    out->target_family = family;
    memcpy(out->target_addr, addr, LIT_AUTH_ADDR_LEN);
    out->target_port = port;
    memcpy(out->client_nonce, cnonce, LIT_AUTH_NONCE_LEN);
    memcpy(out->server_nonce, snonce, LIT_AUTH_NONCE_LEN);
    memcpy(out->request_sha256, reqhash, LIT_AUTH_SHA256_LEN);
    memcpy(out->config_sha256, cfghash, LIT_AUTH_SHA256_LEN);
    out->issued_at = issued;
    out->accept_before = accept;
    out->entry_count = entry_count;
    out->target_listed = listed;
    memcpy(out->matched_desc, matched_desc, sizeof(out->matched_desc));
    return LIT_AUTH_OK;
}
