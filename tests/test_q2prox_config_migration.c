/*
 * Q2PRO-X 1.5 — standalone fixture harness for the mandatory universal
 * legacy-config migration.
 *
 * It links the PRODUCTION core (src/common/q2prox_config_ownership.c) — there
 * is no second implementation of the ownership policy, the marker parser, the
 * inert config parser, the planner, the renderer or the transaction.  Every
 * writable and failure-injection case runs here instead of in a writable
 * Q2PRO-X client, per the task's absolute test barrier.
 *
 * Every case ASSERTS.  A case that only printed would not be a test.
 *
 * Usage:
 *   test_q2prox_config_migration core <writable-scratch-root>
 *   test_q2prox_config_migration parse <file>
 *   test_q2prox_config_migration classify-batch <tsv-file>
 */

#include "common/q2prox_config_ownership.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#endif

/* ------------------------------------------------------------------ */
/* Assertions                                                          */
/* ------------------------------------------------------------------ */

static int g_checks;
static int g_failures;

static void check(bool ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("  FAIL: %s\n", what);
    }
}

static void check_str(const char *got, const char *want, const char *what)
{
    bool ok = got && want && !strcmp(got, want);
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("  FAIL: %s (got \"%s\", want \"%s\")\n",
               what, got ? got : "(null)", want ? want : "(null)");
    }
}

static void check_int(int got, int want, const char *what)
{
    g_checks++;
    if (got != want) {
        g_failures++;
        printf("  FAIL: %s (got %d, want %d)\n", what, got, want);
    }
}

/* ------------------------------------------------------------------ */
/* Real-file storage with single-stage fault injection                 */
/* ------------------------------------------------------------------ */

typedef enum {
    FAULT_NONE = 0,
    FAULT_READ_LEGACY_SOURCE,
    FAULT_WRITE_BACKUP,
    FAULT_WRITE_TEMP,
    FAULT_READ_TEMP_BACK,
    FAULT_REPLACE
} fault_t;

typedef struct {
    char    root[512];
    fault_t fault;
    const char *legacy_source;
    const char *legacy_backup;
    const char *temp_path;
    int     n_write, n_replace, n_remove, n_rotate;
} store_t;

static void join_path(const store_t *st, const char *rel, char *out, size_t n)
{
    snprintf(out, n, "%s/%s", st->root, rel);
    for (char *p = out; *p; p++)
        if (*p == '\\')
            *p = '/';
}

/* Create every parent directory of `full`. */
static void make_parents(const char *full)
{
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", full);
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = 0;
#ifdef _WIN32
        _mkdir(buf);
#else
        mkdir(buf, 0777);
#endif
        *p = '/';
    }
}

static q2px_cfg_io_t st_read(void *ud, const char *path, char **out, size_t *len)
{
    store_t *st = ud;
    char full[1024];

    *out = NULL;
    *len = 0;

    if (st->fault == FAULT_READ_LEGACY_SOURCE && st->legacy_source
     && !strcmp(path, st->legacy_source))
        return Q2PX_CFG_IO_FAIL;
    if (st->fault == FAULT_READ_TEMP_BACK && st->temp_path
     && !strcmp(path, st->temp_path))
        return Q2PX_CFG_IO_FAIL;

    join_path(st, path, full, sizeof(full));
    FILE *f = fopen(full, "rb");
    if (!f)
        return Q2PX_CFG_IO_MISSING;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0) {
        fclose(f);
        return Q2PX_CFG_IO_FAIL;
    }
    char *buf = malloc((size_t)size + 1);
    if (!buf) {
        fclose(f);
        return Q2PX_CFG_IO_FAIL;
    }
    size_t got = size ? fread(buf, 1, (size_t)size, f) : 0;
    fclose(f);
    buf[got] = 0;
    *out = buf;
    *len = got;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t st_write(void *ud, const char *path,
                              const char *data, size_t len)
{
    store_t *st = ud;
    char full[1024];

    if (st->fault == FAULT_WRITE_BACKUP && st->legacy_backup
     && !strcmp(path, st->legacy_backup))
        return Q2PX_CFG_IO_FAIL;
    if (st->fault == FAULT_WRITE_TEMP && st->temp_path
     && !strcmp(path, st->temp_path))
        return Q2PX_CFG_IO_FAIL;

    join_path(st, path, full, sizeof(full));
    make_parents(full);
    FILE *f = fopen(full, "wb");
    if (!f)
        return Q2PX_CFG_IO_FAIL;
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        return Q2PX_CFG_IO_FAIL;
    }
    if (fclose(f))
        return Q2PX_CFG_IO_FAIL;
    st->n_write++;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t st_replace(void *ud, const char *from, const char *to)
{
    store_t *st = ud;
    char a[1024], b[1024];

    if (st->fault == FAULT_REPLACE)
        return Q2PX_CFG_IO_FAIL;

    join_path(st, from, a, sizeof(a));
    join_path(st, to, b, sizeof(b));
    make_parents(b);
    remove(b);
    if (rename(a, b))
        return Q2PX_CFG_IO_FAIL;
    st->n_replace++;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t st_remove(void *ud, const char *path)
{
    store_t *st = ud;
    char full[1024];
    join_path(st, path, full, sizeof(full));
    remove(full);
    st->n_remove++;
    return Q2PX_CFG_IO_OK;
}

static q2px_cfg_io_t st_rotate(void *ud, const char *path)
{
    store_t *st = ud;
    char src[1024], dst[1028];
    join_path(st, path, src, sizeof(src));
    snprintf(dst, sizeof(dst), "%s.bak", src);
    FILE *in = fopen(src, "rb");
    if (in) {
        make_parents(dst);
        FILE *out = fopen(dst, "wb");
        if (out) {
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
                fwrite(buf, 1, n, out);
            fclose(out);
        }
        fclose(in);
    }
    st->n_rotate++;
    return Q2PX_CFG_IO_OK;
}

static void st_log(void *ud, int sev, const char *msg)
{
    (void)ud; (void)sev; (void)msg;
}

static void store_init(q2px_cfg_storage_t *s, store_t *st)
{
    memset(s, 0, sizeof(*s));
    s->ud             = st;
    s->read_file      = st_read;
    s->write_file     = st_write;
    s->replace_file   = st_replace;
    s->remove_file    = st_remove;
    s->rotate_backups = st_rotate;
    s->log            = st_log;
}

/* Convenience: does a file exist under the scratch root? */
static bool exists_rel(const store_t *st, const char *rel)
{
    char full[1024];
    join_path(st, rel, full, sizeof(full));
    FILE *f = fopen(full, "rb");
    if (!f)
        return false;
    fclose(f);
    return true;
}

static char *slurp_rel(const store_t *st, const char *rel, size_t *out_len)
{
    store_t plain = *st;
    plain.fault = FAULT_NONE;
    char *buf = NULL;
    size_t len = 0;
    if (st_read(&plain, rel, &buf, &len) != Q2PX_CFG_IO_OK)
        return NULL;
    if (out_len)
        *out_len = len;
    return buf;
}

static void write_rel(const store_t *st, const char *rel, const char *text)
{
    store_t plain = *st;
    plain.fault = FAULT_NONE;
    st_write(&plain, rel, text, strlen(text));
}

/* Collect `set` and fallback records from config text into two lists. */
typedef struct {
    q2px_cfg_kvlist_t *cvars;
    q2px_cfg_kvlist_t *binds;
} collect_t;

static bool collect_cb(const q2px_cfg_record_t *rec, void *ud)
{
    collect_t *c = ud;
    if (rec->type == Q2PX_CFG_REC_SET)
        Q2PROX_CfgKvSet(c->cvars, rec->key, rec->value);
    else if (rec->type == Q2PX_CFG_REC_FALLBACK_BIND
          || rec->type == Q2PX_CFG_REC_BIND)
        Q2PROX_CfgKvSet(c->binds, rec->key, rec->value);
    return true;
}

static void mig_collect_into(const char *text, q2px_cfg_kvlist_t *cvars,
                             q2px_cfg_kvlist_t *binds)
{
    collect_t c = { cvars, binds };
    Q2PROX_CfgParseInert(text, strlen(text), collect_cb, &c);
}

/* ------------------------------------------------------------------ */
/* Classification cases                                                */
/* ------------------------------------------------------------------ */

static q2px_cfg_owner_t owner_of(const char *name, bool archived, bool custom,
                                 bool game, bool sglobal, bool slocal,
                                 q2px_cfg_rule_t *rule)
{
    q2px_cfg_varinfo_t v;
    memset(&v, 0, sizeof(v));
    v.name = name;
    v.archived = archived;
    v.custom = custom;
    v.game = game;
    v.static_global = sglobal;
    v.static_local = slocal;
    return Q2PROX_CfgClassify(&v, rule, NULL);
}

static q2px_cfg_owner_t owner_flags(const char *name, bool archived,
                                    bool restricted, bool cheat,
                                    bool sglobal, bool slocal,
                                    q2px_cfg_rule_t *rule)
{
    q2px_cfg_varinfo_t v;
    memset(&v, 0, sizeof(v));
    v.name = name;
    v.archived = archived;
    v.restricted = restricted;
    v.cheat = cheat;
    v.static_global = sglobal;
    v.static_local = slocal;
    return Q2PROX_CfgClassify(&v, rule, NULL);
}

/*
 * B1 regression: a cvar carrying a static Q2PRO-X scope is persistent even
 * WITHOUT CVAR_ARCHIVE, because Cvar_WriteQ2proxVariables stores it for the
 * scope bit.  Classifying the archive test first excluded 53 real settings
 * and the migration then replaced their target without them.
 */
static void test_scope_without_archive(void)
{
    q2px_cfg_rule_t rule;

    printf("[scope without archive]\n");

    static const struct { const char *name; bool g; bool l; } cases[] = {
        { "cl_laghax",           true,  false },
        { "vid_driver",          true,  false },
        { "cl_predict_rockets",  true,  false },
        { "cl_movement_feel_mode", true, false },
        { "cl_noglow",           false, true  },
        { "gl_bloom",            false, true  },
        { "al_hrtf",             true,  false },
        { "cl_demoplayer_volume", true, false },
        { NULL, false, false }
    };
    for (int i = 0; cases[i].name; i++) {
        q2px_cfg_owner_t want = cases[i].g ? Q2PX_CFG_OWNER_GLOBAL
                                           : Q2PX_CFG_OWNER_LOCAL;
        /* archived = false on purpose: this is the exact defect shape. */
        check_int(owner_flags(cases[i].name, false, false, false,
                              cases[i].g, cases[i].l, &rule),
                  want, cases[i].name);
        check_int(rule, Q2PX_CFG_RULE_STATIC_SCOPE,
                  "scope-only cvar keeps its static-scope rule");
    }

    /* A manifest decision is likewise persistent without CVAR_ARCHIVE — that
     * is exactly why the old dynamic table existed for `gl_multisamples`. */
    check_int(owner_flags("gl_multisamples", false, false, false, false, false,
                          &rule),
              Q2PX_CFG_OWNER_GLOBAL, "manifest entry persists without archive");
    check_int(rule, Q2PX_CFG_RULE_MANIFEST_GLOBAL, "manifest rule reported");

    /* Menu-exposed bloom sigma used to be registered late by the GLSL backend
     * with flags=0.  It is nevertheless a user preference and must be
     * classified GLOBAL before migration builds its add-only candidate. */
    check_int(owner_flags("gl_bloom_sigma", false, false, false,
                          false, false, &rule),
              Q2PX_CFG_OWNER_GLOBAL,
              "gl_bloom_sigma is an eligible GLOBAL legacy preference");
    check_int(rule, Q2PX_CFG_RULE_MANIFEST_GLOBAL,
              "gl_bloom_sigma uses an explicit manifest rule");
    {
        q2px_cfg_candidate_t sigma;
        memset(&sigma, 0, sizeof(sigma));
        sigma.name = "gl_bloom_sigma";
        sigma.owner = Q2PX_CFG_OWNER_GLOBAL;
        sigma.provenance_value = "7.5";
        sigma.live_value = "7.5";
        sigma.default_value = "4";
        check_str(Q2PROX_CfgPlanValue(&sigma, false, NULL), "7.5",
                  "legacy gl_bloom_sigma value is emitted into an absent "
                  "GLOBAL record");
    }

    /* ...but an ordinary non-archived cvar with no scope and no manifest
     * entry is still ordinary runtime state. */
    check_int(owner_flags("cl_some_runtime_thing", false, false, false,
                          false, false, &rule),
              Q2PX_CFG_OWNER_EXCLUDED, "plain runtime cvar stays excluded");
    check_int(rule, Q2PX_CFG_RULE_NOT_PERSISTENT, "not-persistent rule reported");

    /* Restriction bits keep their own distinct, nameable reasons. */
    check_int(owner_flags("cl_rom_thing", true, true, false, true, false, &rule),
              Q2PX_CFG_OWNER_EXCLUDED, "private/rom/noset/noarchive excluded");
    check_int(rule, Q2PX_CFG_RULE_RESTRICTED, "restricted rule reported");
    check_int(owner_flags("cl_cheat_thing", true, false, true, false, true, &rule),
              Q2PX_CFG_OWNER_EXCLUDED, "cheat-protected excluded");
    check_int(rule, Q2PX_CFG_RULE_CHEAT_PROTECTED, "cheat rule reported");

    /* CVAR_GAME / CVAR_SERVERINFO are NOT part of that exclusion (TZ 6.4). */
    {
        q2px_cfg_varinfo_t v;
        memset(&v, 0, sizeof(v));
        v.name = "some_game_setting";
        v.archived = true;
        v.game = true;
        check_int(Q2PROX_CfgClassify(&v, &rule, NULL), Q2PX_CFG_OWNER_LOCAL,
                  "CVAR_GAME is not a blanket exclusion");
        memset(&v, 0, sizeof(v));
        v.name = "some_server_setting";
        v.archived = true;
        v.serverinfo = true;
        check_int(Q2PROX_CfgClassify(&v, &rule, NULL), Q2PX_CFG_OWNER_LOCAL,
                  "CVAR_SERVERINFO is not a blanket exclusion");
    }
}

/* B8: the address book is exactly adr0..adr15. */
static void test_address_book_range(void)
{
    q2px_cfg_rule_t rule;

    printf("[address book range]\n");
    for (int i = 0; i <= 15; i++) {
        char name[16];
        snprintf(name, sizeof(name), "adr%d", i);
        check_int(owner_of(name, true, false, false, false, false, &rule),
                  Q2PX_CFG_OWNER_GLOBAL, name);
    }
    static const char *outside[] = { "adr16", "adr99", "adr999", "adr00",
                                     "adr007", "adr", "adrx", "adr-1", NULL };
    for (int i = 0; outside[i]; i++) {
        check(owner_of(outside[i], true, false, false, false, false, &rule)
                  != Q2PX_CFG_OWNER_GLOBAL,
              "an out-of-range adr name never becomes GLOBAL");
    }
    /* ...and an unknown mod cvar shaped like one stays target-local. */
    check_int(owner_of("adr16", true, true, false, false, false, &rule),
              Q2PX_CFG_OWNER_LOCAL, "adr16 from a mod stays LOCAL");
}

/* B9: the core's SHA-256 must agree with the published test vectors. */
static void test_sha256(void)
{
    char h[Q2PX_CFG_SHA256_HEX];

    printf("[sha256]\n");
    Q2PROX_CfgSha256Hex("", 0, h);
    check_str(h, "E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855",
              "SHA-256 of the empty input");
    Q2PROX_CfgSha256Hex("abc", 3, h);
    check_str(h, "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD",
              "SHA-256 of \"abc\"");
    Q2PROX_CfgSha256Hex("The quick brown fox jumps over the lazy dog", 43, h);
    check_str(h, "D7A8FBB307D7809469CA9ABCB0082E4F8D5651E46D3CDB762D02D0BF37C9E592",
              "SHA-256 of the pangram");
    {
        char big[1000];
        memset(big, 'a', sizeof(big));
        Q2PROX_CfgSha256Hex(big, sizeof(big), h);
        check_str(h, "41EDECE42D63E8D9BF515A9BA6932E1C20CBC9F5A5D134645ADB5DB1B9737EA3",
                  "SHA-256 of a multi-block input");
    }
}

/*
 * B3: the independent bind-layer resolver.  A single binding plus one phase
 * could not represent this, so GLOBAL beat LOCAL, a cleared fallback could
 * not reveal the layer beneath it, and an opaque mod alias survived a LOCAL
 * reset because its scope was re-guessed from its command text.
 */
static void test_bind_layers(void)
{
    q2px_cfg_bindstate_t st;
    const int K = 'x';

    printf("[bind layers]\n");

    /* Exact 2026-08-03 regression: stale managed fallback records are
     * parse-compatible but never effective.  They must not resurrect old F1 /
     * F8 commands when the persistent user layer is absent or unbound. */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindBeginLocalTarget(&st, "baseq2/q2pro-x/q2pro-x.local.cfg");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_GLOBAL, K, "G");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "L");
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "stale LOCAL/GLOBAL fallback records are inert");
    check_int(Q2PROX_CfgBindEffectiveLayer(&st, K), Q2PX_CFG_LAYER_NONE,
              "an inert fallback has no effective layer");

    /* ...and the load ORDER must not matter (GLOBAL file loads first). */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "L");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_GLOBAL, K, "G");
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "fallback load order cannot change a live binding");

    /* no primary + GLOBAL G -> G */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_GLOBAL, K, "G");
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "a lone deprecated GLOBAL fallback is inert");

    /* primary P + GLOBAL G + LOCAL L -> P */
    Q2PROX_CfgBindNotePrimary(&st, K, "P");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "L");
    check_str(Q2PROX_CfgBindEffective(&st, K), "P", "primary beats both scopes");
    check_int(Q2PROX_CfgBindEffectiveLayer(&st, K), Q2PX_CFG_LAYER_PRIMARY,
              "layer is primary");

    /* TZ 9.3 precedence.  A saved Q2PRO-X record must NEVER outrank the
     * player's own startup graph: ranking it above was the settings-loss
     * shape the PO reported, and the 2026-08-03 contract rejects it. */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindNoteStartup(&st, K, "startup_user");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_GLOBAL, K, "saved_global");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "saved_local");
    check_str(Q2PROX_CfgBindEffective(&st, K), "startup_user",
              "the user's startup bind outranks BOTH saved fallback scopes");
    check_int(Q2PROX_CfgBindEffectiveLayer(&st, K), Q2PX_CFG_LAYER_STARTUP,
              "layer is the startup graph");

    /* MOD_PRESET sits between a runtime edit and the startup graph. */
    Q2PROX_CfgBindSetPreset(&st, K, "preset_bind");
    check_str(Q2PROX_CfgBindEffective(&st, K), "preset_bind",
              "a mod-config preset outranks the startup graph");
    check_int(Q2PROX_CfgBindEffectiveLayer(&st, K), Q2PX_CFG_LAYER_PRESET,
              "layer is the preset overlay");
    Q2PROX_CfgBindNotePrimary(&st, K, "runtime_edit");
    check_str(Q2PROX_CfgBindEffective(&st, K), "runtime_edit",
              "a runtime edit after activation outranks the preset");
    Q2PROX_CfgBindNotePrimary(&st, K, NULL);
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "a runtime unbind outranks the preset");

    /* Deactivating the overlay reveals the layer beneath, unchanged. */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindNoteStartup(&st, K, "startup_user");
    Q2PROX_CfgBindSetPreset(&st, K, "preset_bind");
    check_str(Q2PROX_CfgBindEffective(&st, K), "preset_bind", "overlay applies");
    Q2PROX_CfgBindClearPreset(&st);
    check_str(Q2PROX_CfgBindEffective(&st, K), "startup_user",
              "deactivating the overlay reveals the user's own bind");

    /* An overlay UNBIND hides the layer beneath while it is active... */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindNoteStartup(&st, K, "startup_user");
    Q2PROX_CfgBindSetPreset(&st, K, NULL);
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "a preset unbind hides the startup bind while active");
    Q2PROX_CfgBindClearPreset(&st);
    check_str(Q2PROX_CfgBindEffective(&st, K), "startup_user",
              "...and the startup bind returns when the overlay is dropped");

    /* An overlay bind is runtime-only: never a snapshot record. */
    {
        const char *cmd = NULL;
        q2px_cfg_fb_scope_t scope;
        Q2PROX_CfgBindReset(&st);
        Q2PROX_CfgBindSetPreset(&st, K, "preset_bind");
        check(!Q2PROX_CfgBindSnapshot(&st, K, false, false, &scope, &cmd),
              "a preset overlay bind is never snapshotted into a managed target");
    }

    /* Clearing obsolete stores is harmless and cannot reveal another one. */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_GLOBAL, K, "G");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "L");
    Q2PROX_CfgBindClearFallbackScope(&st, Q2PX_CFG_FB_SCOPE_LOCAL);
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "clearing LOCAL does not reveal stale GLOBAL");

    /* clear GLOBAL from G+L -> L */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_GLOBAL, K, "G");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "L");
    Q2PROX_CfgBindClearFallbackScope(&st, Q2PX_CFG_FB_SCOPE_GLOBAL);
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "clearing GLOBAL does not reveal stale LOCAL");

    /* clearing a fallback must reveal the engine default, not nothing */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindNoteDefault(&st, K, "+attack");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_GLOBAL, K, "G");
    check_str(Q2PROX_CfgBindEffective(&st, K), "+attack",
              "deprecated fallback never outranks the engine default");
    Q2PROX_CfgBindClearFallbackScope(&st, Q2PX_CFG_FB_SCOPE_GLOBAL);
    check_str(Q2PROX_CfgBindEffective(&st, K), "+attack",
              "engine default is revealed, not destroyed");

    /* an explicit unbind is a tombstone no fallback may resurrect */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindNoteDefault(&st, K, "+attack");
    Q2PROX_CfgBindNotePrimary(&st, K, "P");
    Q2PROX_CfgBindNotePrimary(&st, K, NULL);
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_GLOBAL, K, "G");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "L");
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "a deliberate unbind is never resurrected by a fallback");
    {
        const char *cmd = NULL;
        q2px_cfg_fb_scope_t scope;
        check(!Q2PROX_CfgBindSnapshot(&st, K, false, false, &scope, &cmd),
              "an unbound key produces no snapshot record");
    }

    /* Mod A opaque LOCAL -> Mod B: never leaks, whatever the command text */
    Q2PROX_CfgBindReset(&st);
    Q2PROX_CfgBindBeginLocalTarget(&st, "modA/q2pro-x/q2pro-x.cfg");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_GLOBAL, K, "G");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "modA_opaque_alias");
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "Mod A's obsolete local record is inert");
    Q2PROX_CfgBindBeginLocalTarget(&st, "modB/q2pro-x/q2pro-x.cfg");
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "Mod B reveals no obsolete fallback record");
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "modB_opaque_alias");
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "Mod B's obsolete record is inert too");
    Q2PROX_CfgBindBeginLocalTarget(&st, "modA/q2pro-x/q2pro-x.cfg");
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "returning to Mod A resurrects no record");
    /* re-entering the SAME target must not discard its own store */
    Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "modA_again");
    Q2PROX_CfgBindBeginLocalTarget(&st, "modA/q2pro-x/q2pro-x.cfg");
    check(Q2PROX_CfgBindEffective(&st, K) == NULL,
          "re-entering the same target still leaves its old store inert");

    /* a runtime bind stays final and is never rejected, whatever its text */
    Q2PROX_CfgBindNotePrimary(&st, K, "some_unknown_alias; wait; +attack");
    check_str(Q2PROX_CfgBindEffective(&st, K), "some_unknown_alias; wait; +attack",
              "arbitrary runtime bind text is final and never filtered");

    /* snapshot routing (TZ 7.3): text only chooses WHERE, never ownership */
    {
        const char *cmd = NULL;
        q2px_cfg_fb_scope_t scope;
        Q2PROX_CfgBindReset(&st);
        Q2PROX_CfgBindNotePrimary(&st, K, "it_menu");
        check(Q2PROX_CfgBindSnapshot(&st, K, false, true, &scope, &cmd),
              "a base primary bind is snapshotted");
        check_int(scope, Q2PX_CFG_FB_SCOPE_LOCAL,
                  "a target-local command seeds BASE LOCAL");
        check(Q2PROX_CfgBindSnapshot(&st, K, false, false, &scope, &cmd),
              "an ordinary base bind is snapshotted");
        check_int(scope, Q2PX_CFG_FB_SCOPE_GLOBAL,
                  "an ordinary base bind seeds GLOBAL");
        check(Q2PROX_CfgBindSnapshot(&st, K, true, false, &scope, &cmd),
              "a mod primary bind is snapshotted");
        check_int(scope, Q2PX_CFG_FB_SCOPE_LOCAL,
                  "a mod's snapshot seeds only that mod's LOCAL fallback");

        /* A deprecated stored record is not an effective state and therefore
         * cannot be propagated into any new snapshot. */
        Q2PROX_CfgBindReset(&st);
        Q2PROX_CfgBindSetFallback(&st, Q2PX_CFG_FB_SCOPE_LOCAL, K, "opaque");
        check(!Q2PROX_CfgBindSnapshot(&st, K, false, false, &scope, &cmd),
              "a deprecated stored record is never snapshotted");

        /* an engine-default binding is never snapshotted */
        Q2PROX_CfgBindReset(&st);
        Q2PROX_CfgBindNoteDefault(&st, K, "+attack");
        check(!Q2PROX_CfgBindSnapshot(&st, K, false, false, &scope, &cmd),
              "an engine default is never snapshotted");
    }
}

/* B2: one physical target load = one context. */
static void test_target_lifecycle(void)
{
    q2px_cfg_target_ctx_t ctx;

    printf("[target lifecycle]\n");
    memset(&ctx, 0, sizeof(ctx));

    Q2PROX_CfgTargetBegin(&ctx, "baseq2/q2pro-x/q2pro-x.local.cfg");
    check(Q2PROX_CfgTargetIs(&ctx, "baseq2/q2pro-x/q2pro-x.local.cfg"),
          "the context carries its target identity");
    check(!ctx.legacy_phase_ran, "a new context starts with no legacy phase");
    Q2PROX_CfgTargetNotePhase(&ctx, Q2PX_MIG_PHASE_LEGACY);
    Q2PROX_CfgKvSet(&ctx.cvars, "baseq2_only", "1");
    check(ctx.legacy_phase_ran, "the legacy phase is recorded");
    check_str(Q2PROX_CfgKvFind(&ctx.cvars, "baseq2_only"), "1",
              "provenance is recorded for this target");

    /* Mod A with fs_autoexec 0: no legacy phase, no stale provenance. */
    Q2PROX_CfgTargetBegin(&ctx, "modA/q2pro-x/q2pro-x.cfg");
    check(Q2PROX_CfgTargetIs(&ctx, "modA/q2pro-x/q2pro-x.cfg"),
          "identity switched to Mod A");
    check(!ctx.legacy_phase_ran,
          "a skipped generated-config phase does NOT look like it ran");
    check(Q2PROX_CfgKvFind(&ctx.cvars, "baseq2_only") == NULL,
          "baseq2 provenance never leaks into Mod A's plan");

    /* Mod B never inherits Mod A. */
    Q2PROX_CfgTargetNotePhase(&ctx, Q2PX_MIG_PHASE_LEGACY);
    Q2PROX_CfgKvSet(&ctx.cvars, "modA_only", "1");
    Q2PROX_CfgTargetBegin(&ctx, "modB/q2pro-x/q2pro-x.cfg");
    check(Q2PROX_CfgKvFind(&ctx.cvars, "modA_only") == NULL,
          "Mod A provenance never leaks into Mod B's plan");
    check(!ctx.legacy_phase_ran, "Mod B starts from nothing");

    Q2PROX_CfgTargetEnd(&ctx);
    check(!ctx.legacy_phase_ran, "ending the context clears its phase facts");
}

/*
 * The 2026-08-03 contract: migration is GLOBAL ADD-ONLY.  Pre-split adoption
 * is gone with LOCAL migration; what must be asserted now is that nothing
 * already stored can ever be replaced, and that unknown records survive.
 */
static void test_add_only_migration(void)
{
    printf("[add-only migration]\n");

    q2px_cfg_candidate_t c;
    q2px_cfg_source_t src;

    /* An existing managed value is immutable — automatic AND manual. */
    memset(&c, 0, sizeof(c));
    c.name = "cl_run";
    c.existing_target_value = "0";
    c.provenance_value = "1";
    c.live_value = "1";
    c.default_value = "1";
    check_str(Q2PROX_CfgPlanValue(&c, false, &src), "0",
              "automatic migration never replaces an existing record");
    check_int(src, Q2PX_CFG_SRC_EXISTING_TARGET, "source is the existing target");
    check_str(Q2PROX_CfgPlanValue(&c, true, &src), "0",
              "an explicit re-sync never replaces an existing record either");
    check_int(src, Q2PX_CFG_SRC_EXISTING_TARGET,
              "manual source is still the existing target");

    /* A missing record is filled from provenance, else from the default. */
    memset(&c, 0, sizeof(c));
    c.name = "cl_run";
    c.provenance_value = "0";
    c.live_value = "1";
    c.default_value = "1";
    check_str(Q2PROX_CfgPlanValue(&c, false, &src), "0",
              "a missing record is added from provenance");
    memset(&c, 0, sizeof(c));
    c.name = "cl_run";
    c.default_value = "1";
    check_str(Q2PROX_CfgPlanValue(&c, false, &src), "1",
              "a missing record with no provenance uses the registered default");

    /* Everything already in the physical target survives, including names
     * this build does not know. */
    const char *existing_text =
        "// generated by Q2PRO-X, do not modify\n"
        "// a comment the player added by hand\n"
        "set cl_q2prox_cfg_version \"1.51\"\n"
        "set some_unknown_future_cvar \"7\"\n"
        "set cl_run \"0\"\n";

    q2px_cfg_kvlist_t existing, out, binds;
    Q2PROX_CfgKvInit(&existing);
    Q2PROX_CfgKvInit(&out);
    Q2PROX_CfgKvInit(&binds);
    mig_collect_into(existing_text, &existing, &binds);

    Q2PROX_CfgKvMergeMissing(&out, &existing);
    check_str(Q2PROX_CfgKvFind(&out, "some_unknown_future_cvar"), "7",
              "an unknown record in the target survives migration");
    check_str(Q2PROX_CfgKvFind(&out, "cl_run"), "0",
              "a known record keeps its stored value");

    /* A later fill attempt must not overwrite what merge already carried. */
    Q2PROX_CfgKvSet(&out, "cl_run", "0");
    q2px_cfg_kvlist_t incoming;
    Q2PROX_CfgKvInit(&incoming);
    Q2PROX_CfgKvSet(&incoming, "cl_run", "1");
    Q2PROX_CfgKvSet(&incoming, "brand_new", "1");
    Q2PROX_CfgKvMergeMissing(&out, &incoming);
    check_str(Q2PROX_CfgKvFind(&out, "cl_run"), "0",
              "fill-only merge never replaces an existing key");
    check_str(Q2PROX_CfgKvFind(&out, "brand_new"), "1",
              "fill-only merge does add a genuinely new key");

    Q2PROX_CfgKvFree(&existing);
    Q2PROX_CfgKvFree(&out);
    Q2PROX_CfgKvFree(&binds);
    Q2PROX_CfgKvFree(&incoming);
}

static void test_classification(void)
{
    q2px_cfg_rule_t rule;

    printf("[classification]\n");

    /* Explicit GLOBAL manifest entries required by the contract. */
    static const char *want_global[] = {
        "adr0", "adr15", "allow_download", "allow_download_maps",
        "allow_download_models", "allow_download_pics",
        "allow_download_players", "allow_download_sounds",
        "allow_download_textures", "cl_run", "cl_vwep", "gender",
        "gender_auto", "gl_drawsky", "gl_driver",
        "lookspring", "lookstrafe", "vc_relay", "win_noalttab",
        "name", "skin", "hand", "fov", "rate", "msg", "crosshair",
        "viewsize", "s_volume", "s_mixahead", "gl_texturemode",
        "gl_swapinterval", "gl_modulate", "vid_gamma", "vid_geometry",
        "cl_browser_font_mode", "cl_console_font_mode", "cl_hud_font_mode",
        "cl_menu_font_mode", NULL
    };
    for (int i = 0; want_global[i]; i++) {
        check_int(owner_of(want_global[i], true, false, false, false, false, &rule),
                  Q2PX_CFG_OWNER_GLOBAL, want_global[i]);
        check(Q2PROX_CfgRuleIsExplicit(rule), "global entry is an explicit rule");
    }

    /* Explicit LOCAL manifest entries required by the contract. */
    static const char *want_local[] = {
        "bot_allow_client_commands", "bot_auto_skill", "bot_chat",
        "bot_free_clients", "bot_show_connect_info", "bot_tarzan",
        "cl_avfx_backend", "cl_avfx_user_preset_name_1",
        "cl_avfx_user_preset_name_7", "dmflags", "g_select_empty",
        "hostname", "mapmod_random", "players_per_team", "skill",
        "teamplay", "view_weapons", NULL
    };
    for (int i = 0; want_local[i]; i++) {
        check_int(owner_of(want_local[i], true, false, false, false, false, &rule),
                  Q2PX_CFG_OWNER_LOCAL, want_local[i]);
        check(Q2PROX_CfgRuleIsExplicit(rule), "local entry is an explicit rule");
    }

    /* Hard exclusions. */
    static const char *want_excluded[] = {
        "password", "rcon_password", "referee_password", "lrcon_password",
        "_vid_fullscreen", "game", "fs_game", "basedir", "gamedir",
        "gl_render_scale_applied", "gl_debug_flags", "gl_screenshot_format",
        "r_vis_overlay_alpha", NULL
    };
    for (int i = 0; want_excluded[i]; i++) {
        check_int(owner_of(want_excluded[i], true, false, false, false, false, &rule),
                  Q2PX_CFG_OWNER_EXCLUDED, want_excluded[i]);
        check_int(rule, Q2PX_CFG_RULE_HARD_EXCLUDE, "exclusion uses the hard rule");
    }

    /* A secret must stay excluded even when a static scope was set. */
    check_int(owner_of("rcon_password", true, false, false, true, false, &rule),
              Q2PX_CFG_OWNER_EXCLUDED, "secret beats a static scope bit");

    /* Non-persistent state is EXCLUDED with the not-persistent reason. */
    check_int(owner_of("cl_running", false, false, false, false, false, &rule),
              Q2PX_CFG_OWNER_EXCLUDED, "unarchived cvar excluded");
    check_int(rule, Q2PX_CFG_RULE_NOT_PERSISTENT, "unarchived uses not-persistent");

    /* Static scope beats the manifest: gl_bloom is in the historical video
     * table but is registered LOCAL today. */
    check_int(owner_of("gl_bloom", true, false, false, false, true, &rule),
              Q2PX_CFG_OWNER_LOCAL, "static LOCAL beats the global manifest");
    check_int(rule, Q2PX_CFG_RULE_STATIC_SCOPE, "static scope rule reported");

    /* Both static bits: preserved, and explicitly diagnosed. */
    check_int(owner_of("cl_dual_scope", true, false, false, true, true, &rule),
              Q2PX_CFG_OWNER_GLOBAL, "dual static scope resolves to GLOBAL");
    check_int(rule, Q2PX_CFG_RULE_STATIC_SCOPE_BOTH, "dual scope is diagnosed");

    /* Unknown archived custom cvar falls back to the current LOCAL target. */
    check_int(owner_of("some_mod_thing", true, true, false, false, false, &rule),
              Q2PX_CFG_OWNER_LOCAL, "unknown custom cvar routes LOCAL");
    check_int(rule, Q2PX_CFG_RULE_UNKNOWN_FALLBACK, "unknown uses the fallback rule");

    /* THE leak the contract forbids: an unknown mod cvar whose name happens
     * to match a GLOBAL prefix must NOT become global. */
    check_int(owner_of("ui_modthing", true, true, false, false, false, &rule),
              Q2PX_CFG_OWNER_LOCAL, "unknown custom name never rides a global prefix");
    check_int(owner_of("scr_modthing", true, true, false, false, false, &rule),
              Q2PX_CFG_OWNER_LOCAL, "unknown custom scr_ name stays local");
    /* ...while an engine-registered member of the same family is global. */
    check_int(owner_of("scr_centertime", true, false, false, false, false, &rule),
              Q2PX_CFG_OWNER_GLOBAL, "engine-registered scr_ family is global");

    /* Game-library persistent state is target-local. */
    check_int(owner_of("g_modcvar", true, false, true, false, false, &rule),
              Q2PX_CFG_OWNER_LOCAL, "game-library cvar routes LOCAL");
    check_int(rule, Q2PX_CFG_RULE_GAME_LIBRARY, "game-library rule reported");

    /* Nothing may come back unclassified. */
    check(owner_of("totally_unknown_name", true, true, false, false, false, &rule)
              != Q2PX_CFG_OWNER_NONE, "no unclassified outcome");
}

/* ------------------------------------------------------------------ */
/* Marker cases                                                        */
/* ------------------------------------------------------------------ */

static void test_marker(void)
{
    printf("[marker]\n");

    check_int(Q2PROX_CfgVersionCode(""), 0, "empty marker fails closed");
    check_int(Q2PROX_CfgVersionCode("x"), 0, "non-numeric marker fails closed");
    check_int(Q2PROX_CfgVersionCode("1.52a"), 0, "trailing garbage fails closed");
    check_int(Q2PROX_CfgVersionCode("1"), 100, "major-only marker");
    check_int(Q2PROX_CfgVersionCode("1.2"), 102, "1.2 marker");
    check_int(Q2PROX_CfgVersionCode("1.5"), 105, "1.5 marker");
    check_int(Q2PROX_CfgVersionCode("1.51"), 151, "1.51 marker");
    check_int(Q2PROX_CfgVersionCode("1.52"), 152, "1.52 marker");
    check_int(Q2PROX_CfgVersionCode("1.53"), 153, "1.53 marker");
    check_int(Q2PROX_CfgVersionCode("1.54"), 154, "future marker parses");
    check_int(Q2PX_CFG_SCHEMA_COMPLETE_CODE, 153, "completion code is 1.53");
    check_str(Q2PX_CFG_SCHEMA_COMPLETE_STRING, "1.53", "completion string is 1.53");
    check_int(Q2PX_CFG_LOCAL_SCHEMA_CODE, 152,
              "local completion code remains 1.52");
    check_str(Q2PX_CFG_LOCAL_SCHEMA_STRING, "1.52",
              "local completion string remains 1.52");

    const char *no_marker = "// generated by Q2PRO-X\nset cl_run \"1\"\n";
    check(Q2PROX_CfgTargetNeedsMigration(no_marker, strlen(no_marker),
                                         Q2PX_CFG_VERSION_CVAR),
          "absent marker requires migration");

    const char *old_marker =
        "// generated by Q2PRO-X\nset cl_q2prox_cfg_version \"1.52\"\n";
    check(Q2PROX_CfgTargetNeedsMigration(old_marker, strlen(old_marker),
                                         Q2PX_CFG_VERSION_CVAR),
          "1.52 marker requires the GL-coverage migration");

    const char *bad_marker =
        "// generated by Q2PRO-X\nset cl_q2prox_cfg_version \"garbage\"\n";
    check(Q2PROX_CfgTargetNeedsMigration(bad_marker, strlen(bad_marker),
                                         Q2PX_CFG_VERSION_CVAR),
          "malformed marker requires migration");

    const char *cur_marker =
        "// generated by Q2PRO-X\nset cl_q2prox_cfg_version \"1.53\"\n";
    check(!Q2PROX_CfgTargetNeedsMigration(cur_marker, strlen(cur_marker),
                                          Q2PX_CFG_VERSION_CVAR),
          "current marker suppresses migration");

    const char *future_marker =
        "// generated by Q2PRO-X\nset cl_q2prox_cfg_version \"1.54\"\n";
    check(!Q2PROX_CfgTargetNeedsMigration(future_marker, strlen(future_marker),
                                          Q2PX_CFG_VERSION_CVAR),
          "future marker suppresses migration and is never downgraded");

    /* A LOCAL marker in the same text must not be mistaken for the global
     * one: identity is the marker NAME, checked by every reader. */
    const char *mixed =
        "// generated by Q2PRO-X\n"
        "set cl_q2prox_cfg_local_version \"1.52\"\n";
    check(Q2PROX_CfgTargetNeedsMigration(mixed, strlen(mixed),
                                         Q2PX_CFG_VERSION_CVAR),
          "a local marker does not satisfy the global gate");
    check(!Q2PROX_CfgTargetNeedsMigration(mixed, strlen(mixed),
                                          Q2PX_CFG_LOCAL_VERSION_CVAR),
          "the unchanged 1.52 local marker satisfies the local gate");

    const char *local_candidate =
        "// generated by Q2PRO-X\n"
        "set cl_q2prox_cfg_local_version \"1.52\"\n";
    const char *local_why = NULL;
    check(Q2PROX_CfgValidateCandidate(local_candidate,
                                      strlen(local_candidate),
                                      Q2PX_CFG_LOCAL_VERSION_CVAR,
                                      &local_why),
          "a valid unchanged 1.52 local candidate remains accepted");

    /* A later duplicate wins, exactly like command execution order. */
    const char *dup =
        "set cl_q2prox_cfg_version \"1.52\"\nset cl_q2prox_cfg_version \"1.2\"\n";
    check_int(Q2PROX_CfgMarkerCodeInText(dup, strlen(dup), Q2PX_CFG_VERSION_CVAR),
              102, "later duplicate marker wins");
}

/* ------------------------------------------------------------------ */
/* Escaping cases                                                      */
/* ------------------------------------------------------------------ */

static void roundtrip(const char *raw, const char *what)
{
    char enc[4096], dec[4096];
    Q2PROX_CfgEscapeValue(raw, enc, sizeof(enc));
    check(strchr(enc, '"') == NULL,
          "escaped form carries no raw double quote");
    Q2PROX_CfgUnescapeValue(enc, dec, sizeof(dec));
    check_str(dec, raw, what);
}

static void test_escaping(void)
{
    printf("[escaping]\n");

    roundtrip("", "empty value round-trips");
    roundtrip("simple", "plain value round-trips");
    roundtrip("say \"hello\"", "double quotes round-trip");
    roundtrip("path\\to\\thing", "backslashes round-trip");
    roundtrip("wait; echo done", "semicolons round-trip");
    roundtrip("a\nb", "newline round-trips");
    roundtrip("\x12\x13\x14\x15\x16\x17\x18\x19\x1A",
              "raw console glyph bytes 0x12..0x1A round-trip");
    roundtrip("\xCF\xF0\xE8\xE2\xE5\xF2", "CP1251 bytes round-trip");
    roundtrip("\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82",
              "UTF-8 bytes round-trip");
    roundtrip("$mess $$loc_here %h %a",
              "macro and location tokens are not expanded or normalised");

    char big[900];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = 0;
    roundtrip(big, "long value round-trips");

    check(!Q2PROX_CfgValueNeedsEscape("plain value"),
          "a plain value needs no escaped opcode");
    check(Q2PROX_CfgValueNeedsEscape("has \" quote"),
          "a quoted value needs the escaped opcode");

    /* A value with a quote must be emitted through the escaped opcode, and
     * the inert parser must decode it back to the original bytes. */
    char line[2048];
    Q2PROX_CfgFormatSetLine("cl_thing", "say \"gg\"", line, sizeof(line));
    check(strstr(line, Q2PX_CFG_ESCAPED_SET_CMD) == line,
          "quoted value uses the escaped set opcode");
    Q2PROX_CfgFormatSetLine("cl_thing", "plain", line, sizeof(line));
    check_str(line, "set cl_thing \"plain\"\n", "plain value uses plain set");
}

/* ------------------------------------------------------------------ */
/* Inert parser cases                                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    int sets, binds, unbinds, fallbacks, aliases, execs, others;
    char last_set_name[Q2PX_CFG_MAX_KEY];
    char last_set_value[Q2PX_CFG_MAX_VALUE];
    char last_bind_key[Q2PX_CFG_MAX_KEY];
    char last_bind_cmd[Q2PX_CFG_MAX_VALUE];
    char last_fallback_cmd[Q2PX_CFG_MAX_VALUE];
} tally_t;

static bool tally_cb(const q2px_cfg_record_t *rec, void *ud)
{
    tally_t *t = ud;
    switch (rec->type) {
    case Q2PX_CFG_REC_SET:
        t->sets++;
        snprintf(t->last_set_name, sizeof(t->last_set_name), "%s", rec->key);
        snprintf(t->last_set_value, sizeof(t->last_set_value), "%s", rec->value);
        break;
    case Q2PX_CFG_REC_BIND:
        t->binds++;
        snprintf(t->last_bind_key, sizeof(t->last_bind_key), "%s", rec->key);
        snprintf(t->last_bind_cmd, sizeof(t->last_bind_cmd), "%s", rec->value);
        break;
    case Q2PX_CFG_REC_UNBIND:      t->unbinds++;   break;
    case Q2PX_CFG_REC_FALLBACK_BIND:
        t->fallbacks++;
        snprintf(t->last_fallback_cmd, sizeof(t->last_fallback_cmd), "%s",
                 rec->value);
        break;
    case Q2PX_CFG_REC_ALIAS:       t->aliases++;   break;
    case Q2PX_CFG_REC_EXEC:        t->execs++;     break;
    default:                       t->others++;    break;
    }
    return true;
}

static void test_parser(void)
{
    printf("[inert parser]\n");

    const char *cfg =
        "// a comment\r\n"
        "set cl_run \"1\"\r\n"
        "seta name \"player\"\n"
        "   set   spaced   \"value\"   \n"
        "bind w \"+forward\"\n"
        "bind MOUSE1 \"+attack; wait; -attack\"\n"
        "unbind t\n"
        "alias myalias \"echo hi; echo there\"\n"
        "exec alias.sln\n"
        "set a 1; set b 2\n"
        "q2prox_bind_fallback F5 \"say \\qgg\\q\"\n";

    tally_t t;
    memset(&t, 0, sizeof(t));
    int n = Q2PROX_CfgParseInert(cfg, strlen(cfg), tally_cb, &t);
    check(n > 0, "parser returns a record count");
    check_int(t.sets, 5, "set/seta statements including the semicolon pair");
    check_int(t.binds, 2, "bind statements");
    check_int(t.unbinds, 1, "unbind statement");
    check_int(t.aliases, 1, "alias observed but never copied");
    check_int(t.execs, 1, "exec observed but never followed");
    check_int(t.fallbacks, 1, "fallback bind statement");
    check_str(t.last_fallback_cmd, "say \"gg\"",
              "fallback command is unescaped on read");

    /* A semicolon INSIDE quotes must not split the command. */
    const char *quoted = "bind x \"+attack; wait; -attack\"\n";
    memset(&t, 0, sizeof(t));
    Q2PROX_CfgParseInert(quoted, strlen(quoted), tally_cb, &t);
    check_int(t.binds, 1, "quoted semicolons do not split the statement");
    check_str(t.last_bind_cmd, "+attack; wait; -attack",
              "quoted command body survives intact");

    /* Later duplicate wins is a property of the store, proven separately;
     * the parser must simply emit both in order. */
    const char *dupes = "set x \"1\"\nset x \"2\"\n";
    memset(&t, 0, sizeof(t));
    Q2PROX_CfgParseInert(dupes, strlen(dupes), tally_cb, &t);
    check_int(t.sets, 2, "duplicate sets are both emitted");
    check_str(t.last_set_value, "2", "the later duplicate is emitted last");

    /* Binary input is rejected outright, never guessed at. */
    const char bin[] = { 'a', 'b', 0, 'c', 'd' };
    check_int(Q2PROX_CfgParseInert(bin, sizeof(bin), tally_cb, &t), -1,
              "binary input is rejected");

    /* Empty and comment-only inputs are valid and produce nothing. */
    memset(&t, 0, sizeof(t));
    const char *only_comments = "// nothing here\n// and here\n";
    check_int(Q2PROX_CfgParseInert(only_comments, strlen(only_comments),
                                   tally_cb, &t), 0,
              "comment-only input yields no records");
}

static void test_scope_repair(void)
{
    printf("[byte-preserving scope repair]\n");
    static const char *const wrong[] = {
        "gl_shader_prewarm",
        "gl_shader_prewarm_avfx",
        "cl_q2prox_spark_dlight",
        "gl_celshading",
        "gl_glowmap_intensity",
        "gl_polyblend",
    };
    const char *input =
        "// keep this exact comment\r\n"
        "set local_keep \"a  b\"\r\n"
        "set gl_shader_prewarm \"0\"\r\n"
        "  seta GL_SHADER_PREWARM_AVFX \"0\"\n"
        "set cl_q2prox_spark_dlight \"1\"\r\n"
        "set gl_celshading \"1\"\r\n"
        "set gl_glowmap_intensity \"0.25\"\r\n"
        "set gl_polyblend \"0\"\r\n"
        "set untouched \"quoted; bytes\"\r\n"
        "set gl_polyblend \"0\"; set mixed_keep \"1\"\r\n";
    const char *want =
        "// keep this exact comment\r\n"
        "set local_keep \"a  b\"\r\n"
        "set untouched \"quoted; bytes\"\r\n"
        "set gl_polyblend \"0\"; set mixed_keep \"1\"\r\n";
    int removed = -1;
    size_t need = Q2PROX_CfgStripExactSetLines(
        input, strlen(input), wrong, sizeof(wrong) / sizeof(wrong[0]),
        NULL, 0, &removed);
    check(need != SIZE_MAX, "scope repair accepts text input");
    check_int(removed, 6, "scope repair removes all six reviewed wrong-scope lines");
    char *out = malloc(need + 1);
    check(out != NULL, "scope repair output allocation");
    if (out) {
        int removed_again = -1;
        Q2PROX_CfgStripExactSetLines(
            input, strlen(input), wrong, sizeof(wrong) / sizeof(wrong[0]),
            out, need + 1, &removed_again);
        check_str(out, want, "comments, quoting, order and EOL bytes survive exactly");
        char *out2 = malloc(need + 1);
        check(out2 != NULL, "scope repair second output allocation");
        if (out2) {
            int second_removed = -1;
            size_t second = Q2PROX_CfgStripExactSetLines(
                out, need, wrong, sizeof(wrong) / sizeof(wrong[0]),
                out2, need + 1, &second_removed);
            check_int((int)second, (int)need, "second repair is byte-length identical");
            check_int(second_removed, 0, "second repair is a zero-change pass");
            check(!memcmp(out, out2, need + 1),
                  "second repair is byte-identical");
            free(out2);
        }
        free(out);
    }
    {
        const char binary[] = { 's', 'e', 't', ' ', 'x', 0, '1' };
        check(Q2PROX_CfgStripExactSetLines(binary, sizeof(binary),
                  wrong, sizeof(wrong) / sizeof(wrong[0]),
                  NULL, 0, NULL) == SIZE_MAX,
              "scope repair rejects binary input without rewriting it");
    }
}

/* ------------------------------------------------------------------ */
/* Key/value store + planner                                           */
/* ------------------------------------------------------------------ */

static void test_store_and_planner(void)
{
    printf("[store + planner]\n");

    q2px_cfg_kvlist_t l;
    Q2PROX_CfgKvInit(&l);
    Q2PROX_CfgKvSet(&l, "b", "1");
    Q2PROX_CfgKvSet(&l, "a", "2");
    Q2PROX_CfgKvSet(&l, "B", "3");     /* case-insensitive overwrite */
    check_int(l.count, 2, "case-insensitive name match, later wins");
    check_str(Q2PROX_CfgKvFind(&l, "b"), "3", "later value wins");
    Q2PROX_CfgKvSortByName(&l);
    check_str(l.items[0].name, "a", "sorted by name");
    check(Q2PROX_CfgKvRemove(&l, "a"), "remove returns true when present");
    check(!Q2PROX_CfgKvRemove(&l, "a"), "remove returns false when absent");
    Q2PROX_CfgKvFree(&l);

    /* Automatic migration is fill-only: exact records already present in a
     * Q2PRO-X target are immutable, while genuinely absent names may be
     * appended. */
    q2px_cfg_kvlist_t existing, incoming;
    Q2PROX_CfgKvInit(&existing);
    Q2PROX_CfgKvInit(&incoming);
    Q2PROX_CfgKvSet(&existing, "F1", "cvar_browser_toggle");
    Q2PROX_CfgKvSet(&incoming, "F1", "time");
    Q2PROX_CfgKvSet(&incoming, "F8", "serverbrowser_toggle");
    Q2PROX_CfgKvMergeMissing(&existing, &incoming);
    check_str(Q2PROX_CfgKvFind(&existing, "F1"), "cvar_browser_toggle",
              "existing target bind is never overwritten");
    check_str(Q2PROX_CfgKvFind(&existing, "F8"), "serverbrowser_toggle",
              "automatic migration may add an absent bind");
    Q2PROX_CfgKvFree(&incoming);
    Q2PROX_CfgKvFree(&existing);

    q2px_cfg_candidate_t c;
    q2px_cfg_source_t src;

    memset(&c, 0, sizeof(c));
    c.name = "cl_run";
    c.existing_target_value = "0";
    c.provenance_value = "1";
    c.live_value = "1";
    c.default_value = "1";
    check_str(Q2PROX_CfgPlanValue(&c, false, &src), "0",
              "existing managed value wins automatic migration");
    check_int(src, Q2PX_CFG_SRC_EXISTING_TARGET, "source is the existing target");
    check_str(Q2PROX_CfgPlanValue(&c, true, &src), "0",
              "manual migration also preserves an existing managed value");
    check_int(src, Q2PX_CFG_SRC_EXISTING_TARGET,
              "manual migration source remains the existing target");

    memset(&c, 0, sizeof(c));
    c.name = "cl_run";
    c.live_value = "1";
    c.default_value = "0";
    check_str(Q2PROX_CfgPlanValue(&c, true, &src), "1",
              "manual migration uses live only for an absent target record");
    check_int(src, Q2PX_CFG_SRC_LIVE,
              "absent manual migration source is live");

    memset(&c, 0, sizeof(c));
    c.name = "cl_run";
    c.provenance_value = "0";
    c.live_value = "0";
    c.default_value = "1";
    check_str(Q2PROX_CfgPlanValue(&c, false, &src), "0",
              "provenance wins when the target has no record");
    check_int(src, Q2PX_CFG_SRC_PROVENANCE, "source is provenance");

    memset(&c, 0, sizeof(c));
    c.name = "cl_run";
    c.default_value = "1";
    check_str(Q2PROX_CfgPlanValue(&c, false, &src), "1",
              "registered default is used only when nothing else has a value");
    check_int(src, Q2PX_CFG_SRC_DEFAULT, "source is the registered default");
}

/* ------------------------------------------------------------------ */
/* Rendering + candidate validation                                    */
/* ------------------------------------------------------------------ */

static void test_render_and_validate(void)
{
    printf("[render + validate]\n");

    q2px_cfg_kvlist_t cvars, binds;
    Q2PROX_CfgKvInit(&cvars);
    Q2PROX_CfgKvInit(&binds);
    Q2PROX_CfgKvSet(&cvars, "cl_run", "1");
    Q2PROX_CfgKvSet(&cvars, Q2PX_CFG_VERSION_CVAR, Q2PX_CFG_SCHEMA_COMPLETE_STRING);
    Q2PROX_CfgKvSet(&binds, "F5", "say \"gg\"");
    Q2PROX_CfgKvSortByName(&cvars);

    q2px_cfg_render_t r = { "Q2PRO-X global settings", &cvars, &binds };
    size_t need = Q2PROX_CfgRenderTarget(&r, NULL, 0);
    char *text = malloc(need + 2);
    Q2PROX_CfgRenderTarget(&r, text, need + 2);

    check(strstr(text, Q2PX_CFG_GENERATED_MARK) != NULL,
          "rendered candidate carries the generated-by header");
    check(strstr(text, "set cl_run \"1\"") != NULL, "cvar line rendered");
    check(strstr(text, Q2PX_CFG_FALLBACK_BIND_CMD " F5") != NULL,
          "bind is rendered as a fallback record");
    check(strstr(text, "\nbind ") == NULL,
          "no bare bind statement anywhere in a managed target");
    check(strstr(text, "alias ") == NULL, "no alias in a managed target");
    check(strstr(text, "exec ") == NULL, "no exec in a managed target");

    const char *why = NULL;
    check(Q2PROX_CfgValidateCandidate(text, strlen(text),
                                      Q2PX_CFG_VERSION_CVAR, &why),
          "rendered candidate validates");

    /* Validation must REJECT each forbidden shape. */
    const char *with_bind =
        "// generated by Q2PRO-X\nset cl_q2prox_cfg_version \"1.53\"\nbind x \"+attack\"\n";
    check(!Q2PROX_CfgValidateCandidate(with_bind, strlen(with_bind),
                                       Q2PX_CFG_VERSION_CVAR, &why),
          "a bare bind is rejected");
    const char *with_alias =
        "// generated by Q2PRO-X\nset cl_q2prox_cfg_version \"1.53\"\nalias a \"echo\"\n";
    check(!Q2PROX_CfgValidateCandidate(with_alias, strlen(with_alias),
                                       Q2PX_CFG_VERSION_CVAR, &why),
          "an alias is rejected");
    const char *with_exec =
        "// generated by Q2PRO-X\nset cl_q2prox_cfg_version \"1.53\"\nexec evil.cfg\n";
    check(!Q2PROX_CfgValidateCandidate(with_exec, strlen(with_exec),
                                       Q2PX_CFG_VERSION_CVAR, &why),
          "an exec is rejected");
    const char *no_marker =
        "// generated by Q2PRO-X\nset cl_run \"1\"\n";
    check(!Q2PROX_CfgValidateCandidate(no_marker, strlen(no_marker),
                                       Q2PX_CFG_VERSION_CVAR, &why),
          "a candidate without its marker is rejected");
    const char *no_header = "set cl_q2prox_cfg_version \"1.53\"\n";
    check(!Q2PROX_CfgValidateCandidate(no_header, strlen(no_header),
                                       Q2PX_CFG_VERSION_CVAR, &why),
          "a candidate without the header is rejected");

    /* B6: fail CLOSED.  An allowlist of three forbidden verbs let `unbind`,
     * `quit`, `game` and every other command through read-back validation. */
    static const char *forbidden[] = {
        "unbind x", "quit", "game rogue", "vid_restart",
        "totally_unknown_command 1", "connect 1.2.3.4", NULL
    };
    for (int i = 0; forbidden[i]; i++) {
        char buf[512];
        snprintf(buf, sizeof(buf),
                 "// generated by Q2PRO-X\nset cl_q2prox_cfg_version \"1.53\"\n%s\n",
                 forbidden[i]);
        check(!Q2PROX_CfgValidateCandidate(buf, strlen(buf),
                                           Q2PX_CFG_VERSION_CVAR, &why),
              forbidden[i]);
    }
    /* ...while the two permitted record kinds still validate. */
    const char *permitted =
        "// generated by Q2PRO-X\n"
        "set cl_q2prox_cfg_version \"1.53\"\n"
        "q2prox_cfg_set cl_x \"a\\qb\"\n"
        "q2prox_bind_fallback F5 \"say hi\"\n";
    check(Q2PROX_CfgValidateCandidate(permitted, strlen(permitted),
                                      Q2PX_CFG_VERSION_CVAR, &why),
          "set / escaped-set / fallback-bind records validate");

    /* The FINAL later-wins marker value decides, not the name's presence. */
    const char *stale_dup =
        "// generated by Q2PRO-X\n"
        "set cl_q2prox_cfg_version \"1.53\"\n"
        "set cl_q2prox_cfg_version \"1.2\"\n";
    check(!Q2PROX_CfgValidateCandidate(stale_dup, strlen(stale_dup),
                                       Q2PX_CFG_VERSION_CVAR, &why),
          "a correct marker followed by an old duplicate is rejected");
    const char *malformed_dup =
        "// generated by Q2PRO-X\n"
        "set cl_q2prox_cfg_version \"1.53\"\n"
        "set cl_q2prox_cfg_version \"junk\"\n";
    check(!Q2PROX_CfgValidateCandidate(malformed_dup, strlen(malformed_dup),
                                       Q2PX_CFG_VERSION_CVAR, &why),
          "a correct marker followed by a malformed duplicate is rejected");
    const char *future_ok =
        "// generated by Q2PRO-X\nset cl_q2prox_cfg_version \"1.54\"\n";
    check(Q2PROX_CfgValidateCandidate(future_ok, strlen(future_ok),
                                      Q2PX_CFG_VERSION_CVAR, &why),
          "a preserved future marker validates and is not downgraded");

    free(text);
    Q2PROX_CfgKvFree(&cvars);
    Q2PROX_CfgKvFree(&binds);
}

/* ------------------------------------------------------------------ */
/* Transaction cases (real files under the scratch root)               */
/* ------------------------------------------------------------------ */

static char *build_candidate(const char *marker_name, const char *header,
                             const char *extra_name, const char *extra_value)
{
    q2px_cfg_kvlist_t cvars, binds;
    Q2PROX_CfgKvInit(&cvars);
    Q2PROX_CfgKvInit(&binds);
    const char *marker_value = !strcmp(marker_name, Q2PX_CFG_LOCAL_VERSION_CVAR)
                             ? Q2PX_CFG_LOCAL_SCHEMA_STRING
                             : Q2PX_CFG_SCHEMA_COMPLETE_STRING;
    Q2PROX_CfgKvSet(&cvars, marker_name, marker_value);
    if (extra_name)
        Q2PROX_CfgKvSet(&cvars, extra_name, extra_value);
    Q2PROX_CfgKvSortByName(&cvars);

    q2px_cfg_render_t r = { header, &cvars, &binds };
    size_t need = Q2PROX_CfgRenderTarget(&r, NULL, 0);
    char *text = malloc(need + 2);
    Q2PROX_CfgRenderTarget(&r, text, need + 2);
    Q2PROX_CfgKvFree(&cvars);
    Q2PROX_CfgKvFree(&binds);
    return text;
}

static const char *LEGACY_SRC    = "q2config.cfg";
static const char *LEGACY_BACKUP =
    "q2pro-x/backups/legacy/q2config.pre-legacy-migration.cfg";
static const char *GLOBAL_TARGET = "q2pro-x/q2pro-x.cfg";
static const char *GLOBAL_TEMP   = "q2pro-x/q2pro-x.cfg.tmp";
static const char *LOCAL_TARGET  = "q2pro-x/q2pro-x.local.cfg";
static const char *LOCAL_TEMP    = "q2pro-x/q2pro-x.local.cfg.tmp";

static const char *LEGACY_TEXT =
    "// generated by Q2PRO-X, do not modify\n"
    "bind w \"+forward\"\n"
    "seta cl_run \"1\"\n"
    "seta name \"slonik\"\n";

static void txn_setup(store_t *st, const char *root, const char *case_name,
                      fault_t fault)
{
    memset(st, 0, sizeof(*st));
    snprintf(st->root, sizeof(st->root), "%s/%s", root, case_name);
    st->fault = fault;
    st->legacy_source = LEGACY_SRC;
    st->legacy_backup = LEGACY_BACKUP;
    st->temp_path = GLOBAL_TEMP;
    write_rel(st, LEGACY_SRC, LEGACY_TEXT);
}

static q2px_cfg_txn_result_t txn_run(store_t *st, const char *target,
                                     const char *temp, const char *marker,
                                     const char *header, bool readonly,
                                     q2px_cfg_txn_report_t *report)
{
    q2px_cfg_storage_t s;
    store_init(&s, st);

    char *text = build_candidate(marker, header, "cl_run", "1");
    q2px_cfg_txn_t txn;
    memset(&txn, 0, sizeof(txn));
    txn.target_path        = target;
    txn.temp_path          = temp;
    txn.legacy_source_path = LEGACY_SRC;
    txn.legacy_backup_path = LEGACY_BACKUP;
    txn.marker_name        = marker;
    txn.candidate_text     = text;
    txn.candidate_len      = strlen(text);
    txn.readonly           = readonly;

    q2px_cfg_txn_result_t res = Q2PROX_CfgCommitTarget(&s, &txn, report);
    free(text);
    return res;
}

static void test_transaction(const char *root)
{
    q2px_cfg_txn_report_t rep;
    store_t st;

    printf("[transaction]\n");

    /* --- success -------------------------------------------------- */
    txn_setup(&st, root, "success", FAULT_NONE);
    check_int(txn_run(&st, GLOBAL_TARGET, GLOBAL_TEMP, Q2PX_CFG_VERSION_CVAR,
                      "Q2PRO-X global settings", false, &rep),
              Q2PX_CFG_TXN_OK, "successful commit");
    check(rep.target_replaced, "target was replaced");
    check(rep.marker_may_advance, "marker may advance after a validated commit");
    check(rep.backup_created, "exact pre-migration backup created");
    {
        char want[Q2PX_CFG_SHA256_HEX];
        Q2PROX_CfgSha256Hex(LEGACY_TEXT, strlen(LEGACY_TEXT), want);
        check_int((int)rep.backup_bytes, (int)strlen(LEGACY_TEXT),
                  "the created backup's byte count is reported");
        check_str(rep.backup_sha256, want,
                  "the created backup's hash is reported");
    }
    check(exists_rel(&st, GLOBAL_TARGET), "target exists");
    check(exists_rel(&st, LEGACY_BACKUP), "backup exists");
    check(!exists_rel(&st, GLOBAL_TEMP), "temp candidate is gone after replace");
    {
        size_t n = 0;
        char *bak = slurp_rel(&st, LEGACY_BACKUP, &n);
        check(bak && n == strlen(LEGACY_TEXT) && !memcmp(bak, LEGACY_TEXT, n),
              "backup is an EXACT byte copy of the legacy source");
        free(bak);
        char *tgt = slurp_rel(&st, GLOBAL_TARGET, NULL);
        check(tgt && !Q2PROX_CfgTargetNeedsMigration(tgt, strlen(tgt),
                                                     Q2PX_CFG_VERSION_CVAR),
              "committed target carries the 1.53 marker");
        free(tgt);
    }

    /* --- idempotence + non-overwriting backup --------------------- */
    write_rel(&st, LEGACY_SRC, "// generated by Q2PRO-X\nseta cl_run \"0\"\n");
    check_int(txn_run(&st, GLOBAL_TARGET, GLOBAL_TEMP, Q2PX_CFG_VERSION_CVAR,
                      "Q2PRO-X global settings", false, &rep),
              Q2PX_CFG_TXN_OK, "second commit still succeeds");
    check(rep.backup_already_present, "existing preimage is kept, not replaced");
    check(!rep.backup_created, "no second backup is created");
    {
        /* TZ 13: the existing preimage must be VERIFIED and its hash
         * REPORTED, so "kept it" is evidence and not a claim.  The source has
         * changed since, so the reported hash must still describe the ORIGINAL
         * preimage bytes. */
        char want[Q2PX_CFG_SHA256_HEX];
        Q2PROX_CfgSha256Hex(LEGACY_TEXT, strlen(LEGACY_TEXT), want);
        check_int((int)rep.backup_bytes, (int)strlen(LEGACY_TEXT),
                  "the kept backup's byte count is reported");
        check_str(rep.backup_sha256, want,
                  "the kept backup's hash is reported and matches the preimage");
    }
    {
        size_t n = 0;
        char *bak = slurp_rel(&st, LEGACY_BACKUP, &n);
        check(bak && n == strlen(LEGACY_TEXT) && !memcmp(bak, LEGACY_TEXT, n),
              "the original preimage bytes are untouched");
        free(bak);
    }

    /* --- read-only barrier ---------------------------------------- */
    txn_setup(&st, root, "readonly", FAULT_NONE);
    check_int(txn_run(&st, GLOBAL_TARGET, GLOBAL_TEMP, Q2PX_CFG_VERSION_CVAR,
                      "Q2PRO-X global settings", true, &rep),
              Q2PX_CFG_TXN_READONLY_BLOCKED, "readonly blocks the transaction");
    check(!rep.marker_may_advance, "readonly never advances a marker");
    check(!rep.backup_created, "readonly creates no backup");
    check(!exists_rel(&st, GLOBAL_TARGET), "readonly creates no target");
    check(!exists_rel(&st, GLOBAL_TEMP), "readonly creates no temp file");
    check(!exists_rel(&st, LEGACY_BACKUP), "readonly creates no backup file");
    check_int(st.n_write, 0, "readonly performs no write at all");
    check_int(st.n_replace, 0, "readonly performs no replace");

    /* --- every independent failure stage -------------------------- */
    struct { fault_t fault; q2px_cfg_txn_result_t want; const char *name; }
    stages[] = {
        { FAULT_READ_LEGACY_SOURCE, Q2PX_CFG_TXN_BACKUP_FAILED,
          "legacy source read failure" },
        { FAULT_WRITE_BACKUP,       Q2PX_CFG_TXN_BACKUP_FAILED,
          "backup write failure" },
        { FAULT_WRITE_TEMP,         Q2PX_CFG_TXN_TEMP_FAILED,
          "temp candidate write failure" },
        { FAULT_READ_TEMP_BACK,     Q2PX_CFG_TXN_TEMP_FAILED,
          "temp read-back failure" },
        { FAULT_REPLACE,            Q2PX_CFG_TXN_REPLACE_FAILED,
          "atomic replace failure" },
    };
    for (size_t i = 0; i < sizeof(stages) / sizeof(stages[0]); i++) {
        char case_name[64];
        snprintf(case_name, sizeof(case_name), "fault%zu", i);
        txn_setup(&st, root, case_name, stages[i].fault);
        /* Seed an OLD target so we can prove it survives. */
        write_rel(&st, GLOBAL_TARGET,
                  "// generated by Q2PRO-X\nset cl_q2prox_cfg_version \"1.51\"\n");

        q2px_cfg_txn_result_t res =
            txn_run(&st, GLOBAL_TARGET, GLOBAL_TEMP, Q2PX_CFG_VERSION_CVAR,
                    "Q2PRO-X global settings", false, &rep);
        check_int(res, stages[i].want, stages[i].name);
        check(!rep.marker_may_advance, "failed stage never advances the marker");

        char *tgt = slurp_rel(&st, GLOBAL_TARGET, NULL);
        check(tgt && Q2PROX_CfgMarkerCodeInText(tgt, strlen(tgt),
                                                Q2PX_CFG_VERSION_CVAR) == 151,
              "old target survives the failed stage unchanged");
        free(tgt);

        size_t n = 0;
        char *src = slurp_rel(&st, LEGACY_SRC, &n);
        check(src && n == strlen(LEGACY_TEXT) && !memcmp(src, LEGACY_TEXT, n),
              "legacy source is never modified by migration");
        free(src);
    }

    /* --- candidate validation failure ----------------------------- */
    {
        txn_setup(&st, root, "badcandidate", FAULT_NONE);
        q2px_cfg_storage_t s;
        store_init(&s, &st);
        const char *bad = "// generated by Q2PRO-X\nbind x \"+attack\"\n";
        q2px_cfg_txn_t txn;
        memset(&txn, 0, sizeof(txn));
        txn.target_path        = GLOBAL_TARGET;
        txn.temp_path          = GLOBAL_TEMP;
        txn.legacy_source_path = LEGACY_SRC;
        txn.legacy_backup_path = LEGACY_BACKUP;
        txn.marker_name        = Q2PX_CFG_VERSION_CVAR;
        txn.candidate_text     = bad;
        txn.candidate_len      = strlen(bad);
        check_int(Q2PROX_CfgCommitTarget(&s, &txn, &rep),
                  Q2PX_CFG_TXN_VALIDATE_FAILED,
                  "a forbidden candidate is rejected before replace");
        check(!rep.marker_may_advance, "rejected candidate advances no marker");
        check(!exists_rel(&st, GLOBAL_TARGET), "rejected candidate writes no target");
        check(!exists_rel(&st, GLOBAL_TEMP), "rejected temp candidate is removed");
    }

    /* --- per-target independence: global ok + local failing -------- */
    {
        txn_setup(&st, root, "independence", FAULT_NONE);
        check_int(txn_run(&st, GLOBAL_TARGET, GLOBAL_TEMP, Q2PX_CFG_VERSION_CVAR,
                          "Q2PRO-X global settings", false, &rep),
                  Q2PX_CFG_TXN_OK, "global target commits");
        check(rep.marker_may_advance, "global marker may advance");

        st.temp_path = LOCAL_TEMP;
        st.fault = FAULT_WRITE_TEMP;
        check_int(txn_run(&st, LOCAL_TARGET, LOCAL_TEMP,
                          Q2PX_CFG_LOCAL_VERSION_CVAR,
                          "Q2PRO-X base-local settings", false, &rep),
                  Q2PX_CFG_TXN_TEMP_FAILED, "local target fails independently");
        check(!rep.marker_may_advance, "failed local marker does not advance");
        check(!exists_rel(&st, LOCAL_TARGET), "failed local target is not created");

        char *tgt = slurp_rel(&st, GLOBAL_TARGET, NULL);
        check(tgt && Q2PROX_CfgMarkerCodeInText(tgt, strlen(tgt),
                                                Q2PX_CFG_VERSION_CVAR)
                     == Q2PX_CFG_SCHEMA_COMPLETE_CODE,
              "a failed local write never hides the successful global commit");
        free(tgt);

        /* ...and the reverse. */
        txn_setup(&st, root, "independence2", FAULT_WRITE_TEMP);
        check_int(txn_run(&st, GLOBAL_TARGET, GLOBAL_TEMP, Q2PX_CFG_VERSION_CVAR,
                          "Q2PRO-X global settings", false, &rep),
                  Q2PX_CFG_TXN_TEMP_FAILED, "global target fails");
        st.fault = FAULT_NONE;
        st.temp_path = LOCAL_TEMP;
        check_int(txn_run(&st, LOCAL_TARGET, LOCAL_TEMP,
                          Q2PX_CFG_LOCAL_VERSION_CVAR,
                          "Q2PRO-X base-local settings", false, &rep),
                  Q2PX_CFG_TXN_OK, "local target still commits on its own");
        check(!exists_rel(&st, GLOBAL_TARGET),
              "a failed global write leaves no global target");
    }

    /* --- baseq2 -> mod A -> mod B -> baseq2, no process latch ------ */
    {
        static const char *targets[] = {
            "q2pro-x/q2pro-x.local.cfg",          /* baseq2 base-local  */
            "modA/q2pro-x/q2pro-x.cfg",           /* mod A local        */
            "modB/q2pro-x/q2pro-x.cfg",           /* mod B local        */
            "q2pro-x/q2pro-x.local.cfg",          /* back to baseq2     */
        };
        static const char *temps[] = {
            "q2pro-x/q2pro-x.local.cfg.tmp",
            "modA/q2pro-x/q2pro-x.cfg.tmp",
            "modB/q2pro-x/q2pro-x.cfg.tmp",
            "q2pro-x/q2pro-x.local.cfg.tmp",
        };
        txn_setup(&st, root, "modsequence", FAULT_NONE);

        char *first_baseq2 = NULL;
        for (int i = 0; i < 4; i++) {
            st.temp_path = temps[i];

            char *existing = slurp_rel(&st, targets[i], NULL);
            bool needed = !existing
                       || Q2PROX_CfgTargetNeedsMigration(existing, strlen(existing),
                                                         Q2PX_CFG_LOCAL_VERSION_CVAR);
            free(existing);

            if (i < 3) {
                check(needed, "each target still needs its own one-time migration");
            } else {
                check(!needed,
                      "returning to baseq2 does NOT trigger a second migration");
                break;
            }

            check_int(txn_run(&st, targets[i], temps[i],
                              Q2PX_CFG_LOCAL_VERSION_CVAR,
                              "Q2PRO-X local settings", false, &rep),
                      Q2PX_CFG_TXN_OK, "per-target commit succeeds");
            check(rep.marker_may_advance, "per-target marker may advance");

            if (i == 0)
                first_baseq2 = slurp_rel(&st, targets[0], NULL);
        }

        /* Mod B must not be blocked by anything mod A did. */
        char *a = slurp_rel(&st, targets[1], NULL);
        char *b = slurp_rel(&st, targets[2], NULL);
        check(a && Q2PROX_CfgMarkerCodeInText(a, strlen(a),
                                              Q2PX_CFG_LOCAL_VERSION_CVAR)
                   == Q2PX_CFG_LOCAL_SCHEMA_CODE,
              "mod A migrated independently");
        check(b && Q2PROX_CfgMarkerCodeInText(b, strlen(b),
                                              Q2PX_CFG_LOCAL_VERSION_CVAR)
                   == Q2PX_CFG_LOCAL_SCHEMA_CODE,
              "mod B migrated independently (no process-once latch)");
        free(a);
        free(b);

        /* Idempotence: re-running the same commit is byte-stable. */
        st.temp_path = temps[0];
        check_int(txn_run(&st, targets[0], temps[0],
                          Q2PX_CFG_LOCAL_VERSION_CVAR,
                          "Q2PRO-X local settings", false, &rep),
                  Q2PX_CFG_TXN_OK, "repeat commit succeeds");
        char *again = slurp_rel(&st, targets[0], NULL);
        check(first_baseq2 && again && !strcmp(first_baseq2, again),
              "a repeated migration is byte-stable");
        free(first_baseq2);
        free(again);
    }

    /* --- fresh install: no legacy source at all -------------------- */
    {
        memset(&st, 0, sizeof(st));
        snprintf(st.root, sizeof(st.root), "%s/freshinstall", root);
        st.legacy_source = LEGACY_SRC;
        st.legacy_backup = LEGACY_BACKUP;
        st.temp_path = GLOBAL_TEMP;
        check_int(txn_run(&st, GLOBAL_TARGET, GLOBAL_TEMP, Q2PX_CFG_VERSION_CVAR,
                          "Q2PRO-X global settings", false, &rep),
                  Q2PX_CFG_TXN_OK, "a missing legacy source is valid");
        check(!rep.backup_created, "no backup is invented for a missing source");
        check(exists_rel(&st, GLOBAL_TARGET), "fresh target is created");
    }
}

/* ------------------------------------------------------------------ */
/* Sub-commands used by the Python fixture driver                      */
/* ------------------------------------------------------------------ */

static int cmd_parse(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("ERROR open %s\n", path);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0) {
        fclose(f);
        printf("ERROR size %s\n", path);
        return 2;
    }
    char *buf = malloc((size_t)size + 1);
    size_t got = size ? fread(buf, 1, (size_t)size, f) : 0;
    fclose(f);
    buf[got] = 0;

    tally_t t;
    memset(&t, 0, sizeof(t));
    int n = Q2PROX_CfgParseInert(buf, got, tally_cb, &t);
    free(buf);

    if (n < 0) {
        printf("REJECTED binary\n");
        return 1;
    }
    printf("OK records=%d sets=%d binds=%d unbinds=%d aliases=%d execs=%d "
           "fallbacks=%d others=%d\n",
           n, t.sets, t.binds, t.unbinds, t.aliases, t.execs,
           t.fallbacks, t.others);
    return 0;
}

/* Independent SHA-256 of a file, so the driver can cross-check the core's
 * implementation against hashlib rather than trusting its own output. */
static int cmd_sha256(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("ERROR open %s\n", path);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0) {
        fclose(f);
        return 2;
    }
    char *buf = malloc((size_t)size + 1);
    size_t got = size ? fread(buf, 1, (size_t)size, f) : 0;
    fclose(f);
    char h[Q2PX_CFG_SHA256_HEX];
    Q2PROX_CfgSha256Hex(buf, got, h);
    free(buf);
    printf("%s\n", h);
    return 0;
}

/* TSV: name, archived, restricted, cheat, custom, game, serverinfo,
 *      static_global, static_local */
static int cmd_classify_batch(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("ERROR open %s\n", path);
        return 2;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl)
            *nl = 0;
        if (!line[0] || line[0] == '#')
            continue;

        char name[Q2PX_CFG_MAX_KEY];
        int a = 1, r = 0, ch = 0, c = 0, g = 0, si = 0, sg = 0, sl = 0;
        char *tab = strchr(line, '\t');
        if (tab) {
            size_t n = (size_t)(tab - line);
            if (n >= sizeof(name))
                n = sizeof(name) - 1;
            memcpy(name, line, n);
            name[n] = 0;
            sscanf(tab + 1, "%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d",
                   &a, &r, &ch, &c, &g, &si, &sg, &sl);
        } else {
            snprintf(name, sizeof(name), "%.*s", (int)sizeof(name) - 1, line);
        }

        q2px_cfg_rule_t rule = Q2PX_CFG_RULE_NONE;
        const char *reason = NULL;
        q2px_cfg_varinfo_t v;
        memset(&v, 0, sizeof(v));
        v.name = name;
        v.archived = a != 0;
        v.restricted = r != 0;
        v.cheat = ch != 0;
        v.custom = c != 0;
        v.game = g != 0;
        v.serverinfo = si != 0;
        v.static_global = sg != 0;
        v.static_local = sl != 0;
        q2px_cfg_owner_t owner = Q2PROX_CfgClassify(&v, &rule, &reason);
        printf("%s\t%s\t%s\t%s\n", name, Q2PROX_CfgOwnerName(owner),
               Q2PROX_CfgRuleName(rule), reason ? reason : "");
    }
    fclose(f);
    return 0;
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "parse"))
        return cmd_parse(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "classify-batch"))
        return cmd_classify_batch(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "sha256"))
        return cmd_sha256(argv[2]);

    if (argc < 3 || strcmp(argv[1], "core")) {
        printf("usage: %s core <scratch-root> | parse <file> | "
               "classify-batch <tsv>\n", argv[0]);
        return 2;
    }

    test_classification();
    test_scope_without_archive();
    test_address_book_range();
    test_sha256();
    test_marker();
    test_escaping();
    test_parser();
    test_scope_repair();
    test_store_and_planner();
    test_render_and_validate();
    test_bind_layers();
    test_target_lifecycle();
    test_add_only_migration();
    test_transaction(argv[2]);

    printf("\nQ2PRO-X legacy migration core: %d asserted, %d failures\n",
           g_checks, g_failures);
    return g_failures ? 1 : 0;
}
