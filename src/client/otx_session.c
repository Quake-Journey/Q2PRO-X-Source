/*
Copyright (C) 2026 Q2PRO-X

OpenTDM-X local session controller (integration contract v1, §5.4, §7).

Starts only its own dedicated from the active package generation (a job
object ends it with the client), waits for the module's IPC handshake, verifies
that the snapshot of the user's desired settings was applied and reads it back,
and only then connects. Requests travel on a worker thread; the render thread
never waits for the pipe.
*/

#include "client.h"
#include "otx_host.h"

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#endif

void UI_ForceMenuOff(void);

#define OTX_SESSIONS_KEPT   5
#define OTX_READY_TIMEOUT   90000
#define OTX_POLL_MS         2000
#define OTX_APPLY_DELAY_MS  600

typedef enum { REQ_IDLE, REQ_QUEUED, REQ_DONE, REQ_FAILED } req_state_t;

static struct {
    otx_session_state_t state;
    char id[40];
    char home[MAX_OSPATH];
    char package[96];
    unsigned request_at;
    char reason[256];
    int port;
    unsigned started, last_poll, desired_dirty_at;
    bool desired_dirty, verified, connect_sent, apply_now;
    bool apply_inflight, apply_sent_now;  // an apply awaits its answer (and was "now")
    int step;                          // readiness handshake step
    oj_node_t *status;                 // last get_status response ({..., "result"})
    oj_node_t *base;                   // last get_settings response (active server base)
    int overrides;
#ifdef _WIN32
    HANDLE process, job, thread, pipe;
    DWORD pid;
    CRITICAL_SECTION lock;
    HANDLE wake;
    volatile LONG stop;
    volatile LONG connected;
    char *request;                     // queued JSON request
    char *response;                    // filled by the worker
    _Atomic(req_state_t) req;
    char pending_op[32];
#endif
    int next_id;
} ss;

static void otx_session_text(char *out, size_t size, const char *en, const char *ru)
{
    Q_strlcpy(out, OTX_RussianUI() ? ru : en, size);
}

#ifdef _WIN32

// ---------------------------------------------------------------- worker

static bool pipe_call(HANDLE pipe, const char *req, char **out)
{
    DWORD n = 0;
    size_t len = 0, cap = 65536;
    char *buf;
    if (!WriteFile(pipe, req, (DWORD)strlen(req), &n, NULL))
        return false;
    buf = malloc(cap + 1);
    for (;;) {
        DWORD got = 0;
        BOOL ok;
        if (!buf)
            return false;
        if (cap - len < 65536) {
            char *p = realloc(buf, cap * 2 + 1);
            if (!p || cap * 2 > (1 << 22)) {
                free(p ? p : buf);
                return false;
            }
            buf = p;
            cap *= 2;
        }
        ok = ReadFile(pipe, buf + len, (DWORD)(cap - len), &got, NULL);
        len += got;
        if (ok)
            break;
        if (GetLastError() != ERROR_MORE_DATA) {
            free(buf);
            return false;
        }
    }
    buf[len] = 0;
    *out = buf;
    return true;
}

static DWORD WINAPI session_worker(LPVOID unused)
{
    char name[96];
    WCHAR wname[96];
    unsigned start = Sys_Milliseconds();
    (void)unused;
    Q_snprintf(name, sizeof(name), "\\\\.\\pipe\\q2prox-otx-%s", ss.id);
    MultiByteToWideChar(CP_ACP, 0, name, -1, wname, q_countof(wname));
    // connect: the module creates the pipe once the map and module are up
    while (!ss.stop) {
        HANDLE h = CreateFileW(wname, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD mode = PIPE_READMODE_MESSAGE;
            ULONG server = 0;
            if (SetNamedPipeHandleState(h, &mode, NULL, NULL) && GetNamedPipeServerProcessId(h, &server) &&
                server == ss.pid) {
                ss.pipe = h;
                InterlockedExchange(&ss.connected, 1);
                break;
            }
            CloseHandle(h);   // not our process: never talk to it
            break;
        }
        if (WaitForSingleObject(ss.process, 0) == WAIT_OBJECT_0 || Sys_Milliseconds() - start > OTX_READY_TIMEOUT)
            break;
        Sleep(200);
    }
    while (!ss.stop && ss.pipe) {
        char *req = NULL, *resp = NULL;
        WaitForSingleObject(ss.wake, 500);
        EnterCriticalSection(&ss.lock);
        if (ss.req == REQ_QUEUED) {
            req = ss.request;
            ss.request = NULL;
        }
        LeaveCriticalSection(&ss.lock);
        if (!req)
            continue;
        bool ok = pipe_call(ss.pipe, req, &resp);
        free(req);
        EnterCriticalSection(&ss.lock);
        ss.response = resp;
        ss.req = ok ? REQ_DONE : REQ_FAILED;
        LeaveCriticalSection(&ss.lock);
        if (!ok)
            break;
    }
    return 0;
}

// Queues one request; returns false while another is in flight.
static bool session_send(const char *op, const char *args_json)
{
    oj_writer_t w = { 0 };
    if (!ss.connected || ss.req == REQ_QUEUED)
        return false;
    OJW_Open(&w, '{');
    OJW_KeyInt(&w, "v", OTX_HOST_IPC);
    OJW_KeyInt(&w, "id", ++ss.next_id);
    OJW_KeyStr(&w, "session", ss.id);
    OJW_KeyStr(&w, "op", op);
    if (args_json) {
        OJW_Key(&w, "args");
        OJW_Raw(&w, args_json);
    }
    OJW_Close(&w, '}');
    if (w.bad) {
        OJW_Free(&w);
        return false;
    }
    EnterCriticalSection(&ss.lock);
    free(ss.response);
    ss.response = NULL;
    ss.request = w.buf;
    ss.request_at = Sys_Milliseconds();
    ss.req = REQ_QUEUED;
    Q_strlcpy(ss.pending_op, op, sizeof(ss.pending_op));
    LeaveCriticalSection(&ss.lock);
    SetEvent(ss.wake);
    return true;
}

// Takes a finished response (caller frees); NULL while none.
static oj_node_t *session_take(char *op, size_t size, bool *failed)
{
    char *resp = NULL, err[64];
    req_state_t st;
    oj_node_t *root;
    EnterCriticalSection(&ss.lock);
    st = ss.req;
    if (st == REQ_DONE || st == REQ_FAILED) {
        resp = ss.response;
        ss.response = NULL;
        ss.req = REQ_IDLE;
        Q_strlcpy(op, ss.pending_op, size);
    }
    LeaveCriticalSection(&ss.lock);
    *failed = st == REQ_FAILED;
    if (!resp)
        return NULL;
    root = OJ_Parse(resp, strlen(resp), err, sizeof(err));
    free(resp);
    if (!root || !OJ_GetBool(root, "ok", false)) {
        *failed = true;
        if (root)
            Q_snprintf(ss.reason, sizeof(ss.reason), "%s: %s", op,
                       OJ_GetStr(OJ_Get(root, "error"), "code", "error"));
        OJ_Free(root);
        return NULL;
    }
    return root;
}

// ---------------------------------------------------------------- process

static bool session_random_id(char *out, size_t size)
{
    BOOLEAN (WINAPI *gen)(PVOID, ULONG);
    unsigned char b[16];
    HMODULE adv = GetModuleHandleA("advapi32.dll");
    if (!adv)
        adv = LoadLibraryA("advapi32.dll");
    gen = adv ? (void *)GetProcAddress(adv, "SystemFunction036") : NULL;
    if (!gen || !gen(b, sizeof(b)))
        return false;
    for (int k = 0; k < 16; k++)
        Q_snprintf(out + k * 2, size - k * 2, "%02x", b[k]);
    return true;
}

static int session_free_port(void)
{
    char seed[40];
    unsigned r = Sys_Milliseconds();
    if (session_random_id(seed, sizeof(seed)))
        r ^= (unsigned)strtoul(seed + 24, NULL, 16);
    for (int k = 0; k < 64; k++) {
        int port = 27950 + (int)((r + k * 7919u) % 2000);
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        struct sockaddr_in a = { 0 };
        bool ok;
        if (s == INVALID_SOCKET)
            return 0;
        a.sin_family = AF_INET;
        a.sin_port = htons((u_short)port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ok = !bind(s, (struct sockaddr *)&a, sizeof(a));
        closesocket(s);
        if (ok)
            return port;
    }
    return 0;
}

static void session_trim_old(void)
{
    char dir[MAX_OSPATH], pattern[MAX_OSPATH];
    WIN32_FIND_DATAA fd;
    struct { char name[64]; FILETIME t; } list[64];
    int n = 0;
    if (!OTX_RootPath(dir, sizeof(dir), "sessions"))
        return;
    Q_snprintf(pattern, sizeof(pattern), "%s/*", dir);
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != '.' &&
            !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && strlen(fd.cFileName) == 32 &&
            strspn(fd.cFileName, "0123456789abcdefABCDEF") == 32 && n < 64) {
            Q_strlcpy(list[n].name, fd.cFileName, sizeof(list[n].name));
            list[n++].t = fd.ftLastWriteTime;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    // newest first; remove the old ones (only 32-hex directories created here)
    for (int a = 0; a < n; a++)
        for (int b = a + 1; b < n; b++)
            if (CompareFileTime(&list[b].t, &list[a].t) > 0) {
                char tmp[sizeof(list[0])];
                memcpy(tmp, &list[a], sizeof(tmp));
                memcpy(&list[a], &list[b], sizeof(tmp));
                memcpy(&list[b], tmp, sizeof(tmp));
            }
    for (int k = OTX_SESSIONS_KEPT; k < n; k++) {
        char path[MAX_OSPATH + 2];
        SHFILEOPSTRUCTA op = { 0 };
        if (!strcmp(list[k].name, ss.id))
            continue;
        char log[MAX_OSPATH];
        if (Q_snprintf(log, sizeof(log), "%s/%s/console.txt", dir, list[k].name) >= sizeof(log))
            continue;
        // A running dedicated holds console.txt without FILE_SHARE_DELETE.
        HANDLE probe = CreateFileA(log, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (probe == INVALID_HANDLE_VALUE)
            continue;
        CloseHandle(probe);
        if (Q_snprintf(path, sizeof(path) - 1, "%s/%s", dir, list[k].name) >= sizeof(path) - 1)
            continue;
        for (char *c = path; *c; c++)
            if (*c == '/')
                *c = '\\';
        path[strlen(path) + 1] = 0;
        op.wFunc = FO_DELETE;
        op.pFrom = path;
        op.fFlags = FOF_NO_UI;
        SHFileOperationA(&op);
    }
}

static void session_close_handles(void)
{
    InterlockedExchange(&ss.stop, 1);
    if (ss.pipe)
        CancelIoEx(ss.pipe, NULL);
    if (ss.wake)
        SetEvent(ss.wake);
    if (ss.thread) {
        // the worker uses the pipe and the request buffers: it is joined
        // before they are released; a call blocked on our own server ends
        // when that process ends
        CancelSynchronousIo(ss.thread);
        if (WaitForSingleObject(ss.thread, 3000) == WAIT_TIMEOUT) {
            if (ss.job)
                TerminateJobObject(ss.job, 1);
            else if (ss.process)
                TerminateProcess(ss.process, 1);
            CancelSynchronousIo(ss.thread);
            WaitForSingleObject(ss.thread, INFINITE);
        }
        CloseHandle(ss.thread);
        ss.thread = NULL;
    }
    if (ss.pipe) {
        CloseHandle(ss.pipe);
        ss.pipe = NULL;
    }
    if (ss.process) {
        CloseHandle(ss.process);
        ss.process = NULL;
    }
    if (ss.job) {
        CloseHandle(ss.job);   // KILL_ON_JOB_CLOSE ends a dedicated still running
        ss.job = NULL;
    }
    free(ss.request);
    free(ss.response);
    ss.request = ss.response = NULL;
    ss.req = REQ_IDLE;
    InterlockedExchange(&ss.connected, 0);
    ss.pid = 0;
}

static struct {
    char package[96], reason[256];
    bool ok;
    unsigned retry_at;
} pending_result;

static void session_report(bool ok)
{
    if (!OTX_UpdateHandshakeResult(ss.package, ok, ok ? "" : ss.reason)) {
        Q_strlcpy(pending_result.package, ss.package, sizeof(pending_result.package));
        Q_strlcpy(pending_result.reason, ss.reason, sizeof(pending_result.reason));
        pending_result.ok = ok;
        pending_result.retry_at = Sys_Milliseconds() + 2000;
        Com_WPrintf("OpenTDM-X: saving session result for %s deferred\n", ss.package);
    }
}

static void session_fail(const char *reason)
{
    if (reason != ss.reason)
        Q_strlcpy(ss.reason, reason, sizeof(ss.reason));
    if (ss.job)
        TerminateJobObject(ss.job, 1);
    session_close_handles();
    ss.state = OTXS_FAILED;
    if (!ss.verified)
        session_report(false);
    Com_Printf("OpenTDM-X local game: %s\n", ss.reason);
    UI_OTXInvalidate();
}

static bool session_launch(const char *map, int maxclients, const char *snapshot, char *why, size_t size)
{
    const oj_node_t *rt = OJ_Get(otx.manifest, "runtime");
    char exe[MAX_OSPATH], cwd[MAX_OSPATH], cmd[4096], log[MAX_OSPATH];
    WCHAR wexe[MAX_OSPATH], wcmd[4096], wcwd[MAX_OSPATH];
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim = { 0 };
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE out;
    const char *game = OJ_GetStr(rt, "game", "");

    Q_snprintf(exe, sizeof(exe), "%s/%s", otx.dir, OJ_GetStr(rt, "dedicated", ""));
    Q_snprintf(cwd, sizeof(cwd), "%s/server", otx.dir);
    for (const char *c = game; *c; c++)
        if (!Q_isalnum(*c) && *c != '-' && *c != '_') {
            Q_snprintf(why, size, "invalid runtime game folder");
            return false;
        }
    Q_snprintf(cmd, sizeof(cmd),
               "\"%s\" +set dedicated 1 +set basedir \"%s\" +set libdir \"%s\" +set homedir \"%s\""
               " +set game %s +set net_ip 127.0.0.1 +set net_port %d +set maxclients %d"
               " +set q2prox_config_readonly 1 +set otx_ipc_session %s +set otx_ipc_snapshot \"%s\""
               " +exec %s +map %s",
               exe, cwd, cwd, ss.home, game, ss.port, maxclients, ss.id, snapshot,
               OJ_GetStr(rt, "local_cfg", "otx-local-session.cfg"), map);
    MultiByteToWideChar(CP_UTF8, 0, exe, -1, wexe, q_countof(wexe));
    MultiByteToWideChar(CP_UTF8, 0, cmd, -1, wcmd, q_countof(wcmd));
    MultiByteToWideChar(CP_UTF8, 0, cwd, -1, wcwd, q_countof(wcwd));
    Q_snprintf(log, sizeof(log), "%s/console.txt", ss.home);
    out = CreateFileA(log, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = NULL;
    si.hStdOutput = si.hStdError = out;
    ss.job = CreateJobObjectW(NULL, NULL);
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (ss.job)
        SetInformationJobObject(ss.job, JobObjectExtendedLimitInformation, &lim, sizeof(lim));
    if (!CreateProcessW(wexe, wcmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, wcwd, &si, &pi)) {
        Q_snprintf(why, size, "cannot start the bot server (%lu)", GetLastError());
        if (out != INVALID_HANDLE_VALUE)
            CloseHandle(out);
        return false;
    }
    if (out != INVALID_HANDLE_VALUE)
        CloseHandle(out);
    if (ss.job && !AssignProcessToJobObject(ss.job, pi.hProcess))
        Com_DPrintf("OpenTDM-X: job assignment failed (%lu)\n", GetLastError());
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    ss.process = pi.hProcess;
    ss.pid = pi.dwProcessId;
    {
        // owned-process record, for anyone inspecting the session folder
        char rec[MAX_OSPATH];
        FILE *f;
        Q_snprintf(rec, sizeof(rec), "%s/process.json", ss.home);
        if ((f = fopen(rec, "wb"))) {
            fprintf(f, "{\"pid\":%lu,\"port\":%d,\"exe\":\"", (unsigned long)ss.pid, ss.port);
            for (const char *c = exe; *c; c++)
                fprintf(f, *c == '\\' || *c == '"' ? "\\%c" : "%c", *c);
            fprintf(f, "\",\"package\":\"%s\"}\n", otx.package_id);
            fclose(f);
        }
    }
    ss.stop = 0;
    ss.connected = 0;
    ss.req = REQ_IDLE;
    ss.wake = ss.wake ? ss.wake : CreateEventA(NULL, FALSE, FALSE, NULL);
    ss.thread = CreateThread(NULL, 0, session_worker, NULL, 0, NULL);
    return true;
}
#endif // _WIN32

// ---------------------------------------------------------------- public

bool OTX_SessionStart(char *why, size_t size)
{
    const oj_node_t *ls = OJ_Get(otx.catalog, "local_session");
    const oj_node_t *mc = OJ_Get(ls, "maxclients");
    char map[64], snapshot[MAX_OSPATH], first[160];
    int map_index, maxclients, param;
    bool ru = OTX_RussianUI();

    if (!otx.loaded) {
        Q_strlcpy(why, otx.error, size);
        return false;
    }
    if (!OTX_StateWritable()) {
        Q_strlcpy(why, "read-only test launch without its own homedir", size);
        return false;
    }
    if (ss.state == OTXS_STARTING || ss.state == OTXS_RUNNING || ss.state == OTXS_STOPPING) {
        otx_session_text(why, size, "a local game is already running", "своя игра уже запущена");
        return false;
    }
    if (OTX_InvalidParams(first, sizeof(first))) {
        Q_snprintf(why, size, ru ? "исправьте настройку: %s" : "fix this setting first: %s", first);
        return false;
    }
    param = OTX_ParamIndex(OJ_GetStr(ls, "start_map_param", ""));
    Q_strlcpy(map, param >= 0 ? OTX_ParamValue(param) : "", sizeof(map));
    map_index = OTX_MapIndex(map);
    if (map_index < 0) {
        Q_snprintf(why, size, ru ? "карта %s не поддерживается установленной версией ботов" :
                   "map %s is not supported by the installed bots", map);
        return false;
    }
    if (!OTX_MapEnsureClient(map_index, why, size))
        return false;
    param = OTX_ParamIndex(OJ_GetStr(mc, "param", ""));
    maxclients = (param >= 0 ? atoi(OTX_ParamValue(param)) : 0) + OJ_GetInt(mc, "plus", 2);
    maxclients = Q_clip(maxclients, OJ_GetInt(mc, "min", 4), OJ_GetInt(mc, "max", 32));
#ifdef _WIN32
    char sessions[MAX_OSPATH];
    if (!session_random_id(ss.id, sizeof(ss.id)) || !(ss.port = session_free_port())) {
        otx_session_text(why, size, "no free local port or randomness", "нет свободного локального порта");
        return false;
    }
    if (!OTX_RootPath(sessions, sizeof(sessions), "sessions"))
        return false;
    CreateDirectoryA(otx.root, NULL);
    CreateDirectoryA(sessions, NULL);
    Q_snprintf(ss.home, sizeof(ss.home), "%s/%s", sessions, ss.id);
    CreateDirectoryA(ss.home, NULL);
    Q_snprintf(snapshot, sizeof(snapshot), "%s/%s", ss.home, OJ_GetStr(OJ_Get(otx.manifest, "runtime"), "game", ""));
    CreateDirectoryA(snapshot, NULL);
    Q_strlcat(snapshot, "/otx_session.json", sizeof(snapshot));
    if (!OTX_PrepareSessionMaps(ss.home, map_index, why, size) ||
        !OTX_WriteSnapshot(snapshot, ss.id, why, size))
        return false;
    if (!session_launch(map, maxclients, snapshot, why, size)) {
        session_close_handles();
        return false;
    }
    Q_strlcpy(ss.package, otx.package_id, sizeof(ss.package));
    ss.state = OTXS_STARTING;
    ss.started = Sys_Milliseconds();
    ss.step = 0;
    ss.verified = false;
    ss.connect_sent = false;
    ss.desired_dirty = false;
    ss.apply_now = ss.apply_inflight = ss.apply_sent_now = false;
    ss.reason[0] = 0;
    OJ_Free(ss.status);
    OJ_Free(ss.base);
    ss.status = ss.base = NULL;
    session_trim_old();
    Com_Printf("OpenTDM-X local game: starting %s on 127.0.0.1:%d (%s)\n", map, ss.port, otx.version);
    UI_OTXInvalidate();
    return true;
#else
    otx_session_text(why, size, "local games need Windows", "своя игра доступна только в Windows");
    return false;
#endif
}

void OTX_SessionStop(void)
{
#ifdef _WIN32
    if (ss.state == OTXS_NONE || ss.state == OTXS_FAILED)
        return;
    if (OTX_SessionOwnsAddress(cls.servername) && cls.state > ca_disconnected)
        CL_Disconnect(ERR_DISCONNECT);
    if (ss.connected && ss.req != REQ_QUEUED)
        session_send("session_action", "{\"action\":\"stop\"}");
    ss.state = OTXS_STOPPING;
    ss.started = Sys_Milliseconds();
    UI_OTXInvalidate();
#endif
}

bool OTX_SessionRunning(void)
{
    return ss.state == OTXS_STARTING || ss.state == OTXS_RUNNING;
}

bool OTX_SessionOwnedProcessRunning(void)
{
#ifdef _WIN32
    return ss.process && WaitForSingleObject(ss.process, 0) == WAIT_TIMEOUT;
#else
    return false;
#endif
}

otx_session_state_t OTX_SessionState(void)
{
    return ss.state;
}

bool OTX_SessionOwnsAddress(const char *address)
{
    char mine[32];
    if (!ss.port)
        return false;
    Q_snprintf(mine, sizeof(mine), "127.0.0.1:%d", ss.port);
    return !strcmp(address, mine);
}

void OTX_SessionReturn(void)
{
    char addr[32];
    if (ss.state != OTXS_RUNNING)
        return;
    if (OTX_SessionOwnsAddress(cls.servername) && cls.state == ca_active) {
        UI_ForceMenuOff();
        return;
    }
    Q_snprintf(addr, sizeof(addr), "127.0.0.1:%d", ss.port);
    Cbuf_AddText(&cmd_buffer, va("forcemenuoff; connect %s\n", addr));
}

static int session_bot_count(void)
{
    return OJ_Len(OJ_Get(OJ_Get(ss.status, "result"), "bots"));
}

void OTX_SessionStatusText(char *out, size_t size)
{
    bool ru = OTX_RussianUI();
    switch (ss.state) {
    case OTXS_NONE:
        otx_session_text(out, size, "not running", "не запущена");
        break;
    case OTXS_STARTING:
        otx_session_text(out, size, "starting...", "запускается...");
        break;
    case OTXS_STOPPING:
        otx_session_text(out, size, "stopping...", "останавливается...");
        break;
    case OTXS_FAILED:
        Q_snprintf(out, size, ru ? "не удалась: %s" : "failed: %s", ss.reason);
        break;
    case OTXS_RUNNING: {
        const char *phase = OJ_GetStr(OJ_Get(ss.status, "result"), "phase", "");
        static const char *const ph[][3] = {
            { "warmup", "warmup", "разминка" }, { "countdown", "countdown", "отсчёт" },
            { "playing", "match", "матч" }, { "overtime", "overtime", "овертайм" },
            { "sudden_death", "sudden death", "до первого фрага" }, { "timeout", "timeout", "пауза" },
            { "scoreboard", "results", "итоги" },
        };
        const char *shown = phase;
        for (int k = 0; k < q_countof(ph); k++)
            if (!strcmp(ph[k][0], phase))
                shown = ph[k][ru ? 2 : 1];
        Q_snprintf(out, size, ru ? "%s, %s, ботов: %d" : "%s, %s, %d bots",
                   OJ_GetStr(OJ_Get(ss.status, "result"), "map", "?"), shown, session_bot_count());
        break;
    }
    }
}

// Ids the server holds for the next warmup, comma separated.
void OTX_SessionPendingIds(char *out, size_t size)
{
    const oj_node_t *ids = OJ_Get(OJ_Get(OJ_Get(ss.status, "result"), "pending"), "ids");
    *out = 0;
    for (int k = 0; ss.state == OTXS_RUNNING && k < OJ_Len(ids); k++)
        Q_strlcat(out, va("%s%s", k ? ", " : "", OJ_Str(OJ_At(ids, k), "")), size);
}

// Phase of the owned local game ("none" without one), for scripts.
const char *OTX_SessionPhase(void)
{
    return ss.state == OTXS_RUNNING ? OJ_GetStr(OJ_Get(ss.status, "result"), "phase", "starting") :
           ss.state == OTXS_STARTING ? "starting" : "none";
}

bool OTX_SessionPending(void)
{
    return ss.state == OTXS_RUNNING && OJ_GetInt(OJ_Get(OJ_Get(ss.status, "result"), "pending"), "count", 0) > 0;
}

void OTX_SessionPendingText(char *out, size_t size)
{
    int n = OJ_GetInt(OJ_Get(OJ_Get(ss.status, "result"), "pending"), "count", 0);
    Q_snprintf(out, size, OTX_RussianUI() ? "изменений до следующей разминки: %d" : "%d changes wait for the next warmup", n);
}

void OTX_SessionDesiredChanged(void)
{
    if (ss.state == OTXS_RUNNING) {
        ss.desired_dirty = true;
        ss.desired_dirty_at = Sys_Milliseconds();
    }
}

void OTX_SessionApplyNow(void)
{
    if (ss.state == OTXS_RUNNING) {
        ss.apply_now = true;
        ss.desired_dirty = true;
        ss.desired_dirty_at = 0;
    }
}

#ifdef _WIN32
// Desired values differing from the acknowledged server base.
static char *session_changes(int *count)
{
    oj_writer_t w = { 0 };
    char rotation[OTX_VALUE_MAX];
    const oj_node_t *values = OJ_Get(OJ_Get(ss.base, "result"), "values");
    *count = 0;
    OJW_Open(&w, '{');
    for (int i = 0; i < otx.num_params; i++) {
        const char *base;
        if (!otx.params[i].server_cvar)
            continue;
        base = OJ_GetStr(values, otx.params[i].id, NULL);
        const char *value = OTX_SessionParamValue(i, rotation);
        if (base && !strcmp(base, value))
            continue;
        OJW_KeyStr(&w, otx.params[i].id, value);
        (*count)++;
    }
    OJW_Close(&w, '}');
    if (w.bad) {
        OJW_Free(&w);
        return NULL;
    }
    return w.buf;
}

// The complete desired difference with the generation of the base it was
// taken against, also when it is empty: it replaces whatever the server
// still holds pending, and a server whose values moved since refuses it.
static char *session_apply_args(void)
{
    int count;
    char *values = session_changes(&count), *args = NULL;
    if (values && (args = malloc(strlen(values) + 80)))
        sprintf(args, "{\"when\":\"%s\",\"base_generation\":%d,\"values\":%s}", ss.apply_now ? "now" : "safe",
                OJ_GetInt(OJ_Get(ss.base, "result"), "settings_generation", -1), values);
    free(values);
    return args;
}

// After an apply: a stale base (status "stale") or a failed request (NULL)
// keeps the desire dirty, so the latest desired values go again against a
// fresh base, still "now" if they were; the base is read again in any case.
static void session_apply_done(const char *status)
{
    if (!status || !strcmp(status, "stale")) {
        ss.desired_dirty = true;
        ss.desired_dirty_at = 0;
        ss.apply_now |= ss.apply_sent_now;
    }
    ss.apply_inflight = ss.apply_sent_now = false;
    ss.last_poll = 0;
    OJ_Free(ss.base);
    ss.base = NULL;
}

static void session_handshake(const char *op, oj_node_t *root)
{
    const oj_node_t *res = OJ_Get(root, "result");
    char path[MAX_OSPATH], err[128];
    if (!strcmp(op, "capabilities")) {
        const oj_node_t *ipc = OJ_Get(res, "ipc");
        if (atoi(OJ_Str(OJ_At(ipc, 0), "99")) > OTX_HOST_IPC || atoi(OJ_Str(OJ_At(ipc, 1), "0")) < OTX_HOST_IPC) {
            session_fail("incompatible bot server protocol");
            return;
        }
        ss.step = 1;
        session_send("get_status", NULL);
    } else if (!strcmp(op, "get_status")) {
        OJ_Free(ss.status);
        ss.status = NULL;
        if (strcmp(OJ_GetStr(OJ_Get(res, "snapshot"), "status", ""), "applied")) {
            session_fail(va("the bot server refused the settings (%s)", OJ_GetStr(OJ_Get(res, "snapshot"), "status", "?")));
            return;
        }
        ss.step = 2;
        session_send("get_settings", NULL);
    } else if (!strcmp(op, "get_settings")) {
        // read-back must equal the snapshot that was written
        oj_node_t *snap;
        const oj_node_t *got = OJ_Get(res, "values"), *want;
        Q_snprintf(path, sizeof(path), "%s/%s/otx_session.json", ss.home,
                   OJ_GetStr(OJ_Get(otx.manifest, "runtime"), "game", ""));
        snap = OJ_LoadFile(path, 4 << 20, err, sizeof(err));
        want = OJ_Get(snap, "values");
        for (int k = 0; k < OJ_Len(want); k++) {
            const oj_node_t *v = OJ_At(want, k);
            if (strcmp(OJ_GetStr(got, v->key, ""), OJ_Str(v, ""))) {
                session_fail(va("setting %s did not reach the bot server", v->key));
                OJ_Free(snap);
                return;
            }
        }
        OJ_Free(snap);
        ss.step = 3;
    }
}
#endif

void OTX_SessionFrame(void)
{
#ifdef _WIN32
    char op[32];
    bool failed = false;
    oj_node_t *root;
    unsigned now = Sys_Milliseconds();

    if (pending_result.package[0] && (int)(now - pending_result.retry_at) >= 0) {
        if (OTX_UpdateHandshakeResult(pending_result.package, pending_result.ok, pending_result.reason))
            pending_result.package[0] = 0;
        pending_result.retry_at = now + 2000;
    }

    if (ss.state == OTXS_NONE || ss.state == OTXS_FAILED)
        return;
    if (ss.process && WaitForSingleObject(ss.process, 0) == WAIT_OBJECT_0) {
        bool expected = ss.state == OTXS_STOPPING;
        DWORD code = 0;
        GetExitCodeProcess(ss.process, &code);
        session_close_handles();
        if (expected) {
            ss.state = OTXS_NONE;
            Com_Printf("OpenTDM-X local game stopped.\n");
        } else {
            Q_snprintf(ss.reason, sizeof(ss.reason), "the bot server exited (code %lu)", code);
            ss.state = OTXS_FAILED;
            if (!ss.verified)
                session_report(false);
            Com_Printf("OpenTDM-X local game: %s\n", ss.reason);
        }
        UI_OTXInvalidate();
        return;
    }
    root = session_take(op, sizeof(op), &failed);
    if (failed && ss.apply_inflight && !strcmp(op, "apply_settings"))
        session_apply_done(NULL);
    if (failed && ss.state == OTXS_STARTING) {
        session_fail(ss.reason[0] ? ss.reason : "the bot server stopped answering");
        return;
    }
    switch (ss.state) {
    case OTXS_STARTING:
        if (root) {
            session_handshake(op, root);
            if (ss.step == 3 && ss.state == OTXS_STARTING) {
                ss.state = OTXS_RUNNING;
                ss.verified = true;
                session_report(true);
                ss.last_poll = 0;
                Cbuf_AddText(&cmd_buffer, va("forcemenuoff; connect 127.0.0.1:%d\n", ss.port));
                ss.connect_sent = true;
                UI_OTXInvalidate();
            }
        } else if (ss.connected && ss.step == 0 && ss.req == REQ_IDLE) {
            session_send("capabilities", NULL);
        } else if (now - ss.started > OTX_READY_TIMEOUT) {
            session_fail("the bot server did not become ready in time");
        }
        break;
    case OTXS_RUNNING:
        if (!root && ss.req == REQ_QUEUED && now - ss.request_at >= 30000) {
            session_fail("the bot server did not answer the request within 30 seconds");
            return;
        }
        if (root) {
            const oj_node_t *res = OJ_Get(root, "result");
            if (!strcmp(op, "get_status")) {
                // an effective value changed on the server (e.g. the pending
                // set applied at warmup): the base must be read again
                if (ss.base && OJ_GetInt(res, "settings_generation", -1) !=
                               OJ_GetInt(OJ_Get(ss.base, "result"), "settings_generation", -2)) {
                    OJ_Free(ss.base);
                    ss.base = NULL;
                }
                OJ_Free(ss.status);
                ss.status = root;
                root = NULL;
                UI_OTXInvalidate();
            } else if (!strcmp(op, "get_settings")) {
                OJ_Free(ss.base);
                ss.base = root;
                root = NULL;
            } else if (!strcmp(op, "apply_settings")) {
                const char *st = OJ_GetStr(res, "status", "");
                if (!strcmp(st, "rejected"))
                    Com_Printf("OpenTDM-X: the bot server rejected the changed settings (%s).\n",
                               OJ_GetStr(OJ_At(OJ_Get(res, "rejected"), 0), "id", "?"));
                session_apply_done(st);   // refresh status and base next
            }
        } else if (ss.req == REQ_IDLE) {
            if (!ss.base) {
                session_send("get_settings", NULL);
            } else if (ss.desired_dirty && now - ss.desired_dirty_at > OTX_APPLY_DELAY_MS) {
                char *args = session_apply_args();
                ss.desired_dirty = false;
                ss.apply_sent_now = ss.apply_now;
                ss.apply_now = false;
                ss.apply_inflight = args && session_send("apply_settings", args);
                if (!ss.apply_inflight) {
                    // nothing went out: keep the desire for the next try
                    session_apply_done(NULL);
                    ss.desired_dirty_at = now;
                }
                free(args);
            } else if (now - ss.last_poll > OTX_POLL_MS) {
                ss.last_poll = now;
                session_send("get_status", NULL);
            }
        }
        break;
    case OTXS_STOPPING:
        if (now - ss.started > 8000) {
            // the module did not stop itself: end only our own process tree
            if (ss.job)
                TerminateJobObject(ss.job, 0);
            else if (ss.process)
                TerminateProcess(ss.process, 0);
        }
        break;
    default:
        break;
    }
    OJ_Free(root);
#endif
}

void OTX_SessionInit(void)
{
    memset(&ss, 0, sizeof(ss));
#ifdef _WIN32
    InitializeCriticalSection(&ss.lock);
#endif
}

void OTX_SessionShutdown(void)
{
#ifdef _WIN32
    if (ss.process && ss.connected && ss.req != REQ_QUEUED) {
        session_send("session_action", "{\"action\":\"stop\"}");
        WaitForSingleObject(ss.process, 3000);
    }
    session_close_handles();
    if (ss.wake)
        CloseHandle(ss.wake);
    DeleteCriticalSection(&ss.lock);
#endif
    OJ_Free(ss.status);
    OJ_Free(ss.base);
    memset(&ss, 0, sizeof(ss));
}
