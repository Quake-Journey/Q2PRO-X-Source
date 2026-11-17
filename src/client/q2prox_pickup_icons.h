/*
Q2PRO-X 2026-05-02 — client-side pickup identity icon override (per
@Bi_oKey beta review).  See `doc/archive/specifications/tz_2026-05-02_biokey_clientside_
pickup_icons_ru.md` for design.

Implements three things at HUD render time:
  1. Health subtype identification (Stimpack / Health +10 / +25 / Mega
     Health) — derived from server text, server icon, recent pickup
     sound, or STAT_HEALTH delta — and override of `STAT_PICKUP_ICON`
     and `STAT_PICKUP_STRING`.
  2. Armor shard icon override (`i_jacketarmor` -> `i_armorshard`)
     when pickup text says "Armor Shard".
  3. Selected hand grenades override (`a_grenades` ->`w_grenades`) for
     `STAT_SELECTED_ICON` only — ammo HUD remains untouched.

All overrides are pure render decoration: `cl.frame.ps.stats[]` and
`cl.configstrings[]` are never mutated, demo/MVD writers see exactly
what the server sent. */

#pragma once

#include "shared/shared.h"

void Q2PROX_PickupIcons_Init(void);
void Q2PROX_PickupIcons_RegisterMedia(void);
void Q2PROX_PickupIcons_Reset(void);

/* Called from `parse.c::case svc_sound` so the pickup-sound ring buffer
 * gets every server-emitted sound, regardless of whether playback was
 * suppressed by ghost / predict layers.  We only care about the server
 * event itself, not whether the SFX actually played out the speakers. */
void Q2PROX_PickupIcons_NoteSound(int sound_index, int entity, int channel);

/* Called from `screen.c::SCR_ExecuteLayoutString` when handling
 *   pic <stat>
 * Returns the imageindex handle to render.  Returns `fallback_pic`
 * unchanged for stats we don't intend to override. */
qhandle_t Q2PROX_PickupIcons_OverrideStatPic(int stat_id,
                                             int image_index,
                                             const char *image_name,
                                             qhandle_t fallback_pic);

/* Called from `screen.c::SCR_ExecuteLayoutString` when handling
 *   stat_string <stat> / stat_string2 / stat_cstring* / etc.
 * Returns the text to render.  Returns `fallback_text` unchanged for
 * stats we don't intend to override.  Pointer is to a static buffer
 * inside the helper — do not free, do not modify. */
const char *Q2PROX_PickupIcons_OverrideStatString(int stat_id,
                                                  int string_index,
                                                  const char *fallback_text);
