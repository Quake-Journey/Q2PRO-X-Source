/*
 * Q2PRO-X 2026-06-22 — Win64 -> Win32 game-DLL bridge, engine-side interface.
 *
 * Implemented in src/windows/game32_bridge.c (Windows-only). Used by
 * src/server/game.c to fall back to a legacy 32-bit gamex86.dll through the
 * 32-bit helper process (q2pro-x-bridge32.exe) when no native 64-bit game DLL
 * exists. Plain fixed-width / char-buffer types only — no engine structs here.
 */
#ifndef Q2X_GAME32_BRIDGE_H
#define Q2X_GAME32_BRIDGE_H

#include <stdbool.h>

typedef struct {
    int  ok;                  /* 1 = helper loaded the DLL + resolved GetGameAPI */
    int  game_api_version;    /* ge->apiversion reported by the 32-bit DLL */
    int  edict_size32;        /* 32-bit ge->edict_size (0 until post-Init phases) */
    int  max_edicts32;        /* 32-bit ge->max_edicts (0 until post-Init phases) */
    char error[256];          /* failure reason when ok == 0 */
} sv_game32_handshake_t;

/* Phase 1: spawn the 32-bit helper for `dll_path`, perform the handshake, fill
 * *out, then tear the helper down (no persistent bridge yet). Returns true on a
 * successful handshake. `debug` enables verbose Com_Printf logging. Win64 only;
 * on other builds this is a stub returning false. */
bool SV_Game32Bridge_Probe(const char *dll_path, int timeout_ms, int debug,
                           sv_game32_handshake_t *out);

/* Phase 2: spawn the helper for `dll_path`, keep it alive, and return a proxy
 * game_export_t* whose entry points marshal to the 32-bit game over IPC.  The
 * engine-side import table (`engine_import`) is used to service nested gi.*
 * calls from the game.  Returns NULL on failure (with the reason printed).  The
 * proxy edict array is allocated inside the returned ge->Init().  Win64 only.
 *
 * `engine_import` and the return are `void *` so this header stays free of the
 * engine's game_import_t / game_export_t (it is included by plain server code);
 * the implementation casts them. */
void *SV_Game32Bridge_Load(const void *engine_import, const void *pmove_params,
                           int pmove_params_size, const char *dll_path,
                           int timeout_ms, int debug);

/* Optional Win64 bridge diagnostics from server code. Arguments are intentionally
 * void* so this interface stays free of engine struct definitions. */
void SV_Game32Bridge_DebugPackedClientFrame(const void *edict, const void *packed_ps);

/* Tear down the bridge + helper process (called from SV_ShutdownGameProgs). */
void SV_Game32Bridge_Shutdown(void);

#endif /* Q2X_GAME32_BRIDGE_H */
