/* Personal collections reference factory definitions; neither owns the other.
 * Borrowed definition strings are immutable. Only the personal widget instances
 * and layout sidecar are owned here; normal cvar scope/apply rules remain intact. */
#include "ui.h"
#include "../menu_colors.h"
#include "../client.h"
#include "personal_menu_store.h"
#include "common/files.h"
#include "client/ru_input.h"
#include "../cvar_browser.h"
#include "../q2prox_cvar_info.h"
#include "common/q2prox_cmd_catalog.h"
#include "menu_font.h"

#define PM_PATH "q2pro-x/personal_menus.dat"
#define PM_TEMP PM_PATH ".tmp"
#define PM_PAGE 6

enum { ROOT, GROUP, PICKER, MANAGE, EDIT, CONFIRM, ADD_HELP, ADDED, CONTROL, PARENT_PICK, PLACEMENT, PARENT_LIST, POSITION, CATEGORY, CATEGORY_EDIT, CATEGORY_CONFIRM, PM_VIEWS };
enum { NEW_GROUP, NEW_AND_ADD, RENAME_GROUP, RENAME_ENTRY };
static cvar_t *personal_edit;
static struct {
    pm_store_t *store;
    bool writable;
    bool last_editing;
    menuFrameWork_t views[PM_VIEWS];
    char titles[PM_VIEWS][256], message[256];
    int page[PM_VIEWS], group, entry, edit_kind;
    pm_entry_t pending;
    menuField_t *name_field;
    /* Baselines identify actual edits, so unchanged stale controls never write. */
    char before[PM_PAGE][MAX_FIELD_TEXT];
    menuCommon_t *controls[PM_PAGE];
    int num_controls;
    int added_group;
    int manual_group, manual_entry;
    menuSpinControl_t *style_field, *apply_field;
    menuField_t *minimum_field, *maximum_field, *step_field;
    char mount_parent[96], create_parent[96];
    int placing_group;
    int control_entries[PM_PAGE];
    char position_keys[PM_PAGE][PM_KEY];
    int category_choices[PM_PAGE], category_edit;
    char category_status[PM_PAGE][384];
    char category_status_ru[PM_PAGE][512];
    ui_hover_hint_t hover_hint;
    uintptr_t hover_key;
} pm;

static bool editing(void) { return personal_edit && personal_edit->integer != 0; }

static const char *tr(const char *en, const char *ru)
{ return CL_MenuRussianDisplayEnabled() ? ru : en; }

static bool own(const menuFrameWork_t *menu)
{
    for (int i = 0; i < PM_VIEWS; i++) if (menu == &pm.views[i]) return true;
    return false;
}

static menuSound_t mounted_open(menuCommon_t *it);
static menuSound_t mounted_more(menuCommon_t *it);
static menuSound_t manual_search(menuCommon_t *it);
static menuSound_t manual_save(menuCommon_t *it);
static menuSound_t placement(menuCommon_t *it);
static menuSound_t parent_pick(menuCommon_t *it);
static menuSound_t remove_group(menuCommon_t *it);
static menuSound_t placement_main(menuCommon_t *it);
static menuSound_t placement_remove(menuCommon_t *it);
static menuSound_t placement_choose(menuCommon_t *it);
static void build_control(menuFrameWork_t *m);
static menuSound_t position_menu(menuCommon_t *it);
static menuSound_t category_menu(menuCommon_t *it);
static menuSound_t mounted_category(menuCommon_t *it) { return QMS_NOTHANDLED; }
static void build_position(menuFrameWork_t *m);

static bool custom_entry(const pm_entry_t *e) { return e->menu[0] == '@'; }

static bool entry_live(const pm_entry_t *e, const menuCommon_t *source)
{
    return e->apply_mode == PM_APPLY_LIVE ||
        (e->apply_mode == PM_APPLY_AUTO && source && (source->flags & QMF_LIVEUPDATE));
}

static const q2prox_quick_command_t *quick_entry(const char *id)
{
    for (int i = 0; i < Q2PROX_QuickCommand_Count(); i++) {
        const q2prox_quick_command_t *q = Q2PROX_QuickCommand_Get(i);
        if (!strcmp(q->id, id)) return q;
    }
    return NULL;
}

static cvar_t *item_cvar(const menuCommon_t *it)
{
    switch (it->type) {
    case MTYPE_SLIDER: return ((menuSlider_t *)it)->cvar;
    case MTYPE_FIELD: return ((menuField_t *)it)->cvar;
    case MTYPE_BITFIELD: case MTYPE_PAIRS: case MTYPE_STRINGS:
    case MTYPE_SPINCONTROL: case MTYPE_TOGGLE:
        return ((menuSpinControl_t *)it)->cvar;
    case MTYPE_KEYBIND: return ((menuKeybind_t *)it)->chord_cvar;
    default: return NULL;
    }
}

/* Stable across reordering, RU/EN and full/MP profiles. Explicit semantic
 * parameters disambiguate controls sharing a cvar. No row-number identity. */
static bool item_key(const menuCommon_t *it, char *key, size_t size)
{
    if (!it || !it->parent || !it->parent->name || own(it->parent) ||
        !it->name || !*it->name || it->type == MTYPE_STATIC || it->type == MTYPE_BAD ||
        it->activate == mounted_open || it->activate == mounted_more)
        return false;
    cvar_t *cv = item_cvar(it);
    if (cv == personal_edit && cv) return false;
    int n;
    if (cv && it->type == MTYPE_SLIDER) {
        const menuSlider_t *s = (const menuSlider_t *)it;
        n = Q_snprintf(key, size, "range:%s:%.9g:%.9g:%.9g", cv->name,
                       s->minvalue, s->maxvalue, s->step);
    } else if (cv) {
        n = Q_snprintf(key, size, "%d:%s", it->type, cv->name);
        if (it->type == MTYPE_BITFIELD || it->type == MTYPE_TOGGLE) {
            const menuSpinControl_t *s = (const menuSpinControl_t *)it;
            n += Q_snprintf(key + min((size_t)n, size - 1), size - min((size_t)n, size - 1),
                            ":%d:%d", s->mask, s->negate);
        }
    } else if (it->type == MTYPE_ACTION && ((menuAction_t *)it)->cmd) {
        const char *cmd = ((menuAction_t *)it)->cmd;
        if (strstr(cmd, "q2prox_personal")) return false;
        n = Q_snprintf(key, size, "action:%s", cmd);
    } else if (it->type == MTYPE_KEYBIND && ((menuKeybind_t *)it)->cmd) {
        n = Q_snprintf(key, size, "bind:%s", ((menuKeybind_t *)it)->cmd);
    } else {
        /* Native contextual editors and section headings are navigation only. */
        n = Q_snprintf(key, size, "link:%d:%s", it->type, it->name);
    }
    return n > 0 && n < (int)size;
}

static menuCommon_t *resolve(const pm_entry_t *e)
{
    if (custom_entry(e)) return NULL;
    menuFrameWork_t *m = UI_FindMenu(e->menu);
    menuCommon_t *found = NULL;
    if (!m || own(m)) return NULL;
    for (int i = 0; i < m->nitems; i++) {
        char key[PM_KEY];
        menuCommon_t *it = m->items[i];
        if (item_key(it, key, sizeof(key)) && !strcmp(key, e->key)) {
            if (found) return NULL; /* Ambiguity must not silently retarget. */
            found = it;
        }
    }
    return found;
}

static const char *entry_name(const pm_entry_t *e)
{
    if (e->alias[0]) return e->alias;
    menuCommon_t *it = resolve(e);
    if (it) return Menu_ResolveName(it);
    return CL_MenuRussianDisplayEnabled() && e->label_ru[0] ? e->label_ru : e->label;
}

/* Manual selection reuses the current factory control by cvar, regardless of
 * where it lives. No values, widgets or factory paths are copied into the DB. */
static menuCommon_t *factory_control(const char *name)
{
    menuFrameWork_t *m;
    menuCommon_t *best = NULL;
    int score = -1;
    LIST_FOR_EACH(menuFrameWork_t, m, &ui_menus, entry) {
        if (own(m) || m->push != Menu_Push || m->pop != Menu_Pop) continue;
        for (int i = 0; i < m->nitems; i++) {
            menuCommon_t *it = m->items[i];
            cvar_t *cv = item_cvar(it);
            if (!cv || strcmp(cv->name, name) || it->change || it->keydown || it->focus ||
                (it->flags & QMF_AVFX_CUSTOM_PRESET_NAME)) continue;
            int rank = it->type == MTYPE_SLIDER ? 5 : it->type == MTYPE_PAIRS ? 4 :
                it->type == MTYPE_TOGGLE ? 3 : it->type == MTYPE_FIELD ? 2 : 1;
            if (rank > score || (rank == score && best && strcmp(m->name, best->parent->name) < 0)) {
                best = it; score = rank;
            }
        }
    }
    return best;
}

static bool number_value(const char *s, float *out)
{
    char *end;
    float n = strtof(s, &end);
    if (end == s || !isfinite(n)) return false;
    while (*end == ' ') end++;
    if (*end) return false;
    *out = n; return true;
}

static bool available(const menuCommon_t *it)
{
    if (!it || (it->flags & (QMF_DISABLED | QMF_GRAYED))) return false;
    if (it->flags & QMF_Q2PROX_GAME_ONLY) return Menu_Q2ProxGameDllActive();
    return !(it->flags & QMF_HIDDEN);
}

static void load_store(void)
{
    void *data = NULL;
    pm.store = UI_Mallocz(sizeof(*pm.store));
    int len = FS_LoadFileEx(PM_PATH, &data, FS_TYPE_REAL | FS_PATH_BASE, TAG_UI);
    pm.writable = len == Q_ERR(ENOENT);
    if (len >= 0) pm.writable = PM_Decode(pm.store, data, (size_t)len);
    if (!pm.writable) {
        memset(pm.store, 0, sizeof(*pm.store));
        Q_strlcpy(pm.message, tr("Personal menu file cannot be read. It has been preserved.",
            "Файл личного меню не прочитан. Исходный файл сохранён без изменений."), sizeof(pm.message));
    }
    FS_FreeFile(data);
}

/* Transactional mutation: failed writes retain both the old catalog and file.
 * This file is intentionally absent from factory presets and deployment lists. */
static bool save_store(pm_store_t *draft)
{
    cvar_t *readonly = Cvar_FindVar("q2prox_config_readonly");
    if (!pm.writable || (readonly && readonly->integer)) goto fail;
    char *data = UI_Malloc(PM_FILE_LIMIT);
    size_t len = PM_Encode(draft, data, PM_FILE_LIMIT);
    qhandle_t file = 0;
    int opened = len ? FS_OpenFile(PM_TEMP, &file, FS_MODE_WRITE | FS_PATH_BASE) : -1;
    int written = opened >= 0 && file ? FS_Write(data, len, file) : -1;
    int closed = file ? FS_CloseFile(file) : -1;
    Z_Free(data);
    if (!len || written != (int)len || closed < 0 ||
        FS_ReplaceFileEx(PM_TEMP, PM_PATH, FS_PATH_BASE) < 0) goto fail;
    memcpy(pm.store, draft, sizeof(*draft));
    pm.message[0] = 0;
    return true;
fail:
    Q_strlcpy(pm.message, tr("Could not save personal menus. Existing layout is unchanged.",
        "Не удалось сохранить личное меню. Прежний состав не изменён."), sizeof(pm.message));
    return false;
}

static pm_store_t *draft_store(void)
{
    pm_store_t *d = UI_Malloc(sizeof(*d));
    memcpy(d, pm.store, sizeof(*d));
    return d;
}

static void clear_items(menuFrameWork_t *m)
{
    if (uis.mouseTracker && uis.mouseTracker->parent == m) uis.mouseTracker = NULL;
    for (int i = 0; i < m->nitems; i++) {
        /* The only owned strings on instances are their display labels.
         * All other definition pointers are borrowed from the factory. */
        menuCommon_t *it = m->items[i];
        Z_Free(it->name);
        Z_Free(it->name_ru);
        Z_Free(it);
    }
    Z_Free(m->items);
    m->items = NULL;
    m->nitems = 0;
    m->status = NULL;
    if (m == &pm.views[GROUP]) pm.num_controls = 0;
    if (m == &pm.views[EDIT] || m == &pm.views[CONTROL] || m == &pm.views[CATEGORY_EDIT]) pm.name_field = NULL;
}

static menuCommon_t *add(menuFrameWork_t *m, size_t size, menuType_t type,
                         const char *en, const char *ru)
{
    menuCommon_t *it = UI_Mallocz(size);
    it->type = type;
    if (type == MTYPE_FIELD) it->flags |= QMF_CYRILLIC_FIELD;
    if (type == MTYPE_SEPARATOR && en && *en) {
        it->flags |= QMF_EXPLANATION | QMF_CUSTOM_COLOR;
        it->color.u32 = MakeColor(160, 184, 205, 255);
    }
    it->name = UI_CopyString(en ? en : "");
    it->name_ru = ru ? UI_CopyString(ru) : NULL;
    if (type == MTYPE_ACTION || type == MTYPE_SEPARATOR) it->uiFlags = UI_CENTER;
    Menu_AddItem(m, it);
    return it;
}

static void action(menuFrameWork_t *m, const char *en, const char *ru,
                   menuSound_t (*activate)(menuCommon_t *), int id)
{
    menuCommon_t *it = add(m, sizeof(menuAction_t), MTYPE_ACTION, en, ru);
    it->activate = activate;
    it->id = id;
}

static void value_snapshot(menuCommon_t *it, char *out, size_t size)
{
    switch (it->type) {
    case MTYPE_SLIDER: Q_snprintf(out, size, "%.9g", ((menuSlider_t *)it)->curvalue); break;
    case MTYPE_FIELD: Q_strlcpy(out, ((menuField_t *)it)->field.text, size); break;
    case MTYPE_KEYBIND: out[0] = 0; break; /* Key capture applies immediately. */
    default: Q_snprintf(out, size, "%d", ((menuSpinControl_t *)it)->curvalue); break;
    }
}

static void refresh_one(menuCommon_t *it)
{
    void *items[] = {it};
    menuFrameWork_t one = {.items = items, .nitems = 1};
    Menu_RefreshValues(&one);
}

static menuSound_t personal_field_live(menuCommon_t *it)
{
    menuField_t *f = (menuField_t *)it;
    if (!f->cvar || !strcmp(f->field.text, f->cvar->string)) return QMS_SILENT;
    for (int i = 0; i < pm.num_controls; i++) if (pm.controls[i] == it) {
        int index = pm.control_entries[i];
        const pm_entry_t *e = &pm.store->groups[pm.group].entries[index];
        if (!strcmp(e->menu, "@cvar") && e->style == PM_NUMBER) {
            float value;
            /* Intermediate '-', empty input or out-of-range numbers stay in
             * the editor; only a complete valid value reaches the cvar. */
            if (!number_value(f->field.text, &value) || value < e->minimum || value > e->maximum)
                return QMS_SILENT;
        }
        Cvar_SetByVar(f->cvar, f->field.text, FROM_MENU);
        break;
    }
    return QMS_SILENT;
}

static void apply_policy(menuCommon_t *row, const pm_entry_t *e, const menuCommon_t *source)
{
    row->flags &= ~QMF_LIVEUPDATE;
    if (entry_live(e, source)) {
        row->flags |= QMF_LIVEUPDATE;
        if (row->type == MTYPE_FIELD) row->change = personal_field_live;
    }
}

static void commit_controls(void)
{
    for (int i = 0; i < pm.num_controls; i++) {
        menuCommon_t *it = pm.controls[i];
        cvar_t *bound = item_cvar(it);
        if (bound && !S_MenuSettingAvailable(bound->name))
            continue;
        char now[MAX_FIELD_TEXT];
        value_snapshot(it, now, sizeof(now));
        if (!strcmp(now, pm.before[i])) continue;
        void *items[] = {it};
        menuFrameWork_t one = {.items = items, .nitems = 1};
        int index = pm.control_entries[i];
        const pm_entry_t *e = index >= 0 ? &pm.store->groups[pm.group].entries[index] : NULL;
        if (e && !strcmp(e->menu, "@cvar") && e->style == PM_NUMBER && it->type == MTYPE_FIELD) {
            float value;
            menuField_t *f = (menuField_t *)it;
            if (!number_value(f->field.text, &value) || value < e->minimum || value > e->maximum) {
                Q_strlcpy(pm.message, tr("Value outside the configured range. Change was not applied.",
                    "Значение вне заданного диапазона. Изменение не применено."), sizeof(pm.message));
                Q_strlcpy(f->field.text, f->cvar->string, sizeof(f->field.text));
            } else Cvar_SetByVar(f->cvar, f->field.text, FROM_MENU);
        } else Menu_Pop(&one);
        /* Prevent an already-open source page from later restoring a stale
         * cached value. Refresh ONLY this cvar, not unrelated pending edits. */
        cvar_t *cv = item_cvar(it);
        if (cv) for (int j = 0; j < uis.menuDepth; j++) {
            menuFrameWork_t *m = uis.layers[j];
            for (int k = 0; k < m->nitems; k++) {
                menuCommon_t *other = m->items[k];
                if (other != it && item_cvar(other) == cv) refresh_one(other);
            }
        }
        value_snapshot(it, pm.before[i], sizeof(pm.before[i]));
    }
}

void UI_PersonalRowReread(menuCommon_t *it)
{
    for (int i = 0; i < pm.num_controls; i++)
        if (pm.controls[i] == it) {
            value_snapshot(it, pm.before[i], sizeof(pm.before[i]));
            return;
        }
}

/* Hooks surround ordinary navigation; factory structure and callbacks never change. */
void UI_PersonalBeforePush(void)
{
    if (uis.activeMenu == &pm.views[GROUP]) commit_controls();
}

static bool build_view(menuFrameWork_t *m);
static bool editor_view(const menuFrameWork_t *m)
{
    return own(m) && m != &pm.views[ROOT] && m != &pm.views[GROUP] &&
        m != &pm.views[PARENT_LIST] && m != &pm.views[ADD_HELP];
}

/* A live mode change must remove old hit targets as well as drawn rows.
 * Pending editor fields are discarded; ordinary personal controls commit
 * through the same path used by menu navigation. */
bool UI_PersonalRefreshMode(void)
{
    bool now = editing();
    if (pm.last_editing == now) return false;
    pm.last_editing = now;
    if (!now) {
        pm.placing_group = -1;
        CB_CancelMenuPick();
        while (editor_view(uis.activeMenu)) UI_PopMenu();
    }
    if (own(uis.activeMenu)) {
        if (uis.activeMenu == &pm.views[GROUP]) commit_controls();
        build_view(uis.activeMenu);
    }
    return true;
}

void UI_PersonalAfterPop(void)
{
    if (own(uis.activeMenu) && uis.activeMenu != &pm.views[EDIT] &&
        uis.activeMenu != &pm.views[CONFIRM] && uis.activeMenu != &pm.views[CATEGORY_EDIT] &&
        uis.activeMenu != &pm.views[CATEGORY_CONFIRM]) {
        build_view(uis.activeMenu);
    }
    else UI_PersonalCompose(uis.activeMenu);
}

static menuSound_t back(menuCommon_t *it) { UI_PopMenu(); return QMS_OUT; }
static menuSound_t page(menuCommon_t *it)
{
    menuFrameWork_t *m = it->parent;
    if (m == &pm.views[GROUP]) commit_controls();
    pm.page[m - pm.views] += it->id;
    build_view(m); Menu_Init(m);
    return QMS_MOVE;
}

static menuSound_t open_group(menuCommon_t *it)
{
    pm.group = it->id; pm.page[GROUP] = pm.page[MANAGE] = 0;
    UI_PushMenu(&pm.views[GROUP]); return QMS_IN;
}

static menuSound_t edit_group(menuCommon_t *it)
{
    pm.edit_kind = it->id;
    if (pm.edit_kind <= NEW_AND_ADD)
        Q_strlcpy(pm.create_parent, it->parent == &pm.views[PARENT_PICK] ? pm.mount_parent : "main", sizeof(pm.create_parent));
    UI_PushMenu(&pm.views[EDIT]); return QMS_IN;
}

static menuSound_t edit_entry(menuCommon_t *it)
{
    pm.entry = it->id; pm.edit_kind = RENAME_ENTRY;
    if (custom_entry(&pm.store->groups[pm.group].entries[pm.entry])) {
        pm.pending = pm.store->groups[pm.group].entries[pm.entry];
        pm.manual_group = pm.group; pm.manual_entry = pm.entry;
        UI_PushMenu(&pm.views[CONTROL]); return QMS_IN;
    }
    UI_PushMenu(&pm.views[EDIT]); return QMS_IN;
}

static menuSound_t manage(menuCommon_t *it)
{ UI_PushMenu(&pm.views[MANAGE]); return QMS_IN; }

static menuSound_t add_help(menuCommon_t *it)
{ UI_PushMenu(&pm.views[ADD_HELP]); return QMS_IN; }

static menuSound_t choose_source(menuCommon_t *it)
{
    UI_PushMenu(UI_FindMenu(it->id ? "main" : "options"));
    return QMS_IN;
}

static menuSound_t edit_settings(menuCommon_t *it)
{
    menuFrameWork_t *m = UI_FindMenu("g_menu_settings");
    if (!m) return QMS_BEEP;
    UI_PushMenu(m);
    for (int i = 0; i < m->nitems; i++) {
        menuCommon_t *row = m->items[i];
        if (item_cvar(row) == personal_edit) { Menu_SetFocus(row); break; }
    }
    return QMS_IN;
}

static menuSound_t added_open(menuCommon_t *it)
{
    int group = pm.added_group;
    UI_PopMenu();
    /* Reuse an existing personal root/group instead of nesting the same
     * static pages. UI_PushMenu unwinds the old stack before rebuilding. */
    UI_PushMenu(&pm.views[ROOT]);
    menuCommon_t target = {.id = group};
    return open_group(&target);
}

static void show_added(int group)
{
    pm.added_group = group;
    UI_PushMenu(&pm.views[ADDED]);
}

static menuSound_t source_link(menuCommon_t *it)
{
    const pm_entry_t *e = &pm.store->groups[pm.group].entries[it->id];
    menuCommon_t *src = resolve(e);
    if (!available(src)) return QMS_BEEP;
    UI_PushMenu(src->parent);
    if (UI_IsItemSelectable(src)) Menu_SetFocus(src);
    return QMS_IN;
}

static bool append_entry(pm_group_t *g)
{
    for (int i = 0; i < g->count; i++)
        if (!strcmp(g->entries[i].menu, pm.pending.menu) && !strcmp(g->entries[i].key, pm.pending.key)) {
            Q_strlcpy(pm.message, tr("This item is already in the group.", "Этот пункт уже есть в разделе."), sizeof(pm.message));
            return false;
        }
    if (g->count == PM_ENTRIES) {
        Q_strlcpy(pm.message, tr("Group limit: 64 items.", "В разделе может быть до 64 пунктов."), sizeof(pm.message));
        return false;
    }
    g->entries[g->count++] = pm.pending;
    return true;
}

static menuSound_t pick_group(menuCommon_t *it)
{
    pm_store_t *d = draft_store();
    bool ok = append_entry(&d->groups[it->id]) && save_store(d);
    Z_Free(d);
    if (!ok) { it->parent->status = pm.message; return QMS_BEEP; }
    int group = it->id;
    UI_PopMenu(); show_added(group); return QMS_IN;
}

static menuSound_t save_name(menuCommon_t *it)
{
    char name[PM_NAME];
    Q2PROX_Cp1251ToUtf8(pm.name_field->field.text, name, sizeof(name));
    size_t len = strlen(name);
    while (len && name[len - 1] == ' ') name[--len] = 0;
    char *start = name; while (*start == ' ') start++;
    if (!*start && pm.edit_kind != RENAME_ENTRY) {
        it->parent->status = (char *)tr("Enter a group name.", "Введи название раздела."); return QMS_BEEP;
    }
    pm_store_t *d = draft_store();
    int g = pm.edit_kind <= NEW_AND_ADD ? d->count : pm.group;
    if (pm.edit_kind != RENAME_ENTRY) {
        for (int i = 0; i < d->count; i++) if (i != g && !Q_stricmp(d->groups[i].name, start)) {
            Z_Free(d); it->parent->status = (char *)tr("A group with this name already exists.", "Раздел с таким названием уже есть."); return QMS_BEEP;
        }
        if (g >= PM_GROUPS) { Z_Free(d); return QMS_BEEP; }
        if (g == d->count) {
            d->count++;
            Q_strlcpy(d->groups[g].parent, pm.create_parent, sizeof(d->groups[g].parent));
        }
        Q_strlcpy(d->groups[g].name, start, sizeof(d->groups[g].name));
    } else {
        Q_strlcpy(d->groups[g].entries[pm.entry].alias, start, PM_NAME);
        if (pm.apply_field) d->groups[g].entries[pm.entry].apply_mode = pm.apply_field->curvalue;
    }
    bool ok = (pm.edit_kind != NEW_AND_ADD || append_entry(&d->groups[g])) && save_store(d);
    Z_Free(d);
    if (!ok) { it->parent->status = pm.message; return QMS_BEEP; }
    bool added = pm.edit_kind == NEW_AND_ADD;
    bool created = pm.edit_kind == NEW_GROUP;
    UI_PopMenu();
    if (added && uis.activeMenu == &pm.views[PICKER]) UI_PopMenu();
    if (added) show_added(g);
    else if (created) {
        menuCommon_t target = {.id = g};
        open_group(&target);
    }
    return QMS_OUT;
}

static menuSound_t move_entry(menuCommon_t *it)
{
    pm_store_t *d = draft_store();
    int index = pm.edit_kind == RENAME_ENTRY ? pm.entry : pm.group;
    int count = pm.edit_kind == RENAME_ENTRY ? d->groups[pm.group].count : d->count;
    int to = index + it->id;
    if (to < 0 || to >= count) { Z_Free(d); return QMS_BEEP; }
    if (pm.edit_kind == RENAME_ENTRY) {
        pm_entry_t tmp = d->groups[pm.group].entries[index];
        d->groups[pm.group].entries[index] = d->groups[pm.group].entries[to];
        d->groups[pm.group].entries[to] = tmp;
    } else {
        pm_group_t *tmp = UI_Malloc(sizeof(*tmp));
        *tmp = d->groups[index]; d->groups[index] = d->groups[to]; d->groups[to] = *tmp;
        Z_Free(tmp);
    }
    bool ok = save_store(d); Z_Free(d);
    if (!ok) { it->parent->status = pm.message; return QMS_BEEP; }
    if (pm.edit_kind == RENAME_ENTRY) pm.entry = to; else pm.group = to;
    it->parent->status = (char *)tr("Order saved.", "Порядок сохранён.");
    return QMS_MOVE;
}

static menuSound_t ask_delete(menuCommon_t *it)
{ UI_PushMenu(&pm.views[CONFIRM]); return QMS_IN; }

static menuSound_t delete_confirmed(menuCommon_t *it)
{
    pm_store_t *d = draft_store();
    bool entry = pm.edit_kind == RENAME_ENTRY;
    if (entry) {
        pm_group_t *g = &d->groups[pm.group];
        memmove(g->entries + pm.entry, g->entries + pm.entry + 1,
                 (g->count - pm.entry - 1) * sizeof(pm_entry_t));
        memset(&g->entries[--g->count], 0, sizeof(pm_entry_t));
    } else {
        memmove(d->groups + pm.group, d->groups + pm.group + 1,
                 (d->count - pm.group - 1) * sizeof(pm_group_t));
        memset(&d->groups[--d->count], 0, sizeof(pm_group_t));
    }
    bool ok = save_store(d); Z_Free(d);
    if (!ok) { it->parent->status = pm.message; return QMS_BEEP; }
    /* Avoid rebuilding pages whose group has just been deleted. */
    if (!entry) {
        while (uis.activeMenu && uis.activeMenu != &pm.views[ROOT] && own(uis.activeMenu)) {
            if (uis.activeMenu == &pm.views[GROUP]) pm.num_controls = 0;
            UI_PopMenu();
        }
    } else { UI_PopMenu(); UI_PopMenu(); }
    return QMS_OUT;
}

static menuSound_t custom_command(menuCommon_t *it)
{
    const pm_entry_t *e = &pm.store->groups[pm.group].entries[it->id];
    if (!strcmp(e->menu, "@quick")) {
        const q2prox_quick_command_t *q = quick_entry(e->key);
        if (!q) return QMS_BEEP;
        /* Resolve a trusted current catalog action, never execute DB text. */
        const char *cmd = q->browser_action && *q->browser_action ? q->browser_action : q->console_action;
        if (cmd && *cmd) { Cbuf_AddText(&cmd_buffer, cmd); Cbuf_AddText(&cmd_buffer, "\n"); }
    } else {
        if (!Cmd_Exists(e->key)) return QMS_BEEP;
        char text[PM_KEY + 2]; Q_snprintf(text, sizeof(text), "%s ", e->key);
        Q2PROX_ConsoleOpenWithText(text);
    }
    return QMS_IN;
}

static menuCommon_t *append_manual(menuFrameWork_t *m, const pm_entry_t *e, int index)
{
    if (strcmp(e->menu, "@cvar")) {
        action(m, entry_name(e), NULL, custom_command, index);
        menuCommon_t *row = m->items[m->nitems - 1];
        if (!strcmp(e->menu, "@quick")) {
            const q2prox_quick_command_t *q = quick_entry(e->key);
            if (!q) row->flags |= QMF_GRAYED;
            else { row->status = (char *)q->en_desc; row->status_ru = (char *)q->ru_desc_utf8; }
        } else {
            const char *desc = NULL, *usage = NULL;
            Q2PX_CmdCatalog_Describe(e->key, false, &desc, &usage); row->status = (char *)desc;
            Q2PX_CmdCatalog_Describe(e->key, true, &desc, &usage); row->status_ru = (char *)desc;
            if (!Cmd_Exists(e->key)) row->flags |= QMF_GRAYED;
        }
        return row;
    }
    cvar_t *cv = Cvar_FindVar(e->key);
    menuCommon_t *src = factory_control(e->key), *row = NULL;
    bool slider = e->style == PM_SLIDER || (e->style == PM_AUTO && src && src->type == MTYPE_SLIDER);
    if (e->style == PM_AUTO && src && !slider) {
        size_t size = 0;
        switch (src->type) {
        case MTYPE_FIELD: size = sizeof(menuField_t); break;
        case MTYPE_KEYBIND: size = sizeof(menuKeybind_t); break;
        case MTYPE_BITFIELD: case MTYPE_PAIRS: case MTYPE_STRINGS:
        case MTYPE_SPINCONTROL: case MTYPE_TOGGLE: size = sizeof(menuSpinControl_t); break;
        default: break;
        }
        if (size) {
            row = UI_Malloc(size); memcpy(row, src, size);
            row->name = UI_CopyString(entry_name(e)); row->name_ru = NULL;
            row->flags &= ~(QMF_HASFOCUS | QMF_HIDDEN | QMF_Q2PROX_GAME_ONLY);
            if (row->type == MTYPE_FIELD) row->flags |= QMF_CYRILLIC_FIELD;
            Menu_AddItem(m, row);
        }
    }
    if (!row && slider) {
        menuSlider_t *s = (menuSlider_t *)add(m, sizeof(*s), MTYPE_SLIDER, entry_name(e), NULL);
        if (e->style == PM_AUTO && src && src->type == MTYPE_SLIDER) {
            menuCommon_t generic = s->generic;
            memcpy(s, src, sizeof(*s)); s->generic = generic;
        }
        s->cvar = cv; s->minvalue = e->minimum; s->maxvalue = e->maximum; s->step = e->step;
        if (!s->valuefmt) s->valuefmt = "%.6g";
        s->valueprecision = -1; row = &s->generic;
    }
    if (!row && e->style == PM_TOGGLE) {
        static char *labels[] = {"Off", "On", NULL};
        static char *labels_ru[] = {"Нет", "Да", NULL};
        menuSpinControl_t *s = (menuSpinControl_t *)add(m, sizeof(*s), MTYPE_TOGGLE, entry_name(e), NULL);
        s->cvar = cv; s->itemnames = labels; s->itemnames_ru = labels_ru; s->numItems = 2;
        row = &s->generic;
    }
    if (!row) {
        menuField_t *f = (menuField_t *)add(m, sizeof(*f), MTYPE_FIELD, entry_name(e), NULL);
        f->cvar = cv; f->width = 20; row = &f->generic;
    }
    const q2prox_cvar_info_t *info = Q2PROX_CvarInfo_Find(e->key);
    apply_policy(row, e, src);
    if (info) { row->status = (char *)info->desc; row->status_ru = (char *)info->desc_ru; }
    if (!cv || (cv->flags & (CVAR_ROM | CVAR_NOSET | CVAR_PRIVATE))) row->flags |= QMF_GRAYED;
    if (cv) {
        if (row->type == MTYPE_BITFIELD || row->type == MTYPE_PAIRS || row->type == MTYPE_STRINGS ||
            row->type == MTYPE_SPINCONTROL || row->type == MTYPE_TOGGLE) {
            menuSpinControl_t *s = (menuSpinControl_t *)row; s->numItems = 0;
            while (s->itemnames[s->numItems]) s->numItems++;
        }
        void *items[] = {row}; menuFrameWork_t one = {.items = items, .nitems = 1}; Menu_Push(&one);
        pm.controls[pm.num_controls] = row; pm.control_entries[pm.num_controls] = index;
        value_snapshot(row, pm.before[pm.num_controls++], MAX_FIELD_TEXT);
    }
    return row;
}

static void manual_selected(const char *name, int kind)
{
    memset(&pm.pending, 0, sizeof(pm.pending));
    Q_strlcpy(pm.pending.menu, kind == 0 ? "@cvar" : kind == 1 ? "@command" : "@quick", sizeof(pm.pending.menu));
    Q_strlcpy(pm.pending.key, name, sizeof(pm.pending.key));
    Q_strlcpy(pm.pending.label, name, sizeof(pm.pending.label));
    pm.pending.maximum = pm.pending.step = 1;
    if (!kind) {
        menuCommon_t *src = factory_control(name);
        if (src) {
            Q_strlcpy(pm.pending.label, src->name, sizeof(pm.pending.label));
            Q_strlcpy(pm.pending.label_ru, src->name_ru ? src->name_ru : "", sizeof(pm.pending.label_ru));
            if (src->type == MTYPE_SLIDER) {
                const menuSlider_t *s = (menuSlider_t *)src;
                pm.pending.minimum = s->minvalue; pm.pending.maximum = s->maxvalue; pm.pending.step = s->step;
            }
        } else {
            cvar_t *cv = Cvar_FindVar(name); float n;
            pm.pending.style = cv && number_value(cv->string, &n) ? PM_NUMBER : PM_TEXT;
            if (pm.pending.style == PM_NUMBER) {
                pm.pending.minimum = min(0, n); pm.pending.maximum = max(100, n);
            }
        }
    } else if (kind == 2) {
        const q2prox_quick_command_t *q = quick_entry(name);
        if (q) {
            Q_strlcpy(pm.pending.label, q->en_title, sizeof(pm.pending.label));
            Q_strlcpy(pm.pending.label_ru, q->ru_title_utf8 ? q->ru_title_utf8 : "", sizeof(pm.pending.label_ru));
        }
    }
    pm.manual_entry = -1; pm.message[0] = 0;
    UI_PushMenu(&pm.views[CONTROL]);
}

static menuSound_t manual_search(menuCommon_t *it)
{
    pm.manual_group = it->parent == &pm.views[GROUP] ? pm.group : -1;
    pm.manual_entry = -1;
    CB_PickForMenu(manual_selected); return QMS_IN;
}

static menuField_t *edit_field(menuFrameWork_t *m, const char *en, const char *ru, const char *value, int width)
{
    menuField_t *f = (menuField_t *)add(m, sizeof(*f), MTYPE_FIELD, en, ru);
    f->width = width; IF_Init(&f->field, width, 63); IF_TextEvent(&f->field, value);
    return f;
}

static void build_apply_field(menuFrameWork_t *m, const pm_entry_t *e)
{
    pm.apply_field = NULL;
    menuCommon_t *src = custom_entry(e) ? factory_control(e->key) : resolve(e);
    if (custom_entry(e)) {
        if (strcmp(e->menu, "@cvar")) return;
    } else if (!src || !item_cvar(src) || src->type == MTYPE_KEYBIND ||
               src->parent->push != Menu_Push || src->parent->pop != Menu_Pop ||
               src->change || src->keydown || src->focus || (src->flags & QMF_AVFX_CUSTOM_PRESET_NAME)) return;
    static char *labels[] = {NULL, "Immediately", "On leaving group", NULL};
    static char *labels_ru[] = {NULL, "Сразу", "При выходе из раздела", NULL};
    bool factory_live = src && (src->flags & QMF_LIVEUPDATE);
    labels[0] = factory_live ? "Auto: immediately" : "Auto: on leaving";
    labels_ru[0] = factory_live ? "Авто: сразу" : "Авто: при выходе";
    menuSpinControl_t *s = (menuSpinControl_t *)add(m, sizeof(*s), MTYPE_SPINCONTROL,
        "Apply value", "Применение значения");
    s->itemnames = labels; s->itemnames_ru = labels_ru;
    s->numItems = PM_APPLY_MODES; s->curvalue = e->apply_mode;
    s->generic.status = "Auto inherits the factory control's apply mode. Without a factory control it applies on leaving. Immediately updates the game while editing this control; required engine restarts still apply.";
    s->generic.status_ru = "Авто берёт режим заводского контрола; если его нет — при выходе. «Сразу» меняет игровое значение по ходу настройки. Если самой переменной нужен перезапуск, это требование сохраняется.";
    pm.apply_field = s;
}

static void control_bounds_state(void)
{
    if (!pm.style_field) return;
    menuCommon_t *src = factory_control(pm.pending.key);
    int style = pm.style_field->curvalue;
    bool bounds = style == PM_SLIDER || style == PM_NUMBER ||
        (style == PM_AUTO && src && src->type == MTYPE_SLIDER);
    menuField_t *fields[] = {pm.minimum_field, pm.maximum_field, pm.step_field};
    for (int i = 0; i < 3; i++) {
        if (bounds) fields[i]->generic.flags &= ~QMF_GRAYED;
        else fields[i]->generic.flags |= QMF_GRAYED;
    }
}

static menuSound_t control_style_changed(menuCommon_t *it)
{ control_bounds_state(); return QMS_MOVE; }

static void build_control(menuFrameWork_t *m)
{
    const pm_entry_t *e = &pm.pending;
    add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, e->key, NULL);
    pm.name_field = edit_field(m, "Label (empty = original)", "Подпись (пусто = исходная)", e->alias, 24);
    build_apply_field(m, e);
    pm.style_field = NULL;
    if (!strcmp(e->menu, "@cvar")) {
        static char *styles[] = {"Factory control", "Slider", "On / Off (0 / 1)", "Number", "Text", NULL};
        static char *styles_ru[] = {"Как в заводском меню", "Ползунок", "Да / Нет (0 / 1)", "Число", "Текст", NULL};
        pm.style_field = (menuSpinControl_t *)add(m, sizeof(*pm.style_field), MTYPE_SPINCONTROL, "Control", "Элемент управления");
        pm.style_field->itemnames = styles; pm.style_field->itemnames_ru = styles_ru;
        pm.style_field->numItems = PM_STYLES; pm.style_field->curvalue = e->style;
        pm.style_field->generic.change = control_style_changed;
        char value[48];
        Q_snprintf(value, sizeof(value), "%.6g", e->minimum); pm.minimum_field = edit_field(m, "Minimum", "Минимум", value, 12);
        Q_snprintf(value, sizeof(value), "%.6g", e->maximum); pm.maximum_field = edit_field(m, "Maximum", "Максимум", value, 12);
        Q_snprintf(value, sizeof(value), "%.6g", e->step); pm.step_field = edit_field(m, "Step", "Шаг", value, 12);
        const q2prox_cvar_info_t *info = Q2PROX_CvarInfo_Find(e->key);
        if (info) {
            pm.name_field->generic.status = pm.style_field->generic.status = (char *)info->desc;
            pm.name_field->generic.status_ru = pm.style_field->generic.status_ru = (char *)info->desc_ru;
        }
        control_bounds_state();
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, "Limits apply to this control only.", "Границы действуют только для этого контрола.");
    } else if (!strcmp(e->menu, "@command")) {
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, "Opens the console with the command typed in.", "Открывает консоль с введённой командой.");
    }
    action(m, pm.manual_entry >= 0 ? "Save changes" : "Add to my group", pm.manual_entry >= 0 ? "Сохранить изменения" : "Добавить в свой раздел", manual_save, 0);
    if (pm.manual_entry >= 0) action(m, "Delete item...", "Удалить пункт...", ask_delete, 0);
    action(m, "Cancel", "Отмена", back, 0);
}

static menuSound_t manual_save(menuCommon_t *it)
{
    Q2PROX_Cp1251ToUtf8(pm.name_field->field.text, pm.pending.alias, sizeof(pm.pending.alias));
    if (pm.apply_field) pm.pending.apply_mode = pm.apply_field->curvalue;
    if (pm.style_field) {
        pm.pending.style = pm.style_field->curvalue;
        if (!number_value(pm.minimum_field->field.text, &pm.pending.minimum) ||
            !number_value(pm.maximum_field->field.text, &pm.pending.maximum) ||
            !number_value(pm.step_field->field.text, &pm.pending.step) ||
            !PM_ValidRange(pm.pending.minimum, pm.pending.maximum, pm.pending.step)) {
            it->parent->status = (char *)tr("Use finite numbers: minimum < maximum, step > 0 and no larger than the range.",
                "Нужны числа: минимум меньше максимума, шаг больше нуля и не больше диапазона.");
            return QMS_BEEP;
        }
    }
    if (pm.manual_group < 0 || pm.manual_group >= pm.store->count) {
        UI_PopMenu(); UI_PushMenu(&pm.views[PICKER]); return QMS_IN;
    }
    pm_store_t *d = draft_store(); bool ok;
    if (pm.manual_entry >= 0) {
        d->groups[pm.manual_group].entries[pm.manual_entry] = pm.pending;
        ok = save_store(d);
    } else ok = append_entry(&d->groups[pm.manual_group]) && save_store(d);
    Z_Free(d);
    if (!ok) { it->parent->status = pm.message; return QMS_BEEP; }
    int group = pm.manual_group; bool added = pm.manual_entry < 0;
    UI_PopMenu(); if (added) show_added(group);
    return QMS_IN;
}

static void append_control(menuFrameWork_t *m, const pm_entry_t *e, int index)
{
    if (custom_entry(e)) { append_manual(m, e, index); return; }
    menuCommon_t *src = resolve(e);
    size_t size = 0;
    bool usable = available(src);
    if (usable && src->parent->push == Menu_Push && src->parent->pop == Menu_Pop &&
        !src->change && !src->keydown && !src->focus &&
        !(src->flags & QMF_AVFX_CUSTOM_PRESET_NAME)) {
        switch (src->type) {
        case MTYPE_SLIDER: size = sizeof(menuSlider_t); break;
        case MTYPE_FIELD: size = sizeof(menuField_t); break;
        case MTYPE_KEYBIND: size = sizeof(menuKeybind_t); break;
        case MTYPE_BITFIELD: case MTYPE_PAIRS: case MTYPE_STRINGS:
        case MTYPE_SPINCONTROL: case MTYPE_TOGGLE: size = sizeof(menuSpinControl_t); break;
        case MTYPE_ACTION: size = sizeof(menuAction_t); break;
        default: break;
        }
    }
    if (!size) {
        char label[256];
        Q_snprintf(label, sizeof(label), "%s%s", entry_name(e), usable ? " ..." :
                   tr(" [unavailable]", " [недоступно]"));
        action(m, label, NULL, source_link, index);
        menuCommon_t *it = m->items[m->nitems - 1];
        if (!usable) it->flags |= QMF_GRAYED;
        it->status = (char *)tr("Open the original editor. Manage items to rename or remove this link.",
            "Открыть исходный редактор. Изменить или удалить ссылку можно через «Управление пунктами»." );
        return;
    }
    menuCommon_t *copy = UI_Malloc(size);
    memcpy(copy, src, size);
    copy->name = UI_CopyString(e->alias[0] ? e->alias : src->name);
    copy->name_ru = e->alias[0] ? NULL : src->name_ru ? UI_CopyString(src->name_ru) : NULL;
    copy->flags &= ~(QMF_HASFOCUS | QMF_HIDDEN | QMF_Q2PROX_GAME_ONLY);
    if (copy->type == MTYPE_FIELD) copy->flags |= QMF_CYRILLIC_FIELD;
    if (item_cvar(copy) && copy->type != MTYPE_KEYBIND) apply_policy(copy, e, src);
    Menu_AddItem(m, copy);
    if (copy->type != MTYPE_ACTION) {
        if (copy->type == MTYPE_BITFIELD || copy->type == MTYPE_PAIRS ||
            copy->type == MTYPE_STRINGS || copy->type == MTYPE_SPINCONTROL || copy->type == MTYPE_TOGGLE) {
            menuSpinControl_t *s = (menuSpinControl_t *)copy;
            s->numItems = 0;
            while (s->itemnames[s->numItems]) s->numItems++;
        }
        void *items[] = {copy};
        menuFrameWork_t one = {.items = items, .nitems = 1};
        Menu_Push(&one);
        pm.controls[pm.num_controls] = copy;
        pm.control_entries[pm.num_controls] = index;
        value_snapshot(copy, pm.before[pm.num_controls], MAX_FIELD_TEXT);
        pm.num_controls++;
    }
}

static menuSound_t mounted_open(menuCommon_t *it)
{ return open_group(it); }

const char *UI_PersonalMenuLink(const menuCommon_t *item)
{
    if (item->activate == mounted_open || item->activate == open_group)
        return pm.views[GROUP].name;
    if (item->activate == mounted_more)
        return pm.views[PARENT_LIST].name;
    if (item->activate == source_link) {
        const pm_entry_t *entry = &pm.store->groups[pm.group].entries[item->id];
        const menuCommon_t *source = resolve(entry);
        if (available(source))
            return source->parent->name;
    }
    return NULL;
}

static void personal_search_open(ui_search_location_t loc, const char *name)
{
    if (!pm.store || loc.page < 0 || loc.page >= pm.store->count) return;
    pm_group_t *group = &pm.store->groups[loc.page];
    if (loc.row >= group->count) return;
    UI_PushMenu(&pm.views[ROOT]);
    if (uis.activeMenu != &pm.views[ROOT]) return;
    pm.group = loc.page;
    pm.page[MANAGE] = 0;
    pm.page[GROUP] = max(0, loc.row) / PM_PAGE;
    UI_PushMenu(&pm.views[GROUP]);
    if (loc.row < 0 || uis.activeMenu != &pm.views[GROUP]) return;
    int index = loc.row % PM_PAGE;
    if (index < uis.activeMenu->nitems) {
        menuCommon_t *it = uis.activeMenu->items[index];
        if (UI_IsItemSelectable(it)) {
            Menu_SetFocus(it);
            if (UI_MenuLinkTarget(it)) Menu_SelectItem(uis.activeMenu);
        }
    }
}

void UI_PersonalSearchCatalog(void)
{
    if (!pm.store) return;
    for (int g = 0; g < pm.store->count; g++) {
        const pm_group_t *group = &pm.store->groups[g];
        ui_search_location_t loc = {.page=g, .row=-1};
        UI_SearchCatalogRow(tr("My menus", "Моё меню"), group->name, NULL, NULL, loc, personal_search_open);
        for (int i = 0; i < group->count; i++) {
            const pm_entry_t *e = &group->entries[i];
            menuCommon_t *src = resolve(e);
            const char *en = e->alias[0] ? e->alias : src ? src->name : e->label;
            const char *ru = e->alias[0] ? NULL : src ? src->name_ru : e->label_ru;
            loc.row = i;
            UI_SearchCatalogRow(group->name, en, ru, custom_entry(e) ? e->key : NULL, loc, personal_search_open);
        }
    }
}

static bool mountable(menuFrameWork_t *m)
{
    return m && m->name && !own(m) && m->push == Menu_Push && m->pop == Menu_Pop &&
        (!m->draw || m->draw == Menu_Draw);
}

static menuSound_t mounted_more(menuCommon_t *it)
{
    Q_strlcpy(pm.mount_parent, it->parent->name, sizeof(pm.mount_parent));
    pm.page[PARENT_LIST] = 0; UI_PushMenu(&pm.views[PARENT_LIST]); return QMS_IN;
}

/* A locale-independent key, including visible section headings. Personal
 * links are not anchors: moving/renaming a group cannot form an order cycle. */
static bool anchor_key(const menuCommon_t *it, char *key, size_t size)
{
    if (!it || (it->flags & QMF_HIDDEN) || it->activate == mounted_open ||
        it->activate == mounted_more || it->activate == mounted_category || !it->name || !*it->name) return false;
    if (it->type == MTYPE_SEPARATOR || it->type == MTYPE_STATIC) {
        int n = Q_snprintf(key, size, "heading:%d:%s", it->type, it->name);
        return n > 0 && n < (int)size;
    }
    return item_key(it, key, size);
}

static int anchor_index(menuFrameWork_t *m, const char *key)
{
    if (!m || !*key) return -1;
    int found = -1;
    for (int i = 0; i < m->nitems; i++) {
        char current[PM_KEY];
        if (!anchor_key(m->items[i], current, sizeof(current)) || strcmp(current, key)) continue;
        if (found >= 0) return -1; /* A changed factory must never silently retarget. */
        found = i;
    }
    return found;
}

static bool factory_section(const menuCommon_t *it)
{
    return it && it->type == MTYPE_SEPARATOR && (it->flags & QMF_SECTION_HEADER) &&
        !(it->flags & QMF_HIDDEN) && it->activate != mounted_category;
}

static int section_index(menuFrameWork_t *m, const char *key)
{
    int at = anchor_index(m, key);
    return at >= 0 && factory_section(m->items[at]) ? at : -1;
}

static int section_end(menuFrameWork_t *m, int first)
{
    for (int i = first + 1; i < m->nitems; i++)
        if (factory_section(m->items[i])) return i;
    return m->nitems;
}

/* Move just the newly appended owned row, preserving all factory objects. */
static void insert_last(menuFrameWork_t *m, int at)
{
    if (at < 0 || at >= m->nitems - 1) return;
    void *row = m->items[m->nitems - 1];
    memmove(m->items + at + 1, m->items + at, (m->nitems - at - 1) * sizeof(void *));
    m->items[at] = row;
}

static void mount_link(menuFrameWork_t *m, int group, bool overflow, int at)
{
    if (overflow) action(m, "More personal groups...", "Ещё личные разделы...", mounted_more, 0);
    else action(m, pm.store->groups[group].name, NULL, mounted_open, group);
    menuCommon_t *row = m->items[m->nitems - 1];
    row->status = UI_CopyString("Open your personal menu. Enable Edit My menus in Menu settings to show its layout tools.");
    row->status_ru = UI_CopyString("Открыть личное меню. Для изменения его состава включи «Редактировать моё меню» в настройках меню.");
    insert_last(m, at);
}

/* Categories own placement; their members cannot independently move the
 * shared heading. The bounded projection retains the existing overflow list. */
void UI_PersonalCompose(menuFrameWork_t *m)
{
    if (!pm.store || !mountable(m)) return;
    char focused_group[PM_NAME] = "";
    bool focused_more = false;
    for (int i = 0; i < m->nitems;) {
        menuCommon_t *it = m->items[i];
        if (it->activate != mounted_open && it->activate != mounted_more &&
            it->activate != mounted_category) { i++; continue; }
        /* These rows are replaced on every push/pop. Preserve selection by
         * group name, not the old pointer/index: other groups can move or be
         * removed while an editor is open. Deleted links must not retarget. */
        if (it->flags & QMF_HASFOCUS) {
            if (it->activate == mounted_open)
                Q_strlcpy(focused_group, it->name, sizeof(focused_group));
            else if (it->activate == mounted_more)
                focused_more = true;
        }
        if (uis.mouseTracker == it) uis.mouseTracker = NULL;
        Z_Free(it->name); Z_Free(it->name_ru); Z_Free(it->status); Z_Free(it->status_ru); Z_Free(it);
        memmove(m->items + i, m->items + i + 1, (--m->nitems - i) * sizeof(void *));
    }
    int visible[5], count = 0;
    for (int i = 0; i < pm.store->count; i++) {
        if (!strcmp(pm.store->groups[i].parent, m->name)) visible[count++] = i;
        if (count == q_countof(visible)) break;
    }
    for (int i = 0; i < count; i++) {
        const pm_group_t *g = &pm.store->groups[visible[i]];
        if (g->category) continue;
        int at = anchor_index(m, g->before);
        if (g->section[0]) {
            int first = section_index(m, g->section);
            int end = first >= 0 ? section_end(m, first) : m->nitems;
            if (first < 0 || at <= first || at >= end) at = end;
        }
        mount_link(m, visible[i], i == 4, at);
    }
    for (int c = 0; c < pm.store->category_count; c++) {
        const pm_category_t *category = &pm.store->categories[c];
        bool heading = false;
        for (int i = 0; i < count; i++) {
            if (pm.store->groups[visible[i]].category != c + 1) continue;
            /* Custom headings start a whole block, never split a factory section. */
            int at = section_index(m, category->before);
            if (!heading) {
                menuCommon_t *row = add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, category->name, NULL);
                row->flags |= QMF_SECTION_HEADER; row->activate = mounted_category;
                insert_last(m, at); heading = true;
            }
            mount_link(m, visible[i], i == 4, section_index(m, category->before));
        }
    }
    for (int i = 0; i < m->nitems; i++) {
        menuCommon_t *it = m->items[i];
        if ((focused_more && it->activate == mounted_more) ||
            (focused_group[0] && it->activate == mounted_open &&
             !strcmp(it->name, focused_group))) {
            Menu_SetFocus(it);
            break;
        }
    }
}

static menuSound_t remove_group(menuCommon_t *it)
{
    pm.edit_kind = RENAME_GROUP; return ask_delete(it);
}

static menuSound_t placement(menuCommon_t *it)
{ UI_PushMenu(&pm.views[PLACEMENT]); return QMS_IN; }

static bool set_parent(int group, const char *name)
{
    if (group < 0 || group >= pm.store->count || strlen(name) >= sizeof(pm.store->groups[group].parent)) return false;
    pm_store_t *d = draft_store();
    if (strcmp(d->groups[group].parent, name)) {
        d->groups[group].before[0] = d->groups[group].section[0] = 0;
        d->groups[group].category = 0;
    }
    Q_strlcpy(d->groups[group].parent, name, sizeof(d->groups[group].parent));
    bool ok = save_store(d); Z_Free(d); return ok;
}

static menuSound_t parent_pick(menuCommon_t *it)
{
    if (!set_parent(it->id, pm.mount_parent)) { it->parent->status = pm.message; return QMS_BEEP; }
    pm.group = it->id;
    pm.placing_group = -1;
    UI_PopMenu(); return category_menu(NULL);
}

static menuSound_t placement_main(menuCommon_t *it)
{
    if (!set_parent(pm.group, "main")) { it->parent->status = pm.message; return QMS_BEEP; }
    UI_PopMenu(); return category_menu(NULL);
}

static menuSound_t placement_remove(menuCommon_t *it)
{
    if (!set_parent(pm.group, "")) { it->parent->status = pm.message; return QMS_BEEP; }
    UI_PopMenu(); return QMS_IN;
}

static menuSound_t placement_choose(menuCommon_t *it)
{
    pm.placing_group = pm.group;
    Cvar_SetInteger(personal_edit, 1, FROM_MENU);
    UI_PushMenu(UI_FindMenu("main")); return QMS_IN;
}

static void category_label(const pm_group_t *g, char *out, size_t size)
{
    if (g->category) Q_strlcpy(out, pm.store->categories[g->category - 1].name, size);
    else if (g->section[0]) {
        menuFrameWork_t *m = UI_FindMenu(g->parent);
        int at = section_index(m, g->section);
        Q_strlcpy(out, at >= 0 ? Menu_ResolveName(m->items[at]) :
            tr("Factory category unavailable", "Заводская категория недоступна"), size);
    } else Q_strlcpy(out, tr("No category", "Без категории"), size);
}

static menuSound_t category_menu(menuCommon_t *it)
{
    pm.page[CATEGORY] = 0;
    UI_PushMenu(&pm.views[CATEGORY]); return QMS_IN;
}

static void detach_category(pm_store_t *d, pm_group_t *g)
{
    if (g->category) Q_strlcpy(g->before, d->categories[g->category - 1].before, PM_KEY);
    else if (g->section[0]) {
        menuFrameWork_t *source = UI_FindMenu(g->parent);
        int first = section_index(source, g->section);
        int end = first >= 0 ? section_end(source, first) : -1;
        g->before[0] = 0;
        if (end >= 0 && end < source->nitems) anchor_key(source->items[end], g->before, PM_KEY);
    }
    g->category = 0; g->section[0] = 0;
}

static menuSound_t category_pick(menuCommon_t *it)
{
    if (it->id < -1 || it->id >= PM_PAGE) return QMS_BEEP;
    pm_store_t *d = draft_store(); pm_group_t *g = &d->groups[pm.group];
    detach_category(d, g);
    if (it->id >= 0) {
        int choice = pm.category_choices[it->id];
        g->before[0] = 0;
        if (choice > 0) {
            g->category = choice;
            Q_strlcpy(g->parent, d->categories[choice - 1].parent, sizeof(g->parent));
        } else Q_strlcpy(g->section, pm.position_keys[it->id], PM_KEY);
    }
    bool ok = save_store(d); Z_Free(d);
    if (!ok) { it->parent->status = pm.message; return QMS_BEEP; }
    UI_PopMenu(); return QMS_IN;
}

static menuSound_t category_edit_menu(menuCommon_t *it)
{
    pm.category_edit = it->id;
    UI_PushMenu(&pm.views[CATEGORY_EDIT]); return QMS_IN;
}

static menuSound_t category_save(menuCommon_t *it)
{
    char name[PM_NAME]; Q2PROX_Cp1251ToUtf8(pm.name_field->field.text, name, sizeof(name));
    size_t len = strlen(name); while (len && name[len - 1] == ' ') name[--len] = 0;
    char *start = name; while (*start == ' ') start++;
    if (!*start) { it->parent->status = (char *)tr("Enter a category name.", "Введи название категории."); return QMS_BEEP; }
    pm_store_t *d = draft_store(); int c = pm.category_edit;
    bool creating = c < 0;
    const char *parent = creating ? d->groups[pm.group].parent : d->categories[c].parent;
    for (int i = 0; i < d->category_count; i++) if (i != c && !strcmp(d->categories[i].parent, parent) &&
        !Q_stricmp(d->categories[i].name, start)) {
        Z_Free(d); it->parent->status = (char *)tr("This category exists. Select it from the list.",
            "Такая категория уже есть. Выбери её из списка."); return QMS_BEEP;
    }
    if (creating) {
        if (!*parent || d->category_count == PM_CATEGORIES) { Z_Free(d); return QMS_BEEP; }
        c = d->category_count++;
        Q_strlcpy(d->categories[c].parent, parent, sizeof(d->categories[c].parent));
        pm_group_t *g = &d->groups[pm.group];
        g->category = c + 1; g->before[0] = g->section[0] = 0;
    }
    Q_strlcpy(d->categories[c].name, start, PM_NAME);
    bool ok = save_store(d); Z_Free(d);
    if (!ok) { it->parent->status = pm.message; return QMS_BEEP; }
    UI_PopMenu();
    if (creating) return position_menu(NULL);
    return QMS_IN;
}

static menuSound_t category_ask_delete(menuCommon_t *it)
{ UI_PushMenu(&pm.views[CATEGORY_CONFIRM]); return QMS_IN; }

static menuSound_t category_delete(menuCommon_t *it)
{
    pm_store_t *d = draft_store(); int c = pm.category_edit;
    if (c < 0 || c >= d->category_count) { Z_Free(d); return QMS_BEEP; }
    for (int i = 0; i < d->count; i++) {
        pm_group_t *g = &d->groups[i];
        if (g->category == c + 1) detach_category(d, g);
        else if (g->category > c + 1) g->category--;
    }
    memmove(d->categories + c, d->categories + c + 1, (--d->category_count - c) * sizeof(pm_category_t));
    memset(&d->categories[d->category_count], 0, sizeof(pm_category_t));
    bool ok = save_store(d); Z_Free(d);
    if (!ok) { it->parent->status = pm.message; return QMS_BEEP; }
    UI_PopMenu(); UI_PopMenu(); return QMS_IN;
}

static void build_categories(menuFrameWork_t *m)
{
    const pm_group_t *g = &pm.store->groups[pm.group];
    menuFrameWork_t *source = UI_FindMenu(g->parent);
    int count = pm.store->category_count;
    for (int i = 0; source && i < source->nitems; i++) {
        char key[PM_KEY];
        if (factory_section(source->items[i]) && anchor_key(source->items[i], key, sizeof(key)) &&
            section_index(source, key) == i) count++;
    }
    int pages = max(1, (count + PM_PAGE - 1) / PM_PAGE);
    pm.page[CATEGORY] = min(max(pm.page[CATEGORY], 0), pages - 1);
    Q_snprintf(pm.titles[CATEGORY], sizeof(pm.titles[CATEGORY]), tr("Category (%d/%d)", "Категория (%d/%d)"), pm.page[CATEGORY] + 1, pages);
    char line[384], label[PM_NAME]; category_label(g, label, sizeof(label));
    Q_snprintf(line, sizeof(line), tr("Currently: %s", "Сейчас: %s"), label);
    add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, line, NULL);
    add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, "Joining uses the category's existing location.",
        "Меню переместится к выбранной категории.");
    action(m, "No category (separate item)", "Без категории (отдельный пункт)", category_pick, -1);
    if (pm.store->category_count < PM_CATEGORIES)
        action(m, "Create a category...", "Создать категорию...", category_edit_menu, -1);
    if (g->category) action(m, "Rename / delete this category...", "Переименовать / удалить эту категорию...", category_edit_menu, g->category - 1);
    int first = pm.page[CATEGORY] * PM_PAGE, n = 0;
    for (int i = 0; source && i < source->nitems; i++) {
        char key[PM_KEY]; menuCommon_t *row = source->items[i];
        if (!factory_section(row) || !anchor_key(row, key, sizeof(key)) || section_index(source, key) != i) continue;
        int slot = n++ - first; if (slot < 0 || slot >= PM_PAGE) continue;
        pm.category_choices[slot] = 0; Q_strlcpy(pm.position_keys[slot], key, PM_KEY);
        Q_snprintf(line, sizeof(line), tr("Factory: %s", "Заводская: %s"), Menu_ResolveName(row));
        action(m, line, NULL, category_pick, slot);
    }
    for (int c = 0; c < pm.store->category_count; c++) {
        int slot = n++ - first; if (slot < 0 || slot >= PM_PAGE) continue;
        const pm_category_t *cat = &pm.store->categories[c];
        menuFrameWork_t *parent = UI_FindMenu(cat->parent);
        const char *parent_name = !strcmp(cat->parent, "main") ? tr("Main menu", "Главное меню") :
            parent && Menu_ResolveTitle(parent) ? Menu_ResolveTitle(parent) : cat->parent;
        pm.category_choices[slot] = c + 1;
        Q_snprintf(line, sizeof(line), "%s (%s)", cat->name, parent_name);
        action(m, line, NULL, category_pick, slot);
        menuCommon_t *row = m->items[m->nitems - 1];
        int at = section_index(parent, cat->before);
        if (at >= 0) {
            const menuCommon_t *heading = parent->items[at];
            Q_snprintf(pm.category_status[slot], sizeof(pm.category_status[slot]),
                "Join before %s. This menu adopts the category's page and position; other members stay here.", heading->name);
            Q_snprintf(pm.category_status_ru[slot], sizeof(pm.category_status_ru[slot]),
                "Присоединиться перед «%s». Это меню принимает страницу и место категории; остальные меню остаются здесь.",
                heading->name_ru ? heading->name_ru : heading->name);
        } else {
            Q_strlcpy(pm.category_status[slot], "Join at the end of this category's page. This menu adopts its location; other members stay here.", sizeof(pm.category_status[slot]));
            Q_strlcpy(pm.category_status_ru[slot], "Присоединиться в конце страницы категории. Это меню принимает её положение; остальные меню остаются здесь.", sizeof(pm.category_status_ru[slot]));
        }
        row->status = pm.category_status[slot];
        row->status_ru = pm.category_status_ru[slot];
    }
    if (pm.page[CATEGORY] > 0) action(m, "Previous page", "Предыдущая страница", page, -1);
    if (pm.page[CATEGORY] + 1 < pages) action(m, "Next page", "Следующая страница", page, 1);
    action(m, "Back", "Назад", back, 0);
}

static menuSound_t position_menu(menuCommon_t *it)
{
    pm.page[POSITION] = 0;
    UI_PushMenu(&pm.views[POSITION]); return QMS_IN;
}

static menuSound_t position_pick(menuCommon_t *it)
{
    if (it->id < -1 || it->id >= PM_PAGE) return QMS_BEEP;
    pm_store_t *d = draft_store();
    pm_group_t *g = &d->groups[pm.group];
    char *before = g->category ? d->categories[g->category - 1].before : g->before;
    Q_strlcpy(before, it->id < 0 ? "" : pm.position_keys[it->id], PM_KEY);
    bool ok = save_store(d); Z_Free(d);
    if (!ok) { it->parent->status = pm.message; return QMS_BEEP; }
    UI_PopMenu(); return QMS_IN;
}

static void position_label(const pm_group_t *g, char *out, size_t size)
{
    menuFrameWork_t *source = g->parent[0] ? UI_FindMenu(g->parent) : NULL;
    const char *before = g->category ? pm.store->categories[g->category - 1].before : g->before;
    int at = anchor_index(source, before);
    if (at >= 0) Q_snprintf(out, size, tr("Before: %s", "Перед: %s"), Menu_ResolveName(source->items[at]));
    else Q_strlcpy(out, before[0] ? tr("At end (original item unavailable)", "В конце (исходный пункт недоступен)") :
        g->section[0] ? tr("At end of category", "В конце категории") : tr("At end", "В конце"), size);
}

static bool position_allowed(menuFrameWork_t *m, int i, const pm_group_t *g)
{
    if (g->category) return factory_section(m->items[i]);
    if (!g->section[0]) return true;
    int first = section_index(m, g->section);
    return first >= 0 && i > first && i < section_end(m, first);
}

static void build_position(menuFrameWork_t *m)
{
    const pm_group_t *g = &pm.store->groups[pm.group];
    menuFrameWork_t *source = g->parent[0] ? UI_FindMenu(g->parent) : NULL;
    int count = 0;
    /* Count only distinct, currently visible factory anchors. */
    for (int i = 0; source && i < source->nitems; i++) {
        char key[PM_KEY];
        if (position_allowed(source, i, g) && anchor_key(source->items[i], key, sizeof(key)) && anchor_index(source, key) == i) count++;
    }
    int pages = max(1, (count + PM_PAGE - 1) / PM_PAGE);
    pm.page[POSITION] = min(max(pm.page[POSITION], 0), pages - 1);
    Q_snprintf(pm.titles[POSITION], sizeof(pm.titles[POSITION]), tr("Insert before which item? (%d/%d)", "Перед каким пунктом? (%d/%d)"), pm.page[POSITION] + 1, pages);
    if (g->category) Q_snprintf(pm.titles[POSITION], sizeof(pm.titles[POSITION]), tr("Category position (%d/%d)", "Положение категории (%d/%d)"), pm.page[POSITION] + 1, pages);
    add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
        g->category ? pm.store->categories[g->category - 1].name : g->name, NULL);
    const char *parent = !strcmp(g->parent, "main") ? tr("Main menu", "Главное меню") :
        source && Menu_ResolveTitle(source) ? Menu_ResolveTitle(source) : g->parent;
    add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, parent, NULL);
    char line[256]; position_label(g, line, sizeof(line));
    add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, line, NULL);
    if (g->category) add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
        "Moves ALL menus in this shared category.", "Переместятся ВСЕ меню этой общей категории.");
    action(m, "At end", "В конце", position_pick, -1);
    int first = pm.page[POSITION] * PM_PAGE, n = 0;
    for (int i = 0; source && i < source->nitems; i++) {
        menuCommon_t *row = source->items[i]; char key[PM_KEY];
        if (!position_allowed(source, i, g) || !anchor_key(row, key, sizeof(key)) || anchor_index(source, key) != i) continue;
        int ordinal = n++;
        if (ordinal < first || ordinal >= first + PM_PAGE) continue;
        Q_strlcpy(pm.position_keys[ordinal - first], key, PM_KEY);
        Q_snprintf(line, sizeof(line), tr("Before: %s", "Перед: %s"), Menu_ResolveName(row));
        action(m, line, NULL, position_pick, ordinal - first);
    }
    if (pm.page[POSITION] > 0) action(m, "Previous page", "Предыдущая страница", page, -1);
    if (pm.page[POSITION] + 1 < pages) action(m, "Next page", "Следующая страница", page, 1);
    action(m, "Back", "Назад", back, 0);
}

static void group_pop(menuFrameWork_t *m) { commit_controls(); }

static void help(menuCommon_t *item, const char *en, const char *ru)
{ item->status = (char *)en; item->status_ru = (char *)ru; }

/* The ordinary menu renderer uses these same descriptions for keyboard-focus
 * footer hints and delayed mouse tooltips. Strings are borrowed, like cloned
 * factory descriptions; clear_items never frees them. */
static void editor_help(menuFrameWork_t *m)
{
    static const struct {
        menuSound_t (*activate)(menuCommon_t *);
        const char *en, *ru;
    } hints[] = {
        {back, "Return to the previous page. Unsaved text is discarded; changes already saved remain.",
            "Вернуться на предыдущую страницу. Несохранённый текст отменяется; уже сохранённые изменения остаются."},
        {page, "Show the next or previous page without changing the saved order.",
            "Показать следующую или предыдущую страницу. Сохранённый порядок пунктов не меняется."},
        {open_group, "Open this personal menu. Its settings work normally; layout tools appear only in editing mode.",
            "Открыть это личное меню. Настройки работают как обычно; инструменты изменения состава появляются только в режиме редактирования."},
        {edit_group, "Create or rename a personal menu. Its name is independent of factory menus and accepts Russian text.",
            "Создать или переименовать личное меню. Название независимо от заводских меню; можно вводить по-русски."},
        {edit_entry, "Edit this personal item's label, order or removal. Manual controls also have type and range settings.",
            "Изменить подпись, порядок или удалить этот личный пункт. Для ручного контрола также доступны тип и диапазон значений."},
        {manage, "Choose a personal item to rename, move or remove. Original factory items stay unchanged.",
            "Выбрать личный пункт для переименования, перестановки или удаления. Исходные заводские пункты сохраняются."},
        {add_help, "Show how to add settings and submenu links with + or Insert while menu editing is enabled.",
            "Показать, как добавлять настройки и ссылки на подменю кнопкой + или клавишей Insert в режиме редактирования."},
        {choose_source, "Open the source menu. Use + beside a row or Insert to add it to one of your personal menus.",
            "Открыть исходное меню. Нажми + рядом со строкой или Insert, чтобы добавить её в одно из своих меню."},
        {edit_settings, "Open Menu settings at Edit My menus. Editing starts OFF each launch; your saved menus remain.",
            "Открыть «Настройки меню» на переключателе «Редактировать моё меню». После запуска редактирование выключено; сохранённые меню остаются."},
        {added_open, "Open the personal menu containing the item just added.",
            "Открыть личное меню, в которое только что добавлен пункт."},
        {source_link, "Open the original editor for this setting. The personal menu contains only a shortcut to it.",
            "Открыть исходный редактор этой настройки. В личном меню хранится только ссылка на него."},
        {pick_group, "Add the selected setting or submenu to this personal menu and save the layout.",
            "Добавить выбранную настройку или подменю в это личное меню и сохранить состав."},
        {save_name, "Save the entered name or label. An empty item label restores its original text.",
            "Сохранить введённое название или подпись. Пустая подпись пункта возвращает исходный текст."},
        {ask_delete, "Open a confirmation before removing this personal item or menu. Game setting values are preserved.",
            "Открыть подтверждение удаления личного пункта или меню. Значения игровых настроек сохраняются."},
        {manual_search, "Search all variables and commands in the Cvar Browser, in Russian or English. Selecting a command does not run it.",
            "Найти переменную или команду через Cvar Browser по русскому или английскому названию. Выбор команды не запускает её."},
        {manual_save, "Save this personal control's label, type, apply mode and limits. This does not change the variable's current value.",
            "Сохранить подпись, тип, режим применения и границы личного контрола. Текущее значение переменной при этом не меняется."},
        {placement, "Choose the parent page, category and position of this personal menu. Factory menu files stay unchanged.",
            "Выбрать родительскую страницу, категорию и место этого личного меню. Заводские файлы меню не меняются."},
        {parent_pick, "Place this personal menu on the page you selected, then choose a category. Its old placement is replaced.",
            "Разместить это личное меню на выбранной странице, затем выбрать категорию. Прежнее размещение заменяется."},
        {placement_main, "Place this menu on the main page and choose a category. Other menus and categories do not move.",
            "Разместить это меню на главной странице и выбрать категорию. Остальные меню и категории не перемещаются."},
        {placement_remove, "Remove this menu's link from its parent page. The menu remains accessible in My menus, with all its settings.",
            "Убрать ссылку с родительской страницы. Само меню со всеми настройками останется доступно в «Моё меню»."},
        {placement_choose, "Open the desired parent page and press Place here or Insert. Only this menu changes parent; shared categories stay in place.",
            "Открой нужную родительскую страницу и нажми «Разместить здесь» или Insert. Перемещается только это меню; общие категории остаются на месте."},
        {category_menu, "Use a factory category, join an existing personal category or create one. Joining adopts its location without moving other members.",
            "Выбрать заводскую категорию, присоединиться к личной или создать новую. Добавляемое меню принимает её положение; остальные меню не сдвигаются."},
        {category_save, "Save the category name. Renaming a shared category changes the heading for all its menus.",
            "Сохранить название категории. Переименование общей категории меняет заголовок у всех входящих в неё меню."},
        {category_ask_delete, "Ask before deleting the shared category. Its menus will remain as separate entries near the same place.",
            "Запросить подтверждение удаления общей категории. Её меню останутся отдельными пунктами рядом с прежним местом."},
        {category_delete, "Delete only the category heading. Keep every member menu and its settings as separate nearby entries.",
            "Удалить только заголовок категории. Все её меню и настройки сохранятся рядом отдельными пунктами."}
    };
    for (int i = 0; i < m->nitems; i++) {
        menuCommon_t *it = m->items[i];
        for (size_t j = 0; j < q_countof(hints); j++)
            if (!it->status && it->activate == hints[j].activate) help(it, hints[j].en, hints[j].ru);
        if (it->activate == move_entry) help(it,
            pm.edit_kind == RENAME_ENTRY ? "Move this item one position in its personal menu. The new order is saved immediately." :
                "Move this menu one position in the personal-menu list. Menus sharing one placement follow this order; category location does not change.",
            pm.edit_kind == RENAME_ENTRY ? "Переместить пункт на одну позицию в личном меню. Новый порядок сохраняется сразу." :
                "Переместить меню на одну позицию в списке личных меню. Этот порядок действует при общем размещении; положение категории не меняется.");
        if (it->activate == remove_group || it->activate == delete_confirmed) help(it,
            pm.edit_kind == RENAME_ENTRY && it->activate == delete_confirmed ? "Remove this personal item. Its original factory control and game value remain." :
                "Delete the personal menu and its saved item list. Factory menus and current game setting values remain.",
            pm.edit_kind == RENAME_ENTRY && it->activate == delete_confirmed ? "Удалить этот личный пункт. Исходный заводской контрол и игровое значение сохранятся." :
                "Удалить личное меню и сохранённый список его пунктов. Заводские меню и текущие значения игровых настроек сохранятся.");
        if (it->activate == category_edit_menu) help(it,
            it->id < 0 ? "Create a reusable category on this page and put this menu into it. You will choose the category position next." :
                "Rename or delete this shared category. The operation applies to its heading for every member menu.",
            it->id < 0 ? "Создать общую категорию на этой странице и поместить в неё это меню. Далее выбирается положение категории." :
                "Переименовать или удалить общую категорию. Изменение заголовка относится ко всем входящим в неё меню.");
        if (it->activate == category_pick && !it->status) help(it,
            it->id < 0 ? "Leave the category and keep this menu near its former location as a separate entry. Other members stay put." :
                "Place this menu inside the selected factory category. Its former independent position is replaced; factory items do not move.",
            it->id < 0 ? "Выйти из категории и оставить это меню рядом отдельным пунктом. Остальные меню категории останутся на месте." :
                "Поместить меню внутрь выбранной заводской категории. Прежнее отдельное положение заменяется; заводские пункты не перемещаются.");
        if (it->activate == position_menu || it->activate == position_pick) {
            bool shared = pm.group >= 0 && pm.group < pm.store->count && pm.store->groups[pm.group].category;
            help(it, shared ? "Choose the location of the entire shared category. ALL member menus move with it." :
                    "Choose the location of this menu before another item or at the end. Inside a factory category, the choice stays within that category.",
                shared ? "Выбрать место всей общей категории. Вместе с ней переместятся ВСЕ входящие в неё меню." :
                    "Выбрать место этого меню перед другим пунктом или в конце. В заводской категории выбор ограничен её границами.");
        }
        if (m == &pm.views[CONTROL] && editing() && pm.name_field) {
            if (it == &pm.name_field->generic) help(it,
                "Personal label for this control. Leave empty to use the original name. Russian text is supported.",
                "Личная подпись этого контрола. Оставь пустой для исходного названия. Можно вводить по-русски.");
            if (pm.style_field && it == &pm.style_field->generic) help(it,
                "Choose factory style, slider, 0/1 switch, number or text. Only this personal control changes; the original control stays unchanged.",
                "Выбрать заводской вид, ползунок, переключатель 0/1, число или текст. Меняется только этот личный контрол; исходный остаётся прежним.");
            if (pm.style_field && it == &pm.minimum_field->generic) help(it,
                "Lowest value offered by this personal numeric control. It must be below Maximum; the current game value is not changed now.",
                "Нижняя граница личного числового контрола. Должна быть меньше максимума; текущее игровое значение сейчас не меняется.");
            if (pm.style_field && it == &pm.maximum_field->generic) help(it,
                "Highest value offered by this personal numeric control. It must exceed Minimum; the original control keeps its own limits.",
                "Верхняя граница личного числового контрола. Должна быть больше минимума; у исходного контрола сохраняются свои границы.");
            if (pm.style_field && it == &pm.step_field->generic) help(it,
                "Increment of the personal slider. Use a positive number no larger than Maximum minus Minimum, for example 0.05.",
                "Шаг личного ползунка. Положительное число не больше разницы максимума и минимума, например 0.05.");
        } else if ((m == &pm.views[EDIT] || m == &pm.views[CATEGORY_EDIT]) && it->type == MTYPE_FIELD && !it->status) help(it,
            m == &pm.views[CATEGORY_EDIT] ? "Category heading shared by its member menus. Use a nonempty name; Russian text is supported." :
                "Name of your personal menu. Use a nonempty name different from other personal menus. Russian text is supported.",
            m == &pm.views[CATEGORY_EDIT] ? "Общий заголовок категории для входящих в неё меню. Название не должно быть пустым; можно вводить по-русски." :
                "Название твоего личного меню. Оно не должно быть пустым или совпадать с другим личным меню. Можно вводить по-русски.");
    }
}

static bool build_view_contents(menuFrameWork_t *m)
{
    int view = (int)(m - pm.views);
    if (view < 0 || view >= PM_VIEWS) return false;
    clear_items(m);
    if (!editing() && editor_view(m)) {
        Q_strlcpy(pm.titles[view], tr("Menu editing is off", "Редактирование меню выключено"), sizeof(pm.titles[view]));
        action(m, "Menu editing settings...", "Настройки редактирования меню...", edit_settings, 0);
        action(m, "Back", "Назад", back, 0);
        return true;
    }
    int count = 0;
    const char *title = "";
    int groups[PM_GROUPS];
    if (view == ROOT || view == PICKER || view == PARENT_PICK || view == PARENT_LIST) {
        count = pm.store->count;
        for (int i = 0; i < count; i++) groups[i] = i;
        title = view == ROOT ? tr("My menus", "Моё меню") : view == PARENT_PICK ?
            tr("Place a group here", "Разместить раздел здесь") : view == PARENT_LIST ?
            tr("Personal groups on this page", "Личные разделы на этой странице") : tr("Add to which group?", "Куда добавить?");
        if (view == PARENT_LIST) {
            count = 0;
            for (int i = 0; i < pm.store->count; i++)
                if (!strcmp(pm.store->groups[i].parent, pm.mount_parent)) groups[count++] = i;
        }
        if (view == PICKER) {
            add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, entry_name(&pm.pending), NULL);
        } else if (view == ROOT) {
            add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
                "Your groups of settings and menu shortcuts", "Твои разделы с настройками и ссылками на меню");
        }
    } else if (view == GROUP || view == MANAGE) {
        if (pm.group < 0 || pm.group >= pm.store->count) {
            action(m, "Back", "Назад", back, 0); return true;
        }
        count = pm.store->groups[pm.group].count;
        title = view == GROUP ? pm.store->groups[pm.group].name : tr("Manage items", "Управление пунктами");
    } else if (view == EDIT) {
        title = pm.edit_kind <= NEW_AND_ADD ? tr("Create group", "Создать раздел") :
            pm.edit_kind == RENAME_ENTRY ? tr("Item settings", "Настройка пункта") : tr("Group settings", "Настройка раздела");
        if (pm.edit_kind <= NEW_AND_ADD) add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
            !strcmp(pm.create_parent, "main") ? "The new group will appear in the main menu." : "The new group will appear on the selected page.",
            !strcmp(pm.create_parent, "main") ? "Новый раздел появится в главном меню." : "Новый раздел появится на выбранной странице.");
        pm.name_field = (menuField_t *)add(m, sizeof(menuField_t), MTYPE_FIELD, "Name", "Название");
        pm.name_field->width = 24;
        IF_Init(&pm.name_field->field, 24, 63);
        const char *name = pm.edit_kind <= NEW_AND_ADD ? "" : pm.edit_kind == RENAME_ENTRY ?
            pm.store->groups[pm.group].entries[pm.entry].alias : pm.store->groups[pm.group].name;
        IF_TextEvent(&pm.name_field->field, name);
        pm.apply_field = NULL;
        if (pm.edit_kind == RENAME_ENTRY) {
            build_apply_field(m, &pm.store->groups[pm.group].entries[pm.entry]);
            pm.name_field->generic.status = "Empty name restores the original label. This does not rename the factory item.";
            pm.name_field->generic.status_ru = "Пустое название возвращает исходную подпись. Заводской пункт не переименовывается.";
        }
        action(m, pm.edit_kind == NEW_AND_ADD ? "Create group and add item" :
            pm.edit_kind == NEW_GROUP ? "Create group" : "Save",
            pm.edit_kind == NEW_AND_ADD ? "Создать раздел и добавить пункт" :
            pm.edit_kind == NEW_GROUP ? "Создать раздел" : "Сохранить", save_name, 0);
        if (pm.edit_kind >= RENAME_GROUP) {
            action(m, "Move up", "Переместить выше", move_entry, -1);
            action(m, "Move down", "Переместить ниже", move_entry, 1);
            action(m, "Delete...", "Удалить...", ask_delete, 0);
        }
        action(m, "Cancel", "Отмена", back, 0);
    } else if (view == CONFIRM) {
        title = tr("Delete from My menus?", "Удалить из личного меню?");
        const char *name = pm.edit_kind == RENAME_ENTRY ?
            entry_name(&pm.store->groups[pm.group].entries[pm.entry]) : pm.store->groups[pm.group].name;
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, name, NULL);
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
             "Factory menus and settings are preserved.", "Заводские меню и значения настроек сохранятся.");
        action(m, "Delete", "Удалить", delete_confirmed, 0);
        action(m, "Cancel", "Отмена", back, 0);
    } else if (view == ADD_HELP) {
        title = tr("How to add settings", "Как добавить настройки");
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
            "1. Enable editing in Menu settings.", "1. Включи редактирование в настройках меню.");
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
            "2. Open any menu and click + beside an item.", "2. Открой нужное меню и нажми + у пункта.");
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
            "3. Choose your group, for example Graphics 1.", "3. Выбери свой раздел, например «Графика 1».");
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
            "You can add a setting or an entire submenu.", "Добавлять можно настройку или целое подменю.");
        action(m, editing() ? "Editing: ON. Menu settings..." : "Enable editing: Menu settings...",
            editing() ? "Редактирование включено. Настройки меню..." : "Включить редактирование: настройки меню...", edit_settings, 0);
        if (editing()) {
            action(m, "Choose items in Settings...", "Выбрать пункты в настройках...", choose_source, 0);
            action(m, "Choose items in the main menu...", "Выбрать пункты в главном меню...", choose_source, 1);
        }
        action(m, "Back", "Назад", back, 0);
    } else if (view == ADDED) {
        title = tr("Item added", "Пункт добавлен");
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, entry_name(&pm.pending), NULL);
        char line[256];
        Q_snprintf(line, sizeof(line), "%s%s", tr("Group: ", "Раздел: "), pm.store->groups[pm.added_group].name);
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, line, NULL);
        action(m, "Add more: return to the source menu", "Добавить ещё: вернуться к исходному меню", back, 0);
        action(m, "Open my group", "Открыть мой раздел", added_open, 0);
    } else if (view == CONTROL) {
        title = tr("Personal control", "Настройка личного пункта"); build_control(m);
    } else if (view == POSITION) {
        build_position(m); return true;
    } else if (view == CATEGORY) {
        build_categories(m); return true;
    } else if (view == CATEGORY_EDIT) {
        title = pm.category_edit < 0 ? tr("Create category", "Создать категорию") : tr("Edit shared category", "Настройка общей категории");
        pm.name_field = (menuField_t *)add(m, sizeof(menuField_t), MTYPE_FIELD, "Name", "Название");
        pm.name_field->width = 24; IF_Init(&pm.name_field->field, 24, 63);
        IF_TextEvent(&pm.name_field->field, pm.category_edit < 0 ? "" : pm.store->categories[pm.category_edit].name);
        action(m, pm.category_edit < 0 ? "Create and place my menu here" : "Save name for all members",
            pm.category_edit < 0 ? "Создать и поместить сюда моё меню" : "Сохранить название для всех меню", category_save, 0);
        if (pm.category_edit >= 0) action(m, "Delete category...", "Удалить категорию...", category_ask_delete, 0);
        action(m, "Cancel", "Отмена", back, 0);
    } else if (view == CATEGORY_CONFIRM) {
        title = tr("Delete shared category?", "Удалить общую категорию?");
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, pm.store->categories[pm.category_edit].name, NULL);
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, "Its menus will remain as separate items nearby.",
            "Её меню останутся рядом отдельными пунктами.");
        action(m, "Delete category only", "Удалить только категорию", category_delete, 0);
        action(m, "Cancel", "Отмена", back, 0);
    } else if (view == PLACEMENT) {
        title = tr("Group placement", "Размещение раздела");
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, pm.store->groups[pm.group].name, NULL);
        const char *parent = pm.store->groups[pm.group].parent;
        menuFrameWork_t *source = parent[0] ? UI_FindMenu(parent) : NULL;
        const char *label = !parent[0] ? tr("Only in My menus", "Только в «Моё меню»") :
            !strcmp(parent, "main") ? tr("Main menu", "Главное меню") : source && Menu_ResolveTitle(source) ? Menu_ResolveTitle(source) : parent;
        char line[256]; Q_snprintf(line, sizeof(line), "%s%s", tr("Currently: ", "Сейчас: "), label);
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, line, NULL);
        if (source) {
            char category[PM_NAME]; category_label(&pm.store->groups[pm.group], category, sizeof(category));
            Q_snprintf(line, sizeof(line), tr("Category: %s", "Категория: %s"), category);
            add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, line, NULL);
            position_label(&pm.store->groups[pm.group], line, sizeof(line));
            add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, line, NULL);
            action(m, "Choose / create category...", "Выбрать / создать категорию...", category_menu, 0);
            if (pm.store->groups[pm.group].category)
                action(m, "Move the whole category...", "Переместить всю категорию...", position_menu, 0);
            else action(m, "Insert before which item...", "Перед каким пунктом...", position_menu, 0);
        }
        action(m, "Place in the main menu", "Показать в главном меню", placement_main, 0);
        action(m, "Choose another page...", "Выбрать другую страницу...", placement_choose, 0);
        add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, "Open the page, then Place here or Insert.", "Открой страницу: «Разместить здесь» или Insert.");
        action(m, "Remove placement (keep the group)", "Убрать размещение (сохранить раздел)", placement_remove, 0);
        action(m, "Back", "Назад", back, 0);
    }
    int pages = max(1, (count + PM_PAGE - 1) / PM_PAGE);
    pm.page[view] = min(max(pm.page[view], 0), pages - 1);
    Q_snprintf(pm.titles[view], sizeof(pm.titles[view]), pages > 1 ? "%s (%d/%d)" : "%s",
               title, pm.page[view] + 1, pages);
    if (view <= MANAGE || view == PARENT_PICK || view == PARENT_LIST) {
        int first = pm.page[view] * PM_PAGE;
        for (int i = first; i < min(count, first + PM_PAGE); i++) {
            if (view == ROOT || view == PICKER || view == PARENT_PICK || view == PARENT_LIST)
                action(m, pm.store->groups[groups[i]].name, NULL,
                    view == PICKER ? pick_group : view == PARENT_PICK ? parent_pick : open_group, groups[i]);
            else if (view == MANAGE)
                action(m, entry_name(&pm.store->groups[pm.group].entries[i]), NULL, edit_entry, i);
            else append_control(m, &pm.store->groups[pm.group].entries[i], i);
        }
        if (!count) add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
            editing() ? "Add settings while menu editing is enabled." : "No personal settings here yet.",
            editing() ? "Добавь настройки через поиск или из меню." : "Здесь пока нет личных настроек.");
        if (pm.page[view] > 0) action(m, "Previous page", "Предыдущая страница", page, -1);
        if (pm.page[view] + 1 < pages) action(m, "Next page", "Следующая страница", page, 1);
        if (view == GROUP && editing()) {
            add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR, "", NULL);
            menuCommon_t *section = add(m, sizeof(menuSeparator_t), MTYPE_SEPARATOR,
                "Manage this group", "Управление разделом");
            section->flags |= QMF_SECTION_HEADER;
            section->flags &= ~(QMF_EXPLANATION | QMF_CUSTOM_COLOR);
        }
        if (editing() && (view == ROOT || view == PICKER || view == PARENT_PICK) && count < PM_GROUPS)
            action(m, "Create group...", "Создать раздел...", edit_group, view == PICKER ? NEW_AND_ADD : NEW_GROUP);
        if (editing() && (view == ROOT || view == GROUP)) {
            action(m, "Find a variable or command...", "Найти переменную или команду...", manual_search, 0);
            action(m, "Add settings...", "Добавить настройки...", add_help, 0);
            if (editing()) action(m, "Editing: ON. Turn off in Menu settings...",
                "Редактирование включено. Выключить в настройках...", edit_settings, 0);
        }
        if (view == GROUP && editing()) {
            if (count) action(m, "Rename / reorder / remove items...", "Названия, порядок и удаление пунктов...", manage, 0);
            action(m, "Group placement...", "Размещение раздела...", placement, 0);
            action(m, "Rename / reorder group...", "Переименовать / переместить раздел...", edit_group, RENAME_GROUP);
            action(m, "Delete group...", "Удалить раздел...", remove_group, 0);
        }
        if (view == ROOT && !editing())
            action(m, "Menu editing settings...", "Настройки редактирования меню...", edit_settings, 0);
        action(m, "Back", "Назад", back, 0);
    }
    if (pm.message[0]) m->status = pm.message;
    return true;
}

static bool build_view(menuFrameWork_t *m)
{
    bool ok = build_view_contents(m);
    if (ok) editor_help(m);
    return ok;
}

static void free_view(menuFrameWork_t *m) { clear_items(m); }

static menuSound_t edit_key(menuFrameWork_t *m, int key)
{
    if ((key == K_ENTER || key == K_KP_ENTER) &&
        Menu_ItemAtCursor(m) == &pm.name_field->generic)
        return m == &pm.views[CATEGORY_EDIT] ? category_save(&pm.name_field->generic) : save_name(&pm.name_field->generic);
    return QMS_NOTHANDLED;
}

void UI_PersonalMenusInit(void)
{
    memset(&pm, 0, sizeof(pm));
    pm.placing_group = pm.manual_entry = -1;
    /* Cvars survive UI reloads, but this registry-classified setting is never
     * read from/written to cfg. A new process starts with editing OFF. */
    personal_edit = Cvar_Get("ui_personal_menu_edit", "0", CVAR_SESSION_ONLY);
    pm.last_editing = editing();
    load_store();
    static char *names[] = {"q2prox_personal", "q2prox_personal_group", "q2prox_personal_pick",
        "q2prox_personal_manage", "q2prox_personal_edit", "q2prox_personal_confirm",
        "q2prox_personal_add_help", "q2prox_personal_added", "q2prox_personal_control",
        "q2prox_personal_parent_pick", "q2prox_personal_placement", "q2prox_personal_parent_list", "q2prox_personal_position",
        "q2prox_personal_category", "q2prox_personal_category_edit", "q2prox_personal_category_confirm"};
    for (int i = 0; i < PM_VIEWS; i++) {
        menuFrameWork_t *m = &pm.views[i];
        m->name = names[i]; m->title = pm.titles[i];
        m->push = build_view; m->free = free_view;
        m->image = uis.backgroundHandle; m->color = uis.color.background;
        m->transparent = uis.transparent;
        m->compact = true;
        m->personal_style = true;
        List_Append(&ui_menus, &m->entry);
    }
    pm.views[GROUP].pop = group_pop;
    pm.views[EDIT].keydown = edit_key;
    pm.views[CATEGORY_EDIT].keydown = edit_key;
}

void UI_PersonalMenusShutdown(void)
{
    CB_CancelMenuPick();
    Z_Free(pm.store); pm.store = NULL;
}

static bool begin_add(menuCommon_t *it)
{
    char key[PM_KEY];
    if (!pm.writable || !item_key(it, key, sizeof(key)) ||
        strlen(it->parent->name) >= sizeof(pm.pending.menu)) return false;
    pm_entry_t e = {0};
    Q_strlcpy(e.menu, it->parent->name, sizeof(e.menu));
    Q_strlcpy(e.key, key, sizeof(e.key));
    Q_strlcpy(e.label, it->name, sizeof(e.label));
    Q_strlcpy(e.label_ru, it->name_ru ? it->name_ru : "", sizeof(e.label_ru));
    if (resolve(&e) != it) return false;
    pm.pending = e; pm.page[PICKER] = 0; pm.message[0] = 0;
    UI_PushMenu(&pm.views[PICKER]);
    return true;
}

static bool add_controls_active(const menuFrameWork_t *m)
{
    return editing() && pm.writable && uis.guided_mode_active && m &&
        m == uis.activeMenu && !own(m) && !m->keywait &&
        (!m->draw || m->draw == Menu_Draw);
}

static bool rect_overlap(const vrect_t *a, const vrect_t *b)
{
    return a->x < b->x + b->width && b->x < a->x + a->width &&
        a->y < b->y + b->height && b->y < a->y + a->height;
}

/* Draw and input derive the same rect from the row, never from hover/focus or
 * the preceding frame. Buttons fit the normal row pitch, including conchars.
 * Multi-column pages keep each button beside its own column. */
static bool add_rect(menuFrameWork_t *m, menuCommon_t *it, vrect_t *out)
{
    char key[PM_KEY];
    if (!available(it) || !item_key(it, key, sizeof(key)) ||
        it->rect.width <= 0 || it->rect.height <= 0) return false;
    int side = MENU_SPACING - 2;
    int right = 0, left = uis.width;
    for (int i = 0; i < m->nitems; i++) {
        menuCommon_t *row = m->items[i];
        if ((row->flags & QMF_HIDDEN) || row->rect.width <= 0) continue;
        right = max(right, row->rect.x + row->rect.width);
        left = min(left, row->rect.x);
    }
    int x = right + 8;
    if (x + side > uis.width - 2) x = left - side - 8;
    for (int i = 0; i < m->nitems; i++) {
        menuCommon_t *other = m->items[i];
        if (other != it && !(other->flags & QMF_HIDDEN) && other->y == it->y) {
            x = it->rect.x + it->rect.width + 8;
            break;
        }
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        vrect_t r = {x, it->y + (UI_MenuRowHeight() - side) / 2, side, side};
        bool fits = x >= 2 && x + side <= uis.width - 2 &&
                    r.y >= 0 && r.y + side <= uis.height;
        for (int i = 0; fits && i < m->nitems; i++) {
            menuCommon_t *other = m->items[i];
            if (!(other->flags & QMF_HIDDEN) && rect_overlap(&r, &other->rect)) fits = false;
        }
        if (fits) { *out = r; return true; }
        x = it->rect.x - side - 8;
    }
    return false;
}

static const char *mount_label(const menuFrameWork_t *m)
{
    bool main = m && m->name && !strcmp(m->name, "main");
    if (pm.placing_group >= 0) return main ? tr("Place here", "Разместить") : tr("Place here", "Разместить здесь");
    return main ? tr("My group...", "Раздел...") : tr("My group here...", "Личный раздел...");
}

static bool toolbar_rect(menuFrameWork_t *m, bool mount, vrect_t *out)
{
    if (!editing() || !m || !uis.guided_mode_active || m != uis.activeMenu ||
        (mount && !mountable(m))) return false;
    vrect_t panel;
    if (!Menu_PanelRect(m, &panel)) panel = (vrect_t){0, 0, uis.width, uis.height};
    int h = UI_MenuRowHeight() + 4;
    int done_w = UI_MenuFont_TextWidth(tr("Done (F10)", "Готово (F10)")) + 12;
    int w = mount ? UI_MenuFont_TextWidth(mount_label(m)) + 12 : done_w;
    bool stacked = mount && m->name && !strcmp(m->name, "main");
    int x = panel.x + panel.width - 6 - (mount && !stacked ? done_w + 5 : 0) - w;
    *out = (vrect_t){max(2, x), max(2, panel.y + 4 + (stacked ? h + 2 : 0)), w, h};
    return true;
}

void UI_PersonalFitSearch(menuFrameWork_t *menu, vrect_t *field)
{
    if (!editing()) return;
    for (int i = 0; i < 2; i++) {
        vrect_t button;
        if (toolbar_rect(menu, i != 0, &button) &&
            field->y < button.y + button.height && field->y + field->height > button.y)
            field->width = min(field->width, button.x - field->x - 3);
    }
}

static void toolbar_button(const vrect_t *r, const char *text)
{
    bool hover = UI_CursorInRect(r);
    R_DrawFill32(r->x, r->y, r->width, r->height, MenuColors_Get(hover ? MENU_COLOR_WINDOW_HOVER : MENU_COLOR_WINDOW_BUTTON, MakeColor(hover ? 48 : 24, 66, 90, 245)));
    R_DrawFill32(r->x, r->y, r->width, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(135, 205, 235, 255)));
    R_DrawFill32(r->x, r->y + r->height - 1, r->width, 1, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(4, 12, 20, 255)));
    R_SetColor(MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, U32_WHITE));
    UI_DrawMenuText(r->x + r->width / 2, r->y + 2, UI_CENTER, text);
    R_ClearColor();
}

/* Personal pages are single-column lists. Their visible row includes the
 * space on both sides of the label, not just the narrow glyph rectangle.
 * Keep normal control focus/click handling and factory hover rules intact. */
menuCommon_t *UI_PersonalHoverItem(menuFrameWork_t *m)
{
    vrect_t panel;
    if (!own(m) || !uis.mouseInside || uis.mouseTracker || m->keywait ||
        !Menu_PanelRect(m, &panel)) return NULL;
    for (int i = 0; i < m->nitems; i++) {
        menuCommon_t *it = m->items[i];
        if (!UI_IsItemSelectable(it)) continue;
        vrect_t row = {panel.x + 12, it->rect.y, panel.width - 24, it->rect.height};
        if (UI_CursorInRect(&row)) return it;
    }
    return NULL;
}

const char *UI_PersonalHoverHelp(menuFrameWork_t *m)
{
    pm.hover_key = 0;
    if (!m || !uis.mouseInside || uis.mouseTracker || m->keywait) return NULL;
    vrect_t r;
    if (toolbar_rect(m, false, &r) && UI_CursorInRect(&r)) {
        pm.hover_key = 1;
        return tr("Finish menu editing (F10). Hide layout tools. Saved menus remain; unfinished editor fields are discarded.",
            "Завершить редактирование меню (F10) и скрыть служебные пункты. Сохранённые меню останутся; незавершённые поля редактора будут отменены.");
    }
    if (toolbar_rect(m, true, &r) && UI_CursorInRect(&r)) {
        pm.hover_key = 2;
        return pm.placing_group >= 0 ? tr("Place the selected personal menu on this page, then choose its category. Its previous placement is replaced.",
            "Разместить выбранное личное меню на этой странице, затем выбрать категорию. Прежнее размещение заменяется.") :
            tr("Choose a personal menu to place on this page, or create one. Factory items stay unchanged.",
                "Выбрать личное меню для размещения на этой странице или создать новое. Заводские пункты сохраняются.");
    }
    if (add_controls_active(m)) for (int i = 0; i < m->nitems; i++) {
        if (!add_rect(m, m->items[i], &r) || !UI_CursorInRect(&r)) continue;
        pm.hover_key = (uintptr_t)m->items[i];
        return tr("Add this row's setting or submenu to a personal menu. Next, choose the destination. The original menu is preserved.",
            "Добавить настройку или подменю из этой строки в личное меню. Далее выбери, куда добавить. Исходное меню сохраняется.");
    }
    return Menu_ItemHint(UI_PersonalHoverItem(m));
}

void UI_PersonalDrawAdd(menuFrameWork_t *m)
{
    vrect_t toolbar;
    if (toolbar_rect(m, false, &toolbar)) toolbar_button(&toolbar, tr("Done (F10)", "Готово (F10)"));
    if (toolbar_rect(m, true, &toolbar)) toolbar_button(&toolbar, mount_label(m));
    if (add_controls_active(m)) for (int i = 0; i < m->nitems; i++) {
        vrect_t r;
        if (!add_rect(m, m->items[i], &r)) continue;
        bool hover = UI_CursorInRect(&r);
        R_DrawFill32(r.x, r.y, r.width, r.height, MenuColors_Get(hover ? MENU_COLOR_WINDOW_HOVER : MENU_COLOR_WINDOW_BUTTON, MakeColor(hover ? 52 : 24, 90, 115, 245)));
        R_DrawFill32(r.x, r.y, r.width, 1, MenuColors_Get(MENU_COLOR_WINDOW_BORDER, MakeColor(120, 190, 210, 255)));
        R_DrawFill32(r.x, r.y + r.height - 1, r.width, 1, MenuColors_Get(MENU_COLOR_WINDOW_PANEL, MakeColor(8, 22, 30, 255)));
        /* A pixel cross stays centred and legible with either menu font. */
        R_DrawFill32(r.x + 2, r.y + r.height / 2, r.width - 4, 1, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(255, 255, 255, 255)));
        R_DrawFill32(r.x + r.width / 2, r.y + 2, 1, r.height - 4, MenuColors_Get(MENU_COLOR_WINDOW_BUTTON_TEXT, MakeColor(255, 255, 255, 255)));
    }
    const char *text = UI_PersonalHoverHelp(m);
    UI_DrawHoverHint(&pm.hover_hint, pm.hover_key, text, uis.width, uis.height,
        uis.mouseCoords[0], uis.mouseCoords[1], uis.realtime);
}

bool UI_PersonalAddKey(menuFrameWork_t *m, int key)
{
    vrect_t toolbar;
    if (toolbar_rect(m, false, &toolbar) && (key == K_F10 || (key == K_MOUSE1 && UI_CursorInRect(&toolbar)))) {
        Cvar_SetInteger(personal_edit, 0, FROM_MENU); pm.placing_group = -1;
        UI_StartSound(QMS_IN); return true;
    }
    menuCommon_t *focused = m ? Menu_ItemAtCursor(m) : NULL;
    bool place_key = key == K_INS && pm.placing_group >= 0 && focused &&
        focused->type != MTYPE_FIELD && focused->type != MTYPE_KEYBIND;
    if (toolbar_rect(m, true, &toolbar) && (place_key || (key == K_MOUSE1 && UI_CursorInRect(&toolbar)))) {
        Q_strlcpy(pm.mount_parent, m->name, sizeof(pm.mount_parent));
        if (pm.placing_group >= 0) {
            if (set_parent(pm.placing_group, m->name)) {
                pm.group = pm.placing_group; pm.placing_group = -1;
                UI_PersonalCompose(m); Menu_Init(m);
                category_menu(NULL); UI_StartSound(QMS_IN);
            } else UI_StartSound(QMS_BEEP);
        } else { pm.page[PARENT_PICK] = 0; UI_PushMenu(&pm.views[PARENT_PICK]); UI_StartSound(QMS_IN); }
        return true;
    }
    if (!add_controls_active(m)) return false;
    if (key == K_MOUSE1) {
        for (int i = 0; i < m->nitems; i++) {
            vrect_t r;
            if (add_rect(m, m->items[i], &r) && UI_CursorInRect(&r)) {
                UI_StartSound(begin_add(m->items[i]) ? QMS_IN : QMS_BEEP); return true;
            }
        }
    }
    /* Insert does not steal '+' from editable text fields or normal bindings. */
    if (key == K_INS) {
        menuCommon_t *it = Menu_ItemAtCursor(m);
        if (it && it->type != MTYPE_FIELD && it->type != MTYPE_KEYBIND) {
            UI_StartSound(begin_add(it) ? QMS_IN : QMS_BEEP); return true;
        }
    }
    return false;
}
