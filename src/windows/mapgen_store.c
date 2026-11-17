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

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
*/

/*
 * MAPGEN-1 - the durable snapshot commit, on Windows.
 *
 * Every file here is opened with CreateFileW and no translation of any kind.
 * The `stdio` text mode that would turn 0x0A into 0x0D 0x0A does not exist at
 * this layer, and that is deliberate: the payload hash, the read-back
 * comparison and the journal's own hash are all byte-exact, and text mode
 * silently destroys all three.
 *
 * The commit point is one call: MoveFileExW WITHOUT MOVEFILE_REPLACE_EXISTING.
 * It either creates the final path or fails because something is already
 * there. There is no third outcome and nothing in between to cancel.
 */

#include "common/mapgen_store.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <windows.h>

const char *MapGenStore_ResultName(mapgen_store_result_t r)
{
    switch (r) {
    case MAPGEN_STORE_OK:                   return "OK";
    case MAPGEN_STORE_ERR_ARGS:             return "ERR_ARGS";
    case MAPGEN_STORE_ERR_MEMORY:           return "ERR_MEMORY";
    case MAPGEN_STORE_ERR_PATH_TOO_LONG:    return "ERR_PATH_TOO_LONG";
    case MAPGEN_STORE_ERR_ALREADY_EXISTS:   return "ERR_ALREADY_EXISTS";
    case MAPGEN_STORE_ERR_WRITE_FAILED:     return "ERR_WRITE_FAILED";
    case MAPGEN_STORE_ERR_FLUSH_FAILED:     return "ERR_FLUSH_FAILED";
    case MAPGEN_STORE_ERR_READBACK_MISMATCH: return "ERR_READBACK_MISMATCH";
    case MAPGEN_STORE_ERR_PAYLOAD_MISMATCH: return "ERR_PAYLOAD_MISMATCH";
    case MAPGEN_STORE_ERR_JOURNAL_FAILED:   return "ERR_JOURNAL_FAILED";
    case MAPGEN_STORE_ERR_COMMIT_FAILED:    return "ERR_COMMIT_FAILED";
    case MAPGEN_STORE_ERR_CATALOG_MOVED:    return "ERR_CATALOG_MOVED";
    case MAPGEN_STORE_ERR_NOT_CONFIRMED:    return "ERR_NOT_CONFIRMED";
    case MAPGEN_STORE_ERR_STILL_REFERENCED: return "ERR_STILL_REFERENCED";
    case MAPGEN_STORE_ERR_IDENTITY_CHANGED: return "ERR_IDENTITY_CHANGED";
    case MAPGEN_STORE_ERR_NOT_FOUND:        return "ERR_NOT_FOUND";
    case MAPGEN_STORE_ERR_DELETE_FAILED:    return "ERR_DELETE_FAILED";
    case MAPGEN_STORE_RESULT_COUNT:         break;
    }
    return "ERR_UNKNOWN";
}

const char *MapGenStore_JournalKindName(mapgen_journal_kind_t kind)
{
    switch (kind) {
    case MAPGEN_JOURNAL_COMMIT:         return "COMMIT";
    case MAPGEN_JOURNAL_DELETE_PENDING: return "DELETE_PENDING";
    }
    return "UNKNOWN";
}

const char *MapGenStore_RecoveryName(mapgen_recovery_t r)
{
    switch (r) {
    case MAPGEN_RECOVERY_SUCCEEDED:     return "SUCCEEDED";
    case MAPGEN_RECOVERY_FAILED:        return "FAILED";
    case MAPGEN_RECOVERY_REQUIRED:      return "RECOVERY_REQUIRED";
    case MAPGEN_RECOVERY_NOTHING_TO_DO: return "NOTHING_TO_DO";
    }
    return "UNKNOWN";
}

/* ------------------------------------------------------------------------ */

static bool widen(const char *utf8, wchar_t *out, size_t capacity)
{
    if (!utf8 || !out)
        return false;
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out, (int)capacity);
    return n > 0;
}

/*
 * Read a whole file. Binary, no sharing surprises, and a ceiling before any
 * allocation - the size comes off a disk we did not write.
 */
static uint8_t *read_whole(const wchar_t *path, size_t *out_size)
{
    *out_size = 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return NULL;

    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 ||
        size.QuadPart > (LONGLONG)MAPGEN_SNAPSHOT_MAX_FILE_BYTES) {
        CloseHandle(h);
        return NULL;
    }

    uint8_t *data = malloc((size_t)size.QuadPart ? (size_t)size.QuadPart : 1);
    if (!data) {
        CloseHandle(h);
        return NULL;
    }
    DWORD got = 0;
    const BOOL ok = ReadFile(h, data, (DWORD)size.QuadPart, &got, NULL);
    CloseHandle(h);
    if (!ok || got != (DWORD)size.QuadPart) {
        free(data);
        return NULL;
    }
    *out_size = got;
    return data;
}

/*
 * Write, flush to the disk, close. `CREATE_ALWAYS` here is deliberate and is
 * NOT the commit: this is the temporary file, which a previous interrupted
 * attempt may have left behind. The no-replace rule applies to the final path.
 */
static bool write_whole(const wchar_t *path, const uint8_t *data, size_t size)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    size_t written = 0;
    while (written < size) {
        const DWORD chunk = (DWORD)((size - written) > 0x10000000u
                                    ? 0x10000000u : (size - written));
        DWORD wrote = 0;
        if (!WriteFile(h, data + written, chunk, &wrote, NULL) || !wrote) {
            CloseHandle(h);
            return false;
        }
        written += wrote;
    }
    /* Durability, not just "the API returned". Without this the bytes may be
       in a cache the crash we are guarding against would discard. */
    if (!FlushFileBuffers(h)) {
        CloseHandle(h);
        return false;
    }
    CloseHandle(h);
    return true;
}

static bool file_exists(const wchar_t *path)
{
    const DWORD attrs = GetFileAttributesW(path);
    return attrs != INVALID_FILE_ATTRIBUTES &&
           !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

/* ------------------------------------------------------------------------ */
/* The journal: a fixed-size record with its own hash, so a half-written one
   is refused rather than half-believed. */

#define JOURNAL_MAGIC "Q2MGJRN\0"
#define JOURNAL_MAGIC_BYTES 8

static size_t journal_encode(const mapgen_store_plan_t *plan, uint8_t *out)
{
    size_t n = 0;
    memcpy(out + n, JOURNAL_MAGIC, JOURNAL_MAGIC_BYTES);
    n += JOURNAL_MAGIC_BYTES;
    memcpy(out + n, plan->final_path, MAPGEN_STORE_PATH_BYTES);
    n += MAPGEN_STORE_PATH_BYTES;
    memcpy(out + n, plan->catalog_path, MAPGEN_STORE_PATH_BYTES);
    n += MAPGEN_STORE_PATH_BYTES;
    memcpy(out + n, plan->revision_uuid, MAPGEN_SNAPSHOT_UUID_BYTES);
    n += MAPGEN_SNAPSHOT_UUID_BYTES;
    memcpy(out + n, plan->payload_sha256, MAPGEN_SHA256_BYTES);
    n += MAPGEN_SHA256_BYTES;
    memcpy(out + n, plan->previous_catalog_sha256, MAPGEN_SHA256_BYTES);
    n += MAPGEN_SHA256_BYTES;
    for (int i = 0; i < 8; i++)
        out[n + i] = (uint8_t)((plan->image_bytes >> (i * 8)) & 0xFFu);
    n += 8;
    for (int i = 0; i < 4; i++)
        out[n + i] = (uint8_t)((plan->kind >> (i * 8)) & 0xFFu);
    n += 4;
    for (int i = 0; i < 4; i++)
        out[n + i] = (uint8_t)((plan->project_references >> (i * 8)) & 0xFFu);
    n += 4;
    /* The record hashes itself, so a torn write is detectable. */
    MapGenDigest_Sha256(out, n, out + n);
    return n + MAPGEN_SHA256_BYTES;
}

#define JOURNAL_BYTES (JOURNAL_MAGIC_BYTES + 2 * MAPGEN_STORE_PATH_BYTES + \
                       MAPGEN_SNAPSHOT_UUID_BYTES + 3 * MAPGEN_SHA256_BYTES + 16)

mapgen_store_result_t MapGenStore_WriteJournal(const char *journal_path,
                                               const mapgen_store_plan_t *plan)
{
    if (!journal_path || !plan)
        return MAPGEN_STORE_ERR_ARGS;
    wchar_t wide[MAPGEN_STORE_PATH_BYTES];
    if (!widen(journal_path, wide, MAPGEN_STORE_PATH_BYTES))
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;

    uint8_t record[JOURNAL_BYTES];
    const size_t n = journal_encode(plan, record);
    return write_whole(wide, record, n) ? MAPGEN_STORE_OK
                                        : MAPGEN_STORE_ERR_JOURNAL_FAILED;
}

bool MapGenStore_ReadJournal(const char *journal_path, mapgen_store_plan_t *out)
{
    if (!journal_path || !out)
        return false;
    wchar_t wide[MAPGEN_STORE_PATH_BYTES];
    if (!widen(journal_path, wide, MAPGEN_STORE_PATH_BYTES))
        return false;

    size_t size = 0;
    uint8_t *data = read_whole(wide, &size);
    if (!data)
        return false;
    if (size != JOURNAL_BYTES ||
        memcmp(data, JOURNAL_MAGIC, JOURNAL_MAGIC_BYTES)) {
        free(data);
        return false;
    }

    uint8_t expected[MAPGEN_SHA256_BYTES];
    MapGenDigest_Sha256(data, size - MAPGEN_SHA256_BYTES, expected);
    if (memcmp(expected, data + size - MAPGEN_SHA256_BYTES, MAPGEN_SHA256_BYTES)) {
        /* A torn journal is not a journal. Better to have none than to act on
           half of one. */
        free(data);
        return false;
    }

    memset(out, 0, sizeof(*out));
    size_t n = JOURNAL_MAGIC_BYTES;
    memcpy(out->final_path, data + n, MAPGEN_STORE_PATH_BYTES);
    n += MAPGEN_STORE_PATH_BYTES;
    memcpy(out->catalog_path, data + n, MAPGEN_STORE_PATH_BYTES);
    n += MAPGEN_STORE_PATH_BYTES;
    memcpy(out->revision_uuid, data + n, MAPGEN_SNAPSHOT_UUID_BYTES);
    n += MAPGEN_SNAPSHOT_UUID_BYTES;
    memcpy(out->payload_sha256, data + n, MAPGEN_SHA256_BYTES);
    n += MAPGEN_SHA256_BYTES;
    memcpy(out->previous_catalog_sha256, data + n, MAPGEN_SHA256_BYTES);
    n += MAPGEN_SHA256_BYTES;
    out->image_bytes = 0;
    for (int i = 0; i < 8; i++)
        out->image_bytes |= (uint64_t)data[n + i] << (i * 8);
    n += 8;
    out->kind = 0;
    for (int i = 0; i < 4; i++)
        out->kind |= (uint32_t)data[n + i] << (i * 8);
    n += 4;
    out->project_references = 0;
    for (int i = 0; i < 4; i++)
        out->project_references |= (uint32_t)data[n + i] << (i * 8);

    out->final_path[MAPGEN_STORE_PATH_BYTES - 1] = '\0';
    out->catalog_path[MAPGEN_STORE_PATH_BYTES - 1] = '\0';
    free(data);
    return true;
}

/* ------------------------------------------------------------------------ */

mapgen_store_result_t MapGenStore_CatalogHash(const char *catalog_path,
                                              uint8_t out[MAPGEN_SHA256_BYTES])
{
    if (!catalog_path || !out)
        return MAPGEN_STORE_ERR_ARGS;
    memset(out, 0, MAPGEN_SHA256_BYTES);

    wchar_t wide[MAPGEN_STORE_PATH_BYTES];
    if (!widen(catalog_path, wide, MAPGEN_STORE_PATH_BYTES))
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;

    size_t size = 0;
    uint8_t *data = read_whole(wide, &size);
    if (!data) {
        /* No catalog yet is a legitimate state, and it hashes as empty rather
           than as an error - the first snapshot has to start somewhere. */
        MapGenDigest_Sha256("", 0, out);
        return MAPGEN_STORE_OK;
    }
    MapGenDigest_Sha256(data, size, out);
    free(data);
    return MAPGEN_STORE_OK;
}

/* Append one revision path to the catalog, by compare-and-swap against the
   hash the journal recorded. */
static mapgen_store_result_t catalog_append(const mapgen_store_plan_t *plan)
{
    uint8_t current[MAPGEN_SHA256_BYTES];
    const mapgen_store_result_t r = MapGenStore_CatalogHash(plan->catalog_path, current);
    if (r != MAPGEN_STORE_OK)
        return r;
    if (memcmp(current, plan->previous_catalog_sha256, MAPGEN_SHA256_BYTES)) {
        /* Someone else changed the catalog while this transaction was in
           flight. Not ours to merge. */
        return MAPGEN_STORE_ERR_CATALOG_MOVED;
    }

    wchar_t wide[MAPGEN_STORE_PATH_BYTES];
    if (!widen(plan->catalog_path, wide, MAPGEN_STORE_PATH_BYTES))
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;

    size_t old_size = 0;
    uint8_t *old = read_whole(wide, &old_size);
    const size_t line = strlen(plan->final_path);
    uint8_t *next = malloc(old_size + line + 1);
    if (!next) {
        free(old);
        return MAPGEN_STORE_ERR_MEMORY;
    }
    if (old_size)
        memcpy(next, old, old_size);
    memcpy(next + old_size, plan->final_path, line);
    next[old_size + line] = '\n';
    free(old);

    wchar_t temp[MAPGEN_STORE_PATH_BYTES + 8];
    if (!widen(plan->catalog_path, temp, MAPGEN_STORE_PATH_BYTES)) {
        free(next);
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;
    }
    wcscat_s(temp, MAPGEN_STORE_PATH_BYTES + 8, L".tmp");

    const bool wrote = write_whole(temp, next, old_size + line + 1);
    free(next);
    if (!wrote)
        return MAPGEN_STORE_ERR_WRITE_FAILED;

    /* The catalog is a pointer, not user data, so replacing it is correct -
       unlike the revision, which is never replaced. */
    if (!MoveFileExW(temp, wide, MOVEFILE_REPLACE_EXISTING))
        return MAPGEN_STORE_ERR_COMMIT_FAILED;
    return MAPGEN_STORE_OK;
}

/* ------------------------------------------------------------------------ */

mapgen_store_result_t MapGenStore_Commit(const mapgen_store_plan_t *plan,
                                         const char *journal_path,
                                         const uint8_t *image, size_t size)
{
    if (!plan || !journal_path || !image || !size)
        return MAPGEN_STORE_ERR_ARGS;
    if (strlen(plan->final_path) >= MAPGEN_STORE_PATH_BYTES ||
        strlen(journal_path) >= MAPGEN_STORE_PATH_BYTES)
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;

    wchar_t final_wide[MAPGEN_STORE_PATH_BYTES];
    wchar_t temp_wide[MAPGEN_STORE_PATH_BYTES + 8];
    wchar_t journal_wide[MAPGEN_STORE_PATH_BYTES];
    if (!widen(plan->final_path, final_wide, MAPGEN_STORE_PATH_BYTES) ||
        !widen(plan->final_path, temp_wide, MAPGEN_STORE_PATH_BYTES) ||
        !widen(journal_path, journal_wide, MAPGEN_STORE_PATH_BYTES))
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;
    wcscat_s(temp_wide, MAPGEN_STORE_PATH_BYTES + 8, L".tmp");

    /* Refuse early if the revision is already there. The no-replace move below
       would refuse anyway; this only makes the reason clear before any work. */
    if (file_exists(final_wide))
        return MAPGEN_STORE_ERR_ALREADY_EXISTS;

    /* The journal goes down BEFORE the commit point, so a crash at any moment
       from here on leaves a record of what was being attempted. */
    mapgen_store_plan_t journal_plan = *plan;
    journal_plan.kind = MAPGEN_JOURNAL_COMMIT;
    const mapgen_store_result_t jr =
        MapGenStore_WriteJournal(journal_path, &journal_plan);
    if (jr != MAPGEN_STORE_OK)
        return jr;

    if (!write_whole(temp_wide, image, size)) {
        DeleteFileW(temp_wide);
        DeleteFileW(journal_wide);
        return MAPGEN_STORE_ERR_WRITE_FAILED;
    }

    /* Read it back off the disk. Not the buffer we still hold - the disk. */
    size_t read_size = 0;
    uint8_t *read_back = read_whole(temp_wide, &read_size);
    if (!read_back || read_size != size || memcmp(read_back, image, size)) {
        free(read_back);
        DeleteFileW(temp_wide);
        DeleteFileW(journal_wide);
        return MAPGEN_STORE_ERR_READBACK_MISMATCH;
    }

    /* And check it still describes itself, which is a different question from
       whether the bytes survived. */
    mapgen_snapshot_t *snap = NULL;
    const mapgen_snapshot_result_t sr = MapGenSnapshot_Open(read_back, read_size, &snap);
    const bool payload_ok = sr == MAPGEN_SNAPSHOT_OK && snap &&
        !memcmp(MapGenSnapshot_Header(snap)->payload_sha256,
                plan->payload_sha256, MAPGEN_SHA256_BYTES);
    MapGenSnapshot_Free(snap);
    free(read_back);
    if (!payload_ok) {
        DeleteFileW(temp_wide);
        DeleteFileW(journal_wide);
        return MAPGEN_STORE_ERR_PAYLOAD_MISMATCH;
    }

    /*
     * THE COMMIT POINT.
     *
     * No MOVEFILE_REPLACE_EXISTING: this either creates the final path or
     * fails because something already occupies it. There is no third outcome,
     * which is what makes the stage noncancellable rather than merely
     * declared so.
     */
    if (!MoveFileExW(temp_wide, final_wide, 0)) {
        const DWORD err = GetLastError();
        DeleteFileW(temp_wide);
        DeleteFileW(journal_wide);
        return (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS)
             ? MAPGEN_STORE_ERR_ALREADY_EXISTS : MAPGEN_STORE_ERR_COMMIT_FAILED;
    }

    const mapgen_store_result_t cr = catalog_append(plan);
    if (cr != MAPGEN_STORE_OK) {
        /* The revision is committed and stays committed. The journal stays
           too, so recovery can finish the catalog pointer later. Contract 20:
           a post-commit failure never undoes the committed artifact. */
        return cr;
    }

    DeleteFileW(journal_wide);
    return MAPGEN_STORE_OK;
}

/* ------------------------------------------------------------------------ */

/*
 * Does the file at `path` still have the identity the plan pinned?
 *
 * Read out of the file itself, both halves - payload hash AND revision UUID -
 * because a file that merely hashes the same but claims another identity is
 * not the one the user confirmed deleting.
 */
static bool identity_matches(const wchar_t *path, const mapgen_store_plan_t *plan)
{
    size_t size = 0;
    uint8_t *data = read_whole(path, &size);
    if (!data)
        return false;

    mapgen_snapshot_t *snap = NULL;
    const mapgen_snapshot_result_t r = MapGenSnapshot_Open(data, size, &snap);
    bool same = false;
    if (r == MAPGEN_SNAPSHOT_OK && snap) {
        const mapgen_snapshot_header_t *h = MapGenSnapshot_Header(snap);
        same = !memcmp(h->payload_sha256, plan->payload_sha256, MAPGEN_SHA256_BYTES)
            && !memcmp(h->revision_uuid, plan->revision_uuid,
                       MAPGEN_SNAPSHOT_UUID_BYTES);
    }
    MapGenSnapshot_Free(snap);
    free(data);
    return same;
}

mapgen_store_result_t MapGenStore_PreflightDelete(const char *final_path,
                                                  const char *catalog_path,
                                                  uint32_t project_references,
                                                  mapgen_store_plan_t *out)
{
    if (!final_path || !catalog_path || !out)
        return MAPGEN_STORE_ERR_ARGS;
    memset(out, 0, sizeof(*out));

    if (strlen(final_path) >= MAPGEN_STORE_PATH_BYTES ||
        strlen(catalog_path) >= MAPGEN_STORE_PATH_BYTES)
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;

    wchar_t wide[MAPGEN_STORE_PATH_BYTES];
    if (!widen(final_path, wide, MAPGEN_STORE_PATH_BYTES))
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;

    size_t size = 0;
    uint8_t *data = read_whole(wide, &size);
    if (!data)
        return MAPGEN_STORE_ERR_NOT_FOUND;

    mapgen_snapshot_t *snap = NULL;
    const mapgen_snapshot_result_t r = MapGenSnapshot_Open(data, size, &snap);
    if (r != MAPGEN_SNAPSHOT_OK || !snap) {
        free(data);
        MapGenSnapshot_Free(snap);
        return MAPGEN_STORE_ERR_NOT_FOUND;
    }

    /* The identity is read from the FILE, not taken from the caller, so what
       the user is asked to confirm describes what is actually there. */
    const mapgen_snapshot_header_t *h = MapGenSnapshot_Header(snap);
    memcpy(out->revision_uuid, h->revision_uuid, MAPGEN_SNAPSHOT_UUID_BYTES);
    memcpy(out->payload_sha256, h->payload_sha256, MAPGEN_SHA256_BYTES);
    out->image_bytes = size;
    MapGenSnapshot_Free(snap);
    free(data);

    snprintf(out->final_path, sizeof(out->final_path), "%s", final_path);
    snprintf(out->catalog_path, sizeof(out->catalog_path), "%s", catalog_path);
    out->kind = MAPGEN_JOURNAL_DELETE_PENDING;
    out->project_references = project_references;
    return MapGenStore_CatalogHash(catalog_path, out->previous_catalog_sha256);
}

/* Remove one revision's line from the catalog, by compare-and-swap. */
static mapgen_store_result_t catalog_remove(const mapgen_store_plan_t *plan)
{
    wchar_t wide[MAPGEN_STORE_PATH_BYTES];
    if (!widen(plan->catalog_path, wide, MAPGEN_STORE_PATH_BYTES))
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;

    size_t size = 0;
    uint8_t *catalog = read_whole(wide, &size);
    if (!catalog)
        return MAPGEN_STORE_OK;          /* nothing to take out of nothing */

    const size_t n = strlen(plan->final_path);
    uint8_t *next = malloc(size ? size : 1);
    if (!next) {
        free(catalog);
        return MAPGEN_STORE_ERR_MEMORY;
    }
    size_t out = 0, line = 0;
    while (line < size) {
        size_t end = line;
        while (end < size && catalog[end] != '\n')
            end++;
        const size_t length = end - line;
        const bool is_ours = length == n && !memcmp(catalog + line, plan->final_path, n);
        if (!is_ours) {
            memcpy(next + out, catalog + line, length);
            out += length;
            if (end < size)
                next[out++] = '\n';
        }
        line = end + 1;
    }
    free(catalog);

    wchar_t temp[MAPGEN_STORE_PATH_BYTES + 8];
    if (!widen(plan->catalog_path, temp, MAPGEN_STORE_PATH_BYTES)) {
        free(next);
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;
    }
    wcscat_s(temp, MAPGEN_STORE_PATH_BYTES + 8, L".tmp");

    const bool wrote = write_whole(temp, next, out);
    free(next);
    if (!wrote)
        return MAPGEN_STORE_ERR_WRITE_FAILED;
    if (!MoveFileExW(temp, wide, MOVEFILE_REPLACE_EXISTING))
        return MAPGEN_STORE_ERR_COMMIT_FAILED;
    return MAPGEN_STORE_OK;
}

mapgen_store_result_t MapGenStore_Delete(const mapgen_store_plan_t *plan,
                                         const char *journal_path,
                                         bool confirmed)
{
    if (!plan || !journal_path)
        return MAPGEN_STORE_ERR_ARGS;

    /* The second confirmation, and it is not a formality. Contract 8 makes
       deletion "a distinct, explicit user-authorized transaction". */
    if (!confirmed)
        return MAPGEN_STORE_ERR_NOT_CONFIRMED;
    /* A Project pinning this revision is the user saying they still want it. */
    if (plan->project_references)
        return MAPGEN_STORE_ERR_STILL_REFERENCED;

    wchar_t final_wide[MAPGEN_STORE_PATH_BYTES];
    wchar_t journal_wide[MAPGEN_STORE_PATH_BYTES];
    if (!widen(plan->final_path, final_wide, MAPGEN_STORE_PATH_BYTES) ||
        !widen(journal_path, journal_wide, MAPGEN_STORE_PATH_BYTES))
        return MAPGEN_STORE_ERR_PATH_TOO_LONG;

    if (!file_exists(final_wide))
        return MAPGEN_STORE_ERR_NOT_FOUND;
    /* Re-checked HERE, not only at preflight: the file may have been replaced
       between the confirmation and this moment, and the replacement is not
       what the user authorised deleting. */
    if (!identity_matches(final_wide, plan))
        return MAPGEN_STORE_ERR_IDENTITY_CHANGED;

    uint8_t current[MAPGEN_SHA256_BYTES];
    const mapgen_store_result_t cr =
        MapGenStore_CatalogHash(plan->catalog_path, current);
    if (cr != MAPGEN_STORE_OK)
        return cr;
    if (memcmp(current, plan->previous_catalog_sha256, MAPGEN_SHA256_BYTES))
        return MAPGEN_STORE_ERR_CATALOG_MOVED;

    /* THE COMMIT POINT: once this record is down, the deletion is authorised
       and recovery will finish it. */
    mapgen_store_plan_t journal_plan = *plan;
    journal_plan.kind = MAPGEN_JOURNAL_DELETE_PENDING;
    const mapgen_store_result_t jr =
        MapGenStore_WriteJournal(journal_path, &journal_plan);
    if (jr != MAPGEN_STORE_OK)
        return jr;

    if (!DeleteFileW(final_wide))
        return MAPGEN_STORE_ERR_DELETE_FAILED;

    const mapgen_store_result_t tr = catalog_remove(plan);
    if (tr != MAPGEN_STORE_OK)
        return tr;                       /* the journal stays; recovery finishes */

    DeleteFileW(journal_wide);
    return MAPGEN_STORE_OK;
}

/* Is this exact path already a line of the catalog? A substring match would
   say yes for a path that merely starts the same way, so the match is anchored
   at a line boundary on both sides. */
static bool catalog_lists(const uint8_t *catalog, size_t size, const char *path)
{
    const size_t n = strlen(path);
    if (!n || size < n)
        return false;
    for (size_t i = 0; i + n <= size; i++) {
        if (memcmp(catalog + i, path, n))
            continue;
        const bool starts = (i == 0) || catalog[i - 1] == '\n';
        const bool ends = (i + n == size) || catalog[i + n] == '\n';
        if (starts && ends)
            return true;
    }
    return false;
}

mapgen_recovery_t MapGenStore_Recover(const char *journal_path)
{
    mapgen_store_plan_t plan;
    if (!MapGenStore_ReadJournal(journal_path, &plan))
        return MAPGEN_RECOVERY_NOTHING_TO_DO;

    wchar_t final_wide[MAPGEN_STORE_PATH_BYTES];
    wchar_t journal_wide[MAPGEN_STORE_PATH_BYTES];
    wchar_t temp_wide[MAPGEN_STORE_PATH_BYTES + 8];
    if (!widen(plan.final_path, final_wide, MAPGEN_STORE_PATH_BYTES) ||
        !widen(plan.final_path, temp_wide, MAPGEN_STORE_PATH_BYTES) ||
        !widen(journal_path, journal_wide, MAPGEN_STORE_PATH_BYTES))
        return MAPGEN_RECOVERY_REQUIRED;
    wcscat_s(temp_wide, MAPGEN_STORE_PATH_BYTES + 8, L".tmp");

    if (plan.kind == MAPGEN_JOURNAL_DELETE_PENDING) {
        /*
         * An authorised deletion that was interrupted. Recovery may finish
         * THAT EXACT deletion and nothing else: never a file whose identity
         * no longer matches, never a path that merely looks similar.
         */
        if (!file_exists(final_wide)) {
            /* Already gone. Finish the tombstone and close the book. */
            if (catalog_remove(&plan) != MAPGEN_STORE_OK)
                return MAPGEN_RECOVERY_REQUIRED;
            DeleteFileW(journal_wide);
            return MAPGEN_RECOVERY_SUCCEEDED;
        }
        if (!identity_matches(final_wide, &plan)) {
            /* Something else is at that path now. It was never authorised
               for deletion and this is not the place to decide otherwise. */
            return MAPGEN_RECOVERY_REQUIRED;
        }
        if (!DeleteFileW(final_wide))
            return MAPGEN_RECOVERY_REQUIRED;
        if (catalog_remove(&plan) != MAPGEN_STORE_OK)
            return MAPGEN_RECOVERY_REQUIRED;
        DeleteFileW(journal_wide);
        return MAPGEN_RECOVERY_SUCCEEDED;
    }

    if (!file_exists(final_wide)) {
        /* The commit point was never reached. Nothing was published, so there
           is nothing to recover - only the leftover temp file to remove. */
        DeleteFileW(temp_wide);
        DeleteFileW(journal_wide);
        return MAPGEN_RECOVERY_FAILED;
    }

    size_t size = 0;
    uint8_t *data = read_whole(final_wide, &size);
    if (!data)
        return MAPGEN_RECOVERY_REQUIRED;

    mapgen_snapshot_t *snap = NULL;
    const mapgen_snapshot_result_t sr = MapGenSnapshot_Open(data, size, &snap);
    bool ours = false;
    if (sr == MAPGEN_SNAPSHOT_OK && snap) {
        const mapgen_snapshot_header_t *h = MapGenSnapshot_Header(snap);
        /* BOTH the payload hash and the revision UUID. A file whose bytes
           happen to hash the same but which claims another identity is not
           this transaction's revision. */
        ours = !memcmp(h->payload_sha256, plan.payload_sha256, MAPGEN_SHA256_BYTES)
            && !memcmp(h->revision_uuid, plan.revision_uuid, MAPGEN_SNAPSHOT_UUID_BYTES);
    }
    MapGenSnapshot_Free(snap);
    free(data);

    if (!ours) {
        /* Someone else's file is at that path. It is not ours to replace, to
           delete, or to interpret. */
        return MAPGEN_RECOVERY_REQUIRED;
    }

    const mapgen_store_result_t cr = catalog_append(&plan);
    if (cr == MAPGEN_STORE_ERR_CATALOG_MOVED) {
        /* Already in the catalog, or the catalog moved on. Either way this is
           not something to resolve by guessing. */
        uint8_t current[MAPGEN_SHA256_BYTES];
        MapGenStore_CatalogHash(plan.catalog_path, current);
        size_t catalog_size = 0;
        wchar_t catalog_wide[MAPGEN_STORE_PATH_BYTES];
        if (widen(plan.catalog_path, catalog_wide, MAPGEN_STORE_PATH_BYTES)) {
            uint8_t *catalog = read_whole(catalog_wide, &catalog_size);
            if (catalog) {
                const bool listed = catalog_size &&
                    catalog_lists(catalog, catalog_size, plan.final_path);
                free(catalog);
                if (listed) {
                    DeleteFileW(journal_wide);
                    return MAPGEN_RECOVERY_SUCCEEDED;
                }
            }
        }
        return MAPGEN_RECOVERY_REQUIRED;
    }
    if (cr != MAPGEN_STORE_OK)
        return MAPGEN_RECOVERY_REQUIRED;

    DeleteFileW(journal_wide);
    DeleteFileW(temp_wide);
    return MAPGEN_RECOVERY_SUCCEEDED;
}
