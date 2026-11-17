/*
 * Q2PRO-X Patch-3b Round-2: exact `next frag` MVD director backend.
 *
 * Thin API surface consumed by the demo player overlay. The overlay
 * never parses demo internals or owns the frag timeline; it only
 * asks these four questions and acts on the answers.
 */

#pragma once

#include "shared/shared.h"

/* Called when a `.mvd2` playback session starts (the overlay's
 * `was_playing == false → true` transition). Triggers a full
 * pre-scan of the demo file on disk and builds the complete
 * frag timeline before the director runs its first tick. Path-
 * keyed: same-path reopen reuses the prior scan, different path
 * wipes + rescans. */
void MVD_NextFrag_OnDemoStart(const char *path);

/* `true` when the pre-scan produced at least one frag event.
 * The director uses this to decide whether `next frag` is
 * active or must render as "next frag (unavailable)". An
 * unavailable state is honest: the file couldn't be pre-scanned
 * or truly contains no frags (warmup-only recording, etc). */
bool MVD_NextFrag_Available(void);

int  MVD_NextFrag_EventCount(void);

/* The director's decision query. Given the user's `lead_sec`
 * preference, returns `true` + fills `out_raw` with the raw
 * name of the player that will commit the NEXT frag event
 * whose arrival window has been crossed by the current
 * playback time. Returns `false` when no such future event
 * exists yet in the timeline. Works correctly through seek
 * backward / demo restart — the query cursor is rebased to
 * the current `cl.servertime` every call. */
bool MVD_NextFrag_Query(float lead_sec, char *out_raw, size_t out_size,
                        int *out_event_ms);

/* Peek at the next scheduled POV switch without triggering it.
 * Returns the seconds-until-switch as a float (negative / zero
 * means "firing right now"), or a large positive sentinel
 * (FLT_MAX) when no more events remain. `out_target_raw` is
 * filled with the target player's raw name when a switch is
 * scheduled; empty string otherwise.
 *
 * Used by the overlay's countdown pill next to the director
 * button — shows `→ 5.6s Damiah` so the user can anticipate the
 * next POV change without watching the debug spam. */
float MVD_NextFrag_PeekNextSwitch(float lead_sec,
                                  char *out_target_raw,
                                  size_t out_size);

/* Full wipe. Called on demo end / mode leaving MVD /
 * playlist transition. Safe to call when already reset. */
void MVD_NextFrag_Reset(void);

/* One-shot unavailable-state console latch. Returns `true`
 * exactly once per demo session — the director uses it to
 * print a single concise line explaining why the mode isn't
 * switching POV on this demo. */
bool MVD_NextFrag_PopUnavailableWarning(void);
