/*
Copyright (C) 2003-2006 Andrey Nazarov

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

#pragma once

#include "common/cmd.h"
#include "common/net/net.h"
#include "common/utils.h"
#include "common/print.h"
#include "common/q2prox_config_ownership.h"

#define CONCHAR_WIDTH  8
#define CONCHAR_HEIGHT 8

void CL_PreInit(void);

void SCR_DebugGraph(float value, int color);

#if USE_CLIENT

#include "refresh/crosshair.h"

/* Snapshot of the rendered camera, formatted like viewpos. */
bool CL_ScreenshotCoordinates(char *out, size_t size);

#define MAX_LOCAL_SERVERS   16
#define MAX_STATUS_PLAYERS  64

typedef struct {
    char name[MAX_CLIENT_NAME];
    int ping;
    int score;
} playerStatus_t;

typedef struct {
    char infostring[MAX_INFO_STRING];
    playerStatus_t players[MAX_STATUS_PLAYERS];
    int numPlayers;
} serverStatus_t;

typedef struct {
    char map[MAX_QPATH];
    char pov[MAX_CLIENT_NAME];
    bool mvd;

    /* Q2PRO-X demo index extensions — populated best-effort by
     * CL_GetDemoInfo(). Legacy callers that only want map/pov/mvd may
     * leave these fields untouched; they are initialised to empty
     * strings / zero by the parser on entry so the legacy codepath
     * keeps working unchanged.
     *
     *  mod       — gamedir string read from svc_serverdata / mvd_serverdata
     *              (empty if the demo was recorded on baseq2).
     *  players   — comma-joined list of non-empty player names harvested
     *              from the playerskins configstring range; truncated to
     *              the buffer if the list is unusually long.
     *  players_count — number of unique non-empty player names seen.
     */
    char mod[MAX_QPATH];
    char players[1024];
    int  players_count;

    /* Q2PRO-X demo index Patch-1 follow-up: honesty flag. Set true
     * by CL_GetDemoInfo when the file opened and at least the
     * initial message was read, but the metadata stream stopped
     * early / malformed before the full server/player picture was
     * collected. Legacy callers that only want the boolean
     * "readable?" answer can ignore this field — they still get
     * the `true` return, and whatever fields the parser managed to
     * fill are valid. */
    bool partial;

    /* Q2PRO-X 2026-04-28 demo metadata v2: aggregate browser keys.
     *
     *  maps          — comma-joined ordered unique map keys observed
     *                  across all serverdata/map segments.  For a
     *                  single-segment demo this is just `map`.
     *  mods          — comma-joined ordered unique mod/gamedir keys.
     *                  For a single-segment demo this is just `mod`
     *                  (or `baseq2` when no gamedir was set).
     *  pov_keys      — comma-joined ordered unique POV grouping/search
     *                  keys.  DM2: observed visual POVs (resolved via
     *                  STAT_CHASE for chase frames, recorder slot
     *                  otherwise).  MVD2: available/chaseable players
     *                  using the same criteria as MVD_GetPlayerList.
     *  segment_count — number of svc_serverdata / mvd_serverdata
     *                  segments detected.  1 for ordinary demos.
     *
     * Legacy primary fields (`map`, `mod`, `pov`) keep their meaning
     * for compact display.  The browser uses the aggregate fields for
     * search, chips, By Map / By POV / By Mod tree views and the
     * detail pane. */
    char maps[1024];
    char mods[512];
    char pov_keys[1024];
    int  map_count;
    int  mod_count;
    int  pov_key_count;
    int  segment_count;
} demoInfo_t;

typedef enum {
    ACT_MINIMIZED,
    ACT_RESTORED,
    ACT_ACTIVATED
} active_t;

bool CL_ProcessEvents(void);
bool CL_ShouldYieldMenuIdleSpin(void);
void CL_WglTrueHDRSurfaceRequestActiveRestart(void);
bool CL_WglTrueHDRSurfaceWantedNow(void);
void CL_WglTrueHDRSurfaceRestartConsumed(void);
#if USE_ICMP
void CL_ErrorEvent(const netadr_t *from);
#endif
void CL_Init(void);
bool CL_RunResolvedStartupAction(void);
void CL_Disconnect(error_type_t type);
void CL_Shutdown(void);
/*
 * May the game close?
 *
 * A map being built dies with the game - the helper lives in a job object
 * that closes with it - so `Com_Quit` asks here first. False means the
 * question is on screen and the answer will finish the quit.
 */
bool Q2PROX_MapGen_MayQuit(void);
unsigned CL_Frame(unsigned msec);
const char *CL_HostSpeedsDetail(void);   /* appended to the host_speeds line */
void Q2PROX_MarkDirty(void);
void Q2PROX_MarkDirtyScope(int flags);
void Q2PROX_MarkDirtyScopeBinds(int flags);
void Q2PROX_MarkBindingsDirty(void);

/* Q2PRO-X 1.52 mandatory legacy-config migration seam.  The full interface
 * lives in inc/client/q2prox_legacy_migration.h; these are the hooks
 * the shared cvar layer needs, so they are declared where cvar.c can see
 * them and stubbed out for dedicated builds below. */
void Q2PROX_Migration_NoteCvarSet(const char *name, const char *value);
void Q2PROX_Migration_StampScope(cvar_t *var);
/* Set by the shared loader around each ordinary config file. */
void Q2PROX_Migration_SetPhase(q2px_mig_phase_t phase);
/* Per-target migration pass after a post-startup managed target load. */
void Q2PROX_LegacyMigration_AfterTargetLoad(void);
/* Narrow byte-preserving cleanup before a LOCAL managed target executes. */
q2px_cfg_txn_result_t Q2PROX_LegacyMigration_RepairWrongScopeLocal(
    const char *rel_path, bool base_path, int *out_candidate_removed);
/* Begin one physical target load; resolve the bind layers when it ends. */
void Q2PROX_Migration_BeginTargetLoad(void);
void Q2PROX_Migration_ResolveBinds(void);
bool Q2PROX_Migration_BindEditShouldPersist(void);
/* CVAR_Q2PROXCFG_GLOBAL / CVAR_Q2PROXCFG_LOCAL / 0 for a name that has no
 * cvar_t yet — used by the load-scope gate on the unknown-cvar path. */
int  Q2PROX_Migration_ScopeFlagForName(const char *name, bool archived);
/* Rotate a managed target's accepted multi-generation backup ladder. */
void Q2PROX_CfgRotateBackups(const char *rel_path, bool base_path);
void Q2PROX_EnsureBindingsConfig(void);

/* Q2PRO-X 1.5 mod-config presets.  The full interface lives in
 * inc/client/q2prox_modcfg.h; these are the hooks the shared command and
 * cvar layers need, so they are declared where cmd.c / cvar.c can see them
 * and stubbed out for dedicated builds below. */
struct cmdbuf_s;
bool Q2PROX_ModCfg_FilterCommand(struct cmdbuf_s *buf);
struct cmdbuf_s *Q2PROX_ModCfg_ExecTargetBuffer(void);
void Q2PROX_ModCfg_NoteCvarWrite(const char *name, const char *old_value,
                                 const char *new_value);
void Q2PROX_ModCfg_NoteBindWrite(int keynum, const char *old_binding,
                                 const char *new_binding);
void Q2PROX_ModCfg_NoteAliasWrite(const char *name, const char *old_body);
bool Q2PROX_ModCfg_CvarWriteValue(const char *name, const char **out_value);
bool Q2PROX_ModCfg_BindWriteValue(int keynum, const char **out_binding);
void Q2PROX_ModCfg_BeforeTargetChange(const char *gamedir);
void Q2PROX_ModCfg_TargetChanged(const char *gamedir, bool demo_driven);
void Q2PROX_ModCfg_StartupActivate(void);
void Q2PROX_ModCfg_Frame(void);
/* Atomic explicit snapshot of the effective current settings into the active
 * mod.  Used only by the Q2PRO-X-owned saved-settings column. */
bool Q2PROX_WriteModCfgSnapshot(const char *rel_path);

/* Network God observation invalidation.  Accepted LOCAL changes are noted
 * after the cvar layer has applied them; the Network God owner filters an
 * exact critical allowlist and coalesces a whole cfg into one clean restart.
 * Stufftext/RCON origins are deliberately not local. */
void CL_NetworkGod_OnLocalNetworkChange(const char *name, from_t from);
bool CL_RendererCvarAllowed(const char *name, int integer, float value, from_t from);
/* Q2PRO-X 1.6 Final HF1: "Servers cannot control sound" (s_server_control_lock).
 * True when an assignment with authority `from` comes from a game server or
 * RCON (directly or through text the server stored) and would change how
 * sound is produced while the lock is on; the lock itself is always refused
 * from those origins.  `flags` are the cvar's flags, 0 if not registered. */
bool CL_SoundCvarRejects(const char *name, int flags, from_t from);

/* WglHdrTransition is the single owner of native-WGL HDR surface changes.
 * The cvar layer supplies accepted desired-state changes; client/video,
 * Win32 and refresh adapters meet through this small interface. */
void CL_WglHdrTransition_Init(void);
void CL_WglHdrTransition_Shutdown(void);
void CL_WglHdrTransition_CaptureOutputBaseline(void);
void CL_WglHdrTransition_OnCvarChange(const char *name,
                                      const char *old_value,
                                      const char *new_value, from_t from);
bool CL_WglHdrTransition_RunFrame(void);
bool CL_WglHdrTransition_SurfaceWantedNow(void);
/* A map session starts before its first precache and survives ordinary map
 * changes.  This lets native WGL select FP16 before map shaders are warmed and
 * prevents connected/loading states from being mistaken for a return to the
 * no-map menu. */
bool CL_WglHdrTransition_MapLoadBegin(void);
void CL_WglHdrTransition_MapSessionEnd(void);
void CL_WglHdrTransition_RendererRetired(void);
void CL_WglHdrTransition_RendererRecreated(void);
bool CL_WglHdrTransition_ForceFp16Failure(void);
bool CL_WglHdrTransition_NeedsFirstPresentProof(void);
bool CL_WglHdrTransition_NeedsSentinelProof(void);
void CL_WglHdrTransition_OnSentinelProof(bool gl_state_ok, bool sentinel_ok,
                                         uint32_t checksum);
bool CL_WglHdrTransition_ApproveFirstPresent(bool gl_state_ok, bool content_ok,
                                             uint32_t checksum,
                                             uint32_t coverage_ppm,
                                             int width, int height);
void CL_WglHdrTransition_OnFirstPresent(bool presented,
                                        unsigned long native_error,
                                        bool gl_state_ok, bool content_ok,
                                        uint32_t checksum,
                                        uint32_t coverage_ppm,
                                        int width, int height);
void CL_WglHdrTransition_PrintInfo(void);

/* Q2PRO-X demo visual storage target. See demo.c for hook sites. */
bool Q2PROX_DemoVisualActive(void);
void CL_ResetDemoTimers(int mvd_frame);
void Q2PROX_DemoVisualEnter(void);
void Q2PROX_DemoVisualApply(void);
void Q2PROX_DemoVisualLeave(void);

/* Q2PRO-X cfg recovery.  If `rel_path` is missing / empty / fails
 * the Q2PRO-X cfg validation, restores the newest valid backup
 * from the `.bak / .bak.2..5` ladder to the target.  No-op if the
 * target already passes validation or if no valid backup exists.
 * Logs one warning on successful restore.  Must be called BEFORE
 * `Com_AddConfigFile()` loads the target. */
void Q2PROX_RestoreTargetFromBackupIfNeeded(const char *rel_path, bool base_flag);
/* Reset live CVAR_Q2PROXCFG_LOCAL cvars + local binds to defaults during a game
 * switch, before the per-target local cfg loads (so a mod with no local cfg does
 * not inherit the previous target's LOCAL values). GLOBAL state untouched. */
void Q2PROX_ResetLocalForGameSwitch(void);
/* Clear global/local Q2PRO-X dirty flags after a Q2PRO-X config load, so
 * startup or game-switch loads cannot arm autosave with just-loaded values. */
void Q2PROX_ClearDirtyAfterConfigLoad(void);
void CL_RestartFilesystem(bool total);
void CL_Activate(active_t active);
void CL_UpdateUserinfo(cvar_t *var, from_t from);
void CL_SendStatusRequest(const netadr_t *address);
bool CL_GetDemoInfo(const char *path, demoInfo_t *info);
bool CL_CheatsOK(void);
void CL_SetSky(void);

// Q2PRO-X Russian display-localization baseline. Returns true when the
// effective state is "Russian display ON", based on cl_console_utf8_ru
// (-1 auto / 0 force-off / 1 force-on) and Sys_IsUILocaleRussian().
// Used by the console UTF-8 display path and the menu status_ru path.
bool CL_RussianDisplayEnabled(void);
// Q2PRO-X 2026-04-26: menu-only language override.
//  -1 (default) inherits CL_RussianDisplayEnabled();
//   0 forces English menu;
//   1 forces Russian menu.
// Affects menu titles / labels / value labels / status / keybind
// capture prompts only. Does not change console input or command parsing.
bool CL_MenuRussianDisplayEnabled(void);

#if USE_CURL
int HTTP_FetchFile(const char *url, void **data);
#define HTTP_FreeFile(data) free(data)
#endif

bool CL_ForwardToServer(void);
// adds the current command line as a clc_stringcmd to the client message.
// things like godmode, noclip, etc, are commands directed to the server,
// so when they are typed in at the console, they will need to be forwarded.

void Con_Init(void);
void Con_SetColor(color_index_t color);
void Con_SetServerPrint(bool active);
void Con_SetChatMessageId(uint64_t id);
int  Con_GetVisibleChatIds(uint64_t *out, int capacity, int *omitted);
bool Con_TranslatorAllowed(void);
void Con_MouseEvent(int x, int y);
bool Con_CategoriesKeyEvent(int key, bool down);
bool Con_InteractionKey(int key, bool down);
int  Con_GetLineWidth(void);
void Con_SkipNotify(bool skip);
void Con_Print(const char *text);
void Con_PrintTagged(const char *text, const print_metadata_t *metadata);
void Con_Printf(const char *fmt, ...) q_printf(1, 2);
void Con_Close(bool force);

void SCR_RegisterDrawCmd(void); // must be called before FS_AddConfigFiles
void SCR_BeginLoadingPlaque(void);
void SCR_EndLoadingPlaque(void);

void SCR_ModeChanged(void);
void SCR_UpdateScreen(void);

// Q2PRO-X: presentation (content) rect for aspect-preserving desktop fullscreen.
// When `active` is true, the rendered game image (3D + HUD + UI + overlays) is
// centered inside an aspect-fitted sub-rect of the window with black bars in
// the unused area. When `active` is false, content == full window.
typedef struct {
    int  x, y;            // top-left of content rect (physical pixels)
    int  width, height;   // content rect size (physical pixels)
    int  aspect_w;        // requested mode width (used to compute aspect)
    int  aspect_h;        // requested mode height
    bool active;          // true when content < window in either axis
} scr_present_t;
extern scr_present_t scr_present;

typedef struct {
    qhandle_t pic;
    int width, height, x, y, style;
    uint32_t color;
    float hud_scale;
    float design_scale;
    crosshair_design_t design;
} crosshair_sample_t;
void SCR_GetMenuCrosshair(crosshair_sample_t *sample);
void SCR_GetCrosshairSample(bool zoom, crosshair_sample_t *sample);
void CH_InitDesigns(void);
void CH_InitTargets(void);
void CH_ShutdownTargets(void);
bool CH_TargetEnabled(bool zoom);
float CH_MaxTargetShake(bool zoom);
void CH_BeginTarget(bool zoom, const crosshair_sample_t *sample, int center_x, int center_y);
bool CH_DesignEnabled(bool zoom);
void CH_SetDesignSample(bool zoom, float scale, crosshair_sample_t *sample);
void CH_DrawDesign(const crosshair_sample_t *sample, int x, int y, float scale);

// Map a raw window-pixel coordinate to a content-local pixel coordinate.
// Coordinates outside the content rect are clamped to the nearest edge.
// Returns true if the original coordinate was inside the content rect.
bool SCR_WindowToContent(int wx, int wy, int *cx, int *cy);

// Current HUD scale (1/N for integer N). Used by overlays that need to
// translate raw window-pixel mouse deltas into HUD-logical pixel deltas,
// e.g. the laghax HUD edit mode drag path.
float SCR_GetHudScale(void);

#define U32_BLACK   MakeColor(  0,   0,   0, 255)
#define U32_RED     MakeColor(255,   0,   0, 255)
#define U32_GREEN   MakeColor(  0, 255,   0, 255)
#define U32_YELLOW  MakeColor(255, 255,   0, 255)
#define U32_BLUE    MakeColor(  0,   0, 255, 255)
#define U32_CYAN    MakeColor(  0, 255, 255, 255)
#define U32_MAGENTA MakeColor(255,   0, 255, 255)
#define U32_WHITE   MakeColor(255, 255, 255, 255)

#define UI_LEFT             BIT(0)
#define UI_RIGHT            BIT(1)
#define UI_CENTER           (UI_LEFT | UI_RIGHT)
#define UI_BOTTOM           BIT(2)
#define UI_TOP              BIT(3)
#define UI_MIDDLE           (UI_BOTTOM | UI_TOP)
#define UI_DROPSHADOW       BIT(4)
#define UI_ALTCOLOR         BIT(5)
#define UI_IGNORECOLOR      BIT(6)
#define UI_XORCOLOR         BIT(7)
#define UI_AUTOWRAP         BIT(8)
#define UI_MULTILINE        BIT(9)
#define UI_DRAWCURSOR       BIT(10)
#define UI_CONSOLE_BOLD     BIT(11)

extern const uint32_t   colorTable[8];

bool SCR_ParseColor(const char *s, color_t *color);

float V_CalcFov(float fov_x, float width, float height);

#else // USE_CLIENT

#define CL_Init()                       (void)0
#define CL_RunResolvedStartupAction()   false
#define CL_Disconnect(type)             (void)0
#define CL_Shutdown()                   (void)0
#define Q2PROX_MapGen_MayQuit()         true
#define CL_UpdateUserinfo(var, from)    (void)0
#define CL_ErrorEvent(from)             (void)0
#define Q2PROX_MarkDirty()              (void)0
#define Q2PROX_MarkDirtyScope(flags)    (void)0
#define Q2PROX_MarkDirtyScopeBinds(flags)   (void)0
#define Q2PROX_MarkBindingsDirty()          (void)0
#define Q2PROX_Migration_NoteCvarSet(name, value)   (void)0
#define Q2PROX_Migration_StampScope(var)            (void)0
#define Q2PROX_Migration_ScopeFlagForName(name, a)  0
#define Q2PROX_CfgRotateBackups(path, base)         (void)0
#define Q2PROX_EnsureBindingsConfig()               (void)0
#define Q2PROX_Migration_SetPhase(phase)            (void)0
#define Q2PROX_LegacyMigration_AfterTargetLoad()    (void)0
#define Q2PROX_LegacyMigration_RepairWrongScopeLocal(p, b, n) \
                                                    Q2PX_CFG_TXN_OK
#define Q2PROX_Migration_BeginTargetLoad()          (void)0
#define Q2PROX_Migration_ResolveBinds()             (void)0
#define Q2PROX_Migration_BindEditShouldPersist()    false
#define Q2PROX_ModCfg_FilterCommand(buf)            false
#define Q2PROX_ModCfg_ExecTargetBuffer()            (&cmd_buffer)
#define Q2PROX_ModCfg_NoteCvarWrite(n, o, v)        (void)0
#define Q2PROX_ModCfg_NoteBindWrite(k, o, n)        (void)0
#define Q2PROX_ModCfg_NoteAliasWrite(name, body)    (void)0
#define Q2PROX_ModCfg_CvarWriteValue(name, out)     false
#define Q2PROX_ModCfg_BindWriteValue(key, out)      false
#define Q2PROX_ModCfg_BeforeTargetChange(dir)       (void)0
#define Q2PROX_ModCfg_TargetChanged(dir, demo)      (void)0
#define Q2PROX_ModCfg_StartupActivate()             (void)0
#define Q2PROX_ModCfg_Frame()                       (void)0
#define Q2PROX_WriteModCfgSnapshot(path)            false
#define CL_NetworkGod_OnLocalNetworkChange(n, f)    (void)0
#define CL_RendererCvarAllowed(n, i, v, f)         true
#define CL_SoundCvarRejects(n, fl, f)               false
#define CL_WglHdrTransition_OnCvarChange(n, o, v, f) (void)0
#define Q2PROX_DemoVisualActive()       (bool)0
#define Q2PROX_RestoreTargetFromBackupIfNeeded(p, b)  (void)0
#define Q2PROX_ResetLocalForGameSwitch()  (void)0
#define Q2PROX_ClearDirtyAfterConfigLoad()  (void)0
#define Q2PROX_DemoVisualEnter()        (void)0
#define Q2PROX_DemoVisualApply()        (void)0
#define Q2PROX_DemoVisualLeave()        (void)0
#define CL_RestartFilesystem(total)     FS_Restart(total)
#define CL_ForwardToServer()            false
#define CL_CheatsOK()                   (bool)Cvar_VariableInteger("cheats")

#define Con_Init()                      (void)0
#define Con_SetColor(color)             (void)0
#define Con_SkipNotify(skip)            (void)0
#define Con_Print(text)                 (void)0
#define Con_PrintTagged(text, metadata) ((void)(text), (void)(metadata))

#define SCR_RegisterDrawCmd()           (void)0
#define SCR_BeginLoadingPlaque()        (void)0
#define SCR_EndLoadingPlaque()          (void)0

#endif // !USE_CLIENT

#if USE_CLIENT && USE_AVCODEC
int SCR_CheckForCinematic(const char *name);
void SCR_Cinematic_g(genctx_t *ctx);
#else
#define SCR_CheckForCinematic(name)     Q_ERR(ENOSYS)
#define SCR_Cinematic_g(ctx)            (void)0
#endif

#if USE_REF && USE_DEBUG
void R_ClearDebugLines(void);
void R_AddDebugLine(const vec3_t start, const vec3_t end, uint32_t color, uint32_t time, qboolean depth_test);
void R_AddDebugPoint(const vec3_t point, float size, uint32_t color, uint32_t time, qboolean depth_test);
void R_AddDebugAxis(const vec3_t origin, const vec3_t angles, float size, uint32_t time, qboolean depth_test);
void R_AddDebugBounds(const vec3_t mins, const vec3_t maxs, uint32_t color, uint32_t time, qboolean depth_test);
void R_AddDebugSphere(const vec3_t origin, float radius, uint32_t color, uint32_t time, qboolean depth_test);
void R_AddDebugCircle(const vec3_t origin, float radius, uint32_t color, uint32_t time, qboolean depth_test);
void R_AddDebugCylinder(const vec3_t origin, float half_height, float radius, uint32_t color, uint32_t time,
                        qboolean depth_test);
void R_DrawArrowCap(const vec3_t apex, const vec3_t dir, float size,
                    uint32_t color, uint32_t time, qboolean depth_test);
void R_AddDebugArrow(const vec3_t start, const vec3_t end, float size, uint32_t line_color,
                     uint32_t arrow_color, uint32_t time, qboolean depth_test);
void R_AddDebugCurveArrow(const vec3_t start, const vec3_t ctrl, const vec3_t end, float size,
                          uint32_t line_color, uint32_t arrow_color, uint32_t time, qboolean depth_test);
void R_AddDebugText(const vec3_t origin, const vec3_t angles, const char *text,
                    float size, uint32_t color, uint32_t time, qboolean depth_test);
#else
#define R_ClearDebugLines() (void)0
#endif
