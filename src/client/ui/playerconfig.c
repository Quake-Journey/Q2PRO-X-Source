/*
Copyright (C) 2003-2008 Andrey Nazarov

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

#include "ui.h"


/*
=============================================================================

PLAYER CONFIG MENU

=============================================================================
*/

#define ID_MODEL 103
#define ID_SKIN    104

// Q2PRO-X 2026-05-15 — the legacy MTYPE_FIELD for the player name was
// initialised with maxChars = MAX_CLIENT_NAME - 1 (15), which truncated
// Q2PRO-X-style long names (e.g. "[Q2PRO-X]-TECH-test", 19 chars) on
// IF_Replace and silently wrote the truncated value back on Pop even
// when the user only opened and closed the menu without editing.
// Use a much larger buffer cap for the underlying storage while
// keeping the visible width unchanged.
#define PLAYERCONFIG_NAME_MAXCHARS  63

typedef struct {
    menuFrameWork_t     menu;
    menuField_t         name;
    menuSpinControl_t   model;
    menuSpinControl_t   skin;
    menuSpinControl_t   hand;

    char        name_initial[PLAYERCONFIG_NAME_MAXCHARS + 1];
    int         hand_initial;

    refdef_t    refdef;
    entity_t    entities[2];

    unsigned    time;
    unsigned    oldTime;

    char *pmnames[MAX_PLAYERMODELS + 1];
} m_player_t;

static m_player_t    m_player;

static const char *const handedness[] = {
    "Right",
    "Left",
    "Center",
    NULL
};

static void ReloadMedia(void)
{
    char scratch[MAX_QPATH];
    char *model = uis.pmi[m_player.model.curvalue].directory;
    char *skin = uis.pmi[m_player.model.curvalue].skindisplaynames[m_player.skin.curvalue];

    m_player.refdef.num_entities = 0;

    Q_concat(scratch, sizeof(scratch), "players/", model, "/tris.md2");
    m_player.entities[0].model = R_RegisterModel(scratch);
    if (!m_player.entities[0].model)
        return;

    m_player.refdef.num_entities++;

    Q_concat(scratch, sizeof(scratch), "players/", model, "/", skin, ".pcx");
    m_player.entities[0].skin = R_RegisterSkin(scratch);

    if (!uis.weaponModel[0])
        return;

    Q_concat(scratch, sizeof(scratch), "players/", model, "/", uis.weaponModel);
    m_player.entities[1].model = R_RegisterModel(scratch);
    if (!m_player.entities[1].model)
        return;

    m_player.refdef.num_entities++;
}

static void RunFrame(void)
{
    int frame;
    int i;

    if (m_player.time < uis.realtime) {
        m_player.oldTime = m_player.time;

        m_player.time += 120;
        if (m_player.time < uis.realtime) {
            m_player.time = uis.realtime;
        }

        frame = (m_player.time / 120) % 40;

        for (i = 0; i < m_player.refdef.num_entities; i++) {
            m_player.entities[i].oldframe = m_player.entities[i].frame;
            m_player.entities[i].frame = frame;
        }
    }
}

static void Draw(menuFrameWork_t *self)
{
    float backlerp;
    int i;

    m_player.refdef.time = uis.realtime * 0.001f;

    RunFrame();

    if (m_player.time == m_player.oldTime) {
        backlerp = 0;
    } else {
        backlerp = 1 - (float)(uis.realtime - m_player.oldTime) /
                   (float)(m_player.time - m_player.oldTime);
    }

    for (i = 0; i < m_player.refdef.num_entities; i++) {
        m_player.entities[i].backlerp = backlerp;
    }

    Menu_Draw(self);

    /* Q2PRO-X 2026-05-16 — paint an opaque backdrop in the 3D preview
     * rect before R_RenderFrame to prevent the previous frame's
     * player model from bleeding through as a ghost trail.  In
     * modern visual style (`cl_menu_visual_style 1`) the chrome
     * backdrop is a translucent wash (alpha 120 in
     * MenuModern_DrawBackdrop), and R_BeginFrame skips the color
     * buffer clear unless `gl_clear` is set, so the previous frame's
     * pose remained ~55% visible behind the new render and looked
     * like an animation echo.  In the legacy style the menu image is
     * fully opaque so this fill is redundant — but it costs one quad
     * and the legacy path looks unchanged.
     *
     * Coords: m_player.refdef.{x,y,width,height} are in NATIVE pixel
     * space (see Size(): `w = uis.width / uis.scale` => native), but
     * R_DrawFill32 here runs in HUD-space (R_SetScale(uis.scale)
     * applied by the menu draw pass).  Multiply by uis.scale to
     * convert.  See TZ
     * tz_2026-05-15_player_setup_preview_ghost_trail_ru.md. */
    R_DrawFill32(Q_rint(m_player.refdef.x      * uis.scale),
                 Q_rint(m_player.refdef.y      * uis.scale),
                 Q_rint(m_player.refdef.width  * uis.scale),
                 Q_rint(m_player.refdef.height * uis.scale),
                 U32_BLACK);

    R_RenderFrame(&m_player.refdef);

    R_SetScale(uis.scale);
}

static void Size(menuFrameWork_t *self)
{
    int h;
    int y = uis.height / 2 - MENU_SPACING * 5 / 2;

    /* Q2PRO-X 2026-05-16 — adaptive layout.  The original Q2 code
     * used `refdef.width = native_w / 2` and `x = uis.width / 2`,
     * which placed the 3D preview rect at half the SCREEN width and
     * the value column right at its left edge.  On 1080p+ and
     * especially ultrawide displays this made the model preview
     * absurdly large (1000+ px tall on a 4K display) AND hid the
     * value column behind the model.  Replaced with a proportional
     * layout that:
     *   - caps the 3D preview to a portrait rect ~60% of screen
     *     height with 3:4 aspect, anchored to the right side with a
     *     margin (so the model stays a reasonable size on wide
     *     displays);
     *   - centres the label/value column in the remaining "menu
     *     zone" on the left, with breathing room both sides;
     *   - vertically centres the preview around the same y axis as
     *     the menu rows so the menu and model align visually.
     * All math is in HUD-space (uis.width / uis.height), then
     * converted to native refdef pixels via uis.scale division. */

    int margin = max(uis.height / 24, CONCHAR_HEIGHT);

    int preview_h_hud = uis.height * 6 / 10;
    int preview_w_hud = preview_h_hud * 3 / 4;
    int preview_x_hud = uis.width - preview_w_hud - margin * 2;
    int preview_y_hud = (uis.height - preview_h_hud) / 2;

    /* Convert HUD-space preview rect to native pixels for the
     * refdef (R_RenderFrame's viewport uses native coords). */
    m_player.refdef.x      = Q_rint((float)preview_x_hud / uis.scale);
    m_player.refdef.y      = Q_rint((float)preview_y_hud / uis.scale);
    m_player.refdef.width  = Q_rint((float)preview_w_hud / uis.scale);
    m_player.refdef.height = Q_rint((float)preview_h_hud / uis.scale);

    m_player.refdef.fov_x = 90;
    m_player.refdef.fov_y = V_CalcFov(m_player.refdef.fov_x,
                                      m_player.refdef.width, m_player.refdef.height);

    /* Menu column anchor: centre the value column inside the menu
     * zone (everything left of preview minus margin).  Reserve room
     * for a generous 24-char value column (covers long names like
     * "[Q2PRO-X]-TECH-test") plus a max ~12-char label width. */
    int menu_zone_w = preview_x_hud - margin * 2;
    int value_col_w = CONCHAR_WIDTH * 24;
    int label_col_w = CONCHAR_WIDTH * 12;
    int column_total_w = label_col_w + value_col_w;
    int column_left = margin + max(0, (menu_zone_w - column_total_w) / 2);

    /* `x` is the anchor where labels right-align with LCOLUMN_OFFSET
     * subtracted and values left-align with RCOLUMN_OFFSET added.
     * RCOLUMN_OFFSET = +16 px past x; LCOLUMN_OFFSET = -16 px before x. */
    int x = column_left + label_col_w;

    if (m_player.menu.banner) {
        h = GENERIC_SPACING(m_player.menu.banner_rc.height);
        m_player.menu.banner_rc.x = x - m_player.menu.banner_rc.width / 2;
        m_player.menu.banner_rc.y = y - h / 2;
        y += h / 2;
    }

    /* At ultra-narrow resolutions use the short "Hand" label so the
     * row still fits in the (shrunken) menu zone. */
    if (uis.width < 640) {
        m_player.hand.generic.name = "Hand";
    } else {
        m_player.hand.generic.name = "Handedness";
    }

    m_player.name.generic.x     = x;
    m_player.name.generic.y     = y;
    y += MENU_SPACING * 2;

    m_player.model.generic.x    = x;
    m_player.model.generic.y    = y;
    y += MENU_SPACING;

    m_player.skin.generic.x     = x;
    m_player.skin.generic.y     = y;
    y += MENU_SPACING;

    m_player.hand.generic.x     = x;
    m_player.hand.generic.y     = y;
}

static menuSound_t Change(menuCommon_t *self)
{
    switch (self->id) {
    case ID_MODEL:
        m_player.skin.itemnames =
            uis.pmi[m_player.model.curvalue].skindisplaynames;
        m_player.skin.curvalue = 0;
        SpinControl_Init(&m_player.skin);
        // fall through
    case ID_SKIN:
        ReloadMedia();
        break;
    default:
        break;
    }
    return QMS_MOVE;
}

static void Pop(menuFrameWork_t *self)
{
    char scratch[MAX_QPATH];

    // Q2PRO-X 2026-05-15 — only write cvars the user actually changed.
    // The legacy unconditional write-back combined with the old field
    // truncation to MAX_CLIENT_NAME-1 silently corrupted long names on
    // any menu open/close cycle.  Compare to snapshots taken on Push.
    if (strcmp(m_player.name.field.text, m_player.name_initial) != 0)
        Cvar_SetEx("name", m_player.name.field.text, FROM_CONSOLE);

    Q_concat(scratch, sizeof(scratch),
             uis.pmi[m_player.model.curvalue].directory, "/",
             uis.pmi[m_player.model.curvalue].skindisplaynames[m_player.skin.curvalue]);

    if (strcmp(scratch, Cvar_VariableString("skin")) != 0)
        Cvar_SetEx("skin", scratch, FROM_CONSOLE);

    if (m_player.hand.curvalue != m_player.hand_initial)
        Cvar_SetEx("hand", va("%d", m_player.hand.curvalue), FROM_CONSOLE);
}

static bool Push(menuFrameWork_t *self)
{
    char currentdirectory[MAX_QPATH];
    char currentskin[MAX_QPATH];
    int i, j;
    int currentdirectoryindex = 0;
    int currentskinindex = 0;
    char *p;

    // find and register all player models
    if (!uis.numPlayerModels) {
        PlayerModel_Load();
        if (!uis.numPlayerModels) {
            Com_Printf("No player models found.\n");
            return false;
        }
    }

    Cvar_VariableStringBuffer("skin", currentdirectory, sizeof(currentdirectory));

    if ((p = strchr(currentdirectory, '/')) || (p = strchr(currentdirectory, '\\'))) {
        *p++ = 0;
        Q_strlcpy(currentskin, p, sizeof(currentskin));
    } else {
        strcpy(currentdirectory, "male");
        strcpy(currentskin, "grunt");
    }

    for (i = 0; i < uis.numPlayerModels; i++) {
        m_player.pmnames[i] = uis.pmi[i].directory;
        if (Q_stricmp(uis.pmi[i].directory, currentdirectory) == 0) {
            currentdirectoryindex = i;

            for (j = 0; j < uis.pmi[i].nskins; j++) {
                if (Q_stricmp(uis.pmi[i].skindisplaynames[j], currentskin) == 0) {
                    currentskinindex = j;
                    break;
                }
            }
        }
    }

    // Q2PRO-X 2026-05-15 — visibleChars stays at the legacy width so
    // layout is unchanged, but maxChars is widened so long names load
    // into the field without losing characters.  See PLAYERCONFIG_NAME_MAXCHARS.
    IF_Init(&m_player.name.field, m_player.name.width, PLAYERCONFIG_NAME_MAXCHARS);
    IF_Replace(&m_player.name.field, Cvar_VariableString("name"));
    Q_strlcpy(m_player.name_initial, m_player.name.field.text,
              sizeof(m_player.name_initial));

    m_player.model.curvalue = currentdirectoryindex;
    m_player.model.itemnames = m_player.pmnames;

    m_player.skin.curvalue = currentskinindex;
    m_player.skin.itemnames = uis.pmi[currentdirectoryindex].skindisplaynames;

    m_player.hand.curvalue = Cvar_VariableInteger("hand");
    if (m_player.hand.curvalue < 0 || m_player.hand.curvalue > 2)
        m_player.hand.curvalue = 0;
    m_player.hand_initial = m_player.hand.curvalue;

    m_player.menu.banner = R_RegisterPic("m_banner_plauer_setup");
    if (m_player.menu.banner) {
        R_GetPicSize(&m_player.menu.banner_rc.width,
                     &m_player.menu.banner_rc.height, m_player.menu.banner);
        m_player.menu.title = NULL;
    } else {
        m_player.menu.title = "Player Setup";
    }

    ReloadMedia();

    // set up oldframe correctly
    m_player.time = uis.realtime - 120;
    m_player.oldTime = m_player.time;
    RunFrame();

    return true;
}

static void Free(menuFrameWork_t *self)
{
    Z_Free(m_player.menu.items);
    memset(&m_player, 0, sizeof(m_player));
}

void M_Menu_PlayerConfig(void)
{
    static const vec3_t origin = { 40.0f, 0.0f, 0.0f };
    static const vec3_t angles = { 0.0f, 260.0f, 0.0f };

    m_player.menu.name = "players";
    m_player.menu.push = Push;
    m_player.menu.pop = Pop;
    m_player.menu.size = Size;
    m_player.menu.book_page = true;
    m_player.menu.draw = Draw;
    m_player.menu.free = Free;
    m_player.menu.image = uis.backgroundHandle;
    m_player.menu.color.u32 = uis.color.background.u32;
    m_player.menu.transparent = uis.transparent;

    m_player.entities[0].flags = RF_FULLBRIGHT;
    VectorCopy(angles, m_player.entities[0].angles);
    VectorCopy(origin, m_player.entities[0].origin);
    VectorCopy(origin, m_player.entities[0].oldorigin);

    m_player.entities[1].flags = RF_FULLBRIGHT;
    VectorCopy(angles, m_player.entities[1].angles);
    VectorCopy(origin, m_player.entities[1].origin);
    VectorCopy(origin, m_player.entities[1].oldorigin);

    m_player.refdef.num_entities = 0;
    m_player.refdef.entities = m_player.entities;
    m_player.refdef.rdflags = RDF_NOWORLDMODEL;

    m_player.name.generic.type = MTYPE_FIELD;
    m_player.name.generic.flags = QMF_HASFOCUS;
    m_player.name.generic.name = "Name";
    m_player.name.width = MAX_CLIENT_NAME - 1;

    m_player.model.generic.type = MTYPE_SPINCONTROL;
    m_player.model.generic.id = ID_MODEL;
    m_player.model.generic.name = "Model";
    m_player.model.generic.change = Change;

    m_player.skin.generic.type = MTYPE_SPINCONTROL;
    m_player.skin.generic.id = ID_SKIN;
    m_player.skin.generic.name = "Skin";
    m_player.skin.generic.change = Change;

    m_player.hand.generic.type = MTYPE_SPINCONTROL;
    m_player.hand.generic.name = "Handedness";
    m_player.hand.itemnames = (char **)handedness;

    Menu_AddItem(&m_player.menu, &m_player.name);
    Menu_AddItem(&m_player.menu, &m_player.model);
    Menu_AddItem(&m_player.menu, &m_player.skin);
    Menu_AddItem(&m_player.menu, &m_player.hand);

    List_Append(&ui_menus, &m_player.menu.entry);
}
