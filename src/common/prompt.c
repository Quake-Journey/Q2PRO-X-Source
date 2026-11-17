/*
Copyright (C) 2003-2006 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

//
// prompt.c
//

#include "shared/shared.h"
#include "common/common.h"
#include "common/cvar.h"
#include "common/field.h"
#include "common/files.h"
#include "common/prompt.h"
#include "common/net/net.h"
#if USE_CLIENT
#include "client/ru_input.h"     /* Q2PROX_QuickCommand_g */
#endif

static cvar_t   *com_completion_mode;
static cvar_t   *com_completion_treshold;

/* Q2PRO-X 2026-05-02 — Q2PRO-X quick aliases (e.g. `видео`) come into
 * `ctx.matches` as raw CP1251 bytes so they round-trip cleanly through
 * IF_Replace into the input field (the field's render path uses the
 * `b >= 0x80` heuristic + Russian-aware atlas to draw CP1251 high bytes
 * as proper Cyrillic).  But the printf side feeds Con_Print, which
 * stamps each glyph with `char_flags[i]` based on whether the byte
 * came in via the UTF-8 decode path; raw CP1251 bytes get
 * `char_flags[i] = 0` and the modern atlas path `& 0x7F` strips the
 * high bit → "видео" renders as "bhden".
 *
 * Print-side conversion: when a match has CP1251 high bytes, expand it
 * to UTF-8 in a stack buffer and pass that to `prompt->printf` instead.
 * Con_Print decodes the UTF-8 → CP1251 storage with the CP1251-origin
 * flag set → renders correctly via the dual-font path.  ASCII matches
 * skip the conversion (no overhead). */
#if USE_CLIENT
extern bool   Q2PROX_HasCyrillic(const char *s);
extern size_t Q2PROX_Cp1251ToUtf8(const char *src, char *out, size_t outsz);
#endif

static const char *prompt_match_for_display(const char *raw,
                                            char *buf, size_t bufsz)
{
#if USE_CLIENT
    if (raw && Q2PROX_HasCyrillic(raw)) {
        Q2PROX_Cp1251ToUtf8(raw, buf, bufsz);
        return buf;
    }
#endif
    (void)buf; (void)bufsz;
    return raw;
}

static void Prompt_ShowMatches(const commandPrompt_t *prompt, char **matches, int count)
{
    int numCols = 7, numLines;
    int i, j, k;
    size_t maxlen, len, total;
    size_t colwidths[6];

    // determine number of columns needed
    do {
        numCols--;
        numLines = (count + numCols - 1) / numCols;
        total = 0;
        for (i = 0; i < numCols; i++) {
            maxlen = 0;
            k = min((i + 1) * numLines, count);
            for (j = i * numLines; j < k; j++) {
                /* width is measured in console glyphs, which corresponds
                 * to the CP1251 / ASCII byte length here — UTF-8 expansion
                 * happens later only for printf, doesn't affect column
                 * alignment because Con_Print collapses UTF-8 sequences
                 * back to one CP1251 glyph cell. */
                len = strlen(matches[j]);
                maxlen = max(maxlen, len);
            }
            maxlen += 2; // account for intercolumn spaces
            maxlen = min(maxlen, prompt->widthInChars);
            colwidths[i] = maxlen;
            total += maxlen;
        }
        if (total < prompt->widthInChars) {
            break; // this number of columns does fit
        }
    } while (numCols > 1);

    for (i = 0; i < numLines; i++) {
        for (j = 0; j < numCols; j++) {
            k = j * numLines + i;
            if (k >= count) {
                break;
            }
            char ubuf[256];
            const char *disp = prompt_match_for_display(matches[k],
                                                        ubuf, sizeof(ubuf));
            /* Print the display form (possibly UTF-8 expanded) and
             * pad the column manually using the CP1251 byte length —
             * `colwidths[j]` is in CP1251 bytes which equals the
             * display glyph count Con_Print produces.  printf's "%-Ns"
             * width is in BYTES of the printed string, so for a UTF-8
             * expanded "видео" (10 bytes) the formatter would skip
             * padding even though the visual width is only 5 cells,
             * collapsing adjacent matches into "видеовидимостьвидоруж". */
            prompt->printf("%s", disp);
            size_t glyphs = strlen(matches[k]);
            for (size_t pad = glyphs; pad < colwidths[j]; pad++)
                prompt->printf(" ");
        }
        prompt->printf("\n");
    }
}

static void Prompt_ShowIndividualMatches(const commandPrompt_t *prompt, char **matches,
                                         int numCommands, int numAliases, int numCvars)
{
    if (numCommands) {
        qsort(matches, numCommands, sizeof(matches[0]), SortStrcmp);

        prompt->printf("\n%i possible command%s:\n",
                       numCommands, numCommands != 1 ? "s" : "");

        Prompt_ShowMatches(prompt, matches, numCommands);
        matches += numCommands;
    }

    if (numCvars) {
        qsort(matches, numCvars, sizeof(matches[0]), SortStrcmp);

        prompt->printf("\n%i possible variable%s:\n",
                       numCvars, numCvars != 1 ? "s" : "");

        Prompt_ShowMatches(prompt, matches, numCvars);
        matches += numCvars;
    }

    if (numAliases) {
        qsort(matches, numAliases, sizeof(matches[0]), SortStrcmp);

        prompt->printf("\n%i possible alias%s:\n",
                       numAliases, numAliases != 1 ? "es" : "");

        Prompt_ShowMatches(prompt, matches, numAliases);
        matches += numAliases;
    }
}

static bool find_dup(genctx_t *ctx, const char *s)
{
    int i, r;

    for (i = 0; i < ctx->count; i++) {
        if (ctx->ignorecase)
            r = Q_strcasecmp(ctx->matches[i], s);
        else
            r = strcmp(ctx->matches[i], s);

        if (!r)
            return true;
    }

    return false;
}

void Prompt_AddMatch(genctx_t *ctx, const char *s)
{
    int r;

    if (!*s)
        return;
    if (ctx->count >= ctx->size)
        return;

    if (ctx->ignorecase)
        r = Q_strncasecmp(ctx->partial, s, ctx->length);
    else
        r = strncmp(ctx->partial, s, ctx->length);

    if (r)
        return;

    if (ctx->ignoredups && find_dup(ctx, s))
        return;

    ctx->matches = Z_Realloc(ctx->matches, Q_ALIGN(ctx->count + 1, MIN_MATCHES) * sizeof(char *));
    ctx->matches[ctx->count++] = Z_CopyString(s);
}

static bool needs_quotes(const char *s)
{
    int c;

    while (*s) {
        c = (unsigned char)*s++;
        /* `$` triggers macro expansion, `;` is the statement separator —
         * both must be quoted. */
        if (c == '$' || c == ';')
            return true;
        /* Q2PRO-X 2026-05-02 — only quote NON-GRAPHICAL ASCII (control
         * chars / whitespace).  High-bit bytes (0x80+) are CP1251
         * Cyrillic in Q2PRO-X console — they're token-safe (after the
         * unsigned-char whitespace fix in Cmd_TokenizeString) and must
         * NOT trigger quoting, otherwise `/ВИД<TAB>` substitutes
         * `/"вид` instead of `/вид`.  Q_isgraph excludes 0x80+ as
         * non-graphical even though they DO render via the conchars
         * alt-color font. */
        if (c < 0x80 && !Q_isgraph(c))
            return true;
    }

    return false;
}

/*
====================
Prompt_CompleteCommand
====================
*/
/* Only a bare endpoint is a candidate. In particular, never resolve DNS on
 * Tab and never execute connect: Enter still belongs to the player. */
bool Prompt_CompleteAddress(commandPrompt_t *prompt)
{
    inputField_t *field = &prompt->inputLine;
    const char *start = field->text;
    char address[MAX_FIELD_TEXT], output[MAX_FIELD_TEXT];
    if (!field->maxChars) return false;
    while (*start == ' ' || *start == '\t') start++;
    if (*start == '\\' || *start == '/') start++;
    size_t length = strlen(start);
    while (length && (start[length - 1] == ' ' || start[length - 1] == '\t')) length--;
    if (!length || length >= sizeof(address)) return false;
    memcpy(address, start, length); address[length] = 0;
    if (Cmd_Exists(address) || Cvar_FindVar(address) || Cmd_AliasCommand(address))
        return false;

    char *host = address, *port_text = NULL;
    bool ipv6 = false;
    unsigned port = PORT_SERVER;
    if (*host == '[') {
        char *end = strchr(++host, ']');
        if (!end || (end[1] && end[1] != ':')) return false;
        if (end[1]) port_text = end + 2;
        *end = 0;
        ipv6 = true;
    } else {
        char *colon = strchr(host, ':');
        if (colon && strchr(colon + 1, ':')) ipv6 = true;
        else if (colon) { *colon = 0; port_text = colon + 1; }
    }
    if (port_text) {
        if (!*port_text) return false;
        port = 0;
        for (const char *p = port_text; *p; p++) {
            if (*p < '0' || *p > '9') return false;
            port = port * 10 + (*p - '0');
            if (port > 65535) return false;
        }
        if (!port) return false;
    }
    if (ipv6) {
        netadr_t numeric;
        /* Reject whitespace/command syntax before the existing numeric-only
         * parser. Brackets in output keep the appended port unambiguous. */
        for (const unsigned char *p = (const unsigned char *)host; *p; p++)
            if (!(Q_isalnum(*p) || *p == ':' || *p == '.' || *p == '%' || *p == '_'))
                return false;
        int len = Q_snprintf(output, sizeof(output), "[%s]:%u", host, port);
        if (len < 0 || len >= sizeof(output) || !strchr(host, ':') ||
            !NET_StringToAdrNumeric(output, &numeric, port) || numeric.type != NA_IP6)
            return false;
    } else {
        bool digits_only = true, has_dot = false;
        size_t label = 0, total = strlen(host);
        if (!total || total > 253) return false;
        for (size_t i = 0; i < total; i++) {
            unsigned char c = (unsigned char)host[i];
            if (c == '.') {
                if (!label || host[i - 1] == '-') return false;
                label = 0; has_dot = true;
            } else {
                if (!(Q_isalnum(c) || c == '-') || (!label && c == '-') || ++label > 63)
                    return false;
                if (c < '0' || c > '9') digits_only = false;
            }
        }
        if (!label || host[total - 1] == '-') return false;
        if (digits_only) {
            int parts = 0;
            const char *p = host;
            while (*p) {
                unsigned value = 0, digits = 0;
                while (*p >= '0' && *p <= '9') {
                    value = value * 10 + (*p++ - '0');
                    if (++digits > 3 || value > 255) return false;
                }
                if (!digits || ++parts > 4) return false;
                if (*p == '.') p++;
                else if (*p) return false;
            }
            if (parts != 4) return false;
        } else if (!has_dot && Q_stricmp(host, "localhost")) {
            return false;
        }
    }
    int size = Q_snprintf(output, sizeof(output), ipv6 ? "\\connect [%s]:%u" : "\\connect %s:%u",
                         host, port);
    if (size < 0 || size >= sizeof(output) || (size_t)size > field->maxChars)
        return false;
    memcpy(field->text, output, size + 1);
    field->cursorPos = size;
    prompt->tooMany = false;
    return true;
}

void Prompt_CompleteCommand(commandPrompt_t *prompt, bool backslash)
{
    inputField_t *inputLine = &prompt->inputLine;
    char *first, *last, *text, **sorted;
    int i, j, c, pos, size, argnum;
    genctx_t ctx;
    int numCommands, numCvars, numAliases;

    if (!inputLine->maxChars)
        return;

    text = inputLine->text;
    size = inputLine->maxChars + 1;
    pos = inputLine->cursorPos;

    // prepend backslash if missing
    if (backslash) {
        if (*text != '\\' && *text != '/') {
            memmove(text + 1, text, size - 1);
            *text = '\\';
        } else if (pos) {
            pos--;
        }
        text++;
        size--;
    }

    // skip previous parts if command line is multi-part
    for (i = j = c = 0; i < pos && text[i]; i++) {
        if (text[i] == '"')
            c ^= 1;
        else if (!c && text[i] == ';')
            j = i + 1;
    }
    if (j > 0) {
        text += j;
        size -= j;
        pos -= j;
    }

    // parse the input line into tokens
    Cmd_TokenizeString(text, false);

    // determine argument number to be completed
    argnum = Cmd_FindArgForOffset(pos);

    // generate matches
    memset(&ctx, 0, sizeof(ctx));
    ctx.partial = Cmd_Argv(argnum);
    ctx.length = strlen(ctx.partial);
    ctx.argnum = argnum;
    ctx.size = MAX_MATCHES;

    if (argnum) {
        // complete a command/cvar argument
        Com_Generic_c(&ctx, argnum);
        numCommands = numCvars = numAliases = 0;
    } else {
        /* Q2PRO-X 2026-05-02 — case-insensitive matching for the
         * command / cvar / alias NAME completion (argnum == 0).
         * `Gl_tex<TAB>` should match `gl_texturemode`; the substituted
         * common-prefix lower-cases via canonical stored names.
         * Argument completion (`argnum > 0`) keeps its per-completer
         * default — value completers like `gl_texturemode_g` already
         * set their own ignorecase when they want CI on values. */
        ctx.ignorecase = true;

        // complete a command/cvar/alias name
        Cmd_Command_g(&ctx);
        numCommands = ctx.count;

        Cvar_Variable_g(&ctx);
        numCvars = ctx.count - numCommands;

        Cmd_Alias_g(&ctx);
        numAliases = ctx.count - numCvars - numCommands;

#if USE_CLIENT
        /* Q2PRO-X 2026-05-02 — Q2PRO-X quick aliases (the
         * `/video` / `/конфиг` / `/sound` / etc. shortcuts in
         * ru_input.c::quick_commands).  These are NOT registered
         * via Cmd_AddCommand so the standard generators don't see
         * them.  qa_tolower-aware prefix match handles both ASCII
         * and CP1251 Cyrillic aliases (`/виде<TAB>` -> `/видео`).
         * Counted into numCommands for the "commands" stat — they
         * read as commands to the user. */
        int prevCount = ctx.count;
        Q2PROX_QuickCommand_g(&ctx);
        numCommands += (ctx.count - prevCount);
#endif
    }

    if (!ctx.count) {
        pos = strlen(inputLine->text);
        prompt->tooMany = false;
        goto finish; // nothing found
    }

    if (ctx.count > Cvar_ClampInteger(com_completion_treshold, 1, MAX_MATCHES) && !prompt->tooMany) {
        prompt->printf("Press TAB again to display all %d possibilities.\n", ctx.count);
        pos = strlen(inputLine->text);
        prompt->tooMany = true;
        goto finish;
    }

    prompt->tooMany = false;

    // truncate at current argument position
    text[Cmd_ArgOffset(argnum)] = 0;

    // append whitespace if completing a new argument
    if (argnum && argnum == Cmd_Argc()) {
        Q_strlcat(text, " ", size);
    }

    if (ctx.count == 1) {
        // we have finished completion!
        if (!ctx.stripquotes && needs_quotes(ctx.matches[0])) {
            Q_strlcat(text, "\"", size);
            Q_strlcat(text, ctx.matches[0], size);
            Q_strlcat(text, "\"", size);
        } else {
            Q_strlcat(text, ctx.matches[0], size);
        }

        Q_strlcat(text, " ", size);
        pos = strlen(inputLine->text);

        // copy trailing arguments
        if (argnum + 1 < Cmd_Argc())
            Q_strlcat(text, Cmd_RawArgsFrom(argnum + 1), size);
        goto finish;
    }

    // sort matches alphabethically
    sorted = Z_Malloc(ctx.count * sizeof(sorted[0]));
    memcpy(sorted, ctx.matches, ctx.count * sizeof(sorted[0]));
    qsort(sorted, ctx.count, sizeof(sorted[0]), ctx.ignorecase ? SortStricmp : SortStrcmp);

    // add opening quote if needed
    for (i = 0; i < ctx.count; i++)
        if (needs_quotes(ctx.matches[i]))
            break;
    if (i < ctx.count)
        Q_strlcat(text, "\"", size);

    // copy matching part
    first = sorted[0];
    last = sorted[ctx.count - 1];
    do {
        if (*first != *last && (!ctx.ignorecase || Q_tolower(*first) != Q_tolower(*last))) {
            break;
        }
        first++;
        last++;
    } while (*first);

    c = *first;
    *first = 0;
    Q_strlcat(text, sorted[0], size);
    /* A complete command can also prefix longer commands (connect/connect_*),
     * or be registered by multiple completion providers. Resolve that concrete
     * command and leave the caret after its argument separator. */
    bool command_complete = !argnum && Cmd_Exists(sorted[0]);
    *first = c;

    if (command_complete) {
        Q_strlcat(text, " ", size);
        pos = strlen(inputLine->text);
        if (argnum + 1 < Cmd_Argc())
            Q_strlcat(text, Cmd_RawArgsFrom(argnum + 1), size);
        Z_Free(sorted);
        goto finish;
    }

    pos = strlen(inputLine->text);

    // copy trailing arguments
    if (argnum + 1 < Cmd_Argc()) {
        Q_strlcat(text, " ", size);
        Q_strlcat(text, Cmd_RawArgsFrom(argnum + 1), size);
    }

    prompt->printf("]\\%s\n", Cmd_ArgsFrom(0));
    if (argnum) {
        goto multi;
    }

    switch (com_completion_mode->integer) {
    case 0:
        // print in solid list
        for (i = 0; i < ctx.count; i++) {
            char ubuf[256];
            const char *disp = prompt_match_for_display(sorted[i],
                                                        ubuf, sizeof(ubuf));
            prompt->printf("%s\n", disp);
        }
        break;
    case 1:
    multi:
        // print in multiple columns
        Prompt_ShowMatches(prompt, sorted, ctx.count);
        break;
    case 2:
    default:
        // resort matches by type and print in multiple columns
        Prompt_ShowIndividualMatches(prompt, ctx.matches, numCommands, numAliases, numCvars);
        break;
    }

    Z_Free(sorted);

finish:
    // free matches
    for (i = 0; i < ctx.count; i++) {
        Z_Free(ctx.matches[i]);
    }
    Z_Free(ctx.matches);

    // move cursor
    inputLine->cursorPos = min(pos, inputLine->maxChars - 1);
}

void Prompt_CompleteHistory(commandPrompt_t *prompt, bool forward)
{
    const char *s, *m = NULL;
    unsigned i, j;

    if (!prompt->search) {
        s = prompt->inputLine.text;
        if (*s == '/' || *s == '\\') {
            s++;
        }
        if (!*s) {
            return;
        }
        prompt->search = Z_CopyString(s);
    }

    if (forward) {
        j = prompt->inputLineNum;
        if (prompt->historyLineNum == j) {
            return;
        }
        for (i = prompt->historyLineNum + 1; i != j; i++) {
            s = prompt->history[i & HISTORY_MASK];
            if (s && strstr(s, prompt->search)) {
                if (strcmp(s, prompt->inputLine.text)) {
                    m = s;
                    break;
                }
            }
        }
    } else {
        j = prompt->inputLineNum - HISTORY_SIZE;
        if (prompt->historyLineNum == j) {
            return;
        }
        for (i = prompt->historyLineNum - 1; i != j; i--) {
            s = prompt->history[i & HISTORY_MASK];
            if (s && strstr(s, prompt->search)) {
                if (strcmp(s, prompt->inputLine.text)) {
                    m = s;
                    break;
                }
            }
        }
    }

    if (!m) {
        return;
    }

    prompt->historyLineNum = i;
    IF_Replace(&prompt->inputLine, m);
}

void Prompt_ClearState(commandPrompt_t *prompt)
{
    prompt->tooMany = false;
    Z_Freep(&prompt->search);
}

/*
====================
Prompt_Action

User just pressed enter
====================
*/
char *Prompt_Action(commandPrompt_t *prompt)
{
    const char *s = prompt->inputLine.text;
    int i, j;

    Prompt_ClearState(prompt);
    if (s[0] == 0 || ((s[0] == '/' || s[0] == '\\') && s[1] == 0)) {
        IF_Clear(&prompt->inputLine);
        return NULL; // empty line
    }

    // save current line in history
    i = prompt->inputLineNum & HISTORY_MASK;
    j = (prompt->inputLineNum - 1) & HISTORY_MASK;
    if (!prompt->history[j] || strcmp(prompt->history[j], s)) {
        Z_Free(prompt->history[i]);
        prompt->history[i] = Z_CopyString(s);
        prompt->inputLineNum++;
    } else {
        i = j;
    }

    // stop history search
    prompt->historyLineNum = prompt->inputLineNum;

    IF_Clear(&prompt->inputLine);

    return prompt->history[i];
}

/*
====================
Prompt_HistoryUp
====================
*/
void Prompt_HistoryUp(commandPrompt_t *prompt)
{
    int i;

    Prompt_ClearState(prompt);

    if (prompt->historyLineNum == prompt->inputLineNum) {
        // save current line in history
        i = prompt->inputLineNum & HISTORY_MASK;
        Z_Free(prompt->history[i]);
        prompt->history[i] = Z_CopyString(prompt->inputLine.text);
    }

    if (prompt->inputLineNum - prompt->historyLineNum < HISTORY_SIZE &&
        prompt->history[(prompt->historyLineNum - 1) & HISTORY_MASK]) {
        prompt->historyLineNum--;
    }

    i = prompt->historyLineNum & HISTORY_MASK;
    IF_Replace(&prompt->inputLine, prompt->history[i]);
}

/*
====================
Prompt_HistoryDown
====================
*/
void Prompt_HistoryDown(commandPrompt_t *prompt)
{
    int i;

    Prompt_ClearState(prompt);

    if (prompt->historyLineNum == prompt->inputLineNum) {
        return;
    }

    prompt->historyLineNum++;

    i = prompt->historyLineNum & HISTORY_MASK;
    IF_Replace(&prompt->inputLine, prompt->history[i]);
}

/*
====================
Prompt_Clear
====================
*/
void Prompt_Clear(commandPrompt_t *prompt)
{
    int i;

    Prompt_ClearState(prompt);

    for (i = 0; i < HISTORY_SIZE; i++) {
        Z_Freep(&prompt->history[i]);
    }

    prompt->historyLineNum = 0;
    prompt->inputLineNum = 0;

    IF_Clear(&prompt->inputLine);
}

void Prompt_SaveHistory(const commandPrompt_t *prompt, const char *filename, int lines)
{
    qhandle_t f;
    const char *s;
    unsigned i;

    if (lines < 1) {
        return;
    }

    FS_OpenFile(filename, &f, FS_MODE_WRITE | FS_PATH_BASE);
    if (!f) {
        return;
    }

    if (lines > HISTORY_SIZE) {
        lines = HISTORY_SIZE;
    }

    for (i = prompt->inputLineNum - lines; i != prompt->inputLineNum; i++) {
        s = prompt->history[i & HISTORY_MASK];
        if (s && *s) {
            FS_FPrintf(f, "%s\n", s);
        }
    }

    FS_CloseFile(f);
}

void Prompt_LoadHistory(commandPrompt_t *prompt, const char *filename)
{
    char buffer[MAX_FIELD_TEXT];
    qhandle_t f;
    unsigned i;

    FS_OpenFile(filename, &f, FS_MODE_READ | FS_TYPE_REAL | FS_PATH_BASE | FS_DIR_HOME);
    if (!f) {
        return;
    }

    i = 0;
    while (1) {
        int len = FS_ReadLine(f, buffer, sizeof(buffer));
        if (len <= 0)
            break;
        while (len > 0 && (buffer[len - 1] == '\n' || buffer[len - 1] == '\r'))
            len--;
        if (!len)
            continue;
        buffer[len] = 0;
        Z_Free(prompt->history[i & HISTORY_MASK]);
        prompt->history[i & HISTORY_MASK] = Z_CopyString(buffer);
        i++;
    }

    FS_CloseFile(f);

    prompt->historyLineNum = i;
    prompt->inputLineNum = i;
}

/*
====================
Prompt_Init
====================
*/
void Prompt_Init(void)
{
    com_completion_mode = Cvar_Get("com_completion_mode", "1", 0);
    com_completion_treshold = Cvar_Get("com_completion_treshold", "50", 0);
}
