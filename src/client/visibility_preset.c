/* Q2PRO-X visibility preset domain: fixed scope, apply-only, four shared slots. */
#include "client.h"
#include "visibility_preset.h"
#include "vis_items.h"
#include <math.h>

#define VISIBILITY_CVAR(name) name,
static const char *const vp_names[] = {
#include "visibility_preset_names.inc"
};
#undef VISIBILITY_CVAR
#define VP_COUNT ((int)q_countof(vp_names))
#define VP_MODEL_LIMIT 128
#define VP_MODEL_PREFIX "cl_vis_player_model_color_"
typedef struct { char name[MAX_QPATH], value[64]; } vp_model_t;
typedef struct {
    char fixed[VP_COUNT][64];
    int nmodels;
    vp_model_t models[VP_MODEL_LIMIT];
} vp_values_t;
static bool vp_parse(const char *text, vp_values_t *out);
static bool vp_snapshot(vp_values_t *out);
static void vp_write_snapshot(qhandle_t f, int slot, const char *name);
static void vp_write_name_metadata(qhandle_t f, int slot, const char *name);

static bool vp_read_name(const char **p, char *out, size_t size)
{
    const char *s = *p;
    size_t n = 0;
    while (s && *s && (unsigned char)*s <= 32) s++;
    if (!s || *s++ != '"') return false;
    while (*s && *s != '"') {
        if (*s == '\\' && (s[1] == '\\' || s[1] == '"')) s++;
        if ((unsigned char)*s < 32 || n + 1 >= size) return false;
        out[n++] = *s++;
    }
    if (*s != '"') return false;
    out[n] = 0; *p = s + 1;
    return true;
}

static bool vp_number(const char *text, double *out)
{
    char *end;
    double value = strtod(text, &end);
    if (end == text || *end || !isfinite(value) || !isfinite((float)value)) return false;
    *out = value;
    return true;
}

static bool vp_color(const char *s)
{
    if (!*s || !strcmp(s, "global")) return true;
    if (*s == '#' && strlen(s) == 7) {
        for (int i = 1; i < 7; i++)
            if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') || (s[i] >= 'A' && s[i] <= 'F'))) return false;
        return true;
    }
    int r, g, b; char tail;
    return sscanf(s, "%d %d %d %c", &r, &g, &b, &tail) == 3;
}

static bool vp_value(int i, const char *s)
{
    double number;
    if (!strncmp(vp_names[i], "gl_bloom_", 9) && strstr(vp_names[i], "_percent"))
        return strlen(s) < 64 && vp_number(s, &number) && number >= 0.0 && number <= 100.0;
    return strlen(s) < 64 && (strstr(vp_names[i], "_color") ? vp_color(s) : vp_number(s, &number));
}

static bool vp_same(int i, const char *a, const char *b)
{
    double x, y;
    if (!strstr(vp_names[i], "_color") && vp_number(a, &x) && vp_number(b, &y)) return x == y;
    return !strcmp(a, b);
}

static bool vp_model_name(const char *name)
{
    const size_t n = strlen(VP_MODEL_PREFIX);
    if (strncmp(name, VP_MODEL_PREFIX, n) || !name[n] || strlen(name) >= MAX_QPATH) return false;
    for (const char *p = name + n; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_')) return false;
    return true;
}

static int vp_model_compare(const void *a, const void *b)
{
    return strcmp(((const vp_model_t *)a)->name, ((const vp_model_t *)b)->name);
}

static bool vp_parse(const char *text, vp_values_t *out)
{
    vp_values_t parsed = {0};
    bool seen[VP_COUNT] = {false};
    int count = 0, trust = 0;
    /* Older snapshots preserve their original appearance: the old outline
     * switch defaults to 0 and newly introduced category gains to 100.
     * All pre-existing required fields remain mandatory. */
    bool optional[VP_COUNT] = {false};
    for (int i = 0; i < VP_COUNT; i++) {
        const char *value = NULL;
        if (!strcmp(vp_names[i], "cl_vis_player_parts_no_shell")) value = "0";
        if (!strncmp(vp_names[i], "gl_bloom_", 9) && strstr(vp_names[i], "_percent")) value = "100";
        if (value) { optional[i] = true; Q_strlcpy(parsed.fixed[i], value, sizeof(parsed.fixed[i])); }
    }
    const char *p = text;
    while (p && *p) {
        char line[512];
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= sizeof(line)) return false;
        memcpy(line, p, len); line[len] = 0; p += len + (nl != NULL);
        const char *q = line, *token = COM_Parse(&q);
        if (!*token) continue;
        if (!strcmp(token, "q2prox_cfg_preset_apply")) {
            if (trust == 1)
                for (int i = 0; i < VP_COUNT; i++)
                    if (optional[i] && !seen[i]) count++;
            if ((trust == 0 && count != 0) || (trust == 1 && count != VP_COUNT) || trust > 1) return false;
            trust++;
        } else if (!strcmp(token, "cl_visibility_preset_set_global_custom_name")) {
            token = COM_Parse(&q);
            if (strlen(token) != 1 || token[0] < '1' || token[0] > '4') return false;
            char title[Q2PX_VISIBILITY_NAME_MAX];
            if (!vp_read_name(&q, title, sizeof(title))) return false;
        } else if (!strcmp(token, "set")) {
            if (trust != 1) return false;
            char name[MAX_QPATH];
            token = COM_Parse(&q);
            if (strlen(token) >= sizeof(name)) return false;
            Q_strlcpy(name, token, sizeof(name));
            int i;
            for (i = 0; i < VP_COUNT; i++) if (!strcmp(name, vp_names[i])) break;
            token = COM_Parse(&q);
            if (i < VP_COUNT) {
                if (seen[i] || !vp_value(i, token)) return false;
                Q_strlcpy(parsed.fixed[i], token, sizeof(parsed.fixed[i]));
                seen[i] = true; count++;
            } else {
                if (!vp_model_name(name) || strlen(token) >= 64 || !vp_color(token) || parsed.nmodels == VP_MODEL_LIMIT) return false;
                for (i = 0; i < parsed.nmodels; i++) if (!strcmp(name, parsed.models[i].name)) return false;
                vp_model_t *m = &parsed.models[parsed.nmodels++];
                Q_strlcpy(m->name, name, sizeof(m->name));
                Q_strlcpy(m->value, token, sizeof(m->value));
            }
        } else return false;
        if (*COM_Parse(&q)) return false;
    }
    if (count != VP_COUNT || trust != 2) return false;
    qsort(parsed.models, parsed.nmodels, sizeof(parsed.models[0]), vp_model_compare);
    if (out) *out = parsed;
    return true;
}

static bool vp_snapshot(vp_values_t *out)
{
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < VP_COUNT; i++) {
        cvar_t *v = Cvar_FindVar(vp_names[i]);
        if (!v || !vp_value(i, v->string)) {
            Com_EPrintf("Visibility preset: invalid or missing %s.\n", vp_names[i]);
            return false;
        }
        Q_strlcpy(out->fixed[i], v->string, sizeof(out->fixed[i]));
    }
    for (cvar_t *v = cvar_vars; v; v = v->next) {
        if (!vp_model_name(v->name) || !v->string[0]) continue;
        if (out->nmodels == VP_MODEL_LIMIT || strlen(v->string) >= 64 || !vp_color(v->string)) {
            Com_EPrintf("Visibility preset: invalid/too many model colours.\n");
            return false;
        }
        vp_model_t *m = &out->models[out->nmodels++];
        Q_strlcpy(m->name, v->name, sizeof(m->name));
        Q_strlcpy(m->value, v->string, sizeof(m->value));
    }
    qsort(out->models, out->nmodels, sizeof(out->models[0]), vp_model_compare);
    return true;
}

static bool vp_equal(const vp_values_t *a, const vp_values_t *b)
{
    if (a->nmodels != b->nmodels) return false;
    for (int i = 0; i < VP_COUNT; i++) if (strcmp(a->fixed[i], b->fixed[i])) return false;
    for (int i = 0; i < a->nmodels; i++)
        if (strcmp(a->models[i].name, b->models[i].name) || strcmp(a->models[i].value, b->models[i].value)) return false;
    return true;
}

static void vp_apply(const vp_values_t *values)
{
    vp_values_t before;
    if (!vp_snapshot(&before)) return;
    int changed = 0, rejected = 0, model_changes = 0;
    CL_Q2ProxCfgArmTrustedReset();
    for (int i = 0; i < VP_COUNT; i++) {
        if (vp_same(i, values->fixed[i], before.fixed[i])) continue;
        cvar_t *v = Cvar_FindVar(vp_names[i]);
        Cvar_SetByVar(v, values->fixed[i], FROM_CONSOLE);
        if (!vp_same(i, values->fixed[i], v->string)) {
            rejected++;
            Com_EPrintf("Visibility preset: %s requested %s, retained %s.\n", vp_names[i], values->fixed[i], v->string);
        }
        if (strcmp(before.fixed[i], v->string)) changed++;
    }
    /* A snapshot replaces the model-colour map, including Auto for models
     * absent from it. Use the existing owner API and its normal save flags. */
    for (int i = 0; i < before.nmodels; i++) {
        int j;
        for (j = 0; j < values->nmodels; j++) if (!strcmp(before.models[i].name, values->models[j].name)) break;
        if (j == values->nmodels) {
            VI_SetPlayerModelColor(before.models[i].name + strlen(VP_MODEL_PREFIX), "", FROM_CONSOLE);
            model_changes++;
        }
    }
    for (int i = 0; i < values->nmodels; i++) {
        const vp_model_t *m = &values->models[i];
        if (!strcmp(Cvar_VariableString(m->name), m->value)) continue;
        VI_SetPlayerModelColor(m->name + strlen(VP_MODEL_PREFIX), m->value, FROM_CONSOLE);
        model_changes++;
    }
    CL_Q2ProxCfgArmTrustedReset();
    Com_Printf("visibility_preset applied=%d unchanged=%d rejected=%d model_changes=%d\n", changed, VP_COUNT - changed, rejected, model_changes);
}

/* Randomize the same domain that the preset writer owns. Numeric entries use
 * menu steps; unlisted numbers are the highlight enable switches, forced on.
 * Zero-strength choices are excluded so an enabled layer stays visible. */
static const struct {
    const char *name;
    int first, last;
    double step;
} vp_random_ranges[] = {
    { "cl_vis_overlay_batch",             0,   1, 1     },
    { "cl_vis_items_style",               1,   3, 1     },
    { "cl_vis_items_alpha",               1,  20, 0.05  },
    { "cl_vis_items_shell_alpha",         1,  20, 0.05  },
    { "cl_vis_items_shell_scale",         1, 400, 0.01  },
    { "cl_vis_items_brightness",          1, 200, 0.05  },
    { "cl_vis_items_scale",              10, 500, 0.01  },
    { "cl_vis_weapons_scale",            10, 500, 0.01  },
    { "cl_vis_players_mode",              1,   7, 1     },
    { "cl_vis_players_style",             1,   3, 1     },
    { "cl_vis_players_alpha",             1,  20, 0.05  },
    { "cl_vis_players_shell_alpha",       1,  20, 0.05  },
    { "cl_vis_players_shell_scale",       1,  10, 0.005 },
    { "cl_vis_players_scale",            10, 500, 0.01  },
    { "cl_vis_players_brightness",        1, 200, 0.05  },
    { "cl_vis_player_parts_source",       0,   1, 3     },
    { "cl_vis_player_parts_weapon_source",0,   1, 1     },
    { "cl_vis_player_parts_alpha",        1,  20, 0.05  },
    { "cl_vis_player_parts_replace_tint", 0,   1, 1     },
    { "cl_vis_player_parts_no_shell",     0,   1, 1     },
    { "cl_vis_player_parts_head_start", 120, 196, 0.005 },
    { "cl_vis_player_parts_softness",     1,  40, 0.005 },
    { "cl_vis_player_parts_legs_end",    40, 130, 0.005 },
    { "cl_vis_players_auto_fallback",     1,   2, 1     },
    { "cl_vis_players_duel_hold_ms",      1,  30, 100   },
    { "cl_vis_players_team_source",       1,   2, 1     },
    { "cl_vis_players_team_fallback",     1,   3, 1     },
    { "cl_vis_players_team_hold_ms",      1,  30, 100   },
    { "gl_bloom",                         1,   8, 1     },
    { "gl_bloom_strength",                1,  30, 0.1   },
    { "gl_bloom_threshold",               0,  20, 0.05  },
    { "gl_bloom_sigma",                   2,  24, 0.5   },
    { "gl_glowmap_intensity",             1,  20, 0.1   }
};

static void vp_random_color(char *value, size_t size)
{
    Q_snprintf(value, size, "#%06x", (unsigned)Q_rand_uniform(0x1000000));
}

static bool vp_generate(vp_values_t *values)
{
    if (!vp_snapshot(values)) return false;
    for (int i = 0; i < VP_COUNT; i++) {
        const char *name = vp_names[i];
        char *value = values->fixed[i];
        size_t size = sizeof(values->fixed[i]);
        if (strstr(name, "_color")) {
            vp_random_color(value, size);
        } else if (!strncmp(name, "gl_bloom_", 9) && strstr(name, "_percent")) {
            Q_snprintf(value, size, "%u", 1u + Q_rand_uniform(100));
        } else {
            Q_strlcpy(value, !strcmp(name, "cl_noglow") ? "0" : "1", size);
            for (int j = 0; j < q_countof(vp_random_ranges); j++) {
                if (strcmp(name, vp_random_ranges[j].name)) continue;
                int units = vp_random_ranges[j].first +
                    Q_rand_uniform(vp_random_ranges[j].last - vp_random_ranges[j].first + 1);
                Q_snprintf(value, size, "%.3f", units * vp_random_ranges[j].step);
                break;
            }
        }
    }
    /* Model mode must work even if no per-model colour has been saved yet. */
    static const char *const stock_models[] = { "male", "female", "cyborg" };
    for (int i = 0; i < q_countof(stock_models); i++) {
        char name[MAX_QPATH];
        Q_snprintf(name, sizeof(name), VP_MODEL_PREFIX "%s", stock_models[i]);
        int j;
        for (j = 0; j < values->nmodels; j++) if (!strcmp(name, values->models[j].name)) break;
        if (j < values->nmodels) continue;
        if (values->nmodels == VP_MODEL_LIMIT) {
            Com_EPrintf("Visibility generator: too many model colour overrides.\n");
            return false;
        }
        Q_strlcpy(values->models[values->nmodels++].name, name, sizeof(values->models[0].name));
    }
    for (int i = 0; i < values->nmodels; i++)
        vp_random_color(values->models[i].value, sizeof(values->models[i].value));
    qsort(values->models, values->nmodels, sizeof(values->models[0]), vp_model_compare);
    return true;
}

static void vp_generate_f(void)
{
    vp_values_t values;
    if (vp_generate(&values)) vp_apply(&values);
}


static void vp_load_path(const char *path)
{
    void *raw = NULL;
    vp_values_t values;
    int len = FS_LoadFileEx(path, &raw, FS_TYPE_REAL | FS_PATH_BASE, TAG_FILESYSTEM);
    if (len <= 0 || !raw || strlen(raw) != len || !vp_parse(raw, &values)) {
        Com_EPrintf("Visibility preset: missing or invalid snapshot %s.\n", path);
    } else {
        vp_apply(&values);
    }
    if (raw)
        FS_FreeFile(raw);
}

#define VP_READ_FLAGS   (FS_TYPE_REAL | FS_PATH_BASE)
#define VP_WRITE_FLAGS  (FS_PATH_BASE)

static cvar_t *vp_slot_name[Q2PX_VISIBILITY_SLOTS];

bool CL_VisibilityPreset_SlotValid(int slot)
{
    return slot >= 1 && slot <= Q2PX_VISIBILITY_SLOTS;
}

static void vp_slot_path(int slot, char *path, size_t size)
{
    Q_snprintf(path, size, "q2pro-x/visibility_presets/vp_user_%d.cfg", slot);
}

static void vp_slot_temp_path(int slot, char *path, size_t size)
{
    char target[MAX_OSPATH];
    vp_slot_path(slot, target, sizeof(target));
    Q_snprintf(path, size, "%s.tmp", target);
}

static const char *vp_slot_name_cvar(int slot)
{
    return va("cl_visibility_user_preset_name_%d", slot);
}

static cvar_t *vp_slot_name_var(int slot)
{
    if (!CL_VisibilityPreset_SlotValid(slot))
        return NULL;
    if (!vp_slot_name[slot - 1])
        vp_slot_name[slot - 1] = Cvar_Get(vp_slot_name_cvar(slot), "", 0);
    return vp_slot_name[slot - 1];
}

/* The PO's preset names are CP1251 bytes by the inputField_t contract.  This
 * helper strips control bytes and trims, and never re-encodes: every byte
 * >= 32 passes through unchanged (Hard Rule #60). */
static void vp_name_clean(const char *src, char *dst, size_t size)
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

static void vp_write_quoted(qhandle_t f, const char *value)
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

static void vp_write_set(qhandle_t f, const char *name, const char *value)
{
    FS_FPrintf(f, "set %s ", name);
    vp_write_quoted(f, value);
    FS_FPrintf(f, "\n");
}

static bool vp_parse_slot_name(const char *text, int slot,
                               char *out, size_t out_size)
{
    const char *p = text;

    if (!text || !out || out_size == 0)
        return false;
    while (p && *p) {
        char *tok = COM_Parse(&p);
        if (!tok || !*tok)
            break;
        if (strcmp(tok, "cl_visibility_preset_set_global_custom_name"))
            continue;
        tok = COM_Parse(&p);
        if (!tok || !*tok)
            return false;
        if (atoi(tok) != slot)
            continue;
        char title[Q2PX_VISIBILITY_NAME_MAX];
        if (!vp_read_name(&p, title, sizeof(title)))
            return false;
        vp_name_clean(title, out, out_size);
        return out[0] != '\0';
    }
    return false;
}

static bool vp_load_slot_name(int slot, char *out, size_t out_size)
{
    char path[MAX_OSPATH];
    void *raw = NULL;
    int len;
    bool ok;

    vp_slot_path(slot, path, sizeof(path));
    len = FS_LoadFileEx(path, &raw, VP_READ_FLAGS, TAG_FILESYSTEM);
    if (len < 0 || !raw) {
        if (raw)
            FS_FreeFile(raw);
        if (out && out_size)
            out[0] = '\0';
        return false;
    }
    ok = vp_parse_slot_name((const char *)raw, slot, out, out_size);
    FS_FreeFile(raw);
    return ok;
}

void CL_VisibilityPreset_RefreshSlotNames(void)
{
    for (int slot = 1; slot <= Q2PX_VISIBILITY_SLOTS; slot++) {
        cvar_t *var = vp_slot_name_var(slot);
        char name[Q2PX_VISIBILITY_NAME_MAX];
        if (!var)
            continue;
        if (vp_load_slot_name(slot, name, sizeof(name)))
            Cvar_SetByVar(var, name, FROM_CODE);
        else
            Cvar_SetByVar(var, "", FROM_CODE);
    }
}

bool CL_VisibilityPreset_SlotDisplayName(int slot, char *out, size_t size)
{
    char clean[Q2PX_VISIBILITY_NAME_MAX];
    cvar_t *var;

    if (!out || size == 0)
        return false;
    out[0] = '\0';
    if (!CL_VisibilityPreset_SlotValid(slot))
        return false;

    clean[0] = '\0';
    var = vp_slot_name_var(slot);
    if (var)
        vp_name_clean(var->string, clean, sizeof(clean));
    if (!clean[0])
        vp_load_slot_name(slot, clean, sizeof(clean));
    if (!clean[0])
        Q_strlcpy(clean, va("Visibility %d", slot), sizeof(clean));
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
static bool vp_rewrite_slot_name(int slot, const char *name)
{
    char path[MAX_OSPATH];
    char temp[MAX_OSPATH];
    void *raw = NULL;
    int len;
    qhandle_t f = 0;
    bool existed;

    if (!CL_VisibilityPreset_SlotValid(slot))
        return false;
    vp_slot_path(slot, path, sizeof(path));
    vp_slot_temp_path(slot, temp, sizeof(temp));

    len = FS_LoadFileEx(path, &raw, VP_READ_FLAGS, TAG_FILESYSTEM);
    existed = len > 0 && raw != NULL;

    if (FS_OpenFile(temp, &f, FS_MODE_WRITE | VP_WRITE_FLAGS) < 0 || !f) {
        if (raw)
            FS_FreeFile(raw);
        return false;
    }

    if (!existed) {
        FS_FPrintf(f, "// Q2PRO-X Visibility preset slot %d - name only.\n",
                   slot);
        vp_write_name_metadata(f, slot, name);
    } else {
        const char *p = (const char *)raw;
        bool wrote_name = false;
        while (*p) {
            const char *nl = strchr(p, '\n');
            size_t n = nl ? (size_t)(nl + 1 - p) : strlen(p);
            const char *token = p;
            const char *cmd = COM_Parse(&token);
            if (!strcmp(cmd, "cl_visibility_preset_set_global_custom_name")) {
                if (!wrote_name) {
                    vp_write_name_metadata(f, slot, name);
                    wrote_name = true;
                }
            } else if (strncmp(p, "// Preset:", 10)) {
                FS_Write(p, n, f);
            }
            p += n;
        }
        if (!wrote_name)
            vp_write_name_metadata(f, slot, name);
    }
    FS_CloseFile(f);
    void *verify = NULL;
    int verify_len = FS_LoadFileEx(temp, &verify, VP_READ_FLAGS, TAG_FILESYSTEM);
    char verify_name[Q2PX_VISIBILITY_NAME_MAX] = "";
    vp_values_t old_values, new_values;
    bool good = verify_len > 0 && verify && strlen(verify) == verify_len;
    if (good) {
        vp_parse_slot_name(verify, slot, verify_name, sizeof(verify_name));
        good = !strcmp(name, verify_name);
    }
    if (good && existed && vp_parse(raw, &old_values)) {
        good = vp_parse(verify, &new_values);
        if (good) good = vp_equal(&old_values, &new_values);
    }
    if (verify)
        FS_FreeFile(verify);
    if (raw)
        FS_FreeFile(raw);
    if (!good) {
        FS_RemoveFileEx(temp, VP_WRITE_FLAGS);
        return false;
    }

    if (FS_ReplaceFileEx(temp, path, VP_WRITE_FLAGS)) {
        FS_RemoveFileEx(temp, VP_WRITE_FLAGS);
        return false;
    }
    return true;
}

int CL_VisibilityPreset_SlotCount(void)
{
    return Q2PX_VISIBILITY_SLOTS;
}

const char *CL_VisibilityPreset_SlotNameCvar(int slot)
{
    return vp_slot_name_cvar(slot);
}

/* Two slots may not carry the same display name: a duplicate makes the list
 * unreadable and turns Save into a guess.  The modal repairs it instead. */
int CL_VisibilityPreset_FindNameDuplicate(int slot, const char *name)
{
    char clean[Q2PX_VISIBILITY_NAME_MAX];

    vp_name_clean(name, clean, sizeof(clean));
    if (!clean[0])
        return 0;
    for (int other = 1; other <= Q2PX_VISIBILITY_SLOTS; other++) {
        char have[Q2PX_VISIBILITY_NAME_MAX];
        if (other == slot || !CL_VisibilityPreset_SlotExists(other))
            continue;
        if (!CL_VisibilityPreset_SlotDisplayName(other, have, sizeof(have)))
            continue;
        if (!Q_strcasecmp(have, clean))
            return other;
    }
    return 0;
}

bool CL_VisibilityPreset_CommitSlotName(int slot, const char *name)
{
    char clean[Q2PX_VISIBILITY_NAME_MAX];
    cvar_t *var;

    if (!CL_VisibilityPreset_SlotValid(slot))
        return false;
    vp_name_clean(name, clean, sizeof(clean));
    if (CL_VisibilityPreset_FindNameDuplicate(slot, clean))
        return false;
    var = vp_slot_name_var(slot);
    /* A slot that already has a file keeps its name IN the file, so a rename
     * survives a restart even without a re-save.  A metadata-only stub is
     * created when the slot is still empty; loading one reports "save this
     * slot first" and changes no live cvar. */
    if (!vp_rewrite_slot_name(slot, clean)) {
        Com_EPrintf("Visibility preset: could not save the name.\n");
        return false;
    }
    if (var)
        Cvar_SetByVar(var, clean, FROM_CODE);
    return true;
}

bool CL_VisibilityPreset_SaveSlot(int slot, bool allow_overwrite)
{
    char target[MAX_OSPATH];
    char temp[MAX_OSPATH];
    char custom_name[Q2PX_VISIBILITY_NAME_MAX];
    cvar_t *name_var;
    qhandle_t f = 0;
    void *check = NULL;
    int check_len;
    bool good;
    int ret;

    /* Slot validation happens BEFORE any filesystem action (TZ 9.3). */
    if (!CL_VisibilityPreset_SlotValid(slot)) {
        Com_Printf("visibility preset: slot must be 1..%d\n",
                   Q2PX_VISIBILITY_SLOTS);
        return false;
    }
    if (!allow_overwrite && CL_VisibilityPreset_SlotExists(slot)) {
        Com_Printf("visibility preset: slot %d already exists\n", slot);
        return false;
    }

    vp_values_t values;
    if (!vp_snapshot(&values))
        return false;

    vp_slot_path(slot, target, sizeof(target));
    vp_slot_temp_path(slot, temp, sizeof(temp));

    custom_name[0] = '\0';
    name_var = vp_slot_name_var(slot);
    if (name_var)
        vp_name_clean(name_var->string, custom_name, sizeof(custom_name));
    if (!custom_name[0])
        vp_load_slot_name(slot, custom_name, sizeof(custom_name));

    /* Binary mode ONLY.  The commit below compares the temp byte-for-byte
     * against what was rendered, so a text-mode LF -> CRLF translation would
     * refuse every save (Hard Rule #51). */
    if (FS_OpenFile(temp, &f, FS_MODE_WRITE | VP_WRITE_FLAGS) < 0 || !f) {
        Com_Printf("visibility preset: failed to open temp %s\n", temp);
        return false;
    }
    vp_write_snapshot(f, slot, custom_name);
    FS_CloseFile(f);

    /* Read the temp back before it becomes the preset: a short write or a
     * full disk is caught while the live slot is still untouched. */
    check_len = FS_LoadFileEx(temp, &check, VP_READ_FLAGS, TAG_FILESYSTEM);
    vp_values_t checked;
    good = check_len > 0 && check
        && strlen(check) == check_len && vp_parse(check, &checked);
    if (good) good = vp_equal(&values, &checked);
    if (check)
        FS_FreeFile(check);
    if (!good) {
        FS_RemoveFileEx(temp, VP_WRITE_FLAGS);
        Com_Printf("visibility preset: the temp failed read-back validation\n");
        return false;
    }

    ret = allow_overwrite ? FS_ReplaceFileEx(temp, target, VP_WRITE_FLAGS)
                          : FS_RenameFileEx(temp, target, VP_WRITE_FLAGS);
    if (ret) {
        /* The live target is untouched; remove only our own temp sibling. */
        FS_RemoveFileEx(temp, VP_WRITE_FLAGS);
        Com_Printf("visibility preset: failed to commit slot %d\n", slot);
        return false;
    }
    CL_VisibilityPreset_RefreshSlotNames();
    return true;
}

static void vp_save_global_custom_f(void)
{
    int slot;

    if (Cmd_Argc() < 2) {
        Com_Printf("usage: %s <1..%d>\n", Cmd_Argv(0),
                   Q2PX_VISIBILITY_SLOTS);
        return;
    }
    slot = atoi(Cmd_Argv(1));
    /* The console path always allows an overwrite; the menu path routes
     * through the confirmation modal instead. */
    if (CL_VisibilityPreset_SaveSlot(slot, true))
        Com_Printf("%s: slot %d saved\n", Cmd_Argv(0), slot);
}

static void vp_set_global_custom_name_f(void)
{
    int slot;

    if (Cmd_Argc() < 3) {
        Com_Printf("usage: %s <1..%d> \"name\"\n", Cmd_Argv(0),
                   Q2PX_VISIBILITY_SLOTS);
        return;
    }
    slot = atoi(Cmd_Argv(1));
    if (!CL_VisibilityPreset_SlotValid(slot)) {
        Com_Printf("%s: slot must be 1..%d\n", Cmd_Argv(0),
                   Q2PX_VISIBILITY_SLOTS);
        return;
    }
    CL_VisibilityPreset_CommitSlotName(slot, Cmd_Argv(2));
}

static void vp_write_name_metadata(qhandle_t f, int slot, const char *name)
{
    FS_FPrintf(f, "cl_visibility_preset_set_global_custom_name %d ", slot);
    vp_write_quoted(f, name);
    FS_FPrintf(f, "\n");
}

static void vp_write_snapshot(qhandle_t f, int slot, const char *name)
{
    FS_FPrintf(f, "// Q2PRO-X visibility snapshot, exactly the selected scope.\n");
    vp_write_name_metadata(f, slot, name);
    FS_FPrintf(f, "q2prox_cfg_preset_apply\n");
    vp_values_t values;
    if (!vp_snapshot(&values)) return;
    for (int i = 0; i < VP_COUNT; i++)
        vp_write_set(f, vp_names[i], values.fixed[i]);
    for (int i = 0; i < values.nmodels; i++)
        vp_write_set(f, values.models[i].name, values.models[i].value);
    FS_FPrintf(f, "q2prox_cfg_preset_apply\n");
}

bool CL_VisibilityPreset_SlotExists(int slot)
{
    char path[MAX_OSPATH];
    if (!CL_VisibilityPreset_SlotValid(slot))
        return false;
    vp_slot_path(slot, path, sizeof(path));
    return FS_FileExistsEx(path, VP_READ_FLAGS);
}

bool CL_VisibilityPreset_SlotLoadable(int slot)
{
    char path[MAX_OSPATH];
    void *raw = NULL;
    if (!CL_VisibilityPreset_SlotValid(slot))
        return false;
    vp_slot_path(slot, path, sizeof(path));
    int len = FS_LoadFileEx(path, &raw, VP_READ_FLAGS, TAG_FILESYSTEM);
    bool good = len > 0 && raw && strlen(raw) == len && vp_parse(raw, NULL);
    if (raw)
        FS_FreeFile(raw);
    return good;
}

void CL_VisibilityPreset_LoadSlot(int slot)
{
    char path[MAX_OSPATH];
    if (!CL_VisibilityPreset_SlotValid(slot)) {
        Com_EPrintf("Visibility preset: slot must be 1..4.\n");
        return;
    }
    vp_slot_path(slot, path, sizeof(path));
    vp_load_path(path);
}

static void vp_load_global_custom_f(void)
{
    if (Cmd_Argc() != 2) {
        Com_Printf("usage: %s <1..4>\n", Cmd_Argv(0));
        return;
    }
    CL_VisibilityPreset_LoadSlot(atoi(Cmd_Argv(1)));
}

static void vp_load_factory_f(void)
{
    const char *id = Cmd_Argv(1);
    char path[MAX_OSPATH];

    /* Factory data grows without recompiling the client. Only a short ASCII
     * identifier may select a file in the real baseq2 factory directory;
     * vp_load_path still validates the complete selected schema and optional model colours. */
    if (Cmd_Argc() != 2 || !*id || strlen(id) > 23)
        goto usage;
    for (const char *p = id; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_'))
            goto usage;
    }
    Q_snprintf(path, sizeof(path), "q2pro-x/visibility_presets/factory/vp_%s.cfg", id);
    vp_load_path(path);
    return;
usage:
    Com_Printf("usage: %s <factory_id: a-z, 0-9, underscore; 1..23 characters>\n", Cmd_Argv(0));
}

/* Read live values without saving configs, restarting or leaving the game.
 * Console output can be retained by the existing condump command. */
static void vp_dump_f(void)
{
    vp_values_t values;
    if (!vp_snapshot(&values)) return;
    Com_Printf("visibility_snapshot_begin count=%d models=%d\nq2prox_cfg_preset_apply\n", VP_COUNT, values.nmodels);
    for (int i = 0; i < VP_COUNT; i++)
        Com_Printf("set %s \"%s\"\n", vp_names[i], values.fixed[i]);
    for (int i = 0; i < values.nmodels; i++)
        Com_Printf("set %s \"%s\"\n", values.models[i].name, values.models[i].value);
    Com_Printf("q2prox_cfg_preset_apply\nvisibility_snapshot_end\n");
}

void CL_VisibilityPreset_Init(void)
{
    Cmd_AddCommand("cl_visibility_preset_load_factory", vp_load_factory_f);
    Cmd_AddCommand("cl_visibility_preset_load_global_custom", vp_load_global_custom_f);
    Cmd_AddCommand("cl_visibility_preset_save_global_custom", vp_save_global_custom_f);
    Cmd_AddCommand("cl_visibility_preset_set_global_custom_name", vp_set_global_custom_name_f);
    Cmd_AddCommand("cl_visibility_preset_dump", vp_dump_f);
    Cmd_AddCommand("cl_visibility_preset_generate", vp_generate_f);
    CL_VisibilityPreset_RefreshSlotNames();
}
