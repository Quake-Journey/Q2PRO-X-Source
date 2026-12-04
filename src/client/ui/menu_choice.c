// Modal picker for spin controls. Keep the candidate separate from the setting.
#include "ui.h"
#include "../menu_colors.h"
#include "../vis_items.h"
#include "system/system.h"

static struct {
    menuCommon_t *item;
    bool open, dragging;
    unsigned first_click;
    int x0, y0, selected, first, rows, step, width, drag_offset;
    float text_scale;
    vrect_t box;
} choice;

void UI_ChoiceReset(void) { memset(&choice, 0, sizeof(choice)); }
bool UI_ChoiceOpen(void) { return choice.open; }

// Focus and page transitions may rebuild code-created and personal menu rows.
// Resolve through the current page before dereferencing our saved address.
static menuCommon_t *owner(void)
{
    if (!choice.item || !uis.activeMenu) return NULL;
    menuCommon_t *row = Menu_ItemAtCursor(uis.activeMenu);
    if ((void *)row != choice.item) return NULL;
    return Menu_HasChoices(row) ? row : NULL;
}

static void single_click(void)
{
    menuCommon_t *s = owner();
    UI_ChoiceReset();
    if (s) UI_StartSound(Menu_SelectItem(uis.activeMenu));
}

void UI_ChoiceTick(void)
{
    if (!choice.item) return;
    if (!owner()) UI_ChoiceReset();
    else if (!choice.open && Sys_Milliseconds() - choice.first_click >= DOUBLE_CLICK_DELAY)
        single_click();
}

static int mx(void) { return uis.mouseCoords[0] + UI_MenuBookViewport().x; }
static int my(void) { return uis.mouseCoords[1] + UI_MenuBookViewport().y; }
static bool extra_color_slot(const menuAction_t *a)
{
    return a->choice == ACTION_CHOICE_MODEL_COLOR || a->choice == ACTION_CHOICE_INHERIT_COLOR;
}

static int count(menuCommon_t *s)
{
    if (s->type != MTYPE_ACTION) return ((menuSpinControl_t *)s)->numItems;
    menuAction_t *a = (menuAction_t *)s;
    return a->choice == ACTION_CHOICE_TOGGLE ? 2 : VI_PlayerModelPresetCount() + extra_color_slot(a);
}

static int current(menuCommon_t *s)
{
    if (s->type != MTYPE_ACTION) return ((menuSpinControl_t *)s)->curvalue;
    menuAction_t *a = (menuAction_t *)s;
    if (a->choice == ACTION_CHOICE_TOGGLE) return !!Cvar_VariableInteger(a->toggle_cvar);
    char hex[8];
    const char *value;
    if (a->choice == ACTION_CHOICE_MODEL_COLOR) {
        color_t color;
        bool overridden;
        VI_GetPlayerModelColor(a->cmd,&color,&overridden);
        if (!overridden) return 0;
        Q_snprintf(hex,sizeof(hex),"#%02x%02x%02x",color.u8[0],color.u8[1],color.u8[2]);
        value = hex;
    } else {
        value = Cvar_VariableString(a->cmd);
        if (extra_color_slot(a) && !Q_stricmp(value,"inherit")) return 0;
    }
    int index = VI_PlayerModelPresetIndexByValue(value);
    return index < 0 ? -1 : index+extra_color_slot(a);
}

static void set_color(menuAction_t *a,int index)
{
    const char *hex = extra_color_slot(a) && !index ? NULL : VI_PlayerModelPresetValueByIndex(index-extra_color_slot(a));
    if (a->choice == ACTION_CHOICE_MODEL_COLOR) {
        if (hex) VI_SetPlayerModelColor(a->cmd,hex,FROM_MENU);
        else VI_ResetPlayerModelColor(a->cmd,FROM_MENU);
    } else {
        cvar_t *cv = Cvar_FindVar(a->cmd);
        if (cv) Cvar_SetByVar(cv,hex ? hex : "inherit",FROM_MENU);
    }
    a->refresh_choice(a);
}

void UI_CycleColorChoice(menuAction_t *a,int direction)
{
    int total = count(&a->generic), index = current(&a->generic);
    if (total <= extra_color_slot(a)) return;
    if (index < 0) index = direction > 0 ? extra_color_slot(a) : total-1;
    else index = (index+direction+total)%total;
    set_color(a,index);
}

static const char *label(menuCommon_t *s, int i)
{
    if (s->type == MTYPE_ACTION) {
        menuAction_t *a = (menuAction_t *)s;
        bool ru = CL_MenuRussianDisplayEnabled();
        if (a->choice == ACTION_CHOICE_TOGGLE) return i ? (ru ? "Да" : "Yes") : (ru ? "Нет" : "No");
        if (extra_color_slot(a) && !i) {
            if (a->choice == ACTION_CHOICE_MODEL_COLOR) return ru ? "Авто" : "Auto";
            return ru ? "Наследовать" : "Inherit";
        }
        int index = i-extra_color_slot(a);
        return MenuColors_DisplayName(VI_PlayerModelPresetValueByIndex(index),VI_PlayerModelPresetNameByIndex(index),ru);
    }
    const char *text = Spin_ResolveItemName((menuSpinControl_t *)s, i);
    return text ? text : "";
}

static void reveal(int index)
{
    choice.selected = Q_clip(index, 0, count(choice.item)-1);
    choice.first = Q_clip(choice.first, choice.selected-choice.rows+1, choice.selected);
    choice.first = Q_clip(choice.first, 0, max(0,count(choice.item)-choice.rows));
}

static void layout(menuCommon_t *s)
{
    vrect_t viewport = UI_MenuBookViewport(), r = s->rect;
    const int w = max(1,Q_rint(scr_present.width*uis.scale));
    const int h = max(1,Q_rint(scr_present.height*uis.scale));
    const int margin = min(3,min(w,h)/6);
    choice.step = max(1,min(choice.step,(h-2*margin-2)/2));
    choice.rows = Q_clip((h-2*margin-2)/choice.step-1, 1, min(16,count(s)));
    int width = min(choice.width,w-2*margin), height = (choice.rows+1)*choice.step+2;
    int right = viewport.x+r.x+r.width+5, left = viewport.x+r.x-5-width;
    int x = right+width <= w-margin ? right : left >= margin ? left : w-margin-width;
    int y = viewport.y + r.y - choice.step;
    choice.box = (vrect_t){max(margin,x), Q_clip(y,margin,max(margin,h-height-margin)),width,height};
    reveal(choice.selected);
}

static void open_list(menuCommon_t *s)
{
    choice.item = s;
    choice.open = true;
    choice.text_scale = MenuColors_Size(MENU_SIZE_ITEM);
    const int font = UI_MenuFont_Enabled() ? UI_MenuFont_LineHeight() : CONCHAR_HEIGHT;
    choice.step = max(10,(int)ceilf(font*choice.text_scale)+5);
    int widest = UI_MenuFont_TextWidthScale(Menu_ResolveName(s),choice.text_scale);
    for (int i=0; i<count(s); i++)
        widest = max(widest, UI_MenuFont_TextWidthScale(label(s,i),choice.text_scale));
    choice.width = max(96,widest+28);
    choice.selected = Q_clip(current(s),0,count(s)-1);
    choice.first = max(0,choice.selected-7);
    layout(s);
    UI_StartSound(QMS_IN);
}

bool UI_ChoiceStart(int key)
{
    if ((key != K_MOUSE1 && key != K_SPACE) || !uis.guided_mode_active || uis.activeMenu->keywait)
        return false;
    menuCommon_t *row = key == K_MOUSE1 ? Menu_HitTest(uis.activeMenu) : Menu_ItemAtCursor(uis.activeMenu);
    if (!Menu_HasChoices(row)) return false;
    menuCommon_t *s = row;
    Menu_SetFocus(row);
    if (key == K_SPACE || choice.item == s) open_list(s);
    else {
        choice.item = s;
        choice.first_click = Sys_Milliseconds();
        choice.x0 = mx();
        choice.y0 = my();
    }
    return true;
}

static int row_at(int x,int y)
{
    vrect_t r = choice.box;
    int top = r.y+choice.step+1;
    int rail = count(choice.item) > choice.rows ? 8 : 1;
    if (x <= r.x || x >= r.x+r.width-rail || y < top || y >= top+choice.rows*choice.step) return -1;
    return choice.first + (y-top)/choice.step;
}

static vrect_t thumb(void)
{
    vrect_t r = choice.box;
    int track = choice.rows*choice.step;
    int length = min(track,max(5,(int)((int64_t)track*choice.rows/count(choice.item))));
    int range = max(1,count(choice.item)-choice.rows);
    return (vrect_t){r.x+r.width-7,r.y+choice.step+1+(int)((int64_t)choice.first*(track-length)/range),5,length};
}

static void drag(int y)
{
    vrect_t handle = thumb();
    int travel = max(1,choice.rows*choice.step-handle.height);
    int offset = Q_clip(y-choice.drag_offset-choice.box.y-choice.step-1,0,travel);
    choice.first = Q_rint((double)offset*(count(choice.item)-choice.rows)/travel);
    choice.selected = Q_clip(choice.selected,choice.first,choice.first+choice.rows-1);
}

bool UI_ChoiceMouse(void)
{
    if (!choice.open) return false;
    if (!owner()) { UI_ChoiceReset(); return false; }
    if (choice.dragging) drag(my());
    else if (uis.mouseInside) {
        int row = row_at(mx(),my());
        if (row >= 0) choice.selected = row;
    }
    return true;
}

static void accept(menuCommon_t *s,int index)
{
    UI_ChoiceReset();
    if (index == current(s)) return;
    if (s->type == MTYPE_ACTION) {
        menuAction_t *a = (menuAction_t *)s;
        if (a->choice == ACTION_CHOICE_TOGGLE) UI_StartSound(s->activate(s));
        else { set_color(a,index); UI_StartSound(QMS_MOVE); }
    } else UI_StartSound(Menu_SetChoiceValue((menuSpinControl_t *)s,index));
}

bool UI_ChoiceKey(int key,bool down)
{
    if (!choice.item) return false;
    menuCommon_t *s = owner();
    if (!s) { UI_ChoiceReset(); return false; }
    if (!choice.open) {
        if (down && (key != K_MOUSE1 || (void *)Menu_HitTest(uis.activeMenu) != s ||
                     Sys_Milliseconds()-choice.first_click >= DOUBLE_CLICK_DELAY ||
                     abs(mx()-choice.x0)>4 || abs(my()-choice.y0)>4)) {
            menuFrameWork_t *menu = uis.activeMenu;
            single_click();
            return menu != uis.activeMenu;
        }
        return false;
    }
    if (!down) {
        if (key == K_MOUSE1) choice.dragging = false;
        return true;
    }
    switch (key) {
    case K_ESCAPE: case K_MOUSE2:
        UI_ChoiceReset(); UI_StartSound(QMS_OUT); break;
    case K_UPARROW: case K_KP_UPARROW: reveal(choice.selected-1); break;
    case K_DOWNARROW: case K_KP_DOWNARROW: reveal(choice.selected+1); break;
    case K_PGUP: case K_KP_PGUP: reveal(choice.selected-choice.rows); break;
    case K_PGDN: case K_KP_PGDN: reveal(choice.selected+choice.rows); break;
    case K_HOME: case K_KP_HOME: reveal(0); break;
    case K_END: case K_KP_END: reveal(count(s)-1); break;
    case K_MWHEELUP: case K_MWHEELDOWN: {
        if (!uis.mouseInside) break;
        int offset = key == K_MWHEELUP ? -3 : 3;
        choice.first = Q_clip(choice.first+offset,0,count(s)-choice.rows);
        int under = row_at(mx(),my());
        reveal(under >= 0 ? under : choice.selected+offset);
        break;
    }
    case K_ENTER: case K_KP_ENTER: accept(s,choice.selected); break;
    case K_MOUSE1: {
        if (!uis.mouseInside) break;
        int x=mx(), y=my(), index=row_at(x,y);
        if (index >= 0) { accept(s,index); break; }
        vrect_t r=choice.box, handle=thumb();
        if (count(s)>choice.rows && x>=handle.x-1 && x<r.x+r.width && y>r.y+choice.step && y<r.y+r.height-1) {
            choice.dragging=true;
            choice.drag_offset = y>=handle.y && y<handle.y+handle.height ? y-handle.y : handle.height/2;
            drag(y);
        } else if (x<r.x || x>=r.x+r.width || y<r.y || y>=r.y+r.height) UI_ChoiceReset();
        break;
    }
    }
    return true;
}

static void draw_label(vrect_t r,const char *text,uint32_t color)
{
    if (!text || r.width < 1) return;
    clipRect_t clip = {.left=r.x,.top=r.y,.right=r.x+r.width,.bottom=r.y+r.height};
    R_SetClipRect(&clip);
    R_SetColor(color);
    UI_DrawStyledMenuText(r.x,r.y+2,UI_LEFT,text,choice.text_scale);
    R_ClearColor();
    R_SetClipRect(NULL);
}

void UI_ChoiceDraw(void)
{
    if (!choice.open) return;
    menuCommon_t *s = owner();
    if (!s) { UI_ChoiceReset(); return; }
    layout(s);
    vrect_t r=choice.box;
    uint32_t accent=MenuColors_Get(MENU_COLOR_ACCENT,MakeColor(230,178,66,255));
    uint32_t text=MenuColors_Get(MENU_COLOR_TEXT,U32_WHITE);
    R_DrawFill32(r.x+2,r.y+2,r.width,r.height,MakeColor(0,0,0,105));
    R_DrawFill32(r.x,r.y,r.width,r.height,accent);
    R_DrawFill32(r.x+1,r.y+1,r.width-2,r.height-2,MenuColors_Get(MENU_COLOR_PANEL,MakeColor(20,25,32,255)));
    draw_label((vrect_t){r.x+5,r.y+1,r.width-10,choice.step},Menu_ResolveName(s),accent);
    bool scroll = choice.rows<count(s);
    int checked = current(s);
    for (int j=0;j<choice.rows;j++) {
        int i=choice.first+j, top=r.y+1+(j+1)*choice.step;
        int width=r.width-(scroll ? 9 : 2);
        if (i==choice.selected)
            R_DrawFill32(r.x+1,top,width,choice.step,MenuColors_Get(MENU_COLOR_SELECTION,MakeColor(78,83,98,255)));
        if (i==checked)
            R_DrawFill32(r.x+3,top+2,2,max(1,choice.step-4),accent);
        draw_label((vrect_t){r.x+9,top,width-10,choice.step},label(s,i),
                   i==choice.selected ? MenuColors_Get(MENU_COLOR_SELECTED_TEXT,U32_WHITE) : text);
    }
    if (scroll) {
        vrect_t bar=thumb();
        R_DrawFill32(bar.x,r.y+choice.step+1,bar.width,choice.rows*choice.step,MakeColor(96,96,96,105));
        R_DrawFill32(bar.x,bar.y,bar.width,bar.height,accent);
    }
}

void UI_ChoiceInfo(void)
{
    if (!S_QualificationFixtures() || !uis.activeMenu) return;
    vrect_t view = UI_MenuBookViewport();
    Com_Printf("UI_CHOICE_VIEW offset=%d,%d presentation=%d,%d\n",view.x,view.y,scr_present.x,scr_present.y);
    if (!choice.open || !owner()) return;
    vrect_t r=choice.box;
    Com_Printf("UI_CHOICE rect=%d,%d,%d,%d step=%d rows=%d first=%d selected=%d value=%d count=%d\n",
               r.x,r.y,r.width,r.height,choice.step,choice.rows,choice.first,choice.selected,current(choice.item),count(choice.item));
}
