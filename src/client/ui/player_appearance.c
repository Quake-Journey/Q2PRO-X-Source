/* Eight global named-player rules; transactional editor, shared menu widgets. */
#include "ui.h"
#include "../player_appearance.h"
#include "../vis_items.h"
#include "../menu_colors.h"
#include "client/ru_input.h"

static struct {
    menuFrameWork_t hub, edit;
    menuSeparator_t headings[PA_SLOTS], states[PA_SLOTS], note;
    menuAction_t open[PA_SLOTS], save, clear, cancel;
    menuField_t label, names;
    menuSpinControl_t enabled, model, skin, color;
    char titles[PA_SLOTS][128], status[PA_SLOTS][32], title[96], error[256];
    char *models[MAX_PLAYERMODELS + 3], *colors[128];
    char missing[MAX_QPATH + 32];
    int slot, missing_index, custom_color_index;
    player_appearance_t original;
} pa_ui;

static char *yesno[] = {"Off", "On", NULL};
static char *yesno_ru[] = {"Выключен", "Включён", NULL};
static char *inherit_skin[] = {"-", NULL};

static void PA_UI_HubLabels(menuFrameWork_t *menu)
{
    bool ru = CL_MenuRussianDisplayEnabled();
    for (int i = 0; i < PA_SLOTS; i++) {
        player_appearance_t rule;
        char short_label[24], utf8[96];
        PA_Read(i, &rule);
        Q_strlcpy(short_label, rule.label, 17);
        Q2PROX_Cp1251ToUtf8(short_label, utf8, sizeof(utf8));
        Q_snprintf(pa_ui.titles[i], sizeof(pa_ui.titles[i]), "%d. %s", i + 1,
                   *utf8 ? utf8 : ru ? "Пресет" : "Preset");
        Q_strlcpy(pa_ui.status[i], !rule.names[0] ? (ru ? "Пусто" : "Empty")
            : rule.enabled ? (ru ? "Включён" : "Enabled") : (ru ? "Выключен" : "Disabled"),
            sizeof(pa_ui.status[i]));
    }
}

static void PA_UI_HubSize(menuFrameWork_t *menu)
{
    PA_UI_HubLabels(menu);
    const int cell = max(144, min(240, (uis.width - 56) / 4));
    const int top = uis.height / 2 - 100;
    for (int i = 0; i < PA_SLOTS; i++) {
        const int x = uis.width / 2 + ((i % 4) * 2 - 3) * cell / 2;
        const int y = top + (i / 4) * 90;
        pa_ui.headings[i].generic.x = pa_ui.states[i].generic.x = pa_ui.open[i].generic.x = x;
        pa_ui.headings[i].generic.y = y;
        pa_ui.headings[i].generic.width = cell - 16;
        pa_ui.states[i].generic.y = y + 36;
        pa_ui.open[i].generic.y = y + 54;
    }
    pa_ui.note.generic.x = uis.width / 2;
    pa_ui.note.generic.y = top + 190;
}

static menuSound_t PA_UI_HubKey(menuFrameWork_t *menu, int key)
{
    menuCommon_t *item = Menu_ItemAtCursor(menu);
    if (!item || item->type != MTYPE_ACTION) return QMS_NOTHANDLED;
    int index = item->id;
    switch (key) {
    case K_LEFTARROW: index = (index / 4) * 4 + (index + 3) % 4; break;
    case K_RIGHTARROW: index = (index / 4) * 4 + (index + 1) % 4; break;
    case K_UPARROW: case K_DOWNARROW: index = (index + 4) % 8; break;
    default: return QMS_NOTHANDLED;
    }
    Menu_SetFocus(&pa_ui.open[index].generic);
    return QMS_MOVE;
}

static void PA_UI_Skins(void)
{
    int index = pa_ui.model.curvalue - 1;
    pa_ui.skin.itemnames = index >= 0 && index < uis.numPlayerModels
        ? uis.pmi[index].skindisplaynames : inherit_skin;
    pa_ui.skin.generic.flags = index >= 0 && index < uis.numPlayerModels ? 0 : QMF_DISABLED;
    SpinControl_Init(&pa_ui.skin);
}

static menuSound_t PA_UI_ModelChanged(menuCommon_t *item)
{
    pa_ui.skin.curvalue = 0;
    PA_UI_Skins();
    Menu_Init(&pa_ui.edit);
    return QMS_MOVE;
}

static bool PA_UI_EditPush(menuFrameWork_t *menu)
{
    bool ru = CL_MenuRussianDisplayEnabled();
    PA_Read(pa_ui.slot, &pa_ui.original);
    const player_appearance_t *rule = &pa_ui.original;
    pa_ui.error[0] = 0;
    Q_snprintf(pa_ui.title, sizeof(pa_ui.title), ru ? "Внешность по нику: пресет %d" : "Appearance by nickname: preset %d", pa_ui.slot + 1);
    IF_Init(&pa_ui.label.field, 26, PA_LABEL_SIZE - 1);
    IF_Replace(&pa_ui.label.field, rule->label);
    IF_Init(&pa_ui.names.field, 32, PA_NAMES_SIZE - 1);
    IF_Replace(&pa_ui.names.field, rule->names);
    pa_ui.enabled.curvalue = !rule->names[0] || rule->enabled;
    if (!uis.numPlayerModels) PlayerModel_Load();
    pa_ui.models[0] = ru ? "Не заменять" : "Inherit";
    pa_ui.model.curvalue = 0;
    pa_ui.skin.curvalue = 0;
    pa_ui.missing_index = -1;
    for (int i = 0; i < uis.numPlayerModels; i++) {
        pa_ui.models[i + 1] = uis.pmi[i].directory;
        for (int j = 0; j < uis.pmi[i].nskins; j++) {
            char candidate[MAX_QPATH];
            Q_concat(candidate, sizeof(candidate), uis.pmi[i].directory, "/", uis.pmi[i].skindisplaynames[j]);
            if (!Q_stricmp(candidate, rule->skin)) {
                pa_ui.model.curvalue = i + 1;
                pa_ui.skin.curvalue = j;
            }
        }
    }
    int n = uis.numPlayerModels + 1;
    if (rule->skin[0] && !pa_ui.model.curvalue) {
        /* Preserve unavailable custom assets when editing just a nickname. */
        Q_snprintf(pa_ui.missing, sizeof(pa_ui.missing), "%s (%s)", rule->skin, ru ? "нет файла" : "missing");
        pa_ui.models[n] = pa_ui.missing;
        pa_ui.model.curvalue = pa_ui.missing_index = n++;
    }
    pa_ui.models[n] = NULL;
    PA_UI_Skins();
    pa_ui.colors[0] = ru ? "Общая подкраска" : "Inherit highlights";
    n = min(VI_PlayerModelPresetCount(), (int)q_countof(pa_ui.colors) - 3);
    for (int i = 0; i < n; i++) pa_ui.colors[i + 1] = (char *)MenuColors_DisplayName(VI_PlayerModelPresetValueByIndex(i), VI_PlayerModelPresetNameByIndex(i), ru);
    pa_ui.color.curvalue = 0;
    pa_ui.custom_color_index = -1;
    if (rule->color[0]) {
        int index = VI_PlayerModelPresetIndexByValue(rule->color);
        if (index >= 0 && index < n) pa_ui.color.curvalue = index + 1;
        else {
            pa_ui.colors[++n] = ru ? "Свой RGB" : "Custom RGB";
            pa_ui.custom_color_index = pa_ui.color.curvalue = n;
        }
    }
    pa_ui.colors[n + 1] = NULL;
    return true;
}

static menuSound_t PA_UI_Open(menuCommon_t *item)
{
    pa_ui.slot = item->id;
    UI_PushMenu(&pa_ui.edit);
    return QMS_IN;
}

static menuSound_t PA_UI_Save(menuCommon_t *item)
{
    player_appearance_t draft = {0};
    draft.enabled = pa_ui.enabled.curvalue != 0;
    Q_strlcpy(draft.label, pa_ui.label.field.text, sizeof(draft.label));
    Q_strlcpy(draft.names, pa_ui.names.field.text, sizeof(draft.names));
    if (pa_ui.model.curvalue == pa_ui.missing_index)
        Q_strlcpy(draft.skin, pa_ui.original.skin, sizeof(draft.skin));
    else if (pa_ui.model.curvalue > 0 && pa_ui.model.curvalue <= uis.numPlayerModels) {
        playerModelInfo_t *model = &uis.pmi[pa_ui.model.curvalue - 1];
        Q_concat(draft.skin, sizeof(draft.skin), model->directory, "/", model->skindisplaynames[pa_ui.skin.curvalue]);
    }
    if (pa_ui.color.curvalue == pa_ui.custom_color_index)
        Q_strlcpy(draft.color, pa_ui.original.color, sizeof(draft.color));
    else if (pa_ui.color.curvalue > 0)
        Q_strlcpy(draft.color, VI_PlayerModelPresetValueByIndex(pa_ui.color.curvalue - 1), sizeof(draft.color));
    if (!PA_Save(pa_ui.slot, &draft, pa_ui.error, sizeof(pa_ui.error))) {
        pa_ui.edit.status = pa_ui.error;
        return QMS_BEEP;
    }
    UI_PopMenu();
    return QMS_OUT;
}

static menuSound_t PA_UI_Clear(menuCommon_t *item)
{
    PA_Clear(pa_ui.slot);
    UI_PopMenu();
    return QMS_OUT;
}

static menuSound_t PA_UI_Cancel(menuCommon_t *item)
{
    UI_PopMenu();
    return QMS_OUT;
}

static void PA_UI_EditSize(menuFrameWork_t *menu)
{
    const int x = uis.width / 2 - 48;
    const int top = uis.height / 2 - 65;
    for (int i = 0; i < menu->nitems; i++) {
        menuCommon_t *item = menu->items[i];
        item->x = item->type == MTYPE_ACTION ? uis.width / 2 : x;
        item->y = top + i * (MENU_SPACING + 5);
    }
}

static void PA_UI_Free(menuFrameWork_t *menu) { Z_Free(menu->items); menu->items = NULL; menu->nitems = 0; }

static void PA_UI_Add(menuFrameWork_t *menu, menuCommon_t *item, menuType_t type, char *en, char *ru)
{
    item->type = type;
    item->name = en;
    item->name_ru = ru;
    if (type == MTYPE_ACTION || type == MTYPE_SEPARATOR) item->uiFlags = UI_CENTER;
    Menu_AddItem(menu, item);
}

void M_Menu_PlayerAppearance(void)
{
    memset(&pa_ui, 0, sizeof(pa_ui));
    pa_ui.hub.name = "q2prox_player_overrides";
    pa_ui.hub.title = "Player nickname overrides";
    pa_ui.hub.title_ru = "Пресеты внешности по никам";
    pa_ui.hub.size = PA_UI_HubSize;
    pa_ui.hub.keydown = PA_UI_HubKey;
    pa_ui.hub.free = PA_UI_Free;
    pa_ui.hub.image = pa_ui.edit.image = uis.backgroundHandle;
    pa_ui.hub.color = pa_ui.edit.color = uis.color.background;
    pa_ui.hub.transparent = pa_ui.edit.transparent = uis.transparent;
    for (int i = 0; i < PA_SLOTS; i++) {
        PA_UI_Add(&pa_ui.hub, &pa_ui.headings[i].generic, MTYPE_SEPARATOR, pa_ui.titles[i], NULL);
        pa_ui.headings[i].generic.flags = QMF_SECTION_HEADER;
        PA_UI_Add(&pa_ui.hub, &pa_ui.states[i].generic, MTYPE_SEPARATOR, pa_ui.status[i], NULL);
        PA_UI_Add(&pa_ui.hub, &pa_ui.open[i].generic, MTYPE_ACTION, "Configure...", "Настроить...");
        pa_ui.open[i].generic.id = i;
        pa_ui.open[i].generic.activate = PA_UI_Open;
        pa_ui.open[i].generic.status = "Global rules act together. Exact nicknames, case-insensitive; the first matching slot wins.";
        pa_ui.open[i].generic.status_ru = "Общие для всех модов. Полные ники без учёта регистра; при совпадении действует первый слот.";
    }
    PA_UI_Add(&pa_ui.hub, &pa_ui.note.generic, MTYPE_SEPARATOR, "All eight presets can work together.", "Все восемь пресетов могут работать одновременно.");
    pa_ui.edit.name = "q2prox_player_override_edit";
    pa_ui.edit.title = pa_ui.title;
    pa_ui.edit.push = PA_UI_EditPush;
    pa_ui.edit.size = PA_UI_EditSize;
    pa_ui.edit.free = PA_UI_Free;
    PA_UI_Add(&pa_ui.edit, &pa_ui.label.generic, MTYPE_FIELD, "Preset name", "Название");
    pa_ui.label.width = 26;
    PA_UI_Add(&pa_ui.edit, &pa_ui.names.generic, MTYPE_FIELD, "Nicknames", "Ники игроков");
    pa_ui.names.width = 32;
    pa_ui.names.generic.status = "One or more complete nicknames separated by commas. Case-insensitive.";
    pa_ui.names.generic.status_ru = "Один или несколько полных ников через запятую. Регистр не учитывается.";
    PA_UI_Add(&pa_ui.edit, &pa_ui.enabled.generic, MTYPE_SPINCONTROL, "Rule", "Пресет");
    pa_ui.enabled.itemnames = yesno;
    pa_ui.enabled.itemnames_ru = yesno_ru;
    PA_UI_Add(&pa_ui.edit, &pa_ui.model.generic, MTYPE_SPINCONTROL, "Model", "Модель");
    pa_ui.model.itemnames = pa_ui.models;
    pa_ui.model.generic.change = PA_UI_ModelChanged;
    PA_UI_Add(&pa_ui.edit, &pa_ui.skin.generic, MTYPE_SPINCONTROL, "Skin", "Скин");
    pa_ui.skin.itemnames = inherit_skin;
    PA_UI_Add(&pa_ui.edit, &pa_ui.color.generic, MTYPE_SPINCONTROL, "Colour", "Цвет");
    pa_ui.color.itemnames = pa_ui.colors;
    pa_ui.color.generic.status = "Named colour replaces general player highlights for these nicknames only. Inherit keeps general colours.";
    pa_ui.color.generic.status_ru = "Выбранный цвет заменяет общие подкраски только для этих ников. Общая подкраска сохраняет обычные цвета.";
    PA_UI_Add(&pa_ui.edit, &pa_ui.save.generic, MTYPE_ACTION, "Save", "Сохранить");
    pa_ui.save.generic.activate = PA_UI_Save;
    PA_UI_Add(&pa_ui.edit, &pa_ui.clear.generic, MTYPE_ACTION, "Clear preset", "Очистить пресет");
    pa_ui.clear.generic.activate = PA_UI_Clear;
    PA_UI_Add(&pa_ui.edit, &pa_ui.cancel.generic, MTYPE_ACTION, "Cancel", "Отмена");
    pa_ui.cancel.generic.activate = PA_UI_Cancel;
    List_Append(&ui_menus, &pa_ui.hub.entry);
    List_Append(&ui_menus, &pa_ui.edit.entry);
}
