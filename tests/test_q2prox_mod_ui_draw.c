/* Draw the production window and HUD through a recording renderer. The menu
 * metrics deliberately include the large leading of a CJK Windows family. */
static int hud_pick_count;
static arena_widget_t hud_pick_kind;
static bool hud_picking;
bool AH_Picking(void) { return hud_picking; }
void AH_PickBox(arena_widget_t kind, vrect_t rect, int width, int height)
{
    assert(rect.width>0 && rect.height>0);
    hud_pick_kind=kind;
    hud_pick_count++;
}
uiStatic_t uis;
static uint32_t draw_color=U32_WHITE;
static float draw_scale, glyph_y, glyph_h;
static int fill_count, cursor_draws, underline_count;
static float glyph_xs[64];
static int glyph_count;
static float ink_left,ink_right;
static int space_width=6;
static vrect_t focus_rect;
static bool russian;
static uintptr_t tooltip_key;
static char tooltip_text[1024];
uint32_t R_GetColor(void) { return draw_color; }
void R_SetColor(uint32_t c) { draw_color=c; }
void R_SetScale(float s) { draw_scale=s; }
void R_DrawPic(int x,int y,qhandle_t pic) { cursor_draws++; }
void R_DrawFill32(int x,int y,int w,int h,uint32_t c)
{ fill_count++; if(w>1 && h==1) underline_count++; }
void R_DrawStretchPicUV(float x,float y,float w,float h,float a,float b,float c,float d,qhandle_t font)
{ glyph_y=y;glyph_h=h;if(draw_color&0xffffffu) {ink_left=min(ink_left,x);ink_right=max(ink_right,x+w);} if(glyph_count<q_countof(glyph_xs)) glyph_xs[glyph_count++]=x; }
uint32_t MenuColors_Get(menu_color_role_t role,uint32_t fallback) { return fallback; }
float MenuColors_Size(menu_size_role_t role) { return role==MENU_SIZE_ITEM?1.2f:1.5f; }
float Cvar_VariableValue(const char *name) { return .9f; }
bool CL_MenuRussianDisplayEnabled(void) { return russian; }
void UI_DrawHoverHint(ui_hover_hint_t *state,uintptr_t key,const char *text,int w,int h,int x,int y,unsigned now)
{ tooltip_key=key;Q_strlcpy(tooltip_text,text?text:"",sizeof(tooltip_text)); }
bool SCR_OledCursorSuppressed(void) { return false; }
bool SCR_ParseColor(const char *s,color_t *c) { c->u32=U32_WHITE;return true; }
qhandle_t UI_LegacyRussianFont(void) { return 2; }
bool UI_MenuFont_Enabled(void) { return true; }
unsigned UI_MenuFont_Revision(void) { return 1; }
int UI_MenuFont_LineHeight(void) { return 12; }
int UI_MenuRowHeight(void) { return 12; }
int UI_MenuFont_TextWidthScale(const char *s,float scale) { return (int)ceilf((!strcmp(s," ")?space_width:strlen(s)*6)*scale); }
qhandle_t UI_MenuFont_Atlas(void) { return 1; }
int UI_MenuFont_LayoutScale(int x,int y,int flags,const char *s,float scale,menu_font_layout_glyph_t *g,int n,menu_font_layout_bound_t *b)
{
    if(!strcmp(s,"HgЙЁру")) { *b=(menu_font_layout_bound_t){.y=4,.w=30,.h=8};return 6; }
    int count=0,pen=0;
    for(int i=0;s[i] && count<n;i++) {
        if(s[i]!=' ') g[count++]=(menu_font_layout_glyph_t){.x=pen,.y=4,.w=5,.h=6};
        pen+=5;
    }
    *b=(menu_font_layout_bound_t){.x=0,.y=4,.w=pen,.h=6};
    return count;
}
int IFaceFont_DrawRoleByte(int role,int x,int y,int b,int w,int h,qhandle_t font) { return w; }
bool CustomFont_GetGlyph(custom_font_role_t role,int code,float height,custom_font_glyph_t *out)
{
    *out=(custom_font_glyph_t){.w=code==' '?0:height*.45f,.h=height,.advance=height*.5f,.atlas=3};return true;
}
void UI_DrawMenuFocusBox(int x,int y,int w,int h,int tx,int tw,int alpha)
{ focus_rect=(vrect_t){x,y,w,h}; }
void UI_DrawStyledMenuText(int x,int y,int flags,const char *s,float scale) { }
int main(void)
{
    ModUI_Init();
    profiles[2].master->integer=1;
    cls.state=ca_active;cls.active=ACT_ACTIVATED;cls.key_dest=KEY_GAME;
    Q_strlcpy(cl.gamedir,"openffa",sizeof(cl.gamedir));
    cl.frame.ps.stats[STAT_LAYOUTS]=LAYOUTS_LAYOUT;
    ModUI_Surface(2);
    assert(ModUI_DrawText(100,20,UI_RIGHT,"ABC",8,8,1)==100);
    assert(ModUI_DrawText(100,20,UI_LEFT,"ABC",8,8,1)==124);
    assert(ModUI_DrawText(100,20,UI_CENTER,"ABC",8,8,1)==112);
    assert(glyph_h>=6 && glyph_y==20); /* ink fills row, stable top */
    glyph_count=0;
    assert(ModUI_DrawText(0,0,0,"AA  BB",8,8,1)==48);
    assert(glyph_count==8 && glyph_xs[1]==0 && glyph_xs[3]==5 && glyph_xs[5]==32 && glyph_xs[7]==37);
    assert(!underline_count); /* no ruled-paper HUD */
    assert(fill_count==0); /* ordinary HUD: no strips, even behind numbers */
    int fills=fill_count;
    ModUI_DrawText(0,0,0,"   ",8,8,1);assert(fill_count==fills);
    assert(draw_color==U32_WHITE);
    /* OpenFFA's xr -44 five-cell block: captions, padded values, signs and
     * timer must all end at width-4. OpenTDM names use the same contract. */
    const char *right_fields[]={"Frags"," Rank"," Time"," 4/50","   -4","  4/5","11:35"};
    ModUI_TextAnchor(true);
    for(int i=0;i<q_countof(right_fields);i++) {
        ink_left=10000;ink_right=-10000;
        assert(ModUI_DrawText(640-44,20,0,right_fields[i],8,8,1)==636);
        assert(fabsf(ink_right-636)<.01f);
    }
    ink_left=10000;ink_right=-10000;
    ModUI_DrawText(390,20,0,"                             ly",8,8,1);
    assert(fabsf(ink_right-638)<.01f); /* %31s team name, xr -250 */
    /* Explicit rstring/cstring override inherited xr without double offset. */
    ink_left=10000;ink_right=-10000;
    ModUI_DrawText(300,20,UI_RIGHT,"ABC",8,8,1);assert(fabsf(ink_right-300)<.01f);
    ink_left=10000;ink_right=-10000;
    ModUI_DrawText(300,20,UI_CENTER,"ABC",8,8,1);assert(fabsf((ink_left+ink_right)/2-300)<.01f);
    ModUI_TextAnchor(false);
    profiles[2].style[1].inherit_font->integer=0;profiles[2].style[1].mode->integer=2;
    ModUI_TextAnchor(true);
    for(int i=0;i<q_countof(right_fields);i++) {
        ink_left=10000;ink_right=-10000;
        ModUI_DrawText(596,20,0,right_fields[i],8,8,1);
        assert(fabsf(ink_right-636)<.01f);
    }
    profiles[2].style[1].inherit_font->integer=1;
    ModUI_TextAnchor(false);
    ink_left=10000;ink_right=-10000;
    ModUI_DrawText(26,20,0,"Body Armor",8,8,1);assert(ink_left==26); /* pickup label */
    ModUI_TextAnchor(true);ModUI_Surface(2); /* no right anchor leaking to centerprints */
    ink_left=10000;ink_right=-10000;
    ModUI_DrawText(0,20,0,"Chasing",8,8,1);assert(ink_left==0);
    ink_left=10000;ink_right=-10000;
    assert(ModUI_DrawText(64,20,0,"name with space",8,8,1)==184);
    assert(ink_left==41); /* shaped 35px prefix + real 6px space, not x=64 */
    space_width=0;ModUI_Surface(2);ModUI_DrawText(0,20,0,"Chasing",8,8,1);
    ink_left=10000;ink_right=-10000;
    ModUI_DrawText(64,20,0,"player",8,8,1);assert(ink_left==37); /* narrow/rounded font space stays legible */
    space_width=6;
    ModUI_Surface(2);ModUI_DrawText(0,20,0,"Chasing",8,8,1);ModUI_TextBreak();
    ink_left=10000;ink_right=-10000;
    ModUI_DrawText(64,20,0,"player",8,8,1);assert(ink_left==64);
    ModUI_Surface(2);ModUI_DrawText(0,20,0,"Chasing",8,8,1);
    ink_left=10000;ink_right=-10000;
    ModUI_DrawText(72,20,0,"player",8,8,1);assert(ink_left==72); /* two-cell field gap */
    ModUI_Surface(2);ModUI_DrawText(0,20,0,"Chasing",8,8,1);
    ink_left=10000;ink_right=-10000;
    ModUI_DrawText(64,28,0,"player",8,8,1);assert(ink_left==64); /* other line */
    /* Bottom health/ammo/armor occupy a fixed right-aligned field beside the
     * icon. Changing 9 -> 10 -> 100 must not move its right edge. */
    hud_picking=true;
    hud_pick_count=0;
    ModUI_Surface(2);ModUI_DrawText(16,28,0,"health",8,8,1);
    assert(hud_pick_count==1 && hud_pick_kind==AH_MOD_HUD);
    ModUI_Surface(1);ModUI_DrawText(16,28,0,"score",8,8,1);
    assert(hud_pick_count==2 && hud_pick_kind==AH_MOD_SCORE);
    ModUI_Surface(2);
    hud_picking=false;
    float number_right=0;
    const int values[]={9,10,100,-1};
    for(int i=0;i<q_countof(values);i++) {
        ink_left=10000;ink_right=-10000;
        HUD_DrawNumber(0,0,0,3,values[i]);
        if(!i) number_right=ink_right;
        assert(fabsf(ink_right-number_right)<.01f);
    }
    uis.width=640;uis.height=480;uis.scale=.5f;
    uis.cursorWidth=uis.cursorHeight=8;uis.cursorHandle=1;
    r_config.width=1280;r_config.height=960;r_config.flags=QVF_FULLSCREEN;
    page(1);ModUI_MouseEvent(640,480);
    assert(ModUI_DrawMenu(320,240,1,.25f));
    assert(cursor_draws==1 && draw_scale==.25f);
    assert(row_rects[1].height>=16 && row_rects[1].height<=20 && row_rects[1].x>=panel_x+8);
    assert(focus_rect.height>=14 && focus_rect.height<=18 && close_rect.x+close_rect.width<panel_x+panel_w);
    /* Use actual measured render hitboxes and window-to-content conversion. */
    vrect_t target=row_rects[2];
    ModUI_MouseEvent((target.x+target.width/2)*2,(target.y+target.height/2)*2);
    assert(ModUI_KeyEvent(K_MOUSE1,true) && !strcmp(last_command,"invnext"));
    page(2);assert(!strcmp(last_command,"invuse"));
    ModUI_MouseEvent((close_rect.x+2)*2,(close_rect.y+2)*2);
    assert(ModUI_KeyEvent(K_MOUSE1,true) && !strcmp(last_command,"putaway"));
    ModUI_Surface(1);glyph_count=0;fill_count=0;
    assert(ModUI_BeginPanel());
    assert(ModUI_DrawText(100,20,0,"Team    Frags",8,8,1)==204);
    ModUI_DrawText(90,36,0,"player  3",8,8,1);
    ModUI_PanelRect(70,25,16,16);
    ModUI_DrawText(8,450,0,"server name",8,8,1); /* detached footer is not part of the score table */
    assert(!glyph_count && !fill_count); /* measurement paints nothing */
    ModUI_EndPanel(640,480);
    assert(fill_count==5 && panel_left==70 && panel_right==204 && panel_top==20 && panel_bottom==44);
    ModUI_DrawText(100,20,0,"Team    Frags",8,8,1);
    assert(fill_count==5 && glyph_count>0); /* all text after the single panel */
    cvar_t broadcast={.integer=ss_broadcast};sv_running=&broadcast;mvd=true;
    ModUI_Surface(1);fill_count=glyph_count=0;assert(ModUI_BeginPanel());
    ModUI_DrawText(110,400,0,"[demo] Chasing Purri-X[200]",8,8,1);
    ModUI_EndPanel(640,480);
    assert(fill_count==0);
    ModUI_DrawText(110,400,0,"[demo] Chasing Purri-X[200]",8,8,1);
    assert(glyph_count>0);
    /* Changing either option leaves the other context and ordinary score rows alone. */
    for(int mode=0; mode<3; mode++) {
        mvd=mode==1;
        cls.demo.playback=mode==2 ? 1 : 0;
        for(int mask=0; mask<4; mask++) {
            profiles[2].chase_panel_demo->integer=mask&1;
            profiles[2].chase_panel_game->integer=(mask>>1)&1;
            fill_count=0;ModUI_Surface(1);assert(ModUI_BeginPanel());
            ModUI_DrawText(110,400,0,"[demo] Chasing Purri-X[200]",8,8,1);
            ModUI_EndPanel(640,480);
            assert(fill_count==((mode ? mask&1 : (mask>>1)&1) ? 5 : 0));
            fill_count=0;ModUI_Surface(1);assert(ModUI_BeginPanel());
            ModUI_DrawText(110,400,0,"Last scores",8,8,1);
            ModUI_EndPanel(640,480);
            assert(fill_count==5);
        }
    }
    cls.demo.playback=0;mvd=false;sv_running=NULL;
    ModUI_Surface(2);assert(!ModUI_BeginPanel());
    profiles[2].master->integer=0;ModUI_Surface(1);assert(!ModUI_BeginPanel());profiles[2].master->integer=1;
    Q_strlcpy(cl.layout,"xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Vote menu\" yv 64 xv 56 string2 \"\rPowerups: 0\"",sizeof(cl.layout));
    ModUI_LayoutReceived();russian=true;ModUI_DrawMenu(320,240,1,.25f);
    assert(!strcmp(display_rows[1],"Усилители: Выкл"));
    target=row_rects[1];ModUI_MouseEvent((target.x+2)*2,(target.y+2)*2);ModUI_DrawMenu(320,240,1,.25f);
    assert(tooltip_key==2 && strstr(tooltip_text,"В оригинале: Powerups: 0"));
    russian=false;ModUI_DrawMenu(320,240,1,.25f);
    assert(!strcmp(display_rows[1],"Powerups: Off") && !strstr(tooltip_text,"В оригинале"));
    assert(snapshot.selected==1 && !strcmp(snapshot.rows[1].text,"Powerups: 0"));
    profiles[1].master->integer=1;
    char old_game[sizeof(cl.gamedir)];
    Q_strlcpy(old_game,cl.gamedir,sizeof(old_game));
    Q_strlcpy(cl.gamedir,"opentdm-x",sizeof(cl.gamedir));
    Q_strlcpy(cl.layout,"xv 32 yv 8 picn inventory yv 32 xv 114 string2 \"TDM | Team A\" "
        "yv 40 xv 64 string \"Skill profile | Train off\" yv 48 xv 56 string2 \"\rOpponent 1 David\" "
        "yv 56 xv 64 string \"Opponent 2 Purri\" yv 64 xv 64 string \"Teammate   human\" "
        "yv 80 xv 64 string \"Swap sides (vote)\" yv 88 xv 64 string \"Return to 1v1 (vote)\" "
        "yv 96 xv 64 string \"Clear picks\" yv 112 xv 64 string \"Pick a slot, then a bot\" "
        "yv 120 xv 64 string \"Busy bots swap places\"",sizeof(cl.layout));
    ModUI_LayoutReceived();russian=true;assert(ModUI_DrawMenu(320,240,1,.25f));
    assert(!strcmp(display_rows[0],"TDM | Команда A") && !strcmp(display_rows[2],"Соперник 1: David"));
    assert(!strcmp(display_rows[5],"Сменить сторону (голосование)") && snapshot.selected==2);
    russian=false;assert(ModUI_DrawMenu(320,240,1,.25f));
    assert(!strcmp(display_rows[5],"Swap sides (vote)") && !strcmp(snapshot.rows[2].text,"Opponent 1 David"));
    profiles[1].master->integer=0;
    Q_strlcpy(cl.gamedir,old_game,sizeof(cl.gamedir));ModUI_Reset();
    ModUI_Surface(1);fill_count=0;
    assert(ModUI_DrawScoreboard("xv 8 yv 48 string2 \" Name            Frags Dths Net Ping\" yv 56 string \"ly                   9    1   8   22\" yv 64 string \"sparkq2              0   10  -9   30\"",640,480,1));
    assert(fill_count==3 && draw_color==U32_WHITE); /* panel, accent edge, one table header */
    const char *high="xv 0 yv 0 cstring \"High Scores for ztn2dm4\" yv 16 cstring2 \"  # Name             FPH Date      \" yv 24 cstring \"  1 NULL            1022 2011-03-06\" yv 32 cstring \"*10 Casey Ryback     900 2011-05-11\"";
    fill_count=0;russian=true;
    assert(ModUI_DrawScoreboard(high,640,480,1) && fill_count==3 && draw_color==U32_WHITE);
    russian=false;assert(ModUI_DrawScoreboard(high,320,240,1));
    modui_score_row_t high_header={.header=true,.columns=4};
    assert(!strcmp(score_cell(&high_header,1,true,true),"Игрок"));
    assert(!strcmp(score_cell(&high_header,2,false,true),"FPH"));
    assert(!strcmp(score_cell(&high_header,3,true,true),"Дата"));
    const char *warm="xv 264 yv 48 string2 \"Ping\" xv 8 string2 \" Name\" yv 56 string \"two words                          22\" xv 64 yv 88 string2 \" Spectators\" yv 104 string \"Observer:30->two words\"";
    russian=true;assert(ModUI_DrawScoreboard(warm,320,240,1));
    russian=false;assert(ModUI_DrawScoreboard(warm,640,480,1));
    modui_score_row_t status={.columns=3};
    assert(!strcmp(score_cell(&status,1,true,false),"Не готов"));
    status.spectator=true;assert(!strcmp(score_cell(&status,1,true,false),"Свободная камера"));
    assert(!strcmp(spectator_heading(3,2,true),"Пинг"));
    assert(!ModUI_DrawScoreboard("string \"Unknown custom score\"",640,480,1));
    modui_glyph_t natural[8];int count=ModUI_TextGlyphs("A B",false,natural,8);
    profiles[2].style[0].inherit_font->integer=0;
    assert(native_phrase(&profiles[2].style[0],natural,count,8,0,0,0,0,0,false)==12);
    /* Title dragging is presentation-only, persists globally, and never selects. */
    page(1);ModUI_DrawMenu(320,240,1,.25f);int centered=panel_x,before=commands;
    ModUI_MouseEvent((title_rect.x+4)*2,(title_rect.y+2)*2);assert(ModUI_KeyEvent(K_MOUSE1,true) && dragging);
    ModUI_MouseEvent((title_rect.x+64)*2,(title_rect.y+32)*2);ModUI_DrawMenu(320,240,1,.25f);
    assert(panel_x==centered+60 && commands==before);
    assert(!ModUI_KeyEvent(K_MOUSE1,false) && !dragging && profiles[2].menu_x->value>0);
    assert(profiles[2].menu_x->flags&CVAR_Q2PROXCFG_GLOBAL);
    ModUI_Reset();page(1);ModUI_DrawMenu(320,240,1,.25f);assert(panel_x==centered+60);
    /* A smaller screen cannot leave any part of the saved window outside. */
    uis.width=400;r_config.width=800;ModUI_DrawMenu(320,240,1,.25f);
    assert(profiles[2].menu_x->value==-1 && profiles[2].menu_y->value==-1 && panel_x==(width-panel_w)/2);
    uis.width=640;r_config.width=1280;
    Cvar_SetValue(profiles[2].menu_scale,2,FROM_CODE);ModUI_DrawMenu(320,240,1,.25f);
    assert(width==320 && height==240 && draw_scale==.25f);
    target=row_rects[2];ModUI_MouseEvent((target.x+target.width/2)*4,(target.y+target.height/2)*4);
    clock_ms+=1000;assert(ModUI_KeyEvent(K_MOUSE1,true) && !strcmp(last_command,"invnext"));page(2);
    assert(!strcmp(last_command,"invuse"));
    Cvar_SetValue(profiles[2].menu_scale,.5f,FROM_CODE);ModUI_DrawMenu(320,240,1,.25f);assert(width==1280 && height==960);
    profiles[2].hud_scale->value=2;assert(ModUI_HudScale()==2);
    scr.hud_width=640;scr.hud_height=480;scr.hud_scale=.5f;
    modhud_scope_t scope=SCR_BeginModHud();
    assert(scr.hud_width==320 && scr.hud_height==240 && draw_scale==.25f);
    SCR_EndModHud(scope);assert(scr.hud_width==640 && scr.hud_height==480 && draw_scale==.5f);
    scr.hud_width=320;scr.hud_height=240;scope=SCR_BeginModHud();
    assert(scr.hud_width==320 && scr.hud_height==240);SCR_EndModHud(scope); /* fit */
    profiles[2].master->integer=0;assert(ModUI_HudScale()==1 && !ModUI_SettingAvailable("cl_modui_openffa_menu_scale"));
    profiles[2].master->integer=1;profiles[2].hud_scale->value=NAN;assert(ModUI_HudScale()==1);
    check_parent_navigation();
    puts("PASS: menu zoom/hitboxes, title drag/save/reopen/resize reset, master gates, parent restore, fonts/score/RU/EN");
    return 0;
}
