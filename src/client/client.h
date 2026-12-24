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

// client.h -- primary header for client

#pragma once

#include "shared/shared.h"
#include "shared/list.h"

#include "common/bsp.h"
#include "common/cmd.h"
#include "common/cmodel.h"
#include "common/common.h"
#include "common/cvar.h"
#include "common/field.h"
#include "common/files.h"
#include "common/math.h"
#include "common/msg.h"
#include "common/net/chan.h"
#include "common/net/net.h"
#include "common/pmove.h"
#include "common/prompt.h"
#include "common/protocol.h"
#include "common/sizebuf.h"
#include "common/zone.h"

#include "refresh/refresh.h"
#include "server/server.h"
#include "system/system.h"

#include "client/client.h"
#include "client/input.h"
#include "client/keys.h"
#include "own_hit_filter_core.h"

/* Buffered frame/camera diagnosis. No printing or file IO while sampling. */
extern bool cl_frame_capture_active;
int CL_SyncModeForHostSpeeds(void);
void CL_FrameCapture_Frame(uint64_t start, bool rendered, const unsigned *stages,
                           unsigned count, unsigned writes);
#include "reconnect_history.h"
#include "client/sound/sound.h"
#include "client/ui.h"
#include "client/video.h"

#if USE_ZLIB
#include <zlib.h>
#endif

//=============================================================================

// Hack to merge two structures AND still allow to address them separately.
// Requires non-standard Microsoft extension to compile. FIXME: remove this?
typedef union {
    struct {
        entity_state_t;
        entity_state_extension_t;
    };
    struct {
        entity_state_t s;
        entity_state_extension_t x;
    };
} centity_state_t;

typedef struct {
    centity_state_t     current;
    centity_state_t     prev;           // will always be valid, but might just be a copy of current

    vec3_t          mins, maxs;
    float           radius;             // from mid point

    int             serverframe;        // if not current, this ent isn't in the frame
    int             prev_serverframe;   // serverframe before this update (Beta12.1 pair test)

    float           fx_residue;          // distance to next optional trail sample
    int             trailcount;         // for diminishing grenade trails

    /* Q2PRO-X 1.5 Network God — this entity's presentation came from the
     * Jitter Shield resolver on the current frame, so its angles must come
     * from the same resolved state instead of the ordinary lerp.  Purely
     * visual: nothing here is read by collision, traces or prediction. */
    bool            ng_shielded;
    vec3_t          ng_angles;
    /* Q2PRO-X 1.5 — Jitter Shield engagement blend (PO 2026-08-02).  The
     * shield resolves from accepted frames and DECLINES whenever it cannot
     * bracket honestly; flipping between the shielded origin and the plain
     * interpolation on alternating frames snapped every remote player, which
     * is exactly the stutter the PO saw.  The blend crossfades between the
     * two sources instead of switching. */
    float           ng_blend;
    vec3_t          lerp_origin;        // for trails (variable hz)

#if USE_FPS
    int             prev_frame;
    int             anim_start;

    int             event_frame;
#endif

    int             fly_stoptime;

    float           flashlightfrac;
} centity_t;

extern centity_t    cl_entities[MAX_EDICTS];

#define MAX_CLIENTWEAPONMODELS        256       // PGM -- upped from 16 to fit the chainfist vwep

typedef struct {
    char name[MAX_QPATH];
    qhandle_t skin;
    qhandle_t icon;
    char model_name[MAX_QPATH];
    char skin_name[MAX_QPATH];
    qhandle_t model;
    qhandle_t weaponmodel[MAX_CLIENTWEAPONMODELS];
} clientinfo_t;

typedef struct {
    unsigned    sent;    // time sent, for calculating pings
    unsigned    rcvd;    // time rcvd, for calculating pings
    unsigned    cmdNumber;    // current cmdNumber for this frame
    /* Q2PRO-X 1.5 Ping adaptation — two clocks, one history slot.
     *
     * `sent` stays the LOGICAL send time (when the packet entered the
     * outgoing path), so cls.measure.ping keeps meaning the EFFECTIVE RTT
     * and every existing consumer — LagHax, weapon/player prediction, the
     * netgraph, $cl_ping — behaves as if the adapted latency were real.
     *
     * `wire_sent` is the moment the datagram physically left for the socket.
     * Only the Ping adaptation controller reads it, because a controller
     * that fed on its own injected delay would form a feedback loop and
     * chase its own tail.
     *
     * `sequence` identifies the exact outgoing sequence that currently owns
     * this ring slot. A long artificial delay can outlive CMD_BACKUP and make
     * an old datagram reach the wire after this slot has been reused; the
     * identity check prevents that old send from stamping the new owner.
     *
     * `wire_valid` must be cleared at every archive site: history slots wrap
     * every CMD_BACKUP sequences, and cl_fuzzhack can archive a slot whose
     * packet is then never transmitted at all. */
    unsigned    sequence;
    unsigned    wire_sent;
    bool        wire_valid;

    /* Q2PRO-X 1.5 Network God — an INDEPENDENT one-shot latch per consumer.
     *
     * Ping adaptation owns `wire_valid` and clears it when it takes its one
     * raw sample.  Network God needs the same physical emission time for its
     * own real-wire lane, and a shared latch would mean whichever module ran
     * second silently got nothing.  Both are stamped by the single wire
     * emitter (CL_NetworkGod_WireSend) and each is consumed exactly once by
     * its own reader, so "one ACK, one sample" holds for BOTH independently.
     *
     * `ng_synthetic` marks a datagram the armed Network Lab owned, so a
     * synthetic contribution can never enter the real path baseline. */
    unsigned    ng_wire_sent;
    bool        ng_wire_valid;
    bool        ng_wire_consumed;
    bool        ng_logical_consumed;
    bool        ng_synthetic;
} client_history_t;

typedef struct {
    bool            valid;

    int             number;
    int             delta;

    byte            areabits[MAX_MAP_AREA_BYTES];
    int             areabytes;

    player_state_t  ps;
    int             clientNum;

    int             numEntities;
    unsigned        firstEntity;

    /* Q2PRO-X Beta12.1: time of this snapshot on the clock it was accepted
     * with, written once by CL_ServerTiming_AcceptFrame.  History readers use
     * it instead of re-deriving a time from the frame number with a later
     * rate; a different time_epoch (map, disconnect, demo seek) is not
     * comparable. */
    int             servertime;
    unsigned        time_epoch;
} server_frame_t;

// locally calculated frame flags for debug display
#define FF_SERVERDROP   BIT(4)
#define FF_BADFRAME     BIT(5)
#define FF_OLDFRAME     BIT(6)
#define FF_OLDENT       BIT(7)
#define FF_NODELTA      BIT(8)

// variable server FPS
#if USE_FPS
#define CL_FRAMETIME    cl.frametime.time
#define CL_1_FRAMETIME  cl.frametime_inv
#define CL_FRAMEDIV     cl.frametime.div
#define CL_FRAMESYNC    !(cl.frame.number % cl.frametime.div)
#define CL_KEYPS        (&cl.keyframe.ps)
#define CL_OLDKEYPS     (&cl.oldkeyframe.ps)
#define CL_KEYLERPFRAC  cl.keylerpfrac
#define CL_KEYNUM       cl.keyframe.number
#define CL_OLDKEYNUM    cl.oldkeyframe.number
#define CL_KEYNUM       cl.keyframe.number
#define CL_OLDKEYNUM    cl.oldkeyframe.number
#else
#define CL_FRAMETIME    BASE_FRAMETIME
#define CL_1_FRAMETIME  BASE_1_FRAMETIME
#define CL_FRAMEDIV     1
#define CL_FRAMESYNC    1
#define CL_KEYPS        (&cl.frame.ps)
#define CL_OLDKEYPS     (&cl.oldframe.ps)
#define CL_KEYLERPFRAC  cl.lerpfrac
#define CL_KEYNUM       cl.frame.number
#define CL_OLDKEYNUM    cl.oldframe.number
#define CL_KEYNUM       cl.frame.number
#define CL_OLDKEYNUM    cl.oldframe.number
#endif

//
// the client_state_t structure is wiped completely at every
// server map change
//
typedef struct {
    int         timeoutcount;

    unsigned    lastTransmitTime;
    unsigned    lastTransmitCmdNumber;
    unsigned    lastTransmitCmdNumberReal;
    bool        sendPacketNow;

    usercmd_t    cmd;
    usercmd_t    cmds[CMD_BACKUP];    // each message will send several old cmds
    unsigned     cmdNumber;
    int          predicted_origins[CMD_BACKUP][3];    // for debug comparing against server
    client_history_t    history[CMD_BACKUP];
    unsigned    initialSeq;

    float       predicted_step;                // for stair up smoothing
    unsigned    predicted_step_time;
    unsigned    predicted_step_frame;

    vec3_t      predicted_origin;    // generated by CL_PredictMovement
    vec3_t      predicted_angles;
    vec3_t      predicted_velocity;
    vec3_t      prediction_error;

    // rebuilt each valid frame
    centity_t       *solidEntities[MAX_PACKET_ENTITIES];
    int             numSolidEntities;

    centity_state_t baselines[MAX_EDICTS];

    centity_state_t entityStates[MAX_PARSE_ENTITIES];
    unsigned        numEntityStates;

    msgEsFlags_t    esFlags;
    msgPsFlags_t    psFlags;

    server_frame_t  frames[UPDATE_BACKUP];
    unsigned        frameflags;
    int             suppress_count;

    server_frame_t  frame;                // received from server
    server_frame_t  oldframe;
    int             servertime;
    int             prevservertime;     // previous nominal snapshot boundary (Beta12.1)
    int             serverdelta;

#if USE_FPS
    server_frame_t  keyframe;
    server_frame_t  oldkeyframe;
    int             keyservertime;
#endif

    size_t          dcs[BC_COUNT(MAX_CONFIGSTRINGS)];

    // the client maintains its own idea of view angles, which are
    // sent to the server each frame.  It is cleared to 0 upon entering each level.
    // the server sends a delta each frame which is added to the locally
    // tracked view angles to account for standing on rotating objects,
    // and teleport direction changes
    vec3_t      viewangles;

    // interpolated movement vector used for local prediction,
    // never sent to server, rebuilt each client frame
    vec3_t      localmove;

    // accumulated mouse forward/side movement, added to both
    // localmove and pending cmd, cleared each time cmd is finalized
    vec2_t      mousemove;

    int         time;           // this is the time value that the client
                                // is rendering at.  always <= cl.servertime
    float       lerpfrac;       // between oldframe and frame

#if USE_FPS
    int         keytime;
    float       keylerpfrac;
#endif

    refdef_t    refdef;
    float       fov_x;      // interpolated
    float       fov_y;      // derived from fov_x assuming 4/3 aspect ratio
    int         lightlevel;

    vec3_t      v_forward, v_right, v_up;    // set when refdef.angles is set

    bool        thirdPersonView;
    float       thirdPersonAlpha;

    // predicted values, used for smooth player entity movement in thirdperson view
    vec3_t      playerEntityOrigin;
    vec3_t      playerEntityAngles;

    //
    // transient data from server
    //
    char        layout[MAX_NET_STRING];     // general 2D overlay
    int         inventory[MAX_ITEMS];

    //
    // server state information
    //
    int         serverstate;    // ss_* constants
    int         servercount;    // server identification for prespawns
    char        gamedir[MAX_QPATH];
    int         clientNum;            // never changed during gameplay, set by serverdata packet
    int         maxclients;
    int         max_stats;
    pmoveParams_t pmp;

#if USE_FPS
    frametime_t frametime;
    float       frametime_inv;  // 1/frametime
    bool        frametime_exact;    // exact-v1 clock acknowledged (Beta12.1)
#endif

    configstring_t  baseconfigstrings[MAX_CONFIGSTRINGS];
    configstring_t  configstrings[MAX_CONFIGSTRINGS];
    cs_remap_t      csr;

    char        mapname[MAX_QPATH]; // short format - q2dm1, etc

#if USE_AUTOREPLY
    unsigned    reply_time;
    unsigned    reply_delta;
#endif

    //
    // locally derived information from server state
    //
    bsp_t        *bsp;

    qhandle_t model_draw[MAX_MODELS];
    const mmodel_t *model_clip[MAX_MODELS];

    qhandle_t sound_precache[MAX_SOUNDS];
    qhandle_t image_precache[MAX_IMAGES];

    clientinfo_t    clientinfo[MAX_CLIENTS];
    clientinfo_t    baseclientinfo;

    char    weaponModels[MAX_CLIENTWEAPONMODELS][MAX_QPATH];
    int     numWeaponModels;

    bool    need_powerscreen_scale;

    // data for view weapon
    struct {
        struct {
            qhandle_t   model;
            int         time;
            float       roll, scale;
            vec3_t      offset;
        } muzzle;
    } weapon;

    unsigned hit_marker_time;
    int hit_marker_count;

    player_fog_t custom_fog;
} client_state_t;

extern client_state_t   cl;

/*
==================================================================

the client_static_t structure is persistent through an arbitrary number
of server connections

==================================================================
*/

// resend delay for challenge/connect packets
#define CONNECT_DELAY       3000u

#define CONNECT_INSTANT     CONNECT_DELAY
#define CONNECT_FAST        (CONNECT_DELAY - 1000u)

typedef enum {
    ca_uninitialized,
    ca_disconnected,    // not talking to a server
    ca_challenging,     // sending getchallenge packets to the server
    ca_connecting,      // sending connect packets to the server
    ca_connected,       // netchan_t established, waiting for svc_serverdata
    ca_loading,         // loading level data
    ca_precached,       // loaded level data, waiting for svc_frame
    ca_active,          // game views should be displayed
    ca_cinematic        // running a cinematic
} connstate_t;

#define FOR_EACH_DLQ(q) \
    LIST_FOR_EACH(dlqueue_t, q, &cls.download.queue, entry)
#define FOR_EACH_DLQ_SAFE(q, n) \
    LIST_FOR_EACH_SAFE(dlqueue_t, q, n, &cls.download.queue, entry)

typedef enum {
    // generic types
    DL_OTHER,
    DL_MAP,
    DL_MODEL,
#if USE_CURL
    // special types
    DL_LIST,
    DL_PAK
#endif
} dltype_t;

typedef enum {
    DL_FREE,
    DL_PENDING,
    DL_RUNNING,
    DL_DONE
} dlstate_t;

typedef struct {
    list_t      entry;
    dltype_t    type;
    dlstate_t   state;
    char        path[1];
} dlqueue_t;

typedef struct {
    int         framenum;
    unsigned    msglen;
    int64_t     filepos;
    byte        data[1];
} demosnap_t;

typedef struct {
    connstate_t state;
    keydest_t   key_dest;

    active_t    active;

    bool        ref_initialized;
    unsigned    disable_screen;

    int         userinfo_modified;
    cvar_t      *userinfo_updates[MAX_PACKET_USERINFOS];
// this is set each time a CVAR_USERINFO variable is changed
// so that the client knows to send it to the server

    unsigned    realtime;           // always increasing, no clamping, etc
    float       frametime;          // seconds since last video frame

// performance measurement
#define C_FPS   cls.measure.fps[0]
#define R_FPS   cls.measure.fps[1]
#define C_MPS   cls.measure.fps[2]
#define C_PPS   cls.measure.fps[3]
#define C_FRAMES    cls.measure.frames[0]
#define R_FRAMES    cls.measure.frames[1]
#define M_FRAMES    cls.measure.frames[2]
#define P_FRAMES    cls.measure.frames[3]
    struct {
        unsigned    time;
        int         frames[4];
        int         fps[4];
        int         ping;
    } measure;

// connection information
    netadr_t    serverAddress;
    char        servername[MAX_OSPATH]; // name of server from original connect
    unsigned    connect_time;           // for connection retransmits
    int         connect_count;
    bool        passive;

#if USE_ZLIB
    z_stream    z;
#endif

    int         quakePort;          // a 16 bit value that allows quake servers
                                    // to work around address translating routers
    netchan_t   netchan;
    int         serverProtocol;     // in case we are doing some kind of version hack
    int         protocolVersion;    // minor version

    int         challenge;          // from the server to use for connecting

#if USE_ICMP
    bool        errorReceived;      // got an ICMP error from server
#endif

#define RECENT_ADDR 4
#define RECENT_MASK (RECENT_ADDR - 1)

    netadr_t    recent_addr[RECENT_ADDR];
    unsigned    recent_head;

    string_entry_t  *stufftextwhitelist;

    struct {
        list_t      queue;              // queue of paths we need
        int         pending;            // number of non-finished entries in queue
        dlqueue_t   *current;           // path being downloaded
        int         percent;            // how much downloaded
        int64_t     position;           // how much downloaded (in bytes)
        qhandle_t   file;               // UDP file transfer from server
        char        temp[MAX_QPATH + 4];// account 4 bytes for .tmp suffix
#if USE_ZLIB
        z_stream    z;                  // UDP download zlib stream
#endif
        string_entry_t  *ignores;       // list of ignored paths
    } download;

// demo recording info must be here, so it isn't cleared on level change
    struct {
        qhandle_t   playback;
        char        source_path[MAX_OSPATH]; // exact opened demo, independent of display name
        qhandle_t   recording;
        unsigned    time_start;
        unsigned    time_frames;
        int         last_server_frame;  // number of server frame the last svc_frame was written
        int         frames_written;     // number of frames written to demo file
        int         frames_dropped;     // number of svc_frames that didn't fit
        int         others_dropped;     // number of misc svc_* messages that didn't fit
        int         frames_read;        // number of frames read from demo file
        int         last_snapshot;      // number of demo frame the last snapshot was saved
        int64_t     file_size;
        int64_t     file_offset;
        float       file_progress;
        sizebuf_t   buffer;
        demosnap_t  **snapshots;
        int         numsnapshots;
        bool        paused;
        bool        seeking;
        bool        eof;
        bool        compat;             // demomap compatibility mode
        msgEsFlags_t    esFlags;        // for snapshots/recording
        msgPsFlags_t    psFlags;
    } demo;

#if USE_CLIENT_GTV
    struct {
        connstate_t     state;

        netstream_t     stream;
        unsigned        msglen;

        player_packed_t     ps;
        entity_packed_t     entities[MAX_EDICTS];
        msgEsFlags_t        esFlags;    // for writing
        msgPsFlags_t        psFlags;

        sizebuf_t       message;
    } gtv;
#endif
} client_static_t;

extern client_static_t      cls;

extern cmdbuf_t     cl_cmdbuf;
extern char         cl_cmdbuf_text[MAX_STRING_CHARS];

//=============================================================================

#define NOPART_GRENADE_EXPLOSION    BIT(0)
#define NOPART_GRENADE_TRAIL        BIT(1)
#define NOPART_ROCKET_EXPLOSION     BIT(2)
#define NOPART_ROCKET_TRAIL         BIT(3)
#define NOPART_BLOOD                BIT(4)
#define NOPART_BLASTER_TRAIL        BIT(5)

#define NOEXP_GRENADE               BIT(0)
#define NOEXP_ROCKET                BIT(1)

#define DLHACK_ROCKET_COLOR         BIT(0)
#define DLHACK_SMALLER_EXPLOSION    BIT(1)
#define DLHACK_NO_MUZZLEFLASH       BIT(2)

//
// cvars
//
extern cvar_t   *cl_gun;
extern cvar_t   *cl_gunalpha;
extern cvar_t   *cl_gunfov;
extern cvar_t   *cl_gun_x;
extern cvar_t   *cl_gun_y;
extern cvar_t   *cl_gun_z;
extern cvar_t   *cl_weapon_anim_debug;
extern cvar_t   *cl_predict;
extern cvar_t   *cl_footsteps;
extern cvar_t   *cl_noskins;
extern cvar_t   *cl_kickangles;
extern cvar_t   *cl_rollhack;
extern cvar_t   *cl_noglow;
extern cvar_t   *cl_nobob;
/* Q2PRO-X 1.5: client-side walking view bob scale.  1 = the server's own
 * bounce untouched, 0 = none, in between = proportionally smaller.  Works
 * on any server because it filters the value that arrived, not a cvar the
 * server owns. */
extern cvar_t   *cl_viewbob;
void CL_ViewBob_Reset(void);
void CL_ViewBob_Info_f(void);
extern cvar_t   *cl_nolerp;
extern cvar_t   *cl_player_lerp_max_delay;
extern cvar_t   *cl_player_lerp_debug;

#if USE_DEBUG
#define SHOWNET(level, ...) \
    do { if (cl_shownet->integer >= level) \
        Com_LPrintf(PRINT_DEVELOPER, __VA_ARGS__); } while (0)
#define SHOWCLAMP(level, ...) \
    do { if (cl_showclamp->integer >= level) \
        Com_LPrintf(PRINT_DEVELOPER, __VA_ARGS__); } while (0)
#define SHOWMISS(...) \
    do { if (cl_showmiss->integer) \
        Com_LPrintf(PRINT_DEVELOPER, __VA_ARGS__); } while (0)
extern cvar_t   *cl_shownet;
extern cvar_t   *cl_showmiss;
extern cvar_t   *cl_showclamp;
#else
#define SHOWNET(...)
#define SHOWCLAMP(...)
#define SHOWMISS(...)
#endif

extern cvar_t   *cl_vwep;

extern cvar_t   *cl_disable_particles;
extern cvar_t   *cl_disable_explosions;
extern cvar_t   *cl_dlight_hacks;
extern cvar_t   *cl_smooth_explosions;
extern cvar_t   *cl_own_blood;

extern cvar_t   *cl_chat_notify;
extern cvar_t   *cl_chat_sound;
extern cvar_t   *cl_chat_filter;

extern cvar_t   *cl_disconnectcmd;
extern cvar_t   *cl_changemapcmd;
extern cvar_t   *cl_beginmapcmd;

extern cvar_t   *cl_gibs;
extern cvar_t   *cl_flares;

extern cvar_t   *cl_thirdperson;
extern cvar_t   *cl_thirdperson_angle;
extern cvar_t   *cl_thirdperson_range;

extern cvar_t   *cl_async;

//
// userinfo
//
extern cvar_t   *info_password;
extern cvar_t   *info_spectator;
extern cvar_t   *info_name;
extern cvar_t   *info_skin;
extern cvar_t   *info_rate;
extern cvar_t   *info_fov;
extern cvar_t   *info_msg;
extern cvar_t   *info_hand;
extern cvar_t   *info_gender;
extern cvar_t   *info_uf;

//=============================================================================

static inline void CL_AdvanceValue(float *restrict val, float target, float speed)
{
    if (*val < target) {
        *val += speed * cls.frametime;
        if (*val > target)
            *val = target;
    } else if (*val > target) {
        *val -= speed * cls.frametime;
        if (*val < target)
            *val = target;
    }
}

//
// main.c
//

void CL_Init(void);
void CL_Quit_f(void);
void CL_Disconnect(error_type_t type);
/* Network-to-network transition: tear down the old netchan without restoring
 * the user's pre-server gamedir in between.  This preserves the live
 * CVAR_Q2PROXCFG_LOCAL graph across reconnect; a later real disconnect/drop
 * still uses CL_Disconnect() and restores the user's own gamedir. */
void CL_DisconnectServerTransition(error_type_t type);
/* Q2PRO-X 1.5: a server dictates its gamedir and the client obeys; these
 * two remember what the USER had and put it back when he leaves, so a mod
 * server cannot leave him in its mod with its settings. */
void CL_NoteServerGamedir(const char *server_gamedir);
void CL_RestoreUserGamedir(void);
void CL_UpdateRecordingSetting(void);
void CL_Begin(void);
void CL_CheckForResend(void);
/* Typed connection entry point shared by console parsing, persistent history
 * and the browser. No caller-owned text is executed as commands. */
bool CL_ConnectAddress(const netadr_t *address, const char *display_name);
void CL_ConnectServer(const char *endpoint, bool force_autoport);
/* Executes the already-resolved one-shot cold-start history intent. */
bool CL_RunResolvedStartupAction(void);
void CL_ClearState(void);
void CL_RestartFilesystem(bool total);
void CL_RestartRefresh(bool total);
void CL_ClientCommand(const char *string);

/* True when a still-live status request already targets this exact endpoint.
 * Ping adaptation uses this to share the existing asynchronous request feed
 * instead of adding a duplicate status probe. */
bool CL_HasRecentServerStatusRequest(const netadr_t *adr, unsigned max_age_ms,
                                     unsigned generation);

/* Q2PRO-X local own-hit visual filter (main.c + tent.c). */
void CL_OwnHit_ResetState(void);
void CL_OwnHit_BeginMessage(void);
void CL_OwnHit_FrameUpdate(void);
bool CL_OwnHit_TryDefer(q2px_own_hit_visual_t visual,
                        const vec3_t pos, const vec3_t dir);
void CL_OwnHit_EndMessage(void);
void CL_OwnHit_EmitVisual(const q2px_own_hit_event_t *event);
/* Read-only export of the accepted own-blood verdict for the Player Contact
 * layer.  Independent of cl_own_blood; see src/client/main.c. */
bool CL_OwnHit_IsOwnBlood(const vec3_t pos);
/* Emit the ORIGINAL stock flesh visual through the accepted own-hit filter.
 * Used by the contact transaction to replay an unattributed event unchanged. */
void CL_Contact_EmitStockBlood(const vec3_t pos, const vec3_t dir, bool gib);
void CL_Contact_NoteStockBloodGate(bool ok);
void CL_SendRcon(const netadr_t *adr, const char *pass, const char *cmd);
const char *CL_Server_g(const char *partial, int argnum, int state);
bool CL_IsDemoPlaybackPaused(void);
void CL_CheckForPause(void);
void CL_UpdateFrameTimes(void);
bool CL_CheckForIgnore(const char *s);
void CL_LoadFilterList(string_entry_t **list, const char *name, const char *comments, size_t maxlen);

void cl_timeout_changed(cvar_t *self);

//
// precache.c
//

typedef enum {
    LOAD_NONE,
    LOAD_MAP,
    LOAD_MODELS,
    LOAD_IMAGES,
    LOAD_CLIENTS,
    LOAD_SOUNDS,
    LOAD_SHADERS    /* Q2PRO-X 1.4 — shader compile / binary-cache load progress */
} load_state_t;

void CL_ParsePlayerSkin(char *name, char *model, char *skin, const char *s);
void CL_LoadClientinfo(clientinfo_t *ci, const char *s);
void CL_LoadState(load_state_t state);
void CL_RegisterSounds(void);
void CL_RestartSound(void);
void CL_RegisterBspModels(void);
void CL_RegisterVWepModels(void);
void CL_PrepRefresh(void);
void CL_UpdateConfigstring(int index);


//
// download.c
//
int CL_QueueDownload(const char *path, dltype_t type);
bool CL_IgnoreDownload(const char *path);
void CL_FinishDownload(dlqueue_t *q);
void CL_CleanupDownloads(void);
void CL_LoadDownloadIgnores(void);
void CL_HandleDownload(const byte *data, int size, int percent, int decompressed_size);
bool CL_CheckDownloadExtension(const char *ext);
void CL_StartNextDownload(void);
void CL_RequestNextDownload(void);
void CL_ResetPrecacheCheck(void);
void CL_InitDownloads(void);


//
// input.c
//
void IN_Init(void);
void IN_Shutdown(void);
void IN_Frame(void);
void IN_Activate(void);
bool IN_GrabWanted(void);

void CL_RegisterInput(void);
void CL_UpdateCmd(int msec);
void CL_FinalizeCmd(void);
void CL_SendCmd(void);
bool CL_CommandPacketCapBypassed(void);
int CL_EffectiveMaxPackets(void);
int CL_NominalCommandRate(void);
void CL_FixedMove_ResetProbe(void);
bool CL_FixedMove_BuildStep(const usercmd_t *commands, int count, usercmd_t *result);
int CL_FixedMove_PendingCommands(usercmd_t *commands);
void CL_FixedMove_Reset(void);
void CL_FixedMove_BeginFrame(void);
void CL_FixedMove_Tick(int elapsed);
bool CL_IsDropwActive(void);

extern cvar_t *cl_fixedmove;  /* FPS-independent movement normalization gate */
extern cvar_t *cl_movement_feel_mode;  /* 0=q2pro, 1=r1q2-like command timing */

/* Q2PRO-X hold-to-zoom — shared transition state. Advanced once per
 * frame by the first caller; idempotent on `cls.realtime` so the
 * render path and the mouse path always see the same alpha. */
float CL_ZoomAlpha(void);
bool  CL_ZoomIsHeld(void);
float CL_ZoomEffectiveFovX(float base_fov_x);
void  CL_ZoomSensScale(float base_fov_x, float base_fov_y,
                       float *out_sx, float *out_sy);


//
// parse.c
//

#define CL_ES_EXTENDED_MASK \
    (MSG_ES_LONGSOLID | MSG_ES_UMASK | MSG_ES_BEAMORIGIN | MSG_ES_SHORTANGLES | MSG_ES_EXTENSIONS)

#define CL_ES_EXTENDED_MASK_2 (CL_ES_EXTENDED_MASK | MSG_ES_EXTENSIONS_2)
#define CL_PS_EXTENDED_MASK_2 (MSG_PS_EXTENSIONS | MSG_PS_EXTENSIONS_2 | MSG_PS_MOREBITS)

typedef struct {
    int type;
    vec3_t pos1;
    vec3_t pos2;
    vec3_t offset;
    vec3_t dir;
    int count;
    int color;
    int entity1;
    int entity2;
    int time;
} tent_params_t;

typedef struct {
    int entity;
    int weapon;
    bool silenced;
} mz_params_t;

typedef struct {
    int     flags;
    int     index;
    int     entity;
    int     channel;
    vec3_t  pos;
    float   volume;
    float   attenuation;
    float   timeofs;
} snd_params_t;

extern tent_params_t    te;
extern mz_params_t      mz;
extern snd_params_t     snd;

void CL_ParseServerMessage(void);
bool CL_SeekDemoMessage(void);


//
// entities.c
//

#define EF_TRAIL_MASK   (EF_ROCKET | EF_BLASTER | EF_HYPERBLASTER | EF_GIB | EF_GRENADE | \
                         EF_FLIES | EF_BFG | EF_TRAP | EF_FLAG1 | EF_FLAG2 | EF_TAGTRAIL | \
                         EF_TRACKERTRAIL | EF_TRACKER | EF_GREENGIB | EF_IONRIPPER | \
                         EF_BLUEHYPERBLASTER | EF_PLASMA)

#define IS_TRACKER(effects) \
    (((effects) & (EF_TRACKERTRAIL | EF_TRACKER)) == EF_TRACKERTRAIL)

void CL_DeltaFrame(void);

/* q2prox_view_sway.c - the movement half of kick_angles, removed on our
 * side by cl_viewbob.  Observe once per received frame; strip per frame
 * state, because each carries the sway of its own velocity. */
void Q2PX_ViewSway_Reset(void);
void Q2PX_ViewSway_Observe(void);
void Q2PX_ViewSway_Strip(unsigned framenum, vec3_t kick);
void Q2PX_ViewSway_Info(void);
/* Measurement only: was a weapon/damage/fall kick live on this frame? */
bool Q2PX_ViewSway_FrameWasGuarded(unsigned framenum);
extern cvar_t *cl_viewsway;
void CL_AddEntities(void);
void CL_CalcViewValues(void);

#if USE_DEBUG
void CL_CheckEntityPresent(int entnum, const char *what);
#endif

// the sound code makes callbacks to the client for entity position
// information, so entities can be dynamically re-spatialized
void CL_GetEntitySoundOrigin(unsigned entnum, vec3_t org);


//
// view.c
//
extern int          gun_frame;
extern qhandle_t    gun_model;

void V_Init(void);
void V_Shutdown(void);
void V_RenderView(void);
/* Q2PRO-X 2026-05-01 — recoverable FOV sanitisation.  Used by
 * `V_CalcFov` and the playerstate-lerp / parse FOV paths so a
 * transient `ps.fov == 0` at connect / map-change boundaries no
 * longer fatally drops the user from the server.  See view.c. */
float CL_SanitizeFov(float fov, float prefer);
void  CL_FovCorrectedLog(const char *where, float bad, float good);
void V_AddEntity(const entity_t *ent);
void V_AddParticle(const particle_t *p);
void V_AddLight(const vec3_t org, float intensity, float r, float g, float b);
void V_AddLightStyle(int style, float value);
/* Q2PRO-X 1.4 TZ #2 (E1 corrective) — leftover r_dlights[] slots for the
 * current frame.  Static emissive emitters use this to avoid starving
 * gameplay (projectile / muzzle / explosion / spark) dlights. */
int V_LightSlotsAvailable(void);
/* Q2PRO-X 2026-04-26 perf — Phase 2 of Option O.  Submits a vis_items
 * shell+tint highlight as a single overlay record.  Refresh consumes
 * the collected list out of refdef.vis_overlays inside R_RenderFrame.
 * Caller decides when to use this vs the legacy two-V_AddEntity path
 * (gated on cl_vis_overlay_batch). */
void V_AddVisOverlay(const r_vis_overlay_t *ov);
extern unsigned r_vis_overlay_overflow;     /* count dropped due to MAX_VIS_OVERLAYS */
extern int      r_num_vis_overlays;         /* current-frame queue depth */

/* Q2PRO-X AVFX Phase 3a — flat surface overlay queue.  Submitted
 * by avfx.c each frame for puddles / snow cells / rings.  Refresh
 * rasterizes them as alpha quads inside R_RenderFrame.  Out of the
 * entity_t / particle_t budgets entirely. */
void V_AddAvfxOverlay(const r_avfx_overlay_t *ov);
/* Shared Surface Materials topology reference for any client-authored surface
 * footprint (ordinary puddles and Player Contact blood use the same cache). */
bool V_AvfxResolveSolidFace(const vec3_t origin, const vec3_t normal,
                            int *out_face, int *out_group,
                            uint32_t *out_gen);
extern unsigned r_avfx_overlay_overflow;    /* count dropped due to MAX_AVFX_OVERLAYS */
extern int      r_num_avfx_overlays;        /* current-frame queue depth */

/* TZ 2026-07-30 — real capacities of the hard-capped per-frame AVFX queues, so
 * the Performance & Budget HUD reports occupancy against the actual array
 * bounds instead of a duplicated constant that could drift. */
int V_AvfxOverlayCapacity(void);
int V_AvfxFlakeCapacity(void);
int V_AvfxSnowPatchCapacity(void);

/* Q2PRO-X AVFX Phase 3h — 3D snow flake batch.  Same structure: client
 * pool, refresh consumes via GL_DrawAvfxFlakes inside R_RenderFrame. */
void V_AddAvfxFlake(const r_avfx_flake_t *fl);
extern unsigned r_avfx_flake_overflow;
extern int      r_num_avfx_flakes;

/* Q2PRO-X 1.5 Surface Objects / Grass 2026-07-11 — hand refresh the
 * module-owned packed grass instance buffer for this frame (pointer + count
 * only; memory stays owned by avfx_surface_objects.c). */
void V_SetAvfxGrass(const r_avfx_grass_t *buf, int count);
extern int      r_num_avfx_grass;

/* Q2PRO-X 2026-06-21 (Bugs/69) — arm the trusted-autosave window so an explicit
 * AVFX defaults reset (cl_avfx_defaults*) is not rejected by the cfg mass-reset
 * guard (which would otherwise leave a stale on-disk cfg and reject every later
 * edit too). */
void CL_Q2ProxCfgArmTrustedReset(void);

/* Q2PRO-X AVFX Perf I8a-2 2026-05-14 — GPU-animated foam bubble queue.
 * avfx.c builds compact `r_avfx_foam_anim_t` records when the foam
 * GPU path is active and submits via V_AddAvfxFoamAnim; refresh
 * consumes via GL_DrawAvfxFoamAnim inside R_RenderFrame. */
void V_AddAvfxFoamAnim(const r_avfx_foam_anim_t *fa);
extern unsigned r_avfx_foam_anim_overflow;
extern int      r_num_avfx_foam_anims;

/* Q2PRO-X AVFX Perf I8b 2026-05-14 — GPU-animated puddle-dust queue.
 * avfx.c builds one `r_avfx_dust_emitter_t` per active puddle decal
 * and submits via V_AddAvfxDustEmitter; refresh expands each to 24
 * specks via a static GPU mesh in GL_DrawAvfxDustAnim. */
void V_AddAvfxDustEmitter(const r_avfx_dust_emitter_t *de);
extern unsigned r_avfx_dust_emitter_overflow;
extern int      r_num_avfx_dust_emitters;
/* Q2PRO-X AVFX Phase 3h v2 — crossed-quads flag for the current frame.
 * avfx.c writes this once per frame from cl_avfx_snow_flakes_3d_crossed;
 * view.c copies it into cl.refdef.avfx_flakes_crossed before rendering. */
extern int      r_avfx_flakes_crossed;

/* Q2PRO-X AVFX Phase 3h v3 step 4 — runoff stream queue.  avfx.c
 * collects per-frame stream snapshot from puddle decals (top-2 per
 * source, capped globally at AVFX_RUNOFF_MAX = 128 by camera distance)
 * then submits via V_AddAvfxRunoff.  Refresh consumes via
 * GL_DrawAvfxRunoffStreams inside R_RenderFrame. */
void V_AddAvfxRunoff(const r_avfx_runoff_t *ru);
extern unsigned r_avfx_runoff_overflow;
extern int      r_num_avfx_runoffs;

/* Q2PRO-X AVFX 2026-05-04 — Surface Flow Path queue.  avfx.c's surface
 * walker emits SURFACE / FALL segments via V_AddAvfxFlowSheet; refresh
 * draws each as a fixed-geometry quad (no camera billboard) in
 * GL_DrawAvfxFlowSheets. */
void V_AddAvfxFlowSheet(const r_avfx_flow_sheet_t *sh);
extern unsigned r_avfx_flow_sheet_overflow;
extern int      r_num_avfx_flow_sheets;

/* Q2PRO-X AVFX Phase 3A 2026-05-06 — connected snow-mesh patch queue.
 * AVFX_Field_EmitSnowMeshes builds patch descriptors for each near-range
 * 8×8 cell block of the SNOWCAP surface field; refresh draws each as a
 * triangulated heightfield via GL_DrawAvfxSnowPatches. */
void V_AddAvfxSnowPatch(const r_avfx_snow_patch_t *patch);
extern unsigned r_avfx_snow_patch_overflow;
extern int      r_num_avfx_snow_patches;

void CL_UpdateBlendSetting(void);


//
// tent.c
//

typedef struct cl_sustain_s {
    int     id;
    int     type;
    int     endtime;
    int     nextthink;
    vec3_t  org;
    vec3_t  dir;
    int     color;
    int     count;
    int     magnitude;
    void    (*think)(struct cl_sustain_s *self);
} cl_sustain_t;

typedef enum {
    MFLASH_MACHN,
    MFLASH_SHOTG2,
    MFLASH_SHOTG,
    MFLASH_ROCKET,
    MFLASH_RAIL,
    MFLASH_LAUNCH,
    MFLASH_ETF_RIFLE,
    MFLASH_DIST,
    MFLASH_BOOMER,
    MFLASH_BLAST, // 0 = orange, 1 = blue, 2 = green
    MFLASH_BFG,
    MFLASH_BEAMER,

    MFLASH_TOTAL
} cl_muzzlefx_t;

void CL_AddWeaponMuzzleFX(cl_muzzlefx_t fx, const vec3_t offset, float scale);
// Q2PRO-X beta 0.96 alexj/proto follow-up: predicted-path sibling of
// CL_AddWeaponMuzzleFX. Used by the ghost prediction layer to show a local
// muzzle flash BEFORE the server confirms the shot. Same timing semantics
// as the server path (muzzle.time = prevservertime) so the
// entities.c `cl.time - muzzle.time > 50` clamp produces identical muzzle
// lifetime for predicted and server-authored flashes. Skips the
// `mz.entity == local player` guard used by CL_AddWeaponMuzzleFX because
// the predicted path runs outside of the server MZ parsing flow and
// always targets the local view weapon by construction.
void CL_AddPredictedWeaponMuzzleFX(cl_muzzlefx_t fx, const vec3_t offset, float scale);
void CL_AddMuzzleFX(const vec3_t origin, const vec3_t angles, cl_muzzlefx_t fx, int skin, float scale);

void CL_SmokeAndFlash(const vec3_t origin);
void CL_BulletImpactFlash(const vec3_t origin);
void CL_DrawBeam(const vec3_t org, const vec3_t end, qhandle_t model);
void CL_PlayFootstepSfx(int step_id, int entnum, float volume, float attenuation);

void CL_RegisterTEntSounds(void);
void CL_RegisterTEntModels(void);
void CL_ParseTEnt(void);
void CL_HitSound_Init(void);
void CL_HitSound_RegisterSounds(void);
void CL_HitSound_Reset(void);
bool Key_ConsoleCovered(void);
bool CL_FightEnabled(void);
bool CL_FightResult(char *out, size_t size);
bool CL_HitSound_BeginServerMessage(void);
void CL_HitSound_MuzzleFlash(int entity, int weapon);
void CL_HitSound_ServerSound(const char *name, int entity, int channel, const vec3_t pos);
void CL_HitSound_TempEntity(int type, const vec3_t pos, const vec3_t end, int count);
void CL_HitSound_EndServerMessage(void);
void CL_AddTEnts(void);
void CL_RecordLocalImpactCtx(weapon_sound_group_t wsg, const vec3_t muzzle, const vec3_t forward);
void CL_RefreshLocalImpactCtx(weapon_sound_group_t wsg, const vec3_t muzzle, const vec3_t forward);
void CL_ClearLocalImpactCtx(void);

/* Q2PRO-X 1.6 Player Contact Effects — one typed, NON-CONSUMING view of the
 * accepted local fire-context ring.  See src/client/tent.c for the contract:
 * it reuses the same per-family windows and dot gates and never claims a
 * context away from the accepted explosive resolver. */
typedef struct {
    bool                 found;
    weapon_sound_group_t weapon;
    bool                 have_start;
    vec3_t               start;
    vec3_t               forward;
    unsigned             age_ms;
    float                path_distance;
} local_contact_source_t;

bool CL_ResolveLocalContactSource(const vec3_t pos, local_contact_source_t *out);
/* Contact-only observations of decoded remote/demo muzzle flashes. Never
 * feed the local wildlife, water, audio or prediction ownership resolvers. */
void CL_RecordServerContactCtx(weapon_sound_group_t wsg,
                              const vec3_t muzzle, const vec3_t forward);
void CL_ClearServerContactCtx(void);
bool CL_ResolveServerContactSource(const vec3_t pos, weapon_sound_group_t hint,
                                  local_contact_source_t *out);
bool CL_ResolveLocalContactSourceForWeapon(const vec3_t pos,
    weapon_sound_group_t hint, bool claim, local_contact_source_t *out);
/* Terminal world-mark claim.  Only BFG uses the long-lived one-shot bit;
 * ordinary flesh attribution and shared water/wildlife resolvers stay readable. */
bool CL_ClaimLocalContactMarkSource(const vec3_t pos,
                                    local_contact_source_t *out);
/* Technical fixture seam: claim through the production explosive resolver so
 * the contact fixture can prove that same-message flesh attribution survives
 * that claim.  It has no gameplay caller. */
bool CL_ClaimLocalExplosiveImpactForFixture(weapon_sound_group_t wanted,
                                             const vec3_t impact_pos);
weapon_sound_group_t CL_ProbeLocalProjectileImpactForFixture(
    const vec3_t impact_pos);
/* Technical fixture seam: drive the exact production path used by
 * TE_BFG_BIGEXPLOSION, including its deferred Contact mark. */
void CL_DriveBFGPrincipalImpactForFixture(const vec3_t impact_pos,
                                          const vec3_t hit_dir);
void CL_ClearTEnts(void);
void CL_InitTEnts(void);


//
// predict.c
//
void CL_PredictAngles(void);
void CL_PredictMovement(void);
int CL_PredictedGroundBrush(void);
void CL_CheckPredictionError(void);
void CL_Trace(trace_t *tr, const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs, int contentmask);
void CL_TraceWorldBrushes(trace_t *tr, const vec3_t start, const vec3_t end, const vec3_t mins, const vec3_t maxs, int contentmask);

// P0 2026-06-08 — SP water<->lava liquid swap, client-side byte-identical copy
// of the game-DLL remap (Codex Q1; a game TU and a client TU can't share).
// Used by client prediction, AVFX liquid tests and the renderer effective
// material.  No-op in deathmatch/coop/demo (local-SP-only). See
// src/game/q2prox_sp_mutator.* for the authoritative game-side copy.
typedef enum {
    Q2PX_CL_LIQSWAP_OFF = 0,
    Q2PX_CL_LIQSWAP_WATER_TO_LAVA = 1,
    Q2PX_CL_LIQSWAP_LAVA_TO_WATER = 2,
    Q2PX_CL_LIQSWAP_BOTH          = 3,
} q2px_cl_liqswap_mode_t;
q2px_cl_liqswap_mode_t CL_Q2ProX_LiquidSwapMode(void);
int CL_Q2ProX_RemapLiquidContentsForMutators(int contents);

// P3 — authoritative client-side effective-material layer (Codex Q6).  Maps a
// surface's REAL liquid material to its EFFECTIVE material after the SP swap so
// the renderer / AVFX / diagnostics all agree.  No-op (returns real) when the
// swap is off / ineligible / during demo.  Keep the real material for diag.
typedef enum {
    Q2PX_CL_LIQMAT_NONE = 0,
    Q2PX_CL_LIQMAT_WATER,
    Q2PX_CL_LIQMAT_LAVA,
    Q2PX_CL_LIQMAT_SLIME,
} q2px_cl_liqmaterial_t;
q2px_cl_liqmaterial_t CL_Q2ProX_EffectiveLiquidMaterial(q2px_cl_liqmaterial_t real_material);


//
// effects.c
//

/* Q2PRO-X 1.6 SPRGB-1 — semantic particle families.  Every stock particle
 * producer states its family explicitly, so no code downstream of the
 * producer ever has to infer an effect from a palette byte. */
#include "q2prox_particle_family.h"
#define PARTICLE_GRAVITY    40
#define INSTANT_PARTICLE    -10000.0f

typedef struct cparticle_s {
    struct cparticle_s    *next;

    int     time;
    vec3_t  org;
    vec3_t  vel;
    vec3_t  accel;
    int     color;      // -1 => use rgba
    float   scale;
    float   alpha;
    float   alphavel;
    color_t rgba;
    bool    q2px_projectile_reflect;
} cparticle_t;

typedef struct {
    int     key;        // so entities can reuse same entry
    vec3_t  color;
    vec3_t  origin;
    float   radius;
    int     die;        // stop lighting after this time
} cdlight_t;

typedef enum {
    DT_GIB,
    DT_GREENGIB,
    DT_ROCKET,
    DT_GRENADE,
    DT_FIREBALL,

    DT_COUNT
} diminishing_trail_t;

void CL_BigTeleportParticles(const vec3_t org);
void CL_DiminishingTrail(centity_t *ent, const vec3_t end, diminishing_trail_t type);
void CL_FlyEffect(centity_t *ent, const vec3_t origin);
void CL_BfgParticles(const entity_t *ent);
void CL_ItemRespawnParticles(const vec3_t org);
void CL_InitEffects(void);
void CL_ClearEffects(void);
void CL_BlasterParticles(const vec3_t org, const vec3_t dir);
void CL_ExplosionParticles(particle_color_family_t fam, const vec3_t org);
void CL_BFGExplosionParticles(const vec3_t org);
void CL_BlasterTrail(centity_t *ent, const vec3_t end);
void CL_OldRailTrail(void);
void CL_RailSpiral(void);
void CL_OldRailTrailCompat(void);
void CL_BubbleTrail(const vec3_t start, const vec3_t end);
void CL_FlagTrail(particle_color_family_t fam, centity_t *ent, const vec3_t end, int color);
void CL_MuzzleFlash(void);
void CL_MuzzleFlash2(void);
void CL_TeleporterParticles(const vec3_t org);
void CL_TeleportParticles(const vec3_t org);
void CL_ParticleEffect(particle_color_family_t fam, const vec3_t org, const vec3_t dir, int color, int count);
void CL_ParticleEffect2(particle_color_family_t fam, const vec3_t org, const vec3_t dir, int color, int count);
cparticle_t *CL_AllocParticle(void);
/* Q2PRO-X 1.6 SPRGB-1 — exact free-list length, consumed by the Dry Emission
 * Pass so a suppressed family fails at the same particle a live one would. */
int CL_Particles_FreeCount(void);
/* Fixture-only introspection (q2prox_particle_fixture). */
int CL_Particles_FixtureSnapshot(cparticle_t *out, int max);
void CL_Particles_FixtureClear(void);
void CL_LogoutEffect(particle_color_family_t fam, const vec3_t org, int color);
void CL_Q2PX_ProjectileParticlesBegin(void);
void CL_Q2PX_ProjectileParticlesEnd(void);
void CL_AddParticles(void);
cdlight_t *CL_AllocDlight(int key);
void CL_AddDLights(void);
void CL_SetLightStyle(int index, const char *s);
void CL_AddLightStyles(void);

//
// newfx.c
//

void CL_BlasterParticles2(particle_color_family_t fam, const vec3_t org, const vec3_t dir, unsigned int color);
void CL_BlasterTrail2(centity_t *ent, const vec3_t end);
void CL_DebugTrail(const vec3_t start, const vec3_t end);
void CL_Flashlight(int ent, const vec3_t pos);
void CL_ForceWall(const vec3_t start, const vec3_t end, int color);
void CL_BubbleTrail2(const vec3_t start, const vec3_t end, int dist);
void CL_Heatbeam(const vec3_t start, const vec3_t end);
void CL_ParticleSteamEffect(particle_color_family_t fam, const vec3_t org, const vec3_t dir, int color, int count, int magnitude);
void CL_TrackerTrail(centity_t *ent, const vec3_t end);
void CL_TagTrail(centity_t *ent, const vec3_t end, int color);
void CL_ColorFlash(const vec3_t pos, int ent, int intensity, float r, float g, float b);
void CL_Tracker_Shell(const centity_t *cent, const vec3_t origin);
void CL_MonsterPlasma_Shell(const vec3_t origin);
void CL_ColorExplosionParticles(const vec3_t org, int color, int run);
void CL_ParticleSmokeEffect(particle_color_family_t fam, const vec3_t org, const vec3_t dir, int color, int count, int magnitude);
void CL_Widowbeamout(cl_sustain_t *self);
void CL_Nukeblast(cl_sustain_t *self);
void CL_WidowSplash(void);
void CL_IonripperTrail(centity_t *ent, const vec3_t end);
void CL_TrapParticles(centity_t *ent, const vec3_t origin);
void CL_ParticleEffect3(particle_color_family_t fam, const vec3_t org, const vec3_t dir, int color, int count);
void CL_ParticleSteamEffect2(cl_sustain_t *self);
void CL_BerserkSlamParticles(const vec3_t org, const vec3_t dir);
void CL_PowerSplash(void);
void CL_TeleporterParticles2(const vec3_t org);
void CL_HologramParticles(const vec3_t org);
void CL_BarrelExplodingParticles(const vec3_t org);


//
// demo.c
//
void CL_InitDemos(void);
void CL_CleanupDemos(void);
void CL_DemoFrame(void);
bool CL_WriteDemoMessage(sizebuf_t *buf);
void CL_PackEntity(entity_packed_t *out, const centity_state_t *in);
void CL_EmitDemoFrame(void);
void CL_EmitDemoSnapshot(void);
void CL_FreeDemoSnapshots(void);
void CL_FirstDemoFrame(void);
void CL_Stop_f(void);
bool CL_GetDemoInfo(const char *path, demoInfo_t *info);


//
// locs.c
//
void LOC_Init(void);
void LOC_LoadLocations(void);
void LOC_FreeLocations(void);
void LOC_AddLocationsToScene(void);


//
// console.c
//
void Con_Init(void);
void Con_PostInit(void);
void Con_Shutdown(void);
void Con_DrawConsole(void);
void Con_RunConsole(void);
void Con_Print(const char *txt);
void Con_ClearNotify_f(void);
void Con_ToggleConsole_f(void);
void Con_ClearTyping(void);
void Con_Close(bool force);
void Con_Popup(bool force);
void Con_SkipNotify(bool skip);
void Con_RegisterMedia(void);
void Con_CheckResize(void);

void Key_Console(int key);
void Key_Message(int key);
void Char_Console(int key);
void Char_Message(int key);
/* Q2PRO-X 2026-04-27: route a UTF-8-encoded codepoint into the
 * console / chat input fields. Used by the Win32 WM_CHAR plumbing for
 * Russian / non-ASCII keyboard input. */
void Char_ConsoleText(const char *utf8);
void Char_MessageText(const char *utf8);
/* Q2PRO-X 2026-05-15 (Bugs/57): atomic check-and-clear for the
 * console-toggle one-shot swallow.  Called from keys.c text/char
 * dispatch entry points to drop the trailing WM_CHAR / scancode-synth
 * char that follows a `~` / `ё` console-toggle keypress, so it
 * doesn't leak into downstream consumers (cvar browser search etc.).
 * See console.c::toggle_console for the arming and the body for the
 * time-window rules. */
bool Con_ConsumeToggleSwallow(void);

/* Q2PRO-X 2026-04-27: tiny accessors for code outside console.c that
 * needs to read the active chat target or write into the console /
 * chat prompt without seeing the static console_t definition. Used
 * by the Phase 3 /en translation module to deliver async results.
 * Returns CHAT_DEFAULT (0) or CHAT_TEAM (1). */
inputField_t *Q2PROX_GetConsolePromptField(void);
inputField_t *Q2PROX_GetChatPromptField(void);
int           Q2PROX_GetChatTarget(void);
#define Q2PROX_CHAT_DEFAULT  0
#define Q2PROX_CHAT_TEAM     1

/* Q2PRO-X 2026-04-27: open the console for input with a prefilled
 * prompt buffer. Used by the cvar browser Execute action so the user
 * can edit / submit `<cvar_name> ` without the browser fabricating
 * console input via Cbuf_AddText. Sets KEY_CONSOLE, clears
 * KEY_MESSAGE, drops out of CON_REMOTE mode, IF_Replaces the prompt
 * with `text`, and clears any pending command-completion state. Does
 * NOT submit the line — the user must press Enter. The /en async
 * translation and Phase 2 RU prepare paths still apply on submit
 * because the line is just normal user input from then on. */
void Q2PROX_ConsoleOpenWithText(const char *text);
const char *Q2PROX_ConsolePromptText(void);


//
// refresh.c
//
void    CL_InitRefresh(void);
void    CL_ShutdownRefresh(void);
void    CL_RunRefresh(void);


//
// screen.c
//
extern vrect_t      scr_vrect;        // position of render window

// scr_present_t / scr_present / SCR_WindowToContent declared in inc/client/client.h

void    SCR_RegisterDrawCmd(void);  // must be called before FS_AddConfigFiles
void    SCR_Init(void);
void    SCR_Shutdown(void);
void    SCR_UpdateScreen(void);
void    SCR_CenterPrint(const char *str, bool typewrite);
void SCR_ServerCenterPrint(const char *str,bool typewrite);
void    SCR_ClearCenterPrints(void);
void    SCR_BeginLoadingPlaque(void);
void    SCR_EndLoadingPlaque(void);
void    SCR_RegisterMedia(void);
void    SCR_ModeChanged(void);
void    SCR_LagSample(void);
void    SCR_LagClear(void);
void    SCR_SetCrosshairColor(void);
void    SCR_AddNetgraph(void);

float   SCR_FadeAlpha(unsigned startTime, unsigned visTime, unsigned fadeTime);

void    SCR_ClearChatHUD_f(void);
void    SCR_AddToChatHUD(const char *text);

//
// cin.c
//

#if USE_AVCODEC

typedef struct {
    const char *ext;
    const char *fmt;
    int codec_id;
} avformat_t;

void    SCR_InitCinematics(void);
void    SCR_StopCinematic(void);
void    SCR_FinishCinematic(void);
void    SCR_RunCinematic(void);
void    SCR_DrawCinematic(void);
void    SCR_ReloadCinematic(void);
void    SCR_PlayCinematic(const char *name);

#else

static inline void SCR_FinishCinematic(void)
{
    // tell the server to advance to the next map / cinematic
    CL_ClientCommand(va("nextserver %i\n", cl.servercount));
}

#define SCR_InitCinematics()    (void)0
#define SCR_StopCinematic()     (void)0
#define SCR_RunCinematic()      (void)0
#define SCR_DrawCinematic()     (void)0
#define SCR_ReloadCinematic()   (void)0
#define SCR_PlayCinematic(name) SCR_FinishCinematic()

#endif

//
// ascii.c
//
void CL_InitAscii(void);

/* Shared skin-policy entry points. `CL_EffectiveNoskinsLevel`
 * is the single source of truth for the runtime skin-restriction
 * value — it already factors in the demo-playback override
 * `cl_demoplayer_noskins`. `CL_OnSkinPolicyChanged` rebuilds
 * every active clientinfo so a live cvar change refreshes skins
 * without requiring a map reload. */
int  CL_EffectiveNoskinsLevel(void);
void CL_OnSkinPolicyChanged(void);

//
// vwep.c — shared VWEP model resolvers. Used by ghost.c,
// opentdm_team_hud.c and the MVD POV gun entity-fallback path
// so all three consumers walk the same '#'-configstring table
// and the same centity_t.modelindex2/skinnum decode.
//
typedef enum {
    CL_WC_UNKNOWN = 0,
    CL_WC_BLASTER,
    CL_WC_SHOTGUN,
    CL_WC_SSHOTGUN,
    CL_WC_MACHINEGUN,
    CL_WC_CHAINGUN,
    CL_WC_GRENADES,
    CL_WC_GRENADE_LAUNCHER,
    CL_WC_ROCKET_LAUNCHER,
    CL_WC_HYPERBLASTER,
    CL_WC_RAILGUN,
    CL_WC_BFG,
} cl_weapon_class_t;

const char       *CL_LookupVwepName(int weapon_index);
bool              CL_ResolveVwepNameForSlot(int slot, char *out_name, size_t out_size);
cl_weapon_class_t CL_ClassifyWeaponName(const char *name);
int               CL_FindPOVModelIndexForClass(cl_weapon_class_t target);
int               CL_ResolvePOVModelIndexForSlot(int slot);
int               CL_GetWeaponReadyFrame(cl_weapon_class_t wc);
int               CL_ResolveMVDFallbackPOV(int slot, int *out_ready_frame);
/* MVD POV gun fallback animation state machine. Called only
 * from the fallback branch of CL_AddViewWeapon during demo
 * playback — live gameplay / exact playerstate-gun path never
 * touches these. */
void              CL_MVDFallbackAnim_Frame(cl_weapon_class_t wc, int *out_frame, int *out_oldframe, float *out_backlerp);
void              CL_MVDFallbackAnim_Reset(void);


//
// http.c
//
#if USE_CURL
void HTTP_Init(void);
void HTTP_Shutdown(void);
void HTTP_SetServer(const char *url);
int HTTP_QueueDownload(const char *path, dltype_t type);
void HTTP_RunDownloads(void);
void HTTP_CleanupDownloads(void);
void HTTP_DownloadProgressDrawn(const dlqueue_t *current);
#else
#define HTTP_Init()                     (void)0
#define HTTP_Shutdown()                 (void)0
#define HTTP_SetServer(url)             (void)0
#define HTTP_QueueDownload(path, type)  Q_ERR(ENOSYS)
#define HTTP_RunDownloads()             (void)0
#define HTTP_CleanupDownloads()         (void)0
#define HTTP_DownloadProgressDrawn(q)   (void)0
#endif

//
// gtv.c
//

#if USE_CLIENT_GTV
void CL_GTV_EmitFrame(void);
void CL_GTV_WriteMessage(const byte *data, size_t len);
void CL_GTV_Resume(void);
void CL_GTV_Suspend(void);
void CL_GTV_Transmit(void);
void CL_GTV_Run(void);
void CL_GTV_Init(void);
void CL_GTV_Shutdown(void);
#else
#define CL_GTV_EmitFrame()              (void)0
#define CL_GTV_WriteMessage(data, len)  (void)0
#define CL_GTV_Resume()                 (void)0
#define CL_GTV_Suspend()                (void)0
#define CL_GTV_Transmit()               (void)0
#define CL_GTV_Run()                    (void)0
#define CL_GTV_Init()                   (void)0
#define CL_GTV_Shutdown()               (void)0
#endif

//
// voicechat.c
//
#include "voicechat.h"
