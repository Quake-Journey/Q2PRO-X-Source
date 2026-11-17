/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#pragma once

/*
 * Q2PRO-X /en translation provider.
 *
 * Phase 3 of the Russian console-input branch. The /en command takes
 * Russian (or mixed) text, sends it to a configured translation
 * provider over HTTPS, and on success replaces the originating prompt
 * (console / messagemode / messagemode2) with the English result. The
 * user must press Enter again to actually send — translation never
 * auto-sends per PO non-negotiable.
 *
 * Failure path: print a local error, restore the original prompt, do
 * not auto-fall back to transliteration. PO Q2 in the plan file.
 *
 * Per-frame poll uses libcurl multi via curl_multi_perform — no
 * dedicated worker thread, since translate volume is tiny (one chat
 * phrase per /en).
 */

#include "shared/shared.h"

#if USE_CLIENT

void Q2PROX_Translate_Init(void);
void Q2PROX_Translate_Shutdown(void);

/* Per-frame poll. Hooked from CL_ProcessEvents. */
void Q2PROX_Translate_Frame(void);

/* Submit `/en <text>` from the active chat-or-console context. The
 * caller has already determined the destination (console prompt or
 * chat prompt with public/team target) by inspecting key_dest /
 * con.chat. Returns true on accepted submission (HTTP request armed),
 * false on validation/configuration failure (a local error has been
 * printed already). The original prompt content is preserved by the
 * caller until the result arrives — translate module only writes back
 * via IF_Replace once HTTP completes. */
typedef enum {
    Q2PROX_TR_DEST_CONSOLE,        /* full console prompt */
    Q2PROX_TR_DEST_CHAT_PUBLIC,    /* messagemode  -> say  */
    Q2PROX_TR_DEST_CHAT_TEAM,      /* messagemode2 -> say_team */
} q2prox_tr_dest_t;

bool Q2PROX_Translate_Submit(const char *user_text,
                             const char *preserved_prefix,
                             q2prox_tr_dest_t dest);

#define Q2PROX_TR_BATCH_MAX 32
#define Q2PROX_TR_BATCH_TEXT 2048
#define Q2PROX_TR_BATCH_RESULT 8192

typedef struct {
    char text[Q2PROX_TR_BATCH_RESULT];
    char detected_language[16];
} q2prox_tr_batch_item_t;

typedef void (*q2prox_tr_batch_cb_t)(bool success,
                                     const q2prox_tr_batch_item_t *items,
                                     int count,
                                     const char *error,
                                     void *user);

/* Incoming-console batch translation. Texts must already be valid UTF-8.
 * The Q2PRO-X proxy is used regardless of the provider selected for /en.
 * Exactly one shared translation request may be in flight. */
bool Q2PROX_Translate_SubmitBatch(const char *const *texts, int count,
                                  const char *source_language,
                                  const char *target_language,
                                  q2prox_tr_batch_cb_t callback,
                                  void *user);
bool Q2PROX_Translate_IsBusy(void);

/* Map-free parser fixture for the version-2 ordered batch response. */
bool Q2PROX_Translate_RunBatchFixture(void);

/* Early dispatch helper for the console / chat submit paths. Inspects
 * `cmd` (the line just submitted by the user). Returns true iff the
 * line is `/en ...` (or `\en ...` / `en ...`), in which case the
 * translation request has been armed and the caller must NOT forward
 * the line to the server and must NOT run the Phase 2 prepare step.
 * Handles `-team` flag, explicit `/say` / `/say_team` payload prefix,
 * and routes the result back into the correct prompt. */
bool Q2PROX_Translate_TryHandle(const char *cmd);

#endif // USE_CLIENT
