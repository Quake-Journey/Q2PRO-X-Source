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

#include "common/cmd.h"
#include "common/error.h"
#include "common/zone.h"
#include "shared/files.h"
#include "system/system.h"

#define MIN_LISTED_FILES    1024
#define MAX_LISTED_FILES    250000000
#define MAX_LISTED_DEPTH    8

// prevents integer overflows
#define MAX_LOADFILE            0x8001000   // 128 MiB + some slop

#define FS_Malloc(size)         Z_TagMalloc(size, TAG_FILESYSTEM)
#define FS_Mallocz(size)        Z_TagMallocz(size, TAG_FILESYSTEM)
#define FS_CopyString(string)   Z_TagCopyString(string, TAG_FILESYSTEM)
#define FS_LoadFile(path, buf)  FS_LoadFileEx(path, buf, 0, TAG_FILESYSTEM)
#define FS_FreeFile(buf)        Z_Free(buf)

// just regular malloc for now
#define FS_AllocTempMem(size)   FS_Malloc(size)
#define FS_FreeTempMem(buf)     Z_Free(buf)

// just regular caseless string comparison
#define FS_pathcmp      Q_strcasecmp
#define FS_pathcmpn     Q_strncasecmp

#define FS_HashPath(s, size)            Com_HashStringLen(s, SIZE_MAX, size)
#define FS_HashPathLen(s, len, size)    Com_HashStringLen(s, len, size)

void    FS_Init(void);
void    FS_Shutdown(void);
void    FS_Restart(bool total);
void    FS_AddConfigFiles(bool init);

#if USE_CLIENT
int FS_RenameFile(const char *from, const char *to);
/* Q2PRO-X: the native reason for the LAST atomic replacement, so a caller can
 * report why a config could not be written instead of a generic errno. */
const char *Q2PROX_FS_ReplaceErrorClass(unsigned long e);
void Q2PROX_FS_NoteReplaceResult(unsigned long e, const char *from, const char *to);
unsigned long Q2PROX_FS_LastReplaceError(const char **from, const char **to);
unsigned Q2PROX_FS_LastReplaceAttempts(void);

/* Internal production-transaction fixture seam.  It is not a cvar or console
 * interface: the client fixture selects one bounded fault immediately around a
 * write to its non-.cfg disposable target, then always resets it to NONE. */
typedef enum {
    Q2PX_CFG_FAULT_NONE = 0,
    Q2PX_CFG_FAULT_SHARING,
    Q2PX_CFG_FAULT_LOCK,
    Q2PX_CFG_FAULT_DENIED,
    Q2PX_CFG_FAULT_DISK_FULL,
} q2px_cfg_fault_t;
void Q2PROX_FS_TestCfgFaultSet(q2px_cfg_fault_t fault);

int FS_ReplaceFile(const char *from, const char *to);
/* Path-aware variants: `path_flags` selects the same root as
 * FS_OpenFile.  Pass FS_PATH_BASE for baseq2 targets, or 0 for the
 * current `fs_gamedir` (default).  The legacy `FS_RenameFile` /
 * `FS_ReplaceFile` are wrappers that pass 0. */
int FS_RenameFileEx(const char *from, const char *to, unsigned path_flags);
int FS_ReplaceFileEx(const char *from, const char *to, unsigned path_flags);
/* Atomic replace between two ABSOLUTE OS paths the caller already resolved.
 * Unlike every FS_* path above it does NOT re-resolve against `fs_gamedir`,
 * which is the point: a background job that owns the root it was submitted
 * with must publish into THAT root even if the mod changed meanwhile.  Config
 * files are refused here as everywhere else. */
int FS_ReplaceFileOsPath(const char *from_os, const char *to_os);
/* Q2PRO-X 2026-04-26: remove a real on-disk file under the homedir
 * baseq2/ (FS_PATH_BASE) or current fs_gamedir (0).  Best-effort —
 * intended for rotated-backup cleanup.  Returns 0 on success. */
int FS_RemoveFileEx(const char *path, unsigned path_flags);
/* Remove every Q2PRO-X-owned renderer/ANGLE shader binary from one exact
 * writable root while preserving non-shader resources in the same directory.
 * `path_flags` is FS_PATH_BASE or FS_PATH_GAME/current.  This is safe before
 * renderer initialization and is shared by the 1.5 startup migration and the
 * renderer's manual shader_cache_clear command. */
bool FS_Q2PROX_ClearShaderCache(unsigned path_flags,
                                int *removed_p, int *failed_p);
/* Ensure one exact writable root has completed the current shader-cache epoch
 * migration.  A per-epoch marker prevents repeat deletion on ordinary game or
 * map starts; it is published only after a successful clear. */
bool FS_Q2PROX_PrepareShaderCacheEpoch(unsigned path_flags, unsigned epoch,
                                       bool *migrated_p,
                                       int *removed_p, int *failed_p);
#endif

int FS_CreatePath(char *path);

int64_t FS_OpenFile(const char *filename, qhandle_t *f, unsigned mode);
/* Main-thread resolve. Worker owns fclose; obey returned PAK entry bounds. */
FILE *FS_OpenWorkerRead(const char *name, int64_t *offset, int64_t *length);
/* Q2PRO-X: read-only opener that BYPASSES FS_ValidatePath and
 * searches real on-disk search paths only (not packs). Intended
 * strictly for code that already knows a path is real — the demo
 * browser / index / player family is the expected caller, whose
 * relpaths came straight from FS_ListFiles on the same process.
 * Do NOT use as a general-purpose opener; it intentionally skips
 * the validation layer that protects every other callsite. */
int64_t FS_OpenFileTrustedReal(const char *filename, qhandle_t *f, unsigned mode);
int     FS_CloseFile(qhandle_t f);
qhandle_t FS_EasyOpenFile(char *buf, size_t size, unsigned mode,
                          const char *dir, const char *name, const char *ext);

/* Demo commands share current-mod-first discovery. mod/name forces one mod;
 * forced_mod also disambiguates a same-named subdirectory. The returned path
 * is mod-qualified and can be reopened after a filesystem switch. */
qhandle_t FS_OpenDemoFile(char *resolved, size_t size, const char *name,
                         const char *forced_mod, bool mvd_only, unsigned mode);
int64_t FS_OpenDemoPath(const char *resolved, qhandle_t *f, unsigned mode);
/* Exact catalog identity, including installation/home provenance. Reopens
 * through FS_OpenDemoPath/FS_OpenDemoFile without another basename search. */
bool FS_DemoSourcePath(char *out, size_t size, bool home,
                       const char *mod, const char *relative);
/* Worker-safe directory visitor: private stdio only, no engine handles, zone
 * allocation, mounted packs, cvars or console. NULL member polls cancellation.
 * Return false from the callback to stop; no member data is extracted. */
typedef bool (*fs_demo_archive_visit_t)(void *, const char *, int64_t);
bool FS_VisitDemoArchive(const char *path, fs_demo_archive_visit_t visit, void *arg);

#define FS_FileExistsEx(path, flags) \
    (FS_LoadFileEx(path, NULL, flags, TAG_FREE) != Q_ERR(ENOENT))
#define FS_FileExists(path) \
    FS_FileExistsEx(path, 0)

/*
 * Q2PRO-X 1.5 mod-config presets: resolve a user-entered relative config path
 * inside ONE EXACT mod root, including a mod that is NOT currently active.
 *
 * The ordinary search path only reaches baseq2 and the ACTIVE gamedir, so the
 * presets UI would otherwise have to build an OS path itself.  This keeps that
 * knowledge in the filesystem, honours the engine's own home-over-installation
 * precedence, and reports which root actually answered.
 *
 * `relpath` must already be a validated, normalised mod-relative qpath.
 * The check deliberately reuses the exact limits `Cmd_ExecuteFile` applies, so
 * a path that resolves here is a path the normal `exec` can really run:
 * a regular file, readable in full, with no embedded NUL, and smaller than
 * CMD_BUFFER_SIZE after the standard comment compression.
 */
typedef enum {
    FS_MODFILE_OK = 0,
    FS_MODFILE_INVALID,        // bad mod id or unsafe/oversized relative path
    FS_MODFILE_NOT_FOUND,      // nothing under either root
    FS_MODFILE_NOT_A_FILE,     // a directory or a non-regular entry
    FS_MODFILE_UNREADABLE,     // exists but could not be read in full
    FS_MODFILE_BINARY,         // embedded NUL: not an executable config
    FS_MODFILE_TOO_BIG         // would overflow the command buffer
} fs_modfile_t;

fs_modfile_t FS_ResolveModRelativeFile(const char *mod, const char *relpath,
                                       char *out_os_path, size_t out_size,
                                       bool *out_from_home);
/* Same exact-root resolver with a caller-owned execution-buffer limit. */
fs_modfile_t FS_ResolveModRelativeFileSized(const char *mod,
                                            const char *relpath,
                                            size_t max_exec_size,
                                            char *out_os_path,
                                            size_t out_size,
                                            bool *out_from_home);
const char *FS_ModFileResultName(fs_modfile_t r);

int FS_LoadFileForGame(const char *game, const char *path, void **out);
int FS_LoadFileEx(const char *path, void **buffer, unsigned flags, memtag_t tag);
// a NULL buffer will just return the file length without loading
// length < 0 indicates error

int FS_WriteFile(const char *path, const void *data, size_t len);

bool FS_EasyWriteFile(char *buf, size_t size, unsigned mode,
                      const char *dir, const char *name, const char *ext,
                      const void *data, size_t len);

int FS_Read(void *buffer, size_t len, qhandle_t f);
int FS_Write(const void *buffer, size_t len, qhandle_t f);
// properly handles partial reads

int FS_FPrintf(qhandle_t f, const char *format, ...) q_printf(2, 3);
int FS_ReadLine(qhandle_t f, char *buffer, size_t size);

int FS_Flush(qhandle_t f);

int64_t FS_Tell(qhandle_t f);
int FS_Seek(qhandle_t f, int64_t offset, int whence);

int64_t FS_Length(qhandle_t f);

bool FS_WildCmp(const char *filter, const char *string);
bool FS_ExtCmp(const char *extension, const char *string);

const char *FS_NextPath(const char *path);

#define FS_ReallocList(list, count) \
    Z_Realloc(list, Q_ALIGN(count, MIN_LISTED_FILES) * sizeof(void *))

void    **FS_ListFiles(const char *path, const char *filter, unsigned flags, int *count_p);
void    **FS_CopyList(void **list, int count);
file_info_t *FS_CopyInfo(const char *name, int64_t size, time_t ctime, time_t mtime);
void    FS_FreeList(void **list);
void    **FS_FinalizeList(listfiles_t *list);

size_t FS_NormalizePathBuffer(char *out, const char *in, size_t size);
#define FS_NormalizePath(path)  FS_NormalizePathBuffer(path, path, SIZE_MAX)

typedef enum {
    PATH_NOT_CHECKED = -1,  // never returned by FS_ValidatePath()
    PATH_INVALID = 0,
    PATH_VALID,
    PATH_MIXED_CASE
} path_valid_t;

path_valid_t FS_ValidatePath(const char *s);
void FS_CleanupPath(char *s);

#ifdef _WIN32
char *FS_ReplaceSeparators(char *s, int separator);
#endif

void FS_File_g(const char *path, const char *ext, unsigned flags, genctx_t *ctx);

FILE *Q_fopen(const char *path, const char *mode);

extern cvar_t   *fs_game;

extern char     fs_gamedir[];

/* True while FS_AddConfigFiles() runs as part of a mod switch.
 * Used by the cvar system to protect renderer/video cvars from ordinary mod
 * configs.  Managed Q2PRO-X config scopes remain authoritative. */
bool FS_IsGameSwitching(void);

/* Identity of the filesystem target that is physically mounted right now.
 * Unlike fs_game, this remains the outgoing target throughout the pre-switch
 * config flush and changes only when setup_game_paths commits the new mount. */
const char *FS_ActiveGame(void);
