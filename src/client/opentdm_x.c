#include "client.h"
#include "client/opentdm_x.h"
#include "client/q2prox_modscan.h"

bool SV_OTX_Snapshot(q2px_otx_state_t *state);
void CL_OTX_ConsoleActivity(void)
{
    q2px_otx_state_t state;
    if(cls.state==ca_active && !cls.demo.playback && CL_OTX_GetState(&state))
        CL_ClientCommand("otx_activity");
}
bool CL_OTX_HasRemoteServer(void)
{ return cls.state>=ca_connected && cls.netchan.remote_address.type!=NA_LOOPBACK; }
int CL_OTX_GetState(q2px_otx_state_t *out)
{
    q2px_otx_state_t s={0};uint32_t checksum=2166136261u,expected;char canonical[64];
    int base=cl.csr.general+Q2PX_OTX_CS_BASE,n=0;
    if(!CL_OTX_HasRemoteServer() && SV_OTX_Snapshot(out))return 1;
    if(cls.state<ca_active || cls.demo.playback || base<0 || base+Q2PX_OTX_CS_ROWS-1>=cl.csr.end)return 0;
    const char *header=cl.configstrings[base];
    if(sscanf(header,"OTX3 %x %u %u %u %u%n",&expected,&s.host_ready,&s.motion_ready,&s.nav_ready,&s.phase,&n)!=5 || header[n])return 0;
    Q_snprintf(canonical,sizeof(canonical),"OTX3 %08x %u %u %u %u",expected,s.host_ready,s.motion_ready,s.nav_ready,s.phase);
    if(strcmp(header,canonical))return 0;
    for(int i=1;i<Q2PX_OTX_CS_ROWS;i++) {
        const unsigned char *p=(const unsigned char *)cl.configstrings[base+i];
        if(strlen((const char *)p)>=64)return 0;
        do { checksum=(checksum^*p)*16777619u; } while(*p++);
    }
    if(checksum!=expected || s.host_ready!=1 || s.motion_ready>1 || s.nav_ready>1)return 0;
    s.schema=s.config.schema=Q2PX_OTX_SCHEMA;
    const char *row=cl.configstrings[base+1];
    if(sscanf(row,"%u %u %u %u %u %u%n",&s.config.session,&s.config.paused,&s.config.warmup_seconds,
        &s.config.grace_seconds,&s.config.idle_seconds,&s.config.match_seconds,&n)!=6 || row[n])return 0;
    Q_snprintf(canonical,sizeof(canonical),"%u %u %u %u %u %u",s.config.session,s.config.paused,s.config.warmup_seconds,
        s.config.grace_seconds,s.config.idle_seconds,s.config.match_seconds);
    if(strcmp(row,canonical))return 0;
    for(int i=0;i<Q2PX_OTX_BOT_MAX;i++) {
        row=cl.configstrings[base+2+i];
        if(sscanf(row,"%u %u %31s%n",&s.config.bots[i].skill,&s.config.bots[i].seed,s.config.bots[i].profile,&n)!=3 || row[n])return 0;
        Q_snprintf(canonical,sizeof(canonical),"%u %u %s",s.config.bots[i].skill,s.config.bots[i].seed,s.config.bots[i].profile);
        if(strcmp(row,canonical))return 0;
    }
    for(int i=0;i<5;i++) if(Q_strlcat(s.config.maps,cl.configstrings[base+Q2PX_OTX_CS_MAPS+i],sizeof(s.config.maps))>=sizeof(s.config.maps))return 0;
    row=cl.configstrings[base+Q2PX_OTX_CS_PROFILES-1];
    if(sscanf(row,"%u%n",&s.profile_count,&n)!=1 || row[n] || !s.profile_count || s.profile_count>Q2PX_OTX_PROFILE_MAX)return 0;
    Q_snprintf(canonical,sizeof(canonical),"%u",s.profile_count);if(strcmp(row,canonical))return 0;
    for(unsigned i=0;i<s.profile_count;i++) {
        if(Q_strlcpy(s.profiles[i],cl.configstrings[base+Q2PX_OTX_CS_PROFILES+i],sizeof(s.profiles[i]))>=sizeof(s.profiles[i]))return 0;
        q2px_otx_request_t parsed;const char *args[]={"bot","1","100",s.profiles[i],"1"};
        if(!Q2PX_OTX_Parse(5,args,&parsed,NULL,0))return 0;
    }
    row=cl.configstrings[base+Q2PX_OTX_CS_TEAMS];
    if(sscanf(row,"%u %u %u %u %u %u %u %u %u %u %u%n",&s.active_team[0],&s.active_team[1],&s.active_team[2],&s.active_team[3],&s.active_team[4],
        &s.ready[0],&s.ready[1],&s.ready[2],&s.ready[3],&s.ready[4],&s.has_pending,&n)!=11 || row[n])return 0;
    Q_snprintf(canonical,sizeof(canonical),"%u %u %u %u %u %u %u %u %u %u %u",s.active_team[0],s.active_team[1],s.active_team[2],s.active_team[3],s.active_team[4],
        s.ready[0],s.ready[1],s.ready[2],s.ready[3],s.ready[4],s.has_pending);
    if(strcmp(row,canonical) || s.has_pending>1)return 0;
    for(int i=0;i<Q2PX_OTX_BOT_MAX;i++)if(s.active_team[i]>2 || s.ready[i]>1)return 0;
    if(s.has_pending) s.pending=s.config;
    if(!Q2PX_OTX_ValidateConfig(&s.config,NULL,0))return 0;
    *out=s;return 1;
}
void CL_OTX_RemoteCommand(const q2px_otx_request_t *request)
{
    q2px_otx_state_t state;char text[1024];const char *password;
    if(Cmd_From()==FROM_STUFFTEXT || !CL_OTX_GetState(&state)) {
        Com_Printf("OpenTDM-X: active server capabilities are missing, incomplete or incompatible.\n");return;
    }
    if(request->op==OTX_CMD_STATUS || request->op==OTX_CMD_PROFILES) {
        Com_Printf("OpenTDM-X server: schema=%u session=%u phase=%u pending=%u maps=%s\n",state.schema,state.config.session,state.phase,state.has_pending,state.config.maps);
        for(unsigned i=0;i<state.profile_count;i++)Com_Printf("OpenTDM-X profile: %s\n",state.profiles[i]);
        return;
    }
    password=Cvar_VariableString("rcon_password");
    if(!*password) { Com_Printf("OpenTDM-X: server administration requires the server's rcon_password.\n");return; }
    if(!Q2PX_OTX_RequestText(request,text,sizeof(text))) { Com_Printf("OpenTDM-X: invalid control request.\n");return; }
    CL_SendRcon(&cls.netchan.remote_address,password,text);
}
void CL_OTX_StageState(const q2px_otx_state_t *state)
{
    const q2px_otx_config_t *c=state->has_pending ? &state->pending : &state->config;
    Cvar_Set("cl_otx_mode",va("%u",c->session ? c->session : 2));
    Cvar_Set("cl_otx_warmup",va("%u",c->warmup_seconds));Cvar_Set("cl_otx_grace",va("%u",c->grace_seconds));
    Cvar_Set("cl_otx_idle",va("%u",c->idle_seconds));Cvar_Set("cl_otx_match",va("%u",c->match_seconds));Cvar_Set("cl_otx_maps",c->maps);
    for(int i=0;i<Q2PX_OTX_BOT_MAX;i++) {
        Cvar_Set(va("cl_otx_bot%d_skill",i+1),va("%u",c->bots[i].skill));
        Cvar_Set(va("cl_otx_bot%d_seed",i+1),va("%u",c->bots[i].seed));
        Cvar_Set(va("cl_otx_bot%d_profile",i+1),c->bots[i].profile);
    }
}
static int staged_config(q2px_otx_config_t *out,char *reason,size_t size)
{
    q2px_otx_config_t cfg={0};q2px_otx_request_t r;
    cfg.schema=Q2PX_OTX_SCHEMA;cfg.session=2;cfg.warmup_seconds=30;cfg.grace_seconds=60;cfg.match_seconds=600;
    strcpy(cfg.maps,"q2duel5");
    for(int i=0;i<Q2PX_OTX_BOT_MAX;i++)strcpy(cfg.bots[i].profile,"reference");
    const char *start[]={"start",Cvar_VariableString("cl_otx_mode")};
    if(!Q2PX_OTX_Parse(2,start,&r,reason,size)||!Q2PX_OTX_EditConfig(&r,&cfg))return 0;
    for(int i=0;i<Q2PX_OTX_BOT_MAX;i++) {
        char number[8];Q_snprintf(number,sizeof(number),"%d",i+1);
        const char *args[]={"bot",number,Cvar_VariableString(va("cl_otx_bot%d_skill",i+1)),
            Cvar_VariableString(va("cl_otx_bot%d_profile",i+1)),Cvar_VariableString(va("cl_otx_bot%d_seed",i+1))};
        if(!Q2PX_OTX_Parse(5,args,&r,reason,size)||!Q2PX_OTX_EditConfig(&r,&cfg))return 0;
    }
    const char *timing[]={"timing",Cvar_VariableString("cl_otx_warmup"),Cvar_VariableString("cl_otx_grace"),Cvar_VariableString("cl_otx_idle"),Cvar_VariableString("cl_otx_match")};
    if(!Q2PX_OTX_Parse(5,timing,&r,reason,size)||!Q2PX_OTX_EditConfig(&r,&cfg))return 0;
    if(Q_strlcpy(cfg.maps,Cvar_VariableString("cl_otx_maps"),sizeof(cfg.maps))>=sizeof(cfg.maps)) {
        Q_strlcpy(reason,"Map list is too long (maximum 255 characters).",size);return 0;
    }
    if(!Q2PX_OTX_ValidateConfig(&cfg,reason,size))return 0;
    *out=cfg;return 1;
}
static void apply_staged(void)
{
    q2px_otx_request_t request={0};q2px_otx_state_t state;char text[1024],reason[256];
    if(Cmd_From()==FROM_STUFFTEXT)return;
    if(!CL_OTX_GetState(&state)) { Com_Printf("OpenTDM-X: start or join a compatible server before applying settings.\n");return; }
    request.op=OTX_CMD_IMPORT;
    if(!staged_config(&request.config,reason,sizeof(reason))) { Com_Printf("OpenTDM-X: %s\n",reason);return; }
    request.config.paused=state.config.paused;
    if(Q2PX_OTX_RequestText(&request,text,sizeof(text))) { Cbuf_AddText(&cmd_buffer,text);Cbuf_AddText(&cmd_buffer,"\n"); }
}
static void start_local(void)
{
    q2px_otx_request_t request={0};char text[1024],reason[256],map[256];bool found=false;
    if(Cmd_From()==FROM_STUFFTEXT)return;
    CL_ModScan_Refresh(false);
    for(int i=0;i<CL_ModScan_Count();i++) {
        q2x_mod_view_t mod;
        if(CL_ModScan_Get(i,&mod) && !strcmp(mod.folder,"opentdm-x") && mod.kind==Q2X_MOD_NATIVE64)found=true;
    }
    if(!found) { Com_Printf("OpenTDM-X: the native mod is not installed.\n");return; }
    request.op=OTX_CMD_IMPORT;
    if(!staged_config(&request.config,reason,sizeof(reason)) || !Q2PX_OTX_RequestText(&request,text,sizeof(text))) { Com_Printf("OpenTDM-X: %s\n",reason);return; }
    strcpy(map,request.config.maps);char *space=strchr(map,' ');if(space)*space=0;
    /* The explicit local-start action owns switching the mod. All names and
     * numeric fields have already passed the shared schema. No automatic
     * mod switch occurs for an ordinary inactive otx command. */
    Cbuf_AddText(&cmd_buffer,va("forcemenuoff; disconnect; wait; game opentdm-x; wait; set deathmatch 1; set coop 0; set maxclients 8; set otx_session 0; map %s; ",map));
    /* The four-bot import fits one command, but not the setup prefix plus
     * import in va's 1024-byte scratch buffer. Queue them without truncation. */
    Cbuf_AddText(&cmd_buffer,text);Cbuf_AddText(&cmd_buffer,"\n");
}
static void session_file(void)
{
    const char *args[]={!strcmp(Cmd_Argv(0),"otx_save") ? "save" : "load",Cvar_VariableString("cl_otx_slot")};
    q2px_otx_request_t r;char text[1024],reason[256];
    if(Cmd_From()==FROM_STUFFTEXT)return;
    if(!Q2PX_OTX_Parse(2,args,&r,reason,sizeof(reason)) || !Q2PX_OTX_RequestText(&r,text,sizeof(text))) { Com_Printf("OpenTDM-X: invalid session slot name.\n");return; }
    Cbuf_AddText(&cmd_buffer,text);Cbuf_AddText(&cmd_buffer,"\n");
}
static void open_menu(void)
{ if(Cmd_From()!=FROM_STUFFTEXT)Cbuf_InsertText(&cmd_buffer,"pushmenu opentdm_x\n"); }
void CL_OTX_Init(void)
{
    static const struct { const char *name,*value; } vars[]={
        {"cl_otx_mode","2"},{"cl_otx_maps","q2duel5"},{"cl_otx_warmup","30"},{"cl_otx_grace","60"},
        {"cl_otx_idle","120"},{"cl_otx_match","600"},{"cl_otx_slot","duel"},
        {"cl_otx_bot1_skill","100"},{"cl_otx_bot2_skill","75"},{"cl_otx_bot1_seed","1"},{"cl_otx_bot2_seed","2"},
        {"cl_otx_bot1_profile","damiah"},{"cl_otx_bot2_profile","purri"},
        {"cl_otx_bot3_skill","100"},{"cl_otx_bot4_skill","100"},{"cl_otx_bot3_seed","3"},{"cl_otx_bot4_seed","4"},
        {"cl_otx_bot3_profile","david"},{"cl_otx_bot4_profile","syanid"},
        {"cl_otx_bot5_skill","50"},{"cl_otx_bot5_seed","5"},{"cl_otx_bot5_profile","noob"}
    };
    for(unsigned i=0;i<q_countof(vars);i++)Cvar_Get(vars[i].name,vars[i].value,CVAR_ARCHIVE|CVAR_Q2PROXCFG_GLOBAL);
    Cmd_AddCommand("otx_start_local",start_local);Cmd_AddCommand("otx_apply",apply_staged);
    Cmd_AddCommand("otx_save",session_file);Cmd_AddCommand("otx_load",session_file);
    Cmd_AddCommand("otx_menu",open_menu);
}
