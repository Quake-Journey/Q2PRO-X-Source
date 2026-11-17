#pragma once
#include "../menu_colors.h"

/* Per-controller fit: layout and input share the same metrics. A child modal
 * recomputes its own fit after drawing its parent; no global renderer scale. */
static float ui_dialog_fit = 1;
static inline float UI_DialogScale(menu_dialog_size_t role)
{ return MenuColors_DialogSize(role) * ui_dialog_fit; }
static inline int UI_DialogHeight(menu_dialog_size_t role)
{ return max(1, (int)ceilf(UI_MenuRowHeight() * UI_DialogScale(role))); }
static inline int UI_DialogRowHeight(void) { return UI_DialogHeight(MENU_DIALOG_TEXT); }
static inline int UI_DialogBodyTop(void) { return max(42, 15 + UI_DialogHeight(MENU_DIALOG_TITLE) + 15); }
static inline int UI_DialogButtonHeight(void) { return max(24, UI_DialogHeight(MENU_DIALOG_BUTTON) + 10); }
static inline int UI_DialogFieldHeight(void) { return max(24, UI_DialogRowHeight() + 10); }
static inline int UI_DialogCloseSize(void) { return max(18, UI_DialogHeight(MENU_DIALOG_BUTTON) + 4); }
static inline int UI_DialogTextWidth(const char *text)
{ return UI_MenuFont_TextWidthScale(text, UI_DialogScale(MENU_DIALOG_TEXT)); }
static inline void UI_DialogText(int x,int y,int flags,const char *text)
{ UI_DrawMenuTextScale(x,y,flags,text,UI_DialogScale(MENU_DIALOG_TEXT)); }
static inline void UI_DialogTitle(int x,int y,int flags,const char *text,int width)
{
    float scale=UI_DialogScale(MENU_DIALOG_TITLE);
    int measured=UI_MenuFont_TextWidthScale(text,scale);
    if(measured>width && measured>0)scale*=max(1,width)/(float)measured;
    UI_DrawMenuTextScale(x,y,flags,text,scale);
}
static inline void UI_DialogButtonText(const vrect_t *r,const char *text)
{
    float scale=UI_DialogScale(MENU_DIALOG_BUTTON);
    int measured=UI_MenuFont_TextWidthScale(text,scale);
    if(measured>r->width-8 && measured>0)scale*=max(1,r->width-8)/(float)measured;
    int height=max(1,(int)ceilf(UI_MenuRowHeight()*scale));
    UI_DrawMenuTextScale(r->x+r->width/2,r->y+(r->height-height)/2,UI_CENTER,text,scale);
}
