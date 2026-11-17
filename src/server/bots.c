#include "server.h"
#include "shared/q2px_bot_host.h"

static client_t *bot_slot(int slot)
{
    if (!svs.initialized || !ge || slot < 0 || slot >= svs.maxclients)
        return NULL;
    client_t *cl = &svs.client_pool[slot];
    return cl->is_bot && cl->state > cs_zombie ? cl : NULL;
}

static void bot_message(client_t *cl, const byte *data, size_t len, bool reliable)
{
    /* No transport, command execution, or unbounded per-bot message queue. */
    (void)cl; (void)data; (void)len; (void)reliable;
}

static bool bot_info_value(const char *s, size_t cap)
{
    if (!s || !*s || strlen(s) >= cap)
        return false;
    for (; *s; s++)
        if ((unsigned char)*s < 32 || *s == '\\' || *s == '"' || *s == ';')
            return false;
    return true;
}

static int bot_create(const char *name, const char *skin)
{
    client_t *cl = NULL, *saved_client = sv_client;
    edict_t *saved_player = sv_player;
    char info[MAX_INFO_STRING * 2] = {0};
    if (sv.state != ss_game || !ge || !bot_info_value(name, MAX_CLIENT_NAME) ||
        !bot_info_value(skin, MAX_QPATH))
        return -1;
    for (int i = 0; i < svs.maxclients_soft; i++)
        if (svs.client_pool[i].state == cs_free) { cl = &svs.client_pool[i]; break; }
    if (!cl)
        return -1;
    memset(cl, 0, sizeof(*cl));
    cl->number = cl->infonum = cl - svs.client_pool;
    cl->edict = EDICT_NUM(cl->number + 1);
    cl->state = cs_connected;
    cl->is_bot = true;
    cl->nodata = true;
    cl->protocol = PROTOCOL_VERSION_DEFAULT;
    SV_InitBotPmove(cl);
    /* The protocol field above is only a transport/status placeholder: this
     * client submits native usercmds and has no legacy client predictor.
     * Honor the server's normal Q2PRO strafe-jump setting, instead of silently
     * imposing the protocol-34 landing pause on every bot at its default 1. */
    cl->pmp.strafehack = sv_strafejump_hack->integer >= 1;
    cl->AddMessage = bot_message;
    cl->command_msec = 1800;
    cl->bot_cmd_frame = -1;
#if USE_FPS
    cl->framediv = 1;
#endif
    List_Init(&cl->entry);
    List_Append(&sv_clientlist, &cl->entry);
    Info_SetValueForKey(info, "name", name);
    Info_SetValueForKey(info, "skin", skin);
    Info_SetValueForKey(info, "spectator", "0");
    Info_SetValueForKey(info, "password", Cvar_VariableString("password"));
    if (g_features->integer & GMF_EXTRA_USERINFO)
        strcpy(info + strlen(info) + 1, "\\ip\\127.0.0.1\\q2px_bot\\1");
    else {
        Info_SetValueForKey(info, "ip", "127.0.0.1");
        Info_SetValueForKey(info, "q2px_bot", "1");
    }
    sv_client = cl;
    sv_player = cl->edict;
    if (!ge->ClientConnect(cl->edict, info)) {
        Com_WPrintf("Bot connection rejected: %s\n", Info_ValueForKey(info, "rejmsg"));
        SV_CleanClient(cl);
        SV_RemoveClient(cl);
        sv_client = saved_client; sv_player = saved_player;
        return -1;
    }
    Q_strlcpy(cl->userinfo, info, sizeof(cl->userinfo));
    SV_UserinfoChanged(cl);
    cl->state = cs_spawned;
    ge->ClientBegin(cl->edict);
    sv_client = saved_client; sv_player = saved_player;
    return cl->state == cs_spawned ? cl->number : -1;
}

static int bot_remove(int slot)
{
    client_t *cl = bot_slot(slot);
    if (!cl) return 0;
    SV_DropClient(cl, NULL);
    return 1;
}

static int bot_is_bot(int slot) { return bot_slot(slot) != NULL; }

static int bot_submit(int slot, const q2px_bot_cmd_t *input)
{
    client_t *cl = bot_slot(slot), *saved_client = sv_client;
    edict_t *saved_player = sv_player;
    usercmd_t cmd = {0};
    if (!cl || !input || cl->state != cs_spawned || sv.state != ss_game ||
        !input->msec || input->msec > BASE_FRAMETIME)
        return 0;
    if (cl->bot_cmd_frame != sv.framenum) {
        cl->bot_cmd_frame = sv.framenum;
        cl->bot_cmd_msec = 0;
    }
    if (cl->bot_cmd_msec + input->msec > SV_FRAMETIME)
        return 0;
    cl->bot_cmd_msec += input->msec;
    cmd.msec = input->msec; cmd.buttons = input->buttons;
    memcpy(cmd.angles, input->angles, sizeof(cmd.angles));
    cmd.forwardmove = input->forwardmove; cmd.sidemove = input->sidemove;
    cmd.upmove = input->upmove; cmd.impulse = input->impulse;
    cmd.lightlevel = input->lightlevel;
    sv_client = cl; sv_player = cl->edict;
    SV_ClientThink(&cmd);
    cl->lastcmd = cmd;
    cl->lastmessage = svs.realtime;
    sv_client = saved_client; sv_player = saved_player;
    return 1;
}

static int bot_rename(int slot,const char *name)
{
    client_t *cl=bot_slot(slot),*saved_client=sv_client;edict_t *saved_player=sv_player;
    if(!cl || !bot_info_value(name,MAX_CLIENT_NAME))return 0;
    if(!strcmp(cl->name,name))return 1;
    if(!Info_SetValueForKey(cl->userinfo,"name",name))return 0;
    sv_client=cl;sv_player=cl->edict;SV_UserinfoChanged(cl);
    sv_client=saved_client;sv_player=saved_player;return 1;
}
const q2px_bot_host_v1_t sv_bot_host_v1 = {
    1, sizeof(q2px_bot_host_v1_t), bot_create, bot_remove, bot_is_bot, bot_submit, bot_rename
};

static int bot_predict(int slot, void *public_pmove)
{
    /* Forecasting is deliberately independent of transport/command budgeting.
     * No temporary sv_client context or live player-state writes are needed. */
    static int budget_frame = -1;
    static unsigned calls[MAX_CLIENTS],total_calls,allowance;
    client_t *cl = bot_slot(slot);
    pmove_old_t *pm = public_pmove;
    if (!cl || !pm || cl->state != cs_spawned || sv.state != ss_game ||
        IS_NEW_GAME_API || pm->s.pm_type != PM_NORMAL || !pm->cmd.msec ||
        pm->cmd.msec > BASE_FRAMETIME || !pm->trace || !pm->pointcontents)
        return 0;
    if (budget_frame != sv.framenum) {
        budget_frame = sv.framenum;memset(calls,0,sizeof(calls));total_calls=0;
        unsigned active=0;
        for(int i=0;i<svs.maxclients;i++) {
            client_t *other=&svs.client_pool[i];
            if(!other->is_bot || other->state!=cs_spawned || !other->edict ||
               !other->edict->inuse || !other->edict->client || other->edict->solid!=SOLID_BBOX)continue;
            gclient_old_t *player=other->edict->client;
            if(player->ps.pmove.pm_type==PM_NORMAL)active++;
        }
        allowance=4096/max(1u,active);
    }
    /* Only live playing bots reserve work. A solo opponent can use the whole
     * pool; spectators/dead bots do not reduce it. Snapshot shares once per
     * frame so order and mid-frame deaths cannot starve the other opponent. */
    if (calls[slot] >= allowance || total_calls >= 4096) return 0;
    calls[slot]++;total_calls++;
    PmoveOld(pm, &cl->pmp);
    return 1;
}

const q2px_bot_pmove_v1_t sv_bot_pmove_v1 = {
    1, sizeof(q2px_bot_pmove_v1_t), bot_predict
};
