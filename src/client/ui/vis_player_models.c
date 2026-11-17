/*
===========================================================================
vis_player_models.c — Q2PRO-X player model color editor

Menu name: `q2prox_vis_player_model_colors`

Pushed from `Visibility Highlights` via the `player model colors...`
action row. Shows one menuAction_t row per installed player model
directory (male / female / cyborg / custom `players/<model>`) in a
compact, centred menu frame — no full-screen list. Each row displays:

    <model name>                <color name>

Where the color name is either `auto` (no explicit override, uses the
deterministic palette fallback from the model name hash) or one of the
named palette presets.

Controls:
    Enter / Right / mouse-click    cycle to next palette color
    Left                           cycle to previous palette color
    Backspace / Delete             reset selected model to `auto`

Dynamic-cvar routing (handled entirely via VI_SetPlayerModelColor in
vis_items.c):
    - dynamic local cvar with CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL
    - normal play persists to <gamedir>/q2pro-x/q2pro-x.cfg
    - demo playback persists to baseq2/q2pro-x/demo_visual/q2pro-x.demo.cfg
    - demo edits never touch the recorded mod's q2pro-x.cfg
    - cvars are created lazily — no bloat for models that keep the
      automatic color

Rows are rebuilt on every Push so a gamedir switch (live `game xxx` or
.mvd2 playback) is reflected — we walk the current filesystem search
path directly, not the cached `uis.pmi[]` from Player Setup.
===========================================================================
*/

#include "ui.h"
#include "common/files.h"
#include "../vis_items.h"
#include "../menu_colors.h"

#define MAX_MODEL_ROWS  128

/* Palette + "auto". Index 0 means "no override, use auto palette";
 * indices 1..N map to VI_PlayerModelPresetByIndex(idx-1). */
#define VPM_AUTO_INDEX      0
#define VPM_FIRST_PRESET    1

static struct {
    menuFrameWork_t menu;
} m_vis_player_models;

/* ---- label helpers ---------------------------------------------------- */

/* "auto" vs preset name for the current effective color of a model.
 * Q2PRO-X 2026-04-26: localize "auto" / "custom" when the menu is in
 * RU mode.  Preset names stay as-is — they are palette identifiers. */
static const char *vpm_label_for_model(const char *model)
{
    color_t cur;
    bool has_override = false;
    VI_GetPlayerModelColor(model, &cur, &has_override);

    bool ru = CL_MenuRussianDisplayEnabled();

    if (!has_override)
        return ru ? "Авто" : "Auto";

    char hex[16];
    Q_snprintf(hex, sizeof(hex), "#%02x%02x%02x",
               cur.u8[0], cur.u8[1], cur.u8[2]);
    int pi = VI_PlayerModelPresetIndexByValue(hex);
    if (pi >= 0)
        return MenuColors_DisplayName(VI_PlayerModelPresetValueByIndex(pi), VI_PlayerModelPresetNameByIndex(pi), ru);

    // Override color is outside our palette (user set via console
    // with a raw hex). Show "Custom" so the row still gives a
    // meaningful status instead of an unreadable #RRGGBB.
    return ru ? "Своё" : "Custom";
}

/* Build the display label "model<pad>colorname". Padding to a fixed
 * column width keeps the rows visually aligned even with the menu's
 * centred, auto-sized layout. Allocated as a single UI_CopyString
 * caller owns; pass the result to `a->generic.name = ...`. */
static char *vpm_format_row_label(const char *model)
{
    char buf[64];
    const char *color_name = vpm_label_for_model(model);
    // Left-pad the model name so color column aligns.
    Q_snprintf(buf, sizeof(buf), "%-16s %s", model, color_name);
    return UI_CopyString(buf);
}

/* ---- row management ---------------------------------------------------- */

static void vpm_clear_items(menuFrameWork_t *self)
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

/* Refresh ONE row's label after a color change — cheaper than a full
 * Push rebuild and preserves the user's current selection / scroll. */
static void vpm_refresh_item(menuAction_t *a)
{
    if (!a || !a->cmd || !a->cmd[0])
        return;
    char *new_label = vpm_format_row_label(a->cmd);
    Z_Free(a->generic.name);
    a->generic.name = new_label;
}

/* Forward decl — used by VPM_AddRow below. */
static menuSound_t VPM_ActivateRow(menuCommon_t *self);

static bool VPM_AddRow(const char *model)
{
    if (m_vis_player_models.menu.nitems >= MAX_MODEL_ROWS)
        return false;

    menuAction_t *a = UI_Mallocz(sizeof(*a));
    a->generic.type     = MTYPE_ACTION;
    a->generic.name     = vpm_format_row_label(model);
    a->cmd              = UI_CopyString(model);
    a->generic.activate = VPM_ActivateRow;
    a->generic.uiFlags  = UI_CENTER;

    Menu_AddItem(&m_vis_player_models.menu, a);
    return true;
}

/* ---- model enumeration — mirrors PlayerModel_Load validity ----------- */

static bool vpm_icon_of_skin_exists(const char *skin, char **pcxfiles, int npcxfiles)
{
    char scratch[MAX_QPATH];
    COM_StripExtension(scratch, skin, sizeof(scratch));
    Q_strlcat(scratch, "_i.pcx", sizeof(scratch));

    for (int i = 0; i < npcxfiles; i++) {
        if (Q_stricmp(pcxfiles[i], scratch) == 0)
            return true;
    }
    return false;
}

static int vpm_sort_cmp(const void *_a, const void *_b)
{
    menuAction_t *a = *(menuAction_t *const *)_a;
    menuAction_t *b = *(menuAction_t *const *)_b;
    // Sort by raw model name stored in ->cmd.
    const char *an = a->cmd ? a->cmd : "";
    const char *bn = b->cmd ? b->cmd : "";

    if (Q_stricmp(an, "male") == 0)   return -1;
    if (Q_stricmp(bn, "male") == 0)   return  1;
    if (Q_stricmp(an, "female") == 0) return -1;
    if (Q_stricmp(bn, "female") == 0) return  1;
    return Q_stricmp(an, bn);
}

static void VPM_BuildRows(void)
{
    char **dirnames;
    int ndirs = 0;
    dirnames = (char **)FS_ListFiles("players", NULL, FS_SEARCH_DIRSONLY, &ndirs);
    if (!dirnames)
        return;

    for (int i = 0; i < ndirs && m_vis_player_models.menu.nitems < MAX_MODEL_ROWS; i++) {
        char scratch[MAX_QPATH];

        Q_concat(scratch, sizeof(scratch), "players/", dirnames[i], "/tris.md2");
        if (!FS_FileExists(scratch))
            continue;

        Q_concat(scratch, sizeof(scratch), "players/", dirnames[i]);
        char **pcxnames;
        int npcx = 0;
        pcxnames = (char **)FS_ListFiles(scratch, ".pcx", 0, &npcx);
        if (!pcxnames)
            continue;

        bool has_skin = false;
        for (int k = 0; k < npcx; k++) {
            if (!strstr(pcxnames[k], "_i.pcx") &&
                vpm_icon_of_skin_exists(pcxnames[k], pcxnames, npcx)) {
                has_skin = true;
                break;
            }
        }
        FS_FreeList((void **)pcxnames);
        if (!has_skin)
            continue;

        VPM_AddRow(dirnames[i]);
    }

    FS_FreeList((void **)dirnames);

    // Sort: male, female, then alphabetical.
    if (m_vis_player_models.menu.nitems > 1) {
        qsort(m_vis_player_models.menu.items,
              m_vis_player_models.menu.nitems,
              sizeof(void *), vpm_sort_cmp);
    }
}

/* ---- activate / cycle logic ------------------------------------------ */

/* Move to the next/previous palette entry. `direction` is +1 or -1.
 * Index 0 = "auto" (no override); 1..N = preset[N-1]. */
static void VPM_CyclePreset(menuAction_t *a, int direction)
{
    if (!a || !a->cmd || !a->cmd[0])
        return;
    const char *model = a->cmd;

    int preset_count = VI_PlayerModelPresetCount();
    if (preset_count <= 0)
        return;
    int total = preset_count + 1;   // +1 for "auto" at slot 0

    // Determine current slot from live effective color.
    color_t cur;
    bool has_override = false;
    VI_GetPlayerModelColor(model, &cur, &has_override);

    int cur_slot;
    if (!has_override) {
        cur_slot = VPM_AUTO_INDEX;
    } else {
        char hex[16];
        Q_snprintf(hex, sizeof(hex), "#%02x%02x%02x",
                   cur.u8[0], cur.u8[1], cur.u8[2]);
        int pi = VI_PlayerModelPresetIndexByValue(hex);
        cur_slot = (pi >= 0) ? (VPM_FIRST_PRESET + pi) : VPM_AUTO_INDEX;
    }

    int new_slot = ((cur_slot + direction) % total + total) % total;

    if (new_slot == VPM_AUTO_INDEX) {
        VI_ResetPlayerModelColor(model, FROM_MENU);
    } else {
        const char *val = VI_PlayerModelPresetValueByIndex(new_slot - VPM_FIRST_PRESET);
        if (val)
            VI_SetPlayerModelColor(model, val, FROM_MENU);
    }

    vpm_refresh_item(a);
}

static void VPM_ResetRow(menuAction_t *a)
{
    if (!a || !a->cmd || !a->cmd[0])
        return;
    VI_ResetPlayerModelColor(a->cmd, FROM_MENU);
    vpm_refresh_item(a);
}

static menuSound_t VPM_ActivateRow(menuCommon_t *self)
{
    VPM_CyclePreset((menuAction_t *)self, +1);
    return QMS_MOVE;
}

/* Frame-level keydown — look up the currently-selected action and
 * dispatch left/backspace/delete to it. Right/Enter go through the
 * normal activate path (VPM_ActivateRow). */
static menuSound_t VPM_Keydown(menuFrameWork_t *self, int key)
{
    if (Key_IsDown(key) > 1)
        return QMS_NOTHANDLED;

    menuCommon_t *sel = Menu_ItemAtCursor(self);
    if (!sel || sel->type != MTYPE_ACTION)
        return QMS_NOTHANDLED;
    menuAction_t *a = (menuAction_t *)sel;

    switch (key) {
    case K_LEFTARROW:
        VPM_CyclePreset(a, -1);
        return QMS_MOVE;
    case K_RIGHTARROW:
        /* Match the `pairs`/spin-control convention used everywhere
         * else in Q2PRO-X menus: right arrow = next value. Without
         * this the engine's generic keydown routes right-arrow to
         * item-cursor movement (no-op here — single column menu)
         * and only Enter cycles forward, which is inconsistent with
         * the usual left/right pairing. */
        VPM_CyclePreset(a, +1);
        return QMS_MOVE;
    case K_BACKSPACE:
    case K_DEL:
        VPM_ResetRow(a);
        return QMS_MOVE;
    }
    return QMS_NOTHANDLED;
}

static bool VPM_Push(menuFrameWork_t *self)
{
    /* Heal cfg-loaded prefix cvars BEFORE we build rows and read
     * their values via VI_GetPlayerModelColor / has_override. If a
     * cvar hasn't been upgraded yet, VI_GetPlayerModelColor would
     * still return the right color via Cvar_FindVar, but the "auto"
     * vs "override" source label would reflect the upgraded flag
     * inconsistently across sessions. Call the upgrader once here
     * so the editor's display and the on-disk state always agree. */
    VI_UpgradeLoadedModelColorCvars();

    vpm_clear_items(self);
    VPM_BuildRows();
    return true;
}

static void VPM_Free(menuFrameWork_t *self)
{
    vpm_clear_items(self);
}

void M_Menu_VisPlayerModelColors(void)
{
    memset(&m_vis_player_models, 0, sizeof(m_vis_player_models));

    m_vis_player_models.menu.name        = "q2prox_vis_player_model_colors";
    m_vis_player_models.menu.title       = "Player Model Colors";
    m_vis_player_models.menu.title_ru    = "Цвета моделей игроков";
    m_vis_player_models.menu.push        = VPM_Push;
    m_vis_player_models.menu.keydown     = VPM_Keydown;
    m_vis_player_models.menu.free        = VPM_Free;
    m_vis_player_models.menu.status      = CL_MenuRussianDisplayEnabled()
        ? "Enter/Right: следующий цвет  Left: предыдущий  Backspace: авто"
        : "Enter/Right: next color  Left: previous  Backspace: auto";
    m_vis_player_models.menu.image       = uis.backgroundHandle;
    m_vis_player_models.menu.color.u32   = uis.color.background.u32;
    m_vis_player_models.menu.transparent = uis.transparent;

    // Items are built on every Push (reflects the CURRENT search path,
    // critical for demo playback where `fs_game` may have switched).
    List_Append(&ui_menus, &m_vis_player_models.menu.entry);
}
