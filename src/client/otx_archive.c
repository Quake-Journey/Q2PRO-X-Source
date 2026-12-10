/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * OpenTDM-X updater: SHA-256 and validated ZIP extraction, PURE CORE.
 * See otx_archive.h for the contract.
 *
 * ZIP rules -- the first violation rejects the whole archive:
 *  - structure: the end record is found by a bounded backward search and
 *    must end the file exactly (comment included).  ZIP64 records and
 *    markers, multi-disk archives, encrypted entries and methods other than
 *    stored (0) and deflate (8) are refused.  Sizes come from the central
 *    directory only; each local header must repeat the central name and
 *    method, and every data range must lie before the central directory
 *    without overlapping another entry.
 *  - names: 1..240 bytes of 0x21..0x7e with '/' separators; no '\', ':' or
 *    other Windows-forbidden characters, no leading '/', no empty, '.' or
 *    '..' segment, no segment ending in '.', no reserved device stem (CON,
 *    AUX, COM1, ...), no case-insensitive duplicate, no file that another
 *    entry uses as a directory.
 *  - Unix-made entries must be regular files or directories (no symlinks,
 *    devices, fifos or sockets).
 *  - limits: entry count, per-entry and total uncompressed size, and a
 *    1000:1 ratio guard for entries above 1 MiB.
 *  - data: streamed through fixed buffers, never more bytes written than
 *    declared, exact size and CRC-32 checked; files are created exclusively.
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "otx_archive.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <zlib.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define otx_open_excl_(p)       _open((p), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE)
#define otx_write_(fd, b, n)    _write((fd), (b), (unsigned)(n))
#define otx_close_(fd)          _close(fd)
#define otx_mkdir_(p)           _mkdir(p)
#define otx_seek_(f, off)       _fseeki64((f), (off), SEEK_SET)
#define otx_seek_end_(f)        _fseeki64((f), 0, SEEK_END)
#define otx_tell_(f)            _ftelli64(f)
#else
#include <unistd.h>
#define otx_open_excl_(p)       open((p), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644)
#define otx_write_(fd, b, n)    write((fd), (b), (n))
#define otx_close_(fd)          close(fd)
#define otx_mkdir_(p)           mkdir((p), 0755)
#define otx_seek_(f, off)       fseeko((f), (off_t)(off), SEEK_SET)
#define otx_seek_end_(f)        fseeko((f), 0, SEEK_END)
#define otx_tell_(f)            ((int64_t)ftello(f))
#endif

/* ------------------------------------------------------------------ */
/* SHA-256 (FIPS 180-4)                                                */
/* ------------------------------------------------------------------ */

#define OTX_SHA_FILE_CHUNK  (1 << 20)

static const uint32_t otx_sha_k_[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#define OTX_ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void otx_sha256_block_(uint32_t st[8], const unsigned char *p)
{
    uint32_t w[64];

    for (int i = 0; i < 16; i++, p += 4)
        w[i] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = OTX_ROR32(w[i - 15], 7) ^ OTX_ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = OTX_ROR32(w[i - 2], 17) ^ OTX_ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    uint32_t e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (OTX_ROR32(e, 6) ^ OTX_ROR32(e, 11) ^ OTX_ROR32(e, 25)) +
                      ((e & f) ^ (~e & g)) + otx_sha_k_[i] + w[i];
        uint32_t t2 = (OTX_ROR32(a, 2) ^ OTX_ROR32(a, 13) ^ OTX_ROR32(a, 22)) +
                      ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

void OTX_Sha256Init(otx_sha256_t *s)
{
    static const uint32_t iv[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    memcpy(s->state, iv, sizeof(iv));
    s->length = 0;
    s->used = 0;
}

void OTX_Sha256Update(otx_sha256_t *s, const void *data, size_t size)
{
    const unsigned char *p = data;

    if (!size)
        return;
    s->length += size;
    if (s->used) {
        size_t n = 64 - s->used;
        if (n > size)
            n = size;
        memcpy(s->block + s->used, p, n);
        s->used += n;
        p += n;
        size -= n;
        if (s->used < 64)
            return;
        otx_sha256_block_(s->state, s->block);
        s->used = 0;
    }
    for (; size >= 64; p += 64, size -= 64)
        otx_sha256_block_(s->state, p);
    if (size) {
        memcpy(s->block, p, size);
        s->used = size;
    }
}

void OTX_Sha256Final(otx_sha256_t *s, unsigned char out[32])
{
    uint64_t bits = s->length * 8;

    s->block[s->used++] = 0x80;
    if (s->used > 56) {
        memset(s->block + s->used, 0, 64 - s->used);
        otx_sha256_block_(s->state, s->block);
        s->used = 0;
    }
    memset(s->block + s->used, 0, 56 - s->used);
    for (int i = 0; i < 8; i++)
        s->block[56 + i] = (unsigned char)(bits >> (56 - 8 * i));
    otx_sha256_block_(s->state, s->block);

    for (int i = 0; i < 8; i++) {
        out[i * 4 + 0] = (unsigned char)(s->state[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(s->state[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(s->state[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(s->state[i]);
    }
    memset(s, 0, sizeof(*s));
}

void OTX_Sha256Hex(const unsigned char d[32], char out[65])
{
    static const char hex[] = "0123456789abcdef";

    for (int i = 0; i < 32; i++) {
        out[i * 2 + 0] = hex[d[i] >> 4];
        out[i * 2 + 1] = hex[d[i] & 15];
    }
    out[64] = 0;
}

static bool otx_cancelled(const volatile long *flag)
{
    return flag && __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

bool OTX_Sha256File(const char *path, char out_hex[65], int64_t *out_size)
{
    return OTX_Sha256FileCancel(path, out_hex, out_size, NULL, NULL);
}

bool OTX_Sha256FileCancel(const char *path, char out_hex[65], int64_t *out_size,
                          const volatile long *cancel, bool *cancelled)
{
    if (cancelled)
        *cancelled = false;
    out_hex[0] = 0;
    if (out_size)
        *out_size = 0;

    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    unsigned char *buf = malloc(OTX_SHA_FILE_CHUNK);
    if (!buf) {
        fclose(f);
        return false;
    }

    otx_sha256_t s;
    int64_t total = 0;
    size_t n;
    OTX_Sha256Init(&s);
    bool stop = false;
    while (!(stop = otx_cancelled(cancel)) && (n = fread(buf, 1, OTX_SHA_FILE_CHUNK, f)) > 0) {
        OTX_Sha256Update(&s, buf, n);
        total += (int64_t)n;
    }
    if (stop && cancelled)
        *cancelled = true;
    bool ok = !stop && !ferror(f);
    free(buf);
    fclose(f);
    if (!ok)
        return false;

    unsigned char d[32];
    OTX_Sha256Final(&s, d);
    OTX_Sha256Hex(d, out_hex);
    if (out_size)
        *out_size = total;
    return true;
}

/* ------------------------------------------------------------------ */
/* ZIP reader state and helpers                                        */
/* ------------------------------------------------------------------ */

#define OTX_ZIP_NAME_MAX        240
#define OTX_ZIP_EOCD_SIZE       22
#define OTX_ZIP_CDH_SIZE        46
#define OTX_ZIP_LFH_SIZE        30
#define OTX_ZIP_COMMENT_MAX     65535
#define OTX_ZIP_CD_MAX          (16 << 20)      /* central directory bytes */
#define OTX_ZIP_BUF             (64 << 10)      /* inflate in/out buffers */
#define OTX_ZIP_RATIO_FLOOR     (1 << 20)       /* ratio guard applies above */
#define OTX_ZIP_RATIO_MAX       1000
#define OTX_ZIP_PATH_MAX        1024
#define OTX_ZIP_SHOW_MAX        96              /* name bytes quoted in errors */

#define OTX_ZIP_SIG_LFH         0x04034b50
#define OTX_ZIP_SIG_CDH         0x02014b50
#define OTX_ZIP_SIG_EOCD        0x06054b50
#define OTX_ZIP_SIG_Z64_LOC     0x07064b50

#define OTX_ZIP_FLAG_ENCRYPTED  0x0001
#define OTX_ZIP_FLAG_STRONG     0x0040
#define OTX_ZIP_FLAG_MASKED     0x2000

typedef struct {
    char        name[OTX_ZIP_NAME_MAX + 1];
    uint16_t    name_len;
    uint16_t    key_len;        /* name_len without a directory's trailing '/' */
    uint16_t    method;
    bool        dir;
    uint32_t    crc;
    uint32_t    csize;
    uint32_t    usize;
    uint32_t    local;          /* local header offset */
    int64_t     data;           /* first data byte, from the local header */
} otx_zip_entry_t;

typedef struct {
    FILE           *f;
    int64_t         size;
    char           *err;
    size_t          errsize;
    bool            failed;
    const volatile long *cancel;
    void          (*tick)(void *ctx);
    void           *tick_ctx;
} otx_zip_t;

static bool otx_fail_(otx_zip_t *z, const char *fmt, ...)
{
    if (!z->failed && z->err && z->errsize) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(z->err, z->errsize, fmt, ap);
        va_end(ap);
        z->err[z->errsize - 1] = 0;
    }
    z->failed = true;
    return false;
}

static unsigned otx_rd16_(const unsigned char *p)
{
    return p[0] | (unsigned)p[1] << 8;
}

static uint32_t otx_rd32_(const unsigned char *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Decimal without relying on the CRT's 64-bit printf support. */
static const char *otx_i64_(char buf[24], int64_t v)
{
    char tmp[24];
    int n = 0;
    uint64_t u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;

    do {
        tmp[n++] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    int o = 0;
    if (v < 0)
        buf[o++] = '-';
    while (n)
        buf[o++] = tmp[--n];
    buf[o] = 0;
    return buf;
}

/* Printable, bounded copy of an untrusted name for error messages. */
static const char *otx_show_(char out[OTX_ZIP_SHOW_MAX + 4], const char *name, size_t len)
{
    size_t n = len > OTX_ZIP_SHOW_MAX ? OTX_ZIP_SHOW_MAX : len;

    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        out[i] = (c >= 0x20 && c <= 0x7e && c != '"') ? (char)c : '?';
    }
    if (n < len) {
        memcpy(out + n, "...", 4);
        return out;
    }
    out[n] = 0;
    return out;
}

static char otx_lower_(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

static bool otx_read_at_(otx_zip_t *z, int64_t off, void *buf, size_t len, const char *what)
{
    if (off < 0 || off > z->size || (int64_t)len > z->size - off)
        return otx_fail_(z, "%s lies outside the file", what);
    if (otx_seek_(z->f, off) || fread(buf, 1, len, z->f) != len)
        return otx_fail_(z, "read error in %s", what);
    return true;
}

/* ------------------------------------------------------------------ */
/* Entry names                                                         */
/* ------------------------------------------------------------------ */

/* Stem = segment up to its first '.', so "aux.txt" and "con.tar.gz" count. */
static bool otx_reserved_stem_(const char *seg, size_t len)
{
    static const char *const names[] = {
        "con", "prn", "aux", "nul", "conin$", "conout$", "clock$", NULL
    };
    char stem[8];
    size_t n = 0;

    while (n < len && seg[n] != '.')
        n++;
    if (!n || n >= sizeof(stem))
        return false;
    for (size_t i = 0; i < n; i++)
        stem[i] = otx_lower_(seg[i]);
    stem[n] = 0;
    for (int i = 0; names[i]; i++) {
        if (!strcmp(stem, names[i]))
            return true;
    }
    return n == 4 && (!memcmp(stem, "com", 3) || !memcmp(stem, "lpt", 3)) &&
           stem[3] >= '0' && stem[3] <= '9';
}

/* NULL when the raw central name is acceptable, otherwise the reason. */
static const char *otx_name_problem_(const char *name, size_t len, bool *dir)
{
    if (!len)
        return "empty name";
    if (len > OTX_ZIP_NAME_MAX)
        return "name longer than 240 bytes";
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == ' ')
            return "space in name";
        if (c < 0x21 || c > 0x7e)
            return "byte outside printable ASCII in name";
        if (c == '\\')
            return "backslash in name";
        if (c == ':')
            return "':' in name (drive or alternate data stream)";
        if (strchr("<>\"|?*", c))
            return "character forbidden on Windows in name";
    }
    if (name[0] == '/')
        return "absolute path (leading '/')";

    *dir = name[len - 1] == '/';
    size_t end = *dir ? len - 1 : len;
    for (size_t s = 0; s <= end;) {
        size_t e = s;
        while (e < end && name[e] != '/')
            e++;
        size_t n = e - s;
        if (!n)
            return "empty path segment";
        if (n == 1 && name[s] == '.')
            return "'.' path segment";
        if (n == 2 && name[s] == '.' && name[s + 1] == '.')
            return "'..' path segment";
        if (name[e - 1] == '.')
            return "path segment ends with '.'";
        if (otx_reserved_stem_(name + s, n))
            return "reserved Windows device name";
        s = e + 1;
    }
    return NULL;
}

static int otx_key_cmp_(const char *a, size_t alen, const char *b, size_t blen)
{
    size_t n = alen < blen ? alen : blen;

    for (size_t i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)otx_lower_(a[i]);
        unsigned char cb = (unsigned char)otx_lower_(b[i]);
        if (ca != cb)
            return ca < cb ? -1 : 1;
    }
    return alen < blen ? -1 : alen > blen;
}

static int otx_entry_key_order_(const void *pa, const void *pb)
{
    const otx_zip_entry_t *a = *(const otx_zip_entry_t *const *)pa;
    const otx_zip_entry_t *b = *(const otx_zip_entry_t *const *)pb;

    return otx_key_cmp_(a->name, a->key_len, b->name, b->key_len);
}

static int otx_entry_offset_order_(const void *pa, const void *pb)
{
    const otx_zip_entry_t *a = *(const otx_zip_entry_t *const *)pa;
    const otx_zip_entry_t *b = *(const otx_zip_entry_t *const *)pb;

    return a->local < b->local ? -1 : a->local > b->local;
}

static const otx_zip_entry_t *otx_find_key_(otx_zip_entry_t *const *sorted, int count,
                                            const char *key, size_t len)
{
    int lo = 0, hi = count - 1;

    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        int c = otx_key_cmp_(key, len, sorted[mid]->name, sorted[mid]->key_len);
        if (!c)
            return sorted[mid];
        if (c < 0)
            hi = mid - 1;
        else
            lo = mid + 1;
    }
    return NULL;
}

/* Case-insensitive duplicates, and files that another entry needs as a directory. */
static bool otx_zip_check_names_(otx_zip_t *z, otx_zip_entry_t *const *sorted, int count)
{
    char a[OTX_ZIP_SHOW_MAX + 4], b[OTX_ZIP_SHOW_MAX + 4];

    for (int i = 1; i < count; i++) {
        const otx_zip_entry_t *p = sorted[i - 1], *q = sorted[i];
        if (!otx_key_cmp_(p->name, p->key_len, q->name, q->key_len))
            return otx_fail_(z, "entries \"%s\" and \"%s\" collide (case-insensitive duplicate)",
                             otx_show_(a, p->name, p->name_len), otx_show_(b, q->name, q->name_len));
    }
    for (int i = 0; i < count; i++) {
        const otx_zip_entry_t *e = sorted[i];
        for (size_t k = 1; k < e->key_len; k++) {
            if (e->name[k] != '/')
                continue;
            const otx_zip_entry_t *parent = otx_find_key_(sorted, count, e->name, k);
            if (parent && !parent->dir)
                return otx_fail_(z, "entry \"%s\" needs directory \"%s\", which is a file entry",
                                 otx_show_(a, e->name, e->name_len),
                                 otx_show_(b, parent->name, parent->name_len));
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Structure: end record and central directory                         */
/* ------------------------------------------------------------------ */

static bool otx_zip_find_end_(otx_zip_t *z, int64_t *eocd, unsigned char rec[OTX_ZIP_EOCD_SIZE])
{
    char num[24];

    if (z->size < OTX_ZIP_EOCD_SIZE)
        return otx_fail_(z, "file too small to be a ZIP archive (%s bytes)", otx_i64_(num, z->size));

    int64_t span = z->size < OTX_ZIP_EOCD_SIZE + OTX_ZIP_COMMENT_MAX ?
                   z->size : OTX_ZIP_EOCD_SIZE + OTX_ZIP_COMMENT_MAX;
    unsigned char *buf = malloc((size_t)span);
    if (!buf)
        return otx_fail_(z, "out of memory");
    if (!otx_read_at_(z, z->size - span, buf, (size_t)span, "archive tail")) {
        free(buf);
        return false;
    }

    /* The record nearest the end whose comment reaches EOF exactly. */
    int64_t found = -1;
    bool stray = false;
    for (int64_t i = span - OTX_ZIP_EOCD_SIZE; i >= 0; i--) {
        if (otx_rd32_(buf + i) != OTX_ZIP_SIG_EOCD)
            continue;
        if (i + OTX_ZIP_EOCD_SIZE + (int64_t)otx_rd16_(buf + i + 20) == span) {
            found = i;
            break;
        }
        stray = true;
    }
    if (found >= 0)
        memcpy(rec, buf + found, OTX_ZIP_EOCD_SIZE);
    free(buf);

    if (found < 0) {
        if (stray)
            return otx_fail_(z, "end of central directory record does not end the file "
                             "(trailing bytes or wrong comment length)");
        return otx_fail_(z, "end of central directory record not found (truncated or not a ZIP archive)");
    }
    *eocd = z->size - span + found;
    return true;
}

/* Walks a central extra field; rejects ZIP64 blocks and malformed layouts. */
static const char *otx_extra_problem_(const unsigned char *x, size_t len)
{
    while (len) {
        if (len < 4)
            return "malformed extra field";
        unsigned id = otx_rd16_(x), n = otx_rd16_(x + 2);
        if (n > len - 4)
            return "malformed extra field";
        if (id == 0x0001)
            return "ZIP64 extra field";
        x += 4 + n;
        len -= 4 + n;
    }
    return NULL;
}

/* One central record -> entry; enforces every per-entry rule. */
static bool otx_zip_parse_entry_(otx_zip_t *z, const otx_zip_limits_t *limits, unsigned index,
                                 const unsigned char *h, otx_zip_entry_t *e, int64_t *total)
{
    char show[OTX_ZIP_SHOW_MAX + 4], num[24];
    unsigned made_by = otx_rd16_(h + 4), flags = otx_rd16_(h + 8), method = otx_rd16_(h + 10);
    unsigned name_len = otx_rd16_(h + 28), extra_len = otx_rd16_(h + 30), disk = otx_rd16_(h + 34);
    uint32_t csize = otx_rd32_(h + 20), usize = otx_rd32_(h + 24);
    uint32_t attr = otx_rd32_(h + 38), local = otx_rd32_(h + 42);
    const char *name = (const char *)h + OTX_ZIP_CDH_SIZE;
    const char *why;
    bool dir = false;

    otx_show_(show, name, name_len);
    if (csize == 0xFFFFFFFF || usize == 0xFFFFFFFF || local == 0xFFFFFFFF || disk == 0xFFFF)
        return otx_fail_(z, "entry %u \"%s\": ZIP64 size/offset marker", index, show);
    if ((why = otx_extra_problem_(h + OTX_ZIP_CDH_SIZE + name_len, extra_len)))
        return otx_fail_(z, "entry %u \"%s\": %s", index, show, why);
    if (disk)
        return otx_fail_(z, "entry %u \"%s\": starts on disk %u (multi-disk archive)", index, show, disk);
    if (flags & (OTX_ZIP_FLAG_ENCRYPTED | OTX_ZIP_FLAG_STRONG | OTX_ZIP_FLAG_MASKED))
        return otx_fail_(z, "entry %u \"%s\": encrypted entry (flags 0x%04x)", index, show, flags);
    if (method != 0 && method != 8)
        return otx_fail_(z, "entry %u \"%s\": unsupported compression method %u", index, show, method);
    if ((why = otx_name_problem_(name, name_len, &dir)))
        return otx_fail_(z, "entry %u \"%s\": %s", index, show, why);
    if (dir && usize)
        return otx_fail_(z, "entry %u \"%s\": directory entry with %lu bytes of data",
                         index, show, (unsigned long)usize);
    if (method == 0 && csize != usize)
        return otx_fail_(z, "entry %u \"%s\": stored entry sizes differ (%lu compressed, %lu uncompressed)",
                         index, show, (unsigned long)csize, (unsigned long)usize);

    /* Unix (3) and OS X (19) hosts keep st_mode in the upper 16 bits; type 0 = not recorded. */
    unsigned host = made_by >> 8;
    if (host == 3 || host == 19) {
        unsigned type = (attr >> 16) & 0170000;
        if (type == 0120000)
            return otx_fail_(z, "entry %u \"%s\": symbolic link", index, show);
        if (type && type != 0100000 && type != 0040000)
            return otx_fail_(z, "entry %u \"%s\": special file (Unix mode %06o)", index, show,
                             (attr >> 16) & 0177777);
        if (type == 0040000 && !dir)
            return otx_fail_(z, "entry %u \"%s\": Unix directory mode on a file entry", index, show);
    }

    if ((int64_t)usize > limits->max_entry_size)
        return otx_fail_(z, "entry %u \"%s\": %lu bytes exceeds the per-entry limit of %s bytes",
                         index, show, (unsigned long)usize, otx_i64_(num, limits->max_entry_size));
    *total += usize;
    if (*total > limits->max_total_size)
        return otx_fail_(z, "entry %u \"%s\": archive expands past the total limit of %s bytes",
                         index, show, otx_i64_(num, limits->max_total_size));
    if (usize > OTX_ZIP_RATIO_FLOOR && (uint64_t)usize > (uint64_t)csize * OTX_ZIP_RATIO_MAX)
        return otx_fail_(z, "entry %u \"%s\": compression ratio above %d:1 (%lu -> %lu bytes)",
                         index, show, OTX_ZIP_RATIO_MAX, (unsigned long)csize, (unsigned long)usize);

    memcpy(e->name, name, name_len);
    e->name[name_len] = 0;
    e->name_len = (uint16_t)name_len;
    e->key_len = (uint16_t)(dir ? name_len - 1 : name_len);
    e->method = (uint16_t)method;
    e->dir = dir;
    e->crc = otx_rd32_(h + 16);
    e->csize = csize;
    e->usize = usize;
    e->local = local;
    e->data = -1;
    return true;
}

/* Local header must repeat the central name/method; data must end before the CD. */
static bool otx_zip_check_local_(otx_zip_t *z, otx_zip_entry_t *e, int64_t cd_off)
{
    char show[OTX_ZIP_SHOW_MAX + 4], name[OTX_ZIP_NAME_MAX];
    unsigned char h[OTX_ZIP_LFH_SIZE];

    otx_show_(show, e->name, e->name_len);
    if ((int64_t)e->local + OTX_ZIP_LFH_SIZE + e->name_len > cd_off)
        return otx_fail_(z, "entry \"%s\": local header lies outside the data area", show);
    if (!otx_read_at_(z, e->local, h, sizeof(h), "local header"))
        return false;
    if (otx_rd32_(h) != OTX_ZIP_SIG_LFH)
        return otx_fail_(z, "entry \"%s\": bad local header signature", show);
    if (otx_rd16_(h + 6) & (OTX_ZIP_FLAG_ENCRYPTED | OTX_ZIP_FLAG_STRONG))
        return otx_fail_(z, "entry \"%s\": local header marks the entry encrypted", show);
    if (otx_rd16_(h + 8) != e->method)
        return otx_fail_(z, "entry \"%s\": local header method %u differs from the central %u",
                         show, otx_rd16_(h + 8), (unsigned)e->method);
    unsigned name_len = otx_rd16_(h + 26), extra_len = otx_rd16_(h + 28);
    if (name_len != e->name_len)
        return otx_fail_(z, "entry \"%s\": local header name differs from the central name", show);
    if (!otx_read_at_(z, (int64_t)e->local + OTX_ZIP_LFH_SIZE, name, name_len, "local header name"))
        return false;
    if (memcmp(name, e->name, name_len))
        return otx_fail_(z, "entry \"%s\": local header name differs from the central name", show);

    e->data = (int64_t)e->local + OTX_ZIP_LFH_SIZE + name_len + extra_len;
    if (e->data + e->csize > cd_off)
        return otx_fail_(z, "entry \"%s\": data runs past the start of the central directory", show);
    return true;
}

static bool otx_zip_check_overlap_(otx_zip_t *z, otx_zip_entry_t **by_offset, int count)
{
    char a[OTX_ZIP_SHOW_MAX + 4], b[OTX_ZIP_SHOW_MAX + 4];

    qsort(by_offset, (size_t)count, sizeof(*by_offset), otx_entry_offset_order_);
    for (int i = 1; i < count; i++) {
        const otx_zip_entry_t *p = by_offset[i - 1], *q = by_offset[i];
        if ((int64_t)q->local < p->data + p->csize)
            return otx_fail_(z, "entries \"%s\" and \"%s\" overlap in the file",
                             otx_show_(a, p->name, p->name_len), otx_show_(b, q->name, q->name_len));
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Output                                                              */
/* ------------------------------------------------------------------ */

static bool otx_is_dir_(const char *path)
{
#ifdef _WIN32
    struct _stat64 st;
    return !_stat64(path, &st) && (st.st_mode & _S_IFMT) == _S_IFDIR;
#else
    struct stat st;
    return !lstat(path, &st) && S_ISDIR(st.st_mode);
#endif
}

static bool otx_make_dir_(otx_zip_t *z, const char *path)
{
    if (!otx_mkdir_(path))
        return true;
    int saved = errno;
    if (saved == EEXIST && otx_is_dir_(path))
        return true;
    return otx_fail_(z, "cannot create directory \"%s\": %s", path, strerror(saved));
}

/* Creates every directory of path below the first `root` bytes. */
static bool otx_make_parents_(otx_zip_t *z, char *path, size_t root)
{
    for (char *p = path + root + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = 0;
        bool ok = otx_make_dir_(z, path);
        *p = '/';
        if (!ok)
            return false;
    }
    return true;
}

static bool otx_write_all_(otx_zip_t *z, int fd, const unsigned char *p, size_t n, const char *show)
{
    while (n) {
        int w = (int)otx_write_(fd, p, n);
        if (w <= 0)
            return otx_fail_(z, "entry \"%s\": write failed: %s", show, strerror(errno));
        p += w;
        n -= (size_t)w;
    }
    return true;
}

/* Streams one entry into fd; never writes past usize; checks size and CRC. */
static bool otx_zip_copy_(otx_zip_t *z, const otx_zip_entry_t *e, int fd,
                          unsigned char *in, unsigned char *out)
{
    char show[OTX_ZIP_SHOW_MAX + 4], num[24];
    uLong crc = crc32(0L, Z_NULL, 0);
    uint64_t left = e->csize, written = 0;

    otx_show_(show, e->name, e->name_len);
    if (otx_seek_(z->f, e->data))
        return otx_fail_(z, "entry \"%s\": seek failed", show);

    if (e->method == 0) {
        while (left) {
            size_t n = left < OTX_ZIP_BUF ? (size_t)left : OTX_ZIP_BUF;
            if (z->tick)
                z->tick(z->tick_ctx);
            if (otx_cancelled(z->cancel))
                return otx_fail_(z, "cancelled");
            if (fread(in, 1, n, z->f) != n)
                return otx_fail_(z, "entry \"%s\": read error", show);
            crc = crc32(crc, in, (uInt)n);
            if (!otx_write_all_(z, fd, in, n, show))
                return false;
            left -= n;
            written += n;
        }
    } else {
        z_stream zs;
        int ret = Z_OK;
        bool ok = true;

        memset(&zs, 0, sizeof(zs));
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
            return otx_fail_(z, "entry \"%s\": inflate init failed", show);
        while (ok && ret != Z_STREAM_END) {
            if (z->tick)
                z->tick(z->tick_ctx);
            if (otx_cancelled(z->cancel)) {
                ok = otx_fail_(z, "cancelled");
                break;
            }
            if (!zs.avail_in && left) {
                size_t n = left < OTX_ZIP_BUF ? (size_t)left : OTX_ZIP_BUF;
                if (fread(in, 1, n, z->f) != n) {
                    ok = otx_fail_(z, "entry \"%s\": read error", show);
                    break;
                }
                zs.next_in = in;
                zs.avail_in = (uInt)n;
                left -= n;
            }
            uInt avail_before = zs.avail_in;
            zs.next_out = out;
            zs.avail_out = OTX_ZIP_BUF;
            ret = inflate(&zs, Z_NO_FLUSH);
            if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
                ok = otx_fail_(z, "entry \"%s\": corrupt deflate data (%s)", show,
                               zs.msg ? zs.msg : "zlib error");
                break;
            }
            size_t have = OTX_ZIP_BUF - zs.avail_out;
            if (have > e->usize - written) {
                ok = otx_fail_(z, "entry \"%s\": inflates to more than the declared %lu bytes",
                               show, (unsigned long)e->usize);
                break;
            }
            if (have) {
                crc = crc32(crc, out, (uInt)have);
                ok = otx_write_all_(z, fd, out, have, show);
                written += have;
            } else if (ret != Z_STREAM_END && zs.avail_in == avail_before) {
                ok = otx_fail_(z, avail_before ? "entry \"%s\": corrupt deflate data (no progress)" :
                               "entry \"%s\": deflate stream is truncated", show);
            }
        }
        if (ok && (zs.avail_in || left))
            ok = otx_fail_(z, "entry \"%s\": %s compressed bytes follow the end of the deflate stream",
                           show, otx_i64_(num, (int64_t)(zs.avail_in + left)));
        inflateEnd(&zs);
        if (!ok)
            return false;
    }

    if (written != e->usize)
        return otx_fail_(z, "entry \"%s\": produced %s bytes, the central directory declares %lu",
                         show, otx_i64_(num, (int64_t)written), (unsigned long)e->usize);
    if ((uint32_t)crc != e->crc)
        return otx_fail_(z, "entry \"%s\": CRC-32 mismatch (data %08lx, central directory %08lx)",
                         show, (unsigned long)crc, (unsigned long)e->crc);
    return true;
}

static bool otx_zip_extract_all_(otx_zip_t *z, const char *dest_dir,
                                 const otx_zip_entry_t *entries, int count)
{
    char path[OTX_ZIP_PATH_MAX], show[OTX_ZIP_SHOW_MAX + 4];
    size_t root = strlen(dest_dir);
    unsigned char *in, *out;
    bool ok = true;

    while (root > 1 && (dest_dir[root - 1] == '/' || dest_dir[root - 1] == '\\'))
        root--;
    if (!root || root + 1 + OTX_ZIP_NAME_MAX >= sizeof(path))
        return otx_fail_(z, "destination path is empty or too long");
    memcpy(path, dest_dir, root);
    path[root] = 0;
    if (!otx_make_dir_(z, path))
        return false;

    in = malloc(OTX_ZIP_BUF);
    out = malloc(OTX_ZIP_BUF);
    if (!in || !out) {
        free(in);
        free(out);
        return otx_fail_(z, "out of memory");
    }

    for (int i = 0; ok && i < count; i++) {
        const otx_zip_entry_t *e = &entries[i];
        path[root] = '/';
        memcpy(path + root + 1, e->name, e->key_len);
        path[root + 1 + e->key_len] = 0;

        ok = otx_make_parents_(z, path, root);
        if (!ok)
            break;
        if (e->dir) {
            ok = otx_make_dir_(z, path);
            continue;
        }
        int fd = otx_open_excl_(path);
        if (fd < 0) {
            ok = otx_fail_(z, "entry \"%s\": cannot create file: %s",
                           otx_show_(show, e->name, e->name_len), strerror(errno));
            break;
        }
        ok = otx_zip_copy_(z, e, fd, in, out);
        if (otx_close_(fd) && ok)
            ok = otx_fail_(z, "entry \"%s\": close failed: %s",
                           otx_show_(show, e->name, e->name_len), strerror(errno));
    }
    free(in);
    free(out);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Public entry point                                                  */
/* ------------------------------------------------------------------ */

static bool otx_zip_run_(otx_zip_t *z, const char *dest_dir, const otx_zip_limits_t *limits,
                         otx_zip_entry_cb cb, void *ctx)
{
    unsigned char rec[OTX_ZIP_EOCD_SIZE], loc[4];
    int64_t eocd;

    if (!otx_zip_find_end_(z, &eocd, rec))
        return false;

    unsigned disk = otx_rd16_(rec + 4), cd_disk = otx_rd16_(rec + 6);
    unsigned on_disk = otx_rd16_(rec + 8), count = otx_rd16_(rec + 10);
    uint32_t cd_size = otx_rd32_(rec + 12), cd_off = otx_rd32_(rec + 16);
    char num[24];

    if (disk == 0xFFFF || cd_disk == 0xFFFF || on_disk == 0xFFFF || count == 0xFFFF ||
        cd_size == 0xFFFFFFFF || cd_off == 0xFFFFFFFF)
        return otx_fail_(z, "ZIP64 archive (marker in the end of central directory record)");
    if (eocd >= 20) {
        if (!otx_read_at_(z, eocd - 20, loc, sizeof(loc), "ZIP64 locator slot"))
            return false;
        if (otx_rd32_(loc) == OTX_ZIP_SIG_Z64_LOC)
            return otx_fail_(z, "ZIP64 archive (end of central directory locator present)");
    }
    if (disk || cd_disk || on_disk != count)
        return otx_fail_(z, "multi-disk archive (disk %u, directory disk %u, %u of %u entries)",
                         disk, cd_disk, on_disk, count);
    if (!count)
        return otx_fail_(z, "archive has no entries");
    if ((int64_t)count > limits->max_entries)
        return otx_fail_(z, "too many entries (%u, limit %d)", count, limits->max_entries);
    if ((int64_t)cd_off + cd_size != eocd)
        return otx_fail_(z, "central directory (offset %lu, size %lu) does not end at the end record "
                         "(offset %s)", (unsigned long)cd_off, (unsigned long)cd_size, otx_i64_(num, eocd));
    if (cd_size > OTX_ZIP_CD_MAX)
        return otx_fail_(z, "central directory too large (%lu bytes)", (unsigned long)cd_size);
    if (cd_size < (uint32_t)count * OTX_ZIP_CDH_SIZE)
        return otx_fail_(z, "central directory too small for %u entries", count);

    unsigned char *cd = malloc(cd_size);
    otx_zip_entry_t *entries = calloc(count, sizeof(*entries));
    otx_zip_entry_t **order = calloc(count, sizeof(*order));
    bool ok = cd && entries && order;
    if (!ok)
        otx_fail_(z, "out of memory");
    else
        ok = otx_read_at_(z, cd_off, cd, cd_size, "central directory");

    /* Pass 1: every structural rule, before anything is written. */
    int64_t total = 0;
    uint32_t pos = 0;
    for (unsigned i = 0; ok && i < count; i++) {
        const unsigned char *h = cd + pos;
        if (cd_size - pos < OTX_ZIP_CDH_SIZE || otx_rd32_(h) != OTX_ZIP_SIG_CDH) {
            ok = otx_fail_(z, "central directory record %u is missing or damaged", i);
            break;
        }
        uint32_t len = OTX_ZIP_CDH_SIZE + otx_rd16_(h + 28) + otx_rd16_(h + 30) + otx_rd16_(h + 32);
        if (len > cd_size - pos) {
            ok = otx_fail_(z, "central directory record %u runs past the directory", i);
            break;
        }
        ok = otx_zip_parse_entry_(z, limits, i, h, &entries[i], &total);
        pos += len;
        order[i] = &entries[i];
    }
    if (ok && pos != cd_size)
        ok = otx_fail_(z, "%lu stray bytes after the last central directory record",
                       (unsigned long)(cd_size - pos));
    if (ok) {
        qsort(order, count, sizeof(*order), otx_entry_key_order_);
        ok = otx_zip_check_names_(z, order, (int)count);
    }
    for (unsigned i = 0; ok && i < count; i++)
        ok = otx_zip_check_local_(z, &entries[i], cd_off);
    if (ok)
        ok = otx_zip_check_overlap_(z, order, (int)count);

    /* Caller's manifest gate, still before the first write. */
    for (unsigned i = 0; ok && cb && i < count; i++) {
        char why[256], show[OTX_ZIP_SHOW_MAX + 4];
        if (entries[i].dir)
            continue;
        why[0] = 0;
        if (!cb(ctx, entries[i].name, entries[i].usize, why, sizeof(why))) {
            why[sizeof(why) - 1] = 0;
            ok = otx_fail_(z, "entry \"%s\" refused by the caller: %s",
                           otx_show_(show, entries[i].name, entries[i].name_len),
                           why[0] ? why : "not expected");
        }
    }

    /* Pass 2: write. */
    if (ok)
        ok = otx_zip_extract_all_(z, dest_dir, entries, (int)count);

    free(cd);
    free(entries);
    free(order);
    return ok;
}

bool OTX_ZipExtract(const char *zip_path, const char *dest_dir,
                    const otx_zip_limits_t *limits,
                    otx_zip_entry_cb cb, void *ctx,
                    char *err, size_t errsize)
{
    otx_zip_t z;

    memset(&z, 0, sizeof(z));
    z.err = err;
    z.errsize = errsize;
    z.cancel = limits ? limits->cancel : NULL;
    z.tick = limits ? limits->tick : NULL;
    z.tick_ctx = limits ? limits->tick_ctx : NULL;
    if (err && errsize)
        err[0] = 0;

    if (!zip_path || !dest_dir || !*dest_dir)
        return otx_fail_(&z, "missing archive or destination path");
    if (!limits || limits->max_entries <= 0 || limits->max_entry_size < 0 || limits->max_total_size < 0)
        return otx_fail_(&z, "invalid extraction limits");

    z.f = fopen(zip_path, "rb");
    if (!z.f)
        return otx_fail_(&z, "cannot open archive \"%s\": %s", zip_path, strerror(errno));

    bool ok;
    if (otx_seek_end_(z.f) || (z.size = otx_tell_(z.f)) < 0)
        ok = otx_fail_(&z, "cannot determine the archive size");
    else
        ok = otx_zip_run_(&z, dest_dir, limits, cb, ctx);
    fclose(z.f);
    return ok;
}
