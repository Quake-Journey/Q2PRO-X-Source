/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * OpenTDM-X updater: package verification and extraction, PURE CORE.
 *
 * Engine-header-free on purpose: tests/test_otx_archive.c compiles this file
 * standalone (standard C + zlib only).  The downloaded archive is untrusted
 * input; OTX_ZipExtract rejects the whole archive on the first violation and
 * reports it in err.  On failure the caller deletes dest_dir: partial output
 * may exist, but it never leaves dest_dir.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* SHA-256                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t        state[8];
    uint64_t        length;     /* bytes hashed so far */
    unsigned char   block[64];
    size_t          used;       /* bytes pending in block */
} otx_sha256_t;

void OTX_Sha256Init(otx_sha256_t *s);
void OTX_Sha256Update(otx_sha256_t *s, const void *data, size_t size);
void OTX_Sha256Final(otx_sha256_t *s, unsigned char out[32]);
/* Lowercase hex, NUL-terminated. */
void OTX_Sha256Hex(const unsigned char d[32], char out[65]);
/* Hashes a whole file in 1 MiB chunks; out_size may be NULL. */
bool OTX_Sha256File(const char *path, char out_hex[65], int64_t *out_size);
/* The same, stopping (false, *cancelled set) as soon as *cancel is non-zero
 * between chunks; cancel and cancelled may be NULL. */
bool OTX_Sha256FileCancel(const char *path, char out_hex[65], int64_t *out_size,
                          const volatile long *cancel, bool *cancelled);

/* ------------------------------------------------------------------ */
/* Validated ZIP extraction                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    int64_t max_entry_size;     /* uncompressed bytes of one entry */
    int64_t max_total_size;     /* uncompressed bytes of all entries */
    int     max_entries;        /* central directory records, dirs included */
    const volatile long *cancel;    /* optional: non-zero stops the extraction
                                       between chunks with the error "cancelled" */
    void (*tick)(void *ctx);        /* optional: called once per data chunk */
    void *tick_ctx;
} otx_zip_limits_t;

/*
 * Optional manifest gate: called for every non-directory entry after the
 * archive structure has been validated and before any byte is written.
 * Return false (with a reason in err) to refuse the whole archive.
 */
typedef bool (*otx_zip_entry_cb)(void *ctx, const char *name, int64_t size,
                                 char *err, size_t errsize);

/*
 * Extracts zip_path into dest_dir (created if missing; its parent must
 * exist).  Only stored and deflated entries with portable ASCII names are
 * accepted; see otx_archive.c for the full rule set.  Existing files are
 * never overwritten.  Returns false with a precise message in err.
 */
bool OTX_ZipExtract(const char *zip_path, const char *dest_dir,
                    const otx_zip_limits_t *limits,
                    otx_zip_entry_cb cb, void *ctx,
                    char *err, size_t errsize);
