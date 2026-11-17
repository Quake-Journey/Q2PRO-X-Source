/* Local adaptive music policy. Never changes gameplay or online preferences. */
#include "client.h"
#include "online_music.h"
#include "health_ambient.h"
#include "health_ambient_math.h"

static cvar_t *master, *singleplayer, *deathmatch_scope, *volume, *transition, *profile;
static cvar_t *boundary[8], *status;
static const char *ids[] = { "critical", "panic", "fear", "tense", "uneasy", "calm", "triumphant", "heroic", "divine" };
static const int defaults[] = {15,30,50,70,100,140,161,201};
static int limits[8], servercount, frame_time, armor_time, power_time;
static int armor, armor_type, power, cells, mode, candidate = -1, selected = -1;
static unsigned candidate_since;
static double score;
static bool inhibit, probed, have_endpoint;
static netadr_t endpoint;

void CL_MirrorPolicySendStatus(const netadr_t *adr);

bool HealthAmbient_Requested(void) { return master && master->integer; }
bool HealthAmbient_InhibitOnline(void) { return inhibit; }

static void ha_clear_observation(void)
{
    armor = armor_type = power = cells = 0;
    armor_time = power_time = -100000;
    frame_time = -1;
    candidate = selected = -1;
}

void HealthAmbient_OnServerStatus(const netadr_t *from, const char *info)
{
    if (!HealthAmbient_Requested() || !have_endpoint || !probed || !from ||
        cls.state < ca_connected || servercount != cl.servercount ||
        !NET_IsEqualAdr(from, &endpoint)) return;
    const char *dm = Info_ValueForKey(info, "deathmatch");
    if (!strcmp(dm, "1")) mode = 2;
    /* Remote DM0 can be co-op. Never guess single-player from player count. */
}

static void ha_limits_changed(cvar_t *unused)
{
    (void)unused;
    int proposed[8];
    for (int i=0;i<8;i++) proposed[i] = boundary[i]->integer;
    if (!HA_ValidLimits(proposed)) {
        Com_WPrintf("Health ambient: thresholds must strictly increase (1..10000).\n");
        for (int i=0;i<8;i++) {
            boundary[i]->changed = NULL;
            Cvar_Set(boundary[i]->name, va("%d", limits[i]));
            boundary[i]->changed = ha_limits_changed;
        }
        return;
    }
    memcpy(limits, proposed, sizeof(limits));
}

static void ha_info(void)
{
    Com_Printf("Health ambient: %s; scope=%d inhibit=%d score=%.2f armor=%d/type%d power=%d cells=%d\n",
               status->string,mode,inhibit,score,armor,armor_type,power,cells);
}

static void ha_reset(void)
{
    Cvar_Set(master->name,"0"); Cvar_Set(singleplayer->name,"1");
    Cvar_Set(deathmatch_scope->name,"1"); Cvar_Set(volume->name,"0.5");
    Cvar_Set(transition->name,"2.5"); Cvar_Set(profile->name,"0");
    for(int i=0;i<8;i++) boundary[i]->changed = NULL;
    for(int i=0;i<8;i++) Cvar_Set(boundary[i]->name, va("%d", defaults[i]));
    for(int i=0;i<8;i++) boundary[i]->changed = ha_limits_changed;
    ha_limits_changed(NULL);
}

void HealthAmbient_Init(void)
{
    int f = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;
    master=Cvar_Get("cl_music_health_ambient","0",f);
    singleplayer=Cvar_Get("cl_music_health_ambient_singleplayer","1",f);
    deathmatch_scope=Cvar_Get("cl_music_health_ambient_deathmatch","1",f);
    volume=Cvar_Get("cl_music_health_ambient_volume","0.5",f);
    transition=Cvar_Get("cl_music_health_ambient_transition","2.5",f);
    profile=Cvar_Get("cl_music_health_ambient_profile","0",f);
    status=Cvar_Get("cl_music_health_ambient_status","off",CVAR_ROM);
    memcpy(limits, defaults,sizeof(limits));
    for(int i=0;i<8;i++) boundary[i]=Cvar_Get(va("cl_music_health_ambient_min_%s",ids[i+1]),va("%d",defaults[i]),f);
    ha_limits_changed(NULL);
    for(int i=0;i<8;i++) boundary[i]->changed=ha_limits_changed;
    Cmd_AddCommand("music_health_ambient_info",ha_info);
    Cmd_AddCommand("music_health_ambient_reset",ha_reset);
    ha_clear_observation();
}

void HealthAmbient_Frame(void)
{
    if (!master) return;
    bool requested=HealthAmbient_Requested() && !OnlineMusic_DemoPlaying();
    const netadr_t *adr=cls.state>ca_disconnected ? &cls.netchan.remote_address : NULL;
    if (cls.state <= ca_disconnected || !adr || !have_endpoint ||
        !NET_IsEqualAdr(adr,&endpoint) || servercount!=cl.servercount) {
        ha_clear_observation(); mode=0; probed=false;
        have_endpoint=adr && cls.state>ca_disconnected;
        if(have_endpoint) endpoint=*adr;
        servercount=cl.servercount;
    }
    if(requested && cls.state==ca_active && adr) {
        if (NET_IsLocalAddress(adr)) {
            mode=Cvar_VariableInteger("deathmatch") ? 2 :
                 Cvar_VariableInteger("coop") ? 0 : 1;
        } else if (!probed) {
            probed=true; CL_MirrorPolicySendStatus(adr);
        }
    }
    inhibit=requested && cls.state>ca_disconnected &&
        ((mode==1 && singleplayer->integer) || (mode==2 && deathmatch_scope->integer));
    int target=-1;
    const char *label=!requested ? "off" : !inhibit ? "outside enabled mode" : "inactive player";
    int h=cl.frame.ps.stats[STAT_HEALTH];
    bool player=inhibit && cls.state==ca_active &&
       !cl.frame.ps.stats[STAT_SPECTATOR] && cl.frame.ps.pmove.pm_type != PM_FREEZE &&
       !cl.frame.ps.stats[STAT_CHASE] && !(cl.frame.ps.stats[STAT_LAYOUTS]&LAYOUTS_INTERMISSION);
    if(player && h>0) {
        if(frame_time!=cl.servertime) {
            if(frame_time>cl.servertime) ha_clear_observation();
            frame_time=cl.servertime;
            int icon=cl.frame.ps.stats[STAT_ARMOR_ICON];
            int count=max(0,cl.frame.ps.stats[STAT_ARMOR]);
            const char *name=(icon>0 && icon<cl.csr.max_images) ? cl.configstrings[cl.csr.images+icon] : "";
            int type=!strcmp(name,"i_jacketarmor")?1:!strcmp(name,"i_combatarmor")?2:!strcmp(name,"i_bodyarmor")?3:0;
            int pt=!strcmp(name,"i_powerscreen")?1:!strcmp(name,"i_powershield")?2:0;
            if(type) { armor_type=type; armor=count; armor_time=frame_time; }
            else if(pt) { power=pt; cells=count; power_time=frame_time; }
            else { armor=armor_type=power=cells=0; }
            if(frame_time-armor_time>2000) armor=armor_type=0;
            if(frame_time-power_time>2000) power=cells=0;
        }
        static const double normal[]={0,.3,.6,.8}, energy[]={0,0,.3,.6};
        double n=HA_Protection(h,armor,normal[armor_type],power,cells);
        double e=HA_Protection(h,armor,energy[armor_type],power,cells);
        score=profile->integer==1?e:profile->integer==2?.75*n+.25*e:n;
        int next=HA_Band(score,limits);
        if(next!=candidate) { candidate=next; candidate_since=cls.realtime; }
        unsigned delay=next==0?0:next<selected?100:300;
        if(selected<0 || cls.realtime-candidate_since>=delay) selected=next;
        target=selected; label="HUD estimate";
    } else if(player && h<=0) {
        /* Death remains an in-game state: keep the critical loop until
         * respawn or leaving the level, with the usual crossfade. */
        ha_clear_observation();score=0;
        candidate=selected=target=0;label="dead";
    } else if (h<=0 || cls.state!=ca_active) ha_clear_observation();
    if(OnlineMusic_ExplicitPlaybackActive() || CL_StartupIntro_IsActive()) {
        target=-1; label="explicit music / intro";
    }
    Cvar_SetByVar(status,va("%s | %.0f | %s",label,score,target>=0?ids[target]:"silent"),FROM_CODE);
    HA_AudioTarget(target,Q_clipf(volume->value,0,1),Q_clipf(transition->value,2,3));
}

void HealthAmbient_Shutdown(void)
{
    HealthAmbient_SoundShutdown();
    Cmd_RemoveCommand("music_health_ambient_info"); Cmd_RemoveCommand("music_health_ambient_reset");
    inhibit=false;
}
