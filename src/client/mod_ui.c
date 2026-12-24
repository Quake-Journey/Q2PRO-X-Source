/* HF5: server-owned menu contents/actions, client-owned presentation. */
#include "client.h"
#include "arena_hud.h"
#include "refresh/refresh.h"
#include "common/q2prox_mod_ui.h"
#include "mod_ui.h"
#include "menu_colors.h"
#include "custom_font.h"
#include "interface_font.h"
#include "scr_oled.h"
#include "ui/ui.h"
#include "ui/menu_font.h"
#include "modhelp.h"
#include "serverbrowser.h"
#include "cvar_browser.h"
#include "demo_browser.h"
#include "demo_player_overlay.h"
#include "game_stats_overlay.h"
#include "network_god.h"
#include "online_music.h"
#include "console_translate_overlay.h"
#include "server/server.h"
#include <float.h>

typedef struct {
    cvar_t *inherit_font, *inherit_colors, *mode;
    cvar_t *colors[6];
    custom_font_role_t font;
} modui_style_t;
typedef struct {
    cvar_t *master, *hud_scale, *menu_scale, *menu_x, *menu_y;
    cvar_t *chase_panel_game, *chase_panel_demo;
    modui_style_t style[2];
} modui_profile_t;
static const char *ids[]={"opentdm","opentdm-x","openffa"};
static const char *prefixes[]={"cl_modui_opentdm","cl_modui_opentdm_x","cl_modui_openffa"};
static modui_profile_t profiles[3];
static cvar_t *debug;
static modui_snapshot_t snapshot;
static modui_navigation_t navigation;
static bool decoded, reveal_selection;
static int surface, scroll, mx, my, width, height, panel_x, panel_y, panel_w, row_h, visible;
static bool mouse_inside;
static int window_mouse_x, window_mouse_y;
static unsigned last_use, notice_until;
static bool explicit_color;
static bool text_right_anchor;
static struct { bool valid;int x,y,cw,ch;float ink; } text_flow;
static int preview_profile=-1;
static vrect_t row_rects[MODUI_ROWS];
static int parsed_profile=-2;
static int player_row=-1;
static bool owns_mouse;
static vrect_t close_rect;
static vrect_t title_rect;
static int panel_h, drag_dx, drag_dy, drag_x, drag_y;
static bool dragging;
typedef struct { char title[MODUI_TEXT],entry[MODUI_TEXT];int y; } modui_parent_t;
static modui_parent_t parents[8];
static int parent_count;
static bool restore_selection, back_pending;
static unsigned back_deadline;
static char display_rows[MODUI_ROWS][MODUI_TEXT], row_hints[MODUI_ROWS][MODUI_TEXT*2];
static uint32_t display_identity;
static int display_language=-1;
static ui_hover_hint_t hover_hint;
static bool measuring_panel, panel_valid;
static int panel_left,panel_top,panel_right,panel_bottom;
static vrect_t panel_rects[512];
static int panel_count;
static bool standalone_chase_text;
static bool panel_overflow;
static char server_id[MAX_QPATH];
void ModUI_Reset(void) { decoded=false; dragging=false; parent_count=0;restore_selection=back_pending=false;reveal_selection=false; scroll=0; last_use=0; surface=0; parsed_profile=-2; player_row=-1; display_language=-1; measuring_panel=false; memset(&hover_hint,0,sizeof(hover_hint)); ModUI_Cancel(&navigation); }

static cvar_t *setting(const char *prefix,const char *suffix,const char *def)
{
    char name[96]; Q_snprintf(name,sizeof(name),"%s_%s",prefix,suffix);
    return Cvar_Get(name,def,CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
}
void ModUI_Init(void)
{
    static const char *roles[]={"text","accent","selected","panel","border","warning"};
    for(int i=0;i<3;i++) {
        profiles[i].master=setting(prefixes[i],"override","0");
        profiles[i].hud_scale=setting(prefixes[i],"hud_scale","1");
        profiles[i].chase_panel_game=setting(prefixes[i],"hud_chase_panel_game","1");
        profiles[i].chase_panel_demo=setting(prefixes[i],"hud_chase_panel_demo","0");
        profiles[i].menu_scale=setting(prefixes[i],"menu_scale","1");
        profiles[i].menu_x=setting(prefixes[i],"menu_x","-1");
        profiles[i].menu_y=setting(prefixes[i],"menu_y","-1");
        for(int j=0;j<2;j++) {
            modui_style_t *s=&profiles[i].style[j]; char p[80], f[88];
            Q_snprintf(p,sizeof(p),"%s_%s",prefixes[i],j?"hud":"score");
            s->inherit_font=setting(p,"font_inherit","1");
            s->inherit_colors=setting(p,"colors_inherit","1");
            s->mode=setting(p,"font_mode","1");
            for(int k=0;k<6;k++) {
                if(j && (k==3 || k==4)) continue; /* HUD text has no panel. */
                char suffix[40]; Q_snprintf(suffix,sizeof(suffix),"color_%s",roles[k]); s->colors[k]=setting(p,suffix,"inherit");
            }
            s->font=(custom_font_role_t)(CUSTOM_FONT_TDM_SCORE+i*2+j);
            Q_snprintf(f,sizeof(f),"%s_font",p); CustomFont_Bind(s->font,f);
        }
    }
    debug=Cvar_Get("cl_modui_debug","0",0);
}
static int profile(void)
{
    if(preview_profile>=0) return preview_profile;
    for(int i=0;i<3;i++) if(profiles[i].master && profiles[i].master->integer && !Q_stricmp(cl.gamedir,ids[i])) return i;
    return -1;
}
static float user_scale(const cvar_t *v)
{
    return isfinite(v->value)?Q_clipf(v->value,.5f,2.f):1.f;
}
float ModUI_HudScale(void)
{
    int p=profile();return p<0?1.f:user_scale(profiles[p].hud_scale);
}
float ModUI_FittedHudScale(int width, int height)
{
    return min(ModUI_HudScale(), max(1.0f, min(width / 320.0f, height / 240.0f)));
}
static bool playback(void)
{
    if(cls.demo.playback) return true;
#if USE_MVD_CLIENT
    if(sv_running && sv_running->integer==ss_broadcast && MVD_IsDemoPlaying()) return true;
#endif
    return false;
}
bool ModUI_SettingAvailable(const char *name)
{
    for(int i=0;i<3;i++) {
        size_t n=strlen(prefixes[i]);
        if(strncmp(name,prefixes[i],n) || name[n]!='_') continue;
        const char *tail=name+n+1;
        if(!strcmp(tail,"override")) return true;
        if(!strcmp(tail,"menu_scale") || !strcmp(tail,"hud_scale") ||
           !strcmp(tail,"menu_x") || !strcmp(tail,"menu_y"))
            return profiles[i].master && profiles[i].master->integer;
        if(strncmp(tail,"score_",6) && strncmp(tail,"hud_",4)) continue;
        if(!profiles[i].master || !profiles[i].master->integer) return false;
        for(int j=0;j<2;j++) {
            const char *key=j?"hud_":"score_"; size_t k=strlen(key);
            if(strncmp(tail,key,k)) continue;
            tail+=k;
            if(!strcmp(tail,"font_inherit") || !strcmp(tail,"colors_inherit")) return true;
            if(!strncmp(tail,"font_",5)) return !profiles[i].style[j].inherit_font->integer;
            if(!strncmp(tail,"color_",6)) return !profiles[i].style[j].inherit_colors->integer;
        }
    }
    return true;
}
bool ModUI_PageAvailable(const char *name)
{
    /* Picker actions have no bound cvar; gate them by the same font setting. */
    for(int i=0;i<3;i++) for(int j=0;j<2;j++) {
        char page[96], cv[96];
        Q_snprintf(page,sizeof(page),"pushmenu q2prox_%s_%s_font_",prefixes[i]+3,j?"hud":"score");
        if(!strncmp(name,page,strlen(page))) {
            Q_snprintf(cv,sizeof(cv),"%s_%s_font_mode",prefixes[i],j?"hud":"score");
            return ModUI_SettingAvailable(cv);
        }
    }
    return true;
}
static bool foreground(void)
{
    return cls.key_dest==KEY_GAME && cls.active==ACT_ACTIVATED && !MH_IsActive() && !SB_IsActive() && !CB_IsActive() && !DB_IsActive() && !DP_IsActive() && !GS_IsActive() && !CL_NetworkGod_OverlayActive() && !OnlineMusic_OverlayIsActive() && !CTO_IsActive();
}
bool ModUI_Interactive(void)
{
    bool active=decoded && profile()>=0 && cls.state==ca_active && !playback() &&
        (cl.frame.ps.stats[STAT_LAYOUTS]&LAYOUTS_LAYOUT) && foreground();
    if(!active) { dragging=false;restore_selection=back_pending=false;ModUI_Cancel(&navigation); }
    return active;
}
/* Server layouts do not change key_dest. Reconcile their ownership just as
 * local overlays do, including STAT_LAYOUTS disappearing without a new layout,
 * a live master change, playback, disconnect and focus/console transitions. */
void ModUI_UpdateInput(void)
{
    if(cls.state!=ca_active) decoded=false;
    if(!(cl.frame.ps.stats[STAT_LAYOUTS]&LAYOUTS_LAYOUT)) parent_count=0;
    else if(parsed_profile!=profile()) ModUI_LayoutReceived();
    bool active=ModUI_Interactive();
    if(active!=owns_mouse) {
        owns_mouse=active;
        IN_Activate();
    }
}
static void send_action(modui_action_t action)
{
    if(!ModUI_Interactive()) return;
    if(action==MODUI_NEXT) CL_ClientCommand("invnext");
    else if(action==MODUI_USE) {
        /* Returning selects the old parent row, never activates it again. */
        if(restore_selection) { restore_selection=false;return; }
        CL_ClientCommand("invuse"); last_use=Sys_Milliseconds();
    }
    else if(action==MODUI_CANCEL) {
        restore_selection=back_pending=false;
        notice_until=Sys_Milliseconds()+3000;
        if(debug && debug->integer) Com_Printf("mod UI: selection cancelled\n");
    }
}
static bool root_page(const modui_snapshot_t *s)
{
    return !strncmp(s->rows[0].text,"Quake II - OpenTDM",18) || !strcmp(s->rows[0].text,"OpenFFA - Main");
}
static int parent_row(const modui_snapshot_t *s,const modui_parent_t *parent)
{
    for(int i=1;i<s->count;i++) if(!strcmp(s->rows[i].text,parent->entry) && ModUI_RowActionHint(s,i)) return i;
    /* Bot option values may change while a child page is open. */
    size_t n=strcspn(parent->entry,":");
    if(parent->entry[n]==':') for(int i=1;i<s->count;i++)
        if(!strncmp(s->rows[i].text,parent->entry,n+1) && ModUI_RowActionHint(s,i)) return i;
    return -1; /* A removed row is not permission to activate another one. */
}
static void back_or_close(void)
{
    if(back_pending && (int32_t)(back_deadline-Sys_Milliseconds())>0) return;
    dragging=false;restore_selection=false;ModUI_Cancel(&navigation);
    const char *title=snapshot.rows[0].text;
    /* These are the mod's own Back actions, not locally emulated pages. */
    if(!strcmp(title,"Choose bot opponent") || !strcmp(title,"Bot options") ||
       !strcmp(title,"Bot play style") || !strcmp(title,"Bot gameplay") || ModUI_TeamPicker(title)) {
        for(int i=snapshot.count-1;i>0;i--) if(!strcmp(snapshot.rows[i].text,"Back") && ModUI_RowActionHint(&snapshot,i)) {
            back_pending=true;back_deadline=Sys_Milliseconds()+2500;
            send_action(ModUI_Select(&navigation,&snapshot,i,Sys_Milliseconds()));return;
        }
    }
    if(!strcmp(title,"Vote menu") && profile()!=2) {
        /* TDM_ShowTeamMenu explicitly returns from voting on inven. */
        back_pending=true;back_deadline=Sys_Milliseconds()+2500;CL_ClientCommand("inven");return;
    }
    CL_ClientCommand("putaway");decoded=false;parent_count=0;back_pending=false;
}
void ModUI_LayoutReceived(void)
{
    int old_profile=parsed_profile;
    parsed_profile=profile();
    if(old_profile!=parsed_profile) { dragging=false;parent_count=0;restore_selection=back_pending=false; }
    if(parsed_profile<0) { decoded=false; ModUI_Cancel(&navigation); return; }
    modui_snapshot_t next;
    if(!ModUI_Decode(cl.layout,&next)) { decoded=false; ModUI_Cancel(&navigation); return; }
    if(next.selected==0) { decoded=false; ModUI_Cancel(&navigation); return; }
    int restore=-1;
    if(decoded && strcmp(snapshot.rows[0].text,next.rows[0].text)) {
        ModUI_Cancel(&navigation);restore_selection=false;back_pending=false;
        int parent=-1;
        for(int i=parent_count-1;i>=0;i--) if(!strcmp(parents[i].title,next.rows[0].text)) {parent=i;break;}
        if(parent>=0) { restore=parent_row(&next,&parents[parent]);parent_count=parent; }
        else if(root_page(&next)) parent_count=0;
        else if(snapshot.selected>0 && snapshot.selected<snapshot.count && parent_count<q_countof(parents)) {
            modui_parent_t *p=&parents[parent_count++];
            Q_strlcpy(p->title,snapshot.rows[0].text,sizeof(p->title));
            Q_strlcpy(p->entry,snapshot.rows[snapshot.selected].text,sizeof(p->entry));p->y=snapshot.rows[snapshot.selected].y;
        }
    }
    bool new_page=!decoded || snapshot.identity!=next.identity || strcmp(server_id,cl.gamedir);
    if(new_page) { dragging=false;scroll=0;display_language=-1;memset(&hover_hint,0,sizeof(hover_hint)); }
    reveal_selection=reveal_selection || new_page || snapshot.selected!=next.selected;
    Q_strlcpy(server_id,cl.gamedir,sizeof(server_id));
    snapshot=next; decoded=true;
    if(debug && debug->integer)
        Com_Printf("mod UI: %s rows=%d cursor=%d page=%08x\n",cl.gamedir,snapshot.count,snapshot.selected,snapshot.identity);
    if(restore>=0) {
        restore_selection=true;send_action(ModUI_Select(&navigation,&snapshot,restore,Sys_Milliseconds()));
    } else send_action(ModUI_Confirm(&navigation,&snapshot,Sys_Milliseconds()));
}
void ModUI_MouseEvent(int x,int y)
{
    window_mouse_x=x; window_mouse_y=y;
    if(profile()<0) return;
    int cx,cy; mouse_inside=SCR_WindowToContent(x,y,&cx,&cy);
    int w=scr_present.width>0?scr_present.width:r_config.width;
    int h=scr_present.height>0?scr_present.height:r_config.height;
    if(w>0 && h>0) { mx=cx*width/w; my=cy*height/h; }
    if(dragging && ModUI_Interactive()) {
        drag_x=Q_clip(mx-drag_dx,4,max(4,width-panel_w-4));
        drag_y=Q_clip(my-drag_dy,4,max(4,height-panel_h-4));
    }
}
bool ModUI_KeyEvent(unsigned key,bool down)
{
    if(!ModUI_Interactive()) return false;
    /* Release events must still reach the bind dispatcher, which releases
     * previously pressed +attack/+move; no new gameplay press is forwarded. */
    if(!down) {
        if(key==K_MOUSE1 && dragging) {
            modui_profile_t *p=&profiles[profile()];
            Cvar_SetValue(p->menu_x,(float)drag_x/max(1,width),FROM_CODE);
            Cvar_SetValue(p->menu_y,(float)drag_y/max(1,height),FROM_CODE);
            dragging=false;
        }
        return false;
    }
    if((key==K_ENTER || key==K_KP_ENTER) && Key_IsDown(key)>1) return true;
    if(key==K_ESCAPE || key==K_MOUSE2) { back_or_close();return true; }
    if(back_pending && (int32_t)(back_deadline-Sys_Milliseconds())>0) return true;
    if(dragging) return true;
    if(key==K_UPARROW || key==K_DOWNARROW || key==K_ENTER || key==K_KP_ENTER) {
        restore_selection=false;
        ModUI_Cancel(&navigation);
        CL_ClientCommand(key==K_UPARROW?"invprev":key==K_DOWNARROW?"invnext":"invuse");
        return true;
    }
    if(key==K_MWHEELUP || key==K_MWHEELDOWN) { scroll=Q_clip(scroll+(key==K_MWHEELUP?-1:1),0,max(0,snapshot.count-visible)); return true; }
    if(key==K_MOUSE1) {
        if(restore_selection) { restore_selection=false;ModUI_Cancel(&navigation); }
        if(!mouse_inside) return true;
        if(mx>=close_rect.x && mx<close_rect.x+close_rect.width && my>=close_rect.y && my<close_rect.y+close_rect.height) {
            ModUI_Cancel(&navigation); CL_ClientCommand("putaway"); decoded=false;parent_count=0; return true;
        }
        if(mx>=title_rect.x && mx<title_rect.x+title_rect.width && my>=title_rect.y && my<title_rect.y+title_rect.height) {
            ModUI_Cancel(&navigation);
            dragging=true;drag_dx=mx-panel_x;drag_dy=my-panel_y;drag_x=panel_x;drag_y=panel_y;
            memset(&hover_hint,0,sizeof(hover_hint));return true;
        }
        for(int row=scroll;row<scroll+visible;row++) {
            vrect_t r=row_rects[row];
            if(ModUI_RowActionHint(&snapshot,row) && mx>=r.x && mx<r.x+r.width && my>=r.y && my<r.y+r.height && (unsigned)(Sys_Milliseconds()-last_use)>300) {
                send_action(ModUI_Select(&navigation,&snapshot,row,Sys_Milliseconds())); break;
            }
        }
        return true;
    }
    /* Only server navigation/toggle binds may start while this window owns
     * input. Key-up dispatch remains untouched. */
    const char *bind=Key_GetKeynumBinding(key);
    if(bind && (!Q_stricmp(bind,"inven") || !Q_stricmp(bind,"menu") || !Q_stricmp(bind,"putaway") || !Q_stricmp(bind,"invnext") || !Q_stricmp(bind,"invprev") || !Q_stricmp(bind,"invuse"))) {
        restore_selection=false;ModUI_Cancel(&navigation); return false;
    }
    return true;
}
static menu_font_layout_bound_t menu_ink(void);
static int menu_text_height(float scale)
{
    return max(1,(int)ceilf((UI_MenuFont_Enabled()?menu_ink().h:8)*scale));
}
static int menu_text_width(const char *text,float scale)
{
    if(UI_MenuFont_Enabled()) return UI_MenuFont_TextWidthScale(text,scale);
    modui_glyph_t g[MODUI_TEXT];return (int)ceilf(ModUI_TextGlyphs(text,false,g,q_countof(g))*8*scale);
}
static void menu_text(int x,int y,int flags,const char *text,float scale)
{
    int leading=UI_MenuFont_Enabled()?(int)floorf(menu_ink().y*scale):0;
    UI_DrawStyledMenuText(x,y-leading,flags,text,scale);
}
/* PMenu has no fixed-column contract: use the menu's proportional font.
 * The scoreboard/HUD renderer below deliberately retains its fixed cells. */
static void glyph_text(unsigned b,char text[5])
{
    memset(text,0,5);
    if(b<128) text[0]=b;
    else {
        unsigned cp=b>=192?0x410+b-192:b==168?0x401:b==184?0x451:'?';
        if(cp<128) text[0]=cp;
        else { text[0]=0xc0|(cp>>6);text[1]=0x80|(cp&63); }
    }
}
static int label(const char *text,int x,int y,int max_width,float scale,qhandle_t font,bool paint)
{
    modui_glyph_t g[MODUI_TEXT];
    int n=ModUI_TextGlyphs(text,false,g,MODUI_TEXT),pen=0,lines=1;
    int step=menu_text_height(scale)+2;
    for(int i=0;i<n;i++) {
        if(g[i].byte=='\n') {pen=0;y+=step;lines++;continue;}
        char glyph[5];glyph_text(g[i].byte,glyph);
        int advance=g[i].letter && UI_MenuFont_Enabled()?UI_MenuFont_TextWidthScale(glyph,scale):max(1,(int)(8*scale));
        if(pen && g[i].byte==' ') {
            int word=advance;
            for(int k=i+1;k<n && g[k].byte!=' ';k++) {
                char next[5];glyph_text(g[k].byte,next);
                word+=g[k].letter && UI_MenuFont_Enabled()?UI_MenuFont_TextWidthScale(next,scale):max(1,(int)(8*scale));
            }
            if(pen+word>max_width) {pen=0;y+=step;lines++;continue;}
        }
        if(pen && pen+advance>max_width) { pen=0;y+=step;lines++; }
        if(paint) {
            if(g[i].letter) menu_text(x+pen,y,0,glyph,scale);
            else {
                unsigned b=g[i].byte;float u=(b&15)/16.f,v=(b>>4)/16.f;
                R_DrawStretchPicUV(x+pen,y,advance,menu_text_height(scale),u,v,u+1/16.f,v+1/16.f,font);
            }
        }
        pen+=advance;
    }
    return max(1,lines)*step;
}
static bool replaced_hint(int row)
{
    const char *text=snapshot.rows[row].text;
    return !strncmp(text,"Use [",5) || !strncmp(text,"Press Enter",11) || !strcmp(text,"ENTER select, ESC exit");
}
static bool attached_count(int row)
{
    if(row<2 || ModUI_RowActionHint(&snapshot,row) || !ModUI_RowActionHint(&snapshot,row-1)) return false;
    const char *s=snapshot.rows[row].text;while(*s==' ') s++;
    int count,used=0;
    return (sscanf(s,"(%d players)%n",&count,&used)==1 && used && !s[used]) ||
           (sscanf(s,"(%d player)%n",&count,&used)==1 && used && !s[used]);
}
bool ModUI_DrawMenu(int w,int h,qhandle_t font,float restore_scale)
{
    if(profile()<0) { decoded=false; parsed_profile=-1; ModUI_Cancel(&navigation); return false; }
    if(parsed_profile!=profile()) ModUI_LayoutReceived();
    if(!decoded || playback()) return false;
    if(navigation.pending && !ModUI_Interactive()) ModUI_Cancel(&navigation);
    if(navigation.pending) send_action(ModUI_Confirm(&navigation,&snapshot,Sys_Milliseconds()));
    bool russian=CL_MenuRussianDisplayEnabled();
    if(display_identity!=snapshot.identity || display_language!=(int)russian) {
        for(int i=0;i<snapshot.count;i++) ModUI_PresentRow(&snapshot,i,russian,display_rows[i],sizeof(display_rows[i]),row_hints[i],sizeof(row_hints[i]));
        if(russian && profile()==1 && !strncmp(snapshot.rows[0].text,"Quake II - OpenTDM",18)) Q_strlcpy(display_rows[0],"Меню OpenTDM-X",sizeof(display_rows[0]));
        display_identity=snapshot.identity;display_language=russian;
    }
    uint32_t previous_color=R_GetColor();
    /* PMenu is a menu window; HUD coordinates can be four times larger than
     * ordinary UI. Use the same menu scale and restore the HUD transform. */
    modui_profile_t *p=&profiles[profile()];
    /* Scale the entire window, including padding, close button and hitboxes.
     * Keep a usable logical viewport; large fonts can still wrap/scroll. */
    float zoom=min(user_scale(p->menu_scale),min(uis.width/320.f,uis.height/240.f));
    if(zoom<=0) return false;
    float menu_scale=uis.scale/zoom;
    R_SetScale(menu_scale);
    int content_w=scr_present.width>0?scr_present.width:r_config.width;
    int content_h=scr_present.height>0?scr_present.height:r_config.height;
    w=Q_rint(content_w*menu_scale);h=Q_rint(content_h*menu_scale);
    if(width!=w || height!=h) dragging=false;
    width=w; height=h;
    ModUI_MouseEvent(window_mouse_x,window_mouse_y);
    float scale=max(MenuColors_Size(MENU_SIZE_ITEM),MenuColors_Size(MENU_SIZE_SELECTED));
    int text_h=menu_text_height(scale);
    int pad=max(8,(int)ceilf(text_h*.5f));
    int row_pad=max(1,(int)ceilf(text_h*.1f));
    row_h=max(10,text_h+2*row_pad+2);
    int longest=0;
    for(int i=0;i<snapshot.count;i++) {
        if(replaced_hint(i) || attached_count(i)) continue;
        modui_glyph_t g[MODUI_TEXT];int n=ModUI_TextGlyphs(display_rows[i],false,g,MODUI_TEXT),len=0;
        for(int k=0;k<n;k++) { char glyph[5];glyph_text(g[k].byte,glyph);len+=g[k].letter && UI_MenuFont_Enabled()?UI_MenuFont_TextWidthScale(glyph,scale):8; }
        if(i+1<snapshot.count && attached_count(i+1)) len+=menu_text_width(display_rows[i+1],scale*.7f)+pad*2;
        longest=max(longest,len);
    }
    panel_w=min(w-16,max(280,longest+4*pad+row_h));
    panel_x=(w-panel_w)/2;
    scroll=Q_clip(scroll,1,max(1,snapshot.count-1));
    int header_h=label(display_rows[0],0,0,panel_w-row_h-3*pad,MenuColors_Size(MENU_SIZE_TITLE),font,false)+2*pad;
    if(header_h>h/2) { decoded=false;R_SetColor(previous_color);R_SetScale(restore_scale);return false; }
    const char *help=snapshot.selected>=0?row_hints[snapshot.selected]:"";
    int hint_h=*help?label(help,0,0,panel_w-2*pad,.7f,font,false):0;
    const char *nav_hint=navigation.pending?"...":(int32_t)(notice_until-Sys_Milliseconds())>0?
        (russian?"Пункт не выбран; повтори выбор":"Item not selected; try again"):
        (root_page(&snapshot)?(russian?"Тяни за заголовок; Enter: выбор; Esc / ПКМ: закрыть":"Drag title to move; Enter: select; Esc / RMB: close"):
        (russian?"Тяни за заголовок; Enter: выбор; Esc / ПКМ: назад":"Drag title to move; Enter: select; Esc / RMB: back"));
    int footer_h=hint_h+label(nav_hint,0,0,panel_w-2*pad,.7f,font,false)+2*pad;
    int body=0,limit=max(row_h,h-header_h-footer_h-pad-8);
    for(int pass=0;pass<2;pass++) {
    body=0;visible=0;
    memset(row_rects,0,sizeof(row_rects));
    for(int i=scroll;i<snapshot.count;i++) {
        if(replaced_hint(i) || attached_count(i)) { row_rects[i]=(vrect_t){0};visible++;continue; }
        bool action=ModUI_RowActionHint(&snapshot,i);
        float rs=action?scale:scale*.7f;
        int extra=i+1<snapshot.count && attached_count(i+1)?menu_text_width(display_rows[i+1],scale*.7f)+pad:0;
        int rh=max(action?row_h:menu_text_height(rs)+row_pad*2,label(display_rows[i],0,0,panel_w-4*pad-extra,rs,font,false)+2*row_pad);
        if(body+rh>limit && visible) break;
        if(rh>limit) { decoded=false;R_SetColor(previous_color);R_SetScale(restore_scale);return false; }
        row_rects[i]=(vrect_t){panel_x+pad,body,panel_w-2*pad,rh};
        body+=rh;visible++;
    }
    if(!reveal_selection || (snapshot.selected>=scroll && snapshot.selected<scroll+visible)) break;
    scroll=snapshot.selected;
    }
    reveal_selection=false;
    panel_h=body+header_h+footer_h;
    panel_y=max(4,(h-panel_h)/2);
    int old_x=panel_x;
    if(dragging) { panel_x=drag_x;panel_y=drag_y; }
    else if(p->menu_x->value!=-1 || p->menu_y->value!=-1) {
        float px=p->menu_x->value,py=p->menu_y->value;
        bool valid=isfinite(px) && isfinite(py) && px>=0 && px<=1 && py>=0 && py<=1;
        int x=valid?Q_rint(px*w):0,y=valid?Q_rint(py*h):0;
        if(valid && x>=4 && y>=4 && x+panel_w<=w-4 && y+panel_h<=h-4) { panel_x=x;panel_y=y; }
        else {
            /* Resolution/font/page changes must not leave a window offscreen. */
            Cvar_SetValue(p->menu_x,-1,FROM_CODE);Cvar_SetValue(p->menu_y,-1,FROM_CODE);
        }
    }
    for(int i=scroll;i<scroll+visible;i++) row_rects[i].x+=panel_x-old_x;
    title_rect=(vrect_t){panel_x,panel_y,panel_w,header_h};
    close_rect=(vrect_t){panel_x+panel_w-pad-row_h,panel_y+pad,row_h,row_h};
    float alpha=Q_clipf(Cvar_VariableValue("cl_menu_alpha"),0,1);
    color_t c={.u32=MenuColors_Get(MENU_COLOR_PANEL,MakeColor(14,18,26,255))}; c.u8[3]=(byte)(c.u8[3]*alpha);
    R_DrawFill32(panel_x,panel_y,panel_w,panel_h,c.u32);
    uint32_t edge=MenuColors_Get(MENU_COLOR_ACCENT,MakeColor(110,180,235,210));
    R_DrawFill32(panel_x,panel_y,panel_w,1,edge);
    R_DrawFill32(panel_x,panel_y,1,panel_h,edge);
    R_DrawFill32(panel_x+panel_w-1,panel_y,1,panel_h,edge);
    R_DrawFill32(panel_x,panel_y+panel_h-1,panel_w,1,edge);
    R_SetColor(MenuColors_Get(MENU_COLOR_TITLE,U32_WHITE));
    label(display_rows[0],panel_x+pad,panel_y+pad,panel_w-row_h-3*pad,MenuColors_Size(MENU_SIZE_TITLE),font,true);
    menu_text(close_rect.x+row_pad,close_rect.y,0,"X",scale);
    int hovered=-1;
    for(int i=scroll;i<scroll+visible;i++) {
        if(replaced_hint(i) || attached_count(i)) continue;
        row_rects[i].y+=panel_y+header_h;
        vrect_t r=row_rects[i];
        bool selected=i==snapshot.selected;
        bool hover=!dragging && ModUI_Interactive() && mouse_inside && mx>=r.x && mx<r.x+r.width && my>=r.y && my<r.y+r.height;
        if(hover) hovered=i;
        if(selected || (hover && ModUI_RowActionHint(&snapshot,i))) UI_DrawMenuFocusBox(r.x,r.y,r.width,r.height-2,r.x+pad,r.width-2*pad,selected?165:70);
        R_SetColor(MenuColors_Get(selected?MENU_COLOR_SELECTED_TEXT:ModUI_RowActionHint(&snapshot,i)?MENU_COLOR_TEXT:MENU_COLOR_HINT,U32_WHITE));
        bool action=ModUI_RowActionHint(&snapshot,i);
        float rs=selected?MenuColors_Size(MENU_SIZE_SELECTED):MenuColors_Size(MENU_SIZE_ITEM);
        if(!action) rs*=.7f;
        int extra=i+1<snapshot.count && attached_count(i+1)?menu_text_width(display_rows[i+1],scale*.7f)+pad:0;
        int label_h=label(display_rows[i],0,0,r.width-2*pad-extra,rs,font,false);
        label(display_rows[i],r.x+pad,r.y+(r.height-label_h)/2,r.width-2*pad-extra,rs,font,true);
        if(extra) {
            R_SetColor(MenuColors_Get(MENU_COLOR_HINT,U32_WHITE));
            label(display_rows[i+1],r.x+r.width-pad-extra+pad,r.y+(r.height-menu_text_height(scale*.7f))/2,extra,scale*.7f,font,true);
        }
    }
    R_SetColor(MenuColors_Get(MENU_COLOR_HINT,U32_WHITE));
    label(help,panel_x+pad,panel_y+header_h+body+row_pad,panel_w-2*pad,.7f,font,true);
    label(nav_hint,panel_x+pad,panel_y+header_h+body+hint_h+pad,panel_w-2*pad,.7f,font,true);
    bool close_hover=ModUI_Interactive() && mouse_inside && mx>=close_rect.x && mx<close_rect.x+close_rect.width && my>=close_rect.y && my<close_rect.y+close_rect.height;
    UI_DrawHoverHint(&hover_hint,close_hover?MODUI_ROWS+1:hovered>=0?hovered+1:0,
        close_hover?(russian?"Закрыть меню мода. Клавиша Esc.":"Close the mod menu. Esc key."):hovered>=0?row_hints[hovered]:NULL,
        w,h,mx,my,Sys_Milliseconds());
    if(ModUI_Interactive() && mouse_inside && (r_config.flags&(QVF_FULLSCREEN|QVF_DESKTOPFS)) && !SCR_OledCursorSuppressed()) {
        R_SetColor(U32_WHITE);
        R_DrawPic(mx-uis.cursorWidth/2,my-uis.cursorHeight/2,uis.cursorHandle);
    }
    R_SetColor(previous_color);
    R_SetScale(restore_scale);
    return true;
}
void ModUI_Surface(int kind) { surface=kind; text_flow.valid=false;text_right_anchor=false;explicit_color=false;player_row=-1;measuring_panel=false; }
void ModUI_TextAnchor(bool right) { text_right_anchor=right; }
void ModUI_TextBreak(void) { text_flow.valid=false; }
void ModUI_PlayerRow(int client) { player_row=client; }
void ModUI_ExplicitColor(bool value) { explicit_color=value; }
bool ModUI_Styled(void) { return surface && profile()>=0; }

static uint32_t style_color(modui_style_t *s,int role,menu_color_role_t common,uint32_t fallback)
{
    if(!s->inherit_colors->integer && strcmp(s->colors[role]->string,"inherit")) {
        color_t c;
        if(SCR_ParseColor(s->colors[role]->string,&c)) return (c.u32&0x00ffffffu)|(fallback&0xff000000u);
    }
    return MenuColors_Get(common,fallback);
}
bool ModUI_BeginPanel(void)
{
    measuring_panel=surface==1 && profile()>=0;
    panel_valid=false;
    panel_count=0;panel_overflow=false;standalone_chase_text=false;
    return measuring_panel;
}
void ModUI_PanelRect(int x,int y,int w,int h)
{
    if(!measuring_panel || w<=0 || h<=0) return;
    if(panel_count==q_countof(panel_rects)) { panel_overflow=true;return; }
    panel_rects[panel_count++]=(vrect_t){x,y,w,h};
}
static int panel_compare(const void *a,const void *b)
{
    const vrect_t *x=a,*y=b;
    return (x->y>y->y)-(x->y<y->y);
}
void ModUI_EndPanel(int w,int h)
{
    measuring_panel=false;
    int p=profile();
    if(!panel_count || panel_overflow || p<0) return;
    if (panel_count == 1 && standalone_chase_text) {
        const cvar_t *show = playback() ? profiles[p].chase_panel_demo : profiles[p].chase_panel_game;
        if (!show->integer)
            return;
    }
    /* Layouts may append a hostname/watermark at a screen edge. Keep the
     * largest vertical group (the table), not a screen-sized union spanning
     * unrelated annotations. Horizontal columns stay in the same group. */
    qsort(panel_rects,panel_count,sizeof(panel_rects[0]),panel_compare);
    int best=0;
    for(int i=0;i<panel_count;) {
        vrect_t r=panel_rects[i];
        int left=r.x,top=r.y,right=r.x+r.width,bottom=r.y+r.height;
        int rows=1,gap=max(16,min(r.height,16)*3);
        int j=i+1;
        while(j<panel_count && panel_rects[j].y<=bottom+gap) {
            r=panel_rects[j++];rows++;
            left=min(left,r.x);right=max(right,r.x+r.width);bottom=max(bottom,r.y+r.height);
            gap=max(gap,max(16,min(r.height,16)*3));
        }
        if(rows>best) {
            best=rows;panel_left=left;panel_top=top;panel_right=right;panel_bottom=bottom;panel_valid=true;
        }
        i=j;
    }
    int x=max(0,panel_left-6),y=max(0,panel_top-5);
    int right=min(w,panel_right+6),bottom=min(h,panel_bottom+5);
    if(right<=x || bottom<=y) return;
    modui_style_t *s=&profiles[p].style[0];
    float alpha=Q_clipf(Cvar_VariableValue("cl_menu_alpha"),0,1);
    byte a=(byte)(alpha*((R_GetColor()>>24)&255));
    uint32_t bg=style_color(s,3,MENU_COLOR_PANEL,MakeColor(14,18,26,a));
    uint32_t border=style_color(s,4,MENU_COLOR_ACCENT,MakeColor(90,160,210,a));
    R_DrawFill32(x,y,right-x,bottom-y,bg);
    R_DrawFill32(x,y,right-x,1,border);
    R_DrawFill32(x,bottom-1,right-x,1,border);
    R_DrawFill32(x,y,1,bottom-y,border);
    R_DrawFill32(right-1,y,1,bottom-y,border);
}
static menu_font_layout_bound_t menu_ink(void)
{
    static unsigned revision;
    static menu_font_layout_bound_t ink;
    unsigned current=UI_MenuFont_Revision();
    if(!ink.h || revision!=current) {
        menu_font_layout_glyph_t samples[8];
        UI_MenuFont_LayoutScale(0,0,0,"HgЙЁру",1,samples,q_countof(samples),&ink);
        revision=current;
    }
    return ink;
}
static bool menu_byte(int x,int y,int b,int cw,int ch)
{
    if(!UI_MenuFont_Enabled()) return false;
    if(b==' ') return true;
    char text[5]={0};
    if(b<128) text[0]=b;
    else { unsigned cp=b>=192?0x410+b-192:b==168?0x401:b==184?0x451:0;
        if(!cp) return false;
        text[0]=0xc0|(cp>>6); text[1]=0x80|(cp&63);
    }
    menu_font_layout_glyph_t g;
    menu_font_layout_bound_t bound;
    if(UI_MenuFont_LayoutScale(0,0,0,text,1,&g,1,&bound)!=1 || bound.w<=0 || bound.h<=0) return false;
    /* A menu line box includes substantial leading, especially for Windows
     * CJK families. Fitting that box into 8px shrinks the letters while the
     * server's 8px advance stays unchanged. Fit the ink instead, with one
     * shared baseline/top for caps, descenders and Cyrillic accents. */
    menu_font_layout_bound_t ink=menu_ink();
    if(ink.h<=0) return false;
    float sy=ch/ink.h, sx=min(sy,(cw-.5f)/bound.w);
    R_DrawStretchPicUV(x+(cw-bound.w*sx)*.5f,y+(g.y-ink.y)*sy,g.w*sx,g.h*sy,g.s1,g.t1,g.s2,g.t2,UI_MenuFont_Atlas());
    return true;
}
static void styled_byte(modui_style_t *s,int x,int y,modui_glyph_t glyph,int cw,int ch,qhandle_t font)
{
    unsigned b=glyph.byte;
    if(glyph.letter && s->inherit_font->integer && menu_byte(x,y,b,cw,ch)) return;
    if(glyph.letter && !s->inherit_font->integer && s->mode->integer>=1 && s->mode->integer<=3) {
        IFaceFont_DrawRoleByte(s->font,x,y,b,cw,ch,font); return;
    }
    qhandle_t fallback=font;
    if(glyph.letter && s->inherit_font->integer) {
        fallback=b<128?uis.fontHandle:UI_LegacyRussianFont();
        if(!fallback) { fallback=font;b='?'; }
    }
    float a=(b&15)/16.0f,t=(b>>4)/16.0f;
    R_DrawStretchPicUV(x,y,cw,ch,a,t,a+1/16.0f,t+1/16.0f,fallback);
}
static uint32_t glyph_color(modui_style_t *s,modui_glyph_t g,int flags,uint32_t saved)
{
    bool alternate=!!(flags&UI_XORCOLOR)^g.alternate;
    uint32_t color=style_color(s,alternate?1:0,alternate?MENU_COLOR_ACCENT:MENU_COLOR_TEXT,saved);
    if((flags&UI_ALTCOLOR) || (player_row>=0 && player_row==cl.frame.clientNum)) color=style_color(s,2,MENU_COLOR_SELECTED_TEXT,saved);
    if(flags&UI_DROPSHADOW) color=style_color(s,5,MENU_COLOR_WINDOW_WARNING,saved);
    return explicit_color?saved:color;
}
/* Shape a phrase, including ordinary inter-word spaces. Multiple spaces keep
 * legacy field anchors in the fallback renderer. The structured scoreboard
 * supplies explicit cell widths and alignment instead. */
static float native_phrase(modui_style_t *s,const modui_glyph_t *glyphs,int len,float height,int x,int y,float width,int flags,uint32_t saved,bool paint)
{
    custom_font_glyph_t g[MAX_STRING_CHARS];float pen=0,left=0,right=0;
    float ink_left=FLT_MAX,ink_right=-FLT_MAX;
    if(len>q_countof(g)) return 0;
    for(int i=0;i<len;i++) {
        if(!glyphs[i].letter || !CustomFont_GetGlyph(s->font,glyphs[i].byte,height,&g[i])) return 0;
        g[i].x+=pen;left=min(left,g[i].x);right=max(right,g[i].x+g[i].w);pen+=g[i].advance;
        if(g[i].w>0 && g[i].h>0) {ink_left=min(ink_left,g[i].x);ink_right=max(ink_right,g[i].x+g[i].w);}
    }
    float span=max(pen,right)-left;if(span<=0) return 0;
    if(!paint) return span;
    /* Right/center alignment uses visible ink, not the final glyph's side
     * bearing. In a proportional Windows/TTF font those differ per letter. */
    if(ink_right<=ink_left) return span;
    left=ink_left;span=ink_right-ink_left;
    float scale=min(1.f,width/span),origin=x-left*scale;
    if((flags&UI_CENTER)==UI_CENTER) origin+=(width-span*scale)*.5f;
    else if(flags&UI_RIGHT) origin+=width-span*scale;
    for(int i=0;i<len;i++) if(g[i].w>0 && g[i].h>0) {
        uint32_t c=glyph_color(s,glyphs[i],flags,saved);
        R_SetColor(c&0xff000000u);
        R_DrawStretchPicUV(origin+g[i].x*scale+1,y+g[i].y+1,g[i].w*scale,g[i].h,g[i].s1,g[i].t1,g[i].s2,g[i].t2,g[i].atlas);
        R_SetColor(c);
        R_DrawStretchPicUV(origin+g[i].x*scale,y+g[i].y,g[i].w*scale,g[i].h,g[i].s1,g[i].t1,g[i].s2,g[i].t2,g[i].atlas);
    }
    return span;
}
static bool menu_word(modui_style_t *s,int x,int y,const modui_glyph_t *glyphs,int len,float cw,float ch,int flags,uint32_t saved,float *right)
{
    if(!s->inherit_font->integer) {
        float span=native_phrase(s,glyphs,len,ch,x,y,cw*len,flags,saved,true);
        if(right) *right=x+min(span,cw*len);
        return span>0;
    }
    char text[MAX_STRING_CHARS*3+1]; int bytes=0,ink_count=0;
    for(int i=0;i<len;i++) {
        char letter[5];glyph_text(glyphs[i].byte,letter);
        int n=strlen(letter);memcpy(text+bytes,letter,n);bytes+=n;
        if(glyphs[i].byte!=' ') ink_count++;
    }
    text[bytes]=0;
    menu_font_layout_glyph_t g[MAX_STRING_CHARS];
    menu_font_layout_bound_t bound,ink=menu_ink();
    if(ink.h<=0 || UI_MenuFont_LayoutScale(0,0,0,text,1,g,q_countof(g),&bound)!=ink_count || bound.w<=0) return false;
    float sy=ch/ink.h, sx=min(sy,(len*cw-.5f)/bound.w);
    float unused=len*cw-bound.w*sx;
    float left=x-bound.x*sx;
    if((flags&UI_CENTER)==UI_CENTER) left+=unused*.5f;
    else if(flags&UI_RIGHT) left+=unused;
    if(right) *right=left+(bound.x+bound.w)*sx;
    qhandle_t atlas=UI_MenuFont_Atlas();
    for(int i=0,k=0;i<len;i++) {
        if(glyphs[i].byte==' ') continue;
        uint32_t color=glyph_color(s,glyphs[i],flags,saved);
        float gx=left+g[k].x*sx,gy=y+(g[k].y-ink.y)*sy;
        R_SetColor(color&0xff000000u);
        R_DrawStretchPicUV(gx+1,gy+1,g[k].w*sx,g[k].h*sy,g[k].s1,g[k].t1,g[k].s2,g[k].t2,atlas);
        R_SetColor(color);
        R_DrawStretchPicUV(gx,gy,g[k].w*sx,g[k].h*sy,g[k].s1,g[k].t1,g[k].s2,g[k].t2,atlas);k++;
    }
    return true;
}
int ModUI_DrawText(int x,int y,int flags,const char *text,int cw,int ch,qhandle_t font)
{
    int p=profile(); if(!surface || p<0 || !text) return x;
    modui_style_t *s=&profiles[p].style[surface==1?0:1];
    uint32_t saved=R_GetColor();
    modui_glyph_t glyphs[MAX_STRING_CHARS];
    bool exact=false;
#if USE_MVD_CLIENT
    exact=sv_running && sv_running->integer==ss_broadcast && MVD_IsDemoPlaying();
#endif
    int len=ModUI_TextGlyphs(text,exact,glyphs,q_countof(glyphs));
    if((flags&UI_CENTER)==UI_CENTER) x-=len*cw/2; else if(flags&UI_RIGHT) x-=len*cw;
    int logical_end=x+len*cw;
    int first=0,last=len;
    if(measuring_panel || AH_Picking()) {
        while(first<last && glyphs[first].byte==' ') first++;
        while(last>first && glyphs[last-1].byte==' ') last--;
    }
    if(measuring_panel) {
        if(last>first) {
            /* MVD_LayoutFollow emits one string, "[channel] Chasing name".
             * A live relay can send the same layout. Ignore nickname contents
             * and keep the background of ordinary one-line score layouts. */
            const char *channel_end = text[0] == '[' ? strstr(text, "] Chasing ") : NULL;
            standalone_chase_text = (channel_end && channel_end[sizeof("] Chasing ") - 1]) ||
                                    (!Q_strncasecmp(text, "Chasing ", 8) && text[8]);
            ModUI_PanelRect(x+first*cw,y,(last-first)*cw,ch);
        }
        return x+len*cw;
    }
    bool proportional=(s->inherit_font->integer && UI_MenuFont_Enabled()) || (!s->inherit_font->integer && s->mode->integer>=2 && s->mode->integer<=3);
    /* xr gives the LEFT coordinate of a fixed-cell field, not its right
     * coordinate. Preserve that field, but align proportional ink to its
     * right edge. Otherwise Frags/Rank/Time, padded team names and values
     * finish at different positions. Never apply this to the x calculation
     * above (that would move the entire field a second time). */
    int paint_flags=flags;
    if(text_right_anchor && !(flags&UI_CENTER)) paint_flags|=UI_RIGHT;
    bool flow=surface==2 && proportional && !(paint_flags&UI_RIGHT) && len>0;
    /* Statusbars compose e.g. "Chasing" + a name as adjacent string/stat_string
     * instructions. Carry the shaped advance across this single-space seam;
     * otherwise changing font leaves an entire word-sized hole. Multiple
     * spaces, padding, right fields, other rows and image boundaries remain
     * explicit server layout, never a guessed free-flow paragraph. */
    if(flow && text_flow.valid && y==text_flow.y && cw==text_flow.cw && ch==text_flow.ch &&
       x>=text_flow.x && x-text_flow.x<=cw && glyphs[0].byte!=' ') {
        float space=cw;
        if(s->inherit_font->integer && menu_ink().h>0)
            space=UI_MenuFont_TextWidthScale(" ",1)*ch/menu_ink().h;
        else {custom_font_glyph_t g;if(CustomFont_GetGlyph(s->font,' ',ch,&g)) space=g.advance;}
        /* Ink-only bounds omit side bearings on both sides of the seam.
         * Keep at least a quarter-em word space after that trimming. */
        x=Q_rint(text_flow.ink+(x-text_flow.x)*Q_clipf(space,min(cw,ch*.25f),cw)/cw);
    }
    if (AH_Picking() && (saved>>24) && first<last) {
        // Preserve the short fixed cells used by stacked OpenFFA scores.
        // Long right-aligned team names can have a screenful of padding.
        if (len<=5) { first=0; last=len; }
        SCR_PickModHud(surface==1,(vrect_t){x+first*cw,y,(last-first)*cw,ch});
    }
    float ink_end=x;
    for(int i=0;i<len;i++,x+=cw) {
        if(proportional && glyphs[i].letter && glyphs[i].byte!=' ') {
            int run=1;
            while(i+run<len && glyphs[i+run].letter &&
                (glyphs[i+run].byte!=' ' || (i+run+1<len && glyphs[i+run+1].letter && glyphs[i+run+1].byte!=' '))) run++;
            if(menu_word(s,x,y,glyphs+i,run,cw,ch,paint_flags,saved,&ink_end)) { i+=run-1;x+=(run-1)*cw;continue; }
        }
        uint32_t color=glyph_color(s,glyphs[i],flags,saved);
        if(glyphs[i].byte!=' ') {
            R_SetColor(color&0xff000000u);
            styled_byte(s,x+1,y+1,glyphs[i],cw,ch,font);
            R_SetColor(color);
            styled_byte(s,x,y,glyphs[i],cw,ch,font);
            ink_end=x+cw;
        }
    }
    text_flow.valid=flow && glyphs[len-1].byte!=' ';
    text_flow.x=logical_end;text_flow.y=y;text_flow.cw=cw;text_flow.ch=ch;text_flow.ink=ink_end;
    R_SetColor(saved); return logical_end;
}

static const char *score_heading(int n,int col,bool ru)
{
    static const char *summary[2][2]={{"Team","Frags"},{"Команда","Фраги"}};
    static const char *warmup[2][3]={{"Player","Status","Ping"},{"Игрок","Статус","Пинг"}};
    static const char *observers[2][4]={{"Spectator","Status","Minutes","Ping"},{"Наблюдатель","Статус","Минуты","Пинг"}};
    static const char *tdm[2][5]={{"Player","Frags","Deaths","Net","Ping"},{"Игрок","Фраги","Смерти","Баланс","Пинг"}};
    static const char *ffa[2][7]={{"Player","Frags","Deaths","Eff%","FPH","Time","Ping"},{"Игрок","Фраги","Смерти","Эфф.%","Фр/ч","Время","Пинг"}};
    return n==2?summary[ru][col]:n==3?warmup[ru][col]:n==4?observers[ru][col]:n==5?tdm[ru][col]:ffa[ru][col];
}
static const char *spectator_heading(int n,int col,bool ru)
{
    static const char *tdm[2][3]={{"Spectator","Watching","Ping"},{"Наблюдатель","Смотрит за","Пинг"}};
    return n==3?tdm[ru][col]:score_heading(4,col,ru);
}
static const char *score_cell(const modui_score_row_t *r,int col,bool ru,bool highscores)
{
    if(highscores) {
        static const char *titles[2][4]={{"#","Player","FPH","Date"},{"#","Игрок","Фрагов/ч","Дата"}};
        return r->header?titles[ru][col]:r->cells[col];
    }
    if(r->header && r->columns==2 && !col && !strcmp(r->text,"Player           Frags"))
        return ru?"Игрок":"Player";
    if(r->header) return score_heading(r->columns,col,ru);
    if(r->spectator && r->columns==3 && col==1) return *r->cells[col]?r->cells[col]:ru?"Свободная камера":"Free camera";
    if(!r->spectator && r->columns==3 && col==1) return *r->cells[col]?(ru?"Готов":"Ready"):(ru?"Не готов":"Not ready");
    if(r->columns==4 && col==1 && !strcmp(r->cells[col],"(observing)")) return ru?"Наблюдает":"Observing";
    return r->cells[col];
}
#define MODUI_SERVER_TEXT (1<<24)
static bool score_exact(int flags)
{
#if USE_MVD_CLIENT
    return (flags&MODUI_SERVER_TEXT) && sv_running && sv_running->integer==ss_broadcast && MVD_IsDemoPlaying();
#else
    return false;
#endif
}
static float score_width(modui_style_t *s,const char *text,float height,int flags)
{
    modui_glyph_t glyphs[MODUI_TEXT];char plain[MODUI_TEXT*3+1];int bytes=0;
    int n=ModUI_TextGlyphs(text,score_exact(flags),glyphs,q_countof(glyphs));
    for(int i=0;i<n;i++) {char t[5];glyph_text(glyphs[i].byte,t);int k=strlen(t);memcpy(plain+bytes,t,k);bytes+=k;}
    plain[bytes]=0;
    if(s->inherit_font->integer && UI_MenuFont_Enabled() && menu_ink().h>0) {
        menu_font_layout_glyph_t g;menu_font_layout_bound_t b;
        UI_MenuFont_LayoutScale(0,0,0,plain,1,&g,1,&b);
        return b.w*height/menu_ink().h;
    }
    float natural=!s->inherit_font->integer?native_phrase(s,glyphs,n,height,0,0,0,0,0,false):0;
    return natural>0?natural:n*height*.8f;
}
static void score_text(modui_style_t *s,int x,int y,float width,float height,const char *text,bool right,int flags,qhandle_t font)
{
    modui_glyph_t glyphs[MODUI_TEXT];int n=ModUI_TextGlyphs(text,score_exact(flags),glyphs,q_countof(glyphs));
    flags&=~MODUI_SERVER_TEXT;
    if(!n) return;
    uint32_t saved=R_GetColor();
    bool letters=true;for(int i=0;i<n;i++) if(!glyphs[i].letter) letters=false;
    bool proportional=(s->inherit_font->integer && UI_MenuFont_Enabled()) || (!s->inherit_font->integer && s->mode->integer>=2 && s->mode->integer<=3);
    if(letters && proportional && menu_word(s,x,y,glyphs,n,width/n,height,flags|(right?UI_RIGHT:0),saved,NULL)) {
        R_SetColor(saved);return;
    }
    float cw=min(height*.8f,width/n),pen=x+(right?width-cw*n:0);
    for(int i=0;i<n;i++,pen+=cw) if(glyphs[i].byte!=' ') {
        uint32_t c=glyph_color(s,glyphs[i],flags,saved);
        R_SetColor(c&0xff000000u);styled_byte(s,pen+1,y+1,glyphs[i],cw,height,font);
        R_SetColor(c);styled_byte(s,pen,y,glyphs[i],cw,height,font);
    }
    R_SetColor(saved);
}
static const char *score_note(const char *text,bool ru,char *out,size_t size)
{
    if(!strncmp(text,"oldscoreboard: ",15)) {
        Q_snprintf(out,size,ru?"Прошлый матч: %s":"Previous match: %s",text+15);return out;
    }
    return text;
}
static bool score_team(const char *text,char *name,char *detail,size_t size,bool ru)
{
    char skin[MODUI_TEXT];int ping,used=0;
    if(sscanf(text,"%511[^:]:%d(%511[^)])%n",name,&ping,skin,&used)!=3 || !used || text[used]) return false;
    Q_snprintf(detail,size,ru?"Пинг: %d | %s":"Ping: %d | %s",ping,skin);return true;
}
bool ModUI_DrawScoreboard(const char *layout,int w,int h,qhandle_t font)
{
    int p=profile();if(p<0 || surface!=1 || !layout) return false;
    static modui_score_t data;
    static char previous[65537];static bool valid;
    if(strlen(layout)>=sizeof(previous)) return false;
    if(strcmp(previous,layout)) {
        Q_strlcpy(previous,layout,sizeof(previous));valid=ModUI_DecodeScore(layout,&data);
    }
    if(!valid) return false;
    modui_style_t *s=&profiles[p].style[0];bool ru=CL_MenuRussianDisplayEnabled();
    float widths[8][8]={{0}},row_y[MODUI_ROWS],table_w=260,body=0;
    bool summary=data.count>=3 && data.rows[0].header && !strcmp(data.rows[0].text,"Team          Frags") &&
                 data.rows[1].columns==2 && data.rows[2].columns==2;
    if(summary) body=26;
    for(int i=0;i<data.count;i++) {
        modui_score_row_t *r=&data.rows[i];if(r->skip || r->footer) continue;
        if(summary && i<3) continue;
        float gap=r->header?3:0;
        if(!r->columns && i>0) gap=2;
        body+=gap;
        bool observers=r->spectator && (i==0 || !data.rows[i-1].spectator);
        if(observers) body+=16;
        row_y[i]=body;body+=r->columns?12:10;
        if(r->columns) {
            for(int c=0;c<r->columns;c++) {
                const char *t=score_cell(r,c,ru,data.highscores);
                widths[r->columns][c]=max(widths[r->columns][c],score_width(s,t,8,t==r->cells[c]?MODUI_SERVER_TEXT:0)+12);
                if(observers) widths[r->columns][c]=max(widths[r->columns][c],score_width(s,spectator_heading(r->columns,c,ru),8,0)+12);
            }
        } else {
            char name[MODUI_TEXT],detail[MODUI_TEXT],note[MODUI_TEXT];
            float nw=score_team(r->text,name,detail,sizeof(detail),ru)?score_width(s,name,7,MODUI_SERVER_TEXT)+score_width(s,detail,6,0)+40:score_width(s,score_note(r->text,ru,note,sizeof(note)),6.5f,0)+24;
            table_w=max(table_w,min(440,nw));
        }
    }
    for(int n=2;n<8;n++) {
        if(!widths[n][0]) continue;
        int name_column=data.highscores?1:0;
        widths[n][name_column]=max(100,widths[n][name_column]);float total=24;
        for(int c=0;c<n;c++) total+=widths[n][c];
        table_w=max(table_w,total);
    }
    float panel_h=body+40;
    float fit=min(1.f,min((w-24)/table_w,(h-38)/panel_h));
    if(fit<=0) return false;
    float left=(w-table_w*fit)/2,top=max(8,(h-panel_h*fit)*.35f);
    uint32_t saved=R_GetColor();bool old_explicit=explicit_color;explicit_color=false;
    byte a=(byte)(Q_clipf(Cvar_VariableValue("cl_menu_alpha"),0,1)*((saved>>24)&255));
    uint32_t bg=style_color(s,3,MENU_COLOR_PANEL,MakeColor(14,18,26,a));
    uint32_t edge=style_color(s,4,MENU_COLOR_ACCENT,MakeColor(90,160,210,a));
    if (a) AH_PickBox(AH_MOD_SCORE,(vrect_t){left,top,table_w*fit,panel_h*fit},w,h);
    R_DrawFill32(left,top,table_w*fit,panel_h*fit,bg);
    R_DrawFill32(left,top,table_w*fit,max(1,fit*2),edge);
    R_SetColor(saved);
    char title[MODUI_TEXT+64];
    if(data.highscores) Q_snprintf(title,sizeof(title),ru?"Рекорды карты: %s":"High Scores: %s",data.map);
    else Q_strlcpy(title,ru?"Таблица счёта":"Scoreboard",sizeof(title));
    score_text(s,left+12*fit,top+10*fit,(table_w-24)*fit,10*fit,title,false,UI_XORCOLOR,font);
    if(summary) for(int team=0;team<2;team++) {
        modui_score_row_t *r=&data.rows[team+1];float half=(table_w-36)/2,x=left+(12+team*(half+12))*fit;
        score_text(s,x,top+32*fit,(half-32)*fit,8*fit,r->cells[0],false,MODUI_SERVER_TEXT,font);
        score_text(s,x+(half-30)*fit,top+30*fit,30*fit,12*fit,r->cells[1],true,UI_XORCOLOR,font);
        R_DrawFill32(x,top+49*fit,half*fit,1,(edge&0xffffffu)|((uint32_t)(a/3)<<24));
    }
    for(int i=0;i<data.count;i++) {
        modui_score_row_t *r=&data.rows[i];if(r->skip) continue;
        if(summary && i<3) continue;
        if(r->footer) {
            /* Keep the server's bottom anchor: yb -37 sits above health/ammo. */
            int fx=Q_clip(r->x,0,w-16),fy=Q_clip(h+r->y,0,h-8);
            score_text(s,fx,fy,w-fx-8,7,r->text,false,UI_XORCOLOR|MODUI_SERVER_TEXT,font);continue;
        }
        float y=top+(30+row_y[i])*fit;
        if(!r->columns) {
            char name[MODUI_TEXT],detail[MODUI_TEXT],note[MODUI_TEXT];
            if(score_team(r->text,name,detail,sizeof(detail),ru)) {
                float dw=min((table_w-24)*.65f,score_width(s,detail,6,0)+2);
                score_text(s,left+12*fit,y,(table_w-32-dw)*fit,7*fit,name,false,UI_XORCOLOR|MODUI_SERVER_TEXT,font);
                score_text(s,left+(table_w-12-dw)*fit,y+fit,dw*fit,6*fit,detail,true,0,font);
            } else {
                const char *t=score_note(r->text,ru,note,sizeof(note));
                score_text(s,left+12*fit,y,(table_w-24)*fit,6.5f*fit,t,false,t==r->text?MODUI_SERVER_TEXT:0,font);
            }
            continue;
        }
        float total=0;for(int c=0;c<r->columns;c++) total+=widths[r->columns][c];
        float slack=table_w-24-total,x=left+12*fit;
        bool observers=r->spectator && (i==0 || !data.rows[i-1].spectator);
        for(int c=0;c<r->columns;c++) {
            float cell=(widths[r->columns][c]+(c==(data.highscores?1:0)?slack:0))*fit;
            const char *t=score_cell(r,c,ru,data.highscores);
            bool right=data.highscores?(c==0 || c==2):c>0;
            score_text(s,x,y,cell-12*fit,8*fit,t,right,r->header?UI_XORCOLOR:t==r->cells[c]?MODUI_SERVER_TEXT:0,font);
            if(observers) score_text(s,x,y-14*fit,cell-12*fit,8*fit,spectator_heading(r->columns,c,ru),c>0,UI_XORCOLOR,font);
            x+=cell;
        }
        if(observers) R_DrawFill32(left+12*fit,y-3*fit,(table_w-24)*fit,1,(edge&0xffffffu)|((uint32_t)(a/3)<<24));
        if(r->header) R_DrawFill32(left+12*fit,y+11*fit,(table_w-24)*fit,1,(edge&0xffffffu)|((uint32_t)(a/3)<<24));
    }
    explicit_color=old_explicit;R_SetColor(saved);return true;
}

void ModUI_DrawPreview(const char *menu,int w,int y,qhandle_t font)
{
    if(!menu || strncmp(menu,"q2prox_modui_",sizeof("q2prox_modui_")-1)) return;
    for(int i=0;i<3;i++) for(int j=0;j<2;j++) {
        if(!profiles[i].master || !profiles[i].master->integer) continue;
        char page[80]; Q_snprintf(page,sizeof(page),"q2prox_modui_%s_%s",prefixes[i]+9,j?"hud":"score");
        if(strcmp(menu,page) || !profiles[i].master->integer) continue;
        /* Preview uses exactly the production style but does not depend on the
         * connected mod and never emits a server command. */
        int old=surface;
        bool old_color=explicit_color; explicit_color=false;
        surface=j?2:1;
        preview_profile=i;
        if(ModUI_BeginPanel()) {
            ModUI_DrawText(w/2,y,UI_CENTER,"Player  Frg  Ping",8,12,font);
            ModUI_EndPanel(w,uis.height);
        }
        ModUI_DrawText(w/2,y,UI_CENTER,"Player  Frg  Ping",8,12,font);
        surface=old; preview_profile=-1; explicit_color=old_color;
    }
}
