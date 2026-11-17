#include "server.h"
#include "shared/q2px_otx_control.h"
#ifdef _WIN32
#include <windows.h>
#endif

#if USE_CLIENT
bool CL_OTX_HasRemoteServer(void);
void CL_OTX_RemoteCommand(const q2px_otx_request_t *request);
#endif
static const q2px_otx_control_v3_t *control(void)
{
    const q2px_otx_control_v3_t *api;
    if(sv.state!=ss_game || !gex || gex->structsize<offsetof(game_export_ex_t,CanSave) || !gex->GetExtension)
        return NULL;
    api=gex->GetExtension(Q2PX_OTX_CONTROL_V3);
    return api && api->version==3 && api->size>=sizeof(*api) && api->snapshot && api->apply && api->reload && api->session ? api : NULL;
}
bool SV_OTX_Snapshot(q2px_otx_state_t *state)
{
    const q2px_otx_control_v3_t *api=control();
    return api && api->snapshot(state,sizeof(*state)) && state->schema==Q2PX_OTX_SCHEMA;
}
static int save_config(const char *slot,const q2px_otx_config_t *config)
{
    unsigned char bytes[Q2PX_OTX_CONFIG_BYTES];qhandle_t file=0;
    char path[MAX_QPATH],temp[MAX_QPATH],from[MAX_OSPATH],to[MAX_OSPATH];int result;
    /* slot already passed the shared strict identifier parser. All writes are
     * confined to this mod's own session directory, with no cfg execution. */
    if(!Q2PX_OTX_EncodeConfig(config,bytes,sizeof(bytes)))return Q_ERR(EINVAL);
    Q_snprintf(path,sizeof(path),"bots/sessions/%s.otxc",slot);
    Q_snprintf(temp,sizeof(temp),"bots/sessions/%s.tmp",slot);
    if(Q_concat(from,sizeof(from),fs_gamedir,"/",temp)>=sizeof(from) ||
       Q_concat(to,sizeof(to),fs_gamedir,"/",path)>=sizeof(to))return Q_ERR(ENAMETOOLONG);
    result=FS_OpenFile(temp,&file,FS_MODE_WRITE|FS_TYPE_REAL|FS_PATH_GAME);
    if(result<0)return result;
    result=FS_Write(bytes,sizeof(bytes),file);
    if(result==sizeof(bytes))result=FS_Flush(file);else result=Q_ERR(EIO);
    int close_result=FS_CloseFile(file);
    if(result<0)return result;
    if(close_result<0)return close_result;
    /* FS_ReplaceFileEx is client-only in this engine. This bounded server
     * replacement provides the same no-delete operation on both platforms. */
#ifdef _WIN32
    if(!MoveFileExA(from,to,MOVEFILE_REPLACE_EXISTING))return Q_ERR(EIO);
#else
    if(rename(from,to))return Q_ERRNO;
#endif
    return 0;
}
static int load_config(const char *slot,q2px_otx_config_t *config)
{
    unsigned char bytes[Q2PX_OTX_CONFIG_BYTES];qhandle_t file=0;char path[MAX_QPATH];
    int64_t length;int ok=0;
    Q_snprintf(path,sizeof(path),"bots/sessions/%s.otxc",slot);
    length=FS_OpenFile(path,&file,FS_MODE_READ|FS_TYPE_REAL|FS_PATH_GAME);
    if((length==sizeof(bytes) || length==Q2PX_OTX_CONFIG_V2_BYTES || length==Q2PX_OTX_CONFIG_V1_BYTES) && file>0 && FS_Read(bytes,length,file)==length)
        ok=Q2PX_OTX_DecodeConfig(bytes,length,config);
    if(file>0)FS_CloseFile(file);
    return ok ? 0 : length<0 ? (int)length : Q_ERR(EINVAL);
}
void SV_OTX_Command_f(void)
{
    const q2px_otx_control_v3_t *api;
    const char *args[9];q2px_otx_request_t request;q2px_otx_state_t state;
    char reason[256];int argc=Cmd_Argc()-1,result;
    if(Cmd_From()==FROM_STUFFTEXT) { Com_Printf("OpenTDM-X control requires local input or authenticated server administration.\n");return; }
    if(argc==0 || (argc==1 && !strcmp(Cmd_Argv(1),"help"))) { Com_Printf("%s",Q2PX_OTX_Help());return; }
    if(argc>9) { Com_Printf("%s",Q2PX_OTX_Help());return; }
    for(int i=0;i<argc;i++)args[i]=Cmd_Argv(i+1);
    if(!Q2PX_OTX_Parse(argc,args,&request,reason,sizeof(reason))) { Com_Printf("OpenTDM-X: %s\n",reason);return; }
#if USE_CLIENT
    if(Cmd_From()!=FROM_RCON && CL_OTX_HasRemoteServer()) { CL_OTX_RemoteCommand(&request);return; }
#endif
    api=control();
    if(!api || !api->snapshot(&state,sizeof(state)) || state.schema!=Q2PX_OTX_SCHEMA) {
        Com_Printf("OpenTDM-X is not active, or its control API is incompatible. Use the OpenTDM-X local-start menu to start the installed mod.\n");return;
    }
    switch(request.op) {
    case OTX_CMD_START:case OTX_CMD_STOP:case OTX_CMD_PAUSE:case OTX_CMD_RESUME:
        api->session(request.op==OTX_CMD_STOP ? 0 : request.op==OTX_CMD_START ? request.numbers[0] : state.config.session,
                     request.op==OTX_CMD_PAUSE,reason,sizeof(reason));
        Com_Printf("OpenTDM-X: %s\n",reason);return;
    case OTX_CMD_STATUS:
        Com_Printf("OpenTDM-X schema=%u host=%u navigation=%u motion=%u phase=%u pending=%u\n",
            state.schema,state.host_ready,state.nav_ready,state.motion_ready,state.phase,state.has_pending);
        Com_Printf("session=%u paused=%u warmup=%u grace=%u idle=%u match_seconds=%u maps=%s\n",
            state.config.session,state.config.paused,state.config.warmup_seconds,state.config.grace_seconds,
            state.config.idle_seconds,state.config.match_seconds,state.config.maps);
        for(int i=0;i<Q2PX_OTX_BOT_MAX;i++)Com_Printf("bot%d skill=%u seed=%u profile=%s team=%u ready=%u\n",i+1,
            state.config.bots[i].skill,state.config.bots[i].seed,state.config.bots[i].profile,state.active_team[i],state.ready[i]);
        return;
    case OTX_CMD_PROFILES:
        if(state.profile_count>Q2PX_OTX_PROFILE_MAX) { Com_Printf("OpenTDM-X: invalid profile inventory.\n");return; }
        for(unsigned i=0;i<state.profile_count;i++)Com_Printf("OpenTDM-X profile: %s\n",state.profiles[i]);
        return;
    case OTX_CMD_RELOAD:api->reload(reason,sizeof(reason));Com_Printf("OpenTDM-X: %s\n",reason);return;
    case OTX_CMD_SAVE:
        result=save_config(request.text,state.has_pending ? &state.pending : &state.config);
        if(result<0)Com_Printf("OpenTDM-X save failed: %s\n",Q_ErrorString(result));
        else Com_Printf("OpenTDM-X saved bots/sessions/%s.otxc\n",request.text);
        return;
    default:break;
    }
    q2px_otx_config_t config=state.has_pending ? state.pending : state.config;
    if(request.op==OTX_CMD_LOAD) {
        result=load_config(request.text,&config);
        if(result<0) { Com_Printf("OpenTDM-X load failed: %s; active settings retained.\n",Q_ErrorString(result));return; }
    } else if(!Q2PX_OTX_EditConfig(&request,&config)) { Com_Printf("OpenTDM-X rejected the configuration edit.\n");return; }
    api->apply(&config,reason,sizeof(reason));Com_Printf("OpenTDM-X: %s\n",reason);
}
void SV_OTX_Command_c(genctx_t *ctx,int argnum)
{
    static const char *verbs[]={"help","status","profiles","start","stop","pause","resume","bot","timing","maps","save","load","reload"};
    if(argnum==1)for(unsigned i=0;i<q_countof(verbs);i++)Prompt_AddMatch(ctx,verbs[i]);
    if(argnum==2 && (!strcmp(Cmd_Argv(1),"start") || !strcmp(Cmd_Argv(1),"bot"))) {
        for(int i=1;i<=Q2PX_OTX_BOT_MAX;i++)Prompt_AddMatch(ctx,va("%d",i));
    }
}
