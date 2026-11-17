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
 * Q2PRO-X Russian console input safety layer.
 *
 * Phase 1 stores input in CP1251 (single byte per Cyrillic letter), so
 * the existing dual-font console rendering displays Russian as-is.
 * Phase 2 transliterates CP1251 to ASCII before send. Phase 4 maps a
 * tiny set of one-token aliases (видео, sound, ...) to local menu opens.
 * Phase 3 (HTTP /en translation) is intentionally not in this header.
 */

#include "shared/shared.h"
#include "common/cmd.h"     /* genctx_t */

#if USE_CLIENT

void Q2PROX_RuInput_Init(void);

/* Q2PRO-X 2026-05-02 — TAB completion source for quick command
 * aliases (English + CP1251 Russian).  Wired from prompt.c so users
 * see `/vide<TAB>` -> `/video` and `/виде<TAB>` -> `/видео`.  Walks
 * `quick_commands[]` in ru_input.c — the same table the cvar browser
 * Commands tab + Q2PROX_QuickAlias_Try use, so new entries added
 * there automatically participate in TAB completion. */
void Q2PROX_QuickCommand_g(genctx_t *ctx);

/* Phase 1 helpers (UTF-8 boundary -> CP1251 storage). Returns the CP1251
 * byte for a Unicode codepoint, or 0 if the codepoint is not part of the
 * Russian Cyrillic block / common punctuation. ASCII fast path: codepoints
 * < 0x80 are returned unchanged. Caller is expected to discard the result
 * when 0. */
uint8_t Q2PROX_Cp1251FromCodepoint(uint32_t codepoint);

/* True if `s` (CP1251 bytes) contains at least one Cyrillic byte. */
bool Q2PROX_HasCyrillic(const char *s);

/* Convert a CP1251 input-field byte stream to UTF-8.
 *
 * ASCII bytes (< 0x80) pass through unchanged. Russian Cyrillic letters
 * (0xC0..0xFF), Ё (0xA8) / ё (0xB8) and the common CP1251 high-byte
 * punctuation slots that the input layer accepts (NBSP, guillemets,
 * en/em dash, smart quotes, ellipsis) round-trip into UTF-8. Any
 * unmapped high byte is dropped.
 *
 * Used by:
 *   - Con_Action() prompt echo, so Russian user input prints as
 *     readable UTF-8 in the modern console scrollback (the renderer's
 *     CP1251 glyph flag is then set automatically by Con_Print);
 *   - the translate.c provider's CP1251 -> UTF-8 wire-format step.
 *
 * Always NUL-terminates `out` when `outsz > 0`. Returns the number of
 * bytes written excluding the NUL. Output may be truncated if the
 * destination is too small; the result is still valid UTF-8 because
 * truncation only happens between complete codepoints. */
size_t Q2PROX_Cp1251ToUtf8(const char *src, char *out, size_t outsz);

/* Phase 2: transliterate a CP1251 string into ASCII. ASCII bytes pass
 * through byte-for-byte. Cyrillic is mapped via the gaming-style table,
 * with `х` controlled by cvar `cl_translit_x_style` (kh|h, default kh).
 * Writes at most outsz-1 bytes plus NUL. Returns bytes written excluding
 * NUL. Empty input or output is allowed. */
size_t Q2PROX_RuChatTranslit(const char *cp1251_in, char *out, size_t outsz);

/* Phase 2 prepare/replace decision points for the console submit path.
 *
 * Q2PROX_RuPrepareConsoleSubmit: called from Con_Action() with the raw
 * text the user pressed Enter on. If the line is plain ASCII, returns
 * false and lets Con_Action() forward the command normally. If the line
 * contains Cyrillic, transliterates per the rules in the TZ (preserve a
 * leading explicit /say, /say_team, /cmd say or /cmd say_team prefix;
 * never auto-add say) and writes the prepared ASCII line into `out`.
 * The caller is expected to put `out` back into the prompt and skip the
 * normal forwarding so the user can press Enter again to send.
 *
 * Returns true iff `out` was populated and the caller must NOT forward.
 */
bool Q2PROX_RuPrepareConsoleSubmit(const char *cmd, char *out, size_t outsz);

/* Phase 2 prepare/replace for the chat prompt (messagemode/messagemode2).
 * Same contract as the console version, except chat input never carries
 * a /say or /cmd say prefix — the chat target is implicit in con.chat. */
bool Q2PROX_RuPrepareChatSubmit(const char *cmd, char *out, size_t outsz);

/* Phase 4: try to interpret a console command line as a quick menu
 * alias. The full submitted line is passed in (`/` or `\` prefix
 * already stripped by the caller is fine, but stripping inside this
 * function is also handled). Returns true iff the line was consumed —
 * the caller must NOT forward to the server in that case. Aliases are
 * exact one-token only and case-insensitive across ASCII and CP1251
 * Cyrillic. */
bool Q2PROX_QuickAlias_Try(const char *line);

/* Public metadata over the quick-command table. Used by the cvar
 * browser Commands tab. RU strings are UTF-8 here (cvar browser is
 * UTF-8-facing). The console matcher uses a separate private
 * CP1251 alias array inside ru_input.c — that's an implementation
 * detail kept out of the public surface. */
typedef enum {
    Q2PROX_QCMD_GROUP_SYSTEM_AUDIO = 0,
    Q2PROX_QCMD_GROUP_BROWSERS,
    Q2PROX_QCMD_GROUP_CONTROLS,
    Q2PROX_QCMD_GROUP_GAMEPLAY,
    Q2PROX_QCMD_GROUP_VISUALS,
    Q2PROX_QCMD_GROUP_AVFX,
    Q2PROX_QCMD_GROUP_DEMOS,
    Q2PROX_QCMD_GROUP_MOD_HUD,
    Q2PROX_QCMD_GROUP_COUNT,
} q2prox_quick_command_group_t;

typedef enum {
    /* `pushmenu …`. Save cvar-browser state, close browser, open menu,
     * resume browser via cvar_browser_resume on close. */
    Q2PROX_QCMD_ACTION_MENU_RETURN = 0,
    /* `serverbrowser_open` / `demo_browser_open` etc. Close cvar
     * browser first, clear UI close-return, run command, no auto
     * resume. */
    Q2PROX_QCMD_ACTION_OVERLAY_CLOSE,
    /* The cvars row inside the cvar browser itself. No-op + localized
     * "already here" message. */
    Q2PROX_QCMD_ACTION_SELF_NOOP,
    /* Plain console command, no return / no overlay swap. */
    Q2PROX_QCMD_ACTION_COMMAND,
} q2prox_quick_command_action_t;

typedef struct {
    const char *id;                        /* stable id, e.g. "video" */
    q2prox_quick_command_group_t group;
    q2prox_quick_command_action_t action;
    const char *en_primary;                /* "/video" */
    const char *ru_primary_utf8;           /* "/видео" UTF-8 */
    const char *en_title;                  /* short EN title */
    const char *ru_title_utf8;             /* short RU title UTF-8 */
    const char *en_desc;                   /* one-sentence EN */
    const char *ru_desc_utf8;              /* one-sentence RU UTF-8 */
    const char *en_aliases_csv;            /* "/video,/vid,..." UTF-8 — for browser display */
    const char *ru_aliases_csv;            /* "/видео,/вид,..." UTF-8 — for browser display */
    const char *console_action;            /* command to run from console */
    const char *browser_action;            /* "" = SELF_NOOP override (legacy);
                                              NULL = use console_action */
} q2prox_quick_command_t;

int Q2PROX_QuickCommand_Count(void);
const q2prox_quick_command_t *Q2PROX_QuickCommand_Get(int index);

/* Group display names. Returns UTF-8. Consumed by the Commands-tab
 * group headers in the cvar browser. */
const char *Q2PROX_QuickCommand_GroupNameEN(q2prox_quick_command_group_t g);
const char *Q2PROX_QuickCommand_GroupNameRU(q2prox_quick_command_group_t g);

#endif // USE_CLIENT
