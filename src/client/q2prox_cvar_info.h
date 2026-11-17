/*
 * Q2PRO-X Console Inline Cvar Info.
 *
 * When a user types a Q2PRO-X cvar name with no arguments, the common
 * cvar dispatcher (`Cvar_Command` in `src/common/cvar.c`) first prints
 * the standard `"name" is "value"` line, then calls into this module
 * to append a colourised description and a colourised allowed-values
 * list — each in its own distinct console colour.
 *
 * The lookup is a linear scan over a static registry that only covers
 * Q2PRO-X cvars. Anything unknown here receives no extra output, so
 * vanilla Q2PRO cvars and any cvar without a registered description
 * behave exactly like before.
 *
 * This module is client-only and is therefore compiled only when
 * USE_CLIENT is true.
 */

#ifndef CLIENT_Q2PROX_CVAR_INFO_H
#define CLIENT_Q2PROX_CVAR_INFO_H

#include "shared/shared.h"

typedef enum {
    Q2PROX_CVAR_Q2PRO,          /* client-side Q2PRO base (client.asciidoc only) */
    Q2PROX_CVAR_Q2PRO_SERVER,   /* server-side Q2PRO base (server.asciidoc only) */
    Q2PROX_CVAR_Q2PRO_BOTH,     /* documented in BOTH client.asciidoc and server.asciidoc */
    Q2PROX_CVAR_Q2PROX,         /* Q2PRO-X addition */
    Q2PROX_CVAR_RUNTIME,        /* live registration without source metadata */
} q2prox_cvar_source_t;

/* Q2PRO-X 2026-07-21: explicit Debug-tab classification by OWNER subsystem.
 * The cvar-browser `Debug / Отладка` view groups entries by this metadata,
 * never by fragile substring guesses. Only genuine diagnostics / overlays /
 * traces / logging / fixtures / benchmarks / internal-state visualizers carry
 * a non-NONE group; a normal "show score / details / legend" preference does
 * NOT. Q2PROX_DBG_NONE is 0 so the many existing 6-field positional
 * initializers default to "not a debug control" with no table churn. */
typedef enum {
    Q2PROX_DBG_NONE = 0,        /* not a debug/diagnostic control */
    Q2PROX_DBG_AVFX,            /* AVFX diagnostics / overlays */
    Q2PROX_DBG_RENDERER,        /* renderer / shaders / HDR */
    Q2PROX_DBG_GAMEPLAY,        /* gameplay / prediction / physics */
    Q2PROX_DBG_NETWORK,         /* network / client */
    Q2PROX_DBG_AUDIO,           /* audio / voice / music */
    Q2PROX_DBG_UI,              /* UI / browsers / demos */
    Q2PROX_DBG_SYSTEM,          /* server / filesystem / system */
    Q2PROX_DBG_GROUP_COUNT
} q2prox_cvar_debug_group_t;

typedef struct {
    const char          *name;
    const char          *desc;       /* English — used by console inline info and browser En */
    const char          *values;     /* English enum/range hint */
    q2prox_cvar_source_t source;
    /* Q2PRO-X bilingual support (RU). Optional: NULL means the RU path
     * falls back to the English `desc` / `values` above, keeping the
     * feature regression-free for any entry that is not yet translated.
     *
     * Consumed by:
     *   - cvar browser (always has a language view selector)
     *   - console inline `/cvarname` info, when
     *     CL_RussianDisplayEnabled() is true (cl_console_utf8_ru tri-state
     *     — auto/off/on — see src/client/main.c). */
    const char          *desc_ru;
    const char          *values_ru;
    /* Q2PRO-X 2026-07-21: Debug-tab owner group. TRAILING field so existing
     * 6-field positional initializers zero-fill to Q2PROX_DBG_NONE. */
    q2prox_cvar_debug_group_t debug_group;
} q2prox_cvar_info_t;

/* EN/RU display names for the Debug-tab owner groups (used by the browser's
 * grouped Debug view headers). group is a q2prox_cvar_debug_group_t. */
const char *Q2PROX_CvarDebugGroupNameEN(int group);
const char *Q2PROX_CvarDebugGroupNameRU(int group);

/* Called from `Cvar_Command` after the standard value/default/latched
 * output but before the trailing newline. Prints a colourised suffix
 * if `name` matches a cvar in the registry, otherwise does nothing.
 * Safe to call with any cvar name, including NULL. */
void Q2PROX_CvarInfo_PrintSuffix(const char *name);

/* Q2PRO-X 2026-04-27 menu hint integration.
 *
 * The menu UI formats a "technical" hint segment (light-blue) below
 * the user-friendly localized hint.  These public helpers expose the
 * registry to the menu without duplicating the lookup or RU/EN
 * selection logic.
 *
 * Q2PROX_CvarInfo_Find returns the registry entry for `name` or
 * NULL if the cvar isn't documented.  Used directly when the caller
 * wants to compose a custom format.
 *
 * Q2PROX_CvarInfo_FormatMenuHint formats a single "name: values_or_desc"
 * line into `dst` for the menu hint renderer.  RU vs EN selection
 * follows the menu localization gate (caller passes `ru` from
 * CL_MenuRussianDisplayEnabled()).  Returns true if any text was
 * written.  When the cvar isn't in the registry, falls back to just
 * the cvar name (still useful as the canonical token). */
const q2prox_cvar_info_t *Q2PROX_CvarInfo_Find(const char *name);

/* Rows of cvars that installed content defines (the OpenTDM-X package
 * catalog), asked after the built-in tables; NULL removes the provider. */
void Q2PROX_CvarInfo_SetDynamicProvider(const q2prox_cvar_info_t *(*provider)(const char *name));
size_t Q2PROX_CvarInfo_MenuHintLength(const char *name, bool ru);
bool Q2PROX_CvarInfo_FormatMenuHint(const char *name, bool ru,
                                     char *dst, size_t dst_size);

/* Returned tables (Q2PRO base + Q2PRO-X) are defined in two companion
 * translation units so the descriptions can be maintained independently
 * without one large TU. Both tables are consulted by the dispatcher. */
extern const q2prox_cvar_info_t q2prox_cvar_info_q2pro[];
extern const int                q2prox_cvar_info_q2pro_count;

extern const q2prox_cvar_info_t q2prox_cvar_info_q2prox[];
extern const int                q2prox_cvar_info_q2prox_count;

#endif /* CLIENT_Q2PROX_CVAR_INFO_H */
