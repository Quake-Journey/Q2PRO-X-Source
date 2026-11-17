/*
 * network_god_overlay.h — Q2PRO-X 1.5 Network God presentation seam.
 *
 * The interactive overlay, the Status Strip and the compact/detailed text HUD
 * are THREE PRESENTATION ADAPTERS over ONE immutable snapshot.  None of them
 * samples packets, recomputes health, infers a plan or looks up a network cvar
 * by string. The sole presentation state machine is the pure, bounded HUD
 * visibility latch: it consumes completed/problem facts from that snapshot
 * and never measures the network itself. This keeps the whole visual/status
 * matrix testable without live packet timing and keeps WGL and EGL identical
 * by construction.
 *
 * The public entry points are declared in network_god.h next to the rest of
 * the facade; this header is the internal seam the two presentation files
 * share.
 */

#ifndef Q2PROX_NETWORK_GOD_OVERLAY_H
#define Q2PROX_NETWORK_GOD_OVERLAY_H

#include "network_god_internal.h"

typedef enum {
    NG_TAB_SUMMARY = 0,
    NG_TAB_TIMELINE,
    NG_TAB_RECOMMENDATIONS,
    NG_TAB_MODULES,
    NG_TAB_LAB,
    NG_TAB_HELP,        /* static plain-language legend — a first-time reader
                         * must be able to decode every node, colour and term
                         * without leaving the overlay (PO, 2026-08-01) */
    NG_TAB_COUNT
} ng_tab_t;

/* Open the overlay on an exact tab.  Used when the player activates the HUD
 * status while the UI already owns input. */
void NG_Overlay_OpenTab(ng_tab_t tab);
void NG_Overlay_CloseWindow(void);

/* Player-language state names shared by the overlay and the TXT report.  The
 * machine names (ng_gov_state_name / ng_guard_verdict_name) stay in the JSON
 * report, the console dump and the harnesses. */
const char *NG_GovStateDisp(ng_gov_state_t st, bool ru);
const char *NG_GuardVerdictDisp(ng_guard_verdict_t v, bool ru);
const char *NG_ReasonDisp(const char *machine, bool ru,
                          char *buf, size_t size);
const char *NG_GuidMsgText(ng_guid_msg_t m, bool ru);

/* Print the presentation state `network_god_info` reports: the HUD's resolved
 * layout in BOTH coordinate spaces, the overlay's window and tab, and the seven
 * cycle nodes with their state, glyph and bounded progress.
 *
 * This exists so the HUD and overlay matrices can ASSERT semantics instead of
 * matching images, and so a layout defect is visible as a number rather than as
 * "it looked wrong".  It costs nothing until the command is typed: the values
 * are the ones the last draw already computed. */
void NG_Overlay_PrintState(void);

/* A map load, connection generation or local remeasurement begins a new HUD
 * visibility cycle immediately, even if the previous healthy cycle had been
 * automatically hidden. */
void NG_Overlay_HudReveal(void);

#endif /* Q2PROX_NETWORK_GOD_OVERLAY_H */
