/*
 * Standalone test for src/client/otx_archive.c, driven by
 * tools/check_otx_archive.py (which builds the fixtures).
 *
 *   test_otx_archive FIXTURE_DIR WORK_DIR CASE...
 *
 *   CASE  name|max_entries|max_entry_size|max_total_size|ok
 *         name|max_entries|max_entry_size|max_total_size|fail:<error substring>
 *         sha256|<file>|<expected hex>|<expected size>
 *
 * A zip case extracts FIXTURE_DIR/name.zip into WORK_DIR/name.  Optional
 * FIXTURE_DIR/name.allow (one name per line) installs the manifest callback,
 * which must then see every allowed name exactly once on success; optional
 * FIXTURE_DIR/name.expect ("<sha256> <size> <path>" per line) is verified
 * with OTX_Sha256File after a successful extraction.
 *
 * Prints one PASS/FAIL line per case and a RESULT line; exit 0 only if all pass.
 */

#include "../src/client/otx_archive.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ALLOW   64
#define LINE_MAX_   1024

static int passed, failed;

static void result(bool ok, const char *name, const char *fmt, ...)
{
    char detail[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    printf("%s %s: %s\n", ok ? "PASS" : "FAIL", name, detail);
    fflush(stdout);
    if (ok)
        passed++;
    else
        failed++;
}

static void strip_eol(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r'))
        s[--n] = 0;
}

/* ------------------------------------------------------------------ */
/* SHA-256 vectors                                                     */
/* ------------------------------------------------------------------ */

static void sha_hex(const void *data, size_t size, char hex[65])
{
    otx_sha256_t s;
    unsigned char d[32];

    OTX_Sha256Init(&s);
    OTX_Sha256Update(&s, data, size);
    OTX_Sha256Final(&s, d);
    OTX_Sha256Hex(d, hex);
}

static void sha_vector(const char *name, const char *text, const char *expect)
{
    char hex[65];

    sha_hex(text, strlen(text), hex);
    result(!strcmp(hex, expect), name, "%s", hex);
}

static void sha_vectors(void)
{
    static const char *const v448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    static const size_t chunks[] = { 1, 3, 63, 64, 65, 127, 128, 129, 1000, 4097, 65543 };
    static char block[65543];
    otx_sha256_t s;
    unsigned char d[32];
    char hex[65];

    sha_vector("sha256-empty", "",
               "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    sha_vector("sha256-abc", "abc",
               "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    sha_vector("sha256-448bit", v448,
               "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    /* 448-bit vector fed one byte at a time. */
    OTX_Sha256Init(&s);
    for (const char *p = v448; *p; p++)
        OTX_Sha256Update(&s, p, 1);
    OTX_Sha256Final(&s, d);
    OTX_Sha256Hex(d, hex);
    result(!strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"),
           "sha256-448bit-bytewise", "%s", hex);

    /* 1,000,000 x 'a' in uneven chunks. */
    memset(block, 'a', sizeof(block));
    size_t left = 1000000, k = 0, pieces = 0;
    OTX_Sha256Init(&s);
    while (left) {
        size_t n = chunks[k++ % (sizeof(chunks) / sizeof(*chunks))];
        if (n > left)
            n = left;
        OTX_Sha256Update(&s, block, n);
        left -= n;
        pieces++;
    }
    OTX_Sha256Final(&s, d);
    OTX_Sha256Hex(d, hex);
    result(!strcmp(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"),
           "sha256-million-a-streamed", "%s (%u uneven updates)", hex, (unsigned)pieces);

    int64_t size = -1;
    bool ok = OTX_Sha256File("this/file/does/not/exist.bin", hex, &size);
    result(!ok && hex[0] == 0 && size == 0, "sha256-file-missing", "returns %s", ok ? "true" : "false");
}

static void sha_file_case(const char *path, const char *expect, const char *size_text)
{
    char hex[65];
    int64_t size = -1;
    long long want = strtoll(size_text, NULL, 10);
    bool ok = OTX_Sha256File(path, hex, &size);

    result(ok && !strcmp(hex, expect) && size == want, "sha256-file",
           "%s, %lld bytes (expected %s, %lld bytes)", ok ? hex : "<read failed>",
           (long long)size, expect, want);
}

/* ------------------------------------------------------------------ */
/* ZIP cases                                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    int     count;
    int     calls;
    char    names[MAX_ALLOW][256];
    int     seen[MAX_ALLOW];
} allow_t;

static bool allow_cb(void *ctx, const char *name, int64_t size, char *err, size_t errsize)
{
    allow_t *a = ctx;

    (void)size;
    a->calls++;
    for (int i = 0; i < a->count; i++) {
        if (!strcmp(a->names[i], name)) {
            a->seen[i]++;
            return true;
        }
    }
    snprintf(err, errsize, "\"%s\" is not in the manifest", name);
    return false;
}

static bool load_allow(const char *path, allow_t *a)
{
    char line[LINE_MAX_];
    FILE *f = fopen(path, "r");

    memset(a, 0, sizeof(*a));
    if (!f)
        return false;
    while (fgets(line, sizeof(line), f) && a->count < MAX_ALLOW) {
        strip_eol(line);
        if (!line[0] || strlen(line) >= sizeof(a->names[0]))
            continue;
        strcpy(a->names[a->count++], line);
    }
    fclose(f);
    return true;
}

/* Verifies "<sha256> <size> <path>" lines against the extracted tree. */
static bool verify_expect(const char *expect_path, const char *dest, char *why, size_t whysize)
{
    char line[LINE_MAX_], hex[65], want[65], size_text[32], rel[512], path[1024];
    int files = 0;
    FILE *f = fopen(expect_path, "r");

    if (!f) {
        snprintf(why, whysize, "no expectation file");
        return true;
    }
    while (fgets(line, sizeof(line), f)) {
        strip_eol(line);
        if (!line[0])
            continue;
        if (sscanf(line, "%64s %31s %511s", want, size_text, rel) != 3) {
            snprintf(why, whysize, "bad expectation line \"%s\"", line);
            fclose(f);
            return false;
        }
        int64_t size = -1;
        snprintf(path, sizeof(path), "%s/%s", dest, rel);
        if (!OTX_Sha256File(path, hex, &size) || strcmp(hex, want) ||
            size != strtoll(size_text, NULL, 10)) {
            snprintf(why, whysize, "\"%s\" differs or is missing", rel);
            fclose(f);
            return false;
        }
        files++;
    }
    fclose(f);
    snprintf(why, whysize, "%d files match their SHA-256", files);
    return true;
}

static void zip_case(const char *fixtures, const char *work, char *spec)
{
    char *field[5];
    int n = 0;

    for (char *p = spec; n < 5; n++) {
        field[n] = p;
        if (n == 4)
            break;
        p = strchr(p, '|');
        if (!p) {
            result(false, spec, "malformed case");
            return;
        }
        *p++ = 0;
    }

    const char *name = field[0], *expect = field[4];
    otx_zip_limits_t limits;
    limits.max_entries = atoi(field[1]);
    limits.max_entry_size = strtoll(field[2], NULL, 10);
    limits.max_total_size = strtoll(field[3], NULL, 10);
    // "cancel*" cases: the caller's flag is already raised
    static volatile long cancel_now = 1;
    limits.cancel = !strncmp(name, "cancel", 6) ? &cancel_now : NULL;
    limits.tick = NULL;
    limits.tick_ctx = NULL;

    char zip[1024], dest[1024], aux[1024], err[512], why[512];
    snprintf(zip, sizeof(zip), "%s/%s.zip", fixtures, name);
    snprintf(dest, sizeof(dest), "%s/%s", work, name);

    allow_t *allow = calloc(1, sizeof(*allow));
    snprintf(aux, sizeof(aux), "%s/%s.allow", fixtures, name);
    bool use_cb = allow && load_allow(aux, allow);

    bool ok = OTX_ZipExtract(zip, dest, &limits, use_cb ? allow_cb : NULL, use_cb ? allow : NULL,
                             err, sizeof(err));

    if (!strcmp(expect, "ok")) {
        if (!ok) {
            result(false, name, "expected success, got: %s", err);
        } else if (use_cb && allow->calls != allow->count) {
            result(false, name, "callback ran %d times for %d manifest names", allow->calls, allow->count);
        } else {
            bool seen_all = true;
            for (int i = 0; use_cb && i < allow->count; i++)
                seen_all &= allow->seen[i] == 1;
            snprintf(aux, sizeof(aux), "%s/%s.expect", fixtures, name);
            if (!seen_all)
                result(false, name, "callback did not see every manifest name once");
            else if (!verify_expect(aux, dest, why, sizeof(why)))
                result(false, name, "%s", why);
            else
                result(true, name, "extracted; %s%s", why, use_cb ? "; callback saw every name once" : "");
        }
    } else if (!strncmp(expect, "fail:", 5)) {
        if (ok)
            result(false, name, "expected rejection containing \"%s\", but extraction succeeded", expect + 5);
        else if (!strstr(err, expect + 5))
            result(false, name, "rejected with \"%s\", expected \"%s\"", err, expect + 5);
        else
            result(true, name, "rejected: %s", err);
    } else {
        result(false, name, "unknown expectation \"%s\"", expect);
    }
    free(allow);
}

/* Argument checks that need no fixture. */
static void api_cases(const char *work)
{
    char err[256], dest[1024];
    otx_zip_limits_t limits = { 1 << 20, 1 << 20, 16, NULL, NULL, NULL };

    snprintf(dest, sizeof(dest), "%s/api-missing", work);
    bool ok = OTX_ZipExtract("this/archive/does/not/exist.zip", dest, &limits, NULL, NULL, err, sizeof(err));
    result(!ok && strstr(err, "cannot open archive"), "api-missing-archive", "%s", ok ? "succeeded" : err);

    ok = OTX_ZipExtract("this/archive/does/not/exist.zip", dest, NULL, NULL, NULL, err, sizeof(err));
    result(!ok && strstr(err, "invalid extraction limits"), "api-null-limits", "%s", ok ? "succeeded" : err);

    // a raised cancel flag stops hashing between chunks
    char path[1024], hex[65];
    static volatile long raised = 1, lowered = 0;
    bool cancelled = false;
    int64_t size = 0;
    snprintf(path, sizeof(path), "%s/api-hash.bin", work);
    FILE *f = fopen(path, "wb");
    for (int i = 0; f && i < 3 * 1024; i++)
        fwrite(path, 1, 1024 > sizeof(path) ? sizeof(path) : 1024, f);
    if (f)
        fclose(f);
    ok = OTX_Sha256FileCancel(path, hex, &size, &raised, &cancelled);
    result(!ok && cancelled, "api-hash-cancelled", "%s", ok ? "hashed despite the flag" : "stopped");
    ok = OTX_Sha256FileCancel(path, hex, &size, &lowered, &cancelled);
    result(ok && !cancelled && size == 3 * 1024 * 1024, "api-hash-not-cancelled", "%lld bytes", (long long)size);
    remove(path);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s FIXTURE_DIR WORK_DIR CASE...\n", argv[0]);
        return 2;
    }

    sha_vectors();
    api_cases(argv[2]);
    for (int i = 3; i < argc; i++) {
        if (!strncmp(argv[i], "sha256|", 7)) {
            char *path = argv[i] + 7, *hex = strchr(path, '|'), *size = hex ? strchr(hex + 1, '|') : NULL;
            if (!size) {
                result(false, argv[i], "malformed sha256 case");
                continue;
            }
            *hex++ = 0;
            *size++ = 0;
            sha_file_case(path, hex, size);
        } else {
            zip_case(argv[1], argv[2], argv[i]);
        }
    }

    printf("RESULT: %d passed, %d failed\n", passed, failed);
    return failed || !passed ? 1 : 0;
}
