/* Drive the production input handlers, including live cvar readback and reflow.
 * Only allocation/cvar boundaries are replaced; no copied selection logic. */
#ifndef MENU_SOURCE
#define MENU_SOURCE "../src/client/ui/menu.c"
#endif
#include MENU_SOURCE
#include <stdio.h>
#include <stdlib.h>

uiStatic_t uis;
static int failures, checks, rejected;
static const char *case_name;
static cvar_t *owned[2];
int MenuColors_SettingCount(void) { return 2; }
cvar_t *MenuColors_Setting(int n) { return owned[n]; }
bool UI_MenuFont_OwnsCvar(const cvar_t *v) { return false; }
bool CustomFont_OwnsCvar(const cvar_t *v) { return false; }
void CL_AVFX_ContactPreset_RefreshSlotNames(void) {}
void CL_AVFX_RefreshCustomPresetNames(void) {}
void CL_LightingPreset_RefreshSlotNames(void) {}
void CL_VisibilityPreset_RefreshSlotNames(void) {}
void UI_PersonalRowReread(menuCommon_t *it) {}
void IF_Init(inputField_t *f, size_t visible, size_t maximum) { abort(); }
void IF_Replace(inputField_t *f, const char *text) { abort(); }
void Z_Free(void *p) { free(p); }
char *Z_TagCopyString(const char *s, memtag_t tag) { return s ? strdup(s) : NULL; }
void Cvar_SetByVar(cvar_t *v, const char *s, from_t from)
{
    if (rejected) return;
    char *copy = strdup(s);
    free(v->string); v->string = copy;
    v->integer = atoi(copy); v->value = atof(copy);
}
void Cvar_SetInteger(cvar_t *v, int n, from_t from)
{ char s[32]; snprintf(s,sizeof(s),"%d",n); Cvar_SetByVar(v,s,from); }
static void check(bool ok, const char *what)
{
    checks++;
    if (!ok) { if (failures < 12) fprintf(stderr,"FAIL %s: %s\n",case_name,what); failures++; }
}
static const char *palette_values[] = {
#define NAMED_COLOR(en, ru, value) value,
#include "shared/named_colors.inc"
#undef NAMED_COLOR
};
static void exercise(const char *initial, bool refresh, bool extras)
{
    cvar_t cv = {.default_string=(char *)initial,.string=strdup(initial)};
    char *values[64] = {0};
    int n = q_countof(palette_values) + 2 + (extras ? 2 : 0);
    values[0]=strdup(initial);
    for(int i=0;i<q_countof(palette_values);i++) values[i+1]=strdup(palette_values[i]);
    if(extras) { values[n-3]=strdup("global"); values[n-2]=strdup("custom"); }
    values[n-1]=strdup(initial);
    menuSpinControl_t s = {.generic={.type=MTYPE_PAIRS,.flags=QMF_LIVEUPDATE|(refresh?QMF_REFRESH_ON_CHANGE:0)},
        .cvar=&cv,.itemvalues=values,.numItems=n,.curvalue=0,.color_palette=true};
    Pairs_Push(&s);
    check(s.curvalue==0,"original is selected initially");
    for(int method=0;method<3;method++) {
        s.curvalue=0; Cvar_SetByVar(&cv,initial,FROM_CODE); Pairs_Push(&s);
        for(int i=1;i<=n*2;i++) {
            int expected=method==2 ? (n-i%n)%n : i%n;
            if(method==0) SpinControl_DoEnter(&s); else SpinControl_DoSlide(&s,method==2?-1:1);
            if(refresh) { check(uis.pendingRefresh,"refresh requested"); uis.pendingRefresh=false; Pairs_Push(&s); }
            check(s.curvalue==expected,"every choice reachable in order, including aliases/wrap");
            check(!Q_stricmp(cv.string,values[expected]),"actual cvar matches selected entry");
        }
    }
    /* External preset/console changes must not stick to the dynamic Custom alias. */
    s.curvalue=n-1; Cvar_SetByVar(&cv,"#123456",FROM_CODE); Pairs_Push(&s);
    check(s.curvalue==n-1,"unknown RGB retained");
    Cvar_SetByVar(&cv,"#0000ff",FROM_CODE); Pairs_Push(&s);
    check(s.curvalue!=n-1 && !Q_stricmp(values[s.curvalue],"#0000ff"),"external named colour replaces Custom");
    int before=s.curvalue; rejected=1; SpinControl_DoSlide(&s,1); rejected=0;
    check(s.curvalue==before,"rejected cvar write is reflected honestly");
    cv.default_string="#abcdef"; Pairs_Push(&s);
    check(!strcmp(values[0],"#abcdef"),"late default registration reflected");
    for(int i=0;i<n;i++) free(values[i]);
    free(cv.string);
}
int main(void)
{
    /* Each standard colour as factory default, arbitrary RGB, sentinel values. */
    for(int i=-3;i<(int)q_countof(palette_values);i++) {
        case_name=i==-3?"#123456":i==-2?"global":i==-1?"custom":palette_values[i];
        for(int refresh=0;refresh<2;refresh++) for(int extras=0;extras<2;extras++)
            exercise(case_name,refresh,extras);
    }
    char *values[]={"0","1","1"};
    cvar_t cv={.string=strdup("1")};
    menuSpinControl_t ordinary={.cvar=&cv,.itemvalues=values,.numItems=3,.curvalue=2};
    case_name="ordinary pairs"; Pairs_Push(&ordinary);
    check(ordinary.curvalue==1,"ordinary non-palette first-match behavior unchanged"); free(cv.string);
#ifndef PALETTE_NAVIGATION_BASELINE
    cvar_t master={.string=strdup("0"),.integer=0}, colour={.string=strdup("1")};
    owned[0]=&master;owned[1]=&colour;
    menuSpinControl_t toggle={.generic={.type=MTYPE_TOGGLE,.flags=QMF_LIVEUPDATE},.cvar=&master,.curvalue=1};
    menuSpinControl_t choice={.generic={.type=MTYPE_PAIRS,.flags=QMF_LIVEUPDATE},.cvar=&colour,.itemvalues=values,.numItems=3,.curvalue=0};
    void *items[]={&toggle,&choice}; menuFrameWork_t page={.items=items,.nitems=2};
    case_name="external appearance update";
    Menu_SyncAppearanceValues(&page);
    check(toggle.curvalue==0 && choice.curvalue==1,"live master and palette reflect external update");
    toggle.generic.flags=0;toggle.curvalue=1;Menu_SyncAppearanceValues(&page);
    check(toggle.curvalue==1,"deferred draft is left alone");
    toggle.generic.flags=QMF_LIVEUPDATE;owned[0]=NULL;Menu_SyncAppearanceValues(&page);
    check(toggle.curvalue==1,"unrelated live control is left alone");
    free(master.string);free(colour.string);
#endif
    printf("Palette navigation: %d checks, %d failures; Enter/left/right, refresh, duplicates, presets, rejection\n",checks,failures);
    return failures ? 1 : 0;
}
