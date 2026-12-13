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

#include "shared/shared.h"
#include "shared/list.h"
#include "common/common.h"
#include "common/cvar.h"
#include "common/demo_path.h"
#include "common/error.h"
#include "common/files.h"
#include "common/prompt.h"
#include "common/intreadwrite.h"
#include "common/async.h"
#include "system/system.h"
#include "client/client.h"
#include "server/server.h"
#include "format/pak.h"

#include <fcntl.h>

#if USE_ZLIB
#include <zlib.h>
#endif

/*
=============================================================================

QUAKE FILESYSTEM

- transparently merged from several sources
- relative to the single virtual root
- case insensitive at pakfiles level,
  but may be case sensitive at host OS level
- uses / as path separators internally

=============================================================================
*/

#define MAX_FILE_HANDLES    1024

#if USE_ZLIB
#define ZIP_BUFSIZE     (1 << 16)   // inflate in blocks of 64k
#define ZIP_MAXFILES    (1 << 20)   // 1 million files

#define ZIP_SIZELOCALHEADER         30
#define ZIP_SIZECENTRALHEADER       22
#define ZIP_SIZECENTRALDIRITEM      46
#define ZIP_SIZECENTRALLOCATOR64    20
#define ZIP_SIZECENTRALHEADER64     56

#define ZIP_LOCALHEADERMAGIC    0x04034b50
#define ZIP_CENTRALHEADERMAGIC  0x02014b50
#define ZIP_ENDHEADERMAGIC      0x06054b50
#define ZIP_ENDHEADER64MAGIC    0x06064b50
#define ZIP_LOCATOR64MAGIC      0x07064b50
#endif

#if USE_DEBUG
#define FS_DPrintf(...) \
    do { if (fs_debug && fs_debug->integer) \
        Com_LPrintf(PRINT_DEVELOPER, __VA_ARGS__); } while (0)
#else
#define FS_DPrintf(...)
#endif

#define FS_ERR_READ(fp) \
    (ferror(fp) ? Q_ERR_FAILURE : Q_ERR_UNEXPECTED_EOF)

#define FOR_EACH_SYMLINK(link, list) \
    LIST_FOR_EACH(symlink_t, link, list, entry)

#define FOR_EACH_SYMLINK_SAFE(link, next, list) \
    LIST_FOR_EACH_SAFE(symlink_t, link, next, list, entry)

#define IS_UNIQUE(file) \
    q_unlikely(!((file)->mode & FS_FLAG_LOADFILE))

//
// in memory
//

typedef enum {
    FS_FREE,
    FS_REAL,
    FS_PAK,
#if USE_ZLIB
    FS_ZIP,
    FS_GZ,
#endif
    FS_BAD
} filetype_t;

#if USE_ZLIB
typedef struct {
    z_stream    stream;
    int64_t     rest_in;
    byte        buffer[ZIP_BUFSIZE];
} zipstream_t;
#endif

typedef struct packfile_s {
    int64_t     filepos;
    int64_t     filelen;
#if USE_ZLIB
    int64_t     complen;
    uint16_t    compmtd;    // compression method, 0 (stored) or Z_DEFLATED
    bool        coherent;   // true if local file header has been checked
#endif
    uint8_t     namelen;
    uint32_t    nameofs;
    struct packfile_s *hash_next;
} packfile_t;

typedef struct {
    filetype_t  type;       // FS_PAK or FS_ZIP
    unsigned    refcount;   // for tracking pack users
    FILE        *fp;
    unsigned    num_files;
    unsigned    hash_size;
    packfile_t  *files;
    packfile_t  **file_hash;
    char        *names;
    char        filename[1];
} pack_t;

typedef struct searchpath_s {
    struct searchpath_s *next;
    pack_t      *pack;        // only one of filename / pack will be used
    unsigned    mode;
    char        filename[1];
} searchpath_t;

typedef struct {
    filetype_t  type;
    unsigned    mode;
    FILE        *fp;
#if USE_ZLIB
    void        *zfp;       // gzFile for FS_GZ or zipstream_t for FS_ZIP
#endif
    packfile_t  *entry;     // pack entry this handle is tied to
    pack_t      *pack;      // points to the pack entry is from
    int         error;      // stream error indicator from read/write operation
    int64_t     position;   // reading position for FS_PAK/FS_ZIP
    int64_t     length;     // total cached file length
} file_t;

typedef struct {
    list_t      entry;
    unsigned    targlen;
    unsigned    namelen;
    char        *target;
    char        name[1];
} symlink_t;

// these point to user home directory
char                fs_gamedir[MAX_OSPATH];
//static char       fs_basedir[MAX_OSPATH];

static searchpath_t *fs_searchpaths;
static searchpath_t *fs_base_searchpaths;

static list_t       fs_hard_links;
static list_t       fs_soft_links;

static file_t       fs_files[MAX_FILE_HANDLES];
static int          fs_num_files;

static bool         fs_non_uniq_open;

#if USE_DEBUG
static unsigned     fs_count_read;
static unsigned     fs_count_open;
static unsigned     fs_count_strcmp;
static unsigned     fs_count_strlwr;
#define FS_COUNT_READ       fs_count_read++
#define FS_COUNT_OPEN       fs_count_open++
#define FS_COUNT_STRCMP     fs_count_strcmp++
#define FS_COUNT_STRLWR     fs_count_strlwr++
#else
#define FS_COUNT_READ       (void)0
#define FS_COUNT_OPEN       (void)0
#define FS_COUNT_STRCMP     (void)0
#define FS_COUNT_STRLWR     (void)0
#endif

static cvar_t       *fs_autoexec;
static bool          fs_game_switching; /* true while mod-switch config load is active */
static char          fs_active_game[MAX_QPATH];

bool FS_IsGameSwitching(void) { return fs_game_switching; }
const char *FS_ActiveGame(void) { return fs_active_game; }

#if USE_DEBUG
static cvar_t       *fs_debug;
#endif

cvar_t              *fs_game;

#if USE_CLIENT
/* Set only for the duration of the in-binary cfg transaction fixture.  The
 * fixture target cannot contain `.cfg`, while the normal readonly backstop
 * remains active for every real config and sidecar path. */
static q2px_cfg_fault_t q2px_fs_test_cfg_fault;
#endif

#if USE_ZLIB
// local stream used for all file loads
static zipstream_t  fs_zipstream;

static void open_zip_file(file_t *file);
static void close_zip_file(file_t *file);
static int read_zip_file(file_t *file, void *buf, size_t len);
static int seek_zip_file(file_t *file, int64_t offset, int whence);
#endif

// for tracking users of pack_t instance
// allows FS to be restarted while reading something from pack
static pack_t *pack_get(pack_t *pack);
static void pack_put(pack_t *pack);
static pack_t *load_pak_file(const char *packfile);
#if USE_ZLIB
static pack_t *load_zip_file_ex(const char *packfile, size_t name_limit);
#endif

/*

All of Quake's data access is through a hierchal file system,
but the contents of the file system can be transparently merged from several sources.

The "base directory" is the path to the directory holding all game directories.
The base directory is only used during filesystem initialization.

The "game directory" is the first tree on the search path and directory that
all generated files (savegames, screenshots, demos, config files) will be saved to.

*/

#ifdef _WIN32
char *FS_ReplaceSeparators(char *s, int separator)
{
    char *p;

    p = s;
    while (*p) {
        if (*p == '/' || *p == '\\') {
            *p = separator;
        }
        p++;
    }

    return s;
}
#endif

static inline bool validate_char(int c)
{
    if (!Q_isprint(c))
        return false;

#ifdef _WIN32
    if (strchr("<>:\"|?*", c))
        return false;
#endif

    return true;
}

/*
================
FS_ValidatePath

Checks for bad (OS specific) and mixed case characters in path.
================
*/
path_valid_t FS_ValidatePath(const char *s)
{
    path_valid_t res = PATH_VALID;

    if (!*s)
        return PATH_INVALID;

    do {
        if (!validate_char(*s))
            return PATH_INVALID;

        if (Q_isupper(*s))
            res = PATH_MIXED_CASE;
    } while (*++s);

    return res;
}

void FS_CleanupPath(char *s)
{
    for (; *s; s++) {
        if (!validate_char(*s))
            *s = '_';
    }
}

/*
================
FS_NormalizePathBuffer

Simplifies the path, converting backslashes to slashes and removing ./ and ../
components, as well as duplicated slashes. Any leading/trailing slashes are
also stripped. Return value == size signifies overflow.

May operate in place if in == out.

    ///foo       -> foo
    foo/         -> foo
    foo\bar      -> foo/bar
    foo/..       -> <empty>
    foo/../bar   -> bar
    foo/./bar    -> foo/bar
    foo//bar     -> foo/bar
    ./foo        -> foo
================
*/
size_t FS_NormalizePathBuffer(char *out, const char *in, size_t size)
{
    char *start = out;
    uint32_t pre = '/';

    if (!size)
        return 0;

    while (1) {
        int c = *in++;

        if (c == '/' || c == '\\' || c == 0) {
            if ((pre & 0xffffff) == (('/' << 16) | ('.' << 8) | '.')) {
                if (out < start + 4) {
                    // can't go past root
                    out = start;
                    if (c == 0)
                        break;
                } else {
                    out -= 4;
                    while (out > start && *out != '/')
                        out--;
                    if (c == 0)
                        break;
                    if (out > start)
                        // keep the slash
                        out++;
                }
                pre = '/';
                continue;
            }

            if ((pre & 0xffff) == (('/' << 8) | '.')) {
                // eat the dot
                out--;
                if (c == 0) {
                    if (out > start)
                        // eat the slash
                        out--;
                    break;
                }
                pre = '/';
                continue;
            }

            if ((pre & 0xff) == '/') {
                if (c == 0) {
                    if (out > start)
                        // eat the slash
                        out--;
                    break;
                }
                continue;
            }

            if (c == 0)
                break;
            c = '/';
        }

        if (out - start == size - 1) {
            *out = 0;
            return size;
        }

        pre = (pre << 8) | c;
        *out++ = c;
    }

    *out = 0;
    return out - start;
}

// =============================================================================

static file_t *alloc_handle(qhandle_t *f)
{
    file_t *file;
    int i;

    for (i = 0, file = fs_files; i < fs_num_files; i++, file++)
        if (file->type == FS_FREE)
            break;

    if (i == fs_num_files) {
        if (fs_num_files == MAX_FILE_HANDLES)
            return NULL;
        fs_num_files++;
    }

    *f = i + 1;
    return file;
}

static file_t *file_for_handle(qhandle_t f)
{
    file_t *file;

    if (f < 1 || f > fs_num_files)
        return NULL;

    file = &fs_files[f - 1];
    if (file->type == FS_FREE)
        return NULL;

    return file;
}

// expects a buffer of at least MAX_OSPATH bytes!
static symlink_t *expand_links(const list_t *list, char *buffer, size_t *len_p)
{
    symlink_t   *link;
    size_t      namelen = *len_p;

    FOR_EACH_SYMLINK(link, list) {
        if (link->namelen > namelen) {
            continue;
        }
        if (!FS_pathcmpn(buffer, link->name, link->namelen)) {
            size_t newlen = namelen - link->namelen + link->targlen;

            if (newlen < MAX_OSPATH) {
                memmove(buffer + link->targlen, buffer + link->namelen,
                        namelen - link->namelen + 1);
                memcpy(buffer, link->target, link->targlen);
            }

            *len_p = newlen;
            return link;
        }
    }

    return NULL;
}

/*
================
FS_Length
================
*/
int64_t FS_Length(qhandle_t f)
{
    file_t *file = file_for_handle(f);

    if (!file)
        return Q_ERR(EBADF);

    if ((file->mode & FS_MODE_MASK) != FS_MODE_READ)
        return Q_ERR(EBADF);

    return file->length;
}

/*
============
FS_Tell
============
*/
int64_t FS_Tell(qhandle_t f)
{
    file_t *file = file_for_handle(f);
    int64_t ret;

    if (!file)
        return Q_ERR(EBADF);

    switch (file->type) {
    case FS_REAL:
        ret = os_ftell(file->fp);
        if (ret == -1) {
            return Q_ERRNO;
        }
        return ret;
    case FS_PAK:
        return file->position;
#if USE_ZLIB
    case FS_ZIP:
        return file->position;
    case FS_GZ:
        ret = gztell(file->zfp);
        if (ret == -1) {
            return Q_ERR_LIBRARY_ERROR;
        }
        return ret;
#endif
    default:
        Q_assert(!"bad file type");
        return 0;
    }
}

static int64_t get_seek_offset(const file_t *file, int64_t offset, int whence)
{
    switch (whence) {
    case SEEK_SET:
        if (offset < 0)
            return Q_ERR(EINVAL);
        return min(offset, file->length);
    case SEEK_CUR:
        if (offset < -file->position)
            return Q_ERR(EINVAL);
        return file->position + min(offset, file->length - file->position);
    case SEEK_END:
        return file->length;
    }

    return Q_ERR(EINVAL);
}

static int seek_pak_file(file_t *file, int64_t offset, int whence)
{
    packfile_t *entry = file->entry;

    offset = get_seek_offset(file, offset, whence);
    if (offset < 0)
        return offset;

    if (entry->filepos > INT64_MAX - offset)
        return Q_ERR(EOVERFLOW);

    if (os_fseek(file->fp, entry->filepos + offset, SEEK_SET))
        return Q_ERRNO;

    file->position = offset;
    return Q_ERR_SUCCESS;
}

/*
============
FS_Seek

Seeks to an absolute position within the file.
============
*/
int FS_Seek(qhandle_t f, int64_t offset, int whence)
{
    file_t *file = file_for_handle(f);

    if (!file)
        return Q_ERR(EBADF);

    switch (file->type) {
    case FS_REAL:
        if (os_fseek(file->fp, offset, whence)) {
            return Q_ERRNO;
        }
        return Q_ERR_SUCCESS;
    case FS_PAK:
        return seek_pak_file(file, offset, whence);
#if USE_ZLIB
    case FS_ZIP:
        return seek_zip_file(file, offset, whence);
    case FS_GZ:
        if (gzseek(file->zfp, offset, whence) == -1) {
            return Q_ERR_LIBRARY_ERROR;
        }
        return Q_ERR_SUCCESS;
#endif
    default:
        Q_assert(!"bad file type");
        return 0;
    }
}

/*
============
FS_CreatePath

Creates any directories needed to store the given filename.
Expects a fully qualified, normalized system path (i.e. with / separators).
============
*/
int FS_CreatePath(char *path)
{
    char *ofs;
    int ret;

    ofs = path;

#ifdef _WIN32
    // check for UNC path and skip "//computer/share/" part
    if (*path == '/' && path[1] == '/') {
        char *p;

        p = strchr(path + 2, '/');
        if (p) {
            p = strchr(p + 1, '/');
            if (p) {
                ofs = p + 1;
            }
        }
    } else if (Q_isalpha(*path) && path[1] == ':') {
        ofs = path + 2; // skip drive part
    }
#endif

    // skip leading slash(es)
    for (; *ofs == '/'; ofs++)
        ;

    for (; *ofs; ofs++) {
        if (*ofs == '/') {
            // create the directory
            *ofs = 0;
            ret = os_mkdir(path);
            *ofs = '/';
            if (ret == -1) {
                int err = Q_ERRNO;
                if (err != Q_ERR(EEXIST))
                    return err;
            }
        }
    }

    return Q_ERR_SUCCESS;
}

/*
==============
FS_CloseFile
==============
*/
int FS_CloseFile(qhandle_t f)
{
    file_t *file = file_for_handle(f);
    int ret;

    if (!file)
        return Q_ERR(EBADF);

    ret = file->error;
    switch (file->type) {
    case FS_REAL:
        if (fclose(file->fp))
            ret = Q_ERRNO;
        break;
    case FS_PAK:
        if (IS_UNIQUE(file)) {
            fclose(file->fp);
            pack_put(file->pack);
        } else {
            fs_non_uniq_open = false;
        }
        break;
#if USE_ZLIB
    case FS_GZ:
        if (gzclose(file->zfp))
            ret = Q_ERR_LIBRARY_ERROR;
        break;
    case FS_ZIP:
        if (IS_UNIQUE(file)) {
            close_zip_file(file);
            pack_put(file->pack);
        } else {
            fs_non_uniq_open = false;
        }
        break;
#endif
    default:
        Q_assert(!"bad file type");
    }

    memset(file, 0, sizeof(*file));
    return ret;
}

FILE *FS_OpenWorkerRead(const char *name, int64_t *offset, int64_t *length)
{
    qhandle_t h = 0;
    if (FS_OpenFile(name, &h, FS_MODE_READ) < 0) return NULL;
    file_t *f = file_for_handle(h);
    FILE *result = NULL;
    if (f && (f->type == FS_REAL || f->type == FS_PAK)) {
        *offset = f->type == FS_PAK ? f->entry->filepos : 0;
        *length = f->length;
#ifdef _WIN32
        int fd = _dup(_fileno(f->fp));
        if (fd >= 0) { result = _fdopen(fd, "rb"); if (!result) _close(fd); }
#else
        int fd = dup(fileno(f->fp));
        if (fd >= 0) { result = fdopen(fd, "rb"); if (!result) close(fd); }
#endif
    }
    FS_CloseFile(h);
    return result;
}

static int get_path_info(const char *path, file_info_t *info)
{
    Q_STATBUF st;

    if (os_stat(path, &st) == -1)
        return Q_ERRNO;

    if (Q_ISDIR(st.st_mode))
        return Q_ERR(EISDIR);

    if (!Q_ISREG(st.st_mode))
        return Q_ERR_FILE_NOT_REGULAR;

    if (info) {
        info->size = st.st_size;
        info->ctime = st.st_ctime;
        info->mtime = st.st_mtime;
    }

    return Q_ERR_SUCCESS;
}

static int get_fp_info(FILE *fp, file_info_t *info)
{
    Q_STATBUF st;
    int fd;

    fd = os_fileno(fp);
    if (fd == -1)
        return Q_ERRNO;

    if (os_fstat(fd, &st) == -1)
        return Q_ERRNO;

    if (Q_ISDIR(st.st_mode))
        return Q_ERR(EISDIR);

    if (!Q_ISREG(st.st_mode))
        return Q_ERR_FILE_NOT_REGULAR;

    if (info) {
        info->size = st.st_size;
        info->ctime = st.st_ctime;
        info->mtime = st.st_mtime;
    }

    return Q_ERR_SUCCESS;
}

FILE *Q_fopen(const char *path, const char *mode)
{
#ifdef _WIN32
    if (mode[0] == 'w' && mode[1] == 'x') {
        /* Q2PRO-X 2026-06-10: _S_IREAD/_S_IWRITE used to be OR'ed into FLAGS
         * here, but they are PMODE bits (_S_IWRITE even aliases _O_NOINHERIT,
         * 0x80) — and _open() is variadic, so with _O_CREAT and no third
         * argument the CRT read pmode from a GARBAGE register: whenever the
         * leftover lacked the 0x80 write bit, the file was CREATED with
         * FILE_ATTRIBUTE_READONLY (the returned handle still wrote fine).
         * That intermittently made every "wx"-created file (auto-numbered
         * screenshots etc.) read-only on disk: reopen-by-name then failed
         * with ACCESS_DENIED and remove() left undeletable corpses (HDR-6C
         * screenshotjxr field failure).  Pass pmode explicitly; keep
         * _O_NOINHERIT which the old code was accidentally setting. */
        int flags = _O_WRONLY | _O_CREAT | _O_EXCL | _O_NOINHERIT;
        int fd;
        FILE *fp;

        if (mode[2] == 'b')
            flags |= _O_BINARY;

        fd = _open(path, flags, _S_IREAD | _S_IWRITE);
        if (fd == -1)
            return NULL;

        fp = _fdopen(fd, (flags & _O_BINARY) ? "wb" : "w");
        if (fp == NULL)
            _close(fd);

        return fp;
    }
#endif

    return fopen(path, mode);
}

static int64_t open_file_write_real(file_t *file, const char *fullpath, const char *mode_str)
{
    FILE *fp;
    int64_t pos = 0;
    int ret;

    fp = Q_fopen(fullpath, mode_str);
    if (!fp)
        return Q_ERRNO;

#ifndef _WIN32
    // check if this is a regular file
    ret = get_fp_info(fp, NULL);
    if (ret) {
        goto fail;
    }
#endif

    switch (file->mode & FS_BUF_MASK) {
    case FS_BUF_NONE:
        // make it unbuffered
        setvbuf(fp, NULL, _IONBF, BUFSIZ);
        break;
    case FS_BUF_LINE:
        // make it line buffered
        setvbuf(fp, NULL, _IOLBF, BUFSIZ);
        break;
    case FS_BUF_FULL:
        // make it fully buffered
        setvbuf(fp, NULL, _IOFBF, BUFSIZ);
        break;
    default:
        // use default mode (normally fully buffered)
        break;
    }

    switch (file->mode & FS_MODE_MASK) {
    case FS_MODE_RDWR:
        // seek to the end of file for appending
        if (os_fseek(fp, 0, SEEK_END)) {
            ret = Q_ERRNO;
            goto fail;
        }
        // fall through
    case FS_MODE_APPEND:
        // get current position
        pos = os_ftell(fp);
        if (pos == -1) {
            ret = Q_ERRNO;
            goto fail;
        }
    }

    file->type = FS_REAL;
    file->fp = fp;
    file->error = Q_ERR_SUCCESS;
    return pos;

fail:
    fclose(fp);
    return ret;
}

static int64_t open_file_write_gzip(file_t *file, const char *fullpath, const char *mode_str)
{
#if USE_ZLIB
    void *zfp = gzopen(fullpath, mode_str);
    if (!zfp)
        return Q_ERR_LIBRARY_ERROR;

    file->type = FS_GZ;
    file->zfp = zfp;
    file->error = Q_ERR_SUCCESS;
    return 0;
#else
    return Q_ERR(ENOSYS);
#endif
}

static int64_t open_file_write(file_t *file, const char *name)
{
    char normalized[MAX_OSPATH], fullpath[MAX_OSPATH];
    char mode_str[8];
    size_t len;
    int64_t pos;
    int ret;

    // normalize the path
    if (FS_NormalizePathBuffer(normalized, name, sizeof(normalized)) >= sizeof(normalized)) {
        return Q_ERR(ENAMETOOLONG);
    }

    // check for bad characters
    if (!FS_ValidatePath(normalized)) {
        ret = Q_ERR_INVALID_PATH;
        goto fail;
    }

    // expand the path
    if ((file->mode & FS_PATH_MASK) == FS_PATH_BASE) {
        if (sys_homedir->string[0]) {
            len = Q_concat(fullpath, sizeof(fullpath),
                           sys_homedir->string, "/" BASEGAME "/", normalized);
        } else {
            len = Q_concat(fullpath, sizeof(fullpath),
                           sys_basedir->string, "/" BASEGAME "/", normalized);
        }
    } else {
        len = Q_concat(fullpath, sizeof(fullpath), fs_gamedir, "/", normalized);
    }
    if (len >= sizeof(fullpath)) {
        ret = Q_ERR(ENAMETOOLONG);
        goto fail;
    }

    ret = FS_CreatePath(fullpath);
    if (ret) {
        goto fail;
    }

    switch (file->mode & FS_MODE_MASK) {
    case FS_MODE_APPEND:
        strcpy(mode_str, "a");
        break;
    case FS_MODE_WRITE:
        strcpy(mode_str, "w");
        if (file->mode & FS_FLAG_EXCL)
            strcat(mode_str, "x");
        break;
    case FS_MODE_RDWR:
        // this mode is only used by client downloading code
        // similar to FS_MODE_APPEND, but does not create
        // the file if it does not exist
        strcpy(mode_str, "r+");
        break;
    default:
        Q_assert(!"bad mode");
    }

    // open in binary mode by default
    if (!(file->mode & FS_FLAG_TEXT))
        strcat(mode_str, "b");

    if (file->mode & FS_FLAG_GZIP)
        pos = open_file_write_gzip(file, fullpath, mode_str);
    else
        pos = open_file_write_real(file, fullpath, mode_str);

    if (pos < 0) {
        ret = pos;
        goto fail;
    }

    FS_DPrintf("%s: %s: %"PRId64" bytes\n", __func__, fullpath, pos);
    return pos;

fail:
    FS_DPrintf("%s: %s: %s\n", __func__, normalized, Q_ErrorString(ret));
    return ret;
}

#if USE_ZLIB

static int check_header_coherency(FILE *fp, packfile_t *entry)
{
    unsigned ofs, flags, comp_mtd, comp_len, file_len, name_size, xtra_size;
    byte header[ZIP_SIZELOCALHEADER];

    if (entry->coherent)
        return Q_ERR_SUCCESS;

    if (entry->filelen < 0 || entry->complen < 0 || entry->filepos < 0)
        return Q_ERR_NOT_COHERENT;
    if (entry->compmtd == 0 && entry->filelen != entry->complen)
        return Q_ERR_NOT_COHERENT;
    if (entry->compmtd != 0 && entry->compmtd != Z_DEFLATED)
        return Q_ERR_BAD_COMPRESSION;

    if (os_fseek(fp, entry->filepos, SEEK_SET))
        return Q_ERRNO;
    if (!fread(header, sizeof(header), 1, fp))
        return FS_ERR_READ(fp);

    // check the magic
    if (RL32(&header[0]) != ZIP_LOCALHEADERMAGIC)
        return Q_ERR_NOT_COHERENT;

    flags     = RL16(&header[ 6]);
    comp_mtd  = RL16(&header[ 8]);
    comp_len  = RL32(&header[18]);
    file_len  = RL32(&header[22]);
    name_size = RL16(&header[26]);
    xtra_size = RL16(&header[28]);

    if (comp_mtd != entry->compmtd)
        return Q_ERR_NOT_COHERENT;

    // bit 3 tells that file lengths were not known
    // at the time local header was written, so don't check them
    if (!(flags & 8)) {
        if (comp_len != UINT32_MAX && comp_len != entry->complen)
            return Q_ERR_NOT_COHERENT;
        if (file_len != UINT32_MAX && file_len != entry->filelen)
            return Q_ERR_NOT_COHERENT;
    }

    ofs = ZIP_SIZELOCALHEADER + name_size + xtra_size;
    if (entry->filepos > INT64_MAX - ofs)
        return Q_ERR(EOVERFLOW);

    entry->filepos += ofs;
    entry->coherent = true;
    return Q_ERR_SUCCESS;
}

static voidpf FS_zalloc(voidpf opaque, uInt items, uInt size)
{
    return FS_Malloc((size_t)items * size);
}

static void FS_zfree(voidpf opaque, voidpf address)
{
    Z_Free(address);
}

static void open_zip_file(file_t *file)
{
    zipstream_t *s;
    z_streamp z;

    if (IS_UNIQUE(file)) {
        s = FS_Malloc(sizeof(*s));
        memset(&s->stream, 0, sizeof(s->stream));
    } else {
        s = &fs_zipstream;
    }

    z = &s->stream;
    if (z->state) {
        // already initialized, just reset
        inflateReset(z);
    } else {
        z->zalloc = FS_zalloc;
        z->zfree = FS_zfree;
        Q_assert(inflateInit2(z, -MAX_WBITS) == Z_OK);
    }

    z->avail_in = z->avail_out = 0;
    z->next_in = z->next_out = NULL;

    s->rest_in = file->entry->complen;
    file->zfp = s;
}

// only called for unique handles
static void close_zip_file(file_t *file)
{
    zipstream_t *s = file->zfp;

    inflateEnd(&s->stream);
    Z_Free(s);

    fclose(file->fp);
}

static int read_zip_file(file_t *file, void *buf, size_t len)
{
    zipstream_t *s = file->zfp;
    z_streamp z = &s->stream;
    size_t block, result;
    int ret;

    Q_assert(file->position <= file->length);

    len = min(len, file->length - file->position);
    if (!len) {
        return 0;
    }

    z->next_out = buf;
    z->avail_out = (uInt)len;

    do {
        if (!z->avail_in) {
            if (!s->rest_in) {
                break;
            }

            // fill in the temp buffer
            block = min(s->rest_in, ZIP_BUFSIZE);
            result = fread(s->buffer, 1, block, file->fp);
            if (result != block) {
                file->error = FS_ERR_READ(file->fp);
                if (!result) {
                    break;
                }
            }

            s->rest_in -= result;
            z->next_in = s->buffer;
            z->avail_in = result;
        }

        ret = inflate(z, Z_SYNC_FLUSH);
        if (ret == Z_STREAM_END) {
            break;
        }
        if (ret != Z_OK) {
            file->error = Q_ERR_INFLATE_FAILED;
            break;
        }
        if (file->error) {
            break;
        }
    } while (z->avail_out);

    len -= z->avail_out;
    file->position += len;

    if (file->error && len == 0) {
        return file->error;
    }

    return len;
}

static int seek_zip_file(file_t *file, int64_t offset, int whence)
{
    packfile_t *entry = file->entry;
    zipstream_t *s = file->zfp;
    z_streamp z = &s->stream;

    offset = get_seek_offset(file, offset, whence);
    if (offset < 0)
        return offset;

    if (offset < file->position) {
        if (os_fseek(file->fp, entry->filepos, SEEK_SET))
            return Q_ERRNO;

        inflateReset(z);

        z->avail_in = z->avail_out = 0;
        z->next_in = z->next_out = NULL;

        s->rest_in = entry->complen;
        file->position = 0;
    }

    while (file->position < offset) {
        byte buf[ZIP_BUFSIZE];

        int len = min(offset - file->position, sizeof(buf));
        int ret = read_zip_file(file, buf, len);
        if (ret < 0)
            return ret;
        if (ret == 0)
            break;  // hit Z_STREAM_END early?
    }

    return Q_ERR_SUCCESS;
}

#define entry_compmtd(entry)  ((entry)->compmtd)
#else
#define entry_compmtd(entry)  0
#endif

// open a new file on the pakfile
static int64_t open_from_pack(file_t *file, pack_t *pack, packfile_t *entry)
{
    FILE *fp;
    int ret;

    if (IS_UNIQUE(file)) {
        fp = fopen(pack->filename, "rb");
        if (!fp) {
            ret = Q_ERRNO;
            goto fail1;
        }
    } else {
        if (fs_non_uniq_open) {
            ret = Q_ERR(EBUSY);
            goto fail1;
        }
        fp = pack->fp;
        clearerr(fp);
    }

#if USE_ZLIB
    if (pack->type == FS_ZIP) {
        ret = check_header_coherency(fp, entry);
        if (ret) {
            goto fail2;
        }
    }
#endif

    if ((file->mode & FS_FLAG_DEFLATE) && !entry_compmtd(entry)) {
        ret = Q_ERR_BAD_COMPRESSION;
        goto fail2;
    }

    if (os_fseek(fp, entry->filepos, SEEK_SET)) {
        ret = Q_ERRNO;
        goto fail2;
    }

    file->type = pack->type;
    file->fp = fp;
    file->entry = entry;
    file->pack = pack;
    file->error = Q_ERR_SUCCESS;
    file->position = 0;
    file->length = entry->filelen;

#if USE_ZLIB
    if (pack->type == FS_ZIP) {
        if (file->mode & FS_FLAG_DEFLATE) {
            // server wants raw deflated data for downloads
            file->type = FS_PAK;
            file->length = entry->complen;
        } else if (entry->compmtd) {
            open_zip_file(file);
        } else {
            // stored, just pretend it's a packfile
            file->type = FS_PAK;
        }
    }
#endif

    if (IS_UNIQUE(file)) {
        // reference source pak
        pack_get(pack);
    } else {
        fs_non_uniq_open = true;
    }

    FS_DPrintf("%s: %s/%s: %"PRId64" bytes\n",
               __func__, pack->filename, pack->names + entry->nameofs, file->length);

    return file->length;

fail2:
    if (IS_UNIQUE(file)) {
        fclose(fp);
    }
fail1:
    FS_DPrintf("%s: %s/%s: %s\n", __func__, pack->filename, pack->names + entry->nameofs, Q_ErrorString(ret));
    return ret;
}

#if USE_ZLIB
static int check_for_gzip(file_t *file, const char *fullpath)
{
    uint32_t magic, length;
    void *zfp;

    // should have at least 10 bytes of header and 8 bytes of trailer
    if (file->length < 18) {
        return 0;
    }

    // read magic
    if (!fread(&magic, sizeof(magic), 1, file->fp)) {
        return FS_ERR_READ(file->fp);
    }

    // check for gzip header
    if ((LittleLong(magic) & 0xe0ffffff) != 0x00088b1f) {
        // rewind back to beginning
        if (os_fseek(file->fp, 0, SEEK_SET)) {
            return Q_ERRNO;
        }
        return 0;
    }

    // seek to the trailer
    if (os_fseek(file->fp, -4, SEEK_END)) {
        return Q_ERRNO;
    }

    // read uncompressed length
    if (!fread(&length, sizeof(length), 1, file->fp)) {
        return FS_ERR_READ(file->fp);
    }

    zfp = gzopen(fullpath, "rb");
    if (!zfp) {
        return Q_ERR_LIBRARY_ERROR;
    }

    file->type = FS_GZ;
    file->fp = NULL;
    file->zfp = zfp;
    file->length = LittleLong(length);
    return 1;
}
#endif

static int64_t open_from_disk(file_t *file, const char *fullpath)
{
    FILE *fp;
    file_info_t info;
    int ret;

    FS_COUNT_OPEN;

    fp = fopen(fullpath, "rb");
    if (!fp) {
        ret = Q_ERRNO;
        goto fail;
    }

    ret = get_fp_info(fp, &info);
    if (ret) {
        fclose(fp);
        goto fail;
    }

    if (file->mode & FS_FLAG_DEFLATE) {
        fclose(fp);
        ret = Q_ERR_BAD_COMPRESSION;
        goto fail;
    }

    file->type = FS_REAL;
    file->fp = fp;
    file->error = Q_ERR_SUCCESS;
    file->length = info.size;

#if USE_ZLIB
    if (file->mode & FS_FLAG_GZIP) {
        ret = check_for_gzip(file, fullpath);
        if (ret) {
            fclose(fp);
            if (ret < 0) {
                memset(file, 0, sizeof(*file));
                goto fail;
            }
        }
    }
#endif

    FS_DPrintf("%s: %s: %"PRId64" bytes\n", __func__, fullpath, file->length);
    return file->length;

fail:
    if (ret != Q_ERR(ENOENT))
        FS_DPrintf("%s: %s: %s\n", __func__, fullpath, Q_ErrorString(ret));
    return ret;
}

// Finds the file in the search path.
// Fills file_t and returns file length.
// Used for streaming data out of either a pak file or a separate file.
static int64_t open_file_read(file_t *file, const char *normalized, size_t namelen, searchpath_t *paths)
{
    char            fullpath[MAX_OSPATH];
    searchpath_t    *search;
    pack_t          *pak;
    unsigned        hash;
    packfile_t      *entry;
    int64_t         ret;
    path_valid_t    valid;

    FS_COUNT_READ;

    if (!namelen)
        return Q_ERR_INVALID_PATH;

    hash = FS_HashPath(normalized, 0);

    valid = PATH_NOT_CHECKED;

// search through the path, one element at a time
    for (search = paths; search; search = search->next) {
        if ((file->mode & search->mode & FS_PATH_MASK) == 0 ||
            (file->mode & search->mode & FS_DIR_MASK ) == 0) {
            continue;
        }

        // is the element a pak file?
        if (search->pack) {
            if ((file->mode & FS_TYPE_MASK) == FS_TYPE_REAL) {
                continue;
            }
            // don't bother searching in paks if length exceedes MAX_QPATH
            if (namelen >= MAX_QPATH) {
                continue;
            }
            pak = search->pack;
            // look through all the pak file elements
            entry = pak->file_hash[hash & (pak->hash_size - 1)];
            for (; entry; entry = entry->hash_next) {
                if (entry->namelen != namelen) {
                    continue;
                }
                FS_COUNT_STRCMP;
                if (!FS_pathcmp(pak->names + entry->nameofs, normalized)) {
                    // found it!
                    return open_from_pack(file, pak, entry);
                }
            }
        } else {
            if ((file->mode & FS_TYPE_MASK) == FS_TYPE_PAK) {
                continue;
            }
            // don't error out immediately if the path is found to be invalid,
            // just stop looking for it in directory tree but continue to search
            // for it in packs, to give broken maps or mods a chance to work
            if (valid == PATH_NOT_CHECKED) {
                valid = FS_ValidatePath(normalized);
            }
            if (valid == PATH_INVALID) {
                continue;
            }
            // check a file in the directory tree
            if (Q_concat(fullpath, sizeof(fullpath), search->filename,
                         "/", normalized) >= sizeof(fullpath)) {
                ret = Q_ERR(ENAMETOOLONG);
                goto fail;
            }

            ret = open_from_disk(file, fullpath);
            if (ret != Q_ERR(ENOENT))
                return ret;

#ifndef _WIN32
            if (valid == PATH_MIXED_CASE) {
                // convert to lower case and retry
                FS_COUNT_STRLWR;
                Q_strlwr(fullpath + strlen(search->filename) + 1);
                ret = open_from_disk(file, fullpath);
                if (ret != Q_ERR(ENOENT))
                    return ret;
            }
#endif
        }
    }

    // return error if path was checked and found to be invalid
    ret = valid ? Q_ERR(ENOENT) : Q_ERR_INVALID_PATH;

fail:
    FS_DPrintf("%s: %s: %s\n", __func__, normalized, Q_ErrorString(ret));
    return ret;
}

// Normalizes quake path, expands symlinks
static int64_t expand_open_file_read(file_t *file, const char *name, searchpath_t *paths)
{
    char        normalized[MAX_OSPATH];
    int64_t     ret;
    size_t      namelen;

// normalize path
    namelen = FS_NormalizePathBuffer(normalized, name, MAX_OSPATH);
    if (namelen >= MAX_OSPATH) {
        return Q_ERR(ENAMETOOLONG);
    }

// expand hard symlinks
    if (expand_links(&fs_hard_links, normalized, &namelen) && namelen >= MAX_OSPATH) {
        return Q_ERR(ENAMETOOLONG);
    }

    ret = open_file_read(file, normalized, namelen, paths);
    if (ret == Q_ERR(ENOENT)) {
// expand soft symlinks
        if (expand_links(&fs_soft_links, normalized, &namelen)) {
            if (namelen >= MAX_OSPATH) {
                return Q_ERR(ENAMETOOLONG);
            }
            ret = open_file_read(file, normalized, namelen, paths);
        }
    }

    return ret;
}

static int read_pak_file(file_t *file, void *buf, size_t len)
{
    size_t result;

    Q_assert(file->position <= file->length);

    len = min(len, file->length - file->position);
    if (!len) {
        return 0;
    }

    result = fread(buf, 1, len, file->fp);
    if (result != len) {
        file->error = FS_ERR_READ(file->fp);
        if (!result) {
            return file->error;
        }
    }

    file->position += result;
    return result;
}

static int read_phys_file(file_t *file, void *buf, size_t len)
{
    size_t result;

    result = fread(buf, 1, len, file->fp);
    if (result != len && ferror(file->fp)) {
        file->error = Q_ERR_FAILURE;
        if (!result) {
            return file->error;
        }
    }

    return result;
}

/*
=================
FS_Read
=================
*/
int FS_Read(void *buf, size_t len, qhandle_t f)
{
    file_t *file = file_for_handle(f);
#if USE_ZLIB
    int ret;
#endif

    if (!file)
        return Q_ERR(EBADF);

    if ((file->mode & FS_MODE_MASK) != FS_MODE_READ)
        return Q_ERR(EBADF);

    // can't continue after error
    if (file->error)
        return file->error;

    if (len > INT_MAX)
        return Q_ERR(EINVAL);

    if (len == 0)
        return 0;

    switch (file->type) {
    case FS_REAL:
        return read_phys_file(file, buf, len);
    case FS_PAK:
        return read_pak_file(file, buf, len);
#if USE_ZLIB
    case FS_GZ:
        ret = gzread(file->zfp, buf, len);
        if (ret < 0) {
            return Q_ERR_LIBRARY_ERROR;
        }
        return ret;
    case FS_ZIP:
        return read_zip_file(file, buf, len);
#endif
    default:
        Q_assert(!"bad file type");
        return 0;
    }
}

int FS_ReadLine(qhandle_t f, char *buffer, size_t size)
{
    file_t *file = file_for_handle(f);
    char *s;

    if (!file)
        return Q_ERR(EBADF);

    if ((file->mode & FS_MODE_MASK) != FS_MODE_READ)
        return Q_ERR(EBADF);

    if (size < 1 || size > INT_MAX)
        return Q_ERR(EINVAL);

    *buffer = 0;

    switch (file->type) {
    case FS_REAL:
        s = fgets(buffer, size, file->fp);
        if (!s)
            return ferror(file->fp) ? Q_ERR_FAILURE : 0;
        break;
#if USE_ZLIB
    case FS_GZ:
        s = gzgets(file->zfp, buffer, size);
        if (!s)
            return 0;
        break;
#endif
    default:
        return Q_ERR(ENOSYS);
    }

    return strlen(s);
}

int FS_Flush(qhandle_t f)
{
    file_t *file = file_for_handle(f);
    int ret = Q_ERR_SUCCESS;

    if (!file)
        return Q_ERR(EBADF);

    if ((file->mode & FS_MODE_MASK) == FS_MODE_READ)
        return Q_ERR(EBADF);

    switch (file->type) {
    case FS_REAL:
        if (fflush(file->fp))
            ret = Q_ERRNO;
        break;
#if USE_ZLIB
    case FS_GZ:
        if (gzflush(file->zfp, Z_SYNC_FLUSH))
            ret = Q_ERR_LIBRARY_ERROR;
        break;
#endif
    default:
        Q_assert(!"bad file type");
    }

    return ret;
}

/*
=================
FS_Write
=================
*/
int FS_Write(const void *buf, size_t len, qhandle_t f)
{
    file_t  *file = file_for_handle(f);

    if (!file)
        return Q_ERR(EBADF);

    if ((file->mode & FS_MODE_MASK) == FS_MODE_READ)
        return Q_ERR(EBADF);

    // can't continue after error
    if (file->error)
        return file->error;

    if (len > INT_MAX)
        return Q_ERR(EINVAL);

    if (len == 0)
        return 0;

#if USE_CLIENT
    if (q2px_fs_test_cfg_fault == Q2PX_CFG_FAULT_DISK_FULL &&
        file->type == FS_REAL) {
        file->error = Q_ERR(ENOSPC);
        return file->error;
    }
#endif

    switch (file->type) {
    case FS_REAL:
        if (fwrite(buf, 1, len, file->fp) != len) {
            file->error = Q_ERR_FAILURE;
            return file->error;
        }
        break;
#if USE_ZLIB
    case FS_GZ:
        if (gzwrite(file->zfp, buf, len) != len) {
            file->error = Q_ERR_LIBRARY_ERROR;
            return file->error;
        }
        break;
#endif
    default:
        Q_assert(!"bad file type");
    }

    return len;
}

static unsigned default_lookup_flags(unsigned flags)
{
    // A mod's final save runs after the game cvar changes but before the
    // old search paths are replaced. Keep explicit GAME lookups local then.
    if (!(flags & FS_PATH_MASK) || !*FS_ActiveGame())
        flags |= FS_PATH_MASK;

    if (!(flags & FS_DIR_MASK) || !sys_homedir->string[0])
        flags |= FS_DIR_MASK;

    return flags;
}

/* Treat the live target, atomic temp (`.cfg.tmp`) and backup/rejected sidecars
 * (`.cfg.bak`, `.cfg.rejected-*`) as one protected config family.  This is the
 * filesystem backstop: future config writers remain safe even if they forget
 * a higher-level client guard. */
static bool fs_config_write_path_(const char *path)
{
    const char *p = path;

    while (p && (p = Q_stristr(p, ".cfg")) != NULL) {
        char after = p[4];
        if (!after || after == '.')
            return true;
        p += 4;
    }
    return false;
}

static bool fs_config_write_blocked_(const char *path)
{
    static bool notice_printed;

    if (!Com_ConfigWriteProtected() || !fs_config_write_path_(path))
        return false;

    if (!notice_printed) {
        Com_WPrintf("Q2PRO-X config write protection blocked mutation of "
                    "\"%s\".\n", path);
        notice_printed = true;
    }
    return true;
}

/*
============
FS_OpenFile
============
*/
int64_t FS_OpenFile(const char *name, qhandle_t *f, unsigned mode)
{
    file_t *file;
    qhandle_t handle;
    int64_t ret;

    Q_assert(name);
    Q_assert(f);

    *f = 0;

    if (!fs_searchpaths) {
        return Q_ERR(EAGAIN); // not yet initialized
    }

    if ((mode & FS_MODE_MASK) != FS_MODE_READ
        && fs_config_write_blocked_(name))
        return Q_ERR(EPERM);

    // allocate new file handle
    file = alloc_handle(&handle);
    if (!file) {
        return Q_ERR(EMFILE);
    }

    file->mode = default_lookup_flags(mode);

    if ((mode & FS_MODE_MASK) == FS_MODE_READ) {
        ret = expand_open_file_read(file, name, fs_searchpaths);
    } else {
        ret = open_file_write(file, name);
    }

    if (ret >= 0) {
        *f = handle;
    }

    return ret;
}

/*
============
FS_OpenFileTrustedReal

Read-only companion to FS_OpenFile that BYPASSES FS_ValidatePath
and searches ONLY real on-disk search paths (not packs).

Use case: a caller that already knows the path bytes are real
(e.g. they came from FS_ListFiles on the same process, so the OS
happily listed them) but are rejected by FS_ValidatePath because
they include high-byte / non-ASCII bytes outside Q_isprint's
ASCII-32..126 range.

Intentionally narrow — must only be used by code paths that
have a legitimate reason to trust the caller-provided bytes
(the demo index / demo browser / demo player family in
practice). Do NOT use for general-purpose FS I/O; that would
defeat the validation layer everywhere else.

Mode flags accepted: standard FS_MODE_READ semantics plus
FS_FLAG_GZIP (transparent gzip). FS_TYPE_* is forced to
FS_TYPE_REAL to prevent silent fallback into pack sources.
============
*/
int64_t FS_OpenFileTrustedReal(const char *name, qhandle_t *f, unsigned mode)
{
    char            normalized[MAX_OSPATH];
    char            fullpath[MAX_OSPATH];
    size_t          namelen;
    file_t          *file;
    qhandle_t       handle;
    int64_t         ret = Q_ERR(ENOENT);
    searchpath_t    *search;

    Q_assert(name);
    Q_assert(f);
    *f = 0;

    if (!fs_searchpaths)
        return Q_ERR(EAGAIN);

    if ((mode & FS_MODE_MASK) != FS_MODE_READ)
        return Q_ERR_INVALID_PATH;

    namelen = FS_NormalizePathBuffer(normalized, name, sizeof(normalized));
    if (namelen >= sizeof(normalized))
        return Q_ERR(ENAMETOOLONG);
    if (!namelen)
        return Q_ERR_INVALID_PATH;

    file = alloc_handle(&handle);
    if (!file)
        return Q_ERR(EMFILE);

    /* Force real-disk lookup so we never silently fall through
     * into a pack that happens to carry the same relpath. */
    mode = (mode & ~FS_TYPE_MASK) | FS_TYPE_REAL;
    file->mode = default_lookup_flags(mode);

    for (search = fs_searchpaths; search; search = search->next) {
        if ((file->mode & search->mode & FS_PATH_MASK) == 0 ||
            (file->mode & search->mode & FS_DIR_MASK ) == 0)
            continue;
        if (search->pack)
            continue;  /* trusted path is real-only by construction */

        if (Q_concat(fullpath, sizeof(fullpath), search->filename, "/",
                     normalized) >= sizeof(fullpath)) {
            ret = Q_ERR(ENAMETOOLONG);
            continue;
        }

        ret = open_from_disk(file, fullpath);
        if (ret >= 0) {
            *f = handle;
            return ret;
        }
        if (ret != Q_ERR(ENOENT))
            break;  /* real error — don't pretend the file is elsewhere */
    }

    /* No search path hit. Release the handle. */
    memset(file, 0, sizeof(*file));
    return ret;
}

/* Demo discovery never mounts another mod or executes its configs. Exact paths
 * stay cheap; on a miss search nested recordings and read-only pack directories. */
static bool demo_safe_path(const char *s)
{
    const char *part = s;
    if (!s || !*s) return false;
    for (const char *p = s; ; p++) {
        unsigned char c = *p;
        if (c && (c < 32 || c == 127 || c == ':' || c == '"')) return false;
        if (!c || c == '/' || c == '\\') {
            if (p - part == 2 && part[0] == '.' && part[1] == '.') return false;
            part = p + 1;
        }
        if (!c) break;
    }
    return true;
}

static bool demo_safe_mod(const char *mod)
{
    return demo_safe_path(mod) && strlen(mod) < MAX_QPATH &&
           strcmp(mod, ".") && !strchr(mod, '/') && !strchr(mod, '\\');
}

static bool demo_mod_exists(const char *mod)
{
    char path[MAX_OSPATH];
    Q_STATBUF st;
    if (!demo_safe_mod(mod)) return false;
    for (int home = 1; home >= 0; home--) {
        const char *root = home ? sys_homedir->string : sys_basedir->string;
        if (*root && Q_concat(path, sizeof(path), root, "/", mod) < sizeof(path) &&
            !os_stat(path, &st) && Q_ISDIR(st.st_mode)) return true;
    }
    return false;
}

static int demo_mod_compare(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a, *sb = *(const char *const *)b;
    int cmp = Q_stricmp(sa, sb);
    return cmp ? cmp : strcmp(sa, sb);
}

static char **demo_mods(int *count)
{
    listfiles_t list = { .flags = FS_SEARCH_DIRSONLY };
    for (int home = 1; home >= 0; home--) {
        const char *root = home ? sys_homedir->string : sys_basedir->string;
        if (!*root) continue;
        list.baselen = strlen(root) + 1;
        Sys_ListFiles_r(&list, root, 0);
    }
    if (list.count > 1)
        qsort(list.files, list.count, sizeof(void *), demo_mod_compare);
    *count = list.count;
    return (char **)list.files;
}

static pack_t *demo_load_pack(const char *path)
{
    if (FS_ExtCmp(".pak", path)) return load_pak_file(path);
#if USE_ZLIB
    // Demo names are filesystem paths, not the 63-byte game asset qpaths.
    if (FS_ExtCmp(".pkz;.zip", path)) return load_zip_file_ex(path, MAX_OSPATH);
#endif
    return NULL;
}

static int64_t demo_open_pack_entry(pack_t *pack, const char *name,
                                    qhandle_t *f, unsigned mode)
{
    unsigned hash = FS_HashPath(name, pack->hash_size);
    for (packfile_t *entry = pack->file_hash[hash]; entry; entry = entry->hash_next) {
        if (FS_pathcmp(pack->names + entry->nameofs, name)) continue;
        qhandle_t handle;
        file_t *file = alloc_handle(&handle);
        if (!file) return Q_ERR(EMFILE);
        file->mode = mode & ~FS_FLAG_LOADFILE; // retain the pack across FS_Restart
        int64_t ret = open_from_pack(file, pack, entry);
        if (ret >= 0) *f = handle;
        else memset(file, 0, sizeof(*file));
        return ret;
    }
    return Q_ERR(ENOENT);
}

/* A resolved archive recording is mod/path/to/archive.pkz/path/to/member.dm2.
 * Reopening it never repeats a basename search, including MVD loops/seeks. */
static int64_t demo_open_archive(const char *root, const char *mod,
                                 const char *path, qhandle_t *f, unsigned mode)
{
    char archive[MAX_OSPATH], full[MAX_OSPATH];
    Q_strlcpy(archive, path, sizeof(archive));
    for (char *slash = strchr(archive, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = 0;
        if (FS_ExtCmp(".pak;.pkz;.zip", archive) &&
            Q_concat(full, sizeof(full), root, "/", mod, "/", archive) < sizeof(full)) {
            pack_t *pack = demo_load_pack(full);
            if (pack) {
                pack_get(pack);
                int64_t ret = demo_open_pack_entry(pack, slash + 1, f, mode);
                pack_put(pack);
                if (*f) return ret;
            }
        }
        *slash = '/';
    }
    return Q_ERR(ENOENT);
}

static int64_t demo_open_mod(const char *mod, const char *path,
                             qhandle_t *f, unsigned mode)
{
    char fullpath[MAX_OSPATH];
    const char *active = FS_ActiveGame();
    unsigned flags = 0;
    int64_t ret = Q_ERR(ENOENT);
    *f = 0;
    if (!demo_safe_mod(mod) || !demo_safe_path(path) ||
        (mode & FS_MODE_MASK) != FS_MODE_READ) return Q_ERR_INVALID_PATH;

    if (!Q_stricmp(mod, BASEGAME)) flags = FS_PATH_BASE;
    else if (!Q_stricmp(mod, active)) flags = FS_PATH_GAME;
    if (flags) {
        ret = FS_OpenFile(path, f, (mode & ~FS_PATH_MASK) | flags);
        if (*f) return ret;
        ret = FS_OpenFileTrustedReal(path, f, (mode & ~FS_PATH_MASK) | flags);
        if (*f) return ret;
    }

    /* An inactive mod's loose files are opened directly, with the same
     * home-before-installation precedence; no general outside-root opener. */
    for (int home = 1; home >= 0; home--) {
        const char *root = home ? sys_homedir->string : sys_basedir->string;
        if (!*root || Q_concat(fullpath, sizeof(fullpath), root, "/", mod,
                              "/", path) >= sizeof(fullpath)) continue;
        qhandle_t handle;
        file_t *file = alloc_handle(&handle);
        if (!file) return Q_ERR(EMFILE);
        file->mode = mode;
        ret = open_from_disk(file, fullpath);
        if (ret >= 0) { *f = handle; return ret; }
        memset(file, 0, sizeof(*file));
        // A virtual archive/member path is not an OS directory.
        ret = demo_open_archive(root, mod, path, f, mode);
        if (*f) return ret;
    }
    return ret;
}

// Zero is no match; lower positive values have the command's suffix priority.
static int demo_name_matches(const char *path, const char *request,
                               const char *const *exts, int num_exts)
{
    char wanted[MAX_OSPATH];
    if (!demo_safe_path(path)) return false;
    for (int e = 0; e < num_exts; e++) {
        size_t len = Q_concat(wanted, sizeof(wanted), request, exts[e]);
        size_t n = strlen(path);
        if (len >= sizeof(wanted) || n < len) continue;
        if ((n == len || path[n - len - 1] == '/') && !FS_pathcmp(path + n - len, wanted))
            return e + 1;
    }
    return false;
}

static qhandle_t demo_find_mod(const char *mod, const char *request,
                               const char *const *exts, int num_exts, bool raw,
                               char *resolved, size_t size, unsigned mode)
{
    char path[MAX_OSPATH], full[MAX_OSPATH], rootpath[MAX_OSPATH];
    qhandle_t f = 0;
    bool prefixed = !Q_strncasecmp(request, "demos/", 6);
    // Preserve the conventional demos/ path before trying a mod-root path.
    for (int pass = (raw || prefixed) ? 1 : 0; pass < 2; pass++) {
        for (int e = 0; e < num_exts; e++) {
            if (Q_concat(path, sizeof(path), pass ? "" : "demos/", request, exts[e]) >= sizeof(path) ||
                Q_concat(resolved, size, mod, "/", path) >= size) continue;
            demo_open_mod(mod, path, &f, mode);
            if (f) return f;
        }
    }
    if (raw) return 0; // a resolved /mod/path is exact, not a new fuzzy lookup

    for (int home = 1; home >= 0; home--) {
        const char *root = home ? sys_homedir->string : sys_basedir->string;
        if (!*root || (!home && !FS_pathcmp(root, sys_homedir->string)) ||
            Q_concat(rootpath, sizeof(rootpath), root, "/", mod) >= sizeof(rootpath)) continue;
        listfiles_t list = { .flags = FS_SEARCH_RECURSIVE | FS_SEARCH_DEEP,
            .filter = ".dm2;.dm2.gz;.mvd2;.mvd2.gz;.pak;.pkz;.zip",
            .baselen = strlen(rootpath) + 1 };
        Sys_ListFiles_r(&list, rootpath, 0);
        if (list.count > 1) qsort(list.files, list.count, sizeof(void *), demo_mod_compare);
        // Loose recordings precede unmounted archive fallback in the same root.
        // Prefer DM2 to MVD2 for demo <basename>, just like the exact opener;
        // directory spelling must not change the kind of playback selected.
        for (int e = 0; e < num_exts && !f; e++) {
            for (int i = 0; i < list.count && !f; i++) {
                const char *found = list.files[i];
                if (FS_ExtCmp(".pak;.pkz;.zip", found)) continue;
                if (demo_name_matches(found, request, exts + e, 1) &&
                    Q_concat(resolved, size, mod, "/", found) < size)
                    demo_open_mod(mod, found, &f, mode);
            }
        }
        if (!f) {
            for (int i = 0; i < list.count && !f; i++) {
                const char *found = list.files[i];
                bool archive = FS_ExtCmp(".pak;.pkz;.zip", found);
                if (!archive || !demo_safe_path(found)) continue;
                if (Q_concat(full, sizeof(full), rootpath, "/", found) >= sizeof(full)) continue;
                pack_t *pack = demo_load_pack(full);
                if (!pack) continue;
                pack_get(pack);
                // Choose deterministically; archive directory order is not priority.
                const char *best = NULL;
                int best_rank = INT_MAX;
                for (unsigned j = 0; j < pack->num_files; j++) {
                    const char *member = pack->names + pack->files[j].nameofs;
                    int rank = demo_name_matches(member, request, exts, num_exts);
                    if (!FS_ExtCmp(".dm2;.mvd2", member) || !rank) continue;
                    if (rank < best_rank || (rank == best_rank && FS_pathcmp(member, best) < 0)) {
                        best = member;
                        best_rank = rank;
                    }
                }
                if (best && Q_concat(resolved, size, mod, "/", found, "/", best) < size)
                    demo_open_pack_entry(pack, best, &f, mode);
                pack_put(pack);
            }
        }
        for (int i = 0; i < list.count; i++) Z_Free(list.files[i]);
        Z_Free(list.files);
        if (f) return f;
    }
    return 0;
}

bool FS_DemoSourcePath(char *out, size_t size, bool home,
                       const char *mod, const char *relative)
{
    if (!demo_safe_mod(mod) || !demo_safe_path(relative) ||
        Q_concat(out, size, home ? "@home/" : "@base/", mod, "/", relative) >= size) {
        if (size) out[0] = 0;
        return false;
    }
    FS_ReplaceSeparators(out, '/');
    return true;
}

static int64_t demo_open_external(const char *path, qhandle_t *f, unsigned mode)
{
    *f = 0;
    if ((mode & FS_MODE_MASK) != FS_MODE_READ || !Demo_IsAbsolutePath(path) ||
        !FS_ExtCmp(".dm2;.dm2.gz;.mvd2;.mvd2.gz", path)) return Q_ERR_INVALID_PATH;
    for (const char *p = path; *p; p++)
        if ((unsigned char)*p < 32 || *p == '"' || (*p == ':' && p != path+1))
            return Q_ERR_INVALID_PATH;
    qhandle_t handle;
    file_t *file = alloc_handle(&handle);
    if (!file) return Q_ERR(EMFILE);
    file->mode = mode;
    int64_t ret = open_from_disk(file, path);
    if (ret >= 0) { *f = handle; return ret; }
    memset(file, 0, sizeof(*file));
    return ret;
}

int64_t FS_OpenDemoPath(const char *resolved, qhandle_t *f, unsigned mode)
{
    char mod[MAX_QPATH];
    *f = 0;
    if (!strncmp(resolved, "@disk/", 6))
        return demo_open_external(resolved + 6, f, mode);
    /* Library rows carry a root as well as a mod. A home override must not
     * silently substitute for a selected installation copy (or vice versa). */
    if (!strncmp(resolved, "@base/", 6) || !strncmp(resolved, "@home/", 6)) {
        const char *root = resolved[1] == 'h' ? sys_homedir->string : sys_basedir->string;
        const char *path = strchr(resolved + 6, '/');
        if (!path || path - (resolved + 6) >= sizeof(mod) ||
            (mode & FS_MODE_MASK) != FS_MODE_READ) return Q_ERR_INVALID_PATH;
        memcpy(mod, resolved + 6, path - (resolved + 6));
        mod[path - (resolved + 6)] = 0;
        path++;
        char full[MAX_OSPATH];
        if (!*root || !demo_safe_mod(mod) || !demo_safe_path(path) ||
            Q_concat(full, sizeof(full), root, "/", mod, "/", path) >= sizeof(full))
            return Q_ERR_INVALID_PATH;
        qhandle_t handle;
        file_t *file = alloc_handle(&handle);
        if (!file) return Q_ERR(EMFILE);
        file->mode = mode;
        int64_t ret = open_from_disk(file, full);
        if (ret >= 0) { *f = handle; return ret; }
        memset(file, 0, sizeof(*file));
        return demo_open_archive(root, mod, path, f, mode);
    }
    const char *slash = strchr(resolved, '/');
    /* Index/timeline callers can still supply ordinary demos/... qpaths. */
    if (!Q_strncasecmp(resolved, "demos/", 6) || !slash) {
        int64_t ret = FS_OpenFile(resolved, f, mode);
        return *f ? ret : FS_OpenFileTrustedReal(resolved, f, mode);
    }
    size_t len = slash - resolved;
    if (!len || len >= sizeof(mod)) { *f = 0; return Q_ERR_INVALID_PATH; }
    memcpy(mod, resolved, len);
    mod[len] = 0;
    return demo_open_mod(mod, slash + 1, f, mode);
}

typedef struct {
    char path[MAX_OSPATH];
    char mod[MAX_QPATH];
} demo_duplicate_root_t;

typedef struct demo_duplicate_hit_s {
    struct demo_duplicate_hit_s *next;
    char path[MAX_OSPATH];
    char command_path[MAX_OSPATH];
} demo_duplicate_hit_t;

typedef struct {
    char chosen[MAX_OSPATH];
    char request[MAX_OSPATH];
    const char *const *exts; // static extension table, safe across FS_Restart
    int num_exts;
    int count;
    int scanning;
    bool skipped_selected;
    demo_duplicate_hit_t *hits;
    demo_duplicate_root_t roots[];
} demo_duplicates_t;

static void demo_duplicate_visit(const char *name, void *arg)
{
    demo_duplicates_t *job = arg;
    const demo_duplicate_root_t *root = &job->roots[job->scanning];
    char selected[MAX_OSPATH];
    if (!demo_name_matches(name, job->request, job->exts, job->num_exts)) return;
    if (Q_concat(selected, sizeof(selected), root->mod, "/", name) >= sizeof(selected)) return;
    if (!job->skipped_selected && !FS_pathcmp(selected, job->chosen)) {
        job->skipped_selected = true;
        return;
    }
    // This callback runs on the worker. malloc/free, never engine zone state.
    demo_duplicate_hit_t *hit = malloc(sizeof(*hit));
    if (!hit) return;
    if (Q_concat(hit->path, sizeof(hit->path), root->path, "/", name) >= sizeof(hit->path)) {
        free(hit);
        return;
    }
    Q_strlcpy(hit->command_path, selected, sizeof(hit->command_path));
    hit->next = job->hits;
    job->hits = hit;
}

static void demo_duplicates_work(void *arg)
{
    demo_duplicates_t *job = arg;
    /* Snapshot roots + allocation-free OS visitor: no engine handles/cvars,
     * zone allocation or console output from the worker. Discovery never holds
     * up playback merely to report another loose copy in a nested directory. */
    for (job->scanning = 0; job->scanning < job->count; job->scanning++) {
        const char *root = job->roots[job->scanning].path;
        listfiles_t list = { .flags = FS_SEARCH_RECURSIVE | FS_SEARCH_DEEP | FS_SEARCH_CALLBACK,
            .filter = ".dm2;.dm2.gz;.mvd2;.mvd2.gz", .baselen = strlen(root) + 1,
            .visit = demo_duplicate_visit, .visit_arg = job };
        Sys_ListFiles_r(&list, root, 0);
    }
}

static void demo_duplicates_done(void *arg)
{
    demo_duplicates_t *job = arg;
    while (job->hits) {
        demo_duplicate_hit_t *hit = job->hits;
        job->hits = hit->next;
        Com_Printf("Demo \"%s\": another match at \"%s\". Exact demo path: /%s\n",
                   job->chosen, hit->path, hit->command_path);
        free(hit);
    }
    Z_Free(job);
}

static void demo_check_duplicates(char **mods, int count, const char *selected,
                                   const char *path, const char *const *exts,
                                   int num_exts, const char *resolved)
{
    demo_duplicates_t *job = Z_Mallocz(sizeof(*job) +
        (size_t)(count + 1) * 2 * sizeof(job->roots[0]));
    Q_strlcpy(job->chosen, resolved, sizeof(job->chosen));
    Q_strlcpy(job->request, path, sizeof(job->request));
    job->exts = exts;
    job->num_exts = num_exts;
    // Include the selected mod: duplicate basenames can be in its subfolders.
    for (int i = -1; i < count; i++) {
        const char *mod = i < 0 ? selected : mods[i];
        if (!demo_safe_mod(mod) || (i >= 0 && !Q_stricmp(mod, selected)) ||
            (i > 0 && !Q_stricmp(mods[i], mods[i-1]))) continue;
        for (int home = 1; home >= 0; home--) {
            const char *root = home ? sys_homedir->string : sys_basedir->string;
            if (!*root || (!home && !FS_pathcmp(root, sys_homedir->string))) continue;
            demo_duplicate_root_t *out = &job->roots[job->count];
            if (Q_concat(out->path, sizeof(out->path), root, "/", mod) < sizeof(out->path)) {
                Q_strlcpy(out->mod, mod, sizeof(out->mod));
                job->count++;
            }
        }
    }
#if USE_CLIENT
    asyncwork_t work = { .work_cb = demo_duplicates_work,
                        .done_cb = demo_duplicates_done, .cb_arg = job };
    Com_QueueAsyncWork(&work);
#else
    demo_duplicates_work(job);
    demo_duplicates_done(job);
#endif
}

qhandle_t FS_OpenDemoFile(char *resolved, size_t size, const char *name,
                         const char *forced_mod, bool mvd_only, unsigned mode)
{
    const char *exact = name[0] == '/' ? name + 1 : name;
    const char *disk = !strncmp(exact, "@disk/", 6) ? exact + 6 : name;
    if (Demo_IsAbsolutePath(disk) || !strncmp(exact, "@disk/", 6)) {
        qhandle_t handle = 0;
        resolved[0] = 0;
        /* Only local playback may introduce an outside-root source. */
        if (Cmd_From() == FROM_STUFFTEXT || Cmd_From() == FROM_RCON ||
            Cmd_CurrentOrigin() == CMD_ORIGIN_REMOTE) {
            Com_Printf("External demo paths require a local command.\n");
            return 0;
        }
        if (forced_mod && *forced_mod) {
            Com_Printf("An absolute demo path cannot be combined with --mod.\n");
            return 0;
        }
        if (!FS_ExtCmp(mvd_only ? ".mvd2;.mvd2.gz" : ".dm2;.dm2.gz;.mvd2;.mvd2.gz", disk) ||
            Q_concat(resolved, size, "@disk/", disk) >= size) {
            resolved[0] = 0;
            Com_Printf("Invalid external demo filename.\n");
            return 0;
        }
        FS_ReplaceSeparators(resolved, '/');
        int64_t ret = FS_OpenDemoPath(resolved, &handle, mode);
        if (ret < 0) {
            Com_Printf("Couldn't open demo \"%s\": %s\n", disk, Q_ErrorString(ret));
            resolved[0] = 0;
        } else Com_Printf("Demo source: %s\n", disk);
        return handle;
    }
    if (!strncmp(exact, "@base/", 6) || !strncmp(exact, "@home/", 6)) {
        qhandle_t handle = 0;
        resolved[0] = 0;
        if ((!forced_mod || !*forced_mod) && FS_ExtCmp(mvd_only ? ".mvd2;.mvd2.gz" :
                                    ".dm2;.dm2.gz;.mvd2;.mvd2.gz", exact) &&
            strlen(exact) < size && FS_OpenDemoPath(exact, &handle, mode) >= 0) {
            Q_strlcpy(resolved, exact, size);
            Com_Printf("Demo source: %s\n", resolved);
        } else Com_Printf("Couldn't open demo \"%s\".\n", name);
        return handle;
    }
    static const char *const dm_exts[] = { "", ".dm2", ".dm2.gz", ".mvd2", ".mvd2.gz" };
    static const char *const mv_exts[] = { "", ".mvd2", ".mvd2.gz" };
    const char *const *exts = mvd_only ? mv_exts : dm_exts;
    int num_exts = mvd_only ? q_countof(mv_exts) : q_countof(dm_exts);
    char input[MAX_OSPATH], path[MAX_OSPATH], mod[MAX_QPATH] = "";
    char selected[MAX_QPATH] = "";
    qhandle_t f = 0;
    bool raw = name[0] == '/';
    // Stock Q2PRO accepts ../folder relative to demos/. Allow that one parent
    // step (the mod root), but never a traversal outside the selected mod.
    bool parent = !strncmp(name, "../", 3) || !strncmp(name, "..\\", 3);
    if (parent) name += 3;
    resolved[0] = 0;
    if (!demo_safe_path(name) || FS_NormalizePathBuffer(input, name, sizeof(input)) >= sizeof(input)) goto invalid;
    const char *relative = input;
    if (forced_mod && *forced_mod) {
        if (!demo_safe_mod(forced_mod)) goto invalid;
        Q_strlcpy(mod, forced_mod, sizeof(mod));
    } else {
        char *slash = strchr(input, '/');
        if (!parent && slash && (size_t)(slash - input) < sizeof(mod)) {
            memcpy(mod, input, slash - input);
            mod[slash - input] = 0;
            if (Q_stricmp(mod, "demos") &&
                (!Q_stricmp(mod, BASEGAME) || demo_mod_exists(mod))) relative = slash + 1;
            else mod[0] = 0;
        }
    }
    if (!*relative) goto invalid;
    if (!Q_strncasecmp(relative, "demos/", 6) || (raw && !mod[0])) {
        if (Q_strlcpy(path, relative, sizeof(path)) >= sizeof(path)) goto invalid;
    } else if (Q_concat(path, sizeof(path), "demos/", relative) >= sizeof(path)) goto invalid;
    /* Explicit extensions and legacy /raw paths are exact. */
    if (raw || FS_ExtCmp(".dm2;.dm2.gz;.mvd2;.mvd2.gz", path)) num_exts = 1;

    int count = 0;
    char **mods = NULL;
    const char *active = FS_ActiveGame();
    if (!*active) active = BASEGAME;
    /* Finish one source mod before falling back to another mod. */
    for (int pass = 0; pass < 2 && !f; pass++) {
        const char *candidate = mod[0] ? mod : (pass ? BASEGAME : active);
        if (pass && (mod[0] || !Q_stricmp(active, BASEGAME))) break;
        f = demo_find_mod(candidate, relative, exts, num_exts, raw || parent,
                          resolved, size, mode);
        if (f) Q_strlcpy(selected, candidate, sizeof(selected));
    }
    if (!mod[0]) {
        mods = demo_mods(&count);
        for (int i = 0; i < count && !f; i++) {
            if (!demo_safe_mod(mods[i]) || !Q_stricmp(mods[i], active) ||
                !Q_stricmp(mods[i], BASEGAME) || (i && !Q_stricmp(mods[i], mods[i-1]))) continue;
            f = demo_find_mod(mods[i], relative, exts, num_exts, raw || parent,
                              resolved, size, mode);
            if (f) Q_strlcpy(selected, mods[i], sizeof(selected));
        }
        if (f) demo_check_duplicates(mods, count, selected, relative, exts, num_exts, resolved);
        for (int i = 0; i < count; i++) Z_Free(mods[i]);
        Z_Free(mods);
    } else if (f) {
        demo_check_duplicates(NULL, 0, selected, relative, exts, num_exts, resolved);
    }
    if (f) Com_Printf("Demo source: %s\n", resolved);
    else {
        resolved[0] = 0;
        Com_Printf("Couldn't open demo \"%s\"%s%s.\n", name, mod[0] ? " in mod " : "", mod);
    }
    return f;
invalid:
    Com_Printf("Invalid demo path or mod: \"%s\".\n", name);
    return 0;
}

// reading from outside of source directory is allowed, extension is optional
static qhandle_t easy_open_read(char *buf, size_t size, unsigned mode,
                                const char *dir, const char *name, const char *ext)
{
    int64_t ret = Q_ERR(ENAMETOOLONG);
    qhandle_t f;

    if (*name == '/') {
        // full path is given, ignore directory and extension
        if (Q_strlcpy(buf, name + 1, size) >= size) {
            goto fail;
        }
    } else {
        // first try without extension
        if (Q_concat(buf, size, dir, name) >= size) {
            goto fail;
        }

        // print normalized path in case of error
        FS_NormalizePath(buf);

        ret = FS_OpenFile(buf, &f, mode);
        if (f) {
            return f; // succeeded
        }
        if (ret != Q_ERR(ENOENT)) {
            goto fail; // fatal error
        }
        if (!COM_CompareExtension(buf, ext)) {
            goto fail; // name already has the extension
        }

        // now try to append extension
        if (Q_strlcat(buf, ext, size) >= size) {
            ret = Q_ERR(ENAMETOOLONG);
            goto fail;
        }
    }

    ret = FS_OpenFile(buf, &f, mode);
    if (f) {
        return f;
    }

fail:
    /* Q2PRO-X: FS_FLAG_SILENT lets the caller try a fallback path
     * (e.g. demo.c's trusted-real opener for non-ASCII demo paths)
     * without this noisy "Couldn't open X" line leaking into the
     * console when the fallback actually succeeds. */
    if (!(mode & FS_FLAG_SILENT))
        Com_Printf("Couldn't open %s: %s\n", buf, Q_ErrorString(ret));
    return 0;
}

// writing to outside of destination directory is disallowed, extension is forced
static qhandle_t easy_open_write(char *buf, size_t size, unsigned mode,
                                 const char *dir, const char *name, const char *ext)
{
    char normalized[MAX_OSPATH];
    int64_t ret = Q_ERR(ENAMETOOLONG);
    qhandle_t f;

    // make it impossible to escape the destination directory when writing files
    if (FS_NormalizePathBuffer(normalized, name, sizeof(normalized)) >= sizeof(normalized)) {
        goto fail;
    }

    // reject empty filenames
    if (normalized[0] == 0) {
        ret = Q_ERR_INVALID_PATH;
        goto fail;
    }

    // in case of error, print full path from this point
    name = buf;

    // replace any bad characters with underscores to make automatic commands happy
    FS_CleanupPath(normalized);

    if (Q_concat(buf, size, dir, normalized) >= size) {
        goto fail;
    }

    // append the extension unless name already has it
    if (COM_CompareExtension(normalized, ext) && Q_strlcat(buf, ext, size) >= size) {
        goto fail;
    }

    if ((mode & FS_FLAG_GZIP) && Q_strlcat(buf, ".gz", size) >= size) {
        goto fail;
    }

    ret = FS_OpenFile(buf, &f, mode);
    if (f) {
        return f;
    }

fail:
    Com_EPrintf("Couldn't open %s: %s\n", name, Q_ErrorString(ret));
    return 0;
}

/*
============
FS_EasyOpenFile

Helper function for various console commands. Concatenates
the arguments, checks for path buffer overflow, and attempts
to open the file, printing an error message in case of failure.
============
*/
qhandle_t FS_EasyOpenFile(char *buf, size_t size, unsigned mode,
                          const char *dir, const char *name, const char *ext)
{
    if ((mode & FS_MODE_MASK) == FS_MODE_READ) {
        return easy_open_read(buf, size, mode, dir, name, ext);
    }

    return easy_open_write(buf, size, mode, dir, name, ext);
}

#if USE_TESTS
static cvar_t *fs_fuzz_factor;
static cvar_t *fs_fuzz_filter;

static void fuzz_data(const char *path, byte *buf, int size)
{
    if (fs_fuzz_factor->value <= 0)
        return;
    if (!strcmp(path, "pics/colormap.pcx") || !strncmp(path, CONST_STR_LEN("pics/conchars.")))
        return;
    if (!FS_WildCmp(fs_fuzz_filter->string, path))
        return;
    int nbits = size * 8;
    int ncorrupt = nbits * Cvar_ClampValue(fs_fuzz_factor, 0, 1);
    for (int i = 0; i < ncorrupt; i++) {
        int pos = Q_rand_uniform(nbits);
        buf[pos >> 3] ^= 1 << (pos & 7);
    }
}
#endif

/*
============
FS_LoadFile

opens non-unique file handle as an optimization
a NULL buffer will just return the file length without loading
============
*/
static int load_file_from(const char *path, void **buffer, unsigned flags, memtag_t tag, searchpath_t *paths)
{
    file_t *file;
    qhandle_t f;
    byte *buf;
    int64_t len;
    int read;

    Q_assert(path);

    if (buffer) {
        *buffer = NULL;
    }

    if (!paths) {
        return Q_ERR(EAGAIN); // not yet initialized
    }

    if (flags & FS_MODE_MASK) {
        return Q_ERR(EINVAL);
    }

    // allocate new file handle
    file = alloc_handle(&f);
    if (!file) {
        return Q_ERR(EMFILE);
    }

    file->mode = default_lookup_flags(flags) | FS_MODE_READ | FS_FLAG_LOADFILE;

    // look for it in the filesystem or pack files
    len = expand_open_file_read(file, path, paths);
    if (len < 0) {
        return len;
    }

    // sanity check file size
    if (len > MAX_LOADFILE) {
        len = Q_ERR(EFBIG);
        goto done;
    }

    // NULL buffer just checks for file existence
    if (!buffer) {
        goto done;
    }

    // allocate chunk of memory, +1 for NUL
    buf = Z_TagMalloc(len + 1, tag);

    // read entire file
    read = FS_Read(buf, len, f);
    if (read != len) {
        len = read < 0 ? read : Q_ERR_UNEXPECTED_EOF;
        Z_Free(buf);
        goto done;
    }

#if USE_TESTS
    fuzz_data(path, buf, len);
#endif

    *buffer = buf;
    buf[len] = 0;

done:
    FS_CloseFile(f);
    return len;
}

int FS_LoadFileEx(const char *path, void **buffer, unsigned flags, memtag_t tag)
{
    return load_file_from(path, buffer, flags, tag, fs_searchpaths);
}

static int write_and_close(const void *data, size_t len, qhandle_t f)
{
    int ret1 = FS_Write(data, len, f);
    int ret2 = FS_CloseFile(f);
    return ret1 < 0 ? ret1 : ret2;
}

/*
================
FS_WriteFile
================
*/
int FS_WriteFile(const char *path, const void *data, size_t len)
{
    qhandle_t f;
    int ret;

    // TODO: write to temp file perhaps?
    ret = FS_OpenFile(path, &f, FS_MODE_WRITE);
    if (f) {
        ret = write_and_close(data, len, f);
    }
    return ret;
}

/*
============
FS_EasyWriteFile

Helper function for various console commands. Concatenates
the arguments, checks for path buffer overflow, and attempts
to write the file, printing an error message in case of failure.
============
*/
bool FS_EasyWriteFile(char *buf, size_t size, unsigned mode,
                      const char *dir, const char *name, const char *ext,
                      const void *data, size_t len)
{
    qhandle_t f;
    int ret;

    // TODO: write to temp file perhaps?
    f = easy_open_write(buf, size, mode, dir, name, ext);
    if (!f) {
        return false;
    }

    ret = write_and_close(data, len, f);
    if (ret < 0) {
        Com_EPrintf("Couldn't write %s: %s\n", buf, Q_ErrorString(ret));
        return false;
    }

    return true;
}

#if USE_CLIENT

static int build_absolute_path_ex(char *buffer, const char *path,
                                  unsigned path_flags)
{
    char normalized[MAX_OSPATH];

    if (FS_NormalizePathBuffer(normalized, path, MAX_OSPATH) >= MAX_OSPATH)
        return Q_ERR(ENAMETOOLONG);

    if (!FS_ValidatePath(normalized))
        return Q_ERR_INVALID_PATH;

    /* Mirror the FS_OpenFile path resolution: when FS_PATH_BASE is
     * requested, prefix with home/base baseq2 root.  Otherwise use
     * the current `fs_gamedir` (which is the active mod dir, or
     * `<base>/baseq2` itself when no mod is active). */
    size_t len;
    if ((path_flags & FS_PATH_MASK) == FS_PATH_BASE) {
        if (sys_homedir->string[0])
            len = Q_concat(buffer, MAX_OSPATH,
                           sys_homedir->string, "/" BASEGAME "/", normalized);
        else
            len = Q_concat(buffer, MAX_OSPATH,
                           sys_basedir->string, "/" BASEGAME "/", normalized);
    } else {
        len = Q_concat(buffer, MAX_OSPATH, fs_gamedir, "/", normalized);
    }
    if (len >= MAX_OSPATH)
        return Q_ERR(ENAMETOOLONG);

    return Q_ERR_SUCCESS;
}

/* Backward-compatible wrapper — defaults to current `fs_gamedir`. */
static int build_absolute_path(char *buffer, const char *path)
{
    return build_absolute_path_ex(buffer, path, 0);
}

/*
================
FS_RenameFile
================
*/
int FS_RenameFileEx(const char *from, const char *to, unsigned path_flags)
{
    char frompath[MAX_OSPATH];
    char topath[MAX_OSPATH];
    int ret;

    if (fs_config_write_blocked_(from) || fs_config_write_blocked_(to))
        return Q_ERR(EPERM);

    if ((ret = build_absolute_path_ex(frompath, from, path_flags)))
        return ret;
    if ((ret = build_absolute_path_ex(topath, to, path_flags)))
        return ret;
    if (rename(frompath, topath))
        return Q_ERRNO;

    return Q_ERR_SUCCESS;
}

int FS_RenameFile(const char *from, const char *to)
{
    return FS_RenameFileEx(from, to, 0);
}

/*
================
FS_ReplaceFile

Atomic replace: `from` supersedes `to`, overwriting `to` if it
already exists.  Both POSIX (`rename()`) and Windows (`MoveFileExA`
with `MOVEFILE_REPLACE_EXISTING`) paths perform a no-delete
replacement — the old target is never missing mid-operation.  Do
not add a synchronous write-through flag here: this UI-facing helper is used
while saving custom AVFX presets, and forcing storage durability on
the game thread caused multi-second stalls on otherwise tiny files.
================
*/
#ifdef _WIN32
/* Narrow declarations rather than pulling in all of windows.h.  The wide entry
 * point is required: a Cyrillic user profile path must survive the round trip
 * (Codex 2026-08-09), and the ANSI variant is lossy in the user's codepage. */
#define MOVEFILE_REPLACE_EXISTING  0x01
#define CP_UTF8_                   65001

#define ERROR_FILE_NOT_FOUND       2L
#define ERROR_PATH_NOT_FOUND       3L
#define ERROR_ACCESS_DENIED        5L
#define ERROR_WRITE_PROTECT        19L
#define ERROR_SHARING_VIOLATION    32L
#define ERROR_LOCK_VIOLATION       33L
#define ERROR_DISK_FULL            112L
#define GENERIC_READ_              0x80000000UL
#define OPEN_EXISTING_             3UL
#define FILE_ATTRIBUTE_READONLY_   0x00000001UL
#define FILE_ATTRIBUTE_NORMAL_     0x00000080UL
#define INVALID_FILE_ATTRIBUTES_   0xffffffffUL

extern int __stdcall MoveFileExW(const unsigned short *lpExistingFileName,
                                 const unsigned short *lpNewFileName,
                                 unsigned long dwFlags);
extern int __stdcall MultiByteToWideChar(unsigned int CodePage,
                                         unsigned long dwFlags,
                                         const char *lpMultiByteStr,
                                         int cbMultiByte,
                                         unsigned short *lpWideCharStr,
                                         int cchWideChar);
extern void __stdcall Sleep(unsigned long dwMilliseconds);
extern unsigned long __stdcall GetLastError(void);
extern void *__stdcall CreateFileW(const unsigned short *lpFileName,
                                   unsigned long dwDesiredAccess,
                                   unsigned long dwShareMode,
                                   void *lpSecurityAttributes,
                                   unsigned long dwCreationDisposition,
                                   unsigned long dwFlagsAndAttributes,
                                   void *hTemplateFile);
extern int __stdcall CloseHandle(void *hObject);
extern unsigned long __stdcall GetFileAttributesW(
    const unsigned short *lpFileName);
extern int __stdcall SetFileAttributesW(const unsigned short *lpFileName,
                                        unsigned long dwFileAttributes);
#endif

/* Q2PRO-X 2026-08-09 — the LAST replacement result, kept so a caller and the
 * user can be told what actually went wrong instead of "Input/output error".
 * One slot: a failed save is reported immediately by its caller. */
static unsigned long    q2px_fs_last_replace_error;
static unsigned         q2px_fs_last_replace_attempts;
static char             q2px_fs_last_replace_from[MAX_QPATH];
static char             q2px_fs_last_replace_to[MAX_QPATH];

const char *Q2PROX_FS_ReplaceErrorClass(unsigned long e)
{
    switch (e) {
    case 0:                         return "success";
    case ERROR_SHARING_VIOLATION:   return "another process is holding the file";
    case ERROR_LOCK_VIOLATION:      return "the file is locked by another process";
    case ERROR_ACCESS_DENIED:       return "access denied";
    case ERROR_PATH_NOT_FOUND:      return "the destination folder does not exist";
    case ERROR_FILE_NOT_FOUND:      return "the temporary file disappeared";
    case ERROR_DISK_FULL:           return "the disk is full";
    case ERROR_WRITE_PROTECT:       return "the destination is write-protected";
    default:                        return "unexpected filesystem error";
    }
}

void Q2PROX_FS_NoteReplaceResult(unsigned long e, const char *from, const char *to)
{
    q2px_fs_last_replace_error = e;
    Q_strlcpy(q2px_fs_last_replace_from, from ? from : "",
              sizeof(q2px_fs_last_replace_from));
    Q_strlcpy(q2px_fs_last_replace_to, to ? to : "",
              sizeof(q2px_fs_last_replace_to));
}

unsigned long Q2PROX_FS_LastReplaceError(const char **from, const char **to)
{
    if (from) *from = q2px_fs_last_replace_from;
    if (to)   *to   = q2px_fs_last_replace_to;
    return q2px_fs_last_replace_error;
}

unsigned Q2PROX_FS_LastReplaceAttempts(void)
{
    return q2px_fs_last_replace_attempts;
}

void Q2PROX_FS_TestCfgFaultSet(q2px_cfg_fault_t fault)
{
    q2px_fs_test_cfg_fault = fault;
}

#ifdef _WIN32
/* ONE Windows replacement path for every caller: wide-character, native reason
 * preserved, bounded retry for the two genuinely transient sharing errors, and
 * never a delete-destination fallback. */
static int q2px_replace_win32_(const char *frompath, const char *topath,
                               const char *from_label, const char *to_label)
{
    unsigned short wfrom[MAX_OSPATH], wto[MAX_OSPATH];
    unsigned long e = 0;
    unsigned long old_attributes = INVALID_FILE_ATTRIBUTES_;
    void *sharing_handle = (void *)(intptr_t)-1;
    int tries;

    if (!MultiByteToWideChar(CP_UTF8_, 0, frompath, -1, wfrom, MAX_OSPATH) ||
        !MultiByteToWideChar(CP_UTF8_, 0, topath, -1, wto, MAX_OSPATH)) {
        Com_EPrintf("atomic replace: path is not representable "
                    "(\"%s\" -> \"%s\")\n", frompath, topath);
        return Q_ERR(EINVAL);
    }

    q2px_fs_last_replace_attempts = 0;
    if (q2px_fs_test_cfg_fault == Q2PX_CFG_FAULT_SHARING) {
        /* Hold the SOURCE without FILE_SHARE_DELETE.  Holding the destination
         * of a replace reports ACCESS_DENIED on current Windows; holding the
         * source exercises the real ERROR_SHARING_VIOLATION rename path used
         * when an antivirus/indexer is scanning the freshly written temp. */
        sharing_handle = CreateFileW(wfrom, GENERIC_READ_, 0, NULL,
                                     OPEN_EXISTING_, FILE_ATTRIBUTE_NORMAL_, NULL);
    } else if (q2px_fs_test_cfg_fault == Q2PX_CFG_FAULT_DENIED) {
        old_attributes = GetFileAttributesW(wto);
        if (old_attributes != INVALID_FILE_ATTRIBUTES_)
            (void)SetFileAttributesW(wto,
                                     old_attributes | FILE_ATTRIBUTE_READONLY_);
    }

    for (tries = 0; tries < 3; tries++) {
        q2px_fs_last_replace_attempts = (unsigned)tries + 1;
        if (q2px_fs_test_cfg_fault != Q2PX_CFG_FAULT_LOCK &&
            MoveFileExW(wfrom, wto, MOVEFILE_REPLACE_EXISTING)) {
            if (sharing_handle != (void *)(intptr_t)-1)
                (void)CloseHandle(sharing_handle);
            if (old_attributes != INVALID_FILE_ATTRIBUTES_)
                (void)SetFileAttributesW(wto, old_attributes);
            Q2PROX_FS_NoteReplaceResult(0, from_label, to_label);
            return Q_ERR_SUCCESS;
        }
        e = q2px_fs_test_cfg_fault == Q2PX_CFG_FAULT_LOCK
          ? ERROR_LOCK_VIOLATION : GetLastError();
        /* Only a momentary holder (indexer, antivirus, backup) is worth a
         * retry.  Access denial is a real permission problem and retrying it
         * just delays an honest error. */
        if (e != ERROR_SHARING_VIOLATION && e != ERROR_LOCK_VIOLATION)
            break;
        Sleep(20);
    }

    if (sharing_handle != (void *)(intptr_t)-1)
        (void)CloseHandle(sharing_handle);
    if (old_attributes != INVALID_FILE_ATTRIBUTES_)
        (void)SetFileAttributesW(wto, old_attributes);

    Q2PROX_FS_NoteReplaceResult(e, from_label, to_label);
    Com_EPrintf("atomic replace: could not replace \"%s\" with \"%s\": "
                "%s (Win32 error %lu)\n", to_label, from_label,
                Q2PROX_FS_ReplaceErrorClass(e), e);

    switch (e) {
    case ERROR_ACCESS_DENIED:       return Q_ERR(EACCES);
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:      return Q_ERR(EBUSY);
    case ERROR_PATH_NOT_FOUND:
    case ERROR_FILE_NOT_FOUND:      return Q_ERR(ENOENT);
    case ERROR_DISK_FULL:           return Q_ERR(ENOSPC);
    case ERROR_WRITE_PROTECT:       return Q_ERR(EROFS);
    default:                        return Q_ERR(EIO);
    }
}
#endif

int FS_ReplaceFileEx(const char *from, const char *to, unsigned path_flags)
{
    char frompath[MAX_OSPATH];
    char topath[MAX_OSPATH];
    int ret;

    if (fs_config_write_blocked_(from) || fs_config_write_blocked_(to))
        return Q_ERR(EPERM);

    if ((ret = build_absolute_path_ex(frompath, from, path_flags)))
        return ret;
    if ((ret = build_absolute_path_ex(topath, to, path_flags)))
        return ret;
#ifdef _WIN32
    /* No-delete atomic replace — target is either the old file or
     * the new file throughout the operation, never missing.
     *
     * Q2PRO-X 2026-08-09 (tester sparkq2): the native reason is PRESERVED
     * instead of collapsing every failure into EIO, the wide-character entry
     * point is used so a non-ASCII profile path survives, and only the two
     * genuinely transient sharing cases are retried.  No delete-destination
     * fallback exists here and none may be added: losing the old config to
     * "fix" a failed replace is worse than the failure. */
    return q2px_replace_win32_(frompath, topath, from, to);
#else
    if (rename(frompath, topath))
        return Q_ERRNO;
#endif
    return Q_ERR_SUCCESS;
}

int FS_ReplaceFile(const char *from, const char *to)
{
    return FS_ReplaceFileEx(from, to, 0);
}

/*
================
FS_ReplaceFileOsPath

Atomic replace between two ABSOLUTE OS paths the caller already resolved.
Deliberately does NOT re-resolve against `fs_gamedir`: a background job that
owns the root it was submitted with must publish into THAT root even if the mod
changed while it ran.  Same no-delete semantics as FS_ReplaceFileEx.
================
*/
int FS_ReplaceFileOsPath(const char *from_os, const char *to_os)
{
    if (!from_os || !to_os || !*from_os || !*to_os)
        return Q_ERR(EINVAL);
    /* The config writer owns config files everywhere else; keep that true here
     * too rather than opening a path that skips the usual resolution. */
    if (fs_config_write_blocked_(from_os) || fs_config_write_blocked_(to_os))
        return Q_ERR(EPERM);
#ifdef _WIN32
    return q2px_replace_win32_(from_os, to_os, from_os, to_os);
#else
    if (rename(from_os, to_os))
        return Q_ERRNO;
#endif
    return Q_ERR_SUCCESS;
}

/* Q2PRO-X 2026-04-26: best-effort file removal in baseq2/ or fs_gamedir.
 * Used by the cfg writer to cap rotated backups and rejected candidates
 * (including q2pro-x/backups/ and q2pro-x/rejected/ sidecars) so they
 * can't accumulate indefinitely.  Returns 0 on success, errno otherwise.  Missing target
 * is reported as Q_ERR(ENOENT). */
int FS_RemoveFileEx(const char *path, unsigned path_flags)
{
    char ospath[MAX_OSPATH];
    int ret;

    if (fs_config_write_blocked_(path))
        return Q_ERR(EPERM);

    if ((ret = build_absolute_path_ex(ospath, path, path_flags)))
        return ret;
    if (os_unlink(ospath))
        return Q_ERRNO;
    return Q_ERR_SUCCESS;
}

static bool fs_q2prox_hex_name_(const char *name, const char *prefix,
                                size_t hex_digits)
{
    const size_t prefix_len = strlen(prefix);
    const size_t name_len = strlen(name);
    if (name_len != prefix_len + hex_digits + 4 ||
        Q_strncasecmp(name, prefix, prefix_len) ||
        Q_stricmp(name + name_len - 4, ".bin"))
        return false;
    for (size_t i = 0; i < hex_digits; i++) {
        const char c = name[prefix_len + i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
}

static bool fs_q2prox_shader_binary_name_(const char *path)
{
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;

    /* Renderer Family A/B, named two-stage/four-stage programs, and opaque
     * ANGLE blobs.  Deliberately preserve avfx_cloud_noise_*.bin: that is a
     * generated texture-volume resource, not a shader binary. */
    return fs_q2prox_hex_name_(name, "", 32) ||
           fs_q2prox_hex_name_(name, "n_", 32) ||
           fs_q2prox_hex_name_(name, "n4_", 32) ||
           (!Q_strncasecmp(name, "angle_", 6) &&
            strlen(name) > 10 && !Q_stricmp(name + strlen(name) - 4, ".bin"));
}

bool FS_Q2PROX_ClearShaderCache(unsigned path_flags,
                                int *removed_p, int *failed_p)
{
    const char *cache_dir = COM_Q2PROX_DIR "/shcache";
    const unsigned root = path_flags & FS_PATH_MASK;
    int count = 0;
    int removed = 0;
    int failed = 0;
    void **list = FS_ListFiles(cache_dir, ".bin",
                               FS_TYPE_REAL | root, &count);

    if (list) {
        for (int i = 0; i < count; i++) {
            const char *name = (const char *)list[i];
            if (!fs_q2prox_shader_binary_name_(name))
                continue;
            char rel[MAX_OSPATH];
            if (strchr(name, '/'))
                Q_strlcpy(rel, name, sizeof(rel));
            else
                Q_snprintf(rel, sizeof(rel), "%s/%s", cache_dir, name);

            int ret = FS_RemoveFileEx(rel, root);
            if (ret == Q_ERR_SUCCESS)
                removed++;
            else if (ret != Q_ERR(ENOENT))
                failed++;
        }
        FS_FreeList(list);
    }

    if (removed_p)
        *removed_p = removed;
    if (failed_p)
        *failed_p = failed;
    return failed == 0;
}

bool FS_Q2PROX_PrepareShaderCacheEpoch(unsigned path_flags, unsigned epoch,
                                       bool *migrated_p,
                                       int *removed_p, int *failed_p)
{
    const unsigned root = path_flags & FS_PATH_MASK;
    char marker[MAX_QPATH];
    Q_snprintf(marker, sizeof(marker), COM_Q2PROX_DIR
               "/shcache/shader_epoch_%u.ready", epoch);

    if (migrated_p)
        *migrated_p = false;
    if (removed_p)
        *removed_p = 0;
    if (failed_p)
        *failed_p = 0;

    if (FS_FileExistsEx(marker, FS_TYPE_REAL | root))
        return true;

    int removed = 0, failed = 0;
    if (!FS_Q2PROX_ClearShaderCache(root, &removed, &failed)) {
        if (removed_p)
            *removed_p = removed;
        if (failed_p)
            *failed_p = failed;
        return false;
    }

    qhandle_t f;
    if (FS_OpenFile(marker, &f, FS_MODE_WRITE | root) < 0 || !f) {
        if (removed_p)
            *removed_p = removed;
        if (failed_p)
            *failed_p = failed + 1;
        return false;
    }
    const int write_ret = FS_FPrintf(f, "%u\n", epoch);
    const int close_ret = FS_CloseFile(f);
    if (write_ret < 0 || close_ret < 0) {
        FS_RemoveFileEx(marker, root);
        if (removed_p)
            *removed_p = removed;
        if (failed_p)
            *failed_p = failed + 1;
        return false;
    }

    if (migrated_p)
        *migrated_p = true;
    if (removed_p)
        *removed_p = removed;
    if (failed_p)
        *failed_p = failed;
    return true;
}

#endif // USE_CLIENT

/*
================
FS_FPrintf
================
*/
int FS_FPrintf(qhandle_t f, const char *format, ...)
{
    va_list argptr;
    char string[MAXPRINTMSG];
    size_t len;

    va_start(argptr, format);
    len = Q_vsnprintf(string, sizeof(string), format, argptr);
    va_end(argptr);

    if (len >= sizeof(string)) {
        return Q_ERR_STRING_TRUNCATED;
    }

    return FS_Write(string, len, f);
}

static void pack_free(pack_t *pack)
{
    fclose(pack->fp);
    Z_Free(pack->names);
    Z_Free(pack->file_hash);
    Z_Free(pack->files);
    Z_Free(pack);
}

// references pack_t instance
static pack_t *pack_get(pack_t *pack)
{
    pack->refcount++;
    return pack;
}

// dereferences pack_t instance
static void pack_put(pack_t *pack)
{
    if (!pack) {
        return;
    }
    Q_assert(pack->refcount > 0);
    if (!--pack->refcount) {
        FS_DPrintf("Freeing packfile %s\n", pack->filename);
        pack_free(pack);
    }
}

// allocates pack_t instance along with filenames
static pack_t *pack_alloc(FILE *fp, filetype_t type, const char *name,
                          unsigned num_files, size_t names_len)
{
    pack_t *pack;
    size_t len;

    len = strlen(name);
    pack = FS_Malloc(sizeof(*pack) + len);
    pack->type = type;
    pack->refcount = 0;
    pack->fp = fp;
    pack->num_files = num_files;
    pack->files = FS_Malloc(num_files * sizeof(pack->files[0]));
    pack->hash_size = 0;
    pack->file_hash = NULL;
    pack->names = FS_Malloc(names_len);
    memcpy(pack->filename, name, len + 1);

    return pack;
}

// allocates hash table and inserts all filenames into it
static void pack_calc_hashes(pack_t *pack)
{
    packfile_t *file;
    int i;

    pack->hash_size = Q_npot32(pack->num_files / 3);
    pack->file_hash = FS_Mallocz(pack->hash_size * sizeof(pack->file_hash[0]));

    for (i = 0, file = pack->files; i < pack->num_files; i++, file++) {
        char *name = pack->names + file->nameofs;
        unsigned hash;

        // force conversion to lower case. mixed case paths are annoying.
        Q_strlwr(name);

        hash = Com_HashString(name, pack->hash_size);
        file->hash_next = pack->file_hash[hash];
        pack->file_hash[hash] = file;
    }
}

// Loads the header and directory, adding the files at the beginning
// of the list so they override previous pack files.
static pack_t *load_pak_file(const char *packfile)
{
    dpackheader_t   header;
    packfile_t      *file;
    dpackfile_t     *dfile;
    unsigned        i, num_files;
    char            *name;
    size_t          len, names_len;
    pack_t          *pack;
    FILE            *fp;
    dpackfile_t     *info;

    fp = fopen(packfile, "rb");
    if (!fp) {
        Com_SetLastError(strerror(errno));
        return NULL;
    }

    if (!fread(&header, sizeof(header), 1, fp)) {
        Com_SetLastError("Reading header failed");
        goto fail1;
    }

    if (LittleLong(header.ident) != IDPAKHEADER) {
        Com_SetLastError("Bad header ident");
        goto fail1;
    }

    header.dirlen = LittleLong(header.dirlen);
    if (header.dirlen % sizeof(dpackfile_t)) {
        Com_SetLastError("Bad directory length");
        goto fail1;
    }

    num_files = header.dirlen / sizeof(dpackfile_t);
    if (num_files < 1) {
        Com_SetLastError("No files");
        goto fail1;
    }
    if (num_files > MAX_FILES_IN_PACK) {
        Com_SetLastError("Too many files");
        goto fail1;
    }

    header.dirofs = LittleLong(header.dirofs);
    if (header.dirofs > INT32_MAX) {
        Com_SetLastError("Bad directory offset");
        goto fail1;
    }
    if (os_fseek(fp, header.dirofs, SEEK_SET)) {
        Com_SetLastError("Seeking to directory failed");
        goto fail1;
    }
    info = FS_AllocTempMem(header.dirlen);
    if (!fread(info, header.dirlen, 1, fp)) {
        Com_SetLastError("Reading directory failed");
        goto fail2;
    }

    names_len = 0;
    for (i = 0, dfile = info; i < num_files; i++, dfile++) {
        dfile->filepos = LittleLong(dfile->filepos);
        dfile->filelen = LittleLong(dfile->filelen);
        if (dfile->filelen > INT32_MAX || dfile->filepos > INT32_MAX - dfile->filelen) {
            Com_SetLastError("File length or position too big");
            goto fail2;
        }
        names_len += Q_strnlen(dfile->name, sizeof(dfile->name)) + 1;
    }

// allocate the pack
    pack = pack_alloc(fp, FS_PAK, packfile, num_files, names_len);

// parse the directory
    file = pack->files;
    name = pack->names;
    for (i = 0, dfile = info; i < num_files; i++, dfile++) {
        len = Q_strnlen(dfile->name, sizeof(dfile->name));
        memcpy(name, dfile->name, len);
        name[len] = 0;

        file->namelen = FS_NormalizePath(name);
        file->nameofs = name - pack->names;
        name += file->namelen + 1;

        file->filepos = dfile->filepos;
        file->filelen = dfile->filelen;
#if USE_ZLIB
        file->complen = file->filelen;
        file->compmtd = 0;
        file->coherent = true;
#endif
        file++;
    }

    pack_calc_hashes(pack);

    FS_DPrintf("%s: %u files, %u hash\n",
               packfile, pack->num_files, pack->hash_size);

    FS_FreeTempMem(info);
    return pack;

fail2:
    FS_FreeTempMem(info);
fail1:
    fclose(fp);
    return NULL;
}

#if USE_ZLIB

static int64_t search_central_header(FILE *fp)
{
    byte buf[0xffff];
    uint32_t magic;
    int64_t ret, read_pos;
    int read_size;

    // fast case (no global comment)
    if (os_fseek(fp, -ZIP_SIZECENTRALHEADER, SEEK_END))
        return 0;
    ret = os_ftell(fp);
    if (ret < 0)
        return 0;
    if (!fread(&magic, sizeof(magic), 1, fp))
        return 0;
    if (LittleLong(magic) == ZIP_ENDHEADERMAGIC)
        return ret;

    // slow generic case (global comment of unknown length)
    read_size = min(ret, sizeof(buf));
    read_pos = ret - read_size;

    if (os_fseek(fp, read_pos, SEEK_SET))
        return 0;
    if (!fread(buf, read_size, 1, fp))
        return 0;

    for (int i = read_size - 1; i >= 0; i--) {
        magic = (magic << 8) | buf[i];
        if (magic == ZIP_ENDHEADERMAGIC)
            return read_pos + i;
    }

    return 0;
}

static int64_t search_central_header64(FILE *fp, int64_t header_pos)
{
    byte header[ZIP_SIZECENTRALLOCATOR64];
    uint32_t magic;
    int64_t pos;

    if (header_pos < sizeof(header))
        return 0;
    if (os_fseek(fp, header_pos - sizeof(header), SEEK_SET))
        return 0;
    if (!fread(header, sizeof(header), 1, fp))
        return 0;
    if (RL32(&header[0]) != ZIP_LOCATOR64MAGIC)
        return 0;
    if (RL32(&header[4]) != 0)
        return 0;
    if (RL32(&header[16]) != 1)
        return 0;
    // FIXME: this won't work if there is prepended data
    pos = RL64(&header[8]);
    if (os_fseek(fp, pos, SEEK_SET))
        return 0;
    if (!fread(&magic, sizeof(magic), 1, fp))
        return 0;
    if (LittleLong(magic) != ZIP_ENDHEADER64MAGIC)
        return 0;
    return pos;
}

static bool parse_zip64_extra_data(packfile_t *file, const byte *buf, int size)
{
    int need =
        (file->filelen == UINT32_MAX) +
        (file->complen == UINT32_MAX) +
        (file->filepos == UINT32_MAX);

    if (size < need * 8)
        return false;

    if (file->filelen == UINT32_MAX)
        file->filelen = RL64(buf), buf += 8;

    if (file->complen == UINT32_MAX)
        file->complen = RL64(buf), buf += 8;

    if (file->filepos == UINT32_MAX)
        file->filepos = RL64(buf), buf += 8;

    return true;
}

static bool parse_extra_data(const pack_t *pack, packfile_t *file, int xtra_size)
{
    byte buf[0xffff];
    int pos = 0;

    if (!fread(buf, xtra_size, 1, pack->fp))
        return false;

    while (pos + 4 < xtra_size) {
        int id   = RL16(&buf[pos+0]);
        int size = RL16(&buf[pos+2]);
        if (pos + 4 + size > xtra_size)
            break;
        if (id == 0x0001)
            return parse_zip64_extra_data(file, &buf[pos+4], size);
        pos += 4 + size;
    }

    return false;
}

static bool get_file_info(const pack_t *pack, packfile_t *file, char *name, size_t *len, bool zip64, size_t name_limit)
{
    unsigned comp_mtd, comp_len, file_len, name_size, xtra_size, comm_size, file_pos;
    byte header[ZIP_SIZECENTRALDIRITEM]; // we can't use a struct here because of packing

    *len = 0;

    if (!fread(header, sizeof(header), 1, pack->fp)) {
        Com_SetLastError("Reading central directory failed");
        return false;
    }

    // check the magic
    if (RL32(&header[0]) != ZIP_CENTRALHEADERMAGIC) {
        Com_SetLastError("Bad central directory magic");
        return false;
    }

    comp_mtd  = RL16(&header[10]);
    comp_len  = RL32(&header[20]);
    file_len  = RL32(&header[24]);
    name_size = RL16(&header[28]);
    xtra_size = RL16(&header[30]);
    comm_size = RL16(&header[32]);
    file_pos  = RL32(&header[42]);

    if (!file_len || !comp_len || !name_size || name_size >= name_limit) {
        goto skip; // skip directories and empty files
    }

    // fill in the info
    file->compmtd = comp_mtd;
    file->complen = comp_len;
    file->filelen = file_len;
    file->filepos = file_pos;
    if (!fread(name, name_size, 1, pack->fp)) {
        Com_SetLastError("Reading central directory failed");
        return false;
    }
    name[name_size] = 0;
    name_size = 0;
    if (name_limit > MAX_QPATH && !demo_safe_path(name))
        goto skip;

    if (file_pos == UINT32_MAX || file_len == UINT32_MAX || comp_len == UINT32_MAX) {
        if (!zip64) {
            Com_SetLastError("File length or position too big");
            return false;
        }
        if (!parse_extra_data(pack, file, xtra_size)) {
            Com_SetLastError("Parsing zip64 extra data failed");
            return false;
        }
        xtra_size = 0;
    }

    file->namelen = FS_NormalizePath(name);
    *len = file->namelen + 1;

skip:
    if (os_fseek(pack->fp, name_size + xtra_size + comm_size, SEEK_CUR)) {
        Com_SetLastError("Seeking to central directory failed");
        return false;
    }

    return true;
}

static pack_t *load_zip_file_ex(const char *packfile, size_t name_limit)
{
    packfile_t      *file;
    char            *name;
    size_t          len, names_len;
    uint32_t        num_disk, num_disk_cd;
    uint64_t        num_files, num_files_cd, central_ofs, central_size, central_end;
    int64_t         header_pos, extra_bytes, zip64;
    pack_t          *pack;
    FILE            *fp;
    byte            header[ZIP_SIZECENTRALHEADER64];
    int             i, header_size;

    fp = fopen(packfile, "rb");
    if (!fp) {
        Com_SetLastError(strerror(errno));
        return NULL;
    }

    header_pos = search_central_header(fp);
    if (!header_pos) {
        Com_SetLastError("No central header found");
        goto fail2;
    }

    zip64 = search_central_header64(fp, header_pos);
    if (zip64) {
        header_pos = zip64;
        header_size = ZIP_SIZECENTRALHEADER64;
    } else {
        header_size = ZIP_SIZECENTRALHEADER;
    }

    if (os_fseek(fp, header_pos, SEEK_SET)) {
        Com_SetLastError("Seeking to central header failed");
        goto fail2;
    }
    if (!fread(header, header_size, 1, fp)) {
        Com_SetLastError("Reading central header failed");
        goto fail2;
    }

    if (zip64) {
        num_disk     = RL32(&header[16]);
        num_disk_cd  = RL32(&header[20]);
        num_files    = RL64(&header[24]);
        num_files_cd = RL64(&header[32]);
        central_size = RL64(&header[40]);
        central_ofs  = RL64(&header[48]);
    } else {
        num_disk     = RL16(&header[ 4]);
        num_disk_cd  = RL16(&header[ 6]);
        num_files    = RL16(&header[ 8]);
        num_files_cd = RL16(&header[10]);
        central_size = RL32(&header[12]);
        central_ofs  = RL32(&header[16]);
    }

    if (num_files_cd != num_files || num_disk_cd != 0 || num_disk != 0) {
        Com_SetLastError("Unsupported multi-part archive");
        goto fail2;
    }
    if (num_files_cd < 1) {
        Com_SetLastError("No files");
        goto fail2;
    }
    if (num_files_cd > ZIP_MAXFILES) {
        Com_SetLastError("Too many files");
        goto fail2;
    }

    central_end = central_ofs + central_size;
    if (central_end > header_pos || central_end < central_ofs) {
        Com_SetLastError("Bad central directory offset");
        goto fail2;
    }

// non-zero for sfx?
    extra_bytes = header_pos - central_end;
    if (extra_bytes) {
        Com_WPrintf("%s has %"PRId64" extra bytes at the beginning\n", packfile, extra_bytes);
    }

    if (os_fseek(fp, central_ofs + extra_bytes, SEEK_SET)) {
        Com_SetLastError("Seeking to central directory failed");
        goto fail2;
    }

// allocate the pack
    pack = pack_alloc(fp, FS_ZIP, packfile, num_files_cd, num_files_cd * name_limit);

// parse the directory
    file = pack->files;
    name = pack->names;
    for (i = 0; i < num_files_cd; i++) {
        if (!get_file_info(pack, file, name, &len, zip64, name_limit)) {
            goto fail1;
        }
        if (len) {
            // fix absolute position
            if (file->filepos > INT64_MAX - extra_bytes) {
                Com_SetLastError("Bad file position");
                goto fail1;
            }
            file->filepos += extra_bytes;
            file->coherent = false;
            file->nameofs = name - pack->names;

            // advance pointers
            file++;
            name += len;
        }
    }

    num_files = file - pack->files;
    names_len = name - pack->names;

    if (!num_files) {
        Com_SetLastError("No valid files");
        goto fail1;
    }

    pack->num_files = num_files;
    pack->files = Z_Realloc(pack->files, sizeof(pack->files[0]) * num_files);
    pack->names = Z_Realloc(pack->names, names_len);

    pack_calc_hashes(pack);

    FS_DPrintf("%s: %u files, %u skipped, %u hash%s\n",
               packfile, pack->num_files, (int)(num_files_cd - num_files),
               pack->hash_size, zip64 ? ", zip64" : "");

    return pack;

fail1:
    pack_free(pack);
    return NULL;

fail2:
    fclose(fp);
    return NULL;
}
#endif

// Keep ordinary asset mounting at its original qpath contract.
#if USE_ZLIB
static pack_t *load_zip_file(const char *packfile)
{
    return load_zip_file_ex(packfile, MAX_QPATH);
}
#endif

bool FS_VisitDemoArchive(const char *path, fs_demo_archive_visit_t visit, void *arg)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    bool ok = false;
    if (os_fseek(fp, 0, SEEK_END)) goto done;
    int64_t file_size = os_ftell(fp);
    if (file_size < 12 || os_fseek(fp, 0, SEEK_SET)) goto done;

    if (FS_ExtCmp(".pak", path)) {
        byte hdr[12], item[64];
        if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) ||
            RL32(hdr) != IDPAKHEADER) goto done;
        uint32_t ofs = RL32(hdr + 4), len = RL32(hdr + 8);
        if (len % sizeof(item) || len / sizeof(item) > MAX_FILES_IN_PACK ||
            (uint64_t)ofs + len > file_size || os_fseek(fp, ofs, SEEK_SET)) goto done;
        for (unsigned i = 0; i < len / sizeof(item); i++) {
            if (!visit(arg, NULL, 0)) goto done;
            if (fread(item, 1, sizeof(item), fp) != sizeof(item)) goto done;
            char name[57];
            memcpy(name, item, 56); name[56] = 0;
            uint32_t size = RL32(item + 60);
            if ((uint64_t)RL32(item + 56) + size > file_size) continue;
            FS_ReplaceSeparators(name, '/');
            if (size && demo_safe_path(name) && FS_ExtCmp(".dm2;.mvd2", name) &&
                !visit(arg, name, size)) goto done;
        }
        ok = true;
    }
#if USE_ZLIB
    else if (FS_ExtCmp(".pkz;.zip", path)) {
        int64_t end = search_central_header(fp);
        if (!end) goto done;
        int64_t z64 = search_central_header64(fp, end);
        byte hdr[ZIP_SIZECENTRALHEADER64];
        int hsize = z64 ? ZIP_SIZECENTRALHEADER64 : ZIP_SIZECENTRALHEADER;
        if (z64) end = z64;
        if (os_fseek(fp, end, SEEK_SET) || fread(hdr, 1, hsize, fp) != hsize) goto done;
        uint64_t count = z64 ? RL64(hdr + 32) : RL16(hdr + 10);
        uint64_t count_disk = z64 ? RL64(hdr + 24) : RL16(hdr + 8);
        uint64_t bytes = z64 ? RL64(hdr + 40) : RL32(hdr + 12);
        uint64_t offset = z64 ? RL64(hdr + 48) : RL32(hdr + 16);
        if (count > ZIP_MAXFILES || count != count_disk || bytes > end || offset > end - bytes ||
            (z64 ? RL32(hdr + 16) || RL32(hdr + 20) : RL16(hdr + 4) || RL16(hdr + 6))) goto done;
        // Same prepended-data handling as the engine's archive opener.
        int64_t cursor = end - bytes;
        for (uint64_t i = 0; i < count; i++) {
            if (!visit(arg, NULL, 0)) goto done;
            byte item[ZIP_SIZECENTRALDIRITEM];
            if (cursor < 0 || cursor > end - sizeof(item) || os_fseek(fp, cursor, SEEK_SET) ||
                fread(item, 1, sizeof(item), fp) != sizeof(item) ||
                RL32(item) != ZIP_CENTRALHEADERMAGIC) goto done;
            unsigned ns = RL16(item + 28), xs = RL16(item + 30), cs = RL16(item + 32);
            cursor += sizeof(item) + ns + xs + cs;
            if (cursor > end) goto done;
            if (!ns || ns >= MAX_OSPATH || (RL16(item + 8) & 1) ||
                (RL16(item + 10) != 0 && RL16(item + 10) != Z_DEFLATED)) continue;
            char name[MAX_OSPATH];
            if (fread(name, 1, ns, fp) != ns) goto done;
            name[ns] = 0;
            if (strlen(name) != ns) continue;
            FS_ReplaceSeparators(name, '/');
            if (!demo_safe_path(name) || !FS_ExtCmp(".dm2;.mvd2", name)) continue;
            packfile_t file = { .filelen = RL32(item + 24), .complen = RL32(item + 20),
                                .filepos = RL32(item + 42) };
            if (file.filelen == UINT32_MAX || file.complen == UINT32_MAX || file.filepos == UINT32_MAX) {
                byte extra[0xffff];
                bool found = false;
                if (fread(extra, 1, xs, fp) != xs) goto done;
                for (unsigned x = 0; x + 4 <= xs;) {
                    unsigned len = RL16(extra + x + 2);
                    if (len > xs - x - 4) break;
                    if (RL16(extra + x) == 1) {
                        found = parse_zip64_extra_data(&file, extra + x + 4, len);
                        break;
                    }
                    x += 4 + len;
                }
                if (!found) continue;
            }
            if (file.filelen > 0 && file.filelen <= INT64_MAX &&
                !visit(arg, name, file.filelen)) goto done;
        }
        ok = true;
    }
#endif
done:
    fclose(fp);
    return ok;
}

// This is complicated as we need pakXX.pak loaded first,
// sorted in numerical order, then the rest of the paks in
// alphabetical order, e.g. pak0.pak, pak2.pak, pak17.pak, abc.pak...
static int pakcmp(const void *p1, const void *p2)
{
    char *s1 = *(char **)p1;
    char *s2 = *(char **)p2;

    if (!Q_stricmpn(s1, "pak", 3)) {
        if (!Q_stricmpn(s2, "pak", 3)) {
            unsigned long n1 = strtoul(s1 + 3, &s1, 10);
            unsigned long n2 = strtoul(s2 + 3, &s2, 10);
            if (n1 > n2) {
                return 1;
            }
            if (n1 < n2) {
                return -1;
            }
            goto alphacmp;
        }
        return -1;
    }
    if (!Q_stricmpn(s2, "pak", 3)) {
        return 1;
    }

alphacmp:
    return Q_stricmp(s1, s2);
}

// sets fs_gamedir, adds the directory to the head of the path,
// then loads and adds pak*.pak, then anything else in alphabethical order.
static void mount_game_dir(unsigned mode, const char *base, const char *game, bool skip_if_not_exist,
                           char directory[MAX_OSPATH], searchpath_t **paths)
{
    searchpath_t    *search;
    pack_t          *pack;
    listfiles_t     list;
    int             i;
    char            path[MAX_OSPATH];
    size_t          len;

    len = Q_concat(directory, MAX_OSPATH, base, "/", game);
    if (len >= MAX_OSPATH) {
        Com_EPrintf("%s: refusing oversize path\n", __func__);
        return;
    }

    if (skip_if_not_exist && os_access(directory, F_OK) == -1) {
        Com_DPrintf("%s does not exist, skipping\n", directory);
        return;
    }

#ifdef _WIN32
    FS_ReplaceSeparators(directory, '/');
#endif

    // add the directory to the search path
    search = FS_Malloc(sizeof(*search) + len);
    search->mode = mode;
    search->pack = NULL;
    memcpy(search->filename, directory, len + 1);
    search->next = *paths;
    *paths = search;

    // add any pack files
    memset(&list, 0, sizeof(list));
#if USE_ZLIB
    list.filter = ".pak;.pkz";
#else
    list.filter = ".pak";
#endif
    list.baselen = len + 1;
    Sys_ListFiles_r(&list, directory, 0);
    if (!list.count) {
        return;
    }

    qsort(list.files, list.count, sizeof(list.files[0]), pakcmp);

    for (i = 0; i < list.count; i++) {
        len = Q_concat(path, sizeof(path), directory, "/", list.files[i]);
        if (len >= sizeof(path)) {
            Com_EPrintf("%s: refusing oversize path\n", __func__);
            continue;
        }
#if USE_ZLIB
        // FIXME: guess packfile type by contents instead?
        if (len > 4 && !Q_stricmp(path + len - 4, ".pkz"))
            pack = load_zip_file(path);
        else
#endif
            pack = load_pak_file(path);
        if (!pack) {
            Com_EPrintf("Couldn't load %s: %s\n", path, Com_GetLastError());
            continue;
        }
        search = FS_Malloc(sizeof(*search));
        search->mode = mode;
        search->filename[0] = 0;
        search->pack = pack_get(pack);
        search->next = *paths;
        *paths = search;
    }

    for (i = 0; i < list.count; i++) {
        Z_Free(list.files[i]);
    }
    Z_Free(list.files);
}

static void add_game_dir(unsigned mode, const char *base, const char *game, bool skip_if_not_exist)
{
    mount_game_dir(mode, base, game, skip_if_not_exist, fs_gamedir, &fs_searchpaths);
}

/*
=================
FS_NextPath
=================
*/
const char *FS_NextPath(const char *path)
{
    searchpath_t *search;
    const char *prev = NULL;

    for (search = fs_searchpaths; search; search = search->next) {
        if (search->pack)
            continue;
        if (path == prev)
            return search->filename;
        prev = search->filename;
    }

    return NULL;
}

/*
=================
FS_CopyInfo
=================
*/
file_info_t *FS_CopyInfo(const char *name, int64_t size, time_t ctime, time_t mtime)
{
    file_info_t *out;
    size_t len;

    if (!name) {
        return NULL;
    }

    len = strlen(name);
    out = FS_Mallocz(sizeof(*out) + len);
    out->size = size;
    out->ctime = ctime;
    out->mtime = mtime;
    memcpy(out->name, name, len + 1);

    return out;
}

void **FS_CopyList(void **list, int count)
{
    void **out;
    int i;

    if (!count) {
        return NULL;
    }

    out = FS_Malloc(sizeof(void *) * (count + 1));
    for (i = 0; i < count; i++) {
        out[i] = list[i];
    }
    out[i] = NULL;

    return out;
}

bool FS_WildCmp(const char *filter, const char *string)
{
    do {
        if (Com_WildCmpEx(filter, string, ';', true)) {
            return true;
        }
        filter = strchr(filter, ';');
        if (filter) filter++;
    } while (filter);

    return false;
}

bool FS_ExtCmp(const char *ext, const char *name)
{
    size_t name_len = strlen(name);

    while (1) {
        char *p = Q_strchrnul(ext, ';');
        size_t len = p - ext;
        if (name_len >= len && !Q_stricmpn(name + name_len - len, ext, len))
            return true;
        if (!*p)
            break;
        ext = p + 1;
    }

    return false;
}

static int infocmp(const void *p1, const void *p2)
{
    file_info_t *n1 = *(file_info_t **)p1;
    file_info_t *n2 = *(file_info_t **)p2;

    return FS_pathcmp(n1->name, n2->name);
}

static int alphacmp(const void *p1, const void *p2)
{
    char *s1 = *(char **)p1;
    char *s2 = *(char **)p2;

    return FS_pathcmp(s1, s2);
}

/*
=================
FS_ListFiles
=================
*/
void **FS_ListFiles(const char *path, const char *filter, unsigned flags, int *count_p)
{
    searchpath_t    *search;
    pack_t          *pack;
    packfile_t      *file;
    void            *info;
    int             i, j;
    char            normalized[MAX_OSPATH], buffer[MAX_OSPATH];
    size_t          len, pathlen;
    char            *s, *p;

    if (count_p) {
        *count_p = 0;
    }

    if (!fs_searchpaths) {
        return NULL; // not yet initialized
    }

    if (!path) {
        path = "";
        pathlen = 0;
    } else {
        // normalize the path
        pathlen = FS_NormalizePathBuffer(normalized, path, sizeof(normalized));
        if (pathlen >= sizeof(normalized)) {
            return NULL;
        }

        path = normalized;
    }

    // can't mix directory search with other flags
    if ((flags & FS_SEARCH_DIRSONLY) && (flags & FS_SEARCH_MASK & ~FS_SEARCH_DIRSONLY)) {
        return NULL;
    }

    listfiles_t list = { .filter = filter, .flags = flags };
    path_valid_t valid = PATH_NOT_CHECKED;

    flags = default_lookup_flags(flags);

    for (search = fs_searchpaths; search; search = search->next) {
        if ((flags & search->mode & FS_PATH_MASK) == 0 ||
            (flags & search->mode & FS_DIR_MASK ) == 0) {
            continue;
        }
        if (search->pack) {
            if ((flags & FS_TYPE_MASK) == FS_TYPE_REAL) {
                continue; // don't search in paks
            }

            pack = search->pack;
            for (i = 0; i < pack->num_files; i++) {
                file = &pack->files[i];
                s = pack->names + file->nameofs;

                // check path
                if (pathlen) {
                    if (file->namelen < pathlen) {
                        continue;
                    }
                    if (FS_pathcmpn(s, path, pathlen)) {
                        continue;
                    }
                    if (s[pathlen] != '/') {
                        continue;   // matched prefix must be a directory
                    }
                    if (!(flags & FS_SEARCH_SAVEPATH)) {
                        s += pathlen + 1;   // skip path
                    }
                }

                // check for subdirectory
                if (!(flags & (FS_SEARCH_BYFILTER | FS_SEARCH_RECURSIVE | FS_SEARCH_DIRSONLY))) {
                    p = s;
                    if (flags & FS_SEARCH_SAVEPATH && pathlen) {
                        p += pathlen + 1;
                    }
                    if (strchr(p, '/')) {
                        continue;   // don't search in subdirectories
                    }
                }

                // check filter
                if (filter) {
                    if (flags & FS_SEARCH_BYFILTER) {
                        if (!FS_WildCmp(filter, s)) {
                            continue;
                        }
                    } else {
                        if (!FS_ExtCmp(filter, s)) {
                            continue;
                        }
                    }
                }

                // copy name off
                if (flags & (FS_SEARCH_DIRSONLY | FS_SEARCH_STRIPEXT)) {
                    Q_strlcpy(buffer, s, sizeof(buffer));
                    s = buffer;
                }

                // hacky directory search support for pak files
                if (flags & FS_SEARCH_DIRSONLY) {
                    p = s;
                    if (flags & FS_SEARCH_SAVEPATH && pathlen) {
                        p += pathlen + 1;
                    }
                    p = strchr(p, '/');
                    if (!p) {
                        continue;   // does not have directory component
                    }
                    *p = 0;
                    for (j = 0; j < list.count; j++) {
                        if (!FS_pathcmp(list.files[j], s)) {
                            break;
                        }
                    }
                    if (j != list.count) {
                        continue;   // already listed this directory
                    }
                }

                // strip extension
                if (flags & FS_SEARCH_STRIPEXT) {
                    *COM_FileExtension(s) = 0;
                }

                if (!*s) {
                    continue;
                }

                // copy info off
                if (flags & FS_SEARCH_EXTRAINFO) {
                    info = FS_CopyInfo(s, file->filelen, 0, 0);
                } else {
                    info = FS_CopyString(s);
                }

                list.files = FS_ReallocList(list.files, list.count + 1);
                list.files[list.count++] = info;

                if (list.count >= MAX_LISTED_FILES) {
                    break;
                }
            }
        } else {
            if ((flags & FS_TYPE_MASK) == FS_TYPE_PAK) {
                continue; // don't search in filesystem
            }

            len = strlen(search->filename) + 1;

            if (pathlen) {
                if (valid == PATH_NOT_CHECKED) {
                    valid = FS_ValidatePath(path);
                }
                if (valid == PATH_INVALID) {
                    continue;
                }
                if (Q_concat(buffer, sizeof(buffer), search->filename, "/", path) >= sizeof(buffer)) {
                    continue;
                }
                if (!(flags & FS_SEARCH_SAVEPATH)) {
                    len += pathlen + 1; // skip path
                }
                s = buffer;
            } else {
                s = search->filename;
            }

            list.baselen = len;
            Sys_ListFiles_r(&list, s, 0);
        }

        if (list.count >= MAX_LISTED_FILES) {
            break;
        }
    }

    FS_FinalizeList(&list);

    if (count_p) {
        *count_p = list.count;
    }

    return list.files;
}

void **FS_FinalizeList(listfiles_t *list)
{
    int total;

    if (!list->count) {
        Q_assert(!list->files);
        return NULL;
    }

    if (list->flags & FS_SEARCH_EXTRAINFO) {
        // TODO
        qsort(list->files, list->count, sizeof(list->files[0]), infocmp);
        total = list->count;
    } else {
        // sort alphabetically
        qsort(list->files, list->count, sizeof(list->files[0]), alphacmp);
        total = 0;

        // remove duplicates
        for (int i = 0; i < list->count; i++) {
            char *info = list->files[i];
            while (i + 1 < list->count && !FS_pathcmp(list->files[i + 1], info)) {
                Z_Free(list->files[++i]);
            }
            list->files[total++] = info;
        }
        list->count = total;
    }

    // NULL terminate
    list->files = FS_ReallocList(list->files, total + 1);
    list->files[total] = NULL;

    return list->files;
}

/*
=================
FS_FreeList
=================
*/
void FS_FreeList(void **list)
{
    void **p;

    if (!list) {
        return;
    }

    for (p = list; *p; p++) {
        Z_Free(*p);
    }

    Z_Free(list);
}

void FS_File_g(const char *path, const char *ext, unsigned flags, genctx_t *ctx)
{
    int i, numFiles;
    void **list;
    char *s;

    list = FS_ListFiles(path, ext, flags, &numFiles);
    if (!list) {
        return;
    }

    for (i = 0; i < numFiles; i++) {
        s = list[i];
        if (ctx->count < ctx->size && !strncmp(s, ctx->partial, ctx->length)) {
            ctx->matches = Z_Realloc(ctx->matches, Q_ALIGN(ctx->count + 1, MIN_MATCHES) * sizeof(char *));
            ctx->matches[ctx->count++] = s;
        } else {
            Z_Free(s);
        }
    }

    Z_Free(list);
}

static void print_file_list(const char *path, const char *ext, unsigned flags)
{
    void    **list;
    int     i, total;

    list = FS_ListFiles(path, ext, flags, &total);
    for (i = 0; i < total; i++) {
        Com_Printf("%s\n", (char *)list[i]);
    }
    Com_Printf("%i files listed\n", total);
    FS_FreeList(list);
}

/*
============
FS_FDir_f
============
*/
static void FS_FDir_f(void)
{
    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <filter>\n", Cmd_Argv(0));
        return;
    }

    print_file_list(NULL, Cmd_Argv(1), FS_SEARCH_BYFILTER);
}

/*
============
FS_Dir_f
============
*/
static void FS_Dir_f(void)
{
    char    *path, *ext;

    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <directory> [.extension]\n", Cmd_Argv(0));
        return;
    }

    path = Cmd_Argv(1);
    if (Cmd_Argc() > 2) {
        ext = Cmd_Argv(2);
    } else {
        ext = NULL;
    }

    print_file_list(path, ext, 0);
}

/*
============
FS_WhereIs_f

Verbosely looks up a filename with exactly the same logic as expand_open_file_read.
============
*/
static void FS_WhereIs_f(void)
{
    char            normalized[MAX_OSPATH], fullpath[MAX_OSPATH];
    searchpath_t    *search;
    pack_t          *pak;
    packfile_t      *entry;
    symlink_t       *link;
    unsigned        hash;
    file_info_t     info;
    int             ret, total;
    path_valid_t    valid;
    size_t          len, namelen;
    bool            report_all;

    if (Cmd_Argc() < 2) {
        Com_Printf("Usage: %s <path> [all]\n", Cmd_Argv(0));
        return;
    }

// normalize path
    namelen = FS_NormalizePathBuffer(normalized, Cmd_Argv(1), MAX_OSPATH);
    if (namelen >= MAX_OSPATH) {
        Com_Printf("Refusing to lookup oversize path.\n");
        return;
    }

// expand hard symlinks
    link = expand_links(&fs_hard_links, normalized, &namelen);
    if (link) {
        if (namelen >= MAX_OSPATH) {
            Com_Printf("Oversize symbolic link ('%s --> '%s').\n",
                       link->name, link->target);
            return;
        }

        Com_Printf("Symbolic link ('%s' --> '%s') in effect.\n",
                   link->name, link->target);
    }

    report_all = Cmd_Argc() >= 3;
    total = 0;
    link = NULL;

// reject empty paths
    if (namelen == 0) {
        Com_Printf("Refusing to lookup empty path.\n");
        return;
    }

recheck:

// warn about non-standard path length
    if (namelen >= MAX_QPATH) {
        Com_Printf("Not searching for '%s' in pack files "
                   "since path length exceedes %d characters.\n",
                   normalized, MAX_QPATH - 1);
    }

    hash = FS_HashPath(normalized, 0);

    valid = PATH_NOT_CHECKED;

// search through the path, one element at a time
    for (search = fs_searchpaths; search; search = search->next) {
        // is the element a pak file?
        if (search->pack) {
            // don't bother searching in paks if length exceedes MAX_QPATH
            if (namelen >= MAX_QPATH) {
                continue;
            }
            // look through all the pak file elements
            pak = search->pack;
            entry = pak->file_hash[hash & (pak->hash_size - 1)];
            for (; entry; entry = entry->hash_next) {
                if (entry->namelen != namelen) {
                    continue;
                }
                if (!FS_pathcmp(pak->names + entry->nameofs, normalized)) {
                    // found it!
                    Com_Printf("%s/%s (%"PRId64" bytes)\n", pak->filename,
                               normalized, entry->filelen);
                    if (!report_all) {
                        return;
                    }
                    total++;
                }
            }
        } else {
            if (valid == PATH_NOT_CHECKED) {
                valid = FS_ValidatePath(normalized);
                if (valid == PATH_INVALID) {
                    // warn about invalid path
                    Com_Printf("Not searching for '%s' in physical file "
                               "system since path contains invalid characters.\n",
                               normalized);
                }
            }
            if (valid == PATH_INVALID) {
                continue;
            }

            // check a file in the directory tree
            len = Q_concat(fullpath, MAX_OSPATH,
                           search->filename, "/", normalized);
            if (len >= MAX_OSPATH) {
                Com_WPrintf("Full path length '%s/%s' exceeded %d characters.\n",
                            search->filename, normalized, MAX_OSPATH - 1);
                if (!report_all) {
                    return;
                }
                continue;
            }

            ret = get_path_info(fullpath, &info);

#ifndef _WIN32
            if (ret == Q_ERR(ENOENT) && valid == PATH_MIXED_CASE) {
                Q_strlwr(fullpath + strlen(search->filename) + 1);
                ret = get_path_info(fullpath, &info);
                if (ret == Q_ERR_SUCCESS)
                    Com_Printf("Physical path found after converting to lower case.\n");
            }
#endif

            if (ret == Q_ERR_SUCCESS) {
                Com_Printf("%s (%"PRId64" bytes)\n", fullpath, info.size);
                if (!report_all) {
                    return;
                }
                total++;
            } else if (ret != Q_ERR(ENOENT)) {
                Com_EPrintf("Couldn't get info on '%s': %s\n",
                            fullpath, Q_ErrorString(ret));
                if (!report_all) {
                    return;
                }
            }
        }
    }

    if ((total == 0 || report_all) && link == NULL) {
        // expand soft symlinks
        link = expand_links(&fs_soft_links, normalized, &namelen);
        if (link) {
            if (namelen >= MAX_OSPATH) {
                Com_Printf("Oversize symbolic link ('%s --> '%s').\n",
                           link->name, link->target);
                return;
            }

            Com_Printf("Symbolic link ('%s' --> '%s') in effect.\n",
                       link->name, link->target);
            goto recheck;
        }
    }

    if (total) {
        Com_Printf("%d instances of %s\n", total, normalized);
    } else {
        Com_Printf("%s was not found\n", normalized);
    }
}

/*
============
FS_Path_f
============
*/
static void FS_Path_f(void)
{
    searchpath_t *s;
    int numFilesInPAK = 0;
#if USE_ZLIB
    int numFilesInZIP = 0;
#endif
    Com_Printf("Current search path:\n");
    for (s = fs_searchpaths; s; s = s->next) {
        if (s->pack) {
#if USE_ZLIB
            if (s->pack->type == FS_ZIP)
                numFilesInZIP += s->pack->num_files;
            else
#endif
                numFilesInPAK += s->pack->num_files;
            Com_Printf("%s (%i files)\n", s->pack->filename, s->pack->num_files);
        } else {
            Com_Printf("%s\n", s->filename);
        }
    }

    if (numFilesInPAK) {
        Com_Printf("%i files in PAK files\n", numFilesInPAK);
    }

#if USE_ZLIB
    if (numFilesInZIP) {
        Com_Printf("%i files in PKZ files\n", numFilesInZIP);
    }
#endif
}

#if USE_DEBUG
/*
================
FS_Stats_f
================
*/
static void FS_Stats_f(void)
{
    searchpath_t *path;
    pack_t *pack, *maxpack = NULL;
    packfile_t *file, *max = NULL;
    int i;
    int len, maxLen = 0;
    int totalHashSize, totalLen;

    totalHashSize = totalLen = 0;
    for (path = fs_searchpaths; path; path = path->next) {
        if (!(pack = path->pack)) {
            continue;
        }
        for (i = 0; i < pack->hash_size; i++) {
            if (!(file = pack->file_hash[i])) {
                continue;
            }
            len = 0;
            for (; file; file = file->hash_next) {
                len++;
            }
            if (maxLen < len) {
                max = pack->file_hash[i];
                maxpack = pack;
                maxLen = len;
            }
            totalLen += len;
            totalHashSize++;
        }
        //totalHashSize += pack->hash_size;
    }

    Com_Printf("File slots allocated: %d\n", fs_num_files);
    Com_Printf("Total calls to open_file_read: %u\n", fs_count_read);
    Com_Printf("Total path comparisons: %u\n", fs_count_strcmp);
    Com_Printf("Total calls to open_from_disk: %u\n", fs_count_open);
    Com_Printf("Total mixed-case reopens: %u\n", fs_count_strlwr);

    if (!totalHashSize) {
        Com_Printf("No stats to display\n");
        return;
    }

    Com_Printf("Maximum hash bucket length is %d, average is %.2f\n", maxLen, (float)totalLen / totalHashSize);
    if (max) {
        Com_Printf("Dumping longest bucket (%s):\n", maxpack->filename);
        for (file = max; file; file = file->hash_next) {
            Com_Printf("%s\n", maxpack->names + file->nameofs);
        }
    }
}
#endif // USE_DEBUG

static void FS_Link_g(genctx_t *ctx)
{
    list_t *list;
    symlink_t *link;

    if (!strncmp(Cmd_Argv(ctx->argnum - 1), "soft", 4))
        list = &fs_soft_links;
    else
        list = &fs_hard_links;

    FOR_EACH_SYMLINK(link, list)
        Prompt_AddMatch(ctx, link->name);
}

static void FS_Link_c(genctx_t *ctx, int argnum)
{
    if (argnum == 1) {
        FS_Link_g(ctx);
    }
}

static void free_all_links(list_t *list)
{
    symlink_t *link, *next;

    FOR_EACH_SYMLINK_SAFE(link, next, list) {
        Z_Free(link->target);
        Z_Free(link);
    }

    List_Init(list);
}

static void FS_UnLink_f(void)
{
    static const cmd_option_t options[] = {
        { "a", "all", "delete all links" },
        { "h", "help", "display this message" },
        { NULL }
    };
    list_t *list;
    symlink_t *link;
    char *name;
    int c;

    if (!strncmp(Cmd_Argv(0), "soft", 4))
        list = &fs_soft_links;
    else
        list = &fs_hard_links;

    while ((c = Cmd_ParseOptions(options)) != -1) {
        switch (c) {
        case 'h':
            Cmd_PrintUsage(options, "<name>");
            Com_Printf("Deletes a symbolic link with the specified name.");
            Cmd_PrintHelp(options);
            return;
        case 'a':
            free_all_links(list);
            Com_Printf("Deleted all symbolic links.\n");
            return;
        default:
            return;
        }
    }

    name = cmd_optarg;
    if (!name[0]) {
        Com_Printf("Missing name argument.\n");
        Cmd_PrintHint();
        return;
    }

    FOR_EACH_SYMLINK(link, list) {
        if (!FS_pathcmp(link->name, name)) {
            List_Remove(&link->entry);
            Z_Free(link->target);
            Z_Free(link);
            return;
        }
    }

    Com_Printf("Symbolic link '%s' does not exist.\n", name);
}

static void FS_Link_f(void)
{
    int argc, count;
    list_t *list;
    symlink_t *link;
    size_t namelen, targlen;
    char name[MAX_OSPATH];
    char target[MAX_OSPATH];

    if (!strncmp(Cmd_Argv(0), "soft", 4))
        list = &fs_soft_links;
    else
        list = &fs_hard_links;

    argc = Cmd_Argc();
    if (argc == 1) {
        count = 0;
        FOR_EACH_SYMLINK(link, list) {
            Com_Printf("%s --> %s\n", link->name, link->target);
            count++;
        }
        Com_Printf("------------------\n"
                   "%d symbolic link%s listed.\n", count, count == 1 ? "" : "s");
        return;
    }

    if (argc != 3) {
        Com_Printf("Usage: %s <name> <target>\n"
                   "Creates symbolic link to target with the specified name.\n"
                   "Virtual quake paths are accepted.\n"
                   "Links are effective only for reading.\n",
                   Cmd_Argv(0));
        return;
    }

    namelen = FS_NormalizePathBuffer(name, Cmd_Argv(1), sizeof(name));
    if (namelen == 0 || namelen >= sizeof(name)) {
        Com_Printf("Invalid symbolic link name.\n");
        return;
    }

    targlen = FS_NormalizePathBuffer(target, Cmd_Argv(2), sizeof(target));
    if (targlen == 0 || targlen >= sizeof(target)) {
        Com_Printf("Invalid symbolic link target.\n");
        return;
    }

    // search for existing link with this name
    FOR_EACH_SYMLINK(link, list) {
        if (!FS_pathcmp(link->name, name)) {
            Z_Free(link->target);
            goto update;
        }
    }

    // create new link
    link = FS_Malloc(sizeof(*link) + namelen);
    memcpy(link->name, name, namelen + 1);
    link->namelen = namelen;
    List_Append(list, &link->entry);

update:
    link->target = FS_CopyString(target);
    link->targlen = targlen;
}

static void free_search_path(searchpath_t *path)
{
    pack_put(path->pack);
    Z_Free(path);
}

// Main-thread preview of the same PAK/PKZ and loose-file ordering as a mod
// switch. The installed game's search paths and console variables stay live.
int FS_LoadFileForGame(const char *game, const char *path, void **out)
{
    if (!game || !*game || !strcmp(game, BASEGAME))
        return load_file_from(path, out, FS_PATH_BASE, TAG_FILESYSTEM, fs_base_searchpaths);
    if (!strcmp(game, FS_ActiveGame()))
        return FS_LoadFile(path, out);
    if (strspn(game, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != strlen(game))
        return Q_ERR_INVALID_PATH;
    searchpath_t *paths = fs_base_searchpaths;
    char directory[MAX_OSPATH];
    const char *home = sys_homedir->string;
    mount_game_dir(FS_PATH_GAME | FS_DIR_BASE, sys_basedir->string, game, *home, directory, &paths);
    if (*home)
        mount_game_dir(FS_PATH_GAME | FS_DIR_HOME, home, game, false, directory, &paths);
    int len = load_file_from(path, out, 0, TAG_FILESYSTEM, paths);
    while (paths != fs_base_searchpaths) {
        searchpath_t *next = paths->next;
        free_search_path(paths);
        paths = next;
    }
    return len;
}

static void free_all_paths(void)
{
    searchpath_t *path, *next;

    for (path = fs_searchpaths; path; path = next) {
        next = path->next;
        free_search_path(path);
    }

    fs_searchpaths = NULL;
}

static void free_game_paths(void)
{
    searchpath_t *path, *next;

    for (path = fs_searchpaths; path != fs_base_searchpaths; path = next) {
        next = path->next;
        free_search_path(path);
    }

    fs_searchpaths = fs_base_searchpaths;
}

// game needs this for localized map messages
static void add_game_kpf(unsigned mode, const char *dir)
{
#if USE_ZLIB
    char path[MAX_OSPATH];
    pack_t *pack;
    searchpath_t *search;

    if (Q_snprintf(path, sizeof(path), "%s/Q2Game.kpf", dir) >= sizeof(path))
        return;

    pack = load_zip_file(path);
    if (!pack)
        return;

    search = FS_Malloc(sizeof(*search));
    search->mode = mode;
    search->filename[0] = 0;
    search->pack = pack_get(pack);
    search->next = fs_searchpaths;
    fs_searchpaths = search;
#endif
}

static void setup_base_paths(void)
{
    const char *base = sys_basedir->string;
    const char *home = sys_homedir->string;

    add_game_kpf(FS_PATH_BASE | FS_DIR_BASE, base);
    add_game_dir(FS_PATH_BASE | FS_DIR_BASE, base, BASEGAME, *home);

    if (*home) {
        add_game_kpf(FS_PATH_BASE | FS_DIR_HOME, home);
        add_game_dir(FS_PATH_BASE | FS_DIR_HOME, home, BASEGAME, false);
    }

    fs_base_searchpaths = fs_searchpaths;
}

// Sets the gamedir and path to a different directory.
static void setup_game_paths(void)
{
    const char *base = sys_basedir->string;
    const char *home = sys_homedir->string;

    if (fs_game->string[0]) {
        // add system path first
        add_game_dir(FS_PATH_GAME | FS_DIR_BASE, base, fs_game->string, *home);

        // home paths override system paths
        if (*home) {
            add_game_dir(FS_PATH_GAME | FS_DIR_HOME, home, fs_game->string, false);
        }
    }

    // this var is set for compatibility with server browsers, etc
    Cvar_FullSet("gamedir", fs_game->string, CVAR_ROM | CVAR_SERVERINFO, FROM_CODE);

    // this var is used by the game library to find it's home directory
    Cvar_FullSet("fs_gamedir", fs_gamedir, CVAR_ROM, FROM_CODE);

    /* Commit the requested identity only after its filesystem paths are
     * mounted.  fs_game changes before its callback runs, so using it during
     * CL_RestartFilesystem's pre-switch write would select the new logical
     * target while FS_OpenFile still resolves against the old fs_gamedir. */
    Q_strlcpy(fs_active_game, fs_game->string, sizeof(fs_active_game));
}

static void setup_base_gamedir(void)
{
    if (sys_homedir->string[0]) {
        Q_snprintf(fs_gamedir, sizeof(fs_gamedir), "%s/"BASEGAME, sys_homedir->string);
    } else {
        Q_snprintf(fs_gamedir, sizeof(fs_gamedir), "%s/"BASEGAME, sys_basedir->string);
    }
#ifdef _WIN32
    FS_ReplaceSeparators(fs_gamedir, '/');
#endif
}

/*
================
FS_Restart

Unless total is true, reloads paks only up to base dir
================
*/
void FS_Restart(bool total)
{
    Com_Printf("----- FS_Restart -----\n");

    if (total) {
        // perform full reset
        free_all_paths();
        setup_base_paths();
    } else {
        // just change gamedir
        free_game_paths();
        setup_base_gamedir();
    }

    setup_game_paths();

    SV_RestartFilesystem();

    FS_Path_f();

    Com_Printf("----------------------\n");
}

/*
============
FS_Restart_f

Console command to fully re-start the file system.
============
*/
static void FS_Restart_f(void)
{
    CL_RestartFilesystem(true);
}

static const cmdreg_t c_fs[] = {
    { "path", FS_Path_f },
    { "fdir", FS_FDir_f },
    { "dir", FS_Dir_f },
#if USE_DEBUG
    { "fs_stats", FS_Stats_f },
#endif
    { "whereis", FS_WhereIs_f },
    { "link", FS_Link_f, FS_Link_c },
    { "unlink", FS_UnLink_f, FS_Link_c },
    { "softlink", FS_Link_f, FS_Link_c },
    { "softunlink", FS_UnLink_f, FS_Link_c },
    { "fs_restart", FS_Restart_f },

    { NULL }
};

/*
================
FS_Shutdown
================
*/
void FS_Shutdown(void)
{
    file_t *file;
    int i;

    if (!fs_searchpaths) {
        return;
    }

    // close file handles
    for (i = 0, file = fs_files; i < fs_num_files; i++, file++) {
        if (file->type != FS_FREE) {
            Com_WPrintf("%s: closing handle %d\n", __func__, i + 1);
            FS_CloseFile(i + 1);
        }
    }
    fs_num_files = 0;

    // free symbolic links
    free_all_links(&fs_hard_links);
    free_all_links(&fs_soft_links);

    // free search paths
    free_all_paths();

#if USE_ZLIB
    inflateEnd(&fs_zipstream.stream);
#endif

    Z_LeakTest(TAG_FILESYSTEM);

    Cmd_Deregister(c_fs);
}

/*
===============
FS_ResolveModRelativeFile

Q2PRO-X 1.5 mod-config presets.  Resolve `relpath` inside the EXACT mod root
`mod`, which may be a mod that is not currently active, and prove the file
could really be executed by the ordinary `exec` path.

The engine's own precedence is preserved: a home-directory root wins over the
installation root, exactly as `setup_game_paths` orders them.  `out_from_home`
reports which root actually answered so diagnostics can name it.

Callers pass a path that has already been validated and normalised by the
presets catalog core; this function additionally refuses anything that
`FS_ValidatePath` would refuse, so a hand-written catalog cannot smuggle a
traversal past the UI.
===============
*/
const char *FS_ModFileResultName(fs_modfile_t r)
{
    switch (r) {
    case FS_MODFILE_OK:         return "ok";
    case FS_MODFILE_INVALID:    return "the path is not valid inside a mod";
    case FS_MODFILE_NOT_FOUND:  return "no such file in that mod";
    case FS_MODFILE_NOT_A_FILE: return "that name is not a regular file";
    case FS_MODFILE_UNREADABLE: return "the file could not be read";
    case FS_MODFILE_BINARY:     return "the file is binary, not a config";
    case FS_MODFILE_TOO_BIG:    return "the config is too large to execute";
    default:                    return "unknown result";
    }
}

static fs_modfile_t fs_modfile_check_content_(const char *os_path,
                                              size_t max_exec_size)
{
    FILE *fp;
    file_info_t info;
    int ret = get_path_info(os_path, &info);

    if (ret == Q_ERR(EISDIR) || ret == Q_ERR_FILE_NOT_REGULAR)
        return FS_MODFILE_NOT_A_FILE;
    if (ret != Q_ERR_SUCCESS)
        return FS_MODFILE_NOT_FOUND;
    if (info.size < 0)
        return FS_MODFILE_UNREADABLE;
    /* Cheap pre-check before allocating: the raw file cannot possibly fit. */
    if (!max_exec_size || (uint64_t)info.size >= max_exec_size)
        return FS_MODFILE_TOO_BIG;

    fp = fopen(os_path, "rb");
    if (!fp)
        return FS_MODFILE_UNREADABLE;

    size_t size = (size_t)info.size;
    char *buf = Z_Malloc(size + 1);
    if (!buf) {
        fclose(fp);
        return FS_MODFILE_UNREADABLE;
    }
    size_t got = size ? fread(buf, 1, size, fp) : 0;
    fclose(fp);
    if (got != size) {
        Z_Free(buf);
        return FS_MODFILE_UNREADABLE;   /* partial read fails closed */
    }
    buf[size] = 0;

    if (memchr(buf, 0, size)) {
        Z_Free(buf);
        return FS_MODFILE_BINARY;
    }

    /* Exactly the limit Cmd_ExecuteFile enforces, measured the same way. */
    size_t compressed = COM_Compress(buf);
    Z_Free(buf);
    if (compressed >= max_exec_size)
        return FS_MODFILE_TOO_BIG;

    return FS_MODFILE_OK;
}

fs_modfile_t FS_ResolveModRelativeFileSized(const char *mod,
                                            const char *relpath,
                                            size_t max_exec_size,
                                            char *out_os_path,
                                            size_t out_size,
                                            bool *out_from_home)
{
    char normalized[MAX_OSPATH];
    char candidate[MAX_OSPATH];
    fs_modfile_t best = FS_MODFILE_NOT_FOUND;

    if (out_os_path && out_size)
        out_os_path[0] = 0;
    if (out_from_home)
        *out_from_home = false;

    if (!mod || !mod[0] || !relpath || !relpath[0])
        return FS_MODFILE_INVALID;
    /* The mod id uses the same alphabet `fs_game` itself is limited to. */
    if (!COM_IsPath(mod))
        return FS_MODFILE_INVALID;
    if (strlen(relpath) >= MAX_QPATH)
        return FS_MODFILE_INVALID;
    if (FS_NormalizePathBuffer(normalized, relpath, sizeof(normalized))
            >= sizeof(normalized))
        return FS_MODFILE_INVALID;
    if (!normalized[0] || !FS_ValidatePath(normalized))
        return FS_MODFILE_INVALID;
    /* Normalisation must not have changed the meaning: the caller already
     * rejected traversal, so anything that shifts here is suspicious. */
    if (strcmp(normalized, relpath))
        return FS_MODFILE_INVALID;

    /* Home root first: it overrides the installation root, exactly as the
     * ordinary search path is built. */
    for (int home = 1; home >= 0; home--) {
        const char *root = home ? sys_homedir->string : sys_basedir->string;
        if (!root || !root[0])
            continue;
        if (Q_concat(candidate, sizeof(candidate), root, "/", mod, "/",
                     normalized) >= sizeof(candidate))
            return FS_MODFILE_INVALID;

        fs_modfile_t r = fs_modfile_check_content_(candidate, max_exec_size);
        if (r == FS_MODFILE_OK) {
            if (out_os_path && out_size) {
                if (Q_strlcpy(out_os_path, candidate, out_size) >= out_size)
                    return FS_MODFILE_INVALID;
            }
            if (out_from_home)
                *out_from_home = home != 0;
            return FS_MODFILE_OK;
        }
        /* Remember the most specific failure so the player sees why. */
        if (r != FS_MODFILE_NOT_FOUND)
            best = r;
    }

    return best;
}

fs_modfile_t FS_ResolveModRelativeFile(const char *mod, const char *relpath,
                                       char *out_os_path, size_t out_size,
                                       bool *out_from_home)
{
    return FS_ResolveModRelativeFileSized(mod, relpath, CMD_BUFFER_SIZE,
                                          out_os_path, out_size,
                                          out_from_home);
}

/*
================
FS_AddConfigFiles
================
*/
void FS_AddConfigFiles(bool init)
{
    int flag = init ? FS_PATH_ANY : FS_PATH_GAME;
    bool run_user_configs = (init || fs_autoexec->integer);

    // SCHEMA 1.52: one physical target load = one migration context.  It
    // carries this target's identity, its own provenance and its own
    // "did the generated-config phase actually run" fact, so nothing leaks
    // from baseq2 or a previous mod into the next target's plan.
    Q2PROX_Migration_BeginTargetLoad();

    if (run_user_configs) {
        // default.cfg may come from packfile, but config.cfg and autoexec.cfg
        // must be real files within the game directory.
        Q2PROX_Migration_SetPhase(Q2PX_MIG_PHASE_DEFAULTS);
        Com_AddConfigFile(COM_DEFAULT_CFG, flag);
        /* One-time, add-only ownership bootstrap.  It reads the protected
         * base legacy source and creates only a Q2PRO-X-owned bindings file;
         * the standard q2config/config.cfg is never opened for writing. */
        Q2PROX_EnsureBindingsConfig();
        Q2PROX_Migration_SetPhase(Q2PX_MIG_PHASE_LEGACY);
        Com_AddConfigFile(COM_CONFIG_CFG, FS_TYPE_REAL | flag);
        Q2PROX_Migration_SetPhase(Q2PX_MIG_PHASE_NONE);
    }

    // The user's ordinary startup graph runs before the managed Q2PRO-X
    // targets.  A value that has already migrated into a Q2PRO-X config is
    // authoritative over stale copies left in q2config/autoexec; only an
    // actual runtime edit made after loading may replace it.
    if (run_user_configs) {
        Q2PROX_Migration_SetPhase(Q2PX_MIG_PHASE_USER);
        // autoexec.cfg from gamedir is always loaded.
        // On initial startup, always load from basedir so that baseq2/autoexec.cfg
        // (which typically execs the user's main config) is applied once.
        // On mod switch (init=false), skip the basedir autoexec - it was already
        // executed at startup and re-running it would reset user settings such as
        // video mode, player name, etc.
        if (init)
            Com_AddConfigFile(COM_AUTOEXEC_CFG, FS_TYPE_REAL | FS_PATH_BASE);
        Com_AddConfigFile(COM_AUTOEXEC_CFG, FS_TYPE_REAL | FS_PATH_GAME);
        Com_AddConfigFile(COM_POSTEXEC_CFG, FS_TYPE_REAL);
        Q2PROX_Migration_SetPhase(Q2PX_MIG_PHASE_NONE);

        /* q2config/config.cfg and the ordinary autoexec/postexec graph are
         * read-only legacy inputs.  The complete Q2PRO-X-owned binding
         * snapshot is the final persistent startup authority: old user cfgs
         * may still provide aliases/cvars, but cannot silently restore stale
         * binds over choices already saved by Q2PRO-X.  MOD_PRESET and real
         * post-startup manual edits remain stronger runtime layers. */
        Q2PROX_Migration_SetPhase(Q2PX_MIG_PHASE_LEGACY);
        Com_AddConfigFile(COM_Q2PROX_BINDINGS_CFG,
                          FS_TYPE_REAL | FS_PATH_BASE);
        Q2PROX_Migration_SetPhase(Q2PX_MIG_PHASE_NONE);
    }

    // Q2PRO-X managed cvars/binds.  Not gated by fs_autoexec: Q2PRO-X config
    // must apply on every mod switch.
    //
    // 2026-04-25 storage split: the base global cfg (q2pro-x.cfg)
    // is now GLOBAL-only post-migration.  Base LOCAL values live in
    // the sibling q2pro-x.local.cfg.  The legacy BASE load still
    // accepts GLOBAL + LOCAL so old installs whose global cfg still
    // carries the pre-split LOCAL-fallback block migrate forward on
    // first load; writes after migration split the scopes.
    //
    // 1. Global base from baseq2/q2pro-x/q2pro-x.cfg (GLOBAL; legacy
    //    files may also contain LOCAL lines - accepted for import).
    Q2PROX_RestoreTargetFromBackupIfNeeded(COM_Q2PROX_CFG, true);
    Cvar_SetQ2proxLoadScope(Q2PROX_LOAD_BASE, "baseq2/" COM_Q2PROX_CFG);
    Com_AddConfigFile(COM_Q2PROX_CFG, FS_TYPE_REAL | FS_PATH_BASE);
    // On a game switch (init=false here is only ever the mod-switch path, run with
    // fs_game_switching set), reset live LOCAL Q2PRO-X state to defaults before the
    // per-target local layer applies.  Otherwise a target with no q2pro-x/q2pro-x.cfg
    // keeps the previous target's live LOCAL cvars (this is how baseq2 AVFX leaked
    // into mods).  Startup (init) already begins at LOCAL defaults, so only on switch.
    if (!init)
        Q2PROX_ResetLocalForGameSwitch();
    // 2. Per-target LOCAL override - base-local when no mod active,
    //    mod-local when a mod is active.  Both accept LOCAL only.
    if (*fs_game->string) {
        char mod_path[MAX_QPATH];
        Q_snprintf(mod_path, sizeof(mod_path), "%s/%s", fs_game->string, COM_Q2PROX_CFG);
        Q2PROX_RestoreTargetFromBackupIfNeeded(COM_Q2PROX_CFG, false);
#if USE_CLIENT
        /* Repair the reviewed 1.5 wrong-scope lines before they can execute.
         * This is a byte-preserving cleanup, not a LOCAL migration/rebuild. */
        (void)Q2PROX_LegacyMigration_RepairWrongScopeLocal(
            COM_Q2PROX_CFG, false, NULL);
#endif
        Cvar_SetQ2proxLoadScope(Q2PROX_LOAD_MOD, mod_path);
        Com_AddConfigFile(COM_Q2PROX_CFG, FS_TYPE_REAL | FS_PATH_GAME);
    } else {
        Q2PROX_RestoreTargetFromBackupIfNeeded(COM_Q2PROX_BASE_LOCAL_CFG, true);
#if USE_CLIENT
        (void)Q2PROX_LegacyMigration_RepairWrongScopeLocal(
            COM_Q2PROX_BASE_LOCAL_CFG, true, NULL);
#endif
        Cvar_SetQ2proxLoadScope(Q2PROX_LOAD_BASE_LOCAL,
                                "baseq2/" COM_Q2PROX_BASE_LOCAL_CFG);
        Com_AddConfigFile(COM_Q2PROX_BASE_LOCAL_CFG, FS_TYPE_REAL | FS_PATH_BASE);
    }
    Cvar_SetQ2proxLoadScope(Q2PROX_LOAD_NONE, NULL);

#if USE_CLIENT
    // Resolve runtime > saved managed > startup > ordinary fallback > default.
    Q2PROX_Migration_ResolveBinds();
    Q2PROX_ClearDirtyAfterConfigLoad();
    // A per-target migration pass runs only for targets loaded AFTER startup
    // (mod switches).  The startup targets are owned by
    // Q2PROX_LegacyMigration_StartupFinalize(), which runs once every cvar
    // is registered.
    Q2PROX_LegacyMigration_AfterTargetLoad();
#endif
}

// this is called when local server starts up and gets it's latched variables,
// client receives a serverdata packet, or user changes the game by hand while
// disconnected
static void fs_game_changed(cvar_t *self)
{
    char *s = self->string;

    // validate it
    if (*s) {
        if (!Q_stricmp(s, BASEGAME)) {
            Cvar_SetByVar(self, "", FROM_CODE);
        } else if (!COM_IsPath(s)) {
            Com_Printf("'%s' should contain characters [A-Za-z0-9_-] only.\n", self->name);
            Cvar_Reset(self);
        }
    }

    // check for the first time startup
    if (!fs_base_searchpaths) {
        // start up with baseq2 by default
        setup_base_paths();

        // check for game override
        setup_game_paths();

        FS_Path_f();
        return;
    }

    // otherwise, restart the filesystem and load mod-specific configs.
    // baseq2/autoexec.cfg is intentionally NOT re-executed here (see
    // FS_AddConfigFiles) — it runs only on initial startup to avoid resetting
    // user settings (video mode, name, etc.) on every mod switch.
    fs_game_switching = true;
    /* A mod profile is a runtime overlay.  Reveal its baseline before the old
     * target can be written and before the new target's configs execute;
     * doing this afterwards loses provenance and can persist profile values. */
    Q2PROX_ModCfg_BeforeTargetChange(fs_game->string);
    // Renderer/video cvars are also protected during this load (see cvar.c).
    CL_RestartFilesystem(false);

    FS_AddConfigFiles(false);

#if USE_CLIENT
    /* Q2PRO-X demo visual: if a demo is currently active (snapshot
     * is live), the FS_AddConfigFiles above just overwrote every
     * CVAR_Q2PROXCFG_LOCAL cvar with the new mod's values, blowing
     * away our demo-visual override for this frame. Re-apply the
     * demo-visual cfg on top so it remains the FINAL layer — this
     * matches the ordering promised by the landing:
     *
     *   1. baseq2/q2pro-x/q2pro-x.cfg
     *   2. <gamedir>/q2pro-x/q2pro-x.cfg    ← just reloaded
     *   3. baseq2/q2pro-x/demo_visual/q2pro-x.demo.cfg   ← re-apply
     *
     * Guarded on `Q2PROX_DemoVisualActive()` — that is the pure
     * playback check `(cls.demo.playback || MVD_IsDemoPlaying())`,
     * NOT the snapshot-taken state. Meaning: a game switch with
     * no demo running leaves normal play untouched, regardless of
     * whether a prior demo had already been torn down (snapshot
     * cleared) or not. `Q2PROX_DemoVisualApply()` just re-execs
     * the demo_visual cfg; it does not touch the snapshot. */
    if (Q2PROX_DemoVisualActive())
        Q2PROX_DemoVisualApply();

    /* The live Q2PRO-X cvar state now equals the just-loaded global + per-target
     * local cfgs, so nothing is genuinely dirty. Clear the dirty flags so a
     * debounced autosave armed before this switch can't fire afterwards and write
     * the reloaded/reset values back out (mass-reset reject). */
    Q2PROX_ClearDirtyAfterConfigLoad();
#endif

    fs_game_switching = false;

    /* Q2PRO-X 1.5 mod-config presets.  This is the last point of the switch:
     * the new search path, the GLOBAL/LOCAL managed targets, the bind resolve
     * and the demo-visual decision are all done, and the dirty state of the
     * old target has been cleared.  A demo that switches gamedir for purely
     * technical reasons must not run the player's profile, so it is reported
     * as such rather than filtered here by guesswork. */
    Q2PROX_ModCfg_TargetChanged(fs_game->string, Q2PROX_DemoVisualActive());
}

static void list_dirs(genctx_t *ctx, const char *path)
{
    listfiles_t list = {
        .flags = FS_SEARCH_DIRSONLY,
        .baselen = strlen(path) + 1,
    };

    Sys_ListFiles_r(&list, path, 0);

    for (int i = 0; i < list.count; i++) {
        char *s = list.files[i];

        if (COM_IsPath(s))
            Prompt_AddMatch(ctx, s);

        Z_Free(s);
    }

    Z_Free(list.files);
}

static void fs_game_generator(genctx_t *ctx)
{
    ctx->ignoredups = true;
#ifdef _WIN32
    ctx->ignorecase = true;
#endif

    list_dirs(ctx, sys_basedir->string);

    if (sys_homedir->string[0])
        list_dirs(ctx, sys_homedir->string);
}

/*
================
FS_Init
================
*/
void FS_Init(void)
{
    Com_Printf("------- FS_Init -------\n");

    List_Init(&fs_hard_links);
    List_Init(&fs_soft_links);

    Cmd_Register(c_fs);

    fs_autoexec = Cvar_Get("fs_autoexec", "1", 0);

#if USE_DEBUG
    fs_debug = Cvar_Get("fs_debug", "0", 0);
#endif

#if USE_TESTS
    fs_fuzz_factor = Cvar_Get("fs_fuzz_factor", "0", 0);
    fs_fuzz_filter = Cvar_Get("fs_fuzz_filter", "*", 0);
#endif

    // get the game cvar and start the filesystem
    fs_game = Cvar_Get("game", DEFGAME, CVAR_LATCH | CVAR_SERVERINFO | CVAR_NOARCHIVE);
    fs_game->changed = fs_game_changed;
    fs_game->generator = fs_game_generator;
    fs_game_changed(fs_game);

    Com_Printf("-----------------------\n");
}
