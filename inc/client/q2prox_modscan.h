/*
 * Q2PRO-X 2026-06-22 — mod discovery scanner + cache (public API).
 *
 * Scans first-level mod folders under the install roots for a Quake II game DLL
 * (native 64-bit gamex86_64.dll preferred, legacy 32-bit gamex86.dll = bridge),
 * mirroring the SV game-DLL loader order, and caches the result under
 * baseq2/q2pro-x/ so repeated startups don't re-probe every DLL.
 *
 * Used by the guided "Mods..." menu (src/client/ui/mods.c).
 */
#ifndef Q2PROX_MODSCAN_H
#define Q2PROX_MODSCAN_H

#include <stdbool.h>

typedef enum {
    Q2X_MOD_NONE = 0,
    Q2X_MOD_NATIVE64,   /* gamex86_64.dll present (loaded directly) */
    Q2X_MOD_BRIDGE32,   /* only legacy 32-bit gamex86.dll (runs via the bridge) */
} q2x_modkind_t;

/* Menu-facing view of one discovered mod. */
typedef struct {
    char          folder[64];   /* gamedir folder name, e.g. "3ZB2" */
    q2x_modkind_t kind;
    char          display[96];  /* human label (folder name, or DLL metadata if any) */
    bool          is_base;      /* true for the synthetic "baseq2 (local)" row */
} q2x_mod_view_t;

void CL_ModScan_Init(void);          /* register cvar/commands, load cache, initial scan */
void CL_ModScan_Shutdown(void);
void CL_ModScan_Refresh(bool force); /* rescan now (respects cl_q2prox_modscan unless force) */

/* Menu API: index 0 is always "baseq2 (local)"; 1..N-1 are discovered mods. */
int  CL_ModScan_Count(void);
bool CL_ModScan_Get(int index, q2x_mod_view_t *out);

#endif /* Q2PROX_MODSCAN_H */
