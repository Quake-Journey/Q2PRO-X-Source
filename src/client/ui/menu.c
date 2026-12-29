/*
Copyright (C) 1997-2001 Id Software, Inc.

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
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

#include "../mod_ui.h"
#include "../arena_hud.h"
#include "../trail_fx.h"
#include "../client.h"
#include "ui.h"
#include "common/q2prox_cmd_catalog.h"
#include "../game_stats_intro.h"
#include "server/server.h"
#include "../avfx.h"
#include "../avfx_contact_preset.h"
#include "client/esports.h"
#include "../lighting_preset.h"
#include "../appearance_preset.h"
#include "../visibility_preset.h"
#include "../q2prox_cvar_info.h"
#include "client/ru_input.h"
#include "../menu_colors.h"
#include "../custom_font.h"

/* Preview pages use the real wordmark/compositor and reserve a separate band.
 * Descendants (including rename/overwrite dialogs) inherit the preset hub. */
#define MENU_LOGO_PREVIEW_HEIGHT 64
#define MENU_LOGO_PREVIEW_RESERVE 100
static bool Menu_LogoPreviewRoot(const menuFrameWork_t *menu)
{
    return menu && menu->name &&
        (!strcmp(menu->name,"g_appearance_presets") ||
         !strcmp(menu->name,"g_appearance_factory") ||
         !strcmp(menu->name,"g_appearance_custom") ||
         !strcmp(menu->name,"g_menu_logo_colors") ||
         !strcmp(menu->name,"q2prox_primary_masters"));
}

int Menu_LogoPreviewReserve(const menuFrameWork_t *menu)
{
    if (Menu_LogoPreviewRoot(menu)) return MENU_LOGO_PREVIEW_RESERVE;
    bool inherited = false;
    for (int i=0; i<uis.menuDepth; i++) {
        const menuFrameWork_t *layer=uis.layers[i];
        if (layer && layer->name && !strcmp(layer->name,"g_appearance_presets"))
            inherited = true;
        if (layer == menu) return inherited ? MENU_LOGO_PREVIEW_RESERVE : 0;
    }
    return 0;
}

static void Menu_PositionLogoPreview(menuFrameWork_t *menu);

static menuFrameWork_t *Menu_LogoPresentationMenu(void)
{
    menuFrameWork_t *menu = uis.activeMenu;
    /* The preset dialog draws its parent menu beneath the modal. Its own
     * bounds describe the input field, not the logo that is actually drawn. */
    for (int i = uis.menuDepth - 2;
         i >= 0 && menu && menu->name &&
         (!strcmp(menu->name, "q2prox_avfx_preset_dialog") ||
          !strcmp(menu->name, "q2prox_modcfg_dialog") ||
          !strcmp(menu->name, "q2prox_mapgen_notice") ||
          !strcmp(menu->name, "q2prox_network_god_auto_confirm") ||
          !strcmp(menu->name, "q2prox_network_god_keep_confirm") ||
          !strcmp(menu->name, "q2prox_network_god_lab_confirm")); i--)
        menu = uis.layers[i];
    return menu;
}

// Menu background alpha: applies to decorative/background surfaces only.
static cvar_t *cl_menu_alpha;
static cvar_t *cl_menu_alpha_style;

bool Menu_AlphaPanelOnly(void)
{
    if (!cl_menu_alpha_style)
        cl_menu_alpha_style = Cvar_Get("cl_menu_alpha_style", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    return cl_menu_alpha_style->integer == 1;
}

/* Q2PRO-X 2026-04-28 modern visual layer: per-frame flag set to
 * true while Menu_DrawModern() is iterating items.  Read by the
 * legacy item draws (Action / SpinControl / Slider / Keybind /
 * Field) so they can suppress the blinking '13' cursor diamond
 * (modern style relies on the focus strip + cyan rail instead)
 * and swap the conchar slider track / white field fill for the
 * modern rect equivalents.  Always false outside the items loop,
 * so legacy renderer behavior is unchanged. */
static bool s_ui_drawing_modern;

/* Shared by the ordinary-row focus strip and the custom-preset header's
 * self-contained focus frame. */
#define MENUMOD_FOCUS_RAIL_W     4

static bool Menu_IsCustomPresetPage(const menuFrameWork_t *menu,
                                    bool *out_musical);
static bool Menu_IsModCfgPresetPage(const menuFrameWork_t *menu);
static bool MenuModern_IsMainMenu(const menuFrameWork_t *menu);

float UI_MenuAlpha(void)
{
    if (!cl_menu_alpha)
        cl_menu_alpha = Cvar_Get("cl_menu_alpha", "1.0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    return Q_clipf(cl_menu_alpha->value, 0.0f, 1.0f);
}

static void UI_DrawMenuFill32(int x, int y, int w, int h, uint32_t color)
{
    float a = UI_MenuAlpha();
    if (a <= 0.0f) return;
    if (a < 1.0f) {
        byte orig_a = (color >> 24) & 0xff;
        byte new_a = (byte)(orig_a * a);
        color = (color & 0x00ffffff) | ((uint32_t)new_a << 24);
    }
    R_DrawFill32(x, y, w, h, color);
}

static void UI_DrawMenuFill8(int x, int y, int w, int h, int c)
{
    float a = UI_MenuAlpha();
    if (a <= 0.0f) return;
    if (a < 1.0f) {
        R_SetAlpha(a);
        R_DrawFill8(x, y, w, h, c);
        R_SetAlpha(1.0f);
    } else {
        R_DrawFill8(x, y, w, h, c);
    }
}

static void UI_DrawMenuPic(int x, int y, qhandle_t pic)
{
    float a = UI_MenuAlpha();
    if (a <= 0.0f) return;
    if (a < 1.0f) {
        R_SetAlpha(a);
        R_DrawPic(x, y, pic);
        R_SetAlpha(1.0f);
    } else {
        R_DrawPic(x, y, pic);
    }
}

static void UI_DrawMenuKeepAspectPic(int x, int y, int w, int h, qhandle_t pic)
{
    float a = UI_MenuAlpha();
    if (a <= 0.0f) return;
    if (a < 1.0f) {
        R_SetAlpha(a);
        R_DrawKeepAspectPic(x, y, w, h, pic);
        R_SetAlpha(1.0f);
    } else {
        R_DrawKeepAspectPic(x, y, w, h, pic);
    }
}

/* Reserve the larger of ordinary/selected lettering before hit-testing.
 * Focus changes never move neighbours. Dimensions and draw use one scale. */
static float Menu_ItemTextScale(const menuCommon_t *item, bool reserve)
{
    if (item && (item->flags & QMF_SECTION_HEADER)) return MenuColors_Size(MENU_SIZE_SECTION);
    float normal = MenuColors_Size(MENU_SIZE_ITEM), selected = MenuColors_Size(MENU_SIZE_SELECTED);
    return reserve ? max(normal, selected) : item && (item->flags & QMF_HASFOCUS) ? selected : normal;
}
static int Menu_RowPitch(void)
{
    /* Keep the established 10px factory stride (Jost has ~9px capitals in
     * its 12px line box). Reserve extra space only for user-enlarged text. */
    return MENU_SPACING + max(0, (int)ceilf(UI_MenuRowHeight() *
        (Menu_ItemTextScale(NULL, true) - 1.f)));
}
void UI_DrawStyledMenuText(int x, int y, int flags, const char *text, float scale)
{
    uint32_t saved = R_GetColor(), shadow;
    int distance, softness;
    if (MenuColors_Shadow(&shadow, &distance, &softness)) {
        color_t c = {.u32=shadow};
        c.u8[3] = c.u8[3] * ((saved >> 24) & 255) / 255;
        if (softness) {
            c.u8[3] /= 4;
            R_SetColor(c.u32);
            const int offsets[4][2]={{-1,0},{1,0},{0,-1},{0,1}};
            for (int i=0;i<4;i++)
                UI_DrawMenuTextScale(x+distance+offsets[i][0]*softness,
                    y+distance+offsets[i][1]*softness, flags & ~(UI_ALTCOLOR|UI_DROPSHADOW),text,scale);
        } else {
            R_SetColor(c.u32);
            UI_DrawMenuTextScale(x+distance,y+distance,flags & ~(UI_ALTCOLOR|UI_DROPSHADOW),text,scale);
        }
        R_SetColor(saved);
    }
    UI_DrawMenuTextScale(x,y,flags & ~UI_DROPSHADOW,text,scale);
    R_SetColor(saved);
}

static void Menu_Text(int x,int y,int flags,const char *text,float scale)
{ UI_DrawStyledMenuText(x,y,flags,text,scale); }

static int Menu_SectionHeaderHeight(void)
{
    int line_h = (int)ceilf(UI_MenuRowHeight() * MenuColors_Size(MENU_SIZE_SECTION));
    int h = line_h + 16;
    if (h < MENU_SPACING)
        h = MENU_SPACING;
    return h;
}

static int Menu_SectionHeaderTopPad(void)
{
    return 6;
}

static int Menu_SectionHeaderBoxHeight(void)
{
    /* Three pixels above and below the actual text. With the existing row
     * pitch this leaves three pixels before the next item's focus strip. */
    return (int)ceilf(UI_MenuRowHeight() * MenuColors_Size(MENU_SIZE_SECTION)) + 6;
}

static int Menu_ItemSpacing(const menuCommon_t *item)
{
    if (item && (item->flags & QMF_SECTION_HEADER))
        return Menu_SectionHeaderHeight();
    if (item && (item->flags & QMF_EXPLANATION))
        return max(MENU_SPACING, UI_MenuRowHeight()) + 6 + Menu_RowPitch() - MENU_SPACING;
    /* Personal pages mix 8px input glyphs with 12px menu text and a 14px
     * focus frame. The old fixed 10px pitch made adjacent rows overlap. */
    if (item && item->parent && item->parent->personal_style)
        return max(MENU_SPACING, max(CONCHAR_HEIGHT, UI_MenuRowHeight()) + 6) + Menu_RowPitch() - MENU_SPACING;
    return Menu_RowPitch();
}

// Q2PRO-X Russian display-localization baseline — menu side.
// Pick the Russian translation of an item's bottom-status string when
// both (a) CL_MenuRussianDisplayEnabled() is true and (b) the item carries a
// status_ru (parser `--status-ru` or set directly by C-built menus).
// Q2PRO-X 2026-04-26: switched from CL_RussianDisplayEnabled() to
// CL_MenuRussianDisplayEnabled() so cl_menu_utf8_ru can override the
// menu language independently from the global console/display gate.
// Otherwise the English status. NULL-safe on item; callers may still get
// NULL back if the item has neither.
static char *Menu_ResolveStatus(const menuCommon_t *item)
{
    if (!item)
        return NULL;
    if (item->flags & QMF_SOUND_UNAVAILABLE)
        return CL_MenuRussianDisplayEnabled() ?
            "Недоступно с работающим звуковым драйвером. Сохранённое значение не меняется." :
            "Unavailable with the running sound driver. The saved value is preserved.";
    if (CL_MenuRussianDisplayEnabled() && item->status_ru)
        return item->status_ru;
    return item->status;
}

/* Q2PRO-X 2026-04-27 — menu hint technical-segment composer.
 *
 * The user-friendly hint (Menu_ResolveStatus) often loses the cvar/
 * command anchor after Russian translation.  This helper resolves a
 * concise technical hint for the focused item:
 *
 *   - cvar-backed rows (field / slider / spin / pairs / toggle):
 *     use Q2PROX_CvarInfo_FormatMenuHint() to format
 *     "<cvar_name>: <values_or_desc>" from the registry, RU-aware.
 *     Fallback for sliders without registry: "<cvar_name>: min..max".
 *     Fallback for cvar items without registry: "<cvar_name>".
 *
 *   - action/bitmap rows: "command: <cmd>" when cmd is set.
 *   - keybind rows: "bind: <cmd>" when cmd is set.
 *   - all other rows (separator, static, list): no technical hint.
 *
 * Output is plain text suitable for appending to the user hint with
 * the MENU_TECH_HINT_SENTINEL separator.  Returns true if any text
 * was written. */
#define MENU_TECH_HINT_SENTINEL '\x1F'   /* ASCII US — non-printing */

static void Menu_EnsureTextCapacity(char **storage, size_t *capacity, size_t needed)
{
    if (*capacity >= needed)
        return;
    *storage = Z_Realloc(*storage, needed);
    *capacity = needed;
}

static bool Menu_FormatCvarTechHint(const char *name, bool ru,
                                    char **storage, size_t *capacity)
{
    size_t len = Q2PROX_CvarInfo_MenuHintLength(name, ru);
    if (!len)
        return false;
    Menu_EnsureTextCapacity(storage, capacity, len + 1);
    return Q2PROX_CvarInfo_FormatMenuHint(name, ru, *storage, *capacity);
}

/* "<label><cmd>" plus " - <description>" when the command's first word has
 * a bilingual hint (Q2PX_CmdCatalog_Describe), RU-aware like the cvar rows. */
static bool Menu_FormatCommandTechHint(const char *label, const char *cmd, bool ru,
                                       char **storage, size_t *capacity)
{
    char name[MAX_QPATH];
    const char *desc = NULL, *usage = NULL;
    size_t len = strcspn(cmd, " \t;");

    if (len && len < sizeof(name)) {
        memcpy(name, cmd, len);
        name[len] = 0;
        if (!Q2PX_CmdCatalog_Describe(name, ru, &desc, &usage) || !desc || !*desc)
            desc = NULL;
    }
    Menu_EnsureTextCapacity(storage, capacity,
                            strlen(label) + strlen(cmd) + (desc ? strlen(desc) + 3 : 0) + 1);
    if (desc)
        Q_snprintf(*storage, *capacity, "%s%s - %s", label, cmd, desc);
    else
        Q_snprintf(*storage, *capacity, "%s%s", label, cmd);
    return true;
}

static bool Menu_BuildTechHint(const menuCommon_t *item,
                               char **storage, size_t *capacity)
{
    Menu_EnsureTextCapacity(storage, capacity, 1);
    (*storage)[0] = '\0';
    if (!item)
        return false;

    bool ru = CL_MenuRussianDisplayEnabled();

    switch (item->type) {
    case MTYPE_FIELD: {
        const menuField_t *f = (const menuField_t *)item;
        if (f->cvar)
            return Menu_FormatCvarTechHint(f->cvar->name, ru, storage, capacity);
        return false;
    }
    case MTYPE_SLIDER: {
        const menuSlider_t *s = (const menuSlider_t *)item;
        if (!s->cvar)
            return false;
        /* Q2PROX_CvarInfo_FormatMenuHint always returns true with
         * the bare cvar name as a stable fallback, so the slider's
         * range fallback is unreachable behind it.  Probe the
         * registry first and only call FormatMenuHint when the
         * cvar is actually documented; otherwise synthesize the
         * "<cvar>: min..max" hint from the slider's own range
         * — more useful than just the cvar name for slider rows. */
        if (Q2PROX_CvarInfo_Find(s->cvar->name))
            return Menu_FormatCvarTechHint(s->cvar->name, ru, storage, capacity);
        char range[96];
        Q_snprintf(range, sizeof(range), "%g..%g", s->minvalue, s->maxvalue);
        size_t needed = strlen(s->cvar->name) + 2 + strlen(range) + 1;
        Menu_EnsureTextCapacity(storage, capacity, needed);
        Q_snprintf(*storage, *capacity, "%s: %s", s->cvar->name, range);
        return true;
    }
    case MTYPE_TOGGLE:
    case MTYPE_PAIRS:
    case MTYPE_VALUES:
    case MTYPE_STRINGS:
    case MTYPE_BITFIELD:
    case MTYPE_SPINCONTROL: {
        const menuSpinControl_t *s = (const menuSpinControl_t *)item;
        if (s->cvar)
            return Menu_FormatCvarTechHint(s->cvar->name, ru, storage, capacity);
        return false;
    }
    case MTYPE_ACTION: {
        const menuAction_t *a = (const menuAction_t *)item;
        if (a->cmd && *a->cmd)
            return Menu_FormatCommandTechHint("command: ", a->cmd, ru, storage, capacity);
        return false;
    }
    case MTYPE_BITMAP: {
        const menuBitmap_t *b = (const menuBitmap_t *)item;
        if (b->cmd && *b->cmd)
            return Menu_FormatCommandTechHint("command: ", b->cmd, ru, storage, capacity);
        return false;
    }
    case MTYPE_KEYBIND: {
        const menuKeybind_t *k = (const menuKeybind_t *)item;
        if (k->chord_cvar)
            return Menu_FormatCvarTechHint(k->chord_cvar->name, ru, storage, capacity);
        if (k->cmd && *k->cmd)
            return Menu_FormatCommandTechHint("bind: ", k->cmd, ru, storage, capacity);
        return false;
    }
    default:
        return false;
    }
}

/* Compose user-hint + sentinel + technical hint into caller-owned reusable
 * storage. The storage grows to the exact complete text; it never clips either
 * segment. Menu_ComposeStatus and the hover tooltip use separate workspaces so
 * tooltip drawing cannot overwrite menu->status during the same frame. */
static char *Menu_ComposeStatusDynamic(const menuCommon_t *item,
                                       char **storage, size_t *capacity)
{
    if (!item)
        return NULL;

    char *user = Menu_ResolveStatus(item);
    if (user && !*user)
        user = NULL;

    static char *tech;
    static size_t tech_capacity;
    bool has_tech = Menu_BuildTechHint(item, &tech, &tech_capacity);

    if (user && has_tech) {
        size_t needed = strlen(user) + 1 + strlen(tech) + 1;
        Menu_EnsureTextCapacity(storage, capacity, needed);
        Q_snprintf(*storage, *capacity, "%s%c%s", user, MENU_TECH_HINT_SENTINEL, tech);
        return *storage;
    }
    if (user) {
        size_t needed = strlen(user) + 1;
        Menu_EnsureTextCapacity(storage, capacity, needed);
        memcpy(*storage, user, needed);
        return *storage;
    }
    if (has_tech) {
        size_t needed = strlen(tech) + 1;
        Menu_EnsureTextCapacity(storage, capacity, needed);
        memcpy(*storage, tech, needed);
        return *storage;
    }
    return NULL;
}

static char *Menu_ComposeStatus(const menuCommon_t *item)
{
    static char *composed;
    static size_t capacity;
    return Menu_ComposeStatusDynamic(item, &composed, &capacity);
}

/* Hover footer overrides must not overwrite the keyboard-focus buffer. */
const char *Menu_ItemHint(const menuCommon_t *item)
{
    static char *composed;
    static size_t capacity;
    return Menu_ComposeStatusDynamic(item, &composed, &capacity);
}

/* Q2PRO-X 2026-04-26: title / item-label / spin-value resolvers.
 * Each prefers the RU channel when CL_MenuRussianDisplayEnabled()
 * is true and the field is set; otherwise returns the English form.
 * NULL-safe on item; fall through cleanly when no RU translation
 * exists for a given menu / row / index. */
const char *Menu_ResolveTitle(const menuFrameWork_t *menu)
{
    if (!menu)
        return NULL;
    if (CL_MenuRussianDisplayEnabled() && menu->title_ru)
        return menu->title_ru;
    return menu->title;
}

const char *Menu_ResolveName(const menuCommon_t *item)
{
    if(item && item->type==MTYPE_ACTION) {
        const char *cmd=((const menuAction_t *)item)->cmd;
        const char *prefix="ui_appearance_load_custom ";
        if(cmd && !strncmp(cmd,prefix,strlen(prefix))) {
            static char title[128];char name[96],utf8[384];int slot=atoi(cmd+strlen(prefix));
            CL_AppearancePreset_SlotDisplayName(slot,name,sizeof(name));
            if (CL_MenuRussianDisplayEnabled() &&
                !Cvar_VariableString(CL_AppearancePreset_SlotNameCvar(slot))[0])
                Q_snprintf(utf8,sizeof(utf8),"Пресет %d",slot);
            else
                Q2PROX_Cp1251ToUtf8(name,utf8,sizeof(utf8));
            Q_snprintf(title,sizeof(title),"%d. %.96s",slot,utf8);
            const int limit=min(250,(uis.width-60)/3)-36;
            while(strlen(title)>4 && UI_MenuFont_TextWidthScale(title,Menu_ItemTextScale(item,true))>limit) {
                size_t end=strlen(title)-1;
                while(end && ((byte)title[end]&0xc0)==0x80)end--;
                title[end]=0;
            }
            return title;
        }
    }

    if (!item)
        return NULL;
    if (CL_MenuRussianDisplayEnabled() && item->name_ru)
        return item->name_ru;
    return item->name;
}

static const char *Spin_ResolveRuntimeRuValue(const menuSpinControl_t *s,
                                              const char *name)
{
    if (!CL_MenuRussianDisplayEnabled() || !s || !s->cvar || !name)
        return name;

    /* Dynamic lists such as $$vid_resolution_list / $$vid_refresh_list
     * cannot carry --items-ru in script, so translate display-only sentinel
     * values here while leaving the stored cvar values unchanged. */
    if (!Q_stricmp(s->cvar->name, "vid_resolution")
        && !Q_stricmp(name, "desktop"))
        return "рабочий стол";
    if (!Q_stricmp(s->cvar->name, "vid_refresh")
        && !Q_stricmp(name, "max"))
        return "макс.";

    return name;
}

const char *Spin_ResolveItemName(const menuSpinControl_t *s, int idx)
{
    if (!s || idx < 0 || idx >= s->numItems)
        return NULL;
    if (CL_MenuRussianDisplayEnabled() && s->itemnames_ru
        && s->itemnames_ru[idx])
        return s->itemnames_ru[idx];
    return Spin_ResolveRuntimeRuValue(s, s->itemnames ? s->itemnames[idx] : NULL);
}

/*
===================================================================

ACTION CONTROL

===================================================================
*/

static void Action_Free(menuAction_t *a)
{
    Z_Free(a->generic.name);
    Z_Free(a->generic.name_ru);
    Z_Free(a->generic.status);
    Z_Free(a->generic.status_ru);
    Z_Free(a->cmd);
    Z_Free(a);
}

/*
=================
UI_DrawQ2proxBadge

Render the green "(X)" Q2PRO-X feature badge as a visual suffix
near the item's label. ONLY drawn when:
  - the active UI was loaded via the guided/standalone path
    (uis.guided_mode_active set true by UI_LoadScript_Guided), and
  - the item carries QMF_Q2PROX_BADGE (set by `--q2prox` in the
    menu script).

The badge is a separate draw call after the original label has
been drawn — it does NOT participate in:
  - hitbox / item->rect (set by *_Init from the label string only)
  - keyboard navigation
  - mouse selection
  - slider geometry (slider bar position is a fixed offset from
    item->x, independent of label width)
  - value column anchor (RCOLUMN_OFFSET fixed offset from item->x)

Two layout modes:
  - has_value_column = true:  spin / pairs / slider / field. The
    label is right-anchored at item->x + LCOLUMN_OFFSET and the
    value column starts at item->x + RCOLUMN_OFFSET. Badge is drawn
    centered in the gap between them, UI_LEFT-anchored, sized so
    it never reaches the value column.
  - has_value_column = false: action items (and similar). Badge
    appears immediately after the label string, with alignment-
    aware offset based on `label_uiFlags` (UI_CENTER / UI_RIGHT /
    UI_LEFT).
=================
*/
/* Q2PRO-X 2026-05-16 — extended badge renderer.
 *
 * Originally rendered only `(X)` from QMF_Q2PROX_BADGE.  Per TZ
 * `tz_2026-05-16_optional_q2prox_menu_scope_badges.md`, also renders
 * scope badges `(G)` / `(M)` derived from the bound cvar's
 * CVAR_Q2PROXCFG_GLOBAL / CVAR_Q2PROXCFG_LOCAL flags.
 *
 * Up to three badges can appear on a single row in the order
 * `(X) (G) (M)`, each independently gated by its own cvar:
 *   - `cl_q2prox_menu_badges`         → (X), gated also on QMF_Q2PROX_BADGE
 *   - `cl_q2prox_menu_global_badges`  → (G), gated on static global
 *     cvar scope, active dynamic global-pref eligibility, or explicit
 *     non-cvar scope (keybind rows)
 *   - `cl_q2prox_menu_mod_badges`     → (M), gated on static mod-local
 *     cvar scope or explicit non-cvar scope (keybind rows)
 *
 * `bound_cvar` is the cvar bound to the menu row (NULL for action
 * rows / submenus / separators / labels).  `explicit_scope` carries
 * CVAR_Q2PROXCFG_* bits for non-cvar rows with known persistence
 * scope, currently keybind rows.
 */
static void UI_DrawQ2proxBadge(int item_x, int item_y, int label_uiFlags,
                               int item_flags, const char *label_name,
                               bool has_value_column,
                               const cvar_t *bound_cvar,
                               int explicit_scope)
{
    if (!uis.guided_mode_active)
        return;

    /* Lazy-cache the three gate cvars.  Each is registered in
     * src/client/main.c near `cl_q2prox_menu_badges`. */
    static cvar_t *cv_x_show, *cv_g_show, *cv_m_show;
    if (!cv_x_show) cv_x_show = Cvar_FindVar("cl_q2prox_menu_badges");
    if (!cv_g_show) cv_g_show = Cvar_FindVar("cl_q2prox_menu_global_badges");
    if (!cv_m_show) cv_m_show = Cvar_FindVar("cl_q2prox_menu_mod_badges");

    bool show_x = (item_flags & QMF_Q2PROX_BADGE)
               && cv_x_show && cv_x_show->integer;
    /* Q2PRO-X 1.52 — `(G)` eligibility now has exactly two sources, because
     * ownership is mandatory and the derived scope is stamped onto the cvar
     * itself.  The optional dynamic allowlist that used to be a third source
     * is retired:
     *   1. `CVAR_Q2PROXCFG_GLOBAL` on the bound cvar (static or derived).
     *   2. `explicit_scope` — set by non-cvar callers (keybind rows use
     *      `Key_GetQ2proxBindScope`). */
    bool show_g = false;
    if (cv_g_show && cv_g_show->integer) {
        if (bound_cvar && (bound_cvar->flags & CVAR_Q2PROXCFG_GLOBAL))
            show_g = true;
        else if (explicit_scope & CVAR_Q2PROXCFG_GLOBAL)
            show_g = true;
    }
    bool show_m = cv_m_show && cv_m_show->integer
               && ((bound_cvar && (bound_cvar->flags & CVAR_Q2PROXCFG_LOCAL))
                || (explicit_scope & CVAR_Q2PROXCFG_LOCAL));

    if (!show_x && !show_g && !show_m)
        return;

    /* Build the badge string in the recommended `(X) (G) (M)` order.
     * Worst case = "(X) (G) (M)" = 11 chars.  Each badge is 3 chars
     * separated by a single space. */
    char buf[16];
    int n = 0;
    if (show_x) { memcpy(buf + n, "(X)", 3); n += 3; }
    if (show_g) { if (n) buf[n++] = ' '; memcpy(buf + n, "(G)", 3); n += 3; }
    if (show_m) { if (n) buf[n++] = ' '; memcpy(buf + n, "(M)", 3); n += 3; }
    buf[n] = '\0';
    int badge_w_chars = n;

    int badge_x;

    if (has_value_column) {
        /* Center the badge string in the [LCOLUMN_OFFSET ..
         * RCOLUMN_OFFSET] gap.  Gap is 4 chars (32 px); with three
         * badges the badge string can be 11 chars which exceeds the
         * gap.  Fall back to right-anchored against RCOLUMN_OFFSET
         * so the badges never overrun into the value column. */
        int badge_w_px = badge_w_chars * CONCHAR_WIDTH;
        int gap_px = RCOLUMN_OFFSET - LCOLUMN_OFFSET;
        if (badge_w_px <= gap_px) {
            /* Fits — center in the gap (exact original formula when
             * only (X) is shown: 3 chars / 24 px in a 32 px gap
             * lands at item_x + LCOLUMN_OFFSET + 4 — preserves the
             * 4-px-each-side margin from the pre-multi-badge code). */
            badge_x = item_x + LCOLUMN_OFFSET + (gap_px - badge_w_px) / 2;
        } else {
            /* Overflow — left-anchor at the LEFT edge of the gap so
             * the badge group sits immediately after the label and
             * extends rightward.  This is the design trade-off for
             * the all-three-enabled case: badges may visually crowd
             * short value text but never overlap the label.  Users
             * enabling all of (X)+(G)+(M) opt into this compact
             * layout; per-feature toggles (one or zero badges per
             * row) always fit in the gap with no overlap. */
            badge_x = item_x + LCOLUMN_OFFSET;
        }
    } else {
        /* Q2PRO-X 2026-04-26: pixel-width-aware label sizing.
         * `label_name` is already the resolved (RU/EN) string passed
         * by callers below.  When Jost is on we use proportional pixel
         * width so the badge sits next to the actual rendered label;
         * legacy path keeps the cell-based width. */
        int label_w;
        if (label_name)
            label_w = UI_MenuFont_Enabled()
                      ? UI_MenuFont_TextWidthScale(label_name, (item_flags & QMF_HASFOCUS) ? MenuColors_Size(MENU_SIZE_SELECTED) : MenuColors_Size(MENU_SIZE_ITEM))
                      : UI_Utf8Cells(label_name) * CONCHAR_WIDTH;
        else
            label_w = 0;
        // UI_CENTER is `UI_LEFT | UI_RIGHT` (both bits set), NOT a single
        // bit — so we must check for both bits, matching the existing
        // pattern in Action_Init (`(uiFlags & UI_CENTER) == UI_CENTER`).
        // A naive `& UI_CENTER` returns non-zero for plain UI_LEFT or
        // UI_RIGHT alone, which incorrectly routes left-aligned action
        // labels (e.g. items declared with `--align`) into the centered
        // branch and lands the (X) in the middle of the label.
        if ((label_uiFlags & UI_CENTER) == UI_CENTER) {
            // Label centered at item_x; right edge at item_x + label_w/2.
            badge_x = item_x + label_w / 2 + CONCHAR_WIDTH;
        } else if (label_uiFlags & UI_RIGHT) {
            // Label right-anchored at item_x; right edge at item_x.
            badge_x = item_x + CONCHAR_WIDTH;
        } else {
            // UI_LEFT or no alignment; label left-anchored at item_x,
            // right edge at item_x + label_w.
            badge_x = item_x + label_w + CONCHAR_WIDTH;
        }
    }

    /* All three badges share the same green hue per TZ
     * (Rendering Requirements §). */
    R_SetColor(MakeColor(64, 230, 96, 255));
    UI_DrawMenuText(badge_x, item_y, UI_LEFT, buf);
    R_ClearColor();
}

/* Q2PRO-X 2026-05-16 — internal helper.  Returns true when the given
 * item, taking item-flags + bound cvar + explicit scope (from non-cvar
 * sources like keybinds) + the three gate cvars into account, would
 * draw at least one badge.  Used by MenuModern_HasBadge to decide
 * whether the modern panel needs right-edge clearance. */
static bool UI_ItemEmitsAnyBadge(int item_flags, const cvar_t *bound_cvar,
                                 int explicit_scope)
{
    static cvar_t *cv_x_show, *cv_g_show, *cv_m_show;
    if (!cv_x_show) cv_x_show = Cvar_FindVar("cl_q2prox_menu_badges");
    if (!cv_g_show) cv_g_show = Cvar_FindVar("cl_q2prox_menu_global_badges");
    if (!cv_m_show) cv_m_show = Cvar_FindVar("cl_q2prox_menu_mod_badges");

    if ((item_flags & QMF_Q2PROX_BADGE)
     && cv_x_show && cv_x_show->integer)
        return true;
    if (cv_g_show && cv_g_show->integer) {
        if (bound_cvar && (bound_cvar->flags & CVAR_Q2PROXCFG_GLOBAL))
            return true;
        if (explicit_scope & CVAR_Q2PROXCFG_GLOBAL)
            return true;
    }
    if (cv_m_show && cv_m_show->integer) {
        if (bound_cvar && (bound_cvar->flags & CVAR_Q2PROXCFG_LOCAL))
            return true;
        if (explicit_scope & CVAR_Q2PROXCFG_LOCAL)
            return true;
    }
    return false;
}

/* Q2PRO-X 2026-05-16 — extract the bound cvar (if any) from a menu
 * item by inspecting its type tag.  Fields, sliders and spin-controls
 * carry a `cvar_t *cvar` field.  Returns NULL for action / submenu /
 * separator / label / bitmap / list / static rows. */
const cvar_t *UI_ItemBoundCvar(const menuCommon_t *it)
{
    if (!it) return NULL;
    switch (it->type) {
    case MTYPE_FIELD:    return ((const menuField_t       *)it)->cvar;
    case MTYPE_SLIDER:   return ((const menuSlider_t      *)it)->cvar;
    case MTYPE_SPINCONTROL:
    case MTYPE_BITFIELD:
    case MTYPE_PAIRS:
    case MTYPE_VALUES:
    case MTYPE_TOGGLE:
    case MTYPE_STRINGS:  return ((const menuSpinControl_t *)it)->cvar;
    case MTYPE_KEYBIND:  return ((const menuKeybind_t      *)it)->chord_cvar;
    default:             return NULL;
    }
}

static bool Menu_SoundItemAvailable(const menuCommon_t *it)
{
    const cvar_t *cv = UI_ItemBoundCvar(it);
    if (cv)
        return S_MenuSettingAvailable(cv->name) && ModUI_SettingAvailable(cv->name);
    if (it->type == MTYPE_ACTION) {
        const char *cmd = ((const menuAction_t *)it)->cmd;
        if (cmd && !ModUI_PageAvailable(cmd)) return false;
        if (cmd && !strcmp(cmd, "pushmenu q2prox_binaural")) {
            // Navigation follows the same live capabilities as the controls.
            // Info/restart actions alone do not make this settings page useful.
            const menuFrameWork_t *child = UI_FindMenu("q2prox_binaural");
            if (child) {
                for (int i = 0; i < child->nitems; i++) {
                    const cvar_t *setting = UI_ItemBoundCvar(child->items[i]);
                    if (setting && S_MenuSettingAvailable(setting->name))
                        return true;
                }
            }
            return false;
        }
        if (cmd && (!strcmp(cmd, "al_reverb_reload") || !strcmp(cmd, "al_resampler_list")))
            return S_MenuSettingAvailable(cmd);
    }
    return true;
}

/* Q2PRO-X 2026-05-17 Bugs/57 — bind rows have no bound cvar but they
 * DO have a save scope managed by `q2prox_global_binds[]` and
 * `q2prox_local_binds[]` (see `Key_GetQ2proxBindScope` in keys.c).
 * Pull the scope out so the badge logic can reflect bind persistence
 * just like cvar scope. */
static int UI_ItemExplicitScope(const menuCommon_t *it)
{
    if (!it) return 0;
    if (it->type == MTYPE_KEYBIND) {
        const menuKeybind_t *k = (const menuKeybind_t *)it;
        if (k->chord_cvar)
            return 0;
        return k->cmd ? Key_GetQ2proxBindScope(k->cmd) : 0;
    }
    return 0;
}

/*
=================
Action_Init
=================
*/
static void Action_Init(menuAction_t *a)
{
    Q_assert(a->generic.name);

    if ((a->generic.uiFlags & UI_CENTER) != UI_CENTER) {
        a->generic.x += RCOLUMN_OFFSET;
    }

    a->generic.rect.x = a->generic.x;
    a->generic.rect.y = a->generic.y;
    UI_StringDimensions(&a->generic.rect, a->generic.uiFlags, Menu_ResolveName(&a->generic));
}

static void Menu_DrawStyledText(const menuCommon_t *item, int x, int y,
                                int flags, const char *text)
{
    /* HF1 `--show-if "~..."`: an inapplicable row stays readable in the
     * disabled colour.  UI_ALTCOLOR would force white under the menu font,
     * so it is dropped for such a row only; other grey rows are unchanged. */
    const bool show_if_grey = item && ((item->show_if_grey && (item->flags & QMF_GRAYED)) ||
                                     (item->flags & QMF_SOUND_UNAVAILABLE));
    if (show_if_grey) {
        R_SetColor(uis.color.disabled.u32);
        flags &= ~UI_ALTCOLOR;
    }
    bool custom = item && !(item->flags & QMF_INACTIVE) && MenuColors_Custom(MENU_COLOR_TEXT);
    if (custom) {
        menu_color_role_t role = (item->flags & (QMF_SECTION_HEADER | QMF_AVFX_ESPORTS_LINK)) ? MENU_COLOR_SECTION_TEXT
                               : (item->flags & QMF_HASFOCUS) ? MENU_COLOR_SELECTED_TEXT
                               : MENU_COLOR_TEXT;
        R_SetColor(MenuColors_Get(role, U32_WHITE));
        flags &= ~UI_ALTCOLOR;
    }
    float scale = Menu_ItemTextScale(item, false);
    Menu_Text(x, y, flags, text, scale);
    if (item && (item->flags & QMF_BOLD)) {
        int offset = ((flags & UI_CENTER) == UI_CENTER || (flags & UI_RIGHT))
                   ? -1 : 1;
        Menu_Text(x + offset, y, flags, text, scale);
    }
    if (custom || show_if_grey) R_ClearColor();
}


/*
=================
Action_Draw
=================
*/
static void Action_Draw(menuAction_t *a)
{
    int flags;
    const bool custom_page_focus =
        (a->generic.flags & QMF_HASFOCUS) &&
        (Menu_IsCustomPresetPage(a->generic.parent, NULL) ||
         Menu_IsModCfgPresetPage(a->generic.parent));

    flags = a->generic.uiFlags;
    if ((a->generic.flags & QMF_CUSTOM_COLOR)
        && !(a->generic.flags & QMF_INACTIVE))
        flags &= ~UI_ALTCOLOR;
    if (a->generic.flags & QMF_HASFOCUS) {
        if ((a->generic.uiFlags & UI_CENTER) == UI_CENTER
            && !(a->generic.flags & QMF_CUSTOM_COLOR)) {
            flags |= UI_ALTCOLOR;
        }
        /* Q2PRO-X 2026-04-28 modern visual: focus strip + left rail
         * already mark the focused row obviously; suppress the
         * blinking '13' cursor diamond to keep the row clean. */
        if (!s_ui_drawing_modern) {
            if ((a->generic.uiFlags & UI_CENTER) != UI_CENTER) {
                if ((uis.realtime >> 8) & 1) {
                    UI_DrawChar(a->generic.x - RCOLUMN_OFFSET / 2,
                                a->generic.y + UI_MenuRowCursorYOffset(),
                                a->generic.uiFlags | UI_RIGHT, 13);
                }
            } else {
                if ((uis.realtime >> 8) & 1) {
                    /* Cursor sits to the left of a centered label.
                     * Use Jost pixel width when active so the cursor
                     * lands next to the actual rendered glyph edge. */
                    const char *resolved = Menu_ResolveName(&a->generic);
                    int label_w = UI_MenuFont_Enabled()
                                  ? UI_MenuFont_TextWidth(resolved)
                                  : UI_Utf8Cells(resolved) * CONCHAR_WIDTH;
                    UI_DrawChar(a->generic.x - label_w / 2 - CONCHAR_WIDTH,
                                a->generic.y + UI_MenuRowCursorYOffset(), flags, 13);
                }
            }
        }
    }

    if (a->generic.flags & QMF_INACTIVE) {
        R_SetColor(uis.color.disabled.u32);
    } else if (custom_page_focus) {
        R_SetColor(MakeColor(245, 252, 255, 255));
    } else if (a->generic.flags & QMF_CUSTOM_COLOR) {
        R_SetColor(a->generic.color.u32);
    }
    /* Q2PRO-X 2026-05-15 — when the script writer requested
     * `--align-label`, render the action text at the same anchor as
     * slider/range/toggle row labels: x + LCOLUMN_OFFSET, right-
     * anchored.  Matches Slider_Draw / Toggle_Draw / SpinControl_Draw
     * label placement so "value-button" actions interleaved between
     * range rows line up in a table column. */
    int draw_x = a->generic.x;
    if ((flags & (UI_LEFT | UI_RIGHT | UI_CENTER)) == UI_RIGHT
     && (a->generic.uiFlags & UI_ALTCOLOR))
        draw_x += LCOLUMN_OFFSET;
    if (!a->draw_label || !a->draw_label(&a->generic, draw_x, a->generic.y, flags))
        Menu_DrawStyledText(&a->generic, draw_x, a->generic.y, flags,
                            Menu_ResolveName(&a->generic));
    if (custom_page_focus ||
        (a->generic.flags & (QMF_INACTIVE | QMF_CUSTOM_COLOR))) {
        R_ClearColor();
    }
    UI_DrawQ2proxBadge(draw_x, a->generic.y, flags,
                       a->generic.flags, Menu_ResolveName(&a->generic), false,
                       NULL /* action row has no bound cvar */, 0);
}

/*
===================================================================

STATIC CONTROL

===================================================================
*/

/*
=================
Static_Init
=================
*/
static void Static_Init(menuStatic_t *s)
{
    Q_assert(s->generic.name);

    if (!s->maxChars) {
        s->maxChars = MAX_STRING_CHARS;
    }

    s->generic.rect.x = s->generic.x;
    s->generic.rect.y = s->generic.y;

    UI_StringDimensions(&s->generic.rect,
                        s->generic.uiFlags, Menu_ResolveName(&s->generic));
}

/*
=================
Static_Draw
=================
*/
static void Static_Draw(menuStatic_t *s)
{
    if (s->generic.flags & QMF_CUSTOM_COLOR) {
        R_SetColor(s->generic.color.u32);
    }
    Menu_DrawStyledText(&s->generic, s->generic.x, s->generic.y,
                        s->generic.uiFlags, Menu_ResolveName(&s->generic));
    if (s->generic.flags & QMF_CUSTOM_COLOR) {
        R_ClearColor();
    }
}

/*
===================================================================

BITMAP CONTROL

===================================================================
*/

static void Bitmap_Free(menuBitmap_t *b)
{
    Z_Free(b->generic.status);
    Z_Free(b->generic.status_ru);
    Z_Free(b->cmd);
    Z_Free(b);
}

static void Bitmap_Init(menuBitmap_t *b)
{
    b->generic.rect.x = b->generic.x;
    b->generic.rect.y = b->generic.y;
    b->generic.rect.width = b->generic.width;
    b->generic.rect.height = b->generic.height;
}

static void Bitmap_Draw(menuBitmap_t *b)
{
    if (b->generic.flags & QMF_HASFOCUS) {
        unsigned frame = (uis.realtime / 100) % NUM_CURSOR_FRAMES;
        R_DrawPic(b->generic.x - CURSOR_OFFSET, b->generic.y, uis.bitmapCursors[frame]);
        R_DrawPic(b->generic.x, b->generic.y, b->pics[1]);
    } else {
        R_DrawPic(b->generic.x, b->generic.y, b->pics[0]);
    }
}

/*
===================================================================

KEYBIND CONTROL

===================================================================
*/

static void Keybind_Free(menuKeybind_t *k)
{
    Z_Free(k->generic.name);
    Z_Free(k->generic.name_ru);
    Z_Free(k->generic.status);
    Z_Free(k->generic.status_ru);
    Z_Free(k->cmd);
    Z_Free(k->altstatus);
    Z_Free(k->altstatus_ru);
    Z_Free(k);
}

/*
=================
Keybind_Init
=================
*/
static void Keybind_Init(menuKeybind_t *k)
{
    size_t len;
    const char *unassigned = CL_MenuRussianDisplayEnabled()
        ? "Не назначено" : "Unassigned";

    Q_assert(k->generic.name);

    k->generic.uiFlags &= ~(UI_LEFT | UI_RIGHT);

    k->generic.rect.x = k->generic.x + LCOLUMN_OFFSET;
    k->generic.rect.y = k->generic.y;

    UI_StringDimensions(&k->generic.rect,
                        k->generic.uiFlags | UI_RIGHT, Menu_ResolveName(&k->generic));

    if (k->altbinding[0]) {
        len = strlen(k->binding) + 4 + strlen(k->altbinding);
    } else if (k->binding[0]) {
        len = strlen(k->binding);
    } else if (k->chord_cvar) {
        len = strlen(unassigned);
    } else {
        len = 3;
    }

    k->generic.rect.width += (RCOLUMN_OFFSET - LCOLUMN_OFFSET) + len * CONCHAR_WIDTH;
}

/*
=================
Keybind_Draw
=================
*/
static void Keybind_Draw(menuKeybind_t *k)
{
    char string[MAX_STRING_CHARS];
    int flags;

    flags = UI_ALTCOLOR;
    if (k->generic.flags & QMF_HASFOCUS) {
        /* Q2PRO-X 2026-04-28 modern visual: focus strip handles
         * selection cue; skip the blinking '13' cursor diamond. */
        if (!s_ui_drawing_modern && (uis.realtime >> 8) & 1) {
            UI_DrawChar(k->generic.x + RCOLUMN_OFFSET / 2,
                        k->generic.y + UI_MenuRowCursorYOffset(),
                        k->generic.uiFlags | UI_RIGHT, 13);
        }
    } else {
        if (k->generic.parent->keywait) {
            R_SetColor(uis.color.disabled.u32);
            flags = 0;
        }
    }

    Menu_DrawStyledText(&k->generic, k->generic.x + LCOLUMN_OFFSET, k->generic.y,
                    k->generic.uiFlags | UI_RIGHT | flags, Menu_ResolveName(&k->generic));

    /* Q2PRO-X 2026-05-17 Bugs/57 — show `(G)` / `(M)` scope badge on
     * bind rows based on whether the bound command lives in
     * `q2prox_global_binds[]` or `q2prox_local_binds[]`.  No cvar
     * pointer (binds don't go through cvars), but Key_GetQ2proxBindScope
     * returns the equivalent CVAR_Q2PROXCFG_* flag. */
    UI_DrawQ2proxBadge(k->generic.x, k->generic.y, 0,
                       k->generic.flags, Menu_ResolveName(&k->generic), true,
                       k->chord_cvar,
                       k->chord_cvar ? 0 : Key_GetQ2proxBindScope(k->cmd));

    if (k->altbinding[0]) {
        Q_concat(string, sizeof(string), k->binding, " or ", k->altbinding);
    } else if (k->binding[0]) {
        Q_strlcpy(string, k->binding, sizeof(string));
    } else if (k->chord_cvar) {
        Q_strlcpy(string, CL_MenuRussianDisplayEnabled()
                  ? "Не назначено" : "Unassigned", sizeof(string));
    } else {
        strcpy(string, "???");
    }

    Menu_DrawStyledText(&k->generic, k->generic.x + RCOLUMN_OFFSET, k->generic.y,
                    k->generic.uiFlags | UI_LEFT, string);

    R_ClearColor();
}

static void Keybind_Push(menuKeybind_t *k)
{
    if (k->chord_cvar) {
        int key;
        unsigned modifiers;

        k->altbinding[0] = 0;
        if (Key_ParseChord(k->chord_cvar->string, &key, &modifiers) &&
            Key_FormatChord(k->binding, sizeof(k->binding), key, modifiers)) {
            return;
        }
        k->binding[0] = 0;
        return;
    }

    int key = Key_EnumBindings(0, k->cmd);

    k->altbinding[0] = 0;
    if (key == -1) {
        strcpy(k->binding, "???");
    } else {
        Q_strlcpy(k->binding, Key_KeynumToString(key), sizeof(k->binding));
        key = Key_EnumBindings(key + 1, k->cmd);
        if (key != -1) {
            Q_strlcpy(k->altbinding, Key_KeynumToString(key), sizeof(k->altbinding));
        }
    }
}

static void Keybind_Pop(menuKeybind_t *k)
{
    Key_WaitKey(NULL, NULL);
}

static void Keybind_Update(menuFrameWork_t *menu)
{
    menuKeybind_t *k;
    int i;

    for (i = 0; i < menu->nitems; i++) {
        k = menu->items[i];
        if (k->generic.type == MTYPE_KEYBIND) {
            Keybind_Push(k);
            Keybind_Init(k);
        }
    }
}

static void Keybind_Remove(menuKeybind_t *k)
{
    int key;

    if (k->chord_cvar) {
        Cvar_SetByVar(k->chord_cvar, "", FROM_MENU);
        return;
    }

    for (key = 0; ; key++) {
        key = Key_EnumBindings(key, k->cmd);
        if (key == -1) {
            break;
        }
        Key_SetBinding(key, NULL);
    }
}

static bool keybind_cb(void *arg, int key)
{
    menuKeybind_t *k = arg;
    menuFrameWork_t *menu = k->generic.parent;

    if (k->chord_cvar && Key_IsModifierKey(key)) {
        /* Keep waiting until the principal key arrives. Returning true lets
         * Key_Event record this modifier's down state for that next event. */
        return true;
    }

    // console key is hardcoded
    if (key == '`') {
        UI_StartSound(QMS_BEEP);
        return false;
    }

    // menu key is hardcoded
    if (key != K_ESCAPE) {
        if (k->chord_cvar) {
            char chord[32];
            unsigned modifiers = Key_CurrentChordModifiers();
            /* Alt+Enter is consumed by the engine's hardcoded fullscreen
             * toggle before any console overlay can see it. Never accept a
             * shortcut which cannot work. */
            if ((key == K_ENTER && (modifiers & KEY_CHORD_ALT)) ||
                !Key_FormatChord(chord, sizeof(chord), key, modifiers)) {
                UI_StartSound(QMS_BEEP);
                return false;
            }
            Cvar_SetByVar(k->chord_cvar, chord, FROM_MENU);
        } else {
            if (k->altbinding[0])
                Keybind_Remove(k);
            Key_SetBinding(key, k->cmd);
        }
    }

    Keybind_Update(menu);

    menu->keywait = false;
    menu->status = Menu_ComposeStatus(&k->generic);
    Key_WaitKey(NULL, NULL);

    UI_StartSound(QMS_OUT);
    return false;
}

static menuSound_t Keybind_DoEnter(menuKeybind_t *k)
{
    menuFrameWork_t *menu = k->generic.parent;

    menu->keywait = true;
    /* Q2PRO-X: Russian capture prompt when menu localization is on
     * and the menu provided one (`--altstatus-ru` parser option or
     * direct C-built keybind). Falls back to English `altstatus`.
     * Uses CL_MenuRussianDisplayEnabled() so cl_menu_utf8_ru can
     * override the menu language independently. */
    if (CL_MenuRussianDisplayEnabled() && k->altstatus_ru)
        menu->status = k->altstatus_ru;
    else
        menu->status = k->altstatus;
    Key_WaitKey(keybind_cb, k);
    return QMS_IN;
}

static menuSound_t Keybind_Key(menuKeybind_t *k, int key)
{
    menuFrameWork_t *menu = k->generic.parent;

    if (menu->keywait) {
        return QMS_OUT; // never gets there
    }

    if (key == K_BACKSPACE || key == K_DEL) {
        Keybind_Remove(k);
        Keybind_Update(menu);
        return QMS_IN;
    }

    return QMS_NOTHANDLED;
}


/*
===================================================================

FIELD CONTROL

===================================================================
*/

static void Field_Push(menuField_t *f)
{
    if ((f->generic.flags & QMF_AVFX_CUSTOM_PRESET_NAME) && f->generic.id >= 1) {
        /* Two disjoint preset domains, two refreshes.  A contact title never
         * reads an ordinary AVFX slot name and vice versa. */
        if (f->generic.flags & QMF_VISIBILITY_PRESET_NAME)
            CL_VisibilityPreset_RefreshSlotNames();
        else if (f->generic.flags & QMF_LIGHTING_PRESET_NAME)
            CL_LightingPreset_RefreshSlotNames();
        else if (f->generic.flags & QMF_AVFX_CONTACT_PRESET_NAME)
            CL_AVFX_ContactPreset_RefreshSlotNames();
        else
            CL_AVFX_RefreshCustomPresetNames();
    }

    // visible width stays f->width, but the buffer holds the full field text so
    // long values (e.g. a long "preferred genres" list) can be typed past the
    // right edge — IF_Draw scrolls horizontally to keep the cursor in view.
    IF_Init(&f->field, f->width, MAX_FIELD_TEXT - 1);
    IF_Replace(&f->field, f->cvar->string);
    Q_strlcpy(f->originalText, f->cvar->string, sizeof(f->originalText));
    f->editing = false;
}

static avfx_custom_preset_scope_t Field_CustomPresetScope(const menuField_t *f)
{
    const bool global = (f->generic.flags & QMF_AVFX_CUSTOM_PRESET_GLOBAL) != 0;
    const bool musical = (f->generic.flags & QMF_AVFX_CUSTOM_PRESET_MUSICAL) != 0;
    if (musical)
        return global ? AVFX_CUSTOM_PRESET_MUSIC_GLOBAL
                      : AVFX_CUSTOM_PRESET_MUSIC_MOD;
    return global ? AVFX_CUSTOM_PRESET_GLOBAL : AVFX_CUSTOM_PRESET_MOD;
}

static void Field_Commit(menuField_t *f)
{
    if ((f->generic.flags & QMF_AVFX_CUSTOM_PRESET_NAME) && f->generic.id >= 1) {
        if (f->generic.flags & QMF_AVFX_CONTACT_PRESET_NAME) {
            /* The Player Contact domain owns its own duplicate check and its
             * own atomic name rewrite. */
            if (CL_AVFX_ContactPreset_FindNameDuplicate(f->generic.id,
                                                        f->field.text) > 0) {
                IF_Replace(&f->field, f->originalText);
                f->editing = false;
                UI_StartSound(QMS_BEEP);
                return;
            }
            CL_AVFX_ContactPreset_CommitSlotName(f->generic.id, f->field.text);
            IF_Replace(&f->field, f->cvar->string);
            Q_strlcpy(f->originalText, f->field.text, sizeof(f->originalText));
            f->editing = false;
            return;
        }
        if (f->generic.flags & QMF_VISIBILITY_PRESET_NAME) {
            if (!UI_Visibility_TryCommitPresetRename(f->generic.id, f->field.text)) {
                IF_Replace(&f->field, f->originalText);
                f->editing = false;
                return;
            }
            IF_Replace(&f->field, f->cvar->string);
            Q_strlcpy(f->originalText, f->field.text, sizeof(f->originalText));
            f->editing = false;
            return;
        }
        if (f->generic.flags & QMF_LIGHTING_PRESET_NAME) {
            if (!UI_Lighting_TryCommitPresetRename(f->generic.id, f->field.text)) {
                IF_Replace(&f->field, f->originalText);
                f->editing = false;
                return;
            }
            IF_Replace(&f->field, f->cvar->string);
            Q_strlcpy(f->originalText, f->field.text, sizeof(f->originalText));
            f->editing = false;
            return;
        }
        if (!UI_AVFX_TryCommitCustomPresetRename(Field_CustomPresetScope(f),
                                                  f->generic.id,
                                                  f->field.text)) {
            IF_Replace(&f->field, f->originalText);
            f->editing = false;
            return;
        }
        IF_Replace(&f->field, f->cvar->string);
    } else {
        Cvar_SetByVar(f->cvar, f->field.text, FROM_MENU);
    }
    Q_strlcpy(f->originalText, f->field.text, sizeof(f->originalText));
    f->editing = false;
}

static const char *Field_CustomPresetDisplayName(menuField_t *f,
                                                 char *buf, size_t buf_size)
{
    const char *name = f->field.text[0]
                     ? f->field.text
                     : Menu_ResolveName(&f->generic);
    if (!name)
        return "";

    if (f->field.text[0]) {
        Q2PROX_Cp1251ToUtf8(f->field.text, buf, buf_size);
        return buf;
    }

    return name;
}

static const char *Field_CustomPresetDefaultEditName(menuField_t *f,
                                                      char *buf,
                                                      size_t buf_size)
{
    const char *name = Menu_ResolveName(&f->generic);
    inputField_t converted;

    if (!name || !*name || !buf || buf_size < 2)
        return "";

    IF_Init(&converted, sizeof(converted.text) - 1,
            sizeof(converted.text) - 1);
    IF_TextEvent(&converted, name);
    Q_strlcpy(buf, converted.text, buf_size);
    return buf;
}

static qhandle_t Field_CustomPresetFont(void)
{
    if (!uis.fieldFontHandleTried) {
        uis.fieldFontHandleTried = true;
        uis.fieldFontHandle = R_RegisterFont("q2prox_cvar_font");
    }
    return uis.fieldFontHandle;
}

static int Field_CustomPresetDrawEdit(const inputField_t *field,
                                      int x, int y, int flags, float scale, int available)
{
    int char_w=max(1,(int)ceilf(CONCHAR_WIDTH*scale));
    int char_h=max(1,(int)ceilf(CONCHAR_HEIGHT*scale));
    int visible=max(1,min(field->visibleChars,available/char_w));
    qhandle_t font = Field_CustomPresetFont();
    if (!font) {
        char utf8[MAX_FIELD_TEXT * 4];
        Q2PROX_Cp1251ToUtf8(field->text, utf8, sizeof(utf8));
        UI_DrawMenuTextScale(x, y, flags, utf8,scale);
        if (flags & UI_DRAWCURSOR) {
            char tmp[MAX_FIELD_TEXT];
            char prefix[MAX_FIELD_TEXT * 4];
            size_t n = min(field->cursorPos, sizeof(field->text) - 1);
            memcpy(tmp, field->text, n);
            tmp[n] = '\0';
            Q2PROX_Cp1251ToUtf8(tmp, prefix, sizeof(prefix));
            int cx = x + UI_MenuFont_TextWidthScale(prefix,scale);
            if ((uis.realtime >> 8) & 1)
                UI_DrawChar(cx, y, 0, 11);
        }
        return x + UI_MenuFont_TextWidthScale(utf8,scale);
    }

    size_t len = strlen(field->text);
    size_t cursor = min(field->cursorPos, len);
    size_t offset = 0;
    if (visible > 0 && cursor >= visible)
        offset = cursor - visible + 1;

    size_t end = len;
    if (visible > 0 && end > offset + visible)
        end = offset + visible;

    int start_x = x;
    for (size_t i = offset; i < end; i++) {
        if ((flags & UI_DRAWCURSOR) && i == cursor &&
            ((uis.realtime >> 8) & 1))
            UI_DrawChar(x, y, 0, 11);

        R_DrawCharStretch(x, y, char_w, char_h, 0,
                          (byte)field->text[i], font);
        x += char_w;
    }

    if ((flags & UI_DRAWCURSOR) && cursor == end && ((uis.realtime >> 8) & 1))
        UI_DrawChar(x, y, 0, 11);

    return start_x + (int)(end - offset) * char_w;
}

static void Field_BeginEdit(menuField_t *f)
{
    Q_strlcpy(f->originalText, f->field.text, sizeof(f->originalText));
    if ((f->generic.flags & QMF_AVFX_CUSTOM_PRESET_NAME) &&
        !f->field.text[0]) {
        char default_storage[MAX_FIELD_TEXT];
        const char *default_name = Field_CustomPresetDefaultEditName(
            f, default_storage, sizeof(default_storage));
        IF_Replace(&f->field, default_name);
    }
    f->editing = true;
}

static bool UI_AVFX_BeginCustomPresetRenameDomain(
    avfx_custom_preset_scope_t scope, int slot, bool contact_domain, bool lighting_domain, bool visibility_domain)
{
    menuFrameWork_t *menu = uis.activeMenu;
    const char *expected_menu;
    int slot_count;

    if (visibility_domain) {
        expected_menu = "q2prox_visibility_presets";
        slot_count = Q2PX_VISIBILITY_SLOTS;
    } else if (lighting_domain) {
        expected_menu = "q2prox_lighting_presets";
        slot_count = Q2PX_LIGHTING_SLOTS;
    } else if (contact_domain) {
        expected_menu = "q2prox_avfx_contact_custom_global";
        slot_count = CL_AVFX_ContactPreset_SlotCount();
    } else {
        switch (scope) {
        case AVFX_CUSTOM_PRESET_GLOBAL:
            expected_menu = "q2prox_avfx_presets_custom_global"; break;
        case AVFX_CUSTOM_PRESET_MUSIC_MOD:
            expected_menu = "q2prox_avfx_presets_music_custom"; break;
        case AVFX_CUSTOM_PRESET_MUSIC_GLOBAL:
            expected_menu = "q2prox_avfx_presets_music_custom_global"; break;
        default:
            expected_menu = "q2prox_avfx_presets_custom"; break;
        }
        slot_count = CL_AVFX_CustomPresetSlotCount(scope);
    }

    if (slot < 1 || slot > slot_count ||
        !menu || !menu->name ||
        strcmp(menu->name, expected_menu))
        return false;

    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *item = (menuCommon_t *)menu->items[i];
        if (item->type != MTYPE_FIELD || item->id != slot ||
            !(item->flags & QMF_AVFX_CUSTOM_PRESET_NAME))
            continue;

        const bool item_is_contact =
            (item->flags & QMF_AVFX_CONTACT_PRESET_NAME) != 0;
        const bool item_is_lighting = (item->flags & QMF_LIGHTING_PRESET_NAME) != 0;
        const bool item_is_visibility = (item->flags & QMF_VISIBILITY_PRESET_NAME) != 0;
        if (item_is_visibility != visibility_domain || item_is_lighting != lighting_domain || item_is_contact != contact_domain ||
            (!contact_domain && !lighting_domain && !visibility_domain &&
             Field_CustomPresetScope((menuField_t *)item) != scope))
            continue;

        menuField_t *field = (menuField_t *)item;
        Menu_SetFocus(item);
        Field_BeginEdit(field);
        field->field.cursorPos = strlen(field->field.text);
        field->clickTime = 0;
        return true;
    }

    return false;
}

bool UI_AVFX_BeginCustomPresetRenameCategory(avfx_custom_preset_scope_t scope,
                                             int slot)
{
    return UI_AVFX_BeginCustomPresetRenameDomain(scope, slot, false, false, false);
}

bool UI_Lighting_BeginPresetRename(int slot)
{
    return UI_AVFX_BeginCustomPresetRenameDomain(AVFX_CUSTOM_PRESET_GLOBAL, slot, false, true, false);
}

bool UI_Visibility_BeginPresetRename(int slot)
{
    return UI_AVFX_BeginCustomPresetRenameDomain(AVFX_CUSTOM_PRESET_GLOBAL, slot, false, false, true);
}

bool UI_AVFX_BeginContactPresetRename(int slot)
{
    return UI_AVFX_BeginCustomPresetRenameDomain(AVFX_CUSTOM_PRESET_GLOBAL,
                                                 slot, true, false, false);
}

bool UI_AVFX_BeginCustomPresetRenameScoped(bool global_scope, int slot)
{
    return UI_AVFX_BeginCustomPresetRenameCategory(
        global_scope ? AVFX_CUSTOM_PRESET_GLOBAL : AVFX_CUSTOM_PRESET_MOD,
        slot);
}

bool UI_AVFX_BeginCustomPresetRename(int slot)
{
    return UI_AVFX_BeginCustomPresetRenameScoped(false, slot);
}

static void Field_CancelEdit(menuField_t *f)
{
    IF_Replace(&f->field, f->originalText);
    f->editing = false;
}

static void Field_Pop(menuField_t *f)
{
    if (f->generic.flags & QMF_AVFX_CUSTOM_PRESET_NAME) {
        if (f->editing)
            Field_CancelEdit(f);
        return;
    }
    Field_Commit(f);
}

static void Field_Free(menuField_t *f)
{
    Z_Free(f->generic.name);
    Z_Free(f->generic.name_ru);
    Z_Free(f->generic.status);
    Z_Free(f->generic.status_ru);
    Z_Free(f);
}

/*
=================
Field_Init
=================
*/
static void Field_Init(menuField_t *f)
{
    int w = f->width * CONCHAR_WIDTH;

    f->generic.uiFlags &= ~(UI_LEFT | UI_RIGHT);

    if (f->generic.flags & QMF_AVFX_CUSTOM_PRESET_NAME) {
        char display[MAX_FIELD_TEXT * 4];
        const char *name = Field_CustomPresetDisplayName(f, display, sizeof(display));
        int text_w = name
                   ? (UI_MenuFont_Enabled()
                      ? UI_MenuFont_TextWidth(name)
                      : UI_Utf8Cells(name) * CONCHAR_WIDTH)
                   : 0;
        int box_w = max(text_w + 40, w + 40);
        if (box_w < 190)
            box_w = 190;
        f->generic.rect.x = f->generic.x - box_w / 2;
        f->generic.rect.y = f->generic.y + Menu_SectionHeaderTopPad();
        f->generic.rect.width = box_w;
        f->generic.rect.height = Menu_SectionHeaderBoxHeight();
        return;
    }

    if (f->generic.name) {
        f->generic.rect.x = f->generic.x + LCOLUMN_OFFSET;
        f->generic.rect.y = f->generic.y;
        UI_StringDimensions(&f->generic.rect,
                            f->generic.uiFlags | UI_RIGHT, Menu_ResolveName(&f->generic));
        f->generic.rect.width += (RCOLUMN_OFFSET - LCOLUMN_OFFSET) + w;
    } else {
        f->generic.rect.x = f->generic.x - w / 2;
        f->generic.rect.y = f->generic.y;
        f->generic.rect.width = w;
        f->generic.rect.height = CONCHAR_HEIGHT;
    }
}


/*
=================
Field_Draw
=================
*/
static void Field_Draw(menuField_t *f)
{
    int flags = f->generic.uiFlags;
    uint32_t color = uis.color.normal.u32;

    if (f->generic.flags & QMF_AVFX_CUSTOM_PRESET_NAME) {
        const bool focused = (f->generic.flags & QMF_HASFOCUS) != 0;
        const bool editing = focused && f->editing;
        char display[MAX_FIELD_TEXT * 4];
        const char *name = Field_CustomPresetDisplayName(f, display, sizeof(display));
        int text_w = name
                   ? (UI_MenuFont_Enabled()
                      ? UI_MenuFont_TextWidth(name)
                      : UI_Utf8Cells(name) * CONCHAR_WIDTH)
                   : 0;
        int row_h = Menu_SectionHeaderBoxHeight();
        int box_w;
        if (f->generic.width > 0) {
            /* Two-column custom-preset pages assign each title its own
             * non-overlapping column width in Menu_SizeCustomPresets(). */
            box_w = f->generic.width;
        } else {
            box_w = max(text_w + 40,
                        f->field.visibleChars * CONCHAR_WIDTH + 40);
            if (box_w < 190)
                box_w = 190;
        }
        int box_x = f->generic.x - box_w / 2;
        int box_y = f->generic.y + Menu_SectionHeaderTopPad();
        int text_y = box_y + 3;

        if (s_ui_drawing_modern || MenuColors_Custom(MENU_COLOR_SECTION)) {
            UI_DrawMenuFill32(box_x, box_y, box_w, row_h,
                              editing ? MenuColors_Get(MENU_COLOR_SELECTION, MakeColor(42, 70, 94, 220))
                                      : focused ? MenuColors_Get(MENU_COLOR_SELECTION, MakeColor(36, 58, 78, 205))
                                                : MenuColors_Get(MENU_COLOR_SECTION, MakeColor(28, 42, 56, 185)));
        } else {
            UI_DrawMenuFill8(box_x, box_y, box_w, row_h, 16);
        }

        /* This header owns its focus chrome.  The generic row strip is
         * deliberately skipped because its action-row baseline crosses this
         * taller section box.  Keep one clean, complete frame here instead. */
        uint32_t rim = editing ? MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(196, 224, 240, 255))
                     : focused ? MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(160, 215, 245, 255))
                               : MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(112, 148, 172, 165));
        R_DrawFill32(box_x, box_y, box_w, 1, rim);
        R_DrawFill32(box_x, box_y + row_h - 1, box_w, 1, rim);
        R_DrawFill32(box_x, box_y, 1, row_h, rim);
        R_DrawFill32(box_x + box_w - 1, box_y, 1, row_h, rim);
        if (focused)
            R_DrawFill32(box_x, box_y, MENUMOD_FOCUS_RAIL_W, row_h,
                         MenuColors_Get(MENU_COLOR_SELECTION, MakeColor(180, 230, 255, 255)));

        if (editing) {
            R_SetColor(MenuColors_Get(MENU_COLOR_TEXT, MakeColor(235, 248, 255, 255)));
            Field_CustomPresetDrawEdit(&f->field, box_x + 10, text_y,
                                       UI_LEFT | UI_DRAWCURSOR, Menu_ItemTextScale(&f->generic,false), box_w-20);
            R_ClearColor();
        } else {
            R_SetColor(focused ? MakeColor(245, 252, 255, 255)
                       : (f->generic.flags & QMF_CUSTOM_COLOR)
                         ? f->generic.color.u32
                         : MakeColor(184, 210, 226, 255));
            /* This atlas is already bold.  The generic QMF_BOLD helper adds a
             * second offset copy, which blurs compact preset names. */
            Menu_DrawStyledText(&f->generic, f->generic.x, text_y, UI_CENTER, name);
            R_ClearColor();
        }
        return;
    }

    if (f->generic.flags & QMF_HASFOCUS) {
        flags |= UI_DRAWCURSOR;
        color = uis.color.active.u32;
    }

    /* Q2PRO-X 2026-04-28 modern visual: replace the old white fill
     * with a dark inset box + steel-blue border (brighter when
     * focused).  Border stays full alpha so the box stays visible
     * over a translucent menu. */
    int box_x, box_y, box_w, box_h;
    if (f->generic.name) {
        Menu_DrawStyledText(&f->generic, f->generic.x + LCOLUMN_OFFSET, f->generic.y,
                        f->generic.uiFlags | UI_RIGHT | UI_ALTCOLOR, Menu_ResolveName(&f->generic));

        UI_DrawQ2proxBadge(f->generic.x, f->generic.y, 0,
                           f->generic.flags, Menu_ResolveName(&f->generic), true,
                           f->cvar, 0);

        box_x = f->generic.x + RCOLUMN_OFFSET;
        box_y = f->generic.y - 1;
        box_w = f->field.visibleChars * CONCHAR_WIDTH;
        box_h = CONCHAR_HEIGHT + 2;
    } else {
        box_x = f->generic.rect.x;
        box_y = f->generic.rect.y - 1;
        box_w = f->generic.rect.width;
        box_h = CONCHAR_HEIGHT + 2;
    }

    if (f->generic.parent && f->generic.parent->personal_style)
        box_y += (max(CONCHAR_HEIGHT, UI_MenuRowHeight()) - CONCHAR_HEIGHT) / 2;

    if (s_ui_drawing_modern) {
        UI_DrawMenuFill32(box_x, box_y, box_w, box_h,
                          MakeColor(10, 14, 22, 220));
        bool focused = (f->generic.flags & QMF_HASFOCUS) != 0;
        uint32_t border = focused ? MenuColors_Get(MENU_COLOR_SELECTION, MakeColor(180, 230, 255, 255))
                                  : MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(80, 130, 190, 200));
        R_DrawFill32(box_x,             box_y,             box_w, 1,    border);
        R_DrawFill32(box_x,             box_y + box_h - 1, box_w, 1,    border);
        R_DrawFill32(box_x,             box_y,             1,     box_h, border);
        R_DrawFill32(box_x + box_w - 1, box_y,             1,     box_h, border);
    } else {
        R_DrawFill32(box_x, box_y, box_w, box_h, color);
    }

    if (f->generic.flags & QMF_INACTIVE) R_SetColor(uis.color.disabled.u32);
    if (f->generic.flags & QMF_CYRILLIC_FIELD)
        Field_CustomPresetDrawEdit(&f->field, box_x, box_y + 1, flags, Menu_ItemTextScale(&f->generic,false), box_w);
    else
        IF_Draw(&f->field, box_x, box_y + 1, flags, uis.fontHandle);
    if (f->generic.flags & QMF_INACTIVE) R_ClearColor();
}

static bool Field_TestKey(menuField_t *f, int key)
{
    if (f->generic.flags & QMF_NUMBERSONLY) {
        return Q_isdigit(key) || key == '+' || key == '-' || key == '.';
    }

    return Q_isprint(key);
}

/*
=================
Field_Key
=================
*/
static int Field_Key(menuField_t *f, int key)
{
    if (f->generic.flags & QMF_AVFX_CUSTOM_PRESET_NAME) {
        if (!f->editing)
            return QMS_NOTHANDLED;

        if (key == K_ESCAPE || key == K_MOUSE2) {
            Field_CancelEdit(f);
            return QMS_OUT;
        }

        if (key == K_ENTER || key == K_KP_ENTER) {
            Field_Commit(f);
            if (f->generic.parent)
                Menu_AdjustCursor(f->generic.parent, 1);
            return QMS_IN;
        }
    }

    if (IF_KeyEvent(&f->field, key)) {
        /* Text/delete/paste keys must notify personal live fields too. */
        if ((f->generic.flags & QMF_LIVEUPDATE) && f->generic.change)
            f->generic.change(&f->generic);
        return QMS_SILENT;
    }

    if (Field_TestKey(f, key)) {
        return QMS_SILENT;
    }

    return QMS_NOTHANDLED;
}

/*
=================
Field_Char
=================
*/
static int Field_Char(menuField_t *f, int key)
{
    bool ret;

    if ((f->generic.flags & QMF_AVFX_CUSTOM_PRESET_NAME) && !f->editing)
        return QMS_NOTHANDLED;

    if (!Field_TestKey(f, key)) {
        return QMS_BEEP;
    }

    ret = IF_CharEvent(&f->field, key);
    if (f->generic.change) {
        f->generic.change(&f->generic);
    }

    return ret ? QMS_SILENT : QMS_NOTHANDLED;
}

static int Field_Text(menuField_t *f, const char *utf8)
{
    bool ret;

    if ((f->generic.flags & QMF_AVFX_CUSTOM_PRESET_NAME) && !f->editing)
        return QMS_NOTHANDLED;

    ret = IF_TextEvent(&f->field, utf8);
    if (ret && f->generic.change) {
        f->generic.change(&f->generic);
    }

    return ret ? QMS_SILENT : QMS_NOTHANDLED;
}

static void Field_MouseCursor(menuField_t *f)
{
    int x = uis.mouseCoords[0] - (f->generic.rect.x + 20);
    int cell = x <= 0 ? 0 : (x + CONCHAR_WIDTH / 2) / CONCHAR_WIDTH;
    size_t len = strlen(f->field.text);
    if (cell < 0)
        cell = 0;
    if ((size_t)cell > len)
        cell = (int)len;
    if ((size_t)cell >= f->field.maxChars)
        cell = (int)f->field.maxChars - 1;
    f->field.cursorPos = (size_t)cell;
}

/*
===================================================================

SPIN CONTROL

===================================================================
*/

static void BitField_Pop(menuSpinControl_t *s);
static void Pairs_Pop(menuSpinControl_t *s);
static void Strings_Pop(menuSpinControl_t *s);
static void SpinControl_Pop(menuSpinControl_t *s);
static void Toggle_Pop(menuSpinControl_t *s);

static void SpinControl_Push(menuSpinControl_t *s)
{
    int val = s->cvar->integer;

    if (val < 0 || val >= s->numItems)
        s->curvalue = -1;
    else
        s->curvalue = val;
}

/* HF1 round 9/10: after a `--refresh-page` row wrote its setting (its handler
 * has applied the effect, e.g. a binaural profile setting five values):
 * - on its home page (the page of the menu file) every row is re-read - the
 *   profile replaces the page's own controls (Codex r11 review section 3);
 * - on any other page (a personal menu holding a copy of the row) only the
 *   rows that show a setting of the home page are re-read; every other row
 *   keeps its unapplied value (Fable round-9 review F1).
 * Other open pages are never touched. */
static bool Menu_PageShowsCvar(const menuFrameWork_t *m, const cvar_t *cv)
{
    for (int i = 0; i < m->nitems; i++)
        if (UI_ItemBoundCvar(m->items[i]) == cv)
            return true;
    return false;
}

static void Menu_RefreshAfterLivePage(menuCommon_t *row)
{
    menuFrameWork_t *page = row->parent, *home = row->refresh_home;

    if (!(row->flags & QMF_REFRESH_PAGE_ON_CHANGE) || !page || !home)
        return;
    if (page == home) {
        Menu_RefreshValues(page);
        return;
    }
    for (int i = 0; i < page->nitems; i++) {
        menuCommon_t *it = page->items[i];
        const cvar_t *cv = UI_ItemBoundCvar(it);
        if (it == row || !cv || !Menu_PageShowsCvar(home, cv))
            continue;
        void *one[] = { it };
        menuFrameWork_t view = { .items = one, .nitems = 1 };
        Menu_RefreshValues(&view);
        UI_PersonalRowReread(it);
    }
}

static void SpinControl_ApplyLive(menuSpinControl_t *s)
{
    if (!(s->generic.flags & QMF_LIVEUPDATE)) {
        return;
    }
    if (s->generic.flags & QMF_REFRESH_ON_CHANGE)
        uis.pendingRefresh = true;

    switch (s->generic.type) {
    case MTYPE_SPINCONTROL:
    case MTYPE_VALUES:
        SpinControl_Pop(s);
        break;
    case MTYPE_BITFIELD:
        BitField_Pop(s);
        break;
    case MTYPE_PAIRS:
        Pairs_Pop(s);
        break;
    case MTYPE_STRINGS:
        Strings_Pop(s);
        break;
    case MTYPE_TOGGLE:
        Toggle_Pop(s);
        break;
    default:
        break;
    }
    /* HF1 round 9/10: the write above ran the setting's handler synchronously;
     * the page shows what it set now (Menu_RefreshAfterLivePage). */
    Menu_RefreshAfterLivePage(&s->generic);
}

static void SpinControl_Pop(menuSpinControl_t *s)
{
    if (s->curvalue >= 0 && s->curvalue < s->numItems)
        Cvar_SetInteger(s->cvar, s->curvalue, FROM_MENU);
    /* A dependency/ROM/cheat guard may reject the menu's proposed value. */
    SpinControl_Push(s);
}

static void SpinControl_Free(menuSpinControl_t *s)
{
    int i;

    Z_Free(s->generic.name);
    Z_Free(s->generic.name_ru);
    Z_Free(s->generic.status);
    Z_Free(s->generic.status_ru);
    for (i = 0; i < s->numItems; i++) {
        Z_Free(s->itemnames[i]);
        if (s->itemnames_ru) Z_Free(s->itemnames_ru[i]);
    }
    Z_Free(s->itemnames);
    Z_Free(s->itemnames_ru);
    Z_Free(s);
}


/*
=================
SpinControl_Init
=================
*/
void SpinControl_Init(menuSpinControl_t *s)
{
    char **n;
    int    maxLength, length;

    s->generic.uiFlags &= ~(UI_LEFT | UI_RIGHT);

    s->generic.rect.x = s->generic.x + LCOLUMN_OFFSET;
    s->generic.rect.y = s->generic.y;

    UI_StringDimensions(&s->generic.rect,
                        s->generic.uiFlags | UI_RIGHT, Menu_ResolveName(&s->generic));

    /* Q2PRO-X 2026-04-26: count items first, then measure max cell-
     * width via Spin_ResolveItemName(s, i) so RU labels (variable
     * UTF-8 byte length) get correct visual width.  Live-switch
     * reflow re-runs Init when cl_menu_utf8_ru changes. */
    maxLength = 0;
    s->numItems = 0;
    n = s->itemnames;
    while (*n) { s->numItems++; n++; }
    for (int i = 0; i < s->numItems; i++) {
        const char *label = Spin_ResolveItemName(s, i);
        length = label ? UI_Utf8Cells(label) : 0;
        if (maxLength < length) maxLength = length;
    }

    s->generic.rect.width += (RCOLUMN_OFFSET - LCOLUMN_OFFSET) +
                             maxLength * CONCHAR_WIDTH;
}

/*
=================
SpinControl_DoEnter
=================
*/
menuSound_t Menu_SetChoiceValue(menuSpinControl_t *s, int index)
{
    if (index < 0 || index >= s->numItems)
        return QMS_BEEP;
    s->curvalue = index;
    SpinControl_ApplyLive(s);

    if (s->generic.change) {
        s->generic.change(&s->generic);
    }

    return QMS_MOVE;
}

static int SpinControl_DoEnter(menuSpinControl_t *s)
{
    // A summary row opens its editor after the normal hit test and focus change.
    if (s->generic.activate)
        return s->generic.activate(&s->generic);
    int next = s->curvalue + 1;
    return Menu_SetChoiceValue(s, next >= s->numItems ? 0 : next);
}

bool Menu_HasChoices(menuCommon_t *item)
{
    if (!item || !UI_IsItemSelectable(item)) return false;
    switch (item->type) {
    case MTYPE_ACTION:
        return ((menuAction_t *)item)->choice != ACTION_CHOICE_NONE && Menu_SoundItemAvailable(item);
    case MTYPE_SPINCONTROL: case MTYPE_BITFIELD: case MTYPE_PAIRS:
    case MTYPE_VALUES: case MTYPE_STRINGS: case MTYPE_TOGGLE:
        return !item->activate && ((menuSpinControl_t *)item)->numItems > 0 && Menu_SoundItemAvailable(item);
    default: break;
    }
    return false;
}

/*
=================
SpinControl_DoSlide
=================
*/
static int SpinControl_DoSlide(menuSpinControl_t *s, int dir)
{
    if (s->generic.activate)
        return QMS_NOTHANDLED;
    if (!s->numItems)
        return QMS_BEEP;

    int next = s->curvalue + dir;
    if (next < 0) next = s->numItems - 1;
    if (next >= s->numItems) next = 0;
    return Menu_SetChoiceValue(s, next);
}

/*
=================
SpinControl_Draw
=================
*/
static void SpinControl_Draw(menuSpinControl_t *s)
{
    const char *name;

    Menu_DrawStyledText(&s->generic, s->generic.x + LCOLUMN_OFFSET, s->generic.y,
                    s->generic.uiFlags | UI_RIGHT | UI_ALTCOLOR, Menu_ResolveName(&s->generic));

    UI_DrawQ2proxBadge(s->generic.x, s->generic.y, 0,
                       s->generic.flags, Menu_ResolveName(&s->generic), true,
                       s->cvar, 0);

    if (s->generic.flags & QMF_HASFOCUS) {
        /* Q2PRO-X 2026-04-28 modern visual: suppress blinking '13'
         * diamond when modern; focus strip carries the cue. */
        if (!s_ui_drawing_modern && (uis.realtime >> 8) & 1) {
            UI_DrawChar(s->generic.x + RCOLUMN_OFFSET / 2,
                        s->generic.y + UI_MenuRowCursorYOffset(),
                        s->generic.uiFlags | UI_RIGHT, 13);
        }
    }

    if (s->curvalue < 0 || s->curvalue >= s->numItems)
        name = "???";
    else
        name = Spin_ResolveItemName(s, s->curvalue);
    if (!name) name = "???";

    Menu_DrawStyledText(&s->generic, s->generic.x + RCOLUMN_OFFSET, s->generic.y,
                    s->generic.uiFlags, name);
}

/*
===================================================================

BITFIELD CONTROL

===================================================================
*/

static void BitField_Push(menuSpinControl_t *s)
{
    if (s->cvar->integer & s->mask) {
        s->curvalue = 1 ^ s->negate;
    } else {
        s->curvalue = 0 ^ s->negate;
    }
}

static void BitField_Pop(menuSpinControl_t *s)
{
    int val = s->cvar->integer;

    if (s->curvalue ^ s->negate) {
        val |= s->mask;
    } else {
        val &= ~s->mask;
    }
    Cvar_SetInteger(s->cvar, val, FROM_MENU);
}

static void BitField_Free(menuSpinControl_t *s)
{
    Z_Free(s->generic.name);
    Z_Free(s->generic.name_ru);
    Z_Free(s->generic.status);
    Z_Free(s->generic.status_ru);
    /* Q2PRO-X 2026-04-26: itemnames is the static yes_no_names const
     * for MTYPE_TOGGLE / MTYPE_BITFIELD — never freed.  itemnames_ru,
     * if set via --items-ru, is a fresh allocation that must be
     * walked + freed here. */
    if (s->itemnames_ru) {
        for (int i = 0; i < s->numItems; i++)
            Z_Free(s->itemnames_ru[i]);
        Z_Free(s->itemnames_ru);
    }
    Z_Free(s);
}

/*
===================================================================

PAIRS CONTROL

===================================================================
*/

static void Pairs_Push(menuSpinControl_t *s)
{
    int i;
    /* Original, named colours and Custom can represent the same RGB. Keep
     * the user's selected alias after live apply/reflow, otherwise stepping
     * from Original white to White snaps straight back to Original forever.
     * Compare before refreshing Custom: an external cvar change must still
     * select its new value rather than stay pinned to that dynamic entry. */
    bool keep_choice = s->color_palette && s->curvalue >= 0 &&
        s->curvalue < s->numItems &&
        !Q_stricmp(s->itemvalues[s->curvalue], s->cvar->string);
    if (s->color_palette && s->numItems > 0) {
        int last = s->numItems - 1;
        Z_Free(s->itemvalues[0]);
        s->itemvalues[0] = UI_CopyString(s->cvar->default_string);
        Z_Free(s->itemvalues[last]);
        s->itemvalues[last] = UI_CopyString(s->cvar->string);
    }

    if (keep_choice && !Q_stricmp(s->itemvalues[s->curvalue], s->cvar->string))
        return;

    for (i = 0; i < s->numItems; i++) {
        if (!Q_stricmp(s->itemvalues[i], s->cvar->string)) {
            s->curvalue = i;
            return;
        }
    }

    s->curvalue = -1;
}

static void Pairs_Pop(menuSpinControl_t *s)
{
    if (s->curvalue >= 0 && s->curvalue < s->numItems)
        Cvar_SetByVar(s->cvar, s->itemvalues[s->curvalue], FROM_MENU);
    Pairs_Push(s);
}

static void Pairs_Free(menuSpinControl_t *s)
{
    int i;

    Z_Free(s->generic.name);
    Z_Free(s->generic.name_ru);
    Z_Free(s->generic.status);
    Z_Free(s->generic.status_ru);
    for (i = 0; i < s->numItems; i++) {
        Z_Free(s->itemnames[i]);
        Z_Free(s->itemvalues[i]);
        if (s->itemnames_ru) Z_Free(s->itemnames_ru[i]);
    }
    Z_Free(s->itemnames);
    Z_Free(s->itemvalues);
    Z_Free(s->itemnames_ru);
    Z_Free(s);
}

/*
===================================================================

STRINGS CONTROL

===================================================================
*/

static void Strings_Push(menuSpinControl_t *s)
{
    int i;

    for (i = 0; i < s->numItems; i++) {
        if (!Q_stricmp(s->itemnames[i], s->cvar->string)) {
            s->curvalue = i;
            return;
        }
    }

    s->curvalue = -1;
}

static void Strings_Pop(menuSpinControl_t *s)
{
    if (s->curvalue >= 0 && s->curvalue < s->numItems)
        Cvar_SetByVar(s->cvar, s->itemnames[s->curvalue], FROM_MENU);
}

/*
===================================================================

TOGGLE CONTROL

===================================================================
*/

static void Toggle_Push(menuSpinControl_t *s)
{
    int val = s->cvar->integer;

    if (val == 0 || val == 1)
        s->curvalue = val ^ s->negate;
    else
        s->curvalue = -1;
}

static void Toggle_Pop(menuSpinControl_t *s)
{
    if (s->curvalue == 0 || s->curvalue == 1)
        Cvar_SetInteger(s->cvar, s->curvalue ^ s->negate, FROM_MENU);
    Toggle_Push(s);
}

/*
===================================================================

LIST CONTROL

===================================================================
*/

/*
=================
MenuList_ValidatePrestep
=================
*/
static void MenuList_ValidatePrestep(menuList_t *l)
{
    if (l->prestep > l->numItems - l->maxItems) {
        l->prestep = l->numItems - l->maxItems;
    }
    if (l->prestep < 0) {
        l->prestep = 0;
    }
}

static void MenuList_AdjustPrestep(menuList_t *l)
{
    if (l->numItems > l->maxItems && l->curvalue > 0) {
        if (l->prestep > l->curvalue) {
            l->prestep = l->curvalue;
        } else if (l->prestep < l->curvalue - l->maxItems + 1) {
            l->prestep = l->curvalue - l->maxItems + 1;
        }
    } else {
        l->prestep = 0;
    }
}

/*
=================
MenuList_Init
=================
*/
void MenuList_Init(menuList_t *l)
{
    int        height;
    int        i;

    height = l->generic.height;
    if (l->mlFlags & MLF_HEADER) {
        height -= MLIST_SPACING;
    }

    l->maxItems = height / MLIST_SPACING;

    //clamp(l->curvalue, 0, l->numItems - 1);

    MenuList_ValidatePrestep(l);

    l->generic.rect.x = l->generic.x;
    l->generic.rect.y = l->generic.y;

    l->generic.rect.width = 0;
    for (i = 0; i < l->numcolumns; i++) {
        l->generic.rect.width += l->columns[i].width;
    }

    if (l->mlFlags & MLF_SCROLLBAR) {
        l->generic.rect.width += MLIST_SCROLLBAR_WIDTH;
    }

    l->generic.rect.height = l->generic.height;

    if (l->sortdir && l->sort) {
        l->sort(l);
    }
}

/*
=================
MenuList_SetValue
=================
*/
void MenuList_SetValue(menuList_t *l, int value)
{
    if (value > l->numItems - 1)
        value = l->numItems - 1;
    if (value < 0)
        value = 0;

    if (value != l->curvalue) {
        l->curvalue = value;
        if (l->generic.change) {
            l->generic.change(&l->generic);
        }
    }

    MenuList_AdjustPrestep(l);
}

static menuSound_t MenuList_SetColumn(menuList_t *l, int value)
{
    if (l->sortcol == value) {
        l->sortdir = -l->sortdir;
    } else {
        l->sortcol = value;
        l->sortdir = 1;
    }
    if (l->sort) {
        l->sort(l);
        MenuList_AdjustPrestep(l);
    }
    return QMS_SILENT;
}

// finds a visible column by number, with numeration starting at 1
static menuSound_t MenuList_FindColumn(menuList_t *l, int rel)
{
    int i, j;

    if (!l->sortdir)
        return QMS_NOTHANDLED;

    for (i = 0, j = 0; i < l->numcolumns; i++) {
        if (!l->columns[i].width)
            continue;

        if (++j == rel)
            return MenuList_SetColumn(l, i);
    }

    return QMS_NOTHANDLED;
}

static menuSound_t MenuList_PrevColumn(menuList_t *l)
{
    int col;

    if (!l->sortdir || !l->numcolumns) {
        return QMS_NOTHANDLED;
    }

    col = l->sortcol;
    if (col < 0)
        return MenuList_FindColumn(l, 1);

    do {
        if (col == 0) {
            col = l->numcolumns - 1;
        } else {
            col--;
        }
        if (col == l->sortcol) {
            return QMS_SILENT;
        }
    } while (!l->columns[col].width);

    return MenuList_SetColumn(l, col);
}

static menuSound_t MenuList_NextColumn(menuList_t *l)
{
    int col;

    if (!l->sortdir || !l->numcolumns) {
        return QMS_NOTHANDLED;
    }

    col = l->sortcol;
    if (col < 0)
        return MenuList_FindColumn(l, 1);

    do {
        if (col == l->numcolumns - 1) {
            col = 0;
        } else {
            col++;
        }
        if (col == l->sortcol) {
            return QMS_SILENT;
        }
    } while (!l->columns[col].width);

    return MenuList_SetColumn(l, col);
}

/*
=================
MenuList_Click
=================
*/
static menuSound_t MenuList_Click(menuList_t *l)
{
    int i, j;
    vrect_t rect;

    if (!l->items) {
        return QMS_SILENT;
    }

    // click on scroll bar
    if ((l->mlFlags & MLF_SCROLLBAR) && l->numItems > l->maxItems) {
        int x = l->generic.rect.x + l->generic.rect.width - MLIST_SCROLLBAR_WIDTH;
        int y = l->generic.rect.y + MLIST_SPACING;
        int h = l->generic.height;
        int barHeight, pageHeight, prestepHeight;
        float pageFrac, prestepFrac;

        if (l->mlFlags & MLF_HEADER) {
            y += MLIST_SPACING;
            h -= MLIST_SPACING;
        }

        barHeight = h - MLIST_SPACING * 2;
        pageFrac = (float)l->maxItems / l->numItems;
        prestepFrac = (float)l->prestep / l->numItems;

        pageHeight = Q_rint(barHeight * pageFrac);
        prestepHeight = Q_rint(barHeight * prestepFrac);

        // click above thumb
        rect.x = x;
        rect.y = y;
        rect.width = MLIST_SCROLLBAR_WIDTH;
        rect.height = prestepHeight;
        if (UI_CursorInRect(&rect)) {
            l->prestep -= l->maxItems;
            MenuList_ValidatePrestep(l);
            return QMS_MOVE;
        }

        // click on thumb
        rect.y = y + prestepHeight;
        rect.height = pageHeight;
        if (UI_CursorInRect(&rect)) {
            l->drag_y = uis.mouseCoords[1] - rect.y;
            uis.mouseTracker = &l->generic;
            return QMS_SILENT;
        }

        // click below thumb
        rect.y = y + prestepHeight + pageHeight;
        rect.height = barHeight - prestepHeight - pageHeight;
        if (UI_CursorInRect(&rect)) {
            l->prestep += l->maxItems;
            MenuList_ValidatePrestep(l);
            return QMS_MOVE;
        }

        // click above scrollbar
        rect.y = y - MLIST_SPACING;
        rect.height = MLIST_SPACING;
        if (UI_CursorInRect(&rect)) {
            l->prestep--;
            MenuList_ValidatePrestep(l);
            return QMS_MOVE;
        }

        // click below scrollbar
        rect.y = l->generic.rect.y + l->generic.height - MLIST_SPACING;
        rect.height = MLIST_SPACING;
        if (UI_CursorInRect(&rect)) {
            l->prestep++;
            MenuList_ValidatePrestep(l);
            return QMS_MOVE;
        }
    }

    rect.x = l->generic.rect.x;
    rect.y = l->generic.rect.y;
    rect.width = l->generic.rect.width;
    rect.height = MLIST_SPACING;

    if (l->mlFlags & MLF_SCROLLBAR) {
        rect.width -= MLIST_SCROLLBAR_WIDTH;
    }

    // click on header
    if (l->mlFlags & MLF_HEADER) {
        if (l->sortdir && UI_CursorInRect(&rect)) {
            for (j = 0; j < l->numcolumns; j++) {
                if (!l->columns[j].width) {
                    continue;
                }
                rect.width = l->columns[j].width;
                if (UI_CursorInRect(&rect)) {
                    return MenuList_SetColumn(l, j);
                }
                rect.x += rect.width;
            }
            return QMS_SILENT;
        }
        rect.y += MLIST_SPACING;
    }

    // click on item
    j = min(l->numItems, l->prestep + l->maxItems);
    for (i = l->prestep; i < j; i++) {
        if (UI_CursorInRect(&rect)) {
            if (l->curvalue == i && uis.realtime -
                l->clickTime < DOUBLE_CLICK_DELAY) {
                if (l->generic.activate) {
                    return l->generic.activate(&l->generic);
                }
                return QMS_SILENT;
            }
            l->clickTime = uis.realtime;
            l->curvalue = i;
            if (l->generic.change) {
                return l->generic.change(&l->generic);
            }
            return QMS_SILENT;
        }
        rect.y += MLIST_SPACING;
    }

    return QMS_SILENT;
}

/*
=================
MenuList_Key
=================
*/
static menuSound_t MenuList_Key(menuList_t *l, int key)
{
    //int i;

    if (!l->items) {
        return QMS_NOTHANDLED;
    }

    if (Key_IsDown(K_ALT) && Q_isdigit(key)) {
        return MenuList_FindColumn(l, key - '0');
    }

#if 0
    if (key > 32 && key < 127) {
        if (uis.realtime > l->scratchTime + 1300) {
            l->scratchCount = 0;
            l->scratchTime = uis.realtime;
        }

        if (l->scratchCount >= sizeof(l->scratch) - 1) {
            return QMS_NOTHANDLED;
        }

        l->scratch[l->scratchCount++] = key;
        l->scratch[l->scratchCount] = 0;

        //l->scratchTime = uis.realtime;

        if (!Q_stricmpn(UI_GetColumn((char *)l->items[l->curvalue] + l->extrasize, l->sortcol),
                        l->scratch, l->scratchCount)) {
            return QMS_NOTHANDLED;
        }

        for (i = 0; i < l->numItems; i++) {
            if (!Q_stricmpn(UI_GetColumn((char *)l->items[i] + l->extrasize, l->sortcol), l->scratch, l->scratchCount)) {
                MenuList_SetValue(l, i);
                return QMS_SILENT;
            }
            i++;
        }

        return QMS_NOTHANDLED;
    }

    l->scratchCount = 0;
#endif

    switch (key) {
    case K_LEFTARROW:
    case 'h':
        return MenuList_PrevColumn(l);

    case K_RIGHTARROW:
    case 'l':
        return MenuList_NextColumn(l);

    case K_UPARROW:
    case K_KP_UPARROW:
    case 'k':
        if (l->curvalue < 0) {
            goto home;
        }
        if (l->curvalue > 0) {
            l->curvalue--;
            if (l->generic.change) {
                l->generic.change(&l->generic);
            }
            MenuList_AdjustPrestep(l);
            return QMS_MOVE;
        }
        return QMS_BEEP;

    case K_DOWNARROW:
    case K_KP_DOWNARROW:
    case 'j':
        if (l->curvalue < 0) {
            goto home;
        }
        if (l->curvalue < l->numItems - 1) {
            l->curvalue++;
            if (l->generic.change) {
                l->generic.change(&l->generic);
            }
            MenuList_AdjustPrestep(l);
            return QMS_MOVE;
        }
        return QMS_BEEP;

    case K_HOME:
    case K_KP_HOME:
    home:
        l->prestep = 0;
        l->curvalue = 0;
        if (l->generic.change) {
            l->generic.change(&l->generic);
        }
        return QMS_MOVE;

    case K_END:
    case K_KP_END:
        if (!l->numItems) {
            goto home;
        }
        if (l->numItems > l->maxItems) {
            l->prestep = l->numItems - l->maxItems;
        }
        l->curvalue = l->numItems - 1;
        if (l->generic.change) {
            l->generic.change(&l->generic);
        }
        return QMS_MOVE;

    case K_MWHEELUP:
        if (Key_IsDown(K_CTRL)) {
            l->prestep -= 4;
        } else {
            l->prestep -= 2;
        }
        MenuList_ValidatePrestep(l);
        return QMS_SILENT;

    case K_MWHEELDOWN:
        if (Key_IsDown(K_CTRL)) {
            l->prestep += 4;
        } else {
            l->prestep += 2;
        }
        MenuList_ValidatePrestep(l);
        return QMS_SILENT;

    case K_PGUP:
    case K_KP_PGUP:
        if (l->curvalue < 0) {
            goto home;
        }
        if (l->curvalue > 0) {
            l->curvalue -= l->maxItems - 1;
            if (l->curvalue < 0) {
                l->curvalue = 0;
            }
            if (l->generic.change) {
                l->generic.change(&l->generic);
            }
            MenuList_AdjustPrestep(l);
            return QMS_MOVE;
        }
        return QMS_BEEP;

    case K_PGDN:
    case K_KP_PGDN:
        if (l->curvalue < 0) {
            goto home;
        }
        if (l->curvalue < l->numItems - 1) {
            l->curvalue += l->maxItems - 1;
            if (l->curvalue > l->numItems - 1) {
                l->curvalue = l->numItems - 1;
            }
            if (l->generic.change) {
                l->generic.change(&l->generic);
            }
            MenuList_AdjustPrestep(l);
            return QMS_MOVE;
        }
        return QMS_BEEP;

    case K_MOUSE1:
    //case K_MOUSE2:
    //case K_MOUSE3:
        return MenuList_Click(l);
    }

    return QMS_NOTHANDLED;
}

static menuSound_t MenuList_MouseMove(menuList_t *l)
{
    int y, h, barHeight;

    if (uis.mouseTracker != &l->generic)
        return QMS_NOTHANDLED;

    y = l->generic.y + MLIST_SPACING;
    h = l->generic.height;

    if (l->mlFlags & MLF_HEADER) {
        y += MLIST_SPACING;
        h -= MLIST_SPACING;
    }

    barHeight = h - MLIST_SPACING * 2;
    if (barHeight > 0) {
        l->prestep = (uis.mouseCoords[1] - y - l->drag_y) * l->numItems / barHeight;
        MenuList_ValidatePrestep(l);
    }

    return QMS_SILENT;
}

/*
=================
MenuList_DrawString
=================
*/
static void MenuList_DrawString(int x, int y, int flags,
                                menuListColumn_t *column,
                                const char *string)
{
    clipRect_t rc;

    rc.left = x;
    rc.right = x + column->width - 1;
    rc.top = y + 1;
    rc.bottom = y + CONCHAR_HEIGHT + 1;

    if ((column->uiFlags & UI_CENTER) == UI_CENTER) {
        x += column->width / 2 - 1;
    } else if (column->uiFlags & UI_RIGHT) {
        x += column->width - MLIST_PRESTEP;
    } else {
        x += MLIST_PRESTEP;
    }

    R_SetClipRect(&rc);
    UI_DrawString(x, y + 1, column->uiFlags | flags, string);
    R_SetClipRect(NULL);
}

/*
=================
MenuList_Draw
=================
*/
static void MenuList_Draw(menuList_t *l)
{
    char *s;
    int x, y, xx, yy;
    int i, j, k;
    int width, height;
    float pageFrac, prestepFrac;
    int barHeight;

    x = l->generic.rect.x;
    y = l->generic.rect.y;
    width = l->generic.rect.width;
    height = l->generic.rect.height;

    // draw header
    if (l->mlFlags & MLF_HEADER) {
        xx = x;
        for (j = 0; j < l->numcolumns; j++) {
            int flags = UI_ALTCOLOR;
            uint32_t color = uis.color.normal.u32;

            if (!l->columns[j].width) {
                continue;
            }

            if (l->sortcol == j && l->sortdir) {
                flags = 0;
                if (l->generic.flags & QMF_HASFOCUS) {
                    color = uis.color.active.u32;
                }
            }
            R_DrawFill32(xx, y, l->columns[j].width - 1,
                         MLIST_SPACING - 1, color);

            if (l->columns[j].name) {
                MenuList_DrawString(xx, y, flags,
                                    &l->columns[j], l->columns[j].name);
            }
            xx += l->columns[j].width;
        }
        y += MLIST_SPACING;
        height -= MLIST_SPACING;
    }

    if (l->mlFlags & MLF_SCROLLBAR) {
        barHeight = height - MLIST_SPACING * 2;
        yy = y + MLIST_SPACING;

        // draw scrollbar background
        R_DrawFill32(x + width - MLIST_SCROLLBAR_WIDTH, yy,
                     MLIST_SCROLLBAR_WIDTH - 1, barHeight,
                     uis.color.normal.u32);

        if (l->numItems > l->maxItems) {
            pageFrac = (float)l->maxItems / l->numItems;
            prestepFrac = (float)l->prestep / l->numItems;
        } else {
            pageFrac = 1;
            prestepFrac = 0;
        }

        // draw scrollbar thumb
        R_DrawFill32(x + width - MLIST_SCROLLBAR_WIDTH,
                     yy + Q_rint(barHeight * prestepFrac),
                     MLIST_SCROLLBAR_WIDTH - 1,
                     Q_rint(barHeight * pageFrac),
                     uis.color.selection.u32);
    }

    // draw background
    xx = x;
    for (j = 0; j < l->numcolumns; j++) {
        uint32_t color = uis.color.normal.u32;

        if (!l->columns[j].width) {
            continue;
        }

        if (l->sortcol == j && l->sortdir) {
            if (l->generic.flags & QMF_HASFOCUS) {
                color = uis.color.active.u32;
            }
        }
        R_DrawFill32(xx, y, l->columns[j].width - 1,
                     height, color);

        xx += l->columns[j].width;
    }

    yy = y;
    k = min(l->numItems, l->prestep + l->maxItems);
    for (i = l->prestep; i < k; i++) {
        // draw selection
        if (!(l->generic.flags & QMF_DISABLED) && i == l->curvalue) {
            xx = x;
            for (j = 0; j < l->numcolumns; j++) {
                if (!l->columns[j].width) {
                    continue;
                }
                R_DrawFill32(xx, yy, l->columns[j].width - 1,
                             MLIST_SPACING, uis.color.selection.u32);
                xx += l->columns[j].width;
            }
        }

        // draw contents
        s = (char *)l->items[i] + l->extrasize;
        if (l->mlFlags & MLF_COLOR) {
            R_SetColor(*((uint32_t *)(s - 4)));
        }

        xx = x;
        for (j = 0; j < l->numcolumns; j++) {
            if (!*s) {
                break;
            }

            if (l->columns[j].width) {
                MenuList_DrawString(xx, yy, 0, &l->columns[j], s);
                xx += l->columns[j].width;
            }
            s += strlen(s) + 1;
        }

        yy += MLIST_SPACING;
    }

    if (l->mlFlags & MLF_COLOR) {
        R_SetColor(U32_WHITE);
    }
}

void MenuList_Sort(menuList_t *l, int offset, int (*cmpfunc)(const void *, const void *))
{
    void *n;
    int i;

    if (!l->items)
        return;

    if (offset >= l->numItems)
        return;

    if (l->sortcol < 0 || l->sortcol >= l->numcolumns)
        return;

    if (l->curvalue < 0 || l->curvalue >= l->numItems)
        n = NULL;
    else
        n = l->items[l->curvalue];

    qsort(l->items + offset, l->numItems - offset, sizeof(char *), cmpfunc);

    for (i = 0; i < l->numItems; i++) {
        if (l->items[i] == n) {
            l->curvalue = i;
            break;
        }
    }
}

/*
===================================================================

SLIDER CONTROL

===================================================================
*/

static menuSound_t Slider_DoSlide(menuSlider_t *s, int dir);
static int Slider_GetValueFieldWidth(menuSlider_t *s);

static void Slider_Push(menuSlider_t *s)
{
    s->modified = false;
    s->curvalue = Q_circ_clipf(s->cvar->value, s->minvalue, s->maxvalue);
}

static void Slider_ApplyLive(menuSlider_t *s)
{
    if (s->generic.flags & QMF_LIVEUPDATE) {
        float val = Q_circ_clipf(s->curvalue, s->minvalue, s->maxvalue);
        Cvar_SetValue(s->cvar, val, FROM_MENU);
        if (s->cvar->value != val)
            Slider_Push(s);
        if (s->generic.flags & QMF_REFRESH_ON_CHANGE)
            uis.pendingRefresh = true;
        /* HF1 round 9/10: --refresh-page, as for the spin rows. */
        Menu_RefreshAfterLivePage(&s->generic);
    }
}

static void Slider_Pop(menuSlider_t *s)
{
    if (s->modified) {
        float val = Q_circ_clipf(s->curvalue, s->minvalue, s->maxvalue);
        Cvar_SetValue(s->cvar, val, FROM_MENU);
        if (s->cvar->value != val)
            Slider_Push(s);
    }
}

static void Slider_Free(menuSlider_t *s)
{
    Z_Free(s->generic.name);
    Z_Free(s->generic.name_ru);
    Z_Free(s->generic.status);
    Z_Free(s->generic.status_ru);
    Z_Free(s->valuefmt);
    Z_Free(s->zerolabel);
    Z_Free(s->zerolabel_ru);
    Z_Free(s);
}

static bool Slider_GetExternalPreviewValue(menuSlider_t *s, float *out)
{
    if (!s || !s->cvar || !out)
        return false;

    if (!strcmp(s->cvar->name, "cl_avfx_sun_azimuth")
     || !strcmp(s->cvar->name, "cl_avfx_sun_elevation")) {
        float az, el;
        if (CL_AVFX_GetManualSunHourPreview(&az, &el)) {
            *out = !strcmp(s->cvar->name, "cl_avfx_sun_azimuth") ? az : el;
            return true;
        }
    }

    return false;
}

static void Slider_SyncFromCvarIfIdle(menuSlider_t *s)
{
    if (!s || !s->cvar)
        return;
    if (s->modified)
        return;
    if (uis.mouseTracker == &s->generic)
        return;

    float v;
    if (!Slider_GetExternalPreviewValue(s, &v))
        v = s->cvar->value;
    s->curvalue = Q_circ_clipf(v, s->minvalue, s->maxvalue);
}

static void Slider_Init(menuSlider_t *s)
{
    /* Q2PRO-X 2026-04-26: hitbox uses Jost pixel width when active so
     * the rect tracks the actual rendered label edge.  Slider bar
     * pieces themselves still come from the legacy 8-px atlas via
     * UI_DrawChar 128/129/130/131 — those keep CONCHAR_WIDTH math. */
    const char *resolved = Menu_ResolveName(&s->generic);
    int len = UI_MenuFont_Enabled()
              ? UI_MenuFont_TextWidth(resolved)
              : UI_Utf8Cells(resolved) * CONCHAR_WIDTH;
    int value_chars = Slider_GetValueFieldWidth(s);

    s->generic.rect.x = s->generic.x + LCOLUMN_OFFSET - len;
    s->generic.rect.y = s->generic.y;

    s->generic.rect.width = (RCOLUMN_OFFSET - LCOLUMN_OFFSET) +
                            len + (SLIDER_RANGE + 2) * CONCHAR_WIDTH +
                            value_chars * CONCHAR_WIDTH;
    s->generic.rect.height = CONCHAR_HEIGHT;
}

/* Forward decl — defined later in this file but called from
 * Slider_GetGeom (which precedes the modern dispatcher block where
 * the resolver itself lives).  Same gating function the modern draw
 * path uses, so click/drag and draw geometry are always coherent. */
static bool UI_MenuModernVisualEnabled(void);

/* Unified slider geometry — single source of truth for draw + click +
 * drag.  Modern visual style draws a continuous track with a small
 * rectangular handle; legacy draws four conchar glyphs (128/129/130
 * for the bar, 131 for the thumb).  Both styles now expose the same
 * conceptual numbers so the click/drag handlers don't need to know
 * which style is rendering.
 *
 * pos_zero_x .. pos_zero_x + travel is the path the thumb's left edge
 * walks through as `pos` goes 0 -> 1.  outer_x .. outer_x + outer_w
 * is the full click hit-zone (covers the whole control row).  bar_y /
 * bar_h is the vertical hit-zone — for modern this is the handle
 * rectangle so drag math agrees with what the user sees; for legacy
 * it stays the conchar row height. */
typedef struct {
    int   outer_x, outer_w;
    int   pos_zero_x;
    int   travel;
    int   thumb_w;
    int   bar_y, bar_h;
    int   thumb_x;
    float pos;
} slider_geom_t;

static int s_slider_grab_offset;   /* cursor-to-thumb-left offset captured at drag start */

static void Slider_GetGeom(menuSlider_t *s, slider_geom_t *g)
{
    bool modern   = UI_MenuModernVisualEnabled();
    int  cur_dy   = UI_MenuRowCursorYOffset();
    float range   = s->maxvalue - s->minvalue;
    g->pos = (range > 0) ? Q_clipf((s->curvalue - s->minvalue) / range, 0, 1) : 0.f;

    g->outer_x = s->generic.x + RCOLUMN_OFFSET;
    g->outer_w = (SLIDER_RANGE + 2) * CONCHAR_WIDTH;

    if (modern) {
        /* Q2PRO-X 2026-04-29: modern continuous track.  Handle is a
         * 6x10 rectangle that travels the full bar minus its own
         * width, so pos=0 puts the handle flush left and pos=1 flush
         * right.  bar_y/bar_h match the handle so the drag hit-zone
         * is exactly the visible handle. */
        const int handle_w = 6;
        const int handle_h = 10;
        g->pos_zero_x = g->outer_x;
        g->travel     = g->outer_w - handle_w;
        g->thumb_w    = handle_w;
        g->bar_y      = s->generic.y + cur_dy + (CONCHAR_HEIGHT - handle_h) / 2;
        g->bar_h      = handle_h;
    } else {
        /* Legacy: left endpoint glyph (128) occupies the first cell,
         * SLIDER_RANGE bar segments (129) occupy the next cells, then
         * the right endpoint glyph (130).  The thumb (131) travels
         * across the SLIDER_RANGE-1 cells between the endpoints. */
        g->pos_zero_x = g->outer_x + CONCHAR_WIDTH;
        g->travel     = (SLIDER_RANGE - 1) * CONCHAR_WIDTH;
        g->thumb_w    = CONCHAR_WIDTH;
        g->bar_y      = s->generic.y + cur_dy;
        g->bar_h      = CONCHAR_HEIGHT;
    }
    g->thumb_x = g->pos_zero_x + (int)(g->travel * g->pos);
}

static menuSound_t Slider_Click(menuSlider_t *s)
{
    slider_geom_t g;
    Slider_GetGeom(s, &g);

    /* Click on thumb -> begin drag.  Capture grab offset so the handle
     * follows the cursor smoothly instead of snapping its left edge to
     * the click point on the first frame after pressing. */
    vrect_t rect = { .x = g.thumb_x, .y = g.bar_y,
                     .width = g.thumb_w, .height = g.bar_h };
    if (UI_CursorInRect(&rect)) {
        uis.mouseTracker = &s->generic;
        s_slider_grab_offset = uis.mouseCoords[0] - g.thumb_x;
        return QMS_SILENT;
    }

    /* Click left of thumb -> step left.  Click rect runs from the
     * outer hit-zone start to the thumb's left edge. */
    rect.x      = g.outer_x;
    rect.width  = g.thumb_x - g.outer_x;
    rect.height = g.bar_h;
    if (rect.width > 0 && UI_CursorInRect(&rect))
        return Slider_DoSlide(s, -1);

    /* Click right of thumb -> step right.  From thumb right edge to
     * outer hit-zone end. */
    rect.x      = g.thumb_x + g.thumb_w;
    rect.width  = (g.outer_x + g.outer_w) - rect.x;
    rect.height = g.bar_h;
    if (rect.width > 0 && UI_CursorInRect(&rect))
        return Slider_DoSlide(s, 1);

    /* Click outside slider — let Menu_DefaultKey handle it. */
    return QMS_NOTHANDLED;
}

static menuSound_t Slider_MouseMove(menuSlider_t *s)
{
    if (uis.mouseTracker != &s->generic)
        return QMS_NOTHANDLED;

    slider_geom_t g;
    Slider_GetGeom(s, &g);

    /* Place the thumb so its left edge sits at (cursor_x - grab_offset).
     * Convert that target into pos along the travel range, clamp, and
     * quantize by step.  Same math for legacy and modern paths. */
    int   target_thumb_x = uis.mouseCoords[0] - s_slider_grab_offset;
    float pos = (g.travel > 0)
              ? Q_clipf((float)(target_thumb_x - g.pos_zero_x) / (float)g.travel, 0, 1)
              : 0.f;

    float value = pos * (s->maxvalue - s->minvalue);
    int   steps = Q_rint(value / s->step);

    s->modified = true;
    /* A range need not be an exact multiple of step. Quantization must not
     * display a value above the endpoint while ApplyLive stores a clipped one. */
    s->curvalue = Q_circ_clipf(s->minvalue + steps * s->step,
                              s->minvalue, s->maxvalue);
    Slider_ApplyLive(s);
    return QMS_SILENT;
}

static menuSound_t Slider_Key(menuSlider_t *s, int key)
{
    switch (key) {
    case K_END:
        s->modified = true;
        s->curvalue = s->maxvalue;
        Slider_ApplyLive(s);
        return QMS_MOVE;
    case K_HOME:
        s->modified = true;
        s->curvalue = s->minvalue;
        Slider_ApplyLive(s);
        return QMS_MOVE;
    case K_MOUSE1:
        return Slider_Click(s);
    }

    return QMS_NOTHANDLED;
}


/*
=================
Slider_DoSlide
=================
*/
static menuSound_t Slider_DoSlide(menuSlider_t *s, int dir)
{
    s->modified = true;
    s->curvalue = Q_circ_clipf(s->curvalue + dir * s->step, s->minvalue, s->maxvalue);
    Slider_ApplyLive(s);

    if (s->generic.change) {
        menuSound_t sound = s->generic.change(&s->generic);
        if (sound != QMS_NOTHANDLED) {
            return sound;
        }
    }

    return QMS_SILENT;
}

// Detect if a printf format expects an integer argument (%d, %i, %u, %x).
static bool Slider_IsIntegerFormat(const char *fmt)
{
    if (!fmt) return false;
    for (const char *p = fmt; *p; p++) {
        if (*p == '%') {
            p++;
            if (*p == '%') continue;  // literal %%
            // Skip flags, width, precision.
            while (*p && (*p == '-' || *p == '+' || *p == ' ' || *p == '0' || *p == '#'))
                p++;
            while (*p && *p >= '0' && *p <= '9') p++;
            if (*p == '.') { p++; while (*p && *p >= '0' && *p <= '9') p++; }
            // Check conversion specifier.
            if (*p == 'd' || *p == 'i' || *p == 'u' || *p == 'x' || *p == 'X')
                return true;
            return false;  // first real conversion found
        }
    }
    return false;
}

// Format the current slider value into a display string.
static void Slider_FormatValue(menuSlider_t *s, float val, char *out, size_t size)
{
    if (s && s->cvar && !strcmp(s->cvar->name, "cl_avfx_sun_time")) {
        int total = (int)Q_rint(Q_clipf(val, 0.0f, 24.0f) * 60.0f);
        if (total < 0)
            total = 0;
        if (total > 24 * 60)
            total = 24 * 60;
        Q_snprintf(out, size, "%02d:%02d", total / 60, total % 60);
        return;
    }

    /* --zero-label: a slider whose 0 means "off" says so. */
    if (s->zerolabel && fabsf(val) < 1e-4f) {
        Q_strlcpy(out, CL_MenuRussianDisplayEnabled() && s->zerolabel_ru
                  ? s->zerolabel_ru : s->zerolabel, size);
        return;
    }

    /* Display-only adapter (--display-scale): a 0..2 factor reads as 0..200%.
     * The cvar, the slider range and its step stay in cvar units. */
    if (s->displayscale)
        val *= s->displayscale;

    if (s->valuefmt) {
        // Type-aware: pass int for integer formats, float for float formats.
        if (Slider_IsIntegerFormat(s->valuefmt))
            Q_snprintf(out, size, s->valuefmt, (int)Q_rint(val));
        else
            Q_snprintf(out, size, s->valuefmt, val);
        return;
    }

    // Auto-format: detect integer vs float from step.
    int precision = s->valueprecision;
    if (precision < 0) {
        float step = s->step;
        if (step >= 1.0f && fabsf(val - Q_rint(val)) < 0.01f)
            precision = 0;
        else if (step >= 0.1f)
            precision = 1;
        else
            precision = 2;
    }

    if (precision == 0)
        Q_snprintf(out, size, "%d", (int)Q_rint(val));
    else
        Q_snprintf(out, size, "%.*f", precision, val);
}

// Compute the width in characters needed for the value field.
static int Slider_GetValueFieldWidth(menuSlider_t *s)
{
    if (s->hidevalue)
        return 0;

    char buf[32];
    int max_len = 0;

    // Measure at min, max, and a mid-point (characters, not UTF-8 bytes).
    float samples[] = { s->minvalue, s->maxvalue, (s->minvalue + s->maxvalue) * 0.5f };
    for (int i = 0; i < 3; i++) {
        Slider_FormatValue(s, samples[i], buf, sizeof(buf));
        int len = 0;
        for (const char *p = buf; *p; p++)
            len += ((unsigned char)*p & 0xC0) != 0x80;
        if (len > max_len) max_len = len;
    }

    return max_len + 1;  // +1 for gap
}

/*
=================
Slider_Draw
=================
*/
static void Slider_Draw(menuSlider_t *s)
{
    int     i, flags;

    Slider_SyncFromCvarIfIdle(s);

    flags = s->generic.uiFlags & ~(UI_LEFT | UI_RIGHT);

    /* Vertical centering for legacy 8-px control glyphs (cursor +
     * slider parts) inside the taller Jost row. */
    int cur_dy = UI_MenuRowCursorYOffset();
    if (s->generic.flags & QMF_HASFOCUS) {
        /* Q2PRO-X 2026-04-28 modern visual: suppress blinking '13'
         * diamond when modern; focus strip carries the cue. */
        if (!s_ui_drawing_modern && (uis.realtime >> 8) & 1) {
            UI_DrawChar(s->generic.x + RCOLUMN_OFFSET / 2,
                        s->generic.y + cur_dy,
                        s->generic.uiFlags | UI_RIGHT, 13);
        }
    }

    Menu_DrawStyledText(&s->generic, s->generic.x + LCOLUMN_OFFSET, s->generic.y,
                    flags | UI_RIGHT | UI_ALTCOLOR, Menu_ResolveName(&s->generic));

    UI_DrawQ2proxBadge(s->generic.x, s->generic.y, 0,
                       s->generic.flags, Menu_ResolveName(&s->generic), true,
                       s->cvar, 0);

    /* Q2PRO-X 2026-04-29: draw via the same Slider_GetGeom() helper
     * Slider_Click / Slider_MouseMove use, so what the user sees
     * matches exactly what the click/drag math hits. */
    slider_geom_t g;
    Slider_GetGeom(s, &g);

    if (s_ui_drawing_modern) {
        const bool disabled = (s->generic.flags & QMF_INACTIVE) != 0;
        /* Q2PRO-X 2026-04-28 modern slider: a 4 px track + 6 px
         * handle in place of the conchar 128/129/130/131 glyphs.
         * Track spans the same SLIDER_RANGE+2 cells the legacy
         * track occupies so the value label / hitbox math stays
         * unchanged. */
        const int track_h = 4;
        const int track_y = g.bar_y + (g.bar_h - track_h) / 2;

        /* Track recess. */
        UI_DrawMenuFill32(g.outer_x, track_y, g.outer_w, track_h,
                          MakeColor(10, 14, 22, 220));
        /* Filled portion — grow with pos along the same outer span. */
        int fill_w = (int)(g.outer_w * g.pos);
        if (fill_w > 0) {
            UI_DrawMenuFill32(g.outer_x, track_y, fill_w, track_h,
                              disabled ? uis.color.disabled.u32 : MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(80, 160, 235, 220)));
        }
        /* Track rim. */
        uint32_t rim = disabled ? uis.color.disabled.u32 : MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(80, 130, 190, 200));
        R_DrawFill32(g.outer_x,                  track_y,             g.outer_w, 1,        rim);
        R_DrawFill32(g.outer_x,                  track_y + track_h - 1, g.outer_w, 1,     rim);
        R_DrawFill32(g.outer_x,                  track_y,             1,         track_h, rim);
        R_DrawFill32(g.outer_x + g.outer_w - 1,  track_y,             1,         track_h, rim);

        /* Handle. */
        bool focused = (s->generic.flags & QMF_HASFOCUS) != 0;
        uint32_t hcol = disabled ? uis.color.disabled.u32 : focused ? MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(220, 240, 255, 255))
                                : MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(160, 200, 235, 255));
        R_DrawFill32(g.thumb_x, g.bar_y, g.thumb_w, g.bar_h, hcol);
    } else {
        if (s->generic.flags & QMF_INACTIVE) R_SetColor(uis.color.disabled.u32);
        UI_DrawChar(s->generic.x + RCOLUMN_OFFSET, s->generic.y + cur_dy,
                    flags | UI_LEFT, 128);
        for (i = 0; i < SLIDER_RANGE; i++)
            UI_DrawChar(RCOLUMN_OFFSET + s->generic.x + i * CONCHAR_WIDTH + CONCHAR_WIDTH,
                        s->generic.y + cur_dy, flags | UI_LEFT, 129);
        UI_DrawChar(RCOLUMN_OFFSET + s->generic.x + SLIDER_RANGE * CONCHAR_WIDTH + CONCHAR_WIDTH,
                    s->generic.y + cur_dy, flags | UI_LEFT, 130);
        UI_DrawChar(g.thumb_x, g.bar_y, flags | UI_LEFT, 131);
        if (s->generic.flags & QMF_INACTIVE) R_ClearColor();
    }

    // Draw value label right-aligned in a measured column after the slider bar.
    if (!s->hidevalue) {
        char valbuf[32];
        Slider_FormatValue(s, s->curvalue, valbuf, sizeof(valbuf));
        int value_chars = Slider_GetValueFieldWidth(s);
        int right_edge = RCOLUMN_OFFSET + s->generic.x +
                         (SLIDER_RANGE + 2) * CONCHAR_WIDTH +
                         value_chars * CONCHAR_WIDTH;
        Menu_DrawStyledText(&s->generic, right_edge, s->generic.y, flags | UI_RIGHT, valbuf);
    }
}

/*
===================================================================

SEPARATOR CONTROL

===================================================================
*/

/*
=================
Separator_Init
=================
*/
static void Separator_Init(menuSeparator_t *s)
{
    s->generic.rect.x = s->generic.rect.y = 999999;
    s->generic.rect.width = s->generic.rect.height = -999999;
}

/*
=================
Separator_Draw
=================
*/
static void Separator_Draw(menuSeparator_t *s)
{
    if (s->generic.name) {
        /* Q2PRO-X 2026-05-15 — hide the "(X) = Q2PRO-X feature"
         * legend when the global `cl_q2prox_menu_badges` cvar is OFF.
         * The badges themselves are gated by the same cvar (see
         * UI_DrawQ2proxBadge / MenuModern_HasBadge); the legend
         * should match.  PO bug Bugs/57 2026-05-15 21:29:28.
         * Detection is by literal substring so we don't need a new
         * parser flag — the legend's wording is stable. */
        const char *name = Menu_ResolveName(&s->generic);
        if (name && strstr(name, "(X) = Q2PRO-X feature")) {
            static cvar_t *cl_q2prox_menu_badges;
            if (!cl_q2prox_menu_badges)
                cl_q2prox_menu_badges = Cvar_FindVar("cl_q2prox_menu_badges");
            if (cl_q2prox_menu_badges && !cl_q2prox_menu_badges->integer)
                return;
        }
        if (s->generic.flags & QMF_SECTION_HEADER) {
            int text_w = UI_MenuFont_Enabled()
                       ? UI_MenuFont_TextWidthScale(name, MenuColors_Size(MENU_SIZE_SECTION))
                       : Q_rint(UI_Utf8Cells(name) * CONCHAR_WIDTH * MenuColors_Size(MENU_SIZE_SECTION));
            int row_h = Menu_SectionHeaderBoxHeight();
            /* PO 2026-06-28 — wider section header fill (~1.8x) so the
             * translucent bar spans more of the row, not a short stub. */
            int box_w = text_w + 96;
            if (s->generic.width > 0)
                box_w = s->generic.width;
            else if (box_w < 340)
                box_w = 340;
            int box_x = s->generic.x - box_w / 2;
            int box_y = s->generic.y + Menu_SectionHeaderTopPad();
            int text_y = box_y + 3;

            if (s_ui_drawing_modern) {
                UI_DrawMenuFill32(box_x, box_y, box_w, row_h,
                                  MenuColors_Get(MENU_COLOR_SECTION, MakeColor(38, 70, 105, 175)));
                R_DrawFill32(box_x, box_y, box_w, 1,
                             MenuColors_Get(MENU_COLOR_SECTION, MakeColor(120, 190, 255, 145)));
                R_DrawFill32(box_x, box_y + row_h - 1, box_w, 1,
                             MenuColors_Get(MENU_COLOR_SECTION, MakeColor(20, 38, 58, 180)));
            } else if (MenuColors_Custom(MENU_COLOR_SECTION)) {
                UI_DrawMenuFill32(box_x, box_y, box_w, row_h,
                    MenuColors_Get(MENU_COLOR_SECTION, U32_WHITE));
            } else {
                UI_DrawMenuFill8(box_x, box_y, box_w, row_h, 16);
            }

            R_SetColor((s->generic.flags & QMF_CUSTOM_COLOR)
                       ? s->generic.color.u32
                       : MakeColor(190, 230, 255, 255));
            Menu_DrawStyledText(&s->generic, s->generic.x, text_y,
                                UI_CENTER, name);
            R_ClearColor();
            return;
        }

        /* Q2PRO-X 2026-04-28 modern visual: legends like
         * `blank "Green (X) = Q2PRO-X feature"` are decorative
         * full-row text.  Legacy renderer right-anchored them
         * at item->x; modern style centers them so they line up
         * with the centered action rows above. */
        int flags = s_ui_drawing_modern ? UI_CENTER : UI_RIGHT;
        if (s->generic.flags & QMF_CUSTOM_COLOR)
            R_SetColor(s->generic.color.u32);
        Menu_DrawStyledText(&s->generic, s->generic.x, s->generic.y,
                            flags, name);
        if (s->generic.flags & QMF_CUSTOM_COLOR)
            R_ClearColor();
    }
}

/*
===================================================================

SAVEGAME CONTROL

===================================================================
*/

static void Savegame_Push(menuAction_t *a)
{
    char *info;

    Z_Free(a->generic.name);

    info = SV_GetSaveInfo(a->cmd);
    if (info) {
        a->generic.name = info;
        a->generic.flags &= ~QMF_GRAYED;
    } else {
        a->generic.name = UI_CopyString("<EMPTY>");
        if (a->generic.type == MTYPE_LOADGAME)
            a->generic.flags |= QMF_GRAYED;
    }

    UI_StringDimensions(&a->generic.rect, a->generic.uiFlags, Menu_ResolveName(&a->generic));
}

/*
===================================================================

MISC

===================================================================
*/

/*
=================
Common_DoEnter
=================
*/
static int Common_DoEnter(menuCommon_t *item)
{
    if (item->activate) {
        menuSound_t sound = item->activate(item);
        if (sound != QMS_NOTHANDLED) {
            return sound;
        }
    }

    return QMS_IN;
}


/*
=================
Menu_AddItem
=================
*/
void Menu_AddItem(menuFrameWork_t *menu, void *item)
{
    Q_assert(menu->nitems < MAX_MENU_ITEMS);

    if (!menu->nitems) {
        menu->items = UI_Malloc(MIN_MENU_ITEMS * sizeof(void *));
    } else {
        menu->items = Z_Realloc(menu->items, Q_ALIGN(menu->nitems + 1, MIN_MENU_ITEMS) * sizeof(void *));
    }

    menu->items[menu->nitems++] = item;
    ((menuCommon_t *)item)->parent = menu;
}

static void UI_ClearBounds(int mins[2], int maxs[2])
{
    mins[0] = mins[1] = 9999;
    maxs[0] = maxs[1] = -9999;
}

static void UI_AddRectToBounds(const vrect_t *rc, int mins[2], int maxs[2])
{
    if (mins[0] > rc->x) {
        mins[0] = rc->x;
    } else if (maxs[0] < rc->x + rc->width) {
        maxs[0] = rc->x + rc->width;
    }

    if (mins[1] > rc->y) {
        mins[1] = rc->y;
    } else if (maxs[1] < rc->y + rc->height) {
        maxs[1] = rc->y + rc->height;
    }
}

bool Menu_Q2ProxGameDllActive(void)
{
    cvar_t *game = Cvar_FindVar("game");
    if (!game)
        return false;
    if (game->string[0])
        return false;

    /* Before a map is running, keep baseq2-only setup rows visible so
     * the user can configure them before `newgame` / `map`. Once a map
     * is active, require a local server and the explicit marker exported
     * by our Q2PRO-X game DLL.  The DLL capability does not disappear when
     * deathmatch, coop, or maxclients changes: those modes may make an
     * individual option a no-op, but must not hollow out the menu graph. */
    if (cls.state < ca_loading)
        return true;

    if (!sv_running || sv_running->integer != ss_game)
        return false;
    if (cls.demo.playback)
        return false;
    if (cl.gamedir[0] != 0)
        return false;

    cvar_t *cv = Cvar_FindVar("q2prox_game_dll_active");
    return cv && cv->integer != 0;
}

bool Menu_UpdateVisibility(menuFrameWork_t *menu)
{
    bool changed = false;
    const bool active = Menu_Q2ProxGameDllActive();

    if (!menu)
        return false;

    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *item = (menuCommon_t *)menu->items[i];
        const bool unavailable = !Menu_SoundItemAvailable(item);
        if (unavailable != !!(item->flags & QMF_SOUND_UNAVAILABLE)) {
            if (unavailable)
                item->flags |= QMF_SOUND_UNAVAILABLE;
            else
                item->flags &= ~QMF_SOUND_UNAVAILABLE;
            changed = true;
        }
        if (!(item->flags & (QMF_Q2PROX_GAME_ONLY | QMF_AVFX_ESPORTS_LINK)) && !item->show_if_cvar)
            continue;

        /* `--show-if`: hidden while the cvar holds none of the listed
         * values; the row keeps its value meanwhile. */
        bool want_hidden = (item->flags & QMF_Q2PROX_GAME_ONLY) && !active;
        if (item->flags & QMF_AVFX_ESPORTS_LINK)
            want_hidden = cl_esports_mode == ESPORTS_OFF;
        if (item->show_if_cvar) {
            const int v = item->show_if_cvar->integer;
            const bool match = v >= 0 && v <= 31 && (item->show_if_mask & (1u << v));
            if (item->show_if_grey) {
                /* HF1 `~`: readable but not selectable while inapplicable. */
                const bool is_grey = (item->flags & QMF_GRAYED) != 0;
                if (is_grey == match) {
                    if (match)
                        item->flags &= ~QMF_GRAYED;
                    else
                        item->flags |= QMF_GRAYED;
                    changed = true;
                }
            } else if (!match) {
                want_hidden = true;
            }
        }
        const bool is_hidden = (item->flags & QMF_HIDDEN) != 0;
        if (want_hidden == is_hidden)
            continue;

        if (want_hidden)
            item->flags |= QMF_HIDDEN;
        else
            item->flags &= ~QMF_HIDDEN;
        changed = true;
    }

    return changed;
}

void Menu_Init(menuFrameWork_t *menu)
{
    void *item;
    int i;
    int focus_index = -1;
    vrect_t *rc;

    menu->y1 = 0;
    menu->y2 = uis.height;

    Menu_UpdateVisibility(menu);

    if (!menu->size) {
        menu->size = Menu_Size;
    }
    menu->size(menu);

    for (i = 0; i < menu->nitems; i++) {
        item = menu->items[i];

        if (((menuCommon_t *)item)->flags & QMF_HASFOCUS) {
            if (focus_index < 0) {
                focus_index = i;
            } else {
                ((menuCommon_t *)item)->flags &= ~QMF_HASFOCUS;
            }
        }
        switch (((menuCommon_t *)item)->type) {
        case MTYPE_FIELD:
            Field_Init(item);
            break;
        case MTYPE_SLIDER:
            Slider_Init(item);
            break;
        case MTYPE_LIST:
            MenuList_Init(item);
            break;
        case MTYPE_SPINCONTROL:
        case MTYPE_BITFIELD:
        case MTYPE_PAIRS:
        case MTYPE_VALUES:
        case MTYPE_STRINGS:
        case MTYPE_TOGGLE:
            SpinControl_Init(item);
            break;
        case MTYPE_ACTION:
        case MTYPE_SAVEGAME:
        case MTYPE_LOADGAME:
            Action_Init(item);
            break;
        case MTYPE_SEPARATOR:
            Separator_Init(item);
            break;
        case MTYPE_STATIC:
            Static_Init(item);
            break;
        case MTYPE_KEYBIND:
            Keybind_Init(item);
            break;
        case MTYPE_BITMAP:
            Bitmap_Init(item);
            break;
        default:
            Q_assert(!"unknown item type");
        }
        menuCommon_t *row = item;
        if (row->type != MTYPE_BITMAP && row->type != MTYPE_LIST &&
            row->rect.width > 0 && row->rect.height > 0) {
            float scale = max(1.f, Menu_ItemTextScale(row, true));
            int right = row->x + (int)ceilf((row->rect.x + row->rect.width - row->x)*scale);
            row->rect.x = row->x + (int)floorf((row->rect.x-row->x)*scale);
            row->rect.width = right-row->rect.x;
            row->rect.height = max(row->rect.height,(int)ceilf(UI_MenuRowHeight()*scale));
            /* A font's line box may exceed the historical row pitch. The
             * mouse target belongs to this row, never to its neighbour. */
            if (!(row->flags & QMF_SECTION_HEADER))
                row->rect.height = min(row->rect.height, Menu_ItemSpacing(row));
        }
    }

    /* Q2PRO-X 2026-05-20: never let decorative rows receive the
     * initial focus.  Several modern menus intentionally start with
     * `blank` after the title; the old code focused item[0] blindly,
     * so the first open after launch drew an empty highlighted row
     * until the user moved the cursor. */
    if (focus_index >= 0 &&
        !UI_IsItemSelectable((menuCommon_t *)menu->items[focus_index])) {
        ((menuCommon_t *)menu->items[focus_index])->flags &= ~QMF_HASFOCUS;
        focus_index = -1;
    }

    if (focus_index < 0) {
        for (i = 0; i < menu->nitems; i++) {
            item = menu->items[i];
            if (UI_IsItemSelectable((menuCommon_t *)item)) {
                focus_index = i;
                break;
            }
        }
    }

    // set focus to the first selectable item by default
    if (focus_index >= 0) {
        item = menu->items[focus_index];
        if (!(((menuCommon_t *)item)->flags & QMF_HASFOCUS)) {
            ((menuCommon_t *)item)->flags |= QMF_HASFOCUS;
        }
        char *s = Menu_ComposeStatus((menuCommon_t *)item);
        if (s) {
            menu->status = s;
        }
    }

    /* A navigation-only page's --align actions share a left edge, but that
     * edge must not be the middle of the screen. Centre their complete block.
     * Settings columns, explicit/custom layouts and bitmap menus keep their
     * own geometry; centred actions and explanatory headers stay centred. */
    if (menu->size == Menu_Size && !menu->plaque && !menu->logo &&
        !Menu_IsCustomPresetPage(menu, NULL)) {
        bool navigation = true;
        int left = INT_MAX, right = INT_MIN;
        for (i = 0; i < menu->nitems; i++) {
            menuCommon_t *row = menu->items[i];
            if (row->flags & QMF_HIDDEN) continue;
            if (row->type != MTYPE_ACTION && row->type != MTYPE_SEPARATOR && row->type != MTYPE_STATIC)
                navigation = false;
            if (row->type == MTYPE_ACTION && (row->uiFlags & UI_CENTER) != UI_CENTER) {
                left = min(left, row->rect.x); right = max(right, row->rect.x + row->rect.width);
            }
        }
        if (navigation && right > left) {
            int offset = (uis.width - left - right) / 2;
            for (i = 0; i < menu->nitems; i++) {
                menuCommon_t *row = menu->items[i];
                if (!(row->flags & QMF_HIDDEN) && row->type == MTYPE_ACTION &&
                    (row->uiFlags & UI_CENTER) != UI_CENTER) {
                    row->x += offset; row->rect.x += offset;
                }
            }
        }
    }

    /* Include the read-only version preview in panel/autoscale geometry. */
    if (menu->name && !strcmp(menu->name, "g_menu_version_style") && menu->nitems >= 2) {
        const char *text = APPLICATION " " BRAND_VERSION;
        int w = UI_MenuFont_Enabled() ? UI_MenuFont_TextWidth(text) : strlen(text)*CONCHAR_WIDTH;
        menuCommon_t *preview = menu->items[menu->nitems-2];
        preview->rect = (vrect_t){(uis.width-w)/2-3,preview->y-3,w+6,UI_MenuRowHeight()+6};
    }
    Menu_PositionLogoPreview(menu);
    // calc menu bounding box
    UI_ClearBounds(menu->mins, menu->maxs);

    for (i = 0; i < menu->nitems; i++) {
        item = menu->items[i];
        if (((menuCommon_t *)item)->flags & QMF_HIDDEN)
            continue;
        rc = &((menuCommon_t *)item)->rect;

        UI_AddRectToBounds(rc, menu->mins, menu->maxs);
    }

    if (menu->mins[0] == 9999) {
        const int cx = uis.width / 2;
        const int cy = uis.height / 2;
        menu->mins[0] = menu->maxs[0] = cx;
        menu->mins[1] = menu->maxs[1] = cy;
    }

    // expand
    menu->mins[0] -= MENU_SPACING;
    menu->mins[1] -= MENU_SPACING;
    menu->maxs[0] += MENU_SPACING;
    menu->maxs[1] += MENU_SPACING;

    // clamp
    if (menu->mins[0] < 0) menu->mins[0] = 0;
    if (menu->mins[1] < 0) menu->mins[1] = 0;
    if (menu->maxs[0] > uis.width) menu->maxs[0] = uis.width;
    if (menu->maxs[1] > uis.height) menu->maxs[1] = uis.height;
}

static int Menu_CustomPresetActionSlot(const menuAction_t *a, int *out_y_offset)
{
    if (!a || !a->cmd)
        return 0;

    static const struct { const char *command; int role; } commands[] = {
        { "ui_lighting_load_custom ", 0 },
        { "ui_visibility_load_custom ", 0 },
        { "ui_appearance_load_custom ", 0 },
        { "ui_appearance_save_custom ", 1 },
        { "ui_appearance_rename_custom ", 2 },
        { "ui_lighting_save_custom ", 1 },
        { "ui_visibility_save_custom ", 1 },
        { "ui_lighting_rename_custom ", 2 },
        { "ui_visibility_rename_custom ", 2 },
        { "ui_avfx_contact_load_global_custom ", 0 },
        { "ui_avfx_contact_save_global_custom ", 1 },
        { "ui_avfx_contact_rename_global_custom ", 2 },
        { "ui_avfx_load_global_music_custom ", 0 },
        { "ui_avfx_load_music_custom ", 0 },
        { "ui_avfx_load_global_custom ", 0 },
        { "ui_avfx_load_custom ", 0 },
        { "cl_avfx_preset_load_global_custom ", 0 },
        { "cl_avfx_preset_load_custom ", 0 },
        { "ui_avfx_save_global_music_custom ", 1 },
        { "ui_avfx_save_music_custom ", 1 },
        { "ui_avfx_save_global_custom ", 1 },
        { "ui_avfx_save_custom ", 1 },
        { "cl_avfx_preset_save_custom ", 1 },
        { "ui_avfx_rename_global_music_custom ", 2 },
        { "ui_avfx_rename_music_custom ", 2 },
        { "ui_avfx_rename_global_custom ", 2 },
        { "ui_avfx_rename_custom ", 2 },
    };
    for (size_t i = 0; i < q_countof(commands); i++) {
        const char *p = strstr(a->cmd, commands[i].command);
        if (!p)
            continue;
        if (out_y_offset)
            *out_y_offset = Menu_SectionHeaderHeight() +
                            commands[i].role * Menu_RowPitch();
        return atoi(p + strlen(commands[i].command));
    }

    return 0;
}

static int Menu_CustomPresetItemSlot(const menuCommon_t *item, int *out_y_offset)
{
    int slot = 0;

    if (!item)
        return 0;

    if (item->type == MTYPE_FIELD &&
        (item->flags & QMF_AVFX_CUSTOM_PRESET_NAME)) {
        if (out_y_offset)
            *out_y_offset = 0;
        slot = item->id;
    } else if (item->type == MTYPE_ACTION) {
        slot = Menu_CustomPresetActionSlot((const menuAction_t *)item,
                                           out_y_offset);
    }

    return (slot >= 1 && slot <= AVFX_CUSTOM_PRESET_REGULAR_SLOTS) ? slot : 0;
}

static bool Menu_IsLightingPresetPage(const menuFrameWork_t *menu)
{
    return menu && menu->name && (!strcmp(menu->name, "q2prox_lighting_presets") ||
           !strcmp(menu->name, "q2prox_visibility_presets") || !strcmp(menu->name,"g_appearance_custom"));
}

static bool Menu_IsCustomPresetPage(const menuFrameWork_t *menu,
                                    bool *out_musical)
{
    if (!menu || !menu->name)
        return false;
    const bool musical = !strcmp(menu->name, "q2prox_avfx_presets_music_custom") ||
                         !strcmp(menu->name, "q2prox_avfx_presets_music_custom_global");
    /* R51 (PO 2026-08-29): the Player Contact global slots use the same
     * two-column, six-row layout as the regular custom presets - the page
     * was missing from this list, so it fell back to one long column. */
    const bool regular = !strcmp(menu->name, "q2prox_avfx_presets_custom") ||
                         !strcmp(menu->name, "q2prox_avfx_presets_custom_global") ||
                         !strcmp(menu->name, "q2prox_avfx_contact_custom_global");
    if (out_musical)
        *out_musical = musical;
    return regular || musical || Menu_IsLightingPresetPage(menu);
}

static bool Menu_IsModCfgPresetPage(const menuFrameWork_t *menu)
{
    return menu && menu->name &&
          (!strcmp(menu->name, "q2prox_modcfg_baseq2") ||
           !strcmp(menu->name, "q2prox_modcfg_opentdm") ||
           !strcmp(menu->name, "q2prox_modcfg_openffa"));
}

static bool Menu_CustomPresetFocusRect(const menuFrameWork_t *menu,
                                       const menuCommon_t *item,
                                       int *out_x, int *out_w)
{
    if (menu && menu->name && !strcmp(menu->name, "q2prox_player_overrides") && item) {
        *out_w = max(144, min(240, (uis.width - 56) / 4)) - 16;
        *out_x = item->x - *out_w / 2;
        return true;
    }
    if (Menu_IsModCfgPresetPage(menu) && item &&
        item->type == MTYPE_ACTION && item->id >= 1 && item->id <= 8) {
        const int width = min(340, max(220, (uis.width - 72) / 2));
        *out_x = item->x - width / 2;
        *out_w = width;
        return true;
    }
    if (!Menu_IsCustomPresetPage(menu, NULL) ||
        !Menu_CustomPresetItemSlot(item, NULL))
        return false;

    const int col_offset = uis.width >= 640 ? 150 : uis.width / 4;
    const int width = !strcmp(menu->name,"g_appearance_custom") ? min(250,(uis.width-60)/3)-20 : 2*col_offset-24;
    if (width < 1)
        return false;
    *out_x = item->x - width / 2;
    *out_w = width;
    return true;
}

static bool Menu_CustomPresetHeaderOwnsFocus(const menuFrameWork_t *menu,
                                              const menuCommon_t *item)
{
    return Menu_IsCustomPresetPage(menu, NULL) && item &&
           item->type == MTYPE_FIELD &&
           (item->flags & QMF_AVFX_CUSTOM_PRESET_NAME);
}

static bool Menu_SizeCustomPresets(menuFrameWork_t *menu)
{
    bool musical = false;
    if (!Menu_IsCustomPresetPage(menu, &musical))
        return false;

    const bool appearance = !strcmp(menu->name,"g_appearance_custom");
    const bool lighting = Menu_IsLightingPresetPage(menu);
    const int rows = lighting ? 2 : musical ? 3 : 6;
    int prefix_count = 0, prefix_h = 0;
    if (lighting || (menu->nitems && (((menuCommon_t *)menu->items[0])->flags & QMF_AVFX_ESPORTS_LINK))) {
        /* Keep the contextual link or authored presets above the slot grid. */
        while (prefix_count < menu->nitems) {
            menuCommon_t *item = menu->items[prefix_count];
            if (Menu_CustomPresetItemSlot(item, NULL))
                break;
            if (!(item->flags & QMF_HIDDEN))
                prefix_h += Menu_ItemSpacing(item);
            prefix_count++;
        }
    }
    int tail_h = 0;
    if (lighting) {
        for (int i = prefix_count; i < menu->nitems; i++) {
            menuCommon_t *item = menu->items[i];
            if (!(item->flags & QMF_HIDDEN) && !Menu_CustomPresetItemSlot(item, NULL))
                tail_h += Menu_ItemSpacing(item);
        }
    }
    const int block_h = Menu_SectionHeaderHeight() + 3 * Menu_RowPitch();
    int h = prefix_h + rows * block_h + tail_h + 2 * MENU_SPACING;
    if (menu->banner)
        h += GENERIC_SPACING(menu->banner_rc.height);

    if (menu->compact) {
        menu->y1 = (uis.height - h) / 2 - MENU_SPACING - max(0, (int)ceilf(UI_MenuRowHeight()*(MenuColors_Size(MENU_SIZE_TITLE)-1.f)));
        menu->y2 = (uis.height + h) / 2 + MENU_SPACING;
    } else {
        menu->y1 = 0;
        menu->y2 = uis.height;
    }

    const int center_x = uis.width / 2;
    const int col_offset = uis.width >= 640 ? 150 : uis.width / 4;
    const int left_x = center_x - col_offset;
    const int right_x = center_x + col_offset;
    int y = (uis.height - h) / 2;

    if (menu->banner) {
        menu->banner_rc.x = (uis.width - menu->banner_rc.width) / 2;
        menu->banner_rc.y = y;
        y += GENERIC_SPACING(menu->banner_rc.height);
    }

    int prefix_y = y;
    y += prefix_h;
    int tail_y = y + rows * block_h + MENU_SPACING;

    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *item = (menuCommon_t *)menu->items[i];
        if (item->flags & QMF_HIDDEN)
            continue;

        if (i < prefix_count) {
            item->x = center_x;
            item->y = prefix_y;
            prefix_y += Menu_ItemSpacing(item);
            continue;
        }

        int y_offset = 0;
        int slot = Menu_CustomPresetItemSlot(item, &y_offset);
        if (slot) {
            const int row = appearance ? (slot-1)/3 : lighting ? (slot - 1) / 2 : (slot - 1) % rows;
            const int col = appearance ? (slot-1)%3 : lighting ? (slot - 1) % 2 : (slot - 1) / rows;
            item->x = appearance ? center_x+(col-1)*min(250,(uis.width-60)/3) : col ? right_x : left_x;
            item->y = y + row * block_h + y_offset;
            if (item->type == MTYPE_FIELD &&
                (item->flags & QMF_AVFX_CUSTOM_PRESET_NAME)) {
                /* Keep the two title bars visibly separate.  The previous
                 * fixed 340px minimum overlapped columns whose centres are
                 * 300px apart, visually merging both slots into one row. */
                item->width = 2 * col_offset - 24;
                item->rect.x = item->x - item->width / 2;
                item->rect.y = item->y + Menu_SectionHeaderTopPad();
                item->rect.width = item->width;
                item->rect.height = Menu_SectionHeaderBoxHeight();
            }
            continue;
        }

        item->x = center_x;
        item->y = tail_y;
        tail_y += Menu_ItemSpacing(item);
    }

    return true;
}

static menuSound_t Menu_CustomPresetMoveColumn(menuFrameWork_t *menu, int dir)
{
    if(menu && menu->name && !strcmp(menu->name,"g_appearance_custom")) {
        menuCommon_t *current=Menu_ItemAtCursor(menu);int offset=0;
        int slot=Menu_CustomPresetItemSlot(current,&offset);
        if(!slot)return QMS_NOTHANDLED;
        int column=(slot-1)%3;
        if(column+dir<0 || column+dir>2)return QMS_SILENT;
        for(int i=0;i<menu->nitems;i++) {
            int y=0;menuCommon_t *candidate=menu->items[i];
            if(Menu_CustomPresetItemSlot(candidate,&y)==slot+dir && y==offset) {Menu_SetFocus(candidate);return QMS_MOVE;}
        }
        return QMS_SILENT;
    }

    if (Menu_IsModCfgPresetPage(menu) && (dir == -1 || dir == 1)) {
        menuCommon_t *current = Menu_ItemAtCursor(menu);
        if (!current || current->type != MTYPE_ACTION ||
            current->id < 1 || current->id > 8)
            return QMS_NOTHANDLED;
        if ((dir < 0 && current->id <= 4) ||
            (dir > 0 && current->id > 4))
            return QMS_SILENT;
        const int target = current->id + dir * 4;
        for (int i = 0; i < menu->nitems; i++) {
            menuCommon_t *candidate = menu->items[i];
            if (candidate && candidate->id == target &&
                UI_IsItemSelectable(candidate)) {
                Menu_SetFocus(candidate);
                return QMS_MOVE;
            }
        }
        return QMS_BEEP;
    }

    bool musical = false;
    if (!Menu_IsCustomPresetPage(menu, &musical) ||
        (dir != -1 && dir != 1))
        return QMS_NOTHANDLED;

    menuCommon_t *current = Menu_ItemAtCursor(menu);
    int role = 0;
    int slot = Menu_CustomPresetItemSlot(current, &role);
    if (!slot)
        return QMS_NOTHANDLED;

    const bool lighting = Menu_IsLightingPresetPage(menu);
    const int rows = lighting ? 2 : musical ? 3 : 6;
    if (lighting ? ((slot - 1) % 2 == (dir < 0 ? 0 : 1))
                 : ((dir < 0 && slot <= rows) || (dir > 0 && slot > rows)))
        return QMS_SILENT;

    int target_slot = slot + dir * rows;
    if (lighting)
        target_slot = slot + dir;
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *candidate = (menuCommon_t *)menu->items[i];
        int candidate_role = 0;
        if (Menu_CustomPresetItemSlot(candidate, &candidate_role) == target_slot &&
            candidate_role == role && UI_IsItemSelectable(candidate)) {
            Menu_SetFocus(candidate);
            return QMS_MOVE;
        }
    }

    return QMS_BEEP;
}

static menuSound_t Menu_LightingPresetMoveVertical(menuFrameWork_t *menu, int dir)
{
    if (!Menu_IsLightingPresetPage(menu))
        return QMS_NOTHANDLED;
    menuCommon_t *current = Menu_ItemAtCursor(menu);
    if (!Menu_CustomPresetItemSlot(current, NULL))
        return QMS_NOTHANDLED;

    menuCommon_t *best = NULL, *wrap = NULL;
    int distance = INT_MAX;
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *candidate = menu->items[i];
        if (!UI_IsItemSelectable(candidate))
            continue;
        /* Stay in the current slot column; full-width actions above and
         * below the grid join the same vertical navigation sequence. */
        if (Menu_CustomPresetItemSlot(candidate, NULL) && candidate->x != current->x)
            continue;
        int delta = dir * (candidate->y - current->y);
        if (delta > 0 && delta < distance) {
            best = candidate;
            distance = delta;
        }
        if (!wrap || (dir < 0 ? candidate->y > wrap->y : candidate->y < wrap->y))
            wrap = candidate;
    }
    if (!best)
        best = wrap;
    if (!best)
        return QMS_SILENT;
    Menu_SetFocus(best);
    return QMS_MOVE;
}

static menuSound_t Menu_ModCfgMoveVertical(menuFrameWork_t *menu, int dir)
{
    menuCommon_t *current;
    int first, row, target;

    if (!Menu_IsModCfgPresetPage(menu) || (dir != -1 && dir != 1))
        return QMS_NOTHANDLED;
    current = Menu_ItemAtCursor(menu);
    if (!current || current->type != MTYPE_ACTION ||
        current->id < 1 || current->id > 8)
        return QMS_NOTHANDLED;
    first = current->id > 4 ? 5 : 1;
    row = current->id - first;
    target = first + (row + dir + 4) % 4;
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *candidate = menu->items[i];
        if (candidate && candidate->id == target &&
            UI_IsItemSelectable(candidate)) {
            Menu_SetFocus(candidate);
            return QMS_MOVE;
        }
    }
    return QMS_BEEP;
}

void Menu_Size(menuFrameWork_t *menu)
{
    menuCommon_t *item;
    int x, y, w, h;
    int i, widest = -1;

    if (Menu_SizeCustomPresets(menu))
        return;

    // count visible items
    for (i = 0, h = 0; i < menu->nitems; i++) {
        item = menu->items[i];
        if (item->flags & QMF_HIDDEN) {
            continue;
        }
        if (item->type == MTYPE_BITMAP) {
            h += GENERIC_SPACING(item->height);
            if (widest < item->width) {
                widest = item->width;
            }
        } else {
            h += Menu_ItemSpacing(item);
        }
    }

    // account for banner
    if (menu->banner) {
        h += GENERIC_SPACING(menu->banner_rc.height);
    }

    // set menu top/bottom
    if (menu->compact) {
        menu->y1 = (uis.height - h) / 2 - MENU_SPACING - max(0, (int)ceilf(UI_MenuRowHeight()*(MenuColors_Size(MENU_SIZE_TITLE)-1.f)));
        if (menu->personal_style)
            menu->y1 = (uis.height - h) / 2 - max(MENU_SPACING, UI_MenuRowHeight()) - 8;
        menu->y2 = (uis.height + h) / 2 + MENU_SPACING;
    } else {
        menu->y1 = 0;
        menu->y2 = uis.height;
    }

    // set menu horizontal base
    if (widest == -1) {
        x = uis.width / 2;
    } else {
        // if menu has bitmaps, it is expected to have plaque and logo
        // align them horizontally to avoid going off screen on small resolution
        w = widest + CURSOR_WIDTH;
        if (menu->plaque_rc.width > menu->logo_rc.width) {
            w += menu->plaque_rc.width;
        } else {
            w += menu->logo_rc.width;
        }
        x = (uis.width + w) / 2 - widest;
    }

    // set menu vertical base
    y = (uis.height - h) / 2;

    // banner is horizontally centered and
    // positioned on top of all menu items
    if (menu->banner) {
        menu->banner_rc.x = (uis.width - menu->banner_rc.width) / 2;
        menu->banner_rc.y = y;
        y += GENERIC_SPACING(menu->banner_rc.height);
    }

    // plaque and logo are vertically centered and
    // positioned to the left of bitmaps and cursor
    h = 0;
    if (menu->plaque) {
        h += menu->plaque_rc.height;
    }
    if (menu->logo) {
        h += menu->logo_rc.height + 5;
    }

    if (menu->plaque) {
        menu->plaque_rc.x = x - CURSOR_WIDTH - menu->plaque_rc.width;
        menu->plaque_rc.y = (uis.height - h) / 2;
    }

    if (menu->logo) {
        menu->logo_rc.x = x - CURSOR_WIDTH - menu->logo_rc.width;
        menu->logo_rc.y = (uis.height + h) / 2 - menu->logo_rc.height;
    }

    // align items
    for (i = 0; i < menu->nitems; i++) {
        item = menu->items[i];
        if (item->flags & QMF_HIDDEN) {
            continue;
        }
        item->x = x;
        item->y = y;
        if (item->type == MTYPE_BITMAP) {
            y += GENERIC_SPACING(item->height);
        } else {
            y += Menu_ItemSpacing(item);
        }
    }

}

menuCommon_t *Menu_ItemAtCursor(menuFrameWork_t *m)
{
    menuCommon_t *item;
    int i;

    for (i = 0; i < m->nitems; i++) {
        item = m->items[i];
        if (item->flags & QMF_HASFOCUS) {
            return item;
        }
    }

    return NULL;
}

void Menu_SetFocus(menuCommon_t *focus)
{
    menuFrameWork_t *menu;
    menuCommon_t *item;
    int i;

    menu = focus->parent;
    if (!menu) {
        return;
    }

    if (focus->flags & QMF_HASFOCUS) {
        /* Q2PRO-X: cursor restore can ask us to focus the item that
         * already carries QMF_HASFOCUS after menu re-init.  Still refresh
         * the status line; otherwise hints can remain from the default row
         * after vid_restart / menu-stack restoration. */
        if (!focus->focus) {
            char *s = Menu_ComposeStatus(focus);
            if (s)
                menu->status = s;
        }
        return;
    }

    for (i = 0; i < menu->nitems; i++) {
        item = (menuCommon_t *)menu->items[i];

        if (item == focus) {
            item->flags |= QMF_HASFOCUS;
            if (item->focus) {
                item->focus(item, true);
            } else {
                char *s = Menu_ComposeStatus(item);
                if (s)
                    menu->status = s;
            }
        } else if (item->flags & QMF_HASFOCUS) {
            if (item->type == MTYPE_FIELD &&
                (item->flags & QMF_AVFX_CUSTOM_PRESET_NAME)) {
                Field_CancelEdit((menuField_t *)item);
            }
            item->flags &= ~QMF_HASFOCUS;
            if (item->focus) {
                item->focus(item, false);
            } else if ((menu->status == item->status ||
                        menu->status == item->status_ru)
                       && menu->status != focus->status
                       && menu->status != focus->status_ru) {
                /* Q2PRO-X 2026-04-27: Menu_ComposeStatus may return
                 * the static composed buffer when a technical hint
                 * is appended.  In that case menu->status doesn't
                 * point at any item's status string and the
                 * comparison falls through cleanly without clearing
                 * — the new focus's iteration will overwrite the
                 * static buffer via Menu_ComposeStatus anyway. */
                menu->status = NULL;
            }
        }
    }

}

/*
=================
Menu_AdjustCursor

This function takes the given menu, the direction, and attempts
to adjust the menu's cursor so that it's at the next available
slot.
=================
*/
menuSound_t Menu_AdjustCursor(menuFrameWork_t *m, int dir)
{
    menuCommon_t *item;
    int cursor, pos;
    int i;

    if (!m->nitems) {
        return QMS_NOTHANDLED;
    }

    pos = 0;
    for (i = 0; i < m->nitems; i++) {
        item = (menuCommon_t *)m->items[i];

        if (item->flags & QMF_HASFOCUS) {
            pos = i;
            break;
        }
    }

    /*
    ** crawl in the direction indicated until we find a valid spot
    */
    cursor = pos;
    if (dir == 1) {
        do {
            cursor++;
            if (cursor >= m->nitems)
                cursor = 0;

            item = (menuCommon_t *)m->items[cursor];
            if (UI_IsItemSelectable(item))
                break;
        } while (cursor != pos);
    } else {
        do {
            cursor--;
            if (cursor < 0)
                cursor = m->nitems - 1;

            item = (menuCommon_t *)m->items[cursor];
            if (UI_IsItemSelectable(item))
                break;
        } while (cursor != pos);
    }

    Menu_SetFocus(item);

    return QMS_MOVE;
}

/* Advance the source pointer past one "word" (run of bytes > 0x20) and
 * return the word's width in display cells (ASCII byte = 1, UTF-8
 * multi-byte sequence = 1). Word boundary match is byte-based (same
 * predicate as the legacy walker) so UTF-8 continuation bytes (>=0x80
 * thus > 0x20) correctly stay inside the word. */
static int menu_status_word_cells(const char **p)
{
    const char *start = *p;
    const char *q = start;
    while ((byte)*q > 32)
        q++;
    *p = q;

    int cells = 0;
    const char *r = start;
    while (r < q) {
        byte b = (byte)*r;
        if (b < 0x80) { r++; cells++; continue; }
        int len;
        if      ((b & 0xE0) == 0xC0) len = 2;
        else if ((b & 0xF0) == 0xE0) len = 3;
        else if ((b & 0xF8) == 0xF0) len = 4;
        else { r++; cells++; continue; }
        if (r + len > q) { r++; cells++; continue; }
        // Assume well-formed continuation bytes here; bad UTF-8 is
        // handled in the renderer with per-byte passthrough.
        r += len;
        cells++;
    }
    return cells;
}

/* Return the number of bytes between `a` and the start of the first
 * display cell that crosses `a + cells`. Used to slice a word-wrapped
 * line by cell count while preserving UTF-8 sequence boundaries. */
static int menu_status_bytes_for_cells(const char *a, int cells)
{
    const char *p = a;
    int taken = 0;
    while (*p && taken < cells) {
        byte b = (byte)*p;
        if (b < 0x80) { p++; taken++; continue; }
        int len;
        if      ((b & 0xE0) == 0xC0) len = 2;
        else if ((b & 0xF0) == 0xE0) len = 3;
        else if ((b & 0xF8) == 0xF0) len = 4;
        else { p++; taken++; continue; }
        p += len;
        taken++;
    }
    return (int)(p - a);
}

static void Menu_DecodeStatusBreaks(char *s)
{
    char *d = s;
    while (*s) {
        if (s[0] == '\\' && s[1] == 'n') {
            *d++ = '\n';
            s += 2;
            continue;
        }
        *d++ = *s++;
    }
    *d = '\0';
}

static void menu_status_advance_after_line(const char **cur, int byte_len)
{
    *cur += byte_len;
    while (**cur == ' ')
        (*cur)++;
    if (**cur == '\n') {
        (*cur)++;
        while (**cur == ' ')
            (*cur)++;
    }
}

/* Q2PRO-X 2026-07-21 (Bugs/94) — one viewport-bounded width authority for the
 * bottom status/hint layout.  The footer text is already centered
 * (Menu_DrawStatusSegmentLines), but wrapping at the full uis.width/CONCHAR_WIDTH
 * let a long RU/EN hint render as a single line spanning the whole ultrawide
 * screen (the PO's 2048x858 near-full-screen panel).  Clamping the wrap column
 * to <=96 legacy cells with safe side margins makes long hints wrap inside a
 * centered column instead.  Shared by the footer height (measurement), the
 * footer draw and the hover tooltip so their wrap math can never diverge; hint
 * text never contributes to the body panel's horizontal bounds. */
#define MENU_STATUS_MAX_CELLS 96
static int Menu_StatusLineWidth(int width)
{
    int avail = width / CONCHAR_WIDTH;
    if (avail > 6)
        avail -= 4;                         /* 2-cell safe margin each side */
    if (avail > MENU_STATUS_MAX_CELLS)
        avail = MENU_STATUS_MAX_CELLS;
    if (avail < 8)
        avail = 8;
    return avail;
}

/* Word-wrap one status segment (no sentinel) into per-line slices.  With
 * `lens == NULL` this is the sizing pass; otherwise it fills an exactly sized
 * array.  There is deliberately no line-count ceiling: width is controlled by
 * wrapping, never by discarding the tail of a hint. */
static int Menu_WrapStatusSegment(const char *seg, int linewidth,
                                  int *lens)
{
    const char *txt = seg;
    int x = 0;
    int count = 0;

    while (*txt) {
        if (*txt == '\n') {
            if (lens)
                lens[count] = x;
            count++;
            x = 0;
            txt++;
            while (*txt == ' ')
                txt++;
            continue;
        }
        if ((byte)*txt <= ' ') {
            txt++;
            if (x < linewidth)
                x++;
            continue;
        }

        const char *word_start = txt;
        int wc = menu_status_word_cells(&txt);

        if (x > 0 && x + wc > linewidth) {
            if (lens)
                lens[count] = x;
            count++;
            x = 0;
            txt = word_start;
            continue;
        }

        x += wc;

        while (*txt == ' ' && x < linewidth) {
            txt++;
            x++;
        }
    }

    if (lens)
        lens[count] = x;
    count++;
    return count;
}

/* Q2PRO-X 2026-07-21 (TZ §5 / M3b) — the single status/hint layout authority.
 *
 * Splits `status` on the technical-hint sentinel, decodes explicit breaks and
 * word-wraps each segment to `linewidth` legacy cells, caching the resulting
 * segment text and per-line cell widths.  The bottom hint band (both its height
 * measurement and its draw) and the floating hover tooltip ALL derive their line
 * geometry from this one call.  Segment storage and line arrays grow to the
 * complete source text, so no renderer path owns a separate truncation boundary.
 * The UI is single-threaded; this reusable workspace avoids per-frame allocation
 * churn while still retaining every byte. */
typedef struct {
    char *user_seg;
    char *tech_seg;
    size_t user_capacity;
    size_t tech_capacity;
    int  *user_lens;
    int  *tech_lens;
    size_t user_lens_capacity;
    size_t tech_lens_capacity;
    int  user_count;
    int  tech_count;
    int  line_h;        /* pixel advance per wrapped line (Jost or legacy)      */
    int  linewidth;     /* wrap column actually used, in legacy cells           */
} menuStatusLayout_t;

static menuStatusLayout_t s_status_layout;

/* The PO requested the hint typography three logical pixels smaller than
 * ordinary menu rows.  Jost is 12 px high, therefore the footer/tooltip uses
 * 9 px.  Legacy conchars are already the renderer's 8 px minimum and retain
 * their native size. */
#define MENU_STATUS_FONT_REDUCTION 3

static float Menu_StatusFontScale(void)
{
    if (!UI_MenuFont_Enabled())
        return 1.0f;
    return (float)(UI_MenuFont_LineHeight() - MENU_STATUS_FONT_REDUCTION) /
           (float)UI_MenuFont_LineHeight();
}

static void Menu_CopyStatusSegment(char **dst, size_t *capacity,
                                   const char *src, size_t len)
{
    Menu_EnsureTextCapacity(dst, capacity, len + 1);
    if (len)
        memcpy(*dst, src, len);
    (*dst)[len] = '\0';
    Menu_DecodeStatusBreaks(*dst);
}

static const menuStatusLayout_t *Menu_ComputeStatusLayout(const char *status,
                                                           int linewidth)
{
    menuStatusLayout_t *out = &s_status_layout;
    out->user_count = 0;
    out->tech_count = 0;
    out->line_h = UI_MenuFont_Enabled()
                ? max(1, UI_MenuFont_LineHeight() - MENU_STATUS_FONT_REDUCTION)
                : CONCHAR_HEIGHT;
    out->linewidth = linewidth;
    Menu_CopyStatusSegment(&out->user_seg, &out->user_capacity, "", 0);
    Menu_CopyStatusSegment(&out->tech_seg, &out->tech_capacity, "", 0);
    if (!status || !status[0])
        return out;

    const char *sep = strchr(status, MENU_TECH_HINT_SENTINEL);
    if (sep) {
        size_t user_len = (size_t)(sep - status);
        Menu_CopyStatusSegment(&out->user_seg, &out->user_capacity,
                               status, user_len);
        Menu_CopyStatusSegment(&out->tech_seg, &out->tech_capacity,
                               sep + 1, strlen(sep + 1));
    } else {
        Menu_CopyStatusSegment(&out->user_seg, &out->user_capacity,
                               status, strlen(status));
    }

    if (out->user_seg[0]) {
        out->user_count = Menu_WrapStatusSegment(out->user_seg, linewidth, NULL);
        if (out->user_lens_capacity < (size_t)out->user_count) {
            out->user_lens = Z_Realloc(out->user_lens,
                                       sizeof(*out->user_lens) * (size_t)out->user_count);
            out->user_lens_capacity = (size_t)out->user_count;
        }
        Menu_WrapStatusSegment(out->user_seg, linewidth, out->user_lens);
    }
    if (out->tech_seg[0]) {
        out->tech_count = Menu_WrapStatusSegment(out->tech_seg, linewidth, NULL);
        if (out->tech_lens_capacity < (size_t)out->tech_count) {
            out->tech_lens = Z_Realloc(out->tech_lens,
                                       sizeof(*out->tech_lens) * (size_t)out->tech_count);
            out->tech_lens_capacity = (size_t)out->tech_count;
        }
        Menu_WrapStatusSegment(out->tech_seg, linewidth, out->tech_lens);
    }
    return out;
}

static char *Menu_StatusLineText(const char *src, int byte_len)
{
    static char *line;
    static size_t capacity;
    Menu_EnsureTextCapacity(&line, &capacity, (size_t)byte_len + 1);
    if (byte_len)
        memcpy(line, src, (size_t)byte_len);
    line[byte_len] = '\0';
    return line;
}

/* Render `count` lines of `seg` starting at `top_y`, advancing each
 * line by `line_h` pixels.  Returns the y-coordinate just below the
 * last rendered line. */
static int Menu_DrawStatusSegmentLines(const char *seg, const int *lens,
                                       int count, int top_y, int line_h)
{
    const char *cur = seg;
    int y = top_y;
    for (int l = 0; l < count; l++) {
        int byte_len = menu_status_bytes_for_cells(cur, lens[l]);
        if (byte_len <= 0) {
            menu_status_advance_after_line(&cur, 0);
            y += line_h;
            continue;
        }

        char *linebuf = Menu_StatusLineText(cur, byte_len);

        int line_w = UI_MenuFont_Enabled()
                     ? UI_MenuFont_TextWidthScale(linebuf, Menu_StatusFontScale())
                     : lens[l] * CONCHAR_WIDTH;
        int px = (uis.width - line_w) / 2;

        UI_DrawMenuTextScale(px, y, 0, linebuf, Menu_StatusFontScale());

        menu_status_advance_after_line(&cur, byte_len);
        y += line_h;
    }
    return y;
}

/* Bottom menu hint / status bar.
 *
 * Q2PRO-X 2026-04-27 — supports a 2-part status with a non-printing
 * sentinel separator (MENU_TECH_HINT_SENTINEL = '\x1F') between the
 * user-friendly localized hint and a technical cvar/command line.
 * The technical part renders below the user hint in a more
 * saturated light-blue so users always see the canonical token even
 * when the RU translation is purely conversational.
 *
 * Word-wraps each segment independently through menu_status_word_cells
 * which handles UTF-8 Russian byte counts as display cells; renders
 * via UI_DrawMenuText so the Jost / legacy dual-font path picks the
 * right glyph table.
 *
 * If menu->status has no sentinel, behaves as the previous single-
 * segment renderer (compat with legacy callers that set status
 * directly without going through Menu_ComposeStatus). */

/* Compute the rendered status footer height for `menu` using the
 * same wrap math Menu_DrawStatus does.  Returns 0 when there is no
 * status to draw.
 *
 * Q2PRO-X 2026-04-28: introduced so MenuModern_BottomReserve can
 * reserve actual current footer height (long RU/EN hints can wrap
 * past two lines) and so the footer anchor and the panel reserve
 * never diverge.  Buffers and the bulk of segmenting still live in
 * Menu_DrawStatus; this helper duplicates only the line-count math. */
static cvar_t *cl_q2prox_menu_bottom_hint;

static bool Menu_BottomHintEnabled(void)
{
    if (!cl_q2prox_menu_bottom_hint)
        cl_q2prox_menu_bottom_hint = Cvar_FindVar("cl_q2prox_menu_bottom_hint");
    return !cl_q2prox_menu_bottom_hint ||
           cl_q2prox_menu_bottom_hint->integer != 0;
}

int Menu_StatusHeightForWidth(const menuFrameWork_t *menu, int width)
{
    if (!Menu_BottomHintEnabled() ||
        !menu || !menu->status || !menu->status[0])
        return 0;

    const menuStatusLayout_t *layout = Menu_ComputeStatusLayout(menu->status,
                                                                Menu_StatusLineWidth(width));
    return (layout->user_count + layout->tech_count) * layout->line_h;
}

static int Menu_StatusHeight(const menuFrameWork_t *menu)
{
    return Menu_StatusHeightForWidth(menu, uis.width);
}

static void Menu_DrawStatus(menuFrameWork_t *menu)
{
    if (!Menu_BottomHintEnabled() || !menu->status)
        return;

    /* One shared layout authority (measure / footer / tooltip cannot diverge). */
    const menuStatusLayout_t *layout = Menu_ComputeStatusLayout(menu->status,
                                                                Menu_StatusLineWidth(uis.width));
    int total_lines = layout->user_count + layout->tech_count;
    if (total_lines == 0)
        return;

    int         line_h     = layout->line_h;
    const char *user_seg   = layout->user_seg;
    const char *tech_seg   = layout->tech_seg;
    const int  *user_lens  = layout->user_lens;
    const int  *tech_lens  = layout->tech_lens;
    int         user_count = layout->user_count;
    int         tech_count = layout->tech_count;

    /* Background fill spans the same vertical range as the rendered
     * text.  Use line_h so the fill height matches the actual text
     * lines under both legacy and Jost menu fonts (Jost line height
     * is typically taller than CONCHAR_HEIGHT — without this the
     * second segment would protrude past the fill on Jost).
     *
     * Q2PRO-X 2026-04-28: anchor to uis.height (bottom of the UI
     * content rect) instead of menu->y2.  For non-compact menus
     * menu->y2 == uis.height already, so this preserves the legacy
     * placement.  For `style --compact` menus (notably the in-game
     * Esc `game` menu in q2pro-x.menu2) menu->y2 is the compact
     * panel's bottom mid-screen, which used to drag the hint band
     * up over the live scene / centred rows.  Clamp top_y to 0 so
     * pathologically short content rects can't push the fill off
     * the top. */
    int fill_h = total_lines * line_h;
    int top_y  = uis.height - fill_h;
    if (top_y < 0) {
        top_y  = 0;
        fill_h = uis.height;
    }
    UI_DrawMenuFill8(0, top_y, uis.width, fill_h, 4);

    /* User-friendly hint: soft light blue (existing 2026-04-26 tint). */
    R_SetColor(MenuColors_Get(MENU_COLOR_HINT, MakeColor(180, 220, 255, 255)));
    if (user_count > 0)
        top_y = Menu_DrawStatusSegmentLines(user_seg, user_lens,
                                             user_count, top_y, line_h);

    /* Technical hint: more saturated light blue, visually separable
     * from the user hint.  Approximately MakeColor(120, 210, 255, 255)
     * per ChatGPT TZ §2.2 recommendation. */
    if (tech_count > 0) {
        R_SetColor(MenuColors_Get(MENU_COLOR_HINT, MakeColor(120, 210, 255, 255)));
        Menu_DrawStatusSegmentLines(tech_seg, tech_lens,
                                     tech_count, top_y, line_h);
    }

    R_ClearColor();
}

/* ============================================================ */
/*  Q2PRO-X 2026-07-03 — floating mouse-hover tooltip           */
/*  (TZ tz_2026-07-03_q2prox_menu_hover_tooltips.md)            */
/*                                                              */
/*  Mouse-hover only: duplicates the bottom hint band near the  */
/*  cursor for the row whose visible LABEL the cursor rests on, */
/*  after a per-user delay.  Never touches keyboard focus /     */
/*  selected row, never mutates menu->status, works in both     */
/*  legacy and modern visual styles.                            */
/* ============================================================ */

static cvar_t *cl_q2prox_menu_hover_hints;
static cvar_t *cl_q2prox_menu_hover_hint_delay;

static bool Menu_HoverHintsEnabled(void)
{
    if (!cl_q2prox_menu_hover_hints)
        cl_q2prox_menu_hover_hints = Cvar_FindVar("cl_q2prox_menu_hover_hints");
    return cl_q2prox_menu_hover_hints && cl_q2prox_menu_hover_hints->integer != 0;
}

static unsigned Menu_HoverHintDelayMs(void)
{
    if (!cl_q2prox_menu_hover_hint_delay)
        cl_q2prox_menu_hover_hint_delay = Cvar_FindVar("cl_q2prox_menu_hover_hint_delay");
    float s = cl_q2prox_menu_hover_hint_delay ? cl_q2prox_menu_hover_hint_delay->value : 1.5f;
    s = Q_clipf(s, 0.1f, 2.0f);
    return (unsigned)(s * 1000.0f + 0.5f);
}

/* Tooltip window BACKGROUND opacity (0 = fully transparent bg, 1 = opaque).
 * Affects only the fill + frame, not the text.  Default 0.8. */
static cvar_t *cl_q2prox_menu_hover_hint_alpha;
static float Menu_HoverHintAlpha(void)
{
    if (!cl_q2prox_menu_hover_hint_alpha)
        cl_q2prox_menu_hover_hint_alpha = Cvar_FindVar("cl_q2prox_menu_hover_hint_alpha");
    float a = cl_q2prox_menu_hover_hint_alpha ? cl_q2prox_menu_hover_hint_alpha->value : 0.8f;
    return Q_clipf(a, 0.0f, 1.0f);
}

/* Approximate visible label/name text rect of a menu item.  item->rect.x is
 * the label's left edge (control Init sets it there before expanding the rect
 * rightward into the value column), so the label spans
 * [rect.x, rect.x + name_width].  Centered/left action rows have rect == text,
 * so this collapses to the full rect.  Rows with no name (separators / section
 * headers) yield no label rect → no tooltip. */
static bool Menu_ItemLabelRect(const menuCommon_t *item, vrect_t *out)
{
    if (!item)
        return false;
    const char *name = Menu_ResolveName(item);
    if (!name || !*name)
        return false;
    int name_w = UI_MenuFont_Enabled() ? UI_MenuFont_TextWidth(name)
                                       : UI_Utf8Cells(name) * CONCHAR_WIDTH;
    if (name_w <= 0)
        return false;
    if (name_w > item->rect.width)
        name_w = item->rect.width;
    out->x = item->rect.x;
    out->y = item->rect.y;
    out->width = name_w;
    out->height = item->rect.height;
    return true;
}

/* Render `count` wrapped lines of `seg` (cell lengths in lens[]) LEFT-aligned
 * at px, top at *py, advancing *py per line.  Same byte-splitting as
 * Menu_DrawStatusSegmentLines but positions freely (into the tooltip box)
 * instead of centering on screen. */
static void Menu_TooltipSegmentLines(const char *seg, const int *lens, int count,
                                     int px, int *py, int line_h)
{
    const char *cur = seg;
    for (int l = 0; l < count; l++) {
        int byte_len = menu_status_bytes_for_cells(cur, lens[l]);
        if (byte_len <= 0) {
            menu_status_advance_after_line(&cur, 0);
            *py += line_h;
            continue;
        }
        char *linebuf = Menu_StatusLineText(cur, byte_len);
        UI_DrawMenuTextScale(px, *py, 0, linebuf, Menu_StatusFontScale());
        menu_status_advance_after_line(&cur, byte_len);
        *py += line_h;
    }
}

/* Widest rendered pixel width over the wrapped lines of `seg`. */
static int Menu_TooltipSegmentMaxWidth(const char *seg, const int *lens, int count)
{
    const char *cur = seg;
    int maxw = 0;
    for (int l = 0; l < count; l++) {
        int byte_len = menu_status_bytes_for_cells(cur, lens[l]);
        if (byte_len <= 0) {
            menu_status_advance_after_line(&cur, 0);
            continue;
        }
        char *linebuf = Menu_StatusLineText(cur, byte_len);
        int w = UI_MenuFont_Enabled()
                                      ? UI_MenuFont_TextWidthScale(
                                            linebuf, Menu_StatusFontScale())
                                      : lens[l] * CONCHAR_WIDTH;
        if (w > maxw) maxw = w;
        menu_status_advance_after_line(&cur, byte_len);
    }
    return maxw;
}

/* Once a tooltip is on screen, "viewing mode" is active: moving to another row's
 * label shows that row's tooltip INSTANTLY (no re-delay).  Viewing mode survives a
 * brief safe grace of MENU_HOVER_GRACE_MS off all labels (hand-jerk between rows,
 * or off-and-back), so accidental micro-moves aren't penalized.  Only after the
 * cursor has been off every label longer than the grace does the delay apply again
 * to the next label. */
#define MENU_HOVER_GRACE_MS 500u

bool UI_HoverHintReady(ui_hover_hint_t *state, uintptr_t key, unsigned now, bool enabled)
{
    if (!enabled) { memset(state, 0, sizeof(*state)); return false; }
    if (!key) {
        state->key = 0;
        if (state->active) {
            if (!state->grace_until) state->grace_until = now + MENU_HOVER_GRACE_MS;
            if ((int)(now - state->grace_until) >= 0) {
                state->active = false;
                state->grace_until = 0;
            }
        }
        return false;
    }
    state->grace_until = 0;
    if (!state->active) {
        if (state->key != key) {
            state->key = key;
            state->since = now;
            return false;
        }
        if (now - state->since < Menu_HoverHintDelayMs()) return false;
        state->active = true;
    }
    state->key = key;
    return true;
}

void UI_DrawHoverHint(ui_hover_hint_t *state, uintptr_t key, const char *text,
                       int width, int height, int mouse_x, int mouse_y, unsigned now)
{
    if (!UI_HoverHintReady(state, key, now, Menu_HoverHintsEnabled()) || !text || !*text)
        return;

    /* Split into user + technical segments on the same sentinel the bottom
     * band uses (never touches the shared static composed[] buffer). */
    int pad_x = 10, pad_y = 8;

    /* Wrap width: min(520, ~66% of content width), as cells for the wrapper. */
    int max_px = 520;
    if (max_px > width * 2 / 3) max_px = width * 2 / 3;
    if (max_px < 160) max_px = 160;
    int max_cells = max_px / CONCHAR_WIDTH;
    /* Q2PRO-X 2026-07-21 (Bugs/94): share the footer's upper cell bound so the
     * hover tooltip and the bottom hint band never wrap wider than each other. */
    if (max_cells > MENU_STATUS_MAX_CELLS) max_cells = MENU_STATUS_MAX_CELLS;
    if (max_cells < 8) max_cells = 8;

    /* Same shared layout authority as the bottom hint band, wrapped to the
     * tooltip's own column so the two can never disagree on line geometry. */
    const menuStatusLayout_t *layout = Menu_ComputeStatusLayout(text, max_cells);
    if (layout->user_count + layout->tech_count == 0)
        return;
    int         line_h     = layout->line_h;
    const char *user_seg   = layout->user_seg;
    const char *tech_seg   = layout->tech_seg;
    const int  *user_lens  = layout->user_lens;
    const int  *tech_lens  = layout->tech_lens;
    int         user_count = layout->user_count;
    int         tech_count = layout->tech_count;

    int text_w = Menu_TooltipSegmentMaxWidth(user_seg, user_lens, user_count);
    int tw2 = Menu_TooltipSegmentMaxWidth(tech_seg, tech_lens, tech_count);
    if (tw2 > text_w) text_w = tw2;

    int box_w = text_w + pad_x * 2;
    int box_h = (user_count + tech_count) * line_h + pad_y * 2;
    if (box_w > width)  box_w = width;
    if (box_h > height) box_h = height;

    /* Position near cursor; flip left/above when it would overflow the rect. */
    int box_x = mouse_x + 18;
    int box_y = mouse_y + 20;
    if (box_x + box_w > width - 4)
        box_x = mouse_x - 18 - box_w;
    if (box_x < 4) box_x = 4;
    if (box_y + box_h > height - 4)
        box_y = mouse_y - 20 - box_h;
    if (box_y < 4) box_y = 4;

    /* BACKGROUND opacity is driven SOLELY by cl_q2prox_menu_hover_hint_alpha
     * (default 0.8): 1 = opaque, 0 = fully transparent (text stays).  Draw via
     * R_DrawFill32 directly, NOT UI_DrawMenuFill32 — the latter multiplies by
     * cl_menu_alpha (the menu "glass" alpha), which capped the tooltip below the
     * user's value so even 1.0 stayed see-through.  Text is drawn at full alpha. */
    float bg_a = Menu_HoverHintAlpha();
    byte  fill_a = (byte)(bg_a * 255.0f + 0.5f);
    byte  brd_a  = (byte)(bg_a * 200.0f + 0.5f);   /* frame fades with the fill */
    R_DrawFill32(box_x, box_y, box_w, box_h, MenuColors_Get(MENU_COLOR_PANEL, MakeColor(12, 16, 22, fill_a)));
    uint32_t border = MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(100, 160, 210, brd_a));
    R_DrawFill32(box_x, box_y, box_w, 1, border);
    R_DrawFill32(box_x, box_y + box_h - 1, box_w, 1, border);
    R_DrawFill32(box_x, box_y, 1, box_h, border);
    R_DrawFill32(box_x + box_w - 1, box_y, 1, box_h, border);

    int tx = box_x + pad_x;
    int ty = box_y + pad_y;
    R_SetColor(MenuColors_Get(MENU_COLOR_HINT, MakeColor(180, 220, 255, 255)));      /* user hint: soft light blue */
    if (user_count > 0)
        Menu_TooltipSegmentLines(user_seg, user_lens, user_count, tx, &ty, line_h);
    if (tech_count > 0) {
        R_SetColor(MenuColors_Get(MENU_COLOR_HINT, MakeColor(120, 210, 255, 255)));  /* tech hint: saturated blue */
        Menu_TooltipSegmentLines(tech_seg, tech_lens, tech_count, tx, &ty, line_h);
    }
    R_ClearColor();
}

static ui_hover_hint_t menu_hover_hint;

static void Menu_DrawHoverTooltip(menuFrameWork_t *menu)
{
    if (!menu) { memset(&menu_hover_hint, 0, sizeof(menu_hover_hint)); return; }
    menuCommon_t *item = NULL;
    vrect_t label;
    if (menu && !menu->keywait && uis.mouseInside && !uis.mouseTracker) {
        item = UI_PersonalHoverItem(menu);
        if (!item) {
            item = Menu_HitTest(menu);
            if (!item || !Menu_ItemLabelRect(item, &label) || !UI_CursorInRect(&label))
                item = NULL;
        }
    }
    static char *tooltip_text;
    static size_t tooltip_capacity;
    char *text = item ? Menu_ComposeStatusDynamic(item, &tooltip_text, &tooltip_capacity) : NULL;
    UI_DrawHoverHint(&menu_hover_hint, (uintptr_t)item, text,
                     uis.width, uis.height, uis.mouseCoords[0], uis.mouseCoords[1], uis.realtime);
}

/*
=================
UI_MenuModernVisualEnabled
=================
Q2PRO-X 2026-04-28: gate for the modern visual layer.  Returns
true when `cl_menu_visual_style` resolves to 1.  Reading the
cvar fresh on every Menu_Draw call keeps the toggle live — no
menu reload, no Menu_Init pass needed to flip rendering style.
*/
static bool UI_MenuModernVisualEnabled(void)
{
    static cvar_t *cl_menu_visual_style;
    if (!cl_menu_visual_style)
        cl_menu_visual_style = Cvar_FindVar("cl_menu_visual_style");
    if (!cl_menu_visual_style)
        return false;
    return cl_menu_visual_style->integer != 0;
}

/* Forward decl — Menu_DrawModern is implemented in later phases.
 * For Phase 2 it forwards to Menu_DrawLegacy so the dispatcher
 * lands without any visual change. */
static void Menu_DrawLegacy(menuFrameWork_t *menu);
static void Menu_DrawModern(menuFrameWork_t *menu);

/*
=================
Menu_Draw

Public entry point.  Routes to the modern Q2PRO-X chrome path or
the legacy text-and-bitmap renderer based on
`cl_menu_visual_style`.  Custom `menu->draw` callbacks (C-built
menus that own their own draw) are NOT routed through here —
they remain authoritative via UI_Draw().  This dispatcher only
covers normal script-graph menus.
=================
*/
/* Appearance controls are live views, not deferred drafts. A theme/console
 * edit can arrive while this page is open or covered by another menu. Pull
 * only this explicitly owned set; leave unrelated/deferred fields alone. */
static void Menu_SyncAppearanceValues(menuFrameWork_t *menu)
{
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *row = menu->items[i];
        if (!(row->flags & QMF_LIVEUPDATE)) continue;
        cvar_t *var;
        if (row->type == MTYPE_SLIDER) var = ((menuSlider_t *)row)->cvar;
        else if (row->type == MTYPE_PAIRS || row->type == MTYPE_TOGGLE)
            var = ((menuSpinControl_t *)row)->cvar;
        else continue;
        if (!var) continue;
        bool owned = UI_MenuFont_OwnsCvar(var) || CustomFont_OwnsCvar(var);
        for (int n = 0; n < MenuColors_SettingCount(); n++)
            if (MenuColors_Setting(n) == var) { owned = true; break; }
        if (!owned) continue;
        if (row->type == MTYPE_SLIDER) {
            if (uis.mouseTracker != row) Slider_Push((menuSlider_t *)row);
        } else if (row->type == MTYPE_TOGGLE) Toggle_Push((menuSpinControl_t *)row);
        else {
            menuSpinControl_t *s = (menuSpinControl_t *)row;
            if (s->curvalue < 0 || s->curvalue >= s->numItems ||
                Q_stricmp(s->itemvalues[s->curvalue], var->string))
                Pairs_Push(s);
        }
    }
}

void Menu_Draw(menuFrameWork_t *menu)
{
    Menu_SyncAppearanceValues(menu);
    if (Menu_UpdateVisibility(menu))
        Menu_Init(menu);

    if (UI_MenuModernVisualEnabled())
        Menu_DrawModern(menu);
    else {
        UI_MenuBookCapturePage(menu);
        Menu_DrawLegacy(menu);
    }
    if (menu->nitems) {
        menuCommon_t *last=menu->items[menu->nitems-1];
        ModUI_DrawPreview(menu->name,uis.width,last->y,uis.fontHandle);
    }
}

/* ============================================================ */
/*  Q2PRO-X 2026-04-28 modern visual layer                      */
/*                                                              */
/*  Working name: "Q2PRO-X Glass Deck".  A translucent dark    */
/*  chrome over the existing menu graph: full-screen wash,     */
/*  central panel based on menu->mins/maxs, top accent rail,   */
/*  prominent focus strip with left rail.                      */
/*                                                              */
/*  The MODERN palette (avoid single-hue purple/blue):         */
/*    panel base : graphite      RGB( 18,  22,  30) @ ~205     */
/*    panel rim  : steel-blue    RGB( 80, 130, 190) @ ~80      */
/*    accent rail: cool cyan     RGB(140, 200, 255) @ 255      */
/*    focus fill : steel-blue    RGB( 60, 110, 180) @ ~70      */
/*    focus rail : cyan          RGB(180, 230, 255) @ 255      */
/*  Decorative fills are multiplied by cl_menu_alpha through   */
/*  UI_DrawMenuFill32; text and accent rails clamp to a        */
/*  readable minimum so they never disappear at low alpha.     */
/* ============================================================ */

/* Modern panel padding around menu->mins/maxs (in HUD-space px).
 *
 * Q2PRO-X 2026-04-28 follow-up: phase 1 shipped with PAD_X=12/PAD_Y=8;
 * PO screenshot showed the Q2PRO-X `(X)` badge spilling past the
 * right rim and the bottom items / legend escaping the panel
 * footprint.  The Q2PRO-X badge does NOT participate in
 * `item->rect` (per the comment on UI_DrawQ2proxBadge), so a
 * full ~32 px badge can fall outside `menu->maxs[0]`.  Bumped
 * padding to cover that gap PLUS extra breathing room on the
 * top so the cyan accent rail doesn't crowd the title row. */
#define MENUMOD_PANEL_PAD_X     40
#define MENUMOD_PANEL_PAD_Y     32
/* Right-side budget for the Q2PRO-X `(X)` feature badge that the
 * draw fn places at item->x + label_w + CONCHAR_WIDTH (so up to
 * ~32 px past the label).  Applied additionally when at least
 * one visible item carries QMF_Q2PROX_BADGE. */
#define MENUMOD_BADGE_BUDGET_X  40
#define MENUMOD_PANEL_RIM        1
#define MENUMOD_TOP_ACCENT_H     2
#define MENUMOD_FOCUS_INSET_X   12

/* Q2PRO-X main menu logo (modern style only) — lazy registered on
 * first Menu_DrawModern call against the `main` menu.  Source PNG
 * is 1167x345 (Q2PRO-X wordmark light); deployed to
 * baseq2/q2pro-x/pics/q2prox_menu_logo.png.  Drawn at a logical
 * 320x96 above menu->mins[1] when the active menu is "main".  If
 * the asset isn't present, falls back to centered text "Q2PRO-X". */
#define MENUMOD_LOGO_NAME    "q2prox_menu_logo"
#define MENUMOD_LOGO_W       320
#define MENUMOD_LOGO_H        96
#define MENUMOD_LOGO_TOP_GAP   8
static qhandle_t s_menumod_logo;
static bool      s_menumod_logo_tried;
static bool      s_menumod_logo_warned;

/* True iff at least one visible item carries the Q2PRO-X feature
 * badge.  Used to widen the panel right edge so the badge doesn't
 * fall outside the rim.
 *
 * Q2PRO-X 2026-05-14 — when `cl_q2prox_menu_badges 0` (default OFF
 * per TZ), badges are not drawn, so the panel doesn't need the
 * extra width either.  Return false in that case so the modern
 * panel stays tighter when the optional badges are off. */
static bool MenuModern_HasBadge(const menuFrameWork_t *menu)
{
    /* Q2PRO-X 2026-05-16 — extended to also consider the optional
     * scope badges `(G)` / `(M)` (TZ
     * `tz_2026-05-16_optional_q2prox_menu_scope_badges.md`).  The
     * modern panel needs right-edge clearance if ANY of the three
     * badge types is enabled AND at least one visible row is
     * eligible for it.  Without this, enabling only `(G)` or `(M)`
     * (with `cl_q2prox_menu_badges 0`) would render the badge but
     * leave the panel too tight on the right.
     *
     * Per-item eligibility goes through `UI_ItemEmitsAnyBadge` to
     * share the exact same gates as `UI_DrawQ2proxBadge`. */
    for (int i = 0; i < menu->nitems; i++) {
        const menuCommon_t *it = menu->items[i];
        if (it->flags & QMF_HIDDEN) continue;
        const cvar_t *bound = UI_ItemBoundCvar(it);
        int scope = UI_ItemExplicitScope(it);
        if (UI_ItemEmitsAnyBadge(it->flags, bound, scope))
            return true;
    }
    return false;
}

/* Q2PRO-X 2026-04-28 follow-up: compute true content bounds from
 * the visible item layout instead of `menu->mins/maxs`.
 *
 * Why not menu->mins/maxs:
 *   1. Separator items (parser `blank` with optional inline label,
 *      e.g. `blank "Green (X) = Q2PRO-X feature"`) are visible but
 *      their `Separator_Init` sets rect to a sentinel
 *      (x=999999, width=-999999) so they do NOT contribute to
 *      mins/maxs.  Result: the bottom legend escaped the panel
 *      AND the autoscale fit-check thought the menu was shorter
 *      than it really is, picking too-big a candidate.
 *   2. Bitmaps with custom positions can land outside the rect
 *      union too.
 *
 * Approach: walk every visible item, use `item->y` directly for
 * vertical bounds (works for separators because their `y` is set
 * even when their rect is sentinel) and `UI_MenuRowHeight()` as
 * the row height assumption.  For horizontal bounds, use
 * `item->rect` when valid; for separators-with-name compute the
 * rendered text width and treat the row as spanning
 * [item->x - text_w, item->x] (UI_RIGHT anchor).
 *
 * Public helper so `UI_Resize` (autoscale) and the panel renderer
 * share one source of truth. */
bool Menu_GetModernContentBounds(const menuFrameWork_t *menu,
                                 int *out_x0, int *out_y0,
                                 int *out_x1, int *out_y1)
{
    if (!menu || menu->nitems <= 0) return false;

    int top = INT_MAX, bot = INT_MIN;
    int left = INT_MAX, right = INT_MIN;

    for (int i = 0; i < menu->nitems; i++) {
        const menuCommon_t *it = menu->items[i];
        if (it->flags & QMF_HIDDEN) continue;

        /* Vertical — every visible item, including labelled
         * separators, has a real `y`. */
        int y0 = it->y;
        int row_h = Menu_ItemSpacing(it);
        int y1 = y0 + row_h;
        if (y0 < top) top = y0;
        if (y1 > bot) bot = y1;

        /* Horizontal — items with a valid rect contribute via
         * the rect.  Separators-with-name draw centered at
         * item->x in modern style (Separator_Draw branches on
         * s_ui_drawing_modern) so the rendered text spans
         * [item->x - text_w/2, item->x + text_w/2]. */
        if (it->rect.width > 0 && it->rect.x < 1000000) {
            int rx0 = it->rect.x;
            int rx1 = it->rect.x + it->rect.width;
            if (rx0 < left)  left  = rx0;
            if (rx1 > right) right = rx1;
        } else if (it->type == MTYPE_SEPARATOR && it->name) {
            const char *name = Menu_ResolveName(it);
            int text_w = name
                ? (UI_MenuFont_Enabled()
                   ? UI_MenuFont_TextWidth(name)
                   : UI_Utf8Cells(name) * CONCHAR_WIDTH)
                : 0;
            if (it->flags & QMF_SECTION_HEADER) {
                /* Must match the wider section fill drawn at the
                 * QMF_SECTION_HEADER branch (text_w + 96, min 340) so the
                 * modern panel encloses the bars instead of letting them
                 * stick out like a grid (PO 2026-06-28). */
                text_w += 96;
                if (text_w < 340)
                    text_w = 340;
                if (it->width > 0)
                    text_w = it->width;
            }
            int rx0 = it->x - text_w / 2;
            int rx1 = it->x + text_w / 2;
            if (rx0 < left)  left  = rx0;
            if (rx1 > right) right = rx1;
        }

        /* Grid strips occupy the cell, not just the label hitbox. Reserve
         * their full width even while a different cell has focus. */
        int focus_x, focus_w;
        if (Menu_CustomPresetFocusRect(menu,it,&focus_x,&focus_w)) {
            left = min(left,focus_x);
            right = max(right,focus_x+focus_w);
        }
    }

    if (top == INT_MAX || bot == INT_MIN) return false;
    if (left == INT_MAX || right == INT_MIN) {
        left  = uis.width * 15 / 100;
        right = uis.width * 85 / 100;
    }

    /* A long title also belongs to the horizontal content envelope.
     * Share this with autoscale instead of clipping it to a narrow panel. */
    const char *title = Menu_ResolveTitle(menu);
    if (title && *title) {
        int width = UI_MenuFont_TextWidthScale(title,MenuColors_Size(MENU_SIZE_TITLE));
        left = min(left,uis.width/2-width/2);
        right = max(right,uis.width/2+(width+1)/2);
    }

    *out_x0 = left;
    *out_y0 = top;
    *out_x1 = right;
    *out_y1 = bot;
    return true;
}

/* Reserve enough vertical space at the bottom of the screen for
 * the menu-hint / status footer.  Used to clamp the panel y1 so
 * the bottom rim doesn't disappear behind the hint band.
 *
 * Q2PRO-X 2026-04-28: matches the actual rendered footer height
 * computed by Menu_StatusHeight(menu), which can wrap past two
 * lines for long RU / EN hints (user segment caps at 8 lines,
 * technical `command:` segment caps at 4 lines).  When the menu
 * has no status, fall back to a small breathing margin so the
 * panel rim still gets a touch of bottom padding. */
static int MenuModern_BottomReserve(const menuFrameWork_t *menu)
{
    int status_h = Menu_StatusHeight(menu);
    return status_h > 0 ? status_h + 8 : 8;
}

static void Menu_PositionLogoPreview(menuFrameWork_t *menu)
{
    int reserve=Menu_LogoPreviewReserve(menu), x0,y0,x1,y1;
    if (!reserve || !Menu_GetModernContentBounds(menu,&x0,&y0,&x1,&y1)) return;
    int bottom=uis.height-Menu_StatusHeightForWidth(menu,uis.width)-24;
    int top=reserve+max(0,(bottom-reserve-(y1-y0))/2);
    int dy=top-y0;
    for (int i=0;i<menu->nitems;i++) {
        menuCommon_t *it=menu->items[i];
        if (it->flags & QMF_HIDDEN) continue;
        it->y+=dy;
        if (it->rect.width>0 && it->rect.height>0) it->rect.y+=dy;
    }
    if (menu->compact) { menu->y1+=dy;menu->y2+=dy; }
    else {
        menu->y1=top-MENU_SPACING-max(0,(int)ceilf(UI_MenuRowHeight()*(MenuColors_Size(MENU_SIZE_TITLE)-1.f)));
        menu->y2=y1+dy+MENU_SPACING;
    }
}

/* Q2PRO-X 2026-04-28 follow-up: panel is centered on uis.width/2.
 * If the items themselves span asymmetrically around the centre
 * (e.g. wider labels on one side, or pairs/spin layouts that
 * straddle item->x with LCOLUMN/RCOLUMN offsets), we use the
 * *maximum* half-width on either side and mirror it so the panel
 * stays visually centered.  Bottom is clamped above the menu
 * hint reserve so the rim stays visible.  PO follow-up:
 *   - "Управление и вид оружия" had asymmetric content → panel
 *     was sliding right; now centered.
 *   - "Конфиг и файлы" had panel running into menu hint at
 *     bottom; now reserved. */
static bool MenuModern_PanelRect(const menuFrameWork_t *menu,
                                 int *out_x, int *out_y,
                                 int *out_w, int *out_h)
{
    int left, top, right, bot;
    if (!Menu_GetModernContentBounds(menu, &left, &top, &right, &bot))
        return false;

    int pad_right_extra = MenuModern_HasBadge(menu)
                        ? MENUMOD_BADGE_BUDGET_X : 0;

    /* Center the panel on uis.width/2.  half_w = max distance
     * from centre over either side, plus padding.  The badge
     * budget extends the right side of the content envelope so
     * the panel still mirrors symmetrically. */
    int cx = uis.width / 2;
    int dist_left  = cx - left;
    int dist_right = (right + pad_right_extra) - cx;
    int half_w = (dist_left > dist_right ? dist_left : dist_right)
               + MENUMOD_PANEL_PAD_X;
    if (half_w < 1) half_w = 1;

    int x0 = cx - half_w;
    int x1 = cx + half_w;
    int y0 = top - MENUMOD_PANEL_PAD_Y;
    y0 = min(y0, UI_MenuSearchTop(menu, top) - 3);
    int y1 = bot + MENUMOD_PANEL_PAD_Y;

    /* Clamp horizontally — panel still allowed to span the full
     * width on tiny resolutions. */
    if (x0 < 0)            x0 = 0;
    if (x1 > uis.width)    x1 = uis.width;

    /* Vertical clamp leaves room for the bottom hint band so
     * the bottom rim never hides behind the status renderer. */
    int bottom_reserve = MenuModern_BottomReserve(menu);
    int y_max = uis.height - bottom_reserve;
    if (y_max < 1) y_max = uis.height;
    if (y0 < 0)            y0 = 0;
    if (y1 > y_max)        y1 = y_max;

    if (x1 <= x0 || y1 <= y0) return false;
    *out_x = x0; *out_y = y0;
    *out_w = x1 - x0; *out_h = y1 - y0;
    return true;
}

bool Menu_PanelRect(const menuFrameWork_t *menu, vrect_t *rect)
{
    return MenuModern_PanelRect(menu, &rect->x, &rect->y, &rect->width, &rect->height);
}

/* Subtle full-screen wash so the live game scene gently recedes
 * behind the menu.  Honours cl_menu_alpha (UI_DrawMenuFill32). */
#include "../music_visualizer.h"

static void MenuModern_DrawBackdrop(menuFrameWork_t *menu)
{
    if (Menu_AlphaPanelOnly() || UI_WeatherBackdrop())
        return;

    /* The in-game root used a transparent script background while its
     * children did not. Use the same full-screen opacity for both; otherwise
     * alpha=1 reveals the world at the root but skips it in the children.
     * Keep the dedicated startup presentation visible behind its main menu. */
    const bool intro = MenuModern_IsMainMenu(menu) && CL_StartupIntro_IsActive();
    UI_DrawMenuFill32(0, 0, uis.width, uis.height,
                      MenuColors_Get(MENU_COLOR_BACKGROUND, MakeColor(8, 10, 14, intro ? 120 : 255)));
    /* Optional banner image: when legacy supplied a full-y1..y2
     * keep-aspect background image, draw it dimmed under the panel
     * so artists' hero images aren't lost. */
    if (menu->image) {
        UI_DrawMenuKeepAspectPic(0, menu->y1, uis.width,
                                 menu->y2 - menu->y1, menu->image);
        UI_DrawMenuFill32(0, menu->y1, uis.width,
                          menu->y2 - menu->y1,
                          MakeColor(0, 0, 0, 96));
    }
}

/* Central panel + top accent rail. */
static void MenuModern_DrawPanel(menuFrameWork_t *menu)
{
    int px, py, pw, ph;
    if (!MenuModern_PanelRect(menu, &px, &py, &pw, &ph)) return;

    /* Body. */
    UI_DrawMenuFill32(px, py, pw, ph,
                      MenuColors_Get(MENU_COLOR_PANEL, MakeColor(18, 22, 30, Menu_AlphaPanelOnly() ? 255 : 205)));
    UI_WeatherPanelLight(px,py,pw,ph);

    /* Rim (1 px on all sides) — translucent steel-blue. */
    UI_DrawMenuFill32(px,           py,           pw,                  MENUMOD_PANEL_RIM, MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(80, 130, 190, 80)));
    UI_DrawMenuFill32(px,           py + ph - 1,  pw,                  MENUMOD_PANEL_RIM, MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(80, 130, 190, 80)));
    UI_DrawMenuFill32(px,           py,           MENUMOD_PANEL_RIM,   ph,                MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(80, 130, 190, 80)));
    UI_DrawMenuFill32(px + pw - 1,  py,           MENUMOD_PANEL_RIM,   ph,                MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(80, 130, 190, 80)));

    /* Top accent rail — bright cyan, NOT alpha-multiplied so it
     * stays visible even at low cl_menu_alpha. */
    R_DrawFill32(px, py, pw, MENUMOD_TOP_ACCENT_H,
                 MenuColors_Get(MENU_COLOR_ACCENT, MakeColor(140, 200, 255, 255)));
}

/* Lazy-load the Q2PRO-X menu logo.  Returns 0 if unavailable;
 * caller must fall back to text. */
static qhandle_t MenuModern_EnsureLogo(void)
{
    if (!s_menumod_logo_tried) {
        s_menumod_logo_tried = true;
        s_menumod_logo = R_RegisterPic(MENUMOD_LOGO_NAME);
        if (!s_menumod_logo && !s_menumod_logo_warned) {
            s_menumod_logo_warned = true;
            Com_WPrintf("Q2PRO-X modern menu: failed to load %s — "
                        "falling back to text wordmark.\n",
                        MENUMOD_LOGO_NAME);
        }
    }
    return s_menumod_logo;
}

/* Q2PRO-X 2026-04-28 review tail: reset the cached refresh handle
 * on UI / refresh restart.  After `vid_restart`, `fs_restart` or a
 * mod switch the refresh image table is destroyed and rebuilt; if
 * `s_menumod_logo_tried` stayed `true`, the next main-menu draw
 * would feed a stale handle into `R_DrawStretchPic` and trip the
 * `IMG_ForHandle` assertion (same crash class previously fixed for
 * ConFont / IFaceFont).  Called from `UI_Init()` next to the Jost
 * font reset.  `s_menumod_logo_warned` is intentionally NOT reset
 * — we want at most one warning per process, not per restart. */
void MenuModern_VidRestart(void)
{
    s_menumod_logo       = 0;
    s_menumod_logo_tried = false;
}

/* Returns true iff this is the top-level `main` menu.  Used to
 * gate Q2PRO-X logo drawing + suppress legacy plaque/logo. */
static bool MenuModern_IsMainMenu(const menuFrameWork_t *menu)
{
    return menu && menu->name && !strcmp(menu->name, "main");
}

/* Draw the Q2PRO-X wordmark in the band above the items panel.
 * Falls back to centered "Q2PRO-X" text when the PNG is missing.
 *
 * Q2PRO-X 2026-04-28 follow-up: the previous version anchored
 * the logo bottom at `menu->mins[1] - GAP`, which placed it
 * INSIDE the panel (panel top is `mins[1] - PAD_Y` so the logo
 * was crossing the cyan top accent rail).  Now anchored above
 * the panel rect proper. */
static void MenuModern_MainLogoRect(menuFrameWork_t *menu,
                                    int *out_x, int *out_y,
                                    int *out_w, int *out_h)
{
    int target_w = MENUMOD_LOGO_W;
    int target_h = MENUMOD_LOGO_H;
    if (Menu_LogoPreviewReserve(menu)) target_h=MENU_LOGO_PREVIEW_HEIGHT;

    int px, py, pw, ph;
    int panel_top;
    if (MenuModern_PanelRect(menu, &px, &py, &pw, &ph))
        panel_top = py;
    else
        panel_top = menu->mins[1] - MENUMOD_PANEL_PAD_Y;

    /* Personal categories can make the main panel taller. Clamping only y
     * used to keep the full-size wordmark over the first actionable rows.
     * Fit the same logo/effect/button rectangle into the available top band. */
    target_h = min(target_h, max(1, panel_top - MENUMOD_LOGO_TOP_GAP - 4));
    target_w = MENUMOD_LOGO_W * target_h / MENUMOD_LOGO_H;
    int anchor_y = panel_top - MENUMOD_LOGO_TOP_GAP - target_h;
    if (anchor_y < 4) anchor_y = 4;
    int anchor_x = (uis.width - target_w) / 2;

    *out_x = anchor_x;
    *out_y = anchor_y;
    *out_w = target_w;
    *out_h = target_h;
}

bool Menu_LogoObstacle(menuFrameWork_t *menu, vrect_t *rect)
{
    if (!MenuModern_IsMainMenu(menu)) return false;
    MenuModern_MainLogoRect(menu, &rect->x, &rect->y, &rect->width, &rect->height);
    Q2PX_MusicButtons_ExtendBounds(rect);
    return true;
}

static float MenuModern_IntroSmoothStep(float x)
{
    x = Q_clipf(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

typedef struct {
    startup_intro_presentation_t presentation;
    bool intro_scene;
    bool persistent_light;
    bool persistent_lightning;
} menu_logo_effect_state_t;

static double   s_menu_logo_effect_clock;
static unsigned s_menu_logo_effect_tick;
static uint64_t s_menu_logo_effect_seed = UINT64_C(0x7132a4f9c56de80b);

static void MenuModern_GetPersistentLogoMasters(bool *light, bool *lightning)
{
    static cvar_t *cl_q2prox_menu_logo_light;
    static cvar_t *cl_q2prox_menu_logo_lightning;

    if (!cl_q2prox_menu_logo_light)
        cl_q2prox_menu_logo_light = Cvar_FindVar("cl_q2prox_menu_logo_light");
    if (!cl_q2prox_menu_logo_lightning)
        cl_q2prox_menu_logo_lightning = Cvar_FindVar("cl_q2prox_menu_logo_lightning");

    *light = cl_q2prox_menu_logo_light &&
             cl_q2prox_menu_logo_light->integer != 0;
    *lightning = cl_q2prox_menu_logo_lightning &&
                 cl_q2prox_menu_logo_lightning->integer != 0;
}

/* One shared state feeds the ordinary logo copies, menu shadows and all raw-GL
 * stages.  A real Intro always owns its accepted timeline.  Its last five tail
 * seconds hand over smoothly to any enabled persistent masters; outside an
 * Intro the synthetic clock carries only animation phase, never scene events. */
static bool MenuModern_GetLogoEffectState(menu_logo_effect_state_t *out)
{
    memset(out, 0, sizeof(*out));
    MenuModern_GetPersistentLogoMasters(&out->persistent_light,
                                        &out->persistent_lightning);
    out->intro_scene = CL_StartupIntro_GetPresentation(&out->presentation);

    if (!out->intro_scene && !out->persistent_light &&
        !out->persistent_lightning)
        return false;

    unsigned now = Sys_Milliseconds();
    if (out->intro_scene) {
        s_menu_logo_effect_clock = out->presentation.visual_seconds;
        s_menu_logo_effect_tick = now;
        if (out->presentation.session_seed)
            s_menu_logo_effect_seed = out->presentation.session_seed;
    } else {
        if (!s_menu_logo_effect_tick) {
            s_menu_logo_effect_clock = now * 0.001;
        } else {
            s_menu_logo_effect_clock +=
                (unsigned)(now - s_menu_logo_effect_tick) * 0.001;
        }
        s_menu_logo_effect_tick = now;
        memset(&out->presentation, 0, sizeof(out->presentation));
        out->presentation.active = true;
        out->presentation.visual_seconds = s_menu_logo_effect_clock;
        out->presentation.duration_seconds = 4096.0;
        out->presentation.presentation_gain = 1.0f;
        out->presentation.tail_seconds = -1.0;
        out->presentation.session_seed = s_menu_logo_effect_seed;
    }
    return true;
}

static bool Menu_GetDisplayedLogoState(const menuFrameWork_t *menu,
                                       menu_logo_effect_state_t *out)
{
    if (!MenuModern_GetLogoEffectState(out)) return false;
    if (Menu_LogoPreviewReserve(menu)) {
        /* Settings previews never replay the Intro or force either master.
         * Keep the shared clock, but admit only the enabled logo effects. */
        if (!out->persistent_light && !out->persistent_lightning) return false;
        out->intro_scene=false;
        out->presentation.tail_seconds=-1;
        out->presentation.presentation_gain=1;
        out->presentation.duration_seconds=4096;
    }
    return true;
}

static float MenuModern_PersistentTakeover(const menu_logo_effect_state_t *state)
{
    if (!state->intro_scene)
        return 1.0f;
    if (state->presentation.tail_seconds < 0.0)
        return 0.0f;
    return MenuModern_IntroSmoothStep(
        ((float)state->presentation.tail_seconds - 3.0f) / 5.0f);
}

static float MenuModern_IntroMainGain(const startup_intro_presentation_t *intro)
{
    if (!intro || intro->tail_seconds >= 0.0)
        return 0.0f;

    float duration = max((float)intro->duration_seconds, 10.0f);
    float fade_start = duration - 10.0f;
    float fade_end = duration - 5.0f;
    return 1.0f - MenuModern_IntroSmoothStep(
        ((float)intro->visual_seconds - fade_start) /
        max(fade_end - fade_start, 0.001f));
}

static float MenuModern_IntroFinaleGain(const startup_intro_presentation_t *intro)
{
    if (!intro)
        return 0.0f;

    if (intro->tail_seconds < 0.0) {
        float duration = max((float)intro->duration_seconds, 10.0f);
        return MenuModern_IntroSmoothStep(
            ((float)intro->visual_seconds - (duration - 5.0f)) / 5.0f);
    }
    if (intro->tail_seconds <= 3.0)
        return 1.0f;
    return 1.0f - MenuModern_IntroSmoothStep(
        ((float)intro->tail_seconds - 3.0f) / 5.0f);
}

static r_menu_logo_colors_t Menu_LogoColors(void)
{
    r_menu_logo_colors_t c = {.custom = MenuColors_Custom(MENU_COLOR_LOGO)};
    MenuColors_RGB(MENU_COLOR_LOGO, c.logo);
    MenuColors_RGB(MENU_COLOR_LOGO_BLOOM, c.bloom);
    MenuColors_RGB(MENU_COLOR_LOGO_LIGHTNING, c.lightning);
    return c;
}

static void Menu_DrawLogoPic(int x, int y, int w, int h, qhandle_t pic,
                              float alpha, menu_color_role_t role)
{
    if (alpha <= 0) return;
    if (!MenuColors_DrawLogo(uis.width, uis.height, x, y, w, h, pic, alpha, role)) {
        R_SetAlpha(alpha);
        R_DrawStretchPic(x, y, w, h, pic);
        R_SetAlpha(1);
    }
}

/* Draw the actual menu wordmark with a continuous Intro pulse.  This layer is
 * intentionally made from ordinary UI draws: it remains visible in built-in
 * screenshots and under every renderer, while the private compositor adds the
 * soft optical bloom and procedural electricity around it. */
static bool MenuModern_DrawIntroLogoPulse(menuFrameWork_t *menu, qhandle_t pic,
                                          int x, int y, int w, int h)
{
    if ((!MenuModern_IsMainMenu(menu) && !Menu_LogoPreviewReserve(menu)) || !pic)
        return false;

    menu_logo_effect_state_t state;
    if (!Menu_GetDisplayedLogoState(menu, &state))
        return false;

    const startup_intro_presentation_t *intro = &state.presentation;
    float t = (float)intro->visual_seconds;
    float seed = (float)(uint32_t)intro->session_seed * (1.0f / 4294967295.0f);
    float slow = 0.5f + 0.5f * sinf(t * 1.54f +
        0.30f * sinf(t * 0.39f + seed * M_PIf));
    float shimmer = 0.5f + 0.5f * sinf(t * 3.07f + seed * 7.0f);
    float pulse = Q_clipf(slow * 0.84f + shimmer * 0.16f, 0.0f, 1.0f);
    pulse = pulse * pulse * (3.0f - 2.0f * pulse);
    float intro_main_gain = state.intro_scene
                          ? MenuModern_IntroMainGain(intro) : 0.0f;
    float finale_gain = state.intro_scene
                      ? MenuModern_IntroFinaleGain(intro) : 0.0f;
    float persistent_takeover = MenuModern_PersistentTakeover(&state);
    float light_gain = max(intro_main_gain,
                           state.persistent_light ? persistent_takeover : 0.0f);
    float effect = max(pulse * light_gain, finale_gain);

    int spread = 4 + Q_rint(effect * 10.0f);
    Menu_DrawLogoPic(x - spread, y - spread, w + spread * 2, h + spread * 2, pic,
        max((0.035f + 0.075f * pulse) * light_gain, 0.18f * finale_gain), MENU_COLOR_LOGO_BLOOM);
    Menu_DrawLogoPic(x - spread / 2, y - spread / 2, w + spread, h + spread, pic,
        max((0.055f + 0.105f * pulse) * light_gain, 0.24f * finale_gain), MENU_COLOR_LOGO_BLOOM);
    Menu_DrawLogoPic(x, y, w, h, pic, UI_MenuAlpha(), MENU_COLOR_LOGO);
    Menu_DrawLogoPic(x, y, w, h, pic,
        max((0.08f + 0.30f * pulse) * light_gain, 0.58f * finale_gain), MENU_COLOR_LOGO_BLOOM);
    return true;
}

static void MenuModern_DrawMainLogo(menuFrameWork_t *menu, qhandle_t known_pic)
{
    int anchor_x, anchor_y, target_w, target_h;
    MenuModern_MainLogoRect(menu, &anchor_x, &anchor_y, &target_w, &target_h);

    qhandle_t pic = known_pic ? known_pic : MenuModern_EnsureLogo();
    if (pic) {
        if (MenuModern_DrawIntroLogoPulse(menu, pic, anchor_x, anchor_y,
                                          target_w, target_h))
            return;
        Menu_DrawLogoPic(anchor_x, anchor_y, target_w, target_h, pic, UI_MenuAlpha(), MENU_COLOR_LOGO);
    } else {
        /* Text fallback — large centered wordmark. */
        UI_DrawMenuText(uis.width / 2,
                        anchor_y + (target_h - CONCHAR_HEIGHT) / 2,
                        UI_CENTER | UI_ALTCOLOR, "Q2PRO-X");
    }
}

/* Intro-only contact shadows for the modern menu geometry.  The procedural
 * compositor supplies the coloured light field; these ordinary UI shapes are
 * the matching occluders, so the panel and controls read as objects lifted
 * above the scene instead of a flat screen tint.  Both passes are strict
 * no-ops after the one-shot Intro finishes. */
static void MenuModern_DrawIntroLightShadow(menuFrameWork_t *menu,
                                            bool control_pass)
{
    if (!MenuModern_IsMainMenu(menu))
        return;

    menu_logo_effect_state_t state;
    if (!MenuModern_GetLogoEffectState(&state))
        return;

    const startup_intro_presentation_t *intro = &state.presentation;
    float intro_main_gain = state.intro_scene
                          ? MenuModern_IntroMainGain(intro) : 0.0f;
    float finale_gain = state.intro_scene
                      ? MenuModern_IntroFinaleGain(intro) : 0.0f;
    float light_gain = max(intro_main_gain,
        state.persistent_light ? MenuModern_PersistentTakeover(&state) : 0.0f);
    if (light_gain <= 0.0f && finale_gain <= 0.0f)
        return;

    float slow = 0.5f + 0.5f * sinf((float)intro->visual_seconds * 1.54f +
        0.30f * sinf((float)intro->visual_seconds * 0.39f));
    float pulse = slow * slow * (3.0f - 2.0f * slow) *
                  light_gain;
    pulse = max(pulse, finale_gain);
    int offset = 2 + Q_rint(pulse * 4.0f);

    int px, py, pw, ph;
    if (!MenuModern_PanelRect(menu, &px, &py, &pw, &ph))
        return;

    if (!control_pass) {
        /* Three displaced silhouettes form a soft shadow whose length follows
         * the overhead logo pulse.  The panel drawn immediately afterwards
         * hides the interior and leaves only its physically useful rim. */
        R_DrawFill32(px - 4, py + offset + 6, pw + 8, ph + 5,
                     MakeColor(0, 2, 8, 10 + Q_rint(pulse * 10.0f)));
        R_DrawFill32(px - 2, py + offset + 3, pw + 4, ph + 3,
                     MakeColor(0, 1, 5, 18 + Q_rint(pulse * 14.0f)));
        R_DrawFill32(px, py + offset, pw, ph,
                     MakeColor(0, 0, 3, 24 + Q_rint(pulse * 18.0f)));
        return;
    }

    /* Controls get compact down-light shadows plus a faint upper light catch.
     * Clamp every shape to the real panel so unusual scripts/small resolutions
     * cannot paint outside the established modern-menu envelope. */
    const int panel_x1 = px + pw;
    const int panel_y1 = py + ph;
    for (int i = 0; i < menu->nitems; i++) {
        const menuCommon_t *item = menu->items[i];
        if ((item->flags & QMF_HIDDEN) || item->rect.width <= 0 ||
            item->rect.height <= 0 || item->rect.x >= 1000000)
            continue;

        int x0 = max(item->rect.x, px + 2);
        int y0 = max(item->rect.y, py + 2);
        int x1 = min(item->rect.x + item->rect.width, panel_x1 - 2);
        int y1 = min(item->rect.y + item->rect.height, panel_y1 - 2);
        if (x1 <= x0 || y1 <= y0)
            continue;

        int dy = 1 + Q_rint(pulse * 2.0f);
        R_DrawFill32(x0 + 1, min(y0 + dy, panel_y1 - 2), x1 - x0,
                     min(y1 - y0, panel_y1 - min(y0 + dy, panel_y1 - 2)),
                     MakeColor(0, 1, 5, 8 + Q_rint(pulse * 12.0f)));
        R_DrawFill32(x0, y0, x1 - x0, 1,
                     MakeColor(90, 185, 255, 7 + Q_rint(pulse * 17.0f)));
    }
}

/*
=================
UI_DrawStartupIntroPresentation

Keep private raw-GL Intro additions outside the ordinary batched UI draw.  The
background half runs immediately before UI_Draw and therefore cannot cover the
menu; the foreground half runs after the complete menu, adding the logo bloom,
screen-spanning falloff light and electrical wordmark detail. Eligibility remains UI-owned: exact active
modern `main`, KEY_MENU, live Intro snapshot and a real registered wordmark.
=================
*/
bool UI_Q2PROXMenuLogoEffectsActive(void)
{
    if ((Key_GetDest() & KEY_MENU) && uis.activeMenu && uis.activeMenu->name &&
        (Menu_LogoPreviewReserve(Menu_LogoPresentationMenu()) ||
         !strcmp(uis.activeMenu->name,"g_menu_button_colors")))
        return true;
    if (!(Key_GetDest() & KEY_MENU) || !uis.activeMenu ||
        !UI_MenuModernVisualEnabled() ||
        !MenuModern_IsMainMenu(uis.activeMenu))
        return false;

    if (CL_StartupIntro_IsActive())
        return true;

    bool persistent_light, persistent_lightning;
    MenuModern_GetPersistentLogoMasters(&persistent_light,
                                        &persistent_lightning);
    return persistent_light || persistent_lightning;
}

void UI_DrawStartupIntroPresentation(bool foreground)
{
    menuFrameWork_t *logo_menu = Menu_LogoPresentationMenu();
    const bool preview = Menu_LogoPreviewReserve(logo_menu) != 0;
    if (!(Key_GetDest() & KEY_MENU) || !uis.activeMenu ||
        (!preview && (!UI_MenuModernVisualEnabled() ||
                      !MenuModern_IsMainMenu(uis.activeMenu))))
        return;

    menu_logo_effect_state_t state;
    if (!Menu_GetDisplayedLogoState(logo_menu, &state))
        return;

    const startup_intro_presentation_t *intro = &state.presentation;
    r_menu_logo_colors_t colors = Menu_LogoColors();
    unsigned effect_flags = 0;
    if (preview) effect_flags |= R_STARTUP_MENU_EFFECT_PREVIEW;
    if (state.intro_scene)
        effect_flags |= R_STARTUP_MENU_EFFECT_INTRO_SCENE;
    if (state.persistent_light)
        effect_flags |= R_STARTUP_MENU_EFFECT_LOGO_LIGHT;
    if (state.persistent_lightning)
        effect_flags |= R_STARTUP_MENU_EFFECT_LOGO_LIGHTNING;

    qhandle_t logo = MenuModern_EnsureLogo();
    if (!logo)
        return;

    int x, y, w, h;
    MenuModern_MainLogoRect(logo_menu, &x, &y, &w, &h);
    if (!foreground) {
        R_DrawStartupIntroMenuEffect(R_STARTUP_INTRO_BEHIND_PANEL, logo,
            uis.width, uis.height, x, y, w, h,
            intro->visual_seconds, intro->session_seed,
            intro->duration_seconds, intro->presentation_gain,
            intro->tail_seconds, effect_flags, &colors);
        R_DrawStartupIntroMenuEffect(R_STARTUP_INTRO_PANEL_SPILL, logo,
            uis.width, uis.height, x, y, w, h,
            intro->visual_seconds, intro->session_seed,
            intro->duration_seconds, intro->presentation_gain,
            intro->tail_seconds, effect_flags, &colors);
    } else {
        R_DrawStartupIntroMenuEffect(R_STARTUP_INTRO_LOGO_BLOOM, logo,
            uis.width, uis.height, x, y, w, h,
            intro->visual_seconds, intro->session_seed,
            intro->duration_seconds, intro->presentation_gain,
            intro->tail_seconds, effect_flags, &colors);
        /* One sharp electrical layer above the wordmark.  The background pass
         * already supplies diffuse local illumination; repeating the complete
         * bolt field below and above UI overexposes the logo. */
        R_DrawStartupIntroMenuEffect(R_STARTUP_INTRO_LOGO_GLINT, logo,
            uis.width, uis.height, x, y, w, h,
            intro->visual_seconds, intro->session_seed,
            intro->duration_seconds, intro->presentation_gain,
            intro->tail_seconds, effect_flags, &colors);
    }
}

/* Q2PRO-X 2026-07-21 (Codex M4): reuse the ACCEPTED persistent-logo compositor
 * (q2prox_startup_intro_menu_v6) inside the shader-prewarm PREPARATION window.
 * Draws ONLY the persistent light/lightning masters (never the Intro scene,
 * fireworks, travellers or music), on the SAME monotonic clock as the main menu
 * so the pulse phase does not reset or jump when the main menu hands off to the
 * map-preparation screen. Masters both OFF => no draw (the static prep logo is
 * unchanged). No second shader; caller must bootstrap the program before scene
 * prewarm via R_PrewarmStartupIntroMenuEffect(). `foreground` false = background
 * light spill (draw BEFORE the prep panel/logo); true = bloom + electric glint
 * (draw AFTER the logo). width/height/rect are in the caller's 2D draw space. */
void UI_DrawPrepWindowLogoEffect(bool foreground, int width, int height,
                                 int lx, int ly, int lw, int lh)
{
    bool light, lightning;
    MenuModern_GetPersistentLogoMasters(&light, &lightning);
    if ((!light && !lightning) || !UI_MenuModernVisualEnabled())
        return;

    menu_logo_effect_state_t state;
    if (!MenuModern_GetLogoEffectState(&state))
        return;

    /* Persistent masters only — the Intro-scene flag is never set here, so no
     * fireworks / ships / meteors / comets and no FLAC timeline can run. */
    unsigned effect_flags = 0;
    if (state.persistent_light)     effect_flags |= R_STARTUP_MENU_EFFECT_LOGO_LIGHT;
    if (state.persistent_lightning) effect_flags |= R_STARTUP_MENU_EFFECT_LOGO_LIGHTNING;
    if (!effect_flags)
        return;

    qhandle_t logo = MenuModern_EnsureLogo();
    if (!logo)
        return;

    const startup_intro_presentation_t *p = &state.presentation;
    r_menu_logo_colors_t colors = Menu_LogoColors();
    r_startup_intro_menu_stage_t s0 = foreground ? R_STARTUP_INTRO_LOGO_BLOOM
                                                 : R_STARTUP_INTRO_BEHIND_PANEL;
    r_startup_intro_menu_stage_t s1 = foreground ? R_STARTUP_INTRO_LOGO_GLINT
                                                 : R_STARTUP_INTRO_PANEL_SPILL;
    R_DrawStartupIntroMenuEffect(s0, logo, width, height, lx, ly, lw, lh,
        p->visual_seconds, p->session_seed, p->duration_seconds,
        p->presentation_gain, p->tail_seconds, effect_flags, &colors);
    R_DrawStartupIntroMenuEffect(s1, logo, width, height, lx, ly, lw, lh,
        p->visual_seconds, p->session_seed, p->duration_seconds,
        p->presentation_gain, p->tail_seconds, effect_flags, &colors);
}

static void Menu_DrawLogoPreview(menuFrameWork_t *menu)
{
    if (!Menu_LogoPreviewReserve(menu)) return;
    MenuModern_DrawMainLogo(menu, 0);
}

static int Menu_VersionWidth(const char *text, int len)
{
    char buffer[MAX_STRING_CHARS];
    len = Q_clip(len, 0, sizeof(buffer)-1);
    memcpy(buffer, text, len); buffer[len]=0;
    return UI_MenuFont_Enabled() ? UI_MenuFont_TextWidth(buffer) : len*CONCHAR_WIDTH;
}
static void Menu_VersionDraw(int x, int y, int len, const char *text)
{
    char buffer[MAX_STRING_CHARS];
    len = Q_clip(len, 0, sizeof(buffer)-1);
    memcpy(buffer, text, len); buffer[len]=0;
    UI_DrawMenuText(x,y,UI_LEFT,buffer);
}
static void Menu_DrawVersionPreview(menuFrameWork_t *menu)
{
    if (!menu->name || strcmp(menu->name,"g_menu_version_style")) return;
    const char *text = APPLICATION " " BRAND_VERSION;
    int w = Menu_VersionWidth(text,strlen(text));
    int y = ((menuCommon_t *)menu->items[menu->nitems-2])->y;
    MenuColors_DrawVersion((uis.width-w)/2,y,UI_MenuRowHeight(),text,Menu_VersionWidth,Menu_VersionDraw);
    R_ClearColor();
}

static void Menu_DrawButtonPreview(menuFrameWork_t *menu)
{
    if (!menu->name || strcmp(menu->name,"g_menu_button_colors") || menu->nitems<3) return;
    menuCommon_t *anchor = menu->items[menu->nitems-3];
    Q2PX_MusicButtons_DrawPreview(uis.width/2,anchor->y);
}

static void Menu_DrawTrailPreview(menuFrameWork_t *menu)
{
    if (!menu->name || menu->nitems<8 || strncmp(menu->name,"q2prox_fx",9)) return;
    bool rocket=!strncmp(menu->name+9,"rocket",6);
    const menuCommon_t *first=menu->items[1], *control=menu->items[7];
    int top=first->y, height=control->y-top-2;
    int mid=uis.width/2, half=min(154,uis.width/3);
    if (height<4 || top<0 || top+height>uis.height) return;
    R_DrawFill32(mid-half,top,half,height,MakeColor(32,40,52,255));
    R_DrawFill32(mid,top,half,height,MakeColor(102,112,123,255));
    clipRect_t rc={.left=mid-half,.right=mid+half,.top=top,.bottom=top+height};
    R_SetClipRect(&rc);
    if (!Trail_Preview(rocket,uis.realtime,mid-half,top,half*2,height)) {
        R_SetColor(U32_WHITE);
        UI_DrawMenuText(mid,top+(height-UI_MenuRowHeight())/2,UI_CENTER,
                        CL_MenuRussianDisplayEnabled() ? "Штатный след" : "Original trail");
        R_ClearColor();
    }
    R_SetClipRect(NULL);
}

static void Menu_DrawCrosshairPreview(menuFrameWork_t *menu)
{
    if (!menu->name || menu->nitems < 6) return;
    bool zoom = !strcmp(menu->name, "g_zoom_crosshair_design");
    if (!zoom && strcmp(menu->name, "g_crosshair_design")) return;
    // Both editor pages reserve the four blank rows just above the source selector.
    const menuCommon_t *first = menu->items[1], *selector = menu->items[5];
    int top = first->y, height = selector->y - top - 2;
    int mid = uis.width / 2, half = min(90, uis.width / 4);
    if (height < 4 || top < 0 || top + height > uis.height) return;
    R_DrawFill32(mid-half, top, half, height, MakeColor(43,49,54,255));
    R_DrawFill32(mid, top, half, height, MakeColor(146,153,158,255));
    crosshair_sample_t s;
    SCR_GetCrosshairSample(zoom, &s);
    int cy = top + height/2;
    float k = min(uis.scale / s.hud_scale, (height-2.f) / max(1,s.height));
    if (s.design_scale) {
        CH_DrawDesign(&s, mid, cy, k);
    } else if (s.style && s.pic) {
        int w = max(1,Q_rint(s.width*k)), h = max(1,Q_rint(s.height*k));
        R_SetColor(s.color);
        R_DrawStretchPic(mid-w/2,cy-h/2,w,h,s.pic);
        R_ClearColor();
    } else {
        R_SetColor(U32_WHITE);
        UI_DrawMenuText(mid, cy-UI_MenuRowHeight()/2, UI_CENTER,
                        CL_MenuRussianDisplayEnabled() ? "Выключен" : "Off");
        R_ClearColor();
    }
}

/* Title text — same UI_DrawMenuText path the legacy renderer used,
 * so it picks up the active menu font (Jost/conchars) and the RU
 * resolver.  Drawn slightly above the panel top in modern style so
 * the title reads as a header above the items rather than as one
 * of them. */
static void MenuModern_DrawTitle(menuFrameWork_t *menu)
{
    const char *title = Menu_ResolveTitle(menu);
    if (!title || !*title) return;
    R_SetColor(MenuColors_Get(MENU_COLOR_TITLE, menu->personal_style ? MakeColor(150,215,255,255) : U32_WHITE));
    Menu_Text(uis.width/2, menu->y1, UI_CENTER, title, MenuColors_Size(MENU_SIZE_TITLE));
    if (menu->personal_style)
        Menu_Text(uis.width/2+1, menu->y1, UI_CENTER, title, MenuColors_Size(MENU_SIZE_TITLE));
    R_ClearColor();
}

void UI_DrawMenuFocusBox(int x,int y,int w,int h,int text_x,int text_w,int opacity)
{
    uint32_t fill=MenuColors_Get(MENU_COLOR_SELECTION,MakeColor(55,125,205,opacity));
    uint32_t edge=MenuColors_Get(MENU_COLOR_SELECTION,MakeColor(150,220,255,210));
    if (!MenuColors_SelectionStyle()) {
        UI_DrawMenuFill32(x,y,w,h,fill);
        R_DrawFill32(x,y,w,1,edge);
        R_DrawFill32(x,y+h-1,w,1,edge);
    } else {
        /* Vertical columns share their boundary: no overlapping translucent
         * polygons, no seams. Arc is limited to margins outside the entire
         * label/value hitbox, rather than clipping neighbouring text. */
        int left=Q_clip(text_x-10,x,x+w), right=Q_clip(text_x+text_w+10,x,x+w);
        int lift=max(1,min(3,h/5));
        int run=x, previous=-1;
        for (int at=x;at<=x+w;at++) {
            float t=at<left ? (float)(left-at)/max(1,left-x)
                  : at>right ? (float)(at-right)/max(1,x+w-right) : 0;
            int inset=at==x+w ? -2 : Q_rint(lift*(1.f-t*t*(3.f-2.f*t)));
            if(previous>=0 && inset!=previous) {
                UI_DrawMenuFill32(run,y+previous,at-run,max(1,h-2*previous),fill);
                R_DrawFill32(run,y+previous,at-run,1,edge);
                R_DrawFill32(run,y+h-previous-1,at-run,1,edge);
                run=at;
            }
            previous=inset;
        }
    }
    R_DrawFill32(x,y,MENUMOD_FOCUS_RAIL_W,h,MenuColors_Get(MENU_COLOR_SELECTION,MakeColor(180,230,255,255)));
}

static void Menu_DrawFocusShape(const menuCommon_t *item, int x, int w, int opacity)
{
    int h = min(Menu_ItemSpacing(item), (int)ceilf(UI_MenuRowHeight()*Menu_ItemTextScale(item,false)) + 2);
    int y = item->y-1 + max(0, ((int)ceilf(UI_MenuRowHeight()*Menu_ItemTextScale(item,false))+2-h)/2);
    UI_DrawMenuFocusBox(x,y,w,h,item->rect.x,item->rect.width,opacity);
}

/* Focus strip — a steel-blue translucent band behind the focused
 * row PLUS a 2 px cyan rail at the left edge.  Compatible with
 * Jost descenders via UI_MenuRowHeight().  Replaces the soft cyan
 * wash the legacy renderer drew at lines 2923+. */
static void MenuModern_DrawFocusStrip(menuFrameWork_t *menu)
{
    int px, py, pw, ph;
    if (!MenuModern_PanelRect(menu, &px, &py, &pw, &ph)) return;
    int strip_x = px + MENUMOD_FOCUS_INSET_X;
    int strip_w = pw - MENUMOD_FOCUS_INSET_X * 2;
    if (strip_w < 1) return;

    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *fc = menu->items[i];
        if (fc->flags & QMF_HIDDEN) continue;
        if (!(fc->flags & QMF_HASFOCUS)) continue;
        if (Menu_CustomPresetHeaderOwnsFocus(menu, fc)) continue;

        Menu_CustomPresetFocusRect(menu, fc, &strip_x, &strip_w);
        Menu_DrawFocusShape(fc,strip_x,strip_w,165);
    }
}

/*
=================
Menu_DrawModern

Modern Q2PRO-X chrome path.  Lays down backdrop + panel + title
(or main-menu wordmark) + focus strip, then the per-item legacy
draws render inside the new chrome with `s_ui_drawing_modern`
true so they suppress the blinking cursor diamond and swap
conchar slider track / white field fill for the modern rect
variants.
=================
*/
static void Menu_DrawModern(menuFrameWork_t *menu)
{
    void *item;
    int i;

    const bool is_main = MenuModern_IsMainMenu(menu);

    MenuModern_DrawBackdrop(menu);
    SCR_DrawArenaMenuLayer(uis.scale, Menu_StatusHeight(menu));
    MusicViz_Draw(uis.width, uis.height);
    MenuModern_DrawIntroLightShadow(menu, false);
    UI_MenuBookCapturePage(menu);
    MenuModern_DrawPanel(menu);
    MenuModern_DrawIntroLightShadow(menu, true);

    /* Q2PRO-X main-menu identity: replace the Quake II plaque/logo
     * with the Q2PRO-X wordmark on the top-level `main` menu.
     * Other menus get the modern title text instead of the
     * legacy `m_<name>_plaque` / banner / logo bitmaps — those
     * Quake-II-styled banners look out of place inside the modern
     * Glass Deck chrome (PO follow-up: "Options" plaque was still
     * burning above the panel on Settings menu). */
    if (is_main) {
        MenuModern_DrawMainLogo(menu, 0);
        /* Q2PRO-X 1.5 — the music buttons live beside the wordmark, so they
         * are laid out from its rect and share its light.  Drawn after it, so
         * their glow sits over the logo's spill rather than under it. */
        {
            int lx, ly, lw, lh;
            MenuModern_MainLogoRect(menu, &lx, &ly, &lw, &lh);
            startup_intro_presentation_t p;
            double vs = CL_StartupIntro_GetPresentation(&p) && p.active
                      ? p.visual_seconds : 0.0;
            Q2PX_MusicButtons_Draw(lx, ly, lw, lh, vs, UI_MenuAlpha());
        }
    } else {
        MenuModern_DrawTitle(menu);
        /* legacy banner/plaque/logo intentionally suppressed in
         * modern style — modern panel + title carry identity. */
    }

    Menu_DrawLogoPreview(menu);
    Menu_DrawVersionPreview(menu);
    Menu_DrawButtonPreview(menu);
    Menu_DrawTrailPreview(menu);
    Menu_DrawCrosshairPreview(menu);
    MenuModern_DrawFocusStrip(menu);

    /* Items — legacy draws gated by s_ui_drawing_modern, which
     * suppresses the blinking '13' cursor diamond and swaps the
     * conchar slider track / white field fill for modern rect
     * variants.  Hitboxes / activation / change logic untouched. */
    s_ui_drawing_modern = true;
    for (i = 0; i < menu->nitems; i++) {
        item = menu->items[i];
        if (((menuCommon_t *)item)->flags & QMF_HIDDEN)
            continue;

        switch (((menuCommon_t *)item)->type) {
        case MTYPE_FIELD:       Field_Draw(item);       break;
        case MTYPE_SLIDER:      Slider_Draw(item);      break;
        case MTYPE_LIST:        MenuList_Draw(item);    break;
        case MTYPE_SPINCONTROL:
        case MTYPE_BITFIELD:
        case MTYPE_PAIRS:
        case MTYPE_VALUES:
        case MTYPE_STRINGS:
        case MTYPE_TOGGLE:      SpinControl_Draw(item); break;
        case MTYPE_ACTION:
        case MTYPE_SAVEGAME:
        case MTYPE_LOADGAME:    Action_Draw(item);      break;
        case MTYPE_SEPARATOR:   Separator_Draw(item);   break;
        case MTYPE_STATIC:      Static_Draw(item);      break;
        case MTYPE_KEYBIND:     Keybind_Draw(item);     break;
        case MTYPE_BITMAP:      Bitmap_Draw(item);      break;
        default: Q_assert(!"unknown item type");
        }

        if (ui_debug->integer)
            UI_DrawRect8(&((menuCommon_t *)item)->rect, 1, 223);
    }
    s_ui_drawing_modern = false;

    /* Status footer — shared with the legacy renderer.
     * Menu_DrawStatus already splits MENU_TECH_HINT_SENTINEL into
     * the user segment + light-blue cvar/command technical
     * segment, so the modern path doesn't need its own footer. */
    if (menu->status)
        Menu_DrawStatus(menu);

    Menu_DrawHoverTooltip(menu);   /* floating mouse-hover tooltip, after the footer */

    /* Bounded Intro "match echoes".  Last, so every accepted compositor stage
     * and every ordinary menu element has already been drawn and its state
     * restored.  The director gets the panel and logo rects and the status
     * band so it can prove an anchor instead of guessing a margin. */
    {
        gsi_layout_t gl = { 0 };
        const bool have_panel = MenuModern_PanelRect(menu, &gl.panel_x,
                                                     &gl.panel_y, &gl.panel_w,
                                                     &gl.panel_h);
        GSIntro_NoteMenuFrame(is_main, have_panel);
        if (is_main && have_panel) {
            gl.width = uis.width;
            gl.height = uis.height;
            MenuModern_MainLogoRect(menu, &gl.logo_x, &gl.logo_y,
                                    &gl.logo_w, &gl.logo_h);
            gl.status_y = uis.height - UI_MenuRowHeight() * 3;
            GSIntro_DrawEchoes(&gl);
        }
    }
}

/*
=================
Menu_DrawLegacy
=================
*/
static void Menu_DrawLegacy(menuFrameWork_t *menu)
{
    void *item;
    int i;

//
// draw background
//
    {
        int x = 0, y = 0, w = uis.width, h = uis.height;
        const bool panel_only = Menu_AlphaPanelOnly() || UI_WeatherBackdrop();
        if (panel_only) SCR_DrawArenaMenuLayer(uis.scale, Menu_StatusHeight(menu));
        if (!panel_only || MenuModern_PanelRect(menu, &x, &y, &w, &h)) {
            /* Legacy appearance shares the chosen opacity area too. A
             * transparent script colour must not override the global style. */
            uint32_t color = menu->color.u8[3] == 255
                           ? menu->color.u32 : MakeColor(0, 0, 0, 255);
            UI_DrawMenuFill32(x, y, w, h, MenuColors_Get(
                panel_only ? MENU_COLOR_PANEL : MENU_COLOR_BACKGROUND, color));
            if (menu->image)
                UI_DrawMenuKeepAspectPic(x, y, w, h, menu->image);
            UI_WeatherPanelLight(x,y,w,h);
        }
        if (!panel_only) SCR_DrawArenaMenuLayer(uis.scale, Menu_StatusHeight(menu));
    }

//
// draw title bar
//
    MusicViz_Draw(uis.width, uis.height);
    Menu_DrawLogoPreview(menu);
    Menu_DrawVersionPreview(menu);
    Menu_DrawButtonPreview(menu);
    Menu_DrawTrailPreview(menu);
    Menu_DrawCrosshairPreview(menu);
    {
        const char *title = Menu_ResolveTitle(menu);
        if (title && menu->personal_style) {
            MenuModern_DrawTitle(menu);
        } else if (title) {
            bool custom = MenuColors_Custom(MENU_COLOR_TITLE);
            if (custom) R_SetColor(MenuColors_Get(MENU_COLOR_TITLE, U32_WHITE));
            Menu_Text(uis.width / 2, menu->y1,
                            UI_CENTER | (custom ? 0 : UI_ALTCOLOR), title, MenuColors_Size(MENU_SIZE_TITLE));
            if (custom) R_ClearColor();
        }
    }

//
// draw banner, plaque and logo
//
    if (menu->banner) {
        UI_DrawMenuPic(menu->banner_rc.x, menu->banner_rc.y, menu->banner);
    }
    if (menu->plaque) {
        UI_DrawMenuPic(menu->plaque_rc.x, menu->plaque_rc.y, menu->plaque);
    }
    if (menu->logo) {
        UI_DrawMenuPic(menu->logo_rc.x, menu->logo_rc.y, menu->logo);
    }

//
// draw contents
//
    /* Q2PRO-X 2026-04-26: soft semi-transparent row highlight behind
     * the focused selectable item.  Spans menu width with a small
     * inset so it reads as a band rather than touching the edges.
     * Items that aren't selectable (separators, statics, hidden) are
     * skipped via the QMF_HASFOCUS check — only the cursor-selected
     * row gets highlighted.  Drawn before per-item content so glyphs
     * sit on top of the band. */
    for (i = 0; i < menu->nitems; i++) {
        menuCommon_t *focus_check = menu->items[i];
        if (focus_check->flags & QMF_HIDDEN) continue;
        if (!(focus_check->flags & QMF_HASFOCUS)) continue;
        if (Menu_CustomPresetHeaderOwnsFocus(menu, focus_check)) continue;
        int row_x=24, row_w=uis.width-48;
        Menu_CustomPresetFocusRect(menu,focus_check,&row_x,&row_w);
        Menu_DrawFocusShape(focus_check,row_x,row_w,115);
    }

    for (i = 0; i < menu->nitems; i++) {
        item = menu->items[i];
        if (((menuCommon_t *)item)->flags & QMF_HIDDEN) {
            continue;
        }

        switch (((menuCommon_t *)item)->type) {
        case MTYPE_FIELD:
            Field_Draw(item);
            break;
        case MTYPE_SLIDER:
            Slider_Draw(item);
            break;
        case MTYPE_LIST:
            MenuList_Draw(item);
            break;
        case MTYPE_SPINCONTROL:
        case MTYPE_BITFIELD:
        case MTYPE_PAIRS:
        case MTYPE_VALUES:
        case MTYPE_STRINGS:
        case MTYPE_TOGGLE:
            SpinControl_Draw(item);
            break;
        case MTYPE_ACTION:
        case MTYPE_SAVEGAME:
        case MTYPE_LOADGAME:
            Action_Draw(item);
            break;
        case MTYPE_SEPARATOR:
            Separator_Draw(item);
            break;
        case MTYPE_STATIC:
            Static_Draw(item);
            break;
        case MTYPE_KEYBIND:
            Keybind_Draw(item);
            break;
        case MTYPE_BITMAP:
            Bitmap_Draw(item);
            break;
        default:
            Q_assert(!"unknown item type");
        }

        if (ui_debug->integer) {
            UI_DrawRect8(&((menuCommon_t *)item)->rect, 1, 223);
        }
    }

//
// draw status bar
//
    if (menu->status) {
        Menu_DrawStatus(menu);
    }

    Menu_DrawHoverTooltip(menu);   /* floating mouse-hover tooltip, after the footer */
}

/*
 * A field that was being edited is committed when something else on the same
 * page is activated.
 *
 * Without this, typing into a box and then pressing a button beside it acted
 * on the value the box had BEFORE it was typed in - the field commits on Enter
 * and on leaving the page, and a button press is neither. The page showed one
 * thing and the command saw another.
 */
static void Menu_CommitEditedFields(menuFrameWork_t *s, const menuCommon_t *except)
{
    /* Personal numeric fields own range validation and commit ordering. */
    if (s->personal_style) {
        UI_PersonalBeforePush();
        return;
    }
    for (int i = 0; i < s->nitems; i++) {
        menuCommon_t *other = (menuCommon_t *)s->items[i];
        if (other == except || other->type != MTYPE_FIELD)
            continue;
        /* The preset-name fields have their own commit, which renames
           something; an unrelated button press must not start that. */
        if (other->flags & QMF_AVFX_CUSTOM_PRESET_NAME)
            continue;
        menuField_t *f = (menuField_t *)other;
        if (!f->cvar || !Menu_SoundItemAvailable(other))
            continue;
        /*
         * Not "is it being edited" - `editing` is raised only by the preset
         * rename flow, so an ordinary field never has it and asking about it
         * made this dead code. The question is whether the box and the cvar
         * disagree, which is what "the button would act on the old value"
         * means.
         */
        if (strcmp(f->field.text, f->cvar->string) != 0)
            Field_Commit(f);
    }
}

menuSound_t Menu_SelectItem(menuFrameWork_t *s)
{
    menuCommon_t *item;

    if (!(item = Menu_ItemAtCursor(s)) || !UI_IsItemSelectable(item) || !Menu_SoundItemAvailable(item)) {
        return QMS_NOTHANDLED;
    }

    /* What is on screen is what the button acts on. */
    UI_TraceMenuLink(item);
    if (item->type == MTYPE_ACTION)
        Menu_CommitEditedFields(s, item);

    switch (item->type) {
    //case MTYPE_SLIDER:
    //    return Slider_DoSlide((menuSlider_t *)item, 1);
    case MTYPE_SPINCONTROL:
    case MTYPE_BITFIELD:
    case MTYPE_PAIRS:
    case MTYPE_VALUES:
    case MTYPE_STRINGS:
    case MTYPE_TOGGLE:
        return SpinControl_DoEnter((menuSpinControl_t *)item);
    case MTYPE_KEYBIND:
        return Keybind_DoEnter((menuKeybind_t *)item);
    case MTYPE_FIELD:
    case MTYPE_ACTION:
    case MTYPE_LIST:
    case MTYPE_BITMAP:
    case MTYPE_SAVEGAME:
    case MTYPE_LOADGAME:
        return Common_DoEnter(item);
    default:
        return QMS_NOTHANDLED;
    }
}

menuSound_t Menu_SlideItem(menuFrameWork_t *s, int dir)
{
    menuCommon_t *item;

    if (!(item = Menu_ItemAtCursor(s)) || !UI_IsItemSelectable(item) || !Menu_SoundItemAvailable(item)) {
        return QMS_NOTHANDLED;
    }

    switch (item->type) {
    case MTYPE_SLIDER:
        return Slider_DoSlide((menuSlider_t *)item, dir);
    case MTYPE_SPINCONTROL:
    case MTYPE_BITFIELD:
    case MTYPE_PAIRS:
    case MTYPE_VALUES:
    case MTYPE_STRINGS:
    case MTYPE_TOGGLE:
        return SpinControl_DoSlide((menuSpinControl_t *)item, dir);
    default:
        return QMS_NOTHANDLED;
    }
}

menuSound_t Menu_KeyEvent(menuCommon_t *item, int key)
{
    if (!UI_IsItemSelectable(item) || !Menu_SoundItemAvailable(item))
        return QMS_NOTHANDLED;
    if (item->keydown) {
        menuSound_t sound = item->keydown(item, key);
        if (sound != QMS_NOTHANDLED) {
            return sound;
        }
    }

    switch (item->type) {
    case MTYPE_FIELD:
        return Field_Key((menuField_t *)item, key);
    case MTYPE_LIST:
        return MenuList_Key((menuList_t *)item, key);
    case MTYPE_SLIDER:
        return Slider_Key((menuSlider_t *)item, key);
    case MTYPE_KEYBIND:
        return Keybind_Key((menuKeybind_t *)item, key);
    default:
        return QMS_NOTHANDLED;
    }
}

menuSound_t Menu_CharEvent(menuCommon_t *item, int key)
{
    if (!UI_IsItemSelectable(item) || !Menu_SoundItemAvailable(item))
        return QMS_NOTHANDLED;
    switch (item->type) {
    case MTYPE_FIELD:
        return Field_Char((menuField_t *)item, key);
    default:
        return QMS_NOTHANDLED;
    }
}

menuSound_t Menu_TextEvent(menuCommon_t *item, const char *utf8)
{
    if (!UI_IsItemSelectable(item) || !Menu_SoundItemAvailable(item))
        return QMS_NOTHANDLED;
    switch (item->type) {
    case MTYPE_FIELD:
        return Field_Text((menuField_t *)item, utf8);
    default:
        return QMS_NOTHANDLED;
    }
}

menuSound_t Menu_MouseMove(menuCommon_t *item)
{
    if (!UI_IsItemSelectable(item) || !Menu_SoundItemAvailable(item))
        return QMS_NOTHANDLED;
    switch (item->type) {
    case MTYPE_LIST:
        return MenuList_MouseMove((menuList_t *)item);
    case MTYPE_SLIDER:
        return Slider_MouseMove((menuSlider_t *)item);
    default:
        return QMS_NOTHANDLED;
    }
}

static menuSound_t Menu_DefaultKey(menuFrameWork_t *m, int key)
{
    menuCommon_t *item;

    switch (key) {
    case K_ESCAPE:
    case K_MOUSE2:
        if (uis.menuDepth == 1 && cls.state != ca_active && m->name && !strcmp(m->name, "main"))
            return QMS_SILENT;
        UI_PopMenu();
        return QMS_OUT;

    case K_KP_UPARROW:
    case K_UPARROW:
    case 'k': {
        menuSound_t sound = Menu_ModCfgMoveVertical(m, -1);
        if (sound == QMS_NOTHANDLED)
            sound = Menu_LightingPresetMoveVertical(m, -1);
        if (sound != QMS_NOTHANDLED)
            return sound;
        return Menu_AdjustCursor(m, -1);
    }

    case K_KP_DOWNARROW:
    case K_DOWNARROW:
    case 'j': {
        menuSound_t sound = Menu_ModCfgMoveVertical(m, 1);
        if (sound == QMS_NOTHANDLED)
            sound = Menu_LightingPresetMoveVertical(m, 1);
        if (sound != QMS_NOTHANDLED)
            return sound;
        return Menu_AdjustCursor(m, 1);
    }

    case K_TAB:
        return Menu_AdjustCursor(m, 1);

    case K_KP_LEFTARROW:
    case K_LEFTARROW:
    case 'h': {
        menuSound_t sound = Menu_CustomPresetMoveColumn(m, -1);
        if (sound != QMS_NOTHANDLED)
            return sound;
        return Menu_SlideItem(m, -1);
    }

    case K_MWHEELDOWN:
        return Menu_SlideItem(m, -1);

    case K_KP_RIGHTARROW:
    case K_RIGHTARROW:
    case 'l': {
        menuSound_t sound = Menu_CustomPresetMoveColumn(m, 1);
        if (sound != QMS_NOTHANDLED)
            return sound;
        return Menu_SlideItem(m, 1);
    }

    case K_MWHEELUP:
        return Menu_SlideItem(m, 1);

    case K_MOUSE1:
    //case K_MOUSE2:
    case K_MOUSE3:
        item = Menu_HitTest(m);
        if (!item) {
            return QMS_NOTHANDLED;
        }

        if (!UI_IsItemSelectable(item)) {
            return QMS_NOTHANDLED;
        }

        // Focus the clicked item (no hover-focus, click-to-focus only).
        if (!(item->flags & QMF_HASFOCUS)) {
            Menu_SetFocus(item);
        }
        if (item->type == MTYPE_FIELD) {
            menuField_t *field = (menuField_t *)item;
            if (item->flags & QMF_AVFX_CUSTOM_PRESET_NAME) {
                if (field->editing) {
                    Field_MouseCursor(field);
                    return QMS_IN;
                }
                if (key == K_MOUSE1 && field->clickTime &&
                    uis.realtime - field->clickTime < DOUBLE_CLICK_DELAY) {
                    Field_BeginEdit(field);
                    Field_MouseCursor(field);
                    field->clickTime = 0;
                    return QMS_IN;
                }
                field->clickTime = uis.realtime;
                return QMS_IN;
            }
            Field_MouseCursor(field);
        }
        // fall through

    case K_KP_ENTER:
    case K_ENTER:
        return Menu_SelectItem(m);
    }

    return QMS_NOTHANDLED;
}

menuSound_t Menu_Keydown(menuFrameWork_t *menu, int key)
{
    menuCommon_t *item;
    menuSound_t sound;

    if (menu->keywait) {
    }

    if (menu->keydown) {
        sound = menu->keydown(menu, key);
        if (sound != QMS_NOTHANDLED) {
            return sound;
        }
    }

    item = Menu_ItemAtCursor(menu);
    if (item) {
        sound = Menu_KeyEvent(item, key);
        if (sound != QMS_NOTHANDLED) {
            return sound;
        }
    }

    sound = Menu_DefaultKey(menu, key);
    return sound;
}


menuCommon_t *Menu_HitTest(menuFrameWork_t *menu)
{
    int i;
    menuCommon_t *item;

    if (menu->keywait) {
        return NULL;
    }

    for (i = 0; i < menu->nitems; i++) {
        item = menu->items[i];
        if (item->flags & QMF_HIDDEN) {
            continue;
        }

        if (UI_CursorInRect(&item->rect)) {
            return item;
        }
    }

    return NULL;
}

/* A value row without a cvar belongs to a code-built page that keeps and
 * commits the value itself (OpenTDM-X integration pages); the generic pull
 * and push would dereference the missing cvar. */
static bool Menu_RowWithoutCvar(const menuCommon_t *it)
{
    switch (it->type) {
    case MTYPE_FIELD:
    case MTYPE_SLIDER:
    case MTYPE_SPINCONTROL:
    case MTYPE_BITFIELD:
    case MTYPE_PAIRS:
    case MTYPE_VALUES:
    case MTYPE_TOGGLE:
    case MTYPE_STRINGS:
        return !UI_ItemBoundCvar(it);
    default:
        return false;
    }
}

bool Menu_Push(menuFrameWork_t *menu)
{
    void *item;
    int i;

    for (i = 0; i < menu->nitems; i++) {
        item = menu->items[i];
        if (Menu_RowWithoutCvar(item))
            continue;

        switch (((menuCommon_t *)item)->type) {
        case MTYPE_SLIDER:
            Slider_Push(item);
            break;
        case MTYPE_BITFIELD:
            BitField_Push(item);
            break;
        case MTYPE_PAIRS:
            Pairs_Push(item);
            break;
        case MTYPE_STRINGS:
            Strings_Push(item);
            break;
        case MTYPE_SPINCONTROL:
            SpinControl_Push(item);
            break;
        case MTYPE_TOGGLE:
            Toggle_Push(item);
            break;
        case MTYPE_KEYBIND:
            Keybind_Push(item);
            break;
        case MTYPE_FIELD:
            Field_Push(item);
            break;
        case MTYPE_SAVEGAME:
        case MTYPE_LOADGAME:
            Savegame_Push(item);
            break;
        default:
            break;
        }
    }
    return true;
}

/* Q2PRO-X 1.6 Final HF1 round 7 (PO 11.11: the driver changed on the 32-bit
 * page, the page above still showed the old one and wrote it back when left).
 * A live row applies its value the moment it changes, so it holds no draft:
 * the setting is the truth.  These value rows are re-read when their page
 * becomes active again and are not written back when the page is left; rows
 * that are not live keep their draft until the page is left, as before. */
static bool Menu_LiveValueRow(const menuCommon_t *it)
{
    if (!(it->flags & QMF_LIVEUPDATE) || !UI_ItemBoundCvar(it))
        return false;
    switch (it->type) {
    case MTYPE_SLIDER:
    case MTYPE_SPINCONTROL:
    case MTYPE_BITFIELD:
    case MTYPE_PAIRS:
    case MTYPE_STRINGS:
    case MTYPE_TOGGLE:
        return true;
    default:
        return false;
    }
}

void Menu_RefreshLiveValues(menuFrameWork_t *menu)
{
    if (!menu)
        return;
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *item = menu->items[i];
        if (!Menu_LiveValueRow(item))
            continue;
        switch (item->type) {
        case MTYPE_SLIDER:
            if (uis.mouseTracker != item)
                Slider_Push((menuSlider_t *)item);
            break;
        case MTYPE_BITFIELD:
            BitField_Push((menuSpinControl_t *)item);
            break;
        case MTYPE_PAIRS:
            Pairs_Push((menuSpinControl_t *)item);
            break;
        case MTYPE_STRINGS:
            Strings_Push((menuSpinControl_t *)item);
            break;
        case MTYPE_SPINCONTROL:
            SpinControl_Push((menuSpinControl_t *)item);
            break;
        case MTYPE_TOGGLE:
            Toggle_Push((menuSpinControl_t *)item);
            break;
        default:
            break;
        }
    }
}

// Re-pull cached visible state from cvars for all cvar-backed items.
// Used after batch cvar updates (e.g. "all off" / "restore defaults" actions).
void Menu_RefreshFontValues(menuFrameWork_t *menu)
{
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *it = menu->items[i];
        if (!(it->flags & QMF_LIVEUPDATE) || !UI_MenuFont_OwnsCvar(UI_ItemBoundCvar(it))) continue;
        void *items[] = {it};
        menuFrameWork_t one = {.items = items, .nitems = 1};
        Menu_RefreshValues(&one);
        UI_PersonalRowReread(it);
    }
}

void Menu_RefreshValues(menuFrameWork_t *menu)
{
    void *item;
    int i;

    for (i = 0; i < menu->nitems; i++) {
        item = menu->items[i];

        switch (((menuCommon_t *)item)->type) {
        case MTYPE_SLIDER:
            Slider_Push(item);
            break;
        case MTYPE_BITFIELD:
            BitField_Push(item);
            break;
        case MTYPE_PAIRS:
            Pairs_Push(item);
            break;
        case MTYPE_STRINGS:
            Strings_Push(item);
            break;
        case MTYPE_SPINCONTROL:
            // The nickname editor owns a private model/skin/colour draft.
            // A queued refresh must not dereference a missing cvar or discard it.
            if (((menuSpinControl_t *)item)->cvar)
                SpinControl_Push(item);
            break;
        case MTYPE_TOGGLE:
            Toggle_Push(item);
            break;
        case MTYPE_FIELD:
            // Only script-created fields are cvar-backed.  A --refresh action
            // can synchronously push a modal before UI_Draw consumes
            // pendingRefresh; autonomous modal fields deliberately have no
            // cvar and must retain their private edit buffer.  Re-pull only
            // real cvar fields, both to preserve modal input and to avoid a
            // NULL dereference in Field_Push().
            if (((menuField_t *)item)->cvar)
                Field_Push(item);
            break;
        default:
            break;
        }
    }
}

void Menu_Pop(menuFrameWork_t *menu)
{
    void *item;
    int i;

    Menu_SyncAppearanceValues(menu);
    for (i = 0; i < menu->nitems; i++) {
        item = menu->items[i];
        if (Menu_RowWithoutCvar(item) || !Menu_SoundItemAvailable(item))
            continue;
        /* HF1 round 7: a live row already applied its value; writing it again
         * here could only restore an outdated one. */
        if (Menu_LiveValueRow(item))
            continue;

        switch (((menuCommon_t *)item)->type) {
        case MTYPE_SLIDER:
            Slider_Pop(item);
            break;
        case MTYPE_BITFIELD:
            BitField_Pop(item);
            break;
        case MTYPE_PAIRS:
            Pairs_Pop(item);
            break;
        case MTYPE_STRINGS:
            Strings_Pop(item);
            break;
        case MTYPE_SPINCONTROL:
            SpinControl_Pop(item);
            break;
        case MTYPE_TOGGLE:
            Toggle_Pop(item);
            break;
        case MTYPE_KEYBIND:
            Keybind_Pop(item);
            break;
        case MTYPE_FIELD:
            Field_Pop(item);
            break;
        default:
            break;
        }
    }
}

void Menu_Free(menuFrameWork_t *menu)
{
    void *item;
    int i;

    for (i = 0; i < menu->nitems; i++) {
        item = menu->items[i];

        switch (((menuCommon_t *)item)->type) {
        case MTYPE_ACTION:
        case MTYPE_SAVEGAME:
        case MTYPE_LOADGAME:
            Action_Free(item);
            break;
        case MTYPE_SLIDER:
            Slider_Free(item);
            break;
        case MTYPE_BITFIELD:
        case MTYPE_TOGGLE:
            BitField_Free(item);
            break;
        case MTYPE_PAIRS:
            Pairs_Free(item);
            break;
        case MTYPE_SPINCONTROL:
        case MTYPE_STRINGS:
            SpinControl_Free(item);
            break;
        case MTYPE_KEYBIND:
            Keybind_Free(item);
            break;
        case MTYPE_FIELD:
            Field_Free(item);
            break;
        case MTYPE_SEPARATOR:
            Z_Free(((menuCommon_t *)item)->name);
            Z_Free(((menuCommon_t *)item)->name_ru);
            Z_Free(((menuCommon_t *)item)->status);
            Z_Free(((menuCommon_t *)item)->status_ru);
            Z_Free(item);
            break;
        case MTYPE_BITMAP:
            Bitmap_Free(item);
            break;
        default:
            break;
        }
    }

    Z_Free(menu->items);
    Z_Free(menu->title);
    Z_Free(menu->title_ru);
    Z_Free(menu->name);
    Z_Free(menu);
}
