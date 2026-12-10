/*
Copyright (C) 2026 Q2PRO-X

OpenTDM-X package updater (integration contract v1, §6).

Discovery reads the public release repository anonymously through the GitHub
REST API (conditional requests, bounded redirects, rate-limit backoff). Only a
release carrying exactly one *_windows-x86_64.otxpkg.json descriptor and the
archive it names is a candidate; recovery/backup releases, source snapshots,
Ubuntu assets and anything without a descriptor are ignored. The greatest
compatible release_seq of the chosen channel wins; a newer local generation is
never downgraded. Archives are verified (SHA-256, then every manifest file) in a
staging folder; activation happens at the next client start, journaled, with
rollback when the first local-session handshake of the new generation fails.
*/

#include "client.h"
#include "otx_host.h"
#include "otx_archive.h"
#include "otx_schedule.h"

#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif
#if USE_CURL
#include <curl/curl.h>
#endif

#define OTX_RELEASES_API    "https://api.github.com/repos/Quake-Journey/OpenTDM-X-Releases"
#define OTX_DESCRIPTOR_TAIL "_windows-x86_64.otxpkg.json"
#define OTX_MAX_LIST        (4 << 20)
#define OTX_MAX_DESCRIPTOR  (1 << 20)
#define OTX_MAX_ARCHIVE     ((int64_t)1 << 31)

typedef enum {
    U_IDLE, U_CHECKING, U_AVAILABLE, U_UP_TO_DATE, U_NEWER_LOCAL, U_NO_RELEASE, U_CHECK_FAILED,
    U_DOWNLOADING, U_VALIDATING, U_STAGED, U_ACTIVATING, U_READY, U_CANCELLED, U_ERROR, U_ROLLED_BACK
} ustate_t;

typedef enum { JOB_NONE, JOB_CHECK, JOB_DOWNLOAD } job_t;

static cvar_t *cl_otx_update_mode;          // 0 manual, 1 schedule
static cvar_t *cl_otx_update_auto_download; // download/prepare automatically
static cvar_t *cl_otx_update_frequency;     // 0 daily, 1 weekdays, 2 every N days
static cvar_t *cl_otx_update_weekdays;      // bit 0 = Monday ... bit 6 = Sunday
static cvar_t *cl_otx_update_every_days;
static cvar_t *cl_otx_update_window_start;  // "HH:MM" local
static cvar_t *cl_otx_update_window_end;
static cvar_t *cl_otx_update_channel;       // 0 released, 1 released + previews
static cvar_t *cl_otx_update_source;        // session-only test override of the API base
static cvar_t *cl_otx_update_test_slow_ms;  // session-only: slows unpacking/checking for cancel tests

static struct {
    intptr_t writer;
    int writer_depth;
    oj_node_t *check_saved;
    char check_source[512];
    int check_seq, slow_ms;
    bool previews;
    ustate_t state;
    char message[256];
    oj_node_t *saved;              // updater.json
    // candidate (main-thread copy)
    oj_node_t *candidate;          // descriptor
    char archive_url[512], tag[96];
    // schedule
    char due_key[24];
    unsigned due_at;               // Sys_Milliseconds when the jittered check is due
    bool manual;
    bool restart_requested;
    bool auto_download_requested;
    // worker
#ifdef _WIN32
    HANDLE thread;
    CRITICAL_SECTION lock;
#endif
    job_t job;
    volatile LONG cancel;
    volatile LONG done;
    _Atomic int64_t progress, total;
    // worker results (read after done)
    ustate_t result_state;
    char result_message[256];
    char *result_etag, *result_list, *result_descriptor;
    char result_archive_url[512], result_tag[96];
    int result_retry_after;
    char staged_tx[96];
} up;

static const char *otx_ustr(bool ru, const char *en, const char *rus)
{
    return ru ? rus : en;
}

// ---------------------------------------------------------------- persistent state

static bool up_acquire(void)
{
    if (!up.writer_depth) {
        char path[MAX_OSPATH], why[128];
        oj_node_t *disk = NULL;
        up.writer = OTX_TryLock("updater.lock", why, sizeof(why));
        if (up.writer == -1)
            return false;
        if (!OTX_RootPath(path, sizeof(path), "updater.json") ||
            !OTX_ReadRecord(path, 4 << 20, &disk, why, sizeof(why))) {
            OTX_Unlock(up.writer);
            return false;
        }
        OJ_Free(up.saved);
        up.saved = disk;
    }
    up.writer_depth++;
    return true;
}

static void up_release(void)
{
    if (!--up.writer_depth)
        OTX_Unlock(up.writer);
}

static bool up_blocked(const oj_node_t *saved, const char *id)
{
    const oj_node_t *list = OJ_Get(saved, "failed_packages");
    for (int i = 0; i < OJ_Len(list); i++)
        if (!strcmp(OJ_Str(OJ_At(list, i), ""), id))
            return true;
    return false;
}

static bool up_save(void)
{
    char path[MAX_OSPATH], why[128];
    oj_writer_t w = { 0 };
    const oj_node_t *s = up.saved;
    if (!up.writer_depth || !OTX_StateWritable() || !OTX_RootPath(path, sizeof(path), "updater.json"))
        return false;
    OJW_Open(&w, '{');
    OJW_KeyStr(&w, "format", "q2prox-otx-updater");
    OJW_KeyInt(&w, "format_version", 1);
    for (int k = 0; k < OJ_Len(s); k++) {
        const oj_node_t *m = OJ_At(s, k);
        if (!strcmp(m->key, "format") || !strcmp(m->key, "format_version"))
            continue;
        OJW_Key(&w, m->key);
        if (m->type == OJ_STRING)
            OJW_Str(&w, m->str);
        else if (m->type == OJ_NUMBER || m->type == OJ_BOOL)
            OJW_Raw(&w, m->str);
        else if (m->type == OJ_ARRAY) {
            OJW_Open(&w, '[');
            for (int i = 0; i < OJ_Len(m); i++)
                OJW_Str(&w, OJ_Str(OJ_At(m, i), ""));
            OJW_Close(&w, ']');
        } else
            OJW_Raw(&w, "null");
    }
    OJW_Close(&w, '}');
    bool ok = !w.bad && OTX_WriteAtomic(path, w.buf, w.len, why, sizeof(why));
    if (!ok)
        Com_WPrintf("OpenTDM-X: cannot save updater.json\n");
    OJW_Free(&w);
    return ok;
}

// Sets a scalar member of updater.json (strings and numbers only).
static oj_node_t *up_member(const char *key)
{
    oj_node_t *n;
    char err[64];
    if (!up.saved)
        up.saved = OJ_Parse("{}", 2, err, sizeof(err));
    if (!up.saved)
        return NULL;
    n = OJ_Get(up.saved, key);
    if (!n) {
        oj_node_t **items = realloc(up.saved->items, sizeof(*items) * (up.saved->count + 1));
        if (!items)
            return NULL;
        up.saved->items = items;
        n = calloc(1, sizeof(*n));
        if (!n)
            return NULL;
        n->key = strdup(key);
        if (!n->key) {
            free(n);
            return NULL;
        }
        up.saved->items[up.saved->count++] = n;
    }
    return n;
}

static void up_set(const char *key, const char *value, bool number)
{
    oj_node_t *n = up_member(key);
    if (!n)
        return;
    free(n->str);
    n->type = value ? (number ? OJ_NUMBER : OJ_STRING) : OJ_NULL;
    n->str = value ? strdup(value) : NULL;
    up_save();
}

static const char *up_get(const char *key, const char *def)
{
    return OJ_GetStr(up.saved, key, def);
}

// ---------------------------------------------------------------- filesystem helpers

#ifdef _WIN32
static bool up_rmtree(const char *path)
{
    char pattern[MAX_OSPATH], child[MAX_OSPATH];
    WIN32_FIND_DATAA fd;
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES)
        return true;
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY) || (attr & FILE_ATTRIBUTE_REPARSE_POINT))
        return (attr & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryA(path) : DeleteFileA(path);
    Q_snprintf(pattern, sizeof(pattern), "%s/*", path);
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
                continue;
            Q_snprintf(child, sizeof(child), "%s/%s", path, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
                SetFileAttributesA(child, fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
            up_rmtree(child);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryA(path);
}

// A whole generation goes, or none of it. Every file below it is first
// opened with no sharing and with write access: a file another process has
// open (another client's lease on manifest.json) refuses the sharing, and a
// mapped image (the EXE of a running dedicated, a loaded game DLL) refuses
// write access. Then nothing is deleted and the generation is retired at a
// later start. While all files are held nobody can open them, so the
// deletion cannot race a starting process; a deletion mark that does not
// take is undone on every file before the handles close.
typedef struct {
    HANDLE *files;
    char **dirs;                   // children before their parents
    int num_files, num_dirs;
} up_hold_t;

static bool up_hold_tree(const char *dir, up_hold_t *hold)
{
    char pattern[MAX_OSPATH], child[MAX_OSPATH];
    WIN32_FIND_DATAA fd;
    bool ok = true;
    Q_snprintf(pattern, sizeof(pattern), "%s/*", dir);
    HANDLE f = FindFirstFileA(pattern, &fd);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
            continue;
        Q_snprintf(child, sizeof(child), "%s/%s", dir, fd.cFileName);
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            ok = up_hold_tree(child, hold);
        } else {
            DWORD access = DELETE | FILE_WRITE_DATA, flags = FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS;
            HANDLE h = CreateFileA(child, access, 0, NULL, OPEN_EXISTING, flags, NULL);
            if (h == INVALID_HANDLE_VALUE && (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) &&
                SetFileAttributesA(child, fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY))
                h = CreateFileA(child, access, 0, NULL, OPEN_EXISTING, flags, NULL);
            ok = h != INVALID_HANDLE_VALUE;
            if (ok) {
                hold->files = Z_Realloc(hold->files, sizeof(*hold->files) * (hold->num_files + 1));
                hold->files[hold->num_files++] = h;
            }
        }
    } while (ok && FindNextFileA(f, &fd));
    FindClose(f);
    if (ok) {
        hold->dirs = Z_Realloc(hold->dirs, sizeof(*hold->dirs) * (hold->num_dirs + 1));
        hold->dirs[hold->num_dirs++] = Z_CopyString(dir);
    }
    return ok;
}

static bool up_retire_generation(const char *dir)
{
    up_hold_t hold = { 0 };
    bool held;
    if (GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES)
        return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
    held = up_hold_tree(dir, &hold);
    int marked = 0;
    for (FILE_DISPOSITION_INFO del = { .DeleteFile = TRUE }; held && marked < hold.num_files; marked++)
        held = SetFileInformationByHandle(hold.files[marked], FileDispositionInfo, &del, sizeof(del));
    if (!held)
        for (FILE_DISPOSITION_INFO keep = { .DeleteFile = FALSE }; marked > 0; marked--)
            SetFileInformationByHandle(hold.files[marked - 1], FileDispositionInfo, &keep, sizeof(keep));
    for (int k = 0; k < hold.num_files; k++)
        CloseHandle(hold.files[k]);
    for (int k = 0; k < hold.num_dirs; k++) {
        if (held)
            RemoveDirectoryA(hold.dirs[k]);
        Z_Free(hold.dirs[k]);
    }
    Z_Free(hold.files);
    Z_Free(hold.dirs);
    if (!held)
        Com_Printf("OpenTDM-X: %s is in use; it is removed at a later start.\n", COM_SkipPath(dir));
    return held && GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES &&
           (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND);
}

static bool up_count_files(const char *dir, const char *rel, const oj_node_t *files, int *extra)
{
    char pattern[MAX_OSPATH], child[MAX_OSPATH], crel[MAX_OSPATH];
    WIN32_FIND_DATAA fd;
    Q_snprintf(pattern, sizeof(pattern), "%s/*", dir);
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return true;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            (*extra)++;
            continue;
        }
        Q_snprintf(child, sizeof(child), "%s/%s", dir, fd.cFileName);
        Q_snprintf(crel, sizeof(crel), "%s%s%s", rel, *rel ? "/" : "", fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            up_count_files(child, crel, files, extra);
        } else if (strcmp(crel, "manifest.json")) {
            bool listed = false;
            for (int k = 0; k < OJ_Len(files) && !listed; k++)
                listed = !strcmp(OJ_GetStr(OJ_At(files, k), "path", ""), crel);
            if (!listed)
                (*extra)++;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return true;
}
#endif

#if USE_CURL
static void up_test_tick(void *unused);
#endif

// Every listed file present with its size and SHA-256, nothing else present.
static bool up_verify_tree(const char *dir, const oj_node_t *manifest, const volatile long *cancel,
                           char *why, size_t size)
{
    const oj_node_t *files = OJ_Get(manifest, "files");
    int extra = 0;
    if (!OJ_Len(files)) {
        Q_snprintf(why, size, "manifest lists no files");
        return false;
    }
    for (int k = 0; k < OJ_Len(files); k++) {
        const oj_node_t *f = OJ_At(files, k);
        const char *rel = OJ_GetStr(f, "path", "");
        char path[MAX_OSPATH], hex[65];
        int64_t got = -1;
        if (!*rel || strstr(rel, "..") || strchr(rel, '\\') || strchr(rel, ':') || rel[0] == '/') {
            Q_snprintf(why, size, "manifest path %s is not allowed", rel);
            return false;
        }
        Q_snprintf(path, sizeof(path), "%s/%s", dir, rel);
        bool cancelled = false;
        bool hashed = OTX_Sha256FileCancel(path, hex, &got, cancel, &cancelled);
        if (cancelled) {
            Q_snprintf(why, size, "cancelled");
            return false;
        }
#if USE_CURL
        if (cancel)
            up_test_tick(NULL);
#endif
        if (!hashed || got != (int64_t)atoll(OJ_GetStr(f, "size", "-1")) ||
            Q_stricmp(hex, OJ_GetStr(f, "sha256", ""))) {
            Q_snprintf(why, size, "%s does not match the manifest", rel);
            return false;
        }
    }
#ifdef _WIN32
    up_count_files(dir, "", files, &extra);
#endif
    if (extra) {
        Q_snprintf(why, size, "%d unexpected file(s) in the package", extra);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- descriptor rules

static bool up_known_feature(const char *f)
{
    return !strcmp(f, "menu.conditions") || !strcmp(f, "menu.group") || !strcmp(f, "menu.host_conditions") || !strcmp(f, "maps.installed");
}

static bool up_range(const oj_node_t *host, const char *key, int mine)
{
    const oj_node_t *r = OJ_Get(host, key);
    return OJ_Len(r) == 2 && atoi(OJ_Str(OJ_At(r, 0), "0")) <= mine && mine <= atoi(OJ_Str(OJ_At(r, 1), "0"));
}

static bool up_package_ok(const oj_node_t *d, bool descriptor, char *why, size_t size);

static bool up_descriptor_ok(const oj_node_t *d, char *why, size_t size)
{
    return up_package_ok(d, true, why, size);
}

// Release descriptor (with "archive") or the manifest inside the archive.
static bool up_package_ok(const oj_node_t *d, bool descriptor, char *why, size_t size)
{
    const oj_node_t *host = OJ_Get(d, "host"), *req = OJ_Get(d, "requires"), *arc = OJ_Get(d, "archive");
    const char *id = OJ_GetStr(d, "package_id", "");
    if (strcmp(OJ_GetStr(d, "format", ""), "q2prox-otx-package") || strcmp(OJ_GetStr(d, "product", ""), "OpenTDM-X") ||
        strcmp(OJ_GetStr(d, "os", ""), "windows") || strcmp(OJ_GetStr(d, "arch", ""), "x86_64")) {
        Q_snprintf(why, size, "not a Windows x86_64 OpenTDM-X package");
        return false;
    }
    if (!up_range(host, "ui", OTX_HOST_UI) || !up_range(host, "catalog", OTX_HOST_CATALOG) ||
        !up_range(host, "ipc", OTX_HOST_IPC) || !up_range(host, "package", OTX_HOST_PACKAGE)) {
        Q_snprintf(why, size, "needs a different Q2PRO-X integration version");
        return false;
    }
    for (int k = 0; k < OJ_Len(req); k++)
        if (!up_known_feature(OJ_Str(OJ_At(req, k), ""))) {
            Q_snprintf(why, size, "requires unknown feature %s", OJ_Str(OJ_At(req, k), ""));
            return false;
        }
    if (!*id || !strcmp(id, ".") || !strcmp(id, "..") || strlen(id) > 64 || OJ_GetInt(d, "release_seq", 0) <= 0 || (descriptor && !arc)) {
        Q_snprintf(why, size, "incomplete descriptor");
        return false;
    }
    for (const char *c = id; *c; c++)
        if (!Q_isalnum(*c) && *c != '.' && *c != '_' && *c != '-') {
            Q_snprintf(why, size, "invalid package id");
            return false;
        }
    return true;
}

// ---------------------------------------------------------------- HTTP (worker thread)

#if USE_CURL
typedef struct {
    char *buf;
    size_t len, max;
    FILE *file;
    otx_sha256_t *sha;
    int64_t written;
    char etag[160];
    long retry_after, reset_at;
} up_sink_t;

static size_t up_write(char *data, size_t size, size_t n, void *ctx)
{
    up_sink_t *s = ctx;
    size_t bytes = size * n;
    if (InterlockedCompareExchange(&up.cancel, 0, 0))
        return 0;
    if (s->file) {
        if (fwrite(data, 1, bytes, s->file) != bytes)
            return 0;
        OTX_Sha256Update(s->sha, data, bytes);
        s->written += bytes;
        if (s->max && s->written > (int64_t)s->max)
            return 0;
        up.progress = s->written;
        return bytes;
    }
    if (s->len + bytes > s->max)
        return 0;
    char *p = realloc(s->buf, s->len + bytes + 1);
    if (!p)
        return 0;
    s->buf = p;
    memcpy(s->buf + s->len, data, bytes);
    s->len += bytes;
    s->buf[s->len] = 0;
    return bytes;
}

static size_t up_header(char *data, size_t size, size_t n, void *ctx)
{
    up_sink_t *s = ctx;
    size_t bytes = size * n;
    char line[256];
    size_t len = bytes < sizeof(line) - 1 ? bytes : sizeof(line) - 1;
    memcpy(line, data, len);
    line[len] = 0;
    for (char *e = line + strlen(line) - 1; e >= line && (*e == '\r' || *e == '\n'); e--)
        *e = 0;
    if (!Q_strncasecmp(line, "ETag:", 5)) {
        const char *v = line + 5;
        while (*v == ' ')
            v++;
        Q_strlcpy(s->etag, v, sizeof(s->etag));
    } else if (!Q_strncasecmp(line, "Retry-After:", 12)) {
        s->retry_after = atol(line + 12);
    } else if (!Q_strncasecmp(line, "X-RateLimit-Reset:", 18)) {
        s->reset_at = atol(line + 18);
    }
    return bytes;
}

static int up_progress(void *ctx, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    (void)ctx; (void)dlnow; (void)ultotal; (void)ulnow;
    if (dltotal > 0)
        up.total = dltotal;
    return InterlockedCompareExchange(&up.cancel, 0, 0) ? 1 : 0;
}

static bool up_test_source(void)
{
    return !strncmp(up.check_source, "http://127.0.0.1:", 17);
}

// Test fixtures only (loopback source): a pause per archive chunk or checked
// file, so a cancel or a quit can land inside those phases.
static void up_test_tick(void *unused)
{
    (void)unused;
#ifdef _WIN32
    if (up.slow_ms > 0 && up_test_source())
        Sleep((DWORD)Q_clip(up.slow_ms, 1, 1000));
#endif
}

#ifndef CURL_IGNORE_DEPRECATION
#define CURL_IGNORE_DEPRECATION(statements) statements
#endif

static inline CURLcode CL_CurlSetHttpProtocols(CURL *curl, bool allow_http)
{
#if CURL_AT_LEAST_VERSION(7, 85, 0)
    const char *protocols = allow_http ? "http,https" : "https";
    CURLcode rc = curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, protocols);
    if (rc == CURLE_OK)
        rc = curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, protocols);
    if (rc != CURLE_UNKNOWN_OPTION)
        return rc;
#endif

    const long mask = CURLPROTO_HTTPS | (allow_http ? CURLPROTO_HTTP : 0L);
    CURL_IGNORE_DEPRECATION(
        CURLcode result = curl_easy_setopt(curl, CURLOPT_PROTOCOLS, mask);
        if (result == CURLE_OK)
            result = curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, mask);
    )
    return result;
}

// GET with the host's policy: HTTPS (loopback HTTP only for the session-only
// test source), at most 5 redirects, timeouts, no credentials.
static long up_http_get(const char *url, bool api, const char *etag, up_sink_t *sink, char *why, size_t size)
{
    CURL *c = curl_easy_init();
    struct curl_slist *h = NULL;
    long status = 0;
    CURLcode rc;
    if (!c) {
        Q_snprintf(why, size, "HTTP unavailable");
        return 0;
    }
    rc = CL_CurlSetHttpProtocols(c, up_test_source());
    if (rc != CURLE_OK) {
        Q_snprintf(why, size, "Cannot restrict HTTP protocols: %s", curl_easy_strerror(rc));
        fprintf(stderr, "OpenTDM-X: %s\n", why);
        curl_easy_cleanup(c);
        return 0;
    }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 256L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, sink->file ? 0L : 30L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, va("Q2PRO-X/%s (OpenTDM-X updater)", com_version->string));
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, up_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, sink);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, up_header);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, sink);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, up_progress);
    const char *proxy = Cvar_VariableString("cl_http_proxy");
    curl_easy_setopt(c, CURLOPT_PROXY, *proxy ? proxy : NULL);
    if (api) {
        h = curl_slist_append(h, "Accept: application/vnd.github+json");
        h = curl_slist_append(h, "X-GitHub-Api-Version: 2022-11-28");
        if (etag && *etag)
            h = curl_slist_append(h, va("If-None-Match: %s", etag));
    } else {
        h = curl_slist_append(h, "Accept: application/octet-stream");
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    if (InterlockedCompareExchange(&up.cancel, 0, 0)) {
        Q_snprintf(why, size, "cancelled");
        return -1;
    }
    if (rc != CURLE_OK) {
        Q_snprintf(why, size, "%s", curl_easy_strerror(rc));
        return 0;
    }
    return status;
}
#endif

// ---------------------------------------------------------------- worker jobs

static void up_result(ustate_t state, const char *message)
{
    up.result_state = state;
    Q_strlcpy(up.result_message, message ? message : "", sizeof(up.result_message));
}

static void up_job_check(void)
{
#if USE_CURL
    char why[256], url[512], err[128];
    const char *base = (up_test_source() || !strncmp(up.check_source, "https://", 8)) ?
                       up.check_source : OTX_RELEASES_API;
    up_sink_t sink = { .max = OTX_MAX_LIST };
    long status;
    oj_node_t *list = NULL;
    bool previews = up.previews;
    int best_seq = 0;
    const char *etag = OJ_GetStr(up.check_saved, "etag", "");

    if (Q_snprintf(url, sizeof(url), "%s/releases?per_page=30", base) >= sizeof(url)) {
        up_result(U_CHECK_FAILED, "release list URL too long");
        return;
    }
    status = up_http_get(url, true, etag, &sink, why, sizeof(why));
    if (status == 304) {
        // unchanged: use the last good list
        char path[MAX_OSPATH];
        if (OTX_RootPath(path, sizeof(path), "cache/releases.json"))
            list = OJ_LoadFile(path, OTX_MAX_LIST, err, sizeof(err));
    } else if (status == 200 && sink.buf) {
        list = OJ_Parse(sink.buf, sink.len, err, sizeof(err));
        if (list && list->type == OJ_ARRAY) {
            up.result_list = sink.buf;
            sink.buf = NULL;
            up.result_etag = strdup(sink.etag);
        }
    } else if (status == 403 || status == 429) {
        up.result_retry_after = sink.retry_after > 0 ? (int)sink.retry_after :
                                sink.reset_at > time(NULL) ? (int)(sink.reset_at - time(NULL)) : 3600;
        free(sink.buf);
        up_result(U_CHECK_FAILED, "GitHub rate limit reached; will retry later");
        return;
    } else if (status > 0 || status == 0) {
        free(sink.buf);
        up_result(U_CHECK_FAILED, status > 0 ? va("GitHub answered %ld", status) : why);
        return;
    }
    free(sink.buf);
    if (status < 0) {
        up_result(U_CANCELLED, "cancelled");
        return;
    }
    if (!list || list->type != OJ_ARRAY) {
        OJ_Free(list);
        up_result(U_CHECK_FAILED, "malformed release list");
        return;
    }
    for (int r = 0; r < OJ_Len(list); r++) {
        const oj_node_t *rel = OJ_At(list, r), *assets = OJ_Get(rel, "assets"), *desc_asset = NULL, *arc_asset = NULL;
        oj_node_t *desc;
        int descriptors = 0;
        if (OJ_GetBool(rel, "draft", false) || (OJ_GetBool(rel, "prerelease", false) && !previews))
            continue;
        for (int a = 0; a < OJ_Len(assets); a++) {
            const char *name = OJ_GetStr(OJ_At(assets, a), "name", "");
            size_t n = strlen(name), t = strlen(OTX_DESCRIPTOR_TAIL);
            if (n > t && !strcmp(name + n - t, OTX_DESCRIPTOR_TAIL)) {
                desc_asset = OJ_At(assets, a);
                descriptors++;
            }
        }
        if (descriptors != 1 || OJ_GetInt(desc_asset, "size", 0) > OTX_MAX_DESCRIPTOR ||
            strcmp(OJ_GetStr(desc_asset, "state", "uploaded"), "uploaded"))
            continue;
        up_sink_t ds = { .max = OTX_MAX_DESCRIPTOR };
        if (up_http_get(OJ_GetStr(desc_asset, "browser_download_url", ""), false, NULL, &ds, why, sizeof(why)) != 200 || !ds.buf) {
            free(ds.buf);
            continue;
        }
        desc = OJ_Parse(ds.buf, ds.len, err, sizeof(err));
        if (!desc || !up_descriptor_ok(desc, why, sizeof(why)) ||
            (!previews && strcmp(OJ_GetStr(desc, "channel", ""), "release"))) {
            OJ_Free(desc);
            free(ds.buf);
            continue;
        }
        const char *arc_name = OJ_GetStr(OJ_Get(desc, "archive"), "name", "");
        for (int a = 0; a < OJ_Len(assets); a++)
            if (!strcmp(OJ_GetStr(OJ_At(assets, a), "name", ""), arc_name))
                arc_asset = OJ_At(assets, a);
        if (!arc_asset || strcmp(OJ_GetStr(arc_asset, "state", "uploaded"), "uploaded") ||
            OJ_GetInt(arc_asset, "size", -1) != OJ_GetInt(OJ_Get(desc, "archive"), "size", -2)) {
            OJ_Free(desc);
            free(ds.buf);
            continue;   // incomplete upload or mismatched archive: not a candidate
        }
        // a package that failed its first start here is not offered again
        bool is_blocked = up_blocked(up.check_saved, OJ_GetStr(desc, "package_id", ""));
        int seq = OJ_GetInt(desc, "release_seq", 0);
        if (!is_blocked && seq > best_seq) {
            best_seq = seq;
            free(up.result_descriptor);
            up.result_descriptor = ds.buf;
            ds.buf = NULL;
            Q_strlcpy(up.result_archive_url, OJ_GetStr(arc_asset, "browser_download_url", ""),
                      sizeof(up.result_archive_url));
            Q_strlcpy(up.result_tag, OJ_GetStr(rel, "tag_name", ""), sizeof(up.result_tag));
        }
        OJ_Free(desc);
        free(ds.buf);
    }
    OJ_Free(list);
    if (!best_seq)
        up_result(U_NO_RELEASE, "no compatible release published");
    else if (best_seq > up.check_seq)
        up_result(U_AVAILABLE, NULL);
    else if (best_seq == up.check_seq)
        up_result(U_UP_TO_DATE, NULL);
    else
        up_result(U_NEWER_LOCAL, NULL);
#else
    up_result(U_CHECK_FAILED, "this build has no HTTP support");
#endif
}

static void up_job_download(void)
{
#if USE_CURL
    char why[256], err[128], dl[MAX_OSPATH], part[MAX_OSPATH], staging[MAX_OSPATH], hex[65], dir[MAX_OSPATH];
    oj_node_t *desc = OJ_Parse(up.result_descriptor, strlen(up.result_descriptor), err, sizeof(err));
    const oj_node_t *arc = OJ_Get(desc, "archive");
    const char *id = OJ_GetStr(desc, "package_id", "");
    int64_t size = (int64_t)atoll(OJ_GetStr(arc, "size", "0")), got = 0;
    otx_sha256_t sha;
    unsigned char digest[32];
    FILE *f;

    if (!desc || size <= 0 || size > OTX_MAX_ARCHIVE) {
        OJ_Free(desc);
        up_result(U_ERROR, "invalid descriptor");
        return;
    }
    OTX_RootPath(dir, sizeof(dir), "downloads");
    Q_snprintf(part, sizeof(part), "%s/%s.zip.part", dir, id);
    Q_snprintf(dl, sizeof(dl), "%s/%s.zip", dir, id);
    if (FS_CreatePath(part) < 0) {
        OJ_Free(desc);
        up_result(U_ERROR, "cannot create the download directory");
        return;
    }
#ifdef _WIN32
    ULARGE_INTEGER free_bytes;
    if (GetDiskFreeSpaceExA(otx.root, &free_bytes, NULL, NULL) && (int64_t)free_bytes.QuadPart < size * 4) {
        OJ_Free(desc);
        up_result(U_ERROR, "not enough free disk space");
        return;
    }
#endif
    // an archive already downloaded and intact is not fetched again
    if (!(OTX_Sha256FileCancel(dl, hex, &got, &up.cancel, NULL) && got == size &&
          !Q_stricmp(hex, OJ_GetStr(arc, "sha256", "")))) {
        up_sink_t sink = { .max = (size_t)size };
        remove(part);
        if (!(f = fopen(part, "wb"))) {
            OJ_Free(desc);
            up_result(U_ERROR, "cannot write the download");
            return;
        }
        OTX_Sha256Init(&sha);
        sink.file = f;
        sink.sha = &sha;
        up.total = size;
        long status = up_http_get(up.result_archive_url, false, NULL, &sink, why, sizeof(why));
        fclose(f);
        if (status != 200 || sink.written != size) {
            remove(part);
            OJ_Free(desc);
            up_result(status < 0 ? U_CANCELLED : U_ERROR, status < 0 ? "cancelled" :
                      va("download failed (%s)", status > 0 ? va("HTTP %ld", status) : why));
            return;
        }
        OTX_Sha256Final(&sha, digest);
        OTX_Sha256Hex(digest, hex);
        if (Q_stricmp(hex, OJ_GetStr(arc, "sha256", ""))) {
            remove(part);
            OJ_Free(desc);
            up_result(U_ERROR, "the archive does not match its published SHA-256");
            return;
        }
        remove(dl);
        if (rename(part, dl)) {
            OJ_Free(desc);
            up_result(U_ERROR, "cannot keep the download");
            return;
        }
    }
    // extract into a fresh staging folder and verify every file
    {
        char tx[96], suffix[16];
        Q_snprintf(suffix, sizeof(suffix), "%08x", (unsigned)Sys_Milliseconds() ^ (unsigned)time(NULL));
        Q_snprintf(tx, sizeof(tx), "%s-%s", id, suffix);
        OTX_RootPath(dir, sizeof(dir), "staging");
        CreateDirectoryA(dir, NULL);
        Q_snprintf(staging, sizeof(staging), "%s/%s", dir, tx);
        CreateDirectoryA(staging, NULL);
        Q_strlcat(staging, "/package", sizeof(staging));
        CreateDirectoryA(staging, NULL);
        otx_zip_limits_t limits = { .max_entry_size = (int64_t)512 << 20, .max_total_size = (int64_t)2 << 30,
                                    .max_entries = 8192, .cancel = &up.cancel, .tick = up_test_tick };
        char parent[MAX_OSPATH];
        Q_snprintf(parent, sizeof(parent), "%s", staging);
        *strrchr(parent, '/') = 0;
        up.progress = -2;   // unpacking
        if (!OTX_ZipExtract(dl, staging, &limits, NULL, NULL, why, sizeof(why))) {
            bool cancelled = InterlockedCompareExchange(&up.cancel, 0, 0) != 0;
            up_rmtree(parent);
            if (!cancelled)
                remove(dl);     // a refused archive is not kept; a verified one is
            OJ_Free(desc);
            up_result(cancelled ? U_CANCELLED : U_ERROR, cancelled ? "cancelled" : va("unsafe or broken archive: %s", why));
            return;
        }
        char mpath[MAX_OSPATH];
        Q_snprintf(mpath, sizeof(mpath), "%s/manifest.json", staging);
        oj_node_t *manifest = OJ_LoadFile(mpath, 8 << 20, err, sizeof(err));
        bool ok = manifest && up_package_ok(manifest, false, why, sizeof(why));
        if (ok && (strcmp(OJ_GetStr(manifest, "package_id", ""), id) ||
                   OJ_GetInt(manifest, "release_seq", 0) != OJ_GetInt(desc, "release_seq", -1))) {
            Q_snprintf(why, sizeof(why), "the manifest does not match the release descriptor");
            ok = false;
        } else if (!manifest) {
            Q_snprintf(why, sizeof(why), "manifest.json missing");
        }
        up.progress = -1;   // validating
        if (ok)
            ok = up_verify_tree(staging, manifest, &up.cancel, why, sizeof(why));
        OJ_Free(manifest);
        // a cancel during the last step never publishes a prepared update
        bool cancelled = InterlockedCompareExchange(&up.cancel, 0, 0) != 0;
        if (!ok || cancelled) {
            up_rmtree(parent);
            if (!cancelled)
                remove(dl);
            OJ_Free(desc);
            up_result(cancelled ? U_CANCELLED : U_ERROR, cancelled ? "cancelled" : va("package rejected: %s", why));
            return;
        }
        Q_strlcpy(up.staged_tx, tx, sizeof(up.staged_tx));
    }
    OJ_Free(desc);
    up_result(U_STAGED, NULL);
#else
    up_result(U_ERROR, "this build has no HTTP support");
#endif
}

#ifdef _WIN32
static DWORD WINAPI up_worker(LPVOID unused)
{
    (void)unused;
    if (up.job == JOB_CHECK)
        up_job_check();
    else if (up.job == JOB_DOWNLOAD)
        up_job_download();
    InterlockedExchange(&up.done, 1);
    return 0;
}
#endif

static bool up_busy(void)
{
    return up.job != JOB_NONE;
}

static bool up_known_generation(void);

static void up_start(job_t job)
{
#ifdef _WIN32
    if (up_busy())
        return;
    if (!up_acquire()) {
        Q_strlcpy(up.message, "updater state is busy or unreadable", sizeof(up.message));
        up.state = U_ERROR;
        return;
    }
    char path[MAX_OSPATH], why[96];
    OJ_Free(up.check_saved);
    up.check_saved = NULL;
    if (Q_strlcpy(up.check_source, cl_otx_update_source->string, sizeof(up.check_source)) >= sizeof(up.check_source) ||
        !OTX_RootPath(path, sizeof(path), "updater.json") ||
        !OTX_ReadRecord(path, 4 << 20, &up.check_saved, why, sizeof(why)) || !up_known_generation() ||
        (job == JOB_DOWNLOAD && up_blocked(up.saved, OJ_GetStr(up.candidate, "package_id", "")))) {
        up.state = U_ERROR;
        Q_strlcpy(up.message, "update source or candidate is invalid", sizeof(up.message));
        up_release();
        return;
    }
    up.check_seq = otx.release_seq;
    up.previews = cl_otx_update_channel->integer != 0;
    up.slow_ms = cl_otx_update_test_slow_ms->integer;
    if (job == JOB_CHECK)
        up_set("last_attempt", va("%lld", (long long)time(NULL)), true);
    up.job = job;
    up.done = 0;
    up.cancel = 0;
    up.progress = up.total = 0;
    up.result_retry_after = 0;
    if (job == JOB_CHECK) {
        free(up.result_descriptor);
        up.result_descriptor = NULL;
    }
    up.state = job == JOB_CHECK ? U_CHECKING : U_DOWNLOADING;
    up.thread = CreateThread(NULL, 0, up_worker, NULL, 0, NULL);
    if (!up.thread) {
        up_release();
        up.job = JOB_NONE;
        up.state = U_ERROR;
        Q_strlcpy(up.message, "cannot start the update worker", sizeof(up.message));
    }
    UI_OTXInvalidate();
#endif
}

// ---------------------------------------------------------------- activation (startup)

// current.json: the active generation, whether it has started a local game
// here (verified), and the last generation that did (fallback, never the
// active one), kept on disk for a rollback until a newer one is verified.
typedef struct {
    char active[96], fallback[96];
    bool verified, present, unreadable;
} up_current_t;

static bool up_id_ok(const char *id)
{
    if (!*id || !strcmp(id, ".") || !strcmp(id, "..") || strlen(id) > 64)
        return false;
    for (const char *c = id; *c; c++)
        if (!Q_isalnum(*c) && *c != '.' && *c != '_' && *c != '-')
            return false;
    return true;
}

static bool up_version_exists(const char *id)
{
    char dir[MAX_OSPATH];
    if (!up_id_ok(id) || !OTX_RootPath(dir, sizeof(dir), va("runtime/versions/%s", id)))
        return false;
#ifdef _WIN32
    DWORD a = GetFileAttributesA(dir);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    return true;
#endif
}

static up_current_t up_read_current(void)
{
    char path[MAX_OSPATH], err[64];
    up_current_t c = { 0 };
    oj_node_t *cur;
    if (!OTX_RootPath(path, sizeof(path), "current.json") ||
        !OTX_ReadRecord(path, 65536, &cur, err, sizeof(err))) {
        c.unreadable = true;
        return c;
    }
    if (!cur)
        return c;
    if (strcmp(OJ_GetStr(cur, "format", ""), "q2prox-otx-current") ||
        OJ_GetInt(cur, "format_version", 0) != 1 || !up_id_ok(OJ_GetStr(cur, "active", "")) ||
        (*OJ_GetStr(cur, "fallback", "") && !up_id_ok(OJ_GetStr(cur, "fallback", "")))) {
        OJ_Free(cur);
        c.unreadable = true;
        return c;
    }
    c.present = true;
    Q_strlcpy(c.active, OJ_GetStr(cur, "active", ""), sizeof(c.active));
    c.verified = OJ_GetBool(cur, "verified", false);
    Q_strlcpy(c.fallback, OJ_GetStr(cur, "fallback", ""), sizeof(c.fallback));
    if (!up_id_ok(c.fallback) || !strcmp(c.fallback, c.active))
        c.fallback[0] = 0;
    OJ_Free(cur);
    return c;
}

static bool up_known_generation(void)
{
    up_current_t c = up_read_current();
    return !c.unreadable && (!c.present ||
        (otx.loaded && otx.release_seq > 0 && !strcmp(otx.package_id, c.active)));
}

static bool up_write_current(const char *active, const char *fallback, bool verified, char *why, size_t size)
{
    char path[MAX_OSPATH], tmp[MAX_OSPATH];
    oj_writer_t w = { 0 };
    FILE *f;
    bool ok = false;
    OTX_RootPath(path, sizeof(path), "current.json");
    OJW_Open(&w, '{');
    OJW_KeyStr(&w, "format", "q2prox-otx-current");
    OJW_KeyInt(&w, "format_version", 1);
    OJW_KeyStr(&w, "active", active);
    if (fallback && *fallback && strcmp(fallback, active))
        OJW_KeyStr(&w, "fallback", fallback);
    OJW_Key(&w, "verified");
    OJW_Bool(&w, verified);
    OJW_Close(&w, '}');
    Q_snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (!w.bad && (f = fopen(tmp, "wb"))) {
        ok = fwrite(w.buf, 1, w.len, f) == w.len;
        ok &= !fclose(f);
#ifdef _WIN32
        ok = ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
#endif
        if (!ok)
            remove(tmp);
    }
    if (!ok)
        Q_snprintf(why, size, "cannot write current.json");
    OJW_Free(&w);
    return ok;
}

// A package that did not start or load here is never offered again.
static bool up_add_failed(const char *id)
{
    oj_node_t *list = OJ_Get(up.saved, "failed_packages");
    if (!list) {
        list = up_member("failed_packages");
        if (!list)
            return false;
        list->type = OJ_ARRAY;
        free(list->str);
        list->str = NULL;
    }
    if (list->type != OJ_ARRAY)
        return false;
    if (!up_blocked(up.saved, id)) {
        oj_node_t **items = realloc(list->items, sizeof(*items) * (list->count + 1));
        if (!items)
            return false;
        list->items = items;
        oj_node_t *n = calloc(1, sizeof(*n));
        if (!n || !(n->str = strdup(id))) {
            free(n);
            return false;
        }
        n->type = OJ_STRING;
        list->items[list->count++] = n;
    }
    return up_save();
}

// Keeps the named generations (empty names ignored); removes the others.
static void up_prune_versions(const char *keep1, const char *keep2)
{
#ifdef _WIN32
    char dir[MAX_OSPATH], pattern[MAX_OSPATH], path[MAX_OSPATH];
    WIN32_FIND_DATAA fd;
    OTX_RootPath(dir, sizeof(dir), "runtime/versions");
    Q_snprintf(pattern, sizeof(pattern), "%s/*", dir);
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.' ||
            (keep1 && *keep1 && !strcmp(fd.cFileName, keep1)) || (keep2 && *keep2 && !strcmp(fd.cFileName, keep2)))
            continue;
        Q_snprintf(path, sizeof(path), "%s/%s", dir, fd.cFileName);
        up_retire_generation(path);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#endif
}

// The active generation cannot be used: the last generation that started a
// local game here becomes active again. An untested generation is never
// turned into a verified one.
static bool up_return_to_fallback(const up_current_t *c, const char *what)
{
    char why[128], failed[96], good[96];
    if (!*c->fallback || !up_version_exists(c->fallback))
        return false;
    Q_strlcpy(failed, c->active, sizeof(failed));
    Q_strlcpy(good, c->fallback, sizeof(good));
    char dir[MAX_OSPATH], path[MAX_OSPATH];
    if (!OTX_RootPath(dir, sizeof(dir), va("runtime/versions/%s", good)) ||
        Q_snprintf(path, sizeof(path), "%s/manifest.json", dir) >= sizeof(path))
        return false;
    oj_node_t *manifest = OJ_LoadFile(path, 8 << 20, why, sizeof(why));
    bool valid = manifest && !strcmp(good, OJ_GetStr(manifest, "package_id", "")) &&
                 up_package_ok(manifest, false, why, sizeof(why)) &&
                 up_verify_tree(dir, manifest, NULL, why, sizeof(why));
    OJ_Free(manifest);
    if (!valid || !up_add_failed(failed) || !up_write_current(good, NULL, true, why, sizeof(why)))
        return false;
    up.state = U_ROLLED_BACK;
    Q_snprintf(up.message, sizeof(up.message), "%s", failed);
    Com_Printf("OpenTDM-X: %s %s; the last working version %s is active again.\n", failed, what, good);
    return true;
}

static void up_forget_staged(void)
{
    up_set("staged_package", NULL, false);
    up_set("staged_tx", NULL, false);
}

static void up_activate_staged(void)
{
#ifdef _WIN32
    const char *id = up_get("staged_package", ""), *tx = up_get("staged_tx", "");
    char src[MAX_OSPATH], dst[MAX_OSPATH], journal[MAX_OSPATH], why[256], err[64], fallback[96];
    char staged_id[96], installed_version[128];
    why[0] = 0;
    oj_node_t *manifest;
    up_current_t c = up_read_current();
    bool created = false;

    if (c.unreadable || up_blocked(up.saved, id) || !up_id_ok(id) || !*tx || strchr(tx, '/') || strchr(tx, '\\') || strstr(tx, ".."))
        return;
    Q_strlcpy(staged_id, id, sizeof(staged_id));
    OTX_RootPath(src, sizeof(src), va("staging/%s/package", tx));
    OTX_RootPath(dst, sizeof(dst), va("runtime/versions/%s", staged_id));
    if (GetFileAttributesA(src) == INVALID_FILE_ATTRIBUTES && GetFileAttributesA(dst) == INVALID_FILE_ATTRIBUTES) {
        // the prepared files are gone: forget them, the next check offers the update again
        up_forget_staged();
        return;
    }
    // the last generation known to start stays the fallback: an untested
    // active generation never replaces it
    Q_strlcpy(fallback, c.verified && *c.active ? c.active : c.fallback, sizeof(fallback));
    if (!strcmp(fallback, staged_id) || !up_version_exists(fallback))
        fallback[0] = 0;
    OTX_RootPath(journal, sizeof(journal), "journal.json");
    up.state = U_ACTIVATING;
    {
        oj_writer_t w = { 0 };
        OJW_Open(&w, '{');
        OJW_KeyStr(&w, "format", "q2prox-otx-journal");
        OJW_KeyStr(&w, "state", "moving");
        OJW_KeyStr(&w, "tx", tx);
        OJW_KeyStr(&w, "to", staged_id);
        OJW_KeyStr(&w, "from", c.active);
        OJW_Close(&w, '}');
        bool saved = !w.bad && OTX_WriteAtomic(journal, w.buf, w.len, why, sizeof(why));
        OJW_Free(&w);
        if (!saved) {
            up.state = U_ERROR;
            Q_strlcpy(up.message, "cannot save activation journal", sizeof(up.message));
            return;
        }
    }
    char versions[MAX_OSPATH];
    OTX_RootPath(versions, sizeof(versions), "runtime");
    CreateDirectoryA(versions, NULL);
    OTX_RootPath(versions, sizeof(versions), "runtime/versions");
    CreateDirectoryA(versions, NULL);
    if (GetFileAttributesA(dst) == INVALID_FILE_ATTRIBUTES) {
        if (!MoveFileExA(src, dst, 0)) {
            Q_snprintf(up.message, sizeof(up.message), "activation deferred: files are locked (%lu)", GetLastError());
            up.state = U_STAGED;
            remove(journal);
            Com_Printf("OpenTDM-X: %s; the update is installed at a later start.\n", up.message);
            return;
        }
        created = true;
    }
    // everything beyond hashes (catalog, menu, presets, runtime references)
    // is checked before current.json changes; nothing is registered meanwhile.
    // (The move above comes first: files in use defer, they never reject.)
    if (!OTX_HostValidateDir(dst, why, sizeof(why))) {
        char stage_dir[MAX_OSPATH], dl[MAX_OSPATH];
        if (!up_add_failed(staged_id) || ((created || strcmp(staged_id, c.active)) &&
            strcmp(staged_id, c.fallback) && !up_retire_generation(dst))) {
            up.state = U_ERROR;
            Q_strlcpy(up.message, "package rejection deferred", sizeof(up.message));
            return;
        }
        OTX_RootPath(stage_dir, sizeof(stage_dir), va("staging/%s", tx));
        up_rmtree(stage_dir);
        OTX_RootPath(dl, sizeof(dl), "downloads");
        up_rmtree(dl);
        remove(journal);
        up_forget_staged();
        up.state = U_ERROR;
        Q_snprintf(up.message, sizeof(up.message), "package %s rejected, the installed version is kept: %s", staged_id, why);
        Com_Printf("OpenTDM-X: %s.\n", up.message);
        return;
    }
    Q_snprintf(src, sizeof(src), "%s/manifest.json", dst);
    manifest = OJ_LoadFile(src, 8 << 20, err, sizeof(err));
    if (!manifest || strcmp(staged_id, OJ_GetStr(manifest, "package_id", "")) ||
        !up_verify_tree(dst, manifest, NULL, why, sizeof(why)) ||
        !up_write_current(staged_id, fallback, false, why, sizeof(why))) {
        bool retired = !created || up_retire_generation(dst);
        OJ_Free(manifest);
        if (retired)
            remove(journal);
        Q_snprintf(up.message, sizeof(up.message), "activation failed, previous version kept: %s", manifest ? why : err);
        Com_Printf("OpenTDM-X: %s.\n", up.message);
        up.state = U_ERROR;
        up_forget_staged();
        return;
    }
    Q_strlcpy(installed_version, OJ_GetStr(manifest, "version", staged_id), sizeof(installed_version));
    OJ_Free(manifest);
    remove(journal);
    {
        char stage_dir[MAX_OSPATH];
        OTX_RootPath(stage_dir, sizeof(stage_dir), va("staging/%s", tx));
        up_rmtree(stage_dir);
    }
    up_prune_versions(staged_id, fallback);
    {
        char dl[MAX_OSPATH];
        OTX_RootPath(dl, sizeof(dl), "downloads");
        up_rmtree(dl);
    }
    up_forget_staged();
    up_set("activated", staged_id, false);
    up.state = U_READY;
    Q_strlcpy(up.message, installed_version, sizeof(up.message));
    Com_Printf(OTX_RussianUI() ? "OpenTDM-X обновлён до %s. Можно запускать игру с ботами.\n" :
               "OpenTDM-X updated to %s. You can start a bot game.\n", installed_version);
#endif
}

// An interrupted activation never leaves a half-installed generation current.
static bool up_recover_journal(void)
{
    char journal[MAX_OSPATH], err[64];
    oj_node_t *j;
    up_current_t c;
    OTX_RootPath(journal, sizeof(journal), "journal.json");
    if (!OTX_ReadRecord(journal, 65536, &j, err, sizeof(err)))
        return false;
    if (!j)
        return true;
    c = up_read_current();
    const char *to = OJ_GetStr(j, "to", "");
    if (c.unreadable || !up_id_ok(to)) {
        OJ_Free(j);
        return false;
    }
    if (strcmp(c.active, to) && strcmp(c.fallback, to)) {
        char dst[MAX_OSPATH];
        OTX_RootPath(dst, sizeof(dst), va("runtime/versions/%s", to));
#ifdef _WIN32
        if (!up_retire_generation(dst)) {
            OJ_Free(j);
            return false;
        }
#endif
        // the moved files were the prepared update: prepare it again from
        // the kept download on the next check
        up_forget_staged();
        Com_Printf("OpenTDM-X: an interrupted update was rolled back.\n");
    }
    OJ_Free(j);
    return remove(journal) == 0;
}

static bool up_handshake(const char *id, bool ok, const char *reason)
{
    up_current_t c = up_read_current();
    char why[128];
    if (c.unreadable)
        return false;
    if (!c.present || c.verified || strcmp(c.active, id))
        return true;
    if (ok)
        return up_write_current(c.active, c.fallback, true, why, sizeof(why));
    if (up_return_to_fallback(&c, reason)) {
        OTX_SessionStop();
        OTX_HostReload();
        up_prune_versions(c.fallback, NULL);
    } else {
        up.state = U_ERROR;
        Q_snprintf(up.message, sizeof(up.message), "%s did not start; no earlier working version to return to", c.active);
        Com_Printf("OpenTDM-X: %s (%s).\n", up.message, reason);
        return !*c.fallback && up_add_failed(id);
    }
    return true;
}

bool OTX_UpdateHandshakeResult(const char *id, bool ok, const char *reason)
{
    if (!up_acquire())
        return false;
    bool saved = up_handshake(id, ok, reason);
    up_release();
    return saved;
}

// The active generation cannot be loaded (damaged after its activation):
// the last working one is made active again; the host then reloads.
bool OTX_UpdateRecoverLoadFailure(const char *why)
{
    up_current_t c = up_read_current();
    char what[256];
    if (!c.present || !OTX_StateWritable())
        return false;
    Q_snprintf(what, sizeof(what), "could not be loaded (%s)", why);
    if (!up_acquire())
        return false;
    c = up_read_current();
    bool ok = c.present && up_return_to_fallback(&c, what);
    if (ok)
        up_prune_versions(c.fallback, NULL);
    up_release();
    return ok;
}

// ---------------------------------------------------------------- restart

static void up_relaunch(void)
{
#ifdef _WIN32
    WCHAR exe[MAX_PATH], *line = GetCommandLineW(), *args = line, cmd[8192];
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH))
        return;
    // skip the program token of the original command line, keep its arguments
    if (*args == L'"') {
        args = wcschr(args + 1, L'"');
        args = args ? args + 1 : line + wcslen(line);
    } else {
        while (*args && *args != L' ' && *args != L'\t')
            args++;
    }
    _snwprintf(cmd, q_countof(cmd) - 1, L"\"%ls\" -q2prox-wait-pid %lu%ls", exe, GetCurrentProcessId(), args);
    cmd[q_countof(cmd) - 1] = 0;
    WCHAR cwd[MAX_PATH];
    GetCurrentDirectoryW(MAX_PATH, cwd);
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, cwd, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        Cbuf_AddText(&cmd_buffer, "quit\n");
    } else {
        Q_snprintf(up.message, sizeof(up.message), "cannot restart Q2PRO-X (%lu)", GetLastError());
    }
#endif
}

void OTX_UpdateRestart(void)
{
    if (!OTX_UpdateStaged())
        return;
    up.restart_requested = true;
    if (OTX_SessionOwnedProcessRunning())
        OTX_SessionStop();
}

// ---------------------------------------------------------------- schedule

// The interval a check belongs to, or false when no check is due now.
static bool up_interval(time_t now, char *key, size_t size, int *minutes_left)
{
    struct tm lt = *localtime(&now);
    otx_schedule_t s = {
        .start = OTX_ScheduleMinutes(cl_otx_update_window_start->string, 600),
        .end = OTX_ScheduleMinutes(cl_otx_update_window_end->string, 1080),
        .frequency = cl_otx_update_frequency->integer,
        .weekdays = cl_otx_update_weekdays->integer,
        .every_days = cl_otx_update_every_days->integer,
    };
    return OTX_ScheduleInterval(&s, &lt, key, size, minutes_left);
}

static void up_schedule(void)
{
    static unsigned last;
    unsigned now_ms = Sys_Milliseconds();
    char key[24];
    int left;
    time_t now = time(NULL);
    if (now_ms - last < 15000 || !otx.root[0] || up_busy() || cl_otx_update_mode->integer != 1)
        return;
    last = now_ms;
    if (now < (time_t)atoll(up_get("backoff_until", "0")))
        return;
    if (!up_interval(now, key, sizeof(key), &left) || !strcmp(up_get("last_due_key", ""), key))
        return;
    if (strcmp(up.due_key, key)) {
        // first time eligible in this interval: bounded jitter, never a burst
        int span = OTX_ScheduleJitterSpan(left);
        Q_strlcpy(up.due_key, key, sizeof(up.due_key));
        up.due_at = now_ms + 1000u * (unsigned)(30 + (rand() % span));
        return;
    }
    if ((int)(now_ms - up.due_at) < 0)
        return;
    up.manual = false;
    up_start(JOB_CHECK);
}

// ---------------------------------------------------------------- frame / public

static void up_finish(void)
{
    char path[MAX_OSPATH], why[128], err[64];
    job_t job = up.job;
#ifdef _WIN32
    WaitForSingleObject(up.thread, INFINITE);
    CloseHandle(up.thread);
    up.thread = NULL;
#endif
    up.job = JOB_NONE;
    up.state = up.result_state;
    Q_strlcpy(up.message, up.result_message, sizeof(up.message));
    if (job == JOB_CHECK) {
        time_t now = time(NULL);
        if (up.result_list && OTX_RootPath(path, sizeof(path), "cache")) {
            FILE *f;
            CreateDirectoryA(path, NULL);
            OTX_RootPath(path, sizeof(path), "cache/releases.json");
            if ((f = fopen(path, "wb"))) {
                fwrite(up.result_list, 1, strlen(up.result_list), f);
                fclose(f);
                if (up.result_etag)
                    up_set("etag", up.result_etag, false);
            }
        }
        free(up.result_list);
        free(up.result_etag);
        up.result_list = up.result_etag = NULL;
        if (up.state == U_CHECK_FAILED) {
            int fails = atoi(up_get("fail_count", "0")) + 1;
            int delay = up.result_retry_after > 0 ? up.result_retry_after : Q_clip(300 << Q_clip(fails, 0, 5), 300, 7200);
            up_set("fail_count", va("%d", fails), true);
            up_set("backoff_until", va("%lld", (long long)now + delay), true);
        } else if (up.state != U_CANCELLED) {
            up_set("fail_count", "0", true);
            up_set("backoff_until", "0", true);
            up_set("last_success", va("%lld", (long long)now), true);
            if (!up.manual && up.due_key[0])
                up_set("last_due_key", up.due_key, false);
        }
        OJ_Free(up.candidate);
        up.candidate = NULL;
        if (up.state == U_AVAILABLE && up.result_descriptor) {
            up.candidate = OJ_Parse(up.result_descriptor, strlen(up.result_descriptor), err, sizeof(err));
            if (!up.candidate || up_blocked(up.saved, OJ_GetStr(up.candidate, "package_id", ""))) {
                OJ_Free(up.candidate);
                up.candidate = NULL;
                up.state = U_NO_RELEASE;
                up_release();
                UI_OTXInvalidate();
                return;
            }
            Q_strlcpy(up.archive_url, up.result_archive_url, sizeof(up.archive_url));
            Q_strlcpy(up.tag, up.result_tag, sizeof(up.tag));
            Com_Printf(OTX_RussianUI() ? "OpenTDM-X: доступна версия %s. Загрузка — в меню обновлений ботов.\n" :
                       "OpenTDM-X: version %s is available. Download it in the bot updates menu.\n",
                       OJ_GetStr(up.candidate, "version", "?"));
            if (cl_otx_update_auto_download->integer && !OTX_UpdateStaged())
                OTX_UpdateDownload();
        }
    } else if (job == JOB_DOWNLOAD) {
        if (up.state == U_STAGED && !up_blocked(up.saved, OJ_GetStr(up.candidate, "package_id", ""))) {
            up_set("staged_package", OJ_GetStr(up.candidate, "package_id", ""), false);
            up_set("staged_tx", up.staged_tx, false);
            up_set("staged_version", OJ_GetStr(up.candidate, "version", ""), false);
            Com_Printf(OTX_RussianUI() ? "OpenTDM-X: обновление %s скачано и проверено. Перезапусти Q2PRO-X для установки.\n" :
                       "OpenTDM-X: update %s downloaded and verified. Restart Q2PRO-X to install it.\n",
                       OJ_GetStr(up.candidate, "version", "?"));
        } else {
            char status[512];
            OTX_UpdateStateText(status, sizeof(status));
            Com_Printf("OpenTDM-X: %s.\n", status);
        }
    }
    (void)why;
    up_release();
    UI_OTXInvalidate();
}

void OTX_UpdateFrame(void)
{
    if (up_busy() && InterlockedCompareExchange(&up.done, 0, 0))
        up_finish();
    if (up.auto_download_requested && !up_busy()) {
        up.auto_download_requested = false;
        if (cl_otx_update_auto_download->integer && OTX_UpdateAvailable())
            OTX_UpdateDownload();
    }
    if (up.restart_requested && !OTX_SessionOwnedProcessRunning() && !up_busy()) {
        up.restart_requested = false;
        up_relaunch();
    }
    up_schedule();
}

void OTX_UpdateCheckNow(bool manual)
{
    if (up_busy() || !otx.root[0] || !OTX_StateWritable())
        return;
    up.manual = manual;
    up_start(JOB_CHECK);
}

void OTX_UpdateDownload(void)
{
    // the worker reads the descriptor text kept from the last check
    if (up_busy())
        return;
    if (OTX_UpdateStaged()) {
        char status[512];
        OTX_UpdateStateText(status, sizeof(status));
        Com_Printf("OpenTDM-X: %s.\n", status);
        return;
    }
    const char *why = !OTX_StateWritable() ?
        otx_ustr(OTX_RussianUI(), "this read-only launch cannot update bots", "в этом запуске запрещено изменение файлов ботов") :
        (!up.candidate || !up.result_descriptor) ?
        otx_ustr(OTX_RussianUI(), "check for an update first", "сначала проверь наличие обновления") : NULL;
    if (why) {
        up.state = U_ERROR;
        Q_strlcpy(up.message, why, sizeof(up.message));
        Com_Printf("OpenTDM-X: %s.\n", why);
        UI_OTXInvalidate();
        return;
    }
    up.auto_download_requested = false;
    up_start(JOB_DOWNLOAD);
    if (up_busy())
        Com_Printf(OTX_RussianUI() ? "OpenTDM-X: начата загрузка %s. Игру можно продолжать.\n" :
               "OpenTDM-X: downloading %s. You can continue playing.\n", OJ_GetStr(up.candidate, "version", "?"));
    else
        Com_Printf("OpenTDM-X: %s.\n", up.message);
}

void OTX_UpdateCancel(void)
{
    if (up_busy())
        InterlockedExchange(&up.cancel, 1);
}

bool OTX_UpdateAvailable(void)
{
    return !up_busy() && up.candidate && !OTX_UpdateStaged() && OTX_StateWritable() &&
        (up.state == U_AVAILABLE || up.state == U_CANCELLED || up.state == U_ERROR);
}

float OTX_UpdateProgress(void)
{
    return up.job == JOB_DOWNLOAD && up.total > 0 && up.progress >= 0 ?
        Q_clipf((float)((double)up.progress / (double)up.total), 0, 1) : -1;
}

bool OTX_UpdateStaged(void)
{
    return *up_get("staged_package", "") != 0;
}

bool OTX_UpdateBusy(void)
{
    return up_busy();
}

void OTX_UpdateStateText(char *out, size_t size)
{
    bool ru = OTX_RussianUI();
    const char *cand = OJ_GetStr(up.candidate, "version", "?");
    if (OTX_UpdateStaged() && !up_busy() && up.state != U_ACTIVATING) {
        Q_snprintf(out, size, ru ? "обновление %s подготовлено; нужен перезапуск Q2PRO-X" :
                   "update %s is ready; restart Q2PRO-X to install", up_get("staged_version", "?"));
        return;
    }
    switch (up.state) {
    case U_CHECKING:
        Q_strlcpy(out, otx_ustr(ru, "checking...", "проверка..."), size);
        return;
    case U_DOWNLOADING:
        if (up.progress == -2)
            Q_strlcpy(out, otx_ustr(ru, "unpacking...", "распаковка..."), size);
        else if (up.progress < 0)
            Q_strlcpy(out, otx_ustr(ru, "checking the package...", "проверка пакета..."), size);
        else if (up.total > 0)
            Q_snprintf(out, size, ru ? "загрузка %d%%" : "downloading %d%%", (int)(up.progress * 100 / up.total));
        else
            Q_strlcpy(out, otx_ustr(ru, "downloading...", "загрузка..."), size);
        return;
    case U_VALIDATING:
        Q_strlcpy(out, otx_ustr(ru, "checking the package...", "проверка пакета..."), size);
        return;
    case U_AVAILABLE:
        Q_snprintf(out, size, ru ? "доступна версия %s" : "version %s is available", cand);
        return;
    case U_UP_TO_DATE:
        Q_strlcpy(out, otx_ustr(ru, "up to date", "установлена последняя версия"), size);
        return;
    case U_NEWER_LOCAL:
        Q_strlcpy(out, otx_ustr(ru, "installed version is newer than the published one",
                                "установлена более новая версия, чем опубликованная"), size);
        return;
    case U_NO_RELEASE:
        Q_strlcpy(out, otx_ustr(ru, "no compatible release published yet", "совместимых выпусков пока нет"), size);
        return;
    case U_CHECK_FAILED:
        Q_snprintf(out, size, ru ? "не удалось проверить: %s" : "could not check: %s", up.message);
        return;
    case U_CANCELLED:
        Q_strlcpy(out, otx_ustr(ru, "cancelled", "отменено"), size);
        return;
    case U_ERROR:
        Q_snprintf(out, size, ru ? "ошибка: %s" : "error: %s", up.message);
        return;
    case U_ROLLED_BACK:
        Q_snprintf(out, size, ru ? "%s не запустилась, возвращена прежняя версия" :
                   "%s did not start; the previous version is back", up.message);
        return;
    case U_READY:
        Q_snprintf(out, size, ru ? "обновлено до %s" : "updated to %s", otx.version ? otx.version : up.message);
        return;
    case U_ACTIVATING:
        Q_strlcpy(out, otx_ustr(ru, "installing...", "установка..."), size);
        return;
    default:
        break;
    }
    if (OTX_UpdateStaged()) {
        Q_snprintf(out, size, ru ? "версия %s готова: установится после перезапуска" :
                   "version %s is ready: installs on restart", up_get("staged_version", "?"));
        return;
    }
    Q_strlcpy(out, otx_ustr(ru, "not checked yet", "ещё не проверялось"), size);
}

void OTX_UpdateNextCheckText(char *out, size_t size)
{
    bool ru = OTX_RussianUI();
    char key[24];
    int left;
    time_t now = time(NULL), t;
    if (cl_otx_update_mode->integer != 1) {
        Q_strlcpy(out, otx_ustr(ru, "manual only", "только вручную"), size);
        return;
    }
    // first eligible minute in the next 8 days that is not already checked
    for (t = (now / 900 + 1) * 900; t < now + 8 * 86400; t += 900) {
        if (up_interval(t, key, sizeof(key), &left) && strcmp(up_get("last_due_key", ""), key) &&
            t >= (time_t)atoll(up_get("backoff_until", "0"))) {
            struct tm lt = *localtime(&t);
            if (t <= now + 60)
                Q_strlcpy(out, otx_ustr(ru, "soon", "скоро"), size);
            else
                strftime(out, size, ru ? "%d.%m %H:%M" : "%Y-%m-%d %H:%M", &lt);
            return;
        }
    }
    Q_strlcpy(out, otx_ustr(ru, "no day selected", "не выбран ни один день"), size);
}

static void OTX_UpdateCheck_f(void)
{
    if (Cmd_From() == FROM_STUFFTEXT)
        return;
    OTX_UpdateCheckNow(true);
}

static void OTX_UpdateDownload_f(void)
{
    if (Cmd_From() == FROM_STUFFTEXT)
        return;
    OTX_UpdateDownload();
}

// $otx_update_busy: 1 while a check or a download runs (scripts wait on it)
static size_t OTX_UpdateBusy_m(char *buffer, size_t size)
{
    return Q_scnprintf(buffer, size, "%d", up_busy() ? 1 : 0);
}

// $otx_update_phase: idle, checking, downloading, unpacking or verifying
static size_t OTX_UpdatePhase_m(char *buffer, size_t size)
{
    return Q_strlcpy(buffer, up.job == JOB_CHECK ? "checking" : up.job != JOB_DOWNLOAD ? "idle" :
                     up.progress == -2 ? "unpacking" : up.progress < 0 ? "verifying" : "downloading", size);
}

static void OTX_UpdateCancel_f(void)
{
    if (Cmd_From() == FROM_STUFFTEXT)
        return;
    OTX_UpdateCancel();
}

// A distribution carries immutable input, never current.json or user state.
// First install uses the same validation/transaction as downloaded updates.
static void up_install_bundle(void)
{
#ifdef _WIN32
    char current[MAX_OSPATH], path[MAX_OSPATH], archive[MAX_OSPATH], stage[MAX_OSPATH];
    char tx[96], parent[MAX_OSPATH] = "", why[256] = "", hex[65];
    oj_node_t *desc = NULL, *manifest = NULL;
    int64_t bytes;
    DWORD error;

    if (OTX_UpdateStaged() || !OTX_RootPath(current, sizeof(current), "current.json"))
        return;
    if (GetFileAttributesA(current) != INVALID_FILE_ATTRIBUTES)
        return; // including an invalid existing file: do not replace user state
    error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
        return;
    // Resolve only from the installed client's base, never a server/mod VFS.
    if (Q_snprintf(path, sizeof(path), "%s/" BASEGAME "/q2pro-x/otx_bundle/package.json",
                   sys_basedir->string) >= sizeof(path) ||
        Q_snprintf(archive, sizeof(archive), "%s/" BASEGAME "/q2pro-x/otx_bundle/package.zip",
                   sys_basedir->string) >= sizeof(archive))
        return;
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
        return; // earlier distributions contain no bundle
    desc = OJ_LoadFile(path, 8 << 20, why, sizeof(why));
    if (!desc || !up_descriptor_ok(desc, why, sizeof(why)))
        goto fail;
    const char *id = OJ_GetStr(desc, "package_id", "");
    const oj_node_t *failed = OJ_Get(up.saved, "failed_packages");
    for (int i = 0; i < OJ_Len(failed); i++)
        if (!strcmp(id, OJ_Str(OJ_At(failed, i), "")))
            goto done;
    const oj_node_t *arc = OJ_Get(desc, "archive");
    if (!OTX_Sha256File(archive, hex, &bytes) ||
        bytes != OJ_GetInt(arc, "size", -1) || Q_stricmp(hex, OJ_GetStr(arc, "sha256", ""))) {
        Q_strlcpy(why, "bundled archive size/SHA-256 mismatch", sizeof(why));
        goto fail;
    }
    Q_snprintf(tx, sizeof(tx), "bundle-%08lx-%08x", GetCurrentProcessId(), (unsigned)Sys_Milliseconds());
    if (!OTX_RootPath(path, sizeof(path), va("staging/%s", tx)) || FS_CreatePath(path) < 0 ||
        !CreateDirectoryA(path, NULL)) {
        Q_strlcpy(why, "cannot create bundled package staging directory", sizeof(why));
        goto fail;
    }
    Q_strlcpy(parent, path, sizeof(parent));
    if (Q_snprintf(stage, sizeof(stage), "%s/package", parent) >= sizeof(stage)) {
        Q_strlcpy(why, "bundled staging path is too long", sizeof(why));
        goto fail;
    }
    otx_zip_limits_t limits = { .max_entry_size = (int64_t)512 << 20,
                               .max_total_size = (int64_t)2 << 30, .max_entries = 8192 };
    if (!OTX_ZipExtract(archive, stage, &limits, NULL, NULL, why, sizeof(why)))
        goto fail;
    Q_snprintf(path, sizeof(path), "%s/manifest.json", stage);
    manifest = OJ_LoadFile(path, 8 << 20, why, sizeof(why));
    if (!manifest || !up_package_ok(manifest, false, why, sizeof(why)))
        goto fail;
    if (strcmp(id, OJ_GetStr(manifest, "package_id", "")) ||
        OJ_GetInt(desc, "release_seq", 0) != OJ_GetInt(manifest, "release_seq", -1)) {
        Q_strlcpy(why, "bundled manifest does not match its descriptor", sizeof(why));
        goto fail;
    }
    if (!up_verify_tree(stage, manifest, NULL, why, sizeof(why)))
        goto fail;
    // Another installation completed while we unpacked: keep it unchanged.
    if (GetFileAttributesA(current) != INVALID_FILE_ATTRIBUTES)
        goto done;
    error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
        goto done;
    up_set("staged_package", id, false);
    up_set("staged_tx", tx, false);
    up_set("staged_version", OJ_GetStr(desc, "version", ""), false);
    up_activate_staged();
    parent[0] = 0; // the normal activation owns completion/deferred cleanup
    goto done;
fail:
    up.state = U_ERROR;
    Q_snprintf(up.message, sizeof(up.message), "bundled package rejected: %s", why);
    Com_Printf("OpenTDM-X: %s.\n", up.message);
done:
    if (*parent)
        up_rmtree(parent);
    OJ_Free(manifest);
    OJ_Free(desc);
#endif
}

static void up_auto_download_changed(cvar_t *self)
{
    // Turning this on after discovery must handle the already-found update.
    // The frame loop starts it once, avoiding retries every frame after failure.
    up.auto_download_requested = self->integer != 0;
}

void OTX_UpdateInit(void)
{
    char path[MAX_OSPATH], err[64];
    memset(&up, 0, sizeof(up));
    cl_otx_update_mode = Cvar_Get("cl_otx_update_mode", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_otx_update_auto_download = Cvar_Get("cl_otx_update_auto_download", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_otx_update_auto_download->changed = up_auto_download_changed;
    cl_otx_update_frequency = Cvar_Get("cl_otx_update_frequency", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_otx_update_weekdays = Cvar_Get("cl_otx_update_weekdays", "127", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_otx_update_every_days = Cvar_Get("cl_otx_update_every_days", "1", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_otx_update_window_start = Cvar_Get("cl_otx_update_window_start", "10:00", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_otx_update_window_end = Cvar_Get("cl_otx_update_window_end", "18:00", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_otx_update_channel = Cvar_Get("cl_otx_update_channel", "0", CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL);
    cl_otx_update_source = Cvar_Get("cl_otx_update_source", "", CVAR_SESSION_ONLY);
    cl_otx_update_test_slow_ms = Cvar_Get("cl_otx_update_test_slow_ms", "0", CVAR_SESSION_ONLY);
    Cmd_AddCommand("otx_update_check", OTX_UpdateCheck_f);
    Cmd_AddCommand("otx_update_download", OTX_UpdateDownload_f);
    Cmd_AddCommand("otx_update_cancel", OTX_UpdateCancel_f);
    Cmd_AddMacro("otx_update_busy", OTX_UpdateBusy_m);
    Cmd_AddMacro("otx_update_phase", OTX_UpdatePhase_m);
#ifdef _WIN32
    InitializeCriticalSection(&up.lock);
#endif
    if (OTX_RootPath(path, sizeof(path), "updater.json"))
        up.saved = OJ_LoadFile(path, 4 << 20, err, sizeof(err));
    if (!OTX_StateWritable())
        return;   // a read-only launch never finishes another process's activation
    if (up_acquire()) {
        if (up_recover_journal()) {
            if (OTX_UpdateStaged())
                up_activate_staged();
            up_install_bundle();
        }
        up_release();
    }
}

void OTX_UpdateShutdown(void)
{
    if (up_busy()) {
        // every phase of the worker polls the flag (HTTP progress, archive
        // chunks, file hashing), so the join is short; its state and lock
        // are released only after it has really stopped
        InterlockedExchange(&up.cancel, 1);
#ifdef _WIN32
        WaitForSingleObject(up.thread, INFINITE);
        CloseHandle(up.thread);
#endif
    }
    Cmd_RemoveCommand("otx_update_check");
    Cmd_RemoveCommand("otx_update_download");
    Cmd_RemoveCommand("otx_update_cancel");
    if (up.writer_depth)
        up_release();
    OJ_Free(up.check_saved);
    OJ_Free(up.saved);
    OJ_Free(up.candidate);
    free(up.result_descriptor);
    free(up.result_list);
    free(up.result_etag);
#ifdef _WIN32
    DeleteCriticalSection(&up.lock);
#endif
    memset(&up, 0, sizeof(up));
}
