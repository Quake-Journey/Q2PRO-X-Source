/* Exercise the actual mouse-to-value production handler, without a GL window. */
#ifndef MENU_SOURCE
#define MENU_SOURCE "../src/client/ui/menu.c"
#endif
#include MENU_SOURCE
#include <stdio.h>
#include <stdlib.h>

uiStatic_t uis;
static cvar_t visual;
cvar_t *Cvar_FindVar(const char *name) { return &visual; }
int UI_MenuRowCursorYOffset(void) { return 0; }
void Cvar_SetValue(cvar_t *v, float x, from_t from) { v->value=x; }
bool UI_MenuFont_OwnsCvar(const cvar_t *v) { return false; }
bool CustomFont_OwnsCvar(const cvar_t *v) { return false; }
int MenuColors_SettingCount(void) { return 0; }
cvar_t *MenuColors_Setting(int i) { return NULL; }
void CL_AVFX_ContactPreset_RefreshSlotNames(void) {}
void CL_AVFX_RefreshCustomPresetNames(void) {}
void CL_LightingPreset_RefreshSlotNames(void) {}
void CL_VisibilityPreset_RefreshSlotNames(void) {}
void UI_PersonalRowReread(menuCommon_t *item) {}
void Z_Free(void *p) { free(p); }
char *Z_TagCopyString(const char *s, memtag_t tag) { return s ? strdup(s) : NULL; }
void IF_Init(inputField_t *f, size_t visible, size_t maximum) { abort(); }
void IF_Replace(inputField_t *f, const char *text) { abort(); }

typedef struct { float lo,hi,step; } sample_t;
static const sample_t samples[]={
#include "slider_cases.inc"
};
int main(void)
{
    int checks=0,failures=0;
    for(int style=0;style<2;style++) {
        visual.integer=style;
        for(int i=0;i<q_countof(samples);i++) {
            cvar_t cv={0};
            menuSlider_t s={.cvar=&cv,.minvalue=samples[i].lo,.maxvalue=samples[i].hi,.step=samples[i].step};
            uis.mouseTracker=&s.generic;
            slider_geom_t g;
            Slider_GetGeom(&s,&g);
            for(int x=-10;x<=g.travel+10;x++) {
                uis.mouseCoords[0]=g.pos_zero_x+x;
                s_slider_grab_offset=0;
                Slider_MouseMove(&s);
                checks++;
                if(s.curvalue<s.minvalue-1e-6 || s.curvalue>s.maxvalue+1e-6) {
                    if(failures<4)printf("FAIL style=%d min=%g max=%g step=%g x=%d actual=%g\n",style,s.minvalue,s.maxvalue,s.step,x,s.curvalue);
                    failures++;
                }
            }
        }
    }
    printf("Slider domains: %d cases, %d failures, %d distinct domains, both visual styles\n",checks,failures,(int)q_countof(samples));
    return failures?1:0;
}
