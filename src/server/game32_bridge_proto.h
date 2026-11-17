/*
 * Q2PRO-X 2026-06-22 — Win64 <-> Win32 game-DLL bridge IPC protocol.
 *
 * Shared by the 64-bit engine side (src/windows/game32_bridge.c) and the
 * standalone 32-bit helper (src/server/game32_host.c). FIXED-WIDTH, POINTER-FREE
 * wire types ONLY — entities/cvars travel as int32 indices, never host pointers.
 *
 * Framing: every message is q2x_g32_msghdr_t + a fixed-size payload. To keep the
 * pump simple, CALL_GAME / CALL_ENGINE / RETURN each carry a UNION payload sized
 * to the largest member, so reads are always one fixed size per message type.
 */
#ifndef Q2X_GAME32_BRIDGE_PROTO_H
#define Q2X_GAME32_BRIDGE_PROTO_H

#include <stdint.h>

#define Q2X_G32_PROTO_VERSION   6u
#define Q2X_G32_MAGIC           0x47323258u
#define Q2X_G32_TOKEN_LEN       32
#define Q2X_G32_ERRLEN          256
#define Q2X_G32_DLLPATHLEN      1024
#define Q2X_G32_STRMAX          1024    /* max marshalled string payload */
#define Q2X_G32_ENTNULL         (-1)    /* NULL edict index */

typedef enum {
    Q2X_G32_MSG_HELLO       = 1,
    Q2X_G32_MSG_READY       = 2,
    Q2X_G32_MSG_SETPMP      = 6,    /* engine -> helper: pmoveParams_t blob (Pmove runs in helper) */
    Q2X_G32_MSG_SHUTDOWN    = 5,
    Q2X_G32_MSG_CALL_GAME   = 16,   /* engine -> helper: run a ge->* entry point */
    Q2X_G32_MSG_CALL_ENGINE = 17,   /* helper -> engine: nested gi.* import */
    Q2X_G32_MSG_RETURN      = 18,   /* reply to the most recent CALL_* on this side */
} q2x_g32_msgtype_t;

/* Game export entry points (engine -> helper). */
typedef enum {
    Q2X_G32_GAME_INIT = 1,
    Q2X_G32_GAME_SHUTDOWN,
    Q2X_G32_GAME_SPAWNENTITIES,
    Q2X_G32_GAME_WRITEGAME,
    Q2X_G32_GAME_READGAME,
    Q2X_G32_GAME_WRITELEVEL,
    Q2X_G32_GAME_READLEVEL,
    Q2X_G32_GAME_CLIENTCONNECT,
    Q2X_G32_GAME_CLIENTBEGIN,
    Q2X_G32_GAME_CLIENTUSERINFOCHANGED,
    Q2X_G32_GAME_CLIENTDISCONNECT,
    Q2X_G32_GAME_CLIENTCOMMAND,
    Q2X_G32_GAME_CLIENTTHINK,
    Q2X_G32_GAME_RUNFRAME,
    Q2X_G32_GAME_SERVERCOMMAND,
} q2x_g32_game_op_t;

/* Engine imports (helper -> engine). TagMalloc/TagFree/FreeTags and Pmove are
 * handled LOCALLY in the helper and never appear here. */
typedef enum {
    Q2X_G32_ENG_BPRINTF = 1,
    Q2X_G32_ENG_DPRINTF,
    Q2X_G32_ENG_CPRINTF,
    Q2X_G32_ENG_CENTERPRINTF,
    Q2X_G32_ENG_SOUND,
    Q2X_G32_ENG_POSITIONED_SOUND,
    Q2X_G32_ENG_CONFIGSTRING,
    Q2X_G32_ENG_ERROR,
    Q2X_G32_ENG_MODELINDEX,
    Q2X_G32_ENG_SOUNDINDEX,
    Q2X_G32_ENG_IMAGEINDEX,
    Q2X_G32_ENG_SETMODEL,
    Q2X_G32_ENG_TRACE,
    Q2X_G32_ENG_POINTCONTENTS,
    Q2X_G32_ENG_INPVS,
    Q2X_G32_ENG_INPHS,
    Q2X_G32_ENG_SETAREAPORTALSTATE,
    Q2X_G32_ENG_AREASCONNECTED,
    Q2X_G32_ENG_LINKENTITY,
    Q2X_G32_ENG_UNLINKENTITY,
    Q2X_G32_ENG_BOXEDICTS,
    Q2X_G32_ENG_MULTICAST,
    Q2X_G32_ENG_UNICAST,
    Q2X_G32_ENG_WRITECHAR,
    Q2X_G32_ENG_WRITEBYTE,
    Q2X_G32_ENG_WRITESHORT,
    Q2X_G32_ENG_WRITELONG,
    Q2X_G32_ENG_WRITEFLOAT,
    Q2X_G32_ENG_WRITESTRING,
    Q2X_G32_ENG_WRITEPOSITION,
    Q2X_G32_ENG_WRITEDIR,
    Q2X_G32_ENG_WRITEANGLE,
    Q2X_G32_ENG_CVAR,
    Q2X_G32_ENG_CVAR_SET,
    Q2X_G32_ENG_CVAR_FORCESET,
    Q2X_G32_ENG_ARGC,
    Q2X_G32_ENG_ARGV,
    Q2X_G32_ENG_ARGS,
    Q2X_G32_ENG_ADDCOMMANDSTRING,
    Q2X_G32_ENG_DEBUGGRAPH,
    Q2X_G32_ENG_PMOVE_OLD,
} q2x_g32_eng_op_t;

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint16_t type;
    uint16_t _pad;
    uint32_t length;    /* payload bytes following the header */
} q2x_g32_msghdr_t;

typedef struct {
    uint32_t proto_version;
    char     token[Q2X_G32_TOKEN_LEN];
    char     dll_path[Q2X_G32_DLLPATHLEN];
} q2x_g32_hello_t;

typedef struct {
    uint32_t proto_version;
    char     token[Q2X_G32_TOKEN_LEN];
    int32_t  ok;
    int32_t  game_api_version;
    int32_t  edict_size32;
    int32_t  max_edicts32;
    char     error[Q2X_G32_ERRLEN];
} q2x_g32_ready_t;

/* ---- wire vector / cvar value ---- */
typedef struct { float x, y, z; } q2x_vec3;

typedef struct {
    int32_t found;        /* 1 if the engine cvar exists / was created */
    int32_t intval;
    float   value;
    char    string[128];
} q2x_g32_cvarval_t;

/* ---- CALL_GAME: opcode + fixed-size arg union ---- */
typedef struct {
    uint16_t op;          /* q2x_g32_game_op_t */
    uint16_t _pad;
    int32_t  ent_index;   /* Client* entry points: the edict index */
    int32_t  i0;          /* misc int arg (e.g. autosave flag) */
    char     s0[Q2X_G32_STRMAX];   /* mapname / filename / userinfo */
    char     s2[256];              /* spawnpoint */
    /* usercmd_t for ClientThink, copied raw (fixed-width, pointer-free). */
    uint8_t  usercmd[64];
    uint32_t usercmd_len;
    /* SpawnEntities entstring is large (10s of KB) and travels as a trailing
     * blob AFTER this struct in the CALL_GAME message; blob_len = its size
     * (incl. NUL).  0 for all other calls. */
    uint32_t blob_len;
} q2x_g32_gamecall_t;

typedef struct {
    int32_t  iret;        /* generic int/qboolean return (ClientConnect) */
    int32_t  edict_size32;/* ge->edict_size after the call (esp. after INIT) */
    int32_t  num_edicts32;/* ge->num_edicts after the call */
    int32_t  max_edicts32;/* ge->max_edicts after the call */
    int32_t  snapshot_mode;  /* Q2X_G32_SNAPSHOT_* */
    int32_t  snapshot_count; /* number of q2x_g32_edict_pub_t records after this */
    char     s0[Q2X_G32_STRMAX];   /* possibly-mutated userinfo (ClientConnect) */
} q2x_g32_gameret_t;

#define Q2X_G32_SNAPSHOT_INDEXED 1

/* ---- CALL_ENGINE: opcode + fixed-size arg union ---- */
typedef struct {
    uint16_t op;          /* q2x_g32_eng_op_t */
    uint16_t _pad;
    int32_t  ent;         /* primary edict index (or ENTNULL) */
    int32_t  ent2;        /* secondary edict index (trace passent / owner) */
    int32_t  i0, i1, i2, i3;
    float    f0, f1, f2;
    q2x_vec3 v0, v1, v2, v3;   /* start/mins/maxs/end or origin/p1/p2 */
    char     s0[Q2X_G32_STRMAX];
} q2x_g32_engcall_t;

/* trace_t public result (vanilla layout fields the game reads). */
typedef struct {
    int32_t  allsolid, startsolid;
    float    fraction;
    q2x_vec3 endpos;
    /* plane */
    q2x_vec3 plane_normal;
    float    plane_dist;
    int32_t  plane_type, plane_signbits;
    /* surface */
    int32_t  surf_known;          /* 1 if a surface was hit */
    char     surf_name[16];
    int32_t  surf_flags, surf_value;
    int32_t  contents;
    int32_t  ent;                 /* edict index hit (or ENTNULL) */
} q2x_g32_trace_t;

typedef struct {
    pmove_state_old_t s;
    usercmd_t cmd;
    int32_t snapinitial;
    int32_t numtouch;
    int32_t touchents[MAXTOUCH];
    q2x_vec3 viewangles;
    float viewheight;
    q2x_vec3 mins, maxs;
    int32_t groundentity;
    int32_t watertype;
    int32_t waterlevel;
} q2x_g32_pmove_old_t;

/* engine -> helper writeback for the link-owned public edict fields that
 * gi.linkentity computes on the PROXY edict (incl. the PACKED solid the client
 * uses for prediction).  Returned with LINKENTITY; the helper copies it into its
 * real edict so the next snapshot carries the engine-computed values, not stale
 * zeros.  clusternums sized to MAX_ENT_CLUSTERS (16); asserted in the .c files. */
#define Q2X_G32_MAX_CLUSTERS 16
typedef struct {
    int32_t  s_solid;      /* engine-packed entity_state_t.solid (PACKED_BSP for bmodels) */
    int32_t  linkcount;
    int32_t  areanum, areanum2;
    int32_t  num_clusters, headnode;
    int32_t  clusternums[Q2X_G32_MAX_CLUSTERS];
    q2x_vec3 s_old_origin;
    q2x_vec3 absmin, absmax, size;
} q2x_g32_linkret_t;

typedef struct {
    int32_t          iret;        /* index / bool / contents / argc */
    q2x_g32_trace_t  trace;       /* valid for TRACE */
    q2x_g32_cvarval_t cvar;       /* valid for CVAR* */
    q2x_g32_linkret_t link;       /* valid for LINKENTITY */
    char             s0[Q2X_G32_STRMAX];   /* argv/args result */
    /* BoxEdicts result list */
    int32_t          count;
    int32_t          ents[64];
} q2x_g32_engret_t;
#pragma pack(pop)

/* =====================================================================
 * BRIDGE EDICT CONTRACT (GAME_API_VERSION_OLD == 3)
 * The in-process Q2 API shares the edict array; across the process boundary we
 * reconstruct it with explicit per-field ownership. Keep code matching this:
 *
 *  GAME/helper-authoritative  -> sent helper->engine every call (q2x_g32_edict_pub_t,
 *    applied by g32_apply_pub): s (entity_state), inuse, svflags, solid, clipmask,
 *    mins, maxs, owner(as index), and the old client prefix ps/ping/clientNum.
 *
 *  ENGINE-authoritative/local -> NEVER overwritten by the helper snapshot; computed
 *    by gi.linkentity on the PROXY edict: area.next/prev, absmin, absmax, size,
 *    num_clusters, clusternums[], headnode, areanum, areanum2, linkcount,
 *    sv.entities[].solid32, proxy stride.
 *
 *  ENGINE->HELPER immediate writeback after a mutating import (so the helper's game
 *    logic + the next snapshot see engine-computed values, not stale zeros):
 *      setmodel   -> s.modelindex (+ bmodel mins/maxs for "*N")
 *      linkentity <- origin/mins/maxs/solid/svflags/inuse/clipmask/owner before
 *                    the proxy link, so same-frame traces don't collide with
 *                    freshly fired owner-owned projectiles
 *      linkentity -> s.solid (PACKED_BSP!), s.old_origin, absmin, absmax, size, areanum, areanum2,
 *                    num_clusters, clusternums[], headnode, linkcount  (q2x_g32_linkret_t)
 *      NOTE s.solid is the field the CLIENT uses for vertical-mover prediction;
 *      missing it makes plats unrideable client-side even when the server carries.
 *
 *  HELPER-local only (never bridged): the private tails of edict_t / gclient_t
 *    (groundentity, teamchain, teammaster, movetype, velocity, ...), TagMalloc
 *    memory, cached cvar pointers, Pmove callbacks. entity_state_extension_t `x`
 *    is NOT bridged (old/non-extended helper); add a separate path + proto bump for
 *    extended mods.
 * ===================================================================== */

/* ---- public-edict snapshot (helper -> engine) ----
 * NOTE: this part of the protocol uses the engine types entity_state_t /
 * player_state_old_t / MAX_ENT_CLUSTERS, so this header must be included AFTER
 * shared/shared.h + shared/game.h (both the helper and the engine do that).
 * Those structs are pointer-free and identical on the 32-bit and 64-bit sides
 * (the protocol extensions live in the separate entity_state_extension_t / new
 * client structs, NOT inside entity_state_t or player_state_old_t), so they
 * cross the bitness boundary by value safely.
 *
 * Every record carries its source edict index. Most game calls publish the full
 * range; ClientThink publishes only records whose public state changed since the
 * previous return. This is required because a pickup can mutate both the player
 * and an unrelated item edict without calling linkentity/unlinkentity. */
#pragma pack(push, 1)
typedef struct {
    int32_t            ent_index;
    int32_t            inuse;
    int32_t            svflags;
    int32_t            solid;
    int32_t            clipmask;
    int32_t            linkcount;
    int32_t            owner_index;
    int32_t            areanum, areanum2;
    int32_t            num_clusters, headnode;
    int32_t            clusternums[MAX_ENT_CLUSTERS];
    q2x_vec3           mins, maxs, absmin, absmax, size;
    entity_state_t     s;
    int32_t            has_client;
    int32_t            ping, clientNum;
    player_state_old_t ps;        /* valid only when has_client */
} q2x_g32_edict_pub_t;
#pragma pack(pop)

#endif /* Q2X_GAME32_BRIDGE_PROTO_H */
