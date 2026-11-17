/*
Q2PRO-X 1.6 Final HF1 - optional 32-bit audio helper (client side).

Used ONLY for al_provider 3.  The QAL function pointers are bound to the typed
stubs below; no stub waits on the helper during a game frame:

  * object names are allocated here (index | generation << 20), so alGen* and
    alSourceUnqueueBuffers return immediately;
  * every write is one fixed-width record in the shared ring, applied by the
    helper in order (nothing is dropped; a full ring fails the bridge);
  * state queries are answered from the helper's mirror when it has applied
    everything this client issued for that source, otherwise from the
    client's own prediction (exact for every commanded transition);
  * alGetError is exact (waits, bounded) only during backend init and sound
    registration; in game frames it returns locally detected errors, while
    helper-side errors are recorded and applied to state (dead buffer ->
    source reports stopped; failed queue entry -> reported processed);
  * the music stream gain has its own atomic slot, so the map-load fade
    worker reaches the helper while the main thread is stalled.

A supervisor thread owns process creation, the handshake, the watchdog and
exit detection; it does every blocking wait except the bounded exact-mode
waits above.

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include "sound.h"
#include "qal_bridge.h"

#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include "qal_bridge_proto.h"

extern bool s_registering;

#define QALB_WIDEN2(x)  L ## x
#define QALB_WIDEN(x)   QALB_WIDEN2(x)

static cvar_t *al_bridge_device;
static cvar_t *al_bridge_fallback;
static cvar_t *al_bridge_update_ms;
static cvar_t *al_bridge_start_timeout_ms;
static cvar_t *al_bridge_timeout_ms;
static cvar_t *al_bridge_debug;
static cvar_t *al_bridge_test_library;
static cvar_t *al_bridge_test_helper;   // session-only developer override of the helper path
static cvar_t *al_bridge_test_fault;    // session-only fault injection (qualification)

/* Client view of the helper. */
enum {
    B_OFF,          // no helper process
    B_SPAWNING,     // supervisor starting the process / waiting for HELLO
    B_IDLE,         // helper alive, no device
    B_OPENING,      // open requested
    B_READY,        // device open, not bound to the engine
    B_RUNNING,      // bound: the engine's OpenAL
    B_FAILED,       // helper killed or failed; reason in b.fail_reason
};

static const char *const b_state_names[] = {
    "off", "starting", "idle", "opening device", "ready", "running", "failed"
};

typedef struct {
    bool        used;
    uint32_t    name;
    int64_t     last_state_seq;     // last play/stop/pause/buffer/queue record
    int32_t     pred_state;
    bool        stop_pending;       // processed = whole queue until mirrored
    bool        rewind_pending;     // play restarted the queue: nothing processed until mirrored
    bool        mirror_seen;        // a mirror entry published after this source's creation was read
    bool        has_buffer;
    uint32_t    *fifo;              // queued buffer names, client order
    int         fifo_head, fifo_count, fifo_cap;
    uint64_t    unqueued_cum;
    uint64_t    unqueued_frames_cum;
    uint64_t    queued_frames;      // frames currently queued
    float       gain, max_gain;
} csrc_t;

static struct {
    /* process / supervisor */
    HANDLE              map, wake, reply, proc, job, sup_thread, sup_quit;
    DWORD               pid;
    qalb_shared_t       *sh;
    uint8_t             *ring;
    volatile LONG       state;
    char                fail_reason[256];
    volatile int64_t    failed_tick;            // GetTickCount64 at the failure (either thread)
    volatile LONG       fail_request;           // main thread asks the supervisor to fail
    volatile LONG       fail_latch;             // first set_failed wins the reason (either thread)
    /* Prepared on the main thread before the supervisor starts (Fable review
     * S2): the supervisor reads these, the shared block and Win32 only. */
    WCHAR               launch_path[MAX_PATH * 2];
    WCHAR               launch_dir[MAX_PATH * 2];
    WCHAR               launch_cmd[2048];
    volatile LONG       start_ms;               // al_bridge_start_timeout_ms, clamped
    volatile LONG       resp_ms;                // al_bridge_timeout_ms, clamped (live)
    char                fail_request_reason[256];
    bool                want_open;
    bool                failure_reported;
    bool                ready_reported;
    int64_t             opening_since;          // GetTickCount64 at open request
    int32_t             open_request;
    int32_t             enum_request;
    bool                enum_print;             // al_bridge_refresh_devices: say when listed

    /* binding */
    uint16_t            gen;                    // name generation (1..4095)
    int64_t             seq;
    int64_t             write;                  // local ring_write
    int64_t             woken_at;               // ring_write at the last SetEvent
    bool                exact_init;             // QALB_Init .. QAL_EndInit
    ALenum              local_error;
    qalb_caps_t         caps;                   // copy at bind
    char                requested_device[256];  // what this backend asked for
    float               listener_gain;

    /* object tables */
    csrc_t              src[QALB_MAX_SOURCES];
    uint8_t             *buf_used;              // QALB_MAX_BUFFERS
    int32_t             *buf_frames;
    uint8_t             fx_used[3][QALB_MAX_FX];
    int                 hint_src, hint_buf;

    /* statistics (client side) */
    int64_t             exact_waits, exact_wait_us_max;
    int64_t             frame_waits;            // waits during an active game frame: must stay 0
    int64_t             frame_cost_qpc;         // accumulated in this frame
    int64_t             frame_hist[8];          // <25,50,100,200,500,1000,2000,inf us
    int64_t             frame_cost_max_us;
    bool                frame_had_wait;         // exact/space wait this frame: not a transport sample
    int64_t             frames_with_wait;
    int64_t             endframe_calls;         // every sound update while running
    int64_t             bound_tick;             // now_ms at bind: the update-rate base
    int64_t             frames;
    /* D2 control only (al_bridge_test_fault gain_main_thread): the stream
     * gain is forwarded by the main thread at frame end, as the ring would
     * carry it, so a main-thread stall must show up as a gap. */
    bool                ctl_gain_main_thread;
    volatile int64_t    ctl_gain_slot;
    volatile int32_t    ctl_gain_pending;
    int64_t             ring_high_water;
    int                 ring_high_water_ctx;    // cls.state | 0x100 registering | 0x200 init
    int64_t             ring_high_water_game;   // in game frames only
    int64_t             mirror_hits, predictions, local_errors;
    int64_t             uploads_skipped;        // too large for a game frame's free ring space
    LARGE_INTEGER       qpf;
} b;

static void qalb_bind_stubs(void);
static void qalb_unbind_stubs(void);
static bool bridge_is_backend(void);
static int64_t now_ms(void);
static qalb_rec_t *ring_reserve(uint32_t size);
static int64_t ring_commit(qalb_rec_t *h, uint32_t size, int op);
static void wake_helper(void);


/* =====================================================================
   snd_report: one new text file with what really runs (HF1)
   ===================================================================== */

static FILE *report_file;

static void print_report(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (report_file)
        vfprintf(report_file, fmt, ap);
    va_end(ap);
}

static const char *probe_text(int err, char *buf, size_t size)
{
    if (!err)
        return "accepted";
    Q_snprintf(buf, size, "rejected, AL error 0x%x", (unsigned)err);
    return buf;
}

static void S_SoundReport_f(void)
{
    if (S_ServerControlCommandRefused())
        return;     // "Servers cannot control sound": no files written for a server
    char dir[MAX_OSPATH], path[MAX_OSPATH], stamp[32];
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", tm);
    Q_snprintf(dir, sizeof(dir), "%s/sound-reports", fs_gamedir);
    CreateDirectoryA(dir, NULL);
    report_file = NULL;
    for (int n = 0; n < 100 && !report_file; n++) {
        if (n)
            Q_snprintf(path, sizeof(path), "%s/sound-report-%s-%d.txt", dir, stamp, n + 1);
        else
            Q_snprintf(path, sizeof(path), "%s/sound-report-%s.txt", dir, stamp);
        /* Never overwrite an older report.  Not fopen "wx": the C runtime
         * this client links rejects the "x" mode, so every report failed. */
        int fd = _open(path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_TEXT, _S_IREAD | _S_IWRITE);
        if (fd >= 0) {
            report_file = _fdopen(fd, "w");
            if (!report_file)
                _close(fd);
        }
    }
    if (!report_file) {
        Com_EPrintf("Cannot write a sound report in %s\n", dir);
        return;
    }
    const qal_active_t *a = QAL_Active();
    const qal_selection_t *sel = QAL_Selection();
    int provider = Q_clip(Cvar_VariableInteger("al_provider"), 0, 3);
    print_report("Q2PRO-X sound report\n%s\nWritten: %s\n\n", com_version->string, stamp);
    print_report("Selected driver: %s (al_provider %d)\n", QAL_ProviderName(provider), provider);
    print_report("Sound engine: s_enable %d, running %s\n", Cvar_VariableInteger("s_enable"),
                 s_started == SS_OAL ? "OpenAL" : s_started ? "software" : (S_BackendPending() ? "waiting for the 32-bit helper" : "off"));
    print_report("Running OpenAL: %s\n", QAL_KindName(a->kind));
    if (a->kind != QAL_KIND_NONE) {
        print_report("Module: %s [%s%s%s]\n", a->module_path, QAL_MachineName(a->pe_machine),
                     a->file_version[0] ? ", " : "", a->file_version);
        if (a->drivers[0])
            print_report("Implementation DLLs loaded by it: %s\n", a->drivers);
        print_report("Device: %s\n", a->device);
        if (a->device_fallback)
            print_report("Saved device not found: %s (the default was used)\n", a->requested_device);
        if (a->attrs_rejected)
            print_report("The driver rejected the requested context attributes; its defaults are used\n");
        print_report("Output rate: %d Hz (requested %d Hz)\n", QAL_GetSampleRate(), QAL_RequestedFrequency());
        print_report("Sound sources: %d game + 1 music\n", s_numchannels);
        if (qalGetString) {
            print_report("AL_VENDOR: %s\nAL_RENDERER: %s\nAL_VERSION: %s\nAL_EXTENSIONS: %s\n",
                         qalGetString(AL_VENDOR), qalGetString(AL_RENDERER),
                         qalGetString(AL_VERSION), qalGetString(AL_EXTENSIONS));
        }
        print_report("EFX reverb: %s (aux sends %d); HRTF extension %s (status %d); float32 %s; capture: %s\n",
                     qal_efx_reverb ? "yes" : "no", qal_max_sends, qal_hrtf_ext ? "yes" : "no", qal_hrtf_status,
                     s_supports_float ? "yes" : "no", QAL_CaptureOrigin());
        if (a->kind != QAL_KIND_BRIDGE) {
            int e1, e2, e3;
            char t1[48], t2[48], t3[48];
            AL_ReportProbes(&e1, &e2, &e3);
            print_report("Driver probes (silent, on an idle source, values restored): linear distance model: %s; "
                         "sample offset query: %s; source max gain 2.0: %s\n",
                         e1 < 0 ? "not run" : probe_text(e1, t1, sizeof(t1)),
                         e2 < 0 ? "not run" : probe_text(e2, t2, sizeof(t2)),
                         e3 < 0 ? "not run" : probe_text(e3, t3, sizeof(t3)));
        }
        print_report("Note: a vendor name or DLL name is not proof of hardware processing.\n");
    }
    if (sel->note[0])
        print_report("\n%s\n", sel->note);
    for (int i = 0; i < sel->count; i++)
        print_report("Candidate not used: %s - %s (%s)\n", QAL_KindName(sel->results[i].kind),
                     sel->results[i].reason, sel->results[i].path);
    if (QAL_BridgeFailure())
        print_report("Last 32-bit failure: %s\n", QAL_BridgeFailure());
    if (b.sh && b.caps.module_path[0]) {
        const qalb_caps_t *c = &b.caps;
        char t1[48], t2[48], t3[48];
        print_report("\n32-bit driver capabilities (silent probes on the opened device):\n");
        print_report("  linear distance model: %s; sample offset query: %s; source max gain 2.0: %s\n",
                     probe_text(c->probe_linear_distance_err, t1, sizeof(t1)),
                     probe_text(c->probe_offset_err, t2, sizeof(t2)),
                     probe_text(c->probe_max_gain_err, t3, sizeof(t3)));
        print_report("  EFX advertised: %s; reverb usable: %s (EAX reverb %s); lowpass filter: %s; aux sends %d\n",
                     c->ext_efx ? "yes" : "no", c->efx_ok ? "yes" : "no", c->efx_eaxreverb ? "yes" : "no",
                     c->efx_lowpass ? "yes" : "no", c->max_sends);
        print_report("  ALC extensions: %s\n", c->alc_extensions);
    }
    print_report("\n");
    QALB_PrintInfo(print_report);
    fclose(report_file);
    report_file = NULL;
    Com_Printf("Sound report written: %s\n", path);
}

/* =====================================================================
   cvars and commands
   ===================================================================== */

static void al_bridge_update_ms_changed(cvar_t *self)
{
    if (b.sh)
        qalb_store32(&b.sh->update_ms, Cvar_ClampInteger(self, 1, 10));
}

static void QALB_Retry_f(void)
{
    if (S_ServerControlCommandRefused())
        return;     // "Servers cannot control sound"
    QAL_ClearBridgeFailure();
    if (b.state == B_FAILED)
        QALB_Stop();
    Com_Printf("Sound: retrying the selected sound driver.\n");
    Cbuf_InsertText(&cmd_buffer, "snd_restart\n");    // next command, not after a queued script
}

static void QALB_Refresh_f(void);
static void QALB_Defaults_f(void);
static void QALB_Info_f(void);
static void S_SoundReport_f(void);

void QALB_RegisterCvars(void)
{
    static bool commands;
    const int g = CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL;
    al_bridge_device = Cvar_Get("al_bridge_device", "", g);
    al_bridge_fallback = Cvar_Get("al_bridge_fallback", "1", g);
    al_bridge_update_ms = Cvar_Get("al_bridge_update_ms", "2", g);
    al_bridge_update_ms->changed = al_bridge_update_ms_changed;
    al_bridge_start_timeout_ms = Cvar_Get("al_bridge_start_timeout_ms", "5000", g);
    al_bridge_timeout_ms = Cvar_Get("al_bridge_timeout_ms", "1000", g);
    al_bridge_debug = Cvar_Get("al_bridge_debug", "0", CVAR_SESSION_ONLY);
    /* Fable review round 2 (B1R): another library, another helper program or
     * a fault - only from the process command line, read-only afterwards. */
    al_bridge_test_library = Cvar_GetCommandLineOnly("al_bridge_test_library", "", CVAR_SESSION_ONLY);
    al_bridge_test_helper = Cvar_GetCommandLineOnly("al_bridge_test_helper", "", CVAR_SESSION_ONLY);
    al_bridge_test_fault = Cvar_GetCommandLineOnly("al_bridge_test_fault", "", CVAR_SESSION_ONLY);
    if (!commands) {
        commands = true;
        Cmd_AddCommand("al_bridge_retry", QALB_Retry_f);
        Cmd_AddCommand("al_bridge_refresh_devices", QALB_Refresh_f);
        Cmd_AddCommand("al_bridge_defaults", QALB_Defaults_f);
        Cmd_AddCommand("al_bridge_info", QALB_Info_f);
        Cmd_AddCommand("snd_report", S_SoundReport_f);
    }
}

bool QALB_FallbackEnabled(void)
{
    return !al_bridge_fallback || al_bridge_fallback->integer != 0;
}

const char *QALB_WantedDevice(void)
{
    return al_bridge_device ? al_bridge_device->string : "";
}

const char *QALB_RequestedDevice(void)
{
    return b.requested_device;
}

bool QALB_Running(void)
{
    return b.state == B_RUNNING;
}

unsigned QALB_FailedAtMs(void)
{
    /* in Sys_Milliseconds terms, computed on the caller's (main) thread */
    return b.failed_tick ? Sys_Milliseconds() - (unsigned)(now_ms() - b.failed_tick) : 0;
}

const char *QALB_StateName(void)
{
    LONG s = b.state;
    return s >= 0 && s < (LONG)q_countof(b_state_names) ? b_state_names[s] : "?";
}

int QALB_SampleRate(void)
{
    return b.state == B_RUNNING ? b.caps.freq : 0;
}

const char *QALB_DeviceList(void)
{
    if (!b.sh || b.state == B_FAILED || b.state == B_SPAWNING || b.state == B_OFF)
        return NULL;
    return b.sh->devlist[0] ? b.sh->devlist : NULL;
}

/* =====================================================================
   process supervision
   ===================================================================== */

static int64_t now_ms(void)
{
    return (int64_t)GetTickCount64();
}

static int64_t qpc(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static int64_t qpc_us(int64_t d)
{
    return b.qpf.QuadPart ? d * 1000000 / b.qpf.QuadPart : 0;
}

static void set_failed(const char *why)
{
    if (b.state == B_OFF)
        return;
    if (InterlockedCompareExchange(&b.fail_latch, 1, 0) != 0)
        return;     // one writer: the first failure keeps its reason
    Q_strlcpy(b.fail_reason, why && *why ? why : "unknown error", sizeof(b.fail_reason));
    b.failed_tick = now_ms();
    MemoryBarrier();
    if (b.job)
        TerminateJobObject(b.job, 1);   // kills only our own helper
    InterlockedExchange(&b.state, B_FAILED);
    if (b.reply)
        SetEvent(b.reply);              // release a bounded exact-mode wait
}

/* Main thread: hand a failure to the supervisor (it owns the kill). */
static void request_failure(const char *why)
{
    if (InterlockedCompareExchange(&b.fail_request, 1, 0) == 0) {
        Q_strlcpy(b.fail_request_reason, why, sizeof(b.fail_request_reason));
        MemoryBarrier();
        InterlockedExchange(&b.fail_request, 2);
    }
    set_failed(why);    // also locally, so every stub answers locally at once
}

static bool helper_path(WCHAR *out, size_t count)
{
    if (al_bridge_test_helper && al_bridge_test_helper->string[0]) {
        Com_WPrintf("32-bit helper: developer override al_bridge_test_helper is active: %s\n",
                    al_bridge_test_helper->string);
        return MultiByteToWideChar(CP_UTF8, 0, al_bridge_test_helper->string, -1, out, (int)count) > 0;
    }
    WCHAR exe[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(NULL, exe, q_countof(exe));
    if (!n || n >= q_countof(exe))
        return false;
    WCHAR *slash = wcsrchr(exe, L'\\');
    if (!slash)
        return false;
    slash[1] = 0;
    if (wcslen(exe) + 64 >= count)
        return false;
    wcscpy(out, exe);
    wcscat(out, L"baseq2\\q2pro-x\\utils\\" QALB_WIDEN(QALB_HELPER_NAME));
    return true;
}

static unsigned pe_machine_w(const WCHAR *path)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    unsigned machine = 0;
    BYTE hdr[0x40], pe[6];
    DWORD got = 0;
    if (ReadFile(f, hdr, sizeof(hdr), &got, NULL) && got == sizeof(hdr) && hdr[0] == 'M' && hdr[1] == 'Z') {
        LONG lfanew;
        memcpy(&lfanew, hdr + 0x3C, sizeof(lfanew));
        if (lfanew > 0 && SetFilePointer(f, lfanew, NULL, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
            ReadFile(f, pe, sizeof(pe), &got, NULL) && got == sizeof(pe) && pe[0] == 'P' && pe[1] == 'E')
            machine = pe[4] | (pe[5] << 8);
    }
    CloseHandle(f);
    return machine;
}

static void fill_open_params(void)
{
    qalb_shared_t *sh = b.sh;
    Q_strlcpy(sh->open_device, al_bridge_device->string, sizeof(sh->open_device));
    Q_strlcpy(b.requested_device, al_bridge_device->string, sizeof(b.requested_device));
    QAL_BuildAttrs(sh->open_attrs, q_countof(sh->open_attrs));
    qalb_store32(&sh->update_ms, Cvar_ClampInteger(al_bridge_update_ms, 1, 10));
}

/* Main thread: every cvar, path and console use of a helper start. */
static void refresh_timeouts(void)
{
    InterlockedExchange(&b.start_ms, Cvar_ClampInteger(al_bridge_start_timeout_ms, 500, 15000));
    InterlockedExchange(&b.resp_ms, Cvar_ClampInteger(al_bridge_timeout_ms, 250, 5000));
}

static bool prepare_helper(char *err, size_t errlen)
{
    WCHAR *path = b.launch_path;
    if (!helper_path(path, q_countof(b.launch_path)) || GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        Q_strlcpy(err, "helper baseq2/q2pro-x/utils/" QALB_HELPER_NAME " is missing", errlen);
        return false;
    }
    if (pe_machine_w(path) != IMAGE_FILE_MACHINE_I386) {
        Q_strlcpy(err, "helper " QALB_HELPER_NAME " is not a 32-bit program", errlen);
        return false;
    }

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    b.map = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, QALB_SHARED_BYTES, NULL);
    b.wake = CreateEventW(&sa, FALSE, FALSE, NULL);
    b.reply = CreateEventW(&sa, FALSE, FALSE, NULL);
    if (!b.map || !b.wake || !b.reply) {
        Q_strlcpy(err, "cannot create helper IPC objects", errlen);
        return false;
    }
    b.sh = MapViewOfFile(b.map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!b.sh) {
        Q_strlcpy(err, "cannot map helper shared memory", errlen);
        return false;
    }
    b.ring = QALB_RING_PTR(b.sh);
    qalb_shared_t *sh = b.sh;
    sh->magic = QALB_MAGIC;
    sh->version = QALB_PROTO_VERSION;
    sh->total_size = QALB_SHARED_BYTES;
    sh->ring_size = QALB_RING_BYTES;
    sh->caps_size = sizeof(qalb_caps_t);
    sh->client_pid = GetCurrentProcessId();
    qalb_layout(sh->layout);
    if (!strcmp(al_bridge_test_fault->string, "wrong_protocol"))
        sh->version = QALB_PROTO_VERSION + 100;     // qualification: the helper must refuse
    Q_strlcpy(sh->library, al_bridge_test_library->string, sizeof(sh->library));
    fill_open_params();
    b.write = 0;
    b.woken_at = 0;

    WCHAR *cmd = b.launch_cmd;
    const size_t cmd_count = q_countof(b.launch_cmd);
    _snwprintf(cmd, cmd_count, L"\"%ls\" --shm %llu --wake %llu --reply %llu",
               path, (unsigned long long)(uintptr_t)b.map,
               (unsigned long long)(uintptr_t)b.wake, (unsigned long long)(uintptr_t)b.reply);
    cmd[cmd_count - 1] = 0;
    if (al_bridge_test_fault->string[0]) {
        WCHAR wf[64];
        if (MultiByteToWideChar(CP_UTF8, 0, al_bridge_test_fault->string, -1, wf, q_countof(wf))) {
            size_t len = wcslen(cmd);
            _snwprintf(cmd + len, cmd_count - len, L" --fault %ls", wf);
            cmd[cmd_count - 1] = 0;
        }
        Com_WPrintf("32-bit helper: qualification fault \"%s\" is active\n", al_bridge_test_fault->string);
    }
    if (al_bridge_debug->integer) {
        /* 1 = helper log (a menu row); 2 = per-record trace, qualification
         * only: only when the process command line asked for it (B1R). */
        const char *cmdline_debug = Com_CommandLineSetValue("al_bridge_debug");
        const bool trace = al_bridge_debug->integer > 1 && cmdline_debug && atoi(cmdline_debug) > 1;
        char logpath[MAX_OSPATH];
        WCHAR wlog[MAX_OSPATH];
        Q_snprintf(logpath, sizeof(logpath), "%s/%s", fs_gamedir, "openal32-helper.log");
        if (MultiByteToWideChar(CP_UTF8, 0, logpath, -1, wlog, q_countof(wlog))) {
            size_t len = wcslen(cmd);
            _snwprintf(cmd + len, cmd_count - len, L" --debug-log \"%ls\"%ls", wlog,
                       trace ? L" --trace-ops" : L"");
            cmd[cmd_count - 1] = 0;
        }
    }
    wcscpy(b.launch_dir, path);
    WCHAR *slash = wcsrchr(b.launch_dir, L'\\');
    if (slash)
        *slash = 0;
    return true;
}

/* Supervisor thread: process creation only - no engine call from here. */
static bool launch_helper(char *err, size_t errlen)
{

    /* Only the three private IPC handles are inherited. */
    HANDLE inherit[3] = { b.map, b.wake, b.reply };
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = HeapAlloc(GetProcessHeap(), 0, attr_size);
    if (!attrs || !InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), NULL, NULL)) {
        if (attrs)
            HeapFree(GetProcessHeap(), 0, attrs);
        Q_strlcpy(err, "cannot restrict helper handle inheritance", errlen);
        return false;
    }
    STARTUPINFOEXW si;
    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(b.launch_path, b.launch_cmd, NULL, NULL, TRUE,
                             CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                             NULL, b.launch_dir, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    HeapFree(GetProcessHeap(), 0, attrs);
    if (!ok) {
        Q_snprintf(err, errlen, "cannot start the helper (error %lu)", (unsigned long)GetLastError());
        return false;
    }

    /* Parent-owned Job Object, assigned before the helper runs a single
     * instruction: closing it (also when this process dies) kills the helper. */
    b.job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
    memset(&jeli, 0, sizeof(jeli));
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                                            JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    if (!b.job || !SetInformationJobObject(b.job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli)) ||
        !AssignProcessToJobObject(b.job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        Q_strlcpy(err, "cannot place the helper in a job object", errlen);
        return false;
    }
    b.proc = pi.hProcess;
    b.pid = pi.dwProcessId;
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    return true;
}

static DWORD WINAPI supervisor(LPVOID arg)
{
    (void)arg;
    char err[256];
    if (!launch_helper(err, sizeof(err))) {
        set_failed(err);
        return 0;
    }
    int64_t start = now_ms();
    int32_t last_beat = -1;
    int64_t beat_at = now_ms();
    HANDLE waits[2] = { b.sup_quit, b.proc };

    for (;;) {
        DWORD r = WaitForMultipleObjects(2, waits, FALSE, 25);
        if (r == WAIT_OBJECT_0)
            return 0;   // QALB_Stop
        if (b.state == B_FAILED)
            return 0;
        if (b.fail_request == 2) {
            set_failed(b.fail_request_reason);
            return 0;
        }
        int32_t hs = qalb_load32(&b.sh->helper_state);
        if (r == WAIT_OBJECT_0 + 1) {
            DWORD code = 0;
            GetExitCodeProcess(b.proc, &code);
            if (hs == QALB_HS_FATAL && b.sh->fatal_reason[0])
                Q_snprintf(err, sizeof(err), "%s", b.sh->fatal_reason);
            else
                Q_snprintf(err, sizeof(err), "the helper exited (code %lu)", (unsigned long)code);
            set_failed(err);
            return 0;
        }
        if (hs == QALB_HS_FATAL) {
            set_failed(b.sh->fatal_reason[0] ? b.sh->fatal_reason : "the helper stopped");
            return 0;
        }
        int64_t now = now_ms();
        const int start_ms = (int)b.start_ms;    // clamped on the main thread
        const int resp_ms = (int)b.resp_ms;
        LONG st = b.state;
        if (st == B_SPAWNING) {
            if (hs >= QALB_HS_HELLO) {
                InterlockedCompareExchange(&b.state, B_IDLE, B_SPAWNING);
                last_beat = qalb_load32(&b.sh->heartbeat);
                beat_at = now;
                continue;
            }
            if (now - start > start_ms) {
                set_failed("the helper did not start in time");
                return 0;
            }
            continue;
        }
        if (hs == QALB_HS_OPENING) {
            /* alcOpenDevice may legitimately take a while; it gets the start
             * deadline, not the response deadline. */
            if (b.opening_since && now - b.opening_since > start_ms) {
                set_failed("the 32-bit device did not open in time");
                return 0;
            }
            beat_at = now;
            continue;
        }
        int32_t beat = qalb_load32(&b.sh->heartbeat);
        if (beat != last_beat) {
            last_beat = beat;
            beat_at = now;
        } else if (now - beat_at > resp_ms) {
            set_failed("the helper stopped responding");
            return 0;
        }
    }
}

/* HF1 round 5 (Defect 5): sources the driver holds (0 = not known yet). */
static int b_src_capacity;

static void start_helper(void)
{
    for (int i = 0; i < QALB_MAX_SOURCES; i++)
        free(b.src[i].fifo);
    memset(b.src, 0, sizeof(b.src));
    b_src_capacity = 0;
    b.fail_reason[0] = 0;
    b.fail_request = 0;
    b.failure_reported = false;
    b.ready_reported = false;
    b.opening_since = 0;
    b.open_request = 0;
    b.enum_request = 0;
    b.fail_latch = 0;
    QueryPerformanceFrequency(&b.qpf);
    refresh_timeouts();
    InterlockedExchange(&b.state, B_SPAWNING);
    char err[256];
    if (!prepare_helper(err, sizeof(err))) {
        set_failed(err);
        return;
    }
    b.sup_quit = CreateEventW(NULL, TRUE, FALSE, NULL);
    b.sup_thread = CreateThread(NULL, 0, supervisor, NULL, 0, NULL);
    if (!b.sup_thread)
        set_failed("cannot create the helper supervisor thread");
}

void QALB_Stop(void)
{
    if (b.state == B_OFF && !b.sup_thread)
        return;
    if (b.sup_quit)
        SetEvent(b.sup_quit);
    if (b.sup_thread) {
        /* The supervisor uses the handles freed below: it must be gone first,
         * also when process creation is held up (e.g. by an antivirus). */
        if (WaitForSingleObject(b.sup_thread, 5000) == WAIT_TIMEOUT) {
            Com_WPrintf("Sound: waiting for the 32-bit helper start to finish...\n");
            WaitForSingleObject(b.sup_thread, INFINITE);
        }
        CloseHandle(b.sup_thread);
    }
    if (b.state == B_RUNNING)
        qalb_unbind_stubs();
    if (b.job) {
        TerminateJobObject(b.job, 0);
        CloseHandle(b.job);
    }
    if (b.proc) {
        WaitForSingleObject(b.proc, 2000);
        CloseHandle(b.proc);
    }
    if (b.sh)
        UnmapViewOfFile(b.sh);
    if (b.map) CloseHandle(b.map);
    if (b.wake) CloseHandle(b.wake);
    if (b.reply) CloseHandle(b.reply);
    if (b.sup_quit) CloseHandle(b.sup_quit);
    b.sup_thread = b.sup_quit = b.job = b.proc = b.map = b.wake = b.reply = NULL;
    b.sh = NULL;
    b.ring = NULL;
    b.pid = 0;
    InterlockedExchange(&b.state, B_OFF);
}

/* =====================================================================
   main-thread lifecycle
   ===================================================================== */

static void request_open(void)
{
    fill_open_params();
    b.gen = (uint16_t)((b.gen % 4095) + 1);
    b.sh->open_gen = b.gen;
    b.opening_since = now_ms();
    b.ready_reported = false;
    InterlockedExchange(&b.state, B_OPENING);
    qalb_store32(&b.sh->open_request, ++b.open_request);
    SetEvent(b.wake);
}

/* Advances STARTING/IDLE/OPENING without blocking. */
static void advance(void)
{
    LONG st = b.state;
    if (st == B_IDLE && b.want_open) {
        b.want_open = false;
        request_open();
    } else if (st == B_OPENING && qalb_load32(&b.sh->open_done) == b.open_request) {
        if (b.sh->open_ok) {
            InterlockedCompareExchange(&b.state, B_READY, B_OPENING);
        } else {
            char why[300];
            Q_snprintf(why, sizeof(why), "%s", b.sh->open_error[0] ? b.sh->open_error : "the 32-bit device did not open");
            set_failed(why);
        }
    }
}

int QALB_Init(qal_accept_t accept, qal_active_t *active, char *err, size_t errlen)
{
    if (!al_bridge_device)
        QALB_RegisterCvars();

    if (b.state == B_OFF) {
        b.want_open = true;
        b.ctl_gain_main_thread = !strcmp(al_bridge_test_fault->string, "gain_main_thread");
        start_helper();
        Com_Printf("Sound: starting the 32-bit audio helper...\n");
        return QAL_RESULT_PENDING;
    }
    if (b.state == B_RUNNING)
        qalb_unbind_stubs();
    advance();
    if (b.state == B_FAILED) {
        Q_strlcpy(err, b.fail_reason, errlen);
        return QAL_RESULT_FAIL;
    }
    if (b.state == B_IDLE) {
        b.want_open = true;
        advance();
    }
    if (b.state != B_READY)
        return QAL_RESULT_PENDING;

    /* Bind: copy the capability snapshot, set the exported QAL state. */
    b.caps = b.sh->caps;
    b.caps.vendor[sizeof(b.caps.vendor) - 1] = 0;
    b.caps.renderer[sizeof(b.caps.renderer) - 1] = 0;
    b.caps.extensions[sizeof(b.caps.extensions) - 1] = 0;
    b.caps.device[sizeof(b.caps.device) - 1] = 0;
    b.seq = qalb_load64(&b.sh->applied_seq);
    b.write = qalb_load64(&b.sh->ring_write);
    b.local_error = 0;
    b.listener_gain = 1.0f;
    b_src_capacity = 0;
    for (int i = 0; i < QALB_MAX_SOURCES; i++) {
        free(b.src[i].fifo);
        memset(&b.src[i], 0, sizeof(b.src[i]));
    }
    if (!b.buf_used) {
        b.buf_used = calloc(QALB_MAX_BUFFERS, 1);
        b.buf_frames = calloc(QALB_MAX_BUFFERS, sizeof(int32_t));
        if (!b.buf_used || !b.buf_frames) {
            Q_strlcpy(err, "out of memory", errlen);
            return QAL_RESULT_FAIL;
        }
    } else {
        memset(b.buf_used, 0, QALB_MAX_BUFFERS);
    }
    memset(b.fx_used, 0, sizeof(b.fx_used));
    b.hint_src = b.hint_buf = 1;

    qalb_bind_stubs();
    b.bound_tick = now_ms();
    b.endframe_calls = 0;
    InterlockedExchange(&b.state, B_RUNNING);
    b.exact_init = true;    // until QAL_EndInit: alGetError waits for the truth

    if (accept && !accept(err, errlen)) {
        /* The ready helper cannot give the minimum resources. */
        b.exact_init = false;
        qalb_unbind_stubs();
        set_failed(err);
        return QAL_RESULT_FAIL;
    }

    const qalb_caps_t *c = &b.caps;
    active->kind = QAL_KIND_BRIDGE;
    Q_strlcpy(active->module_path, c->module_path, sizeof(active->module_path));
    active->pe_machine = c->module_machine;
    Q_strlcpy(active->file_version, c->module_version, sizeof(active->file_version));
    Q_strlcpy(active->drivers, c->drivers, sizeof(active->drivers));
    Q_strlcpy(active->device, c->device, sizeof(active->device));
    Q_strlcpy(active->requested_device, c->requested_device, sizeof(active->requested_device));
    active->device_fallback = c->device_fallback;
    active->attrs_rejected = c->attrs_rejected;
    b.failure_reported = false;
    return (c->ext_output_mode && c->output_mode && c->output_mode != 0x19AE) ? 1 : 0;
}

void QAL_EndInit(void)
{
    b.exact_init = false;
    b.frame_cost_qpc = 0;
    b.frame_had_wait = false;
}

void QALB_Unbind(void)
{
    b.exact_init = false;
    if (b.state == B_RUNNING) {
        /* The helper closes the device after every queued record; the next
         * QALB_Init reopens it (two-phase) with the then-current settings. */
        qalb_rec_t *h = ring_reserve(sizeof(qalb_rec_t));
        if (h) {
            ring_commit(h, sizeof(qalb_rec_t), QALB_OP_CLOSE_DEVICE);
            wake_helper();
            InterlockedCompareExchange(&b.state, B_IDLE, B_RUNNING);
        }
    }
    qalb_unbind_stubs();
}

bool QALB_Service(void)
{
    LONG st = b.state;
    if (st == B_OFF)
        return false;
    refresh_timeouts();     // the supervisor never reads cvars itself
    const bool backend = bridge_is_backend() || S_BackendPending();
    if (st == B_FAILED) {
        if (b.failure_reported)
            return false;
        b.failure_reported = true;
        if (!backend) {
            /* A helper started only for its device list (Refresh) failed while
             * another driver plays: say why, leave sound alone, and leave no
             * latch - choosing the 32-bit driver later starts afresh (B3). */
            Com_WPrintf("32-bit device list unavailable: %s\n", b.fail_reason);
            QALB_Stop();
            return false;
        }
        Com_WPrintf("32-bit sound failed: %s (noticed %u ms after the helper failed)\n", b.fail_reason,
                    (unsigned)(now_ms() - b.failed_tick));
        QAL_LatchBridgeFailure(b.fail_reason);
        /* One restart: S_Init then takes the native fallback (or stops). */
        return true;
    }
    if (!backend && Cvar_VariableInteger("al_provider") != 3) {
        /* The selection left the 32-bit driver: a helper that was only
         * listing devices exists no longer (C4). */
        QALB_Stop();
        return false;
    }
    advance();
    if (b.enum_print && b.sh && (b.state == B_IDLE || b.state == B_READY || b.state == B_RUNNING) &&
        qalb_load32(&b.sh->enum_done) >= b.enum_request) {
        int n = 0;
        for (const char *d = b.sh->devlist; *d && n < 64; d += strlen(d) + 1)
            n++;
        b.enum_print = false;
        Com_Printf("32-bit output devices listed: %d. Choose one on the page \"Driver and output device\".\n", n);
    }
    if (b.state == B_READY && !b.ready_reported) {
        b.ready_reported = true;
        return S_BackendPending();
    }
    return false;
}

/* =====================================================================
   ring
   ===================================================================== */

#define STUB_BEGIN  int64_t stub_t0 = qpc()
#define STUB_END    (b.frame_cost_qpc += qpc() - stub_t0)

/* alGetError waits for the driver's answer only during backend init and
 * sound registration (R6).  Ring space may be waited for outside an active
 * game too (menus, loading), never during a game frame. */
static bool exact_errors(void)
{
    return b.exact_init || s_registering;
}

static bool may_wait(void)
{
    return exact_errors() || cls.state != ca_active;
}

static bool in_game_frame(void)
{
    return cls.state == ca_active && !s_registering && !b.exact_init;
}

static void wait_reply(int ms)
{
    int64_t t0 = qpc();
    b.frame_had_wait = true;
    if (in_game_frame())
        b.frame_waits++;
    WaitForSingleObject(b.reply, (DWORD)ms);
    int64_t us = qpc_us(qpc() - t0);
    b.exact_waits++;
    if (us > b.exact_wait_us_max)
        b.exact_wait_us_max = us;
}

/* Reserves `size` bytes (multiple of 8) in the ring; NULL when the bridge
 * cannot take it (and has been failed). */
static qalb_rec_t *ring_reserve(uint32_t size)
{
    if (b.state != B_RUNNING)
        return NULL;
    int64_t deadline = 0;
    for (;;) {
        int64_t r = qalb_load64(&b.sh->ring_read);
        uint32_t off = (uint32_t)(b.write % QALB_RING_BYTES);
        uint32_t tail = QALB_RING_BYTES - off;
        uint32_t need = size;
        if (tail < size)
            need = tail + size;     // wrap first
        if (b.write + need - r <= QALB_RING_BYTES) {
            if (tail < size) {
                if (tail >= sizeof(qalb_rec_t)) {
                    qalb_rec_t *pad = (qalb_rec_t *)(b.ring + off);
                    pad->size = tail;
                    pad->op = QALB_OP_PAD;
                    pad->gen = b.gen;
                    pad->seq = b.seq;
                    pad->qpc = 0;
                }
                b.write += tail;
                off = 0;
            }
            int64_t used = b.write + size - r;
            if (used > b.ring_high_water) {
                b.ring_high_water = used;
                b.ring_high_water_ctx = (int)cls.state | (s_registering ? 0x100 : 0) | (b.exact_init ? 0x200 : 0);
            }
            /* Fable review round 2 (5.2): game frames separately - the
             * overall peak is the sound-registration upload burst. */
            if (in_game_frame() && used > b.ring_high_water_game)
                b.ring_high_water_game = used;
            return (qalb_rec_t *)(b.ring + off);
        }
        /* Full.  Only init/registration may wait; a game frame never does. */
        if (!may_wait()) {
            request_failure("the helper stopped reading commands (queue full)");
            return NULL;
        }
        if (!deadline)
            deadline = now_ms() + Cvar_ClampInteger(al_bridge_timeout_ms, 250, 5000);
        if (now_ms() > deadline) {
            request_failure("the helper stopped reading commands");
            return NULL;
        }
        SetEvent(b.wake);
        wait_reply(5);
        if (b.state != B_RUNNING)
            return NULL;
    }
}

static int64_t ring_commit(qalb_rec_t *h, uint32_t size, int op)
{
    h->size = size;
    h->op = (uint16_t)op;
    h->gen = b.gen;
    h->seq = ++b.seq;
    h->qpc = qpc();
    b.write += size;
    qalb_store64(&b.sh->ring_write, b.write);
    return h->seq;
}

static int64_t send_cmd(int op, uint32_t name, int32_t param, const int32_t *iv, int ni, const float *fv, int nf)
{
    qalb_cmd_t *c = (qalb_cmd_t *)ring_reserve(sizeof(qalb_cmd_t));
    if (!c)
        return 0;
    c->name = name;
    c->param = param;
    for (int k = 0; k < 4; k++)
        c->i[k] = k < ni ? iv[k] : 0;
    for (int k = 0; k < 6; k++)
        c->f[k] = k < nf ? fv[k] : 0.0f;
    return ring_commit(&c->h, sizeof(*c), op);
}

static int64_t send_names(int op, int type, int count, const uint32_t *names)
{
    if (count <= 0)
        return 0;
    if (count > 4096)
        count = 4096;
    uint32_t size = (uint32_t)((sizeof(qalb_cmd_t) + count * sizeof(uint32_t) + 7) & ~7u);
    qalb_cmd_t *c = (qalb_cmd_t *)ring_reserve(size);
    if (!c)
        return 0;
    memset(c, 0, sizeof(*c));
    c->i[0] = type;
    c->i[1] = count;
    memcpy(c + 1, names, count * sizeof(uint32_t));
    return ring_commit(&c->h, size, op);
}

static void wake_helper(void)
{
    if (b.sh && b.write != b.woken_at) {
        b.woken_at = b.write;
        SetEvent(b.wake);
    }
}

/* =====================================================================
   names
   ===================================================================== */

static void set_local_error(ALenum e)
{
    if (!b.local_error)
        b.local_error = e;
    b.local_errors++;
}

static csrc_t *src_of(ALuint name)
{
    uint32_t i = QALB_NAME_INDEX(name);
    if (!name || i >= QALB_MAX_SOURCES || QALB_NAME_GEN(name) != b.gen || !b.src[i].used || b.src[i].name != name) {
        set_local_error(AL_INVALID_NAME);
        return NULL;
    }
    return &b.src[i];
}

static bool buf_valid(ALuint name)
{
    uint32_t i = QALB_NAME_INDEX(name);
    return name && i < QALB_MAX_BUFFERS && QALB_NAME_GEN(name) == b.gen && b.buf_used[i];
}

static bool fx_valid(int type, ALuint name)
{
    uint32_t i = QALB_NAME_INDEX(name);
    return name && i < QALB_MAX_FX && QALB_NAME_GEN(name) == b.gen && b.fx_used[type][i];
}

static int alloc_index(uint8_t *used, int count, int *hint)
{
    for (int k = 0; k < count - 1; k++) {
        int i = 1 + ((*hint - 1 + k) % (count - 1));
        if (!used[i]) {
            used[i] = 1;
            *hint = i + 1 >= count ? 1 : i + 1;
            return i;
        }
    }
    return 0;
}

/* =====================================================================
   stubs: sources
   ===================================================================== */

/* A source's mirror entry counts only once the helper has applied the record
 * that created it: a name reused right after a delete must not inherit the
 * previous source's state and counters (Fable review S1). */
static void gen_sources_sent(const int *idx, int made, int64_t seq)
{
    for (int k = 0; k < made; k++)
        b.src[idx[k]].last_state_seq = seq;
}

static void AL_APIENTRY b_GenSources(ALsizei n, ALuint *out)
{
    STUB_BEGIN;
    uint32_t names[64];
    int idx[64];
    int made = 0;
    int live = 0;
    if (b_src_capacity)
        for (int i = 1; i < QALB_MAX_SOURCES; i++)
            live += b.src[i].used;
    for (int k = 0; k < n; k++) {
        int i;
        /* HF1 round 5 (Defect 5): beyond what the driver holds the driver
         * would refuse it a moment later; refuse it now, as a native
         * alGenSources does, instead of handing out a name that is not real. */
        if (b_src_capacity && live >= b_src_capacity) {
            set_local_error(AL_OUT_OF_MEMORY);
            out[k] = 0;
            break;
        }
        live++;
        for (i = 1; i < QALB_MAX_SOURCES && b.src[i].used; i++)
            ;
        if (i >= QALB_MAX_SOURCES) {
            set_local_error(AL_OUT_OF_MEMORY);
            break;
        }
        csrc_t *s = &b.src[i];
        free(s->fifo);
        memset(s, 0, sizeof(*s));
        s->used = true;
        s->name = QALB_MAKE_NAME(i, b.gen);
        s->pred_state = AL_INITIAL;
        s->gain = s->max_gain = 1.0f;
        out[k] = s->name;
        idx[made] = i;
        names[made++] = s->name;
        if (made == q_countof(names)) {
            gen_sources_sent(idx, made, send_names(QALB_OP_GEN, QALB_OBJ_SOURCE, made, names));
            made = 0;
        }
    }
    gen_sources_sent(idx, made, send_names(QALB_OP_GEN, QALB_OBJ_SOURCE, made, names));
    STUB_END;
}

static void AL_APIENTRY b_DeleteSources(ALsizei n, const ALuint *in)
{
    STUB_BEGIN;
    uint32_t names[64];
    int made = 0;
    for (int k = 0; k < n; k++) {
        csrc_t *s = src_of(in[k]);
        if (!s)
            continue;
        free(s->fifo);
        memset(s, 0, sizeof(*s));
        names[made++] = in[k];
        if (made == q_countof(names)) {
            send_names(QALB_OP_DELETE, QALB_OBJ_SOURCE, made, names);
            made = 0;
        }
    }
    send_names(QALB_OP_DELETE, QALB_OBJ_SOURCE, made, names);
    STUB_END;
}

static bool efx_param_allowed(ALenum param)
{
    if (param == AL_DIRECT_FILTER)
        return b.caps.efx_lowpass;
    if (param == AL_AUXILIARY_SEND_FILTER)
        return b.caps.efx_ok;
    return true;
}

static void AL_APIENTRY b_Sourcef(ALuint name, ALenum param, ALfloat v)
{
    STUB_BEGIN;
    csrc_t *s = src_of(name);
    if (s) {
        if (param == AL_GAIN) s->gain = v;
        else if (param == AL_MAX_GAIN) s->max_gain = v;
        send_cmd(QALB_OP_SOURCEF, name, param, NULL, 0, &v, 1);
    }
    STUB_END;
}

static struct { ALuint name; float f[3]; bool held; } reorder_hold;   // C1 control only

static void AL_APIENTRY b_Source3f(ALuint name, ALenum param, ALfloat x, ALfloat y, ALfloat z)
{
    STUB_BEGIN;
    if (src_of(name)) {
        float f[3] = { x, y, z };
        if (param == AL_POSITION && al_bridge_test_fault && !strcmp(al_bridge_test_fault->string, "reorder")) {
            reorder_hold.name = name;
            memcpy(reorder_hold.f, f, sizeof(f));
            reorder_hold.held = true;
        } else {
            send_cmd(QALB_OP_SOURCE3F, name, param, NULL, 0, f, 3);
        }
    }
    STUB_END;
}

static void fifo_clear(csrc_t *s)
{
    s->fifo_head = s->fifo_count = 0;
    s->queued_frames = 0;
}

static void AL_APIENTRY b_Sourcei(ALuint name, ALenum param, ALint v)
{
    STUB_BEGIN;
    csrc_t *s = src_of(name);
    if (s) {
        if (!efx_param_allowed(param)) {
            set_local_error(AL_INVALID_ENUM);   // as a provider without EFX answers
        } else if (param == AL_BUFFER && v && !buf_valid((ALuint)v)) {
            set_local_error(AL_INVALID_NAME);
        } else if (param == AL_DIRECT_FILTER && v && !fx_valid(0, (ALuint)v)) {
            set_local_error(AL_INVALID_NAME);
        } else {
            int64_t seq = send_cmd(QALB_OP_SOURCEI, name, param, &v, 1, NULL, 0);
            if (param == AL_BUFFER) {
                s->has_buffer = v != 0;
                fifo_clear(s);
                s->last_state_seq = seq;
            }
        }
    }
    STUB_END;
}

static void AL_APIENTRY b_Source3i(ALuint name, ALenum param, ALint a, ALint bb, ALint c)
{
    STUB_BEGIN;
    if (src_of(name)) {
        if (!efx_param_allowed(param)) {
            set_local_error(AL_INVALID_ENUM);
        } else if (param == AL_AUXILIARY_SEND_FILTER &&
                   ((a && !fx_valid(2, (ALuint)a)) || (c && !fx_valid(0, (ALuint)c)))) {
            set_local_error(AL_INVALID_NAME);
        } else {
            int32_t iv[3] = { a, bb, c };
            send_cmd(QALB_OP_SOURCE3I, name, param, iv, 3, NULL, 0);
        }
    }
    STUB_END;
}

/* Mirror entry for one source, read under the helper's sequence lock.
 * Returns false when the helper has not applied this source's last
 * state-changing record yet (then the prediction answers). */
static bool mirror_read(csrc_t *s, qalb_srcmirror_t *out)
{
    uint32_t i = QALB_NAME_INDEX(s->name);
    for (int tries = 0; tries < 4; tries++) {
        int32_t l0 = qalb_load32(&b.sh->mirror_lock);
        if (l0 & 1)
            continue;
        int64_t mseq = b.sh->mirror_seq;
        *out = b.sh->src[i];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (qalb_load32(&b.sh->mirror_lock) != l0)
            continue;
        if (out->name != s->name || mseq < s->last_state_seq)
            return false;
        s->mirror_seen = true;
        return true;
    }
    return false;
}

static ALint src_state(csrc_t *s)
{
    qalb_srcmirror_t m;
    if (b.state == B_RUNNING && mirror_read(s, &m)) {
        b.mirror_hits++;
        return m.state ? m.state : AL_INITIAL;
    }
    b.predictions++;
    if (b.state != B_RUNNING)
        return AL_STOPPED;  // helper gone: everything is stopped
    return s->pred_state;
}

static ALint src_processed(csrc_t *s)
{
    if (b.state != B_RUNNING || s->stop_pending) {
        qalb_srcmirror_t m;
        if (b.state == B_RUNNING && s->stop_pending && mirror_read(s, &m))
            s->stop_pending = false;    // helper applied the stop: mirror is exact now
        else
            return s->fifo_count;       // OpenAL 1.1: a stopped queue is all processed
    }
    if (s->rewind_pending) {
        /* OpenAL 1.1: playing a stopped, initial or playing source restarts
         * its queue - every queued buffer is pending again.  The mirror from
         * before the play still counts the old processed buffers, and
         * unqueueing them would fail in the driver (the buffer stays queued,
         * its delete fails).  Report nothing until the helper has applied
         * the play and published. */
        qalb_srcmirror_t m;
        if (mirror_read(s, &m))
            s->rewind_pending = false;
        else
            return 0;
    }
    qalb_srcmirror_t m;
    if (!mirror_read(s, &m)) {
        /* Not current for state, but the cumulative count never over-reports
         * (a restarted queue is handled above) - once an entry of THIS source
         * has been seen; before that the slot may still hold a deleted
         * predecessor's counters under the same name. */
        if (!s->mirror_seen)
            return 0;
        uint32_t i = QALB_NAME_INDEX(s->name);
        m = b.sh->src[i];
        if (m.name != s->name)
            return 0;
    }
    int64_t v = (int64_t)m.processed_cum - (int64_t)s->unqueued_cum;
    if (v < 0) v = 0;
    if (v > s->fifo_count) v = s->fifo_count;
    return (ALint)v;
}

static ALint src_offset(csrc_t *s)
{
    if (b.state != B_RUNNING)
        return 0;
    if (s->rewind_pending) {
        qalb_srcmirror_t cur;
        if (mirror_read(s, &cur))
            s->rewind_pending = false;
        else
            return 0;       // the restarted queue is at its start
    }
    if (!s->mirror_seen) {
        qalb_srcmirror_t cur;
        if (!mirror_read(s, &cur))
            return 0;       // nothing of this source published yet
    }
    qalb_srcmirror_t m;
    uint32_t i = QALB_NAME_INDEX(s->name);
    m = b.sh->src[i];
    if (m.name != s->name)
        return 0;
    int64_t v = (int64_t)m.played_frames_cum - (int64_t)s->unqueued_frames_cum;
    if (v < 0) v = 0;
    if (v > (int64_t)s->queued_frames) v = (int64_t)s->queued_frames;
    return (ALint)v;
}

static void AL_APIENTRY b_GetSourcei(ALuint name, ALenum param, ALint *v)
{
    STUB_BEGIN;
    csrc_t *s = src_of(name);
    if (s && v) {
        switch (param) {
        case AL_SOURCE_STATE:       *v = src_state(s); break;
        case AL_BUFFERS_PROCESSED:  *v = src_processed(s); break;
        case AL_BUFFERS_QUEUED:     *v = s->fifo_count; break;
        case AL_SAMPLE_OFFSET:      *v = src_offset(s); break;
        default:                    *v = 0; set_local_error(AL_INVALID_ENUM); break;
        }
    }
    STUB_END;
}

static void AL_APIENTRY b_GetSourcef(ALuint name, ALenum param, ALfloat *v)
{
    STUB_BEGIN;
    csrc_t *s = src_of(name);
    if (s && v) {
        switch (param) {
        case AL_GAIN:           *v = s->gain; break;
        case AL_MAX_GAIN:       *v = s->max_gain; break;
        case AL_SAMPLE_OFFSET:  *v = (ALfloat)src_offset(s); break;
        default:                *v = 0; set_local_error(AL_INVALID_ENUM); break;
        }
    }
    STUB_END;
}

static void AL_APIENTRY b_SourcePlay(ALuint name)
{
    STUB_BEGIN;
    csrc_t *s = src_of(name);
    if (s) {
        const ALint before = src_state(s);
        int64_t seq = send_cmd(QALB_OP_PLAY, name, 0, NULL, 0, NULL, 0);
        if (reorder_hold.held && reorder_hold.name == name) {
            send_cmd(QALB_OP_SOURCE3F, name, AL_POSITION, NULL, 0, reorder_hold.f, 3);
            reorder_hold.held = false;
        }
        s->pred_state = (s->has_buffer || s->fifo_count) ? AL_PLAYING : AL_STOPPED;
        s->stop_pending = false;
        s->rewind_pending = before != AL_PAUSED;    // only a paused source resumes in place
        s->last_state_seq = seq;
    }
    STUB_END;
}

static void AL_APIENTRY b_SourceStop(ALuint name)
{
    STUB_BEGIN;
    csrc_t *s = src_of(name);
    if (s) {
        int64_t seq = send_cmd(QALB_OP_STOP, name, 0, NULL, 0, NULL, 0);
        s->pred_state = AL_STOPPED;
        s->stop_pending = true;
        s->rewind_pending = false;
        s->last_state_seq = seq;
    }
    STUB_END;
}

static void AL_APIENTRY b_SourcePause(ALuint name)
{
    STUB_BEGIN;
    csrc_t *s = src_of(name);
    if (s) {
        ALint cur = src_state(s);
        int64_t seq = send_cmd(QALB_OP_PAUSE, name, 0, NULL, 0, NULL, 0);
        if (cur == AL_PLAYING)
            s->pred_state = AL_PAUSED;
        else
            s->pred_state = cur;
        s->last_state_seq = seq;
    }
    STUB_END;
}

static void AL_APIENTRY b_SourceQueueBuffers(ALuint name, ALsizei n, const ALuint *bufs)
{
    STUB_BEGIN;
    csrc_t *s = src_of(name);
    for (int k = 0; s && k < n; k++) {
        if (!buf_valid(bufs[k])) {
            set_local_error(AL_INVALID_NAME);
            break;
        }
        if (s->fifo_count == s->fifo_cap) {
            int cap = s->fifo_cap ? s->fifo_cap * 2 : 64;
            if (cap > 65536) {
                set_local_error(AL_OUT_OF_MEMORY);
                break;
            }
            uint32_t *nf = malloc(cap * sizeof(*nf));
            if (!nf) {
                set_local_error(AL_OUT_OF_MEMORY);
                break;
            }
            for (int j = 0; j < s->fifo_count; j++)
                nf[j] = s->fifo[(s->fifo_head + j) % s->fifo_cap];
            free(s->fifo);
            s->fifo = nf;
            s->fifo_head = 0;
            s->fifo_cap = cap;
        }
        int32_t frames = b.buf_frames[QALB_NAME_INDEX(bufs[k])];
        s->fifo[(s->fifo_head + s->fifo_count) % s->fifo_cap] = bufs[k];
        s->fifo_count++;
        s->queued_frames += frames > 0 ? frames : 0;
        int32_t iv[2] = { (int32_t)bufs[k], frames };
        send_cmd(QALB_OP_QUEUE, name, 0, iv, 2, NULL, 0);
        s->has_buffer = false;
    }
    STUB_END;
}

static void AL_APIENTRY b_SourceUnqueueBuffers(ALuint name, ALsizei n, ALuint *out)
{
    STUB_BEGIN;
    csrc_t *s = src_of(name);
    if (s) {
        if (n < 0 || n > s->fifo_count) {
            set_local_error(AL_INVALID_VALUE);
        } else if (n > 0) {
            for (int k = 0; k < n; k++) {
                ALuint buf = s->fifo[s->fifo_head];
                int32_t frames = b.buf_frames[QALB_NAME_INDEX(buf)];
                out[k] = buf;
                s->fifo_head = (s->fifo_head + 1) % s->fifo_cap;
                s->fifo_count--;
                s->unqueued_cum++;
                s->unqueued_frames_cum += frames > 0 ? frames : 0;
                s->queued_frames -= frames > 0 ? frames : 0;
            }
            int32_t iv = n;
            send_cmd(QALB_OP_UNQUEUE, name, 0, &iv, 1, NULL, 0);
        }
    }
    STUB_END;
}

/* =====================================================================
   stubs: buffers
   ===================================================================== */

static void AL_APIENTRY b_GenBuffers(ALsizei n, ALuint *out)
{
    STUB_BEGIN;
    uint32_t names[64];
    int made = 0;
    for (int k = 0; k < n; k++) {
        int i = alloc_index(b.buf_used, QALB_MAX_BUFFERS, &b.hint_buf);
        if (!i) {
            set_local_error(AL_OUT_OF_MEMORY);
            break;
        }
        b.buf_frames[i] = 0;
        out[k] = QALB_MAKE_NAME(i, b.gen);
        names[made++] = out[k];
        if (made == q_countof(names)) {
            send_names(QALB_OP_GEN, QALB_OBJ_BUFFER, made, names);
            made = 0;
        }
    }
    send_names(QALB_OP_GEN, QALB_OBJ_BUFFER, made, names);
    STUB_END;
}

static void AL_APIENTRY b_DeleteBuffers(ALsizei n, const ALuint *in)
{
    STUB_BEGIN;
    uint32_t names[64];
    int made = 0;
    for (int k = 0; k < n; k++) {
        if (!in[k])
            continue;
        if (!buf_valid(in[k])) {
            set_local_error(AL_INVALID_NAME);
            continue;
        }
        b.buf_used[QALB_NAME_INDEX(in[k])] = 0;
        names[made++] = in[k];
        if (made == q_countof(names)) {
            send_names(QALB_OP_DELETE, QALB_OBJ_BUFFER, made, names);
            made = 0;
        }
    }
    send_names(QALB_OP_DELETE, QALB_OBJ_BUFFER, made, names);
    STUB_END;
}

static int bytes_per_frame(ALenum fmt)
{
    switch (fmt) {
    case AL_FORMAT_MONO8:           return 1;
    case AL_FORMAT_MONO16:          return 2;
    case AL_FORMAT_STEREO8:         return 2;
    case AL_FORMAT_STEREO16:        return 4;
    case AL_FORMAT_MONO_FLOAT32:    return b.caps.al_float32 ? 4 : 0;
    case AL_FORMAT_STEREO_FLOAT32:  return b.caps.al_float32 ? 8 : 0;
    }
    return 0;
}

static void AL_APIENTRY b_BufferData(ALuint name, ALenum fmt, const ALvoid *data, ALsizei size, ALsizei freq)
{
    STUB_BEGIN;
    int bpf = bytes_per_frame(fmt);
    if (!buf_valid(name)) {
        set_local_error(AL_INVALID_NAME);
    } else if (!bpf || size < 0 || freq <= 0) {
        set_local_error(!bpf ? AL_INVALID_ENUM : AL_INVALID_VALUE);
    } else if (!may_wait() && b.state == B_RUNNING &&
               (int64_t)size + 64 * 1024 + ((int64_t)size / QALB_CHUNK_BYTES + 1) * (int64_t)sizeof(qalb_cmd_t) >
               (int64_t)QALB_RING_BYTES - (b.write - qalb_load64(&b.sh->ring_read))) {
        /* A game frame never waits for ring space.  A sound too large for the
         * free space right now stays silent (recorded), instead of failing
         * the whole 32-bit path; map-load registration uploads may wait. */
        b.buf_frames[QALB_NAME_INDEX(name)] = 0;
        b.uploads_skipped++;
        set_local_error(AL_OUT_OF_MEMORY);
    } else {
        /* Same frames-per-buffer arithmetic the helper uses for offsets; the
         * PCM itself crosses once, in bounded chunks. */
        b.buf_frames[QALB_NAME_INDEX(name)] = size / bpf;
        uint32_t offset = 0;
        do {
            uint32_t chunk = (uint32_t)size - offset;
            if (chunk > QALB_CHUNK_BYTES)
                chunk = QALB_CHUNK_BYTES;
            uint32_t rec = (uint32_t)((sizeof(qalb_cmd_t) + chunk + 7) & ~7u);
            qalb_cmd_t *c = (qalb_cmd_t *)ring_reserve(rec);
            if (!c)
                break;
            memset(c, 0, sizeof(*c));
            c->name = name;
            c->param = (int32_t)chunk;
            c->i[0] = fmt;
            c->i[1] = freq;
            c->i[2] = size;
            c->i[3] = (int32_t)offset;
            if (chunk)
                memcpy(c + 1, (const uint8_t *)data + offset, chunk);
            ring_commit(&c->h, rec, QALB_OP_BUFFER_DATA);
            offset += chunk;
        } while (offset < (uint32_t)size);
    }
    STUB_END;
}

static void AL_APIENTRY b_Bufferiv(ALuint name, ALenum param, const ALint *v)
{
    STUB_BEGIN;
    if (!buf_valid(name))
        set_local_error(AL_INVALID_NAME);
    else if (v)
        send_cmd(QALB_OP_BUFFERIV, name, param, v, 2, NULL, 0);
    STUB_END;
}

/* =====================================================================
   stubs: listener, context, queries
   ===================================================================== */

static void AL_APIENTRY b_Listenerf(ALenum param, ALfloat v)
{
    STUB_BEGIN;
    if (param == AL_GAIN)
        b.listener_gain = v;
    send_cmd(QALB_OP_LISTENERF, 0, param, NULL, 0, &v, 1);
    STUB_END;
}

static void AL_APIENTRY b_Listener3f(ALenum param, ALfloat x, ALfloat y, ALfloat z)
{
    STUB_BEGIN;
    float f[3] = { x, y, z };
    send_cmd(QALB_OP_LISTENER3F, 0, param, NULL, 0, f, 3);
    STUB_END;
}

static void AL_APIENTRY b_Listenerfv(ALenum param, const ALfloat *v)
{
    STUB_BEGIN;
    int n = param == AL_ORIENTATION ? 6 : 3;
    send_cmd(QALB_OP_LISTENERFV, 0, param, NULL, 0, v, n);
    STUB_END;
}

static void AL_APIENTRY b_GetListenerf(ALenum param, ALfloat *v)
{
    if (v)
        *v = param == AL_GAIN ? b.listener_gain : 0.0f;
}

static void AL_APIENTRY b_DistanceModel(ALenum m)
{
    STUB_BEGIN;
    int32_t iv = m;
    send_cmd(QALB_OP_DISTANCE_MODEL, 0, 0, &iv, 1, NULL, 0);
    STUB_END;
}

static void AL_APIENTRY b_Enable(ALenum cap)
{
    int32_t iv = cap;
    send_cmd(QALB_OP_ENABLE, 0, 0, &iv, 1, NULL, 0);
}

static void AL_APIENTRY b_Disable(ALenum cap)
{
    int32_t iv = cap;
    send_cmd(QALB_OP_DISABLE, 0, 0, &iv, 1, NULL, 0);
}

static ALenum AL_APIENTRY b_GetError(void)
{
    ALenum local = b.local_error;
    b.local_error = 0;
    if (!exact_errors() || b.state != B_RUNNING)
        return local;

    /* Exact mode: the driver's own answer for everything issued so far. */
    int64_t seq = send_cmd(QALB_OP_GET_ERROR, 0, 0, NULL, 0, NULL, 0);
    if (!seq)
        return local ? local : AL_INVALID_OPERATION;
    SetEvent(b.wake);
    b.woken_at = b.write;
    int64_t deadline = now_ms() + Cvar_ClampInteger(al_bridge_timeout_ms, 250, 5000);
    while (qalb_load64(&b.sh->reply_seq) < seq) {
        if (b.state != B_RUNNING)
            return local ? local : AL_INVALID_OPERATION;
        int64_t left = deadline - now_ms();
        if (left <= 0) {
            request_failure("the helper did not answer in time");
            return local ? local : AL_INVALID_OPERATION;
        }
        wait_reply((int)min(left, 50));
    }
    if (qalb_load64(&b.sh->reply_seq) != seq) {
        /* One exact request is in flight at a time: any other number is a
         * reply to nothing the client sent. */
        request_failure("the helper sent a malformed reply");
        return local ? local : AL_INVALID_OPERATION;
    }
    ALenum remote = b.sh->reply_value;
    return local ? local : remote;
}

static const ALchar *AL_APIENTRY b_GetString(ALenum param)
{
    switch (param) {
    case AL_VENDOR:     return b.caps.vendor;
    case AL_RENDERER:   return b.caps.renderer;
    case AL_VERSION:    return b.caps.version;
    case AL_EXTENSIONS: return b.caps.extensions;
    }
    set_local_error(AL_INVALID_ENUM);
    return "";
}

static bool token_in(const char *list, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = list; p && *p; ) {
        while (*p == ' ')
            p++;
        const char *e = strchr(p, ' ');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && !Q_strncasecmp(p, name, n))
            return true;
        if (!e)
            break;
        p = e;
    }
    return false;
}

static ALboolean AL_APIENTRY b_IsExtensionPresent(const ALchar *name)
{
    const qalb_caps_t *c = &b.caps;
    if (!name)
        return AL_FALSE;
    /* HF1 round 5 qualification fault "no_float": the driver behaves like the
     * PO's system OpenAL (no float buffers) while its output can be recorded. */
    if (!Q_stricmp(name, "AL_EXT_float32"))
        return c->al_float32 && !(al_bridge_test_fault && !strcmp(al_bridge_test_fault->string, "no_float"));
    if (!Q_stricmp(name, "AL_SOFT_loop_points"))           return c->al_loop_points;
    if (!Q_stricmp(name, "AL_SOFT_source_spatialize"))     return c->al_source_spatialize;
    if (!Q_stricmp(name, "AL_SOFT_direct_channels"))       return c->al_direct_channels;
    if (!Q_stricmp(name, "AL_SOFT_direct_channels_remix")) return c->al_direct_channels_remix;
    if (!Q_stricmp(name, "AL_SOFT_source_resampler"))      return c->al_source_resampler;
    if (!Q_stricmp(name, "AL_EXT_OFFSET"))                 return c->al_ext_offset;
    if (!Q_stricmp(name, "AL_EXT_LINEAR_DISTANCE"))        return c->al_linear_distance;
    return token_in(c->extensions, name);
}

static ALenum AL_APIENTRY b_GetEnumValue(const ALchar *name)
{
    if (name && !strcmp(name, "AL_FILTER_LOWPASS") && b.caps.efx_lowpass)
        return b.caps.enum_filter_lowpass ? b.caps.enum_filter_lowpass : AL_FILTER_LOWPASS;
    return 0;
}

static const ALchar *AL_APIENTRY b_GetStringiSOFT(ALenum param, ALsizei index)
{
    if (param == AL_RESAMPLER_NAME_SOFT && index >= 0 && index < b.caps.num_resamplers)
        return b.caps.resampler_names[index];
    set_local_error(AL_INVALID_VALUE);
    return "";
}

static ALint AL_APIENTRY b_GetInteger(ALenum param)
{
    if (param == AL_NUM_RESAMPLERS_SOFT)
        return b.caps.num_resamplers;
    if (param == AL_DEFAULT_RESAMPLER_SOFT)
        return b.caps.default_resampler;
    set_local_error(AL_INVALID_ENUM);
    return 0;
}

/* =====================================================================
   stubs: EFX (bound only after the helper's functional probe)
   ===================================================================== */

static void fx_gen(int type, int obj, ALsizei n, ALuint *out)
{
    STUB_BEGIN;
    uint32_t names[16];
    int made = 0, hint = 1;
    for (int k = 0; k < n; k++) {
        int i = alloc_index(b.fx_used[type], QALB_MAX_FX, &hint);
        if (!i) {
            set_local_error(AL_OUT_OF_MEMORY);
            break;
        }
        out[k] = QALB_MAKE_NAME(i, b.gen);
        names[made++] = out[k];
        if (made == q_countof(names)) {
            send_names(QALB_OP_GEN, obj, made, names);
            made = 0;
        }
    }
    send_names(QALB_OP_GEN, obj, made, names);
    STUB_END;
}

static void fx_delete(int type, int obj, ALsizei n, const ALuint *in)
{
    STUB_BEGIN;
    uint32_t names[16];
    int made = 0;
    for (int k = 0; k < n; k++) {
        if (!in[k])
            continue;
        if (!fx_valid(type, in[k])) {
            set_local_error(AL_INVALID_NAME);
            continue;
        }
        b.fx_used[type][QALB_NAME_INDEX(in[k])] = 0;
        names[made++] = in[k];
        if (made == q_countof(names)) {
            send_names(QALB_OP_DELETE, obj, made, names);
            made = 0;
        }
    }
    send_names(QALB_OP_DELETE, obj, made, names);
    STUB_END;
}

static void fx_send(int type, int op, ALuint name, ALenum param, const int32_t *iv, int ni, const float *fv, int nf)
{
    STUB_BEGIN;
    if (!fx_valid(type, name))
        set_local_error(AL_INVALID_NAME);
    else
        send_cmd(op, name, param, iv, ni, fv, nf);
    STUB_END;
}

static void AL_APIENTRY b_GenFilters(ALsizei n, ALuint *o) { fx_gen(0, QALB_OBJ_FILTER, n, o); }
static void AL_APIENTRY b_DeleteFilters(ALsizei n, const ALuint *i) { fx_delete(0, QALB_OBJ_FILTER, n, i); }
static void AL_APIENTRY b_Filteri(ALuint f, ALenum p, ALint v) { fx_send(0, QALB_OP_FILTERI, f, p, &v, 1, NULL, 0); }
static void AL_APIENTRY b_Filterf(ALuint f, ALenum p, ALfloat v) { fx_send(0, QALB_OP_FILTERF, f, p, NULL, 0, &v, 1); }
static void AL_APIENTRY b_GenEffects(ALsizei n, ALuint *o) { fx_gen(1, QALB_OBJ_EFFECT, n, o); }
static void AL_APIENTRY b_DeleteEffects(ALsizei n, const ALuint *i) { fx_delete(1, QALB_OBJ_EFFECT, n, i); }
static void AL_APIENTRY b_Effecti(ALuint e, ALenum p, ALint v) { fx_send(1, QALB_OP_EFFECTI, e, p, &v, 1, NULL, 0); }
static void AL_APIENTRY b_Effectf(ALuint e, ALenum p, ALfloat v) { fx_send(1, QALB_OP_EFFECTF, e, p, NULL, 0, &v, 1); }
static void AL_APIENTRY b_Effectfv(ALuint e, ALenum p, const ALfloat *v) { fx_send(1, QALB_OP_EFFECTFV, e, p, NULL, 0, v, 3); }
static void AL_APIENTRY b_GenSlots(ALsizei n, ALuint *o) { fx_gen(2, QALB_OBJ_SLOT, n, o); }
static void AL_APIENTRY b_DeleteSlots(ALsizei n, const ALuint *i) { fx_delete(2, QALB_OBJ_SLOT, n, i); }
static void AL_APIENTRY b_Sloti(ALuint s, ALenum p, ALint v)
{
    if (p == AL_EFFECTSLOT_EFFECT && v && !fx_valid(1, (ALuint)v)) {
        set_local_error(AL_INVALID_NAME);
        return;
    }
    fx_send(2, QALB_OP_SLOTI, s, p, &v, 1, NULL, 0);
}
static void AL_APIENTRY b_Slotf(ALuint s, ALenum p, ALfloat v) { fx_send(2, QALB_OP_SLOTF, s, p, NULL, 0, &v, 1); }

static void *AL_APIENTRY b_GetProcAddress(const ALchar *name)
{
    static const struct { const char *name; void *fn; int need; } table[] = {
        { "alGenFilters", (void *)b_GenFilters, 1 }, { "alDeleteFilters", (void *)b_DeleteFilters, 1 },
        { "alFilteri", (void *)b_Filteri, 1 }, { "alFilterf", (void *)b_Filterf, 1 },
        { "alGenEffects", (void *)b_GenEffects, 2 }, { "alDeleteEffects", (void *)b_DeleteEffects, 2 },
        { "alEffecti", (void *)b_Effecti, 2 }, { "alEffectf", (void *)b_Effectf, 2 },
        { "alEffectfv", (void *)b_Effectfv, 2 },
        { "alGenAuxiliaryEffectSlots", (void *)b_GenSlots, 2 },
        { "alDeleteAuxiliaryEffectSlots", (void *)b_DeleteSlots, 2 },
        { "alAuxiliaryEffectSloti", (void *)b_Sloti, 2 },
        { "alAuxiliaryEffectSlotf", (void *)b_Slotf, 2 },
        { "alGetListenerf", (void *)b_GetListenerf, 0 },
        { "alGetStringiSOFT", (void *)b_GetStringiSOFT, 3 },
        { "alGetInteger", (void *)b_GetInteger, 3 },
    };
    if (!name)
        return NULL;
    for (size_t i = 0; i < q_countof(table); i++) {
        if (strcmp(name, table[i].name))
            continue;
        if (table[i].need == 1 && !b.caps.efx_lowpass)
            return NULL;
        if (table[i].need == 2 && !b.caps.efx_ok)
            return NULL;
        if (table[i].need == 3 && !b.caps.al_source_resampler)
            return NULL;
        return table[i].fn;     // a typed stub in this process, never a child address
    }
    return NULL;
}

/* =====================================================================
   binding
   ===================================================================== */

static void qalb_bind_stubs(void)
{
    const qalb_caps_t *c = &b.caps;
    qalBufferData = b_BufferData;
    qalSource3i = b_Source3i;
    qalBufferiv = b_Bufferiv;
    qalDeleteBuffers = b_DeleteBuffers;
    qalDeleteSources = b_DeleteSources;
    qalDisable = b_Disable;
    qalDistanceModel = b_DistanceModel;
    qalEnable = b_Enable;
    qalGenBuffers = b_GenBuffers;
    qalGenSources = b_GenSources;
    qalGetEnumValue = b_GetEnumValue;
    qalGetError = b_GetError;
    qalGetProcAddress = b_GetProcAddress;
    qalGetSourcef = b_GetSourcef;
    qalGetSourcei = b_GetSourcei;
    qalGetString = b_GetString;
    qalIsExtensionPresent = b_IsExtensionPresent;
    qalListener3f = b_Listener3f;
    qalListenerf = b_Listenerf;
    qalListenerfv = b_Listenerfv;
    qalSource3f = b_Source3f;
    qalSourcePause = b_SourcePause;
    qalSourcePlay = b_SourcePlay;
    qalSourceQueueBuffers = b_SourceQueueBuffers;
    qalSourceStop = b_SourceStop;
    qalSourceUnqueueBuffers = b_SourceUnqueueBuffers;
    qalSourcef = b_Sourcef;
    qalSourcei = b_Sourcei;

    if (c->efx_lowpass) {
        qalGenFilters = b_GenFilters;
        qalDeleteFilters = b_DeleteFilters;
        qalFilteri = b_Filteri;
        qalFilterf = b_Filterf;
    }
    if (c->efx_ok) {
        qalGenEffects = b_GenEffects;
        qalDeleteEffects = b_DeleteEffects;
        qalEffecti = b_Effecti;
        qalEffectf = b_Effectf;
        qalEffectfv = b_Effectfv;
        qalGenAuxiliaryEffectSlots = b_GenSlots;
        qalDeleteAuxiliaryEffectSlots = b_DeleteSlots;
        qalAuxiliaryEffectSloti = b_Sloti;
        qalAuxiliaryEffectSlotf = b_Slotf;
        qal_efx_reverb = c->max_sends >= 1;
        qal_max_sends = c->max_sends;
    }
    qal_hrtf_ext = c->ext_hrtf;
    qal_output_mode_ext = c->ext_output_mode;
    qal_hrtf_status = c->ext_hrtf ? c->hrtf_status : -1;
    qal_output_mode = c->output_mode;
    if (c->al_source_resampler) {
        qal_source_resampler = true;
        qal_num_resamplers = c->num_resamplers;
        qal_default_resampler = c->default_resampler;
        qalGetStringiSOFT = b_GetStringiSOFT;
    }
}

static void qalb_unbind_stubs(void)
{
    qalBufferData = NULL; qalSource3i = NULL; qalBufferiv = NULL; qalDeleteBuffers = NULL;
    qalDeleteSources = NULL; qalDisable = NULL; qalDistanceModel = NULL; qalEnable = NULL;
    qalGenBuffers = NULL; qalGenSources = NULL; qalGetEnumValue = NULL; qalGetError = NULL;
    qalGetProcAddress = NULL; qalGetSourcef = NULL; qalGetSourcei = NULL; qalGetString = NULL;
    qalIsExtensionPresent = NULL; qalListener3f = NULL; qalListenerf = NULL; qalListenerfv = NULL;
    qalSource3f = NULL; qalSourcePause = NULL; qalSourcePlay = NULL; qalSourceQueueBuffers = NULL;
    qalSourceStop = NULL; qalSourceUnqueueBuffers = NULL; qalSourcef = NULL; qalSourcei = NULL;
    qalGenFilters = NULL; qalDeleteFilters = NULL; qalFilteri = NULL; qalFilterf = NULL;
    qalGenEffects = NULL; qalDeleteEffects = NULL; qalEffecti = NULL; qalEffectf = NULL; qalEffectfv = NULL;
    qalGenAuxiliaryEffectSlots = NULL; qalDeleteAuxiliaryEffectSlots = NULL;
    qalAuxiliaryEffectSloti = NULL; qalAuxiliaryEffectSlotf = NULL;
    qalGetStringiSOFT = NULL;
}

/* =====================================================================
   frame, facade additions
   ===================================================================== */

void QALB_EndFrame(void)
{
    if (b.state != B_RUNNING)
        return;
    b.endframe_calls++;
    if (b.ctl_gain_main_thread && __atomic_exchange_n(&b.ctl_gain_pending, 0, __ATOMIC_ACQ_REL)) {
        qalb_store64(&b.sh->gain_slot, qalb_load64(&b.ctl_gain_slot));
        __atomic_fetch_add(&b.sh->gain_gen, 1, __ATOMIC_RELEASE);
    }
    wake_helper();
    int64_t us = qpc_us(b.frame_cost_qpc);
    b.frame_cost_qpc = 0;
    if (b.frame_had_wait) {
        /* init/registration frames include bounded waits by design; the
         * per-frame transport cost is measured on frames without any. */
        b.frame_had_wait = false;
        b.frames_with_wait++;
        return;
    }
    static const int64_t edges[7] = { 25, 50, 100, 200, 500, 1000, 2000 };
    int k = 0;
    while (k < 7 && us >= edges[k])
        k++;
    b.frame_hist[k]++;
    b.frames++;
    if (us > b.frame_cost_max_us)
        b.frame_cost_max_us = us;
}

/* True while the 32-bit helper is the engine's OpenAL (bound stubs).  A helper
 * that is only listing devices, or one that failed, is not the backend: the
 * native provider keeps every call (Fable review B2). */
static bool bridge_is_backend(void)
{
    return QAL_Active()->kind == QAL_KIND_BRIDGE;
}

/* HF1 round 6: both calls below come from AL_AcceptSources, which runs INSIDE
 * QALB_Init before it marks the helper as the active backend
 * (active->kind = QAL_KIND_BRIDGE follows a successful accept).  Asking
 * bridge_is_backend() there made both silent no-ops on a first start, so the
 * round-5 capacity never took effect.  What decides is whether the transport's
 * stubs serve the engine's OpenAL calls right now. */
static bool bridge_serves_calls(void)
{
    return qalGenSources == b_GenSources;
}

void QAL_ForgetFailedSource(ALuint name)
{
    if (!bridge_serves_calls() || !name)
        return;
    uint32_t i = QALB_NAME_INDEX(name);
    if (i >= QALB_MAX_SOURCES || QALB_NAME_GEN(name) != b.gen || !b.src[i].used || b.src[i].name != name)
        return;
    free(b.src[i].fifo);
    memset(&b.src[i], 0, sizeof(b.src[i]));
}

void QAL_NoteSourceCapacity(int count)
{
    if (bridge_serves_calls())
        b_src_capacity = count > 0 ? count : 0;
}

void QAL_SetStreamGain(ALuint src, ALfloat gain)
{
    if (!bridge_is_backend()) {
        if (qalSourcef)
            qalSourcef(src, AL_GAIN, gain);
        return;
    }
    if (b.state == B_RUNNING) {
        /* Any thread: one atomic slot + a wake; never the main-thread ring. */
        uint32_t bits;
        memcpy(&bits, &gain, sizeof(bits));
        if (b.ctl_gain_main_thread) {
            qalb_store64(&b.ctl_gain_slot, (int64_t)(((uint64_t)src << 32) | bits));
            __atomic_store_n(&b.ctl_gain_pending, 1, __ATOMIC_RELEASE);
            return;
        }
        qalb_store64(&b.sh->gain_slot, (int64_t)(((uint64_t)src << 32) | bits));
        __atomic_fetch_add(&b.sh->gain_gen, 1, __ATOMIC_RELEASE);
        SetEvent(b.wake);
        return;
    }
    /* the bound helper failed: nothing to set until the restart */
}

double QALB_QpcMs(void)
{
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

void QAL_CopySampleOffset(ALuint from, ALuint to)
{
    if (bridge_is_backend()) {
        if (b.state == B_RUNNING && src_of(from) && src_of(to)) {
            int32_t iv = (int32_t)to;
            send_cmd(QALB_OP_COPY_OFFSET, from, 0, &iv, 1, NULL, 0);
        }
        return;
    }
    ALfloat offset = 0;
    qalGetSourcef(from, AL_SAMPLE_OFFSET, &offset);
    qalSourcef(to, AL_SAMPLE_OFFSET, offset);
}

/* =====================================================================
   commands and diagnostics
   ===================================================================== */

static void QALB_Refresh_f(void)
{
    if (S_ServerControlCommandRefused())
        return;     // "Servers cannot control sound"
    if (!al_bridge_device)
        QALB_RegisterCvars();
    if (Cvar_VariableInteger("al_provider") != 3) {
        Com_Printf("The 32-bit device list is available when the 32-bit driver is selected.\n");
        return;
    }
    if (b.state == B_OFF) {
        b.want_open = false;
        start_helper();     // explicit action: start the helper for its list only
        b.enum_print = true;
        Com_Printf("Starting the 32-bit audio helper to list its devices...\n");
        return;
    }
    if (b.sh && b.state != B_FAILED) {
        qalb_store32(&b.sh->enum_request, ++b.enum_request);
        b.enum_print = true;
        SetEvent(b.wake);
    } else {
        Com_Printf("The 32-bit helper is not running; use \"Retry 32-bit sound\" first.\n");
    }
}

static void QALB_Defaults_f(void)
{
    if (S_ServerControlCommandRefused())
        return;     // "Servers cannot control sound"
    if (!al_bridge_device)
        QALB_RegisterCvars();
    /* The five saved 32-bit settings (review section 5); never the driver
     * choice or any other sound preference.  The log switch is session-only
     * and never saved, so it is not a setting to restore. */
    Cvar_Reset(al_bridge_device);
    Cvar_Reset(al_bridge_fallback);
    Cvar_Reset(al_bridge_update_ms);
    Cvar_Reset(al_bridge_start_timeout_ms);
    Cvar_Reset(al_bridge_timeout_ms);
    Com_Printf("32-bit audio settings restored to defaults.\n");
}

void QALB_PrintInfo(void (*print)(const char *fmt, ...))
{
    print("32-bit helper: %s", QALB_StateName());
    if (b.pid)
        print(" (pid %lu)", (unsigned long)b.pid);
    print("\n");
    if (b.state == B_FAILED || b.fail_reason[0])
        print("  last failure: %s\n", b.fail_reason[0] ? b.fail_reason : "none");
    if (!b.sh)
        return;
    const qalb_stats_t *s = &b.sh->stats;
    print("  protocol %d, helper module %s [%s]\n", QALB_PROTO_VERSION,
          b.sh->caps.module_path[0] ? b.sh->caps.module_path : "?", b.sh->caps.module_version);
    print("  commands %lld in %lld batches, %lld publications, %lld wakeups\n",
          (long long)s->commands, (long long)s->batches, (long long)s->publishes, (long long)s->wakeups);
    if (s->lat_count) {
        print("  dispatch latency: mean %.2f ms, max %.2f ms over %lld commands\n",
              (double)s->lat_sum_us / s->lat_count / 1000.0, s->lat_max_us / 1000.0, (long long)s->lat_count);
        print("  dispatch histogram (<0.25/0.5/1/2/3/5/7.5/10/15/20/50/more ms):");
        for (int i = 0; i < QALB_LAT_BUCKETS; i++)
            print(" %lld", (long long)s->lat_hist[i]);
        print("\n");
    }
    print("  driver errors %lld (%lld of them answered to the game's own error check, as without the helper); "
          "client local errors %lld; mirror answers %lld, predictions %lld; uploads skipped %lld\n",
          (long long)s->driver_errors, (long long)s->errors_returned, (long long)b.local_errors,
          (long long)b.mirror_hits, (long long)b.predictions, (long long)b.uploads_skipped);
    print("  exact-mode waits %lld (longest %.2f ms); waits in game frames %lld\n",
          (long long)b.exact_waits, b.exact_wait_us_max / 1000.0, (long long)b.frame_waits);
    if (b.frames) {
        print("  main-thread transport cost per frame (<25/50/100/200/500/1000/2000/more us):");
        for (int i = 0; i < 8; i++)
            print(" %lld", (long long)b.frame_hist[i]);
        print("; max %lld us over %lld frames (+%lld frames with waits; %lld sound updates)\n",
              (long long)b.frame_cost_max_us, (long long)b.frames, (long long)b.frames_with_wait,
              (long long)b.endframe_calls);
    }
    if (b.state == B_RUNNING && b.bound_tick) {
        /* What the measurement really ran at (an unfocused or menu window is
         * paced at 60 fps by CL_UpdateFrameTimes whatever cl_maxfps says). */
        double secs = (now_ms() - b.bound_tick) / 1000.0;
        if (secs > 0)
            print("  sound updates since the device opened: %lld in %.1f s = %.1f per second\n",
                  (long long)b.endframe_calls, secs, b.endframe_calls / secs);
    }
    if (b.proc) {
        FILETIME created, exited, kernel, user, now;
        if (GetProcessTimes(b.proc, &created, &exited, &kernel, &user)) {
            GetSystemTimeAsFileTime(&now);
            ULARGE_INTEGER k = { .LowPart = kernel.dwLowDateTime, .HighPart = kernel.dwHighDateTime };
            ULARGE_INTEGER u = { .LowPart = user.dwLowDateTime, .HighPart = user.dwHighDateTime };
            ULARGE_INTEGER c = { .LowPart = created.dwLowDateTime, .HighPart = created.dwHighDateTime };
            ULARGE_INTEGER t = { .LowPart = now.dwLowDateTime, .HighPart = now.dwHighDateTime };
            double cpu = (k.QuadPart + u.QuadPart) / 1e7, alive = (t.QuadPart - c.QuadPart) / 1e7;
            print("  helper CPU: %.2f s in %.1f s alive = %.2f %% of one core (update period %d ms)\n",
                  cpu, alive, alive > 0 ? 100.0 * cpu / alive : 0.0, b.sh ? (int)b.sh->update_ms : 0);
        }
    }
    print("  ring high-water %lld of %u bytes (context 0x%x); in game frames %lld bytes; stream gain updates %lld "
          "(longest time between two, idle periods included: %.1f ms)\n",
          (long long)b.ring_high_water, QALB_RING_BYTES, b.ring_high_water_ctx, (long long)b.ring_high_water_game,
          (long long)s->gain_applied, s->gain_max_gap_us / 1000.0);
    int32_t n = qalb_load32(&b.sh->error_count);
    for (int32_t i = n > 8 ? n - 8 : 0; i < n; i++) {
        const qalb_errrec_t *e = &b.sh->errors[i % QALB_MAX_ERRORS];
        print("  error #%d: record %lld op %d -> 0x%x (object %08x, param 0x%x)\n",
              (int)i + 1, (long long)e->seq, (int)e->op, (unsigned)e->error, (unsigned)e->name, (unsigned)e->param);
    }
}

static void print_console(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    Q_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    Com_Printf("%s", buf);
}

static void QALB_Info_f(void)
{
    QALB_PrintInfo(print_console);
}

#else /* !_WIN32 */

void QALB_RegisterCvars(void) {}
int QALB_Init(qal_accept_t accept, qal_active_t *active, char *err, size_t errlen)
{
    (void)accept;
    (void)active;
    Q_strlcpy(err, "the 32-bit audio helper exists only on Windows", errlen);
    return QAL_RESULT_FAIL;
}
void QALB_Unbind(void) {}
void QALB_Stop(void) {}
bool QALB_Service(void) { return false; }
void QALB_EndFrame(void) {}
double QALB_QpcMs(void) { return Sys_Milliseconds(); }
bool QALB_FallbackEnabled(void) { return true; }
const char *QALB_RequestedDevice(void) { return ""; }
const char *QALB_WantedDevice(void) { return ""; }
const char *QALB_DeviceList(void) { return NULL; }
int QALB_SampleRate(void) { return 0; }
bool QALB_Running(void) { return false; }
unsigned QALB_FailedAtMs(void) { return 0; }
const char *QALB_StateName(void) { return "unsupported"; }
void QALB_PrintInfo(void (*print)(const char *fmt, ...)) { (void)print; }
void QAL_EndInit(void) {}
void QAL_ForgetFailedSource(ALuint name) { (void)name; }
void QAL_NoteSourceCapacity(int count) { (void)count; }

void QAL_SetStreamGain(ALuint src, ALfloat gain)
{
    qalSourcef(src, AL_GAIN, gain);
}

void QAL_CopySampleOffset(ALuint from, ALuint to)
{
    ALfloat offset = 0;
    qalGetSourcef(from, AL_SAMPLE_OFFSET, &offset);
    qalSourcef(to, AL_SAMPLE_OFFSET, offset);
}

#endif
