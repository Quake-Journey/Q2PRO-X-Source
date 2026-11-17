#include "../src/client/menu_colors.c"
#include <assert.h>
#include <stdio.h>

void Com_Error(error_type_t type,const char *fmt,...) {abort();}
void Com_LPrintf(print_type_t type,const char *fmt,...) {}
static cvar_t vars[128];
static int count, calls, main_chars;
static uint32_t ink;
static char drawn[MAX_STRING_CHARS];
cvar_t *Cvar_Get(const char *name, const char *value, int flags)
{
    for (int i=0;i<count;i++) if (!strcmp(vars[i].name,name)) return &vars[i];
    assert(count<q_countof(vars));
    cvar_t *v=&vars[count++];
    v->name=strdup(name); v->string=(char*)value; v->default_string=(char*)value;
    v->flags=flags; v->integer=atoi(value); v->value=atof(value);
    return v;
}
static void set(const char *name, const char *value)
{
    for (int i=0;i<count;i++) if (!strcmp(vars[i].name,name)) {
        vars[i].string=(char*)value; vars[i].integer=atoi(value); vars[i].value=atof(value);
        if (vars[i].changed) vars[i].changed(&vars[i]);
        return;
    }
    assert(!"unregistered appearance setting");
}
bool SCR_ParseColor(const char *text, color_t *c)
{
    unsigned r,g,b;
    if (strlen(text)!=7 || text[0]!='#' || sscanf(text+1,"%2x%2x%2x",&r,&g,&b)!=3) return false;
    c->u32=MakeColor(r,g,b,255); return true;
}
void R_SetColor(uint32_t color) { ink=color; }
unsigned Sys_Milliseconds(void) { return 1234; }
bool R_PrewarmStartupIntroMenuEffect(void) { return true; }
void R_DrawStartupIntroMenuEffect(r_startup_intro_menu_stage_t stage,
    qhandle_t logo, int lw, int lh, int x, int y, int w, int h,
    double time, uint64_t seed, double duration, float gain, double tail,
    unsigned flags, const r_menu_logo_colors_t *colors)
{
    assert(stage==R_STARTUP_MENU_LOGO_TINT && colors->custom && !flags);
    assert(colors->logo[0]==1 && colors->logo[1]==.2f && colors->logo[2]==0);
}
static int width(const char *s,int n) { return n*8; }
static void draw(int x,int y,int n,const char *s)
{
    calls++;
    if ((ink>>24)==255) { memcpy(drawn+main_chars,s,n); main_chars+=n; }
}
int main(void)
{
    MenuColors_Init();
    for(int i=0;i<count;i++) assert((vars[i].flags&(CVAR_ARCHIVE|CVAR_Q2PROXCFG_GLOBAL))==(CVAR_ARCHIVE|CVAR_Q2PROXCFG_GLOBAL));
    const uint32_t fallback=MakeColor(11,22,33,57);
    for(int i=0;i<MENU_COLOR_COUNT;i++) assert(MenuColors_Get(i,fallback)==fallback);
    for(int group=0;group<8;group++) {
        set(defaults[group]->name,"0");
        for(int i=0;i<MENU_COLOR_COUNT;i++) if(palette(i)==group) {
            set(colors[i]->name,"#ff3300");
            assert(MenuColors_Get(i,fallback)==MakeColor(255,51,0,57));
            vec3_t rgb; MenuColors_RGB(i,rgb);
            assert(rgb[0]==1 && rgb[1]==.2f && rgb[2]==0);
            set(colors[i]->name,"invalid");
            color_t expected = {.u32=0}; assert(SCR_ParseColor(colors[i]->default_string,&expected));
            assert(MenuColors_Get(i,fallback)==((expected.u32&0xffffff)|(57u<<24)));
            set(colors[i]->name,"#ff3300");
        } else if(!MenuColors_Custom(i)) assert(MenuColors_Get(i,fallback)==fallback);
        set(defaults[group]->name,"1");
        for(int i=0;i<MENU_COLOR_COUNT;i++) assert(MenuColors_Get(i,fallback)==fallback);
    }
    set("cl_menu_colors_default","0");
    assert(MenuColors_Get(MENU_COLOR_WINDOW_PANEL,fallback)==MenuColors_Get(MENU_COLOR_PANEL,fallback));
    assert(MenuColors_Get(MENU_COLOR_WINDOW_ERROR,fallback)==fallback);
    /* A saved menu theme with default dialog styling must not reopen a blue
     * modal. Explicit dialog styling still has priority, including opacity. */
    set("cl_menu_color_panel","#210f1c");
    set("cl_menu_color_title","#c58aae");
    set("cl_menu_color_text","#e9c4dc");
    set("cl_menu_color_accent","#d496bc");
    set("cl_menu_color_section","#48253b");
    set("cl_menu_color_selection","#62334f");
    set("cl_menu_color_selected_text","#fff3fb");
    set("cl_menu_color_background","#120711");
    set("cl_menu_dialog_default","1");
    const menu_color_role_t dialog_sources[]={MENU_COLOR_PANEL,MENU_COLOR_TITLE,MENU_COLOR_TEXT,
        MENU_COLOR_ACCENT,MENU_COLOR_SECTION,MENU_COLOR_SELECTION,MENU_COLOR_TEXT,
        MENU_COLOR_SELECTED_TEXT,MENU_COLOR_BACKGROUND,MENU_COLOR_TEXT,MENU_COLOR_ACCENT};
    for(int i=0;i<q_countof(dialog_sources);i++) {
        assert(MenuColors_Custom(MENU_COLOR_DIALOG_PANEL+i));
        assert(MenuColors_Get(MENU_COLOR_DIALOG_PANEL+i,fallback)==MenuColors_Get(dialog_sources[i],fallback));
    }
    set("cl_menu_color_panel","#110022");
    assert(MenuColors_Get(MENU_COLOR_DIALOG_PANEL,fallback)==MakeColor(17,0,34,57));
    set("cl_menu_dialog_default","0");
    set("cl_menu_dialog_color_panel","#123456");
    assert(MenuColors_Get(MENU_COLOR_DIALOG_PANEL,fallback)==MakeColor(18,52,86,57));
    set("cl_menu_dialog_default","1");
    set("cl_menu_color_text","#ff3300"); /* Restore the following reload fixture. */
    unsigned old_color_revision=MenuColors_ColorRevision();
    set("cl_menu_colors_default","1");
    assert(MenuColors_ColorRevision()>old_color_revision);
    MenuColors_Init(); /* Cvar values survive a menu/renderer reload. */
    set("cl_menu_colors_default","0");
    assert(MenuColors_Get(MENU_COLOR_TEXT,fallback)==MakeColor(255,51,0,57));
    assert(!MenuColors_Custom(MENU_COLOR_LOGO));
    assert(!MenuColors_DrawLogo(100,100,0,0,80,20,1,1,MENU_COLOR_LOGO));
    set("cl_menu_logo_colors_default","0");
    assert(MenuColors_DrawLogo(100,100,0,0,80,20,1,1,MENU_COLOR_LOGO));
    const char *label="Q2PRO-X 1.6 Final by ly, 2026-11-07";
    MenuColors_DrawVersion(0,0,12,label,width,draw);
    assert(calls==1 && main_chars==strlen(label) && !memcmp(drawn,label,main_chars));
    set("cl_menu_version_default","0");
    for(int mode=0;mode<=5;mode++) {
        char value[2]={(char)('0'+mode),0}; set("cl_menu_version_effect",value);
        calls=main_chars=0;
        MenuColors_DrawVersion(0,0,12,label,width,draw);
        assert(main_chars==strlen(label) && !memcmp(drawn,label,main_chars));
        assert(calls>=main_chars && calls<=9*main_chars);
    }
    int np;const menu_named_color_t *palette=MenuColors_Palette(&np);assert(np>=29);
    bool blue=false,brown=false,pink=false;
    for(int i=0;i<np;i++){blue|=!strcmp(palette[i].value,"#0000ff");brown|=!strcmp(palette[i].en,"Brown");pink|=!strcmp(palette[i].en,"Pink");}
    assert(blue && brown && pink);
    set("cl_menu_size_item","1.5");assert(MenuColors_Size(MENU_SIZE_ITEM)==1);
    unsigned revision=MenuColors_LayoutRevision();set("cl_menu_sizes_default","0");
    assert(MenuColors_Size(MENU_SIZE_ITEM)==1.5f && MenuColors_LayoutRevision()>revision);
    sizes[MENU_SIZE_ITEM]->value=NAN;assert(MenuColors_Size(MENU_SIZE_ITEM)==1);
    set("cl_menu_size_selected","99");assert(MenuColors_Size(MENU_SIZE_SELECTED)==1.5f);
    assert(MenuColors_DialogSize(MENU_DIALOG_TEXT)==1);
    set("cl_menu_dialog_size_text","1.5");assert(MenuColors_DialogSize(MENU_DIALOG_TEXT)==1);
    set("cl_menu_dialog_default","0");assert(MenuColors_DialogSize(MENU_DIALOG_TEXT)==1.5f);
    dialog_sizes[MENU_DIALOG_TEXT]->value=NAN;assert(MenuColors_DialogSize(MENU_DIALOG_TEXT)==1);
    uint32_t shadow;int distance,softness;assert(!MenuColors_Shadow(&shadow,&distance,&softness));
    set("cl_menu_text_shadow","1");set("cl_menu_shadow_color","#ff0000");set("cl_menu_shadow_distance","-99");
    assert(MenuColors_Shadow(&shadow,&distance,&softness) && distance==0 && (shadow&0xffffff)==255);
    assert(MenuColors_SettingCount()==count);
    for(int i=0;i<count;i++)assert(MenuColors_Setting(i));
    puts("Menu colors: PASS (90 global settings, independent defaults, live colors, invalid fallback, alpha, reload, exact version text in 6 modes)");
    return 0;
}
