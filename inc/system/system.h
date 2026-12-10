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

#pragma once

#include "common/utils.h"

typedef struct {
    const char  *filter;
    unsigned    flags;
    unsigned    baselen;
    void        **files;
    int         count;
    // Used only with FS_SEARCH_CALLBACK; callback owns any retained strings.
    void        (*visit)(const char *name, void *arg);
    void        *visit_arg;
} listfiles_t;

// loads the dll and returns entry pointer
void    *Sys_LoadLibrary(const char *path, const char *sym, void **handle);
void    Sys_FreeLibrary(void *handle);
void    *Sys_GetProcAddress(void *handle, const char *sym);

/* Q2PRO-X 2026-06-22 — read the PE IMAGE_FILE_MACHINE word of a DLL/EXE on disk
 * without loading it, so the server can tell a 32-bit gamex86.dll from a 64-bit
 * one before picking native-load vs the Win64 game32 bridge.  Returns 0 on any
 * error/non-PE file.  Common values: 0x014C = i386 (32-bit), 0x8664 = AMD64. */
#define SYS_PE_MACHINE_I386     0x014C
#define SYS_PE_MACHINE_AMD64    0x8664
unsigned    Sys_GetPEMachine(const char *path);

unsigned    Sys_Milliseconds(void);
#ifdef _WIN32
void Sys_ClientUpdate(bool manual, bool automatic, bool russian);
#endif
void        Sys_OpenURL(const char *url);   // open an http/https URL in the OS default browser
uint64_t    Sys_Microseconds(void);     /* Q2PRO-X 2026-05-05 — high-res monotonic
                                         * timer for AVFX perf telemetry; QueryPerformanceCounter
                                         * on Windows, clock_gettime(CLOCK_MONOTONIC) on Unix. */
int         Sys_GetLogicalProcessorCount(void);  /* Q2PRO-X 2026-06-07 P2.1 — logical
                                         * CPU count for async shader-compile auto sizing;
                                         * >=1, or 0 if it cannot be determined. */
void        Sys_Sleep(int msec);

void    Sys_Init(void);
void    Sys_AddDefaultConfig(void);

const char  *Sys_ErrorString(int err);

#if USE_SYSCON
void    Sys_RunConsole(void);
void    Sys_ConsoleOutput(const char *text, size_t len);
void    Sys_SetConsoleTitle(const char *title);
void    Sys_SetConsoleColor(color_index_t color);
void    Sys_LoadHistory(void);
void    Sys_SaveHistory(void);
#else
#define Sys_RunConsole()                (void)0
#define Sys_ConsoleOutput(text, len)    (void)0
#define Sys_SetConsoleTitle(title)      (void)0
#define Sys_SetConsoleColor(color)      (void)0
#define Sys_LoadHistory()               (void)0
#define Sys_SaveHistory()               (void)0
#endif

q_noreturn q_printf(1, 2)
void    Sys_Error(const char *error, ...);

q_noreturn
void    Sys_Quit(void);

void    Sys_ListFiles_r(listfiles_t *list, const char *path, int depth);

void    Sys_DebugBreak(void);
bool    Sys_IsMainThread(void);

// Q2PRO-X: true when the OS UI language is Russian. Used by
// cl_console_utf8_ru "auto" mode to decide whether to enable read-only
// UTF-8 Russian display by default. Non-Windows builds currently return
// false — this is a narrow Russian display-localization baseline, not a
// full locale framework.
bool    Sys_IsUILocaleRussian(void);

#if USE_AC_CLIENT
bool    Sys_GetAntiCheatAPI(void);
#endif

#ifndef _WIN32
bool    Sys_SetNonBlock(int fd, bool nb);
#endif

extern cvar_t   *sys_basedir;
extern cvar_t   *sys_libdir;
extern cvar_t   *sys_homedir;
