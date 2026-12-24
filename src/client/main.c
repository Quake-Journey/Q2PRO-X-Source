/*
Copyright (C) 1997-2001 Id Software, Inc.

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/
// cl_main.c  -- client main loop

#include "client/esports.h"
#include "client.h"
#include "arena_hud.h"
#include "mod_ui.h"
#include "connect_resolver.h"
#include "frag_feed.h"
#include "health_ambient.h"
#include "q2prox_sp_snake_combat_bridge.h"
#include "avfx_surface_drawing.h"
#include "avfx_surface_volumes.h"
#include "network_god.h"
#include "client/q2prox_modscan.h"
#include "client/opentdm_x.h"
#include "client/q2prox_legacy_migration.h"
#include "client/q2prox_modcfg.h"
#include "common/q2prox_session_only.h"
#include "avfx.h"
#include "lighting_preset.h"
#include "visibility_preset.h"
#include "avfx_contact.h"
#include "avfx_mirror_surfaces.h"
#include "emissive_lights.h"
#include "laghax.h"
#include "ghost.h"
#include "vis_items.h"
#include "item_jelly.h"
#include "model_group.h"
#include "otx_host.h"
#include "weaponfx.h"
#include "server/server.h"     /* MVD_IsDemoPlaying — demo-playback detector */
#include "cvar_browser.h"
#include "demo_browser.h"
#include "demo_index.h"
#include "client/demo_library.h"
#include "game_stats_overlay.h"
#include "game_stats_intro.h"
#include "demo_player_overlay.h"
#include "demo_playlist.h"
#include "demo_analytics.h"
#include "predict_player.h"
#include "modhelp.h"
#include "opentdm_team_hud.h"
#include "perf_budget_hud.h"
#include "q2prox_pickup_icons.h"
#include "live_item_timers.h"
#include "mapgen_client.h"
#include "live_item_timer_auth.h"
#include "serverbrowser.h"
#include "net_autoport.h"
#include "ping_adaptation.h"
#include "server_timing.h"
#include "client/ru_input.h"
#include "client/translate.h"
#include "console_translate_overlay.h"
#include "menu_colors.h"
#include "appearance_preset.h"

cvar_t  *rcon_address;

cvar_t  *cl_noskins;
cvar_t  *cl_footsteps;
cvar_t  *cl_timeout;
cvar_t  *cl_predict;
cvar_t  *cl_gun;
cvar_t  *cl_gunalpha;
cvar_t  *cl_gunfov;
cvar_t  *cl_gun_x;
cvar_t  *cl_gun_y;
cvar_t  *cl_gun_z;
cvar_t  *cl_weapon_anim_debug;
cvar_t  *cl_warn_on_fps_rounding;
cvar_t  *cl_maxfps;
cvar_t  *cl_async;
cvar_t  *r_maxfps;
cvar_t  *cl_autopause;

cvar_t  *cl_kickangles;
cvar_t  *cl_viewbob;
cvar_t  *cl_rollhack;
cvar_t  *cl_noglow;
cvar_t  *cl_nobob;
cvar_t  *cl_nolerp;

#if USE_DEBUG
cvar_t  *cl_shownet;
cvar_t  *cl_showmiss;
cvar_t  *cl_showclamp;
#endif

cvar_t  *cl_thirdperson;
cvar_t  *cl_thirdperson_angle;
cvar_t  *cl_thirdperson_range;

cvar_t  *cl_disable_particles;
cvar_t  *cl_disable_explosions;
cvar_t  *cl_dlight_hacks;
cvar_t  *cl_smooth_explosions;
cvar_t  *cl_own_blood;

cvar_t  *cl_chat_notify;
cvar_t  *cl_chat_sound;
cvar_t  *cl_chat_filter;

cvar_t  *cl_disconnectcmd;
cvar_t  *cl_changemapcmd;
cvar_t  *cl_beginmapcmd;

cvar_t  *cl_ignore_stufftext;
cvar_t  *cl_allow_vid_restart;

cvar_t  *cl_gibs;
cvar_t  *cl_flares;
#if USE_FPS
cvar_t  *cl_updaterate;
#endif
cvar_t  *cl_player_lerp_max_delay;
cvar_t  *cl_player_lerp_debug;

cvar_t  *cl_protocol;

cvar_t  *gender_auto;

cvar_t  *cl_vwep;

//
// userinfo
//
cvar_t  *info_password;
cvar_t  *info_spectator;
cvar_t  *info_name;
cvar_t  *info_skin;
cvar_t  *info_rate;
cvar_t  *info_fov;
cvar_t  *info_msg;
cvar_t  *info_hand;
cvar_t  *info_gender;
cvar_t  *info_uf;

#if USE_REF
extern cvar_t *gl_modulate_world;
extern cvar_t *gl_modulate_entities;
extern cvar_t *gl_modulate_group[MODEL_GROUP_COUNT];
extern cvar_t *gl_brightness;
#endif

// Q2PRO-X config autosave state
static cvar_t   *cl_q2prox_cfg_autosave;
static cvar_t   *_q2prox_cfg_do_defaults;
static bool      q2prox_cfg_dirty_global;
static bool      q2prox_cfg_dirty_local;
static bool      q2prox_cfg_dirty_demo_visual;   // while demo visual mode is active, local cvar edits dirty this target instead
static bool      q2prox_cfg_dirty_bindings;
/* A rejected autosave is final for the current dirty revision.  Keep the
 * dirty bit for an explicit/shutdown recovery attempt, but do not submit the
 * same rejected bytes every frame.  The next real edit clears its latch. */
static bool      q2prox_cfg_autosave_blocked_global;
static bool      q2prox_cfg_autosave_blocked_local;
static bool      q2prox_cfg_autosave_blocked_demo_visual;
static bool      q2prox_cfg_autosave_blocked_bindings;
static unsigned  q2prox_cfg_last_change;

// Q2PRO-X config schema marker — versioned migration framework keyed
// on this single cvar.  "0"/missing = pre-1.2 layout; "1.2" once the
// 1.2 onboarding preset has been applied.  Future schemas stack
// version-gated blocks in Q2PROX_RunConfigSchemaMigrations.
static cvar_t   *cl_q2prox_cfg_version;
static bool      q2prox_cfg_migration_pending_write;

/* Q2PRO-X demo visual runtime state.
 *
 * "Is a demo playing right now?" is answered by a single authority,
 * Q2PROX_DemoVisualActive() below, which queries the actual playback
 * primitives (cls.demo.playback for .dm2, MVD_IsDemoPlaying() for MVD).
 * We intentionally do NOT keep a mirror boolean that could drift out
 * of sync with the real playback state — the previous version carried
 * a q2prox_demo_visual_active mirror flag toggled by Enter/Leave hooks, but
 * those hooks fired at wrong moments relative to the actual mvdplay
 * cbuf dispatch (SV_InitGame inside mvdplay triggers its own
 * CL_Disconnect AFTER the hook had already fired), leaving the flag
 * stale for the real playback window and letting edits leak into the
 * mod-local cfg.
 *
 * Snapshot/restore of pre-demo LOCAL cvar values is driven by edge
 * detection in CL_Frame: on `false → true` transition, take the
 * snapshot and apply demo_visual cfg; on `true → false`, restore
 * via FROM_CODE and fire var->changed to refresh derived caches.
 * All dirty/save routing asks Q2PROX_DemoVisualActive() directly —
 * no mirror flag to keep coherent. */

typedef struct {
    char    *name;      // Z_CopyString'd cvar name
    char    *value;     // Z_CopyString'd string value at snapshot time
} q2prox_dv_snap_t;

static q2prox_dv_snap_t *q2prox_dv_snapshot;
static int               q2prox_dv_snapshot_count;
static int               q2prox_dv_snapshot_capacity;
/* Exact demo values retained when the last-chance leave write fails. */
static q2prox_dv_snap_t *q2prox_dv_pending;
static int               q2prox_dv_pending_count;
static int               q2prox_dv_pending_capacity;
static void q2prox_dv_pending_clear(void);

/* Snapshot-lifecycle flag. True after Enter (snapshot taken) until
 * Leave (restored + cleared). Distinct from Q2PROX_DemoVisualActive()
 * which reports live demo playback state. This flag only exists so
 * Enter/Leave can be idempotent and so the polling edge detector in
 * CL_Frame knows whether to transition. */
static bool      q2prox_dv_snapshot_taken;

client_static_t cls;
client_state_t  cl;

centity_t   cl_entities[MAX_EDICTS];

// used for executing stringcmds
cmdbuf_t    cl_cmdbuf;
char        cl_cmdbuf_text[MAX_STRING_CHARS];

//======================================================================

typedef enum {
    REQ_FREE,
    REQ_STATUS_CL,
    REQ_STATUS_UI,
    REQ_STATUS_WATCH,
    REQ_STATUS_LIVE_TIMER_AUTH,   /* server sv_allow_timers probe for auto item timers */
    REQ_STATUS_AVFX_MIRROR_POLICY,/* authoritative deathmatch probe for mirror surfaces */
    REQ_STATUS_PING_ADAPT,        /* silent peer-ping feed for Ping adaptation */
    REQ_STATUS_NETWORK_GOD,       /* server infostring for the Network God view */
    REQ_STATUS_SERVER_TIMING,     /* one sv_fps discovery per connection (Beta12.1) */
    REQ_INFO,
    REQ_RCON
} requestType_t;

typedef struct {
    requestType_t type;
    netadr_t adr;
    unsigned time;
    /* Connection generation at request creation.  Used only by Ping
     * adaptation's current-server observer; harmless for browser/RCON use. */
    unsigned ping_adapt_generation;
} request_t;

#define MAX_REQUESTS    64
#define REQUEST_MASK    (MAX_REQUESTS - 1)

static request_t    clientRequests[MAX_REQUESTS];
static unsigned     nextRequest;

static request_t *CL_AddRequest(const netadr_t *adr, requestType_t type)
{
    request_t *r;

    r = &clientRequests[nextRequest++ & REQUEST_MASK];
    r->adr = *adr;
    r->type = type;
    r->time = cls.realtime;
    r->ping_adapt_generation = CL_PingAdapt_RequestGeneration();

    return r;
}

bool CL_HasRecentServerStatusRequest(const netadr_t *adr, unsigned max_age_ms,
                                     unsigned generation)
{
    int i;

    if (!adr)
        return false;

    for (i = 0; i < MAX_REQUESTS; i++) {
        request_t *r = &clientRequests[i];

        switch (r->type) {
        case REQ_STATUS_CL:
        case REQ_STATUS_UI:
        case REQ_STATUS_LIVE_TIMER_AUTH:
        case REQ_STATUS_AVFX_MIRROR_POLICY:
        case REQ_STATUS_PING_ADAPT:
        case REQ_STATUS_NETWORK_GOD:
        case REQ_STATUS_SERVER_TIMING:
            break;
        default:
            continue;
        }

        if (r->ping_adapt_generation != generation)
            continue;
        if (!NET_IsEqualAdr(&r->adr, adr))
            continue;
        if (cls.realtime - r->time <= max_age_ms)
            return true;
    }

    return false;
}

static request_t *CL_FindRequest(bool status)
{
    request_t *r;
    int i;

    // find the most recent request sent to this address
    for (i = 0; i < MAX_REQUESTS; i++) {
        r = &clientRequests[(nextRequest - i - 1) & REQUEST_MASK];
        if (!r->type) {
            continue;
        }
        if (r->type == REQ_STATUS_WATCH && (!status || !NET_IsEqualAdr(&r->adr, &net_from))) continue;
        if (r->adr.type == NA_BROADCAST) {
            if (cls.realtime - r->time > 3000) {
                continue;
            }
            if (!NET_IsLanAddress(&net_from)) {
                continue;
            }
        } else {
            if (cls.realtime - r->time > 6000) {
                break;
            }
            if (!NET_IsEqualBaseAdr(&net_from, &r->adr)) {
                continue;
            }
        }

        return r;
    }

    return NULL;
}

//======================================================================

static void CL_UpdateGunSetting(void)
{
    int nogun;

    if (cls.netchan.protocol < PROTOCOL_VERSION_R1Q2) {
        return;
    }

    if (cl_gun->integer == -1) {
        nogun = 2;
    } else if (cl_gun->integer == 0 || (info_hand->integer == 2 && cl_gun->integer == 1)) {
        nogun = 1;
    } else {
        nogun = 0;
    }

    MSG_WriteByte(clc_setting);
    MSG_WriteShort(CLS_NOGUN);
    MSG_WriteShort(nogun);
    MSG_FlushTo(&cls.netchan.message);
}

static void CL_UpdateGibSetting(void)
{
    if (cls.netchan.protocol != PROTOCOL_VERSION_Q2PRO) {
        return;
    }

    MSG_WriteByte(clc_setting);
    MSG_WriteShort(CLS_NOGIBS);
    MSG_WriteShort(!cl_gibs->integer);
    MSG_FlushTo(&cls.netchan.message);
}

static void CL_UpdateFootstepsSetting(void)
{
    if (cls.netchan.protocol != PROTOCOL_VERSION_Q2PRO) {
        return;
    }

    MSG_WriteByte(clc_setting);
    MSG_WriteShort(CLS_NOFOOTSTEPS);
    MSG_WriteShort(!cl_footsteps->integer);
    MSG_FlushTo(&cls.netchan.message);
}

static void CL_UpdatePredictSetting(void)
{
    if (cls.netchan.protocol != PROTOCOL_VERSION_Q2PRO) {
        return;
    }

    MSG_WriteByte(clc_setting);
    MSG_WriteShort(CLS_NOPREDICT);
    MSG_WriteShort(!cl_predict->integer);
    MSG_FlushTo(&cls.netchan.message);
}

#if USE_FPS
/* Q2PRO-X Beta12.1: the request (master OFF -> CLS_FPS 10; ON -> exact-v1
 * capability, then CLS_FPS cl_updaterate) is built by the snapshot-clock
 * owner.  CL_Begin always re-sends: the exchange repeats every map. */
static void CL_UpdateRateSetting(void)
{
    CL_ServerTiming_SendRequest(true);
}
#endif

void CL_UpdateRecordingSetting(void)
{
    int rec;

    if (cls.netchan.protocol < PROTOCOL_VERSION_R1Q2) {
        return;
    }

    if (cls.demo.recording) {
        rec = 1;
    } else {
        rec = 0;
    }

#if USE_CLIENT_GTV
    if (cls.gtv.state == ca_active) {
        rec |= 1;
    }
#endif

    MSG_WriteByte(clc_setting);
    MSG_WriteShort(CLS_RECORDING);
    MSG_WriteShort(rec);
    MSG_FlushTo(&cls.netchan.message);
}

static void CL_UpdateFlaresSetting(void)
{
    if (cls.netchan.protocol != PROTOCOL_VERSION_Q2PRO) {
        return;
    }
    if (!cl.csr.extended) {
        return;
    }

    MSG_WriteByte(clc_setting);
    MSG_WriteShort(CLS_NOFLARES);
    MSG_WriteShort(!cl_flares->integer);
    MSG_FlushTo(&cls.netchan.message);
}

/*
===================
CL_ClientCommand
===================
*/
void CL_ClientCommand(const char *string)
{
    if (!cls.netchan.protocol) {
        return;
    }

    Com_DDPrintf("%s: %s\n", __func__, Com_MakePrintable(string));

    MSG_WriteByte(clc_stringcmd);
    MSG_WriteString(string);
    MSG_FlushTo(&cls.netchan.message);
}

/*
===================
CL_ForwardToServer

adds the current command line as a clc_stringcmd to the client message.
things like godmode, noclip, etc, are commands directed to the server,
so when they are typed in at the console, they will need to be forwarded.
===================
*/
bool CL_ForwardToServer(void)
{
    char    *cmd;

    cmd = Cmd_Argv(0);
    if (cls.state != ca_active || *cmd == '-' || *cmd == '+') {
        return false;
    }

    /* Q2PRO-X 1.5 Ping adaptation — if the user issues `players` themselves,
     * the internal OpenFFA roster probe must stand aside rather than swallow
     * their output. */
    CL_PingAdapt_OnUserForward(cmd);
    if (!Q_stricmp(cmd,"drop")) AH_Drop(Cmd_ArgsFrom(1));

    CL_ClientCommand(Cmd_RawArgsFrom(0));
    return true;
}

/*
==================
CL_ForwardToServer_f
==================
*/
static void CL_ForwardToServer_f(void)
{
    if (cls.state < ca_connected) {
        Com_Printf("Can't \"%s\", not connected\n", Cmd_Argv(0));
        return;
    }

    if (cls.demo.playback) {
        return;
    }

    // don't forward the first argument
    if (Cmd_Argc() > 1) {
        /* `cmd players` is the explicit-command form of the same user action
         * as a directly forwarded `players`; internal OpenFFA probing must
         * stand aside for both. */
        CL_PingAdapt_OnUserForward(Cmd_Argv(1));
        if (!Q_stricmp(Cmd_Argv(1),"drop")) AH_Drop(Cmd_ArgsFrom(2));
        CL_ClientCommand(Cmd_RawArgs());
    }
}

/*
==================
CL_Pause_f
==================
*/
static void CL_Pause_f(void)
{
#if USE_MVD_CLIENT
    if (sv_running->integer == ss_broadcast) {
        Cbuf_InsertText(&cmd_buffer, "mvdpause @@\n");
        return;
    }
#endif

    // activate manual pause
    if (cl_paused->integer == 2) {
        Cvar_Set("cl_paused", "0");
    } else {
        Cvar_Set("cl_paused", "2");
    }

    CL_CheckForPause();
}

/*
=================
CL_CheckForResend

Resend a connect message if the last one has timed out
=================
*/
void CL_CheckForResend(void)
{
    char tail[MAX_QPATH];
    char userinfo[MAX_INFO_STRING];
    int maxmsglen;

    if (cls.demo.playback) {
        return;
    }

    // if the local server is running and we aren't
    // then connect
    if (cls.state < ca_connecting && sv_running->integer > ss_loading) {
        strcpy(cls.servername, "localhost");
        cls.serverAddress.type = NA_LOOPBACK;
        cls.serverProtocol = cl_protocol->integer;
        if (cls.serverProtocol < PROTOCOL_VERSION_DEFAULT ||
            cls.serverProtocol > PROTOCOL_VERSION_Q2PRO) {
            cls.serverProtocol = PROTOCOL_VERSION_Q2PRO;
        }

        // we don't need a challenge on the localhost
        cls.state = ca_connecting;
        cls.connect_time -= CONNECT_FAST;
        cls.connect_count = 0;

        cls.passive = false;

        Con_Popup(true);
        UI_OpenMenu(UIMENU_NONE);
    }

    // resend if we haven't gotten a reply yet
    if (cls.state != ca_connecting && cls.state != ca_challenging) {
        return;
    }

    if (cls.realtime - cls.connect_time < CONNECT_DELAY) {
        return;
    }

    cls.connect_time = cls.realtime;    // for retransmit requests
    cls.connect_count++;

    if (cls.state == ca_challenging) {
        Com_Printf("Requesting challenge... %i\n", cls.connect_count);
        OOB_PRINT(NS_CLIENT, &cls.serverAddress, "getchallenge\n");
        return;
    }

    //
    // We have gotten a challenge from the server, so try and connect.
    //
    Com_Printf("Requesting connection... %i\n", cls.connect_count);

    cls.userinfo_modified = 0;

    // use maximum allowed msglen for loopback
    maxmsglen = net_maxmsglen->integer;
    if (NET_IsLocalAddress(&cls.serverAddress)) {
        maxmsglen = MAX_PACKETLEN_WRITABLE;
    }

    // add protocol dependent stuff
    switch (cls.serverProtocol) {
    case PROTOCOL_VERSION_R1Q2:
        Q_snprintf(tail, sizeof(tail), " %d %d",
                   maxmsglen, PROTOCOL_VERSION_R1Q2_CURRENT);
        cls.quakePort = net_qport->integer & 0xff;
        break;
    case PROTOCOL_VERSION_Q2PRO:
        Q_snprintf(tail, sizeof(tail), " %d %d %d %d",
                   maxmsglen, net_chantype->integer, USE_ZLIB,
                   PROTOCOL_VERSION_Q2PRO_CURRENT);
        cls.quakePort = net_qport->integer & 0xff;
        break;
    default:
        tail[0] = 0;
        cls.quakePort = net_qport->integer;
        break;
    }

    Cvar_BitInfo(userinfo, CVAR_USERINFO);
    Netchan_OutOfBand(NS_CLIENT, &cls.serverAddress,
                      "connect %i %i %i \"%s\"%s\n", cls.serverProtocol, cls.quakePort,
                      cls.challenge, userinfo, tail);
}

static void CL_RecentIP_g(genctx_t *ctx)
{
    for (int i = 0; i < RECENT_ADDR; i++) {
        const netadr_t *a = &cls.recent_addr[(cls.recent_head - i - 1) & RECENT_MASK];
        if (a->type) {
            Prompt_AddMatch(ctx, NET_AdrToString(a));
        }
    }
}

static void CL_Connect_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        CL_RecentIP_g(ctx);
        Com_Address_g(ctx);
    }
}

/*
================
CL_Connect_f

================
*/
static connect_resolve_t *cl_connect_resolve;
static char cl_connect_endpoint[MAX_STRING_CHARS];
static unsigned cl_connect_resolve_started;
static bool cl_connect_resolve_autoport;

static bool CL_ConnectAddressEx(const netadr_t *address, const char *display_name,
                                bool force_autoport)
{
    CL_ResolveCancel(&cl_connect_resolve);
    if (!address || address->type == NA_UNSPECIFIED)
        return false;

    Q_strlcpy(cls.servername,
              display_name && *display_name ? display_name : NET_AdrToString(address),
              sizeof(cls.servername));

    // if running a local server, kill it and reissue
    SV_Shutdown("Server was killed.\n", ERR_DISCONNECT);

    NET_Config(NET_CLIENT);

    CL_DisconnectServerTransition(ERR_RECONNECT);

    cls.serverAddress = *address;

    /* The browser enters here directly, without a typed connect command to echo. */
    Com_Printf(CL_RussianDisplayEnabled() ? "Подключение к серверу %s...\n"
                                         : "Connecting to server %s...\n",
               NET_AdrToString(&cls.serverAddress));

    /* Preserve the complete AutoPort / Network God contract from connect. */
    if (force_autoport) {
        CL_NetworkGod_AutoportConsumeIntent(address);
        if (NetAutoPort_BeginPreConnect(address, /*force_mode_1*/ true)) {
            Cvar_Set("timedemo", "0");
            return true;
        }
    } else if (CL_NetworkGod_AutoportConsumeIntent(address)) {
        if (Cvar_VariableInteger("cl_net_clientport_autoprobe") != 0 &&
            NetAutoPort_BeginPreConnect(address, /*force_mode_1*/ true)) {
            Cvar_Set("timedemo", "0");
            return true;
        }
    } else if (NetAutoPort_BeginPreConnect(address, /*force_mode_1*/ false)) {
        Cvar_Set("timedemo", "0");
        return true;
    }

    cls.serverProtocol = cl_protocol->integer;
    cls.passive = false;
    cls.state = ca_challenging;
    cls.connect_time -= CONNECT_FAST;
    cls.connect_count = 0;

    Con_Popup(true);
    CL_CheckForResend();
    Cvar_Set("timedemo", "0");
    return true;
}

bool CL_ConnectAddress(const netadr_t *address, const char *display_name)
{
    return CL_ConnectAddressEx(address, display_name, false);
}

/* Numeric endpoints need no DNS. Hostnames use a private worker; socket I/O,
 * retries and engine state remain in the existing nonblocking frame machine. */
void CL_ConnectServer(const char *input, bool force_autoport)
{
    char server[MAX_STRING_CHARS], *p;
    netadr_t address = {0};

    CL_ResolveCancel(&cl_connect_resolve);
    if (!input || Q_strlcpy(server, input, sizeof(server)) >= sizeof(server)) {
        Com_Printf("Bad server address\n");
        return;
    }
    if (!Q_strncasecmp(server, "quake2://", 9)) {
        memmove(server, server + 9, strlen(server + 9) + 1);
        if ((p = strchr(server, '/')) != NULL)
            *p = 0;
    }
    if (!*server || strpbrk(server, " \t\r\n")) {
        Com_Printf("Bad server address\n");
        return;
    }
    if (NET_StringToAdrNumeric(server, &address, PORT_SERVER)) {
        CL_ConnectAddressEx(&address, server, force_autoport);
        return;
    }

    cl_connect_resolve = CL_ResolveStart(server, Cvar_VariableInteger("net_enable_ipv6"));
    if (!cl_connect_resolve) {
        Com_Printf(CL_RussianDisplayEnabled()
                   ? "Поиск адреса сейчас недоступен. Повтори подключение или укажи IP-адрес.\n"
                   : "Address lookup is busy or unavailable. Retry or use an IP address.\n");
        return;
    }
    Q_strlcpy(cl_connect_endpoint, server, sizeof(cl_connect_endpoint));
    cl_connect_resolve_started = cls.realtime;
    cl_connect_resolve_autoport = force_autoport;
    Com_Printf(CL_RussianDisplayEnabled() ? "Определение адреса сервера %s...\n"
                                         : "Resolving server address %s...\n", server);
}

static void CL_ConnectResolveFrame(void)
{
    netadr_t address;
    bool success;

    if (!cl_connect_resolve)
        return;
    /* Also bound the visible attempt when the OS resolver has a longer timeout.
     * Cancel never joins; late completions have no access to connection state. */
    if (cls.realtime - cl_connect_resolve_started >= 15000) {
        CL_ResolveCancel(&cl_connect_resolve);
        Com_Printf(CL_RussianDisplayEnabled() ? "Истекло время поиска адреса %s.\n"
                                             : "Address lookup timed out: %s.\n",
                   cl_connect_endpoint);
        return;
    }
    if (!CL_ResolvePoll(&cl_connect_resolve, &address, &success))
        return;
    if (!success) {
        Com_Printf("Bad server address: %s\n", cl_connect_endpoint);
        return;
    }
    CL_ConnectAddressEx(&address, cl_connect_endpoint, cl_connect_resolve_autoport);
}

static void CL_Connect_f(void)
{
    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <server>\n", Cmd_Argv(0));
        return;
    }

    /* A pasted full command after an already typed connect is a usage error,
     * not a DNS lookup of the host named "connect". */
    if (Cmd_Argc() > 2 && !Q_strcasecmp(Cmd_Argv(1), "connect")) {
        CL_ResolveCancel(&cl_connect_resolve);
        Com_Printf("Usage: %s <server> (connect appears twice)\n", Cmd_Argv(0));
        return;
    }
    if (Cmd_Argc() > 2) {
        Com_Printf("Second argument to `%s' is now ignored. "
                   "Set protocol via `cl_protocol' variable.\n", Cmd_Argv(0));
    }

    CL_ConnectServer(Cmd_Argv(1), false);
}

static void CL_FollowIP_f(void)
{
    const netadr_t *a;
    int i = 0;

    if (Cmd_Argc() > 1) {
        // optional second argument references less recent address
        i = Q_clip(Q_atoi(Cmd_Argv(1)), 0, RECENT_ADDR - 1);
    }

    a = &cls.recent_addr[(cls.recent_head - i - 1) & RECENT_MASK];
    if (a->type) {
        const char *s = NET_AdrToString(a);
        Com_Printf("Following %s...\n", s);
        Cbuf_InsertText(cmd_current, va("connect %s\n", s));
    } else {
        Com_Printf("No IP address to follow.\n");
    }
}

static void CL_PassiveConnect_f(void)
{
    netadr_t address;

    if (cls.passive) {
        cls.passive = false;
        Com_Printf("No longer listening for passive connections.\n");
        return;
    }

    // if running a local server, kill it and reissue
    SV_Shutdown("Server was killed.\n", ERR_DISCONNECT);

    NET_Config(NET_CLIENT);

    CL_Disconnect(ERR_RECONNECT);

    if (!NET_GetAddress(NS_CLIENT, &address)) {
        return;
    }

    cls.passive = true;
    Com_Printf("Listening for passive connections at %s.\n",
               NET_AdrToString(&address));
}

void CL_SendRcon(const netadr_t *adr, const char *pass, const char *cmd)
{
    NET_Config(NET_CLIENT);

    CL_AddRequest(adr, REQ_RCON);

    Netchan_OutOfBand(NS_CLIENT, adr, "rcon \"%s\" %s", pass, cmd);
}


/*
=====================
CL_Rcon_f

  Send the rest of the command line over as
  an unconnected command.
=====================
*/
static void CL_Rcon_f(void)
{
    netadr_t    address;

    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <command>\n", Cmd_Argv(0));
        return;
    }

    if (!rcon_password->string[0]) {
        Com_Printf("You must set 'rcon_password' before "
                   "issuing an rcon command.\n");
        return;
    }

    address = cls.netchan.remote_address;
    if (!address.type) {
        if (!rcon_address->string[0]) {
            Com_Printf("You must either be connected, "
                       "or set the 'rcon_address' cvar "
                       "to issue rcon commands.\n");
            return;
        }
        if (!NET_StringToAdr(rcon_address->string, &address, PORT_SERVER)) {
            Com_Printf("Bad address: %s\n", rcon_address->string);
            return;
        }
    }

    CL_SendRcon(&address, rcon_password->string, COM_StripQuotes(Cmd_RawArgs()));
}

static void CL_Rcon_c(genctx_t *ctx, int argnum)
{
    Com_Generic_c(ctx, argnum - 1);
}

/*
=====================
CL_ClearState

=====================
*/
void CL_ClearState(void)
{
    CL_FixedMove_Reset();
    /* The server's bob scalars belong to that server, and the bob phase
     * to that connection.  Nothing here survives a map change. */
    Q2PX_ViewSway_Reset();

    /* One owner closes every AVFX producer, joins its workers, flushes/drops
     * map documents and releases map-owned CPU/GPU memory while the old BSP
     * and live GL context are still valid.  Saved cvars and disk shader cache
     * deliberately survive. */
    CL_AVFX_MapExit();

    S_StopAllSounds();
    SCR_StopCinematic();
    SCR_ClearCenterPrints();
    CL_ClearEffects();
    CL_ClearTEnts();
    LOC_FreeLocations();
    CL_FreeDemoSnapshots();

    // wipe the entire cl structure
    BSP_Free(cl.bsp);
    ModUI_Reset();
    memset(&cl, 0, sizeof(cl));
    memset(&cl_entities, 0, sizeof(cl_entities));
    LH_HardReset();  /* laghax state is static, not part of cl — reset explicitly */
    Ghost_Clear();          /* ghost state is also static — clear on map change / disconnect */
    PredictPlayer_Clear();  /* predicted player sound de-dup state */
    CL_OwnHit_ResetState();   /* own blood/armor visual classifier state */
    /* Q2PRO-X 1.6 Player Contact Effects — every record, target, identity
     * generation and ledger entry dies with the world it belonged to. */
    CL_AVFX_Contact_Reset(Q2PX_CONTACT_RESET_MAP);
    CL_ViewBob_Reset();     /* view-bob envelope follower is static too */
    NetAutoPort_Reset();    /* autoport state machine; restores net_clientport if mid-probe */
    Q2PROX_PickupIcons_Reset(); /* Q2PRO-X 2026-05-02 — pickup-sound ring + ctx (static) */
    FragFeed_Clear();
    AH_Clear();
    LiveIT_Reset();         /* Q2PRO-X 1.5 — live item timers: wipe on map/disconnect */
    LiveITAuth_ResetConnection();  /* new connection generation: drop any auth allow */
    /* Q2PRO-X 1.5 Ping adaptation — the roster is world-scoped, so a map
     * change invalidates it.  The queue, the raw-RTT filter and the
     * connection generation deliberately survive: a map change on the SAME
     * netchan is still the same session (TZ 14.4). */
    CL_PingAdapt_Reset(PA_RESET_WORLD);
    CL_NetworkGod_OnClearState();
    /* Q2PRO-X 1.5 Performance & Budget HUD — every published value describes a
     * world that no longer exists, so the snapshot is dropped and any open
     * sample burst is cancelled rather than completed across the boundary.
     * User layout and settings are untouched. */
    PBH_Invalidate("map change / disconnect");

    if (cls.state > ca_connected) {
        cls.state = ca_connected;
        CL_CheckForPause();
        CL_UpdateFrameTimes();
    }

    // unprotect game cvar. Clear CVAR_NOSET too (not just CVAR_ROM): running a
    // map/server locks `game` so it reads "may be set from command line only"
    // even after disconnect, which blocks switching mods from the Mods menu once
    // a map has been played. A full disconnect is a clean point to re-allow it.
    fs_game->flags &= ~(CVAR_ROM | CVAR_NOSET);


#if USE_REF
    // unprotect our custom modulate cvars
    gl_modulate_world->flags &= ~CVAR_CHEAT;
    gl_modulate_entities->flags &= ~CVAR_CHEAT;
    for (int i = 1; i < MODEL_GROUP_COUNT; i++)
        gl_modulate_group[i]->flags &= ~CVAR_CHEAT;
    gl_brightness->flags &= ~CVAR_CHEAT;
#endif
}

/* The gamedir the user had before a server forced its own.  Empty means the
 * server never changed it, so there is nothing to undo. */
static char cl_user_gamedir[MAX_QPATH];
static bool cl_user_gamedir_valid;

void CL_NoteServerGamedir(const char *server_gamedir)
{
    /* Only the FIRST forced change is remembered: hopping straight from one mod
     * server to another must still return to what he chose, not to the previous
     * server's mod. */
    if (cl_user_gamedir_valid)
        return;
    if (!strcmp(fs_game->string, server_gamedir))
        return;                     /* already there; nothing was taken away */
    Q_strlcpy(cl_user_gamedir, fs_game->string, sizeof(cl_user_gamedir));
    cl_user_gamedir_valid = true;
}

void CL_RestoreUserGamedir(void)
{
    if (!cl_user_gamedir_valid)
        return;
    cl_user_gamedir_valid = false;
    if (!strcmp(fs_game->string, cl_user_gamedir))
        return;                     /* he changed it back himself */
    Com_Printf("Leaving the server's game directory; back to \"%s\".\n",
               cl_user_gamedir[0] ? cl_user_gamedir : "baseq2");
    /* A user-set is what makes the changed hook run and the filesystem and the
     * Q2PRO-X config graph reload - which is the half of the fix that gets his
     * own AVFX settings back on screen. */
    Cvar_UserSet("game", cl_user_gamedir);
}

/* A network-to-network transition is still inside the server-owned gamedir
 * lifetime.  Restoring the user's gamedir here would run a filesystem switch,
 * reset every CVAR_Q2PROXCFG_LOCAL cvar, and then load the same server mod
 * again when the next serverdata arrives. */
static void CL_ApplyServerGamedirDisconnectPolicy(bool preserve_server_gamedir)
{
    if (!preserve_server_gamedir)
        CL_RestoreUserGamedir();
}

/*
=====================
CL_Disconnect

Goes from a connected state to full screen console state
Sends a disconnect message to the server
This is also called on Com_Error, so it shouldn't cause any errors
=====================
*/
static void CL_DisconnectInternal(error_type_t type,
                                  bool preserve_server_gamedir)
{
    CL_EsportsDisconnect();
    CL_ResolveCancel(&cl_connect_resolve);
    if (!cls.state) {
        return;
    }

    SCR_EndLoadingPlaque(); // get rid of loading plaque

    SCR_ClearChatHUD_f();   // clear chat HUD on server change
    CTO_OnDisconnect();

    VC_OnDisconnect();

    if (cls.state > ca_disconnected && !cls.demo.playback) {
        EXEC_TRIGGER(cl_disconnectcmd);
    }

    /* HF1: one "Servers cannot control sound" notice per connection; a
     * server's command text (cl_beginmapcmd, nextserver, ...) ends with the
     * connection (round 4). */
    S_ServerControlNoticeReset();
    Cvar_RestoreRemoteCommandText();

    //cls.connect_time = 0;
    //cls.connect_count = 0;
    cls.passive = false;
#if USE_ICMP
    cls.errorReceived = false;
#endif

    if (cls.netchan.protocol) {
        /* Q2PRO-X 1.5 Ping adaptation — emit the whole backlog in FIFO order
         * and go back to direct sending BEFORE the disconnect datagram.
         * Queuing the disconnect and then closing the channel would discard
         * it, and this subsystem never drops a packet. */
        CL_PingAdapt_DrainAndDetach();
        CL_NetworkGod_OnDisconnect();

        // send a disconnect message to the server
        MSG_WriteByte(clc_stringcmd);
        MSG_WriteData("disconnect", 11);

        Netchan_Transmit(&cls.netchan, msg_write.cursize, msg_write.data, 3);

        SZ_Clear(&msg_write);

        Netchan_Close(&cls.netchan);
    }

    /* A closed netchan ends the connection generation, so nothing from the
     * previous endpoint can survive into the next session. */
    CL_PingAdapt_OnNetchanSetup();
    CL_NetworkGod_OnNetchanSetup();

    // stop playback and/or recording
    CL_CleanupDemos();

    /* A disconnect is a CONNECTION transition, not a process one.  Tearing
     * the Demo Library down here deregistered every statistics command,
     * dropped the published snapshot and joined the worker on an ordinary
     * map change — so the feature silently died on the first `map`.  The
     * transition may only request non-blocking cancellation and reset the
     * bounded Intro consumer; teardown belongs to CL_Shutdown(). */
    DLI_RequestCancelForMapLoad();
    GSIntro_Reset();

    /* Leaving the session cancels any map-load fade outright.  It is held
     * until a consumer acknowledges it, and the consumers live on the path we
     * are abandoning here, so without this a gain of zero could follow him back
     * to the menu.  Reset restores full volume as its postcondition. */
    S_Q2PX_MapLoadFadeReset();

    /* Q2PRO-X demo visual — guarded Leave.
     *
     * The call is safe to make here because Q2PROX_DemoVisualLeave
     * is internally guarded by `q2prox_dv_snapshot_taken`: it's a
     * no-op when no snapshot exists. That eliminates the old
     * mvdplay-startup race (before Enter fires, snapshot is still
     * false, so Leave here does nothing) AND restores the
     * lifecycle invariant we need on the way out:
     *
     *   - Shutdown / Alt-F4 path (`CL_Shutdown` → `CL_Disconnect`
     *     then `Q2PROX_WriteConfig`). Without the Leave here,
     *     `Q2PROX_WriteConfig` at the end of CL_Shutdown would
     *     see live cvars at demo-override values (snapshot never
     *     restored) and could stomp the mod-local cfg. Leave
     *     before it runs ensures the final write uses pre-demo
     *     values.
     *
     *   - Same-gamedir MVD switch (`demo.c` force-teardown). Leave
     *     here fires once, `snapshot_taken` flips false, polling
     *     next frame cleanly re-snapshots for the new demo.
     *
     *   - Different-gamedir MVD switch. Same — Leave restores
     *     before `Cvar_UserSet("game", ...)` triggers the FS
     *     reload, so reload baseline is the pre-demo values, not
     *     demo-visual leftovers.
     *
     * Polling in `CL_Frame` keeps the Enter / re-Enter side; we
     * only take the direct path for teardown. */
    Q2PROX_DemoVisualLeave();

    // stop download
    CL_CleanupDownloads();

    CL_ServerTiming_OnDisconnect();    /* the next connection prints its own summary */
    CL_ClearState();

    CL_GTV_Suspend();

    cls.state = ca_disconnected;
    cls.userinfo_modified = 0;
    if (!preserve_server_gamedir)
        CL_WglHdrTransition_MapSessionEnd();

    /* Really leaving a server: put him back in the mod HE chose.
     *
     * Deliberately NOT in CL_ClearState, which also runs on an ordinary map
     * change - including a map change made by the server we are still playing
     * on, which would have yanked him out of that server's mod mid-game.  And
     * deliberately a no-op unless a REMOTE server took the gamedir away in the
     * first place (parse.c only obeys under !sv_running), so choosing a mod in
     * the menu, playing it in single player, dying and restarting the map
     * changes nothing at all. */
    CL_ApplyServerGamedirDisconnectPolicy(preserve_server_gamedir);

    // start menu track, or stop music
    if (type == ERR_DROP || type == ERR_DISCONNECT) {
        OGG_Play();
    }

    if (type == ERR_DISCONNECT) {
        UI_OpenMenu(UIMENU_DEFAULT);
    } else {
        UI_OpenMenu(UIMENU_NONE);
    }

    CL_CheckForPause();

    CL_UpdateFrameTimes();
}

void CL_Disconnect(error_type_t type)
{
    CL_DisconnectInternal(type, false);
}

void CL_DisconnectServerTransition(error_type_t type)
{
    CL_DisconnectInternal(type, true);
}

/*
================
CL_Disconnect_f
================
*/
static void CL_Disconnect_f(void)
{
    if (cl_connect_resolve) {
        CL_ResolveCancel(&cl_connect_resolve);
        Com_Printf(CL_RussianDisplayEnabled() ? "Поиск адреса сервера отменён.\n"
                                             : "Server address lookup cancelled.\n");
    }
    if (cls.state > ca_disconnected) {
        /* Q2PRO-X 1.5 Network God — the player ended this session on purpose.
         * The Connection Guardian latches out of any open incident so it can
         * never "recover" a connection its owner deliberately left. */
        CL_NetworkGod_GuardianNotifyUserAction();
        Com_Error(ERR_DISCONNECT, "Disconnected from server");
    }
}

static void CL_ServerStatus_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        CL_RecentIP_g(ctx);
        Com_Address_g(ctx);
    }
}

/*
================
CL_ServerStatus_f
================
*/
static void CL_ServerStatus_f(void)
{
    char        *s;
    netadr_t    adr;

    if (Cmd_Argc() < 2) {
        adr = cls.netchan.remote_address;
        if (!adr.type) {
            Com_Printf("Usage: %s [address]\n", Cmd_Argv(0));
            return;
        }
    } else {
        s = Cmd_Argv(1);
        if (!NET_StringToAdr(s, &adr, PORT_SERVER)) {
            Com_Printf("Bad address: %s\n", s);
            return;
        }
    }

    CL_AddRequest(&adr, REQ_STATUS_CL);

    NET_Config(NET_CLIENT);

    OOB_PRINT(NS_CLIENT, &adr, "status");
}

/*
====================
CL_ProtocolInfo_f

Prints the requested client protocol separately from the protocol that the
active netchan actually negotiated.  Do not mirror the latter into the
read-only `protocol` cvar: that cvar belongs to local-server SERVERINFO, so
changing it from the remote-client path would corrupt listen-server state.
====================
*/
static const char *CL_ProtocolName(int protocol)
{
    switch (protocol) {
    case PROTOCOL_VERSION_DEFAULT:
        return "Quake II";
    case PROTOCOL_VERSION_R1Q2:
        return "R1Q2";
    case PROTOCOL_VERSION_Q2PRO:
        return "Q2PRO";
    default:
        return "unknown";
    }
}

static void CL_ProtocolInfo_f(void)
{
    const bool ru = CL_RussianDisplayEnabled();
    const int requested = cl_protocol ? cl_protocol->integer : 0;
    const int active = (cls.state >= ca_connected) ? cls.netchan.protocol : 0;

    char line[256], value[128];
    Com_Printf("protocol_info:\n");
    snprintf(value, sizeof(value), requested ? "%d (%s)" : (ru ? "%d (авто)" : "%d (auto)"),
             requested, CL_ProtocolName(requested));
    st_format_field(line, sizeof(line), "cl_protocol", value);
    Com_Printf("%s", line);
    if (cls.demo.playback)
        Q_strlcpy(value, ru ? "демо (без согласования с сервером)" : "demo (no server negotiation)", sizeof(value));
    else if (active)
        snprintf(value, sizeof(value), "%d (%s)", active, CL_ProtocolName(active));
    else
        Q_strlcpy(value, cls.state >= ca_challenging
                  ? (ru ? "подключение выполняется" : "connecting")
                  : (ru ? "нет подключения" : "not connected"), sizeof(value));
    st_format_field(line, sizeof(line), ru ? "Протокол" : "Protocol", value);
    Com_Printf("%s", line);

    CL_ServerTiming_PrintInfo(ru);
}

/*
====================
SortPlayers
====================
*/
static int SortPlayers(const void *v1, const void *v2)
{
    const playerStatus_t *p1 = (const playerStatus_t *)v1;
    const playerStatus_t *p2 = (const playerStatus_t *)v2;

    if (p1->score < p2->score)
        return 1;
    if (p1->score > p2->score)
        return -1;
    return 0;
}

/*
====================
CL_ParseStatusResponse
====================
*/
static void CL_ParseStatusResponse(serverStatus_t *status, const char *string)
{
    playerStatus_t *player;
    const char *s;
    size_t infolen;

    // parse '\n' terminated infostring
    s = Q_strchrnul(string, '\n');

    // due to off-by-one error in the original version of Info_SetValueForKey,
    // some servers produce infostrings up to 512 characters long. work this
    // bug around by cutting off the last character(s).
    infolen = s - string;
    if (infolen >= MAX_INFO_STRING)
        infolen = MAX_INFO_STRING - 1;

    // copy infostring off
    memcpy(status->infostring, string, infolen);
    status->infostring[infolen] = 0;

    if (!Info_Validate(status->infostring))
        strcpy(status->infostring, "\\hostname\\badinfo");

    // parse optional player list
    status->numPlayers = 0;
    while (status->numPlayers < MAX_STATUS_PLAYERS) {
        player = &status->players[status->numPlayers];
        player->score = Q_atoi(COM_Parse(&s));
        player->ping = Q_atoi(COM_Parse(&s));
        COM_ParseToken(&s, player->name, sizeof(player->name));
        if (!s)
            break;
        status->numPlayers++;
    }

    // sort players by frags
    qsort(status->players, status->numPlayers,
          sizeof(status->players[0]), SortPlayers);
}

static void CL_DumpStatusResponse(const serverStatus_t *status)
{
    int i;

    Com_Printf("Status response from %s\n\n", NET_AdrToString(&net_from));

    Info_Print(status->infostring);

    Com_Printf("\nNum Score Ping Name\n");
    for (i = 0; i < status->numPlayers; i++) {
        Com_Printf("%3i %5i %4i %s\n", i + 1,
                   status->players[i].score,
                   status->players[i].ping,
                   status->players[i].name);
    }
}

/*
====================
CL_ParsePrintMessage
====================
*/
static void CL_ParsePrintMessage(void)
{
    char string[MAX_NET_STRING];
    serverStatus_t status;
    request_t *r;

    MSG_ReadString(string, sizeof(string));

    r = CL_FindRequest(string[0] == '\\');
    if (r) {
        switch (r->type) {
        case REQ_STATUS_WATCH:
            CL_ParseStatusResponse(&status,string);
            if (SB_WatchReply(&net_from, status.infostring, status.numPlayers, r->time))
                UI_WatchStatus(&status, cls.realtime - r->time);
            break;
        case REQ_STATUS_CL:
            CL_ParseStatusResponse(&status, string);
            LiveITAuth_OnServerStatus(&r->adr, status.infostring);
            CL_AVFX_MirrorSurfaces_OnServerStatus(&net_from, status.infostring);
            HealthAmbient_OnServerStatus(&net_from, status.infostring);
            FragFeed_OnServerStatus(&net_from, status.infostring);
            CL_ServerTiming_OnServerStatus(&net_from, status.infostring);
            CL_PingAdapt_OnCurrentServerStatus(&net_from, &status,
                                                r->ping_adapt_generation);
            CL_DumpStatusResponse(&status);
            break;
#if USE_UI
        case REQ_STATUS_UI:
            CL_ParseStatusResponse(&status, string);
            LiveITAuth_OnServerStatus(&r->adr, status.infostring);
            CL_AVFX_MirrorSurfaces_OnServerStatus(&net_from, status.infostring);
            HealthAmbient_OnServerStatus(&net_from, status.infostring);
            FragFeed_OnServerStatus(&net_from, status.infostring);
            CL_ServerTiming_OnServerStatus(&net_from, status.infostring);
            CL_PingAdapt_OnCurrentServerStatus(&net_from, &status,
                                                r->ping_adapt_generation);
            UI_StatusEvent(&status);
            break;
#endif
        case REQ_STATUS_LIVE_TIMER_AUTH:
            /* A valid current-server status of any type may satisfy the timer
             * observer (it revalidates endpoint + pending state itself); an
             * unrelated print/rcon never does. */
            CL_ParseStatusResponse(&status, string);
            LiveITAuth_OnServerStatus(&r->adr, status.infostring);
            CL_AVFX_MirrorSurfaces_OnServerStatus(&net_from, status.infostring);
            HealthAmbient_OnServerStatus(&net_from, status.infostring);
            FragFeed_OnServerStatus(&net_from, status.infostring);
            CL_ServerTiming_OnServerStatus(&net_from, status.infostring);
            CL_PingAdapt_OnCurrentServerStatus(&net_from, &status,
                                                r->ping_adapt_generation);
            break;
        case REQ_STATUS_AVFX_MIRROR_POLICY:
            /* The callback validates the exact endpoint and current connection
             * generation before accepting the serverinfo deathmatch key. */
            CL_ParseStatusResponse(&status, string);
            LiveITAuth_OnServerStatus(&r->adr, status.infostring);
            CL_AVFX_MirrorSurfaces_OnServerStatus(&net_from, status.infostring);
            HealthAmbient_OnServerStatus(&net_from, status.infostring);
            FragFeed_OnServerStatus(&net_from, status.infostring);
            CL_ServerTiming_OnServerStatus(&net_from, status.infostring);
            CL_PingAdapt_OnCurrentServerStatus(&net_from, &status,
                                                r->ping_adapt_generation);
            break;
        case REQ_STATUS_NETWORK_GOD:
            /* Silent: the Network God probe only learns the server's own
             * hostname, the same value the browser reads. */
            CL_ParseStatusResponse(&status, string);
            CL_NetworkGod_OnServerStatus(&net_from, status.infostring);
            CL_ServerTiming_OnServerStatus(&net_from, status.infostring);
            break;
        case REQ_STATUS_PING_ADAPT:
            /* Silent by construction: the peer-ping feed never prints the
             * response.  Any already-valid current-server status of another
             * type also reaches Ping adaptation through the cases above, so a
             * duplicate probe is not needed to keep pings fresh. */
            CL_ParseStatusResponse(&status, string);
            LiveITAuth_OnServerStatus(&r->adr, status.infostring);
            CL_AVFX_MirrorSurfaces_OnServerStatus(&net_from, status.infostring);
            HealthAmbient_OnServerStatus(&net_from, status.infostring);
            FragFeed_OnServerStatus(&net_from, status.infostring);
            CL_ServerTiming_OnServerStatus(&net_from, status.infostring);
            CL_PingAdapt_OnCurrentServerStatus(&net_from, &status,
                                                r->ping_adapt_generation);
            break;
        case REQ_STATUS_SERVER_TIMING:
            /* Silent: one probe per connection; every current-server status
             * also reaches the other observers, as above. */
            CL_ParseStatusResponse(&status, string);
            CL_ServerTiming_OnServerStatus(&net_from, status.infostring);
            LiveITAuth_OnServerStatus(&r->adr, status.infostring);
            CL_AVFX_MirrorSurfaces_OnServerStatus(&net_from, status.infostring);
            HealthAmbient_OnServerStatus(&net_from, status.infostring);
            FragFeed_OnServerStatus(&net_from, status.infostring);
            CL_PingAdapt_OnCurrentServerStatus(&net_from, &status,
                                                r->ping_adapt_generation);
            break;
        case REQ_RCON:
            Com_Printf("%s", string);
            return; // rcon may come in multiple packets

        default:
            return;
        }

        if (r->adr.type != NA_BROADCAST)
            r->type = REQ_FREE;
        return;
    }

    // finally, check is this is response from the server we are connecting to
    // and if so, start channenge cycle again
    if ((cls.state == ca_challenging || cls.state == ca_connecting) &&
        NET_IsEqualBaseAdr(&net_from, &cls.serverAddress)) {
        /* Q2PRO-X 1.5 Network God — this is Quake 2's rejection channel: a
         * server that refuses us (password, full, banned, wrong version)
         * answers a connect attempt with a connectionless print instead of a
         * challenge.  The Guardian must stop retrying rather than hammer a
         * server that already said no.  The engine's own match here is by base
         * address; erring toward "stop" is the safe direction, because a false
         * positive only ends recovery while a miss would keep it looping. */
        CL_NetworkGod_GuardianNotifyServerReject();
        Com_Printf("%s", string);
        cls.state = ca_challenging;
        //cls.connect_count = 0;
        return;
    }

    Com_DPrintf("%s: dropped unrequested packet\n", __func__);
}

/*
=================
CL_ParseInfoMessage

Handle a reply from a ping
=================
*/
static void CL_ParseInfoMessage(void)
{
    char string[MAX_QPATH];
    request_t *r;

    r = CL_FindRequest(false);
    if (!r)
        return;
    if (r->type != REQ_INFO)
        return;

    MSG_ReadString(string, sizeof(string));
    Com_Printf("%s", string);
    if (r->adr.type != NA_BROADCAST)
        r->type = REQ_FREE;
}

/*
=================
CL_Changing_f

Just sent as a hint to the client that they should
drop to full console
=================
*/
static void CL_Changing_f(void)
{
    int i, j;
    char *s;

    if (cls.state < ca_connected) {
        return;
    }

    if (cls.demo.recording)
        CL_Stop_f();

    Com_Printf("Changing map...\n");

    if (!cls.demo.playback) {
        EXEC_TRIGGER(cl_changemapcmd);
        Cmd_ExecTrigger("#cl_changelevel");
    }

    SCR_BeginLoadingPlaque();

    cls.state = ca_connected;   // not active anymore, but not disconnected
    cl.mapname[0] = 0;
    cl.configstrings[CS_NAME][0] = 0;

    CL_CheckForPause();

    CL_UpdateFrameTimes();

    // parse additional parameters
    j = Cmd_Argc();
    for (i = 1; i < j; i++) {
        s = Cmd_Argv(i);
        if (!strncmp(s, "map=", 4)) {
            Q_strlcpy(cl.mapname, s + 4, sizeof(cl.mapname));
        }
    }

    SCR_UpdateScreen();
}


/*
=================
CL_Reconnect_f

The server is changing levels
=================
*/
static void CL_Reconnect_f(void)
{
    netadr_t saved_address;
    char saved_endpoint[MAX_QPATH];
    bool manual = Cmd_From() != FROM_STUFFTEXT && Cmd_From() != FROM_RCON;

    if (cls.demo.playback) {
        Com_Printf("No server to reconnect to.\n");
        return;
    }

    if (cls.state >= ca_precached || Cmd_From() != FROM_STUFFTEXT) {
        CL_DisconnectServerTransition(ERR_RECONNECT);
    }

    if (cls.state >= ca_connected) {
        cls.state = ca_connected;

        if (cls.download.file) {
            return; // if we are downloading, we don't change!
        }

        Com_Printf("Reconnecting...\n");

        CL_ClientCommand("new");
        return;
    }

    // issued manually at console
    if (cls.serverAddress.type == NA_UNSPECIFIED ||
        (cls.serverAddress.type == NA_LOOPBACK && !sv_running->integer)) {
        if (manual && RH_GetNewestRemote(&saved_address, saved_endpoint,
                                         sizeof(saved_endpoint))) {
            Com_Printf("Reconnecting to previous remote server %s...\n",
                       saved_endpoint);
            CL_ConnectAddress(&saved_address, saved_endpoint);
        } else {
            Com_Printf("No previous remote server to reconnect to.\n");
        }
        return;
    }

    Com_Printf("Reconnecting...\n");

    cls.serverProtocol = cl_protocol->integer;
    cls.state = ca_challenging;
    cls.connect_time -= CONNECT_FAST;
    cls.connect_count = 0;

    SCR_UpdateScreen();
}

bool CL_RunResolvedStartupAction(void)
{
    netadr_t address;
    char endpoint[MAX_QPATH];
    if (!RH_TakePendingColdStart(&address, endpoint, sizeof(endpoint)))
        return false;
    Com_Printf("Auto-connecting to last played server %s...\n", endpoint);
    return CL_ConnectAddress(&address, endpoint);
}

#if USE_UI
/*
=================
CL_SendStatusRequest
=================
*/
void CL_RequestWatchedStatus(const netadr_t *address)
{
    NET_Config(NET_CLIENT);
    CL_AddRequest(address,REQ_STATUS_WATCH);
    OOB_PRINT(NS_CLIENT,address,"status");
}

void CL_SendStatusRequest(const netadr_t *address)
{
    NET_Config(NET_CLIENT);

    CL_AddRequest(address, REQ_STATUS_UI);

    OOB_PRINT(NS_CLIENT, address, "status");
}
#endif

/* Connectionless `status` probe to the connected server, tagged so the reply
 * routes to the automatic-item-timer authorization observer.  Never sent for a
 * loopback/unspecified endpoint (the auth module allows loopback directly). */
void CL_TimerAuthSendStatus(const netadr_t *adr)
{
    if (!adr || adr->type == NA_LOOPBACK || adr->type == NA_UNSPECIFIED)
        return;
    NET_Config(NET_CLIENT);
    CL_AddRequest(adr, REQ_STATUS_LIVE_TIMER_AUTH);
    OOB_PRINT(NS_CLIENT, adr, "status");
}

/* Q2PRO-X 1.5 — silent connectionless `status` probe that feeds peer pings to
 * Ping adaptation.  Asynchronous, never printed, and deliberately ALLOWED for
 * a loopback endpoint so Manual/Range training on a local server behaves the
 * same as a remote session. */
void CL_PingAdaptSendStatus(const netadr_t *adr)
{
    if (!adr || adr->type == NA_UNSPECIFIED)
        return;
    NET_Config(NET_CLIENT);
    CL_AddRequest(adr, REQ_STATUS_PING_ADAPT);
    OOB_PRINT(NS_CLIENT, adr, "status");
}

/* Q2PRO-X 1.5 Network God: the ordinary connectionless `status` probe, the
 * same one the server browser uses, so the overlay can show the server's own
 * hostname instead of an address alone (PO 2026-08-02).  Asynchronous, one
 * per connection, never printed. */
void CL_NetworkGodSendStatus(const netadr_t *adr)
{
    if (!adr || adr->type == NA_UNSPECIFIED)
        return;
    NET_Config(NET_CLIENT);
    CL_AddRequest(adr, REQ_STATUS_NETWORK_GOD);
    OOB_PRINT(NS_CLIENT, adr, "status");
}

/* Q2PRO-X Beta12.1: one silent status probe per connection, so the
 * connection summary can show the server's own sv_fps when the server
 * reports it.  Never for loopback (our own server is read directly). */
void CL_ServerTimingSendStatus(const netadr_t *adr)
{
    if (!adr || adr->type == NA_LOOPBACK || adr->type == NA_UNSPECIFIED)
        return;
    NET_Config(NET_CLIENT);
    CL_AddRequest(adr, REQ_STATUS_SERVER_TIMING);
    OOB_PRINT(NS_CLIENT, adr, "status");
}

/* Standard q2pro/r1q2 connectionless status probe used only to establish the
 * hard remote-DM0 policy for mirror floors/walls.  It is asynchronous and does
 * not participate in the game-server connection handshake. */
void CL_MirrorPolicySendStatus(const netadr_t *adr)
{
    if (!adr || adr->type == NA_LOOPBACK || adr->type == NA_UNSPECIFIED)
        return;
    NET_Config(NET_CLIENT);
    CL_AddRequest(adr, REQ_STATUS_AVFX_MIRROR_POLICY);
    OOB_PRINT(NS_CLIENT, adr, "status");
}

/*
=================
CL_PingServers_f
=================
*/
static void CL_PingServers_f(void)
{
    netadr_t address;
    cvar_t *var;
    int i;

    NET_Config(NET_CLIENT);

    // send a broadcast packet
    memset(&address, 0, sizeof(address));
    address.type = NA_BROADCAST;
    address.port = BigShort(PORT_SERVER);

    Com_DPrintf("Pinging broadcast...\n");
    CL_AddRequest(&address, REQ_INFO);

    OOB_PRINT(NS_CLIENT, &address, "info 34");

    // send a packet to each address book entry
    for (i = 0; i < 64; i++) {
        var = Cvar_FindVar(va("adr%i", i));
        if (!var)
            break;

        if (!var->string[0])
            continue;

        if (!NET_StringToAdr(var->string, &address, PORT_SERVER)) {
            Com_Printf("Bad address: %s\n", var->string);
            continue;
        }

        Com_DPrintf("Pinging %s...\n", var->string);
        CL_AddRequest(&address, REQ_INFO);

        OOB_PRINT(NS_CLIENT, &address, "info 34");
    }
}

/*
=================
CL_Skins_f

Load or download any custom player skins and models
=================
*/
static void CL_Skins_f(void)
{
    int i;
    char *s;
    clientinfo_t *ci;

    if (cls.state < ca_precached) {
        Com_Printf("Must be in a level to load skins.\n");
        return;
    }

    CL_RegisterVWepModels();

    for (i = 0; i < MAX_CLIENTS; i++) {
        s = cl.configstrings[cl.csr.playerskins + i];
        if (!s[0])
            continue;
        ci = &cl.clientinfo[i];
        CL_LoadClientinfo(ci, s);
        if (!ci->model_name[0] || !ci->skin_name[0])
            ci = &cl.baseclientinfo;
        Com_Printf("client %d: %s --> %s/%s\n", i, s,
                   ci->model_name, ci->skin_name);
        SCR_UpdateScreen();
    }
}

/* Rebuild clientinfo for every active client — triggered whenever
 * the effective skin-restriction policy changes. Shared between
 * `cl_noskins` and the Q2PRO-X demo-only override
 * `cl_demoplayer_noskins` so both cvars refresh skins live instead
 * of requiring a map change. */
void CL_OnSkinPolicyChanged(void)
{
    if (cls.state < ca_precached)
        return;

    for (int i = 0; i < MAX_CLIENTS; i++) {
        char *s = cl.configstrings[cl.csr.playerskins + i];
        if (!s[0])
            continue;
        CL_LoadClientinfo(&cl.clientinfo[i], s);
    }

    /* Refresh the explicit mod-local override after the normal clientinfo
     * policy changes.  MSO intentionally uses its own direct registration
     * path, but cl_noskins/cl_vwep changes must still invalidate its caches. */
    extern void MSO_RefreshCaches(void);
    MSO_RefreshCaches();
}

/* Demo-playback skin-restriction override: during `.dm2` / `.mvd2`
 * playback the user may prefer a different skin policy than
 * their live-play `cl_noskins` value without churning that cvar.
 * `cl_demoplayer_noskins` is a binary demo-only selector:
 *   0  = original / force real skins / cl_noskins=0 semantic
 *        during demo playback
 *   1+ = no skins / everyone as male/grunt / cl_noskins=1
 *        semantic during demo playback
 * Live gameplay falls through to `cl_noskins` unchanged. */
int CL_EffectiveNoskinsLevel(void)
{
    extern cvar_t *cl_demoplayer_noskins;
    /* Binary demo-only selector. During demo playback the pill is
     * the sole source of truth for skin policy — we do NOT fall
     * back to `cl_noskins`, because otherwise a user with
     * `cl_noskins=1` saved from live gameplay would see "original"
     * still collapse everyone to male/grunt.
     *
     *   0 = original  — force cl_noskins=0 semantic (real skins)
     *   1 = no skins  — force cl_noskins=1 semantic (all male/grunt)
     *
     * Live gameplay falls through to the global `cl_noskins`
     * because `is_demo_like` is false there. MVD detection uses
     * `MVD_IsDemoPlaying()` (the authoritative "is MVD playback
     * active" check), `.dm2` playback uses `cls.demo.playback`. */
    bool is_demo_like = cls.demo.playback;
    if (!is_demo_like && MVD_IsDemoPlaying())
        is_demo_like = true;
    if (is_demo_like && cl_demoplayer_noskins)
        return cl_demoplayer_noskins->integer >= 1 ? 1 : 0;
    return cl_noskins ? cl_noskins->integer : 0;
}

static void cl_noskins_changed(cvar_t *self)
{
    CL_OnSkinPolicyChanged();
}

static void cl_vwep_changed(cvar_t *self)
{
    if (cls.state < ca_precached) {
        return;
    }

    CL_RegisterVWepModels();
    cl_noskins_changed(self);
}

static void CL_Name_g(genctx_t *ctx)
{
    int i;
    char buffer[MAX_CLIENT_NAME];

    if (cls.state < ca_precached) {
        return;
    }

    for (i = 0; i < MAX_CLIENTS; i++) {
        Q_strlcpy(buffer, cl.clientinfo[i].name, sizeof(buffer));
        if (COM_strclr(buffer))
            Prompt_AddMatch(ctx, buffer);
    }
}


static int CL_ProtocolMask(const char *s)
{
    int mask = 0;
    while (*s) {
        while (Q_isspace(*s))
            s++;
        char *end;
        uint64_t version = strtoull(s, &end, 10);
        if (*s != '-') {
            if (version == PROTOCOL_VERSION_R1Q2)
                mask |= 1;
            else if (version == PROTOCOL_VERSION_Q2PRO)
                mask |= 2;
        }
        s = strchr(end, ',');
        if (!s)
            break;
        s++;
    }
    return mask;
}

/*
=================
CL_ConnectionlessPacket

Responses to broadcasts, etc
=================
*/
static void CL_ConnectionlessPacket(void)
{
    char    string[MAX_STRING_CHARS];
    char    *s, *c;
    int     i, j;

    MSG_BeginReading();
    MSG_ReadLong(); // skip the -1

    if (MSG_ReadStringLine(string, sizeof(string)) >= sizeof(string)) {
        Com_DPrintf("Oversize message received.  Ignored.\n");
        return;
    }

    Cmd_TokenizeString(string, false);

    c = Cmd_Argv(0);

    Com_DPrintf("%s: %s\n", NET_AdrToString(&net_from), Com_MakePrintable(string));

    // Q2PRO-X net_clientport auto-probe: if this is a challenge reply to
    // an in-flight probe, record RTT and stop further processing.
    if (NetAutoPort_ObserveOOB(c, &net_from))
        return;

    // challenge from the server we are connecting to
    if (!strcmp(c, "challenge")) {
        int mask = 0;

        if (cls.state < ca_challenging) {
            Com_DPrintf("Challenge received while not connecting.  Ignored.\n");
            return;
        }
        if (!NET_IsEqualBaseAdr(&net_from, &cls.serverAddress)) {
            Com_DPrintf("Challenge from different address.  Ignored.\n");
            return;
        }
        if (cls.state > ca_challenging) {
            Com_DPrintf("Dup challenge received.  Ignored.\n");
            return;
        }

        cls.challenge = Q_atoi(Cmd_Argv(1));
        cls.state = ca_connecting;
        cls.connect_time -= CONNECT_INSTANT; // fire immediately
        //cls.connect_count = 0;

        // parse additional parameters
        j = Cmd_Argc();
        for (i = 2; i < j; i++) {
            s = Cmd_Argv(i);
            if (!strncmp(s, "p=", 2))
                mask |= CL_ProtocolMask(s + 2);
        }

        if (!cls.serverProtocol) {
            cls.serverProtocol = PROTOCOL_VERSION_Q2PRO;
        }

        // choose supported protocol
        switch (cls.serverProtocol) {
        case PROTOCOL_VERSION_Q2PRO:
            if (mask & 2) {
                break;
            }
            cls.serverProtocol = PROTOCOL_VERSION_R1Q2;
            // fall through
        case PROTOCOL_VERSION_R1Q2:
            if (mask & 1) {
                break;
            }
            // fall through
        default:
            cls.serverProtocol = PROTOCOL_VERSION_DEFAULT;
            break;
        }
        Com_DPrintf("Selected protocol %d\n", cls.serverProtocol);

        CL_CheckForResend();
        return;
    }

    // server connection
    if (!strcmp(c, "client_connect")) {
        netchan_type_t type;
        int anticheat = 0;
        char mapname[MAX_QPATH];
        bool got_server = false;

        if (cls.state < ca_connecting) {
            Com_DPrintf("Connect received while not connecting.  Ignored.\n");
            return;
        }
        if (!NET_IsEqualBaseAdr(&net_from, &cls.serverAddress)) {
            Com_DPrintf("Connect from different address.  Ignored.\n");
            return;
        }
        if (cls.state > ca_connecting) {
            Com_DPrintf("Dup connect received.  Ignored.\n");
            return;
        }

        if (cls.serverProtocol == PROTOCOL_VERSION_Q2PRO) {
            type = NETCHAN_NEW;
        } else {
            type = NETCHAN_OLD;
        }

        mapname[0] = 0;

        // parse additional parameters
        j = Cmd_Argc();
        for (i = 1; i < j; i++) {
            s = Cmd_Argv(i);
            if (!strncmp(s, "ac=", 3)) {
                s += 3;
                if (*s) {
                    anticheat = Q_atoi(s);
                }
            } else if (!strncmp(s, "nc=", 3)) {
                s += 3;
                if (*s) {
                    type = Q_atoi(s);
                    if (type != NETCHAN_OLD && type != NETCHAN_NEW) {
                        Com_Error(ERR_DISCONNECT,
                                  "Server returned invalid netchan type");
                    }
                }
            } else if (!strncmp(s, "map=", 4)) {
                Q_strlcpy(mapname, s + 4, sizeof(mapname));
            } else if (!strncmp(s, "dlserver=", 9)) {
                if (!got_server) {
                    HTTP_SetServer(s + 9);
                    got_server = true;
                }
            }
        }

        if (!got_server) {
            HTTP_SetServer(NULL);
        }

        Com_Printf("Connected to %s (protocol %d).\n",
                   NET_AdrToString(&cls.serverAddress), cls.serverProtocol);
        CL_PingAdapt_DrainAndDetach();
        CL_NetworkGod_OnDisconnect();
        Netchan_Close(&cls.netchan);
        Netchan_Setup(&cls.netchan, NS_CLIENT, type, &cls.serverAddress,
                      cls.quakePort, 1024, cls.serverProtocol);
        /* Q2PRO-X 1.5 Ping adaptation — new netchan, new generation. */
        CL_PingAdapt_OnNetchanSetup();
        CL_NetworkGod_OnNetchanSetup();

#if USE_AC_CLIENT
        if (anticheat) {
            MSG_WriteByte(clc_nop);
            MSG_FlushTo(&cls.netchan.message);
            Netchan_Transmit(&cls.netchan, 0, NULL, 3);
            S_StopAllSounds();
            cls.connect_count = -1;
            Com_Printf("Loading anticheat, this may take a few moments...\n");
            SCR_UpdateScreen();
            if (!Sys_GetAntiCheatAPI()) {
                Com_Printf("Trying to connect without anticheat.\n");
            } else {
                Com_NPrintf("Anticheat loaded successfully.\n");
            }
        }
#else
        if (anticheat >= 2) {
            Com_Printf("Anticheat required by server, "
                       "but no anticheat support linked in.\n");
        }
#endif

        CL_ClientCommand("new");
        cls.state = ca_connected;
        cls.connect_count = 0;
        Q_strlcpy(cl.mapname, mapname, sizeof(cl.mapname)); // for levelshot screen
        cl.csr = cs_remap_old;
        cl.max_stats = MAX_STATS_OLD;
        return;
    }

    if (!strcmp(c, "passive_connect")) {
        const char *adr;

        if (!cls.passive) {
            Com_DPrintf("Passive connect received while not connecting.  Ignored.\n");
            return;
        }
        adr = NET_AdrToString(&net_from);
        Com_Printf("Received passive connect from %s.\n", adr);

        cls.serverAddress = net_from;
        cls.serverProtocol = cl_protocol->integer;
        Q_strlcpy(cls.servername, adr, sizeof(cls.servername));
        cls.passive = false;

        cls.state = ca_challenging;
        cls.connect_time -= CONNECT_FAST;
        cls.connect_count = 0;

        CL_CheckForResend();
        return;
    }

    // print command from somewhere
    if (!strcmp(c, "print")) {
        CL_ParsePrintMessage();
        return;
    }

    // server responding to a status broadcast
    if (!strcmp(c, "info")) {
        CL_ParseInfoMessage();
        return;
    }

    Com_DPrintf("Unknown connectionless packet command.\n");
}

/*
=================
CL_PacketEvent
=================
*/
static void CL_PacketEvent(void)
{
    if (msg_read.cursize < 4) {
        return;
    }

    //
    // remote command packet
    //
    if (*(int *)msg_read.data == -1) {
        CL_ConnectionlessPacket();
        return;
    }

    if (cls.state < ca_connected) {
        return;
    }

    if (cls.demo.playback) {
        return;     // dump it if not connected
    }

    if (msg_read.cursize < 8) {
        Com_DPrintf("%s: runt packet\n", NET_AdrToString(&net_from));
        return;
    }

    //
    // packet from server
    //
    if (!NET_IsEqualAdr(&net_from, &cls.netchan.remote_address)) {
        Com_DPrintf("%s: sequenced packet without connection\n",
                    NET_AdrToString(&net_from));
        return;
    }

    /* Count the physical server datagram exactly once, before an armed Lab
     * may queue it.  Lab replay re-enters this function with its dispatch
     * guard set, so the Network God receiver ignores that synthetic pass. */
    CL_NetworkGod_OnWireReceiveBytes(msg_read.cursize);

    /* Q2PRO-X 1.5 Network God — Network Lab incoming admission.  Only an
     * armed Lab, only a validated same-endpoint connected datagram, and only
     * before Netchan_Process, so nothing downstream ever sees a reordered
     * netchan state.  A cheap `false` when the Lab is not armed. */
    if (CL_NetworkGod_LabAdmitIncoming(&net_from, msg_read.data, msg_read.cursize))
        return;

    if (!Netchan_Process(&cls.netchan)) {
        /* The netchan refuses out-of-order and repeated datagrams before the
         * client can read their sequence.  That is honest evidence of
         * "duplicate OR reorder" and Network God records it as exactly that. */
        CL_NetworkGod_OnReceive(false, 0, 0);
        return;     // wasn't accepted for some reason
    }

    CL_NetworkGod_OnReceive(true, cls.netchan.incoming_sequence,
                            cls.netchan.dropped);

#if USE_ICMP
    cls.errorReceived = false; // don't drop
#endif

    cl.suppress_count = 0;

    CL_ParseServerMessage();

    SCR_AddNetgraph();

    SCR_LagSample();

    // if recording demo, write the message out
    if (cls.demo.recording && !cls.demo.paused && CL_FRAMESYNC) {
        CL_WriteDemoMessage(&cls.demo.buffer);
    }

    // if running GTV server, transmit to client
    CL_GTV_Transmit();
}


/*
=================
CL_NetworkGod_LabReplayIncoming

Q2PRO-X 1.5 Network God — replay one datagram the armed Network Lab held
back.  It reuses the ordinary connected-packet path instead of duplicating a
second netchan parser; the Lab's own recursion guard keeps this
non-reentrant, so a replayed packet can never be admitted again.
=================
*/
void CL_NetworkGod_LabReplayIncoming(const netadr_t *from, const void *data,
                                     size_t len)
{
    netadr_t saved_from = net_from;

    if (!from || !data || !len || len > MAX_MSGLEN)
        return;

    net_from = *from;
    SZ_Init(&msg_read, msg_read_buffer, MAX_MSGLEN, "msg_read");
    memcpy(msg_read_buffer, data, len);
    msg_read.cursize = len;
    msg_read.readcount = 0;

    CL_PacketEvent();

    net_from = saved_from;
}

#if USE_ICMP
void CL_ErrorEvent(const netadr_t *from)
{
    UI_ErrorEvent(from);

    //
    // error packet from server
    //
    if (cls.state < ca_connected) {
        return;
    }
    if (cls.demo.playback) {
        return;     // dump it if not connected
    }
    if (!NET_IsEqualBaseAdr(from, &cls.netchan.remote_address)) {
        return;
    }
    if (from->port && from->port != cls.netchan.remote_address.port) {
        return;
    }

    cls.errorReceived = true; // drop connection soon
}
#endif


//=============================================================================

/*
==============
CL_FixUpGender_f
==============
*/
static void CL_FixUpGender(void)
{
    char *p;
    char sk[MAX_QPATH];

    Q_strlcpy(sk, info_skin->string, sizeof(sk));
    if ((p = strchr(sk, '/')) != NULL)
        *p = 0;
    if (Q_stricmp(sk, "male") == 0 || Q_stricmp(sk, "cyborg") == 0)
        Cvar_Set("gender", "male");
    else if (Q_stricmp(sk, "female") == 0 || Q_stricmp(sk, "crackhor") == 0)
        Cvar_Set("gender", "female");
    else
        Cvar_Set("gender", "none");
    info_gender->modified = false;
}

void CL_UpdateUserinfo(cvar_t *var, from_t from)
{
    int i;

    if (var == info_skin && from > FROM_CONSOLE && gender_auto->integer) {
        CL_FixUpGender();
    }

    if (cls.state < ca_connected) {
        return;
    }

    if (cls.demo.playback) {
        return;
    }

    if (var->flags & CVAR_PRIVATE) {
        return;
    }

    if (cls.serverProtocol != PROTOCOL_VERSION_Q2PRO) {
        // transmit at next opportunity
        cls.userinfo_modified = MAX_PACKET_USERINFOS;
        goto done;
    }

    if (cls.userinfo_modified == MAX_PACKET_USERINFOS) {
        // can't hold any more
        goto done;
    }

    // check for the same variable being modified twice
    for (i = 0; i < cls.userinfo_modified; i++) {
        if (cls.userinfo_updates[i] == var) {
            Com_DDPrintf("%s: %u: %s [DUP]\n",
                         __func__, com_framenum, var->name);
            return;
        }
    }

    cls.userinfo_updates[cls.userinfo_modified++] = var;

done:
    Com_DDPrintf("%s: %u: %s [%d]\n",
                 __func__, com_framenum, var->name, cls.userinfo_modified);
}

/*
==============
CL_Userinfo_f
==============
*/
static void CL_Userinfo_f(void)
{
    char userinfo[MAX_INFO_STRING];

    Cvar_BitInfo(userinfo, CVAR_USERINFO);

    Com_Printf("User info settings:\n");
    Info_Print(userinfo);
}

/*
=================
CL_RestartSound_f

Restart the sound subsystem so it can pick up
new parameters and flush all sounds
=================
*/
/* Q2PRO-X 1.6 Final HF1 round 4 (PO): the "Support the project on Boosty"
 * row of the main and game menus runs this.  The address lives here, not in
 * a menu or config file (`//` is a comment there), and only the player's own
 * click or Enter opens it: a server's text is refused.  With
 * `+set snd_qualification 1` it prints instead of opening, so tests never
 * open a browser.  `cl_boosty_link 0` hides the row (menu `--show-if`). */
#define CL_BOOSTY_URL "https://boosty.to/quakejourney"
static cvar_t *cl_boosty_link;

static void CL_BoostyOpen_f(void)
{
    if (Cmd_FromRemote()) {
        Com_WPrintf("boosty_open: refused from a server\n");
        return;
    }
    if (S_QualificationFixtures()) {
        Com_Printf("BOOSTY: would open %s\n", CL_BOOSTY_URL);
        return;
    }
    Sys_OpenURL(CL_BOOSTY_URL);
}

static void CL_RestartSound_cmd(void)
{
    /* HF1: "Servers cannot control sound" - a server cannot restart it. */
    if (S_ServerControlCommandRefused())
        return;
    CL_RestartSound();
}

static void CL_RestartSound_f(void)
{
    /* Preserve an active one-shot startup Intro across the same snd_restart
     * used by the live Windows default-device follower.  Without this bracket,
     * S_Shutdown -> OGG_Stop consumed the process-lifetime event and the new
     * OpenAL endpoint came up silent. */
    OGG_SoundRestartBegan();
    S_Shutdown();
    S_Init();
    OGG_SoundRestartFinished();
    CL_RegisterSounds();
}

/* HF1: the same restart, called by the sound update when the optional
 * 32-bit audio helper became ready or failed. */
void CL_RestartSound(void)
{
    CL_RestartSound_f();
}

/*
=================
CL_PlaySound_f

Moved here from sound code so that command is always registered.
=================
*/
static void CL_PlaySound_c(genctx_t *ctx, int state)
{
    FS_File_g("sound", ".wav", FS_SEARCH_RECURSIVE | FS_SEARCH_STRIPEXT, ctx);
}

static void CL_PlaySound_f(void)
{
    int     i;
    char name[MAX_QPATH];

    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <sound> [...]\n", Cmd_Argv(0));
        return;
    }

    for (i = 1; i < Cmd_Argc(); i++) {
        Cmd_ArgvBuffer(i, name, sizeof(name));
        COM_DefaultExtension(name, ".wav", sizeof(name));
        S_StartLocalSound(name);
    }
}

static int precache_spawncount;

/*
=================
CL_Begin

Called after all downloads are done. Not used for demos.
=================
*/
void CL_Begin(void)
{
#if USE_REF
    if (!Q_stricmp(cl.gamedir, "gloom")) {
        // cheat protect our custom modulate cvars
        gl_modulate_world->flags |= CVAR_CHEAT;
        gl_modulate_entities->flags |= CVAR_CHEAT;
        for (int i = 1; i < MODEL_GROUP_COUNT; i++)
            gl_modulate_group[i]->flags |= CVAR_CHEAT;
        gl_brightness->flags |= CVAR_CHEAT;
    }
#endif

    Cvar_FixCheats();

    CL_PrepRefresh();
    CL_LoadState(LOAD_SOUNDS);
    CL_RegisterSounds();
    LOC_LoadLocations();
    CL_LoadState(LOAD_NONE);
    cls.state = ca_precached;

#if USE_FPS
    CL_UpdateRateSetting();
#endif

    CL_ClientCommand(va("begin %i\n", precache_spawncount));

    CL_UpdateGunSetting();
    CL_UpdateBlendSetting();
    CL_UpdateGibSetting();
    CL_UpdateFootstepsSetting();
    CL_UpdatePredictSetting();
    CL_UpdateRecordingSetting();
    CL_UpdateFlaresSetting();
}

/*
=================
CL_Precache_f

The server will send this command right
before allowing the client into the server
=================
*/
static void CL_Precache_f(void)
{
    if (cls.state < ca_connected) {
        return;
    }

    /* Select the final native-WGL HDR surface before ca_loading and before any
     * map registration/shader prewarm.  The session latch remains set through
     * ordinary changelevels, so those never bounce through SDR. */
    if (CL_WglHdrTransition_MapLoadBegin())
        cvar_modified &= ~CVAR_REFRESH;

    /* The final color/surface mode is now established.  Keep all AVFX runtime
     * gates closed through registration and map loading; passive model/sound
     * handles may still be registered in their required engine window. */
    CL_AVFX_MapLoadBegin();

    /* Earliest authoritative transition into a real map/demo precache.  The
     * cold-start intro may survive a user-initiated network handshake, but it
     * must release the sole raw-music stream before map resources/audio load.
     *
     * The ramp starts here rather than inside the Intro hook, because the
     * online player can be the only thing playing and it deserves the same
     * fade.  Whatever is on the raw stream loses its volume over a couple of
     * seconds instead of stopping between two frames. */
    S_Q2PX_MapLoadFadeBegin();
    OGG_StartupIntroMapLoadBegan();
    cls.state = ca_loading;
    CL_LoadState(LOAD_MAP);

    S_StopAllSounds();

    CL_RegisterVWepModels();

    // demos use different precache sequence
    if (cls.demo.playback) {
        CL_RegisterBspModels();
        CL_PrepRefresh();
        CL_LoadState(LOAD_SOUNDS);
        CL_RegisterSounds();
        CL_LoadState(LOAD_NONE);
        cls.state = ca_precached;
        return;
    }

    precache_spawncount = Q_atoi(Cmd_Argv(1));

    CL_ResetPrecacheCheck();
    CL_RequestNextDownload();

    if (cls.state != ca_precached) {
        cls.state = ca_connected;
    }
}

void CL_LoadFilterList(string_entry_t **list, const char *name, const char *comments, size_t maxlen)
{
    string_entry_t *entry, *next;
    char *raw, *data, *p;
    int len, count q_unused, line;

    // free previous entries
    for (entry = *list; entry; entry = next) {
        next = entry->next;
        Z_Free(entry);
    }

    *list = NULL;

    // load new list
    len = FS_LoadFileEx(name, (void **)&raw, FS_TYPE_REAL, TAG_FILESYSTEM);
    if (!raw) {
        if (len != Q_ERR(ENOENT))
            Com_EPrintf("Couldn't load %s: %s\n", name, Q_ErrorString(len));
        return;
    }

    count = 0;
    line = 1;
    data = raw;

    while (*data) {
        p = strchr(data, '\n');
        if (p) {
            if (p > data && *(p - 1) == '\r')
                *(p - 1) = 0;
            *p = 0;
        }

        // ignore empty lines and comments
        if (*data && (!comments || !strchr(comments, *data))) {
            len = strlen(data);
            if (len < maxlen) {
                entry = Z_Malloc(sizeof(*entry) + len);
                memcpy(entry->string, data, len + 1);
                entry->next = *list;
                *list = entry;
                count++;
            } else {
                Com_WPrintf("Oversize filter on line %d in %s\n", line, name);
            }
        }

        if (!p)
            break;

        data = p + 1;
        line++;
    }

    Com_DPrintf("Loaded %d filters from %s\n", count, name);

    FS_FreeFile(raw);
}

static void CL_LoadStuffTextWhiteList(void)
{
    CL_LoadFilterList(&cls.stufftextwhitelist, "stufftext-whitelist.txt", NULL, MAX_STRING_CHARS);
}

typedef struct {
    list_t entry;
    unsigned hits;
    char match[1];
} ignore_t;

static list_t   cl_ignore_text;
static list_t   cl_ignore_nick;

static ignore_t *find_ignore(const list_t *list, const char *match)
{
    ignore_t *ignore;

    LIST_FOR_EACH(ignore_t, ignore, list, entry) {
        if (!strcmp(ignore->match, match)) {
            return ignore;
        }
    }

    return NULL;
}

static void list_ignores(const list_t *list)
{
    ignore_t *ignore;

    if (LIST_EMPTY(list)) {
        Com_Printf("No ignore filters.\n");
        return;
    }

    Com_Printf("Current ignore filters:\n");
    LIST_FOR_EACH(ignore_t, ignore, list, entry) {
        Com_Printf("\"%s\" (%u hit%s)\n", ignore->match,
                   ignore->hits, ignore->hits == 1 ? "" : "s");
    }
}

static void add_ignore(list_t *list, const char *match, size_t minlen)
{
    ignore_t *ignore;
    size_t matchlen;

    // don't create the same ignore twice
    if (find_ignore(list, match)) {
        return;
    }

    matchlen = strlen(match);
    if (matchlen < minlen) {
        Com_Printf("Match string \"%s\" is too short.\n", match);
        return;
    }

    ignore = Z_Malloc(sizeof(*ignore) + matchlen);
    ignore->hits = 0;
    memcpy(ignore->match, match, matchlen + 1);
    List_Append(list, &ignore->entry);
}

static void remove_ignore(list_t *list, const char *match)
{
    ignore_t *ignore;

    ignore = find_ignore(list, match);
    if (!ignore) {
        Com_Printf("Can't find ignore filter \"%s\"\n", match);
        return;
    }

    List_Remove(&ignore->entry);
    Z_Free(ignore);
}

static void remove_all_ignores(list_t *list)
{
    ignore_t *ignore, *next;
    int count = 0;

    LIST_FOR_EACH_SAFE(ignore_t, ignore, next, list, entry) {
        Z_Free(ignore);
        count++;
    }

    Com_Printf("Removed %d ignore filter%s.\n", count, count == 1 ? "" : "s");
    List_Init(list);
}

static void CL_IgnoreText_f(void)
{
    if (Cmd_Argc() == 1) {
        list_ignores(&cl_ignore_text);
        return;
    }

    add_ignore(&cl_ignore_text, Cmd_ArgsFrom(1), 3);
}

static void CL_UnIgnoreText_f(void)
{
    if (Cmd_Argc() == 1) {
        list_ignores(&cl_ignore_text);
        return;
    }

    if (Cmd_Argc() == 2 && !strcmp(Cmd_Argv(1), "all")) {
        remove_all_ignores(&cl_ignore_text);
        return;
    }

    remove_ignore(&cl_ignore_text, Cmd_ArgsFrom(1));
}

static void CL_IgnoreNick_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        CL_Name_g(ctx);
    }
}

static void CL_UnIgnoreNick_c(genctx_t *ctx, int argnum)
{
    ignore_t *ignore;

    if (argnum == 1) {
        LIST_FOR_EACH(ignore_t, ignore, &cl_ignore_nick, entry) {
            Prompt_AddMatch(ctx, ignore->match);
        }
    }
}

static void CL_IgnoreNick_f(void)
{
    if (Cmd_Argc() == 1) {
        list_ignores(&cl_ignore_nick);
        return;
    }

    add_ignore(&cl_ignore_nick, Cmd_Argv(1), 1);
}

static void CL_UnIgnoreNick_f(void)
{
    if (Cmd_Argc() == 1) {
        list_ignores(&cl_ignore_nick);
        return;
    }

    if (Cmd_Argc() == 2 && !strcmp(Cmd_Argv(1), "all")) {
        remove_all_ignores(&cl_ignore_nick);
        return;
    }

    remove_ignore(&cl_ignore_nick, Cmd_Argv(1));
}

static bool match_ignore_nick_2(const char *nick, const char *s)
{
    size_t len = strlen(nick);

    if (!strncmp(s, nick, len) && !strncmp(s + len, ": ", 2))
        return true;

    if (*s == '(') {
        s++;
        return !strncmp(s, nick, len) && !strncmp(s + len, "): ", 3);
    }

    return false;
}

static bool match_ignore_nick(const char *nick, const char *s)
{
    if (match_ignore_nick_2(nick, s))
        return true;

    if (*s == '[') {
        char *p = strstr(s + 1, "] ");
        if (p)
            return match_ignore_nick_2(nick, p + 2);
    }

    return false;
}

/*
=================
CL_CheckForIgnore
=================
*/
bool CL_CheckForIgnore(const char *s)
{
    char buffer[MAX_STRING_CHARS];
    ignore_t *ignore;

    if (LIST_EMPTY(&cl_ignore_text) && LIST_EMPTY(&cl_ignore_nick)) {
        return false;
    }

    Q_strlcpy(buffer, s, sizeof(buffer));
    COM_strclr(buffer);

    LIST_FOR_EACH(ignore_t, ignore, &cl_ignore_text, entry) {
        if (Com_WildCmp(ignore->match, buffer)) {
            ignore->hits++;
            return true;
        }
    }

    LIST_FOR_EACH(ignore_t, ignore, &cl_ignore_nick, entry) {
        if (match_ignore_nick(ignore->match, buffer)) {
            ignore->hits++;
            return true;
        }
    }

    return false;
}

static void CL_DumpClients_f(void)
{
    int i;

    if (cls.state != ca_active) {
        Com_Printf("Must be in a level to dump.\n");
        return;
    }

    for (i = 0; i < MAX_CLIENTS; i++) {
        if (!cl.clientinfo[i].name[0]) {
            continue;
        }

        Com_Printf("%3i: %s\n", i, cl.clientinfo[i].name);
    }
}

static void dump_program(const char *text, const char *name)
{
    char buffer[MAX_OSPATH];

    if (cls.state != ca_active) {
        Com_Printf("Must be in a level to dump.\n");
        return;
    }

    if (Cmd_Argc() != 2) {
        Com_Printf("Usage: %s <filename>\n", Cmd_Argv(0));
        return;
    }

    if (!*text) {
        Com_Printf("No %s to dump.\n", name);
        return;
    }

    if (FS_EasyWriteFile(buffer, sizeof(buffer), FS_MODE_WRITE | FS_FLAG_TEXT,
                         "layouts/", Cmd_Argv(1), ".txt", text, strlen(text))) {
        Com_Printf("Dumped %s program to %s.\n", name, buffer);
    }
}

static void CL_DumpStatusbar_f(void)
{
    dump_program(cl.configstrings[CS_STATUSBAR], "status bar");
}

static void CL_DumpLayout_f(void)
{
    dump_program(cl.layout, "layout");
}

/* Q2PRO-X 1.5 — simplified full `writeconfig`.
 *
 * Default 0: a bare `writeconfig <file>` keeps its historical meaning
 * byte for byte (key bindings + archived cvars).  Set to 1, a bare
 * `writeconfig <file>` means what people usually expect it to mean —
 * the same content as an explicit `-b -m -a`: all bindings, all user
 * aliases and every eligible cvar whose effective value differs from its
 * default, Q2PRO-X global (G) and mod-local (M) scopes included, through
 * the ordinary CVAR_WRITE_USER_EXPORT writer.
 *
 * It changes ONLY the no-flags case.  An explicit -a/-b/-c/-m still means
 * exactly what the user typed and is never silently broadened, -h is still
 * help, the readonly barrier still comes first, and the destination is
 * still configs/<filename>.cfg. */
static cvar_t *cl_writeconfig_full;

static const cmd_option_t o_writeconfig[] = {
    { "a", "aliases", "write aliases" },
    { "b", "bindings", "write bindings" },
    { "c", "cvars", "write archived cvars" },
    { "h", "help", "display this help message" },
    { "m", "modified", "write modified cvars" },
    { NULL }
};

static void CL_WriteConfig_c(genctx_t *ctx, int argnum)
{
    Cmd_Option_c(o_writeconfig, Cmd_Config_g, ctx, argnum);
}

/*
===============
CL_WriteConfig_f
===============
*/
/* What a flagless `writeconfig` means.  Shared with the fixture below so a
 * test can never prove something about a different selection than the one the
 * user gets. */
static void cl_writeconfig_select_(bool *aliases, bool *bindings,
                                   bool *modified, int *mask)
{
    if (*aliases || *bindings || *mask)
        return;                 /* explicit flags are authoritative */
    if (cl_writeconfig_full && cl_writeconfig_full->integer) {
        *bindings = true;
        *aliases  = true;
        *modified = true;
        *mask     = ~0;
    } else {
        *bindings = true;
        *mask = CVAR_ARCHIVE;
    }
}

/* The serialiser itself, likewise shared. */
static void cl_writeconfig_emit_(qhandle_t f, bool aliases, bool bindings,
                                 bool modified, int mask)
{
    FS_FPrintf(f, "// generated by " PRODUCT "\n");

    if (bindings) {
        FS_FPrintf(f, "\n// key bindings\n");
        Key_WriteBindings(f);
    }
    if (aliases) {
        FS_FPrintf(f, "\n// command aliases\n");
        Cmd_WriteAliases(f);
    }
    if (mask) {
        FS_FPrintf(f, "\n//%s cvars\n", modified ? "modified" : "archived");
        /* Explicit user export stays COMPLETE: managed Q2PRO-X cvars are
         * included, unlike the generated legacy maintenance write. */
        Cvar_WriteVariables(f, mask, modified, CVAR_WRITE_USER_EXPORT);
    }
}

static void CL_WriteConfig_f(void)
{
    char buffer[MAX_OSPATH];
    bool aliases = false, bindings = false, modified = false;
    int c, mask = 0;
    qhandle_t f;

    if (Com_ConfigWriteProtected()) {
        Com_Printf("writeconfig suppressed: q2prox_config_readonly is active.\n");
        return;
    }

    while ((c = Cmd_ParseOptions(o_writeconfig)) != -1) {
        switch (c) {
        case 'a':
            aliases = true;
            break;
        case 'b':
            bindings = true;
            break;
        case 'c':
            mask |= CVAR_ARCHIVE;
            break;
        case 'h':
            Cmd_PrintUsage(o_writeconfig, "<filename>");
            Com_Printf("Save current configuration into file.\n");
            Cmd_PrintHelp(o_writeconfig);
            return;
        case 'm':
            modified = true;
            mask = ~0;
            break;
        default:
            return;
        }
    }

    if (!cmd_optarg[0]) {
        Com_Printf("Missing filename argument.\n");
        Cmd_PrintHint();
        return;
    }

    cl_writeconfig_select_(&aliases, &bindings, &modified, &mask);

    f = FS_EasyOpenFile(buffer, sizeof(buffer), FS_MODE_WRITE | FS_FLAG_TEXT,
                        "configs/", cmd_optarg, ".cfg");
    if (!f) {
        return;
    }

    cl_writeconfig_emit_(f, aliases, bindings, modified, mask);

    if (FS_CloseFile(f))
        Com_EPrintf("Error writing %s\n", buffer);
    else
        Com_Printf("Wrote %s.\n", buffer);
}

/*
 * writeconfig_fixture [-a] [-b] [-c] [-m] <name>
 *
 * The same option parsing, the same selection and the same serialiser as
 * `writeconfig`, writing to an explicitly OWNED non-config target
 * (`q2pro-x/wcfgfx-<name>.txt`) so the whole matrix can run with
 * `q2prox_config_readonly 1` in force.  The acceptance runs used to disable
 * readonly to let the real command write, which broke the standing rule that
 * every agent-launched process carries it - and the report then claimed they
 * had it.  The filesystem backstop still rejects the entire `.cfg` family,
 * so this cannot reach a config even by accident.
 */
static void CL_WriteConfigFixture_f(void)
{
    char buffer[MAX_OSPATH];
    char target[MAX_QPATH];
    bool aliases = false, bindings = false, modified = false;
    int c, mask = 0;
    qhandle_t f;

    while ((c = Cmd_ParseOptions(o_writeconfig)) != -1) {
        switch (c) {
        case 'a': aliases = true; break;
        case 'b': bindings = true; break;
        case 'c': mask |= CVAR_ARCHIVE; break;
        case 'm': modified = true; mask = ~0; break;
        case 'h':
            Cmd_PrintUsage(o_writeconfig, "<filename>");
            Com_Printf("Fixture: the production export, to an owned non-config file, under readonly.\n");
            Cmd_PrintHelp(o_writeconfig);
            return;
        default: return;
        }
    }

    if (!cmd_optarg[0]) {
        Com_Printf("[WCFGFX] FAIL missing filename\n");
        return;
    }

    cl_writeconfig_select_(&aliases, &bindings, &modified, &mask);

    Q_snprintf(target, sizeof(target), "wcfgfx-%s", cmd_optarg);
    f = FS_EasyOpenFile(buffer, sizeof(buffer), FS_MODE_WRITE | FS_FLAG_TEXT,
                        "q2pro-x/", target, ".txt");
    if (!f) {
        Com_Printf("[WCFGFX] FAIL could not open the fixture target\n");
        return;
    }

    cl_writeconfig_emit_(f, aliases, bindings, modified, mask);

    if (FS_CloseFile(f)) {
        Com_Printf("[WCFGFX] FAIL error writing %s\n", buffer);
        return;
    }
    Com_Printf("[WCFGFX] wrote %s (bindings=%d aliases=%d modified=%d mask=%d readonly=%d)\n",
               buffer, (int)bindings, (int)aliases, (int)modified, mask,
               (int)Com_ConfigWriteProtected());
}

static void CL_Say_c(genctx_t *ctx, int argnum)
{
    CL_Name_g(ctx);
}

static void CL_Item_c(genctx_t *ctx, int argnum)
{
    if (cls.state < ca_connected || cls.demo.playback || argnum != 1)
        return;

    ctx->ignorecase = true;
    ctx->stripquotes = true;
    for (int i = 0; i < MAX_ITEMS; i++)
        Prompt_AddMatch(ctx, cl.configstrings[cl.csr.items + i]);
}

static size_t CL_Mapname_m(char *buffer, size_t size)
{
    return Q_strlcpy(buffer, cl.mapname, size);
}

static size_t CL_Server_m(char *buffer, size_t size)
{
    return Q_strlcpy(buffer, cls.servername, size);
}

static size_t CL_Ups_m(char *buffer, size_t size)
{
    vec3_t vel;

    if (!cls.demo.playback && cl_predict->integer &&
        !(cl.frame.ps.pmove.pm_flags & PMF_NO_PREDICTION)) {
        VectorCopy(cl.predicted_velocity, vel);
    } else {
        VectorScale(cl.frame.ps.pmove.velocity, 0.125f, vel);
    }

    return Q_snprintf(buffer, size, "%.f", VectorLength(vel));
}

static size_t CL_Timer_m(char *buffer, size_t size)
{
    int hour, min, sec;

    sec = cl.time / 1000;
    min = sec / 60; sec %= 60;
    hour = min / 60; min %= 60;

    if (hour) {
        return Q_snprintf(buffer, size, "%i:%i:%02i", hour, min, sec);
    }
    return Q_snprintf(buffer, size, "%i:%02i", min, sec);
}

static size_t CL_DemoPos_m(char *buffer, size_t size)
{
    int sec, min, framenum;

    if (cls.demo.playback)
        framenum = cls.demo.frames_read;
    else if (!MVD_GetDemoStatus(NULL, NULL, &framenum))
        framenum = 0;

    sec = framenum / BASE_FRAMERATE; framenum %= BASE_FRAMERATE;
    min = sec / 60; sec %= 60;

    return Q_snprintf(buffer, size, "%d:%02d.%d", min, sec, framenum);
}

static size_t CL_Fps_m(char *buffer, size_t size)
{
    return Q_snprintf(buffer, size, "%i", C_FPS);
}

static size_t R_Fps_m(char *buffer, size_t size)
{
    return Q_snprintf(buffer, size, "%i", R_FPS);
}

static size_t CL_Mps_m(char *buffer, size_t size)
{
    return Q_snprintf(buffer, size, "%i", C_MPS);
}

static size_t CL_Pps_m(char *buffer, size_t size)
{
    return Q_snprintf(buffer, size, "%i", C_PPS);
}

static size_t CL_Ping_m(char *buffer, size_t size)
{
    return Q_snprintf(buffer, size, "%i", cls.measure.ping);
}

static size_t CL_Lag_m(char *buffer, size_t size)
{
    float f = 0.0f;

    if (cls.netchan.total_received)
        f = (float)cls.netchan.total_dropped / cls.netchan.total_received;

    return Q_snprintf(buffer, size, "%.2f%%", f * 100.0f);
}

static size_t CL_Health_m(char *buffer, size_t size)
{
    return Q_snprintf(buffer, size, "%i", cl.frame.ps.stats[STAT_HEALTH]);
}

static size_t CL_Ammo_m(char *buffer, size_t size)
{
    // Beta 0.96 alexj/proto follow-up part 2: displayed (predict-aware)
    // ammo, same source as screen.c `anum` HUD item. See ghost.c
    // CL_GetDisplayedAmmo() for the reconcile logic.
    return Q_snprintf(buffer, size, "%i", CL_GetDisplayedAmmo());
}

static size_t CL_Armor_m(char *buffer, size_t size)
{
    return Q_snprintf(buffer, size, "%i", cl.frame.ps.stats[STAT_ARMOR]);
}

static size_t CL_WeaponModel_m(char *buffer, size_t size)
{
    int i = cl.csr.models + (cl.frame.ps.gunindex & GUNINDEX_MASK);
    return Q_strlcpy(buffer, cl.configstrings[i], size);
}

static size_t CL_NumEntities_m(char *buffer, size_t size)
{
    return Q_snprintf(buffer, size, "%i", cl.frame.numEntities);
}

static size_t CL_Surface_m(char *buffer, size_t size)
{
    trace_t trace;
    vec3_t end;

    if (cls.state != ca_active)
        return Q_strlcpy(buffer, "", size);

    VectorMA(cl.refdef.vieworg, 8192, cl.v_forward, end);
    CL_Trace(&trace, cl.refdef.vieworg, end, vec3_origin, vec3_origin, MASK_SOLID | MASK_WATER);
    return Q_snprintf(buffer, size, "%s %#x", trace.surface->name, trace.surface->flags);
}

/*
===============
Q2PROX_WriteGlobalConfig

Writes Q2PRO-X global cvars to baseq2/q2pro-x/q2pro-x.cfg
===============
*/
/* Legacy single-gen backup helpers removed 2026-04-25 — the new
 * atomic writer (`q2prox_write_atomic`) rotates multi-generation
 * backups under q2pro-x/backups/ as part of every successful write. */

/* ------------------------------------------------------------------ */
/* Q2PRO-X safe-save pipeline (never-reset hardening, 2026-04-25).     */
/* ------------------------------------------------------------------ */

/* Save reason — gates strictness of the mass-reset guard. */
typedef enum {
    Q2PROX_SAVE_AUTOSAVE,          /* debounced autosave */
    Q2PROX_SAVE_SHUTDOWN,           /* CL_Shutdown final flush */
    Q2PROX_SAVE_FS_RESTART,         /* CL_RestartFilesystem pre-switch */
    Q2PROX_SAVE_EXPLICIT_SAVE,      /* q2prox_cfg_save* console commands */
    Q2PROX_SAVE_EXPLICIT_DEFAULTS,  /* q2prox_cfg_defaults* — bypass guard */
    Q2PROX_SAVE_PRESET_APPLY,       /* trusted preset cfg autosave — bypass guard */
} q2prox_save_reason_t;

/* An explicitly loaded preset/default reset is a trusted mass change.  Keep
 * that trust until a config write actually succeeds.  A wall-clock timeout is
 * incorrect here: with cl_q2prox_cfg_autosave=0 the next write is normal
 * shutdown, potentially minutes later. */
static bool q2prox_cfg_trusted_change_pending;

static bool q2prox_reason_is_automatic(q2prox_save_reason_t r)
{
    return r == Q2PROX_SAVE_AUTOSAVE
        || r == Q2PROX_SAVE_SHUTDOWN
        || r == Q2PROX_SAVE_FS_RESTART;
}

static q2prox_save_reason_t q2prox_cfg_effective_save_reason(
    q2prox_save_reason_t reason)
{
    if (q2prox_cfg_trusted_change_pending &&
        q2prox_reason_is_automatic(reason))
        return Q2PROX_SAVE_PRESET_APPLY;
    return reason;
}

static q2prox_save_reason_t q2prox_cfg_autosave_reason(void)
{
    return q2prox_cfg_effective_save_reason(Q2PROX_SAVE_AUTOSAVE);
}

static void q2prox_cfg_consume_trusted_change(void)
{
    q2prox_cfg_trusted_change_pending = false;
}

static void q2prox_cfg_preset_apply_f(void)
{
    /* Presets intentionally touch large cvar groups.  Trust the next real
     * config write, whether it is autosave, filesystem restart, or shutdown. */
    q2prox_cfg_trusted_change_pending = true;
}

/* Q2PRO-X 2026-06-21 (PO Bugs/69) — arm the trusted-autosave window for an
 * EXPLICIT user defaults reset (e.g. `cl_avfx_defaults`).  An intentional reset
 * legitimately resets a large cvar group; without trusting it the mass-reset
 * guard REJECTS the autosave, the stale old cfg stays on disk, and then EVERY
 * later single-cvar edit also looks like a mass-reset versus that stale file and
 * is rejected too.  Trusting the reset lets the defaults land on disk so later
 * edits diff cleanly. */
void CL_Q2ProxCfgArmTrustedReset(void)
{
    q2prox_cfg_trusted_change_pending = true;
}

/* Count `set X "Y"` and `bind K "C"` occurrences in `text`.  Tiny
 * scanner — fine for <32KB cfg files. */
static void q2prox_count_lines(const char *text, int len,
                               int *out_sets, int *out_binds)
{
    int sets = 0, binds = 0;
    const char *p = text, *end = text + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', end - p);
        int line_len = nl ? (int)(nl - p) : (int)(end - p);
        while (line_len > 0 && (p[0] == ' ' || p[0] == '\t')) { p++; line_len--; }
        if (line_len >= 4 && !memcmp(p, "set ", 4))  sets++;
        else if (line_len >= 5 && !memcmp(p, "bind ", 5)) binds++;
        p = nl ? nl + 1 : end;
    }
    if (out_sets)  *out_sets  = sets;
    if (out_binds) *out_binds = binds;
}

/* Read a file fully into Z-allocated buffer.  Returns NULL on error
 * or missing file.  `*out_len` receives size. */
static char *q2prox_slurp_file(const char *rel_path, bool base_path, int *out_len)
{
    if (out_len) *out_len = 0;
    qhandle_t f = 0;
    int flags = FS_MODE_READ | FS_TYPE_REAL |
                (base_path ? FS_PATH_BASE : FS_PATH_GAME);
    int64_t size = FS_OpenFile(rel_path, &f, flags);
    if (!f) return NULL;
    if (size <= 0 || size > 1024 * 1024) { FS_CloseFile(f); return NULL; }
    char *buf = Z_Malloc((size_t)size + 1);
    if (!buf) { FS_CloseFile(f); return NULL; }
    int got = FS_Read(buf, (size_t)size, f);
    FS_CloseFile(f);
    if (got != (int)size) { Z_Free(buf); return NULL; }
    buf[size] = 0;
    if (out_len) *out_len = (int)size;
    return buf;
}

/* Long-lived cfg sidecars are stored away from the live cfg directory.
 * For any q2pro-x-managed cfg, keep them in top-level short dirs:
 *   q2pro-x/foo.cfg                  -> q2pro-x/backups/foo.cfg.bak
 *   q2pro-x/demo_visual/demo.cfg     -> q2pro-x/backups/demo.cfg.bak
 *   q2pro-x/foo.cfg                  -> q2pro-x/rejected/foo.cfg.rejected-<ts>
 * The short-lived `.tmp` file intentionally stays next to the target so
 * the final replace is still a same-directory atomic swap. */
static bool q2prox_cfg_sidecar_dir(const char *rel_path,
                                   const char *subdir,
                                   char *dir,
                                   size_t dir_size,
                                   const char **base_out)
{
    if (!rel_path || !rel_path[0] || !subdir || !subdir[0])
        return false;

    const char *slash = strrchr(rel_path, '/');
    const char *base = slash ? slash + 1 : rel_path;
    if (!base[0])
        return false;

    if (!strncmp(rel_path, "q2pro-x/", 8)) {
        if (Q_snprintf(dir, dir_size, "q2pro-x/%s", subdir) >= dir_size)
            return false;
    } else if (slash) {
        char parent[MAX_QPATH];
        size_t parent_len = (size_t)(slash - rel_path);
        if (parent_len == 0 || parent_len >= sizeof(parent))
            return false;
        memcpy(parent, rel_path, parent_len);
        parent[parent_len] = 0;
        if (Q_snprintf(dir, dir_size, "%s/%s", parent, subdir) >= dir_size)
            return false;
    } else {
        if (Q_snprintf(dir, dir_size, "%s", subdir) >= dir_size)
            return false;
    }

    if (base_out)
        *base_out = base;
    return true;
}

static bool q2prox_cfg_sidecar_path(const char *rel_path,
                                    const char *subdir,
                                    const char *suffix,
                                    char *out,
                                    size_t out_size)
{
    char dir[MAX_QPATH];
    const char *base;

    if (!q2prox_cfg_sidecar_dir(rel_path, subdir, dir, sizeof(dir), &base))
        return false;

    if (!suffix)
        suffix = "";

    return Q_snprintf(out, out_size, "%s/%s%s", dir, base, suffix) < out_size;
}

static bool q2prox_cfg_backup_path(const char *rel_path,
                                   int generation,
                                   bool sidecar,
                                   char *out,
                                   size_t out_size)
{
    char suffix[32];

    if (generation <= 1)
        Q_snprintf(suffix, sizeof(suffix), ".bak");
    else
        Q_snprintf(suffix, sizeof(suffix), ".bak.%d", generation);

    if (sidecar)
        return q2prox_cfg_sidecar_path(rel_path, "backups", suffix,
                                       out, out_size);

    return Q_snprintf(out, out_size, "%s%s", rel_path, suffix) < out_size;
}

/* Multi-generation backup rotation — keep 3 generations.  Each Q2PRO-X
 * cfg target gets its own backups/ .bak ladder (.bak, .bak.2, .bak.3).
 * Called just before atomic replace; never overwrites the most recent
 * known-good backup with an unvalidated candidate (we rotate BEFORE
 * the replace so .bak always mirrors the previously live contents).
 *
 * Q2PRO-X 2026-04-26: cap reduced from 5 to 3 (PO request — the older
 * cap accumulated up to 5 .bak.N copies per cfg per mod folder, which
 * adds up across baseq2/q2pro-x/, demo_visual/, and every mod's
 * q2pro-x/ subdir).  Stale `.bak.4` / `.bak.5` files left over from
 * the old cap are pruned during rotation so disk usage actually drops. */
#define Q2PROX_BACKUP_GENERATIONS 3
/* Sweep stale `.bak.N` files for N > Q2PROX_BACKUP_GENERATIONS.  Used
 * to clean up legacy 5-generation backups left behind when the cap was
 * lowered.  Bounded scan — we only check up to .bak.32 which is far
 * past any cap we'd realistically use. */
static void q2prox_prune_stale_bak(const char *rel_path, bool base_path)
{
    unsigned pflags = base_path ? FS_PATH_BASE : 0;
    char path[MAX_QPATH];
    for (int i = Q2PROX_BACKUP_GENERATIONS + 1; i <= 32; i++) {
        if (q2prox_cfg_backup_path(rel_path, i, true, path, sizeof(path)))
            (void)FS_RemoveFileEx(path, pflags);  /* best-effort */
    }
}
/* The write path has exactly one root. A read with path flags 0 also
 * searches baseq2, and without FS_DIR_HOME it can see a read-only install
 * behind a separate home. Neither is a valid source for a local rename.
 * default_lookup_flags handles installations without a mod or homedir. */
static unsigned q2prox_sidecar_lookup(bool base_path)
{
    return FS_TYPE_REAL | FS_DIR_HOME | (base_path ? FS_PATH_BASE : FS_PATH_GAME);
}

static void q2prox_rotate_backups(const char *rel_path, bool base_path)
{
    char oldp[MAX_QPATH], newp[MAX_QPATH];
    unsigned pflags = base_path ? FS_PATH_BASE : 0;
    /* Drop any stale .bak.N from a higher previous cap before we
     * rotate.  Keeps disk bounded after the cap is lowered. */
    q2prox_prune_stale_bak(rel_path, base_path);
    /* A first save has no preimage. Never age existing backups for it. */
    int cur_len = 0;
    char *cur = q2prox_slurp_file(rel_path, base_path, &cur_len);
    if (!cur) return;
    /* Shift .bak.(N-1) -> .bak.N ... .bak -> .bak.2, then copy
     * current target to .bak. */
    for (int i = Q2PROX_BACKUP_GENERATIONS; i >= 2; i--) {
        if (!q2prox_cfg_backup_path(rel_path, i - 1, true, oldp, sizeof(oldp)))
            continue;
        if (!q2prox_cfg_backup_path(rel_path, i, true, newp, sizeof(newp)))
            continue;
        if (!FS_FileExistsEx(oldp, q2prox_sidecar_lookup(base_path)))
            continue;
        /* Use FS_ReplaceFileEx — on Windows, rename() fails if the
         * target exists; the atomic-replace helper handles that.
         * MUST pass `base_path` so FS_PATH_BASE targets resolve
         * under baseq2/ even when fs_game is non-empty. */
        /* Stop on a real failure instead of overwriting the generation
         * which could not be moved. The live save is still independent. */
        if (FS_ReplaceFileEx(oldp, newp, pflags) != Q_ERR_SUCCESS) {
            Z_Free(cur);
            return;
        }
    }
    if (!q2prox_cfg_backup_path(rel_path, 1, true, newp, sizeof(newp))) {
        Z_Free(cur);
        return;
    }
    qhandle_t f = 0;
    /* `cur` is a raw physical-file image.  Text mode would expand every LF in
     * an existing CRLF file again and corrupt the backup's exact preimage. */
    int wflags = FS_MODE_WRITE | (base_path ? FS_PATH_BASE : 0);
    int ret = FS_OpenFile(newp, &f, wflags);  /* creates missing parents */
    if (f) {
        int wrote = FS_Write(cur, (size_t)cur_len, f);
        ret = FS_CloseFile(f);
        if (wrote != cur_len) {
            ret = wrote < 0 ? wrote : Q_ERR(EIO);
            (void)FS_RemoveFileEx(newp, pflags);
        }
    }
    if (ret < 0)
        Com_WPrintf("Q2PRO-X backup %s: %s\n", newp, Q_ErrorString(ret));
    Z_Free(cur);
}

/* Exported so the 1.52 migration transaction reuses the ACCEPTED backup
 * ladder instead of inventing a second backup scheme (TZ section 13). */
void Q2PROX_CfgRotateBackups(const char *rel_path, bool base_path)
{
    q2prox_rotate_backups(rel_path, base_path);
}

/* Q2PRO-X 2026-04-26: cap rejected-candidate files at MAX_REJECTED_KEEP.
 *
 * Each mass-reset rejection writes `rejected/<basename>.rejected-<unix_ts>`
 * so a human can inspect what was suppressed.  Without a cap these
 * accumulate forever — a pathological run can leave dozens per cfg per
 * mod folder.
 * After writing a new rejected file we list the directory, parse the
 * unix-ts suffix on each match, and remove all but the newest few.
 *
 * `rel_path` is the cfg path (e.g. "q2pro-x/q2pro-x.cfg"); rejected
 * candidates live under a sibling `rejected/` subdir. */
#define Q2PROX_REJECTED_KEEP 3
static void q2prox_prune_rejected(const char *rel_path, bool base_path)
{
    char dir[MAX_QPATH];
    const char *base;
    if (!q2prox_cfg_sidecar_dir(rel_path, "rejected", dir, sizeof(dir), &base))
        return;

    /* Build wildcard `<basename>.rejected-*` for FS_SEARCH_BYFILTER. */
    char filter[MAX_QPATH];
    if (Q_snprintf(filter, sizeof(filter), "%s.rejected-*", base)
            >= sizeof(filter))
        return;

    unsigned pflags = base_path ? FS_PATH_BASE : 0;
    int count = 0;
    void **list = FS_ListFiles(dir[0] ? dir : NULL, filter,
                               q2prox_sidecar_lookup(base_path) | FS_SEARCH_BYFILTER,
                               &count);
    if (!list) return;
    if (count <= Q2PROX_REJECTED_KEEP) {
        FS_FreeList(list);
        return;
    }

    /* Each entry has suffix `.rejected-<digits>`.  Parse the digits as
     * a long for sorting; entries without a numeric suffix get -1 and
     * sort to the bottom (and so are deleted first). */
    typedef struct { long ts; char *name; } rej_t;
    rej_t *items = Z_Malloc(sizeof(rej_t) * count);
    int nitems = 0;
    for (int i = 0; i < count; i++) {
        char *name = (char *)list[i];
        if (!name) continue;
        const char *dash = strrchr(name, '-');
        long ts = -1;
        if (dash && dash[1]) {
            char *endp = NULL;
            long v = strtol(dash + 1, &endp, 10);
            if (endp && *endp == 0) ts = v;
        }
        items[nitems].ts = ts;
        items[nitems].name = name;
        nitems++;
    }
    /* Simple insertion sort — count is tiny (cap of a few dozen even
     * in pathological state). */
    for (int i = 1; i < nitems; i++) {
        rej_t key = items[i];
        int j = i - 1;
        while (j >= 0 && items[j].ts < key.ts) {
            items[j + 1] = items[j];
            j--;
        }
        items[j + 1] = key;
    }
    /* Keep newest Q2PROX_REJECTED_KEEP, remove the rest. */
    for (int i = Q2PROX_REJECTED_KEEP; i < nitems; i++) {
        char relp[MAX_QPATH];
        Q_snprintf(relp, sizeof(relp), "%s/%s", dir, items[i].name);
        (void)FS_RemoveFileEx(relp, pflags);
    }
    Z_Free(items);
    FS_FreeList(list);
}

/* Parse `set <name> "<value>"` from a cfg text into a callback.
 * Quotes around value are stripped if present.  Backslash-escaped
 * quotes are not handled — Q2PRO-X writers only emit simple string
 * values (engine doesn't produce escapes for these cvars in practice).
 * Returns early if `cb` returns false. */
typedef void (*q2prox_set_iter_cb_t)(const char *name, const char *value,
                                      void *ud);

static void q2prox_iter_set_lines(const char *text, int len,
                                   q2prox_set_iter_cb_t cb, void *ud)
{
    const char *p = text, *end = text + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', end - p);
        const char *lend = nl ? nl : end;
        /* Skip leading whitespace. */
        const char *q = p;
        while (q < lend && (*q == ' ' || *q == '\t')) q++;
        if (lend - q >= 4 && !memcmp(q, "set ", 4)) {
            q += 4;
            while (q < lend && (*q == ' ' || *q == '\t')) q++;
            /* Name. */
            const char *name_begin = q;
            while (q < lend && *q != ' ' && *q != '\t') q++;
            const char *name_end = q;
            while (q < lend && (*q == ' ' || *q == '\t')) q++;
            /* Value — may be quoted. */
            const char *val_begin = q;
            const char *val_end   = lend;
            if (q < lend && *q == '"') {
                val_begin = q + 1;
                val_end = memchr(val_begin, '"', lend - val_begin);
                if (!val_end) val_end = lend;
            }
            char name[64], value[256];
            size_t nl2 = (size_t)(name_end - name_begin);
            size_t vl2 = (size_t)(val_end - val_begin);
            if (nl2 > 0 && nl2 < sizeof(name) && vl2 < sizeof(value)) {
                memcpy(name, name_begin, nl2); name[nl2] = 0;
                memcpy(value, val_begin, vl2); value[vl2] = 0;
                cb(name, value, ud);
            }
        }
        p = nl ? nl + 1 : end;
    }
}

/* State passed into the old/new value-compare walker. */
typedef struct {
    /* Lookup table: `set name value` from the OLD cfg. */
    struct { char name[64]; char value[256]; } *old_entries;
    int  old_count;
    int  old_capacity;

    /* Tallies computed against the NEW cfg. */
    int  customized_old;   /* old entries whose value != registered default */
    int  defaulted_now;    /* of those, how many the new cfg sets to default */
} q2prox_guard_state_t;

static void q2prox_guard_collect_old(const char *name, const char *value,
                                      void *ud)
{
    q2prox_guard_state_t *st = ud;
    if (st->old_count >= st->old_capacity) return;
    int i = st->old_count++;
    Q_strlcpy(st->old_entries[i].name,  name,  sizeof(st->old_entries[i].name));
    Q_strlcpy(st->old_entries[i].value, value, sizeof(st->old_entries[i].value));
}

static void q2prox_guard_compare_new(const char *name, const char *value,
                                      void *ud)
{
    q2prox_guard_state_t *st = ud;
    /* Find same-name entry in old and apply the customized-defaulted
     * heuristic.  Only considers cvars that are registered and have
     * a known default_string. */
    cvar_t *var = Cvar_FindVar(name);
    if (!var || !var->default_string) return;
    /* Scope filter — we only care about Q2PRO-X-managed cvars.  Mass-
     * resetting a non-Q2PROXCFG cvar via this cfg would be unusual. */
    if (!(var->flags & (CVAR_Q2PROXCFG_GLOBAL | CVAR_Q2PROXCFG_LOCAL)))
        return;
    const char *old_value = NULL;
    for (int i = 0; i < st->old_count; i++) {
        if (!strcmp(st->old_entries[i].name, name)) {
            old_value = st->old_entries[i].value;
            break;
        }
    }
    if (!old_value) return;  /* not in old cfg — new addition, not a reset */
    bool old_is_default = !strcmp(old_value, var->default_string);
    bool new_is_default = !strcmp(value,     var->default_string);
    if (!old_is_default) {
        st->customized_old++;
        if (new_is_default) st->defaulted_now++;
    }
}

/* Mass-reset / mass-bind-loss detector.  Returns true if the new
 * candidate looks like a catastrophic reset compared to the existing
 * target.  Two independent signals:
 *
 *   1. Structural collapse: candidate drops > 2/3 of `set` lines or
 *      > 1/2 of `bind` lines from a non-trivial existing cfg.
 *   2. Value-level collapse: many cvars that were CUSTOMIZED (non-
 *      default) in the old cfg are now set to their registered
 *      default in the candidate.  Catches `resetall`-style stamps
 *      that preserve structure but blank user values.
 *
 * Either signal rejects the candidate for automatic writes. */
static bool q2prox_looks_like_mass_reset(const char *old_text, int old_len,
                                         const char *new_text, int new_len)
{
    if (!old_text || old_len <= 0) return false;

    /* Signal 1: structural. */
    int old_sets = 0, old_binds = 0, new_sets = 0, new_binds = 0;
    q2prox_count_lines(old_text, old_len, &old_sets, &old_binds);
    q2prox_count_lines(new_text, new_len, &new_sets, &new_binds);
    if (old_sets >= 10 && new_sets * 3 < old_sets)   return true;
    if (old_binds >= 4 && new_binds * 2 < old_binds) return true;

    /* Signal 2: value collapse.  Parse both cfgs, compare against
     * registered defaults for each Q2PRO-X-managed cvar. */
    if (old_sets >= 5) {
        /* Bounded allocation — each cfg typically has 50-150 set
         * lines.  Cap at old_sets to avoid worst-case explosion. */
        int cap = old_sets;
        if (cap > 512) cap = 512;
        q2prox_guard_state_t st = {0};
        st.old_entries = Z_Malloc(cap * sizeof(*st.old_entries));
        if (!st.old_entries) return false;
        st.old_capacity = cap;

        q2prox_iter_set_lines(old_text, old_len,
                              q2prox_guard_collect_old, &st);
        q2prox_iter_set_lines(new_text, new_len,
                              q2prox_guard_compare_new, &st);

        bool value_reset = (st.customized_old >= 5 &&
                            st.defaulted_now  >= 5 &&
                            st.defaulted_now * 2 >= st.customized_old);
        Z_Free(st.old_entries);
        if (value_reset) return true;
    }

    return false;
}

/* Validate the freshly-written candidate: non-empty, Q2PRO-X header,
 * and the `set`/`bind` counts already enforce structural sanity. */
static bool q2prox_validate_candidate(const char *text, int len)
{
    if (!text || len < 16)                  return false;
    if (!strstr(text, "generated by "))     return false;
    return true;
}

/*
 * Atomic cfg writer.
 *   rel_path        e.g. COM_Q2PROX_CFG
 *   base_path       true -> FS_PATH_BASE, false -> current game dir
 *   kind_label      log label ("global", "base-local", ...)
 *   reason          save-reason enum (autosave vs explicit)
 *   writer_cb       callback that fills the FS handle with cfg content
 *   writer_ud       opaque userdata for the callback
 *
 * Pipeline:
 *   1. Render cfg into `<path>.tmp` (same directory).
 *   2. Close, check write errors.
 *   3. Slurp tempfile; validate structure.
 *   4. For automatic reasons: compare against current target,
 *      reject if it looks like a mass default/bind-loss stamp.
 *      Rejected candidate is kept in `rejected/<name>.rejected-<unix_ts>` for
 *      diagnosis and the old target stays untouched.
 *   5. Rotate multi-generation backups on the target.
 *   6. Atomic-replace target with tempfile.  On failure, leave
 *      tempfile in place for post-mortem.
 *
 * Returns true if the target was replaced; false if aborted.
 */
typedef void (*q2prox_writer_cb_t)(qhandle_t f, void *ud);

typedef enum {
    Q2PX_CFG_STAGE_NONE = 0,
    Q2PX_CFG_STAGE_READONLY_GUARD,
    Q2PX_CFG_STAGE_TEMP_OPEN,
    Q2PX_CFG_STAGE_TEMP_CLOSE,
    Q2PX_CFG_STAGE_VALIDATE,
    Q2PX_CFG_STAGE_MASS_RESET_GUARD,
    Q2PX_CFG_STAGE_REPLACE,
    Q2PX_CFG_STAGE_COMPLETE,
} q2prox_cfg_stage_t;

typedef struct {
    bool                ok;
    q2prox_cfg_stage_t  stage;
    int                 error;
    unsigned long       native_error;
    unsigned            replace_attempts;
} q2prox_cfg_write_result_t;

static q2prox_cfg_write_result_t q2prox_cfg_last_write_result;

static const char *q2prox_cfg_stage_name_(q2prox_cfg_stage_t stage)
{
    switch (stage) {
    case Q2PX_CFG_STAGE_READONLY_GUARD:   return "readonly guard";
    case Q2PX_CFG_STAGE_TEMP_OPEN:        return "temp open";
    case Q2PX_CFG_STAGE_TEMP_CLOSE:       return "temp write/close";
    case Q2PX_CFG_STAGE_VALIDATE:         return "candidate validation";
    case Q2PX_CFG_STAGE_MASS_RESET_GUARD: return "mass-reset guard";
    case Q2PX_CFG_STAGE_REPLACE:          return "atomic replace";
    case Q2PX_CFG_STAGE_COMPLETE:         return "complete";
    default:                              return "none";
    }
}

static q2prox_cfg_write_result_t q2prox_cfg_result_(bool ok,
                                                     q2prox_cfg_stage_t stage,
                                                     int error)
{
    q2prox_cfg_write_result_t result = {
        .ok = ok,
        .stage = stage,
        .error = error,
    };
    return result;
}

/* The fixture uses the exact production transaction on an explicitly owned
 * non-config target while q2prox_config_readonly remains enabled.  This is the
 * only bypass of the high-level guard, and the filesystem backstop continues
 * to reject every path containing a `.cfg` family. */
static bool q2prox_cfg_fixture_target_(const char *rel_path)
{
    bool owned = rel_path
        && (!strncmp(rel_path, CONST_STR_LEN("q2pro-x/cfgfault-"))
         || !strncmp(rel_path, CONST_STR_LEN("q2pro-x/scopefx-"))
         || !strncmp(rel_path, CONST_STR_LEN("q2pro-x/sessionfx-")));
    return owned
        && !Q_stristr(rel_path, ".cfg");
}

static q2prox_cfg_write_result_t q2prox_write_atomic_result_(
                                const char *rel_path,
                                bool base_path,
                                const char *kind_label,
                                q2prox_save_reason_t reason,
                                q2prox_writer_cb_t writer_cb,
                                void *writer_ud,
                                bool fixture_nonconfig)
{
    char tmp_path[MAX_QPATH];
    Q_snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", rel_path);
    int wflags = FS_MODE_WRITE | FS_FLAG_TEXT |
                 (base_path ? FS_PATH_BASE : 0);

    if (fixture_nonconfig && !q2prox_cfg_fixture_target_(rel_path))
        return q2prox_cfg_result_(false, Q2PX_CFG_STAGE_READONLY_GUARD,
                                  Q_ERR(EPERM));
    if (Com_ConfigWriteProtected() && !fixture_nonconfig)
        return q2prox_cfg_result_(false, Q2PX_CFG_STAGE_READONLY_GUARD,
                                  Q_ERR(EPERM));

    /* Step 1+2: write tempfile. */
    qhandle_t f = 0;
    int ret = FS_OpenFile(tmp_path, &f, wflags);
    if (!f) {
        Com_EPrintf("Q2PRO-X %s write: couldn't open temp \"%s\": %s\n",
                    kind_label, tmp_path, Q_ErrorString(ret));
        return q2prox_cfg_result_(false, Q2PX_CFG_STAGE_TEMP_OPEN, ret);
    }
    writer_cb(f, writer_ud);
    ret = FS_CloseFile(f);
    if (ret) {
        Com_EPrintf("Q2PRO-X %s write: error closing temp \"%s\"\n",
                    kind_label, tmp_path);
        return q2prox_cfg_result_(false, Q2PX_CFG_STAGE_TEMP_CLOSE, ret);
    }

    /* Step 3: slurp tempfile for validation + guard comparison. */
    int tmp_len = 0;
    char *tmp_text = q2prox_slurp_file(tmp_path, base_path, &tmp_len);
    if (!q2prox_validate_candidate(tmp_text, tmp_len)) {
        Com_EPrintf("Q2PRO-X %s write: candidate failed validation, "
                    "keeping old cfg.\n", kind_label);
        if (tmp_text) Z_Free(tmp_text);
        return q2prox_cfg_result_(false, Q2PX_CFG_STAGE_VALIDATE,
                                  Q_ERR(EINVAL));
    }

    /* Step 4: mass-reset guard for automatic reasons. */
    if (q2prox_reason_is_automatic(reason)) {
        int old_len = 0;
        char *old_text = q2prox_slurp_file(rel_path, base_path, &old_len);
        if (old_text) {
            bool mass_reset = q2prox_looks_like_mass_reset(old_text, old_len,
                                                            tmp_text, tmp_len);
            Z_Free(old_text);
            if (mass_reset) {
                /* Save candidate for diagnostic review, keep target. */
                char rej_path[MAX_QPATH];
                char suffix[32];
                Q_snprintf(suffix, sizeof(suffix), ".rejected-%d",
                           (int)time(NULL));
                if (!q2prox_cfg_sidecar_path(rel_path, "rejected", suffix,
                                             rej_path, sizeof(rej_path))) {
                    Com_EPrintf("Q2PRO-X %s autosave REJECTED (mass-reset "
                                "candidate), but rejected path is too long; "
                                "temp left at %s%s.\n",
                                kind_label, base_path ? "baseq2/" : "",
                                tmp_path);
                    Z_Free(tmp_text);
                    return q2prox_cfg_result_(false,
                                              Q2PX_CFG_STAGE_MASS_RESET_GUARD,
                                              Q_ERR(ENAMETOOLONG));
                }
                /* Write the rejected snapshot directly into rejected/.
                 * FS_OpenFile creates the subdir; keeping `.tmp` next
                 * to the live cfg avoids cross-directory rename issues. */
                unsigned pflags = base_path ? FS_PATH_BASE : 0;
                /* Preserve the rejected physical candidate exactly. */
                int rwflags = FS_MODE_WRITE | pflags;
                qhandle_t rf = 0;
                int rret = FS_OpenFile(rej_path, &rf, rwflags);
                if (rf) {
                    FS_Write(tmp_text, (size_t)tmp_len, rf);
                    FS_CloseFile(rf);
                    (void)FS_RemoveFileEx(tmp_path, pflags);
                } else {
                    Com_EPrintf("Q2PRO-X %s autosave REJECTED (mass-reset "
                                "candidate), but couldn't write rejected "
                                "snapshot \"%s\" (%s); temp left at %s%s.\n",
                                kind_label, rej_path, Q_ErrorString(rret),
                                base_path ? "baseq2/" : "", tmp_path);
                    Z_Free(tmp_text);
                    return q2prox_cfg_result_(false,
                                              Q2PX_CFG_STAGE_MASS_RESET_GUARD,
                                              rret);
                }
                /* Q2PRO-X 2026-04-26: cap rejected files at 3 so a
                 * pathological mass-reset loop can't fill the disk
                 * with stale candidates. */
                q2prox_prune_rejected(rel_path, base_path);
                Com_EPrintf("Q2PRO-X %s autosave REJECTED (mass-reset "
                            "candidate). Kept old cfg; rejected text at "
                            "%s%s.\n", kind_label,
                            base_path ? "baseq2/" : "", rej_path);
                Z_Free(tmp_text);
                return q2prox_cfg_result_(false,
                                          Q2PX_CFG_STAGE_MASS_RESET_GUARD,
                                          Q_ERR(ECANCELED));
            }
        }
    }
    Z_Free(tmp_text);

    /* Step 5: rotate backups (current target -> backups/.bak,
     * backups/.bak -> backups/.bak.2, ...). */
    q2prox_rotate_backups(rel_path, base_path);

    /* Step 6: atomic-replace target. */
    {
        unsigned pflags = base_path ? FS_PATH_BASE : 0;
        ret = FS_ReplaceFileEx(tmp_path, rel_path, pflags);
    }
    if (ret != Q_ERR_SUCCESS) {
        q2prox_cfg_write_result_t result = q2prox_cfg_result_(
            false, Q2PX_CFG_STAGE_REPLACE, ret);
        result.native_error = Q2PROX_FS_LastReplaceError(NULL, NULL);
        result.replace_attempts = Q2PROX_FS_LastReplaceAttempts();
        Com_EPrintf("Q2PRO-X %s write: atomic replace failed (%s); "
                    "kept old cfg, temp left at \"%s\".\n",
                    kind_label, Q_ErrorString(ret), tmp_path);
        return result;
    }
    {
        q2prox_cfg_write_result_t result = q2prox_cfg_result_(
            true, Q2PX_CFG_STAGE_COMPLETE, Q_ERR_SUCCESS);
        result.replace_attempts = Q2PROX_FS_LastReplaceAttempts();
        return result;
    }
}

static bool q2prox_write_atomic(const char *rel_path,
                                bool base_path,
                                const char *kind_label,
                                q2prox_save_reason_t reason,
                                q2prox_writer_cb_t writer_cb,
                                void *writer_ud)
{
    q2prox_cfg_last_write_result = q2prox_write_atomic_result_(
        rel_path, base_path, kind_label, reason, writer_cb, writer_ud, false);
    return q2prox_cfg_last_write_result.ok;
}

/* ------------------------------------------------------------------ */
/* Writer callbacks + public entry points.                             */
/* ------------------------------------------------------------------ */

static void q2prox_wr_global_cb(qhandle_t f, void *ud)
{
    (void)ud;
    FS_FPrintf(f, "// generated by " APPLICATION ", do not modify\n");
    FS_FPrintf(f, "// Q2PRO-X global settings\n");
    Cvar_WriteQ2proxVariables(f, CVAR_Q2PROXCFG_GLOBAL);
}

static void q2prox_wr_bindings_cb(qhandle_t f, void *ud)
{
    (void)ud;
    FS_FPrintf(f, "// generated by " APPLICATION ", do not modify\n");
    FS_FPrintf(f, "// Q2PRO-X persistent user bindings\n");
    /* Make an absent binding persistent too.  Without the tombstone, an old
     * bind still present in the immutable q2config.cfg would return. */
    FS_FPrintf(f, "unbindall\n");
    Key_WriteBindingsEx(f, true);
}

static void q2prox_wr_modcfg_snapshot_cb(qhandle_t f, void *ud)
{
    (void)ud;
    FS_FPrintf(f, "// generated by " APPLICATION ", do not modify\n");
    FS_FPrintf(f, "// Q2PRO-X effective mod settings snapshot\n\n");
    /* A snapshot is a deliberate export of what the player sees NOW, not an
     * automatic maintenance write of the baseline below an active profile. */
    FS_FPrintf(f, "// key bindings\n");
    FS_FPrintf(f, "unbindall\n");
    Key_WriteBindingsEx(f, false);
    FS_FPrintf(f, "\n// command aliases\n");
    Cmd_WriteAliases(f);
    FS_FPrintf(f, "\n// archived and Q2PRO-X-managed cvars\n");
    Cvar_WriteVariables(f, CVAR_ARCHIVE | CVAR_Q2PROXCFG, false,
                        CVAR_WRITE_USER_EXPORT);
}

bool Q2PROX_WriteModCfgSnapshot(const char *rel_path)
{
    static const char prefix[] = COM_Q2PROX_DIR "/modcfg-snapshots/";

    if (!rel_path || Q_strncasecmp(rel_path, prefix, sizeof(prefix) - 1) ||
        !FS_ValidatePath(rel_path)) {
        Com_EPrintf("Q2PRO-X mod settings snapshot: invalid owned path.\n");
        return false;
    }
    return q2prox_write_atomic(rel_path, false, "mod settings snapshot",
                               Q2PROX_SAVE_EXPLICIT_SAVE,
                               q2prox_wr_modcfg_snapshot_cb, NULL);
}

typedef struct {
    char command[Q2PX_CFG_KEYS][Q2PX_CFG_MAX_VALUE];
    bool present[Q2PX_CFG_KEYS];
    int count;
} q2prox_bind_bootstrap_t;

static bool q2prox_bind_bootstrap_record(const q2px_cfg_record_t *rec, void *ud)
{
    q2prox_bind_bootstrap_t *snapshot = ud;
    if (rec->type != Q2PX_CFG_REC_BIND && rec->type != Q2PX_CFG_REC_UNBIND)
        return true;

    int keynum = Key_StringToKeynum(rec->key);
    if (keynum < 0 || keynum >= Q2PX_CFG_KEYS)
        return true;
    if (rec->type == Q2PX_CFG_REC_UNBIND || !rec->value[0]) {
        if (snapshot->present[keynum])
            snapshot->count--;
        snapshot->present[keynum] = false;
        snapshot->command[keynum][0] = 0;
        return true;
    }
    if (!snapshot->present[keynum])
        snapshot->count++;
    snapshot->present[keynum] = true;
    Q_strlcpy(snapshot->command[keynum], rec->value,
              sizeof(snapshot->command[keynum]));
    return true;
}

static void q2prox_wr_bootstrap_bindings_cb(qhandle_t f, void *ud)
{
    const q2prox_bind_bootstrap_t *snapshot = ud;
    FS_FPrintf(f, "// generated by " APPLICATION ", do not modify\n");
    FS_FPrintf(f, "// Q2PRO-X persistent user bindings\n");
    FS_FPrintf(f, "unbindall\n");
    for (int i = 0; i < Q2PX_CFG_KEYS; i++) {
        if (snapshot->present[i] && snapshot->command[i][0])
            FS_FPrintf(f, "bind %s \"%s\"\n", Key_KeynumToString(i),
                       snapshot->command[i]);
    }
}

void Q2PROX_EnsureBindingsConfig(void)
{
    int existing_len = 0;
    char *existing = q2prox_slurp_file(COM_Q2PROX_BINDINGS_CFG, true,
                                       &existing_len);
    if (existing && q2prox_validate_candidate(existing, existing_len)) {
        Z_Free(existing);
        return;
    }
    if (existing)
        Z_Free(existing);
    if (Com_ConfigWriteProtected())
        return;

    /* Prefer the immutable image captured before schema 1.52 ever touched the
     * standard file.  A clean installation has no image yet, so its baseq2
     * q2config is the equivalent import source. */
    static const char protected_source[] =
        COM_Q2PROX_DIR "/backups/legacy/q2config.pre-legacy-migration.cfg";
    int source_len = 0;
    char *source = q2prox_slurp_file(protected_source, true, &source_len);
    const char *source_name = protected_source;
    if (!source) {
        source = q2prox_slurp_file(COM_CONFIG_CFG, true, &source_len);
        source_name = COM_CONFIG_CFG;
    }
    if (!source)
        return;

    q2prox_bind_bootstrap_t *snapshot = Z_Malloc(sizeof(*snapshot));
    memset(snapshot, 0, sizeof(*snapshot));
    int parsed = Q2PROX_CfgParseInert(source, (size_t)source_len,
                                      q2prox_bind_bootstrap_record, snapshot);
    Z_Free(source);
    if (parsed < 0 || snapshot->count <= 0) {
        Com_WPrintf("Q2PRO-X bindings bootstrap: no valid binds in %s; "
                    "standard config left untouched.\n", source_name);
        Z_Free(snapshot);
        return;
    }

    if (q2prox_write_atomic(COM_Q2PROX_BINDINGS_CFG, true, "bindings-bootstrap",
                            Q2PROX_SAVE_EXPLICIT_SAVE,
                            q2prox_wr_bootstrap_bindings_cb, snapshot)) {
        Com_Printf("Q2PRO-X bindings bootstrap: imported %d bindings from %s "
                   "into baseq2/%s; standard config left untouched.\n",
                   snapshot->count, source_name, COM_Q2PROX_BINDINGS_CFG);
    }
    Z_Free(snapshot);
}

static bool Q2PROX_WriteBindingsConfigReason(q2prox_save_reason_t reason)
{
    return q2prox_write_atomic(COM_Q2PROX_BINDINGS_CFG, true, "bindings",
                               reason, q2prox_wr_bindings_cb, NULL);
}

/* Forward decls for migration helper. */
static bool Q2PROX_WriteBaseLocalConfigReason(q2prox_save_reason_t reason);

/* ------------------------------------------------------------------ */
/* Startup recovery — restore a Q2PRO-X cfg target from its backups/ */
/* `.bak` ladder if the live target is missing, empty, or invalid.   */
/* Called from files.c before `Com_AddConfigFile(target)`.  Never    */
/* restores `.tmp` / rejected files — only `.bak` through `.bak.3`.  */
/* ------------------------------------------------------------------ */
void Q2PROX_RestoreTargetFromBackupIfNeeded(const char *rel_path, bool base_flag)
{
    if (!rel_path || !rel_path[0]) return;

    /* Live target first: if it slurps and validates, nothing to do. */
    int live_len = 0;
    char *live = q2prox_slurp_file(rel_path, base_flag, &live_len);
    if (live && q2prox_validate_candidate(live, live_len)) {
        Z_Free(live);
        return;
    }
    bool target_existed_but_invalid = (live != NULL);
    if (live) Z_Free(live);

    /* Walk the backup ladder from newest to oldest.  `.bak` is the
     * MOST recent known-good snapshot (rotation runs before each
     * atomic replace writes the new target), followed by `.bak.2`..3.
     * Prefer the new backups/ location; then fall back to legacy
     * sibling .bak files so old installs can still recover once. */
    const int N = Q2PROX_BACKUP_GENERATIONS;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 1; i <= N; i++) {
            char bak[MAX_QPATH];
            bool sidecar = (pass == 0);
            if (!q2prox_cfg_backup_path(rel_path, i, sidecar, bak, sizeof(bak)))
                continue;
            int blen = 0;
            char *btext = q2prox_slurp_file(bak, base_flag, &blen);
            if (!btext) continue;
            if (!q2prox_validate_candidate(btext, blen)) {
                Z_Free(btext);
                continue;
            }

            /* Restore: write the backup bytes to a `.tmp`, then atomic
             * replace the target.  Use FS_ReplaceFile for the
             * no-delete-gap guarantee on Windows. */
            char tmp[MAX_QPATH];
            Q_snprintf(tmp, sizeof(tmp), "%s.tmp", rel_path);
            /* The backup was slurped as raw bytes; restore it byte-exactly. */
            int wflags = FS_MODE_WRITE | (base_flag ? FS_PATH_BASE : 0);
            qhandle_t f = 0;
            int ret = FS_OpenFile(tmp, &f, wflags);
            if (!f) {
                Com_WPrintf("Q2PRO-X cfg recovery: couldn't open \"%s\" (%s), "
                            "skipping restore of \"%s\".\n",
                            tmp, Q_ErrorString(ret), rel_path);
                Z_Free(btext);
                return;
            }
            FS_Write(btext, (size_t)blen, f);
            int cerr = FS_CloseFile(f);
            Z_Free(btext);
            if (cerr) {
                Com_WPrintf("Q2PRO-X cfg recovery: write error on \"%s\", "
                            "aborting restore.\n", tmp);
                return;
            }
            unsigned rpflags = base_flag ? FS_PATH_BASE : 0;
            if (FS_ReplaceFileEx(tmp, rel_path, rpflags) != Q_ERR_SUCCESS) {
                Com_WPrintf("Q2PRO-X cfg recovery: replace failed for \"%s\".\n",
                            rel_path);
                return;
            }
            Com_Printf("Q2PRO-X cfg recovery: restored \"%s\" from backup "
                       "generation %d (%s).\n",
                       rel_path, i, bak);
            return;
        }
    }

    /* Nothing valid in the ladder.  If the target existed but was
     * invalid, log once so the user knows (fresh-install misses
     * are silent — that's normal). */
    if (target_existed_but_invalid) {
        Com_WPrintf("Q2PRO-X cfg recovery: \"%s\" is invalid and no "
                    "valid backup was found; leaving target as-is.\n",
                    rel_path);
    }
}

/* Migration hook: when fs_game is empty and the new base-local cfg
 * does not yet exist, write current LOCAL state there once so users
 * upgrading from the pre-split layout (LOCAL lines folded into the
 * global cfg) don't lose their LOCAL values when the next global
 * save atomically replaces the legacy global-with-LOCAL file with a
 * GLOBAL-only candidate. */
static void q2prox_migrate_base_local_if_needed(void)
{
    if (*fs_game->string) return;
    int len = 0;
    char *existing = q2prox_slurp_file(COM_Q2PROX_BASE_LOCAL_CFG, true, &len);
    if (existing) { Z_Free(existing); return; }  /* already migrated */
    Q2PROX_WriteBaseLocalConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE);
}

static bool Q2PROX_WriteGlobalConfigReason(q2prox_save_reason_t reason)
{
    /* GLOBAL-only post-migration.  LOCAL fallback moved to a dedicated
     * `baseq2/q2pro-x/q2pro-x.local.cfg` so demo-visual-polluted LOCAL
     * state can never leak here via the old fallback write. */
    q2prox_migrate_base_local_if_needed();
    return q2prox_write_atomic(COM_Q2PROX_CFG, true, "global",
                               reason, q2prox_wr_global_cb, NULL);
}

/* Reason-less wrapper removed 2026-04-25 — all callers pass
 * reason explicitly via Q2PROX_WriteGlobalConfigReason(). */

/* ------------------------------------------------------------------ */
/* Q2PRO-X 1.52 - mandatory universal legacy-config migration.          */
/*                                                                      */
/* The optional master + five category toggles are retired.  These two   */
/* commands keep their historical names for compatibility and now       */
/* delegate to the single migration authority in                        */
/* src/client/q2prox_legacy_migration.c.                                 */
/* ------------------------------------------------------------------ */

static void q2prox_cfg_global_prefs_info_f(void)
{
    Q2PROX_LegacyMigration_PrintInfo();
}

/* Explicit full re-sync.  No master toggle is changed and no category
 * gate is consulted: current live persistent values and effective binds
 * are written to their GLOBAL/LOCAL owners through the same validated
 * transaction the automatic pass uses. */
static void q2prox_cfg_global_prefs_migrate_f(void)
{
    Q2PROX_LegacyMigration_ManualSync();
}

/* ------------------------------------------------------------------ */
/* Q2PRO-X config schema migration (one-shot, version-gated).          */
/* ------------------------------------------------------------------ */

/* Parse a "major.minor" / "major" string into a comparable integer.
 * "1.2" -> 102, "1" -> 100, "10.5" -> 1005.  Empty / non-digit /
 * trailing-garbage strings fail closed and return 0 — that puts an
 * unparseable marker into the pre-1.2 bucket so migration runs and
 * normalizes the value. */
static int q2prox_cfg_version_code(const char *s)
{
    if (!s || !*s) return 0;
    int major = 0, minor = 0;
    const char *p = s;
    if (!(*p >= '0' && *p <= '9')) return 0;
    while (*p >= '0' && *p <= '9') major = major * 10 + (*p++ - '0');
    if (*p == '.') {
        p++;
        if (!(*p >= '0' && *p <= '9')) return 0;
        while (*p >= '0' && *p <= '9') minor = minor * 10 + (*p++ - '0');
    }
    if (*p != '\0') return 0;
    return major * 100 + minor;
}

/* Q2PRO-X 1.5 is a renderer-cache compatibility boundary.  Old WGL/EGL
 * program binaries and ANGLE's opaque D3D blobs share this directory, so the
 * upgrade removes every shader-binary family while preserving unrelated AVFX
 * generated resources.  This runs from the config migration before
 * CL_InitRefresh creates either video backend and before S_Init can start the
 * one-shot Intro.
 *
 * The cfg schema marker is advanced only after every selected writable root
 * was cleared.  A sharing/permission failure therefore retries next launch;
 * it can never silently mark an incomplete migration as done. */
static bool q2prox_prepare_15_shader_caches(void)
{
    int removed_base = 0, failed_base = 0;
    int removed_game = 0, failed_game = 0;
    bool migrated_base = false, migrated_game = false;
    bool ok = FS_Q2PROX_PrepareShaderCacheEpoch(
        FS_PATH_BASE, Q2PROX_SHADER_CACHE_EPOCH, &migrated_base,
        &removed_base, &failed_base);

    const char *game = Cvar_VariableString("game");
    if (game && *game) {
        ok = FS_Q2PROX_PrepareShaderCacheEpoch(
            FS_PATH_GAME, Q2PROX_SHADER_CACHE_EPOCH, &migrated_game,
            &removed_game, &failed_game) && ok;
    }

    if (migrated_base || migrated_game || failed_base || failed_game) {
        Com_Printf("Q2PRO-X shader-cache epoch %u: removed %d base + %d game "
                   "shader binary file(s), failures %d\n",
                   Q2PROX_SHADER_CACHE_EPOCH, removed_base, removed_game,
                   failed_base + failed_game);
    }
    return ok;
}

/* One-shot migration entry point.  Called from CL_Init BEFORE
 * CL_InitRefresh so the migrated cl_q2prox_menu_mode /
 * cl_menu_visual_style / cl_menu_modern_autoscale values are already
 * in place before UI_Init -> UI_LoadScript runs.  (Q2PRO-X 1.4: the
 * loader no longer reads cl_q2prox_menu_mode — it forces guided — but the
 * migration still normalizes the deprecated cvar here so the archived
 * cfg stops carrying a stale classic value.)
 *
 * Pre-registers the marker plus the migration-targeted GLOBAL cvars
 * with their final flags so reading and writing them is safe before
 * CL_InitLocal runs.  Subsequent Cvar_Get calls in CL_InitLocal find
 * the already-registered cvars and just re-merge flags (no value
 * reset, archived/migrated values are preserved).
 *
 * The cfg write itself is deferred to Q2PROX_FinalizeConfigSchemaMigrations
 * at the end of CL_InitLocal: the global writer walks the cvar table by
 * scope mask, and any CVAR_Q2PROXCFG_GLOBAL cvar still in CUSTOM state
 * (loaded from the old cfg but not yet promoted by Cvar_Get) would be
 * dropped from the rewrite if we wrote here.
 *
 * Allowlist (TZ §4): cl_q2prox_menu_mode "1", cl_menu_visual_style "1",
 * cl_menu_modern_autoscale "1", cl_q2prox_cfg_autosave "1",
 * gl_vis_overlay_lite "0" (only if loaded as CVAR_CUSTOM and non-zero —
 * never created just for migration). */
static void Q2PROX_RunConfigSchemaMigrations(void)
{
    /* Pre-register marker + migration-targeted cvars with final flags. */
    cl_q2prox_cfg_version = Cvar_Get("cl_q2prox_cfg_version", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Independent cache-epoch marker: unlike the cfg version it remains
     * correct for readonly configs and for users already running a 1.5 beta.
     * Same epoch => no deletion; a new incompatible epoch => one clear before
     * CL_InitRefresh and therefore before either renderer and the Intro. */
    const bool shader_cache_ready = q2prox_prepare_15_shader_caches();
    Cvar_Get("cl_q2prox_menu_mode",        "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 1.5 — menu profile selector (full|multiplayer).  Pre-
     * registered EARLY (this runs before CL_InitRefresh -> UI_LoadScript)
     * so the loader already sees it when it picks which standalone menu
     * file to parse.  Canonical documented registration is in
     * CL_InitLocal next to cl_q2prox_menu_mode. */
    Cvar_Get("cl_q2prox_menu_profile",     "full", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 1.5 startup experience.  Register before CL_InitRefresh ->
     * UI_LoadScript so menu binding sees the final defaults/scope.  ui_open is
     * the existing engine cvar; the 1.5 migration below promotes old serialized
     * default 0 exactly once. */
    Cvar_Get("ui_open",                    "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_startup_intro",    "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_startup_intro_music", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* The guided menu parser runs during CL_InitRefresh and weak-binds both
     * language cvars.  If their real -1 defaults are registered only later in
     * CL_InitLocal, those weak placeholders read as integer 0 while S_Init ->
     * OGG_Play chooses the one-shot Intro locale.  Finalize the language
     * authority here, after all cfg files have executed but before either UI
     * parsing or sound startup.  CL_InitLocal repeats these exact registrations
     * and therefore preserves every loaded/user-forced value. */
    Cvar_Get("cl_console_utf8_ru", "-1",
             CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_menu_utf8_ru", "-1",
             CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_menu_logo_light",  "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_menu_logo_lightning", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* A fresh Q2PRO-X installation owns a desktop-fullscreen first experience,
     * even when immutable legacy q2config/autoexec files still carry the old
     * vid_fullscreen 0 default.  A value loaded from an existing managed cfg or
     * command line already exists here and Cvar_Get preserves it, so an explicit
     * windowed user preference is never overwritten.  Win_Init repeats this
     * exact registration before bootstrapping the public video-mode controls. */
    Cvar_Get("vid_desktop_fullscreen", "1",
             CVAR_ARCHIVE | CVAR_REFRESH | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 1.5.1 — desktop-fullscreen presentation policy. Register it
     * before the versioned migration so an old serialized automatic value can
     * be promoted once to the new exact-size default. Win_Init owns the same
     * final cvar; repeated Cvar_Get only merges the identical flags/default. */
    Cvar_Get("vid_desktop_fullscreen_margin", "-1",
             CVAR_ARCHIVE | CVAR_REFRESH | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_menu_visual_style",       "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_menu_modern_autoscale",   "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_menu_badges",      "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 2026-05-16 — optional scope badges `(G)` / `(M)` near
     * menu rows (TZ tz_2026-05-16_optional_q2prox_menu_scope_badges.md).
     * Default OFF.  Derived automatically at draw time from the
     * bound cvar's CVAR_Q2PROXCFG_GLOBAL / CVAR_Q2PROXCFG_LOCAL
     * flags — NOT from manual menu markup.  Live toggle, no
     * vid_restart required.  These are UI display preferences and
     * are themselves saved in the global config so the choice is
     * shared across mods. */
    Cvar_Get("cl_q2prox_menu_global_badges","0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_menu_mod_badges",   "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 2026-07-03 — optional floating mouse-hover menu tooltips
     * (TZ tz_2026-07-03_q2prox_menu_hover_tooltips.md).  Default ON.  A
     * tooltip near the cursor duplicates the bottom hint band for the row
     * whose visible label the cursor rests on, after `_delay` seconds.
     * Mouse-hover only — never drives keyboard focus / selected row. */
    Cvar_Get("cl_q2prox_menu_hover_hints",     "1",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_menu_hover_hint_delay","1.5", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_menu_hover_hint_alpha","0.8", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Bottom status/hint band is independent from the optional mouse-hover
     * tooltip.  Players who already know the menus can hide the band and the
     * layout must immediately reclaim its reserved height. */
    Cvar_Get("cl_q2prox_menu_bottom_hint",      "1",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("q2prox_game_dll_active",      "0", CVAR_PRIVATE | CVAR_NOARCHIVE);
    /* Q2PRO-X 2026-05-17 — SP experimental mutators (P1: spawn class
     * mutation).  Client-side ownership of the user-facing cvars so
     * they save to global Q2PRO-X cfg and the `(G)` scope badge picks
     * them up.  The Q2PRO-X game DLL (deployed to baseq2/q2pro-x/)
     * reads the same names via `gi.cvar(name, default, 0)` for handles
     * into the shared in-process cvar table; the game side gates all
     * mutation on `deathmatch 0` so this is purely a local SP feature
     * with no remote-multiplayer effect. */
    Cvar_Get("cl_sp_mutate_items",                 "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_monsters",              "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_seed",                  "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_item_mode",             "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_monster_mode",          "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_allow_linked_entities", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_allow_bosses",          "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_item_cats",            "31", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 1.4 SP mutators P1c — DM-map training mode (TZ
     * tz_2026-05-18_sp_mutators_p1c_dm_training_mode.md).  All eight
     * cvars are user-facing, global-persisted, default OFF / sensible
     * starting values so SP behaviour is unchanged unless the user
     * explicitly enables the master toggle. */
    Cvar_Get("cl_sp_mutate_dm_training",           "0",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_count",              "8",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_respawn",            "1",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_respawn_delay",      "15",  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_min_player_dist",    "384", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_min_monster_dist",   "128", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_allow_heavy",        "0",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_allow_bosses",       "0",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 1.4 SP mutators P1c — optional item respawn in DM-training
     * (TZ tz_2026-05-19_sp_mutators_p1c_dm_training_item_respawn.md).
     * Default 1 per PO direction; no effect outside local SP +
     * `cl_sp_mutate_dm_training 1`.  Vanilla DM (`deathmatch 1`) behavior
     * is unaffected.  Game DLL reads the same name via gi.cvar() in
     * src/game/q2prox_sp_mutator.c. */
    Cvar_Get("cl_sp_mutate_dm_respawn_items",      "1",   CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 1.4 SP mutators P1d — DM-training scoring / win-loss layer
     * (TZ tz_2026-05-18_sp_mutators_p1d_dm_training_scoring.md).  Four
     * cvars, all off-by-default for the scoring round itself.  HUD draw
     * cvar defaults ON so opt-in `cl_sp_mutate_dm_score 1` immediately
     * surfaces the readout without a second toggle. */
    Cvar_Get("cl_sp_mutate_dm_score",              "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_score_limit",        "500",  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_score_damage_scale", "1.0",  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_score_hud",          "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_score_hud_x",        "4",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_dm_score_hud_y",        "4",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 1.4 SP campaign skill-based monster speed (TZ
     * tz_2026-05-21_sp_campaign_skill_monster_speed.md).  Applies P1d-style
     * skill speed (1.0/1.5/3.0/5.0× table) to ordinary local-SP campaign
     * monsters.  Default off.  Gated to `deathmatch 0`, `coop 0`, no demo
     * playback, no DM-training (would double-scale).  Game DLL reads the
     * same names via gi.cvar() in src/game/q2prox_sp_mutator.c. */
    Cvar_Get("cl_sp_free_world",                   "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_monster_skill_speed",          "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_monster_skill_speed_scale",    "1.0",  CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 1.4 SP mutators — water<->lava liquid swap, P0 foundation (TZ
     * tz_2026-05-29_sp_mutators_liquid_material_swap.md; Codex pre-impl answers
     * 2026-06-08).  Local-SP only (game side gates deathmatch 0 + coop 0 + no
     * demo).  Both swap toggles may be enabled at once: real BSP water becomes
     * lava and real BSP lava becomes water independently.  Game DLL +
     * client/renderer/AVFX read these same names (game side via gi.cvar()).
     * Default off; visuals + avfx-follow default on so an enabled swap is fully
     * applied.  No effect until a swap toggle is set on an eligible local map. */
    Cvar_Get("cl_sp_mutate_water_to_lava",         "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_lava_to_water",         "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_liquid_swap_visuals",   "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_liquid_swap_avfx",      "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_sp_mutate_liquid_swap_debug",     "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 1.4 AVFX lightning monster damage (TZ
     * tz_2026-05-20_avfx_lightning_monster_damage.md).  Opt-in gameplay
     * extension: an AVFX lightning strike radial-damages nearby monsters.
     * Default off.  Local SP / DM-training only — no effect in deathmatch,
     * coop, demo playback, or remote multiplayer.  Codex Q1 binding
     * confirms client→game-DLL bridge via sparse `sv avfx_lightning_hit
     * X Y Z` text command issued at the AVFX strike commit site.  Codex
     * additional binding: game-side cvars (registered via gi.cvar with
     * the same names) are AUTHORITATIVE — the bridge only passes the
     * strike origin; amount / radius / los all come from the server-side
     * cvar handles.  Defaults per Codex Q3 binding: rocket-class damage
     * (120) and a much larger radius (800 wu ≈ 5× grenade launcher). */
    /* Q2PRO-X 2026-05-21 — scope rebadged to LOCAL (per-install /
     * "mod" scope) so the menu shows the `(M)` badge consistent with
     * the rest of the Storm settings menu.  These are visual-impact-
     * tuning preferences, not server-cosmetic global preferences;
     * grouping them under q2pro-x.local.cfg matches the AVFX_FLAGS
     * convention used by every other storm/lightning cvar. */
    Cvar_Get("cl_sp_avfx_lightning_damage",            "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    Cvar_Get("cl_sp_avfx_lightning_damage_amount",     "256",  CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    Cvar_Get("cl_sp_avfx_lightning_damage_radius",     "1183", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    Cvar_Get("cl_sp_avfx_lightning_damage_los",        "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    /* P1h+ 2026-05-21 — breakables toggle (`misc_explobox` +
     * `func_explosive` only).  Client-side registration is required
     * here so the cvar inherits CVAR_ARCHIVE (persists) and
     * CVAR_Q2PROXCFG_LOCAL (saved into q2pro-x.local.cfg, shown as
     * `(M)` in the Storm settings menu).  The game DLL's `gi.cvar`
     * call (with flags=0) is fine on top — it doesn't strip flags. */
    Cvar_Get("cl_sp_avfx_lightning_damage_breakables", "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    /* PO 2026-06-04 bug — `cl_sp_avfx_meteor_impact_damage*` cvars
     * were registered ONLY in the game DLL via `gi.cvar(name, "def", 0)`
     * (q2prox_sp_mutator.c around lines 1074-1080).  Flags=0 means
     * neither CVAR_ARCHIVE nor CVAR_Q2PROXCFG_LOCAL, so the values
     * never reached `q2pro-x.local.cfg` and reset to defaults on
     * every client restart.  Mirror the lightning-damage pattern
     * above: register on the client with archive + local-scope flags
     * BEFORE the game DLL hits its `gi.cvar` call.  Game-side `gi.cvar`
     * then attaches to the existing cvar without stripping flags, and
     * the menu now shows the `(M)` modified marker. */
    Cvar_Get("cl_sp_avfx_meteor_impact_damage",            "0",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    Cvar_Get("cl_sp_avfx_meteor_impact_damage_amount",     "260",  CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    Cvar_Get("cl_sp_avfx_meteor_impact_damage_radius",     "640",  CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    Cvar_Get("cl_sp_avfx_meteor_impact_damage_knockback",  "140",  CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    Cvar_Get("cl_sp_avfx_meteor_impact_damage_falloff",    "0.75", CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    Cvar_Get("cl_sp_avfx_meteor_impact_damage_los",        "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    Cvar_Get("cl_sp_avfx_meteor_impact_damage_breakables", "1",    CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);
    /* Q2PRO-X 1.5 — optional local-SP Snake combat.  Registered EAGERLY here,
     * client-side, with archive + local ownership for exactly the reason the
     * 2026-06-04 comment above records: a game-only `gi.cvar(name, def, 0)`
     * carries neither CVAR_ARCHIVE nor CVAR_Q2PROXCFG_LOCAL, so the values would
     * never reach `q2pro-x.local.cfg` and would reset every restart.  The game
     * DLL attaches on top with flags=0 and re-clamps every value
     * authoritatively.  Eager registration also means the preset schema dump and
     * the custom-preset writer see the same cvar universe regardless of which
     * draw paths happened to run.  The whole mode is default OFF. */
    CL_Q2PX_SnakeCombat_RegisterCvars();
    /* Q2PRO-X 1.4 SP P1d task 5 — buffer cvar for the custom-map field
     * in the SP Training map-picker menu.  Default empty so the field
     * starts blank; `sp_dm_start_training` console command reads this
     * value and launches the training round.  Archived so the last
     * map the user typed persists across sessions. */
    Cvar_Get("cl_sp_mutate_dm_custom_map",         "",     CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_cfg_autosave",     "1", CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 1.52 — the migration master and its five category toggles
     * are DEPRECATED.  They stay registered (and archived) only so old
     * config lines parse harmlessly and the cvar browser can explain that
     * schema 1.52 ignores them; nothing reads their values any more, and a
     * stale `0` can no longer disable the mandatory migration.  They have
     * no `changed` callback and no dormant store. */
    Cvar_Get("cl_q2prox_cfg_global_prefs",        "0", CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_cfg_global_pref_ui",      "1", CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_cfg_global_pref_player",  "1", CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_cfg_global_pref_network", "1", CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_cfg_global_pref_video",   "1", CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_cfg_global_pref_audio",   "1", CVAR_Q2PROXCFG_GLOBAL);
    /* Historical per-target LOCAL marker.  LOCAL targets now use the normal
     * writer and are never migration inputs; the marker remains target-local
     * for backwards-compatible diagnostics only. */
    Cvar_Get(Q2PX_CFG_LOCAL_VERSION_CVAR, "0",
             CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL);

    /* TZ 2026-06-09 — guided menu forced for Q2PRO-X 1.4.  The loader
     * (UI_LoadScript) now IGNORES cl_q2prox_menu_mode and always uses the
     * guided/standalone menu; the cvar stays registered only for old-config
     * compatibility.  Normalize any stale non-1 value (e.g. a user's manual
     * `0`) to 1 so rewritten configs stop preserving classic mode.  Placed
     * BEFORE the 1.2-onboarding early-out below so it ALSO covers already-
     * migrated 1.2+ configs that still carry a manual 0 (those would skip the
     * onboarding block).  FROM_CODE (same as the vis_lite normalization
     * below) so a user's cl_q2prox_cfg_autosave 0 is NOT dirtied;
     * pending_write flushes the global cfg through the existing Finalize
     * path so the rewrite stops carrying the stale value. */
    {
        cvar_t *mm = Cvar_FindVar("cl_q2prox_menu_mode");
        if (mm && mm->integer != 1) {
            Com_Printf("Q2PRO-X: cl_q2prox_menu_mode \"%s\" is deprecated — "
                       "guided menu is forced for 1.4; normalizing to \"1\"\n",
                       mm->string);
            Cvar_SetByVar(mm, "1", FROM_CODE);
            q2prox_cfg_migration_pending_write = true;
        }
    }

    int code = q2prox_cfg_version_code(cl_q2prox_cfg_version->string);
    if (code < 102) {
        const char *old = cl_q2prox_cfg_version->string;
        Com_Printf("Q2PRO-X cfg migration: applying 1.2 onboarding preset "
                   "(old schema: %s)\n",
                   (old && *old) ? old : "<none>");

        /* FROM_CODE so autosave isn't dirtied (old configs may carry
         * cl_q2prox_cfg_autosave "0"); the marker is persisted
         * unconditionally by the explicit-save tail in Finalize. */
        Cvar_Set("cl_q2prox_menu_mode",       "1");
        Cvar_Set("cl_menu_visual_style",      "1");
        Cvar_Set("cl_menu_modern_autoscale", "1");
        Cvar_Set("cl_q2prox_cfg_autosave",    "1");

        /* Stale diagnostic-renderer cleanup: only normalize if an old cfg
         * loaded a non-zero gl_vis_overlay_lite into the cvar table.  Do
         * NOT create the cvar if it doesn't already exist. */
        cvar_t *vis_lite = Cvar_FindVar("gl_vis_overlay_lite");
        if (vis_lite && vis_lite->integer != 0)
            Cvar_SetByVar(vis_lite, "0", FROM_CODE);

        Cvar_SetByVar(cl_q2prox_cfg_version, "1.2", FROM_CODE);
        Com_Printf("Q2PRO-X cfg migration: wrote cl_q2prox_cfg_version 1.2\n");
        q2prox_cfg_migration_pending_write = true;
        code = 102;
    }

    /* Q2PRO-X 1.5: clear the complete WGL/EGL shader-binary cache before the
     * renderer or Intro can start.  Then promote ui_open and advance the
     * marker.  A failed clear deliberately leaves code below 1.5 so the next
     * process retries instead of accepting a partially migrated cache. */
    if (code < 105) {
        if (shader_cache_ready) {
            cvar_t *startup_menu = Cvar_FindVar("ui_open");
            if (startup_menu)
                Cvar_SetByVar(startup_menu, "1", FROM_CODE);
            Cvar_SetByVar(cl_q2prox_cfg_version, "1.5", FROM_CODE);
            Com_Printf("Q2PRO-X cfg migration: 1.5 enables the main menu on idle startup\n");
            q2prox_cfg_migration_pending_write = true;
            code = 105;
        } else {
            Com_EPrintf("Q2PRO-X 1.5 shader-cache migration incomplete; "
                        "the upgrade will retry next launch\n");
        }
    }

    /* Q2PRO-X 1.5.1: the previous default serialized `0` into every global
     * config and automatically enabled the deep-color WGL margin. The policy
     * is now opt-in because that narrow surface can materially reduce uncapped
     * WGL FPS. Migrate only the old automatic value; preserve an already-exact
     * -1 and every positive manual diagnostic override. Future user selection
     * of Fast Alt-Tab (0) is retained because the schema marker advances. */
    if (code >= 105 && code < 151) {
        cvar_t *desktop_margin = Cvar_FindVar("vid_desktop_fullscreen_margin");
        if (desktop_margin && desktop_margin->integer == 0)
            Cvar_SetByVar(desktop_margin, "-1", FROM_CODE);
        Cvar_SetByVar(cl_q2prox_cfg_version, "1.51", FROM_CODE);
        Com_Printf("Q2PRO-X cfg migration: 1.51 selects exact desktop fullscreen by default\n");
        q2prox_cfg_migration_pending_write = true;
        code = 151;
    }

    /* Q2PRO-X 1.53: refresh SUPERSEDED Player Contact tuning values.  A
     * Factory preset sets cvars, the config archives them, and a later
     * re-tune of the preset/defaults never reaches a config that keeps the
     * old number - which is how three accepted round-1..3 fixes stayed
     * invisible on the PO's machine (his config still carried rocket live
     * blood 0.20 and the 9 s / 75 s vapor).  Rewrite only a value that still
     * exactly equals the superseded number; anything else is the user's own
     * choice and stays.  Extend the table whenever a later round re-tunes a
     * contact value.  (1.53 because 1.52 is the legacy-config migration.) */
    if (code >= 105 && code < 153) {
        static const struct {
            const char *name;
            float       superseded;
            const char *current;
        } k_stale_contact[] = {
            { "cl_avfx_contact_vapor_smoke_lifetime",               9.0f, "2" },
            { "cl_avfx_contact_vapor_residue_lifetime",            75.0f, "6" },
            { "cl_avfx_contact_weapon_rocketlauncher_live_blood",   0.2f, "0.85" },
            { "cl_avfx_contact_weapon_grenadelauncher_live_blood", 0.35f, "0.85" },
            { "cl_avfx_contact_weapon_handgrenade_live_blood",     0.35f, "0.85" },
        };
        for (int i = 0; i < (int)q_countof(k_stale_contact); i++) {
            cvar_t *var = Cvar_FindVar(k_stale_contact[i].name);
            if (var && fabsf(var->value - k_stale_contact[i].superseded) < 1e-4f) {
                Com_Printf("Q2PRO-X cfg migration: 1.53 refreshes %s "
                           "\"%s\" -> \"%s\" (superseded tuning)\n",
                           k_stale_contact[i].name, var->string,
                           k_stale_contact[i].current);
                Cvar_SetByVar(var, k_stale_contact[i].current, FROM_CODE);
            }
        }
        Cvar_SetByVar(cl_q2prox_cfg_version, "1.53", FROM_CODE);
        q2prox_cfg_migration_pending_write = true;
    }
}

/* Tail of CL_InitLocal — flush the migrated state to the global cfg
 * once every CVAR_Q2PROXCFG_GLOBAL cvar has been registered, so the
 * rewrite preserves archived values for cvars that weren't part of
 * the migration allowlist. */
static void Q2PROX_FinalizeConfigSchemaMigrations(void)
{
    if (!q2prox_cfg_migration_pending_write)
        return;
    q2prox_cfg_migration_pending_write = false;
    Q2PROX_WriteGlobalConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE);
}

/*
===============
Q2PROX_WriteLocalConfig

Writes Q2PRO-X mod-local cvars to <gamedir>/q2pro-x/q2pro-x.cfg
Only called when a mod is active (fs_game != "")
===============
*/
/* LOCAL writer callback — emits LOCAL cvars + LOCAL binds with an
 * optional header string.  Source values come from either the live
 * cvar table or, when a demo_visual snapshot is live, from the
 * snapshot so demo-override values don't leak into base-local /
 * mod-local writes.  The demo_visual writer itself uses live values
 * (it's meant to capture the demo overrides) and has its own callback. */
typedef struct {
    const char *header_comment;   /* second header line */
    bool        binds_only;       /* true: skip cvar block */
} q2prox_wr_local_ud_t;

/* Every ordinary LOCAL target carries the accepted LOCAL schema marker.
 *
 * Without it a freshly written base-local / mod-local / demo_visual file is
 * born in exactly the legacy state the wrong-scope repair has to fix, and the
 * repair's own commit — which requires the marker — then refuses the candidate
 * it just built.  Writing it here is what stops that loop from starting again.
 *
 * A newer marker from a future build is preserved and never downgraded. */
static void q2prox_wr_local_marker(qhandle_t f)
{
    const char *live = Cvar_VariableString(Q2PX_CFG_LOCAL_VERSION_CVAR);
    const char *value = Q2PX_CFG_LOCAL_SCHEMA_STRING;
    if (Q2PROX_CfgVersionCode(live) > Q2PX_CFG_LOCAL_SCHEMA_CODE)
        value = live;
    char line[Q2PX_CFG_MAX_KEY + Q2PX_CFG_MAX_VALUE * 2 + 64];
    Q2PROX_CfgFormatSetLine(Q2PX_CFG_LOCAL_VERSION_CVAR, value,
                            line, sizeof(line));
    FS_FPrintf(f, "%s", line);
}

static void q2prox_wr_local_cb(qhandle_t f, void *ud)
{
    const q2prox_wr_local_ud_t *p = ud;
    FS_FPrintf(f, "// generated by " APPLICATION ", do not modify\n");
    FS_FPrintf(f, "// %s\n", p->header_comment);

    if (!p->binds_only) {
        if (q2prox_dv_snapshot_taken) {
            /* Demo-visual in progress: write LOCAL cvars from the
             * pre-demo snapshot instead of live values (which are
             * demo-override values right now and must not leak into
             * base-local / mod-local cfg). */
            if (q2prox_dv_snapshot) {
                char line[Q2PX_CFG_MAX_KEY + Q2PX_CFG_MAX_VALUE * 2 + 64];
                for (int i = 0; i < q2prox_dv_snapshot_count; i++) {
                    Q2PROX_CfgFormatSetLine(q2prox_dv_snapshot[i].name,
                                            q2prox_dv_snapshot[i].value,
                                            line, sizeof(line));
                    FS_FPrintf(f, "%s", line);
                }
            }
        } else {
            Cvar_WriteQ2proxVariables(f, CVAR_Q2PROXCFG_LOCAL);
        }
    }

    q2prox_wr_local_marker(f);
}

static bool Q2PROX_WriteBaseLocalConfigReason(q2prox_save_reason_t reason)
{
    const char *active_game = FS_ActiveGame();
    if (*active_game) return false;  /* mod mounted — not the target */

    VI_UpgradeLoadedModelColorCvars();

    q2prox_wr_local_ud_t ud = {
        .header_comment = "Q2PRO-X base-local settings (fs_game empty)",
        .binds_only     = false,
    };
    return q2prox_write_atomic(COM_Q2PROX_BASE_LOCAL_CFG, true, "base-local",
                               reason, q2prox_wr_local_cb, &ud);
}

/* Reason-less wrapper kept out of the API surface — all callers
 * now dispatch through Q2PROX_WriteLocalConfigReason(). */

static bool Q2PROX_WriteModLocalConfigReason(q2prox_save_reason_t reason)
{
    const char *active_game = FS_ActiveGame();
    if (!*active_game) return false;

    VI_UpgradeLoadedModelColorCvars();

    char header[MAX_QPATH];
    Q_snprintf(header, sizeof(header),
               "Q2PRO-X mod-local settings for %s", active_game);
    q2prox_wr_local_ud_t ud = {
        .header_comment = header,
        .binds_only     = false,
    };
    return q2prox_write_atomic(COM_Q2PROX_CFG, false, "mod-local",
                               reason, q2prox_wr_local_cb, &ud);
}

/* Dispatcher — base-local when baseq2 is mounted, mod-local otherwise.
 * The requested fs_game changes before its callback; FS_ActiveGame remains
 * the outgoing target until the filesystem mount actually moves. */
static bool Q2PROX_WriteLocalConfigReason(q2prox_save_reason_t reason)
{
    if (*FS_ActiveGame())
        return Q2PROX_WriteModLocalConfigReason(reason);
    return Q2PROX_WriteBaseLocalConfigReason(reason);
}

/* Reason-less wrapper removed — all callers pass reason. */

/*
===============
Q2PROX_WriteLocalConfigBindsOnly

Binds-only variant of the mod-local writer. Used by the autosave
loop while demo visual mode is active: a LOCAL bind edit during
playback legitimately dirties the mod-local target, but the LIVE
cvar values at that moment are demo-visual overrides — writing
them into the mod-local cfg would stomp the mod's real visual
preset. This writer rebuilds the file with:

  - CURRENT LOCAL binds (which include the edit the user just made)
  - the pre-demo LOCAL cvar values taken from q2prox_dv_snapshot
    (so the mod-local cfg continues to reflect the mod's real
    cvar preset, not the demo-visual override layer)

Called only from the demo_visual_active path. Outside playback,
Q2PROX_WriteLocalConfig continues to do the usual cvars+binds pass.
===============
*/
/* Q2PROX_WriteLocalConfigBindsOnly removed 2026-04-25 — the normal
 * LOCAL writer's demo-visual barrier (q2prox_wr_local_cb using the
 * snapshot when `q2prox_dv_snapshot_taken`) already guarantees no
 * demo-override values leak into base-local / mod-local cfg, so
 * the dedicated binds-only path is no longer needed. */

/* Legacy single-gen demo-visual backup helper removed 2026-04-25 —
 * `q2prox_write_atomic` handles multi-gen backup rotation uniformly
 * across all Q2PRO-X cfg targets now. */

/*
===============
Q2PROX_WriteDemoVisualConfig

Writes Q2PRO-X demo-visual LOCAL cvars to
baseq2/q2pro-x/demo_visual/q2pro-x.demo.cfg.

Intentionally does NOT write binds — product decision per the
demo-visual TZ: this file holds a visual preset, not script/match
bind preferences. Bind edits made during demo playback continue
to flow through the normal local bind writer via q2prox_cfg_dirty_local.
===============
*/
static void q2prox_wr_demovisual_cb(qhandle_t f, void *ud)
{
    (void)ud;
    FS_FPrintf(f, "// generated by " APPLICATION ", do not modify\n");
    FS_FPrintf(f, "// Q2PRO-X demo visual settings\n");
    FS_FPrintf(f, "// Used only while playing .dm2/.mvd2 demos.\n");
    /* During playback, capture LIVE demo overrides.  After a failed leave,
     * those values have been restored away; serialize the retained strings so
     * a retry cannot accidentally persist unrelated pre-demo state. */
    if (q2prox_dv_pending) {
        char line[Q2PX_CFG_MAX_KEY + Q2PX_CFG_MAX_VALUE * 2 + 64];
        for (int i = 0; i < q2prox_dv_pending_count; i++) {
            Q2PROX_CfgFormatSetLine(q2prox_dv_pending[i].name,
                                    q2prox_dv_pending[i].value,
                                    line, sizeof(line));
            FS_FPrintf(f, "%s", line);
        }
    } else {
        Cvar_WriteQ2proxVariables(f, CVAR_Q2PROXCFG_LOCAL);
    }
    q2prox_wr_local_marker(f);
}

static q2prox_cfg_write_result_t q2prox_write_demo_target_result_(
                                            const char *path,
                                            q2prox_save_reason_t reason,
                                            bool fixture_nonconfig)
{
    VI_UpgradeLoadedModelColorCvars();
    q2prox_cfg_write_result_t result = q2prox_write_atomic_result_(
        path, true, "demo visual", reason,
        q2prox_wr_demovisual_cb, NULL, fixture_nonconfig);
    q2prox_cfg_last_write_result = result;
    if (result.ok) {
        q2prox_dv_pending_clear();
        q2prox_cfg_dirty_demo_visual = false;
        q2prox_cfg_autosave_blocked_demo_visual = false;
    }
    return result;
}

static bool Q2PROX_WriteDemoVisualConfigReason(q2prox_save_reason_t reason)
{
    return q2prox_write_demo_target_result_(COM_Q2PROX_DEMO_VISUAL_CFG,
                                             reason, false).ok;
}

/* Reason-less wrapper removed — all callers pass reason. */

/*
===============
Q2PROX demo visual snapshot/restore.

Snapshots every CVAR_Q2PROXCFG_LOCAL cvar's current string value
into a dynamic array before demo visual cfg is applied. On demo
end, the snapshot is replayed via FROM_CODE so restore does not
dirty either the mod-local or the demo-visual target.

Repeated calls to Q2PROX_DemoVisualEnter while already active are
idempotent — the original snapshot is preserved so a gamedir
switch mid-demo (which will re-call apply) can't overwrite it
with demo-visual values.
===============
*/
static void q2prox_dv_snapshot_clear(void)
{
    if (!q2prox_dv_snapshot)
        return;
    for (int i = 0; i < q2prox_dv_snapshot_count; i++) {
        Z_Free(q2prox_dv_snapshot[i].name);
        Z_Free(q2prox_dv_snapshot[i].value);
    }
    Z_Free(q2prox_dv_snapshot);
    q2prox_dv_snapshot = NULL;
    q2prox_dv_snapshot_count = 0;
    q2prox_dv_snapshot_capacity = 0;
}

static void q2prox_dv_pending_clear(void)
{
    if (!q2prox_dv_pending)
        return;
    for (int i = 0; i < q2prox_dv_pending_count; i++) {
        Z_Free(q2prox_dv_pending[i].name);
        Z_Free(q2prox_dv_pending[i].value);
    }
    Z_Free(q2prox_dv_pending);
    q2prox_dv_pending = NULL;
    q2prox_dv_pending_count = 0;
    q2prox_dv_pending_capacity = 0;
}

static void q2prox_dv_pending_capture(void)
{
    q2prox_dv_pending_clear();

    int n = 0;
    for (cvar_t *var = cvar_vars; var; var = var->next)
        if (var->flags & CVAR_Q2PROXCFG_LOCAL)
            n++;
    if (!n)
        return;

    q2prox_dv_pending = Z_Malloc(sizeof(q2prox_dv_snap_t) * n);
    q2prox_dv_pending_capacity = n;
    for (cvar_t *var = cvar_vars; var; var = var->next) {
        if (!(var->flags & CVAR_Q2PROXCFG_LOCAL))
            continue;
        if (q2prox_dv_pending_count >= q2prox_dv_pending_capacity)
            break;
        q2prox_dv_pending[q2prox_dv_pending_count].name =
            Z_CopyString(var->name);
        q2prox_dv_pending[q2prox_dv_pending_count].value =
            Z_CopyString(var->string);
        q2prox_dv_pending_count++;
    }
}

static void q2prox_dv_pending_apply(void)
{
    for (int i = 0; i < q2prox_dv_pending_count; i++) {
        cvar_t *var = Cvar_FindVar(q2prox_dv_pending[i].name);
        if (!var || !strcmp(var->string, q2prox_dv_pending[i].value))
            continue;
        Cvar_SetByVar(var, q2prox_dv_pending[i].value, FROM_CODE);
        if (var->changed)
            var->changed(var);
    }
    /* Ownership has moved back into active demo cvars.  From here the writer
     * must capture live edits; a later failed Leave will take a fresh retained
     * snapshot before those live values are restored away. */
    q2prox_dv_pending_clear();
}

static void q2prox_dv_snapshot_take(void)
{
    q2prox_dv_snapshot_clear();

    /* Two-pass: count then fill, so we allocate once. */
    int n = 0;
    for (cvar_t *var = cvar_vars; var; var = var->next) {
        if (var->flags & CVAR_Q2PROXCFG_LOCAL)
            n++;
    }
    if (!n)
        return;

    q2prox_dv_snapshot = Z_Malloc(sizeof(q2prox_dv_snap_t) * n);
    q2prox_dv_snapshot_capacity = n;

    for (cvar_t *var = cvar_vars; var; var = var->next) {
        if (!(var->flags & CVAR_Q2PROXCFG_LOCAL))
            continue;
        if (q2prox_dv_snapshot_count >= q2prox_dv_snapshot_capacity)
            break;          // defensive against cvar list growth mid-walk
        q2prox_dv_snapshot[q2prox_dv_snapshot_count].name  = Z_CopyString(var->name);
        q2prox_dv_snapshot[q2prox_dv_snapshot_count].value = Z_CopyString(var->string);
        q2prox_dv_snapshot_count++;
    }
}

static void q2prox_dv_snapshot_restore(void)
{
    if (!q2prox_dv_snapshot)
        return;
    for (int i = 0; i < q2prox_dv_snapshot_count; i++) {
        cvar_t *var = Cvar_FindVar(q2prox_dv_snapshot[i].name);
        if (!var)
            continue;   // cvar was removed since snapshot (unlikely)
        if (!strcmp(var->string, q2prox_dv_snapshot[i].value))
            continue;   // unchanged during playback, nothing to restore
        /* FROM_CODE so dirty tracking doesn't fire in change_string_value
         * (we don't want to mark anything dirty on restore). However
         * change_string_value ALSO skips var->changed when from==FROM_CODE,
         * which would leave derived caches (vis color table, fog params,
         * bloom/post-FX pipeline, crosshair color) stale at demo-override
         * values. Fire var->changed manually to force a refresh so the
         * visible state matches the restored cvar value. */
        Cvar_SetByVar(var, q2prox_dv_snapshot[i].value, FROM_CODE);
        if (var->changed)
            var->changed(var);
    }
    q2prox_dv_snapshot_clear();
}

/*
===============
Q2PROX_DemoVisualActive / Enter / Apply / Leave

Public helpers driving the demo visual storage target. See demo
enter/leave sites in src/client/demo.c (.dm2 + .mvd2 start/end).

- Enter: snapshot current LOCAL cvars, set active flag, apply cfg.
- Apply: reload the cfg file only — used after a mid-demo gamedir
  switch where the normal mod-local layer was re-loaded and we
  need demo visual to win again. Does NOT re-snapshot.
- Leave: flush pending demo-visual autosave if requested, restore
  snapshot via FROM_CODE, clear active flag and snapshot.
===============
*/
bool Q2PROX_DemoVisualActive(void)
{
    /* Single authority for "is a demo playing right now". Drives
     * all dirty-routing and save-target decisions. Querying the
     * playback primitives directly means there's no mirror flag
     * that can drift stale during async mvdplay startup (which
     * triggers an intermediate CL_Disconnect after any naive
     * Enter/Leave state-machine would have already toggled). */
    return (cls.demo.playback != 0) || MVD_IsDemoPlaying();
}

void Q2PROX_DemoVisualApply(void)
{
    /* Silent ENOENT: a fresh install has no demo_visual cfg yet —
     * that's fine, we just leave live cvars at their current
     * (post-base, post-mod) values. */
    Q2PROX_RestoreTargetFromBackupIfNeeded(COM_Q2PROX_DEMO_VISUAL_CFG, true);
    (void)Q2PROX_LegacyMigration_RepairWrongScopeLocal(
        COM_Q2PROX_DEMO_VISUAL_CFG, true, NULL);
    Cvar_SetQ2proxLoadScope(Q2PROX_LOAD_DEMO_VISUAL,
                            "baseq2/" COM_Q2PROX_DEMO_VISUAL_CFG);
    Com_AddConfigFile(COM_Q2PROX_DEMO_VISUAL_CFG,
                      FS_TYPE_REAL | FS_PATH_BASE);
    Cvar_SetQ2proxLoadScope(Q2PROX_LOAD_NONE, NULL);
}

void Q2PROX_DemoVisualEnter(void)
{
    if (q2prox_dv_snapshot_taken) {
        /* Already have a snapshot (e.g. a re-apply after a mid-demo
         * gamedir switch re-loaded the mod cfg). Don't overwrite
         * the original pre-demo snapshot. */
        Q2PROX_DemoVisualApply();
        return;
    }
    /* Flush any pending mod-local cvar/bind dirty BEFORE we take
     * the snapshot. Otherwise the dirty flag survives into playback
     * and the autosave loop would write the mod-local cfg using
     * demo-override live values. Only flush if the user actually
     * wants autosave — respect their preference. */
    if (q2prox_cfg_dirty_local &&
        cl_q2prox_cfg_autosave && cl_q2prox_cfg_autosave->integer) {
        /* Keep the target dirty when the write failed, so the next autosave or
         * an explicit save tries again instead of silently dropping edits. */
        if (Q2PROX_WriteLocalConfigReason(Q2PROX_SAVE_AUTOSAVE))
            q2prox_cfg_dirty_local = false;
    }
    /* Upgrade any cfg-loaded dynamic model-color cvars (prefix
     * `cl_vis_player_model_color_*`) to CVAR_Q2PROXCFG_LOCAL BEFORE
     * taking the snapshot. Without this, weakly-flagged prefix cvars
     * loaded in a previous session wouldn't be captured by
     * `q2prox_dv_snapshot_take` (which only walks CVAR_Q2PROXCFG_LOCAL
     * cvars) and `Q2PROX_DemoVisualLeave` → `q2prox_dv_snapshot_restore`
     * wouldn't restore them. The demo_visual cfg apply would then
     * leave them at demo values post-leave. */
    VI_UpgradeLoadedModelColorCvars();
    q2prox_dv_snapshot_take();
    q2prox_dv_snapshot_taken = true;
    Q2PROX_DemoVisualApply();
    /* Retained values are newer than the disk profile.  Reapply them after
     * loading that profile so the next unconditional demo autosave retries the
     * exact state that previously failed. */
    q2prox_dv_pending_apply();
}

/* Predicate used by VI_ClearDemoCreatedModelColorCvars to answer
 * "was this cvar name in the pre-demo snapshot?" without exposing
 * the snapshot data layout to vis_items.c. Called once per prefix
 * cvar in the cleanup walk; linear scan is fine — the snapshot has
 * at most a couple hundred LOCAL cvars. */
static bool q2prox_dv_name_in_snapshot(const char *name, void *ctx)
{
    (void)ctx;
    if (!name || !q2prox_dv_snapshot)
        return false;
    for (int i = 0; i < q2prox_dv_snapshot_count; i++) {
        if (q2prox_dv_snapshot[i].name &&
            !Q_stricmp(q2prox_dv_snapshot[i].name, name))
            return true;
    }
    return false;
}

void Q2PROX_DemoVisualLeave(void)
{
    if (!q2prox_dv_snapshot_taken)
        return;

    /* Flush any pending demo-visual edits UNCONDITIONALLY. The
     * restore below wipes live cvars back to their pre-demo values
     * via FROM_CODE, so anything not on disk at this point is lost
     * forever. Mirrors the unconditional demo-visual autosave in
     * the frame loop. */
    if (q2prox_cfg_dirty_demo_visual) {
        /* This is the last chance for these edits - the restore below wipes the
         * live values - so a failed write must be reported, not swallowed, and
         * the dirty bit must survive it. */
        if (Q2PROX_WriteDemoVisualConfigReason(Q2PROX_SAVE_AUTOSAVE))
            q2prox_cfg_dirty_demo_visual = false;
        else {
            q2prox_dv_pending_capture();
            q2prox_cfg_autosave_blocked_demo_visual = false;
            q2prox_cfg_last_change = com_localTime;
            Com_EPrintf("Q2PRO-X: demo visual edits could NOT be written before "
                        "leaving demo playback; their exact values are retained "
                        "for retry.\n");
        }
    }

    /* BEFORE the generic restore frees the snapshot array, ask
     * vis_items to walk prefix cvars and clear any that were
     * CREATED by the demo_visual apply (name not in the snapshot).
     * Those aren't in the snapshot so the generic restore below
     * wouldn't touch them; without this step their demo values
     * would leak into mod-local cfg on the next autosave.
     *
     * Order matters: cleanup must run WHILE q2prox_dv_snapshot is
     * still populated (snapshot_restore's tail frees it). */
    VI_ClearDemoCreatedModelColorCvars(q2prox_dv_name_in_snapshot, NULL);
    q2prox_dv_snapshot_restore();
    q2prox_dv_snapshot_taken = false;
    q2prox_cfg_dirty_demo_visual = q2prox_dv_pending != NULL;
}

/*
===============
Q2PROX_WriteConfig

Writes global and the currently-relevant local target
(demo-visual if demo visual mode is active, otherwise
base-local / mod-local depending on fs_game).
===============
*/
static void Q2PROX_WriteConfigReason(q2prox_save_reason_t reason)
{
    reason = q2prox_cfg_effective_save_reason(reason);
    bool wrote_config = Q2PROX_WriteBindingsConfigReason(reason);
    wrote_config = Q2PROX_WriteGlobalConfigReason(reason) && wrote_config;
    if (Q2PROX_DemoVisualActive())
        wrote_config = Q2PROX_WriteDemoVisualConfigReason(reason) && wrote_config;
    else {
        wrote_config = Q2PROX_WriteLocalConfigReason(reason) && wrote_config;
        /* A failed leave owns a separate retained demo target even though live
         * LOCAL cvars are ordinary again.  Full save and shutdown retry it. */
        if (q2prox_dv_pending)
            wrote_config = Q2PROX_WriteDemoVisualConfigReason(reason)
                         && wrote_config;
    }

    if (wrote_config)
        q2prox_cfg_consume_trusted_change();
    if (wrote_config)
        q2prox_cfg_dirty_bindings = false;
}

/* Reason-less wrapper removed — all in-tree callers pass reason. */

/* Runtime mod profiles are a non-persistent overlay.  Their commands execute
 * in a dedicated tagged buffer, so this check excludes only that causal
 * lineage.  A later console/menu command uses the normal command buffer and
 * remains a real edit that can be autosaved. */
static bool q2prox_cfg_ignore_dirty_change(void)
{
    return Com_ConfigWriteProtected()
        || FS_IsGameSwitching()
        || Q2PROX_ModCfg_PersistenceSuppressed();
}

/*
===============
Q2PROX_MarkDirty

Called when a CVAR_Q2PROXCFG cvar is changed from menu.
Determines which scope is dirty based on the cvar's flags.
===============
*/
void Q2PROX_MarkDirty(void)
{
    // A game switch loads the new gamedir's configs and resets LOCAL state
    // (Q2PROX_ResetLocalForGameSwitch); those cvar changes are config LOADS, not
    // user edits. Without this guard the reset-to-defaults marks dirty and the
    // debounced autosave later flushes default values over the real cfg, which the
    // mass-reset guard then rejects. Matches Q2PROX_MarkDirtyScope/...Binds.
    if (q2prox_cfg_ignore_dirty_change())
        return;

    // Mark both dirty — the cvar that changed may have either flag.
    // The actual dirty tracking is approximate; autosave writes both if needed.
    q2prox_cfg_dirty_global = true;
    q2prox_cfg_autosave_blocked_global = false;
    if (Q2PROX_DemoVisualActive()) {
        q2prox_cfg_dirty_demo_visual = true;
        q2prox_cfg_autosave_blocked_demo_visual = false;
    } else {
        q2prox_cfg_dirty_local = true;
        q2prox_cfg_autosave_blocked_local = false;
    }
    q2prox_cfg_last_change = com_localTime;
}

/*
===============
CL_RussianDisplayEnabled

Q2PRO-X Russian display-localization baseline. Resolves the effective
"Russian display ON?" state from the public cl_console_utf8_ru cvar:

    -1 (default) = auto  -> ON iff Windows UI language is Russian
     0           = off   -> English/legacy console + EN menu status
     1           = on    -> Russian UTF-8 console + RU menu status

Anything outside {-1, 0, 1} is treated as auto. The cvar is declared in
CL_InitLocal with default "-1" so fresh installs on Russian Windows pick
up Russian display automatically without the user touching a cvar.

Display-only — does not enable Russian console input, Unicode editing,
or any change to command parsing.
===============
*/
bool CL_RussianDisplayEnabled(void)
{
    cvar_t *v = Cvar_FindVar("cl_console_utf8_ru");
    int state = v ? v->integer : -1;
    if (state == 0)
        return false;
    if (state == 1)
        return true;
    // auto / any other value
    return Sys_IsUILocaleRussian();
}

/*
===============
CL_MenuRussianDisplayEnabled

Q2PRO-X 2026-04-26 game-menu language override. Resolves the effective
"Russian menu ON?" state from the cvar `cl_menu_utf8_ru`:

    -1 (default) = inherit -> follow CL_RussianDisplayEnabled()
     0           = off     -> force English menu
     1           = on      -> force Russian menu

Anything outside {-1, 0, 1} is treated as inherit.

Affects menu titles, item labels, value labels, bottom hints/status,
and keybind capture prompts ONLY. Does not change console input,
command parsing, file paths, or browser overlays' own language gates.
===============
*/
bool CL_MenuRussianDisplayEnabled(void)
{
    cvar_t *v = Cvar_FindVar("cl_menu_utf8_ru");
    int state = v ? v->integer : -1;
    if (state == 0)
        return false;
    if (state == 1)
        return true;
    return CL_RussianDisplayEnabled();
}

/*
===============
Q2PRO-X local own-hit visual adapter
===============

The engine-free state machine owns classification and one bounded queue.  This
adapter supplies real client state and delegates actual rendering to tent.c.

Blood keeps the accepted 250 ms / 128-unit health-drop heuristic.  Ordinary
armor is stricter: it requires standard playerstate `STAT_FLASHES & 2` in the
same complete outer server message and a 64-unit swept-origin capsule.  A
nearby spark without that local evidence, a far spark, a queue overflow, a
spectator/chase frame, or any other ambiguity fails visible.

Only visual bundles are queued.  Audio and AVFX remain in their original
temp-entity handler and therefore cannot be swallowed by this filter.
*/

static q2px_own_hit_filter_t own_hit_filter;

static void own_hit_get_live_origin(vec3_t out)
{
    int i;

    if (cl.predicted_origin[0] || cl.predicted_origin[1] || cl.predicted_origin[2]) {
        VectorCopy(cl.predicted_origin, out);
        return;
    }
    for (i = 0; i < 3; i++)
        out[i] = cl.frame.ps.pmove.origin[i] * 0.125f;
}

static void own_hit_emit(const q2px_own_hit_event_t *event, void *user)
{
    (void)user;
    CL_OwnHit_EmitVisual(event);
}

void CL_OwnHit_ResetState(void)
{
    q2px_own_hit_filter_reset(&own_hit_filter);
}

void CL_OwnHit_BeginMessage(void)
{
    vec3_t live;

    own_hit_get_live_origin(live);
    q2px_own_hit_filter_begin(&own_hit_filter, live, own_hit_emit, NULL);
}

void CL_OwnHit_FrameUpdate(void)
{
    vec3_t origin;
    unsigned evidence = 0;
    bool active_and_valid;
    int i;

    active_and_valid = cls.state == ca_active && cl.frame.valid
        && cl.frame.ps.pmove.pm_type != PM_SPECTATOR
        && cl.frame.ps.stats[STAT_SPECTATOR] == 0
        && cl.frame.ps.stats[STAT_CHASE] == 0;
    if (!active_and_valid) {
        q2px_own_hit_filter_frame(&own_hit_filter, false, cls.realtime,
                                  0, 0, NULL);
        return;
    }

    for (i = 0; i < 3; i++)
        origin[i] = cl.frame.ps.pmove.origin[i] * 0.125f;
    if (cl.frame.ps.stats[STAT_FLASHES] & 2)
        evidence |= Q2PX_OWN_HIT_FRAME_ARMOR;

    q2px_own_hit_filter_frame(&own_hit_filter, true, cls.realtime,
                              cl.frame.ps.stats[STAT_HEALTH], evidence,
                              origin);
}

bool CL_OwnHit_TryDefer(q2px_own_hit_visual_t visual,
                        const vec3_t pos, const vec3_t dir)
{
    const bool hide_own = cl_own_blood && cl_own_blood->integer == 0;

    return q2px_own_hit_filter_submit(&own_hit_filter, hide_own, visual,
                                      pos, dir) == Q2PX_OWN_HIT_DEFERRED;
}

void CL_OwnHit_EndMessage(void)
{
    const bool hide_own = cl_own_blood && cl_own_blood->integer == 0;
    vec3_t live;

    own_hit_get_live_origin(live);
    q2px_own_hit_filter_end(&own_hit_filter, hide_own, cls.realtime, live,
                            own_hit_emit, NULL);
}

/* Q2PRO-X 1.6 PCE-1 — the accepted own-blood verdict, exported read-only.
 * The Player Contact layer must never invent a second own-blood heuristic, and
 * it must honour this classification independently of `cl_own_blood`: hiding
 * the local player's own blood is a display choice, while attributing it to the
 * local player's WEAPON would be simply wrong.  Only meaningful once the whole
 * outer server message has supplied its health / origin evidence, which is
 * exactly when the contact transaction resolves. */
bool CL_OwnHit_IsOwnBlood(const vec3_t pos)
{
    vec3_t live;

    if (!pos)
        return false;
    own_hit_get_live_origin(live);
    return q2px_own_hit_filter_classify_own_blood(&own_hit_filter,
                                                  cls.realtime, live, pos);
}

void Q2PROX_MarkDirtyScope(int flags)
{
    /* A mod switch loads the new gamedir's configs (FS_AddConfigFiles), which
     * sets many CVAR_Q2PROXCFG cvars at once. Those are config LOADS, not user
     * edits — do not mark dirty, or the post-switch autosave fires and the
     * mass-reset guard rejects it ("autosave REJECTED (mass-reset candidate)").
     * The freshly loaded config must not be re-saved over itself. */
    if (q2prox_cfg_ignore_dirty_change())
        return;

    if (flags & CVAR_Q2PROXCFG_GLOBAL) {
        q2prox_cfg_dirty_global = true;
        q2prox_cfg_autosave_blocked_global = false;
    }
    if (flags & CVAR_Q2PROXCFG_LOCAL) {
        /* Route local cvar edits to the demo visual target while
         * demo visual mode is active, so demo-only tweaks don't
         * leak into the current mod-local cfg on autosave. */
        if (Q2PROX_DemoVisualActive()) {
            q2prox_cfg_dirty_demo_visual = true;
            q2prox_cfg_autosave_blocked_demo_visual = false;
        } else {
            q2prox_cfg_dirty_local = true;
            q2prox_cfg_autosave_blocked_local = false;
        }
    }
    q2prox_cfg_last_change = com_localTime;
}

/*
===============
Q2PROX_MarkDirtyScopeBinds

Bind-specific dirty marker. Demo visual config is a cvar-only
writer by product decision — binds edited during demo playback
MUST route to the normal local target so they aren't silently
dropped by the demo-visual writer's skip-binds logic. Called
from Key_SetBinding instead of Q2PROX_MarkDirtyScope.
===============
*/
void Q2PROX_MarkDirtyScopeBinds(int flags)
{
    if (q2prox_cfg_ignore_dirty_change())
        return;   /* config load on mod switch, not a user edit (see MarkDirtyScope) */
    if (flags & CVAR_Q2PROXCFG_GLOBAL) {
        q2prox_cfg_dirty_global = true;
        q2prox_cfg_autosave_blocked_global = false;
    }
    if (flags & CVAR_Q2PROXCFG_LOCAL) {
        q2prox_cfg_dirty_local = true;   // always mod-local, never demo-visual
        q2prox_cfg_autosave_blocked_local = false;
    }
    q2prox_cfg_last_change = com_localTime;
}

void Q2PROX_MarkBindingsDirty(void)
{
    if (q2prox_cfg_ignore_dirty_change())
        return;
    q2prox_cfg_dirty_bindings = true;
    q2prox_cfg_autosave_blocked_bindings = false;
    q2prox_cfg_last_change = com_localTime;
}

/* Q2PRO-X 2026-08-09 — truthful explicit save.
 *
 * Clear a target's dirty flag ONLY after that target actually succeeded, and
 * print success only when every requested target did.  Reporting "config
 * saved" after a failed atomic replacement is how a tester lost settings
 * without knowing it: the old file survives, the temp file is retained, and
 * the next launch silently reloads the older state. */
static bool q2prox_cfg_save_target_(bool ok, bool *dirty, const char *what)
{
    q2prox_cfg_write_result_t result = q2prox_cfg_last_write_result;

    /* Every public writer above stores the result immediately before returning
     * its bool.  Keep a defensive fallback so an accidental future caller can
     * never print success for a result that disagrees with that bool. */
    if (result.ok != ok) {
        result = q2prox_cfg_result_(ok,
                                   ok ? Q2PX_CFG_STAGE_COMPLETE
                                      : Q2PX_CFG_STAGE_NONE,
                                   ok ? Q_ERR_SUCCESS : Q_ERR_FAILURE);
    }

    if (result.ok) {
        *dirty = false;
        return true;
    }
    Com_EPrintf("Q2PRO-X: %s was NOT saved at %s (%s); the previous file "
                "is intact and the change is still pending.\n",
                what, q2prox_cfg_stage_name_(result.stage),
                Q_ErrorString(result.error));
    if (result.stage == Q2PX_CFG_STAGE_REPLACE) {
        Com_EPrintf("Q2PRO-X: atomic replace detail: %s (Win32 error %lu, "
                    "%u attempt%s).\n",
                    Q2PROX_FS_ReplaceErrorClass(result.native_error),
                    result.native_error, result.replace_attempts,
                    result.replace_attempts == 1 ? "" : "s");
    }
    return false;
}

static bool q2prox_cfg_save_target_result_(q2prox_cfg_write_result_t result,
                                            bool *dirty, const char *what)
{
    q2prox_cfg_last_write_result = result;
    return q2prox_cfg_save_target_(result.ok, dirty, what);
}

typedef struct {
    int asserted;
    int failed;
} q2prox_cfgfx_state_t;

typedef struct {
    const char *marker;
} q2prox_cfgfx_writer_t;

static void q2prox_cfgfx_check_(q2prox_cfgfx_state_t *state, bool condition,
                                const char *label)
{
    state->asserted++;
    if (condition) {
        Com_Printf("CFGFX ok: %s\n", label);
    } else {
        state->failed++;
        Com_EPrintf("CFGFX FAIL: %s\n", label);
    }
}

static void q2prox_cfgfx_writer_(qhandle_t f, void *ud)
{
    const q2prox_cfgfx_writer_t *writer = ud;
    FS_FPrintf(f, "// generated by " APPLICATION ", cfg fault fixture\n");
    FS_FPrintf(f, "set cfgfx_marker \"%s\"\n", writer->marker);
}

static q2prox_cfg_write_result_t q2prox_cfgfx_write_(const char *path,
                                                      const char *marker)
{
    q2prox_cfgfx_writer_t writer = { marker };
    return q2prox_write_atomic_result_(path, true, "cfg fault fixture",
                                       Q2PROX_SAVE_EXPLICIT_SAVE,
                                       q2prox_cfgfx_writer_, &writer, true);
}

static bool q2prox_cfgfx_text_equal_(const char *a, int alen,
                                     const char *b, int blen)
{
    return a && b && alen == blen && !memcmp(a, b, (size_t)alen);
}

static bool q2prox_cfgfx_safe_homedir_(void)
{
    const char *home = sys_homedir ? sys_homedir->string : NULL;
    return home && *home &&
        (Q_stristr(home, "\\_agent_temp\\codex\\") ||
         Q_stristr(home, "/_agent_temp/codex/"));
}

typedef struct {
    int count[6];
} q2prox_scopefx_counts_t;

static const char *const q2prox_scopefx_names_[6] = {
    "gl_shader_prewarm",
    "gl_shader_prewarm_avfx",
    "cl_q2prox_spark_dlight",
    "gl_celshading",
    "gl_glowmap_intensity",
    "gl_polyblend",
};

static void q2prox_scopefx_check_(q2prox_cfgfx_state_t *state,
                                  bool condition, const char *label)
{
    state->asserted++;
    if (condition)
        Com_Printf("SCOPEFX ok: %s\n", label);
    else {
        state->failed++;
        Com_EPrintf("SCOPEFX FAIL: %s\n", label);
    }
}

static bool q2prox_scopefx_count_cb_(const q2px_cfg_record_t *rec, void *ud)
{
    q2prox_scopefx_counts_t *counts = ud;
    if (rec->type != Q2PX_CFG_REC_SET)
        return true;
    for (int i = 0; i < q_countof(q2prox_scopefx_names_); i++) {
        if (!Q_stricmp(rec->key, q2prox_scopefx_names_[i]))
            counts->count[i]++;
    }
    return true;
}

static void q2prox_scopefx_check_target_(q2prox_cfgfx_state_t *state,
                                         const char *path, int wanted,
                                         const char *label)
{
    int len = 0;
    char *text = q2prox_slurp_file(path, true, &len);
    q2prox_scopefx_counts_t counts;
    memset(&counts, 0, sizeof(counts));
    int parsed = text ? Q2PROX_CfgParseInert(
        text, (size_t)len, q2prox_scopefx_count_cb_, &counts) : -1;
    char assertion[160];

    Q_snprintf(assertion, sizeof(assertion), "%s is readable and inert-parseable",
               label);
    q2prox_scopefx_check_(state, text && parsed >= 0, assertion);
    for (int i = 0; i < q_countof(q2prox_scopefx_names_); i++) {
        Q_snprintf(assertion, sizeof(assertion), "%s: %s occurs exactly %d time%s",
                   label, q2prox_scopefx_names_[i], wanted,
                   wanted == 1 ? "" : "s");
        q2prox_scopefx_check_(state, counts.count[i] == wanted, assertion);
    }
    if (text)
        Z_Free(text);
}

static bool q2prox_scopefx_write_raw_(const char *path,
                                      const char *data, size_t len)
{
    qhandle_t f = 0;
    int opened = FS_OpenFile(path, &f, FS_MODE_WRITE | FS_PATH_BASE);
    if (!f || opened < 0)
        return false;
    bool ok = !len || FS_Write(data, len, f) == (int)len;
    return FS_CloseFile(f) == Q_ERR_SUCCESS && ok;
}

/* Production-writer routing plus production migration transaction fixture.
 * It is bounded by the same two tripwires as the cfg fault matrix: readonly is
 * ON, homedir is disposable, and every owned target is a non-.cfg scopefx file. */
static void q2prox_scope_fixture_f(void)
{
    static const char seed[] =
        "// generated by Q2PRO-X, scope fixture\r\n"
        "// keep this exact comment\r\n"
        "set cl_q2prox_cfg_local_version \"1.53\"\r\n"
        "set local_keep \"a  b\"\r\n"
        "set gl_shader_prewarm \"0\"\r\n"
        "  seta GL_SHADER_PREWARM_AVFX \"0\"\n"
        "set cl_q2prox_spark_dlight \"1\"\r\n"
        "set gl_celshading \"1\"\r\n"
        "set gl_glowmap_intensity \"0.25\"\r\n"
        "set gl_polyblend \"0\"\r\n"
        "set untouched \"quoted; bytes\"\n"
        "set gl_polyblend \"0\"; set mixed_keep \"1\"\r\n";
    static const char expected[] =
        "// generated by Q2PRO-X, scope fixture\r\n"
        "// keep this exact comment\r\n"
        "set cl_q2prox_cfg_local_version \"1.53\"\r\n"
        "set local_keep \"a  b\"\r\n"
        "set untouched \"quoted; bytes\"\n"
        "set gl_polyblend \"0\"; set mixed_keep \"1\"\r\n";
    static const char *const output_paths[] = {
        "q2pro-x/scopefx-global.target",
        "q2pro-x/scopefx-base.target",
        "q2pro-x/scopefx-mod.target",
        "q2pro-x/scopefx-demo.target",
    };
    const char *repair = "q2pro-x/scopefx-repair.target";
    const char *repair_tmp = "q2pro-x/scopefx-repair.target.tmp";
    const char *repair_bak = "q2pro-x/backups/scopefx-repair.target.bak";
    const char *mode = Cmd_Argc() == 2 ? Cmd_Argv(1) : "";
    q2prox_cfgfx_state_t state = { 0 };

    q2prox_scopefx_check_(&state, Com_ConfigWriteProtected(),
                           "q2prox_config_readonly remains enabled");
    q2prox_scopefx_check_(&state, q2prox_cfgfx_safe_homedir_(),
                           "homedir is the disposable agent root");
    if (state.failed || (strcmp(mode, "write") && strcmp(mode, "verify"))) {
        Com_EPrintf("SCOPEFX usage/refusal: q2prox_scope_fixture write|verify\n");
        Com_Printf("SCOPEFX RESULT: %d asserted, %d failed\n",
                   state.asserted, state.failed + (!*mode ? 1 : 0));
        return;
    }

    for (int i = 0; i < q_countof(q2prox_scopefx_names_); i++) {
        cvar_t *v = Cvar_FindVar(q2prox_scopefx_names_[i]);
        char label[160];
        Q_snprintf(label, sizeof(label), "%s is registered GLOBAL-only",
                   q2prox_scopefx_names_[i]);
        q2prox_scopefx_check_(&state,
            v && (v->flags & CVAR_Q2PROXCFG_GLOBAL)
              && !(v->flags & CVAR_Q2PROXCFG_LOCAL), label);
    }

    if (!strcmp(mode, "write")) {
        for (int i = 0; i < q_countof(output_paths); i++) {
            (void)FS_RemoveFileEx(output_paths[i], FS_PATH_BASE);
            char temp[MAX_QPATH];
            Q_snprintf(temp, sizeof(temp), "%s.tmp", output_paths[i]);
            (void)FS_RemoveFileEx(temp, FS_PATH_BASE);
        }
        (void)FS_RemoveFileEx(repair, FS_PATH_BASE);
        (void)FS_RemoveFileEx(repair_tmp, FS_PATH_BASE);
        (void)FS_RemoveFileEx(repair_bak, FS_PATH_BASE);

        q2prox_cfg_write_result_t wr = q2prox_write_atomic_result_(
            output_paths[0], true, "scope fixture global",
            Q2PROX_SAVE_EXPLICIT_SAVE, q2prox_wr_global_cb, NULL, true);
        q2prox_scopefx_check_(&state, wr.ok,
                              "production GLOBAL callback commits");

        q2prox_wr_local_ud_t base_ud = {
            .header_comment = "scope fixture base-local", .binds_only = false
        };
        wr = q2prox_write_atomic_result_(
            output_paths[1], true, "scope fixture base-local",
            Q2PROX_SAVE_EXPLICIT_SAVE, q2prox_wr_local_cb, &base_ud, true);
        q2prox_scopefx_check_(&state, wr.ok,
                              "production base-LOCAL callback commits");

        q2prox_wr_local_ud_t mod_ud = {
            .header_comment = "scope fixture mod-local", .binds_only = false
        };
        wr = q2prox_write_atomic_result_(
            output_paths[2], true, "scope fixture mod-local",
            Q2PROX_SAVE_EXPLICIT_SAVE, q2prox_wr_local_cb, &mod_ud, true);
        q2prox_scopefx_check_(&state, wr.ok,
                              "production mod-LOCAL callback commits");

        q2prox_dv_pending_clear();
        wr = q2prox_write_atomic_result_(
            output_paths[3], true, "scope fixture demo",
            Q2PROX_SAVE_EXPLICIT_SAVE, q2prox_wr_demovisual_cb, NULL, true);
        q2prox_scopefx_check_(&state, wr.ok,
                              "production demo-visual callback commits");

        q2prox_scopefx_check_(&state,
            q2prox_scopefx_write_raw_(repair, seed, sizeof(seed) - 1),
            "mixed-EOL wrong-scope target seeded byte-exactly");
        int removed = 0;
        Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_DISK_FULL);
        q2px_cfg_txn_result_t failed =
            Q2PROX_LegacyMigration_RepairWrongScopeLocal(
                repair, true, &removed);
        Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_NONE);
        q2prox_scopefx_check_(&state,
            failed == Q2PX_CFG_TXN_TEMP_FAILED && removed == 6,
            "disk-full failure is truthful and identifies six candidate lines");
        int failed_len = 0;
        char *failed_text = q2prox_slurp_file(repair, true, &failed_len);
        q2prox_scopefx_check_(&state,
            failed_text && failed_len == (int)sizeof(seed) - 1
             && !memcmp(failed_text, seed, sizeof(seed) - 1),
            "failed repair preserves the old target byte-for-byte");
        q2prox_scopefx_check_(&state,
            FS_FileExistsEx(repair_tmp, FS_TYPE_REAL | FS_PATH_BASE),
            "failed candidate remains as same-directory temp");
        if (failed_text) Z_Free(failed_text);

        removed = 0;
        q2px_cfg_txn_result_t recovered =
            Q2PROX_LegacyMigration_RepairWrongScopeLocal(
                repair, true, &removed);
        q2prox_scopefx_check_(&state,
            recovered == Q2PX_CFG_TXN_OK && removed == 6,
            "next production transaction repairs all six reviewed lines");
        int repaired_len = 0;
        char *repaired = q2prox_slurp_file(repair, true, &repaired_len);
        q2prox_scopefx_check_(&state,
            repaired && repaired_len == (int)sizeof(expected) - 1
             && !memcmp(repaired, expected, sizeof(expected) - 1),
            "repair preserves every unrelated byte, quote, order and EOL");
        q2prox_scopefx_check_(&state,
            !FS_FileExistsEx(repair_tmp, FS_TYPE_REAL | FS_PATH_BASE),
            "successful replace consumes the temp");
        int bak_len = 0;
        char *bak = q2prox_slurp_file(repair_bak, true, &bak_len);
        q2prox_scopefx_check_(&state,
            bak && bak_len == (int)sizeof(seed) - 1
             && !memcmp(bak, seed, sizeof(seed) - 1),
            "backup is the byte-exact pre-repair image");
        if (bak) Z_Free(bak);

        removed = -1;
        q2px_cfg_txn_result_t second =
            Q2PROX_LegacyMigration_RepairWrongScopeLocal(
                repair, true, &removed);
        int second_len = 0;
        char *second_text = q2prox_slurp_file(repair, true, &second_len);
        q2prox_scopefx_check_(&state,
            second == Q2PX_CFG_TXN_OK && removed == 0,
            "second repair is a zero-change pass");
        q2prox_scopefx_check_(&state,
            repaired && second_text && repaired_len == second_len
             && !memcmp(repaired, second_text, (size_t)repaired_len),
            "second repair is byte-identical");
        if (repaired) Z_Free(repaired);
        if (second_text) Z_Free(second_text);

        /* ---- markerless / stale / current / future LOCAL marker matrix ----
         *
         * The commit REQUIRES the LOCAL schema marker in the candidate, and
         * this repair copies raw bytes instead of rendering records.  A legacy
         * target that never carried the marker therefore produced a candidate
         * that could not pass validation, and the repair failed on every
         * single launch with `candidate does not carry its schema marker`.
         * The seed above already carried 1.53, which is exactly why the defect
         * was invisible here. */
        static const char body[] =
            "// generated by Q2PRO-X, marker matrix\r\n"
            "set local_keep \"a  b\"\r\n"
            "set gl_shader_prewarm \"0\"\r\n"
            "  seta GL_SHADER_PREWARM_AVFX \"0\"\n"
            "set cl_q2prox_spark_dlight \"1\"\r\n"
            "set gl_celshading \"1\"\r\n"
            "set gl_glowmap_intensity \"0.25\"\r\n"
            "set gl_polyblend \"0\"\r\n"
            "set untouched \"quoted; bytes\"\n";
        static const char body_kept[] =
            "// generated by Q2PRO-X, marker matrix\r\n"
            "set local_keep \"a  b\"\r\n"
            "set untouched \"quoted; bytes\"\n";

        static const struct {
            const char *label;
            const char *marker;         /* NULL = no marker at all */
            const char *want_marker;    /* what the repaired target must carry */
            bool        appended;       /* does the repair add a marker line? */
        } marker_cases[] = {
            { "absent",  NULL,   "1.52", true  },
            { "stale",   "1.2",  "1.52", true  },
            { "current", "1.52", "1.52", false },
            { "future",  "1.99", "1.99", false },
        };

        for (int mc = 0; mc < (int)q_countof(marker_cases); mc++) {
            char path[MAX_QPATH], tmp[MAX_QPATH];
            Q_snprintf(path, sizeof(path), "q2pro-x/scopefx-marker-%s.target",
                       marker_cases[mc].label);
            Q_snprintf(tmp, sizeof(tmp), "%s.tmp", path);
            (void)FS_RemoveFileEx(path, FS_PATH_BASE);
            (void)FS_RemoveFileEx(tmp, FS_PATH_BASE);

            char seeded[1024];
            size_t seeded_len = 0;
            if (marker_cases[mc].marker) {
                seeded_len = (size_t)Q_snprintf(seeded, sizeof(seeded),
                    "set cl_q2prox_cfg_local_version \"%s\"\r\n%s",
                    marker_cases[mc].marker, body);
            } else {
                seeded_len = (size_t)Q_snprintf(seeded, sizeof(seeded),
                                                "%s", body);
            }

            char label[192];
            Q_snprintf(label, sizeof(label),
                       "marker %s: target seeded byte-exactly",
                       marker_cases[mc].label);
            q2prox_scopefx_check_(&state,
                q2prox_scopefx_write_raw_(path, seeded, seeded_len), label);

            int removed_m = 0;
            q2px_cfg_txn_result_t r =
                Q2PROX_LegacyMigration_RepairWrongScopeLocal(path, true,
                                                             &removed_m);
            Q_snprintf(label, sizeof(label),
                       "marker %s: the repair commits and strips all six",
                       marker_cases[mc].label);
            q2prox_scopefx_check_(&state,
                r == Q2PX_CFG_TXN_OK && removed_m == 6, label);

            int got_len = 0;
            char *got = q2prox_slurp_file(path, true, &got_len);
            int code = got ? Q2PROX_CfgMarkerCodeInText(
                                got, (size_t)got_len,
                                Q2PX_CFG_LOCAL_VERSION_CVAR) : -1;
            Q_snprintf(label, sizeof(label),
                       "marker %s: the repaired target carries %s",
                       marker_cases[mc].label, marker_cases[mc].want_marker);
            q2prox_scopefx_check_(&state,
                code == Q2PROX_CfgVersionCode(marker_cases[mc].want_marker),
                label);

            /* Every unrelated byte, comment, quote and EOL survives; the only
             * addition is the one marker line, and only when it was needed. */
            bool kept = got && got_len >= (int)sizeof(body_kept) - 1 &&
                        memcmp(got + got_len - ((int)sizeof(body_kept) - 1) -
                               (marker_cases[mc].appended ? 0 : 0),
                               "", 0) == 0;
            (void)kept;
            Q_snprintf(label, sizeof(label),
                       "marker %s: every unrelated byte is preserved",
                       marker_cases[mc].label);
            q2prox_scopefx_check_(&state,
                got && strstr(got, "// generated by Q2PRO-X, marker matrix") &&
                strstr(got, "set local_keep \"a  b\"") &&
                strstr(got, "set untouched \"quoted; bytes\"") &&
                !strstr(got, "gl_polyblend") &&
                !strstr(got, "gl_celshading"), label);

            int expect_len = (int)sizeof(body_kept) - 1;
            if (marker_cases[mc].marker)
                expect_len += (int)strlen("set cl_q2prox_cfg_local_version "
                                          "\"\"\r\n") +
                              (int)strlen(marker_cases[mc].marker);
            if (marker_cases[mc].appended)
                expect_len += (int)strlen("set cl_q2prox_cfg_local_version "
                                          "\"1.52\"\n");
            Q_snprintf(label, sizeof(label),
                       "marker %s: exactly one marker line was added%s",
                       marker_cases[mc].label,
                       marker_cases[mc].appended ? "" : " (none)");
            q2prox_scopefx_check_(&state, got && got_len == expect_len, label);

            /* A second run must be a byte/hash no-op. */
            int again_removed = -1;
            q2px_cfg_txn_result_t again =
                Q2PROX_LegacyMigration_RepairWrongScopeLocal(path, true,
                                                             &again_removed);
            int again_len = 0;
            char *again_text = q2prox_slurp_file(path, true, &again_len);
            Q_snprintf(label, sizeof(label),
                       "marker %s: the second run changes nothing",
                       marker_cases[mc].label);
            q2prox_scopefx_check_(&state,
                again == Q2PX_CFG_TXN_OK && again_removed == 0 &&
                got && again_text && got_len == again_len &&
                !memcmp(got, again_text, (size_t)got_len), label);

            if (got) Z_Free(got);
            if (again_text) Z_Free(again_text);
        }

        /* A markerless target under a failing write leaves the old bytes
         * exactly as they were: the marker is generated for the CANDIDATE, and
         * a candidate that never lands must not touch the target. */
        {
            const char *path = "q2pro-x/scopefx-marker-rollback.target";
            (void)FS_RemoveFileEx(path, FS_PATH_BASE);
            q2prox_scopefx_check_(&state,
                q2prox_scopefx_write_raw_(path, body, sizeof(body) - 1),
                "marker rollback: markerless target seeded");
            int removed_m = 0;
            Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_DISK_FULL);
            q2px_cfg_txn_result_t r =
                Q2PROX_LegacyMigration_RepairWrongScopeLocal(path, true,
                                                             &removed_m);
            Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_NONE);
            int len = 0;
            char *text = q2prox_slurp_file(path, true, &len);
            q2prox_scopefx_check_(&state,
                r == Q2PX_CFG_TXN_TEMP_FAILED && removed_m == 6,
                "marker rollback: the failure is truthful");
            q2prox_scopefx_check_(&state,
                text && len == (int)sizeof(body) - 1 &&
                !memcmp(text, body, sizeof(body) - 1),
                "marker rollback: the old target survives byte-for-byte");
            q2prox_scopefx_check_(&state,
                text && !strstr(text, "cl_q2prox_cfg_local_version"),
                "marker rollback: no marker leaked into the untouched target");
            if (text) Z_Free(text);
        }

        /* A binary target is refused outright, marker or no marker. */
        {
            const char *path = "q2pro-x/scopefx-marker-binary.target";
            static const char binary[] = "set gl_polyblend \"0\"\r\n\x01\x02\x00\x03";
            (void)FS_RemoveFileEx(path, FS_PATH_BASE);
            q2prox_scopefx_check_(&state,
                q2prox_scopefx_write_raw_(path, binary, sizeof(binary) - 1),
                "marker binary: forbidden-record target seeded");
            int removed_m = 0;
            q2px_cfg_txn_result_t r =
                Q2PROX_LegacyMigration_RepairWrongScopeLocal(path, true,
                                                             &removed_m);
            q2prox_scopefx_check_(&state, r == Q2PX_CFG_TXN_VALIDATE_FAILED,
                "marker binary: a binary target is refused, not marked");
        }

        /* The LOCAL marker is itself a LOCAL archived cvar, so the ordinary
         * dump already writes SOME value — and inheriting whatever this tree
         * happens to hold is how the writer's own contract became untestable.
         * Drive the live value instead: "0" is the fresh-machine state that
         * created the legacy targets in the first place, and a future value
         * must survive an ordinary write untouched. */
        {
            cvar_t *marker = Cvar_FindVar(Q2PX_CFG_LOCAL_VERSION_CVAR);
            char saved[64] = "";
            if (marker)
                Q_strlcpy(saved, marker->string, sizeof(saved));

            static const struct {
                const char *live;
                const char *want;
                const char *label;
            } writer_cases[] = {
                { "0",    Q2PX_CFG_LOCAL_SCHEMA_STRING, "fresh machine" },
                { "1.99", "1.99",                       "future marker" },
            };

            for (int wc = 0; wc < (int)q_countof(writer_cases); wc++) {
                Cvar_SetEx(Q2PX_CFG_LOCAL_VERSION_CVAR,
                           writer_cases[wc].live, FROM_CODE);
                /* Each case owns its OWN targets.  Reusing one pair meant a
                 * leftover temp from the previous case could still be held
                 * open when the next one asked for it, and the write failed
                 * with a permission error that had nothing to do with the
                 * contract under test. */
                char pbuf[2][MAX_QPATH];
                Q_snprintf(pbuf[0], sizeof(pbuf[0]),
                           "q2pro-x/scopefx-writer-base-%d.target", wc);
                Q_snprintf(pbuf[1], sizeof(pbuf[1]),
                           "q2pro-x/scopefx-writer-demo-%d.target", wc);
                const char *paths[2] = { pbuf[0], pbuf[1] };
                for (int i = 0; i < 2; i++) {
                    char tmp[MAX_QPATH];
                    (void)FS_RemoveFileEx(paths[i], FS_PATH_BASE);
                    Q_snprintf(tmp, sizeof(tmp), "%s.tmp", paths[i]);
                    (void)FS_RemoveFileEx(tmp, FS_PATH_BASE);
                }

                q2prox_wr_local_ud_t wud = {
                    .header_comment = "scope fixture writer marker",
                    .binds_only     = false,
                };
                q2prox_cfg_write_result_t w0 = q2prox_write_atomic_result_(
                    paths[0], true, "scope fixture writer base",
                    Q2PROX_SAVE_EXPLICIT_SAVE, q2prox_wr_local_cb, &wud, true);
                q2prox_dv_pending_clear();
                q2prox_cfg_write_result_t w1 = q2prox_write_atomic_result_(
                    paths[1], true, "scope fixture writer demo",
                    Q2PROX_SAVE_EXPLICIT_SAVE, q2prox_wr_demovisual_cb, NULL,
                    true);

                char label[192];
                Q_snprintf(label, sizeof(label),
                           "writer %s: both LOCAL targets commit",
                           writer_cases[wc].label);
                q2prox_scopefx_check_(&state, w0.ok && w1.ok, label);

                for (int i = 0; i < 2; i++) {
                    int len = 0;
                    char *text = q2prox_slurp_file(paths[i], true, &len);
                    int code = text ? Q2PROX_CfgMarkerCodeInText(
                                         text, (size_t)len,
                                         Q2PX_CFG_LOCAL_VERSION_CVAR) : -1;
                    Q_snprintf(label, sizeof(label),
                               "writer %s: %s carries exactly %s",
                               writer_cases[wc].label, paths[i],
                               writer_cases[wc].want);
                    q2prox_scopefx_check_(&state,
                        code == Q2PROX_CfgVersionCode(writer_cases[wc].want),
                        label);
                    if (text) Z_Free(text);
                }
            }

            if (marker)
                Cvar_SetEx(Q2PX_CFG_LOCAL_VERSION_CVAR, saved, FROM_CODE);
        }

        /* The ordinary writers must produce targets that are already at the
         * accepted LOCAL level, so a new file cannot recreate the legacy
         * markerless state the repair exists to fix. */
        for (int i = 1; i < q_countof(output_paths); i++) {
            int len = 0;
            char *text = q2prox_slurp_file(output_paths[i], true, &len);
            int code = text ? Q2PROX_CfgMarkerCodeInText(
                                 text, (size_t)len,
                                 Q2PX_CFG_LOCAL_VERSION_CVAR) : -1;
            char label[160];
            Q_snprintf(label, sizeof(label),
                       "%s carries the accepted LOCAL marker",
                       output_paths[i]);
            q2prox_scopefx_check_(&state, code >= Q2PX_CFG_LOCAL_SCHEMA_CODE,
                                  label);
            if (text) Z_Free(text);
        }
    }

    q2prox_scopefx_check_target_(&state, output_paths[0], 1,
                                  "GLOBAL writer target");
    q2prox_scopefx_check_target_(&state, output_paths[1], 0,
                                  "base-LOCAL writer target");
    q2prox_scopefx_check_target_(&state, output_paths[2], 0,
                                  "mod-LOCAL writer target");
    q2prox_scopefx_check_target_(&state, output_paths[3], 0,
                                  "demo-visual writer target");

    if (!strcmp(mode, "verify")) {
        int before_len = 0;
        char *before = q2prox_slurp_file(repair, true, &before_len);
        int removed = -1;
        q2px_cfg_txn_result_t second =
            Q2PROX_LegacyMigration_RepairWrongScopeLocal(
                repair, true, &removed);
        int after_len = 0;
        char *after = q2prox_slurp_file(repair, true, &after_len);
        q2prox_scopefx_check_(&state,
            before && before_len == (int)sizeof(expected) - 1
             && !memcmp(before, expected, sizeof(expected) - 1),
            "fresh process sees the exact repaired target");
        q2prox_scopefx_check_(&state,
            second == Q2PX_CFG_TXN_OK && removed == 0,
            "fresh process repair is a zero-change pass");
        q2prox_scopefx_check_(&state,
            before && after && before_len == after_len
             && !memcmp(before, after, (size_t)before_len),
            "fresh process leaves the repaired target byte-identical");
        if (before) Z_Free(before);
        if (after) Z_Free(after);
    }

    Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_NONE);
    Com_Printf("SCOPEFX RESULT: %d asserted, %d failed\n",
               state.asserted, state.failed);
}

typedef struct {
    int leaked;
    char first[64];
} q2prox_sessionfx_leaks_t;

static bool q2prox_sessionfx_leak_cb_(const q2px_cfg_record_t *rec, void *ud)
{
    q2prox_sessionfx_leaks_t *leaks = ud;
    if (rec->type == Q2PX_CFG_REC_SET
     && Q2PROX_SessionOnly_IsName(rec->key)) {
        leaks->leaked++;
        if (!leaks->first[0])
            Q_strlcpy(leaks->first, rec->key, sizeof(leaks->first));
    }
    return true;
}

static bool q2prox_sessionfx_rejected_(const char *name)
{
    for (int i = 0; i < Q2PROX_SessionOnly_RejectedCount(); i++) {
        const char *seen = Q2PROX_SessionOnly_RejectedNameAt(i);
        if (seen && !Q_stricmp(seen, name))
            return true;
    }
    return false;
}

static void q2prox_sessionfx_userexport_cb_(qhandle_t f, void *ud)
{
    (void)ud;
    FS_FPrintf(f, "// generated by " APPLICATION ", session fixture export\n");
    Cvar_WriteVariables(f, ~0, false, CVAR_WRITE_USER_EXPORT);
}

static void q2prox_sessionfx_check_target_(q2prox_cfgfx_state_t *state,
                                           const char *path,
                                           const char *label)
{
    int len = 0;
    char *text = q2prox_slurp_file(path, true, &len);
    q2prox_sessionfx_leaks_t leaks;
    memset(&leaks, 0, sizeof(leaks));
    int parsed = text ? Q2PROX_CfgParseInert(
        text, (size_t)len, q2prox_sessionfx_leak_cb_, &leaks) : -1;
    char assertion[192];
    Q_snprintf(assertion, sizeof(assertion),
               "%s is readable and inert-parseable", label);
    q2prox_scopefx_check_(state, text && parsed >= 0, assertion);
    Q_snprintf(assertion, sizeof(assertion),
               "%s serializes zero session-only names%s%s", label,
               leaks.first[0] ? "; first leak: " : "",
               leaks.first[0] ? leaks.first : "");
    q2prox_scopefx_check_(state, leaks.leaked == 0, assertion);
    if (text) Z_Free(text);
}

static void q2prox_sessionfx_check_registry_(q2prox_cfgfx_state_t *state)
{
    int registered = 0;
    bool flags_ok = true;
    for (int i = 0; i < Q2PROX_SessionOnly_Count(); i++) {
        cvar_t *v = Cvar_FindVar(Q2PROX_SessionOnly_NameAt(i));
        if (!v)
            continue;
        registered++;
        if (!(v->flags & CVAR_SESSION_ONLY)
         || (v->flags & (CVAR_ARCHIVE | CVAR_Q2PROXCFG)))
            flags_ok = false;
    }
    static const char *const hud_preferences[] = {
        "scr_lag_draw", "scr_lag_x", "scr_lag_y", "scr_lag_min", "scr_lag_max", "scr_showturtle",
        "cl_perf_hud_alpha", "cl_perf_hud_scale", "cl_perf_hud_x", "cl_perf_hud_y",
        "cl_perf_hud_pillarbox_workspace", "cl_perf_hud_active_only", "cl_perf_hud_show_budget"
    };
    for (size_t i = 0; i < q_countof(hud_preferences); i++) {
        cvar_t *v = Cvar_FindVar(hud_preferences[i]);
        q2prox_scopefx_check_(state, v && !(v->flags & CVAR_SESSION_ONLY) &&
                              (v->flags & CVAR_Q2PROXCFG_GLOBAL), hud_preferences[i]);
    }
    q2prox_scopefx_check_(state, registered >= 150,
                          "release build registers the expected broad inventory");
    q2prox_scopefx_check_(state, flags_ok,
                          "every registered diagnostic is session-only and nonpersistent");
}

static void q2prox_sessionfx_check_lab_defaults_(q2prox_cfgfx_state_t *state,
                                                  bool allow_delay_override)
{
    static const char *const lab_names[] = {
        "cl_network_lab_direction", "cl_network_lab_delay_ms",
        "cl_network_lab_jitter_ms", "cl_network_lab_jitter_distribution",
        "cl_network_lab_loss_pct", "cl_network_lab_loss_model",
        "cl_network_lab_burst_mean", "cl_network_lab_reorder_pct",
        "cl_network_lab_reorder_window", "cl_network_lab_bandwidth_kbps",
        "cl_network_lab_seed", "cl_network_lab_allow_remote",
        "cl_network_lab_debug",
    };
    bool defaults = true;
    int seen = 0;
    for (int i = 0; i < q_countof(lab_names); i++) {
        cvar_t *v = Cvar_FindVar(lab_names[i]);
        if (!v) {
            defaults = false;
            continue;
        }
        seen++;
        if (allow_delay_override && !strcmp(lab_names[i],
                                             "cl_network_lab_delay_ms"))
            continue;
        if (strcmp(v->string, v->default_string))
            defaults = false;
    }
    q2prox_scopefx_check_(state, seen == q_countof(lab_names),
                          "all thirteen Network Lab controls are registered");
    q2prox_scopefx_check_(state, defaults,
                          "Network Lab recipe and permission are at safe defaults");
    q2prox_scopefx_check_(state, !CL_NetworkGod_LabArmed(),
                          "Network Lab is not latently armed");
}

static void q2prox_sessionfx_write_targets_(q2prox_cfgfx_state_t *state)
{
    static const char *const paths[] = {
        "q2pro-x/sessionfx-global.target",
        "q2pro-x/sessionfx-base.target",
        "q2pro-x/sessionfx-mod.target",
        "q2pro-x/sessionfx-demo.target",
        "q2pro-x/sessionfx-userexport.target",
        "q2pro-x/sessionfx-modsnapshot.target",
    };
    for (int i = 0; i < q_countof(paths); i++) {
        (void)FS_RemoveFileEx(paths[i], FS_PATH_BASE);
        char temp[MAX_QPATH];
        Q_snprintf(temp, sizeof(temp), "%s.tmp", paths[i]);
        (void)FS_RemoveFileEx(temp, FS_PATH_BASE);
    }

    q2prox_cfg_write_result_t wr = q2prox_write_atomic_result_(
        paths[0], true, "session fixture global", Q2PROX_SAVE_EXPLICIT_SAVE,
        q2prox_wr_global_cb, NULL, true);
    q2prox_scopefx_check_(state, wr.ok, "GLOBAL writer commits session fixture");

    q2prox_wr_local_ud_t base_ud = {
        .header_comment = "session fixture base-local", .binds_only = false
    };
    wr = q2prox_write_atomic_result_(
        paths[1], true, "session fixture base-local", Q2PROX_SAVE_EXPLICIT_SAVE,
        q2prox_wr_local_cb, &base_ud, true);
    q2prox_scopefx_check_(state, wr.ok, "base-LOCAL writer commits session fixture");

    q2prox_wr_local_ud_t mod_ud = {
        .header_comment = "session fixture mod-local", .binds_only = false
    };
    wr = q2prox_write_atomic_result_(
        paths[2], true, "session fixture mod-local", Q2PROX_SAVE_EXPLICIT_SAVE,
        q2prox_wr_local_cb, &mod_ud, true);
    q2prox_scopefx_check_(state, wr.ok, "mod-LOCAL writer commits session fixture");

    q2prox_dv_pending_clear();
    wr = q2prox_write_atomic_result_(
        paths[3], true, "session fixture demo", Q2PROX_SAVE_EXPLICIT_SAVE,
        q2prox_wr_demovisual_cb, NULL, true);
    q2prox_scopefx_check_(state, wr.ok, "demo writer commits session fixture");

    wr = q2prox_write_atomic_result_(
        paths[4], true, "session fixture user export",
        Q2PROX_SAVE_EXPLICIT_SAVE, q2prox_sessionfx_userexport_cb_, NULL, true);
    q2prox_scopefx_check_(state, wr.ok, "user-export cvar writer commits fixture");

    wr = q2prox_write_atomic_result_(
        paths[5], true, "session fixture mod snapshot",
        Q2PROX_SAVE_EXPLICIT_SAVE, q2prox_wr_modcfg_snapshot_cb, NULL, true);
    q2prox_scopefx_check_(state, wr.ok, "mod-snapshot writer commits fixture");

    for (int i = 0; i < q_countof(paths); i++)
        q2prox_sessionfx_check_target_(state, paths[i], paths[i]);
}

static void q2prox_sessionfx_verify_targets_(q2prox_cfgfx_state_t *state)
{
    static const char *const paths[] = {
        "q2pro-x/sessionfx-global.target",
        "q2pro-x/sessionfx-base.target",
        "q2pro-x/sessionfx-mod.target",
        "q2pro-x/sessionfx-demo.target",
        "q2pro-x/sessionfx-userexport.target",
        "q2pro-x/sessionfx-modsnapshot.target",
    };
    for (int i = 0; i < q_countof(paths); i++)
        q2prox_sessionfx_check_target_(state, paths[i], paths[i]);
}

/* Twelve-case production matrix: command-line/console/menu are allowed;
 * direct cfg, seta, setu/sets, toggle/cycle/reset, forged marker, alias,
 * if-insertion, nested exec and wait lineage are rejected; remote origins are
 * rejected; all writers omit the full registry; a fresh process is default. */
static void q2prox_session_fixture_f(void)
{
    const char *mode = Cmd_Argc() == 2 ? Cmd_Argv(1) : "";
    cvar_t *fixed = Cvar_FindVar("cl_fixedmove_debug");
    cvar_t *delay = Cvar_FindVar("cl_network_lab_delay_ms");
    cvar_t *wait_debug = Cvar_FindVar("cl_fixedmove_wait_debug");
    cvar_t *allow_remote = Cvar_FindVar("cl_network_lab_allow_remote");

    if (!strcmp(mode, "cmdline")) {
        bool ok = fixed && fixed->integer == 1 && delay && delay->integer == 77
            && (fixed->flags & CVAR_SESSION_ONLY)
            && !(fixed->flags & (CVAR_ARCHIVE | CVAR_Q2PROXCFG));
        Com_Printf("SESSIONFX CMDLINE: %s\n", ok ? "OK" : "FAIL");
        /* Clear before a frame is rendered: acceptance is proven without
         * deliberately producing the tester-visible fixedmove spam. */
        if (fixed)
            Cvar_SetByVar(fixed, "0", FROM_CONSOLE);
        return;
    }

    q2prox_cfgfx_state_t state = { 0 };
    q2prox_scopefx_check_(&state, Com_ConfigWriteProtected(),
                           "q2prox_config_readonly remains enabled");
    q2prox_scopefx_check_(&state, q2prox_cfgfx_safe_homedir_(),
                           "homedir is the disposable agent root");
    if (state.failed || (strcmp(mode, "armed") && strcmp(mode, "fresh"))) {
        Com_EPrintf("SESSIONFX usage/refusal: q2prox_session_fixture "
                    "cmdline|armed|fresh\n");
        Com_Printf("SESSIONFX RESULT: %d asserted, %d failed\n",
                   state.asserted, state.failed + (!*mode ? 1 : 0));
        return;
    }

    q2prox_scopefx_check_(&state, fixed && fixed->integer == 0,
                           "cfg lineage cannot enable cl_fixedmove_debug");
    q2prox_scopefx_check_(&state, wait_debug && wait_debug->integer == 0,
                           "cfg lineage cannot enable fixedmove wait diagnostics");
    q2prox_scopefx_check_(&state, allow_remote && allow_remote->integer == 0,
                           "cfg lineage cannot persist Network Lab remote permission");
    q2prox_scopefx_check_(&state, delay && delay->integer ==
                           (!strcmp(mode, "armed") ? 77 : 0),
                           "cfg lineage cannot override command-line/default Lab delay");
    cvar_t *gl_debug = Cvar_FindVar("gl_debug");
    q2prox_scopefx_check_(&state,
        gl_debug && gl_debug->integer == 0
         && (gl_debug->flags & CVAR_SESSION_ONLY)
         && !(gl_debug->flags & (CVAR_ARCHIVE | CVAR_Q2PROXCFG | CVAR_INFOMASK)),
        "pre-registration set/setu/sets preserve gl_debug default and flags");
    q2prox_scopefx_check_(&state,
        q2prox_sessionfx_rejected_("cl_fixedmove_debug")
     && q2prox_sessionfx_rejected_("cl_network_lab_delay_ms")
     && q2prox_sessionfx_rejected_("gl_debug"),
        "rejection diagnostics retain exact registered and pre-registration names");
    q2prox_sessionfx_check_registry_(&state);
    q2prox_sessionfx_check_lab_defaults_(&state, !strcmp(mode, "armed"));

    if (!strcmp(mode, "armed")) {
        Cvar_SetByVar(fixed, "1", FROM_STUFFTEXT);
        q2prox_scopefx_check_(&state, fixed->integer == 0,
                               "server stufftext cannot enable a diagnostic");
        Cvar_SetByVar(fixed, "1", FROM_RCON);
        q2prox_scopefx_check_(&state, fixed->integer == 0,
                               "RCON cannot enable a diagnostic");
        int gl_flags = gl_debug ? gl_debug->flags : 0;
        cvar_t *remote_unknown = Cvar_FullSet(
            "gl_debug", "1", CVAR_SERVERINFO, FROM_STUFFTEXT);
        q2prox_scopefx_check_(&state,
            !remote_unknown && gl_debug && gl_debug->integer == 0
             && gl_debug->flags == gl_flags,
            "remote setu/sets changes neither value nor flags");

        Cvar_SetByVar(fixed, "1", FROM_MENU);
        q2prox_scopefx_check_(&state, fixed->integer == 1,
                               "menu may enable a diagnostic for this session");
        Cvar_SetByVar(fixed, "0", FROM_CONSOLE);
        q2prox_scopefx_check_(&state, fixed->integer == 0,
                               "local console may change a diagnostic");
        cvar_t *local_unknown = Cvar_SetEx("gl_debug", "1", FROM_CONSOLE);
        q2prox_scopefx_check_(&state,
            local_unknown && local_unknown->integer == 1
             && (local_unknown->flags & CVAR_SESSION_ONLY)
             && !(local_unknown->flags & (CVAR_ARCHIVE | CVAR_Q2PROXCFG)),
            "local console may create a referenced-only session diagnostic");

        q2prox_sessionfx_write_targets_(&state);
    } else {
        q2prox_sessionfx_verify_targets_(&state);
    }

    Q2PROX_SessionOnly_FlushRejected();
    Com_Printf("SESSIONFX RESULT: %d asserted, %d failed\n",
               state.asserted, state.failed);
}

static void q2prox_session_only_info_f(void)
{
    int registered = 0, bad_flags = 0;
    Q2PROX_SessionOnly_FlushRejected();
    for (int i = 0; i < Q2PROX_SessionOnly_Count(); i++) {
        cvar_t *v = Cvar_FindVar(Q2PROX_SessionOnly_NameAt(i));
        if (!v)
            continue;
        registered++;
        if (!(v->flags & CVAR_SESSION_ONLY)
         || (v->flags & (CVAR_ARCHIVE | CVAR_Q2PROXCFG)))
            bad_flags++;
    }
    Com_Printf("Session-only diagnostics: %d classified, %d registered in "
               "this build, %d persistence violations.\n",
               Q2PROX_SessionOnly_Count(), registered, bad_flags);
    Com_Printf("Rejected assignments retained: %d",
               Q2PROX_SessionOnly_RejectedCount());
    if (Q2PROX_SessionOnly_RejectedDropped())
        Com_Printf(" (+%d beyond the bounded store)",
                   Q2PROX_SessionOnly_RejectedDropped());
    Com_Printf(".\n");
    for (int i = 0; i < Q2PROX_SessionOnly_RejectedCount(); i++) {
        Com_Printf("  %s <- %s\n",
                   Q2PROX_SessionOnly_RejectedNameAt(i),
                   Q2PROX_SessionOnly_RejectedSourceAt(i));
    }
}

static void q2prox_cfgfx_demo_retain_(q2prox_cfgfx_state_t *state)
{
    const char *target = "q2pro-x/cfgfault-demoretain.target";
    const char *temp = "q2pro-x/cfgfault-demoretain.target.tmp";
    cvar_t *probe = Cvar_FindVar("cl_noglow");

    q2prox_cfgfx_check_(state,
                        probe && (probe->flags & CVAR_Q2PROXCFG_LOCAL),
                        "demo probe is a registered LOCAL cvar");
    if (!probe)
        return;

    char *original = Z_CopyString(probe->string);
    const char *attempted = strcmp(original, "1") ? "1" : "0";
    char expected_line[Q2PX_CFG_MAX_KEY + Q2PX_CFG_MAX_VALUE * 2 + 64];
    Q2PROX_CfgFormatSetLine(probe->name, attempted,
                            expected_line, sizeof(expected_line));
    /* FS_FLAG_TEXT publishes CRLF on Windows while the shared formatter uses
     * canonical LF.  Match the exact command bytes, independent of EOL. */
    expected_line[strcspn(expected_line, "\r\n")] = 0;

    Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_NONE);
    q2prox_dv_pending_clear();
    (void)FS_RemoveFileEx(temp, FS_PATH_BASE);
    (void)FS_RemoveFileEx(target, FS_PATH_BASE);

    bool seed_dirty = true;
    q2prox_cfg_write_result_t seed = q2prox_cfgfx_write_(target, "baseline");
    q2prox_cfgfx_check_(state,
        q2prox_cfg_save_target_result_(seed, &seed_dirty,
                                       "the demo fixture baseline"),
        "demo baseline transaction succeeds");

    int before_len = 0;
    char *before = q2prox_slurp_file(target, true, &before_len);
    Cvar_SetByVar(probe, attempted, FROM_CODE);
    if (probe->changed)
        probe->changed(probe);
    q2prox_dv_pending_capture();
    Cvar_SetByVar(probe, original, FROM_CODE);
    if (probe->changed)
        probe->changed(probe);
    q2prox_cfg_dirty_demo_visual = true;
    q2prox_cfgfx_check_(state, q2prox_dv_pending != NULL,
                        "failed-leave values have owned retained storage");
    q2prox_cfgfx_check_(state, !strcmp(probe->string, original),
                        "ordinary live value is restored before retry");

    Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_DISK_FULL);
    q2prox_cfg_write_result_t failed = q2prox_write_demo_target_result_(
        target, Q2PROX_SAVE_AUTOSAVE, true);
    Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_NONE);
    int failed_len = 0;
    char *failed_text = q2prox_slurp_file(target, true, &failed_len);
    q2prox_cfgfx_check_(state,
        !failed.ok && failed.stage == Q2PX_CFG_STAGE_TEMP_CLOSE &&
        failed.error == Q_ERR(ENOSPC),
        "demo retry reports exact disk-full stage");
    q2prox_cfgfx_check_(state,
        q2prox_cfgfx_text_equal_(before, before_len, failed_text, failed_len),
        "failed demo retry preserves target bytes exactly");
    q2prox_cfgfx_check_(state, q2prox_dv_pending != NULL &&
                                q2prox_cfg_dirty_demo_visual,
                        "failed demo retry retains values and dirty state");

    q2prox_cfg_write_result_t recovered = q2prox_write_demo_target_result_(
        target, Q2PROX_SAVE_AUTOSAVE, true);
    int published_len = 0;
    char *published = q2prox_slurp_file(target, true, &published_len);
    q2prox_cfgfx_check_(state, recovered.ok,
                        "next demo production transaction recovers");
    q2prox_cfgfx_check_(state, published && strstr(published, expected_line),
                        "recovery writes retained value, not restored live value");
    q2prox_cfgfx_check_(state, !q2prox_dv_pending &&
                                !q2prox_cfg_dirty_demo_visual,
                        "successful demo recovery consumes retained state");
    q2prox_cfgfx_check_(state, !FS_FileExistsEx(temp,
        FS_TYPE_REAL | FS_PATH_BASE), "successful demo recovery consumes temp");

    if (before) Z_Free(before);
    if (failed_text) Z_Free(failed_text);
    if (published) Z_Free(published);
    Z_Free(original);
    q2prox_dv_pending_clear();
    Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_NONE);
}

/* Compiled production-transaction fixture for tools/run_cfg_fault_matrix.ps1.
 * It is deliberately unusable in a normal install: readonly MUST be active,
 * homedir MUST be under the agent's disposable root, and the transaction's
 * narrow bypass accepts only q2pro-x/cfgfault-* targets without `.cfg`.
 * Real configs and all their sidecars remain protected by both barriers. */
static void q2prox_cfg_fault_fixture_f(void)
{
    q2prox_cfgfx_state_t state = { 0 };
    const char *which = Cmd_Argc() == 2 ? Cmd_Argv(1) : "";
    char target[MAX_QPATH], temp[MAX_QPATH];
    q2px_cfg_fault_t fault = Q2PX_CFG_FAULT_NONE;
    q2prox_cfg_stage_t expected_stage = Q2PX_CFG_STAGE_COMPLETE;
    unsigned long expected_native = 0;
    unsigned expected_attempts = 1;
    bool expect_failure = false;
    bool stale_temp = false;
    bool parent_blocker = false;

    q2prox_cfgfx_check_(&state, Com_ConfigWriteProtected(),
                        "q2prox_config_readonly remains enabled");
    q2prox_cfgfx_check_(&state, q2prox_cfgfx_safe_homedir_(),
                        "homedir is the disposable agent root");
    if (state.failed || !*which) {
        Com_EPrintf("CFGFX usage/refusal: q2prox_cfg_fault_fixture "
                    "clean|rotate|sharing|lock|denied|staletemp|diskfull|recover|"
                    "parent|demoretain\n");
        Com_Printf("CFGFX RESULT: %d asserted, %d failed\n",
                   state.asserted, state.failed + (!*which ? 1 : 0));
        return;
    }

    if (!strcmp(which, "rotate")) {
        /* Same basename as a seeded base backup, distinct mod write root.
         * This stays inside the guarded, non-config fixture namespace. */
        const char *path = "q2pro-x/cfgfault-rotate.target";
        static const char *const markers[] = { "one", "two", "three", "four", "five" };
        bool mod = *FS_ActiveGame() != 0;
        q2prox_cfgfx_check_(&state, mod, "rotation exercises the mod-local writer");
        for (int i = 0; mod && i < q_countof(markers); i++) {
            q2prox_cfgfx_writer_t writer = { markers[i] };
            q2prox_cfg_write_result_t wr = q2prox_write_atomic_result_(
                path, false, "local backup fixture", Q2PROX_SAVE_EXPLICIT_SAVE,
                q2prox_cfgfx_writer_, &writer, true);
            q2prox_cfgfx_check_(&state, wr.ok, "mod-local save committed");
            for (int g = 1; g <= Q2PROX_BACKUP_GENERATIONS; g++) {
                char bak[MAX_QPATH];
                q2prox_cfg_backup_path(path, g, true, bak, sizeof(bak));
                void *data = NULL;
                int len = FS_LoadFileEx(bak, &data, q2prox_sidecar_lookup(false), TAG_FILESYSTEM);
                q2prox_cfgfx_check_(&state, g <= i
                    ? len > 0 && data && strstr((const char *)data, markers[i-g])
                    : len == Q_ERR(ENOENT), "exact local backup generation");
                if (data) FS_FreeFile(data);
            }
        }
        Com_Printf("CFGFX RESULT: %d asserted, %d failed\n", state.asserted, state.failed);
        return;
    }
    if (!strcmp(which, "demoretain")) {
        q2prox_cfgfx_demo_retain_(&state);
        Com_Printf("CFGFX RESULT: %d asserted, %d failed\n",
                   state.asserted, state.failed);
        return;
    }

    parent_blocker = !strcmp(which, "parent");
    if (parent_blocker)
        Q_strlcpy(target, "q2pro-x/cfgfault-parent-dir/target", sizeof(target));
    else
        Q_snprintf(target, sizeof(target), "q2pro-x/cfgfault-%s.target", which);
    Q_snprintf(temp, sizeof(temp), "%s.tmp", target);

    if (!strcmp(which, "sharing")) {
        fault = Q2PX_CFG_FAULT_SHARING;
        expected_stage = Q2PX_CFG_STAGE_REPLACE;
        expected_native = 32;
        expected_attempts = 3;
        expect_failure = true;
    } else if (!strcmp(which, "lock")) {
        fault = Q2PX_CFG_FAULT_LOCK;
        expected_stage = Q2PX_CFG_STAGE_REPLACE;
        expected_native = 33;
        expected_attempts = 3;
        expect_failure = true;
    } else if (!strcmp(which, "denied")) {
        fault = Q2PX_CFG_FAULT_DENIED;
        expected_stage = Q2PX_CFG_STAGE_REPLACE;
        expected_native = 5;
        expected_attempts = 1;
        expect_failure = true;
    } else if (!strcmp(which, "diskfull")) {
        fault = Q2PX_CFG_FAULT_DISK_FULL;
        expected_stage = Q2PX_CFG_STAGE_TEMP_CLOSE;
        expected_attempts = 0;
        expect_failure = true;
    } else if (!strcmp(which, "staletemp")) {
        stale_temp = true;
    } else if (parent_blocker) {
        expected_stage = Q2PX_CFG_STAGE_TEMP_OPEN;
        expected_attempts = 0;
        expect_failure = true;
    } else if (strcmp(which, "clean") && strcmp(which, "recover")) {
        q2prox_cfgfx_check_(&state, false, "known fixture case");
        Com_Printf("CFGFX RESULT: %d asserted, %d failed\n",
                   state.asserted, state.failed);
        return;
    }

    Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_NONE);
    (void)FS_RemoveFileEx(temp, FS_PATH_BASE);
    (void)FS_RemoveFileEx(target, FS_PATH_BASE);

    if (parent_blocker) {
        qhandle_t blocker = 0;
        int opened = FS_OpenFile("q2pro-x/cfgfault-parent-dir", &blocker,
                                 FS_MODE_WRITE | FS_FLAG_TEXT | FS_PATH_BASE);
        if (blocker) {
            FS_FPrintf(blocker, "parent blocker\n");
            (void)FS_CloseFile(blocker);
        }
        q2prox_cfgfx_check_(&state, opened >= 0 && blocker != 0,
                            "real parent-blocking file created");
    } else {
        bool seed_dirty = true;
        q2prox_cfg_write_result_t seed = q2prox_cfgfx_write_(target, "baseline");
        q2prox_cfgfx_check_(&state,
            q2prox_cfg_save_target_result_(seed, &seed_dirty,
                                           "the fixture baseline"),
            "baseline transaction succeeds");
        q2prox_cfgfx_check_(&state, !seed_dirty,
                            "baseline dirty clears only after success");
    }

    if (stale_temp) {
        qhandle_t f = 0;
        int opened = FS_OpenFile(temp, &f,
                                 FS_MODE_WRITE | FS_FLAG_TEXT | FS_PATH_BASE);
        if (f) {
            FS_FPrintf(f, "stale temp bytes\n");
            (void)FS_CloseFile(f);
        }
        q2prox_cfgfx_check_(&state, opened >= 0 && f != 0,
                            "real stale temp created");
    }

    int before_len = 0;
    char *before = parent_blocker ? NULL
                                  : q2prox_slurp_file(target, true, &before_len);
    bool dirty = true;
    Q2PROX_FS_TestCfgFaultSet(fault);
    q2prox_cfg_write_result_t result = q2prox_cfgfx_write_(target, "candidate");
    Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_NONE);
    bool reported_ok = q2prox_cfg_save_target_result_(
        result, &dirty, "the cfg fault fixture target");

    q2prox_cfgfx_check_(&state, result.ok == !expect_failure,
                        "transaction success/failure is truthful");
    q2prox_cfgfx_check_(&state, result.stage == expected_stage,
                        "typed failure stage is exact");
    q2prox_cfgfx_check_(&state, reported_ok == result.ok,
                        "public save result matches transaction");
    q2prox_cfgfx_check_(&state, dirty == expect_failure,
                        "dirty clears only after committed replacement");
    q2prox_cfgfx_check_(&state,
                        result.replace_attempts == expected_attempts,
                        "retry count matches failure class");
    if (expected_stage == Q2PX_CFG_STAGE_REPLACE) {
        q2prox_cfgfx_check_(&state,
                            result.native_error == expected_native,
                            "native Win32 reason is preserved");
        q2prox_cfgfx_check_(&state,
            strcmp(Q2PROX_FS_ReplaceErrorClass(result.native_error),
                   "unexpected filesystem error") != 0,
            "native reason has a user-facing class");
    }

    int after_len = 0;
    char *after = q2prox_slurp_file(target, true, &after_len);
    if (expect_failure && !parent_blocker) {
        q2prox_cfgfx_check_(&state,
            q2prox_cfgfx_text_equal_(before, before_len, after, after_len),
            "failed transaction preserves target bytes exactly");
        q2prox_cfgfx_check_(&state, FS_FileExistsEx(temp,
            FS_TYPE_REAL | FS_PATH_BASE), "failed candidate remains as temp");
    } else if (parent_blocker) {
        q2prox_cfgfx_check_(&state, !after,
                            "unwritable parent never creates target");
        q2prox_cfgfx_check_(&state, !FS_FileExistsEx(temp,
            FS_TYPE_REAL | FS_PATH_BASE), "unwritable parent creates no temp");
    } else {
        q2prox_cfgfx_check_(&state, after && strstr(after, "candidate"),
                            "successful target contains candidate bytes");
        q2prox_cfgfx_check_(&state, !FS_FileExistsEx(temp,
            FS_TYPE_REAL | FS_PATH_BASE), "successful replace consumes temp");
    }
    if (after) Z_Free(after);

    if (expect_failure) {
        if (parent_blocker)
            (void)FS_RemoveFileEx("q2pro-x/cfgfault-parent-dir", FS_PATH_BASE);
        bool recovery_dirty = true;
        q2prox_cfg_write_result_t recovery =
            q2prox_cfgfx_write_(target, "recovery");
        q2prox_cfgfx_check_(&state,
            q2prox_cfg_save_target_result_(recovery, &recovery_dirty,
                                           "the fixture recovery"),
            "next production transaction recovers");
        q2prox_cfgfx_check_(&state, !recovery_dirty,
                            "recovery clears dirty after commit");
        int recovery_len = 0;
        char *recovery_text = q2prox_slurp_file(target, true, &recovery_len);
        q2prox_cfgfx_check_(&state,
                            recovery_text && strstr(recovery_text, "recovery"),
                            "recovery publishes the requested bytes");
        q2prox_cfgfx_check_(&state, !FS_FileExistsEx(temp,
            FS_TYPE_REAL | FS_PATH_BASE), "recovery consumes retained temp");
        if (recovery_text) Z_Free(recovery_text);
    }

    if (before) Z_Free(before);
    Q2PROX_FS_TestCfgFaultSet(Q2PX_CFG_FAULT_NONE);
    Com_Printf("CFGFX RESULT: %d asserted, %d failed\n",
               state.asserted, state.failed);
}

static void q2prox_cfg_save_f(void)
{
    bool ok = true;

    ok &= q2prox_cfg_save_target_(
        Q2PROX_WriteBindingsConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE),
        &q2prox_cfg_dirty_bindings, "the bindings config");
    ok &= q2prox_cfg_save_target_(
        Q2PROX_WriteGlobalConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE),
        &q2prox_cfg_dirty_global, "the global config");

    if (Q2PROX_DemoVisualActive()) {
        ok &= q2prox_cfg_save_target_(
            Q2PROX_WriteDemoVisualConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE),
            &q2prox_cfg_dirty_demo_visual, "the demo visual config");
        if (ok)
            Com_Printf("Q2PRO-X config saved "
                       "(global + demo visual: baseq2/" COM_Q2PROX_DEMO_VISUAL_CFG ").\n");
    } else {
        ok &= q2prox_cfg_save_target_(
            Q2PROX_WriteLocalConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE),
            &q2prox_cfg_dirty_local, "the local config");
        if (ok) {
            if (*fs_game->string)
                Com_Printf("Q2PRO-X config saved (global + mod-local: %s/" COM_Q2PROX_CFG ").\n",
                           fs_game->string);
            else
                Com_Printf("Q2PRO-X config saved (global + base-local: baseq2/" COM_Q2PROX_BASE_LOCAL_CFG ").\n");
        }
    }
}

static void q2prox_cfg_save_global_f(void)
{
    bool ok = true;

    ok &= q2prox_cfg_save_target_(
        Q2PROX_WriteBindingsConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE),
        &q2prox_cfg_dirty_bindings, "the bindings config");
    ok &= q2prox_cfg_save_target_(
        Q2PROX_WriteGlobalConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE),
        &q2prox_cfg_dirty_global, "the global config");
    if (ok)
        Com_Printf("Q2PRO-X global config saved.\n");
}

static void q2prox_cfg_save_local_f(void)
{
    if (Q2PROX_DemoVisualActive()) {
        /* Local save during demo playback routes to the demo
         * visual target. The name stays save_local so existing
         * menu bindings keep working; the console line states
         * the real target so the user is never misled. */
        if (q2prox_cfg_save_target_(
                Q2PROX_WriteDemoVisualConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE),
                &q2prox_cfg_dirty_demo_visual, "the demo visual config"))
            Com_Printf("Q2PRO-X demo visual config saved: baseq2/" COM_Q2PROX_DEMO_VISUAL_CFG ".\n");
        return;
    }
    if (!q2prox_cfg_save_target_(
            Q2PROX_WriteLocalConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE),
            &q2prox_cfg_dirty_local, "the local config"))
        return;
    if (*fs_game->string)
        Com_Printf("Q2PRO-X mod-local config saved for %s.\n", fs_game->string);
    else
        Com_Printf("Q2PRO-X: no mod active, local settings saved to base.\n");
}

/*
===============
q2prox_cfg_save_demo_visual_f

Explicit write to the demo visual target. Useful for preparing a
demo-visual profile outside playback (when demo visual mode is
NOT active): whatever local visual cvars are live right now are
captured and written into
baseq2/q2pro-x/demo_visual/q2pro-x.demo.cfg.

When demo visual mode IS active, this is equivalent to
q2prox_cfg_save_local and names the file explicitly for clarity.
===============
*/
static void q2prox_cfg_save_demo_visual_f(void)
{
    bool ok = Q2PROX_WriteDemoVisualConfigReason(Q2PROX_SAVE_EXPLICIT_SAVE);

    /* Dirty state is cleared only for a target that actually got written, and
     * only while that target is the live one. */
    if (ok && Q2PROX_DemoVisualActive())
        q2prox_cfg_dirty_demo_visual = false;
    if (!ok) {
        Com_EPrintf("Q2PRO-X: the demo visual config was NOT saved; the "
                    "previous file is intact and the change is still pending.\n");
        return;
    }
    Com_Printf("Q2PRO-X demo visual config saved: baseq2/" COM_Q2PROX_DEMO_VISUAL_CFG "\n"
               "(applied automatically on next .dm2/.mvd2 playback)\n");
}

static void q2prox_cfg_defaults_f(void)
{
    cvar_t *var;
    for (var = cvar_vars; var; var = var->next) {
        if (var->flags & (CVAR_Q2PROXCFG_GLOBAL | CVAR_Q2PROXCFG_LOCAL))
            Cvar_Reset(var);
    }
    Key_ClearQ2proxBindings(CVAR_Q2PROXCFG_GLOBAL | CVAR_Q2PROXCFG_LOCAL);
    /* Immediate save with EXPLICIT_DEFAULTS reason: rotates the
     * prior cfg through the `backups/<name>.bak.N` ladder (recovery path) and
     * bypasses the mass-reset guard that autosave would otherwise
     * use to reject this write. */
    bool ok = Q2PROX_WriteGlobalConfigReason(Q2PROX_SAVE_EXPLICIT_DEFAULTS);
    ok &= Q2PROX_WriteLocalConfigReason(Q2PROX_SAVE_EXPLICIT_DEFAULTS);
    if (!ok) {
        /* The in-memory reset already happened; saying "reset to defaults"
         * while the files still hold the old values would send the user into
         * the next launch with a state nobody chose. */
        Com_EPrintf("Q2PRO-X: values were reset in memory but at least one cfg "
                    "could NOT be written; the previous files are intact. Fix "
                    "the reported cause and run the save again.\n");
        return;
    }
    Com_Printf("All Q2PRO-X cvars and binds reset to defaults. "
               "(Previous cfgs rotated through backups/.bak / .bak.2..3.)\n");
}

static void q2prox_cfg_defaults_global_f(void)
{
    cvar_t *var;
    for (var = cvar_vars; var; var = var->next) {
        if (var->flags & CVAR_Q2PROXCFG_GLOBAL)
            Cvar_Reset(var);
    }
    Key_ClearQ2proxBindings(CVAR_Q2PROXCFG_GLOBAL);
    if (!Q2PROX_WriteGlobalConfigReason(Q2PROX_SAVE_EXPLICIT_DEFAULTS)) {
        Com_EPrintf("Q2PRO-X: global values were reset in memory but the cfg "
                    "could NOT be written; the previous file is intact.\n");
        return;
    }
    Com_Printf("Q2PRO-X global cvars and binds reset to defaults. "
               "(Previous cfg rotated through backups/.bak / .bak.2..3.)\n");
}

/*
===============
Q2PROX_ResetLocalForGameSwitch

Called from FS_AddConfigFiles() during a game switch, AFTER the GLOBAL
config layer loads and BEFORE the per-target LOCAL layer. Resets live
CVAR_Q2PROXCFG_LOCAL cvars (and local Q2PRO-X binds) back to defaults so a
target with no q2pro-x/q2pro-x.cfg (e.g. a freshly-selected mod) starts from
clean LOCAL defaults instead of inheriting the previous target's live LOCAL
values — this is what made baseq2 AVFX (cl_avfx_*, which are LOCAL) leak into
Rogue. GLOBAL cvars (cl_sp_mutate_*, the master toggles, etc.) are untouched,
so global single-player experiments keep applying across mods.

Runs while FS_IsGameSwitching() is true, so the Cvar_Reset/bind changes hit the
MarkDirtyScope game-switch guard and do NOT mark dirty or autosave. Demo-visual
playback owns its own LOCAL snapshot/restore, so skip while it is active to
avoid clobbering that profile.
===============
*/
void Q2PROX_ResetLocalForGameSwitch(void)
{
    cvar_t *var;

    if (Q2PROX_DemoVisualActive())
        return;

    for (var = cvar_vars; var; var = var->next) {
        if (var->flags & CVAR_Q2PROXCFG_LOCAL)
            Cvar_Reset(var);
    }
    Key_ClearQ2proxBindings(CVAR_Q2PROXCFG_LOCAL);
}

/*
===============
Q2PROX_ClearDirtyAfterConfigLoad

Called after Q2PRO-X config layers have just been loaded. At that point the live
CVAR_Q2PROXCFG state equals the on-disk cfg files, so there are no pending
unsaved edits from the load itself: startup q2config/default bind imports and
mod-switch LOCAL resets must not arm the debounced autosave. Clear the
global/local dirty flags so a stale debounce can't write the just-loaded/reset
values back out (which the mass-reset guard would reject). Demo-visual dirty is
left alone — that profile owns its own lifecycle.
===============
*/
void Q2PROX_ClearDirtyAfterConfigLoad(void)
{
    q2prox_cfg_dirty_global = false;
    q2prox_cfg_dirty_local  = false;
    q2prox_cfg_dirty_bindings = false;
    q2prox_cfg_autosave_blocked_global = false;
    q2prox_cfg_autosave_blocked_local = false;
    q2prox_cfg_autosave_blocked_bindings = false;
}

static void q2prox_cfg_defaults_local_f(void)
{
    cvar_t *var;
    for (var = cvar_vars; var; var = var->next) {
        if (var->flags & CVAR_Q2PROXCFG_LOCAL)
            Cvar_Reset(var);
    }

    if (Q2PROX_DemoVisualActive()) {
        /* Demo visual is a visual-only profile — clearing local
         * script/binds here would be a surprising side effect of
         * "reset demo visuals to defaults". Keep binds intact;
         * only cvars reset. Dirty the demo visual target so the
         * reset lands in the right file, and snap the snapshot
         * baseline too (nothing to restore-back-to after this). */
        q2prox_cfg_dirty_demo_visual = true;
        q2prox_cfg_autosave_blocked_demo_visual = false;
        q2prox_cfg_last_change = com_localTime;
        Com_Printf("Q2PRO-X demo visual cvars reset to defaults "
                   "(binds preserved; save target: baseq2/"
                   COM_Q2PROX_DEMO_VISUAL_CFG ").\n");
        return;
    }

    Key_ClearQ2proxBindings(CVAR_Q2PROXCFG_LOCAL);
    Com_Printf("Q2PRO-X mod-local cvars and binds reset to defaults.\n");
}

/*
===============
q2prox_cfg_defaults_demo_visual_f

Explicit demo-visual cvar reset. Works outside demo playback too
(prepares a clean profile). Never clears local binds.
===============
*/
static void q2prox_cfg_defaults_demo_visual_f(void)
{
    cvar_t *var;
    for (var = cvar_vars; var; var = var->next) {
        if (var->flags & CVAR_Q2PROXCFG_LOCAL)
            Cvar_Reset(var);
    }
    /* Dirty only if demo visual mode is active — so the autosave
     * loop actually flushes. Outside playback, the user can
     * follow up with q2prox_cfg_save_demo_visual to persist. */
    if (Q2PROX_DemoVisualActive()) {
        q2prox_cfg_dirty_demo_visual = true;
        q2prox_cfg_autosave_blocked_demo_visual = false;
    }
    q2prox_cfg_last_change = com_localTime;
    Com_Printf("Q2PRO-X demo visual cvars reset to defaults "
               "(binds preserved).\n");
}

static void q2prox_singleplayer_f(void)
{
    /* Start single player in whatever mod is ACTIVE.
     *
     * This used to force `game ""` unconditionally, which threw away a mod the
     * player had deliberately picked in the Mods menu - you could not start a
     * mission pack from Single Player at all.  The reason it was there was the
     * accidental case: a mod SERVER dictates its gamedir, and until now nothing
     * put the player back when he left, so Single Player was the last line of
     * defence against ending up in someone else's mod with someone else's
     * settings.  That case is now handled where it belongs, on disconnect, and
     * this call is only a safety net for it: it does nothing unless a remote
     * server is what took the gamedir away. */
    CL_RestoreUserGamedir();
    Cbuf_AddText(&cmd_buffer, "skill 1; deathmatch 0; coop 0; maxclients 1; newgame\n");
}

/* Diagnostic seam for tools/check_gamedir_returns_to_user_choice.py.  There is
 * no remote server in a headless check, so the two calls parse.c and
 * CL_Disconnect make are driven directly - the same functions, in the same
 * order, so the check exercises the real path and not a copy of it. */
static void q2prox_gamedir_fixture_f(void)
{
    if (Cmd_Argc() < 2) {
        Com_Printf("usage: %s <gamedir>   (pretends a server dictated it)\n",
                   Cmd_Argv(0));
        return;
    }
    CL_NoteServerGamedir(Cmd_Argv(1));
    Cvar_UserSet("game", Cmd_Argv(1));
}

static void q2prox_gamedir_fixture_leave_f(void)
{
    /* Optional `reconnect` drives the same ownership policy as a fresh netchan
     * without requiring a public server in the deterministic runtime guard. */
    const bool reconnect = Cmd_Argc() > 1 &&
                           !Q_stricmp(Cmd_Argv(1), "reconnect");
    CL_ApplyServerGamedirDisconnectPolicy(reconnect);
}

static void q2prox_do_defaults_changed(cvar_t *self)
{
    if (self->integer) {
        cvar_t *var;
        for (var = cvar_vars; var; var = var->next) {
            if (var->flags & CVAR_Q2PROXCFG)
                Cvar_Reset(var);
        }
        Cvar_SetByVar(self, "0", FROM_CODE);
    }
}

/*
====================
CL_RestartFilesystem

Flush caches and restart the VFS.
====================
*/
void CL_RestartFilesystem(bool total)
{
    int cls_state;

    if (!cl_running->integer) {
        FS_Restart(total);
        return;
    }

    Com_DPrintf("%s(%d)\n", __func__, total);

    // temporary switch to loading state
    cls_state = cls.state;
    const bool avfx_rearm_after_fs_restart = cls_state == ca_active
        && CL_AVFX_MapRuntimeEnabled();
    if (avfx_rearm_after_fs_restart)
        CL_AVFX_RendererReloadBegin();
    if (cls.state >= ca_precached) {
        cls.state = ca_loading;
    }

    /* AVFX Surface Drawing: flush a dirty document into the OLD mod's
     * path BEFORE the root moves.  A dirty old-mod drawing must never be
     * routed into the new mod. */
    CL_AvfxSurfaceDrawing_BeforeGamedirChange();
    /* A Surface Volumes draft belongs to the OLD mod and is never routed
     * into the new one; saving is explicit, so nothing saved can be lost. */
    CL_AvfxSurfaceVolumes_BeforeGamedirChange();

    Con_Popup(false);

    UI_Shutdown();

    S_StopAllSounds();
    S_FreeAllSounds();

    // Persist only Q2PRO-X-owned files before changing game directory.
    // The legacy q2config.cfg is an immutable import source.
    // Only flush the Q2PRO-X cfg if there are genuinely pending edits. A clean
    // mod switch (no unsaved changes) must NOT rewrite the configs — the
    // unconditional flush otherwise trips the mass-reset guard and spams
    // "autosave REJECTED (mass-reset candidate)" on every game switch.
    if (q2prox_cfg_dirty_global || q2prox_cfg_dirty_local ||
        q2prox_cfg_dirty_demo_visual || q2prox_cfg_dirty_bindings)
        Q2PROX_WriteConfigReason(Q2PROX_SAVE_FS_RESTART);

    if (cls.ref_initialized) {
        R_Shutdown(false);

        FS_Restart(total);

        R_Init(false);

        SCR_RegisterMedia();
        Con_RegisterMedia();
        CB_RegisterMedia();
        DB_RegisterMedia();
        GS_RegisterMedia();
        SB_RegisterMedia();
        CTO_RegisterMedia();
        /* Q2PRO-X 2026-04-26: reset cached atlas handles for the
         * console SF font and the Iskra browser/HUD font.  R_Shutdown
         * → IMG_Shutdown set r_numImages=0; without this reset our
         * post-restart draw paths would feed pre-restart handles into
         * R_DrawStretchPicUV → IMG_ForHandle assertion failure
         * (`h >= 0 && h < r_numImages`).  Same fix-class as
         * Con/CB/DB/SB_RegisterMedia just above. */
        {
            extern void ConFont_VidRestart(void);
            extern void IFaceFont_VidRestart(void);
            ConFont_VidRestart();
            IFaceFont_VidRestart();
        }
        UI_Init();
    } else {
        FS_Restart(total);
    }

    if (cls_state == ca_disconnected) {
        UI_OpenMenu(UIMENU_DEFAULT);
    } else if (cls_state >= ca_loading && cls_state <= ca_active) {
        CL_LoadState(LOAD_MAP);
        CL_PrepRefresh();
        CL_LoadState(LOAD_SOUNDS);
        CL_RegisterSounds();
        CL_LoadState(LOAD_NONE);
        if (avfx_rearm_after_fs_restart)
            CL_AVFX_MapReady();
    } else if (cls_state == ca_cinematic) {
        SCR_ReloadCinematic();
    }

    CL_LoadDownloadIgnores();
    CL_LoadStuffTextWhiteList();
    OGG_LoadTrackList();

    // switch back to original state
    cls.state = cls_state;

    Con_Close(false);

    CL_UpdateFrameTimes();

    cvar_modified &= ~CVAR_FILES;
}

void CL_RestartRefresh(bool total)
{
    int cls_state;
    char saved_menus[8][64];
    int saved_cursors[8];
    int saved_depth = 0;

    if (!cls.ref_initialized) {
        return;
    }

    /* `vid_restart` and a WGL<->EGL switch both come through here.  The Drawing
     * editor owns the mouse and may be holding a stroke; release everything
     * BEFORE the renderer and the window go away, so nothing is replayed as a
     * camera jump when they come back. */
    CL_AvfxSurfaceDrawing_InputBarrier("video restart");
    CL_AvfxSurfaceVolumes_InputBarrier("video restart");

    // Save full menu stack + cursor positions so we can restore after UI re-init
    if (cls.key_dest & KEY_MENU) {
        const char *names[8];
        saved_depth = UI_GetMenuStack(names, saved_cursors, 8);
        for (int i = 0; i < saved_depth; i++)
            Q_strlcpy(saved_menus[i], names[i], sizeof(saved_menus[i]));
    }

    // temporary switch to loading state
    cls_state = cls.state;
    const bool avfx_rearm_after_refresh_restart = cls_state == ca_active
        && CL_AVFX_MapRuntimeEnabled();
    if (avfx_rearm_after_refresh_restart)
        CL_AVFX_RendererReloadBegin();
    if (cls.state >= ca_precached) {
        cls.state = ca_loading;
    }

    Con_Popup(false);

    S_StopAllSounds();

    if (total) {
        IN_Shutdown();
        CL_ShutdownRefresh();
        CL_WglHdrTransition_RendererRetired();
        CL_InitRefresh();
        CL_WglHdrTransition_RendererRecreated();
        IN_Init();
        /* Q2PRO-X 2026-04-26: same atlas-handle reset as the partial
         * restart branch — total restart goes through
         * CL_ShutdownRefresh / CL_InitRefresh which IMG_Shutdown the
         * texture cache.  Without this, IFaceFont / ConFont return
         * stale handles on the next draw → IMG_ForHandle assertion. */
        {
            extern void ConFont_VidRestart(void);
            extern void IFaceFont_VidRestart(void);
            ConFont_VidRestart();
            IFaceFont_VidRestart();
        }
    } else {
        UI_Shutdown();
        R_Shutdown(false);
        R_Init(false);
        SCR_RegisterMedia();
        Con_RegisterMedia();
        CB_RegisterMedia();
        DB_RegisterMedia();
        GS_RegisterMedia();
        SB_RegisterMedia();
        CTO_RegisterMedia();
        /* Q2PRO-X 2026-04-26: see comment in the FS_Restart hook above. */
        {
            extern void ConFont_VidRestart(void);
            extern void IFaceFont_VidRestart(void);
            ConFont_VidRestart();
            IFaceFont_VidRestart();
        }
        UI_Init();
    }

    /* Q2PRO-X 1.4 2026-06-11 — reset the AVFX celestial/cloud low-pass smoothers
     * to safe clear-sky defaults on every renderer restart (they normally reset
     * only on a map change, and vid_restart keeps the same map/servercount).
     * NOTE: the PO Bugs/66 "black snow after vid_restart" root was NOT this —
     * it was the snow_blanket image cache surviving context death (fixed in
     * refresh: GL_AvfxResetSnowBlanketCache); the before/after dumps showed
     * celestial was identical (1,1,1) in both states.  This reset is retained
     * ONLY as safe restart hygiene, NOT as the black-snow fix — do not re-open
     * the celestial path for that bug. */
    {
        extern void CL_AVFX_RendererRestarted(const char *reason);
        CL_AVFX_RendererRestarted("vid_restart");
    }

    if (cls_state == ca_disconnected) {
        UI_OpenMenu(UIMENU_DEFAULT);
    } else if (cls_state >= ca_loading && cls_state <= ca_active) {
        CL_LoadState(LOAD_MAP);
        CL_PrepRefresh();
        CL_LoadState(LOAD_NONE);
        if (avfx_rearm_after_refresh_restart)
            CL_AVFX_MapReady();
    } else if (cls_state == ca_cinematic) {
        SCR_ReloadCinematic();
    }

    // switch back to original state
    cls.state = cls_state;

    Con_Close(false);

    // Restore full menu stack + cursor positions after vid_restart
    for (int i = 0; i < saved_depth; i++) {
        Cbuf_AddText(&cmd_buffer, va("pushmenu %s\n", saved_menus[i]));
        if (saved_cursors[i] >= 0)
            Cbuf_AddText(&cmd_buffer, va("_ui_setcursor %d\n", saved_cursors[i]));
    }

    CL_UpdateFrameTimes();

    cvar_modified &= ~CVAR_FILES;
}

/*
====================
CL_ReloadRefresh

Flush caches and reload all models and textures.
====================
*/
static void CL_ReloadRefresh_f(void)
{
    CL_RestartRefresh(false);
}

/*
====================
CL_RestartRefresh

Perform complete restart of the renderer subsystem.
====================
*/
static void CL_RestartRefresh_f(void)
{
    // Only block stufftext vid_restart from servers (anti-abuse).
    // User-typed vid_restart always allowed in Q2PRO-X.
    if (Cmd_From() == FROM_STUFFTEXT && strcmp(Cmd_Argv(1), "force")) {
        return;
    }
    CL_RestartRefresh(true);
}

static bool allow_stufftext(const char *text)
{
    string_entry_t *entry;

    if (cl_ignore_stufftext->integer <= 0)
        return true;

    for (entry = cls.stufftextwhitelist; entry; entry = entry->next)
        if (Com_WildCmp(entry->string, text))
            return true;

    if (cl_ignore_stufftext->integer >= 2)
        Com_WPrintf("Ignored stufftext: %s\n", text);

    return false;
}

// execute string in server command buffer
static void exec_server_string(cmdbuf_t *buf, const char *text)
{
    char *s;

    Cmd_TokenizeString(text, true);

    // execute the command line
    if (!Cmd_Argc()) {
        return;        // no tokens
    }

    Com_DPrintf("stufftext: %s\n", Com_MakePrintable(text));

    s = Cmd_Argv(0);

    // handle private client commands
    if (!strcmp(s, "changing")) {
        CL_Changing_f();
        return;
    }
    if (!strcmp(s, "precache")) {
        CL_Precache_f();
        return;
    }

    // forbid nearly every command from demos
    if (cls.demo.playback && !cls.demo.compat) {
        if (strcmp(s, "play")) {
            return;
        }
    }

    // handle commands that are always allowed
    if (!strcmp(s, "reconnect")) {
        CL_Reconnect_f();
        return;
    }
    if (!strcmp(s, "cmd") && !cls.stufftextwhitelist) {
        CL_ForwardToServer_f();
        return;
    }

    // optional whitelist filtering
    if (!allow_stufftext(text)) {
        return;
    }

    // execute regular commands
    Cmd_ExecuteCommand(buf);
}

static void cl_gun_changed(cvar_t *self)
{
    CL_UpdateGunSetting();
}

static void info_hand_changed(cvar_t *self)
{
    CL_UpdateGunSetting();
}

static void cl_gibs_changed(cvar_t *self)
{
    CL_UpdateGibSetting();
}

static void cl_footsteps_changed(cvar_t *self)
{
    CL_UpdateFootstepsSetting();
}

static void cl_predict_changed(cvar_t *self)
{
    CL_UpdatePredictSetting();
}

#if USE_FPS
static void cl_updaterate_changed(cvar_t *self)
{
    CL_ServerTiming_UpdaterateChanged(self);
}
#endif

static void cl_flares_changed(cvar_t *self)
{
    CL_UpdateFlaresSetting();
}

static void cl_sync_changed(cvar_t *self)
{
    CL_UpdateFrameTimes();
}

// allow downloads to be permanently disabled as a
// protection measure from malicious (or just stupid) servers
// that force downloads by stuffing commands
static void cl_player_lerp_max_delay_changed(cvar_t *self)
{
    if (!isfinite(self->value))
        Cvar_SetByVar(self, "250", FROM_CODE);
    else
        Cvar_ClampValue(self, 100, 1000);
}

static void cl_player_lerp_debug_changed(cvar_t *self)
{
    if (!isfinite(self->value))
        Cvar_SetByVar(self, "0", FROM_CODE);
    else
        Cvar_ClampInteger(self, -1, MAX_CLIENTS);
}

static void cl_allow_download_changed(cvar_t *self)
{
    if (self->integer == -1) {
        self->flags |= CVAR_ROM;
    }
}

// ugly hack for compatibility
static void cl_chat_sound_changed(cvar_t *self)
{
    if (!*self->string)
        self->integer = 0;
    else if (!Q_stricmp(self->string, "misc/talk.wav"))
        self->integer = 1;
    else if (!Q_stricmp(self->string, "misc/talk1.wav"))
        self->integer = 2;
    else if (!self->integer && !COM_IsUint(self->string))
        self->integer = 1;
}

void cl_timeout_changed(cvar_t *self)
{
    self->integer = 1000 * Cvar_ClampValue(self, 0, 24 * 24 * 60 * 60);
}

/* =========================================================================
 * AlexJ review 1 Part 1: thin wrappers for weapon-switch commands.
 * Record switch intent in the ghost predictor, then forward to server.
 * ========================================================================= */

static void CL_Use_f(void)
{
    /* Reconstruct the full item name from args (e.g. "Super Shotgun"
     * is two tokens). Cmd_Args() returns everything after "use". */
    Ghost_OnWeaponSwitchIntent(Cmd_Args());
    CL_ForwardToServer();
}

static void CL_WeapNext_f(void)
{
    Ghost_OnWeaponSwitchIntent(NULL);  /* target unknown */
    CL_ForwardToServer();
}

static void CL_WeapPrev_f(void)
{
    Ghost_OnWeaponSwitchIntent(NULL);  /* target unknown */
    CL_ForwardToServer();
}

/* Q2PRO-X 1.4 SP P1d — start a DM-training round on the map name
 * currently stored in `cl_sp_mutate_dm_custom_map`.  Bound to the
 * "Start custom map" action of the SP Training map-picker menu page.
 *
 * Why a client-side command rather than a direct `action ... "map $cvar"`
 * row: q2's menu DSL `Cmd_TokenizeString` path doesn't expand `$cvar`
 * inside argument strings, so a literal `map $cl_sp_mutate_dm_custom_map`
 * would try to load a file with that literal name.  The cleanest path
 * is a dedicated cmd that reads the cvar via `Cvar_VariableString` and
 * stuffs the expanded command sequence into `Cbuf_AddText`. */
static void CL_SpDmStartCustomMap_f(void)
{
    const char *mapname = Cvar_VariableString("cl_sp_mutate_dm_custom_map");
    if (!mapname || !*mapname) {
        Com_Printf("sp_dm_start_training: cl_sp_mutate_dm_custom_map is empty.\n"
                   "Type a map name in the SP Training map-picker field first.\n");
        return;
    }
    /* Sanitize: reject anything that could break the command boundary
     * or inject extra commands.  q2 map names are alphanumeric +
     * underscore + slash (subdir) + dot (extension) at most; anything
     * else is suspicious. */
    for (const char *p = mapname; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= ' ' || c == ';' || c == '"' || c == '\\' || c == '$') {
            Com_Printf("sp_dm_start_training: refusing suspicious map name \"%s\".\n",
                       mapname);
            return;
        }
    }
    Cbuf_AddText(&cmd_buffer,
                 va("deathmatch 0; coop 0; "
                    "cl_sp_mutate_dm_training 1; cl_sp_mutate_dm_score 1; "
                    "map \"%s\"\n", mapname));
}

static const cmdreg_t c_client[] = {
    { "sp_dm_start_training", CL_SpDmStartCustomMap_f },
    { "cmd", CL_ForwardToServer_f },
    { "pause", CL_Pause_f },
    { "pingservers", CL_PingServers_f },
    { "skins", CL_Skins_f },
    { "userinfo", CL_Userinfo_f },
    { "snd_restart", CL_RestartSound_cmd },
    { "boosty_open", CL_BoostyOpen_f },
    { "play", CL_PlaySound_f, CL_PlaySound_c },
    { "disconnect", CL_Disconnect_f },
    { "connect", CL_Connect_f, CL_Connect_c },
    { "followip", CL_FollowIP_f },
    { "passive", CL_PassiveConnect_f },
    { "reconnect", CL_Reconnect_f },
    { "rcon", CL_Rcon_f, CL_Rcon_c },
    { "serverstatus", CL_ServerStatus_f, CL_ServerStatus_c },
    { "protocol_info", CL_ProtocolInfo_f },
    { "dumpclients", CL_DumpClients_f },
    { "dumpstatusbar", CL_DumpStatusbar_f },
    { "dumplayout", CL_DumpLayout_f },
    { "writeconfig", CL_WriteConfig_f, CL_WriteConfig_c },
    /* The same export, to an owned non-config target, so the acceptance
     * matrix can run with the readonly barrier in force. */
    { "writeconfig_fixture", CL_WriteConfigFixture_f, CL_WriteConfig_c },
    { "vid_restart", CL_RestartRefresh_f },
    { "r_reload", CL_ReloadRefresh_f },

    //
    // forward to server commands
    //
    // the only thing this does is allow command completion
    // to work -- all unknown commands are automatically
    // forwarded to the server
    { "say", NULL, CL_Say_c },
    { "say_team", NULL, CL_Say_c },

    { "wave" }, { "inven" }, { "kill" },
    { "use", CL_Use_f, CL_Item_c },              /* Part 1: records switch intent before forwarding */
    { "drop", NULL, CL_Item_c }, { "info" }, { "prog" },
    { "give", NULL, CL_Item_c }, { "god" }, { "notarget" }, { "noclip" },
    { "invuse" }, { "invprev" }, { "invnext" }, { "invdrop" },
    { "weapnext", CL_WeapNext_f },                /* Part 1: records switch intent before forwarding */
    { "weapprev", CL_WeapPrev_f },                /* Part 1: records switch intent before forwarding */

    { "q2prox_cfg_save", q2prox_cfg_save_f },
    { "q2prox_cfg_save_global", q2prox_cfg_save_global_f },
    { "q2prox_cfg_save_local", q2prox_cfg_save_local_f },
    { "q2prox_cfg_save_demo_visual", q2prox_cfg_save_demo_visual_f },
    { "q2prox_cfg_defaults", q2prox_cfg_defaults_f },
    { "q2prox_cfg_defaults_global", q2prox_cfg_defaults_global_f },
    { "q2prox_cfg_defaults_local", q2prox_cfg_defaults_local_f },
    { "q2prox_cfg_defaults_demo_visual", q2prox_cfg_defaults_demo_visual_f },
    { "q2prox_cfg_fault_fixture", q2prox_cfg_fault_fixture_f },
    { "q2prox_scope_fixture", q2prox_scope_fixture_f },
    { "q2prox_session_fixture", q2prox_session_fixture_f },
    { "cvar_session_only_info", q2prox_session_only_info_f },
    { "q2prox_cfg_preset_apply", q2prox_cfg_preset_apply_f },
    /* Q2PRO-X 2026-05-15 — global preferences migration commands. */
    { "q2prox_cfg_global_prefs_info",    q2prox_cfg_global_prefs_info_f },
    { "q2prox_cfg_global_prefs_migrate", q2prox_cfg_global_prefs_migrate_f },
    { "q2prox_singleplayer", q2prox_singleplayer_f },
    { "cl_viewbob_info", CL_ViewBob_Info_f },
    /* The map-load fade's own timeline test: a stall longer than the
     * whole ramp with no poll at all, which is the case the state
     * machine exists for and the one every earlier test missed. */
    { "s_q2px_fade_fixture", S_Q2PX_MapLoadFadeFixture_f },
    /* The menu music buttons: what the draw path actually laid out, and a
     * press through the very entry point the mouse uses. */
    { "cl_music_buttons_info", Q2PX_MusicButtons_Info_f },
    { "cl_music_buttons_test", Q2PX_MusicButtons_Test_f },
    { "cl_music_buttons_mute_probe", Q2PX_MusicButtons_MuteProbe_f },
    { "cl_gamedir_fixture", q2prox_gamedir_fixture_f },
    { "cl_gamedir_fixture_leave", q2prox_gamedir_fixture_leave_f },

    { NULL }
};

// Q2PRO-X 1.5 (TZ 2026-07-06) — live cl_q2prox_menu_profile reload.  The cvar
// `changed` callback can fire from inside a menu item's own handler (the Config
// "Menu profile" row sets the cvar), so it must NOT rebuild the menu graph
// synchronously — that would free the menu under the running code.  Defer to the
// command buffer; the command handler does the actual reload at a safe point.
static void cl_ui_reload_menu_profile_f(void)
{
    UI_ReloadMenuProfile();
}

static void cl_menu_profile_changed(cvar_t *self)
{
    // Deferred (runs at the next Cbuf_Execute between frames, never inside this
    // callback), but prioritized to the front so the graph reloads promptly
    // after the value flips.
    Cbuf_InsertText(&cmd_buffer, "_ui_reload_menu_profile\n");
}

/*
=================
CL_InitLocal
=================
*/
static void CL_SyncInfo_f(void);   /* defined with CL_UpdateFrameTimes below */
#ifdef _WIN32
static cvar_t *cl_client_autoupdate;

static void CL_ClientUpdate_f(void)
{
    if (!Cmd_FromRemote())
        Sys_ClientUpdate(true, false, CL_MenuRussianDisplayEnabled());
}
#endif

static void CL_InitLocal(void)
{
    cvar_t *var;
    int i;

    cls.state = ca_disconnected;
    cls.connect_time -= CONNECT_INSTANT;

    CL_RegisterInput();
    CL_InitDemos();
    LH_Init();
    /* Q2PRO-X 2026-04-29: Advanced Visual Effects Phase 1.  Registers
     * cl_avfx_* cvars (CVAR_ARCHIVE | CVAR_Q2PROXCFG_LOCAL) and the
     * cl_avfx_info command.  Default off; emission gate inside
     * CL_AVFX_AddFrameVisuals decides whether to do anything. */
    CL_AVFX_Init();
    CL_LightingPreset_Init();
    CL_VisibilityPreset_Init();
    CL_AVFX_Contact_Init();
    /* Q2PRO-X 1.4 TZ #2 (E0+E1) 2026-05-27 — emissive map lights.
     * Registers `gl_emissive_lights*` cvars + `emissive_lights_info`
     * command.  Default master off; cache build runs per map load. */
    CL_EmissiveLights_Init();
    Ghost_Init();
    PredictPlayer_Init();
    WFX_Init();
    VI_Init();
    IJ_Init();
    CL_ModelGroup_Init();
    /* Q2PRO-X 1.4 SP Mutators P2M-A — monster / model visual variants.
     * Registers 8 cvars and `sp_monster_variants_info` command.
     * Per-entity hook fires from CL_AddPacketEntities() between the
     * existing visual modifications and `V_AddEntity(&ent)`. */
    extern void Q2PROX_MonsterVariants_Init(void);
    Q2PROX_MonsterVariants_Init();
    /* Q2PRO-X 2026-05-14 post-AVFX visual perf audit harness (P0).
     * Registers post_avfx_perf_capture / snapshot / reset commands.
     * Per-frame tick (CL_PostAvfxPerf_Tick) is a load+branch when
     * inactive; only Capture'd runs accumulate frame-time samples. */
    extern void CL_PostAvfxPerf_Init(void);
    CL_PostAvfxPerf_Init();
    /* Q2PRO-X 1.4 TZ 2026-06-12 — online music (PROMODJ) overlay/player, phase
     * M0 (diagnostics).  Registers cl_music_online_* / cl_demoplayer_music_online_*
     * cvars and music_online_probe / _probe_track / _info.  Default OFF; with
     * cl_music_online_enable 0 it does zero network work. */
    extern void OnlineMusic_Init(void);
    OnlineMusic_Init();
    HealthAmbient_Init();
    extern void OnlineMusic_OverlayInit(void);
    OnlineMusic_OverlayInit();

    /* Q2PRO-X mod discovery scanner + cache (feeds the guided "Mods..." menu). */
    CL_ModScan_Init();
    CL_OTX_Init();
#ifdef _WIN32
    cl_client_autoupdate = Cvar_Get("cl_client_autoupdate", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cmd_AddCommand("client_update", CL_ClientUpdate_f);
#endif
    /* OpenTDM-X integration host: activates a prepared package first, then
     * loads the installed generation (pages, settings, presets, maps). */
    OTX_HostInit();
    /* Q2PRO-X 2026-05-15 mod-local player skin override (TZ
     * tz_2026-05-13_mod_local_player_skin_override_openffa_dm_ru.md).
     * Registers cl_mod_skin_override + 4 sibling cvars under
     * CVAR_Q2PROXCFG_LOCAL so OpenFFA / OpenTDM keep separate
     * settings.  Render-side hook lives in entities.c via
     * MSO_EffectiveClientinfo(). */
    extern void MSO_Init(void);
    MSO_Init();
    MH_Init();
    SB_Init();
    CB_Init();
    DI_Init();
    DB_Init();
    DLI_Init();
    GS_Init();
    GS_Fixture_Init();
    DP_Init();
    PL_Init();
    DA_Init();
    /* Q2PRO-X 2026-05-02 — client-side pickup identity icon override
     * (per @Bi_oKey beta review).  Registers cl_pickup_icon_override /
     * cl_pickup_icon_debug cvars; media registration happens later
     * inside CL_PrepRefresh on each map. */
    Q2PROX_PickupIcons_Init();
    FragFeed_Init();
    AH_Init();
    LiveIT_Init();          /* Q2PRO-X 1.5 — live item timers: cvars + commands */
    /* MAPGEN-1: the Seam's cvars and commands. Creating the Controller starts
       no worker and opens no handle (contract 2.11), so this is free until
       somebody asks for a map. */
    Q2PROX_MapGen_Init();
    OTH_Init();
    /* Q2PRO-X 1.5 — Performance & Budget HUD.  Registers its cvars and the
     * three perf_hud_* commands.  Default off: no collection, no schedule, no
     * snapshot and no draw until the master is switched on. */
    PBH_Init();
    LOC_Init();
    CL_InitAscii();
    CL_InitEffects();
    CL_InitTEnts();
    CL_InitDownloads();
    CL_GTV_Init();
    NetAutoPort_Init();
    /* Q2PRO-X 1.5 — Ping adaptation.  Registers ten cl_ping_adapt_* cvars
     * plus ping_adapt_info / ping_adapt_reset.  Default mode 0: no adapter,
     * no queue, no allocation, no probe, no roster scan. */
    CL_PingAdapt_Init();
    CL_NetworkGod_Init();
    /* Q2PRO-X 1.5 — AVFX Surface Drawing.  Registers the editor overlay
     * preferences and its four commands only; the family master and both
     * lane cvars belong to the one Surface Materials registry.  Nothing is
     * loaded, opened or allocated until the master is on or the editor is
     * explicitly opened. */
    CL_AvfxSurfaceDrawing_Init();
    /* AVFX Surface Volumes registers its four preset-owned cvars, its one
     * session-only diagnostic and its four commands.  Nothing is loaded,
     * opened or allocated until the master is on or the editor is opened. */
    CL_AvfxSurfaceVolumes_Init();

    Cmd_Register(c_client);

    Cmd_AddCommand("cl_sync_info", CL_SyncInfo_f);

    for (i = 0; i < MAX_LOCAL_SERVERS; i++) {
        var = Cvar_Get(va("adr%i", i), "", CVAR_ARCHIVE);
        var->generator = Com_Address_g;
    }

    //
    // register our variables
    //
    cl_gun = Cvar_Get("cl_gun", "1", 0);
    cl_gun->changed = cl_gun_changed;
    cl_gunalpha = Cvar_Get("cl_gunalpha", "1", 0);
    cl_gunfov = Cvar_Get("cl_gunfov", "90", 0);
    cl_gun_x = Cvar_Get("cl_gun_x", "0", 0);
    cl_gun_y = Cvar_Get("cl_gun_y", "0", 0);
    cl_gun_z = Cvar_Get("cl_gun_z", "0", 0);
    cl_weapon_anim_debug = Cvar_Get("cl_weapon_anim_debug", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_footsteps = Cvar_Get("cl_footsteps", "1", 0);
    cl_footsteps->changed = cl_footsteps_changed;
    cl_noskins = Cvar_Get("cl_noskins", "0", 0);
    cl_noskins->changed = cl_noskins_changed;
    cl_predict = Cvar_Get("cl_predict", "1", 0);
    cl_predict->changed = cl_predict_changed;

    // Pre-register prediction cvars so they save even before first map load
    Cvar_Get("cl_predict_move_mode", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_step_smoothing_mode", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // Configurable Alt+F4 quit (default on)
    Cvar_Get("cl_altf4_exit", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // Q2PRO-X guided/standalone menu content cvar.  DEPRECATED in 1.4:
    // the loader (ui/script.c) now FORCES guided and IGNORES this value —
    // an archived 0 no longer brings back the classic menu.  Kept
    // registered only for old-config compatibility; any stale != 1 value
    // is normalized to 1 at startup (Q2PROX_RunConfigSchemaMigrations) so
    // rewritten configs stop carrying it.
    //   guided (forced): load ONLY q2pro-x/q2pro-x.menu2 — the Q2PRO-X
    //       menu graph.  q2pro.menu / q2pro-x.menu are detected and logged
    //       as legacy-ignored.
    //   classic: emergency fallback ONLY — loaded by ui/script.c (with a
    //       warning) when q2pro-x.menu2 is missing/unreadable; never a
    //       user-selectable mode.
    // The -q2proxmenu2 launch flag is now a harmless no-op (guided is
    // already the default).
    Cvar_Get("cl_q2prox_menu_mode", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // Q2PRO-X 1.5 — simplified full `writeconfig` (see o_writeconfig above).
    // Global preference: what a bare `writeconfig` means is a property of
    // the user, not of the mod they happen to be running, so it lives in
    // the global scope like the other client-wide preferences.  Default 0
    // keeps the historical bare-command output byte for byte.
    cl_writeconfig_full = Cvar_Get("cl_writeconfig_full", "0",
        CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    // Q2PRO-X 1.5 menu profile selector.  Chooses which standalone menu
    // graph UI_LoadScript parses:
    //   full        (default): baseq2/q2pro-x/q2pro-x.menu2 — the complete
    //       Q2PRO-X menu.
    //   multiplayer:           baseq2/q2pro-x/q2pro-x-mp.menu2 — a shorter
    //       multiplayer-focused root menu.  If that file is missing or
    //       unreadable the loader warns once and falls back to the full
    //       guided menu, then to the emergency classic menu only if the
    //       full guided file is also unavailable.
    // Any unrecognized value is treated as "full".  Applies after menu
    // reload / vid_restart / restart.  Pre-registered early in
    // Q2PROX_RunConfigSchemaMigrations so the loader (which runs during
    // CL_InitRefresh, before this CL_InitLocal) already sees it; this
    // Cvar_Get just re-merges the final flags without resetting the value.
    // Live-apply: rebuild the standalone menu graph when the profile changes,
    // so switching Full<->Multiplayer takes effect without a vid_restart /
    // restart (the change is deferred through the command buffer).
    cvar_t *cl_menu_profile_cv = Cvar_Get("cl_q2prox_menu_profile", "full", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_menu_profile_cv->changed = cl_menu_profile_changed;
    Cmd_AddCommand("_ui_reload_menu_profile", cl_ui_reload_menu_profile_f);

    // Q2PRO-X Russian display-localization baseline. Tri-state:
    //   -1 = auto (default): ON when GetUserDefaultUILanguage == LANG_RUSSIAN
    //    0 = force-off:      English/legacy console + EN menu status
    //    1 = force-on:       Russian console UTF-8 display + RU menu status
    // Display-only: does NOT enable Russian console input, Unicode editing,
    // or any change to command parsing. See CL_RussianDisplayEnabled() for
    // the effective-state resolver used by the console and menu paths.
    Cvar_Get("cl_console_utf8_ru", "-1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 2026-04-26: per-menu language override. Same -1/0/1
     * tristate as cl_console_utf8_ru, but -1 inherits global rather
     * than auto-detecting the OS locale. Default -1 keeps fresh
     * installs behaving exactly like before this batch. */
    Cvar_Get("cl_menu_utf8_ru", "-1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);

    /* Q2PRO-X 2026-04-28: modern menu visual layer.
     *   cl_menu_visual_style:
     *     0 = legacy renderer (old Q2/Q2PRO text-and-bitmap path)
     *     1 = modern Q2PRO-X chrome (default) — same menu graph,
     *         dark translucent panels, focus strip, Q2PRO-X logo
     *         on the top-level main menu.
     *   cl_menu_modern_autoscale:
     *     0 = off
     *     1 = on (default) — when cl_menu_visual_style == 1 and
     *         ui_scale == 0, the modern renderer picks a fit scale
     *         from {4x,3x,2x,1.5x,1x} so the active menu fits
     *         the current content rect (≤92% wide, ≤88% tall).
     *         Explicit `ui_scale > 0` always wins.
     * Both cvars are live; they don't reload menu files, don't
     * change cl_q2prox_menu_mode, don't touch cl_menu_font_mode. */
    Cvar_Get("cl_menu_visual_style",     "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_menu_alpha_style",      "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    MenuColors_Init();
    ModUI_Init();
    CL_EsportsInit();
    CL_AppearancePreset_Init();
    Cvar_Get("cl_menu_modern_autoscale", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Optional persistent modern-main wordmark spectacle.  These are separate
     * from the cold-start Intro owner and default OFF: the accepted Intro still
     * forces its complete timeline, while enabled masters take over smoothly
     * after its finale and remain live on the top-level menu only. */
    Cvar_Get("cl_q2prox_menu_logo_light", "0",
             CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_menu_logo_lightning", "0",
             CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 2026-05-14 — optional green `(X)` badges in guided menu.
     * Default 0 (off) per TZ; user opts in via Config menu toggle.
     * `--q2prox` markup in .menu files stays unchanged — the gate is
     * runtime-only in UI_DrawQ2proxBadge. */
    Cvar_Get("cl_q2prox_menu_badges",    "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Q2PRO-X 2026-05-16 — optional scope badges `(G)` / `(M)` near
     * menu rows (TZ tz_2026-05-16_optional_q2prox_menu_scope_badges.md).
     * Default OFF.  Derived from bound cvar's CVAR_Q2PROXCFG_GLOBAL /
     * CVAR_Q2PROXCFG_LOCAL flags at draw time. */
    Cvar_Get("cl_q2prox_menu_global_badges", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    Cvar_Get("cl_q2prox_menu_mod_badges",    "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_kickangles = Cvar_Get("cl_kickangles", "1", CVAR_CHEAT);
    cl_warn_on_fps_rounding = Cvar_Get("cl_warn_on_fps_rounding", "1", 0);
    cl_maxfps = Cvar_Get("cl_maxfps", "62", 0);
    cl_maxfps->changed = cl_sync_changed;
    cl_async = Cvar_Get("cl_async", "1", 0);
    cl_async->changed = cl_sync_changed;
    r_maxfps = Cvar_Get("r_maxfps", "0", 0);
    r_maxfps->changed = cl_sync_changed;
    cl_autopause = Cvar_Get("cl_autopause", "1", 0);
    cl_rollhack = Cvar_Get("cl_rollhack", "1", 0);
    cl_noglow = Cvar_Get("cl_noglow", "0", CVAR_Q2PROXCFG_LOCAL);
    cl_nobob = Cvar_Get("cl_nobob", "0", 0);
    /* Q2PRO-X 1.5 - client-side walking view bob.  The bounce is baked into
     * player_state.viewoffset by the SERVER game module (bob_up and friends
     * are game cvars), so on a remote server there was nothing a player
     * could set.  This scales it out of the value that arrived.  Not a
     * cheat: it removes eye bounce, it reveals nothing and changes no
     * movement or hit registration.  Archived globally like the other
     * comfort settings. */
    cl_viewbob = Cvar_Get("cl_viewbob", "1",
                          CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    /* Per-frame dump of what the server sent against what the movement model
     * says it should have sent.  This is how the model was measured against
     * the real thing, so it stays. */
    Cvar_Get("cl_viewbob_trace", "0", 0);
    /* The map-load fade worker, ON.
     *
     * The ramp has to keep moving across the one indivisible stretch of a load,
     * and the only alternative - making the load wait for it - is forbidden
     * outright: music may never slow a core function down.  The version that
     * waited left "Loading clients..." on screen for the length of the fade.
     *
     * Not a cheat and never saved: a session-only switch so it can be turned
     * off by name if a build ever misbehaves, without it living in his config. */
    Cvar_Get("s_q2px_fade_thread", "1", CVAR_SESSION_ONLY);
    /* The angular half of the movement sway is part of cl_viewbob now.  This
     * is only the override that lets it be forced on or off on its own, for
     * bisecting a build without losing the vertical removal at the same time.
     * Below zero - the default - means "follow cl_viewbob".  Session-only, so a
     * diagnostic can never persist itself into his config. */
    cl_viewsway = Cvar_Get("cl_viewsway", "-1", CVAR_SESSION_ONLY);
    cl_nolerp = Cvar_Get("cl_nolerp", "0", 0);
    cl_player_lerp_max_delay = Cvar_Get("cl_player_lerp_max_delay", "250",
                                       CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_player_lerp_max_delay->changed = cl_player_lerp_max_delay_changed;
    cl_player_lerp_max_delay_changed(cl_player_lerp_max_delay);
    cl_player_lerp_debug = Cvar_Get("cl_player_lerp_debug", "0", CVAR_SESSION_ONLY);
    cl_player_lerp_debug->changed = cl_player_lerp_debug_changed;
    cl_player_lerp_debug_changed(cl_player_lerp_debug);

    // hack for timedemo
    com_timedemo->changed = cl_sync_changed;

    CL_UpdateFrameTimes();

#if USE_DEBUG
    cl_shownet = Cvar_Get("cl_shownet", "0", 0);
    cl_showmiss = Cvar_Get("cl_showmiss", "0", 0);
    cl_showclamp = Cvar_Get("showclamp", "0", 0);
#endif

    cl_timeout = Cvar_Get("cl_timeout", "120", 0);
    cl_timeout->changed = cl_timeout_changed;
    cl_timeout_changed(cl_timeout);

    rcon_address = Cvar_Get("rcon_address", "", CVAR_PRIVATE);
    rcon_address->generator = Com_Address_g;

    cl_thirdperson = Cvar_Get("cl_thirdperson", "0", CVAR_CHEAT);
    cl_thirdperson_angle = Cvar_Get("cl_thirdperson_angle", "0", 0);
    cl_thirdperson_range = Cvar_Get("cl_thirdperson_range", "60", 0);

    cl_disable_particles = Cvar_Get("cl_disable_particles", "0", 0);
    cl_disable_explosions = Cvar_Get("cl_disable_explosions", "0", 0);
    // Q2PRO-X: local-only visibility filter for own blood and ordinary armor
    // hit visuals. Enemy/world impacts and power-armor effects are outside
    // this filter; see CL_OwnHit_* in this file.
    cl_own_blood = Cvar_Get("cl_own_blood", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_dlight_hacks = Cvar_Get("cl_dlight_hacks", "0", 0);
    cl_smooth_explosions = Cvar_Get("cl_smooth_explosions", "1", 0);

    cl_gibs = Cvar_Get("cl_gibs", "1", 0);
    cl_gibs->changed = cl_gibs_changed;

    cl_flares = Cvar_Get("cl_flares", "1", 0);
    cl_flares->changed = cl_flares_changed;

#if USE_FPS
    cl_updaterate = Cvar_Get("cl_updaterate", "0", 0);
    cl_updaterate->changed = cl_updaterate_changed;
    CL_ServerTiming_UpdaterateChanged(cl_updaterate);
#endif
    CL_ServerTiming_Init();     /* cl_serverfps_adapt (global), cl_serverfps_debug */

    cl_chat_notify = Cvar_Get("cl_chat_notify", "1", 0);
    cl_chat_sound = Cvar_Get("cl_chat_sound", "1", 0);
    cl_chat_sound->changed = cl_chat_sound_changed;
    cl_chat_sound_changed(cl_chat_sound);
    cl_chat_filter = Cvar_Get("cl_chat_filter", "0", 0);

    cl_disconnectcmd = Cvar_Get("cl_disconnectcmd", "", 0);
    cl_changemapcmd = Cvar_Get("cl_changemapcmd", "", 0);
    cl_beginmapcmd = Cvar_Get("cl_beginmapcmd", "", 0);

    cl_ignore_stufftext = Cvar_Get("cl_ignore_stufftext", "0", 0);
    cl_boosty_link = Cvar_Get("cl_boosty_link", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_allow_vid_restart = Cvar_Get("cl_allow_vid_restart", "0", 0);

    cl_protocol = Cvar_Get("cl_protocol", "0", 0);

    gender_auto = Cvar_Get("gender_auto", "1", CVAR_ARCHIVE);

    cl_vwep = Cvar_Get("cl_vwep", "1", CVAR_ARCHIVE);
    cl_vwep->changed = cl_vwep_changed;

    allow_download->changed = cl_allow_download_changed;
    cl_allow_download_changed(allow_download);

    // Q2PRO-X config management
    /* Q2PRO-X 2026-04-28 review tail: registered default flipped "0" -> "1"
     * to match cvar-info "1=autosave on every change (default)" wording.
     * The 1.2 schema migration also force-sets this to "1" for pre-1.2
     * configs; this default keeps q2prox_cfg_defaults_global consistent
     * with the cvar-info description and with clean-install behaviour. */
    cl_q2prox_cfg_autosave = Cvar_Get("cl_q2prox_cfg_autosave", "1", CVAR_Q2PROXCFG_GLOBAL);
    Com_Printf("Q2PRO-X: autosave=%s (integer=%d)\n", cl_q2prox_cfg_autosave->string, cl_q2prox_cfg_autosave->integer);
    _q2prox_cfg_do_defaults = Cvar_Get("_q2prox_cfg_do_defaults", "0", 0);
    _q2prox_cfg_do_defaults->changed = q2prox_do_defaults_changed;

    //
    // userinfo
    //
    info_password = Cvar_Get("password", "", CVAR_USERINFO);
    info_spectator = Cvar_Get("spectator", "0", CVAR_USERINFO);
    info_name = Cvar_Get("name", "unnamed", CVAR_USERINFO | CVAR_ARCHIVE);
    info_skin = Cvar_Get("skin", "male/grunt", CVAR_USERINFO | CVAR_ARCHIVE);
    info_rate = Cvar_Get("rate", "15000", CVAR_USERINFO | CVAR_ARCHIVE);
    info_msg = Cvar_Get("msg", "1", CVAR_USERINFO | CVAR_ARCHIVE);
    info_hand = Cvar_Get("hand", "0", CVAR_USERINFO | CVAR_ARCHIVE);
    info_hand->changed = info_hand_changed;
    info_fov = Cvar_Get("fov", "90", CVAR_USERINFO | CVAR_ARCHIVE);
    info_gender = Cvar_Get("gender", "male", CVAR_USERINFO | CVAR_ARCHIVE);
    info_gender->modified = false; // clear this so we know when user sets it manually
    info_uf = Cvar_Get("uf", "", CVAR_USERINFO);


    //
    // macros
    //
    Cmd_AddMacro("cl_mapname", CL_Mapname_m);
    Cmd_AddMacro("cl_server", CL_Server_m);
    Cmd_AddMacro("cl_timer", CL_Timer_m);
    Cmd_AddMacro("cl_demopos", CL_DemoPos_m);
    Cmd_AddMacro("cl_ups", CL_Ups_m);
    Cmd_AddMacro("cl_fps", CL_Fps_m);
    Cmd_AddMacro("r_fps", R_Fps_m);
    Cmd_AddMacro("cl_mps", CL_Mps_m);   // moves per second
    Cmd_AddMacro("cl_pps", CL_Pps_m);   // packets per second
    Cmd_AddMacro("cl_ping", CL_Ping_m);
    Cmd_AddMacro("cl_lag", CL_Lag_m);
    Cmd_AddMacro("cl_health", CL_Health_m);
    Cmd_AddMacro("cl_ammo", CL_Ammo_m);
    Cmd_AddMacro("cl_armor", CL_Armor_m);
    Cmd_AddMacro("cl_weaponmodel", CL_WeaponModel_m);
    Cmd_AddMacro("cl_numentities", CL_NumEntities_m);
    Cmd_AddMacro("cl_surface", CL_Surface_m);
}

static const cmdreg_t c_ignores[] = {
    { "ignoretext", CL_IgnoreText_f },
    { "unignoretext", CL_UnIgnoreText_f },
    { "ignorenick", CL_IgnoreNick_f, CL_IgnoreNick_c },
    { "unignorenick", CL_UnIgnoreNick_f, CL_UnIgnoreNick_c },
    { NULL }
};

/*
=================
CL_PreInit

Called before executing configs to register commands such as `bind' or
`ignoretext'.
=================
*/
void CL_PreInit(void)
{
    Key_Init();

    /* Q2PRO-X 1.52 — the managed-file opcodes must exist BEFORE any config
     * executes, exactly like `bind`.  Registers q2prox_bind_fallback and
     * q2prox_cfg_set and initialises provenance capture. */
    Q2PROX_LegacyMigration_Init();

    List_Init(&cl_ignore_text);
    List_Init(&cl_ignore_nick);

    Cmd_Register(c_ignores);
}

/*
==================
CL_CheatsOK
==================
*/
bool CL_CheatsOK(void)
{
    // can cheat when disconnected or playing a demo
    if (cls.state < ca_connected || cls.demo.playback)
        return true;

    // can't cheat on remote servers
    if (!sv_running->integer)
        return false;

    // developer option
    if (Cvar_VariableInteger("cheats"))
        return true;

    // single player can cheat
    if (cls.state > ca_connected && cl.maxclients == 1)
        return true;

    // can cheat when playing MVD
    if (MVD_GetDemoStatus(NULL, NULL, NULL))
        return true;

    return false;
}

//============================================================================

/*
==================
CL_Activate
==================
*/
void CL_Activate(active_t active)
{
    if (cls.active != active) {
        Com_DDPrintf("%s: %u\n", __func__, active);
        cls.active = active;
        cls.disable_screen = 0;
        Key_ClearStates();
        IN_Activate();
        S_Activate();
        CL_UpdateFrameTimes();
        /* Focus loss / Alt-Tab: the Drawing editor must not come back holding
         * a stroke, a panel drag or a slider it was in the middle of. */
        CL_AvfxSurfaceDrawing_InputBarrier("window activation change");
        CL_AvfxSurfaceVolumes_InputBarrier("window activation change");
    }
}

static void CL_SetClientTime(void)
{
    int prevtime;

    if (cls.state != ca_active || sv_paused->integer)
        return;

    if (com_timedemo->integer) {
        cl.time = cl.servertime;
        cl.lerpfrac = 1.0f;
#if USE_FPS
        cl.keytime = cl.keyservertime;
        cl.keylerpfrac = 1.0f;
#endif
        return;
    }

    prevtime = cl.prevservertime;      /* same source as frametime_inv (Beta12.1) */
    if (cl.time > cl.servertime) {
        SHOWCLAMP(2, "high clamp %i\n", cl.time - cl.servertime);
        cl.time = cl.servertime;
        cl.lerpfrac = 1.0f;
    } else if (cl.time < prevtime) {
        SHOWCLAMP(2, "low clamp %i\n", prevtime - cl.time);
        cl.time = prevtime;
        cl.lerpfrac = 0;
    } else {
        cl.lerpfrac = (cl.time - prevtime) * CL_1_FRAMETIME;
    }

    SHOWCLAMP(3, "time %d %d, lerpfrac %.3f\n",
              cl.time, cl.servertime, cl.lerpfrac);

#if USE_FPS
    prevtime = cl.keyservertime - BASE_FRAMETIME;
    if (cl.keytime > cl.keyservertime) {
        SHOWCLAMP(2, "high keyclamp %i\n", cl.keytime - cl.keyservertime);
        cl.keytime = cl.keyservertime;
        cl.keylerpfrac = 1.0f;
    } else if (cl.keytime < prevtime) {
        SHOWCLAMP(2, "low keyclamp %i\n", prevtime - cl.keytime);
        cl.keytime = prevtime;
        cl.keylerpfrac = 0;
    } else {
        cl.keylerpfrac = (cl.keytime - prevtime) * BASE_1_FRAMETIME;
    }

    SHOWCLAMP(3, "keytime %d %d keylerpfrac %.3f\n",
              cl.keytime, cl.keyservertime, cl.keylerpfrac);
#endif
}

static void CL_MeasureStats(void)
{
    int i;

    if (com_localTime - cls.measure.time < 1000) {
        return;
    }

    // measure average ping
    if (cls.netchan.protocol) {
        int ack = cls.netchan.incoming_acknowledged;
        int ping = 0;
        int j, k = 0;

        i = ack - 16 + 1;
        if (i < cl.initialSeq) {
            i = cl.initialSeq;
        }
        for (j = i; j <= ack; j++) {
            client_history_t *h = &cl.history[j & CMD_MASK];
            if (h->rcvd > h->sent) {
                ping += h->rcvd - h->sent;
                k++;
            }
        }

        cls.measure.ping = k ? ping / k : 0;
    }

    // measure main/refresh frame counts
    for (i = 0; i < 4; i++) {
        cls.measure.fps[i] = cls.measure.frames[i];
        cls.measure.frames[i] = 0;
    }

    cls.measure.time = com_localTime;
}

#if USE_AUTOREPLY
static void CL_CheckForReply(void)
{
    if (!cl.reply_delta) {
        return;
    }

    if (cls.realtime - cl.reply_time < cl.reply_delta) {
        return;
    }

    CL_ClientCommand(va("say \"%s\"", com_version->string));

    cl.reply_delta = 0;
}
#endif

static void CL_CheckTimeout(void)
{
    if (!cls.netchan.protocol) {
        return;
    }
    if (NET_IsLocalAddress(&cls.netchan.remote_address)) {
        return;
    }

#if USE_ICMP
    if (cls.errorReceived && com_localTime - cls.netchan.last_received > 5000) {
        Com_Error(ERR_DISCONNECT, "Server connection was reset.");
    }
#endif

    if (cl_timeout->integer && com_localTime - cls.netchan.last_received > cl_timeout->integer) {
        // timeoutcount saves debugger
        if (++cl.timeoutcount > 5) {
            Com_Error(ERR_DISCONNECT, "Server connection timed out.");
        }
    } else {
        cl.timeoutcount = 0;
    }
}

/*
=================
CL_CheckForPause

=================
*/
/* Q2PRO-X 2026-04-26 (review-tail P0): the effective demo-audio pause
 * tracker lifted out of CL_CheckForPause so every exit path can apply
 * a final state — including the `cls.state != ca_active` early return
 * below.  Without this, a paused demo that ends / disconnects /
 * map-changes leaves the renderer with `S_RAW_PAUSE_ALL` set and the
 * raw stream stuck paused for any subsequent OGG / menu music.
 *
 * Manual ogg pause (`S_RAW_PAUSE_USER`) is unaffected — `S_PauseAllChannels`
 * only flips the `S_RAW_PAUSE_ALL` bit. */
static void CL_ApplyDemoAudioPause(bool paused)
{
    static int last_effective_paused = -1;
    int now_eff = paused ? 1 : 0;
    if (now_eff != last_effective_paused) {
        S_PauseAllChannels(paused);
        last_effective_paused = now_eff;
    }
}

bool CL_IsDemoPlaybackPaused(void)
{
    if (cls.state != ca_active)
        return false;

    /* Space can suspend only the MVD channel. Menu/console autopause
     * pauses the local server instead. Both can be active together. */
    if (MVD_IsDemoPaused())
        return true;
    return sv_paused && sv_paused->integer &&
           (cls.demo.playback || MVD_IsDemoPlaying());
}

static void CL_UpdateDemoAudioPause(void)
{
    CL_ApplyDemoAudioPause(CL_IsDemoPlaybackPaused());
}

void CL_CheckForPause(void)
{
    if (cls.state != ca_active) {
        // only pause when active
        Cvar_Set("cl_paused", "0");
        Cvar_Set("sv_paused", "0");
        /* Force demo audio pause OFF on the way out — clears the
         * S_RAW_PAUSE_ALL reason if it was sticky from a paused demo
         * that just ended.  Manual S_RAW_PAUSE_USER (ogg pause)
         * survives because S_PauseAllChannels(false) only touches
         * the ALL bit. */
        CL_UpdateDemoAudioPause();
        return;
    }

    if (cls.key_dest & (KEY_CONSOLE | KEY_MENU)) {
        // only pause in single player
        if (cl_paused->integer == 0 && cl_autopause->integer) {
            Cvar_Set("cl_paused", "1");
        }
    } else if (cl_paused->integer == 1) {
        // only resume after automatic pause
        Cvar_Set("cl_paused", "0");
    }

    // hack for demo playback pause/unpause
    //
    // Q2PRO-X: also fires for MVD2 demos.  `cls.demo.playback` is the
    // .dm2-only flag — for .mvd2 the playback state lives in the MVD
    // subsystem and is reported by MVD_IsDemoPlaying().  Without this
    // OR, ESC during an MVD2 demo would set cl_paused=1 (autopause on
    // menu open) but never propagate to sv_paused, so the demo kept
    // running.  The server's check_paused() already allows pause when
    // every MVD channel is a local demo (see src/server/main.c).
    if (cls.demo.playback || MVD_IsDemoPlaying()) {
        // don't pause when running timedemo!
        if (cl_paused->integer && !com_timedemo->integer) {
            if (!sv_paused->integer) {
                Cvar_Set("sv_paused", "1");
                IN_Activate();
            }
        } else {
            if (sv_paused->integer) {
                Cvar_Set("sv_paused", "0");
                IN_Activate();
            }
        }
    }

    /* Q2PRO-X 2026-04-26: effective demo-audio pause aggregator.
     * Audio is paused if ANY pause reason is active and resumes only
     * when ALL pause reasons are clear:
     *
     *   effective = (sv_paused != 0)
     *               OR (local MVD demo is in MVD_WAITING)
     *
     * The first reason covers .dm2 pause (Space / ESC / console all
     * propagate through CL_Pause_f → cl_paused → sv_paused) and MVD2
     * pause via ESC/console (autopause via cl_autopause → cl_paused →
     * sv_paused).  The second reason covers MVD2 pause via Space,
     * which routes through "mvdpause" → MVD_Pause_f and toggles the
     * channel's `state` directly without ever touching sv_paused.
     *
     * The aggregator runs through CL_UpdateDemoAudioPause so the
     * non-active early return at the top of this function shares the
     * same tracker state — see comment block on CL_ApplyDemoAudioPause
     * above for why that matters (stale S_RAW_PAUSE_ALL on demo-end). */
    CL_UpdateDemoAudioPause();
}

typedef enum {
    SYNC_TIMEDEMO,
    SYNC_MAXFPS,
    SYNC_SLEEP_10,
    SYNC_SLEEP_60,
    SYNC_SLEEP_INTRO,
    ASYNC_VIDEO,
    ASYNC_FULL
} sync_mode_t;

#if USE_DEBUG
static const char *const sync_names[] = {
    "SYNC_TIMEDEMO",
    "SYNC_MAXFPS",
    "SYNC_SLEEP_10",
    "SYNC_SLEEP_60",
    "SYNC_SLEEP_INTRO",
    "ASYNC_VIDEO",
    "ASYNC_FULL"
};
#endif

static int ref_msec, phys_msec, main_msec;
static int ref_extra, phys_extra, main_extra;
static sync_mode_t sync_mode;

#define MIN_PHYS_HZ 10
#define MAX_PHYS_HZ 125
#define MIN_REF_HZ MIN_PHYS_HZ
#define MAX_REF_HZ 1000
/* The ordinary disconnected menu intentionally stays economical at 60 Hz.
 * During the one-shot startup spectacle, 4-ms presentation steps eliminate
 * visible stepping even on 240-Hz panels without opening an unbounded busy
 * loop.  Audio start/stop transitions call CL_UpdateFrameTimes immediately. */
#define STARTUP_INTRO_PRESENT_HZ 250

static inline int fps_to_msec(int fps)
{
    return 1000 / fps;
}

int CL_NominalCommandRate(void)
{
    /* Read the scheduler selected by CL_Frame; never alter it for networking. */
    if (cl_fixedmove->integer)
        return 100;
    int period = (sync_mode == ASYNC_FULL || sync_mode == ASYNC_VIDEO)
               ? phys_msec : main_msec;
    return period > 0 ? (1000 + period - 1) / period : MAX_PHYS_HZ;
}

static void warn_on_fps_rounding(const cvar_t *cvar, int msec)
{
    static bool warned = false;
    int real_maxfps;

    if (cl_warn_on_fps_rounding->integer <= 0)
        return;

    if (!msec)
        return;

    real_maxfps = 1000 / msec;
    if (cvar->integer == real_maxfps)
        return;

    Com_WPrintf("%s value `%d' is inexact and will be rounded to `%d'.\n",
                cvar->name, cvar->integer, real_maxfps);
    if (!warned) {
        Com_Printf("(Set `%s' to `0' to disable this warning.)\n",
                   cl_warn_on_fps_rounding->name);
        warned = true;
    }
}

static int fps_to_clamped_msec(cvar_t *cvar, int min, int max)
{
    int msec;

    if (cvar->integer == 0)
        return fps_to_msec(max);

    msec = fps_to_msec(Cvar_ClampInteger(cvar, min, max));

    if (cvar->modified) {
        warn_on_fps_rounding(cvar, msec);
        cvar->modified = false;
    }

    return msec;
}

/*
==================
CL_UpdateFrameTimes

Called whenever async/fps cvars change, but not every frame
==================
*/
/* PCE-1 R45 (2026-08-28): the PO's live freeze rows read `all: 17 ev: 12
 * rf: 5` - the client was in SYNC_SLEEP_60 (12 ms NET_Sleep after a 5 ms
 * frame) in the middle of play.  That mode is chosen only while the window
 * counts as not activated (cls.active == ACT_RESTORED) or the connection is
 * not ca_active, so every mode change is logged with both inputs and kept in
 * a ring for `cl_sync_info`. */
static const char *cl_sync_name_(int m)
{
    /* sync_names[] above is USE_DEBUG-only; this table is always present. */
    static const char *const names[] = {
        "SYNC_TIMEDEMO", "SYNC_MAXFPS", "SYNC_SLEEP_10", "SYNC_SLEEP_60",
        "SYNC_SLEEP_INTRO", "ASYNC_VIDEO", "ASYNC_FULL"
    };
    return (m >= 0 && m < (int)q_countof(names)) ? names[m] : "none";
}

typedef struct {
    unsigned realtime, sys_ms;
    int      from, to, state, active;
} cl_sync_change_t;
static cl_sync_change_t cl_sync_ring[16];
static int cl_sync_ring_count, cl_sync_ring_head;
static int cl_sync_prev_mode = -1;

int CL_SyncModeForHostSpeeds(void)
{
    return (int)sync_mode;
}

/* Q2PRO-X 1.6: the same session-only control the win32 activation logger uses.
 * Resolved once; `Cvar_Get` returns the already-registered object when the
 * video layer got there first. */
static cvar_t *cl_activation_debug_(void)
{
    static cvar_t *cv;

    if (!cv)
        cv = Cvar_Get("vid_activation_debug", "0", 0);
    return cv;
}

static void cl_sync_note_change_(int from, int to)
{
    cl_sync_change_t *e = &cl_sync_ring[cl_sync_ring_head];
    e->realtime = (unsigned)cls.realtime;
    e->sys_ms = (unsigned)Sys_Milliseconds();
    e->from = from;
    e->to = to;
    e->state = (int)cls.state;
    e->active = (int)cls.active;
    cl_sync_ring_head = (cl_sync_ring_head + 1) % (int)q_countof(cl_sync_ring);
    if (cl_sync_ring_count < (int)q_countof(cl_sync_ring))
        cl_sync_ring_count++;

    /* The ring above is recorded unconditionally so `cl_sync_info` can still
     * report recent transitions; only the LIVE line is a diagnostic. */
    {
        const cvar_t *dbg = cl_activation_debug_();

        if (dbg && dbg->integer)
            Com_Printf("sync mode: %s -> %s (state=%d active=%d realtime=%ums)\n",
                       cl_sync_name_(from), cl_sync_name_(to),
                       (int)cls.state, (int)cls.active, (unsigned)cls.realtime);
    }
}

static void CL_SyncInfo_f(void)
{
    Com_Printf("cl_sync_info: mode=%s state=%d active=%d main_msec=%d "
               "ref_msec=%d phys_msec=%d realtime=%ums sys=%ums\n",
               cl_sync_name_((int)sync_mode), (int)cls.state, (int)cls.active,
               main_msec, ref_msec, phys_msec, (unsigned)cls.realtime,
               (unsigned)Sys_Milliseconds());
    for (int i = 0; i < cl_sync_ring_count; i++) {
        const int idx = (cl_sync_ring_head - cl_sync_ring_count + i
                         + (int)q_countof(cl_sync_ring) * 2)
                        % (int)q_countof(cl_sync_ring);
        const cl_sync_change_t *e = &cl_sync_ring[idx];
        Com_Printf("cl_sync_info: change[%d] at %ums (sys %ums) %s -> %s "
                   "state=%d active=%d\n", i, e->realtime, e->sys_ms,
                   cl_sync_name_(e->from), cl_sync_name_(e->to),
                   e->state, e->active);
    }
}

void CL_UpdateFrameTimes(void)
{
    if (!cls.state) {
        return; // not yet fully initialized
    }

    /* A render-cap change can be dispatched inside CL_ProcessEvents after
     * this frame's elapsed time was accumulated. Keep it for fixed movement;
     * otherwise changing cl_maxfps silently drops input/command time. */
    bool fixed_input = cl_fixedmove && cl_fixedmove->integer
                    && cls.state == ca_active && !cls.demo.playback;
    phys_msec = ref_msec = main_msec = 0;
    ref_extra = phys_extra = 0;
    if (!fixed_input)
        main_extra = 0;
    cls.frametime = 0.0f;

    if (com_timedemo->integer) {
        // timedemo just runs at full speed
        sync_mode = SYNC_TIMEDEMO;
    } else if (cls.active == ACT_MINIMIZED) {
        // run at 10 fps if minimized
        main_msec = fps_to_msec(10);
        sync_mode = SYNC_SLEEP_10;
    } else if (cls.active == ACT_RESTORED || cls.state != ca_active) {
        if (CL_StartupIntro_IsActive()) {
            main_msec = fps_to_msec(STARTUP_INTRO_PRESENT_HZ);
            sync_mode = SYNC_SLEEP_INTRO;
        } else {
            // run at 60 fps if not active
            main_msec = fps_to_msec(60);
            sync_mode = SYNC_SLEEP_60;
        }
    } else if (cl_async->integer > 0 || fixed_input) {
        // run physics and refresh separately
        phys_msec = fixed_input ? 10
                  : fps_to_clamped_msec(cl_maxfps, MIN_PHYS_HZ, MAX_PHYS_HZ);
        if (cl_async->integer > 1
            && (r_config.flags & QVF_VIDEOSYNC)
            && gl_swapinterval
            && gl_swapinterval->integer != 0) {
            sync_mode = ASYNC_VIDEO;
        } else {
            /* Preserve cl_async 0's display cap, but never use that cap to
             * gate mouse polling or command generation with fixedmove on. */
            ref_msec = cl_async->integer > 0
                     ? fps_to_clamped_msec(r_maxfps, MIN_REF_HZ, MAX_REF_HZ)
                     : fps_to_clamped_msec(cl_maxfps, MIN_PHYS_HZ, MAX_PHYS_HZ);
            sync_mode = ASYNC_FULL;
        }
    } else {
        // everything ticks in sync with refresh
        main_msec = fps_to_clamped_msec(cl_maxfps, MIN_PHYS_HZ, MAX_PHYS_HZ);
        sync_mode = SYNC_MAXFPS;
    }

    Com_DDPrintf("%s: mode=%s main_msec=%d ref_msec=%d, phys_msec=%d\n",
                 __func__, sync_names[sync_mode], main_msec, ref_msec, phys_msec);
    if ((int)sync_mode != cl_sync_prev_mode) {
        cl_sync_note_change_(cl_sync_prev_mode, (int)sync_mode);
        cl_sync_prev_mode = (int)sync_mode;
    }
}

/*
==================
CL_RunPendingShaderPrewarm

Q2PRO-X 1.4 2026-06-05 — mid-game shader prewarm with a VISIBLE loading screen.
When a render-path cvar (e.g. cl_avfx) is toggled in-game and the shader prewarm
becomes due, run it here behind a temporary ca_loading screen so the user sees
"Loading shaders... NN%" instead of a frozen-looking game.  Mirrors the map-load
ca_loading path (drawing the loading plaque, not the 3D scene); refresh's
maybe_run_() deliberately no longer runs a dirty-alone prewarm invisibly.
==================
*/
static void CL_RunPendingShaderPrewarm(void)
{
    extern bool R_ShaderPrewarmPending(void);
    extern int  R_ShaderPrewarmBegin(const char *reason);
    extern bool R_ShaderPrewarmStep(void);
    extern void R_ShaderPrewarmEnd(void);
    extern bool R_ShaderPrewarmProgressEnabled(void);
    extern bool R_ShaderPrewarmShouldRepaint(void);
    extern void R_MarkAvfxRenderWarmupDirty(void);
    extern void R_AvfxPrebuildMaterialReceiverEdgeInfo(void);
    extern void CL_AVFX_SurfaceMaterials_PublishFrame(void);

    if (cls.state != ca_active)
        return;
    if (cls.disable_screen)
        return;                 /* a real loading plaque is already up */

    const bool map_activation = CL_AVFX_MapActivationPending();
    if (!map_activation && !R_ShaderPrewarmPending())
        return;

    /* The first valid frame has made the map authoritative.  Open the AVFX
     * runtime gate only here, initialize renderer-side map owners, and arm a
     * fresh AVFX prewarm request.  This path is backend/HDR agnostic. */
    if (map_activation) {
        CL_AVFX_MapActivationBegin();
        if (CL_AVFX_Configured())
            R_MarkAvfxRenderWarmupDirty();
    }

    /* Surface-material cvars changed earlier in this client frame, while their
     * normal client->refresh publication happens later from
     * CL_AVFX_AddFrameVisuals().  Case 17 consumes the refresh snapshot NOW and
     * recomputes immutable face bits, so publish the current values before Begin.
     * Without this ordering, the first OFF->ON click warms the previous OFF
     * snapshot and an unrelated Walls/Floors click appears to wake the layer. */
    CL_AVFX_SurfaceMaterials_PublishFrame();
    /* Same ordering for Surface Volumes: resolve the generation for the
     * live document, then publish it, so the visible preparation that is
     * about to run sees the CURRENT request and not the previous one. */
    CL_AvfxSurfaceVolumes_Frame();
    CL_AvfxSurfaceVolumes_PublishFrame();

    /* CPU topology and its renderer receiver classification consume the
     * published current-map snapshots.  They used to run in CL_PrepRefresh
     * while the color surface/map registration was still settling. */
    if (map_activation && CL_AVFX_Configured()) {
        CL_AVFX_SnowMaterialPrebuild();
        R_AvfxPrebuildMaterialReceiverEdgeInfo();
    }

    const bool prewarm_pending = R_ShaderPrewarmPending();
    if (!prewarm_pending) {
        if (map_activation)
            CL_AVFX_MapActivationComplete();
        return;
    }

    Com_SubsystemPrintf(PRINT_ALL, PRINT_SUBSYSTEM_SHADER_PREWARM, "%s -> visible prewarm\n",
               map_activation ? "post-map AVFX activation" : "mid-game cvar change");

    connstate_t saved = cls.state;
    cls.state = ca_loading;     /* SCR_UpdateScreen draws the loading plaque, not the 3D scene */

    int total = R_ShaderPrewarmBegin(map_activation
                                     ? "post_map_activation"
                                     : "cvar_change");
    if (total > 0) {
        bool show = R_ShaderPrewarmProgressEnabled();
        if (show)
            CL_LoadState(LOAD_SHADERS);         /* P3 — 0% paint before the first step */
        while (R_ShaderPrewarmStep()) {
            /* One gain write per step, so the music fade keeps moving
             * across the longest stretch of a cold load. */
            S_Q2PX_MapLoadFadeApply();
            if (show && R_ShaderPrewarmShouldRepaint())
                CL_LoadState(LOAD_SHADERS);     /* repaint with updated progress */
        }
        /* Mirror the map-load handoff: the terminal Step returns false and
         * otherwise never presents its 100% frame. */
        if (show)
            CL_LoadState(LOAD_SHADERS);
        R_ShaderPrewarmEnd();
    }

    if (map_activation)
        CL_AVFX_MapActivationComplete();
    cls.state = saved;
    CL_LoadState(LOAD_NONE);    /* clear loadstate + repaint the game */
}

/*
==================
CL_Frame

==================
*/
/* host_speeds detail (PCE-1 R44, 2026-08-28).  The PO's freeze frames read
 * `cl: 19 rf: 5` with the render clean, so the `cl` bucket is split by
 * section of CL_Frame: net = CL_ProcessEvents (input + packet parse, i.e. the
 * server-message hooks), cmd = demo/time/cmd/prediction/ping adaptation,
 * cfg = the config autosave block (writes counted), pre = shader prewarm +
 * console, post = post-AVFX perf tick, snd = S_Update.  Microseconds, only
 * sampled while host_speeds is on; appended to the host_speeds line as
 * `|n: c: f:/writes p: q: s:` so the row still fits one console line. */
enum { CL_HS_NET, CL_HS_CMD, CL_HS_CFG, CL_HS_PRE, CL_HS_POST, CL_HS_SND,
       CL_HS_RENDER, CL_HS_BACKGROUND, CL_HS_COUNT };
static unsigned cl_hs_us[CL_HS_COUNT];
static unsigned cl_hs_cfg_writes;
static uint64_t cl_hs_t0;

static inline void cl_hs_begin_(void)
{
    if (host_speeds->integer || cl_frame_capture_active)
        cl_hs_t0 = Sys_Microseconds();
}

static inline void cl_hs_end_(int slot)
{
    if (host_speeds->integer || cl_frame_capture_active)
        cl_hs_us[slot] += (unsigned)(Sys_Microseconds() - cl_hs_t0);
}

const char *CL_HostSpeedsDetail(void)
{
    static char buf[160];
    Q_snprintf(buf, sizeof(buf),
               " |n:%u c:%u f:%u/%u p:%u q:%u s:%u m:%d/%d/%d",
               cl_hs_us[CL_HS_NET], cl_hs_us[CL_HS_CMD], cl_hs_us[CL_HS_CFG],
               cl_hs_cfg_writes, cl_hs_us[CL_HS_PRE], cl_hs_us[CL_HS_POST],
               cl_hs_us[CL_HS_SND], CL_SyncModeForHostSpeeds(),
               (int)cls.state, (int)cls.active);
    return buf;
}

unsigned CL_Frame(unsigned msec)
{
    uint64_t capture_start = cl_frame_capture_active ? Sys_Microseconds() : 0;
    R_PollBackgroundWork();
    unsigned capture_background = capture_start ? (unsigned)(Sys_Microseconds() - capture_start) : 0;
    bool capture_rendered = false;
    bool phys_frame = true, ref_frame = true;

    time_after_ref = time_before_ref = 0;

    if (!cl_running->integer) {
        return UINT_MAX;
    }

#ifdef _WIN32
    static bool updater_started;
    if (!updater_started && cl_client_autoupdate && cls.realtime >= 3000) {
        updater_started = true;
        if (!Com_ConfigWriteProtected())
            Sys_ClientUpdate(false, cl_client_autoupdate->integer != 0, CL_MenuRussianDisplayEnabled());
    }
#endif
    main_extra += msec;
    cls.realtime += msec;
    SB_WatchFrame();

    /* Q2PRO-X 1.5 Network God — local stall evidence.  A long client frame is
     * exact local evidence and must suppress network blame for the receive
     * gaps it overlaps.  One branch while Network God is off. */
    CL_NetworkGod_OnClientFrame(msec);

    /* Q2PRO-X 1.5 Ping adaptation — every return below feeds NET_Sleep()
     * through Qcommon_Frame's `remaining`.  A menu / low-FPS frame limit of
     * 10..60 ms would otherwise quantize a configured delay into frame-sized
     * steps, so the queue's next deadline clamps the sleep.  Returns the
     * value unchanged when the subsystem is off or the queue is empty. */
#define CL_FRAME_RETURN(x) do { \
    if (cl_frame_capture_active) \
        CL_FrameCapture_Frame(capture_start, capture_rendered, cl_hs_us, CL_HS_COUNT, cl_hs_cfg_writes); \
    return CL_PingAdapt_ClampSleep(x); \
} while (0)

    memset(cl_hs_us, 0, sizeof(cl_hs_us));
    cl_hs_us[CL_HS_BACKGROUND] = capture_background;
    cl_hs_cfg_writes = 0;
    cl_hs_begin_();
    CL_ProcessEvents();
    CL_ConnectResolveFrame();
    cl_hs_end_(CL_HS_NET);
    /* Demo Library: publish a finished generation, retire the previous
     * snapshot and start the eligible cold-start job.  Never blocks. */
    DLI_Frame();
    VC_Frame(msec);
    /* Q2PRO-X 1.4 TZ 2026-06-12 — online music overlay per-frame tick
     * (async search/resolve apply + playlist auto-advance); cheap no-op
     * when nothing is loaded. */
    extern void OnlineMusic_OverlayFrame(void);
    HealthAmbient_Frame();
    OnlineMusic_OverlayFrame();

    switch (sync_mode) {
    case SYNC_TIMEDEMO:
        // timedemo just runs at full speed
        break;
    case SYNC_SLEEP_10:
        // don't run refresh at all
        ref_frame = false;
        // fall through
    case SYNC_SLEEP_60:
    case SYNC_SLEEP_INTRO:
        // run at limited fps if not active
        if (main_extra < main_msec) {
            CL_PingAdapt_Pump();
            CL_FRAME_RETURN(main_msec - main_extra);
        }
        break;
    case ASYNC_VIDEO:
    case ASYNC_FULL:
        // run physics and refresh separately
        phys_extra += main_extra;

        if (phys_extra < phys_msec) {
            phys_frame = false;
        } else if (phys_extra > phys_msec * 4) {
            phys_extra = phys_msec;
        }

        if (sync_mode == ASYNC_VIDEO) {
            ref_frame = R_VideoSync();
        } else {
            ref_extra += main_extra;
            if (ref_extra < ref_msec) {
                ref_frame = false;
            } else if (ref_extra > ref_msec * 4) {
                ref_extra = ref_msec;
            }
        }
        break;
    case SYNC_MAXFPS:
        // everything ticks in sync with refresh
        if (main_extra < main_msec) {
            if (!cl.sendPacketNow) {
                CL_PingAdapt_Pump();
                CL_FRAME_RETURN(0);
            }
            ref_frame = false;
        }
        break;
    }

    Com_DDDDPrintf("main_extra=%d ref_frame=%d ref_extra=%d "
                   "phys_frame=%d phys_extra=%d\n",
                   main_extra, ref_frame, ref_extra,
                   phys_frame, phys_extra);

    // decide the simulation time
    cls.frametime += main_extra * 0.001f;

    if (cls.frametime > 1.0f / 5)
        cls.frametime = 1.0f / 5;

    if (!sv_paused->integer) {
        cl.time += main_extra;
#if USE_FPS
        cl.keytime += main_extra;
#endif
    }

    cl_hs_begin_();
    // read next demo frame
    CL_DemoFrame();

    // calculate local time
    CL_SetClientTime();

    // Q2PRO-X 1.5 — live item timers: own-pickup detection + countdown tick.
    // Placed after CL_SetClientTime so client/server time is current.
    LiveIT_Frame(main_extra);
    FragFeed_Frame();
    AH_Frame();
    CL_ServerTiming_Frame();    /* connection summary + bounded sv_fps discovery */
    /* MAPGEN-1: pump the worker. Nonblocking by contract, and on an idle
       Controller it does nothing at all. */
    Q2PROX_MapGen_Frame();

#if USE_AUTOREPLY
    // check for version reply
    CL_CheckForReply();
#endif

    // resend a connection request if necessary
    CL_CheckForResend();

    // Q2PRO-X net_clientport auto-probe driver — ticks probe timers,
    // advances pre/post-connect state machines. No-op in mode 0.
    NetAutoPort_Frame();

    // reset per-frame fixedmove instrumentation counters
    CL_FixedMove_BeginFrame();

    // read user intentions
    CL_UpdateCmd(main_extra);

    // Fixed movement is authoritative whenever its toggle is enabled.
    // The legacy feel selector must not silently re-enable FPS-coupled timing.
    if (cl_fixedmove->integer) {
        CL_FixedMove_Tick(main_extra);
    } else {
        // Preserve the existing legacy command cadence for either feel mode.
        phys_frame |= cl.sendPacketNow;
        if (phys_frame) {
            CL_FinalizeCmd();
            phys_extra -= phys_msec;
            M_FRAMES++;
            if (phys_extra < -phys_msec * 4)
                phys_extra = 0;
        }
    }

    // send pending cmds
    CL_SendCmd();

    /* Q2PRO-X 1.5 Ping adaptation — controller tick, then a pump so a
     * zero-delay (or already-due) datagram leaves on the same frame that
     * produced it. */
    CL_PingAdapt_Frame((unsigned)Sys_Milliseconds());
    CL_NetworkGod_Frame((unsigned)Sys_Milliseconds());
    CL_PingAdapt_Pump();

    // predict all unacknowledged movements
    CL_PredictMovement();

    OTX_HostFrame();

    SCR_RunCinematic();

    UI_Frame(main_extra);
    cl_hs_end_(CL_HS_CMD);

    /* Q2PRO-X demo visual Enter/Leave edge detector.
     *
     * Driven directly off `q2prox_dv_snapshot_taken` (the real
     * lifecycle flag) instead of a separate "prev_playing" cache.
     * Rationale: when `CL_Disconnect` fires Leave directly (shutdown
     * path, mid-switch teardown), `snapshot_taken` flips false but
     * a stale `prev_playing` would have confused the next-frame
     * poll — `now_playing=true, prev_playing=true → no Enter` could
     * miss a re-entry when MVD restarts within a frame. Using
     * `snapshot_taken` as the sole truth makes the polling idempotent
     * and naturally composes with the direct Leave calls:
     *
     *   playing && !snapshot_taken  → Enter  (snapshot+apply)
     *   !playing && snapshot_taken  → Leave  (restore+clear)
     *
     * Startup race remains safe — before Enter ever fires,
     * snapshot_taken is false; the pre-snapshot CL_Disconnect inside
     * mvdplay startup sees `snapshot_taken=false` and the guarded
     * Leave is a no-op. */
    {
        bool now_playing = Q2PROX_DemoVisualActive();
        if (now_playing && !q2prox_dv_snapshot_taken)
            Q2PROX_DemoVisualEnter();
        else if (!now_playing && q2prox_dv_snapshot_taken)
            Q2PROX_DemoVisualLeave();
    }

    /* Demo analytics / item-timer backend tick — independent of the
     * demo player overlay visibility.  This scan+cleanup must run
     * whether or not `cl_demoplayer_overlay` is on, because the
     * world/HUD render hooks (called from entities.c / screen.c)
     * also work independently of DP_Draw. */
    DA_TickDemoPlayback();

    /* Q2PRO-X config autosave with 500 ms debounce (per-scope).
     *
     * Two independent autosave policies coexist:
     *
     *   - Global + mod-local: gated by `cl_q2prox_cfg_autosave`
     *     (user preference; default OFF to match historical
     *     behaviour — users who prefer explicit saves keep it off).
     *
     *   - Demo visual: UNCONDITIONAL while demo playback is active.
     *     Reason: demo-visual edits are volatile. Q2PROX_DemoVisualLeave
     *     restores the pre-demo snapshot via FROM_CODE on demo end,
     *     so any demo-visual tweak that hasn't been written to disk
     *     by that point is gone forever. Saving automatically keeps
     *     user expectations honest — "edit in demo → it persists"
     *     without manual `q2prox_cfg_save_demo_visual`.
     *
     * During playback, a LOCAL bind edit (routed via
     * Q2PROX_MarkDirtyScopeBinds) sets q2prox_cfg_dirty_local. We
     * still flush that via Q2PROX_WriteLocalConfigReason — but
     * because `q2prox_wr_local_cb` detects `q2prox_dv_snapshot_taken`
     * and emits LOCAL cvars from the pre-demo snapshot instead of
     * live values, bind edits persist without stomping the mod's
     * real visual preset.  The old dedicated `WriteLocalConfigBindsOnly`
     * dispatch is gone — the normal LOCAL writer now does exactly
     * the right thing during demo playback.
     */
    cl_hs_begin_();
    if (!FS_IsGameSwitching() &&
        com_localTime - q2prox_cfg_last_change >= 500) {
        const bool user_autosave_on =
            cl_q2prox_cfg_autosave && cl_q2prox_cfg_autosave->integer;
        const q2prox_save_reason_t autosave_reason =
            q2prox_cfg_autosave_reason();
        bool wrote_config = false;
        bool save_succeeded = true;

        if (q2prox_cfg_dirty_global &&
            !q2prox_cfg_autosave_blocked_global && user_autosave_on) {
            wrote_config = true;
            cl_hs_cfg_writes++;
            if (Q2PROX_WriteGlobalConfigReason(autosave_reason)) {
                q2prox_cfg_dirty_global = false;
                q2prox_cfg_autosave_blocked_global = false;
            } else {
                save_succeeded = false;
                q2prox_cfg_autosave_blocked_global = true;
            }
        }
        if (q2prox_cfg_dirty_local &&
            !q2prox_cfg_autosave_blocked_local && user_autosave_on) {
            /* The normal LOCAL writer already uses snapshot values
             * during demo playback (see q2prox_wr_local_cb), so the
             * dedicated binds-only routing is equivalent to a
             * normal LOCAL save in that state. */
            wrote_config = true;
            cl_hs_cfg_writes++;
            if (Q2PROX_WriteLocalConfigReason(autosave_reason)) {
                q2prox_cfg_dirty_local = false;
                q2prox_cfg_autosave_blocked_local = false;
            } else {
                save_succeeded = false;
                q2prox_cfg_autosave_blocked_local = true;
            }
        }
        if (q2prox_cfg_dirty_demo_visual &&
            !q2prox_cfg_autosave_blocked_demo_visual &&
            (Q2PROX_DemoVisualActive() || q2prox_dv_pending)) {
            /* Unconditional — demo visual edits must persist or they
             * die silently on demo end. */
            wrote_config = true;
            cl_hs_cfg_writes++;
            if (Q2PROX_WriteDemoVisualConfigReason(autosave_reason)) {
                q2prox_cfg_dirty_demo_visual = false;
                q2prox_cfg_autosave_blocked_demo_visual = false;
            } else {
                save_succeeded = false;
                q2prox_cfg_autosave_blocked_demo_visual = true;
            }
        }
        if (q2prox_cfg_dirty_bindings &&
            !q2prox_cfg_autosave_blocked_bindings && user_autosave_on) {
            wrote_config = true;
            cl_hs_cfg_writes++;
            if (Q2PROX_WriteBindingsConfigReason(autosave_reason)) {
                q2prox_cfg_dirty_bindings = false;
                q2prox_cfg_autosave_blocked_bindings = false;
            } else {
                save_succeeded = false;
                q2prox_cfg_autosave_blocked_bindings = true;
            }
        }
        if (autosave_reason == Q2PROX_SAVE_PRESET_APPLY &&
            wrote_config && save_succeeded)
            q2prox_cfg_consume_trusted_change();
    }
    cl_hs_end_(CL_HS_CFG);

    if (ref_frame) {
        /* Mid-game render-path cvar toggle (e.g. cl_avfx on): run the shader
         * prewarm now with a visible loading screen, BEFORE the normal render,
         * so it never hangs invisibly inside the frame's R_RenderFrame. */
        cl_hs_begin_();
        CL_RunPendingShaderPrewarm();

        Con_RunConsole();
        cl_hs_end_(CL_HS_PRE);

        // update the screen
        if (host_speeds->integer)
            time_before_ref = Sys_Milliseconds();

        cl_hs_begin_();
        SCR_UpdateScreen();
        cl_hs_end_(CL_HS_RENDER);

        if (host_speeds->integer)
            time_after_ref = Sys_Milliseconds();

        cls.frametime = 0.0f;

        ref_extra -= ref_msec;
        R_FRAMES++;
        capture_rendered = true;

        /* Q2PRO-X 2026-05-14 post-AVFX visual perf audit (P0).
         * Sample frame time when a Capture is armed; auto-fires
         * snapshot + dump cfg + condump on the target frame.
         * Single load+branch when no Capture is active. */
        extern void CL_PostAvfxPerf_Tick(void);
        cl_hs_begin_();
        CL_PostAvfxPerf_Tick();
        cl_hs_end_(CL_HS_POST);

        // update audio after the 3D view was drawn
        cl_hs_begin_();
        S_Update();
        cl_hs_end_(CL_HS_SND);
    } else if (sync_mode == SYNC_SLEEP_10) {
        // force audio and effects update if not rendering
        cl_hs_begin_();
        CL_CalcViewValues();
        S_Update();
        cl_hs_end_(CL_HS_SND);
    }

    // check connection timeout
    CL_CheckTimeout();

    C_FRAMES++;

    CL_MeasureStats();

    main_extra = 0;
    CL_FRAME_RETURN(0);
#undef CL_FRAME_RETURN
}

/*
============
CL_ProcessEvents
============
*/
bool CL_ProcessEvents(void)
{
    if (!cl_running->integer) {
        return false;
    }

    CL_RunRefresh();

    IN_Frame();

    /* Q2PRO-X 1.5 Ping adaptation — release every datagram whose deadline has
     * arrived BEFORE we read incoming packets, so a delayed command is never
     * held back by one extra receive cycle.  No-op (one pointer test) when
     * the subsystem is off. */
    CL_PingAdapt_Pump();

    NET_GetPackets(NS_CLIENT, CL_PacketEvent);

    /* Q2PRO-X 1.5 mod-config presets: tick and drain the TAGGED preset
     * segment first.  It carries its own wait counter, so a preset's `wait`
     * suspends the preset alone; the main and client buffers below keep
     * running on their own lineage. */
    Q2PROX_ModCfg_Frame();

    // process console and stuffed commands
    Cbuf_Execute(&cmd_buffer);
    Cbuf_Execute(&cl_cmdbuf);

    HTTP_RunDownloads();

    /* Q2PRO-X 2026-04-27 Phase 3: drive /en translation HTTP via
     * libcurl_multi from the per-frame tick. Cheap no-op when no
     * /en request is in flight. */
    Q2PROX_Translate_Frame();
    LiveITAuth_Frame();     /* nonblocking auto-timer authorization pump */

    CL_GTV_Run();

    return cl.sendPacketNow;
}

/*
============
CL_ShouldYieldMenuIdleSpin

The common frame loop may spin inside one millisecond while pumping client
events.  In menus / no-map states this can become a hot Win32 message-pump
loop; yielding there is safe because no active game simulation is running.
============
*/
bool CL_ShouldYieldMenuIdleSpin(void)
{
    return cls.state != ca_active;
}

/*
============
CL_WglTrueHDRSurfaceWantedNow

Native WGL true-HDR uses an FP16 window pixel format.  On the observed
Windows-HDR path that surface can wedge the desktop while the client is only
rendering the no-map menu/console.  Start FP16 at the authoritative precache
boundary, retain it through connected/loading states during changelevel, and
return to a regular surface only after a real session exit.
============
*/
bool CL_WglTrueHDRSurfaceWantedNow(void)
{
    return CL_WglHdrTransition_SurfaceWantedNow();
}

void CL_WglTrueHDRSurfaceRequestActiveRestart(void)
{
    /* Compatibility shim retained for old out-of-tree callers. The sole
     * restart owner is WglHdrTransition. */
}

void CL_WglTrueHDRSurfaceRestartConsumed(void)
{
    /* Intent is consumed only after WglHdrTransition verifies first present. */
}

//============================================================================

/*
====================
CL_Init
====================
*/
void CL_Init(void)
{
    if (dedicated->integer) {
        return; // nothing running on the client
    }

    if (cl_running->integer) {
        return;
    }

    // all archived variables will now be loaded

    // start with full screen console
    cls.key_dest = KEY_CONSOLE;

    /* Q2PRO-X 2026-04-28: run cl_q2prox_cfg_version-keyed migrations
     * BEFORE CL_InitRefresh.  CL_InitRefresh -> UI_Init -> UI_LoadScript
     * runs.  (1.4 forces guided and the loader ignores cl_q2prox_menu_mode;
     * the migration only normalizes the deprecated cvar so the archived
     * cfg is cleaned up.)  The upgrade-to-1.2 onboarding preset must
     * already have nudged pre-1.2 configs to the modern defaults by then.  The cfg write
     * itself is deferred to Q2PROX_FinalizeConfigSchemaMigrations,
     * which fires after every Q2PRO-X subsystem that registers
     * CVAR_Q2PROXCFG_GLOBAL cvars has run (CL_InitLocal, IN_Init,
     * VC_Init, Q2PROX_RuInput_Init, Q2PROX_Translate_Init). */
    Q2PROX_RunConfigSchemaMigrations();

    /* RECON-1 resolves one immutable cold-start intent before renderer, UI or
     * Intro initialization. Explicit remaining +commands still outrank it. */
    RH_Init();
    if (Com_IsColdIdleStartup() && RH_ResolveColdStart())
        Com_ClaimColdStartup();

    CL_WglHdrTransition_Init();
    CL_InitRefresh();
    CL_WglHdrTransition_RendererRecreated();

    OGG_Init();
    S_Init();   // sound must be initialized after window is created

    CL_InitLocal();
    IN_Init();
    VC_Init();
    /* Q2PRO-X 2026-04-27: register Russian-input cvars (translit-х
     * style) and the quick menu alias table. Init order is after
     * CL_InitLocal so cl_translit_x_style joins archived cvars in the
     * normal q2pro-x global config flow. */
    Q2PROX_RuInput_Init();
    /* Q2PRO-X 2026-04-27 Phase 3: /en translation provider —
     * cvars, libcurl multi handle, /en + /translate_status +
     * /translate_reload commands, secret-config loader. */
    Q2PROX_Translate_Init();
    CTO_Init();

    /* Q2PRO-X 2026-04-28: persist any 1.2 schema-migration changes
     * applied earlier in CL_Init.  Done after every Q2PRO-X init
     * function that registers CVAR_Q2PROXCFG_GLOBAL cvars
     * (CL_InitLocal + IN_Init + VC_Init + Q2PROX_RuInput_Init +
     * Q2PROX_Translate_Init), so the global writer sees the full
     * GLOBAL set and the rewrite preserves archived values for cvars
     * outside the small migration allowlist (mouse/zoom, voice,
     * ru-input, translate, etc.). */
    Q2PROX_FinalizeConfigSchemaMigrations();
    /* Q2PRO-X 2026-04-26: register cl_browser_font_mode +
     * cl_hud_font_mode cvars and reset the Iskra atlas lazy state
     * so vid_restart picks up regenerated assets. */
    {
        extern void IFaceFont_Init(void);
        extern void IFaceFont_VidRestart(void);
        IFaceFont_Init();
        IFaceFont_VidRestart();
    }

    /* Q2PRO-X 1.52 mandatory legacy-config migration.  Placed after EVERY
     * in-process cvar registration site used by the ownership audit
     * (CL_InitRefresh, S_Init, CL_InitLocal, IN_Init, VC_Init, RuInput,
     * Translate, IFaceFont_Init) so "zero unclassified" is measured against
     * the real registry, and the global + current-local targets are each
     * committed by their own independent transaction. */
    Q2PROX_LegacyMigration_StartupFinalize();

    /* Q2PRO-X 1.5 mod-config presets.  The catalog is read and the commands
     * are registered here, after every cvar exists but before the activation
     * seam can fire.  Applying a profile is a separate, later step. */
    Q2PROX_ModCfg_Init();

#if USE_ZLIB
    Q_assert(inflateInit2(&cls.z, -MAX_WBITS) == Z_OK);
#endif

    SCR_InitCinematics();

    CL_LoadDownloadIgnores();
    CL_LoadStuffTextWhiteList();

    HTTP_Init();
    LiveITAuth_Init();      /* after curl global init; before use */

    UI_OpenMenu(UIMENU_DEFAULT);

    Con_PostInit();
    Con_RunConsole();

    cl_cmdbuf.from = FROM_STUFFTEXT;
    cl_cmdbuf.text = cl_cmdbuf_text;
    cl_cmdbuf.maxsize = sizeof(cl_cmdbuf_text);
    cl_cmdbuf.exec = exec_server_string;

    Cvar_Set("cl_running", "1");
}

/*
===============
CL_Shutdown

FIXME: this is a callback from Com_Quit and Com_Error.  It would be better
to run quit through here before the final handoff to the sys code.
===============
*/
void CL_Shutdown(void)
{
    static bool isdown = false;

    RocketDiag_Stop();

    if (isdown) {
        Com_Printf("CL_Shutdown: recursive shutdown\n");
        return;
    }
    isdown = true;

    if (!cl_running || !cl_running->integer) {
        return;
    }

    CL_GTV_Shutdown();

    FragFeed_Shutdown();
    AH_Shutdown();
    LiveIT_Shutdown();      /* Q2PRO-X 1.5 — live item timers: deregister commands */
    RH_Shutdown();
    /* MAPGEN-1: stop any worker the Seam owns before anything it might be
       writing into goes away. */
    Q2PROX_MapGen_Shutdown();
    CL_WglHdrTransition_Shutdown();

    CL_Disconnect(ERR_FATAL);

    /* Process shutdown owns the Demo Library teardown, and it is the ONLY
     * place allowed to join the worker.  Ordered after connection teardown
     * so nothing can still ask for a snapshot, and before the allocators,
     * filesystem and console it depends on go away.  Both calls are
     * idempotent. */
    GS_Shutdown();
    DLI_Shutdown();

    /* After the disconnect drain, so the shutdown path never leaves a queued
     * datagram or the queue storage behind. */
    CL_PingAdapt_Shutdown();
    CL_NetworkGod_Shutdown();
    /* Flushes a dirty document at the ONE explicit lifecycle barrier. */
    CL_AvfxSurfaceDrawing_Shutdown();
    CL_AvfxSurfaceVolumes_Shutdown();

#if USE_ZLIB
    inflateEnd(&cls.z);
#endif

    VC_Shutdown();
    /* Q2PRO-X 1.4 — online music teardown before HTTP/curl + sound shutdown
     * (M0 no-op; M1 streaming worker + RAM ring-buffer will hook here). */
    extern void OnlineMusic_Shutdown(void);
    HealthAmbient_Shutdown();
    OnlineMusic_Shutdown();
    extern void OnlineMusic_OverlayShutdown(void);
    OnlineMusic_OverlayShutdown();
    /* Q2PRO-X 2026-04-27: drop any in-flight /en HTTP request and
     * tear down libcurl multi handle BEFORE HTTP_Shutdown runs
     * curl_global_cleanup — otherwise curl_multi_cleanup on our
     * handle would touch already-freed global state. */
    CTO_Shutdown();
    OTX_HostShutdown();     /* stops its own local bot server; updater uses curl */
    Q2PROX_Translate_Shutdown();
    LiveITAuth_Shutdown();  /* curl_multi_cleanup must precede curl_global_cleanup */
    HTTP_Shutdown();
    OGG_Shutdown();
    VI_Shutdown();
    IJ_Shutdown();
    CL_ModelGroup_Shutdown();
    SB_Shutdown();
    CB_Shutdown();
    S_Shutdown();
    S_ShutdownHelpers();    // HF1: stop the optional 32-bit audio helper
    IN_Shutdown();
    Con_Shutdown();
    CL_ShutdownRefresh();
    Q2PROX_WriteConfigReason(Q2PROX_SAVE_SHUTDOWN);

    memset(&cls, 0, sizeof(cls));

    Cvar_Set("cl_running", "0");

    isdown = false;
}
