/*
 * Standalone deterministic unit test for the live item timer authorization v1
 * codec (inc/client/live_item_timer_auth_protocol.h + the pure parser .c).
 *
 * Uses the PUBLIC key-1 fixture (tests/fixtures/timer-authorization-v1-key1.json)
 * vectors, embedded as hex so the test needs no JSON parser and no crypto
 * backend: the ECDSA verification is a stub, because this test proves the
 * BYTE-FOR-BYTE DECODE / bounds / echo-binding / window / entry-match logic of
 * the platform-independent parser.  The real Windows-CNG signature path and the
 * signed-bytes contract are covered separately (fixture verify + runtime).
 *
 * Build (no engine deps):
 *   gcc -I inc -o litauthtest tests/live_item_timer_auth_protocol_test.c \
 *       src/client/live_item_timer_auth_protocol.c
 * Exit 0 = all cases pass.
 */

#include "client/live_item_timer_auth_protocol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- fixture vectors (key-1, expired public fixture) ---- */
static const char ENVELOPE_HEX[] =
    "51325854414556310000009251325854415253310101000100046d06cb0071190000000000"
    "0000000000000000112233445566778899aabbccddeeffffeeddccbbaa998877665544332211"
    "00d2df81ab3cdb90175a306aba8d89ab7ac2ceb13beab4a5366df3261c3e5c739cad69322f2d"
    "f42322dc917ecb8f582ca6ee8e9dc45ec4903c08501e7bfe822e7e000000006553f100000000"
    "006553f11e00000040590131d94ea288a535e6450cf09bc808144330bab03bf7665644b152f2"
    "a3d3ca5a3d7c9c96eef4b8116a3fb77197af11de0f3f881ebf7e3edd055e5d1b3febd3";
static const char SIGNED_BODY_HEX[] =
    "51325854415253310101000100046d06cb0071190000000000000000000000000011223344"
    "5566778899aabbccddeeffffeeddccbbaa99887766554433221100d2df81ab3cdb90175a306a"
    "ba8d89ab7ac2ceb13beab4a5366df3261c3e5c739cad69322f2df42322dc917ecb8f582ca6ee"
    "8e9dc45ec4903c08501e7bfe822e7e000000006553f100000000006553f11e0000";
static const char REQ_SHA256_HEX[] =
    "d2df81ab3cdb90175a306aba8d89ab7ac2ceb13beab4a5366df3261c3e5c739c";
static const char CFG_SHA256_HEX[] =
    "ad69322f2df42322dc917ecb8f582ca6ee8e9dc45ec4903c08501e7bfe822e7e";
static const char CLIENT_NONCE_HEX[] = "00112233445566778899aabbccddeeff";
static const char SERVER_NONCE_HEX[] = "ffeeddccbbaa99887766554433221100";
static const char TARGET_ADDR4_HEX[] = "cb007119";   /* 203.0.113.25 */
#define TARGET_PORT   27910
#define ISSUED_AT     1700000000ULL
#define ACCEPT_BEFORE 1700000030ULL

static int failures;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok   %s\n", msg); } \
    else { printf("  FAIL %s\n", msg); failures++; } } while (0)

static size_t hexdec(const char *hex, uint8_t *out, size_t cap)
{
    size_t n = strlen(hex) / 2, i;
    if (n > cap) return 0;
    for (i = 0; i < n; i++) {
        unsigned v;
        if (sscanf(hex + i * 2, "%2x", &v) != 1) return 0;
        out[i] = (uint8_t)v;
    }
    return n;
}

/* verify stubs */
static const uint8_t *g_expect_body;
static size_t g_expect_body_len;
static bool verify_true(void *ctx, uint16_t key_id, const uint8_t *body,
                        size_t body_len, const uint8_t sig[64])
{
    (void)ctx; (void)sig;
    /* prove the parser hands the callback the exact signed body + right key */
    if (key_id != 1) return false;
    if (g_expect_body) {
        if (body_len != g_expect_body_len) { printf("  FAIL body_len to verify cb\n"); failures++; }
        else if (memcmp(body, g_expect_body, body_len) != 0) { printf("  FAIL body bytes to verify cb\n"); failures++; }
    }
    return true;
}
static bool verify_false(void *ctx, uint16_t key_id, const uint8_t *body,
                         size_t body_len, const uint8_t sig[64])
{
    (void)ctx; (void)key_id; (void)body; (void)body_len; (void)sig;
    return false;
}

int main(void)
{
    uint8_t env[1024], body[1024], reqhash[32], cfghash[32];
    uint8_t cnonce[16], snonce[16], addr4[4], want_addr[16] = {0};
    size_t env_len = hexdec(ENVELOPE_HEX, env, sizeof(env));
    g_expect_body_len = hexdec(SIGNED_BODY_HEX, body, sizeof(body));
    g_expect_body = body;
    hexdec(REQ_SHA256_HEX, reqhash, sizeof(reqhash));
    hexdec(CFG_SHA256_HEX, cfghash, sizeof(cfghash));
    hexdec(CLIENT_NONCE_HEX, cnonce, sizeof(cnonce));
    hexdec(SERVER_NONCE_HEX, snonce, sizeof(snonce));
    hexdec(TARGET_ADDR4_HEX, addr4, sizeof(addr4));
    memcpy(want_addr, addr4, 4);   /* IPv4 in first 4 bytes, rest zero */

    printf("live_item_timer_auth_protocol_test\n");
    CHECK(env_len > 0, "fixture envelope decoded");

    lit_auth_response_t r;
    lit_auth_parse_result_t rc;

    /* 1. valid decode */
    rc = LiveITAuthProto_ParseVerify(env, env_len, 4, want_addr, TARGET_PORT,
                                     cnonce, reqhash, verify_true, NULL, &r);
    CHECK(rc == LIT_AUTH_OK, "valid envelope -> OK");
    CHECK(r.force == 0, "force == 0");
    CHECK(r.key_id == 1, "key_id == 1");
    CHECK(r.target_family == 4, "family == 4");
    CHECK(r.target_port == TARGET_PORT, "port == 27910");
    CHECK(memcmp(r.target_addr, want_addr, 16) == 0, "target addr echoed");
    CHECK(memcmp(r.client_nonce, cnonce, 16) == 0, "client nonce echoed");
    CHECK(memcmp(r.server_nonce, snonce, 16) == 0, "fresh server nonce decoded");
    CHECK(memcmp(r.request_sha256, reqhash, 32) == 0, "request hash echoed");
    CHECK(memcmp(r.config_sha256, cfghash, 32) == 0, "config hash decoded");
    CHECK(r.issued_at == ISSUED_AT, "issued_at");
    CHECK(r.accept_before == ACCEPT_BEFORE, "accept_before");
    CHECK(r.entry_count == 0, "entry_count == 0");
    CHECK(r.target_listed == false, "force:0 empty list -> not listed");

    /* 2. signature rejected by callback */
    rc = LiveITAuthProto_ParseVerify(env, env_len, 4, want_addr, TARGET_PORT,
                                     cnonce, reqhash, verify_false, NULL, &r);
    CHECK(rc == LIT_AUTH_ERR_SIG, "verify=false -> ERR_SIG");

    /* 3. corrupt envelope magic */
    env[0] ^= 0xff;
    rc = LiveITAuthProto_ParseVerify(env, env_len, 4, want_addr, TARGET_PORT,
                                     cnonce, reqhash, verify_true, NULL, &r);
    CHECK(rc == LIT_AUTH_ERR_FORMAT, "bad envelope magic -> ERR_FORMAT");
    env[0] ^= 0xff;

    /* 4. truncated envelope */
    rc = LiveITAuthProto_ParseVerify(env, env_len - 1, 4, want_addr, TARGET_PORT,
                                     cnonce, reqhash, verify_true, NULL, &r);
    CHECK(rc == LIT_AUTH_ERR_FORMAT, "truncated envelope -> ERR_FORMAT");

    /* 5. echo mismatch: wrong port */
    rc = LiveITAuthProto_ParseVerify(env, env_len, 4, want_addr, TARGET_PORT + 1,
                                     cnonce, reqhash, verify_true, NULL, &r);
    CHECK(rc == LIT_AUTH_ERR_TARGET, "wrong target port -> ERR_TARGET");

    /* 6. echo mismatch: wrong client nonce */
    cnonce[0] ^= 0xff;
    rc = LiveITAuthProto_ParseVerify(env, env_len, 4, want_addr, TARGET_PORT,
                                     cnonce, reqhash, verify_true, NULL, &r);
    CHECK(rc == LIT_AUTH_ERR_TARGET, "wrong client nonce -> ERR_TARGET");
    cnonce[0] ^= 0xff;

    /* 7. request builder well-formedness */
    uint8_t req[1024];
    uint8_t nonce[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    int rlen = LiveITAuthProto_BuildRequest(4, want_addr, TARGET_PORT, nonce,
                                            "Q2PRO-X test", req, sizeof(req));
    CHECK(rlen > 50, "request built");
    CHECK(memcmp(req, "Q2XTARQ1", 8) == 0, "request magic");
    CHECK(req[8] == 1 && req[9] == 1 && req[10] == 4, "request ver/feat/family");
    CHECK(((req[12] << 8) | req[13]) == TARGET_PORT, "request port BE");
    CHECK(memcmp(req + 30, nonce, 16) == 0, "request nonce placed");

    printf(failures ? "\nFAIL: %d\n" : "\nPASS\n", failures);
    return failures ? 1 : 0;
}
