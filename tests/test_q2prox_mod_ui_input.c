/* Production input/profile integration, with a recording command transport. */
/* Production owner is injected by the native test runner. */
#include <assert.h>

refcfg_t r_config;
scr_present_t scr_present;
bool SCR_WindowToContent(int x,int y,int *cx,int *cy) { *cx=x;*cy=y;return true; }
client_state_t cl;
client_static_t cls;
cvar_t *sv_running;
static cvar_t vars[128];
static int num_vars, commands;
static bool upper, mvd;
static unsigned clock_ms=1000;
static int key_repeat=1;
static char last_command[32];
static int activation_changes;
static bool grabbed;
void IN_Activate(void) { activation_changes++; grabbed=!ModUI_Interactive(); }
static struct { bool modified; } input;
static void IN_Restart_f(void) { assert(!"unexpected input restart"); }
cvar_t *Cvar_Get(const char *name,const char *value,int flags)
{
    for(int i=0;i<num_vars;i++) if(!strcmp(name,vars[i].name)) return &vars[i];
    assert(num_vars<q_countof(vars)); cvar_t *v=&vars[num_vars++];
    v->name=strdup(name);v->string=(char *)value;v->integer=atoi(value);v->value=atof(value);v->flags=flags;return v;
}
void Cvar_SetValue(cvar_t *v,float value,from_t from)
{ char buf[40];snprintf(buf,sizeof(buf),"%.9g",value);v->string=strdup(buf);v->value=value;v->integer=(int)value; }
void CustomFont_Bind(custom_font_role_t role,const char *prefix) { assert(role>=3 && role<CUSTOM_FONT_COUNT && prefix); }
bool MH_IsActive(void) { return upper; }
bool SB_IsActive(void) { return false; }
bool CB_IsActive(void) { return false; }
bool DB_IsActive(void) { return false; }
bool DP_IsActive(void) { return false; }
bool GS_IsActive(void) { return false; }
bool CL_NetworkGod_OverlayActive(void) { return false; }
bool OnlineMusic_OverlayIsActive(void) { return false; }
bool CTO_IsActive(void) { return false; }
bool MVD_IsDemoPlaying(void) { return mvd; }
unsigned Sys_Milliseconds(void) { return clock_ms; }
const char *Key_GetKeynumBinding(int key) { return key==']'?"invnext":NULL; }
int Key_IsDown(int key) { return key_repeat; }
void CL_ClientCommand(const char *s) { commands++;snprintf(last_command,sizeof(last_command),"%s",s); }
void Com_LPrintf(print_type_t type,const char *fmt,...) { }
void Com_Error(error_type_t type,const char *fmt,...) { abort(); }
static void page(int selected)
{
    snprintf(cl.layout,sizeof(cl.layout),"xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Title\" yv 48 xv 56 string2 \"%sFirst\" yv 64 xv 56 string2 \"%sSecond\"",selected==1?"\r":"",selected==2?"\r":"");
    ModUI_LayoutReceived();
}
static void server_page(const char *layout)
{ Q_strlcpy(cl.layout,layout,sizeof(cl.layout));ModUI_LayoutReceived(); }
static void check_parent_navigation(void)
{
    const char *root_vote="xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Quake II - OpenTDM\" yv 56 xv 56 string2 \"Join red\" yv 128 string2 \"\rVoting Menu\"";
    const char *root_first="xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Quake II - OpenTDM\" yv 56 xv 56 string2 \"\rJoin red\" yv 128 string2 \"Voting Menu\"";
    const char *vote="xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Vote menu\" yv 56 xv 56 string2 \"\rPowerups: 0\"";
    ModUI_Reset();Q_strlcpy(cl.gamedir,"opentdm",sizeof(cl.gamedir));profiles[0].master->integer=1;
    cls.state=ca_active;cls.active=ACT_ACTIVATED;cls.key_dest=KEY_GAME;cl.frame.ps.stats[STAT_LAYOUTS]=LAYOUTS_LAYOUT;
    server_page(root_vote);server_page(vote);assert(parent_count==1);
    int before=commands;
    assert(ModUI_KeyEvent(K_ESCAPE,true) && !strcmp(last_command,"inven") && decoded);
    assert(ModUI_KeyEvent(K_ESCAPE,true) && commands==before+1); /* wait for server */
    server_page(root_first);assert(restore_selection && !strcmp(last_command,"invnext"));
    before=commands;server_page(root_vote);assert(!restore_selection && !navigation.pending && commands==before);
    assert(parent_count==0 && snapshot.selected==2); /* select, don't re-open voting */
    assert(ModUI_KeyEvent(K_MOUSE2,true) && !decoded && !strcmp(last_command,"putaway"));
    /* Nested bot menu uses its server Back row and restores dynamic text. */
    ModUI_Reset();Q_strlcpy(cl.gamedir,"opentdm-x",sizeof(cl.gamedir));profiles[1].master->integer=1;
    server_page("xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Bot options\" yv 64 xv 56 string2 \"\rStyle: Default\" yv 96 string2 \"Back\"");
    server_page("xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Bot play style\" yv 64 xv 56 string2 \"\rArcade\" yv 144 string2 \"Back\"");
    assert(ModUI_KeyEvent(K_MOUSE2,true) && !strcmp(last_command,"invnext"));
    server_page("xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Bot play style\" yv 64 xv 56 string2 \"Arcade\" yv 144 string2 \"\rBack\"");
    assert(!strcmp(last_command,"invuse"));before=commands;
    server_page("xv 32 yv 8 picn inventory yv 32 xv 80 string2 \"Bot options\" yv 64 xv 56 string2 \"\rStyle: Arcade\" yv 96 string2 \"Back\"");
    assert(commands==before && parent_count==0 && !navigation.pending && !restore_selection);
    // Right click on a team bot list must confirm the server's own Back entry.
    const char *team="xv 32 yv 8 picn inventory yv 32 xv 114 string2 \"TDM | Team A\" yv 40 xv 64 string \"Skill profile | Train off\" yv 48 xv 56 string2 \"\rOpponent 1 David\"";
    ModUI_Reset();server_page(team);
    server_page("xv 32 yv 8 picn inventory yv 32 xv 90 string2 \"TDM | Opponent 1\" yv 40 xv 64 string \"1/2 opponents, A ally\" yv 48 xv 56 string2 \"\r1 David 150\" yv 56 xv 64 string \"Back\"");
    assert(ModUI_KeyEvent(K_MOUSE2,true) && !strcmp(last_command,"invnext"));
    server_page("xv 32 yv 8 picn inventory yv 32 xv 90 string2 \"TDM | Opponent 1\" yv 40 xv 64 string \"1/2 opponents, A ally\" yv 48 xv 64 string \"1 David 150\" yv 56 xv 56 string2 \"\rBack\"");
    assert(!strcmp(last_command,"invuse"));before=commands;
    server_page(team);
    assert(commands==before && parent_count==0 && !navigation.pending && snapshot.selected==2);

}
#ifndef MODUI_DRAW_TEST
int main(void)
{
    ModUI_Init();
    assert(ModUI_HudScale()==1);
    for(int i=0;i<3;i++) { assert(profiles[i].master->integer==0);assert(profiles[i].master->flags&CVAR_Q2PROXCFG_GLOBAL); }
    cls.state=ca_active;cls.active=ACT_ACTIVATED;cls.key_dest=KEY_GAME;
    Q_strlcpy(cl.gamedir,"openffa",sizeof(cl.gamedir));cl.frame.ps.stats[STAT_LAYOUTS]=LAYOUTS_LAYOUT;
    page(1);assert(!decoded && !ModUI_Interactive() && !commands);
    assert(!ModUI_KeyEvent(K_ENTER,true));
    profiles[2].master->integer=1;page(1);assert(decoded && ModUI_Interactive());
    grabbed=true;
    IN_Frame();assert(activation_changes==1 && !grabbed);
    IN_Frame();assert(activation_changes==1); /* no per-frame regrabs */
    cl.frame.ps.stats[STAT_LAYOUTS]=0;
    IN_Frame();assert(activation_changes==2 && grabbed); /* no layout message */
    cl.frame.ps.stats[STAT_LAYOUTS]=LAYOUTS_LAYOUT;
    IN_Frame();assert(activation_changes==3 && !grabbed);
    profiles[2].master->integer=0;
    IN_Frame();assert(activation_changes==4 && grabbed);
    profiles[2].master->integer=1;
    IN_Frame();assert(activation_changes==5 && !grabbed && decoded);
    assert(!ModUI_SettingAvailable("cl_modui_openffa_score_font_mode"));
    profiles[2].style[0].inherit_font->integer=0;
    assert(ModUI_SettingAvailable("cl_modui_openffa_score_font_mode"));
    assert(!ModUI_SettingAvailable("cl_modui_opentdm_x_score_font_mode"));
    profiles[1].master->integer=1;profiles[1].style[0].inherit_font->integer=0;
    assert(ModUI_SettingAvailable("cl_modui_opentdm_x_score_font_mode")); /* longest prefix */
    assert(ModUI_KeyEvent(K_MOUSE1,false)==false && !commands);
    mx=20;my=50;mouse_inside=true;visible=3;scroll=0;
    panel_x=0;panel_y=0;panel_w=400;row_h=10;
    row_rects[2]=(vrect_t){0,40,200,20};
    assert(ModUI_KeyEvent(K_MOUSE1,true));assert(commands==1 && !strcmp(last_command,"invnext"));
    assert(navigation.pending);page(1);assert(commands==1); /* duplicate */
    page(2);assert(commands==2 && !strcmp(last_command,"invuse") && !navigation.pending);
    page(2);assert(commands==2);
    assert(ModUI_KeyEvent(K_MOUSE1,true) && commands==2); /* double-click debounce */
    key_repeat=2;assert(ModUI_KeyEvent(K_ENTER,true) && commands==2);key_repeat=1;
    upper=true;assert(!ModUI_Interactive() && !ModUI_KeyEvent(K_ENTER,true));upper=false;
    cls.key_dest=KEY_CONSOLE;assert(!ModUI_Interactive());cls.key_dest=KEY_GAME;
    cls.demo.playback=true;assert(!ModUI_Interactive());cls.demo.playback=false;
    cvar_t server={.integer=ss_broadcast};sv_running=&server;mvd=true;assert(!ModUI_Interactive());mvd=false;sv_running=NULL;
    assert(!ModUI_KeyEvent(']',true)); /* original bound server navigation */
    assert(ModUI_KeyEvent(K_ESCAPE,true) && !strcmp(last_command,"putaway") && !decoded);
    cls.state=ca_disconnected;
    ModUI_Reset();assert(!decoded && !navigation.pending);
    IN_Frame();assert(grabbed);
    check_parent_navigation();
    puts("PASS: input ownership, masters, mouse ack, focus/playback, parent navigation via server Back/inven and selection-only restoration");
    return 0;
}
#endif
