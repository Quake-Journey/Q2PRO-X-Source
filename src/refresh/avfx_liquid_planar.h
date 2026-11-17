/*
Q2PRO-X 1.6 PCE-1 - shared LIQUID planar-reflection ENGINE (refresh side).

Receiver providers (rain puddle footprints, Contact blood sheets) hand their
receivers to one plan per consumer pass; the engine groups them by canonical
plane (avfx_liquid_planar_policy.h), captures the reflected planar scene of a
selected plane at most once per frame through the Mirror Surfaces capture
(R_AvfxMirrorSurfaces_CaptureLiquidPlane) and binds that capture for the
consumer's own material composition.  Disabled = no allocation, no capture, no
draw (the mirror capture target is kept alive only while a consumer wants it).
*/
#pragma once
#include "avfx_liquid_planar_policy.h"

typedef struct {
    unsigned frames;            /* frames with at least one plan             */
    unsigned groups;            /* canonical planes (last frame)             */
    unsigned selected;          /* planes within budget (last frame)         */
    unsigned captures;          /* planar captures issued (last frame)       */
    unsigned captures_total;    /* cumulative                                */
    unsigned reused;            /* capture reused for the same plane (last)  */
    unsigned receivers_planar;  /* receivers drawn with a planar base (last) */
    unsigned receivers_ssr_only;/* receivers drawn SSR-only (last)           */
    unsigned receivers_rejected;/* vertical / ineligible receivers (last)    */
    unsigned capture_failed;    /* capture refused by the mirror module      */
} avfx_liquid_planar_diag_t;

void R_AvfxLiquidPlanar_FrameBegin(void);
/* Plan a consumer pass: groups + selection.  Returns the plan; `groups` must
 * hold AVFX_LP_MAX_GROUPS entries. */
avfx_lp_plan_t R_AvfxLiquidPlanar_Plan(const avfx_lp_receiver_t *recv, int n,
                                       int quality, avfx_lp_group_t *groups);
/* Capture the reflected planar scene for one plane (at most once per frame per
 * plane; a repeated request for the plane that is still in the target is a
 * reuse).  Returns true when a valid capture is in the target. */
bool R_AvfxLiquidPlanar_Capture(const float normal[3], float dist,
                                const int *receiver_faces, int num_receiver_faces,
                                bool surface_objects, const avfx_lp_sample_bounds_t *sample_bounds);
/* Whether the target currently holds a valid capture for that plane. */
bool R_AvfxLiquidPlanar_CaptureValidFor(const float normal[3], float dist);
/* Bind the capture colour to `tmu` (returns false when nothing valid). */
bool R_AvfxLiquidPlanar_BindCapture(int tmu);
void R_AvfxLiquidPlanar_NoteReceivers(unsigned planar, unsigned ssr_only, unsigned rejected);
/* Rain puddle provider + consumer around the overlay pass: plans the puddle
 * footprints, consumes each selected plane once and publishes it through the
 * uniform block (u_avfx_liquid_planar / _plane) for the puddle material. */
void R_AvfxLiquidPlanar_RainBeginOverlays(void);
bool R_AvfxLiquidPlanar_RainNextOverlays(void);
bool R_AvfxLiquidPlanar_RainAcceptOverlay(const r_avfx_overlay_t *ov);
void R_AvfxLiquidPlanar_RainEndOverlays(void);
const avfx_liquid_planar_diag_t *R_AvfxLiquidPlanar_Diag(void);
void R_AvfxLiquidPlanar_PrintInfo(void);
/* Explicit one-frame cost command only; no fences during normal rendering. */
void R_AvfxLiquidPlanar_CostMark(const char *stage);
