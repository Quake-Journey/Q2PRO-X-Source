/*
 * opentdm_team_hud.h — Q2PRO-X passive OpenTDM Team HUD
 *
 * Strictly client-side, strictly passive: the HUD consumes only state
 * that OpenTDM already publishes to us through ordinary Q2 channels
 * (entity_state_t, playerstate stats, configstrings, clientinfo skin
 * classification). It MUST NOT auto-issue commands or send hidden
 * stuffcmds. In addition to state replicated by the mod, it may also
 * consume already-visible same-team chat lines (`say_team`) that arrived
 * over normal PRINT_CHAT delivery — strictly as a local HUD convenience,
 * without suppressing or altering the original console/chat output.
 *
 * Feature gate — the HUD draws only when ALL of these are true:
 *   - cl_opentdm_team_hud != 0
 *   - client is connected and actively in-game
 *   - current mod is OpenTDM (cl.gamedir == "opentdm")
 *   - local player is on TEAM_A or TEAM_B (not spectator)
 *
 * Interaction model mirrors the LAGHAX HUD (see laghax.h): draggable,
 * global saved X/Y, optional pillarbox workspace, own alpha independent
 * of scr_alpha, OLED UI-protection compatible, Enter/Escape exits edit
 * mode. Same helper-API shape so screen.c / keys.c / input.c / windows
 * can route events with one additional branch per site.
 */

#pragma once

#include "client.h"

/* ── Lifecycle ────────────────────────────────────────────────────── */

void OTH_Init(void);          /* register cvars + command (called once) */
void OTH_FrameUpdate(void);   /* per-render-frame passive capture       */
void OTH_ObserveChatLine(const char *line);  /* passive say_team cache    */

/* ── Activation gate ─────────────────────────────────────────────── */

/* True only when all activation conditions are met. All other entry
 * points degrade gracefully (return false / do nothing) when this is
 * false, so callers don't need to pre-check the gate in hot paths. */
bool OTH_IsActive(void);
float OTH_GetScale(void);

/* ── Shared OpenTDM roster primitives ─────────────────────────────── */

/* This module is the ONE owner of OpenTDM's configstring / stat index
 * knowledge in Q2PRO-X.  Other subsystems (Ping adaptation) consume the
 * runtime roster through these exports instead of keeping a second copy of
 * the magic indices, which would silently drift.
 *
 * All three are independent of `cl_opentdm_team_hud`: they answer what the
 * server is publishing, not whether the HUD wants to draw. */

/* Conservative runtime OpenTDM detection: literal gamedir fast path plus
 * OpenTDM's own authoritative stat->configstring coupling.  Never inspects
 * server hostname text. */
bool OTH_IsOpenTDMRuntime(void);

/* Team label for a client slot, decoded from `CS_TDM_SPECTATOR_STRINGS+slot`
 * ("name (team)" for a team player, bare "name" for a spectator).  Returns
 * false for a spectator, an unknown slot or an unparsable string. */
bool OTH_GetTeamLabelForSlot(int slot, char *out, size_t out_size);

/* Authoritative published name, independent of per-viewer player skins.
 * Preserves nickname parentheses; removes only a known current team suffix. */
bool OTH_GetPlayerNameForSlot(int slot, char *out, size_t out_size);

/* The local client slot, and whether the local client is currently in a
 * spectator / chase context. */
int  OTH_LocalSlot(void);
bool OTH_LocalIsSpectatorContext(void);

/* ── HUD draw ─────────────────────────────────────────────────────── */

/* Called from the screen.c draw pipeline with HUD-logical pixel extents
 * of the currently active 2D workspace (same contract as SCR_DrawLaghax). */
void OTH_Draw(int hud_w, int hud_h, qhandle_t font_pic);

/* ── Position / edit mode (LH_-style public API) ──────────────────── */

bool OTH_GetHudPosition(int *x, int *y);
void OTH_SetHudPosition(int x, int y);
void OTH_ResetHudPosition(void);

bool OTH_IsHudWorkspaceFull(void);

bool OTH_HudEditActive(void);
void OTH_HudEditToggle(void);

bool OTH_HudKeyEvent(int key, bool down);
void OTH_HudMouseEvent(int mx, int my);
bool OTH_HudHandleClick(void);

bool OTH_HudContainsWindowPoint(int mx, int my);

void OTH_SetHudDrawRect(int win_x, int win_y, int win_w, int win_h);
void OTH_SetHudSettingsButtonRect(int win_x, int win_y, int win_w, int win_h);
