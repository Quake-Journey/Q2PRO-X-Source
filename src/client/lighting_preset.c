/* Q2PRO-X lighting preset domain: fixed scope, apply-only, four shared slots. */
#include "client.h"
#include "lighting_preset.h"
#include "emissive_lights.h"
#include <math.h>

#define LIGHTING_CVAR(name) name,
#define LIGHTING_CVAR_ADDED(name, value) name,
static const char *const lp_names[] = {
#include "lighting_preset_names.inc"
};
#undef LIGHTING_CVAR
#undef LIGHTING_CVAR_ADDED
/* Value an older file implies for a field added to the schema later; NULL for
 * a field every preset must carry. */
#define LIGHTING_CVAR(name) NULL,
#define LIGHTING_CVAR_ADDED(name, value) value,
static const char *const lp_added_value[] = {
#include "lighting_preset_names.inc"
};
#undef LIGHTING_CVAR
#undef LIGHTING_CVAR_ADDED
#define LP_COUNT ((int)q_countof(lp_names))
/* Names that left the lighting scope. A preset written before carries them;
 * the line is read past and never applied, the file stays valid, and the
 * next save omits it. gl_polyblend (damage/pickup screen flash) is not
 * lighting - PO 2026-10-03: user presets neither save nor read it. */
static const char *const lp_retired[] = { "gl_polyblend" };

static bool lp_is_retired(const char *name)
{
    for (int i = 0; i < (int)q_countof(lp_retired); i++)
        if (!strcmp(name, lp_retired[i]))
            return true;
    return false;
}
typedef char lp_values_t[LP_COUNT][64];
static bool lp_parse(const char *text, lp_values_t out);
static bool lp_snapshot(lp_values_t out);
static void lp_write_snapshot(qhandle_t f, int slot, const char *name);
static void lp_write_name_metadata(qhandle_t f, int slot, const char *name);

/* Unlike COM_Parse's menu syntax, cfg title strings escape quotes/slashes. */
static bool lp_read_name(const char **p, char *out, size_t size)
{
    const char *s = *p;
    size_t n = 0;
    while (s && *s && (unsigned char)*s <= 32)
        s++;
    if (!s || *s++ != '"')
        return false;
    while (*s && *s != '"') {
        if (*s == '\\' && (s[1] == '\\' || s[1] == '"'))
            s++;
        if ((unsigned char)*s < 32 || n + 1 >= size)
            return false;
        out[n++] = *s++;
    }
    if (*s++ != '"')
        return false;
    out[n] = 0;
    *p = s;
    return true;
}

/* Parse before touching cvars. Unknown, duplicate, missing and nonfinite
 * values reject the whole file. No commands from the file are executed. */
static bool lp_number(const char *text, double *out)
{
    char *end;
    double value = strtod(text, &end);
    if (end == text || *end || !isfinite(value) || !isfinite((float)value))
        return false;
    *out = value;
    return true;
}

/* Complete: every field of the current schema, or (an older file) every
 * required field and none of the added ones. */
static bool lp_complete(int count, int added_seen)
{
    int added = 0;
    for (int i = 0; i < LP_COUNT; i++)
        added += lp_added_value[i] != NULL;
    return count == LP_COUNT || (added_seen == 0 && count == LP_COUNT - added);
}

static bool lp_parse(const char *text, lp_values_t out)
{
    bool seen[LP_COUNT] = { false };
    int count = 0, trust = 0, added_seen = 0;
    const char *p = text;
    /* An older file sets none of the added fields: they take their neutral
     * value, so loading it never keeps factors left by a newer preset. */
    if (out)
        for (int i = 0; i < LP_COUNT; i++)
            if (lp_added_value[i])
                Q_strlcpy(out[i], lp_added_value[i], 64);
    while (p && *p) {
        char line[512];
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= sizeof(line))
            return false;
        memcpy(line, p, len);
        line[len] = 0;
        p += len + (nl != NULL);
        const char *q = line;
        const char *token = COM_Parse(&q);
        if (!*token)
            continue;
        if (!strcmp(token, "q2prox_cfg_preset_apply")) {
            if ((trust == 0 && count != 0) ||
                (trust == 1 && !lp_complete(count, added_seen)) || trust > 1)
                return false;
            trust++;
        } else if (!strcmp(token, "cl_lighting_preset_set_global_custom_name")) {
            token = COM_Parse(&q);
            if (strlen(token) != 1 || token[0] < '1' || token[0] > '4')
                return false;
            char title[Q2PX_LIGHTING_NAME_MAX];
            if (!lp_read_name(&q, title, sizeof(title)))
                return false;
        } else if (!strcmp(token, "set")) {
            if (trust != 1)
                return false;
            token = COM_Parse(&q);
            int i;
            for (i = 0; i < LP_COUNT; i++)
                if (!strcmp(token, lp_names[i]))
                    break;
            if (i == LP_COUNT && lp_is_retired(token)) {
                COM_Parse(&q);          /* its value: read past, never applied */
            } else {
                if (i == LP_COUNT || seen[i])
                    return false;
                token = COM_Parse(&q);
                double number;
                if (strlen(token) >= 64 || !lp_number(token, &number))
                    return false;
                if (out)
                    Q_strlcpy(out[i], token, 64);
                seen[i] = true;
                count++;
                added_seen += lp_added_value[i] != NULL;
            }
        } else {
            return false;
        }
        if (*COM_Parse(&q))
            return false;
    }
    return lp_complete(count, added_seen) && trust == 2;
}

static bool lp_snapshot(lp_values_t out)
{
    for (int i = 0; i < LP_COUNT; i++) {
        cvar_t *var = Cvar_FindVar(lp_names[i]);
        double number;
        if (!var || strlen(var->string) >= sizeof(out[i]) ||
            !lp_number(var->string, &number)) {
            Com_EPrintf("Lighting preset: invalid or missing %s.\n", lp_names[i]);
            return false;
        }
        Q_strlcpy(out[i], var->string, sizeof(out[i]));
    }
    return true;
}

static void lp_apply(const lp_values_t values)
{
    lp_values_t before;
    if (!lp_snapshot(before))
        return;
    int changed = 0, rejected = 0;
    const int old_cap = Q_clip(Cvar_VariableInteger("gl_emissive_lights_max_sources"), 0, 1024);
    /* Same trusted-change lifecycle as q2prox_cfg_preset_apply. No scope
     * switch, forced config save or registration/default changes. */
    CL_Q2ProxCfgArmTrustedReset();
    for (int i = 0; i < LP_COUNT; i++) {
        double want = 0, have = 0;
        lp_number(values[i], &want);
        lp_number(before[i], &have);
        if (want == have)
            continue;
        cvar_t *var = Cvar_FindVar(lp_names[i]);
        Cvar_SetByVar(var, values[i], FROM_CONSOLE);
        double applied;
        if (!lp_number(var->string, &applied) || applied != want) {
            rejected++;
            Com_EPrintf("Lighting preset: %s requested %s, retained %s.\n",
                        lp_names[i], values[i], var->string);
        }
        if (strcmp(before[i], var->string))
            changed++;
    }
    CL_Q2ProxCfgArmTrustedReset();
    int cache_rebuilt = 0;
    if (cl.bsp && old_cap != Q_clip(Cvar_VariableInteger("gl_emissive_lights_max_sources"), 0, 1024) &&
        !(cvar_modified & (CVAR_REFRESH | CVAR_FILES))) {
        CL_EmissiveLights_RebuildCache();
        cache_rebuilt = 1;
    }
    Com_Printf("lighting_preset applied=%d unchanged=%d rejected=%d cache_rebuilt=%d\n",
               changed, LP_COUNT - changed, rejected, cache_rebuilt);
}

static void lp_load_path(const char *path)
{
    void *raw = NULL;
    lp_values_t values;
    int len = FS_LoadFileEx(path, &raw, FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
    if (len <= 0 || !raw || strlen(raw) != len || !lp_parse(raw, values)) {
        Com_EPrintf("Lighting preset: missing or invalid snapshot %s.\n", path);
    } else {
        lp_apply(values);
    }
    if (raw)
        FS_FreeFile(raw);
}

#define LP_READ_FLAGS   (FS_TYPE_REAL | FS_PATH_BASE)
#define LP_WRITE_FLAGS  (FS_PATH_BASE)

static cvar_t *lp_slot_name[Q2PX_LIGHTING_SLOTS];

bool CL_LightingPreset_SlotValid(int slot)
{
    return slot >= 1 && slot <= Q2PX_LIGHTING_SLOTS;
}

static void lp_slot_path(int slot, char *path, size_t size)
{
    Q_snprintf(path, size, "q2pro-x/lighting_presets/lp_user_%d.cfg", slot);
}

static void lp_slot_temp_path(int slot, char *path, size_t size)
{
    char target[MAX_OSPATH];
    lp_slot_path(slot, target, sizeof(target));
    Q_snprintf(path, size, "%s.tmp", target);
}

static const char *lp_slot_name_cvar(int slot)
{
    return va("cl_lighting_user_preset_name_%d", slot);
}

static cvar_t *lp_slot_name_var(int slot)
{
    if (!CL_LightingPreset_SlotValid(slot))
        return NULL;
    if (!lp_slot_name[slot - 1])
        lp_slot_name[slot - 1] = Cvar_Get(lp_slot_name_cvar(slot), "", 0);
    return lp_slot_name[slot - 1];
}

/* The PO's preset names are CP1251 bytes by the inputField_t contract.  This
 * helper strips control bytes and trims, and never re-encodes: every byte
 * >= 32 passes through unchanged (Hard Rule #60). */
static void lp_name_clean(const char *src, char *dst, size_t size)
{
    const unsigned char *s = (const unsigned char *)(src ? src : "");
    size_t n = 0;

    if (!dst || size == 0)
        return;
    while (*s && *s <= 32)
        s++;
    for (; *s && n + 1 < size; s++) {
        if (*s < 32 || *s == 127)
            continue;
        dst[n++] = (char)*s;
    }
    while (n > 0 && (unsigned char)dst[n - 1] <= 32)
        n--;
    dst[n] = '\0';
}

static void lp_write_quoted(qhandle_t f, const char *value)
{
    const unsigned char *s = (const unsigned char *)(value ? value : "");

    FS_FPrintf(f, "\"");
    for (; *s; s++) {
        if (*s == '"' || *s == '\\')
            FS_FPrintf(f, "\\%c", *s);
        else if (*s >= 32 && *s != 127)
            FS_FPrintf(f, "%c", *s);
    }
    FS_FPrintf(f, "\"");
}

static void lp_write_set(qhandle_t f, const char *name, const char *value)
{
    FS_FPrintf(f, "set %s ", name);
    lp_write_quoted(f, value);
    FS_FPrintf(f, "\n");
}

static bool lp_parse_slot_name(const char *text, int slot,
                               char *out, size_t out_size)
{
    const char *p = text;

    if (!text || !out || out_size == 0)
        return false;
    while (p && *p) {
        char *tok = COM_Parse(&p);
        if (!tok || !*tok)
            break;
        if (strcmp(tok, "cl_lighting_preset_set_global_custom_name"))
            continue;
        tok = COM_Parse(&p);
        if (!tok || !*tok)
            return false;
        if (atoi(tok) != slot)
            continue;
        char title[Q2PX_LIGHTING_NAME_MAX];
        if (!lp_read_name(&p, title, sizeof(title)))
            return false;
        lp_name_clean(title, out, out_size);
        return out[0] != '\0';
    }
    return false;
}

static bool lp_load_slot_name(int slot, char *out, size_t out_size)
{
    char path[MAX_OSPATH];
    void *raw = NULL;
    int len;
    bool ok;

    lp_slot_path(slot, path, sizeof(path));
    len = FS_LoadFileEx(path, &raw, LP_READ_FLAGS, TAG_FILESYSTEM);
    if (len < 0 || !raw) {
        if (raw)
            FS_FreeFile(raw);
        if (out && out_size)
            out[0] = '\0';
        return false;
    }
    ok = lp_parse_slot_name((const char *)raw, slot, out, out_size);
    FS_FreeFile(raw);
    return ok;
}

void CL_LightingPreset_RefreshSlotNames(void)
{
    for (int slot = 1; slot <= Q2PX_LIGHTING_SLOTS; slot++) {
        cvar_t *var = lp_slot_name_var(slot);
        char name[Q2PX_LIGHTING_NAME_MAX];
        if (!var)
            continue;
        if (lp_load_slot_name(slot, name, sizeof(name)))
            Cvar_SetByVar(var, name, FROM_CODE);
        else
            Cvar_SetByVar(var, "", FROM_CODE);
    }
}

bool CL_LightingPreset_SlotDisplayName(int slot, char *out, size_t size)
{
    char clean[Q2PX_LIGHTING_NAME_MAX];
    cvar_t *var;

    if (!out || size == 0)
        return false;
    out[0] = '\0';
    if (!CL_LightingPreset_SlotValid(slot))
        return false;

    clean[0] = '\0';
    var = lp_slot_name_var(slot);
    if (var)
        lp_name_clean(var->string, clean, sizeof(clean));
    if (!clean[0])
        lp_load_slot_name(slot, clean, sizeof(clean));
    if (!clean[0])
        Q_strlcpy(clean, va("Lighting %d", slot), sizeof(clean));
    Q_strlcpy(out, clean, size);
    return true;
}

/* Rewrite ONLY the name metadata line of an existing slot, atomically.  When
 * the slot has no file yet a metadata-only stub is created, so a rename made
 * before the first save is not lost.  The rest of the file is copied through
 * byte for byte: a rename must never re-render the user's stored values.
 *
 * The PO's names are CP1251 bytes; nothing here re-encodes them (Hard Rule
 * #60).  The temp is opened in BINARY mode for the same reason the save is
 * (Hard Rule #51). */
static bool lp_rewrite_slot_name(int slot, const char *name)
{
    char path[MAX_OSPATH];
    char temp[MAX_OSPATH];
    void *raw = NULL;
    int len;
    qhandle_t f = 0;
    bool existed;

    if (!CL_LightingPreset_SlotValid(slot))
        return false;
    lp_slot_path(slot, path, sizeof(path));
    lp_slot_temp_path(slot, temp, sizeof(temp));

    len = FS_LoadFileEx(path, &raw, LP_READ_FLAGS, TAG_FILESYSTEM);
    existed = len > 0 && raw != NULL;

    if (FS_OpenFile(temp, &f, FS_MODE_WRITE | LP_WRITE_FLAGS) < 0 || !f) {
        if (raw)
            FS_FreeFile(raw);
        return false;
    }

    if (!existed) {
        FS_FPrintf(f, "// Q2PRO-X Lighting preset slot %d - name only.\n",
                   slot);
        lp_write_name_metadata(f, slot, name);
    } else {
        const char *p = (const char *)raw;
        bool wrote_name = false;
        while (*p) {
            const char *nl = strchr(p, '\n');
            size_t n = nl ? (size_t)(nl + 1 - p) : strlen(p);
            const char *token = p;
            const char *cmd = COM_Parse(&token);
            if (!strcmp(cmd, "cl_lighting_preset_set_global_custom_name")) {
                if (!wrote_name) {
                    lp_write_name_metadata(f, slot, name);
                    wrote_name = true;
                }
            } else if (strncmp(p, "// Preset:", 10)) {
                FS_Write(p, n, f);
            }
            p += n;
        }
        if (!wrote_name)
            lp_write_name_metadata(f, slot, name);
    }
    FS_CloseFile(f);
    void *verify = NULL;
    int verify_len = FS_LoadFileEx(temp, &verify, LP_READ_FLAGS, TAG_FILESYSTEM);
    char verify_name[Q2PX_LIGHTING_NAME_MAX] = "";
    lp_values_t old_values, new_values;
    bool good = verify_len > 0 && verify && strlen(verify) == verify_len;
    if (good) {
        lp_parse_slot_name(verify, slot, verify_name, sizeof(verify_name));
        good = !strcmp(name, verify_name);
    }
    if (good && existed && lp_parse(raw, old_values)) {
        good = lp_parse(verify, new_values);
        for (int i = 0; good && i < LP_COUNT; i++)
            good = !strcmp(old_values[i], new_values[i]);
    }
    if (verify)
        FS_FreeFile(verify);
    if (raw)
        FS_FreeFile(raw);
    if (!good) {
        FS_RemoveFileEx(temp, LP_WRITE_FLAGS);
        return false;
    }

    if (FS_ReplaceFileEx(temp, path, LP_WRITE_FLAGS)) {
        FS_RemoveFileEx(temp, LP_WRITE_FLAGS);
        return false;
    }
    return true;
}

int CL_LightingPreset_SlotCount(void)
{
    return Q2PX_LIGHTING_SLOTS;
}

const char *CL_LightingPreset_SlotNameCvar(int slot)
{
    return lp_slot_name_cvar(slot);
}

/* Two slots may not carry the same display name: a duplicate makes the list
 * unreadable and turns Save into a guess.  The modal repairs it instead. */
int CL_LightingPreset_FindNameDuplicate(int slot, const char *name)
{
    char clean[Q2PX_LIGHTING_NAME_MAX];

    lp_name_clean(name, clean, sizeof(clean));
    if (!clean[0])
        return 0;
    for (int other = 1; other <= Q2PX_LIGHTING_SLOTS; other++) {
        char have[Q2PX_LIGHTING_NAME_MAX];
        if (other == slot || !CL_LightingPreset_SlotExists(other))
            continue;
        if (!CL_LightingPreset_SlotDisplayName(other, have, sizeof(have)))
            continue;
        if (!Q_strcasecmp(have, clean))
            return other;
    }
    return 0;
}

bool CL_LightingPreset_CommitSlotName(int slot, const char *name)
{
    char clean[Q2PX_LIGHTING_NAME_MAX];
    cvar_t *var;

    if (!CL_LightingPreset_SlotValid(slot))
        return false;
    lp_name_clean(name, clean, sizeof(clean));
    if (CL_LightingPreset_FindNameDuplicate(slot, clean))
        return false;
    var = lp_slot_name_var(slot);
    /* A slot that already has a file keeps its name IN the file, so a rename
     * survives a restart even without a re-save.  A metadata-only stub is
     * created when the slot is still empty; loading one reports "save this
     * slot first" and changes no live cvar. */
    if (!lp_rewrite_slot_name(slot, clean)) {
        Com_EPrintf("Lighting preset: could not save the name.\n");
        return false;
    }
    if (var)
        Cvar_SetByVar(var, clean, FROM_CODE);
    return true;
}

bool CL_LightingPreset_SaveSlot(int slot, bool allow_overwrite)
{
    char target[MAX_OSPATH];
    char temp[MAX_OSPATH];
    char custom_name[Q2PX_LIGHTING_NAME_MAX];
    cvar_t *name_var;
    qhandle_t f = 0;
    void *check = NULL;
    int check_len;
    bool good;
    int ret;

    /* Slot validation happens BEFORE any filesystem action (TZ 9.3). */
    if (!CL_LightingPreset_SlotValid(slot)) {
        Com_Printf("lighting preset: slot must be 1..%d\n",
                   Q2PX_LIGHTING_SLOTS);
        return false;
    }
    if (!allow_overwrite && CL_LightingPreset_SlotExists(slot)) {
        Com_Printf("lighting preset: slot %d already exists\n", slot);
        return false;
    }

    lp_values_t values;
    if (!lp_snapshot(values))
        return false;

    lp_slot_path(slot, target, sizeof(target));
    lp_slot_temp_path(slot, temp, sizeof(temp));

    custom_name[0] = '\0';
    name_var = lp_slot_name_var(slot);
    if (name_var)
        lp_name_clean(name_var->string, custom_name, sizeof(custom_name));
    if (!custom_name[0])
        lp_load_slot_name(slot, custom_name, sizeof(custom_name));

    /* Binary mode ONLY.  The commit below compares the temp byte-for-byte
     * against what was rendered, so a text-mode LF -> CRLF translation would
     * refuse every save (Hard Rule #51). */
    if (FS_OpenFile(temp, &f, FS_MODE_WRITE | LP_WRITE_FLAGS) < 0 || !f) {
        Com_Printf("lighting preset: failed to open temp %s\n", temp);
        return false;
    }
    lp_write_snapshot(f, slot, custom_name);
    FS_CloseFile(f);

    /* Read the temp back before it becomes the preset: a short write or a
     * full disk is caught while the live slot is still untouched. */
    check_len = FS_LoadFileEx(temp, &check, LP_READ_FLAGS, TAG_FILESYSTEM);
    lp_values_t checked;
    good = check_len > 0 && check
        && strlen(check) == check_len && lp_parse(check, checked);
    for (int i = 0; good && i < LP_COUNT; i++)
        good = !strcmp(values[i], checked[i]);
    if (check)
        FS_FreeFile(check);
    if (!good) {
        FS_RemoveFileEx(temp, LP_WRITE_FLAGS);
        Com_Printf("lighting preset: the temp failed read-back validation\n");
        return false;
    }

    ret = allow_overwrite ? FS_ReplaceFileEx(temp, target, LP_WRITE_FLAGS)
                          : FS_RenameFileEx(temp, target, LP_WRITE_FLAGS);
    if (ret) {
        /* The live target is untouched; remove only our own temp sibling. */
        FS_RemoveFileEx(temp, LP_WRITE_FLAGS);
        Com_Printf("lighting preset: failed to commit slot %d\n", slot);
        return false;
    }
    CL_LightingPreset_RefreshSlotNames();
    return true;
}

static void lp_save_global_custom_f(void)
{
    int slot;

    if (Cmd_Argc() < 2) {
        Com_Printf("usage: %s <1..%d>\n", Cmd_Argv(0),
                   Q2PX_LIGHTING_SLOTS);
        return;
    }
    slot = atoi(Cmd_Argv(1));
    /* The console path always allows an overwrite; the menu path routes
     * through the confirmation modal instead. */
    if (CL_LightingPreset_SaveSlot(slot, true))
        Com_Printf("%s: slot %d saved\n", Cmd_Argv(0), slot);
}

static void lp_set_global_custom_name_f(void)
{
    int slot;

    if (Cmd_Argc() < 3) {
        Com_Printf("usage: %s <1..%d> \"name\"\n", Cmd_Argv(0),
                   Q2PX_LIGHTING_SLOTS);
        return;
    }
    slot = atoi(Cmd_Argv(1));
    if (!CL_LightingPreset_SlotValid(slot)) {
        Com_Printf("%s: slot must be 1..%d\n", Cmd_Argv(0),
                   Q2PX_LIGHTING_SLOTS);
        return;
    }
    CL_LightingPreset_CommitSlotName(slot, Cmd_Argv(2));
}

static void lp_write_name_metadata(qhandle_t f, int slot, const char *name)
{
    FS_FPrintf(f, "cl_lighting_preset_set_global_custom_name %d ", slot);
    lp_write_quoted(f, name);
    FS_FPrintf(f, "\n");
}

static void lp_write_snapshot(qhandle_t f, int slot, const char *name)
{
    FS_FPrintf(f, "// Q2PRO-X lighting snapshot, exactly the selected scope.\n");
    lp_write_name_metadata(f, slot, name);
    FS_FPrintf(f, "q2prox_cfg_preset_apply\n");
    for (int i = 0; i < LP_COUNT; i++)
        lp_write_set(f, lp_names[i], Cvar_VariableString(lp_names[i]));
    FS_FPrintf(f, "q2prox_cfg_preset_apply\n");
}

bool CL_LightingPreset_SlotExists(int slot)
{
    char path[MAX_OSPATH];
    if (!CL_LightingPreset_SlotValid(slot))
        return false;
    lp_slot_path(slot, path, sizeof(path));
    return FS_FileExistsEx(path, LP_READ_FLAGS);
}

bool CL_LightingPreset_SlotLoadable(int slot)
{
    char path[MAX_OSPATH];
    void *raw = NULL;
    if (!CL_LightingPreset_SlotValid(slot))
        return false;
    lp_slot_path(slot, path, sizeof(path));
    int len = FS_LoadFileEx(path, &raw, LP_READ_FLAGS, TAG_FILESYSTEM);
    bool good = len > 0 && raw && strlen(raw) == len && lp_parse(raw, NULL);
    if (raw)
        FS_FreeFile(raw);
    return good;
}

void CL_LightingPreset_LoadSlot(int slot)
{
    char path[MAX_OSPATH];
    if (!CL_LightingPreset_SlotValid(slot)) {
        Com_EPrintf("Lighting preset: slot must be 1..4.\n");
        return;
    }
    lp_slot_path(slot, path, sizeof(path));
    lp_load_path(path);
}

static void lp_load_global_custom_f(void)
{
    if (Cmd_Argc() != 2) {
        Com_Printf("usage: %s <1..4>\n", Cmd_Argv(0));
        return;
    }
    CL_LightingPreset_LoadSlot(atoi(Cmd_Argv(1)));
}

static void lp_load_factory_f(void)
{
    const char *id = Cmd_Argv(1);
    char path[MAX_QPATH];

    /* Factory data grows without recompiling the client. Only a short ASCII
     * identifier may select a file in the real baseq2 factory directory;
     * lp_load_path still validates the complete fixed lighting schema
     * (38 required cvars since gl_polyblend left it, 2026-10-03, plus the
     * 11 model group factors added 2026-10-31). */
    if (Cmd_Argc() != 2 || !*id || strlen(id) > 23)
        goto usage;
    for (const char *p = id; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_'))
            goto usage;
    }
    Q_snprintf(path, sizeof(path), "q2pro-x/lighting_presets/factory/lp_%s.cfg", id);
    lp_load_path(path);
    return;
usage:
    Com_Printf("usage: %s <factory_id: a-z, 0-9, underscore; 1..23 characters>\n", Cmd_Argv(0));
}

/* Read live values without saving configs, restarting or leaving the game.
 * Console output can be retained by the existing condump command. */
static void lp_dump_f(void)
{
    lp_values_t values;
    if (!lp_snapshot(values))
        return;
    Com_Printf("lighting_snapshot_begin count=%d\nq2prox_cfg_preset_apply\n", LP_COUNT);
    for (int i = 0; i < LP_COUNT; i++)
        Com_Printf("set %s \"%s\"\n", lp_names[i], values[i]);
    Com_Printf("q2prox_cfg_preset_apply\nlighting_snapshot_end\n");
}

void CL_LightingPreset_Init(void)
{
    Cmd_AddCommand("cl_lighting_preset_load_factory", lp_load_factory_f);
    Cmd_AddCommand("cl_lighting_preset_load_global_custom", lp_load_global_custom_f);
    Cmd_AddCommand("cl_lighting_preset_save_global_custom", lp_save_global_custom_f);
    Cmd_AddCommand("cl_lighting_preset_set_global_custom_name", lp_set_global_custom_name_f);
    Cmd_AddCommand("cl_lighting_preset_dump", lp_dump_f);
    CL_LightingPreset_RefreshSlotNames();
}
