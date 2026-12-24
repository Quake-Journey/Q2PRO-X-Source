#include "../client.h"
#include "../menu_colors.h"
#include "../arena_hud.h"
#include "../model_group.h"
#include "ui.h"

enum { WORLD_NONE, WORLD_PICK, WORLD_COMPARE };
enum { PICK_AIM, PICK_WEAPON, PICK_HUD, PICK_COUNT };
enum { PICK_MODEL=PICK_COUNT, PICK_BRUSH, PICK_PROJECTILE, PICK_SYMBOL, PICK_PANEL };
typedef struct {
    const char *page,*setting,*en,*ru;
} hud_link_t;

// The label, menu and focus travel together for mouse and keyboard.
static const hud_link_t panel_links[AH_KIND_COUNT]={
    [AH_SPEED]={"q2prox_arena_hud","scr_motion_graph","Speed graph","График скорости"},
    [AH_VITALS]={"q2prox_arena_hud","scr_vitals","Health and armor","Здоровье и броня"},
    [AH_ROUTE]={"q2prox_routes","cl_practice_route","Route practice","Тренировка маршрутов"},
    [AH_STATUS]={"q2prox_loadout","scr_loadout_status_alpha","Arena status","Состояние и наблюдение"},
    [AH_LOADOUT]={"q2prox_loadout","scr_loadout_weapons_alpha","Weapon bar","Полоса оружия"},
    [AH_LAGHAX]={"q2prox_laghax","cl_laghax_hud","LagHax HUD","Панель LagHax"},
    [AH_LATENCY]={"q2prox_esports_baseq2","cl_esports_baseq2_meter","Render / Input / GPU","Задержка Render / Input / GPU"},
    [AH_LATENCY_TDM]={"q2prox_esports_opentdm","cl_esports_opentdm_meter","Render / Input / GPU","Задержка Render / Input / GPU"},
    [AH_LATENCY_TDM_X]={"q2prox_esports_opentdm_x","cl_esports_opentdm_x_meter","Render / Input / GPU","Задержка Render / Input / GPU"},
    [AH_LATENCY_FFA]={"q2prox_esports_openffa","cl_esports_openffa_meter","Render / Input / GPU","Задержка Render / Input / GPU"},
    [AH_TEAM]={"q2prox_opentdm_teamhud","cl_opentdm_team_hud","OpenTDM team HUD","Командная панель OpenTDM"},
    [AH_PERF]={"q2prox_perf_hud","cl_perf_hud","Performance HUD","Панель производительности"},
    [AH_NETWORK]={"q2prox_network_god_hud","cl_network_god_hud","Network God HUD","Панель Network God"},
    [AH_FIGHT]={"q2prox_fight","scr_fight_accuracy","Fight accuracy","Точность перестрелки"},
    [AH_FEED]={"q2prox_fragfeed","cl_fragfeed_kills","Frag notifications","Уведомления о фрагах"},
    [AH_DEATH]={"q2prox_fragfeed","cl_fragfeed_deaths","Death notification","Уведомление о гибели"},
    [AH_DIAGNOSTICS]={"g_interface_size","scr_scale","Diagnostic HUD scale","Масштаб панели диагностики"},
    [AH_RECORDED_TRAINING]={"g_interface_alpha","scr_alpha","Training score opacity","Прозрачность счёта тренировки"},
    [AH_DRAW_TEXT]={"q2prox_draw","cl_draw_font_mode","Q2PRO draw text","Строки draw"},
    [AH_TIMERS]={"q2prox_draw","cl_timers_font_mode","Item timers","Таймеры предметов"},
    [AH_LAGGRAPH]={"g_interface_size","scr_lag_draw","Ping graph","График пинга"},
    [AH_MOD_HUD]={"g_interface_size","scr_scale","Mod HUD and scores","HUD и счёт мода"},
    [AH_MOD_SCORE]={"g_interface_size","scr_scale","Scoreboard","Таблица счёта"},
    [AH_PICKUP]={"g_interface_pickup_notify","cl_pickup_icon_override","Pickup notification","Уведомление о подборе"},
    [AH_TRAINING]={"q2prox_sp_dm_training","cl_sp_mutate_dm_score_hud","Training score","Счёт тренировки"},
    [AH_AUTOPORT]={"q2prox_advanced_network","cl_net_clientport_autoprobe_indicator","Port scan","Подбор порта"},
    [AH_CHAT]={"g_hud_fonts","cl_hud_font_mode","HUD chat","Чат на экране"},
    [AH_DEMOBAR]={"g_interface_size","scr_demobar","Demo progress","Ход демозаписи"},
    [AH_PLAYER]={"q2prox_demoplayer","cl_demoplayer_overlay","Demo player","Проигрыватель демо"},
    [AH_ANALYTICS]={"q2prox_demoanalytics","cl_demo_analytics_overview_alpha","Demo analytics","Аналитика демо"},
    [AH_DEMO_TIMERS]={"q2prox_demoitemtimers","cl_demo_item_timers_world","Demo item timers","Таймеры предметов демо"}
};

static hud_link_t panel_link(int id)
{
    arena_widget_t kind=AH_PickKind(id);
    if (kind==AH_KIND_COUNT) return (hud_link_t){0};
    // Recorded stats can include the training readout, but only a local
    // Q2PRO-X game exposes the training controls. Its opacity still applies.
    if (kind==AH_TRAINING && !Menu_Q2ProxGameDllActive()) kind=AH_RECORDED_TRAINING;
    hud_link_t link=panel_links[kind];
    if (kind==AH_MOD_HUD || kind==AH_MOD_SCORE) {
        const char *mod=!Q_stricmp(cl.gamedir,"opentdm-x") ? "opentdm_x" :
                        !Q_stricmp(cl.gamedir,"opentdm") ? "opentdm" :
                        !Q_stricmp(cl.gamedir,"openffa") ? "openffa" : NULL;
        if (mod) {
            const char *part=kind==AH_MOD_SCORE ? "score" : "hud";
            link.setting=va("cl_modui_%s_override",mod);
            if (Cvar_VariableInteger(link.setting)) {
                link.page=va("q2prox_modui_%s_%s",mod,part);
                link.setting=va("cl_modui_%s_%s_font_inherit",mod,part);
            } else link.page=va("q2prox_modui_%s",mod);
        }
    }
    return link;
}
static struct {
    model_group_t group;
    vrect_t rect;
    bool keyboard;
} scene_pick;
static cvar_t *trace_enabled, *guides_enabled, *pick_enabled, *compare_enabled;
static int mode, target = -1, held;
static int drag_origin;
static float split = .5f;
static bool drag_split, have_before;
static int aligned_marks, gap_marks;
static crosshair_sample_t before;
static int comparison_page; // 1 normal, 2 zoom
static struct {
    menuFrameWork_t *menu;
    menuCommon_t *row;
    ui_trace_source_t source, pending_source;
    unsigned start;
    char pending[MAX_QPATH];
    unsigned requested;
} trace;

static int width(void) { return Q_rint(scr_present.width * uis.scale); }
static int height(void) { return Q_rint(scr_present.height * uis.scale); }
static int mx(void) { return uis.mouseCoords[0] + UI_MenuBookViewport().x; }
static int my(void) { return uis.mouseCoords[1] + UI_MenuBookViewport().y; }
static const char *tr(const char *en, const char *ru) { return CL_MenuRussianDisplayEnabled() ? ru : en; }
static uint32_t accent(int a) { return MenuColors_Get(MENU_COLOR_ACCENT,MakeColor(160,210,252,a)); }

static void corners(vrect_t r, uint32_t color)
{
    if (r.width<=0 || r.height<=0) return;
    int k = Q_clip(min(r.width,r.height)/3,1,8);
    for (int i=0;i<4;i++) {
        int right=i&1, bottom=i&2;
        int x=r.x+(right ? r.width-1 : 0), y=r.y+(bottom ? r.height-1 : 0);
        R_DrawFill32(x-(right?k-1:0),y,k,1,color);
        R_DrawFill32(x,y-(bottom?k-1:0),1,k,color);
    }
}

static vrect_t caption_rect(int x,int y,const char *s)
{
    float size = 1;
    int w = UI_MenuFont_TextWidthScale(s,size)+8;
    int h = (UI_MenuFont_Enabled()?UI_MenuFont_LineHeight():CONCHAR_HEIGHT)+5;
    x=Q_clip(x-w/2,0,max(0,width()-w)); y=Q_clip(y,0,max(0,height()-h));
    return (vrect_t){x,y,w,h};
}

static void caption(int x,int y,const char *s)
{
    vrect_t r=caption_rect(x,y,s);
    R_DrawFill32(r.x,r.y,r.width,r.height,MenuColors_Get(MENU_COLOR_PANEL,MakeColor(20,24,31,242)));
    R_SetColor(MenuColors_Get(MENU_COLOR_TEXT,MakeColor(244,245,248,255)));
    UI_DrawStyledMenuText(r.x+4,r.y+2,UI_LEFT,s,1);
    R_ClearColor();
}

void UI_VisualInit(void)
{
    const int flags=CVAR_ARCHIVE|CVAR_Q2PROXCFG_GLOBAL;
    trace_enabled=Cvar_Get("cl_menu_navigation_trace","1",flags);
    guides_enabled=Cvar_Get("cl_menu_favorite_guides","1",flags);
    pick_enabled=Cvar_Get("cl_menu_screen_picker","1",flags);
    compare_enabled=Cvar_Get("cl_menu_crosshair_compare","1",flags);
}

static int aim_page(const menuFrameWork_t *m)
{
    if (!m || !m->name) return 0;
    if (!strcmp(m->name,"g_zoom_crosshair_design")) return 2;
    return !strcmp(m->name,"g_interface_crosshair") || !strcmp(m->name,"g_crosshair_design");
}

void UI_VisualPage(menuFrameWork_t *menu)
{
    mode=WORLD_NONE; held=0; target=-1; drag_split=false; trace.menu=NULL;
    int page=aim_page(menu);
    have_before=page!=0;
    if (have_before && page!=comparison_page) SCR_GetCrosshairSample(page==2,&before);
    comparison_page=page;
    if (menu && menu->name && trace.pending[0] && !strcmp(trace.pending,menu->name) &&
        uis.realtime-trace.requested<1000) {
        UI_TraceStart(trace.pending_source,NULL);
    }
    trace.pending[0]=0;
}

int UI_VisualWorldMode(void)
{
    if (!uis.activeMenu || !(Key_GetDest()&KEY_MENU) ||
        (mode==WORLD_PICK && (cls.state!=ca_active || !pick_enabled->integer)) ||
        (mode==WORLD_COMPARE && !compare_enabled->integer))
        mode=WORLD_NONE;
    return mode;
}

void UI_VisualPick_f(void)
{
    if (Cmd_From()==FROM_STUFFTEXT || !uis.activeMenu || cls.state!=ca_active || !pick_enabled->integer) return;
    UI_MenuSearchReset();
    mode=WORLD_PICK; target=-1;
    scene_pick.keyboard=false;
    UI_VisualMouse();
}

void UI_VisualCompare_f(void)
{
    if (Cmd_From()==FROM_STUFFTEXT || !aim_page(uis.activeMenu) || !have_before || !compare_enabled->integer) return;
    UI_MenuSearchReset();
    mode=WORLD_COMPARE; split=.5f; held=0; drag_split=false;
}

static const char *const targets[PICK_COUNT]={"g_interface_crosshair","g_weapon_view","g_interface"};
static const char *pick_label(int i)
{
    static const char *const names[][2]={
        [MODEL_GROUP_NONE]={"Scenery model","Модель декорации"},
        [MODEL_GROUP_PLAYERS]={"Player","Игрок"}, [MODEL_GROUP_PLAYER_CORPSES]={"Player body","Тело игрока"},
        [MODEL_GROUP_MONSTERS]={"Monster","Монстр"}, [MODEL_GROUP_MONSTER_CORPSES]={"Monster body","Тело монстра"},
        [MODEL_GROUP_WEAPONS]={"Weapon pickup","Оружие на карте"}, [MODEL_GROUP_ARMOR]={"Armor","Броня"},
        [MODEL_GROUP_HEALTH]={"Health","Аптечка"}, [MODEL_GROUP_AMMO]={"Ammo","Боеприпасы"},
        [MODEL_GROUP_POWERUPS]={"Powerup","Усилитель"}, [MODEL_GROUP_KEYS]={"Key","Ключ"}
    };
    if (i>=PICK_PANEL) {
        hud_link_t link=panel_link(i-PICK_PANEL);
        if (link.en) return tr(link.en,link.ru);
    }
    if (i==PICK_SYMBOL) return tr("Pickup icon","Значок предмета");
    if (i==PICK_BRUSH) return tr("Map mechanism","Механизм карты");
    if (i==PICK_PROJECTILE) return tr("Projectile","Снаряд");
    if (i==PICK_MODEL) {
        int g=scene_pick.group;
        if ((unsigned)g>=q_countof(names) || !names[g][0]) g=MODEL_GROUP_NONE;
        return tr(names[g][0],names[g][1]);
    }
    if (i==PICK_AIM) return tr("Crosshair","Прицел");
    if (i==PICK_WEAPON) return tr("View weapon","Оружие в руках");
    return tr("Interface & HUD","Интерфейс и HUD");
}

// The three setting areas stay available when the corresponding HUD element
// is disabled. The aim area follows the actual HUD offset and the weapon hand.
static vrect_t pick_area(int i)
{
    int w=width(),h=height();
    if (i==PICK_AIM) {
        crosshair_sample_t s; SCR_GetMenuCrosshair(&s);
        float k=uis.scale/s.hud_scale;
        int rw=min(w,max(min(w,h)/8,Q_rint(s.width*k)+8));
        int rh=min(h,max(min(w,h)/8,Q_rint(s.height*k)+8));
        return (vrect_t){Q_clip((w-rw)/2+Q_rint(s.x*k),0,w-rw),
                         Q_clip((h-rh)/2+Q_rint(s.y*k),0,h-rh),rw,rh};
    }
    // Match the weapon mirror rule in the renderer, including forced hands.
    int gun=Cvar_VariableInteger("cl_gun");
    bool left=gun==3 || (gun==1 && Cvar_VariableInteger("hand")==1);
    if (i==PICK_WEAPON)
        return (vrect_t){left?w/12:w/2,h*58/100,w*5/12,h*39/100};
    return (vrect_t){left?w/2:w/16,h*85/100,w*7/16,max(1,h/8)};
}

static bool under_cursor(vrect_t r)
{
    return uis.mouseInside && mx()>=r.x && mx()<r.x+r.width && my()>=r.y && my()<r.y+r.height;
}

static vrect_t model_screen_rect(const vec3_t mins,const vec3_t maxs,vec3_t axis[3],
                                 float cx,float cy,float fx,float fy)
{
    float left=width(),right=0,top=height(),bottom=0;
    for (int i=0;i<8;i++) {
        vec3_t d;
        for (int j=0;j<3;j++) d[j]=((i & (1<<j))?maxs[j]:mins[j])-cl.refdef.vieworg[j];
        float z=max(1.f,DotProduct(d,axis[0]));
        float x=Q_clipf(cx+fx*DotProduct(d,axis[1])/z,0,width()-1);
        float y=Q_clipf(cy-fy*DotProduct(d,axis[2])/z,0,height()-1);
        left=min(left,x); right=max(right,x); top=min(top,y); bottom=max(bottom,y);
    }
    return (vrect_t){(int)left,(int)top,max(2,Q_rint(right-left)+1),max(2,Q_rint(bottom-top)+1)};
}

static void pick_under_mouse(void)
{
    target=-1;
    if (!uis.mouseInside) return;
    for (int id=AH_PickCount()-1;id>=0;id--) {
        vrect_t r;
        if (AH_PickRect(id,width(),height(),&r) && under_cursor(r)) {
            target=PICK_PANEL+id;
            scene_pick.rect=r;
            return;
        }
    }
    if (mx()<0 || my()<0 || mx()>=width() || my()>=height()) return;
    for (int i=0;i<PICK_COUNT;i++) {
        vrect_t r=pick_area(i);
        if (under_cursor(caption_rect(r.x+r.width/2,i==PICK_AIM?r.y+r.height+2:r.y+3,pick_label(i)))) {
            target=i;
            return;
        }
        if (target<0 && under_cursor(r)) target=i;
    }
    const refdef_t *fd=&cl.refdef;
    if (!cl.bsp || !cl.frame.valid || !fd->width || !fd->height ||
        !Cvar_VariableInteger("gl_drawentities")) return;
    float vw=fd->width*uis.scale, vh=fd->height*uis.scale;
    float cx=fd->x*uis.scale+vw/2, cy=fd->y*uis.scale+vh/2;
    float fx=vw/(2*tanf(fd->fov_x*(float)M_PI/360)), fy=vh/(2*tanf(fd->fov_y*(float)M_PI/360));
    if (fabsf(mx()-cx)>vw/2 || fabsf(my()-cy)>vh/2) return;
    if (target==PICK_AIM) {
        vrect_t r=pick_area(PICK_AIM);
        if (abs(mx()-r.x-r.width/2)<=4 && abs(my()-r.y-r.height/2)<=4) return;
    }
    vec3_t axis[3],direction,end,mins,maxs;
    AngleVectors(fd->viewangles,axis[0],axis[1],axis[2]);
    if (R_MenuViewWeaponHit(fd,(mx()-cx)*2/vw,(cy-my())*2/vh,axis)) {
        target=PICK_WEAPON;
        return;
    }
    VectorMA(axis[0],(mx()-cx)/fx,axis[1],direction);
    VectorMA(direction,(cy-my())/fy,axis[2],direction);
    VectorNormalize(direction);
    const float range=131072;
    VectorMA(fd->vieworg,range,direction,end);
    trace_t wall;
    CL_TraceWorldBrushes(&wall,fd->vieworg,end,vec3_origin,vec3_origin,MASK_SOLID);
    float nearest=wall.fraction*range;
    const centity_t *brush=(const centity_t *)wall.ent;
    for (int i=0;i<fd->num_entities;i++) {
        entity_t *ent=&fd->entities[i];
        if (ent->model & BIT(31)) {
            if (target>=PICK_COUNT || !ent->menu_model_number || !brush || brush==cl_entities ||
                brush->current.number!=ent->menu_model_number || wall.fraction>=1) continue;
            const mmodel_t *model=cl.model_clip[brush->current.modelindex];
            if (!model) continue;
            vec3_t basis[3], point;
            AnglesToAxis(ent->angles,basis);
            ClearBounds(mins,maxs);
            for (int corner=0;corner<8;corner++) {
                VectorCopy(ent->origin,point);
                for (int j=0;j<3;j++) VectorMA(point,(corner&(1<<j))?model->maxs[j]:model->mins[j],basis[j],point);
                AddPointToBounds(point,mins,maxs);
            }
            target=PICK_BRUSH;
        } else {
            if (!R_PickMenuModel(ent,fd->vieworg,direction,&nearest,mins,maxs)) continue;
            target=ent->item_symbol?PICK_SYMBOL:ent->flags&RF_Q2PX_PROJECTILE?PICK_PROJECTILE:PICK_MODEL;
            scene_pick.group=ent->model_group;
        }
        scene_pick.rect=model_screen_rect(mins,maxs,axis,cx,cy,fx,fy);
    }
}

static void open_pick(void)
{
    const char *page=NULL,*setting=NULL;
    if (target<0) return;
    if (target<PICK_COUNT) page=targets[target];
    else if (target>=PICK_PANEL) {
        hud_link_t link=panel_link(target-PICK_PANEL);
        if (!link.page) return;
        page=link.page;
        setting=link.setting;
    }
    else {
        // Every selected world entity shares a single entry point, regardless
        // of the model group or how the pickup is currently rendered.
        page="q2prox_vis";
    }
    menuFrameWork_t *dest=UI_FindMenu(page);
    if (!dest) return;
    mode=WORLD_NONE;
    UI_PushMenuPath(dest,setting);
}

void UI_VisualMouse(void)
{
    if (mode==WORLD_PICK) {
        scene_pick.keyboard=false;
    } else if (mode==WORLD_COMPARE && drag_split && uis.mouseInside) {
        split=Q_clipf(held ? .5f+(mx()-drag_origin)/(float)max(1,width()) :
                              mx()/(float)max(1,width()),0,1);
    }
}

static void cycle_pick(int step)
{
    int n=PICK_COUNT+AH_PickCount();
    int pos=target>=PICK_PANEL?target-PICK_PANEL+PICK_COUNT:target;
    if (target<0 || (target>=PICK_COUNT && target<PICK_PANEL)) pos=step>0?-1:0;
    do {
        pos=(pos+n+step)%n;
    } while (pos>=PICK_COUNT && !AH_PickRect(pos-PICK_COUNT,width(),height(),&scene_pick.rect));
    target=pos<PICK_COUNT?pos:PICK_PANEL+pos-PICK_COUNT;
    scene_pick.keyboard=true;
}

bool UI_VisualKey(int key,bool down)
{
    if (!UI_VisualWorldMode()) {
        if (!down || key!=K_MOUSE1 || !uis.mouseInside || !aim_page(uis.activeMenu) ||
            !compare_enabled->integer || UI_FavoritesOwnInput() || uis.activeMenu->keywait) return false;
        menuCommon_t *it=Menu_HitTest(uis.activeMenu);
        if (!it || !UI_IsItemSelectable(it) || it->type!=MTYPE_ACTION) return false;
        const char *cmd=((menuAction_t *)it)->cmd;
        if (!cmd || strcmp(cmd,"menu_compare_crosshair")) return false;
        Menu_SetFocus(it);
        UI_VisualCompare_f(); held=key; drag_origin=mx(); drag_split=true;
        return true;
    }
    if (!down) {
        if (key==held) { held=0; drag_split=false; mode=WORLD_NONE; }
        if (key==K_MOUSE1) drag_split=false;
        return true;
    }
    if (key==K_ESCAPE || key==K_MOUSE2) { mode=WORLD_NONE; held=0; drag_split=false; return true; }
    if (mode==WORLD_PICK) {
        if (key==K_TAB || key==K_RIGHTARROW || key==K_DOWNARROW) {
            cycle_pick(1);
        } else if (key==K_LEFTARROW || key==K_UPARROW) {
            cycle_pick(-1);
        } else if (key==K_ENTER || key==K_KP_ENTER || (key==K_MOUSE1 && uis.mouseInside)) {
            if (key==K_MOUSE1 || !scene_pick.keyboard) pick_under_mouse();
            open_pick();
        }
    } else if (key==K_MOUSE1 && uis.mouseInside) { drag_split=true; UI_VisualMouse(); }
    else if (key==K_LEFTARROW || key==K_RIGHTARROW)
        split=Q_clipf(split+(key==K_LEFTARROW?-.025f:.025f),0,1);
    return true;
}

static void draw_sample(const crosshair_sample_t *s,int left,int right)
{
    if ((!s->pic && !s->design_scale) || !s->style || right<=left) return;
    float k=uis.scale/s->hud_scale;
    int w=Q_rint(s->width*k),h=Q_rint(s->height*k);
    clipRect_t clip={.left=left,.top=0,.right=right,.bottom=height()};
    R_SetClipRect(&clip);
    if (s->design_scale)
        CH_DrawDesign(s,width()/2+Q_rint(s->x*k),height()/2+Q_rint(s->y*k),k);
    else {
        R_SetColor(s->color);
        R_DrawStretchPic((width()-w)/2+Q_rint(s->x*k),(height()-h)/2+Q_rint(s->y*k),w,h,s->pic);
    }
    R_ClearColor(); R_SetClipRect(NULL);
}

// Some HUDs can occupy the black bars. The scene and its labels stay
// in content coordinates, only these outlines span the entire window.
static void panel_outline(vrect_t r,bool selected)
{
    bool outside=r.x<0 || r.y<0 || r.x+r.width>width() || r.y+r.height>height();
    if (outside) {
        R_SetPresentationRect(0,0,0,0);
        r.x+=Q_rint(scr_present.x*uis.scale);
        r.y+=Q_rint(scr_present.y*uis.scale);
    }
    if (selected) {
        R_DrawFill32(r.x,r.y,r.width,r.height,accent(32));
        corners(r,MakeColor(255,255,255,255));
        corners((vrect_t){r.x-2,r.y-2,r.width+4,r.height+4},accent(255));
    } else corners(r,accent(170));
    if (outside) R_SetPresentationRect(scr_present.x,scr_present.y,scr_present.width,scr_present.height);
}

void UI_VisualDraw(void)
{
    int w=width(),h=height();
    if (mode==WORLD_PICK) {
        if (scene_pick.keyboard && target>=PICK_PANEL &&
            !AH_PickRect(target-PICK_PANEL,w,h,&scene_pick.rect)) cycle_pick(1);
        if (!scene_pick.keyboard) pick_under_mouse();
        for (int id=0;id<AH_PickCount();id++) {
            vrect_t r;
            if (AH_PickRect(id,w,h,&r)) panel_outline(r,false);
        }
        for (int i=0;i<PICK_COUNT;i++) {
            vrect_t r=pick_area(i);
            if (i==target) R_DrawFill32(r.x,r.y,r.width,r.height,accent(24));
            corners(r,i==target?accent(255):MakeColor(220,225,230,123));
            caption(r.x+r.width/2,i==PICK_AIM?r.y+r.height+2:r.y+3,pick_label(i));
        }
        if (target>=PICK_COUNT) {
            vrect_t r=scene_pick.rect;
            if (target>=PICK_PANEL) panel_outline(r,true);
            else {
                corners(r,MakeColor(255,255,255,255));
                corners((vrect_t){r.x-2,r.y-2,r.width+4,r.height+4},accent(255));
            }
            const char *label=pick_label(target);
            vrect_t tag=caption_rect(0,0,label);
            if (target>=PICK_PANEL && (r.x>=tag.width+6 || r.x+r.width+tag.width+6<=w)) {
                int x=r.x+r.width+tag.width+6<=w?r.x+r.width+6:r.x-tag.width-6;
                caption(x+tag.width/2,r.y+(r.height-tag.height)/2,label);
            } else caption(r.x+r.width/2,r.y>tag.height+5?r.y-tag.height-4:r.y+r.height+4,label);
        }
        caption(w/2,4,tr("Point at a model or HUD element   Esc: back","Наведи на модель или элемент интерфейса   Esc — назад"));
    } else {
        int edge=Q_rint(split*w);
        if (cls.state!=ca_active) {
            R_DrawFill32(0,0,w,h,MakeColor(42,47,52,255));
            R_DrawFill32(0,h/2,w,h-h/2,MakeColor(115,124,130,255));
        }
        crosshair_sample_t current; SCR_GetCrosshairSample(comparison_page==2,&current);
        draw_sample(&before,0,edge);
        draw_sample(&current,edge,w);
        // Leave a gap through the reticle, particularly for one-pixel dot styles.
        R_DrawFill32(min(edge,w-1),0,1,max(1,h/2-16),accent(186));
        R_DrawFill32(min(edge,w-1),h/2+16,1,max(1,h/2-16),accent(186));
        caption(w/4,5,before.style?tr("Before","До"):tr("Before: off","До — выключен"));
        caption(3*w/4,5,current.style?tr("After","После"):tr("After: off","После — выключен"));
        caption(w/2,h-24,tr("Move the divider   Esc: back","Перемещай границу   Esc — назад"));
    }
}

void UI_TraceStart(ui_trace_source_t source,menuCommon_t *row)
{
    if (!trace_enabled->integer || !uis.activeMenu) return;
    trace.menu=uis.activeMenu; trace.source=source; trace.row=row; trace.start=uis.realtime;
}

void UI_TraceMenuLink(menuCommon_t *item)
{
    if (!trace_enabled || !trace_enabled->integer) return;
    const char *dest=UI_MenuLinkTarget(item);
    if (!dest || (!strcmp(trace.pending,dest) && uis.realtime-trace.requested<1000)) return;
    // The old row is replaced by the new page. Mark the destination only.
    UI_TraceLink(NULL,dest);
}

void UI_TraceLink(ui_trace_source_t source,const char *dest)
{
    if (!trace_enabled->integer || !dest) return;
    trace.pending_source=source;
    trace.requested=uis.realtime;
    Q_strlcpy(trace.pending,dest,sizeof(trace.pending));
}

bool UI_TraceActive(void)
{
    return trace_enabled && trace_enabled->integer && trace.menu && trace.menu==uis.activeMenu &&
           uis.realtime-trace.start<1500;
}

// The dark rim and light core keep the pulse legible on bright and dark themes.
static void trace_frame(vrect_t r, int opacity, bool fill)
{
    int x=r.x, y=r.y, w=r.width, h=r.height;
    if (w<2 || h<2) return;
    uint32_t rim=MakeColor(8,9,12,opacity*3/4), light=accent(opacity);
    if (fill) R_DrawFill32(x,y,w,h,accent(opacity/5));
    R_DrawFill32(x-2,y-2,w+4,4,rim);
    R_DrawFill32(x-2,y+h-2,w+4,4,rim);
    R_DrawFill32(x-2,y,4,h,rim);
    R_DrawFill32(x+w-2,y,4,h,rim);
    R_DrawFill32(x-1,y-1,w+2,2,light);
    R_DrawFill32(x-1,y+h-1,w+2,2,light);
    R_DrawFill32(x-1,y,2,h,light);
    R_DrawFill32(x+w-1,y,2,h,light);
    corners(r,MakeColor(255,255,255,opacity));
}

// Paint each free span independently so one intervening pin cannot erase a whole route.
static void trace_leg(int x1,int y1,int x2,int y2,int head,int alpha,
                      const vrect_t *blocks,int count,vrect_t src,vrect_t page)
{
    bool horizontal=y1==y2;
    int p=horizontal?x1:y1, end=horizontal?x2:y2, fixed=horizontal?y1:x1;
    int tip=p+(end>=p?1:-1)*Q_clip(head,0,abs(end-p));
    int lo=min(p,end), hi=max(p,end);
    while (lo<hi) {
        int first=hi, next=hi;
        for (int i=0;i<count;i++) {
            vrect_t r=blocks[i];
            if ((r.x<=src.x && r.y<=src.y && r.x+r.width>=src.x+src.width && r.y+r.height>=src.y+src.height) ||
                (r.x<=page.x && r.y<=page.y && r.x+r.width>=page.x+page.width && r.y+r.height>=page.y+page.height)) continue;
            int cross=horizontal?r.y:r.x, span=horizontal?r.height:r.width;
            if (fixed<cross-2 || fixed>=cross+span+2) continue;
            int a=(horizontal?r.x:r.y)-2, b=a+(horizontal?r.width:r.height)+4;
            if (b<=lo || a>=first) continue;
            first=max(lo,a); next=b;
        }
        if (first>lo) {
            R_DrawFill32(horizontal?lo:fixed-2,horizontal?fixed-2:lo,horizontal?first-lo:5,horizontal?5:first-lo,MakeColor(0,0,0,alpha/2));
            R_DrawFill32(horizontal?lo:fixed-1,horizontal?fixed-1:lo,horizontal?first-lo:3,horizontal?3:first-lo,accent(alpha*3/4));
            int a=max(lo,tip-10), b=min(first,tip+10);
            if (head>=0 && head<=hi-min(p,end) && b>a)
                R_DrawFill32(horizontal?a:fixed-1,horizontal?fixed-1:a,horizontal?b-a:3,horizontal?3:b-a,MakeColor(255,255,255,alpha));
        }
        lo=next;
    }
}

void UI_TraceDraw(const vrect_t *obstacles,int count)
{
    vrect_t page;
    if (!Menu_PanelRect(uis.activeMenu,&page)) return;
    bool row=false;
    if (trace.row) {
        for (int i=0;i<uis.activeMenu->nitems;i++) if (uis.activeMenu->items[i]==trace.row) {
            if (UI_IsItemSelectable(trace.row) && trace.row->rect.height>0) { page=trace.row->rect; row=true; }
            break;
        }
    }
    vrect_t canvas=UI_MenuBookViewport();
    page.x+=canvas.x; page.y+=canvas.y;
    int elapsed=uis.realtime-trace.start;
    int alpha=min(255,(1500-elapsed)*255/400);
    trace_frame(page,alpha,row);
    int gleam=min(26,page.width);
    if (gleam>0) {
        int travel=max(0,page.width-gleam);
        int x=page.x+Q_rint(travel*min(1.f,elapsed/860.f));
        R_DrawFill32(x,page.y-1,gleam,3,MakeColor(255,255,255,alpha));
    }
    if (row || !trace.source) return;
    vrect_t src=trace.source();
    if (src.width < 2 || src.height < 2) return;
    trace_frame(src,alpha,true);
    int sx=src.x+src.width/2, sy=src.y+src.height/2;
    int ex=Q_clip(sx,page.x,page.x+page.width-1), ey=Q_clip(sy,page.y,page.y+page.height-1);
    if (ex==sx && ey==sy) return;
    bool horizontal=ex!=sx;
    if (horizontal) sx=ex>sx?src.x+src.width:src.x;
    else sy=ey>sy?src.y+src.height:src.y;
    int bx=horizontal?sx:ex, by=horizontal?ey:sy;
    int length=abs(ex-sx)+abs(ey-sy);
    int head=Q_rint(length*(elapsed%740)/740.f);
    trace_leg(sx,sy,bx,by,head,alpha,obstacles,count,src,page);
    trace_leg(bx,by,ex,ey,head-abs(bx-sx)-abs(by-sy),alpha,obstacles,count,src,page);
}

void UI_FavoriteGuides(vrect_t r,const vrect_t *boxes,int count,int skip)
{
    aligned_marks=gap_marks=0;
    if (!guides_enabled->integer) return;
    for (int axis=0;axis<2;axis++) {
        int best=4, guide=0,from=0,to=0;
        int start=axis?r.y:r.x,size=axis?r.height:r.width;
        int cross=axis?r.x:r.y,span=axis?r.width:r.height;
        int near_gap=INT_MAX,far_gap=INT_MAX,near_size=0,far_size=0;
        for (int i=0;i<count;i++) {
            vrect_t s=boxes[i]; if (!s.width || i==skip) continue;
            int p=axis?s.y:s.x,n=axis?s.height:s.width,c=axis?s.x:s.y,m=axis?s.width:s.height;
            for (int edge=0;edge<3;edge++) {
                int mark=p+edge*n/2,delta=abs(start+edge*size/2-mark);
                if (delta<best) { best=delta;guide=mark;from=min(c,cross);to=max(c+m,cross+span); }
            }
            if (c>=cross+span || c+m<=cross) continue;
            if (p+n<=start && start-p-n<near_gap) { near_gap=start-p-n; near_size=n; }
            if (p>=start+size && p-start-size<far_gap) { far_gap=p-start-size; far_size=n; }
        }
        if (best<4) {
            R_DrawFill32(axis?from:guide,axis?guide:from,axis?to-from:1,axis?1:to-from,accent(155));
            aligned_marks++;
        }
        int a1=0,n1=0,a2=0,n2=0;
        if (near_gap!=INT_MAX && far_gap!=INT_MAX && abs(near_gap-far_gap)<=3) {
            a1=start-near_gap; n1=near_gap; a2=start+size; n2=far_gap;
        } else {
            // Extending an existing row or column with a third favorite.
            for (int i=0;i<count;i++) {
                vrect_t s=boxes[i]; if (!s.width || i==skip) continue;
                int p=axis?s.y:s.x,n=axis?s.height:s.width,c=axis?s.x:s.y,m=axis?s.width:s.height;
                if (c>=cross+span || c+m<=cross) continue;
                if (near_size) {
                    int gap=start-near_gap-near_size-(p+n);
                    if (gap>0 && abs(near_gap-gap)<=3) { a1=p+n;n1=gap;a2=start-near_gap;n2=near_gap;break; }
                }
                if (far_size) {
                    int end=start+size+far_gap+far_size, gap=p-end;
                    if (gap>0 && abs(far_gap-gap)<=3) { a1=start+size;n1=far_gap;a2=end;n2=gap;break; }
                }
            }
        }
        if (n1 && n2) {
            int c=cross+span/2;
            for (int j=0;j<2;j++) {
                int a=j?a2:a1, n=j?n2:n1;
                R_DrawFill32(axis?c:a,axis?a:c,axis?1:n,axis?n:1,accent(225));
                R_DrawFill32(axis?c-2:a+n/2,axis?a+n/2:c-2,axis?5:1,axis?1:5,accent(255));
            }
            gap_marks++;
        }
    }
}

void UI_VisualInfo(void)
{
    if (!S_QualificationFixtures() || strcmp(Cmd_Argv(1),"visual")) return;
    Com_Printf("UI_VISUAL mode=%d target=%d split=%.3f held=%d trace=%d guides=%d\n",
               mode,target,split,held,UI_TraceActive(),guides_enabled->integer);
    if (uis.activeMenu) {
        menuCommon_t *item=Menu_ItemAtCursor(uis.activeMenu);
        const cvar_t *cv=item ? UI_ItemBoundCvar(item) : NULL;
        Com_Printf("UI_PICK_FOCUS menu=%s setting=%s\n",UI_GetActiveMenuName(),cv ? cv->name : "-");
    }
    if (mode==WORLD_PICK) {
        for (int id=0;id<AH_PickCount();id++) {
            vrect_t r;
            if (!AH_PickRect(id,width(),height(),&r)) continue;
            hud_link_t link=panel_link(id);
            Com_Printf("UI_PICK_HUD id=%d selected=%d page=%s setting=%s window=%d,%d,%d,%d\n",
                       id,target==PICK_PANEL+id,link.page,link.setting,
                       scr_present.x+Q_rint(r.x/uis.scale),scr_present.y+Q_rint(r.y/uis.scale),
                       Q_rint(r.width/uis.scale),Q_rint(r.height/uis.scale));
        }
    }
    if (mode==WORLD_PICK && target>=PICK_COUNT)
        Com_Printf("UI_PICK_HIT kind=%d group=%s rect=%d,%d,%d,%d\n",target,
                   target==PICK_MODEL?CL_ModelGroup_Name(scene_pick.group):"-",
                   scene_pick.rect.x,scene_pick.rect.y,scene_pick.rect.width,scene_pick.rect.height);
    vrect_t canvas=UI_MenuBookViewport();
    crosshair_sample_t sample; SCR_GetMenuCrosshair(&sample);
    Com_Printf("UI_VISUAL_FRAME origin=%d,%d align=%d gaps=%d saved=%d,%d,%08x current=%d,%d,%08x keydest=%d\n",
               canvas.x,canvas.y,aligned_marks,gap_marks,before.style,before.width,before.color,
               sample.style,sample.width,sample.color,Key_GetDest());
    for (int i=0;i<PICK_COUNT;i++) {
        vrect_t r=pick_area(i);
        Com_Printf("UI_VISUAL_TARGET %s rect=%d,%d,%d,%d\n",targets[i],r.x,r.y,r.width,r.height);
    }
}
