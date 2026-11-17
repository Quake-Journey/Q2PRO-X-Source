/* Exercise production collection/controller code with nonvisual engine ports.
 * Storage codecs and UI instance/commit ownership are real; rendering is absent. */
#include "../src/client/ui/personal_menus.c"
#include "common/q2prox_session_only.h"
#include <assert.h>
#include <stdlib.h>

uiStatic_t uis;
LIST_DECL(ui_menus);
static menuFrameWork_t factory;
static cvar_t readonly;
static bool fail_write, fail_replace;
static char *saved_bytes, *temporary_bytes;
static size_t saved_size, temporary_size;
static int applied;
static cvar_t edit_mode;
static bool edit_registered;
static int fills;
static int white_fills;
static uintptr_t hint_key;
static const char *hint_text;
static cvar_t *test_var;
static cb_menu_pick_t picked;
cmdbuf_t cmd_buffer;

void Com_Error(error_type_t code, const char *fmt, ...) { abort(); }
void Com_LPrintf(print_type_t type, const char *fmt, ...) { }
void UI_PopMenu(void)
{
    if (uis.activeMenu && uis.activeMenu->pop) uis.activeMenu->pop(uis.activeMenu);
    if (uis.menuDepth) uis.menuDepth--;
    uis.activeMenu = uis.menuDepth ? uis.layers[uis.menuDepth - 1] : NULL;
    UI_PersonalAfterPop();
}
void Menu_Init(menuFrameWork_t *m) { }
void Menu_Draw(menuFrameWork_t *m) { }
const char *Menu_ItemHint(const menuCommon_t *it) { return it ? it->status_ru : NULL; }
void UI_StartSound(menuSound_t sound) { }
void R_DrawFill32(int x, int y, int w, int h, uint32_t color)
{ assert((color >> 24) != 0); fills++; if (color == MakeColor(255,255,255,255)) white_fills++; }
void UI_DrawString(int x, int y, int flags, const char *string) { }
void UI_DrawMenuText(int x, int y, int flags, const char *string) { }
void UI_DrawHoverHint(ui_hover_hint_t *state, uintptr_t key, const char *text,
    int width, int height, int mouse_x, int mouse_y, unsigned now)
{ hint_key = key; hint_text = text; }
int UI_MenuFont_TextWidth(const char *text) { return (int)strlen(text) * 8; }
int UI_MenuRowHeight(void) { return 12; }
bool Menu_PanelRect(const menuFrameWork_t *m, vrect_t *rect)
{ *rect = (vrect_t){20,20,600,300}; return true; }
void CB_PickForMenu(cb_menu_pick_t selected) { picked = selected; }
void CB_CancelMenuPick(void) { picked = NULL; }
int Q2PROX_QuickCommand_Count(void) { return 0; }
const q2prox_quick_command_t *Q2PROX_QuickCommand_Get(int i) { return NULL; }
const q2prox_cvar_info_t *Q2PROX_CvarInfo_Find(const char *name) { return NULL; }
bool Q2PX_CmdCatalog_Describe(const char *name, bool ru, const char **desc, const char **usage)
{ *desc = "Command help"; *usage = name; return true; }
bool Cmd_Exists(const char *name) { return !strcmp(name, "writeconfig"); }
void Cbuf_AddText(cmdbuf_t *buf, const char *text) { }
void Q2PROX_ConsoleOpenWithText(const char *text) { }
void Cvar_SetInteger(cvar_t *cv, int n, from_t from) { cv->integer = n; }
void Cvar_SetByVar(cvar_t *cv, const char *text, from_t from) { cv->value = strtof(text, NULL); }
bool UI_CursorInRect(const vrect_t *r)
{ return uis.mouseCoords[0] >= r->x && uis.mouseCoords[0] < r->x + r->width &&
         uis.mouseCoords[1] >= r->y && uis.mouseCoords[1] < r->y + r->height; }
menuCommon_t *Menu_HitTest(menuFrameWork_t *m) { return NULL; }
menuCommon_t *Menu_ItemAtCursor(menuFrameWork_t *m) { return m->nitems ? m->items[0] : NULL; }
void IF_Init(inputField_t *f, size_t visible, size_t limit)
{ memset(f, 0, sizeof(*f)); f->visibleChars = visible; f->maxChars = limit; }
bool IF_TextEvent(inputField_t *f, const char *text)
{ Q_strlcpy(f->text, text, min(sizeof(f->text), f->maxChars + 1)); return true; }
size_t Q2PROX_Cp1251ToUtf8(const char *s, char *out, size_t size) { return Q_strlcpy(out, s, size); }
int FS_LoadFileEx(const char *path, void **buf, unsigned flags, memtag_t tag)
{ assert(!strcmp(path, PM_PATH)); *buf = NULL; return Q_ERR(ENOENT); }

void *Z_TagMalloc(size_t n, memtag_t tag) { return malloc(n); }
void *Z_TagMallocz(size_t n, memtag_t tag) { return calloc(1, n); }
void *Z_Realloc(void *p, size_t n) { return realloc(p, n); }
void Z_Free(void *p) { free(p); }
char *Z_TagCopyString(const char *s, memtag_t tag) { return strdup(s); }
bool CL_MenuRussianDisplayEnabled(void) { return false; }
bool Menu_Q2ProxGameDllActive(void) { return true; }
cvar_t *Cvar_FindVar(const char *name)
{ if (!strcmp(name, "q2prox_config_readonly")) return &readonly;
  return test_var && !strcmp(name, test_var->name) ? test_var : NULL; }
cvar_t *Cvar_Get(const char *name, const char *value, int flags)
{
    assert(!strcmp(name, "ui_personal_menu_edit") && !strcmp(value, "0"));
    assert(flags == CVAR_SESSION_ONLY && Q2PROX_SessionOnly_IsName(name));
    if (!edit_registered) { edit_mode.integer = 0; edit_registered = true; }
    edit_mode.name = (char *)name; edit_mode.flags = flags;
    return &edit_mode;
}
menuFrameWork_t *UI_FindMenu(const char *name) { return !strcmp(name, factory.name) ? &factory : NULL; }
const char *Menu_ResolveName(const menuCommon_t *it) { return it->name; }
const char *Menu_ResolveTitle(const menuFrameWork_t *m) { return m->title; }
void Menu_AddItem(menuFrameWork_t *m, void *item)
{ m->items = realloc(m->items, sizeof(void *) * (m->nitems + 1)); m->items[m->nitems++] = item; ((menuCommon_t *)item)->parent = m; }
void UI_PushMenu(menuFrameWork_t *m)
{
    assert(m); UI_PersonalBeforePush();
    int i; for (i = 0; i < uis.menuDepth && uis.layers[i] != m; i++);
    while (uis.menuDepth > i) UI_PopMenu();
    assert(uis.menuDepth < MAX_MENU_DEPTH);
    uis.layers[uis.menuDepth++] = m;
    if (m->push) assert(m->push(m));
    uis.activeMenu = m;
}
void Menu_SetFocus(menuCommon_t *it) { it->flags |= QMF_HASFOCUS; }
void Menu_RefreshValues(menuFrameWork_t *m)
{
    for (int i = 0; i < m->nitems; i++) {
        menuCommon_t *it = m->items[i];
        if (it->type == MTYPE_SLIDER) {
            menuSlider_t *s = (menuSlider_t *)it; s->curvalue = s->cvar->value; s->modified = false;
        } else if (it->type == MTYPE_FIELD) {
            menuField_t *f = (menuField_t *)it;
            IF_Init(&f->field, f->width, MAX_FIELD_TEXT - 1);
            IF_TextEvent(&f->field, f->cvar->string);
        }
    }
}
bool Menu_Push(menuFrameWork_t *m) { Menu_RefreshValues(m); return true; }
void Menu_Pop(menuFrameWork_t *m)
{
    for (int i = 0; i < m->nitems; i++) {
        menuSlider_t *s = m->items[i]; assert(s->generic.type == MTYPE_SLIDER);
        if (s->modified) { s->cvar->value = s->curvalue; applied++; }
    }
}
int64_t FS_OpenFile(const char *name, qhandle_t *f, unsigned mode)
{ assert(!strcmp(name, PM_TEMP) && (mode & FS_PATH_BASE)); *f = 1; return 0; }
int FS_Write(const void *data, size_t n, qhandle_t f)
{
    assert(f == 1); free(temporary_bytes); temporary_bytes = malloc(n);
    memcpy(temporary_bytes, data, n); temporary_size = n;
    return fail_write ? (int)n - 1 : (int)n;
}
int FS_CloseFile(qhandle_t f) { assert(f == 1); return 0; }
int FS_ReplaceFileEx(const char *from, const char *to, unsigned flags)
{
    assert(!strcmp(from, PM_TEMP) && !strcmp(to, PM_PATH) && flags == FS_PATH_BASE);
    if (fail_replace) return -1;
    free(saved_bytes); saved_bytes = malloc(temporary_size); saved_size = temporary_size;
    memcpy(saved_bytes, temporary_bytes, saved_size); return 0;
}

int main(void)
{
    UI_PersonalMenusInit();
    assert(!editing());
    for (int i = 0; i < PM_VIEWS; i++) assert(pm.views[i].compact);
    cvar_t gamma = {.name = "r_gamma", .string = "1", .value = 1}; test_var = &gamma;
    menuSlider_t original = {.generic = {.type = MTYPE_SLIDER, .name = "Gamma", .name_ru = "РЇСЂРєРѕСЃС‚СЊ"},
        .cvar = &gamma, .minvalue = .5f, .maxvalue = 3, .step = .1f};
    factory = (menuFrameWork_t){.name = "g_video", .push = Menu_Push, .pop = Menu_Pop};
    List_Append(&ui_menus, &factory.entry);
    Menu_AddItem(&factory, &original);
    pm_store_t *d = draft_store(); d->count = 1;
    strcpy(d->groups[0].name, "My graphics"); d->groups[0].count = 1;
    pm_entry_t *e = &d->groups[0].entries[0];
    strcpy(e->menu, factory.name); strcpy(e->label, "Gamma");
    assert(item_key(&original.generic, e->key, sizeof(e->key)));
    assert(save_store(d));
    size_t prior_size = saved_size; char *prior = malloc(saved_size); memcpy(prior, saved_bytes, saved_size);
    /* Failed write / replace / read-only mode cannot change the live catalog or old file. */
    strcpy(d->groups[0].name, "Must not land");
    fail_write = true; assert(!save_store(d)); fail_write = false;
    fail_replace = true; assert(!save_store(d)); fail_replace = false;
    readonly.integer = 1; assert(!save_store(d)); readonly.integer = 0;
    assert(!strcmp(pm.store->groups[0].name, "My graphics"));
    assert(saved_size == prior_size && !memcmp(prior, saved_bytes, saved_size));
    /* Clone controls, never reparent or rename factory definitions. */
    e = &pm.store->groups[0].entries[0]; strcpy(e->alias, "My gamma");
    append_control(&pm.views[GROUP], e, 0);
    menuSlider_t *copy = pm.views[GROUP].items[0];
    assert(copy != &original && copy->cvar == original.cvar && copy->generic.parent == &pm.views[GROUP]);
    assert(original.generic.parent == &factory && !strcmp(original.generic.name, "Gamma"));
    assert(!strcmp(copy->generic.name, "My gamma"));
    uis.layers[0] = &factory; uis.layers[1] = &pm.views[GROUP]; uis.menuDepth = 2;
    /* Idle personal controls do not restore old values set elsewhere. */
    gamma.value = 1.5f; commit_controls(); assert(gamma.value == 1.5f && !applied);
    copy->curvalue = 2; copy->modified = true; commit_controls();
    assert(gamma.value == 2 && original.curvalue == 2 && applied == 1);
    commit_controls(); assert(applied == 1);
    clear_items(&pm.views[GROUP]); assert(!strcmp(original.generic.name, "Gamma"));
    /* Factory labels/order can change without changing the personal layout. */
    original.generic.name = "Brightness";
    assert(resolve(e) == &original.generic && !strcmp(e->alias, "My gamma"));
    strcpy(e->menu, "removed_menu"); assert(!resolve(e));
    append_control(&pm.views[GROUP], e, 0);
    assert(((menuCommon_t *)pm.views[GROUP].items[0])->flags & QMF_GRAYED);
    assert(pm.store->groups[0].count == 1); clear_items(&pm.views[GROUP]);
    /* Ambiguous definitions fail closed rather than attaching to the wrong control. */
    strcpy(e->menu, factory.name); Menu_AddItem(&factory, &original); assert(!resolve(e));
    factory.nitems--; /* Remove the duplicate fixture definition. */
    menuAction_t other = {.generic = {.type = MTYPE_ACTION, .name = "Settings", .flags = QMF_HASFOCUS}, .cmd = "pushmenu options"};
    Menu_AddItem(&factory, &other);
    original.generic.y = 90; original.generic.rect = (vrect_t){100, 90, 200, 8};
    other.generic.y = 100; other.generic.rect = (vrect_t){100, 100, 200, 8};
    factory.maxs[0] = 310;
    uis.width = 640; uis.height = 480; uis.guided_mode_active = true;
    uis.activeMenu = &factory; uis.layers[0] = &factory; uis.menuDepth = 1;
    vrect_t first, second;
    assert(add_rect(&factory, &original.generic, &first));
    assert(add_rect(&factory, &other.generic, &second));
    assert(!rect_overlap(&first, &second)); /* Old 16px buttons overlap a 10px pitch. */
    other.generic.y = 90; other.generic.rect = (vrect_t){400, 90, 200, 8};
    factory.maxs[0] = 610;
    vrect_t left_column, right_column;
    assert(add_rect(&factory, &original.generic, &left_column));
    assert(add_rect(&factory, &other.generic, &right_column));
    assert(!rect_overlap(&left_column, &right_column) && left_column.x < 400 && right_column.x > 600);
    other.generic.y = 100; other.generic.rect = (vrect_t){100, 100, 200, 8};
    factory.maxs[0] = 310;
    uis.mouseCoords[0] = first.x + 1; uis.mouseCoords[1] = first.y + 1;
    UI_PersonalDrawAdd(&factory);
    assert(!fills && !UI_PersonalAddKey(&factory, K_MOUSE1) && !UI_PersonalAddKey(&factory, K_INS));
    edit_mode.integer = 1;
    /* Custom-rendered editors do not pass through Menu_Draw, so they must
     * not receive invisible add hitboxes. Their parent link is addable. */
    factory.draw = UI_PersonalDrawAdd;
    assert(!UI_PersonalAddKey(&factory, K_MOUSE1) && !UI_PersonalAddKey(&factory, K_INS));
    UI_PersonalDrawAdd(&factory); assert(fills == 3 && !white_fills);
    factory.draw = NULL;
    /* Traverse label -> gap -> + while keyboard focus remains Settings.
     * Every row keeps exactly the same button; clicks need no preceding draw. */
    for (int x = 150; x <= first.x + 1; x++) {
        uis.mouseCoords[0] = x;
        vrect_t now;
        assert(add_rect(&factory, &original.generic, &now) && !memcmp(&now, &first, sizeof(now)));
        fills = white_fills = 0; UI_PersonalDrawAdd(&factory); assert(white_fills == 4);
    }
    memset(pm.store, 0, sizeof(*pm.store));
    assert(UI_PersonalAddKey(&factory, K_MOUSE1));
    assert(uis.activeMenu == &pm.views[PICKER] && !strcmp(pm.pending.label, "Brightness"));
    assert(!strcmp(pm.views[PICKER].title, "Add to which group?"));
    menuCommon_t create = {.id = NEW_AND_ADD}; edit_group(&create);
    assert(uis.activeMenu == &pm.views[EDIT]);
    IF_TextEvent(&pm.name_field->field, "Graphics 1");
    save_name(&pm.name_field->generic);
    assert(uis.activeMenu == &pm.views[ADDED]);
    assert(pm.store->count == 1 && pm.store->groups[0].count == 1);
    assert(!strcmp(pm.store->groups[0].name, "Graphics 1"));
    added_open(NULL);
    assert(uis.activeMenu == &pm.views[GROUP]);
    bool has_add = false;
    for (int i = 0; i < pm.views[GROUP].nitems; i++) {
        menuCommon_t *it = pm.views[GROUP].items[i];
        if (it->activate == add_help) has_add = true;
    }
    assert(has_add && original.generic.parent == &factory);
    /* The path used in video 2: create from My menus, immediately enter
     * the new empty group, see Add settings and its explicit instructions. */
    UI_PushMenu(&pm.views[ROOT]); create.id = NEW_GROUP; edit_group(&create);
    assert(pm.name_field->generic.flags & QMF_CYRILLIC_FIELD);
    IF_TextEvent(&pm.name_field->field, "Graphics 2"); save_name(&pm.name_field->generic);
    assert(uis.activeMenu == &pm.views[GROUP] && pm.group == 1);
    assert(!strcmp(pm.views[GROUP].title, "Graphics 2") && pm.store->groups[1].count == 0);
    add_help(NULL); assert(uis.activeMenu == &pm.views[ADD_HELP]);
    assert(pm.views[ADD_HELP].nitems == 8);
    edit_mode.integer = 0; build_view(&pm.views[ADD_HELP]);
    assert(pm.views[ADD_HELP].nitems == 6); /* Must enable in Menu settings first. */
    edit_mode.integer = 1;
    /* Placement is a removable projection; original factory rows survive
     * creation, repeated composition, move and group deletion unchanged. */
    assert(set_parent(1, "g_video")); UI_PersonalCompose(&factory);
    assert(factory.nitems == 3 && factory.items[0] == &original && factory.items[1] == &other);
    UI_PersonalCompose(&factory); assert(factory.nitems == 3);
    /* A selected factory anchor changes only projected-link position. */
    char anchor[PM_KEY]; assert(anchor_key(&other.generic, anchor, sizeof(anchor)));
    Q_strlcpy(pm.store->groups[1].before, anchor, PM_KEY);
    UI_PersonalCompose(&factory);
    assert(factory.nitems == 3 && factory.items[0] == &original && factory.items[2] == &other);
    assert(((menuCommon_t *)factory.items[1])->activate == mounted_open);
    UI_PersonalCompose(&factory); assert(factory.items[0] == &original && factory.items[2] == &other);
    /* Reopening recomposes personal links in every parent. Keep selection
     * on the same group rather than resetting to the first factory action. */
    original.generic.flags &= ~QMF_HASFOCUS;
    other.generic.flags &= ~QMF_HASFOCUS;
    ((menuCommon_t *)factory.items[1])->flags |= QMF_HASFOCUS;
    for (int reopen = 0; reopen < 3; reopen++) {
        UI_PersonalCompose(&factory);
        menuCommon_t *selected = factory.items[1];
        assert(selected->activate == mounted_open && (selected->flags & QMF_HASFOCUS));
        assert(!strcmp(selected->name, "Graphics 2"));
        assert(!(other.generic.flags & QMF_HASFOCUS));
    }
    ((menuCommon_t *)factory.items[1])->flags &= ~QMF_HASFOCUS;
    other.generic.flags |= QMF_HASFOCUS;
    UI_PersonalCompose(&factory);
    assert(other.generic.flags & QMF_HASFOCUS); /* Ordinary focus is untouched. */
    assert(anchor_key(&original.generic, pm.store->groups[1].before, PM_KEY));
    UI_PersonalCompose(&factory);
    assert(factory.items[1] == &original && factory.items[2] == &other);
    strcpy(pm.store->groups[1].before, "action:pushmenu absent_in_this_profile");
    UI_PersonalCompose(&factory);
    assert(factory.items[0] == &original && factory.items[1] == &other);
    assert(pm.store->groups[1].before[0]); /* Missing anchor is retained for later resolution. */
    assert(set_parent(1, "main")); UI_PersonalCompose(&factory); assert(factory.nitems == 2);
    assert(!pm.store->groups[1].before[0]); /* New parent starts with its own position. */
    /* Manual picker inherits slider defaults; configuration save changes no
     * cvar value. An invalid range cannot replace the existing layout. */
    original.generic.flags |= QMF_LIVEUPDATE;
    pm.manual_group = 1; pm.manual_entry = -1;
    manual_selected("r_gamma", 0);
    assert(uis.activeMenu == &pm.views[CONTROL] && pm.pending.style == PM_AUTO);
    assert(pm.name_field->generic.flags & QMF_CYRILLIC_FIELD);
    assert(pm.pending.minimum == original.minvalue && pm.pending.step == original.step);
    float previous = gamma.value;
    IF_TextEvent(&pm.maximum_field->field, "0");
    assert(manual_save(&pm.name_field->generic) == QMS_BEEP && !pm.store->groups[1].count);
    IF_TextEvent(&pm.maximum_field->field, "5");
    assert(manual_save(&pm.name_field->generic) == QMS_IN);
    assert(pm.store->groups[1].count == 1 && gamma.value == previous);
    assert(!strcmp(pm.store->groups[1].entries[0].menu, "@cvar"));
    clear_items(&pm.views[GROUP]); pm.group = 1;
    menuCommon_t *inherited = append_manual(&pm.views[GROUP], &pm.store->groups[1].entries[0], 0);
    assert(inherited->flags & QMF_LIVEUPDATE); /* same apply behavior as factory slider */
    assert(pm.apply_field && pm.apply_field->curvalue == PM_APPLY_AUTO && pm.apply_field->generic.status_ru);
    pm_entry_t *manual = &pm.store->groups[1].entries[0];
    manual->apply_mode = PM_APPLY_ON_LEAVE;
    clear_items(&pm.views[GROUP]);
    inherited = append_manual(&pm.views[GROUP], manual, 0);
    assert(!(inherited->flags & QMF_LIVEUPDATE) && (original.generic.flags & QMF_LIVEUPDATE));
    manual->apply_mode = PM_APPLY_LIVE; manual->style = PM_NUMBER;
    clear_items(&pm.views[GROUP]);
    inherited = append_manual(&pm.views[GROUP], manual, 0);
    assert((inherited->flags & QMF_LIVEUPDATE) && inherited->change == personal_field_live);
    menuField_t *numeric = (menuField_t *)inherited;
    previous = gamma.value;
    IF_TextEvent(&numeric->field, "-"); inherited->change(inherited); assert(gamma.value == previous);
    IF_TextEvent(&numeric->field, "99"); inherited->change(inherited); assert(gamma.value == previous);
    IF_TextEvent(&numeric->field, "2.5"); inherited->change(inherited); assert(gamma.value == 2.5f);
    /* Entries copied with + get the same override without touching the source. */
    pm_entry_t reference = {0};
    strcpy(reference.menu, factory.name); assert(item_key(&original.generic, reference.key, PM_KEY));
    reference.apply_mode = PM_APPLY_ON_LEAVE;
    clear_items(&pm.views[GROUP]); append_control(&pm.views[GROUP], &reference, 0);
    assert(!(((menuCommon_t *)pm.views[GROUP].items[0])->flags & QMF_LIVEUPDATE));
    reference.apply_mode = PM_APPLY_AUTO;
    clear_items(&pm.views[GROUP]); append_control(&pm.views[GROUP], &reference, 0);
    assert(((menuCommon_t *)pm.views[GROUP].items[0])->flags & QMF_LIVEUPDATE);
    original.generic.flags &= ~QMF_LIVEUPDATE;
    /* A shared category owns location, including cross-parent membership.
     * Project once, join a second menu, move both, delete only the category. */
    uis.menuDepth = 0; uis.activeMenu = NULL;
    memset(pm.store, 0, sizeof(*pm.store));
    UI_PersonalCompose(&factory);
    menuSeparator_t heading_a = {.generic = {.type = MTYPE_SEPARATOR, .flags = QMF_SECTION_HEADER, .name = "Play"}};
    menuSeparator_t heading_b = {.generic = {.type = MTYPE_SEPARATOR, .flags = QMF_SECTION_HEADER, .name = "System"}};
    factory.items = realloc(factory.items, 4 * sizeof(void *)); factory.nitems = 4;
    factory.items[0] = &heading_a; factory.items[1] = &original;
    factory.items[2] = &heading_b; factory.items[3] = &other;
    pm.store->category_count = 2;
    strcpy(pm.store->categories[0].name, "Shared"); strcpy(pm.store->categories[0].parent, factory.name);
    assert(anchor_key(&heading_b.generic, pm.store->categories[0].before, PM_KEY));
    strcpy(pm.store->categories[1].name, "Retained empty"); strcpy(pm.store->categories[1].parent, "main");
    pm.store->count = 3;
    for (int i = 0; i < 3; i++) {
        snprintf(pm.store->groups[i].name, PM_NAME, "Group %d", i);
        strcpy(pm.store->groups[i].parent, factory.name);
    }
    pm.store->groups[0].category = 1;
    strcpy(pm.store->groups[1].parent, "main"); strcpy(pm.store->groups[1].before, "old independent place");
    assert(anchor_key(&heading_a.generic, pm.store->groups[2].section, PM_KEY));
    UI_PersonalCompose(&factory);
    assert(factory.nitems == 7 && factory.items[0] == &heading_a && factory.items[1] == &original);
    assert(((menuCommon_t *)factory.items[2])->id == 2);
    assert(((menuCommon_t *)factory.items[3])->activate == mounted_category);
    assert(factory.items[5] == &heading_b && factory.items[6] == &other);
    menuCommon_t choice = {.id = 0, .parent = &pm.views[CATEGORY]};
    pm.group = 1; pm.category_choices[0] = 1;
    assert(category_pick(&choice) == QMS_IN);
    assert(!strcmp(pm.store->groups[1].parent, factory.name) && pm.store->groups[1].category == 1);
    assert(!pm.store->groups[1].before[0] && !pm.store->groups[1].section[0]);
    assert(anchor_key(&heading_b.generic, anchor, PM_KEY));
    assert(!strcmp(pm.store->categories[0].before, anchor));
    UI_PersonalCompose(&factory); UI_PersonalCompose(&factory);
    assert(factory.nitems == 8 && factory.items[6] == &heading_b && factory.items[7] == &other);
    assert(((menuCommon_t *)factory.items[4])->id == 0 && ((menuCommon_t *)factory.items[5])->id == 1);
    assert(anchor_key(&heading_a.generic, pm.position_keys[0], PM_KEY));
    assert(position_pick(&choice) == QMS_IN);
    UI_PersonalCompose(&factory);
    assert(factory.nitems == 8 && factory.items[3] == &heading_a && factory.items[4] == &original);
    assert(((menuCommon_t *)factory.items[0])->activate == mounted_category);
    assert(((menuCommon_t *)factory.items[1])->id == 0 && ((menuCommon_t *)factory.items[2])->id == 1);
    /* Rename is shared; detaching one member does not move the other. */
    pm.category_edit = 0; UI_PushMenu(&pm.views[CATEGORY_EDIT]);
    IF_TextEvent(&pm.name_field->field, "Renamed shared");
    assert(category_save(&choice) == QMS_IN && !strcmp(pm.store->categories[0].name, "Renamed shared"));
    choice.id = -1; assert(category_pick(&choice) == QMS_IN);
    assert(!pm.store->groups[1].category && pm.store->groups[0].category == 1);
    assert(!strcmp(pm.store->groups[1].before, pm.store->categories[0].before));
    choice.id = 0; assert(category_pick(&choice) == QMS_IN);
    assert(category_delete(&choice) == QMS_IN);
    assert(pm.store->count == 3 && pm.store->category_count == 1);
    assert(!pm.store->groups[0].category && !pm.store->groups[1].category);
    assert(!strcmp(pm.store->categories[0].name, "Retained empty"));
    UI_PersonalCompose(&factory); assert(factory.nitems == 7 && factory.items[2] == &heading_a);
    memset(pm.store, 0, sizeof(*pm.store)); UI_PersonalCompose(&factory);
    factory.nitems = 2; factory.items[0] = &original; factory.items[1] = &other;
    /* Browse mode contains only user controls/navigation. F10 from a nested
     * editor unwinds it and removes the complete management section at once. */
    uis.menuDepth = 0; uis.activeMenu = NULL;
    pm.store->count = 1; pm.group = 0; pm.entry = 0;
    strcpy(pm.store->groups[0].name, "Mode test"); strcpy(pm.store->groups[0].parent, factory.name);
    pm.store->groups[0].count = 1;
    strcpy(pm.store->groups[0].entries[0].menu, factory.name);
    assert(item_key(&original.generic, pm.store->groups[0].entries[0].key, PM_KEY));
    edit_mode.integer = 0; UI_PersonalRefreshMode(); UI_PushMenu(&pm.views[GROUP]);
    assert(pm.views[GROUP].nitems == 2);
    assert(((menuCommon_t *)pm.views[GROUP].items[1])->activate == back);
    edit_mode.integer = 1; assert(UI_PersonalRefreshMode());
    bool admin_header = false;
    for (int i = 0; i < pm.views[GROUP].nitems; i++) {
        menuCommon_t *it = pm.views[GROUP].items[i];
        if (it->flags & QMF_SECTION_HEADER) admin_header = true;
        if (it->type == MTYPE_ACTION) assert(it->status && *it->status && it->status_ru && *it->status_ru);
    }
    assert(admin_header);
    UI_PushMenu(&pm.views[PLACEMENT]);
    UI_PushMenu(&pm.views[CATEGORY]);
    assert(UI_PersonalAddKey(uis.activeMenu, K_F10));
    assert(UI_PersonalRefreshMode() && uis.activeMenu == &pm.views[GROUP]);
    assert(pm.views[GROUP].nitems == 2 && !editing());
    /* Direct navigation cannot leave a usable stale editor with editing OFF. */
    build_view(&pm.views[PLACEMENT]); assert(pm.views[PLACEMENT].nitems == 2);
    assert(((menuCommon_t *)pm.views[PLACEMENT].items[0])->activate == edit_settings);
    edit_mode.integer = 1; UI_PersonalRefreshMode();
    /* Every actionable row on every editor page has both help languages. */
    pm.category_edit = -1; pm.edit_kind = RENAME_GROUP;
    memset(&pm.pending, 0, sizeof(pm.pending)); strcpy(pm.pending.menu, "@cvar");
    strcpy(pm.pending.key, "r_gamma"); pm.pending.minimum = .5f; pm.pending.maximum = 3; pm.pending.step = .1f;
    pm.manual_group = 0; pm.manual_entry = -1;
    pm.store->category_count = 1;
    strcpy(pm.store->categories[0].name, "Help category"); strcpy(pm.store->categories[0].parent, factory.name);
    for (int view = 0; view < PM_VIEWS; view++) {
        if (view == GROUP) continue;
        if (view == CATEGORY_CONFIRM) pm.category_edit = 0;
        assert(build_view(&pm.views[view]));
        for (int i = 0; i < pm.views[view].nitems; i++) {
            menuCommon_t *it = pm.views[view].items[i];
            if (it->type == MTYPE_SEPARATOR || it->type == MTYPE_STATIC) continue;
            if (!it->status || !*it->status || !it->status_ru || !*it->status_ru)
                fprintf(stderr, "Missing editor help: %s / %s\n", pm.views[view].name, it->name);
            assert(it->status && *it->status && it->status_ru && *it->status_ru);
        }
    }
    /* Outside the ordinary item rectangles, toolbar/+ use one shared help
     * source for the footer and the existing hover-tooltip renderer. */
    uis.activeMenu = &factory; uis.mouseInside = true;
    assert(add_rect(&factory, &original.generic, &first));
    uis.mouseCoords[0] = first.x + 1; uis.mouseCoords[1] = first.y + 1;
    assert(UI_PersonalHoverHelp(&factory)); UI_PersonalDrawAdd(&factory);
    assert(hint_text && hint_key == (uintptr_t)&original);
    assert(toolbar_rect(&factory, false, &first));
    uis.mouseCoords[0] = first.x + 1; uis.mouseCoords[1] = first.y + 1;
    UI_PersonalDrawAdd(&factory); assert(hint_text && hint_key == 1);
    edit_mode.integer = 0; UI_PersonalDrawAdd(&factory); assert(!hint_text && !hint_key);
    /* The empty browse page must explain its settings link even outside the
     * narrow label. Hover does not select a row or enable editing. */
    int saved_count = pm.store->count; pm.store->count = 0;
    build_view(&pm.views[ROOT]);
    menuCommon_t *settings = NULL;
    for (int i = 0; i < pm.views[ROOT].nitems; i++) {
        menuCommon_t *it = pm.views[ROOT].items[i];
        it->rect = (vrect_t){200, 50 + 20 * i, 100, 15};
        if (it->activate == edit_settings) settings = it;
    }
    assert(settings && settings->status_ru && *settings->status_ru);
    uis.activeMenu = &pm.views[ROOT]; uis.mouseCoords[0] = 50;
    uis.mouseCoords[1] = settings->rect.y + 1;
    assert(UI_PersonalHoverItem(uis.activeMenu) == settings);
    assert(!strcmp(UI_PersonalHoverHelp(uis.activeMenu), settings->status_ru));
    assert(!edit_mode.integer && !(settings->flags & QMF_HASFOCUS));
    uis.mouseTracker = settings; assert(!UI_PersonalHoverItem(uis.activeMenu));
    uis.mouseTracker = NULL; uis.mouseInside = false;
    assert(!UI_PersonalHoverItem(uis.activeMenu)); uis.mouseInside = true;
    settings->flags |= QMF_HIDDEN; assert(!UI_PersonalHoverItem(uis.activeMenu));
    pm.store->count = saved_count; uis.activeMenu = &factory;
    edit_mode.integer = 1;
    /* Hidden/disabled controls have no phantom plus. */
    original.generic.flags |= QMF_HIDDEN;
    assert(!add_rect(&factory, &original.generic, &first));
    original.generic.flags &= ~QMF_HIDDEN;
    uis.menuDepth = 0; uis.activeMenu = NULL;
    for (int i = 0; i < PM_VIEWS; i++) clear_items(&pm.views[i]);
    UI_PersonalMenusShutdown(); List_Init(&ui_menus);
    UI_PersonalMenusInit(); assert(editing()); /* UI reload is not process restart. */
    UI_PersonalMenusShutdown(); List_Init(&ui_menus);
    edit_registered = false;
    UI_PersonalMenusInit(); assert(!editing()); /* Fresh-process default. */
    UI_PersonalMenusShutdown();
    free(factory.items); free(d); free(prior); free(saved_bytes); free(temporary_bytes);
    puts("Personal menu controller: PASS (isolation, atomic save, edit-mode gates, fixed disjoint buttons, gap crossing, create/add/open flow, UI reload/default)");
    return 0;
}
