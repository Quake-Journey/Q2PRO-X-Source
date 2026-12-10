/*
Copyright (C) 2026 Q2PRO-X

OpenTDM-X integration host: installed generation, catalog-driven desired
settings (cl_otx_cfg_<id>, GLOBAL), presets, maps (contract v1 §1-§5).

Nothing here knows a particular bot setting, page, profile, map or roster
size; everything comes from the active package generation.
*/

#include "client.h"
#include "otx_host.h"
#include "common/q2prox_config_ownership.h"
#include "q2prox_cvar_info.h"

#include <direct.h>
#include <errno.h>
#include <math.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#endif

extern cvar_t *sys_basedir, *sys_homedir;

#ifdef _WIN32
static HANDLE otx_lease = INVALID_HANDLE_VALUE;
#endif

// While a generation is loaded its manifest stays open for reading only, so
// no client retires a generation another client is using (retirement opens
// every file with no sharing first, see otx_update.c).
static void otx_lease_set(bool take)
{
#ifdef _WIN32
    if (otx_lease != INVALID_HANDLE_VALUE)
        CloseHandle(otx_lease);
    otx_lease = take ? CreateFileA(va("%s/manifest.json", otx.dir), GENERIC_READ, FILE_SHARE_READ, NULL,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
#endif
}

otx_host_t otx;

static cvar_t *cl_otx_preset_last;
static oj_node_t *otx_desired_meta;      // {"explicit": [...]}
static bool otx_meta_dirty;
static bool otx_applying;               // host-driven sets are not "explicit user edits"

static const char *const otx_known_features[] = {
    "menu.conditions", "menu.group", "menu.host_conditions", "maps.installed", NULL
};

// ---------------------------------------------------------------- paths

static void otx_slashes(char *s)
{
    for (; *s; s++)
        if (*s == '\\')
            *s = '/';
}

static bool otx_compute_root(char *out, size_t size)
{
    const char *base = sys_homedir && sys_homedir->string[0] ? sys_homedir->string : sys_basedir->string;
    char rel[MAX_OSPATH];
    if (Q_snprintf(rel, sizeof(rel), "%s/" BASEGAME "/q2pro-x/otx", base) >= sizeof(rel))
        return false;
#ifdef _WIN32
    if (!_fullpath(out, rel, size))
        return false;
#else
    Q_strlcpy(out, rel, size);
#endif
    otx_slashes(out);
    return true;
}

bool OTX_RootPath(char *out, size_t size, const char *rel)
{
    if (!otx.root[0])
        return false;
    return Q_snprintf(out, size, "%s%s%s", otx.root, rel && *rel ? "/" : "", rel ? rel : "") < size;
}

static void otx_mkdirs(const char *path)
{
    char tmp[MAX_OSPATH];
    Q_strlcpy(tmp, path, sizeof(tmp));
    for (char *p = tmp + 3; *p; p++) {
        if (*p == '/') {
            *p = 0;
            _mkdir(tmp);
            *p = '/';
        }
    }
    _mkdir(tmp);
}

// Agent and test launches (q2prox_config_readonly) change OpenTDM-X state
// only in their own homedir; without one the root is the player's install.
bool OTX_StateWritable(void)
{
    return !Com_ConfigWriteProtected() || (sys_homedir && sys_homedir->string[0]);
}

static bool otx_refuse_readonly(char *why, size_t size)
{
    if (OTX_StateWritable())
        return false;
    Q_snprintf(why, size, "read-only test launch without its own homedir");
    return true;
}

// The OS releases this lock if the owning client exits.
intptr_t OTX_TryLock(const char *file, char *why, size_t size)
{
    char path[MAX_OSPATH];
    if (otx_refuse_readonly(why, size) || !OTX_RootPath(path, sizeof(path), file))
        return -1;
    otx_mkdirs(otx.root);
#ifdef _WIN32
    HANDLE lock = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (lock != INVALID_HANDLE_VALUE)
        return (intptr_t)lock;
#else
    int fd = open(path, O_CREAT | O_RDWR, 0600);
    if (fd >= 0) {
        if (!flock(fd, LOCK_EX | LOCK_NB))
            return fd;
        close(fd);
    }
#endif
    Q_snprintf(why, size, "cannot lock %s for writing", file);
    return -1;
}

void OTX_Unlock(intptr_t lock)
{
#ifdef _WIN32
    CloseHandle((HANDLE)lock);
#else
    close((int)lock);
#endif
}

// Only a genuinely absent record can be initialized with defaults.
bool OTX_ReadRecord(const char *path, size_t limit, oj_node_t **out, char *why, size_t size)
{
    *out = NULL;
    struct stat st;
    if (stat(path, &st) < 0 && errno == ENOENT)
        return true;
    *out = OJ_LoadFile(path, limit, why, size);
    if (*out && (*out)->type == OJ_OBJECT)
        return true;
    OJ_Free(*out);
    *out = NULL;
    Q_snprintf(why, size, "cannot read state from %s", path);
    return false;
}

// Atomic file replacement: write tmp, flush, MoveFileEx(REPLACE_EXISTING).
bool OTX_WriteAtomic(const char *path, const char *data, size_t len, char *why, size_t size)
{
    char tmp[MAX_OSPATH];
    FILE *f;
    if (otx_refuse_readonly(why, size))
        return false;
    if (Q_snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= sizeof(tmp)) {
        Q_snprintf(why, size, "path too long");
        return false;
    }
    f = fopen(tmp, "wb");
    if (!f) {
        Q_snprintf(why, size, "cannot create %s", tmp);
        return false;
    }
    bool written = fwrite(data, 1, len, f) == len;
    if (fclose(f) || !written) {
        remove(tmp);
        Q_snprintf(why, size, "cannot write %s", path);
        return false;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
        remove(tmp);
        Q_snprintf(why, size, "cannot replace %s (%lu)", path, GetLastError());
        return false;
    }
#else
    if (rename(tmp, path)) {
        remove(tmp);
        Q_snprintf(why, size, "cannot replace %s", path);
        return false;
    }
#endif
    return true;
}

static bool otx_file_size(const char *path, int64_t *size)
{
    struct _stat64 st;
    if (_stat64(path, &st) || !(st.st_mode & _S_IFREG))
        return false;
    *size = st.st_size;
    return true;
}

// ---------------------------------------------------------------- language

bool OTX_RussianUI(void)
{
    return CL_MenuRussianDisplayEnabled();
}

const char *OTX_Text(const oj_node_t *labels, const char *def)
{
    return OJ_Lang(labels, OTX_RussianUI(), def);
}

// ---------------------------------------------------------------- values

static bool otx_number(otx_type_t type, const char *s, double *out)
{
    const char *p = s;
    int digits = 0;
    if (!*s || strlen(s) > 24)
        return false;
    if (*p == '-')
        p++;
    while (Q_isdigit(*p)) {
        p++;
        digits++;
    }
    if (type == OTXT_FLOAT && *p == '.') {
        int frac = 0;
        p++;
        while (Q_isdigit(*p)) {
            p++;
            frac++;
        }
        if (!frac)
            return false;
    }
    if (*p || !digits)
        return false;
    *out = strtod(s, NULL);
    return isfinite(*out);
}

// Menu sliders store "%g"-style text; the wire form is fixed decimal.
static void otx_canonical(const otx_param_t *p, const char *in, char *out, size_t size)
{
    double v;
    char *e;
    if ((p->type == OTXT_INT || p->type == OTXT_FLOAT) && *in) {
        for (int k = 0; k < p->num_special; k++)
            if (!strcmp(p->special[k].value, in)) {
                Q_strlcpy(out, in, size);
                return;
            }
        v = strtod(in, &e);
        if (!*e && isfinite(v)) {
            if (p->type == OTXT_INT) {
                Q_snprintf(out, size, "%.0f", round(v));
            } else {
                Q_snprintf(out, size, "%.6f", v);
                for (char *z = out + strlen(out) - 1; z > out && *z == '0'; z--)
                    *z = 0;
                if (out[strlen(out) - 1] == '.')
                    out[strlen(out) - 1] = 0;
                if (!strcmp(out, "-0"))
                    strcpy(out, "0");
            }
            return;
        }
    }
    if (p->type == OTXT_BOOL && *in) {
        v = strtod(in, &e);
        if (!*e) {
            Q_strlcpy(out, v != 0 ? "1" : "0", size);
            return;
        }
    }
    Q_strlcpy(out, in, size);
}

static bool otx_map_token(const char *s, size_t n)
{
    if (!n || n > MAX_QPATH - sizeof("maps/.bsp"))
        return false;
    for (size_t k = 0; k < n; k++)
        if (!Q_isalnum(s[k]) && s[k] != '_' && s[k] != '-')
            return false;
    return true;
}

static bool otx_option(const otx_param_t *p, const char *s, size_t n)
{
    for (int k = 0; k < p->num_options; k++)
        if (strlen(p->options[k].value) == n && !strncmp(p->options[k].value, s, n))
            return true;
    return false;
}

static const char *otx_view(int i, const char *const *proposed)
{
    return proposed && proposed[i] ? proposed[i] : OTX_ParamValue(i);
}

bool OTX_ParamValidate(int i, const char *value, const char *const *proposed, char *why, size_t size)
{
    const otx_param_t *p = &otx.params[i];
    double v, other;
    size_t len = strlen(value);

    if (len >= OTX_VALUE_MAX) {
        Q_snprintf(why, size, "value too long");
        return false;
    }
    switch (p->type) {
    case OTXT_BOOL:
        if (strcmp(value, "0") && strcmp(value, "1")) {
            Q_snprintf(why, size, "expected 0 or 1");
            return false;
        }
        return true;
    case OTXT_INT:
    case OTXT_FLOAT:
        for (int k = 0; k < p->num_special; k++)
            if (!strcmp(p->special[k].value, value))
                return true;
        if (!otx_number(p->type, value, &v)) {
            Q_snprintf(why, size, "not a number");
            return false;
        }
        if (p->has_min && v < p->min) {
            Q_snprintf(why, size, "below minimum %g", p->min);
            return false;
        }
        if (p->has_max && v > p->max) {
            Q_snprintf(why, size, "above maximum %g", p->max);
            return false;
        }
        if (p->limit_param >= 0 && p->limits) {
            const char *key = otx_view(p->limit_param, proposed);
            const char *max = OJ_GetStr(p->limits, key, OJ_GetStr(p->limits, "*", NULL));
            if (max && v > atof(max)) {
                Q_snprintf(why, size, "above %s for this profile", max);
                return false;
            }
        }
        if (p->pair_le >= 0 && otx_number(otx.params[p->pair_le].type, otx_view(p->pair_le, proposed), &other) &&
            v > other) {
            Q_snprintf(why, size, "must not exceed %s", OTX_Text(otx.params[p->pair_le].label, otx.params[p->pair_le].id));
            return false;
        }
        return true;
    case OTXT_ENUM:
        if (!otx_option(p, value, len)) {
            Q_snprintf(why, size, "not an available option");
            return false;
        }
        return true;
    case OTXT_STRING:
        for (const char *s = value; *s; s++)
            if ((byte)*s < 0x20 || *s == '"' || *s == ';' || (byte)*s > 0x7e) {
                Q_snprintf(why, size, "unsupported character");
                return false;
            }
        return true;
    case OTXT_MAP:
        if (!otx_map_token(value, len)) {
            Q_snprintf(why, size, "invalid map name");
            return false;
        }
        return true;
    case OTXT_MAPLIST: {
        int count = 0;
        const char *s = value;
        if (!*s) {
            Q_snprintf(why, size, "empty map list");
            return false;
        }
        while (*s) {
            const char *e = strchr(s, ' ');
            size_t n = e ? (size_t)(e - s) : strlen(s);
            if (!otx_map_token(s, n) || ++count > 32) {
                Q_snprintf(why, size, "invalid map list");
                return false;
            }
            s += n;
            if (*s == ' ' && !*++s) {
                Q_snprintf(why, size, "invalid map list");
                return false;
            }
        }
        return true;
    }
    case OTXT_MAPSTYLES: {
        const char *s = value;
        char seen[32][56];
        int count = 0;
        while (*s) {
            const char *e = strchr(s, ','), *colon = strchr(s, ':');
            size_t n = e ? (size_t)(e - s) : strlen(s), m;
            if (!colon || colon > s + n || !otx_map_token(s, (size_t)(colon - s)) ||
                !otx_option(p, colon + 1, (size_t)(s + n - colon - 1)) || count >= 32) {
                Q_snprintf(why, size, "invalid map:style entry");
                return false;
            }
            m = (size_t)(colon - s);
            for (int k = 0; k < count; k++)
                if (strlen(seen[k]) == m && !Q_strncasecmp(seen[k], s, m)) {
                    Q_snprintf(why, size, "map listed twice");
                    return false;
                }
            memcpy(seen[count], s, m);
            seen[count++][m] = 0;
            s += n;
            if (*s == ',' && !*++s) {
                Q_snprintf(why, size, "invalid map:style entry");
                return false;
            }
        }
        return true;
    }
    }
    Q_snprintf(why, size, "unsupported type");
    return false;
}

int OTX_ParamIndex(const char *id)
{
    for (int i = 0; i < otx.num_params; i++)
        if (!strcmp(otx.params[i].id, id))
            return i;
    return -1;
}

const char *OTX_ParamValue(int i)
{
    static char canon[4][OTX_VALUE_MAX];
    static int slot;
    const otx_param_t *p = &otx.params[i];
    char *out = canon[slot++ & 3];
    otx_canonical(p, p->cvar ? p->cvar->string : p->def, out, OTX_VALUE_MAX);
    return out;
}

static void otx_mark_explicit(const char *id);

bool OTX_ParamSet(int i, const char *value, char *why, size_t size)
{
    char canon[OTX_VALUE_MAX];
    otx_canonical(&otx.params[i], value, canon, sizeof(canon));
    if (!OTX_ParamValidate(i, canon, NULL, why, size))
        return false;
    Cvar_SetByVar(otx.params[i].cvar, canon, FROM_MENU);
    // an explicit edit is the user's choice even when it equals the old value
    otx_mark_explicit(otx.params[i].id);
    return true;
}

int OTX_RosterField(int entry, const char *field)
{
    if (entry < 0 || entry >= otx.num_roster)
        return -1;
    return OTX_ParamIndex(OJ_GetStr(otx.roster[entry].fields, field, ""));
}

const char *OTX_OptionLabel(const otx_param_t *p, const char *value, bool ru)
{
    for (int k = 0; k < p->num_options; k++)
        if (!strcmp(p->options[k].value, value))
            return OJ_Lang(p->options[k].label, ru, value);
    for (int k = 0; k < p->num_special; k++)
        if (!strcmp(p->special[k].value, value))
            return OJ_Lang(p->special[k].label, ru, value);
    return value;
}

int OTX_InvalidParams(char *first_id, size_t size)
{
    char why[128];
    int bad = 0;
    for (int i = 0; i < otx.num_params; i++) {
        if (!OTX_ParamValidate(i, OTX_ParamValue(i), NULL, why, sizeof(why))) {
            if (!bad && first_id)
                Q_snprintf(first_id, size, "%s (%s)", OTX_Text(otx.params[i].label, otx.params[i].id), why);
            bad++;
        }
    }
    return bad;
}

// ---------------------------------------------------------------- explicit-edit record

static bool otx_is_explicit(const char *id)
{
    const oj_node_t *list = OJ_Get(otx_desired_meta, "explicit");
    for (int k = 0; k < OJ_Len(list); k++)
        if (!strcmp(OJ_Str(OJ_At(list, k), ""), id))
            return true;
    return false;
}

static void otx_save_meta(void)
{
    char path[MAX_OSPATH], why[128];
    oj_node_t *disk = NULL;
    oj_writer_t w = { 0 };
    if (!otx_meta_dirty || !OTX_RootPath(path, sizeof(path), "desired.json"))
        return;
    intptr_t lock = OTX_TryLock("desired.lock", why, sizeof(why));
    if (lock == -1)
        return;
    if (!OTX_ReadRecord(path, 4 << 20, &disk, why, sizeof(why)))
        goto done;
    const oj_node_t *old = OJ_Get(disk, "explicit");
    if (disk && (!old || old->type != OJ_ARRAY))
        goto done;
    OJW_Open(&w, '{');
    OJW_KeyStr(&w, "format", "q2prox-otx-desired");
    OJW_KeyInt(&w, "format_version", 1);
    OJW_Key(&w, "explicit");
    OJW_Open(&w, '[');
    for (int k = 0; k < OJ_Len(old); k++) {
        const char *id = OJ_Str(OJ_At(old, k), "");
        int i = OTX_ParamIndex(id);
        if (i < 0 || !otx.params[i].explicit_change)
            OJW_Str(&w, id);
    }
    for (int i = 0; i < otx.num_params; i++)
        if (otx.params[i].explicit_change > 0)
            OJW_Str(&w, otx.params[i].id);
    OJW_Close(&w, ']');
    OJW_Close(&w, '}');
    if (!w.bad && OTX_WriteAtomic(path, w.buf, w.len, why, sizeof(why))) {
        OJ_Free(otx_desired_meta);
        otx_desired_meta = OJ_Parse(w.buf, w.len, why, sizeof(why));
        for (int i = 0; i < otx.num_params; i++)
            otx.params[i].explicit_change = 0;
        otx_meta_dirty = false;
    }
done:
    OJ_Free(disk);
    OJW_Free(&w);
    OTX_Unlock(lock);
}

static void otx_mark_explicit(const char *id)
{
    int index = OTX_ParamIndex(id);
    if (index >= 0) {
        otx.params[index].explicit_change = 1;
        otx_meta_dirty = true;
    }
    oj_node_t *list;
    if (otx_is_explicit(id))
        return;
    if (!otx_desired_meta) {
        char err[64];
        otx_desired_meta = OJ_Parse("{\"explicit\":[]}", 15, err, sizeof(err));
    }
    list = OJ_Get(otx_desired_meta, "explicit");
    if (!list) {
        // replace a malformed record with a fresh one
        char err[64];
        OJ_Free(otx_desired_meta);
        otx_desired_meta = OJ_Parse("{\"explicit\":[]}", 15, err, sizeof(err));
        list = OJ_Get(otx_desired_meta, "explicit");
    }
    oj_node_t **items = realloc(list->items, sizeof(*items) * (list->count + 1));
    if (!items)
        return;
    list->items = items;
    oj_node_t *n = calloc(1, sizeof(*n));
    if (!n)
        return;
    n->type = OJ_STRING;
    n->str = strdup(id);
    list->items[list->count++] = n;
    otx_meta_dirty = true;
}

static void otx_unmark_explicit(const char *id)
{
    int index = OTX_ParamIndex(id);
    if (index >= 0) {
        otx.params[index].explicit_change = -1;
        otx_meta_dirty = true;
    }
    oj_node_t *list = OJ_Get(otx_desired_meta, "explicit");
    for (int k = 0; list && k < list->count; k++) {
        if (strcmp(OJ_Str(list->items[k], ""), id))
            continue;
        OJ_Free(list->items[k]);
        memmove(list->items + k, list->items + k + 1, sizeof(*list->items) * (list->count - k - 1));
        list->count--;
        otx_meta_dirty = true;
        return;
    }
}

// Back to the version default: the value follows the defaults of later
// packages again, as if it had never been edited.
void OTX_ParamReset(int i)
{
    otx_applying = true;
    Cvar_SetByVar(otx.params[i].cvar, otx.params[i].def, FROM_MENU);
    otx_applying = false;
    otx_unmark_explicit(otx.params[i].id);
    // a page reset returns many values to their defaults on purpose: the
    // config writer must not refuse it as an accidental mass reset
    CL_Q2ProxCfgArmTrustedReset();
}

static void otx_param_changed(cvar_t *self)
{
    if (!otx_applying) {
        const char *id = self->name + strlen(OTX_CVAR_PREFIX);
        otx_mark_explicit(id);
    }
    OTX_SessionDesiredChanged();
    UI_OTXInvalidate();
}

// ---------------------------------------------------------------- catalog

static otx_type_t otx_type(const char *s)
{
    static const char *const names[] = { "bool", "int", "float", "enum", "string", "maplist", "mapstyles", "map" };
    for (int k = 0; k < q_countof(names); k++)
        if (!strcmp(s, names[k]))
            return (otx_type_t)k;
    return (otx_type_t)-1;
}

static otx_option_t *otx_options(const oj_node_t *arr, int *count)
{
    otx_option_t *out;
    *count = OJ_Len(arr);
    if (!*count)
        return NULL;
    out = Z_Mallocz(sizeof(*out) * *count);
    for (int k = 0; k < *count; k++) {
        out[k].value = OJ_GetStr(OJ_At(arr, k), "value", "");
        out[k].label = OJ_Get(OJ_At(arr, k), "label");
    }
    return out;
}

static bool otx_parse_catalog(char *why, size_t size)
{
    const oj_node_t *params = OJ_Get(otx.catalog, "params"), *roster;
    if (strcmp(OJ_GetStr(otx.catalog, "format", ""), "q2prox-otx-catalog") ||
        OJ_GetInt(otx.catalog, "catalog_version", 0) != OTX_HOST_CATALOG) {
        Q_snprintf(why, size, "unsupported settings catalog");
        return false;
    }
    otx.num_params = OJ_Len(params);
    if (!otx.num_params || otx.num_params > OTX_MAX_PARAMS) {
        Q_snprintf(why, size, "settings catalog has %d parameters", otx.num_params);
        return false;
    }
    otx.params = Z_Mallocz(sizeof(*otx.params) * otx.num_params);
    for (int i = 0; i < otx.num_params; i++) {
        const oj_node_t *n = OJ_At(params, i);
        otx_param_t *p = &otx.params[i];
        p->id = OJ_GetStr(n, "id", "");
        p->server_cvar = OJ_GetStr(n, "server_cvar", NULL);
        p->type = otx_type(OJ_GetStr(n, "type", ""));
        p->def = OJ_GetStr(n, "default", "");
        p->group = OJ_GetStr(n, "group", "");
        p->unit = OJ_GetStr(n, "unit", NULL);
        p->widget = OJ_GetStr(n, "widget", NULL);
        p->phase = OJ_GetStr(n, "phase", "live");
        p->preset = OJ_GetBool(n, "preset", false);
        p->label = OJ_Get(n, "label");
        p->help = OJ_Get(n, "help");
        p->model_overrides = OJ_Get(n, "model_overrides");
        p->has_min = OJ_Get(n, "min") && OJ_Get(n, "min")->type != OJ_NULL;
        p->has_max = OJ_Get(n, "max") && OJ_Get(n, "max")->type != OJ_NULL;
        p->min = p->has_min ? atof(OJ_GetStr(n, "min", "0")) : 0;
        p->max = p->has_max ? atof(OJ_GetStr(n, "max", "0")) : 0;
        p->step = atof(OJ_GetStr(n, "step", "0"));
        p->options = otx_options(OJ_Get(n, "enum"), &p->num_options);
        p->special = otx_options(OJ_Get(n, "special"), &p->num_special);
        p->pair_le = -1;
        p->limit_param = -1;
        p->roster_entry = -1;
        p->roster_field = OJ_GetStr(OJ_Get(n, "roster"), "field", NULL);
        if ((int)p->type < 0 || strlen(p->id) > 48 || !*p->id || OTX_ParamIndex(p->id) != i) {
            // OTX_ParamIndex(p->id) != i also catches a duplicate id defined earlier
            if (OTX_ParamIndex(p->id) != i || (int)p->type < 0 || !*p->id || strlen(p->id) > 48) {
                Q_snprintf(why, size, "invalid catalog parameter #%d (%s)", i, p->id);
                return false;
            }
        }
        for (const char *c = p->id; *c; c++)
            if (!Q_islower(*c) && !Q_isdigit(*c) && *c != '_') {
                Q_snprintf(why, size, "invalid parameter id %s", p->id);
                return false;
            }
    }
    for (int i = 0; i < otx.num_params; i++) {
        const oj_node_t *n = OJ_At(params, i);
        otx_param_t *p = &otx.params[i];
        const char *pair = OJ_GetStr(OJ_Get(n, "pair"), "le", NULL);
        const oj_node_t *lim = OJ_Get(n, "limits_by");
        if (pair && (p->pair_le = OTX_ParamIndex(pair)) < 0) {
            Q_snprintf(why, size, "%s: unknown pair %s", p->id, pair);
            return false;
        }
        if (lim) {
            p->limit_param = OTX_ParamIndex(OJ_GetStr(lim, "param", ""));
            p->limits = OJ_Get(lim, "max");
            if (p->limit_param < 0) {
                Q_snprintf(why, size, "%s: unknown limit parameter", p->id);
                return false;
            }
        }
    }
    roster = OJ_Get(OJ_Get(otx.catalog, "roster"), "entries");
    otx.num_roster = OJ_Len(roster);
    otx.roster = otx.num_roster ? Z_Mallocz(sizeof(*otx.roster) * otx.num_roster) : NULL;
    for (int r = 0; r < otx.num_roster; r++) {
        const oj_node_t *e = OJ_At(roster, r);
        otx.roster[r].id = OJ_GetStr(e, "id", "");
        otx.roster[r].label = OJ_Get(e, "label");
        otx.roster[r].fields = OJ_Get(e, "fields");
        for (int f = 0; f < OJ_Len(otx.roster[r].fields); f++) {
            int i = OTX_ParamIndex(OJ_Str(OJ_At(otx.roster[r].fields, f), ""));
            if (i < 0) {
                Q_snprintf(why, size, "roster %s references an unknown parameter", otx.roster[r].id);
                return false;
            }
            otx.params[i].roster_entry = r;
        }
    }
    return true;
}

// Register cl_otx_cfg_<id>; untouched values follow a changed package default.
static void otx_register_params(void)
{
    char name[MAX_QPATH], why[128];
    int moved = 0;
    otx_applying = true;
    for (int i = 0; i < otx.num_params; i++) {
        otx_param_t *p = &otx.params[i];
        Q_snprintf(name, sizeof(name), OTX_CVAR_PREFIX "%s", p->id);
        p->cvar = Cvar_Get(name, p->def, CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
        if (!p->cvar)
            continue;
        p->cvar->changed = otx_param_changed;
        if (!otx_is_explicit(p->id) && strcmp(p->cvar->string, p->def)) {
            // never chosen by the user: the installed generation's default applies
            Cvar_SetByVar(p->cvar, p->def, FROM_CODE);
            moved++;
        } else if (!OTX_ParamValidate(i, OTX_ParamValue(i), NULL, why, sizeof(why))) {
            Com_WPrintf("OpenTDM-X: stored %s=\"%s\" is not valid for this version (%s); kept, fix it in the menu.\n",
                        p->id, p->cvar->string, why);
        }
        Z_Free(p->cvar->default_string);
        p->cvar->default_string = Z_CvarCopyString(p->def);
    }
    otx_applying = false;
    // new package defaults reach every untouched value at once; the config
    // writer must store them, not refuse them as an accidental mass reset
    if (moved)
        CL_Q2ProxCfgArmTrustedReset();
}

// One-time migration of the pre-integration client cvars (Beta12 V3 pages).
static void otx_migrate(void)
{
    char path[MAX_OSPATH], err[128], why[128];
    oj_node_t *rec = NULL;
    oj_writer_t w = { 0 };
    int moved = 0;

    if (!OTX_RootPath(path, sizeof(path), "migration.json"))
        return;
    rec = OJ_LoadFile(path, 1 << 20, err, sizeof(err));
    if (rec && OJ_GetBool(rec, "cl_otx_v1_done", false)) {
        OJ_Free(rec);
        return;
    }
    OJ_Free(rec);
    OJW_Open(&w, '{');
    OJW_KeyStr(&w, "format", "q2prox-otx-migration");
    OJW_Key(&w, "cl_otx_v1_done");
    OJW_Bool(&w, true);
    OJW_KeyStr(&w, "package", otx.package_id);
    OJW_Key(&w, "inactive");
    OJW_Open(&w, '[');
    const oj_node_t *rows = OJ_Get(otx.catalog, "migrations");
    for (int k = 0; k < OJ_Len(rows); k++) {
        const char *from = OJ_GetStr(OJ_At(rows, k), "from_cvar", ""), *to = OJ_GetStr(OJ_At(rows, k), "to", "");
        cvar_t *old = Cvar_FindVar(from);
        int i = OTX_ParamIndex(to);
        char canon[OTX_VALUE_MAX];
        // only values the user actually changed from the old page defaults
        if (!old || (old->default_string && !strcmp(old->string, old->default_string)) || i < 0 ||
            otx_is_explicit(to))
            continue;
        otx_canonical(&otx.params[i], old->string, canon, sizeof(canon));
        if (OTX_ParamValidate(i, canon, NULL, why, sizeof(why))) {
            Cvar_SetByVar(otx.params[i].cvar, canon, FROM_MENU);
            moved++;
        } else {
            OJW_Open(&w, '{');
            OJW_KeyStr(&w, "from", from);
            OJW_KeyStr(&w, "value", old->string);
            OJW_KeyStr(&w, "reason", why);
            OJW_Close(&w, '}');
        }
    }
    OJW_Close(&w, ']');
    OJW_KeyInt(&w, "migrated", moved);
    OJW_Close(&w, '}');
    if (!w.bad && OTX_WriteAtomic(path, w.buf, w.len, why, sizeof(why)) && moved)
        Com_Printf("OpenTDM-X: migrated %d earlier bot menu settings.\n", moved);
    OJW_Free(&w);
}

// ---------------------------------------------------------------- presets

static void otx_free_presets(void)
{
    for (int k = 0; k < otx.num_presets; k++) {
        Z_Free(otx.presets[k].id);
        Z_Free(otx.presets[k].path);
        Z_Free(otx.presets[k].name_en);
        Z_Free(otx.presets[k].name_ru);
        OJ_Free(otx.presets[k].doc);
    }
    Z_Free(otx.presets);
    otx.presets = NULL;
    otx.num_presets = otx.num_factory = 0;
}

static void otx_add_preset(oj_node_t *doc, const char *id, const char *path, bool user)
{
    otx_preset_t *p;
    const oj_node_t *name = OJ_Get(doc, "name");
    otx.presets = Z_Realloc(otx.presets, sizeof(*otx.presets) * (otx.num_presets + 1));
    p = &otx.presets[otx.num_presets++];
    memset(p, 0, sizeof(*p));
    p->id = Z_CopyString(id);
    p->path = path ? Z_CopyString(path) : NULL;
    p->name_en = Z_CopyString(OJ_Lang(name, false, id));
    p->name_ru = Z_CopyString(OJ_Lang(name, true, id));
    p->doc = doc;
    p->user = user;
}

void OTX_ReloadUserPresets(void)
{
    char dir[MAX_OSPATH], path[MAX_OSPATH], err[128];
    otx.preset_list++;
    // drop user presets, keep factory ones
    for (int k = otx.num_factory; k < otx.num_presets; k++) {
        Z_Free(otx.presets[k].id);
        Z_Free(otx.presets[k].path);
        Z_Free(otx.presets[k].name_en);
        Z_Free(otx.presets[k].name_ru);
        OJ_Free(otx.presets[k].doc);
    }
    otx.num_presets = otx.num_factory;
    if (!OTX_RootPath(dir, sizeof(dir), "user_presets"))
        return;
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    char pattern[MAX_OSPATH];
    Q_snprintf(pattern, sizeof(pattern), "%s/*.json", dir);
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        char stem[MAX_QPATH];
        oj_node_t *doc;
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
            continue;
        Q_snprintf(path, sizeof(path), "%s/%s", dir, fd.cFileName);
        doc = OJ_LoadFile(path, 1 << 20, err, sizeof(err));
        if (!doc || strcmp(OJ_GetStr(doc, "format", ""), "q2prox-otx-preset")) {
            Com_WPrintf("OpenTDM-X: user preset %s is unreadable (%s); left untouched.\n", fd.cFileName,
                        doc ? "not a preset" : err);
            OJ_Free(doc);
            continue;
        }
        COM_StripExtension(stem, fd.cFileName, sizeof(stem));
        otx_add_preset(doc, stem, path, true);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#endif
}

static void otx_load_presets(void)
{
    char path[MAX_OSPATH], err[128];
    const oj_node_t *files = OJ_Get(otx.manifest, "files");
    otx_free_presets();
    for (int k = 0; k < OJ_Len(files); k++) {
        const char *rel = OJ_GetStr(OJ_At(files, k), "path", "");
        char stem[MAX_QPATH];
        oj_node_t *doc;
        if (strncmp(rel, "presets/factory/", 16) || COM_CompareExtension(rel, ".json"))
            continue;
        Q_snprintf(path, sizeof(path), "%s/%s", otx.dir, rel);
        doc = OJ_LoadFile(path, 1 << 20, err, sizeof(err));
        if (!doc)
            continue;
        COM_StripExtension(stem, rel + 16, sizeof(stem));
        otx_add_preset(doc, OJ_GetStr(doc, "id", stem), NULL, false);
    }
    otx.num_factory = otx.num_presets;
    // the package's display order ("order"), file order otherwise
    for (int i = 1; i < otx.num_factory; i++)
        for (int k = i; k > 0 && OJ_GetInt(otx.presets[k - 1].doc, "order", 1000) >
                                 OJ_GetInt(otx.presets[k].doc, "order", 1000); k--) {
            otx_preset_t tmp = otx.presets[k];
            otx.presets[k] = otx.presets[k - 1];
            otx.presets[k - 1] = tmp;
        }
    OTX_ReloadUserPresets();
}

// Values a preset gives every preset-scope parameter (later fields: default).
static const char *otx_preset_value(const otx_preset_t *pr, const otx_param_t *p)
{
    const char *v = OJ_GetStr(OJ_Get(pr->doc, "values"), p->id, NULL);
    return v ? v : p->def;
}

bool OTX_PresetApply(int index, char *why, size_t size)
{
    const otx_preset_t *pr;
    const char **proposed;
    char canon[OTX_VALUE_MAX];
    bool ok = true;
    if (index < 0 || index >= otx.num_presets)
        return false;
    pr = &otx.presets[index];
    if (strcmp(OJ_GetStr(pr->doc, "schema_id", ""), OJ_GetStr(otx.catalog, "schema_id", "?"))) {
        Q_snprintf(why, size, OTX_RussianUI() ? "пресет для другой схемы настроек" : "preset belongs to another settings schema");
        return false;
    }
    proposed = Z_Mallocz(sizeof(*proposed) * otx.num_params);
    for (int i = 0; i < otx.num_params; i++)
        if (otx.params[i].preset) {
            otx_canonical(&otx.params[i], otx_preset_value(pr, &otx.params[i]), canon, sizeof(canon));
            proposed[i] = Z_CopyString(canon);
        }
    for (int i = 0; i < otx.num_params && ok; i++)
        if (proposed[i] && !OTX_ParamValidate(i, proposed[i], proposed, canon, sizeof(canon))) {
            Q_snprintf(why, size, "%s: %s", OTX_Text(otx.params[i].label, otx.params[i].id), canon);
            ok = false;
        }
    if (ok) {
        const oj_node_t *values = OJ_Get(pr->doc, "values");
        for (int i = 0; i < otx.num_params; i++)
            if (proposed[i] && strcmp(OTX_ParamValue(i), proposed[i]))
                Cvar_SetByVar(otx.params[i].cvar, proposed[i], FROM_MENU);
        // every value the preset names is now the user's choice, also when it
        // equals the current one, so a later package default does not move it;
        // parameters the preset does not know keep following the defaults
        for (int i = 0; i < otx.num_params; i++)
            if (proposed[i] && OJ_Get(values, otx.params[i].id))
                otx_mark_explicit(otx.params[i].id);
        otx_save_meta();
        // a preset moves many values at once on purpose (often back to the
        // defaults): the config writer must not refuse it as a mass reset
        CL_Q2ProxCfgArmTrustedReset();
        Cvar_Set("cl_otx_preset_last", va("%s:%s", pr->user ? "user" : "factory", pr->id));
    }
    for (int i = 0; i < otx.num_params; i++)
        Z_Free((char *)proposed[i]);
    Z_Free(proposed);
    return ok;
}

static bool otx_write_preset(const char *path, const char *id, const char *name, char *why, size_t size)
{
    oj_writer_t w = { 0 };
    bool ok;
    OJW_Open(&w, '{');
    OJW_KeyStr(&w, "format", "q2prox-otx-preset");
    OJW_KeyInt(&w, "format_version", 1);
    OJW_KeyStr(&w, "schema_id", OJ_GetStr(otx.catalog, "schema_id", ""));
    OJW_KeyInt(&w, "schema_rev", OJ_GetInt(otx.catalog, "schema_rev", 0));
    OJW_KeyStr(&w, "id", id);
    OJW_Key(&w, "name");
    OJW_Open(&w, '{');
    OJW_KeyStr(&w, "en", name);
    OJW_KeyStr(&w, "ru", name);
    OJW_Close(&w, '}');
    OJW_KeyStr(&w, "created_by", otx.package_id);
    OJW_Key(&w, "values");
    OJW_Open(&w, '{');
    for (int i = 0; i < otx.num_params; i++)
        if (otx.params[i].preset)
            OJW_KeyStr(&w, otx.params[i].id, OTX_ParamValue(i));
    OJW_Close(&w, '}');
    OJW_Close(&w, '}');
    ok = !w.bad && OTX_WriteAtomic(path, w.buf, w.len, why, size);
    OJW_Free(&w);
    return ok;
}

static bool otx_valid_name(const char *name, char *why, size_t size)
{
    size_t n = 0;
    for (const char *s = name; *s; s++)
        n += ((byte)*s & 0xc0) != 0x80;     // UTF-8 characters, not bytes
    if (!n || n > 48 || strlen(name) > 160) {
        Q_snprintf(why, size, OTX_RussianUI() ? "имя: от 1 до 48 символов" : "name: 1 to 48 characters");
        return false;
    }
    for (const char *s = name; *s; s++)
        if ((byte)*s < 0x20 || *s == '"' || *s == '\\') {
            Q_snprintf(why, size, OTX_RussianUI() ? "недопустимый символ в имени" : "unsupported character in the name");
            return false;
        }
    return true;
}

static bool otx_preset_saveuser(const char *name, int overwrite_index, char *why, size_t size)
{
    char dir[MAX_OSPATH], path[MAX_OSPATH], stem[32];
    if (!otx_valid_name(name, why, size) || !OTX_RootPath(dir, sizeof(dir), "user_presets"))
        return false;
    otx_mkdirs(dir);
    if (overwrite_index >= otx.num_factory && overwrite_index < otx.num_presets) {
        Q_strlcpy(path, otx.presets[overwrite_index].path, sizeof(path));
        Q_strlcpy(stem, otx.presets[overwrite_index].id, sizeof(stem));
    } else {
        int64_t sz;
        for (int k = 1; ; k++) {
            Q_snprintf(stem, sizeof(stem), "p%04d", k);
            Q_snprintf(path, sizeof(path), "%s/%s.json", dir, stem);
            if (!otx_file_size(path, &sz))
                break;
        }
    }
    if (!otx_write_preset(path, stem, name, why, size))
        return false;
    OTX_ReloadUserPresets();
    Cvar_Set("cl_otx_preset_last", va("user:%s", stem));
    UI_OTXInvalidate();
    return true;
}

static bool otx_write_named_preset(int index, const char *path, const char *id,
                                   const char *name, char *why, size_t size)
{
    oj_node_t *n;
    // rewrite only the name, keeping the stored values exactly
    n = OJ_Get(otx.presets[index].doc, "name");
    oj_writer_t w = { 0 };
    const oj_node_t *doc = otx.presets[index].doc;
    OJW_Open(&w, '{');
    for (int k = 0; k < OJ_Len(doc); k++) {
        const oj_node_t *m = OJ_At(doc, k);
        if (m == n || !strcmp(m->key, "id"))
            continue;
        OJW_Key(&w, m->key);
        if (m->type == OJ_STRING) {
            OJW_Str(&w, m->str);
        } else if (m->type == OJ_OBJECT && !strcmp(m->key, "values")) {
            OJW_Open(&w, '{');
            for (int v = 0; v < OJ_Len(m); v++)
                OJW_KeyStr(&w, OJ_At(m, v)->key, OJ_Str(OJ_At(m, v), ""));
            OJW_Close(&w, '}');
        } else {
            OJW_Raw(&w, m->type == OJ_NUMBER || m->type == OJ_BOOL ? m->str : "null");
        }
    }
    OJW_KeyStr(&w, "id", id);
    OJW_Key(&w, "name");
    OJW_Open(&w, '{');
    OJW_KeyStr(&w, "en", name);
    OJW_KeyStr(&w, "ru", name);
    OJW_Close(&w, '}');
    OJW_Close(&w, '}');
    bool ok = !w.bad && OTX_WriteAtomic(path, w.buf, w.len, why, size);
    OJW_Free(&w);
    return ok;
}

static bool otx_preset_rename(int index, const char *name, char *why, size_t size)
{
    if (index < otx.num_factory || index >= otx.num_presets || !otx_valid_name(name, why, size))
        return false;
    bool ok = otx_write_named_preset(index, otx.presets[index].path, otx.presets[index].id, name, why, size);
    if (ok)
        OTX_ReloadUserPresets();
    UI_OTXInvalidate();
    return ok;
}

static bool otx_preset_delete(int index, char *why, size_t size)
{
    if (index < otx.num_factory || index >= otx.num_presets || otx_refuse_readonly(why, size))
        return false;
    if (remove(otx.presets[index].path)) {
        Q_snprintf(why, size, "%s", strerror(errno));
        return false;
    }
    OTX_ReloadUserPresets();
    UI_OTXInvalidate();
    return true;
}

static bool otx_preset_duplicate(int index, char *why, size_t size)
{
    char name[200], dir[MAX_OSPATH], path[MAX_OSPATH], stem[32];
    const char *base, *suffix = OTX_RussianUI() ? " (копия)" : " (copy)";
    size_t cut = 0;
    int chars = 0;
    if (index < 0 || index >= otx.num_presets || otx_refuse_readonly(why, size))
        return false;
    // "<name> (copy)" within the 48-character limit, cut on a character boundary
    base = OTX_RussianUI() ? otx.presets[index].name_ru : otx.presets[index].name_en;
    for (; base[cut] && cut < 150; cut++)
        if (((byte)base[cut] & 0xc0) != 0x80 && ++chars > 48 - 8)
            break;
    Q_snprintf(name, sizeof(name), "%.*s%s", (int)cut, base, suffix);
    if (!otx.presets[index].user) {
        // a factory preset becomes a user preset with the factory values
        char apply_err[128];
        oj_writer_t w = { 0 };
        int64_t sz;
        bool ok;
        if (!OTX_RootPath(dir, sizeof(dir), "user_presets"))
            return false;
        otx_mkdirs(dir);
        for (int k = 1; ; k++) {
            Q_snprintf(stem, sizeof(stem), "p%04d", k);
            Q_snprintf(path, sizeof(path), "%s/%s.json", dir, stem);
            if (!otx_file_size(path, &sz))
                break;
        }
        OJW_Open(&w, '{');
        OJW_KeyStr(&w, "format", "q2prox-otx-preset");
        OJW_KeyInt(&w, "format_version", 1);
        OJW_KeyStr(&w, "schema_id", OJ_GetStr(otx.presets[index].doc, "schema_id", ""));
        OJW_KeyInt(&w, "schema_rev", OJ_GetInt(otx.presets[index].doc, "schema_rev", 0));
        OJW_KeyStr(&w, "id", stem);
        OJW_Key(&w, "name");
        OJW_Open(&w, '{');
        OJW_KeyStr(&w, "en", name);
        OJW_KeyStr(&w, "ru", name);
        OJW_Close(&w, '}');
        OJW_Key(&w, "values");
        OJW_Open(&w, '{');
        for (int i = 0; i < otx.num_params; i++)
            if (otx.params[i].preset)
                OJW_KeyStr(&w, otx.params[i].id, otx_preset_value(&otx.presets[index], &otx.params[i]));
        OJW_Close(&w, '}');
        OJW_Close(&w, '}');
        ok = !w.bad && OTX_WriteAtomic(path, w.buf, w.len, apply_err, sizeof(apply_err));
        OJW_Free(&w);
        if (!ok) {
            Q_strlcpy(why, apply_err, size);
            return false;
        }
        OTX_ReloadUserPresets();
        UI_OTXInvalidate();
        return true;
    }
    if (!OTX_RootPath(dir, sizeof(dir), "user_presets"))
        return false;
    for (int k = 1; ; k++) {
        int64_t sz;
        Q_snprintf(stem, sizeof(stem), "p%04d", k);
        Q_snprintf(path, sizeof(path), "%s/%s.json", dir, stem);
        if (!otx_file_size(path, &sz))
            break;
    }
    if (!otx_write_named_preset(index, path, stem, name, why, size))
        return false;
    OTX_ReloadUserPresets();
    UI_OTXInvalidate();
    return true;
}

static bool otx_same_record(const oj_node_t *a, const oj_node_t *b)
{
    if (!a || !b || a->type != b->type || a->count != b->count ||
        strcmp(a->key ? a->key : "", b->key ? b->key : "") ||
        strcmp(a->str ? a->str : "", b->str ? b->str : ""))
        return false;
    for (int i = 0; i < a->count; i++)
        if (!otx_same_record(a->items[i], b->items[i]))
            return false;
    return true;
}

static intptr_t otx_lock_preset(int index, char *why, size_t size)
{
    intptr_t lock = OTX_TryLock("presets.lock", why, size);
    if (lock != -1 && index >= otx.num_factory && index < otx.num_presets) {
        const otx_preset_t *p = &otx.presets[index];
        oj_node_t *current = OJ_LoadFile(p->path, 1 << 20, why, size);
        bool match = otx_same_record(p->doc, current);
        OJ_Free(current);
        if (!match) {
            Q_snprintf(why, size, "the preset changed in another client; select it again");
            OTX_ReloadUserPresets();
            OTX_Unlock(lock);
            return -1;
        }
    }
    return lock;
}

bool OTX_PresetSaveUser(const char *name, int overwrite_index, char *why, size_t size)
{
    intptr_t lock = otx_lock_preset(overwrite_index, why, size);
    if (lock == -1)
        return false;
    bool ok = otx_preset_saveuser(name, overwrite_index, why, size);
    OTX_Unlock(lock);
    return ok;
}

bool OTX_PresetRename(int index, const char *name, char *why, size_t size)
{
    intptr_t lock = otx_lock_preset(index, why, size);
    if (lock == -1)
        return false;
    bool ok = otx_preset_rename(index, name, why, size);
    OTX_Unlock(lock);
    return ok;
}

bool OTX_PresetDelete(int index, char *why, size_t size)
{
    intptr_t lock = otx_lock_preset(index, why, size);
    if (lock == -1)
        return false;
    bool ok = otx_preset_delete(index, why, size);
    OTX_Unlock(lock);
    return ok;
}

bool OTX_PresetDuplicate(int index, char *why, size_t size)
{
    intptr_t lock = otx_lock_preset(index, why, size);
    if (lock == -1)
        return false;
    bool ok = otx_preset_duplicate(index, why, size);
    OTX_Unlock(lock);
    return ok;
}

void OTX_PresetState(char *out, size_t size)
{
    const char *last = cl_otx_preset_last ? cl_otx_preset_last->string : "";
    bool ru = OTX_RussianUI();
    for (int k = 0; k < otx.num_presets; k++) {
        bool same = true;
        for (int i = 0; i < otx.num_params && same; i++) {
            char canon[OTX_VALUE_MAX];
            if (!otx.params[i].preset)
                continue;
            otx_canonical(&otx.params[i], otx_preset_value(&otx.presets[k], &otx.params[i]), canon, sizeof(canon));
            same = !strcmp(canon, OTX_ParamValue(i));
        }
        if (same) {
            Q_strlcpy(out, ru ? otx.presets[k].name_ru : otx.presets[k].name_en, size);
            return;
        }
    }
    for (int k = 0; k < otx.num_presets; k++) {
        char tag[MAX_QPATH];
        Q_snprintf(tag, sizeof(tag), "%s:%s", otx.presets[k].user ? "user" : "factory", otx.presets[k].id);
        if (!strcmp(tag, last)) {
            Q_snprintf(out, size, ru ? "%s, изменён" : "%s, modified",
                       ru ? otx.presets[k].name_ru : otx.presets[k].name_en);
            return;
        }
    }
    Q_strlcpy(out, ru ? "Свой" : "Custom", size);
}

// ---------------------------------------------------------------- maps

int OTX_MapIndex(const char *id)
{
    for (int k = 0; k < otx.num_maps; k++)
        if (!Q_stricmp(otx.maps[k].id, id))
            return k;
    return -1;
}

static const oj_node_t *otx_manifest_file(const char *rel)
{
    const oj_node_t *files = OJ_Get(otx.manifest, "files");
    for (int k = 0; k < OJ_Len(files); k++)
        if (!strcmp(OJ_GetStr(OJ_At(files, k), "path", ""), rel))
            return OJ_At(files, k);
    return NULL;
}

static bool otx_package_file_ok(const char *rel)
{
    char path[MAX_OSPATH];
    const oj_node_t *f = otx_manifest_file(rel);
    int64_t sz;
    return f && Q_snprintf(path, sizeof(path), "%s/%s", otx.dir, rel) < sizeof(path) &&
           otx_file_size(path, &sz) && sz == (int64_t)atoll(OJ_GetStr(f, "size", "-1"));
}

static bool otx_installed_bsp(const oj_node_t *bsp)
{
    return !strcmp(OJ_GetStr(bsp, "source", ""), "installed");
}

static bool otx_valid_bsp_digest(const char *hash)
{
    return strlen(hash) == 64 && strspn(hash, "0123456789abcdefABCDEF") == 64;
}

// Read through the game filesystem so maps in a PAK and loose maps match
// exactly what this client would load. The caller can request a session copy.
static int otx_read_installed_bsp(const char *id, const oj_node_t *bsp, void **out)
{
    char path[MAX_QPATH], hash[Q2PX_CFG_SHA256_HEX];
    void *data = NULL;
    if (Q_snprintf(path, sizeof(path), "maps/%s.bsp", id) >= sizeof(path))
        return 0;
    int len = FS_LoadFileForGame(OJ_GetStr(OJ_Get(otx.manifest, "runtime"), "game", ""), path, &data);
    if (len < 0)
        return 0;
    Q2PROX_CfgSha256Hex(data, len, hash);
    bool ok = len > 0 && !Q_stricmp(hash, OJ_GetStr(bsp, "sha256", ""));
    if (ok && out)
        *out = data;
    else
        FS_FreeFile(data);
    return ok ? len : 0;
}

static void otx_load_maps(void)
{
    const oj_node_t *maps = OJ_Get(otx.manifest, "maps");
    otx.num_maps = OJ_Len(maps);
    otx.maps = otx.num_maps ? Z_Mallocz(sizeof(*otx.maps) * otx.num_maps) : NULL;
    for (int k = 0; k < otx.num_maps; k++) {
        const oj_node_t *m = OJ_At(maps, k);
        otx_map_t *map = &otx.maps[k];
        map->id = OJ_GetStr(m, "id", "");
        map->name = OJ_GetStr(m, "name", map->id);
    }
}

// The client must load the same BSP the local server runs. A missing map is
// installed from the package; a different map with the same name is never
// overwritten.
bool OTX_MapEnsureClient(int i, char *why, size_t size)
{
    otx_map_t *map;
    const oj_node_t *bsp = NULL, *maps = OJ_Get(otx.manifest, "maps");
    char rel[MAX_QPATH], hex[Q2PX_CFG_SHA256_HEX], want[Q2PX_CFG_SHA256_HEX];
    void *data = NULL;
    int len;
    bool ru = OTX_RussianUI();

    if (i < 0 || i >= otx.num_maps)
        return false;
    map = &otx.maps[i];
    bsp = OJ_Get(OJ_At(maps, i), "bsp");
    const oj_node_t *req = OJ_Get(OJ_At(maps, i), "required");
    for (int k = 0; k < OJ_Len(req); k++) {
        if (!otx_package_file_ok(OJ_Str(OJ_At(req, k), ""))) {
            Q_snprintf(why, size, ru ? "для карты %s не хватает файлов ботов" :
                                       "bot data missing for %s", map->id);
            return false;
        }
    }
    Q_strlcpy(want, OJ_GetStr(bsp, "sha256", ""), sizeof(want));
    Q_strupr(want);
    Q_snprintf(rel, sizeof(rel), "maps/%s.bsp", map->id);
    len = FS_LoadFileForGame(OJ_GetStr(OJ_Get(otx.manifest, "runtime"), "game", ""), rel, &data);
    if (len >= 0) {
        Q2PROX_CfgSha256Hex(data, (size_t)len, hex);
        FS_FreeFile(data);
        if (len > 0 && !strcmp(hex, want))
            return true;
        Q_snprintf(map->reason, sizeof(map->reason), ru ? "у вас другая карта %s.bsp" : "a different %s.bsp is installed", map->id);
        Q_strlcpy(why, map->reason, size);
        return false;
    }
    if (otx_installed_bsp(bsp)) {
        Q_snprintf(why, size, ru ? "установи карту %s из Quake II" : "install the %s map from Quake II", map->id);
        return false;
    }
    // install the package's copy into the writable base maps folder
    {
        char src[MAX_OSPATH], dst[MAX_OSPATH], dir[MAX_OSPATH], own[MAX_OSPATH];
        const char *base = sys_homedir && sys_homedir->string[0] ? sys_homedir->string : sys_basedir->string;
        Q_snprintf(src, sizeof(src), "%s/%s", otx.dir, OJ_GetStr(bsp, "path", ""));
        Q_snprintf(dir, sizeof(dir), "%s/" BASEGAME "/maps", base);
        Q_snprintf(dst, sizeof(dst), "%s/%s.bsp", dir, map->id);
        if (otx_refuse_readonly(why, size))
            return false;
        intptr_t lock = OTX_TryLock("maps.lock", why, size);
        if (lock == -1)
            return false;
        oj_node_t *rec = NULL;
        oj_writer_t w = { 0 };
        bool ok = false;
        if (!OTX_RootPath(own, sizeof(own), "installed_maps.json") ||
            !OTX_ReadRecord(own, 1 << 20, &rec, why, size))
            goto done;
        const oj_node_t *entries = OJ_Get(rec, "maps");
        if (rec && (strcmp(OJ_GetStr(rec, "format", ""), "q2prox-otx-installed-maps") ||
                    !entries || entries->type != OJ_ARRAY)) {
            Q_snprintf(why, size, "invalid installed_maps.json");
            goto done;
        }
        OJW_Open(&w, '{');
        OJW_KeyStr(&w, "format", "q2prox-otx-installed-maps");
        OJW_Key(&w, "maps");
        OJW_Open(&w, '[');
        for (int k = 0; k < OJ_Len(entries); k++) {
            const oj_node_t *e = OJ_At(entries, k);
            const char *id = OJ_GetStr(e, "id", "");
            if (!otx_map_token(id, strlen(id)) || !otx_valid_bsp_digest(OJ_GetStr(e, "sha256", "")) ||
                !*OJ_GetStr(e, "package", "")) {
                Q_snprintf(why, size, "invalid map record in installed_maps.json");
                goto done;
            }
            if (!strcmp(map->id, id))
                continue;
            OJW_Open(&w, '{');
            OJW_KeyStr(&w, "id", id);
            OJW_KeyStr(&w, "sha256", OJ_GetStr(e, "sha256", ""));
            OJW_KeyStr(&w, "package", OJ_GetStr(e, "package", ""));
            OJW_Close(&w, '}');
        }
        OJW_Open(&w, '{');
        OJW_KeyStr(&w, "id", map->id);
        OJW_KeyStr(&w, "sha256", want);
        OJW_KeyStr(&w, "package", otx.package_id);
        OJW_Close(&w, '}');
        OJW_Close(&w, ']');
        OJW_Close(&w, '}');
        if (w.bad) {
            Q_snprintf(why, size, "cannot serialize installed_maps.json");
            goto done;
        }
        _mkdir(dir);
#ifdef _WIN32
        if (!CopyFileA(src, dst, TRUE)) {
            Q_snprintf(why, size, ru ? "не удалось установить %s.bsp" : "cannot install %s.bsp", map->id);
            goto done;
        }
        ok = OTX_WriteAtomic(own, w.buf, w.len, why, size);
        if (!ok && !DeleteFileA(dst))
            Com_WPrintf("OpenTDM-X: cannot undo map installation: %s\n", dst);
#endif
done:
        OJW_Free(&w);
        OJ_Free(rec);
        OTX_Unlock(lock);
        return ok;
    }
}

// The private dedicated has its own search path. Include installed maps
// in its session home so a map vote also works after starting on another map.
static int otx_session_start_map;

bool OTX_PrepareSessionMaps(const char *home, int start, char *why, size_t size)
{
    const oj_node_t *maps = OJ_Get(otx.manifest, "maps");
    otx_session_start_map = start;
    for (int i = 0; i < otx.num_maps; i++) {
        otx_map_t *map = &otx.maps[i];
        const oj_node_t *bsp = OJ_Get(OJ_At(maps, i), "bsp");
        map->session_available = false;
        if (!otx_installed_bsp(bsp)) {
            map->session_available = otx_package_file_ok(OJ_GetStr(bsp, "path", ""));
            continue;
        }
        char dir[MAX_OSPATH], path[MAX_OSPATH];
        void *data = NULL;
        int len = otx_read_installed_bsp(map->id, bsp, &data);
        if (!len) {
            if (i != start)
                continue;
            Q_snprintf(why, size, "missing or different installed map: %s", map->id);
            return false;
        }
        bool ok = Q_snprintf(dir, sizeof(dir), "%s/" BASEGAME "/maps", home) < sizeof(dir) &&
                  Q_snprintf(path, sizeof(path), "%s/%s.bsp", dir, map->id) < sizeof(path);
        if (ok) {
            otx_mkdirs(dir);
            ok = OTX_WriteAtomic(path, data, len, why, size);
        } else {
            Q_strlcpy(why, "map path too long", size);
        }
        FS_FreeFile(data);
        if (!ok)
            return false;
        map->session_available = true;
    }
    return true;
}

// ---------------------------------------------------------------- session snapshot

// Keep the saved rotation intact when a package removes a map or an
// installed BSP is unavailable. The server requires at least one valid map.
const char *OTX_SessionParamValue(int i, char rotation[OTX_VALUE_MAX])
{
    const char *value = OTX_ParamValue(i);
    if (otx.params[i].type != OTXT_MAPLIST)
        return value;

    char list[OTX_VALUE_MAX], *save = NULL;
    Q_strlcpy(list, value, sizeof(list));
    rotation[0] = 0;
    for (char *name = strtok_r(list, " ", &save); name; name = strtok_r(NULL, " ", &save)) {
        int index = OTX_MapIndex(name);
        if (index < 0 || !otx.maps[index].session_available)
            continue;
        if (*rotation)
            Q_strlcat(rotation, " ", OTX_VALUE_MAX);
        Q_strlcat(rotation, otx.maps[index].id, OTX_VALUE_MAX);
    }
    return *rotation ? rotation : otx.maps[otx_session_start_map].id;
}

bool OTX_WriteSnapshot(const char *ospath, const char *session, char *why, size_t size)
{
    oj_writer_t w = { 0 };
    char first[160], rotation[OTX_VALUE_MAX];
    bool ok;
    if (OTX_InvalidParams(first, sizeof(first))) {
        Q_snprintf(why, size, "%s", first);
        return false;
    }
    OJW_Open(&w, '{');
    OJW_KeyStr(&w, "format", "q2prox-otx-session");
    OJW_KeyInt(&w, "format_version", 1);
    OJW_KeyStr(&w, "session", session);
    OJW_KeyStr(&w, "package", otx.package_id);
    OJW_Key(&w, "values");
    OJW_Open(&w, '{');
    for (int i = 0; i < otx.num_params; i++)
        if (otx.params[i].server_cvar)
            OJW_KeyStr(&w, otx.params[i].id, OTX_SessionParamValue(i, rotation));
    OJW_Close(&w, '}');
    OJW_Close(&w, '}');
    ok = !w.bad && OTX_WriteAtomic(ospath, w.buf, w.len, why, size);
    OJW_Free(&w);
    return ok;
}

// ---------------------------------------------------------------- generation

// ---------------------------------------------------------------- console / browser help

// Help rows of cl_otx_cfg_<id>, built from the catalog when first asked.
// The Cvar Browser copies rows and keeps their strings, so rows of an
// unloaded generation stay allocated for the rest of the process (a reload
// happens only on an update or a rollback).
static q2prox_cvar_info_t *otx_info_rows;

static void otx_free_info(void)
{
    otx_info_rows = NULL;
}

static char *otx_values_text(const otx_param_t *p, bool ru)
{
    char buf[2048] = "";
    const char *unit = !p->unit ? "" : !strcmp(p->unit, "s") ? (ru ? " с" : " s") : !strcmp(p->unit, "ms") ? (ru ? " мс" : " ms") :
                       !strcmp(p->unit, "u") ? (ru ? " ед." : " u") : !strcmp(p->unit, "deg") ? "°" : !strcmp(p->unit, "%") ? "%" : "";
    for (int k = 0; k < p->num_special; k++)
        Q_strlcat(buf, va("%s%s=%s", *buf ? " | " : "", p->special[k].value, OJ_Lang(p->special[k].label, ru, "")), sizeof(buf));
    switch (p->type) {
    case OTXT_BOOL:
        Q_strlcat(buf, ru ? "0=выкл | 1=вкл" : "0=off | 1=on", sizeof(buf));
        break;
    case OTXT_ENUM:
        for (int k = 0; k < p->num_options; k++)
            Q_strlcat(buf, va("%s%s=%s", *buf ? " | " : "", p->options[k].value, OJ_Lang(p->options[k].label, ru, "")),
                      sizeof(buf));
        break;
    case OTXT_INT:
    case OTXT_FLOAT:
        if (p->has_min || p->has_max)
            Q_strlcat(buf, va("%s%s..%s%s", *buf ? " | " : "", p->has_min ? va("%g", p->min) : "",
                              p->has_max ? va("%g", p->max) : "", unit), sizeof(buf));
        break;
    case OTXT_MAP:
        Q_strlcat(buf, ru ? "карта из списка поддерживаемых" : "a supported map", sizeof(buf));
        break;
    case OTXT_MAPLIST:
        Q_strlcat(buf, ru ? "карты через пробел" : "maps separated by spaces", sizeof(buf));
        break;
    case OTXT_MAPSTYLES:
        Q_strlcat(buf, ru ? "карта:стиль через запятую" : "map:style separated by commas", sizeof(buf));
        break;
    default:
        Q_strlcat(buf, ru ? "текст" : "text", sizeof(buf));
        break;
    }
    Q_strlcat(buf, va(ru ? " (по умолчанию %s)" : " (default %s)", *p->def ? p->def : (ru ? "пусто" : "empty")), sizeof(buf));
    return strdup(buf);
}

static const q2prox_cvar_info_t *otx_cvar_info(const char *name)
{
    int i;
    if (strncmp(name, OTX_CVAR_PREFIX, strlen(OTX_CVAR_PREFIX)) || !otx.loaded ||
        (i = OTX_ParamIndex(name + strlen(OTX_CVAR_PREFIX))) < 0)
        return NULL;
    if (!otx_info_rows)
        otx_info_rows = calloc(otx.num_params, sizeof(*otx_info_rows));
    if (!otx_info_rows)
        return NULL;
    q2prox_cvar_info_t *row = &otx_info_rows[i];
    if (!row->name) {
        const otx_param_t *p = &otx.params[i];
        const char *en = OJ_Lang(p->label, false, p->id), *ru = OJ_Lang(p->label, true, p->id);
        row->name = strdup(va(OTX_CVAR_PREFIX "%s", p->id));
        row->desc = strdup(va("OpenTDM-X (bot package): %s. %s", en, OJ_Lang(p->help, false, "")));
        row->desc_ru = strdup(va("OpenTDM-X (пакет ботов): %s. %s", ru, OJ_Lang(p->help, true, "")));
        row->values = otx_values_text(p, false);
        row->values_ru = otx_values_text(p, true);
        row->source = Q2PROX_CVAR_Q2PROX;
    }
    return row;
}

static void otx_unload(void)
{
    otx_lease_set(false);
    otx_free_info();
    otx_free_presets();
    for (int i = 0; i < otx.num_params; i++) {
        Z_Free(otx.params[i].options);
        Z_Free(otx.params[i].special);
        if (otx.params[i].cvar)
            otx.params[i].cvar->changed = NULL;
    }
    Z_Free(otx.params);
    Z_Free(otx.roster);
    Z_Free(otx.maps);
    OJ_Free(otx.manifest);
    OJ_Free(otx.catalog);
    OJ_Free(otx.menu);
    otx.params = NULL;
    otx.roster = NULL;
    otx.maps = NULL;
    otx.manifest = otx.catalog = otx.menu = NULL;
    otx.num_params = otx.num_roster = otx.num_maps = 0;
    otx.loaded = false;
}

// ---------------------------------------------------------------- package semantics

// What this host's pages understand (ui/otx_menu.c acts on exactly these).
static const char *const otx_menu_actions[] = {
    "play_start", "play_return", "session_stop", "session_apply_now", "settings_reset_page",
    "update_check", "update_download", "update_cancel", "update_restart", NULL
};
static const char *const otx_menu_statuses[] = {
    "installed_version", "update_state", "session_state", "pending_changes", "preset_state",
    "next_update_check", NULL
};
static const char *const otx_menu_facts[] = {
    "session_running", "pending_changes", "update_available", "update_staged", NULL
};

static bool otx_in(const char *const *list, const char *s)
{
    for (int k = 0; list[k]; k++)
        if (!strcmp(list[k], s))
            return true;
    return false;
}

static const oj_node_t *otx_page_node(const char *id)
{
    const oj_node_t *pages = OJ_Get(otx.menu, "pages");
    for (int k = 0; k < OJ_Len(pages); k++)
        if (!strcmp(OJ_GetStr(OJ_At(pages, k), "id", ""), id))
            return OJ_At(pages, k);
    return NULL;
}

// a roster field name used by editor pages ("skill"), known to every entry
static bool otx_roster_field_ok(const char *field)
{
    if (!otx.num_roster)
        return false;
    for (int r = 0; r < otx.num_roster; r++)
        if (!OJ_Get(otx.roster[r].fields, field))
            return false;
    return true;
}

static bool otx_check_condition(const oj_node_t *c, const char *page, char *why, size_t size)
{
    const oj_node_t *n;
    if (!c)
        return true;
    if (c->type != OJ_OBJECT) {
        Q_snprintf(why, size, "menu page %s: a condition is not an object", page);
        return false;
    }
    if ((n = OJ_Get(c, "all")) || (n = OJ_Get(c, "any"))) {
        for (int k = 0; k < OJ_Len(n); k++)
            if (!otx_check_condition(OJ_At(n, k), page, why, size))
                return false;
        return true;
    }
    if ((n = OJ_Get(c, "not")))
        return otx_check_condition(n, page, why, size);
    if (OJ_Get(c, "host")) {
        if (!otx_in(otx_menu_facts, OJ_GetStr(c, "host", ""))) {
            Q_snprintf(why, size, "menu page %s: unknown host fact %s", page, OJ_GetStr(c, "host", ""));
            return false;
        }
        return true;
    }
    if (OJ_Get(c, "field") ? !otx_roster_field_ok(OJ_GetStr(c, "field", "")) :
                             OTX_ParamIndex(OJ_GetStr(c, "param", "")) < 0) {
        Q_snprintf(why, size, "menu page %s: condition on unknown setting %s", page,
                   OJ_GetStr(c, "field", OJ_GetStr(c, "param", "?")));
        return false;
    }
    if (!otx_in((const char *const[]){ "eq", "ne", "lt", "le", "gt", "ge", NULL }, OJ_GetStr(c, "op", "eq"))) {
        Q_snprintf(why, size, "menu page %s: unknown comparison %s", page, OJ_GetStr(c, "op", ""));
        return false;
    }
    return true;
}

// the setting a param/maps/mapstyles item names, or -1 / -2 (field)
static int otx_item_param(const oj_node_t *item, const char *page, char *why, size_t size, bool *field_ok)
{
    *field_ok = false;
    if (OJ_Get(item, "field")) {
        const char *f = OJ_GetStr(item, "field", "");
        if (!otx_roster_field_ok(f)) {
            Q_snprintf(why, size, "menu page %s: unknown bot field %s", page, f);
            return -1;
        }
        *field_ok = true;
        return OTX_RosterField(0, f);
    }
    int i = OTX_ParamIndex(OJ_GetStr(item, "id", ""));
    if (i < 0)
        Q_snprintf(why, size, "menu page %s: unknown setting %s", page, OJ_GetStr(item, "id", ""));
    return i;
}

static bool otx_check_menu(char *why, size_t size)
{
    const oj_node_t *pages = OJ_Get(otx.menu, "pages");
    const char *root = OJ_GetStr(otx.menu, "root_id", "");
    if (!OJ_Len(pages) || !*root || !otx_page_node(root) ||
        strcmp(root, OJ_GetStr(otx.manifest, "root_id", root))) {
        Q_snprintf(why, size, "menu has no root page %s", root);
        return false;
    }
    for (int k = 0; k < OJ_Len(pages); k++) {
        const oj_node_t *pg = OJ_At(pages, k), *items = OJ_Get(pg, "items");
        const char *id = OJ_GetStr(pg, "id", "");
        if (!*id || otx_page_node(id) != pg) {
            Q_snprintf(why, size, "menu page #%d has no id or a duplicate id %s", k, id);
            return false;
        }
        for (int m = 0; m < OJ_Len(items); m++) {
            const oj_node_t *it = OJ_At(items, m);
            const char *kind = OJ_GetStr(it, "kind", "");
            bool field;
            int i;
            if (!otx_check_condition(OJ_Get(it, "visible_if"), id, why, size) ||
                !otx_check_condition(OJ_Get(it, "enabled_if"), id, why, size))
                return false;
            if (!strcmp(kind, "link")) {
                const char *target = OJ_GetStr(it, "page", "");
                if (strcmp(target, "host:updates") && !otx_page_node(target)) {
                    Q_snprintf(why, size, "menu page %s links to a missing page %s", id, target);
                    return false;
                }
            } else if (!strcmp(kind, "param") || !strcmp(kind, "map_pick") || !strcmp(kind, "maps") ||
                       !strcmp(kind, "mapstyles")) {
                if ((i = otx_item_param(it, id, why, size, &field)) < 0)
                    return false;
                otx_type_t want = !strcmp(kind, "maps") ? OTXT_MAPLIST : !strcmp(kind, "mapstyles") ? OTXT_MAPSTYLES :
                                  !strcmp(kind, "map_pick") ? OTXT_MAP : otx.params[i].type;
                if (otx.params[i].type != want) {
                    Q_snprintf(why, size, "menu page %s: %s item on %s of another type", id, kind, otx.params[i].id);
                    return false;
                }
            } else if (!strcmp(kind, "group")) {
                const char *g = OJ_GetStr(it, "group", "");
                bool any = false;
                for (int p = 0; p < otx.num_params && !any; p++)
                    any = !strcmp(otx.params[p].group, g);
                if (!any) {
                    Q_snprintf(why, size, "menu page %s: unknown settings group %s", id, g);
                    return false;
                }
            } else if (!strcmp(kind, "roster")) {
                if (!otx_page_node(OJ_GetStr(it, "editor", ""))) {
                    Q_snprintf(why, size, "menu page %s: missing bot editor page %s", id, OJ_GetStr(it, "editor", ""));
                    return false;
                }
            } else if (!strcmp(kind, "presets")) {
                if (!otx_in((const char *const[]){ "all", "factory", "user", NULL }, OJ_GetStr(it, "scope", "all"))) {
                    Q_snprintf(why, size, "menu page %s: unknown preset scope", id);
                    return false;
                }
            } else if (!strcmp(kind, "action")) {
                if (!otx_in(otx_menu_actions, OJ_GetStr(it, "action", ""))) {
                    Q_snprintf(why, size, "menu page %s: unknown action %s", id, OJ_GetStr(it, "action", ""));
                    return false;
                }
            } else if (!strcmp(kind, "status")) {
                if (!otx_in(otx_menu_statuses, OJ_GetStr(it, "source", ""))) {
                    Q_snprintf(why, size, "menu page %s: unknown status %s", id, OJ_GetStr(it, "source", ""));
                    return false;
                }
            }
            // other kinds are optional presentation: shown as a disabled line
        }
    }
    return true;
}

// Everything a generation must hold beyond hashes, checked before it can
// become active and on every load; reads only, registers nothing.
static bool otx_check_semantics(char *why, size_t size)
{
    char err[160];
    const oj_node_t *rt = OJ_Get(otx.manifest, "runtime"), *ls = OJ_Get(otx.catalog, "local_session");
    // catalog: every default is a valid value of its own parameter
    for (int i = 0; i < otx.num_params; i++) {
        const otx_param_t *p = &otx.params[i];
        if ((p->type == OTXT_ENUM && !p->num_options) || (p->has_min && p->has_max && p->min > p->max)) {
            Q_snprintf(why, size, "catalog: %s has no options or an empty range", p->id);
            return false;
        }
        if (!OTX_ParamValidate(i, p->def, NULL, err, sizeof(err))) {
            Q_snprintf(why, size, "catalog: default of %s: %s", p->id, err);
            return false;
        }
    }
    if (OJ_Len(OJ_Get(otx.catalog, "roster")) && OJ_GetInt(OJ_Get(otx.catalog, "roster"), "max", 0) < otx.num_roster) {
        Q_snprintf(why, size, "catalog: roster holds more bots than its maximum");
        return false;
    }
    for (int k = 0; k < 3; k++) {
        static const char *const keys[] = { "start_map_param", "rotation_param", NULL };
        const char *id = k < 2 ? OJ_GetStr(ls, keys[k], NULL) : OJ_GetStr(OJ_Get(ls, "maxclients"), "param", NULL);
        if (id && OTX_ParamIndex(id) < 0) {
            Q_snprintf(why, size, "catalog: local session names an unknown setting %s", id);
            return false;
        }
    }
    // runtime and maps point at files of the package
    if (!otx_manifest_file(OJ_GetStr(rt, "dedicated", "")) || !otx_manifest_file(OJ_GetStr(rt, "module", "")) ||
        !otx_map_token(OJ_GetStr(rt, "game", ""), strlen(OJ_GetStr(rt, "game", "")))) {
        Q_snprintf(why, size, "manifest: the runtime is not part of the package");
        return false;
    }
    for (int k = 0; k < otx.num_maps; k++) {
        const oj_node_t *bsp = OJ_Get(OJ_At(OJ_Get(otx.manifest, "maps"), k), "bsp");
        const char *path = OJ_GetStr(bsp, "path", "");
        bool valid = otx_installed_bsp(bsp) ? !*path && otx_valid_bsp_digest(OJ_GetStr(bsp, "sha256", ""))
                                            : otx_manifest_file(path) != NULL;
        if (!otx_map_token(otx.maps[k].id, strlen(otx.maps[k].id)) || !valid) {
            Q_snprintf(why, size, "manifest: invalid BSP for map %s", otx.maps[k].id);
            return false;
        }
    }
    if (!otx_check_menu(why, size))
        return false;
    // factory presets: same schema, known settings, valid as one snapshot
    for (int k = 0; k < otx.num_factory; k++) {
        const otx_preset_t *pr = &otx.presets[k];
        const oj_node_t *values = OJ_Get(pr->doc, "values");
        const char **proposed;
        bool ok = true;
        if (strcmp(OJ_GetStr(pr->doc, "schema_id", ""), OJ_GetStr(otx.catalog, "schema_id", "?"))) {
            Q_snprintf(why, size, "preset %s: another settings schema", pr->id);
            return false;
        }
        for (int v = 0; v < OJ_Len(values); v++)
            if (OTX_ParamIndex(OJ_At(values, v)->key) < 0) {
                Q_snprintf(why, size, "preset %s: unknown setting %s", pr->id, OJ_At(values, v)->key);
                return false;
            }
        proposed = Z_Mallocz(sizeof(*proposed) * otx.num_params);
        for (int i = 0; i < otx.num_params; i++)
            if (otx.params[i].preset)
                proposed[i] = otx_preset_value(pr, &otx.params[i]);
        for (int i = 0; i < otx.num_params && ok; i++)
            if (proposed[i] && !OTX_ParamValidate(i, proposed[i], proposed, err, sizeof(err))) {
                Q_snprintf(why, size, "preset %s: %s: %s", pr->id, otx.params[i].id, err);
                ok = false;
            }
        Z_Free(proposed);
        if (!ok)
            return false;
    }
    return true;
}

static bool otx_range_ok(const oj_node_t *host, const char *key, int mine)
{
    const oj_node_t *r = OJ_Get(host, key);
    return OJ_Len(r) == 2 && atoi(OJ_Str(OJ_At(r, 0), "0")) <= mine && mine <= atoi(OJ_Str(OJ_At(r, 1), "0"));
}

static bool otx_load_dir(char *why, size_t size);

static bool otx_load_generation(char *why, size_t size)
{
    char path[MAX_OSPATH], err[128];
    oj_node_t *cur;
    const char *active;

    if (!OTX_RootPath(path, sizeof(path), "current.json"))
        return false;
    cur = OJ_LoadFile(path, 65536, err, sizeof(err));
    if (!cur) {
        Q_snprintf(why, size, OTX_RussianUI() ? "пакет OpenTDM-X не установлен" : "no OpenTDM-X package installed");
        return false;
    }
    active = OJ_GetStr(cur, "active", "");
    for (const char *c = active; *c; c++)
        if (!Q_isalnum(*c) && *c != '.' && *c != '_' && *c != '-')
            active = "";
    if (!*active) {
        OJ_Free(cur);
        Q_snprintf(why, size, "current.json names no valid generation");
        return false;
    }
    Q_snprintf(otx.dir, sizeof(otx.dir), "%s/runtime/versions/%s", otx.root, active);
    OJ_Free(cur);
    return otx_load_dir(why, size);
}

// Loads the generation in otx.dir: documents, catalog, maps, presets and
// their semantic check. Registers no cvar and changes no user value.
static bool otx_load_dir(char *why, size_t size)
{
    char path[MAX_OSPATH], err[128];
    const oj_node_t *req;

    Q_snprintf(path, sizeof(path), "%s/manifest.json", otx.dir);
    if (!(otx.manifest = OJ_LoadFile(path, 8 << 20, err, sizeof(err)))) {
        Q_snprintf(why, size, "manifest: %s", err);
        return false;
    }
    if (strcmp(OJ_GetStr(otx.manifest, "format", ""), "q2prox-otx-package") ||
        strcmp(OJ_GetStr(otx.manifest, "os", ""), "windows") || strcmp(OJ_GetStr(otx.manifest, "arch", ""), "x86_64")) {
        Q_snprintf(why, size, "not a Windows x86_64 OpenTDM-X package");
        return false;
    }
    const oj_node_t *host = OJ_Get(otx.manifest, "host");
    if (!otx_range_ok(host, "ui", OTX_HOST_UI) || !otx_range_ok(host, "catalog", OTX_HOST_CATALOG) ||
        !otx_range_ok(host, "ipc", OTX_HOST_IPC) || !otx_range_ok(host, "package", OTX_HOST_PACKAGE)) {
        Q_snprintf(why, size, "package needs a different integration version");
        return false;
    }
    req = OJ_Get(otx.manifest, "requires");
    for (int k = 0; k < OJ_Len(req); k++) {
        const char *feature = OJ_Str(OJ_At(req, k), "");
        bool known = false;
        for (int f = 0; otx_known_features[f]; f++)
            known |= !strcmp(feature, otx_known_features[f]);
        if (!known) {
            Q_snprintf(why, size, "package requires unknown feature %s", feature);
            return false;
        }
    }
    otx.package_id = OJ_GetStr(otx.manifest, "package_id", "");
    otx.version = OJ_GetStr(otx.manifest, "version", "");
    otx.channel = OJ_GetStr(otx.manifest, "channel", "");
    otx.date = OJ_GetStr(otx.manifest, "date", "");
    otx.release_seq = OJ_GetInt(otx.manifest, "release_seq", 0);

    Q_snprintf(path, sizeof(path), "%s/settings/catalog.json", otx.dir);
    if (!(otx.catalog = OJ_LoadFile(path, 8 << 20, err, sizeof(err)))) {
        Q_snprintf(why, size, "catalog: %s", err);
        return false;
    }
    Q_snprintf(path, sizeof(path), "%s/ui/menu.json", otx.dir);
    if (!(otx.menu = OJ_LoadFile(path, 4 << 20, err, sizeof(err))) ||
        strcmp(OJ_GetStr(otx.menu, "format", ""), "q2prox-otx-menu") ||
        OJ_GetInt(otx.menu, "ui_version", 0) != OTX_HOST_UI) {
        Q_snprintf(why, size, "menu: %s", otx.menu ? "unsupported menu document" : err);
        return false;
    }
    if (!otx_parse_catalog(why, size))
        return false;
    otx_load_maps();
    otx_load_presets();
    return otx_check_semantics(why, size);
}

// Checks a generation directory (a prepared update) exactly as it would be
// loaded, without registering anything; only while no generation is loaded.
bool OTX_HostValidateDir(const char *dir, char *why, size_t size)
{
    bool ok;
    if (otx.loaded) {
        Q_snprintf(why, size, "a generation is loaded");
        return false;
    }
    Q_strlcpy(otx.dir, dir, sizeof(otx.dir));
    ok = otx_load_dir(why, size);
    otx_unload();
    otx.dir[0] = 0;
    return ok;
}

void OTX_HostReload(void)
{
    char err[256], path[MAX_OSPATH];
    otx_unload();
    otx.error[0] = 0;
    if (OTX_RootPath(path, sizeof(path), "desired.json")) {
        OJ_Free(otx_desired_meta);
        otx_desired_meta = OJ_LoadFile(path, 4 << 20, err, sizeof(err));
    }
    bool ok = otx_load_generation(otx.error, sizeof(otx.error));
    if (!ok && OTX_UpdateRecoverLoadFailure(otx.error)) {
        // the active generation cannot be used: the last working one is back
        otx_unload();
        otx.error[0] = 0;
        ok = otx_load_generation(otx.error, sizeof(otx.error));
    }
    otx.loaded = ok;
    if (otx.loaded) {
        otx_lease_set(true);
        otx_register_params();
        otx_migrate();
        Com_DPrintf("OpenTDM-X: %s (%s), %d settings, %d maps, %d presets\n", otx.version, otx.package_id,
                    otx.num_params, otx.num_maps, otx.num_presets);
    } else {
        Com_DPrintf("OpenTDM-X integration: %s\n", otx.error);
        otx_unload();
    }
    otx.generation++;
    UI_OTXInvalidate();
}

static void OTX_Status_f(void)
{
    char buf[256];
    if (!otx.loaded) {
        Com_Printf("OpenTDM-X: %s\n", otx.error);
        return;
    }
    Com_Printf("OpenTDM-X %s (%s, %s), %d settings, %d maps, %d presets\n", otx.version, otx.package_id,
               otx.channel, otx.num_params, otx.num_maps, otx.num_presets);
    OTX_PresetState(buf, sizeof(buf));
    Com_Printf("Gameplay preset: %s\n", buf);
    OTX_SessionStatusText(buf, sizeof(buf));
    Com_Printf("Local game: %s\n", buf);
    OTX_SessionPendingIds(buf, sizeof(buf));
    if (*buf)
        Com_Printf("Waiting for the next warmup: %s\n", buf);
    OTX_UpdateStateText(buf, sizeof(buf));
    Com_Printf("Updates: %s\n", buf);
}

static void OTX_Play_f(void)
{
    char why[256];
    if (Cmd_From() == FROM_STUFFTEXT) {
        Com_Printf("otx_play is refused from server stufftext.\n");
        return;
    }
    if (!OTX_SessionStart(why, sizeof(why)))
        Com_Printf("OpenTDM-X: %s\n", why);
}

static void OTX_ApplyNow_f(void)
{
    if (Cmd_From() == FROM_STUFFTEXT)
        return;
    OTX_SessionApplyNow();
}

// $otx_session_phase / $otx_session_pending: the owned local game, for scripts
static size_t OTX_SessionPhase_m(char *buffer, size_t size)
{
    return Q_strlcpy(buffer, OTX_SessionPhase(), size);
}

static size_t OTX_SessionPendingCount_m(char *buffer, size_t size)
{
    char ids[512];
    int n = 0;
    OTX_SessionPendingIds(ids, sizeof(ids));
    for (const char *c = ids; *ids && c; c = strchr(c + 1, ','))
        n++;
    return Q_scnprintf(buffer, size, "%d", n);
}

static void OTX_Stop_f(void)
{
    if (Cmd_From() == FROM_STUFFTEXT)
        return;
    OTX_SessionStop();
}

static void OTX_PresetApply_f(void)
{
    char why[256];
    if (Cmd_From() == FROM_STUFFTEXT) {
        Com_Printf("otx_preset_apply is refused from server stufftext.\n");
        return;
    }
    for (int k = 0; k < otx.num_presets; k++)
        if (!strcmp(otx.presets[k].id, Cmd_Argv(1))) {
            if (OTX_PresetApply(k, why, sizeof(why)))
                Com_Printf("OpenTDM-X: preset %s applied.\n", otx.presets[k].name_en);
            else
                Com_Printf("OpenTDM-X: preset not applied: %s\n", why);
            return;
        }
    Com_Printf("Usage: otx_preset_apply <preset id>\n");
}

// Console twin of the Presets page: list, and the user-preset admin actions.
static void OTX_Preset_f(void)
{
    const char *op = Cmd_Argv(1);
    char why[256] = "", state[256];
    int index = -1;
    bool ok;
    if (Cmd_From() == FROM_STUFFTEXT) {
        Com_Printf("otx_preset is refused from server stufftext.\n");
        return;
    }
    if (!otx.loaded) {
        Com_Printf("OpenTDM-X: %s\n", otx.error);
        return;
    }
    if (!strcmp(op, "list")) {
        OTX_PresetState(state, sizeof(state));
        for (int k = 0; k < otx.num_presets; k++)
            Com_Printf("%s %-10s %s\n", otx.presets[k].user ? "user   " : "factory", otx.presets[k].id,
                       OTX_RussianUI() ? otx.presets[k].name_ru : otx.presets[k].name_en);
        Com_Printf("Gameplay preset: %s\n", state);
        return;
    }
    if (!strcmp(op, "save") && Cmd_Argc() == 3) {
        ok = OTX_PresetSaveUser(Cmd_Argv(2), -1, why, sizeof(why));
    } else {
        for (int k = otx.num_factory; k < otx.num_presets; k++)
            if (!strcmp(otx.presets[k].id, Cmd_Argv(2)))
                index = k;
        if (index < 0 || !(Cmd_Argc() == (strcmp(op, "rename") ? 3 : 4))) {
            Com_Printf("Usage: otx_preset list | save <name> | rename <user id> <name> | "
                       "duplicate <user id> | delete <user id>\n");
            return;
        }
        if (!strcmp(op, "rename"))
            ok = OTX_PresetRename(index, Cmd_Argv(3), why, sizeof(why));
        else if (!strcmp(op, "duplicate"))
            ok = OTX_PresetDuplicate(index, why, sizeof(why));
        else if (!strcmp(op, "delete"))
            ok = OTX_PresetDelete(index, why, sizeof(why));
        else
            ok = false;
    }
    Com_Printf(ok ? "OpenTDM-X: done.\n" : "OpenTDM-X: not done: %s\n", why);
}

void OTX_HostInit(void)
{
    memset(&otx, 0, sizeof(otx));
    cl_otx_preset_last = Cvar_Get("cl_otx_preset_last", "", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    if (!otx_compute_root(otx.root, sizeof(otx.root))) {
        Q_strlcpy(otx.error, "path too long", sizeof(otx.error));
        return;
    }
    Cmd_AddCommand("otx_status", OTX_Status_f);
    Q2PROX_CvarInfo_SetDynamicProvider(otx_cvar_info);
    Cmd_AddCommand("otx_play", OTX_Play_f);
    Cmd_AddCommand("otx_stop", OTX_Stop_f);
    Cmd_AddCommand("otx_apply_now", OTX_ApplyNow_f);
    Cmd_AddMacro("otx_session_phase", OTX_SessionPhase_m);
    Cmd_AddMacro("otx_session_pending", OTX_SessionPendingCount_m);
    Cmd_AddCommand("otx_preset_apply", OTX_PresetApply_f);
    Cmd_AddCommand("otx_preset", OTX_Preset_f);
    OTX_UpdateInit();     // finishes or rolls back a pending activation first
    OTX_HostReload();
    OTX_SessionInit();
}

void OTX_HostShutdown(void)
{
    OTX_SessionShutdown();
    OTX_UpdateShutdown();
    otx_save_meta();
    Cmd_RemoveCommand("otx_status");
    Q2PROX_CvarInfo_SetDynamicProvider(NULL);
    Cmd_RemoveCommand("otx_play");
    Cmd_RemoveCommand("otx_stop");
    Cmd_RemoveCommand("otx_apply_now");
    Cmd_RemoveCommand("otx_preset_apply");
    Cmd_RemoveCommand("otx_preset");
    otx_unload();
    OJ_Free(otx_desired_meta);
    otx_desired_meta = NULL;
}

void OTX_HostFrame(void)
{
    static unsigned last;
    if (otx_meta_dirty && cls.realtime - last > 2000) {
        last = cls.realtime;
        otx_save_meta();
    }
    OTX_SessionFrame();
    OTX_UpdateFrame();
}
