/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * Q2PRO-X 1.5 — mod-config presets, PURE CATALOG CORE.
 * See inc/common/q2prox_modcfg_catalog.h for the contract.
 */

#include "common/q2prox_modcfg_catalog.h"
#include "common/q2prox_config_ownership.h"   /* shared escape/unescape */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Local helpers (no engine, no locale)                                */
/* ------------------------------------------------------------------ */

static char mc_lower_(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

static int mc_stricmp_(const char *a, const char *b)
{
    for (;; a++, b++) {
        char ca = mc_lower_(*a), cb = mc_lower_(*b);
        if (ca != cb)
            return (unsigned char)ca - (unsigned char)cb;
        if (!ca)
            return 0;
    }
}

static size_t mc_strlcpy_(char *dst, const char *src, size_t size)
{
    size_t len = strlen(src);
    if (size) {
        size_t n = len < size - 1 ? len : size - 1;
        memcpy(dst, src, n);
        dst[n] = 0;
    }
    return len;
}

static bool mc_is_space_(unsigned char c)
{
    return c == ' ' || c == '\t';
}

/* ------------------------------------------------------------------ */
/* Targets                                                             */
/* ------------------------------------------------------------------ */

static const char *const mc_target_names_[Q2PX_MODCFG_TARGET_COUNT] = {
    "baseq2", "opentdm", "openffa", "opentdm-x"
};

const char *Q2PROX_ModCfgTargetName(q2px_modcfg_target_t target)
{
    if (target < 0 || target >= Q2PX_MODCFG_TARGET_COUNT)
        return "";
    return mc_target_names_[target];
}

bool Q2PROX_ModCfgTargetFromName(const char *name, q2px_modcfg_target_t *out)
{
    if (!name)
        return false;
    for (int i = 0; i < Q2PX_MODCFG_TARGET_COUNT; i++) {
        if (!mc_stricmp_(name, mc_target_names_[i])) {
            if (out)
                *out = (q2px_modcfg_target_t)i;
            return true;
        }
    }
    return false;
}

bool Q2PROX_ModCfgTargetFromGameDir(const char *fs_game, q2px_modcfg_target_t *out)
{
    /* An empty `fs_game` and the literal "baseq2" are ONE identity. */
    if (!fs_game || !fs_game[0]) {
        if (out)
            *out = Q2PX_MODCFG_TARGET_BASEQ2;
        return true;
    }
    return Q2PROX_ModCfgTargetFromName(fs_game, out);
}

const char *Q2PROX_ModCfgEmptySlotNameEN(int slot)
{
    static const char *const n[] = {
        "Preset 1", "Preset 2", "Preset 3", "Preset 4",
        "Saved settings 1", "Saved settings 2",
        "Saved settings 3", "Saved settings 4"
    };
    if (slot < 1 || slot > Q2PX_MODCFG_SLOTS)
        return "Preset";
    return n[slot - 1];
}

const char *Q2PROX_ModCfgEmptySlotNameRU(int slot)
{
    static const char *const n[] = {
        "\xd0\x9f\xd1\x80\xd0\xb5\xd1\x81\xd0\xb5\xd1\x82 1",
        "\xd0\x9f\xd1\x80\xd0\xb5\xd1\x81\xd0\xb5\xd1\x82 2",
        "\xd0\x9f\xd1\x80\xd0\xb5\xd1\x81\xd0\xb5\xd1\x82 3",
        "\xd0\x9f\xd1\x80\xd0\xb5\xd1\x81\xd0\xb5\xd1\x82 4",
        "\xd0\x9d\xd0\xb0\xd1\x81\xd1\x82\xd1\x80\xd0\xbe\xd0\xb9\xd0\xba\xd0\xb8 1",
        "\xd0\x9d\xd0\xb0\xd1\x81\xd1\x82\xd1\x80\xd0\xbe\xd0\xb9\xd0\xba\xd0\xb8 2",
        "\xd0\x9d\xd0\xb0\xd1\x81\xd1\x82\xd1\x80\xd0\xbe\xd0\xb9\xd0\xba\xd0\xb8 3",
        "\xd0\x9d\xd0\xb0\xd1\x81\xd1\x82\xd1\x80\xd0\xbe\xd0\xb9\xd0\xba\xd0\xb8 4"
    };
    if (slot < 1 || slot > Q2PX_MODCFG_SLOTS)
        return "\xd0\x9f\xd1\x80\xd0\xb5\xd1\x81\xd0\xb5\xd1\x82";
    return n[slot - 1];
}

bool Q2PROX_ModCfgIsSnapshotSlot(int slot)
{
    return slot > Q2PX_MODCFG_FILE_SLOTS && slot <= Q2PX_MODCFG_SLOTS;
}

int Q2PROX_ModCfgSnapshotIndex(int slot)
{
    return Q2PROX_ModCfgIsSnapshotSlot(slot)
         ? slot - Q2PX_MODCFG_FILE_SLOTS : 0;
}

const char *Q2PROX_ModCfgSnapshotPath(int slot)
{
    static const char *const paths[Q2PX_MODCFG_SNAPSHOT_SLOTS] = {
        "q2pro-x/modcfg-snapshots/settings-1.cfg",
        "q2pro-x/modcfg-snapshots/settings-2.cfg",
        "q2pro-x/modcfg-snapshots/settings-3.cfg",
        "q2pro-x/modcfg-snapshots/settings-4.cfg",
    };
    int index = Q2PROX_ModCfgSnapshotIndex(slot);
    return index ? paths[index - 1] : NULL;
}

const char *Q2PROX_ModCfgResultName(q2px_modcfg_result_t r)
{
    switch (r) {
    case Q2PX_MODCFG_OK:                 return "ok";
    case Q2PX_MODCFG_ERR_TARGET:         return "unknown mod";
    case Q2PX_MODCFG_ERR_SLOT:           return "slot out of range";
    case Q2PX_MODCFG_ERR_NAME_EMPTY:     return "the name is empty";
    case Q2PX_MODCFG_ERR_NAME_CHARS:     return "the name has invalid characters";
    case Q2PX_MODCFG_ERR_NAME_LONG:      return "the name is too long";
    case Q2PX_MODCFG_ERR_NAME_DUPLICATE: return "another slot already uses that name";
    case Q2PX_MODCFG_ERR_PATH_EMPTY:     return "the path is empty";
    case Q2PX_MODCFG_ERR_PATH_UNSAFE:    return "the path is not inside the mod";
    case Q2PX_MODCFG_ERR_PATH_LONG:      return "the path is too long";
    case Q2PX_MODCFG_ERR_NOT_CONFIGURED: return "the slot is not set up";
    case Q2PX_MODCFG_ERR_FORMAT:         return "the catalog file is malformed";
    case Q2PX_MODCFG_ERR_READONLY:       return "config writing is disabled for this run";
    case Q2PX_MODCFG_ERR_STORAGE:        return "the catalog could not be saved";
    default:                             return "unknown error";
    }
}

/* ------------------------------------------------------------------ */
/* UTF-8 validation                                                    */
/* ------------------------------------------------------------------ */

/* Strict UTF-8: rejects overlong forms, surrogates and > U+10FFFF.
 * `*out_chars` receives the number of scalar values. */
static bool mc_utf8_ok_(const char *s, size_t *out_chars)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t chars = 0;

    while (*p) {
        unsigned c = *p++;
        unsigned cp;
        int extra;

        if (c < 0x80) {
            cp = c;
            extra = 0;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            extra = 3;
        } else {
            return false;                       /* stray continuation/5-byte */
        }
        for (int i = 0; i < extra; i++) {
            if ((*p & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | (*p++ & 0x3F);
        }
        if (extra == 1 && cp < 0x80)   return false;   /* overlong */
        if (extra == 2 && cp < 0x800)  return false;
        if (extra == 3 && cp < 0x10000) return false;
        if (cp > 0x10FFFF)             return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) return false; /* surrogate */
        chars++;
    }
    if (out_chars)
        *out_chars = chars;
    return true;
}

/* ------------------------------------------------------------------ */
/* Validation                                                          */
/* ------------------------------------------------------------------ */

q2px_modcfg_result_t Q2PROX_ModCfgValidateName(const char *raw,
                                               char *out, size_t out_size)
{
    if (out && out_size)
        out[0] = 0;
    if (!raw)
        return Q2PX_MODCFG_ERR_NAME_EMPTY;

    /* Trim ASCII spaces/tabs from both ends; interior spacing is the user's. */
    const char *b = raw;
    while (*b && mc_is_space_((unsigned char)*b))
        b++;
    const char *e = b + strlen(b);
    while (e > b && mc_is_space_((unsigned char)e[-1]))
        e--;
    size_t len = (size_t)(e - b);
    if (!len)
        return Q2PX_MODCFG_ERR_NAME_EMPTY;

    /* No NUL is possible in a C string, but control characters are, and a
     * CR/LF would break the one-record-per-line catalog format. */
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)b[i];
        if (c < 0x20 || c == 0x7F)
            return Q2PX_MODCFG_ERR_NAME_CHARS;
    }

    if (len > Q2PX_MODCFG_MAX_NAME_BYTES)
        return Q2PX_MODCFG_ERR_NAME_LONG;

    char tmp[Q2PX_MODCFG_NAME_SIZE];
    memcpy(tmp, b, len);
    tmp[len] = 0;

    size_t chars = 0;
    if (!mc_utf8_ok_(tmp, &chars))
        return Q2PX_MODCFG_ERR_NAME_CHARS;
    if (chars > Q2PX_MODCFG_MAX_NAME_CHARS)
        return Q2PX_MODCFG_ERR_NAME_LONG;

    if (out) {
        if (out_size <= len)
            return Q2PX_MODCFG_ERR_NAME_LONG;   /* never truncate */
        memcpy(out, tmp, len + 1);
    }
    return Q2PX_MODCFG_OK;
}

q2px_modcfg_result_t Q2PROX_ModCfgValidatePath(const char *raw,
                                               char *out, size_t out_size)
{
    if (out && out_size)
        out[0] = 0;
    if (!raw)
        return Q2PX_MODCFG_ERR_PATH_EMPTY;

    const char *b = raw;
    while (*b && mc_is_space_((unsigned char)*b))
        b++;
    const char *e = b + strlen(b);
    while (e > b && mc_is_space_((unsigned char)e[-1]))
        e--;
    size_t len = (size_t)(e - b);
    if (!len)
        return Q2PX_MODCFG_ERR_PATH_EMPTY;

    /*
     * REJECT the raw input before any normalisation.  Normalising first would
     * collapse `../duel.cfg` into something that looks in-root, which is
     * exactly the traversal this must refuse.
     */
    if (b[0] == '/' || b[0] == '\\')
        return Q2PX_MODCFG_ERR_PATH_UNSAFE;                 /* leading sep   */
    if (len >= 2 && b[1] == ':')
        return Q2PX_MODCFG_ERR_PATH_UNSAFE;                 /* drive prefix  */
    if (len >= 2 && (b[0] == '\\' || b[0] == '/')
                 && (b[1] == '\\' || b[1] == '/'))
        return Q2PX_MODCFG_ERR_PATH_UNSAFE;                 /* UNC           */

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)b[i];
        if (c < 0x20 || c == 0x7F)
            return Q2PX_MODCFG_ERR_PATH_UNSAFE;             /* control       */
        if (c == ':' || c == '"' || c == '*' || c == '?' ||
            c == '<' || c == '>' || c == '|')
            return Q2PX_MODCFG_ERR_PATH_UNSAFE;             /* invalid on FS */
    }

    /* Split on either separator and vet every component. */
    char norm[Q2PX_MODCFG_PATH_SIZE * 4];
    size_t o = 0;
    size_t i = 0;
    bool any = false;

    while (i < len) {
        while (i < len && (b[i] == '/' || b[i] == '\\')) {
            /* A doubled separator inside the path is collapsed, but an empty
             * component may not hide a traversal, so it is simply skipped. */
            i++;
        }
        size_t start = i;
        while (i < len && b[i] != '/' && b[i] != '\\')
            i++;
        size_t clen = i - start;
        if (!clen)
            continue;
        if (clen == 1 && b[start] == '.')
            return Q2PX_MODCFG_ERR_PATH_UNSAFE;             /* `.` component */
        if (clen == 2 && b[start] == '.' && b[start + 1] == '.')
            return Q2PX_MODCFG_ERR_PATH_UNSAFE;             /* `..`          */

        if (any) {
            if (o + 1 >= sizeof(norm))
                return Q2PX_MODCFG_ERR_PATH_LONG;
            norm[o++] = '/';
        }
        if (o + clen >= sizeof(norm))
            return Q2PX_MODCFG_ERR_PATH_LONG;
        memcpy(norm + o, b + start, clen);
        o += clen;
        any = true;
    }
    if (!any)
        return Q2PX_MODCFG_ERR_PATH_EMPTY;
    norm[o] = 0;

    if (!mc_utf8_ok_(norm, NULL))
        return Q2PX_MODCFG_ERR_PATH_UNSAFE;

    /* Must fit MAX_QPATH INCLUDING the terminator — reject, never truncate. */
    if (o + 1 > Q2PX_MODCFG_MAX_PATH)
        return Q2PX_MODCFG_ERR_PATH_LONG;

    if (out) {
        if (out_size <= o)
            return Q2PX_MODCFG_ERR_PATH_LONG;
        memcpy(out, norm, o + 1);
    }
    return Q2PX_MODCFG_OK;
}

bool Q2PROX_ModCfgNameTaken(const q2px_modcfg_catalog_t *cat,
                            q2px_modcfg_target_t target,
                            const char *name, int skip_slot)
{
    if (!cat || !name || target < 0 || target >= Q2PX_MODCFG_TARGET_COUNT)
        return false;
    const q2px_modcfg_target_state_t *ts = &cat->targets[target];
    for (int s = 1; s <= Q2PX_MODCFG_SLOTS; s++) {
        if (s == skip_slot)
            continue;
        const q2px_modcfg_slot_t *sl = &ts->slots[s - 1];
        if (!sl->configured)
            continue;
        if (!mc_stricmp_(sl->name, name))
            return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Mutations                                                           */
/* ------------------------------------------------------------------ */

void Q2PROX_ModCfgInit(q2px_modcfg_catalog_t *cat)
{
    if (cat)
        memset(cat, 0, sizeof(*cat));
}

bool Q2PROX_ModCfgInvariantsHold(const q2px_modcfg_catalog_t *cat)
{
    if (!cat)
        return false;
    for (int t = 0; t < Q2PX_MODCFG_TARGET_COUNT; t++) {
        const q2px_modcfg_target_state_t *ts = &cat->targets[t];
        if (ts->default_slot < 0 || ts->default_slot > Q2PX_MODCFG_SLOTS)
            return false;
        /* An empty slot may never be the default. */
        if (ts->default_slot &&
            !ts->slots[ts->default_slot - 1].configured)
            return false;
        for (int s = 0; s < Q2PX_MODCFG_SLOTS; s++) {
            const q2px_modcfg_slot_t *sl = &ts->slots[s];
            if (!sl->configured)
                continue;
            if (!sl->name[0] || !sl->path[0])
                return false;
            for (int o = 0; o < s; o++) {
                if (ts->slots[o].configured &&
                    !mc_stricmp_(ts->slots[o].name, sl->name))
                    return false;               /* duplicate display name */
            }
        }
    }
    return true;
}

static bool mc_args_ok_(const q2px_modcfg_catalog_t *cat,
                        q2px_modcfg_target_t target, int slot,
                        q2px_modcfg_result_t *err)
{
    if (!cat || target < 0 || target >= Q2PX_MODCFG_TARGET_COUNT) {
        *err = Q2PX_MODCFG_ERR_TARGET;
        return false;
    }
    if (slot < 1 || slot > Q2PX_MODCFG_SLOTS) {
        *err = Q2PX_MODCFG_ERR_SLOT;
        return false;
    }
    return true;
}

q2px_modcfg_result_t Q2PROX_ModCfgSetSlot(q2px_modcfg_catalog_t *cat,
                                          q2px_modcfg_target_t target,
                                          int slot,
                                          const char *raw_name,
                                          const char *raw_path)
{
    q2px_modcfg_result_t err;
    if (!mc_args_ok_(cat, target, slot, &err))
        return err;

    char name[Q2PX_MODCFG_NAME_SIZE];
    char path[Q2PX_MODCFG_PATH_SIZE];
    q2px_modcfg_result_t r;

    r = Q2PROX_ModCfgValidateName(raw_name, name, sizeof(name));
    if (r != Q2PX_MODCFG_OK)
        return r;
    r = Q2PROX_ModCfgValidatePath(raw_path, path, sizeof(path));
    if (r != Q2PX_MODCFG_OK)
        return r;
    if (Q2PROX_ModCfgNameTaken(cat, target, name, slot))
        return Q2PX_MODCFG_ERR_NAME_DUPLICATE;

    q2px_modcfg_slot_t *sl = &cat->targets[target].slots[slot - 1];
    mc_strlcpy_(sl->name, name, sizeof(sl->name));
    mc_strlcpy_(sl->path, path, sizeof(sl->path));
    sl->configured = true;
    cat->revision++;
    return Q2PX_MODCFG_OK;
}

q2px_modcfg_result_t Q2PROX_ModCfgRenameSlot(q2px_modcfg_catalog_t *cat,
                                             q2px_modcfg_target_t target,
                                             int slot, const char *raw_name)
{
    q2px_modcfg_result_t err;
    if (!mc_args_ok_(cat, target, slot, &err))
        return err;

    q2px_modcfg_slot_t *sl = &cat->targets[target].slots[slot - 1];
    if (!sl->configured)
        return Q2PX_MODCFG_ERR_NOT_CONFIGURED;

    char name[Q2PX_MODCFG_NAME_SIZE];
    q2px_modcfg_result_t r = Q2PROX_ModCfgValidateName(raw_name, name,
                                                       sizeof(name));
    if (r != Q2PX_MODCFG_OK)
        return r;
    if (Q2PROX_ModCfgNameTaken(cat, target, name, slot))
        return Q2PX_MODCFG_ERR_NAME_DUPLICATE;

    /* Renaming changes NOTHING else: not the path, not the default. */
    mc_strlcpy_(sl->name, name, sizeof(sl->name));
    cat->revision++;
    return Q2PX_MODCFG_OK;
}

q2px_modcfg_result_t Q2PROX_ModCfgClearSlot(q2px_modcfg_catalog_t *cat,
                                            q2px_modcfg_target_t target,
                                            int slot)
{
    q2px_modcfg_result_t err;
    if (!mc_args_ok_(cat, target, slot, &err))
        return err;

    q2px_modcfg_target_state_t *ts = &cat->targets[target];
    q2px_modcfg_slot_t *sl = &ts->slots[slot - 1];
    if (!sl->configured)
        return Q2PX_MODCFG_ERR_NOT_CONFIGURED;

    memset(sl, 0, sizeof(*sl));
    /* Deleting the default turns automatic loading off for that mod; the
     * invariant forbids a default pointing at an empty slot. */
    if (ts->default_slot == slot)
        ts->default_slot = 0;
    cat->revision++;
    return Q2PX_MODCFG_OK;
}

q2px_modcfg_result_t Q2PROX_ModCfgSetDefault(q2px_modcfg_catalog_t *cat,
                                             q2px_modcfg_target_t target,
                                             int slot)
{
    if (!cat || target < 0 || target >= Q2PX_MODCFG_TARGET_COUNT)
        return Q2PX_MODCFG_ERR_TARGET;
    if (slot < 0 || slot > Q2PX_MODCFG_SLOTS)
        return Q2PX_MODCFG_ERR_SLOT;

    q2px_modcfg_target_state_t *ts = &cat->targets[target];
    if (slot && !ts->slots[slot - 1].configured)
        return Q2PX_MODCFG_ERR_NOT_CONFIGURED;

    /* Exactly zero or one default per mod: assignment REPLACES, so the
     * invariant cannot be broken by the UI forgetting to clear the old one. */
    ts->default_slot = slot;
    cat->revision++;
    return Q2PX_MODCFG_OK;
}

/* ------------------------------------------------------------------ */
/* File format                                                         */
/* ------------------------------------------------------------------ */

/* One quoted token starting at *p; advances *p past it. */
static bool mc_take_quoted_(const char **p, char *out, size_t out_size)
{
    const char *s = *p;
    while (*s && mc_is_space_((unsigned char)*s))
        s++;
    if (*s != '"')
        return false;
    s++;
    size_t o = 0;
    while (*s && *s != '"') {
        if (o + 1 >= out_size)
            return false;
        out[o++] = *s++;
    }
    if (*s != '"')
        return false;
    out[o] = 0;
    *p = s + 1;
    return true;
}

static bool mc_take_word_(const char **p, char *out, size_t out_size)
{
    const char *s = *p;
    while (*s && mc_is_space_((unsigned char)*s))
        s++;
    size_t o = 0;
    while (*s && !mc_is_space_((unsigned char)*s)) {
        if (o + 1 >= out_size)
            return false;
        out[o++] = *s++;
    }
    if (!o)
        return false;
    out[o] = 0;
    *p = s;
    return true;
}

static bool mc_take_int_(const char **p, int *out)
{
    char w[16];
    if (!mc_take_word_(p, w, sizeof(w)))
        return false;
    int v = 0;
    for (const char *c = w; *c; c++) {
        if (*c < '0' || *c > '9')
            return false;
        v = v * 10 + (*c - '0');
        if (v > 9999)
            return false;
    }
    *out = v;
    return true;
}

static bool mc_rest_is_blank_(const char *p)
{
    while (*p && mc_is_space_((unsigned char)*p))
        p++;
    return *p == 0;
}

q2px_modcfg_result_t Q2PROX_ModCfgParse(const char *text, size_t len,
                                        q2px_modcfg_catalog_t *out,
                                        const char **out_reason)
{
    const char *reason = "ok";
    q2px_modcfg_catalog_t cat;
    bool slot_seen[Q2PX_MODCFG_TARGET_COUNT][Q2PX_MODCFG_SLOTS];
    bool default_seen[Q2PX_MODCFG_TARGET_COUNT];
    bool version_seen = false;

    Q2PROX_ModCfgInit(&cat);
    memset(slot_seen, 0, sizeof(slot_seen));
    memset(default_seen, 0, sizeof(default_seen));

    if (!text) {
        reason = "no catalog text";
        goto bad;
    }
    if (memchr(text, 0, len)) {
        reason = "the catalog contains binary data";
        goto bad;
    }

    const char *p = text;
    const char *end = text + len;
    char line[1024];

    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (llen && p[llen - 1] == '\r')
            llen--;
        if (llen >= sizeof(line)) {
            reason = "a catalog line is too long";
            goto bad;
        }
        memcpy(line, p, llen);
        line[llen] = 0;
        p = nl ? nl + 1 : end;

        const char *c = line;
        while (*c && mc_is_space_((unsigned char)*c))
            c++;
        if (!*c || (c[0] == '/' && c[1] == '/'))
            continue;                                   /* blank / comment */

        char kw[64];
        if (!mc_take_word_(&c, kw, sizeof(kw))) {
            reason = "malformed catalog record";
            goto bad;
        }

        if (!strcmp(kw, Q2PX_MODCFG_KW_VERSION)) {
            int v = 0;
            if (version_seen || !mc_take_int_(&c, &v) || !mc_rest_is_blank_(c)) {
                reason = "malformed or duplicate version record";
                goto bad;
            }
            if (v != Q2PX_MODCFG_FORMAT_VERSION) {
                reason = "unsupported catalog format version";
                goto bad;
            }
            version_seen = true;
            continue;
        }

        if (!version_seen) {
            reason = "catalog record before its version";
            goto bad;
        }

        if (!strcmp(kw, Q2PX_MODCFG_KW_SLOT)) {
            char tname[64], ename[Q2PX_MODCFG_NAME_SIZE * 2];
            char epath[Q2PX_MODCFG_PATH_SIZE * 4];
            int slot = 0;
            q2px_modcfg_target_t target;

            if (!mc_take_word_(&c, tname, sizeof(tname))
             || !Q2PROX_ModCfgTargetFromName(tname, &target)) {
                reason = "unknown mod in a slot record";
                goto bad;
            }
            if (!mc_take_int_(&c, &slot) || slot < 1 || slot > Q2PX_MODCFG_SLOTS) {
                reason = "slot number out of range";
                goto bad;
            }
            if (slot_seen[target][slot - 1]) {
                reason = "duplicate slot record";
                goto bad;
            }
            if (!mc_take_quoted_(&c, ename, sizeof(ename))
             || !mc_take_quoted_(&c, epath, sizeof(epath))
             || !mc_rest_is_blank_(c)) {
                reason = "malformed slot record";
                goto bad;
            }

            char name[Q2PX_MODCFG_NAME_SIZE * 2];
            char path[Q2PX_MODCFG_PATH_SIZE * 4];
            Q2PROX_CfgUnescapeValue(ename, name, sizeof(name));
            Q2PROX_CfgUnescapeValue(epath, path, sizeof(path));

            /* The stored record must satisfy exactly the same rules a user
             * entry does, or the file is rejected as a whole. */
            if (Q2PROX_ModCfgSetSlot(&cat, target, slot, name, path)
                    != Q2PX_MODCFG_OK) {
                reason = "a stored slot violates the name/path rules";
                goto bad;
            }
            slot_seen[target][slot - 1] = true;
            continue;
        }

        if (!strcmp(kw, Q2PX_MODCFG_KW_DEFAULT)) {
            char tname[64];
            int slot = 0;
            q2px_modcfg_target_t target;

            if (!mc_take_word_(&c, tname, sizeof(tname))
             || !Q2PROX_ModCfgTargetFromName(tname, &target)) {
                reason = "unknown mod in a default record";
                goto bad;
            }
            if (!mc_take_int_(&c, &slot) || slot < 1 || slot > Q2PX_MODCFG_SLOTS
             || !mc_rest_is_blank_(c)) {
                reason = "malformed default record";
                goto bad;
            }
            if (default_seen[target]) {
                reason = "more than one default for the same mod";
                goto bad;
            }
            /* Deferred: the slot record may come later in the file. */
            cat.targets[target].default_slot = slot;
            default_seen[target] = true;
            continue;
        }

        reason = "unknown catalog keyword";
        goto bad;
    }

    if (!version_seen && len) {
        reason = "the catalog has no version record";
        goto bad;
    }
    if (!Q2PROX_ModCfgInvariantsHold(&cat)) {
        reason = "the catalog breaks the one-default-per-mod invariant";
        goto bad;
    }

    if (out)
        *out = cat;
    if (out_reason)
        *out_reason = reason;
    return Q2PX_MODCFG_OK;

bad:
    if (out_reason)
        *out_reason = reason;
    return Q2PX_MODCFG_ERR_FORMAT;
}

static size_t mc_append_(char *out, size_t out_size, size_t pos, const char *s)
{
    for (; *s; s++) {
        if (out && out_size && pos + 1 < out_size)
            out[pos] = *s;
        pos++;
    }
    return pos;
}

size_t Q2PROX_ModCfgRender(const q2px_modcfg_catalog_t *cat,
                           char *out, size_t out_size)
{
    size_t pos = 0;
    char line[Q2PX_MODCFG_NAME_SIZE * 2 + Q2PX_MODCFG_PATH_SIZE * 4 + 128];
    char ename[Q2PX_MODCFG_NAME_SIZE * 2];
    char epath[Q2PX_MODCFG_PATH_SIZE * 4];

    pos = mc_append_(out, out_size, pos, Q2PX_MODCFG_HEADER "\n");
    snprintf(line, sizeof(line), "%s %d\n", Q2PX_MODCFG_KW_VERSION,
             Q2PX_MODCFG_FORMAT_VERSION);
    pos = mc_append_(out, out_size, pos, line);

    if (cat) {
        for (int t = 0; t < Q2PX_MODCFG_TARGET_COUNT; t++) {
            const q2px_modcfg_target_state_t *ts = &cat->targets[t];
            for (int s = 1; s <= Q2PX_MODCFG_SLOTS; s++) {
                const q2px_modcfg_slot_t *sl = &ts->slots[s - 1];
                if (!sl->configured)
                    continue;
                /* Metadata only.  The user's cfg is never copied in here. */
                Q2PROX_CfgEscapeValue(sl->name, ename, sizeof(ename));
                Q2PROX_CfgEscapeValue(sl->path, epath, sizeof(epath));
                snprintf(line, sizeof(line), "%s %s %d \"%s\" \"%s\"\n",
                         Q2PX_MODCFG_KW_SLOT, Q2PROX_ModCfgTargetName(
                             (q2px_modcfg_target_t)t), s, ename, epath);
                pos = mc_append_(out, out_size, pos, line);
            }
            if (ts->default_slot) {
                snprintf(line, sizeof(line), "%s %s %d\n",
                         Q2PX_MODCFG_KW_DEFAULT, Q2PROX_ModCfgTargetName(
                             (q2px_modcfg_target_t)t), ts->default_slot);
                pos = mc_append_(out, out_size, pos, line);
            }
        }
    }

    if (out && out_size)
        out[pos < out_size ? pos : out_size - 1] = 0;
    return pos;
}

/* ------------------------------------------------------------------ */
/* Storage — same injected seam the migration transaction uses         */
/* ------------------------------------------------------------------ */

static void mc_log_(const q2px_cfg_storage_t *st, int severity, const char *msg)
{
    if (st && st->log)
        st->log(st->ud, severity, msg);
}

q2px_modcfg_result_t Q2PROX_ModCfgLoad(const q2px_cfg_storage_t *st,
                                       const char *path,
                                       q2px_modcfg_catalog_t *out,
                                       const char **out_reason)
{
    char *text = NULL;
    size_t len = 0;
    const char *reason = "ok";
    q2px_modcfg_result_t r;

    if (out_reason)
        *out_reason = reason;
    if (!st || !st->read_file || !path || !path[0] || !out)
        return Q2PX_MODCFG_ERR_FORMAT;

    q2px_cfg_io_t io = st->read_file(st->ud, path, &text, &len);
    if (io == Q2PX_CFG_IO_MISSING) {
        /* First run: no catalog yet is the normal state, not a failure. */
        Q2PROX_ModCfgInit(out);
        return Q2PX_MODCFG_OK;
    }
    if (io != Q2PX_CFG_IO_OK || !text) {
        free(text);
        if (out_reason)
            *out_reason = "the presets file could not be read";
        return Q2PX_MODCFG_ERR_STORAGE;
    }

    /* Parse into a scratch catalog: a malformed file must NOT clobber the
     * caller's last good state. */
    q2px_modcfg_catalog_t scratch;
    r = Q2PROX_ModCfgParse(text, len, &scratch, &reason);
    free(text);
    if (out_reason)
        *out_reason = reason;
    if (r != Q2PX_MODCFG_OK)
        return r;

    *out = scratch;
    return Q2PX_MODCFG_OK;
}

q2px_modcfg_result_t Q2PROX_ModCfgCommit(const q2px_cfg_storage_t *st,
                                         const char *path,
                                         const char *temp_path,
                                         const q2px_modcfg_catalog_t *cat,
                                         bool readonly,
                                         q2px_modcfg_commit_report_t *report,
                                         const char **out_reason)
{
    char rendered[Q2PX_MODCFG_FILE_MAX];
    char *back = NULL;
    size_t back_len = 0;
    const char *reason = "ok";

    if (report)
        memset(report, 0, sizeof(*report));
    if (out_reason)
        *out_reason = reason;

    if (!st || !st->write_file || !st->replace_file || !path || !path[0]
     || !temp_path || !temp_path[0] || !cat)
        return Q2PX_MODCFG_ERR_STORAGE;

    /* The catalog is only ever published from a state that already holds. */
    if (!Q2PROX_ModCfgInvariantsHold(cat)) {
        if (out_reason)
            *out_reason = "the catalog does not satisfy its own invariants";
        return Q2PX_MODCFG_ERR_FORMAT;
    }

    /* Step 0 — read-only process: plan only.  No temp, no backup, no bytes. */
    if (readonly) {
        mc_log_(st, 1, "read-only process: the presets file was not modified");
        if (out_reason)
            *out_reason = "this process runs read-only";
        return Q2PX_MODCFG_ERR_READONLY;
    }

    /* Step 1 — render; refuse to truncate. */
    size_t need = Q2PROX_ModCfgRender(cat, rendered, sizeof(rendered));
    if (need + 1 > sizeof(rendered)) {
        if (out_reason)
            *out_reason = "the rendered presets file is too large";
        return Q2PX_MODCFG_ERR_STORAGE;
    }
    if (report)
        report->bytes = need;

    /* Step 2 — same-directory temp file. */
    if (st->write_file(st->ud, temp_path, rendered, need) != Q2PX_CFG_IO_OK) {
        mc_log_(st, 2, "the temporary presets file could not be written");
        if (out_reason)
            *out_reason = "the temporary file could not be written";
        return Q2PX_MODCFG_ERR_STORAGE;
    }
    if (report)
        report->temp_written = true;

    /* Step 3 — read the temp BACK and re-parse it with the SAME parser the
     * client uses at load time, then require a byte-identical re-render.  A
     * short write, a mangled escape or a rule the writer broke is caught here
     * and never replaces the good file. */
    if (!st->read_file
     || st->read_file(st->ud, temp_path, &back, &back_len) != Q2PX_CFG_IO_OK
     || !back) {
        free(back);
        if (st->remove_file)
            st->remove_file(st->ud, temp_path);
        mc_log_(st, 2, "the temporary presets file could not be read back");
        if (out_reason)
            *out_reason = "the temporary file could not be read back";
        return Q2PX_MODCFG_ERR_STORAGE;
    }

    /* Byte identity first: a short write loses the trailing newline, which a
     * tolerant parser would happily accept and a canonical re-render would
     * silently repair.  What landed on disk must be what we rendered. */
    if (back_len != need || memcmp(back, rendered, need)) {
        free(back);
        if (st->remove_file)
            st->remove_file(st->ud, temp_path);
        mc_log_(st, 2, "the temporary presets file did not match what was written");
        if (out_reason)
            *out_reason = "the temporary file did not survive the write";
        return Q2PX_MODCFG_ERR_FORMAT;
    }

    q2px_modcfg_catalog_t reparsed;
    q2px_modcfg_result_t pr = Q2PROX_ModCfgParse(back, back_len, &reparsed,
                                                 &reason);
    free(back);
    if (pr != Q2PX_MODCFG_OK) {
        if (st->remove_file)
            st->remove_file(st->ud, temp_path);
        mc_log_(st, 2, reason ? reason : "the candidate did not parse");
        if (out_reason)
            *out_reason = reason;
        return Q2PX_MODCFG_ERR_FORMAT;
    }
    /* Step 4 — rotate the ladder BEFORE the file is replaced. */
    if (st->rotate_backups) {
        if (st->rotate_backups(st->ud, path) != Q2PX_CFG_IO_OK) {
            if (st->remove_file)
                st->remove_file(st->ud, temp_path);
            mc_log_(st, 2, "the presets backup could not be rotated");
            if (out_reason)
                *out_reason = "the backup could not be rotated";
            return Q2PX_MODCFG_ERR_STORAGE;
        }
        if (report)
            report->backup_created = true;
    }

    /* Step 5 — same-directory atomic replace. */
    if (st->replace_file(st->ud, temp_path, path) != Q2PX_CFG_IO_OK) {
        if (st->remove_file)
            st->remove_file(st->ud, temp_path);
        mc_log_(st, 2, "the presets file could not be replaced");
        if (out_reason)
            *out_reason = "the presets file could not be replaced";
        return Q2PX_MODCFG_ERR_STORAGE;
    }
    if (report)
        report->target_replaced = true;

    return Q2PX_MODCFG_OK;
}
