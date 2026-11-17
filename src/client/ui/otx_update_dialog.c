/* OpenTDM-X updater modal. The worker owns the transaction; this view may be
 * closed at any time without stopping it or replacing a running bot server. */
#include "ui.h"
#include "dialog_style.h"
#include "../otx_host.h"

static menuFrameWork_t dialog;
static bool active;
static int focus, previous_state;

typedef struct {
    vrect_t panel, bar, primary, secondary, close;
    char lines[32][384];
    int count, body_y;
} update_layout_t;

static bool russian(void) { return CL_MenuRussianDisplayEnabled(); }
static int state(void) { return OTX_UpdateBusy() ? 0 : OTX_UpdateStaged() ? 1 : OTX_UpdateAvailable() ? 2 : 3; }
static const char *primary_label(void)
{
    switch (state()) {
    case 0: return russian() ? "Отменить загрузку" : "Cancel download";
    case 1: return russian() ? "Перезапустить" : "Restart";
    case 2: return russian() ? "Загрузить снова" : "Retry download";
    default: return russian() ? "Проверить обновления" : "Check for updates";
    }
}
static const char *secondary_label(void)
{
    return state() == 0 ? (russian() ? "В фоне" : "Run in background") :
           state() == 1 ? (russian() ? "Позже" : "Later") : (russian() ? "Закрыть" : "Close");
}

static void wrap(update_layout_t *l, const char *text, int width)
{
    while (*text && l->count < q_countof(l->lines)) {
        char *line = l->lines[l->count++];
        int len = 0, space = -1;
        const char *break_at = NULL;
        while (*text == ' ') text++;
        while (*text && len < sizeof(l->lines[0]) - 5) {
            const char *at = text;
            byte c = *text;
            int n = c < 128 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : 4;
            for (int j = 0; j < n && *text; j++) line[len++] = *text++;
            line[len] = 0;
            if (UI_DialogTextWidth(line) > width && len > n) {
                len -= n; line[len] = 0; text = at;
                if (break_at) { line[space] = 0; text = break_at; }
                break;
            }
            if (c == ' ') { space = len - 1; break_at = text; }
        }
        line[len] = 0;
    }
}

static void layout(update_layout_t *l)
{
    char text[512];
    ui_dialog_fit = 1;
    for (int pass = 0; pass < 8; pass++) {
        memset(l, 0, sizeof(*l));
        int w = min(650, max(120, uis.width - 24));
        OTX_UpdateStateText(text, sizeof(text));
        wrap(l, text, w - 36);
        if (state() == 0)
            wrap(l, russian() ? "Можно продолжать игру. Закрытие окна не прерывает загрузку." :
                 "You can keep playing. Closing this window does not cancel the download.", w - 36);
        else if (state() == 1)
            wrap(l, russian() ? "Пакет проверен. Перезапуск завершит локальную игру с ботами и установит обновление. Настройки сохранятся." :
                 "The package is verified. Restarting ends your local bot game and installs the update. Your settings are kept.", w - 36);
        else
            wrap(l, russian() ? "Установленная версия ботов не изменена." : "The installed bot version has not changed.", w - 36);
        int h = UI_DialogBodyTop() + l->count * UI_DialogRowHeight() + 38 + UI_DialogButtonHeight() + 18;
        if (h > uis.height - 20 && pass < 7) { ui_dialog_fit *= .8f; continue; }
        l->panel = (vrect_t){(uis.width-w)/2, max(0,(uis.height-h)/2),w,h};
        l->body_y = l->panel.y + UI_DialogBodyTop();
        l->bar = (vrect_t){l->panel.x+18, l->body_y+l->count*UI_DialogRowHeight()+12,w-36,8};
        int pw = max(100, UI_MenuFont_TextWidthScale(primary_label(),UI_DialogScale(MENU_DIALOG_BUTTON))+24);
        int sw = max(100, UI_MenuFont_TextWidthScale(secondary_label(),UI_DialogScale(MENU_DIALOG_BUTTON))+24);
        int limit = (w-48)/2;
        pw=min(pw,limit); sw=min(sw,limit);
        int x=l->panel.x+(w-pw-sw-12)/2, y=l->bar.y+24, bh=UI_DialogButtonHeight();
        l->primary=(vrect_t){x,y,pw,bh}; l->secondary=(vrect_t){x+pw+12,y,sw,bh};
        int cs=UI_DialogCloseSize();
        l->close=(vrect_t){l->panel.x+w-cs-8,l->panel.y+7,cs,cs};
        return;
    }
}

static void button(const vrect_t *r, const char *label, bool selected)
{
    bool hover=UI_CursorInRect(r);
    R_DrawFill32(r->x,r->y,r->width,r->height,MenuColors_Get(selected||hover ? MENU_COLOR_DIALOG_SELECTED : MENU_COLOR_DIALOG_BUTTON,
        selected||hover ? MakeColor(60,100,140,245) : MakeColor(30,45,60,240)));
    uint32_t rim=MenuColors_Get(MENU_COLOR_DIALOG_ACCENT,MakeColor(100,170,210,240));
    R_DrawFill32(r->x,r->y,r->width,1,rim);
    R_DrawFill32(r->x,r->y+r->height-1,r->width,1,rim);
    R_DrawFill32(r->x,r->y,1,r->height,rim);
    R_DrawFill32(r->x+r->width-1,r->y,1,r->height,rim);
    R_SetColor(MenuColors_Get(selected||hover ? MENU_COLOR_DIALOG_SELECTED_TEXT : MENU_COLOR_DIALOG_BUTTON_TEXT,U32_WHITE));
    UI_DialogButtonText(r,label);
    R_ClearColor();
}

static void draw(menuFrameWork_t *self)
{
    (void)self;
    if (uis.menuDepth>=2) {
        menuFrameWork_t *parent=uis.layers[uis.menuDepth-2];
        if (parent->draw) parent->draw(parent); else Menu_Draw(parent);
    }
    if (previous_state != state()) { previous_state=state(); focus=1; }
    update_layout_t l; layout(&l);
    R_ClearColor();
    R_DrawFill32(0,0,uis.width,uis.height,MakeColor(0,0,0,150));
    R_DrawFill32(l.panel.x,l.panel.y,l.panel.width,l.panel.height,MenuColors_Get(MENU_COLOR_DIALOG_PANEL,MakeColor(17,22,29,248)));
    R_DrawFill32(l.panel.x,l.panel.y,l.panel.width,2,MenuColors_Get(MENU_COLOR_DIALOG_ACCENT,MakeColor(100,170,220,255)));
    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TITLE,U32_WHITE));
    UI_DialogTitle(uis.width/2,l.panel.y+15,UI_CENTER,russian()?"Обновление OpenTDM-X":"OpenTDM-X update",l.panel.width-80);
    R_SetColor(MenuColors_Get(MENU_COLOR_DIALOG_TEXT,U32_WHITE));
    for(int i=0;i<l.count;i++) UI_DialogText(l.panel.x+18,l.body_y+i*UI_DialogRowHeight(),UI_LEFT,l.lines[i]);
    R_ClearColor();
    R_DrawFill32(l.bar.x,l.bar.y,l.bar.width,l.bar.height,MenuColors_Get(MENU_COLOR_DIALOG_BUTTON,MakeColor(35,45,60,255)));
    float progress=OTX_UpdateStaged()?1:OTX_UpdateProgress();
    if(progress>=0) R_DrawFill32(l.bar.x,l.bar.y,(int)(l.bar.width*progress),l.bar.height,MenuColors_Get(MENU_COLOR_DIALOG_ACCENT,MakeColor(100,180,235,255)));
    else if(OTX_UpdateBusy()) {
        int w=max(8,l.bar.width/6), x=(uis.realtime/5)%(l.bar.width+w)-w;
        int a=max(0,x), b=min(l.bar.width,x+w);
        if(b>a) R_DrawFill32(l.bar.x+a,l.bar.y,b-a,l.bar.height,MenuColors_Get(MENU_COLOR_DIALOG_ACCENT,MakeColor(100,180,235,255)));
    }
    button(&l.primary,primary_label(),focus==0);
    button(&l.secondary,secondary_label(),focus==1);
    button(&l.close,"X",false);
}

static void activate(void)
{
    if(focus==1) { UI_PopMenu(); return; }
    switch(state()) {
    case 0: OTX_UpdateCancel(); break;
    case 1: OTX_UpdateRestart(); break;
    case 2: OTX_UpdateDownload(); break;
    default: OTX_UpdateCheckNow(true); break;
    }
}
static menuSound_t keydown(menuFrameWork_t *self,int key)
{
    (void)self;
    if(key==K_ESCAPE||key==K_MOUSE2) { UI_PopMenu(); return QMS_OUT; }
    if(key==K_TAB||key==K_LEFTARROW||key==K_RIGHTARROW||key==K_UPARROW||key==K_DOWNARROW) { focus^=1; return QMS_MOVE; }
    if(key==K_ENTER||key==K_KP_ENTER) { activate(); return QMS_IN; }
    if(key==K_MOUSE1) {
        update_layout_t l; layout(&l);
        if(UI_CursorInRect(&l.close)) { UI_PopMenu(); return QMS_OUT; }
        if(UI_CursorInRect(&l.primary)) { focus=0; activate(); }
        else if(UI_CursorInRect(&l.secondary)) { focus=1; activate(); }
        return QMS_SILENT;
    }
    return QMS_NOTHANDLED;
}
static void pop(menuFrameWork_t *self) { (void)self; active=false; }
static void size_dialog(menuFrameWork_t *self) { (void)self; }
void UI_OTXUpdateDialogInit(void)
{
    memset(&dialog,0,sizeof(dialog));
    active=false;
    dialog.name="q2prox_otx_update_progress";
    dialog.transparent=true;
    dialog.inherit_parent_scale=true;
    dialog.draw=draw; dialog.keydown=keydown; dialog.pop=pop; dialog.size=size_dialog;
}
void UI_OTXUpdateDialogOpen(void)
{
    if(!uis.initialized||active) return;
    focus=1; previous_state=state(); active=true;
    UI_PushMenu(&dialog);
}
