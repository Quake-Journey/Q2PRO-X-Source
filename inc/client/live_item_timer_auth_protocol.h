/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * live_item_timer_auth_protocol.h — Q2PRO-X live item timer authorization API v1.
 *
 * Byte-for-byte implementation of the frozen website contract
 *   O:\Claude\q2pro-x\TIMER_AUTHORIZATION_API_V1.md
 * (public verification fixture: tests/fixtures/timer-authorization-v1-key1.json).
 *
 * All wire integers are UNSIGNED BIG-ENDIAN unless a field is explicitly signed.
 * This module is platform-independent and side-effect free: the ECDSA P-256 /
 * SHA-256 verification is injected as a callback (the client wires a Windows CNG
 * verifier; the fixture test wires an OpenSSL/test verifier), so the parser is
 * unit-testable without any crypto backend.  A response is authorization ONLY
 * after LiveITAuthProto_ParseVerify returns LIT_AUTH_OK; any parse / bounds /
 * crypto / target / timestamp-structure failure denies (automatic timers) and
 * never interrupts the game connection.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- wire magics / fixed values ---- */
#define LIT_AUTH_REQ_MAGIC     "Q2XTARQ1"   /* request body */
#define LIT_AUTH_RESP_MAGIC    "Q2XTARS1"   /* signed response body */
#define LIT_AUTH_ENV_MAGIC     "Q2XTAEV1"   /* signature envelope */
#define LIT_AUTH_MAGIC_LEN     8
#define LIT_AUTH_PROTO_VERSION 1
#define LIT_AUTH_FEATURE_ID    1            /* live item timers */

/* The exact ASCII prefix hashed+signed with the body (contract §"Envelope and
 * signature"): SHA-256( PREFIX || 0x00 || signed_body ). */
#define LIT_AUTH_SIG_PREFIX    "Q2PRO-X LIVE TIMER AUTH V1"

/* ---- hard caps (contract) ---- */
#define LIT_AUTH_REQUEST_MAX     1024
#define LIT_AUTH_RESPONSE_MAX    (512 * 1024)
#define LIT_AUTH_NONCE_LEN       16
#define LIT_AUTH_SHA256_LEN      32
#define LIT_AUTH_SIG_LEN         64          /* IEEE P1363 r||s, P-256 */
#define LIT_AUTH_ADDR_LEN        16          /* fixed target/address form */
#define LIT_AUTH_MAX_ENTRIES     512
#define LIT_AUTH_MAX_HOST        253
#define LIT_AUTH_MAX_DESC        256
#define LIT_AUTH_MAX_ADDRS       16          /* resolved addresses per entry */
#define LIT_AUTH_MAX_BUILDSTR    96
#define LIT_AUTH_VALIDITY_MAX_S  30          /* accept_before - issued_at cap */

/* Entry flags (contract). */
#define LIT_AUTH_ENTRY_LITERAL_IP 0x01
#define LIT_AUTH_ENTRY_DNS_FAILED 0x02
#define LIT_AUTH_ENTRY_DNS_SKIP   0x04

/* Target address family on the wire. */
#define LIT_AUTH_FAMILY_IPV4 4
#define LIT_AUTH_FAMILY_IPV6 6

/* ---- decoded result ---- */
typedef struct {
    int      force;                          /* -1, 0, +1 */
    uint16_t key_id;
    uint8_t  target_family;                  /* 4 or 6 */
    uint8_t  target_addr[LIT_AUTH_ADDR_LEN]; /* fixed form; IPv4 in first 4 */
    uint16_t target_port;
    uint8_t  client_nonce[LIT_AUTH_NONCE_LEN];
    uint8_t  server_nonce[LIT_AUTH_NONCE_LEN];
    uint8_t  request_sha256[LIT_AUTH_SHA256_LEN];
    uint8_t  config_sha256[LIT_AUTH_SHA256_LEN];
    uint64_t issued_at;                      /* Unix seconds */
    uint64_t accept_before;                  /* Unix seconds */
    uint16_t entry_count;
    /* force:0 result — set when a signed entry has the exact target port AND an
     * exact binary target-address match (literal or resolved DNS address). */
    bool     target_listed;
    char     matched_desc[LIT_AUTH_MAX_DESC + 1];  /* UTF-8, NUL-terminated */
} lit_auth_response_t;

/* ---- signature verification callback ----
 * Verify the ECDSA P-256/SHA-256 IEEE-P1363 signature over the signed response
 * `body` using the compiled-in public key for `key_id`.  The callback owns the
 * hashing: it must compute
 *     SHA-256( LIT_AUTH_SIG_PREFIX || 0x00 || body )
 * (assembling the fixed prefix + 0x00 + body, ideally incrementally so no 512
 * KiB buffer is needed) and ECDSA-P256-verify the 64-byte IEEE-P1363 signature.
 * Returns true iff a KNOWN key_id verified the signature.  The parser performs
 * no crypto itself, so it is unit-testable with a fixture-backed verifier. */
typedef bool (*lit_auth_verify_fn)(void *ctx, uint16_t key_id,
                                   const uint8_t *body, size_t body_len,
                                   const uint8_t sig[LIT_AUTH_SIG_LEN]);

/* ---- parse/verify outcome ---- */
typedef enum {
    LIT_AUTH_OK = 0,
    LIT_AUTH_ERR_FORMAT,      /* magic/version/feature/bounds/trailing/entry decode */
    LIT_AUTH_ERR_KEY,         /* unknown key_id */
    LIT_AUTH_ERR_SIG,         /* signature did not verify */
    LIT_AUTH_ERR_TARGET,      /* echoed nonce/request-hash/family/address/port mismatch */
    LIT_AUTH_ERR_WINDOW,      /* accept_before < issued_at or span > 30 s */
} lit_auth_parse_result_t;

/* Build the request body (`Q2XTARQ1`) into `out`.  `family` is 4 or 6, `addr` is
 * the fixed 16-byte form, `port` is host order 1..65535, `nonce` is a fresh
 * 16-byte CSPRNG value, `build_str` is the (optional) client build string
 * (truncated to LIT_AUTH_MAX_BUILDSTR).  Returns the byte length written, or -1
 * on invalid input / capacity.  The caller computes SHA-256(out) for later
 * echo matching. */
int LiveITAuthProto_BuildRequest(uint8_t family,
                                 const uint8_t addr[LIT_AUTH_ADDR_LEN],
                                 uint16_t port,
                                 const uint8_t nonce[LIT_AUTH_NONCE_LEN],
                                 const char *build_str,
                                 uint8_t *out, size_t cap);

/* Parse + cryptographically verify a response envelope (`Q2XTAEV1`).  Verifies
 * magic/bounds, calls `verify` over PREFIX||0x00||body, then decodes the body
 * and (for force:0) checks the caller's target endpoint against the signed
 * policy entries.  `want_*` are the caller's current-connection expectations for
 * echo matching (target family/addr/port, the request nonce, and the SHA-256 of
 * the exact request body sent).  On LIT_AUTH_OK, `out` is filled; the CALLER
 * still checks expiry against the current time and the connection/master
 * generations (contract §"Client acceptance order" steps 7 & 9, TZ §5.5). */
lit_auth_parse_result_t LiveITAuthProto_ParseVerify(
    const uint8_t *envelope, size_t len,
    uint8_t want_family, const uint8_t want_addr[LIT_AUTH_ADDR_LEN],
    uint16_t want_port, const uint8_t want_client_nonce[LIT_AUTH_NONCE_LEN],
    const uint8_t want_request_sha256[LIT_AUTH_SHA256_LEN],
    lit_auth_verify_fn verify, void *verify_ctx,
    lit_auth_response_t *out);
