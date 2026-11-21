/* Exercise real backdrop compositing and scene admission for the two roots
 * and a child page. No GPU, game process or operator config is needed. */
#ifndef MENU_SOURCE
#define MENU_SOURCE "../src/client/ui/menu.c"
#endif
#include "../src/client/menu_colors.h"
#include MENU_SOURCE
#include <stdio.h>
#include <stdlib.h>

static cvar_t test_alpha, test_style;
static bool test_intro;
static bool test_world_picker;
static keydest_t test_dest = KEY_MENU;
static int draw_calls, draw_alpha, failures;
static bool geometry;
static float test_sizes[4]={1,1,1,1};
static int shape,focus_min,focus_max,focus_calls;
static bool focus_geometry;
static int row_height = 12, section_bottom;
static void custom_page_draw(menuFrameWork_t *menu) { }

cvar_t *Cvar_Get(const char *name, const char *value, int flags)
{
    if (!strcmp(name, "cl_menu_alpha")) return &test_alpha;
    if (!strcmp(name, "cl_menu_alpha_style")) return &test_style;
    abort();
}
keydest_t Key_GetDest(void) { return test_dest; }
bool CL_StartupIntro_IsActive(void) { return test_intro; }
int UI_VisualWorldMode(void) { return test_world_picker; }
static bool weather_backdrop, weather_see_through;
bool UI_WeatherSeeThrough(void) { return weather_see_through; }
bool UI_WeatherBackdrop(void) { return weather_backdrop; }
void R_DrawFill32(int x, int y, int w, int h, uint32_t color)
{
    if (focus_geometry) { focus_min=min(focus_min,y);focus_max=max(focus_max,y+h);focus_calls++;return; }
    if (geometry) { section_bottom = max(section_bottom, y + h); return; }
    if (x || y || w != uis.width || h != uis.height) abort();
    draw_calls++;
    draw_alpha = color >> 24;
}
void R_DrawKeepAspectPic(int x, int y, int w, int h, qhandle_t pic) { abort(); }
void R_SetAlpha(float alpha) { }
uint32_t MenuColors_Get(menu_color_role_t role, uint32_t fallback) { return fallback; }
bool MenuColors_Custom(menu_color_role_t role) { return false; }
float MenuColors_Size(menu_size_role_t role) { return test_sizes[role]; }
int MenuColors_SelectionStyle(void) {return shape;}
unsigned MenuColors_LayoutRevision(void) { return 0; }
bool MenuColors_Shadow(uint32_t *c,int *d,int *s) {return false;}
uint32_t R_GetColor(void) {return U32_WHITE;}
int UI_MenuFont_TextWidthScale(const char *s,float z) {return strlen(s)*8*z;}
void UI_DrawMenuTextScale(int x,int y,int flags,const char *s,float z) {}
bool CL_AppearancePreset_SlotDisplayName(int slot,char *out,size_t n) {return false;}
size_t Q2PROX_Cp1251ToUtf8(const char *s,char *out,size_t n) { abort(); }
size_t Q_snprintf(char *out,size_t n,const char *fmt,...) { abort(); }

void R_SetColor(uint32_t c) { }
void R_ClearColor(void) { }
bool CL_MenuRussianDisplayEnabled(void) { return false; }
bool UI_MenuFont_Enabled(void) { return row_height == 12; }
int UI_MenuFont_TextWidth(const char *text) { return strlen(text) * 8; }
int UI_MenuRowHeight(void) { return row_height; }
void UI_DrawMenuText(int x, int y, int flags, const char *text) { }
void R_DrawFill8(int x, int y, int w, int h, int c) { }
cvar_t *Cvar_FindVar(const char *name) { return NULL; }
qhandle_t R_RegisterImage(const char *name, imagetype_t type, imageflags_t flags) { return 0; }

static void check(bool value, const char *message, const char *menu)
{
    if (!value) {
        fprintf(stderr, "FAIL %s style=%d alpha=%.2f: %s\n",
                menu, test_style.integer, test_alpha.value, message);
        failures++;
    }
}

int main(void)
{
    menuFrameWork_t pages[] = {
        {.name="game", .transparent=true},
        {.name="main", .transparent=false},
        {.name="options", .transparent=false},
        {.name="bot-page", .transparent=false, .draw=custom_page_draw}
    };
    const float levels[] = {0, 0.25f, 0.5f, 0.95f, 1};
    uis.width=1280; uis.height=720;
    for (int style=0; style<2; style++) {
        test_style.integer=style;
        for (int p=0; p<q_countof(pages); p++) {
            uis.activeMenu=&pages[p];
            for (int a=0; a<q_countof(levels); a++) {
                test_alpha.value=levels[a];
                draw_calls=draw_alpha=0;
                MenuModern_DrawBackdrop(&pages[p]);
                check(UI_IsTransparent() == (style==1 || levels[a]<1),
                      "scene visibility differs from chosen opacity area", pages[p].name);
                check(draw_calls == (style==0 && levels[a]>0),
                      "unexpected full-screen fill count", pages[p].name);
                if (style==0 && levels[a]>0)
                    check(draw_alpha == (int)(255*levels[a]),
                          "full-screen opacity is not cl_menu_alpha", pages[p].name);
            }
        }
    }
    /* The startup scene remains visible at the existing default opacity. */
    test_style.integer=0;
    test_alpha.value=1;
    uis.activeMenu=&pages[1];
    test_world_picker=true;
    check(UI_IsTransparent(), "world picker hides the scene", pages[1].name);
    test_world_picker=false;
    check(!UI_IsTransparent(), "opaque root shows the scene after leaving picker", pages[1].name);
    weather_backdrop = true;
    weather_see_through = true;
    check(UI_IsTransparent(), "translucent weather hides the world", pages[1].name);
    draw_calls = 0;
    MenuModern_DrawBackdrop(uis.activeMenu);
    check(!draw_calls, "menu fill covers the weather layer", pages[1].name);
    weather_see_through = false;
    check(!UI_IsTransparent(), "opaque weather requests the world", pages[1].name);
    weather_backdrop = false;
    test_intro=true; test_style.integer=0; test_alpha.value=1;
    draw_calls=draw_alpha=0;
    MenuModern_DrawBackdrop(&pages[1]);
    check(draw_calls==1 && draw_alpha==120, "startup presentation was covered", "main");
    test_dest=0;
    check(UI_IsTransparent(), "closed menu suppresses the world", "closed");
    /* Real section painter vs the actual layout pitch and focus rectangle.
     * Both stock and Jost text must leave at least two logical pixels. */
    /* Factory density must match the pre-customization menu: the 12px Jost
     * line contains ~9px cap-height and historically uses a 10px row stride. */
    for (row_height=8;row_height<=12;row_height+=4) {
        menuCommon_t ordinary={0}, explanation={.flags=QMF_EXPLANATION};
        menuFrameWork_t personal={.personal_style=true};
        menuCommon_t personal_row={.parent=&personal};
        check(Menu_ItemSpacing(&ordinary)==MENU_SPACING,"factory ordinary row density changed","density");
        check(Menu_ItemSpacing(&explanation)==max(MENU_SPACING,row_height)+6,"factory explanation density changed","density");
        check(Menu_ItemSpacing(&personal_row)==max(MENU_SPACING,row_height+6),"factory personal row density changed","density");
    }
    geometry=true; s_ui_drawing_modern=true; test_alpha.value=1;
    for (row_height=8; row_height<=12; row_height+=4) {
        menuSeparator_t section = {.generic={.name="Section", .flags=QMF_SECTION_HEADER, .y=100, .x=320}};
        section_bottom=0;
        Separator_Draw(&section);
        int next_focus_y = section.generic.y + Menu_ItemSpacing(&section.generic) - 1;
        check(section_bottom + 2 <= next_focus_y, "section intersects next row focus", "geometry");
    }
    focus_geometry=true;
    const float sizes[]={.75f,1.f,1.5f};
    for(row_height=8;row_height<=12;row_height+=4)
      for(int n=0;n<3;n++)for(int f=0;f<3;f++)for(shape=0;shape<2;shape++) {
        test_sizes[MENU_SIZE_ITEM]=sizes[n];test_sizes[MENU_SIZE_SELECTED]=sizes[f];
        menuCommon_t row={.flags=QMF_HASFOCUS,.x=320,.y=100,.rect={200,100,240,12}};
        focus_min=INT_MAX;focus_max=INT_MIN;focus_calls=0;
        Menu_DrawFocusShape(&row,100,440,165);
        check(focus_min>=row.y-1 && focus_max-focus_min<=Menu_RowPitch(),"adjacent row focus strips overlap","shape");
        check(focus_calls<=32,"curved shape uses unbounded draw calls","shape");
        float reserved=Menu_ItemTextScale(&row,true);row.flags=0;
        check(reserved==Menu_ItemTextScale(&row,true),"focus changes layout envelope","scale");
        /* Adjacent compact rows share an edge, never a hit area. Exercise
         * the actual click target resolver, including every pixel on both
         * sides of that edge and the hidden-row exclusion. */
        int pitch=Menu_RowPitch();
        menuCommon_t adjacent[2]={
            {.rect={100,100,200,pitch}},
            {.rect={100,100+pitch,200,pitch}}
        };
        void *targets[]={&adjacent[0],&adjacent[1]};
        menuFrameWork_t hitmenu={.nitems=2,.items=targets};
        uis.mouseCoords[0]=150;
        for(int pixel=0;pixel<2*pitch;pixel++) {
            uis.mouseCoords[1]=100+pixel;
            check(Menu_HitTest(&hitmenu)==&adjacent[pixel/pitch],"click resolves to neighbouring row","mouse");
        }
        adjacent[1].flags=QMF_HIDDEN;
        check(Menu_HitTest(&hitmenu)==NULL,"hidden row accepts click","mouse");
      }
    /* The content envelope must contain cell-wide focus strips and titles,
     * even where the labels themselves are short (runtime defect). */
    for(int i=0;i<4;i++)test_sizes[i]=1;
    uis.width=800;uis.height=500;
    menuAction_t cell={.generic={.type=MTYPE_ACTION,.name="Load",.x=154,.y=200,.rect={140,200,28,12}},.cmd="ui_appearance_save_custom 1"};
    void *grid_items[]={&cell};
    menuFrameWork_t grid={.name="g_appearance_custom",.title="User appearance presets",.nitems=1,.items=grid_items};
    int x0,y0,x1,y1,fx,fw;
    check(Menu_GetModernContentBounds(&grid,&x0,&y0,&x1,&y1),"no content bounds","grid");
    check(Menu_CustomPresetFocusRect(&grid,&cell.generic,&fx,&fw)&&x0<=fx&&x1>=fx+fw,"cell focus escapes content envelope","grid");
    grid.name="factory";grid.title="Long factory appearance preset title";
    check(Menu_GetModernContentBounds(&grid,&x0,&y0,&x1,&y1)&&x1-x0>=UI_MenuFont_TextWidthScale(grid.title,1),"long title escapes content envelope","title");
    printf("Menu alpha/geometry: %d failures; opacity, section spacing, 36 size/shape cases, preset cell and title bounds\n", failures);
    return failures ? 1 : 0;
}
