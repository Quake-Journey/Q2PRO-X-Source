/*
Copyright (C) 1997-2001 Id Software, Inc.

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
// common.c -- misc functions used in client and server
//

#include "shared/shared.h"

#include "common/async.h"
#include "common/bsp.h"
#include "common/cmd.h"
#include "common/cmodel.h"
#include "common/common.h"
#include "common/cvar.h"
#include "common/error.h"
#include "common/field.h"
#include "common/fifo.h"
#include "common/files.h"
#include "common/math.h"
#include "common/mdfour.h"
#include "common/msg.h"
#include "common/net/chan.h"
#include "common/net/net.h"
#include "common/pmove.h"
#include "common/prompt.h"
#include "common/protocol.h"
#include "common/tests.h"
#include "common/utils.h"
#include "common/zone.h"

#include "client/client.h"
#include "server/server.h"
#include "system/system.h"
#include "system/hunk.h"

#if USE_DEBUG
#include "features.h"
#endif

#include <setjmp.h>

static jmp_buf  com_abortframe;    // an ERR_DROP occurred, exit the entire frame

static void     (*com_abort_func)(void *);
static void     *com_abort_arg;

static bool     com_errorEntered;
static char     com_errorMsg[MAXERRORMSG]; // from Com_Printf/Com_Error

static int      com_printEntered;

static qhandle_t    com_logFile;
static bool         com_logNewline;
#if USE_SYSCON
static bool         com_conNewline;
#endif

static char     **com_argv;
static int      com_argc;

#if USE_TESTS
cvar_t  *z_perturb;
#endif

#if USE_DEBUG
cvar_t  *developer;
#endif
cvar_t  *timescale;
cvar_t  *fixedtime;
cvar_t  *dedicated;
cvar_t  *com_version;

cvar_t  *logfile_enable;    // 1 = create new, 2 = append to existing
cvar_t  *logfile_flush;     // 1 = flush after each print
cvar_t  *logfile_name;
cvar_t  *logfile_prefix;
#if USE_SYSCON
cvar_t  *console_prefix;
#endif

#if USE_CLIENT
cvar_t  *cl_running;
cvar_t  *cl_paused;
#endif
cvar_t  *sv_running;
cvar_t  *sv_paused;
cvar_t  *com_timedemo;
cvar_t  *com_date_format;
cvar_t  *com_time_format;
#if USE_DEBUG
cvar_t  *com_debug_break;
#endif
cvar_t  *com_fatal_error;

cvar_t  *allow_download;
cvar_t  *allow_download_players;
cvar_t  *allow_download_models;
cvar_t  *allow_download_sounds;
cvar_t  *allow_download_maps;
cvar_t  *allow_download_textures;
cvar_t  *allow_download_pics;
cvar_t  *allow_download_others;

cvar_t  *rcon_password;

cvar_t  *sys_forcegamelib;
cvar_t  *q2prox_config_readonly;

#if USE_SAVEGAMES
cvar_t  *sys_allow_unsafe_savegames;
#endif

#if USE_SYSCON
cvar_t  *sys_history;
#endif

const char  com_version_string[] =
    APPLICATION " " BRAND_VERSION " " BUILDSTRING " " CPUSTRING;

unsigned    com_framenum;
unsigned    com_eventTime;
unsigned    com_localTime;
unsigned    com_localTime2;
bool        com_initialized;
time_t      com_startTime;

#if USE_CLIENT
cvar_t  *host_speeds;

// host_speeds times
unsigned    time_before_game;
unsigned    time_after_game;
unsigned    time_before_ref;
unsigned    time_after_ref;
#endif

/*
============================================================================

CLIENT / SERVER interactions

============================================================================
*/

static int          rd_target;
static char         *rd_buffer;
static size_t       rd_buffersize;
static size_t       rd_length;
static rdflush_t    rd_flush;

void Com_BeginRedirect(int target, char *buffer, size_t buffersize, rdflush_t flush)
{
    if (rd_target || !target || !buffer || !buffersize || !flush) {
        return;
    }
    rd_target = target;
    rd_buffer = buffer;
    rd_buffersize = buffersize;
    rd_flush = flush;
    rd_length = 0;
}

/* Q2PRO-X 1.6 Final HF1 round 4: the active redirect target.  The server's
 * RCON handler is the only user of its packet target (RD_PACKET = 2), so the
 * command layer can recognise RCON without the server's transport files
 * (frozen by the OpenTDM-X human-transport contract) knowing about it. */
int Com_RedirectTarget(void)
{
    return rd_target;
}

static void Com_AbortRedirect(void)
{
    rd_target = 0;
    rd_buffer = NULL;
    rd_buffersize = 0;
    rd_flush = NULL;
    rd_length = 0;
}

void Com_EndRedirect(void)
{
    if (!rd_target) {
        return;
    }
    rd_flush(rd_target, rd_buffer, rd_length);
    rd_target = 0;
    rd_buffer = NULL;
    rd_buffersize = 0;
    rd_flush = NULL;
    rd_length = 0;
}

static void Com_Redirect(const char *msg, size_t total)
{
    size_t length;

    while (total) {
        length = total;
        if (length > rd_buffersize) {
            length = rd_buffersize;
        }
        if (rd_length > rd_buffersize - length) {
            rd_flush(rd_target, rd_buffer, rd_length);
            rd_length = 0;
        }
        memcpy(rd_buffer + rd_length, msg, length);
        rd_length += length;
        msg += length;
        total -= length;
    }
}

static void logfile_close(void)
{
    if (!com_logFile) {
        return;
    }

    Com_Printf("Closing console log.\n");

    FS_CloseFile(com_logFile);
    com_logFile = 0;
}

static void logfile_open(void)
{
    char buffer[MAX_OSPATH];
    unsigned mode;
    qhandle_t f;

    mode = logfile_enable->integer > 1 ? FS_MODE_APPEND : FS_MODE_WRITE;
    if (logfile_flush->integer > 0) {
        if (logfile_flush->integer > 1) {
            mode |= FS_BUF_NONE;
        } else {
            mode |= FS_BUF_LINE;
        }
    }

    f = FS_EasyOpenFile(buffer, sizeof(buffer), mode | FS_FLAG_TEXT,
                        "logs/", logfile_name->string, ".log");
    if (!f) {
        Cvar_Set("logfile", "0");
        return;
    }

    com_logFile = f;
    com_logNewline = false;
    Com_Printf("Logging console to %s\n", buffer);
}

static void logfile_enable_changed(cvar_t *self)
{
    logfile_close();
    if (self->integer) {
        logfile_open();
    }
}

static void logfile_param_changed(cvar_t *self)
{
    if (logfile_enable->integer) {
        logfile_close();
        logfile_open();
    }
}

static size_t prefix_lines(char *buf, size_t size, const char *text, const char *prefix, bool *state)
{
    char *p, *maxp;
    size_t len = strlen(prefix);
    int c;

    p = buf;
    maxp = buf + size;
    while (*text) {
        if (!*state) {
            if (len > 0 && len < maxp - p) {
                memcpy(p, prefix, len);
                p += len;
            }
            *state = true;
        }

        if (p == maxp) {
            break;
        }

        c = *text++;
        if (c == '\n') {
            *state = false;
        } else {
            c = Q_charascii(c);
        }

        *p++ = c;
    }

    return p - buf;
}

static void format_prefix(print_type_t type, char *prefix, size_t size)
{
    char *p;
#ifndef _WIN32
    if (!strncmp(prefix, "<?>", 3)) {
        prefix[1] = "657435"[type];
    }
#endif
    if ((p = strchr(prefix, '@'))) {
        *p = "ATDWEN"[type];
    }
    if (strchr(prefix, '%')) {
        char tmp[MAX_QPATH];
        Com_FormatLocalTime(tmp, sizeof(tmp), prefix);
        Q_strlcpy(prefix, tmp, size);
    }
}

static void logfile_write(print_type_t type, const char *text)
{
    char buf[MAXPRINTMSG];
    char prefix[MAX_QPATH];

    Q_strlcpy(prefix, logfile_prefix->string, sizeof(prefix));
    format_prefix(type, prefix, sizeof(prefix));

    size_t len = prefix_lines(buf, sizeof(buf), text, prefix, &com_logNewline);
    int ret = FS_Write(buf, len, com_logFile);
    if (ret == len) {
        return;
    }

    // zero handle BEFORE doing anything else to avoid recursion
    qhandle_t tmp = com_logFile;
    com_logFile = 0;
    FS_CloseFile(tmp);
    Com_EPrintf("Couldn't write console log: %s\n", Q_ErrorString(ret));
    Cvar_Set("logfile", "0");
}

#if USE_SYSCON
static void console_write(print_type_t type, const char *text)
{
    char buf[MAXPRINTMSG];
    char prefix[MAX_QPATH];

    Q_strlcpy(prefix, console_prefix->string, sizeof(prefix));
    format_prefix(type, prefix, sizeof(prefix));

    size_t len = prefix_lines(buf, sizeof(buf), text, prefix, &com_conNewline);
    Sys_ConsoleOutput(buf, len);
}

void Sys_Printf(const char *fmt, ...)
{
    va_list     argptr;
    char        msg[MAXPRINTMSG];
    size_t      len;

    va_start(argptr, fmt);
    len = Q_vscnprintf(msg, sizeof(msg), fmt, argptr);
    va_end(argptr);

    Sys_ConsoleOutput(msg, len);
}
#endif

#ifndef _WIN32
/*
=============
Com_FlushLogs

When called from SIGHUP handler on UNIX-like systems,
will close and reopen logfile handle for rotation.
=============
*/
void Com_FlushLogs(void)
{
    if (logfile_enable) {
        logfile_enable_changed(logfile_enable);
    }
}
#endif

void Com_SetColor(color_index_t color)
{
    if (rd_target) {
        return;
    }
    Con_SetColor(color);
    Sys_SetConsoleColor(color);
}

void Com_SetLastError(const char *msg)
{
    if (msg) {
        Q_strlcpy(com_errorMsg, msg, sizeof(com_errorMsg));
    } else {
        com_errorMsg[0] = 0;
    }
}

const char *Com_GetLastError(void)
{
    return com_errorMsg[0] ? com_errorMsg : "No error";
}

/*
=============
Com_Printf

Both client and server can use this, and it will output
to the appropriate place.
=============
*/
static void Com_VLPrintf(print_type_t type, print_subsystem_t subsystem,
                        const char *fmt, va_list argptr)
{
    char        msg[MAXPRINTMSG];
    size_t      len;
    print_metadata_t metadata = { PRINT_CATEGORY_NONE, 0, PRINT_SEVERITY_NORMAL };
    /* Identity is supplied by the emitter, never inferred from message text.
     * Labels and categories are defined together so translations/case changes
     * cannot silently remove styling. Plain prints carry no metadata. */
    static const struct { const char *label; print_category_t category; } subsystems[] = {
        [PRINT_SUBSYSTEM_NONE] = { "", PRINT_CATEGORY_NONE },
        [PRINT_SUBSYSTEM_SHADER_PREWARM] = { "Shader prewarm:", PRINT_CATEGORY_ENGINE },
        [PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES] = { "AVFX surface volumes:", PRINT_CATEGORY_ENGINE },
        [PRINT_SUBSYSTEM_AVFX_JOBS] = { "[avfx_jobs]", PRINT_CATEGORY_ENGINE },
        [PRINT_SUBSYSTEM_VOICE] = { "Voice:", PRINT_CATEGORY_STATUS },
        [PRINT_SUBSYSTEM_ITEM_TIMER_AUTH] = { "[it-auth]", PRINT_CATEGORY_STATUS }
    };

    // may be entered recursively only once
    if (com_printEntered >= 2) {
        return;
    }

    com_printEntered++;

    metadata.severity = type == PRINT_WARNING ? PRINT_SEVERITY_WARNING :
                        type == PRINT_ERROR ? PRINT_SEVERITY_ERROR :
                        type == PRINT_DEVELOPER ? PRINT_SEVERITY_DEBUG :
                        PRINT_SEVERITY_NORMAL;

    len = 0;
    if ((unsigned)subsystem < q_countof(subsystems) && subsystem != PRINT_SUBSYSTEM_NONE) {
        const char *label = subsystems[subsystem].label;
        len = strlen(label);
        memcpy(msg, label, len);
        metadata.category = subsystems[subsystem].category;
        metadata.prefix_bytes = len;
        if (*fmt && *fmt != '\n') msg[len++] = ' ';
    }
    len += Q_vscnprintf(msg + len, sizeof(msg) - len, fmt, argptr);

    if (type == PRINT_ERROR && !com_errorEntered && len) {
        size_t errlen = min(len, sizeof(com_errorMsg) - 1);

        // save error msg
        memcpy(com_errorMsg, msg, errlen);
        com_errorMsg[errlen] = 0;

        // strip trailing '\n'
        if (com_errorMsg[errlen - 1] == '\n') {
            com_errorMsg[errlen - 1] = 0;
        }
    }

    if (rd_target) {
        Com_Redirect(msg, len);
    } else {
        switch (type) {
        case PRINT_ALL:
            break;
        case PRINT_TALK:
            Com_SetColor(COLOR_ALT);
            break;
        case PRINT_DEVELOPER:
            Com_SetColor(COLOR_GREEN);
            break;
        case PRINT_WARNING:
            Com_SetColor(COLOR_YELLOW);
            break;
        case PRINT_ERROR:
            Com_SetColor(COLOR_RED);
            break;
        case PRINT_NOTICE:
            Com_SetColor(COLOR_CYAN);
            break;
        default:
            Q_assert(!"bad type");
        }

        // graphical console
        Con_PrintTagged(msg, &metadata);

#if USE_SYSCON
        // debugging console
        console_write(type, msg);
#endif

        // remote console
        //SV_ConsoleOutput(msg);

        // logfile
        if (com_logFile) {
            logfile_write(type, msg);
        }

        if (type) {
            Com_SetColor(COLOR_NONE);
        }
    }

    com_printEntered--;
}

void Com_LPrintf(print_type_t type, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    Com_VLPrintf(type, PRINT_SUBSYSTEM_NONE, fmt, args);
    va_end(args);
}

void Com_SubsystemPrintf(print_type_t type, print_subsystem_t subsystem,
                         const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    Com_VLPrintf(type, subsystem, fmt, args);
    va_end(args);
}


/*
=============
Com_Error

Both client and server can use this, and it will
do the appropriate things.
=============
*/
void Com_Error(error_type_t code, const char *fmt, ...)
{
    char            msg[MAXERRORMSG];
    va_list         argptr;
    size_t          len;

    // may not be entered recursively
    if (com_errorEntered) {
#if USE_DEBUG
        if (com_debug_break && com_debug_break->integer) {
            Sys_DebugBreak();
        }
#endif
        Sys_Error("recursive error after: %s", com_errorMsg);
    }

    com_errorEntered = true;

    va_start(argptr, fmt);
    len = Q_vscnprintf(msg, sizeof(msg), fmt, argptr);
    va_end(argptr);

    // save error msg
    // can't print into it directly since it may
    // overlap with one of the arguments!
    memcpy(com_errorMsg, msg, len + 1);

    // fix up dirty message buffers
    MSG_Init();

    // abort any console redirects
    Com_AbortRedirect();

    // call custom cleanup function if set
    if (com_abort_func) {
        com_abort_func(com_abort_arg);
        com_abort_func = NULL;
    }

    // reset Com_Printf recursion level
    com_printEntered = 0;

    if (code == ERR_DISCONNECT || code == ERR_RECONNECT) {
        Com_WPrintf("%s\n", com_errorMsg);
        SV_Shutdown(va("Server was killed: %s\n", com_errorMsg), code);
        CL_Disconnect(code);
        goto abort;
    }

#if USE_DEBUG
    if (com_debug_break && com_debug_break->integer) {
        Sys_DebugBreak();
    }
#endif

    // make otherwise non-fatal errors fatal
    if (com_fatal_error && com_fatal_error->integer) {
        code = ERR_FATAL;
    }

    if (code == ERR_DROP) {
        Com_EPrintf("********************\n"
                    "ERROR: %s\n"
                    "********************\n", com_errorMsg);
        SV_Shutdown(va("Server crashed: %s\n", com_errorMsg), ERR_DROP);
        CL_Disconnect(ERR_DROP);
        goto abort;
    }

    if (com_logFile) {
        FS_FPrintf(com_logFile, "FATAL: %s\n", com_errorMsg);
    }

    SV_Shutdown(va("Server fatal crashed: %s\n", com_errorMsg), ERR_FATAL);
    CL_Shutdown();
    NET_Shutdown();
    Sys_SaveHistory();
    logfile_close();
    FS_Shutdown();

    Sys_Error("%s", com_errorMsg);
    // doesn't get there

abort:
    /* A command can abort across its presentation-scope restoration. Never
     * classify subsequent independent frame output as that command's reply. */
    Cmd_SetConsoleOutput(false);
    if (com_logFile) {
        FS_Flush(com_logFile);
    }
    com_errorEntered = false;
    longjmp(com_abortframe, -1);
}

void Com_AbortFunc(void (*func)(void *), void *arg)
{
    com_abort_func = func;
    com_abort_arg = arg;
}

/*
=============
Com_Quit

Both client and server can use this, and it will
do the appropriate things. This function never returns.
=============
*/
void Com_Quit(const char *reason, error_type_t type)
{
    char buffer[MAX_STRING_CHARS];
    const char *what = type == ERR_RECONNECT ? "restarted" : "quit";

    /*
     * A map being built dies with the game, so the player is asked first.
     *
     * `/quit`, Alt+F4 and the window's X all arrive here, which is why the
     * question is asked here and nowhere else. It returns - the one place this
     * function can - because the answer arrives later, from the menu.
     */
#if USE_CLIENT
    if (type != ERR_RECONNECT && !Q2PROX_MapGen_MayQuit())
        return;
#endif

    if (reason && *reason) {
        Q_snprintf(buffer, sizeof(buffer),
                   "Server %s: %s\n", what, reason);
    } else {
        Q_snprintf(buffer, sizeof(buffer),
                   "Server %s\n", what);
    }

    SV_Shutdown(buffer, type);
    CL_Shutdown();
    NET_Shutdown();
    Sys_SaveHistory();
    logfile_close();
    FS_Shutdown();
    Com_ShutdownAsyncWork();

    Sys_Quit();
    // doesn't get there
}

static void Com_Quit_f(void)
{
    Com_Quit(Cmd_Args(), ERR_DISCONNECT);
}

#if USE_SERVER
static void Com_Recycle_f(void)
{
    Com_Quit(Cmd_Args(), ERR_RECONNECT);
}
#endif

/*
==============================================================================

                        INIT / SHUTDOWN

==============================================================================
*/

size_t Com_Time_m(char *buffer, size_t size)
{
    return Com_FormatLocalTime(buffer, size, com_time_format->string);
}

static size_t Com_Date_m(char *buffer, size_t size)
{
    return Com_FormatLocalTime(buffer, size, com_date_format->string);
}

size_t Com_Uptime_m(char *buffer, size_t size)
{
    return Com_TimeDiff(buffer, size, &com_startTime, time(NULL));
}

size_t Com_UptimeLong_m(char *buffer, size_t size)
{
    return Com_TimeDiffLong(buffer, size, &com_startTime, time(NULL));
}

static size_t Com_Random_m(char *buffer, size_t size)
{
    return Q_snprintf(buffer, size, "%d", Q_rand_uniform(10));
}

static size_t Com_MapList_m(char *buffer, size_t size)
{
    int i, numFiles;
    void **list;
    size_t len, total = 0;

    list = FS_ListFiles("maps", ".bsp", FS_SEARCH_STRIPEXT, &numFiles);
    for (i = 0; i < numFiles && total < SIZE_MAX; i++) {
        len = strlen(list[i]);
        if (i)
            total++;
        total += len = min(len, SIZE_MAX - total);
        if (total < size) {
            if (i)
                *buffer++ = ' ';
            memcpy(buffer, list[i], len);
            buffer += len;
        }
    }
    if (size)
        *buffer = 0;

    FS_FreeList(list);
    return total;
}

static void Com_LastError_f(void)
{
    Com_Printf("%s\n", com_errorMsg);
}

void Com_Address_g(genctx_t *ctx)
{
    int i;
    cvar_t *var;

    for (i = 0; i < 1024; i++) {
        var = Cvar_FindVar(va("adr%d", i));
        if (!var) {
            break;
        }
        if (var->string[0]) {
            Prompt_AddMatch(ctx, var->string);
        }
    }
}

void Com_Generic_c(genctx_t *ctx, int argnum)
{
    xcompleter_t c;
    xgenerator_t g;
    cvar_t *var;
    char *s;

    // complete command, alias or cvar name
    if (!argnum) {
        /* Q2PRO-X 2026-05-02 — case-insensitive name completion
         * (mirror of the prompt.c argnum==0 branch).  Triggered when
         * `set gl_TEX<TAB>` falls back into Com_Generic_c after the
         * `set` handler doesn't have a custom argnum=1 completer. */
        ctx->ignorecase = true;
        Cmd_Command_g(ctx);
        Cvar_Variable_g(ctx);
        Cmd_Alias_g(ctx);
        return;
    }

    // protect against possible duplicates
    ctx->ignoredups = true;

    s = Cmd_Argv(ctx->argnum - argnum);

    // complete command argument or cvar value
    if ((c = Cmd_FindCompleter(s)) != NULL) {
        c(ctx, argnum);
    } else if (argnum == 1 && (var = Cvar_FindVar(s)) != NULL) {
        g = var->generator;
        if (g) {
            ctx->data = var;
            g(ctx);
        }
    }
}

#if USE_CLIENT
void Com_Color_g(genctx_t *ctx)
{
    int color;

    for (color = 0; color < COLOR_ALT; color++)
        Prompt_AddMatch(ctx, colorNames[color]);
}
#endif

/*
===============
Com_AddEarlyCommands

Adds command line parameters as script statements.
Commands lead with a +, and continue until another +

Set commands are added early, so they are guaranteed to be set before
the client and server initialize for the first time.

Other commands are added late, after all initialization is complete.
===============
*/
/* Q2PRO-X 1.6 Final HF1 (Fable review round 2, B1R): every `+set name value`
 * of the process command line, copied on the first early pass before any
 * config, console or server text can run.  Developer switches that load code,
 * start a program or inject faults read their value ONLY from here
 * (Cvar_GetCommandLineOnly), so no later origin - a cfg, a key binding, an
 * alias or a trigger a server stored - can supply one. */
#define COM_CMDLINE_SETS_MAX 128
static char *com_cmdline_sets[COM_CMDLINE_SETS_MAX][2];
static int  com_cmdline_set_count;
static bool com_cmdline_sets_captured;

const char *Com_CommandLineSetValue(const char *name)
{
    const char *value = NULL;
    if (!name)
        return NULL;
    for (int i = 0; i < com_cmdline_set_count; i++)
        if (!Q_stricmp(com_cmdline_sets[i][0], name))
            value = com_cmdline_sets[i][1];     // the last one wins, as for +set
    return value;
}

static void Com_AddEarlyCommands(bool clear)
{
    int     i;
    char    *s;

    if (!com_cmdline_sets_captured) {
        com_cmdline_sets_captured = true;
        for (i = 1; i + 2 < com_argc && com_cmdline_set_count < COM_CMDLINE_SETS_MAX; i++) {
            if (!com_argv[i] || strcmp(com_argv[i], "+set") || !com_argv[i + 1] || !com_argv[i + 2])
                continue;
            com_cmdline_sets[com_cmdline_set_count][0] = Z_CopyString(com_argv[i + 1]);
            com_cmdline_sets[com_cmdline_set_count][1] = Z_CopyString(com_argv[i + 2]);
            com_cmdline_set_count++;
            i += 2;
        }
    }

    for (i = 1; i < com_argc; i++) {
        s = com_argv[i];
        if (!s) {
            continue;
        }
        if (strcmp(s, "+set")) {
            continue;
        }
        if (i + 2 >= com_argc) {
            Com_Printf("Usage: +set <variable> <value>\n");
            com_argc = i;
            break;
        }
        Cvar_SetEx(com_argv[i + 1], com_argv[i + 2], FROM_CMDLINE);
        if (clear) {
            com_argv[i] = com_argv[i + 1] = com_argv[i + 2] = NULL;
        }
        i += 2;
    }
}

/*
=========================
Com_IsColdIdleStartup

Classify the already-tokenized process arguments at the same authority used by
Com_AddLateCommands.  CL_Init calls this only after Com_AddEarlyCommands(true),
so ordinary +set triples have been nulled and do not suppress a cold start.  Any
remaining explicit action keeps command-line authority and makes the launch
ineligible for startup-only UI/audio behavior.  This deliberately also covers
aliases, quake2:// handlers and future direct-to-game commands without a second
command-name allowlist drifting out of sync.
=========================
*/
static bool com_cold_startup_claimed;

bool Com_IsColdIdleStartup(void)
{
    if (com_cold_startup_claimed)
        return false;
    for (int i = 1; i < com_argc; i++) {
        if (com_argv[i])
            return false;
    }
    return true;
}

void Com_ClaimColdStartup(void)
{
    com_cold_startup_claimed = true;
}

/*
========================
Com_ConfigWriteProtected

Process-lifetime config mutation barrier used by agent/test launches.  The
backing cvar is CVAR_NOSET, therefore only the early command-line +set pass may
enable it; neither a loaded cfg nor a later console command can lower it.
========================
*/
bool Com_ConfigWriteProtected(void)
{
    return q2prox_config_readonly && q2prox_config_readonly->integer != 0;
}

/*
=================
Com_AddLateCommands

Adds command line parameters as script statements
Commands lead with a + and continue until another +

Returns true if any late commands were added, which
will keep the demoloop from immediately starting

Assumes +set commands are already filtered out
=================
*/
static bool Com_AddLateCommands(void)
{
    int     i;
    char    *s;
    bool    ret = false;

    for (i = 1; i < com_argc; i++) {
        s = com_argv[i];
        if (!s) {
            continue;
        }
        if (*s == '+') {
            if (ret) {
                Cbuf_AddText(&cmd_buffer, "\n");
            }
            s++;
        } else if (ret) {
            Cbuf_AddText(&cmd_buffer, " ");
        }
        Cbuf_AddText(&cmd_buffer, s);
        ret = true;
    }

    if (ret) {
        Cbuf_AddText(&cmd_buffer, "\n");
        Cbuf_Execute(&cmd_buffer);
    }

    return ret;
}

void Com_AddConfigFile(const char *name, unsigned flags)
{
    int ret;

    ret = Cmd_ExecuteFile(name, flags);
    if (ret == Q_ERR_SUCCESS) {
        Cbuf_Execute(&cmd_buffer);
    } else if (ret != Q_ERR(ENOENT)) {
        Com_WPrintf("Couldn't exec %s: %s\n", name, Q_ErrorString(ret));
    }
}

/*
=================
Com_CheckParm

Returns true if the given command-line argument (e.g. "-q2proxmenu2")
was passed on the process invocation. Compares case-insensitively and
matches whole tokens only.

Safe to call after Qcommon_Init has stashed argc/argv. Used by the
guided/standalone menu mode to let testers force `cl_q2prox_menu_mode 1`
for a single run without editing the config.
=================
*/
bool Com_CheckParm(const char *parm)
{
    if (!parm || !*parm)
        return false;
    for (int i = 1; i < com_argc; i++) {
        const char *s = com_argv[i];
        if (s && !Q_stricmp(s, parm))
            return true;
    }
    return false;
}

/*
=================
Qcommon_Init
=================
*/
void Qcommon_Init(int argc, char **argv)
{
    if (setjmp(com_abortframe))
        Sys_Error("Error during initialization: %s", com_errorMsg);

    com_argc = argc;
    com_argv = argv;

    Q_srand(time(NULL));

    // prepare enough of the subsystems to handle
    // cvar and command buffer management
    Z_Init();
    Hunk_Init();
    MSG_Init();
    Cbuf_Init();
    Cmd_Init();
    Cvar_Init();
    CL_PreInit();
    Prompt_Init();
    Con_Init();

    //
    // init commands and vars
    //
#if USE_TESTS
    z_perturb = Cvar_Get("z_perturb", "0", 0);
#endif
#if USE_CLIENT
    host_speeds = Cvar_Get("host_speeds", "0", 0);
#endif
#if USE_DEBUG
    developer = Cvar_Get("developer", "0", 0);
#endif
    timescale = Cvar_Get("timescale", "1", CVAR_CHEAT);
    fixedtime = Cvar_Get("fixedtime", "0", CVAR_CHEAT);
    logfile_enable = Cvar_Get("logfile", "0", 0);
    logfile_flush = Cvar_Get("logfile_flush", "0", 0);
    logfile_name = Cvar_Get("logfile_name", "console", 0);
    logfile_prefix = Cvar_Get("logfile_prefix", "[%Y-%m-%d %H:%M] ", 0);
#if USE_SYSCON
    console_prefix = Cvar_Get("console_prefix", "", 0);
#endif
#if USE_CLIENT
    dedicated = Cvar_Get("dedicated", "0", CVAR_NOSET);
    cl_running = Cvar_Get("cl_running", "0", CVAR_ROM);
    cl_paused = Cvar_Get("cl_paused", "0", CVAR_ROM);
#else
    dedicated = Cvar_Get("dedicated", "1", CVAR_ROM);
#endif
    sv_running = Cvar_Get("sv_running", "0", CVAR_ROM);
    sv_paused = Cvar_Get("sv_paused", "0", CVAR_ROM);
    com_timedemo = Cvar_Get("timedemo", "0", CVAR_CHEAT);
    com_date_format = Cvar_Get("com_date_format", "%Y-%m-%d", 0);
#ifdef _WIN32
    com_time_format = Cvar_Get("com_time_format", "%H.%M", 0);
#else
    com_time_format = Cvar_Get("com_time_format", "%H:%M", 0);
#endif
#if USE_DEBUG
    com_debug_break = Cvar_Get("com_debug_break", "0", 0);
#endif
    com_fatal_error = Cvar_Get("com_fatal_error", "0", 0);
    com_version = Cvar_Get("version", com_version_string, CVAR_SERVERINFO | CVAR_ROM);

    allow_download = Cvar_Get("allow_download", COM_DEDICATED ? "0" : "1", CVAR_ARCHIVE);
    allow_download_players = Cvar_Get("allow_download_players", "1", CVAR_ARCHIVE);
    allow_download_models = Cvar_Get("allow_download_models", "1", CVAR_ARCHIVE);
    allow_download_sounds = Cvar_Get("allow_download_sounds", "1", CVAR_ARCHIVE);
    allow_download_maps = Cvar_Get("allow_download_maps", "1", CVAR_ARCHIVE);
    allow_download_textures = Cvar_Get("allow_download_textures", "1", CVAR_ARCHIVE);
    allow_download_pics = Cvar_Get("allow_download_pics", "1", CVAR_ARCHIVE);
    allow_download_others = Cvar_Get("allow_download_others", "0", 0);

    rcon_password = Cvar_Get("rcon_password", "", CVAR_PRIVATE);

    sys_forcegamelib = Cvar_Get("sys_forcegamelib", "", CVAR_NOSET);
    q2prox_config_readonly = Cvar_Get("q2prox_config_readonly", "0", CVAR_NOSET);

#if USE_SAVEGAMES
    sys_allow_unsafe_savegames = Cvar_Get("sys_allow_unsafe_savegames", "0", CVAR_NOSET);
#endif

#if USE_SYSCON
    sys_history = Cvar_Get("sys_history", STRINGIFY(HISTORY_SIZE), 0);
#endif

    Cmd_AddCommand("z_stats", Z_Stats_f);

    //Cmd_AddCommand("setenv", Com_Setenv_f);

    Cmd_AddMacro("com_date", Com_Date_m);
    Cmd_AddMacro("com_time", Com_Time_m);
    Cmd_AddMacro("com_uptime", Com_Uptime_m);
    Cmd_AddMacro("com_uptime_long", Com_UptimeLong_m);
    Cmd_AddMacro("random", Com_Random_m);
    Cmd_AddMacro("com_maplist", Com_MapList_m);

    // add any system-wide configuration files
    Sys_AddDefaultConfig();

    // we need to add the early commands twice, because
    // a basedir or cddir needs to be set before execing
    // config files, but we want other params to override
    // the settings of the config files
    Com_AddEarlyCommands(false);

    Sys_Init();

    Sys_RunConsole();

    FS_Init();

    Sys_RunConsole();

    // no longer allow CVAR_NOSET modifications
    com_initialized = true;

    // after FS is initialized, open logfile
    logfile_enable->changed = logfile_enable_changed;
    logfile_flush->changed = logfile_param_changed;
    logfile_name->changed = logfile_param_changed;
    logfile_enable_changed(logfile_enable);

#if USE_CLIENT
    // Register draw/undraw before autoexec.cfg so "draw cl_fps ..." works
    SCR_RegisterDrawCmd();
#endif
    FS_AddConfigFiles(true);

    Com_AddEarlyCommands(true);

    if (Com_ConfigWriteProtected()) {
        Com_WPrintf("Q2PRO-X config write protection ACTIVE for this process "
                    "(+set q2prox_config_readonly 1).\n");
    }

    Cmd_AddCommand("lasterror", Com_LastError_f);

    Cmd_AddCommand("quit", Com_Quit_f);
#if USE_SERVER
    Cmd_AddCommand("recycle", Com_Recycle_f);
#endif

    Netchan_Init();
    NET_Init();
    BSP_Init();
    CM_Init();
    SV_Init();
    CL_Init();
    TST_Init();
    Sys_LoadHistory();

    Sys_RunConsole();

    /* Q2PRO-X 1.5 mod-config presets.  The filesystem already knows the
     * target and the client is fully registered, but the late `+map` /
     * `+connect` / `client_start` have not been added yet: this is exactly
     * the seam the contract asks for.  Early `+set` stays command-line
     * authority — it ran long before this point. */
    Q2PROX_ModCfg_StartupActivate();

    // add + commands from command line
    if (!Com_AddLateCommands()) {
        // if the user didn't give any commands, run default action
        const char *cmd;

        /* RECON-1 resolved this intent before any Intro/menu presentation,
         * but executes it only now: every config/profile subsystem is ready
         * and the absence of a higher-authority late action is final. */
        if (!COM_DEDICATED && CL_RunResolvedStartupAction())
            goto startup_action_done;

        cmd = COM_DEDICATED ? "dedicated_start" : "client_start";

        if ((cmd = Cmd_AliasCommand(cmd)) != NULL) {
            Cbuf_AddText(&cmd_buffer, cmd);
            Cbuf_Execute(&cmd_buffer);
        }
startup_action_done: ;
    } else {
        // the user asked for something explicit
        // so drop the loading plaque
        SCR_EndLoadingPlaque();
    }

    // even not given a starting map, dedicated server starts
    // listening for rcon commands (create socket after all configs
    // are executed to make sure port number is properly set)
    if (COM_DEDICATED) {
        NET_Config(NET_SERVER);
    }

    Com_AddConfigFile(COM_POSTINIT_CFG, FS_TYPE_REAL);

    Com_Printf("====== " PRODUCT " initialized ======\n\n");
    Com_NPrintf(APPLICATION " " BRAND_VERSION "\n");
    Com_Printf("https://t.me/Q2RTX\n\n");
    Com_DPrintf("Compiled features: %s\n", Com_GetFeatures());

    time(&com_startTime);

    com_eventTime = Sys_Milliseconds();
}

/*
=================
Qcommon_Frame
=================
*/
void Qcommon_Frame(void)
{
#if USE_CLIENT
    unsigned time_before, time_event, time_between, time_after;
    unsigned clientrem;
#endif
    unsigned oldtime, msec;
    static unsigned remaining;
    static float frac;

    if (setjmp(com_abortframe)) {
        return; // an ERR_DROP was thrown
    }

    Com_CompleteAsyncWork();

#if USE_CLIENT
    time_before = time_event = time_between = time_after = 0;

    if (host_speeds->integer)
        time_before = Sys_Milliseconds();
#endif

    // sleep on network sockets when running a dedicated server
    // still do a select(), but don't sleep when running a client!
    NET_Sleep(remaining);

    // calculate time spent running last frame and sleeping
    oldtime = com_eventTime;
    com_eventTime = Sys_Milliseconds();
    if (oldtime > com_eventTime) {
        oldtime = com_eventTime;
    }
    msec = com_eventTime - oldtime;

#if USE_CLIENT
    // spin until msec is non-zero if running a client
    if (!dedicated->integer && !com_timedemo->integer) {
        while (msec < 1) {
            bool break_now = CL_ProcessEvents();
#ifdef _WIN32
            /* WGL menu/no-map idle must not busy-spin inside the same
             * millisecond.  Yielding only while the client is not in an
             * active world keeps gameplay timing untouched and prevents the
             * Win32/WGL message path from degenerating into an event-pump
             * tight loop while sitting at the main menu/console. */
            if (!break_now && CL_ShouldYieldMenuIdleSpin())
                Sys_Sleep(1);
#endif
            com_eventTime = Sys_Milliseconds();
            msec = com_eventTime - oldtime;
            if (break_now)
                break;
        }
    }
#endif

    if (msec > 250) {
        Com_DPrintf("Hitch warning: %u msec frame time\n", msec);
        msec = 100; // time was unreasonable
    }

    if (fixedtime->integer) {
        Cvar_ClampInteger(fixedtime, 1, 1000);
        msec = fixedtime->integer;
    } else if (timescale->value > 0) {
        frac += msec * timescale->value;
        msec = frac;
        frac -= msec;
    }

    // run local time
    com_localTime += msec;
    com_localTime2 += msec & (sv_paused->integer - 1);
    com_framenum++;

#if USE_CLIENT
    if (host_speeds->integer)
        time_event = Sys_Milliseconds();
#endif

    // run system console
    Sys_RunConsole();

    NET_UpdateStats();

    remaining = SV_Frame(msec);

#if USE_CLIENT
    if (host_speeds->integer)
        time_between = Sys_Milliseconds();

    clientrem = CL_Frame(msec);
    if (remaining > clientrem) {
        remaining = clientrem;
    }

    if (host_speeds->integer)
        time_after = Sys_Milliseconds();

    if (host_speeds->integer) {
        int all, ev, sv, gm, cl, rf;

        all = time_after - time_before;
        ev = time_event - time_before;
        sv = time_between - time_event;
        cl = time_after - time_between;
        gm = time_after_game - time_before_game;
        rf = time_after_ref - time_before_ref;
        sv -= gm;
        cl -= rf;

        Com_Printf("all:%3i ev:%3i sv:%3i gm:%3i cl:%3i rf:%3i%s\n",
                   all, ev, sv, gm, cl, rf, CL_HostSpeedsDetail());
    }
#endif
}
