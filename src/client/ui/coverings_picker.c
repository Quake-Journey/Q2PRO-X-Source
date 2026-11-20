/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
===========================================================================
coverings_picker.c — AVFX Surface Coverings material picker.

Two catalogs of 128 Material Recipes each cannot be a flat menu, so the picker
is two code-built pages:

    q2prox_avfx_coverings_pick_floor   nine category rows (Sand..., Soil...)
    q2prox_avfx_coverings_pick_wall
      q2prox_avfx_coverings_pick_list  the recipes of one category, 8..20 rows

Rows carry the localized display name straight from the deep module's catalog —
the UI holds no second table, so a rebuilt asset set can never disagree with
what the menu offers.  The selected entry is marked, and the highlighted entry's
64x64 preview is drawn from the catalog's thumbnail atlas, registered lazily on
push (R_RegisterTempPic) and drawn with R_DrawStretchPicUV.  No world shader is
compiled, no generation is prepared and nothing is written when the picker opens
or closes.
===========================================================================
*/

#include "ui.h"
#include "../avfx_surface_coverings.h"

#define CP_THUMB_CELL   64
#define CP_THUMB_COLS   16
#define CP_PREVIEW_PX   96

static menuFrameWork_t  m_cov_pick[Q2PX_COVERINGS_LAYERS];
static menuFrameWork_t  m_cov_list;

static void cp_list_expose(menuFrameWork_t *self);
static void cp_category_expose(menuFrameWork_t *self);
static void cp_category_draw(menuFrameWork_t *self);
static int  cp_row_index(menuFrameWork_t *menu, const menuCommon_t *item);

/* Which catalog and which category the LIST page is showing.  Set by the
 * category row before it pushes; the list page never guesses. */
static q2px_coverings_layer_id_t s_list_layer;
static int      s_list_category;
static qhandle_t s_list_atlas;

static const char *cp_atlas_name(q2px_coverings_layer_id_t layer)
{
    return layer == Q2PX_COVERINGS_LAYER_WALL
         ? "q2pro-x/pics/coverings_wall_thumbs"
         : "q2pro-x/pics/coverings_floor_thumbs";
}

/* ------------------------------------------------------------------ */
/* Recipe list page                                                    */
/* ------------------------------------------------------------------ */
static void cp_free_items(menuFrameWork_t *menu)
{
    for (int i = 0; i < menu->nitems; i++) {
        menuAction_t *a = menu->items[i];
        Z_Free(a->generic.name);
        Z_Free(a->generic.name_ru);
        Z_Free(a->generic.status);
        Z_Free(a->generic.status_ru);
        Z_Free(a);
    }
    menu->nitems = 0;
    Z_Free(menu->items);
    menu->items = NULL;
}

/* Row index of an item, by identity.  The picker deliberately does NOT stash
 * the catalog id in menuCommon_t::id: that field already carries meaning for
 * flagged MTYPE_ACTION rows elsewhere in the menu code, and borrowing it would
 * be exactly the kind of shared-field collision this project keeps finding. */
static int cp_row_index(menuFrameWork_t *menu, const menuCommon_t *item)
{
    for (int i = 0; i < menu->nitems; i++)
        if ((const menuCommon_t *)menu->items[i] == item)
            return i;
    return -1;
}

static menuSound_t cp_list_activate(menuCommon_t *self)
{
    const q2px_coverings_category_t *cat =
        CL_AVFX_SurfaceCoverings_Category(s_list_layer, s_list_category);
    int row = cp_row_index(&m_cov_list, self);

    if (!cat || row < 0 || row >= cat->count)
        return QMS_SILENT;
    CL_AVFX_SurfaceCoverings_SetMaterial(s_list_layer, cat->first_id + row);
    /* Rebuild in place so the selection mark moves immediately; the material
     * change itself is a uniform, so nothing reloads and nothing recompiles. */
    Menu_Init(&m_cov_list);
    return QMS_OUT;
}

static bool cp_list_push(menuFrameWork_t *self)
{
    const q2px_coverings_category_t *cat =
        CL_AVFX_SurfaceCoverings_Category(s_list_layer, s_list_category);

    cp_free_items(self);
    if (!cat)
        return false;

    self->title    = cat->name_en;
    self->title_ru = cat->name_ru;
    /* Lazy, UI-only: a temp pic, so leaving the picker lets it go with the rest
     * of the transient UI images instead of pinning 2 MiB for the session. */
    s_list_atlas = R_RegisterTempPic(cp_atlas_name(s_list_layer));

    int selected = CL_AVFX_SurfaceCoverings_SelectedMaterial(s_list_layer);
    for (int i = 0; i < cat->count; i++) {
        int id = cat->first_id + i;
        const q2px_coverings_recipe_t *r =
            CL_AVFX_SurfaceCoverings_Recipe(s_list_layer, id);
        if (!r)
            continue;

        char en[96], ru[96], st[192], st_ru[256];
        const char *mark = (id == selected) ? "> " : "  ";
        Q_snprintf(en, sizeof(en), "%s%s", mark, r->name_en);
        Q_snprintf(ru, sizeof(ru), "%s%s", mark, r->name_ru);
        Q_snprintf(st, sizeof(st),
                   "Material %d of %d. Physical scale %.0f units per tile.",
                   id, CL_AVFX_SurfaceCoverings_RecipeCount(), r->scale_m);
        Q_snprintf(st_ru, sizeof(st_ru),
                   "Материал %d из %d. Физический масштаб %.0f единиц на плитку.",
                   id, CL_AVFX_SurfaceCoverings_RecipeCount(), r->scale_m);

        menuAction_t *a = UI_Mallocz(sizeof(*a));
        a->generic.type      = MTYPE_ACTION;
        a->generic.name      = UI_CopyString(en);
        a->generic.name_ru   = UI_CopyString(ru);
        a->generic.status    = UI_CopyString(st);
        a->generic.status_ru = UI_CopyString(st_ru);
        a->generic.activate  = cp_list_activate;
        a->generic.uiFlags   = UI_CENTER;
        Menu_AddItem(self, a);
    }
    return true;
}

/* The highlighted row's preview, drawn from the atlas cell that belongs to its
 * stable id.  Costs one textured quad and nothing at all while the picker is
 * closed. */
static void cp_list_draw(menuFrameWork_t *self)
{
    Menu_Draw(self);

    if (!s_list_atlas || self->nitems <= 0)
        return;
    const q2px_coverings_category_t *cat =
        CL_AVFX_SurfaceCoverings_Category(s_list_layer, s_list_category);
    menuCommon_t *cur = Menu_ItemAtCursor(self);
    if (!cat || !cur)
        return;
    int row = cp_row_index(self, cur);
    if (row < 0 || row >= cat->count)
        return;
    int id = cat->first_id + row;

    int cell = id - 1;
    const int rows = (CL_AVFX_SurfaceCoverings_RecipeCount() + CP_THUMB_COLS - 1)
                   / CP_THUMB_COLS;
    float u0 = (float)(cell % CP_THUMB_COLS) / (float)CP_THUMB_COLS;
    float v0 = (float)(cell / CP_THUMB_COLS) / (float)rows;
    float uw = 1.0f / (float)CP_THUMB_COLS;
    float vh = 1.0f / (float)rows;

    int x = self->mins[0] + 18;
    int y = self->mins[1] + 12;
    if (x + CP_PREVIEW_PX > uis.width)
        x = uis.width - CP_PREVIEW_PX - 8;
    R_DrawStretchPicUV((float)x, (float)y,
                       (float)CP_PREVIEW_PX, (float)CP_PREVIEW_PX,
                       u0, v0, u0 + uw, v0 + vh, s_list_atlas);
}

static void cp_list_free(menuFrameWork_t *self)
{
    cp_free_items(self);
    s_list_atlas = 0;
    memset(self, 0, sizeof(*self));
}

/* ------------------------------------------------------------------ */
/* Category page                                                       */
/* ------------------------------------------------------------------ */
static menuSound_t cp_category_activate(menuCommon_t *self)
{
    menuFrameWork_t *page = self->parent;
    int row = page ? cp_row_index(page, self) : -1;

    if (row < 0 || row >= CL_AVFX_SurfaceCoverings_CategoryCount())
        return QMS_SILENT;
    s_list_layer    = (page == &m_cov_pick[Q2PX_COVERINGS_LAYER_WALL])
                    ? Q2PX_COVERINGS_LAYER_WALL : Q2PX_COVERINGS_LAYER_FLOOR;
    s_list_category = row;

    m_cov_list.name        = "q2prox_avfx_coverings_pick_list";
    m_cov_list.push        = cp_list_push;
    m_cov_list.expose      = cp_list_expose;
    m_cov_list.free        = cp_list_free;
    m_cov_list.book_page = true;
    m_cov_list.draw        = cp_list_draw;
    m_cov_list.image       = uis.backgroundHandle;
    m_cov_list.color.u32   = uis.color.background.u32;
    m_cov_list.transparent = uis.transparent;
    if (!m_cov_list.entry.next)
        List_Append(&ui_menus, &m_cov_list.entry);
    UI_PushMenu(&m_cov_list);
    return QMS_IN;
}

const char *UI_CoveringsBookTarget(const menuCommon_t *item)
{
    return item->activate == cp_category_activate ? "q2prox_avfx_coverings_pick_list" : NULL;
}


static bool cp_category_push(menuFrameWork_t *self)
{
    q2px_coverings_layer_id_t layer =
        (self == &m_cov_pick[Q2PX_COVERINGS_LAYER_WALL])
        ? Q2PX_COVERINGS_LAYER_WALL : Q2PX_COVERINGS_LAYER_FLOOR;

    cp_free_items(self);
    self->title    = CL_AVFX_SurfaceCoverings_LayerTitle(layer, false);
    self->title_ru = CL_AVFX_SurfaceCoverings_LayerTitle(layer, true);

    int selected = CL_AVFX_SurfaceCoverings_SelectedMaterial(layer);
    int n = CL_AVFX_SurfaceCoverings_CategoryCount();
    for (int i = 0; i < n; i++) {
        const q2px_coverings_category_t *c =
            CL_AVFX_SurfaceCoverings_Category(layer, i);
        if (!c)
            continue;
        bool holds = selected >= c->first_id
                  && selected < c->first_id + c->count;

        char en[128], ru[128], st[224], st_ru[288];
        Q_snprintf(en, sizeof(en), "%s%s... (%d)", holds ? "> " : "  ",
                   c->name_en, c->count);
        Q_snprintf(ru, sizeof(ru), "%s%s... (%d)", holds ? "> " : "  ",
                   c->name_ru, c->count);
        Q_snprintf(st, sizeof(st),
                   "Open %d materials of this group. The mark shows which group "
                   "holds the material this layer is using now.",
                   c->count);
        Q_snprintf(st_ru, sizeof(st_ru),
                   "Открывает %d материалов этой группы. Отметка показывает "
                   "группу, из которой сейчас взят материал слоя.",
                   c->count);

        menuAction_t *a = UI_Mallocz(sizeof(*a));
        a->generic.type      = MTYPE_ACTION;
        a->generic.name      = UI_CopyString(en);
        a->generic.name_ru   = UI_CopyString(ru);
        a->generic.status    = UI_CopyString(st);
        a->generic.status_ru = UI_CopyString(st_ru);
        a->generic.activate  = cp_category_activate;
        a->generic.uiFlags   = UI_CENTER;
        Menu_AddItem(self, a);
    }
    return true;
}

/* Rebuild whenever the page becomes visible again.
 *
 * `push` alone is not enough: returning from the recipe list re-EXPOSES the
 * category page without pushing it, so the "which group holds the material this
 * layer is using" mark stayed on the old group until the menu was closed and
 * reopened.  Rebuilding on expose also covers the two other ways the selection
 * can change behind the menu's back — a preset load and a fresh game start —
 * because the mark is derived from the live cvar every single time the page is
 * shown, and never cached. */
/* The framework tracks the cursor as QMF_HASFOCUS on one item, and rebuilding
 * the rows destroys those items, so capture the index and restore it. */
static int cp_focus_index(menuFrameWork_t *self)
{
    menuCommon_t *cur = Menu_ItemAtCursor(self);
    return cur ? cp_row_index(self, cur) : -1;
}

static void cp_restore_focus(menuFrameWork_t *self, int index)
{
    if (index <= 0 || index >= self->nitems)
        return;
    for (int i = 0; i < self->nitems; i++)
        ((menuCommon_t *)self->items[i])->flags &= ~QMF_HASFOCUS;
    ((menuCommon_t *)self->items[index])->flags |= QMF_HASFOCUS;
}

static void cp_category_expose(menuFrameWork_t *self)
{
    int cursor = cp_focus_index(self);

    cp_category_push(self);
    Menu_Init(self);
    cp_restore_focus(self, cursor);
}

/* The Material id the category rows were BUILT for, per layer.  `expose` is not
 * enough on its own: UI_PopMenu restores the parent as the active menu without
 * calling any hook on it, so pressing Esc back from the recipe list left the
 * mark on the group that was selected when the page was first opened — which is
 * exactly what the PO reported after the first attempt.  Comparing against the
 * live cvar in `draw` cannot be bypassed by any navigation route: Esc, mouse,
 * a preset load, a console `set`, or a fresh game start. */
static int s_marked_material[Q2PX_COVERINGS_LAYERS] = { -1, -1 };

static void cp_category_draw(menuFrameWork_t *self)
{
    q2px_coverings_layer_id_t layer =
        (self == &m_cov_pick[Q2PX_COVERINGS_LAYER_WALL])
        ? Q2PX_COVERINGS_LAYER_WALL : Q2PX_COVERINGS_LAYER_FLOOR;
    int live = CL_AVFX_SurfaceCoverings_SelectedMaterial(layer);

    if (s_marked_material[layer] != live) {
        int cursor = cp_focus_index(self);
        /* the rows are about to be freed; nothing may keep pointing at them */
        if (uis.mouseTracker && cp_row_index(self, uis.mouseTracker) >= 0)
            uis.mouseTracker = NULL;
        cp_category_push(self);
        Menu_Init(self);
        cp_restore_focus(self, cursor);
        s_marked_material[layer] = live;
    }
    Menu_Draw(self);
}

static void cp_list_expose(menuFrameWork_t *self)
{
    int cursor = cp_focus_index(self);

    cp_list_push(self);
    Menu_Init(self);
    cp_restore_focus(self, cursor);
}

static void cp_category_free(menuFrameWork_t *self)
{
    cp_free_items(self);
    Z_Free(self->items);
    memset(self, 0, sizeof(*self));
}

void M_Menu_CoveringsPicker(void)
{
    static const char *const names[Q2PX_COVERINGS_LAYERS] = {
        "q2prox_avfx_coverings_pick_floor",
        "q2prox_avfx_coverings_pick_wall",
    };

    for (int i = 0; i < Q2PX_COVERINGS_LAYERS; i++) {
        menuFrameWork_t *m = &m_cov_pick[i];
        m->name        = names[i];
        m->title       = CL_AVFX_SurfaceCoverings_LayerTitle(
                             (q2px_coverings_layer_id_t)i, false);
        m->title_ru    = CL_AVFX_SurfaceCoverings_LayerTitle(
                             (q2px_coverings_layer_id_t)i, true);
        m->push        = cp_category_push;
        m->expose      = cp_category_expose;
        m->book_page = true;
        m->draw        = cp_category_draw;
        m->free        = cp_category_free;
        m->image       = uis.backgroundHandle;
        m->color.u32   = uis.color.background.u32;
        m->transparent = uis.transparent;
        List_Append(&ui_menus, &m->entry);
    }
}
