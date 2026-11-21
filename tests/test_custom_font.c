#include "../src/client/custom_font.c"
#include <assert.h>

/* Each role registers mode, family, file and bold. */
static cvar_t vars[4 * CUSTOM_FONT_COUNT];
static int count, builds, uploads[CUSTOM_FONT_COUNT], warnings, draws;
static float min_x, min_y, max_x, max_y;
static qhandle_t last_image;
void Com_Error(error_type_t type, const char *fmt, ...) { abort(); }
void Com_LPrintf(print_type_t type, const char *fmt, ...) { warnings++; }
void Z_Free(void *p) { free(p); }
cvar_t *Cvar_Get(const char *name, const char *value, int flags)
{
    for (int i=0;i<count;i++) if (!strcmp(name, vars[i].name)) return &vars[i];
    assert(count < q_countof(vars));
    cvar_t *v=&vars[count++];
    v->name=strdup(name);v->string=(char *)value;v->integer=atoi(value);v->flags=flags;
    return v;
}
static void set(const char *name, const char *value)
{
    for (int i=0;i<count;i++) if (!strcmp(name,vars[i].name)) {
        vars[i].string=(char *)value;vars[i].integer=atoi(value);
        vars[i].changed(&vars[i]);return;
    }
    assert(false);
}
bool UI_NativeFont_Build(int source, const char *name, bool bold,
                        native_menu_glyph_t *g, int n, byte **pixels, float *ascent, float *height)
{
    builds++;
    assert(source==2 || source==3);
    assert(n==256 && g[0xc0].cp==0x410 && g[0xff].cp==0x44f && g[0xa8].cp==0x401 && g[0xb8].cp==0x451);
    if (!strcmp(name,"missing.ttf")) return false;
    *ascent=70;*height=90;
    /* Wide overhang and accents deliberately extend beyond nominal metrics. */
    for(int i=0;i<n;i++) {g[i].w=40+i%25;g[i].h=80;g[i].xoff=-4;g[i].yoff=-2;g[i].adv=48;}
    g[40].h=100;
    *pixels=malloc(1);return true;
}
qhandle_t R_UpdateInterfaceFontAtlas(int role, int w, int h, byte *pixels)
{
    assert(role>=0 && role<CUSTOM_FONT_COUNT && w==2048 && h==2048 && pixels);
    uploads[role]++;return role+1;
}
void R_DrawStretchPicUV(float x,float y,float w,float h,float s1,float t1,float s2,float t2,qhandle_t image)
{
    assert(x>=min_x-.001 && y>=min_y-.001 && x+w<=max_x+.001 && y+h<=max_y+.001);
    draws++;last_image=image;
}
static bool draw(int role, int b, int w, int h)
{
    min_x=10;min_y=20;max_x=10+w;max_y=20+h;
    return CustomFont_DrawByte(role,10,20,b,w,h);
}
int main(void)
{
    CustomFont_Init();CustomFont_Init();assert(count==12);
    for(int i=0;i<3;i++) assert(!draw(i,'A',8,12));
    assert(!builds);
    set("cl_console_font_mode","2");
    for(int i=32;i<256;i++) if(i!=127) assert(draw(0,i,8,12));
    assert(builds==1 && uploads[0]==1 && last_image==1);
    assert(!draw(0,1,8,12) && !draw(0,127,8,12));
    assert(!draw(1,'A',12,16) && !draw(2,'A',8,8));
    set("cl_browser_font_mode","3");set("cl_browser_font_file","test.ttf");
    assert(draw(1,0xff,12,16) && builds==2 && uploads[1]==1 && last_image==2);
    set("cl_hud_font_mode","2");assert(draw(2,'W',8,8) && last_image==3);
    set("cl_console_font_family","Other");assert(draw(1,'M',12,16) && builds==3);
    assert(draw(0,'M',8,12) && builds==4 && uploads[0]==2);
    set("cl_browser_font_file","missing.ttf");
    for(int i=0;i<30;i++) assert(!draw(1,'A',12,16));
    assert(builds==5 && warnings==1);
    assert(draw(0,'A',8,12) && draw(2,'A',8,8) && builds==5);
    set("cl_browser_font_file","test.ttf");assert(draw(1,'A',12,16) && builds==6);
    CustomFont_VidRestart();
    for(int i=0;i<3;i++) assert(draw(i,'A',8,12));
    assert(builds==9);
    set("cl_console_font_mode","1");assert(!draw(0,'A',8,12));
    set("cl_browser_font_mode","0");assert(!draw(1,'A',12,16));
    set("cl_hud_font_mode","99");assert(!draw(2,'A',8,8));
    assert(builds==9 && draws>220);
    /* Mod-owned fonts must never alias another atlas or lose global scope. */
    for(int role=CUSTOM_FONT_TDM_SCORE;role<CUSTOM_FONT_COUNT;role++) {
        char prefix[64],name[80];
        snprintf(prefix,sizeof(prefix),"cl_modui_test_%d_font",role);
        CustomFont_Bind(role,prefix); CustomFont_Bind(role,prefix);
        snprintf(name,sizeof(name),"%s_mode",prefix); set(name,"2");
        assert(draw(role,0xc0,8,12) && last_image==role+1 && uploads[role]==1);
        assert(fonts[role].mode->flags & CVAR_Q2PROXCFG_GLOBAL);
    }
    assert(count==q_countof(vars));
    custom_font_glyph_t g1,g2;int old_draws=draws,old_builds=builds;
    assert(CustomFont_GetGlyph(CUSTOM_FONT_TDM_SCORE,'A',10,&g1));
    assert(CustomFont_GetGlyph(CUSTOM_FONT_TDM_SCORE,'A',20,&g2));
    assert(g2.advance==2*g1.advance && g2.w==2*g1.w && g2.h==2*g1.h && g1.atlas==CUSTOM_FONT_TDM_SCORE+1);
    assert(draws==old_draws && builds==old_builds);
    assert(!CustomFont_GetGlyph(CUSTOM_FONT_TDM_SCORE,1,10,&g1));
    puts("PASS: independent roles, live invalidation, fixed-cell bounds, Cyrillic mapping, bounded cache, one-shot failure, restart, defaults");
    return 0;
}
