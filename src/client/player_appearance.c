/* Global named-player rules. No network state is ever rewritten. */
#include "player_appearance.h"
#include "client/esports.h"

typedef struct {
    cvar_t *enabled, *label, *names, *skin, *color;
    clientinfo_t ci;
    bool valid, has_color;
    color_t tint;
} pa_rule_t;
static pa_rule_t rules[PA_SLOTS];
static struct {
    char name[MAX_QPATH];
    unsigned revision;
    int rule;
} matches[MAX_CLIENTS];
static unsigned revision = 1;
static bool batching;

/* Exact names, with the usual Quake high-bit colour spelling equivalent to
 * ASCII. Preserve valid UTF-8 and fold Latin/Cyrillic uppercase explicitly. */
static unsigned pa_letter(const unsigned char **p)
{
    unsigned c = *(*p)++;
    if (c >= 0xc2 && c <= 0xdf && (**p & 0xc0) == 0x80) {
        c = ((c & 31) << 6) | (*(*p)++ & 63);
        if (c >= 0x410 && c <= 0x42f) c += 32;
        else if (c == 0x401) c = 0x451;
        else if ((c >= 0xc0 && c <= 0xd6) || (c >= 0xd8 && c <= 0xde)) c += 32;
        return c;
    }
    /* 3/4-byte UTF-8 is compared byte-for-byte, with no high-bit stripping. */
    if (c >= 0xe0 && c <= 0xf4) {
        unsigned n = c < 0xf0 ? 2 : 3, v = c;
        const unsigned char *q = *p;
        for (unsigned i = 0; i < n; i++) {
            if ((q[i] & 0xc0) != 0x80) goto legacy;
            v = (v << 8) | q[i];
        }
        *p += n;
        return v;
    }
legacy:
    return Q_tolower(c & 127);
}

static bool pa_equal(const char *a, const char *b)
{
    /* Menu input also supports the game's legacy CP1251 spelling. Fold its
     * Cyrillic case without changing the original nickname stored/displayed. */
    const unsigned char *cx = (const unsigned char *)a, *cy = (const unsigned char *)b;
    while (*cx && *cy) {
        unsigned x = *cx++, y = *cy++;
        x = x >= 0xc0 && x <= 0xdf ? x + 32 : x == 0xa8 ? 0xb8 : Q_tolower(x);
        y = y >= 0xc0 && y <= 0xdf ? y + 32 : y == 0xa8 ? 0xb8 : Q_tolower(y);
        if (x != y) break;
        if (!*cx && !*cy) return true;
    }
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    while (*x && *y)
        if (pa_letter(&x) != pa_letter(&y)) return false;
    return !*x && !*y;
}

/* Return the next trimmed list member, never truncate into a different nick. */
static bool pa_next(const char **cursor, char *name, size_t size)
{
    const char *s = *cursor, *e = strchr(s, ',');
    if (!e) e = s + strlen(s);
    *cursor = *e ? e + 1 : e;
    while (s < e && (*s == ' ' || *s == '\t')) s++;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
    if (e == s || (size_t)(e - s) >= size) return false;
    memcpy(name, s, e - s);
    name[e - s] = 0;
    return true;
}

static bool pa_parse_color(const char *text, color_t *out)
{
    if (text[0] != '#' || strlen(text) != 7) return false;
    unsigned rgb = 0;
    for (int i = 1; i <= 6; i++) {
        int c = Q_tolower((unsigned char)text[i]);
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return false;
        rgb = (rgb << 4) | v;
    }
    out->u32 = MakeColor(rgb >> 16, (rgb >> 8) & 255, rgb & 255, 255);
    return true;
}

static bool pa_valid_skin(const char *skin)
{
    if (!*skin) return true;
    const char *slash = strchr(skin, '/');
    if (!slash || slash == skin || !slash[1] || strchr(slash + 1, '/')) return false;
    /* Names are single path components, no traversal or command syntax. */
    for (const char *p = skin; *p; p++)
        if (!(Q_isalnum(*p) || *p == '_' || *p == '-' || *p == '/')) return false;
    return strlen(skin) + strlen("players//.pcx") < MAX_QPATH;
}

void PA_RefreshAssets(void)
{
    for (int i = 0; i < PA_SLOTS; i++) {
        pa_rule_t *r = &rules[i];
        r->valid = false;
        memset(&r->ci, 0, sizeof(r->ci));
        if (!r->enabled) continue;
        r->has_color = pa_parse_color(r->color->string, &r->tint);
        if (cls.state >= ca_loading && r->enabled->integer && r->names->string[0]
            && r->skin->string[0] && pa_valid_skin(r->skin->string))
            MSO_BuildClientinfo(&r->ci, r->skin->string, &r->valid, va("player preset %d", i + 1));
    }
    if (!++revision) { memset(matches, 0, sizeof(matches)); revision = 1; }
}

static void pa_changed(cvar_t *var)
{
    if (!batching) PA_RefreshAssets();
}

int PA_Match(int client_slot)
{
    if (client_slot < 0 || client_slot >= MAX_CLIENTS) return -1;
    const char *name = cl.clientinfo[client_slot].name;
    if (matches[client_slot].revision == revision && !strcmp(matches[client_slot].name, name))
        return matches[client_slot].rule;
    int result = -1;
    if (*name) for (int i = 0; i < PA_SLOTS; i++) {
        pa_rule_t *r = &rules[i];
        if (!r->enabled || !r->enabled->integer) continue;
        const char *p = r->names->string;
        char nick[MAX_QPATH];
        while (*p) {
            if (pa_next(&p, nick, sizeof(nick)) && pa_equal(nick, name)) { result = i; break; }
        }
        if (result >= 0) break;
    }
    Q_strlcpy(matches[client_slot].name, name, sizeof(matches[client_slot].name));
    matches[client_slot].revision = revision;
    matches[client_slot].rule = result;
    return result;
}

const clientinfo_t *PA_Clientinfo(int client_slot)
{
    int i = PA_Match(client_slot);
    return i >= 0 && rules[i].valid ? &rules[i].ci : NULL;
}

bool PA_Color(int client_slot, color_t *out)
{
    if (cl_esports_mode == ESPORTS_MAXIMUM) return false;
    int i = PA_Match(client_slot);
    if (i < 0 || !rules[i].has_color) return false;
    if (out) *out = rules[i].tint;
    return true;
}

void PA_Read(int slot, player_appearance_t *out)
{
    memset(out, 0, sizeof(*out));
    if (slot < 0 || slot >= PA_SLOTS || !rules[slot].enabled) return;
    pa_rule_t *r = &rules[slot];
    out->enabled = r->enabled->integer != 0;
    Q_strlcpy(out->label, r->label->string, sizeof(out->label));
    Q_strlcpy(out->names, r->names->string, sizeof(out->names));
    Q_strlcpy(out->skin, r->skin->string, sizeof(out->skin));
    Q_strlcpy(out->color, r->color->string, sizeof(out->color));
}

static void pa_store(int slot, const player_appearance_t *value)
{
    pa_rule_t *r = &rules[slot];
    batching = true;
    Cvar_SetByVar(r->enabled, value->enabled ? "1" : "0", FROM_MENU);
    Cvar_SetByVar(r->label, value->label, FROM_MENU);
    Cvar_SetByVar(r->names, value->names, FROM_MENU);
    Cvar_SetByVar(r->skin, value->skin, FROM_MENU);
    Cvar_SetByVar(r->color, value->color, FROM_MENU);
    batching = false;
    PA_RefreshAssets();
}

bool PA_Save(int slot, const player_appearance_t *value, char *error, size_t size)
{
    const bool ru = CL_MenuRussianDisplayEnabled();
    if (slot < 0 || slot >= PA_SLOTS) return false;
    player_appearance_t clean = *value;
    clean.names[0] = 0;
    const char *p = value->names;
    char nick[MAX_QPATH];
    while (*p) {
        if (!pa_next(&p, nick, sizeof(nick))) {
            Q_strlcpy(error, ru ? "Укажи полные ники через запятую, без пустых элементов." : "Enter complete nicknames separated by commas, with no empty entries.", size);
            return false;
        }
        if (clean.names[0]) Q_strlcat(clean.names, ",", sizeof(clean.names));
        Q_strlcat(clean.names, nick, sizeof(clean.names));
    }
    if (!clean.names[0] || (value->names[0] && value->names[strlen(value->names) - 1] == ',')) {
        Q_strlcpy(error, ru ? "Нужен хотя бы один ник игрока. Для удаления используй Очистить." : "At least one player nickname is required. Use Clear to remove a rule.", size);
        return false;
    }
    color_t color;
    if (!pa_valid_skin(value->skin) || (value->color[0] && !pa_parse_color(value->color, &color))) {
        Q_strlcpy(error, ru ? "Некорректная модель/скин или цвет #RRGGBB." : "Invalid model/skin or #RRGGBB colour.", size);
        return false;
    }
    pa_store(slot, &clean);
    if (size) error[0] = 0;
    return true;
}

void PA_Clear(int slot)
{
    if (slot < 0 || slot >= PA_SLOTS) return;
    const player_appearance_t empty = {0};
    pa_store(slot, &empty);
}

void PA_Init(void)
{
    for (int i = 0; i < PA_SLOTS; i++) {
        pa_rule_t *r = &rules[i];
        const unsigned flags = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;
        r->enabled = Cvar_Get(va("cl_player_override_%d_enabled", i + 1), "0", flags);
        r->label = Cvar_Get(va("cl_player_override_%d_label", i + 1), "", flags);
        r->names = Cvar_Get(va("cl_player_override_%d_names", i + 1), "", flags);
        r->skin = Cvar_Get(va("cl_player_override_%d_skin", i + 1), "", flags);
        r->color = Cvar_Get(va("cl_player_override_%d_color", i + 1), "", flags);
        r->enabled->changed = r->names->changed = r->skin->changed = r->color->changed = pa_changed;
    }
    PA_RefreshAssets();
}
