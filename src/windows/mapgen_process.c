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

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
*/

/*
 * MAPGEN-1 - Windows worker process host.
 *
 * Pure Win32 plus the frame codec. It deliberately pulls in nothing from the
 * engine: the same object links into the client, into a test driver, and into
 * anything else that needs to own a worker, and a dependency on client state
 * would make the lifecycle untestable outside a running game.
 *
 * Contract section 24.
 */

#include "common/mapgen_process.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

struct mapgen_process_s {
    HANDLE process;
    HANDLE thread;
    HANDLE job;
    HANDLE write_pipe;      /* controller -> worker */
    HANDLE read_pipe;       /* worker -> controller */
    DWORD  pid;

    mapgen_ipc_stream_t recv;
    uint32_t send_sequence;
    uint8_t  job_uuid[MAPGEN_IPC_UUID_BYTES];

    bool protocol_failed;
    bool closed;
};

/* ------------------------------------------------------------------------ */

static bool write_all(HANDLE pipe, const uint8_t *bytes, size_t count)
{
    size_t done = 0;
    while (done < count) {
        DWORD wrote = 0;
        if (!WriteFile(pipe, bytes + done, (DWORD)(count - done), &wrote, NULL))
            return false;
        if (wrote == 0)
            return false;
        done += wrote;
    }
    return true;
}

/*
 * Read exactly `count` bytes, or fail.
 *
 * A pipe read is only allowed to be short in the sense of "fewer bytes this
 * time"; a partial FRAME is never handed upward. Deadline is absolute so a
 * dribbling peer cannot extend it indefinitely one byte at a time.
 */
static mapgen_process_result_t read_exact(mapgen_process_t *host,
                                          uint8_t *out, size_t count,
                                          ULONGLONG deadline_ms)
{
    size_t done = 0;
    while (done < count) {
        DWORD available = 0;
        if (!PeekNamedPipe(host->read_pipe, NULL, 0, NULL, &available, NULL)) {
            return MAPGEN_PROC_ERR_CHILD_GONE;
        }
        if (available == 0) {
            if (GetTickCount64() >= deadline_ms)
                return MAPGEN_PROC_ERR_TIMEOUT;
            if (WaitForSingleObject(host->process, 0) == WAIT_OBJECT_0) {
                /* The child exited. Anything it already wrote is still in the
                   pipe, so only report it gone once the pipe is drained. */
                if (!PeekNamedPipe(host->read_pipe, NULL, 0, NULL, &available, NULL) || available == 0)
                    return MAPGEN_PROC_ERR_CHILD_GONE;
            } else {
                Sleep(1);
                continue;
            }
        }
        DWORD want = (DWORD)(count - done);
        if (available && available < want)
            want = available;
        DWORD got = 0;
        if (!ReadFile(host->read_pipe, out + done, want, &got, NULL) || got == 0)
            return MAPGEN_PROC_ERR_CHILD_GONE;
        done += got;
    }
    return MAPGEN_PROC_OK;
}

/* ------------------------------------------------------------------------ */

static void close_handle(HANDLE *h)
{
    if (*h && *h != INVALID_HANDLE_VALUE) {
        CloseHandle(*h);
        *h = NULL;
    }
}

static void destroy(mapgen_process_t *host)
{
    if (!host)
        return;
    /* Closing the job handle kills everything inside it, because the job was
       created with KILL_ON_JOB_CLOSE. That is the whole point: teardown does
       not depend on the child cooperating. */
    close_handle(&host->write_pipe);
    close_handle(&host->read_pipe);
    close_handle(&host->job);
    close_handle(&host->thread);
    close_handle(&host->process);
    free(host);
}

/* ------------------------------------------------------------------------ */

mapgen_process_result_t MapGenProcess_Launch(const mapgen_process_desc_t *desc,
                                             mapgen_process_t **out)
{
    if (!desc || !out || !desc->exe_path || !desc->work_dir || !desc->token)
        return MAPGEN_PROC_ERR_ARGUMENT;
    *out = NULL;

    DWORD attr = GetFileAttributesA(desc->exe_path);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
        return MAPGEN_PROC_ERR_EXE_MISSING;

    mapgen_process_t *host = calloc(1, sizeof(*host));
    if (!host)
        return MAPGEN_PROC_ERR_LAUNCH;
    MapGenIpc_StreamInit(&host->recv);

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE child_stdin = NULL, parent_write = NULL;
    HANDLE child_stdout = NULL, parent_read = NULL;

    if (!CreatePipe(&child_stdin, &parent_write, &sa, 0) ||
        !CreatePipe(&parent_read, &child_stdout, &sa, 0)) {
        close_handle(&child_stdin);
        close_handle(&parent_write);
        close_handle(&parent_read);
        close_handle(&child_stdout);
        free(host);
        return MAPGEN_PROC_ERR_PIPE;
    }

    /* Only the child's ends are inheritable. A handle the child does not need
       is a handle it must not have (contract section 24). */
    SetHandleInformation(parent_write, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(parent_read, HANDLE_FLAG_INHERIT, 0);

    host->job = CreateJobObjectW(NULL, NULL);
    if (!host->job) {
        close_handle(&child_stdin);
        close_handle(&child_stdout);
        close_handle(&parent_write);
        close_handle(&parent_read);
        free(host);
        return MAPGEN_PROC_ERR_JOB_OBJECT;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
    memset(&limits, 0, sizeof(limits));
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(host->job, JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits))) {
        close_handle(&child_stdin);
        close_handle(&child_stdout);
        close_handle(&parent_write);
        close_handle(&parent_read);
        close_handle(&host->job);
        free(host);
        return MAPGEN_PROC_ERR_JOB_OBJECT;
    }

    /*
     * Restricted handle inheritance, and it is load-bearing rather than
     * decorative.
     *
     * CreateProcess with bInheritHandles=TRUE and no explicit list hands the
     * child EVERY inheritable handle this process owns - including our own
     * stdout when we are ourselves a child of a test harness. A worker that
     * outlives us then keeps that pipe open, the harness never sees EOF, and
     * it hangs forever waiting for output from a process that already exited.
     * That is not a hypothetical: the first controlled-RED run of this
     * subsystem hung exactly there, and the surviving process was a worker
     * whose launch had been REFUSED.
     *
     * PROC_THREAD_ATTRIBUTE_HANDLE_LIST names the only two handles the child
     * may have. Contract section 24 asks for restricted inheritance; this is
     * what restricted has to mean.
     */
    HANDLE inherit_list[2] = { child_stdin, child_stdout };
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs =
        (LPPROC_THREAD_ATTRIBUTE_LIST)calloc(1, attr_size);
    if (!attrs ||
        !InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherit_list, sizeof(inherit_list), NULL, NULL)) {
        if (attrs)
            free(attrs);
        close_handle(&child_stdin);
        close_handle(&child_stdout);
        close_handle(&parent_write);
        close_handle(&parent_read);
        close_handle(&host->job);
        free(host);
        return MAPGEN_PROC_ERR_LAUNCH;
    }

    STARTUPINFOEXA si;
    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = child_stdin;
    si.StartupInfo.hStdOutput = child_stdout;
    /* Not the parent's stderr: that handle is not in the inherit list, and a
       child holding it would keep a harness pipe open after it exits. */
    si.StartupInfo.hStdError = child_stdout;
    si.lpAttributeList = attrs;

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    /* The command line is the executable path and nothing else. No shell, no
       argument assembled from user input. */
    char cmdline[MAX_PATH * 2];
    if (snprintf(cmdline, sizeof(cmdline), "\"%s\"", desc->exe_path) >= (int)sizeof(cmdline)) {
        DeleteProcThreadAttributeList(attrs);
        free(attrs);
        close_handle(&child_stdin);
        close_handle(&child_stdout);
        close_handle(&parent_write);
        close_handle(&parent_read);
        close_handle(&host->job);
        free(host);
        return MAPGEN_PROC_ERR_ARGUMENT;
    }

    BOOL ok = CreateProcessA(desc->exe_path, cmdline, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                             NULL, desc->work_dir, &si.StartupInfo, &pi);

    DeleteProcThreadAttributeList(attrs);
    free(attrs);

    /* The child's ends belong to the child now. */
    close_handle(&child_stdin);
    close_handle(&child_stdout);

    if (!ok) {
        close_handle(&parent_write);
        close_handle(&parent_read);
        close_handle(&host->job);
        free(host);
        return MAPGEN_PROC_ERR_LAUNCH;
    }

    host->process = pi.hProcess;
    host->thread = pi.hThread;
    host->pid = pi.dwProcessId;
    host->write_pipe = parent_write;
    host->read_pipe = parent_read;

    /* Assign BEFORE resuming: a child that runs even briefly outside the job
       could spawn a grandchild that outlives us. */
    if (!AssignProcessToJobObject(host->job, host->process)) {
        TerminateProcess(host->process, 1);
        ResumeThread(host->thread);
        destroy(host);
        return MAPGEN_PROC_ERR_JOB_OBJECT;
    }
    ResumeThread(host->thread);

    /* The capability token goes over the pipe, not the command line: a command
       line is readable by any local process, and then the token would prove
       nothing. The connection's job uuid follows it, so BOTH ends stamp a uuid
       the HOST chose from frame zero - including HELLO. Binding the receive
       stream to a value we chose, rather than to whatever the child first
       sent, is what makes the identity check mean something. */
    if (!write_all(host->write_pipe, desc->token, MAPGEN_IPC_TOKEN_BYTES)) {
        destroy(host);
        return MAPGEN_PROC_ERR_WRITE;
    }
    memcpy(host->job_uuid, desc->job_uuid, MAPGEN_IPC_UUID_BYTES);
    if (!write_all(host->write_pipe, host->job_uuid, MAPGEN_IPC_UUID_BYTES)) {
        destroy(host);
        return MAPGEN_PROC_ERR_WRITE;
    }

    /* Handshake. Nothing else may be sent until the child has proven it is
       ours. */
    ULONGLONG deadline = GetTickCount64() + (desc->handshake_timeout_ms ? desc->handshake_timeout_ms : 5000);
    uint8_t raw[MAPGEN_IPC_HEADER_BYTES];
    mapgen_process_result_t r = read_exact(host, raw, sizeof(raw), deadline);
    if (r != MAPGEN_PROC_OK) {
        destroy(host);
        return r == MAPGEN_PROC_ERR_TIMEOUT ? MAPGEN_PROC_ERR_TIMEOUT : MAPGEN_PROC_ERR_HANDSHAKE;
    }

    mapgen_ipc_header_t header;
    if (MapGenIpc_DecodeHeader(raw, sizeof(raw), &header) != MAPGEN_IPC_DECODE_OK) {
        destroy(host);
        return MAPGEN_PROC_ERR_HANDSHAKE;
    }
    if (header.type != MAPGEN_IPC_HELLO || !MapGenIpc_StreamAccept(&host->recv, &header)) {
        destroy(host);
        return MAPGEN_PROC_ERR_HANDSHAKE;
    }

    uint8_t hello[MAPGEN_IPC_TOKEN_BYTES + MAPGEN_PROCESS_BUILD_ID_BYTES];
    if (header.payload_len != sizeof(hello)) {
        destroy(host);
        return MAPGEN_PROC_ERR_HANDSHAKE;
    }
    r = read_exact(host, hello, sizeof(hello), deadline);
    if (r != MAPGEN_PROC_OK) {
        destroy(host);
        return MAPGEN_PROC_ERR_HANDSHAKE;
    }

    /* Constant-time-ish comparison is not the point here - the token never
       leaves this machine - but an exact one is. */
    if (memcmp(hello, desc->token, MAPGEN_IPC_TOKEN_BYTES) != 0) {
        destroy(host);
        return MAPGEN_PROC_ERR_HANDSHAKE;
    }
    if (memcmp(hello + MAPGEN_IPC_TOKEN_BYTES, desc->expected_build_id,
               MAPGEN_PROCESS_BUILD_ID_BYTES) != 0) {
        destroy(host);
        return MAPGEN_PROC_ERR_HANDSHAKE;
    }

    /* HELLO must carry the uuid we handed the child, not one of its own. */
    if (memcmp(header.job_uuid, host->job_uuid, MAPGEN_IPC_UUID_BYTES) != 0) {
        destroy(host);
        return MAPGEN_PROC_ERR_HANDSHAKE;
    }

    *out = host;
    return MAPGEN_PROC_OK;
}

mapgen_process_result_t MapGenProcess_Send(mapgen_process_t *host,
                                           uint16_t type,
                                           const uint8_t *payload,
                                           uint32_t payload_len)
{
    if (!host || host->closed)
        return MAPGEN_PROC_ERR_ARGUMENT;
    if (payload_len && !payload)
        return MAPGEN_PROC_ERR_ARGUMENT;
    if (payload_len > MAPGEN_IPC_MAX_PAYLOAD)
        return MAPGEN_PROC_ERR_PAYLOAD_TOO_LARGE;
    if (!MapGenIpc_IsControllerToWorker(type))
        return MAPGEN_PROC_ERR_ARGUMENT;

    mapgen_ipc_header_t header;
    memset(&header, 0, sizeof(header));
    header.type = type;
    header.payload_len = payload_len;
    header.sequence = host->send_sequence;
    memcpy(header.job_uuid, host->job_uuid, MAPGEN_IPC_UUID_BYTES);

    uint8_t raw[MAPGEN_IPC_HEADER_BYTES];
    if (!MapGenIpc_EncodeHeader(raw, sizeof(raw), &header))
        return MAPGEN_PROC_ERR_ARGUMENT;
    if (!write_all(host->write_pipe, raw, sizeof(raw)))
        return MAPGEN_PROC_ERR_WRITE;
    if (payload_len && !write_all(host->write_pipe, payload, payload_len))
        return MAPGEN_PROC_ERR_WRITE;

    host->send_sequence++;
    return MAPGEN_PROC_OK;
}

mapgen_process_result_t MapGenProcess_Receive(mapgen_process_t *host,
                                              uint32_t wait_ms,
                                              mapgen_ipc_header_t *header,
                                              uint8_t *payload,
                                              uint32_t payload_capacity,
                                              uint32_t *payload_len)
{
    if (!host || host->closed || !header)
        return MAPGEN_PROC_ERR_ARGUMENT;
    /* A conversation that has already violated the protocol stays dead. */
    if (host->protocol_failed)
        return MAPGEN_PROC_ERR_PROTOCOL;

    ULONGLONG deadline = GetTickCount64() + wait_ms;

    uint8_t raw[MAPGEN_IPC_HEADER_BYTES];
    mapgen_process_result_t r = read_exact(host, raw, sizeof(raw), deadline);
    if (r != MAPGEN_PROC_OK)
        return r;

    if (MapGenIpc_DecodeHeader(raw, sizeof(raw), header) != MAPGEN_IPC_DECODE_OK) {
        host->protocol_failed = true;
        return MAPGEN_PROC_ERR_PROTOCOL;
    }
    if (!MapGenIpc_IsWorkerToController(header->type)) {
        host->protocol_failed = true;
        return MAPGEN_PROC_ERR_PROTOCOL;
    }
    if (!MapGenIpc_StreamAccept(&host->recv, header)) {
        host->protocol_failed = true;
        return MAPGEN_PROC_ERR_PROTOCOL;
    }

    if (payload_len)
        *payload_len = header->payload_len;

    if (header->payload_len == 0)
        return MAPGEN_PROC_OK;

    /* The length was bounded by the decoder before we got here; this bounds it
       again against the caller's actual buffer. */
    if (!payload || header->payload_len > payload_capacity) {
        host->protocol_failed = true;
        return MAPGEN_PROC_ERR_PAYLOAD_TOO_LARGE;
    }

    /* Give the payload its own slice of the deadline, so a header that arrived
       just in time cannot make the payload wait forever. */
    r = read_exact(host, payload, header->payload_len,
                   GetTickCount64() + (wait_ms ? wait_ms : 1000));
    if (r != MAPGEN_PROC_OK) {
        host->protocol_failed = true;
        return r;
    }
    return MAPGEN_PROC_OK;
}

mapgen_process_result_t MapGenProcess_RequestCancel(mapgen_process_t *host)
{
    if (!host || host->closed)
        return MAPGEN_PROC_ERR_ARGUMENT;
    if (!MapGenProcess_IsAlive(host))
        return MAPGEN_PROC_OK;
    return MapGenProcess_Send(host, MAPGEN_IPC_CANCEL, NULL, 0);
}

bool MapGenProcess_IsAlive(mapgen_process_t *host)
{
    if (!host || host->closed || !host->process)
        return false;
    return WaitForSingleObject(host->process, 0) == WAIT_TIMEOUT;
}

uint32_t MapGenProcess_Pid(const mapgen_process_t *host)
{
    return host ? (uint32_t)host->pid : 0;
}

bool MapGenProcess_WaitExit(mapgen_process_t *host, uint32_t wait_ms, int32_t *exit_code)
{
    if (!host || host->closed || !host->process)
        return false;
    if (WaitForSingleObject(host->process, wait_ms) != WAIT_OBJECT_0)
        return false;
    DWORD code = 0;
    if (GetExitCodeProcess(host->process, &code) && exit_code)
        *exit_code = (int32_t)code;
    return true;
}

void MapGenProcess_Close(mapgen_process_t *host)
{
    if (!host || host->closed)
        return;
    host->closed = true;

    /* Ask nicely, briefly, then stop asking. Cancellation and engine exit are
       not allowed to depend on the child's cooperation. */
    if (host->process && WaitForSingleObject(host->process, 0) == WAIT_TIMEOUT) {
        mapgen_ipc_header_t header;
        memset(&header, 0, sizeof(header));
        header.type = MAPGEN_IPC_SHUTDOWN;
        header.sequence = host->send_sequence;
        memcpy(header.job_uuid, host->job_uuid, MAPGEN_IPC_UUID_BYTES);
        uint8_t raw[MAPGEN_IPC_HEADER_BYTES];
        if (MapGenIpc_EncodeHeader(raw, sizeof(raw), &header))
            write_all(host->write_pipe, raw, sizeof(raw));
        WaitForSingleObject(host->process, 250);
        if (WaitForSingleObject(host->process, 0) == WAIT_TIMEOUT)
            TerminateJobObject(host->job, 1);
    }
    destroy(host);
}

#else  /* !_WIN32 */

/*
 * MAPGEN ships on Windows. The non-Windows build exists so the pure parts of
 * the feature stay compilable elsewhere; a host here refuses rather than
 * pretending to work.
 */
struct mapgen_process_s { int unused; };

mapgen_process_result_t MapGenProcess_Launch(const mapgen_process_desc_t *desc,
                                             mapgen_process_t **out)
{
    (void)desc;
    if (out)
        *out = NULL;
    return MAPGEN_PROC_ERR_LAUNCH;
}

mapgen_process_result_t MapGenProcess_Send(mapgen_process_t *host, uint16_t type,
                                           const uint8_t *payload, uint32_t payload_len)
{
    (void)host; (void)type; (void)payload; (void)payload_len;
    return MAPGEN_PROC_ERR_ARGUMENT;
}

mapgen_process_result_t MapGenProcess_Receive(mapgen_process_t *host, uint32_t wait_ms,
                                              mapgen_ipc_header_t *header, uint8_t *payload,
                                              uint32_t payload_capacity, uint32_t *payload_len)
{
    (void)host; (void)wait_ms; (void)header; (void)payload;
    (void)payload_capacity; (void)payload_len;
    return MAPGEN_PROC_ERR_ARGUMENT;
}

mapgen_process_result_t MapGenProcess_RequestCancel(mapgen_process_t *host)
{
    (void)host;
    return MAPGEN_PROC_ERR_ARGUMENT;
}

bool MapGenProcess_IsAlive(mapgen_process_t *host) { (void)host; return false; }
uint32_t MapGenProcess_Pid(const mapgen_process_t *host) { (void)host; return 0; }

bool MapGenProcess_WaitExit(mapgen_process_t *host, uint32_t wait_ms, int32_t *exit_code)
{
    (void)host; (void)wait_ms; (void)exit_code;
    return false;
}

void MapGenProcess_Close(mapgen_process_t *host) { (void)host; }

#endif /* _WIN32 */

const char *MapGenProcess_ResultName(mapgen_process_result_t result)
{
    switch (result) {
    case MAPGEN_PROC_OK:                    return "OK";
    case MAPGEN_PROC_ERR_ARGUMENT:          return "ARGUMENT";
    case MAPGEN_PROC_ERR_EXE_MISSING:       return "EXE_MISSING";
    case MAPGEN_PROC_ERR_LAUNCH:            return "LAUNCH";
    case MAPGEN_PROC_ERR_PIPE:              return "PIPE";
    case MAPGEN_PROC_ERR_JOB_OBJECT:        return "JOB_OBJECT";
    case MAPGEN_PROC_ERR_HANDSHAKE:         return "HANDSHAKE";
    case MAPGEN_PROC_ERR_TIMEOUT:           return "TIMEOUT";
    case MAPGEN_PROC_ERR_PROTOCOL:          return "PROTOCOL";
    case MAPGEN_PROC_ERR_CHILD_GONE:        return "CHILD_GONE";
    case MAPGEN_PROC_ERR_WRITE:             return "WRITE";
    case MAPGEN_PROC_ERR_PAYLOAD_TOO_LARGE: return "PAYLOAD_TOO_LARGE";
    default:                                return "UNKNOWN";
    }
}
