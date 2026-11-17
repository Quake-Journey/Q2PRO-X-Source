/*
===========================================================================
demo_analytics_colors.c — Q2PRO-X demo analytics color editor

Menu name: `q2prox_demoanalytics_colors`

Pushed from `Demo Analytics` via the `analytics colors...` action
row. One menuAction_t per tunable color cvar, each row shows:

    <label>                 <preset-name or "custom">

Where the preset name is one of the 25 entries from the shared
vis_items.h palette (cyan, red, gold, etc.) and "custom" means the
backing cvar holds a hex value outside that palette. Backing cvars
keep their `#RRGGBB` values so old configs and the console/cvar
browser continue to accept raw hex as an expert fallback.

Controls (same family as player-model colors):
    Enter / Right / mouse-click  cycle next preset
    Left                         cycle previous preset
    Backspace / Delete           reset to compile-time default

Palette source:
    VI_PlayerModelPresetCount / _NameByIndex / _ValueByIndex /
    _IndexByValue — exported from vis_items.c.
===========================================================================
*/

#include "ui.h"
#include "../vis_items.h"

/* Fixed list of analytics color cvars. Kept here instead of reaching
 * into demo_analytics.c internals — these names are public / documented
 * in menu status text and `q2prox_cvar_info_q2prox.c`. */
typedef struct {
    const char *cvar_name;
    const char *label;        /* menu row label (EN) */
    const char *label_ru;     /* menu row label (RU) — shown in RU display mode */
    const char *default_hex;  /* compile-time default from Cvar_Get */
} dac_row_def_t;

static const dac_row_def_t dac_rows[] = {
    { "cl_demo_analytics_traffic_low_color",   "Traffic low",    "Трафик: низкий",  "#2060ff" },
    { "cl_demo_analytics_traffic_high_color",  "Traffic high",   "Трафик: высокий", "#ff4030" },
    { "cl_demo_analytics_frag_color",          "Frag dots",      "Точки фрагов",    "#ff3030" },
    { "cl_demo_analytics_pickup_color",        "Pickup dots",    "Точки подбора",   "#55ff88" },
    { "cl_demo_analytics_trail_line_color",    "Trail line",     "Линия следа",     "#ffffff" },
    { "cl_demo_analytics_trail_outline_color", "Trail outline",  "Контур следа",    "#000000" },
};
#define DAC_ROW_COUNT  q_countof(dac_rows)

/* Adaptive toggle row label — built dynamically; cmd is NULL on the
 * row to mark it as the "binary toggle" (vs. cycling palette rows).
 * Q2PRO-X 2026-04-26: localize the visible label when the menu is in
 * RU mode.  Cvar value (0/1) is unaffected. */
static char *dac_format_adaptive_label(void)
{
    cvar_t *c = Cvar_FindVar("cl_demo_analytics_world_adaptive_colors");
    int v = c ? c->integer : 0;
    bool ru = CL_MenuRussianDisplayEnabled();
    const char *label = ru ? "Адаптивные world-предметы" : "World item adaptive";
    const char *state = v ? (ru ? "Вкл." : "On") : (ru ? "Выкл." : "Off");
    char buf[80];
    Q_snprintf(buf, sizeof(buf), "%-26s %s", label, state);
    return UI_CopyString(buf);
}

static struct {
    menuFrameWork_t menu;
} m_dac;

/* "Cyan" / "Red" / "Gold" / "Custom" — what the row's status column
 * should read given the cvar's current hex string. Display only;
 * preset names are also accepted as case-insensitive command args
 * via Q_stricmp in vis_items.c, so the capitalised form is safe. */
static const char *dac_label_for_cvar(cvar_t *c)
{
    /* Palette preset names (cyan/red/gold/…) are ALSO console command tokens
     * (vis_items.c), so they stay English; only the "no preset" state is
     * localized. */
    bool ru = CL_MenuRussianDisplayEnabled();
    if (!c || !c->string[0])
        return ru ? "Свои" : "Custom";
    int pi = VI_PlayerModelPresetIndexByValue(c->string);
    if (pi >= 0)
        return VI_PlayerModelPresetNameByIndex(pi);
    return ru ? "Свои" : "Custom";
}

static char *dac_format_row_label(const dac_row_def_t *def)
{
    char buf[80];
    cvar_t *c = Cvar_FindVar(def->cvar_name);
    const char *name = dac_label_for_cvar(c);
    const char *label = CL_MenuRussianDisplayEnabled() ? def->label_ru : def->label;
    Q_snprintf(buf, sizeof(buf), "%-16s %s", label, name);
    return UI_CopyString(buf);
}

static void dac_refresh_item(menuAction_t *a)
{
    if (!a) return;
    if (!a->cmd || !a->cmd[0]) {
        /* NULL cmd = adaptive toggle row. */
        char *new_label = dac_format_adaptive_label();
        Z_Free(a->generic.name);
        a->generic.name = new_label;
        return;
    }
    /* ->cmd stores the cvar name so the row can re-resolve itself. */
    for (int i = 0; i < (int)DAC_ROW_COUNT; i++) {
        if (!Q_stricmp(a->cmd, dac_rows[i].cvar_name)) {
            char *new_label = dac_format_row_label(&dac_rows[i]);
            Z_Free(a->generic.name);
            a->generic.name = new_label;
            return;
        }
    }
}

/* Cycle the cvar value through the shared palette. `direction` is +1
 * or -1. Non-palette ("custom") values start fresh from index 0 when
 * cycled forward, or index N-1 backward. */
static void dac_cycle_row(menuAction_t *a, int direction)
{
    if (!a || !a->cmd || !a->cmd[0])
        return;
    cvar_t *c = Cvar_FindVar(a->cmd);
    if (!c)
        return;

    int n = VI_PlayerModelPresetCount();
    if (n <= 0)
        return;

    int cur_idx = VI_PlayerModelPresetIndexByValue(c->string);
    int new_idx;
    if (cur_idx < 0) {
        /* Custom value — cycle INTO the palette in the requested
         * direction so the user can step out of a stale custom hex
         * without losing rotation coherence. */
        new_idx = (direction > 0) ? 0 : (n - 1);
    } else {
        new_idx = ((cur_idx + direction) % n + n) % n;
    }
    const char *val = VI_PlayerModelPresetValueByIndex(new_idx);
    if (val)
        Cvar_SetByVar(c, val, FROM_MENU);

    dac_refresh_item(a);
}

/* Reset: return to the compile-time default hex. Also use FROM_MENU
 * so the global Q2PRO-X config flow (dirty, autosave) behaves like a
 * normal menu edit. */
static void dac_reset_row(menuAction_t *a)
{
    if (!a || !a->cmd || !a->cmd[0])
        return;
    for (int i = 0; i < (int)DAC_ROW_COUNT; i++) {
        if (Q_stricmp(a->cmd, dac_rows[i].cvar_name) == 0) {
            cvar_t *c = Cvar_FindVar(a->cmd);
            if (c)
                Cvar_SetByVar(c, dac_rows[i].default_hex, FROM_MENU);
            break;
        }
    }
    dac_refresh_item(a);
}

static menuSound_t dac_activate_row(menuCommon_t *self)
{
    dac_cycle_row((menuAction_t *)self, +1);
    return QMS_MOVE;
}

/* Adaptive row activate — flip the binary cvar 0↔1. Cycle keys
 * (Left/Right) also flip; Backspace/Delete force off. */
static menuSound_t dac_adaptive_activate(menuCommon_t *self)
{
    cvar_t *c = Cvar_FindVar("cl_demo_analytics_world_adaptive_colors");
    if (c) {
        int v = c->integer ? 0 : 1;
        char tmp[2] = { (char)('0' + v), 0 };
        Cvar_SetByVar(c, tmp, FROM_MENU);
    }
    dac_refresh_item((menuAction_t *)self);
    return QMS_MOVE;
}

static menuSound_t dac_keydown(menuFrameWork_t *self, int key)
{
    if (Key_IsDown(key) > 1)
        return QMS_NOTHANDLED;

    menuCommon_t *sel = Menu_ItemAtCursor(self);
    if (!sel || sel->type != MTYPE_ACTION)
        return QMS_NOTHANDLED;
    menuAction_t *a = (menuAction_t *)sel;

    /* Adaptive toggle row (no cmd) — Left/Right flip; Backspace forces off. */
    if (!a->cmd || !a->cmd[0]) {
        switch (key) {
        case K_LEFTARROW:
        case K_RIGHTARROW:
            return dac_adaptive_activate((menuCommon_t *)a);
        case K_BACKSPACE:
        case K_DEL: {
            cvar_t *c = Cvar_FindVar("cl_demo_analytics_world_adaptive_colors");
            if (c) Cvar_SetByVar(c, "0", FROM_MENU);
            dac_refresh_item(a);
            return QMS_MOVE;
        }
        }
        return QMS_NOTHANDLED;
    }

    switch (key) {
    case K_LEFTARROW:
        dac_cycle_row(a, -1);
        return QMS_MOVE;
    case K_RIGHTARROW:
        dac_cycle_row(a, +1);
        return QMS_MOVE;
    case K_BACKSPACE:
    case K_DEL:
        dac_reset_row(a);
        return QMS_MOVE;
    }
    return QMS_NOTHANDLED;
}

static void dac_clear_items(menuFrameWork_t *self)
{
    for (int i = 0; i < self->nitems; i++) {
        menuAction_t *a = self->items[i];
        if (!a) continue;
        Z_Free(a->generic.name);
        Z_Free(a->cmd);
        Z_Free(a);
    }
    Z_Free(self->items);
    self->items = NULL;
    self->nitems = 0;
}

static bool dac_push(menuFrameWork_t *self)
{
    dac_clear_items(self);

    /* Adaptive toggle — first row, NULL cmd marks it as the toggle. */
    {
        menuAction_t *a = UI_Mallocz(sizeof(*a));
        a->generic.type     = MTYPE_ACTION;
        a->generic.name     = dac_format_adaptive_label();
        a->cmd              = NULL;
        a->generic.activate = dac_adaptive_activate;
        a->generic.uiFlags  = UI_CENTER;
        a->generic.status   =
            "Adaptive colors: world+HUD pickup dots use item highlight palette, "
            "trail-mode dots/lines use per-player palette. "
            "Aggregate cells, frag dots, outlines stay on manual cvars.";
        a->generic.status_ru =
            "Adaptive-цвета: pickup-точки в world и HUD берут item highlight-палитру, "
            "trail-mode точки/линии — per-player палитру. "
            "Aggregate cells, frag-точки, outlines остаются на manual-cvar'ах.";
        Menu_AddItem(&m_dac.menu, a);
    }

    for (int i = 0; i < (int)DAC_ROW_COUNT; i++) {
        menuAction_t *a = UI_Mallocz(sizeof(*a));
        a->generic.type     = MTYPE_ACTION;
        a->generic.name     = dac_format_row_label(&dac_rows[i]);
        a->cmd              = UI_CopyString(dac_rows[i].cvar_name);
        a->generic.activate = dac_activate_row;
        a->generic.uiFlags  = UI_CENTER;
        Menu_AddItem(&m_dac.menu, a);
    }
    return true;
}

static void dac_free(menuFrameWork_t *self)
{
    dac_clear_items(self);
}

void M_Menu_DemoAnalyticsColors(void)
{
    memset(&m_dac, 0, sizeof(m_dac));

    m_dac.menu.name        = "q2prox_demoanalytics_colors";
    m_dac.menu.title       = "Demo Analytics Colors";
    m_dac.menu.title_ru    = "Цвета аналитики демо";
    m_dac.menu.push        = dac_push;
    m_dac.menu.keydown     = dac_keydown;
    m_dac.menu.free        = dac_free;
    m_dac.menu.status      = CL_RussianDisplayEnabled()
        ? "Enter/Right: следующий цвет  Left: предыдущий  Backspace: default"
        : "Enter/Right: next color  Left: previous  Backspace: default";
    m_dac.menu.image       = uis.backgroundHandle;
    m_dac.menu.color.u32   = uis.color.background.u32;
    m_dac.menu.transparent = uis.transparent;

    List_Append(&ui_menus, &m_dac.menu.entry);
}
