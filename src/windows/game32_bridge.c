/*
 * Q2PRO-X 2026-06-22 — Win64 -> Win32 game-DLL bridge, engine side.
 *
 * Spawns the 32-bit helper (baseq2/q2pro-x/utils/q2pro-x-bridge32.exe) under WOW64 with a Job
 * Object (KILL_ON_JOB_CLOSE) + two inherited anonymous pipes, then either just
 * handshakes (Probe, Phase 1 diagnostics) or keeps it alive and returns a proxy
 * game_export_t whose entry points marshal to the 32-bit game (Load, Phase 2).
 *
 * The proxy edicts live here in the 64-bit process (the engine reads them); the
 * REAL 32-bit edicts live in the helper. Entities cross the boundary as int32
 * indices only. Phase 2 wires the call marshalling + import dispatch + Init;
 * the batched public-edict state sync is filled out in Phase 3.
 */
#include "client.h"     /* engine umbrella: windows.h, Com_Printf, types */
#include "shared/game.h" /* game_import_t / game_export_t / edict_t (engine config) */
#include "common/msg.h"
#include "common/pmove.h"

#include "../server/game32_bridge.h"
#include "../server/game32_bridge_proto.h"

#ifdef _WIN64

_Static_assert(MAX_ENT_CLUSTERS == Q2X_G32_MAX_CLUSTERS, "bridge cluster count mismatch");
_Static_assert(sizeof(q2x_g32_pmove_old_t) <= Q2X_G32_STRMAX, "bridge pmove payload too large");

#ifndef PACKED_BSP
#define PACKED_BSP 31   /* inc/common/protocol.h: packed entity_state_t.solid for bmodels */
#endif

/* ===================== raw pipe IO ===================== */
static bool g32_write_full(HANDLE h, const void *buf, DWORD n)
{
    const char *p = (const char *)buf;
    while (n) { DWORD wr = 0; if (!WriteFile(h, p, n, &wr, NULL) || wr == 0) return false; p += wr; n -= wr; }
    return true;
}
static bool g32_read_full(HANDLE h, void *buf, DWORD n)
{
    char *p = (char *)buf;
    while (n) { DWORD got = 0; if (!ReadFile(h, p, n, &got, NULL) || got == 0) return false; p += got; n -= got; }
    return true;
}
static bool g32_send(HANDLE h, uint16_t type, const void *payload, uint32_t len)
{
    q2x_g32_msghdr_t hdr; hdr.magic = Q2X_G32_MAGIC; hdr.type = type; hdr._pad = 0; hdr.length = len;
    if (!g32_write_full(h, &hdr, sizeof(hdr))) return false;
    if (len && !g32_write_full(h, payload, len)) return false;
    return true;
}

static bool g32_helper_path(char *out, size_t out_size)
{
    char exe[MAX_OSPATH];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (n == 0 || n >= sizeof(exe)) return false;
    char *slash = strrchr(exe, '\\');
    if (!slash) slash = strrchr(exe, '/');
    if (slash) slash[1] = 0; else exe[0] = 0;
    return Q_concat(out, out_size, exe, "baseq2", PATH_SEP_STRING,
                    "q2pro-x", PATH_SEP_STRING, "utils", PATH_SEP_STRING,
                    "q2pro-x-bridge32.exe") < out_size;
}

/* ===================== spawn + handshake ===================== */
typedef struct {
    HANDLE a_write;   /* engine -> helper */
    HANDLE b_read;    /* helper -> engine */
    HANDLE proc, job;
} g32_pipes_t;

static void g32_close_pipes(g32_pipes_t *p, bool kill)
{
    if (p->proc) {
        if (kill && WaitForSingleObject(p->proc, 300) != WAIT_OBJECT_0)
            TerminateProcess(p->proc, 1);
        CloseHandle(p->proc);
    }
    if (p->job)    CloseHandle(p->job);
    if (p->a_write) CloseHandle(p->a_write);
    if (p->b_read)  CloseHandle(p->b_read);
    memset(p, 0, sizeof(*p));
}

/* Spawn the helper, send HELLO, read READY. Fills `p` (caller owns teardown) and
 * `ready`. Returns true on a complete handshake (check ready->ok for DLL load). */
static bool g32_spawn(const char *dll_path, int timeout_ms, int debug,
                      g32_pipes_t *p, q2x_g32_ready_t *ready, char *err, size_t errlen)
{
    memset(p, 0, sizeof(*p));
    memset(ready, 0, sizeof(*ready));

    char helper[MAX_OSPATH];
    if (!g32_helper_path(helper, sizeof(helper)) || os_access(helper, X_OK) != 0) {
        Q_snprintf(err, errlen,
                   "helper baseq2/q2pro-x/utils/q2pro-x-bridge32.exe not found");
        return false;
    }

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE a_read = NULL, a_write = NULL, b_read = NULL, b_write = NULL;
    if (!CreatePipe(&a_read, &a_write, &sa, 0) || !CreatePipe(&b_read, &b_write, &sa, 0)) {
        Q_strlcpy(err, "CreatePipe failed", errlen);
        if (a_read) CloseHandle(a_read); if (a_write) CloseHandle(a_write);
        if (b_read) CloseHandle(b_read); if (b_write) CloseHandle(b_write);
        return false;
    }
    SetHandleInformation(a_write, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(b_read,  HANDLE_FLAG_INHERIT, 0);

    HANDLE job = CreateJobObjectA(NULL, NULL);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = { 0 };
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    char cwd[MAX_OSPATH];
    if (!GetCurrentDirectoryA(sizeof(cwd), cwd)) cwd[0] = 0;

    char cmd[2048];
    Q_snprintf(cmd, sizeof(cmd),
               "\"%s\" --dll \"%s\" --read-handle %llu --write-handle %llu --working-dir \"%s\"%s",
               helper, dll_path, (unsigned long long)(uintptr_t)a_read,
               (unsigned long long)(uintptr_t)b_write, cwd, debug ? " --debug" : "");

    STARTUPINFOA si = { sizeof(si) };
    PROCESS_INFORMATION pi = { 0 };
    if (!CreateProcessA(helper, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        Q_snprintf(err, errlen, "CreateProcess failed (err %lu)", (unsigned long)GetLastError());
        if (job) CloseHandle(job);
        CloseHandle(a_read); CloseHandle(a_write); CloseHandle(b_read); CloseHandle(b_write);
        return false;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(a_read);  /* helper owns these now */
    CloseHandle(b_write);

    p->a_write = a_write; p->b_read = b_read; p->proc = pi.hProcess; p->job = job;

    if (debug)
        Com_Printf("game32 bridge: spawned helper pid %lu for %s\n",
                   (unsigned long)pi.dwProcessId, dll_path);

    /* HELLO */
    q2x_g32_hello_t hello; memset(&hello, 0, sizeof(hello));
    hello.proto_version = Q2X_G32_PROTO_VERSION;
    Q_strlcpy(hello.token, "q2x", sizeof(hello.token));
    Q_strlcpy(hello.dll_path, dll_path, sizeof(hello.dll_path));
    if (!g32_send(a_write, Q2X_G32_MSG_HELLO, &hello, sizeof(hello))) {
        Q_strlcpy(err, "failed to send HELLO", errlen);
        return false;
    }

    /* bounded wait for READY */
    const DWORD need = (DWORD)(sizeof(q2x_g32_msghdr_t) + sizeof(q2x_g32_ready_t));
    DWORD start = GetTickCount();
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(b_read, NULL, 0, NULL, &avail, NULL)) { Q_strlcpy(err, "helper pipe closed before READY", errlen); return false; }
        if (avail >= need) break;
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) { Q_strlcpy(err, "helper exited before READY", errlen); return false; }
        if (GetTickCount() - start > (DWORD)(timeout_ms > 0 ? timeout_ms : 5000)) { Q_strlcpy(err, "handshake timed out", errlen); return false; }
        Sleep(2);
    }

    q2x_g32_msghdr_t hdr;
    if (!g32_read_full(b_read, &hdr, sizeof(hdr)) || hdr.magic != Q2X_G32_MAGIC
     || hdr.type != Q2X_G32_MSG_READY || hdr.length != sizeof(*ready)
     || !g32_read_full(b_read, ready, sizeof(*ready))) {
        Q_strlcpy(err, "malformed READY from helper", errlen);
        return false;
    }
    if (ready->proto_version != Q2X_G32_PROTO_VERSION) {
        Q_strlcpy(err, "bridge protocol version mismatch", errlen);
        return false;
    }
    return true;
}

/* ===================== Phase 1 probe (diagnostics) ===================== */
bool SV_Game32Bridge_Probe(const char *dll_path, int timeout_ms, int debug,
                           sv_game32_handshake_t *out)
{
    memset(out, 0, sizeof(*out));
    g32_pipes_t p; q2x_g32_ready_t ready;
    if (!g32_spawn(dll_path, timeout_ms, debug, &p, &ready, out->error, sizeof(out->error))) {
        g32_close_pipes(&p, true);
        return false;
    }
    out->ok = ready.ok; out->game_api_version = ready.game_api_version;
    out->edict_size32 = ready.edict_size32; out->max_edicts32 = ready.max_edicts32;
    if (!ready.ok) Q_strlcpy(out->error, ready.error[0] ? ready.error : "helper reported failure", sizeof(out->error));
    /* probe-only: shut the helper down */
    q2x_g32_msghdr_t sh = { Q2X_G32_MAGIC, Q2X_G32_MSG_SHUTDOWN, 0, 0 };
    g32_write_full(p.a_write, &sh, sizeof(sh));
    WaitForSingleObject(p.proc, 800);
    g32_close_pipes(&p, true);
    return out->ok != 0;
}

/* ===================== Phase 2 persistent bridge ===================== */
typedef struct { edict_t e; gclient_old_t client_old; } game32_proxy_edict_t;

static struct {
    g32_pipes_t   pipes;
    bool          active;
    int           debug;
    game_import_t imp;          /* engine import table (PF_* etc.) */
    game_export_t proxy;        /* returned to the server as `ge` */
    game32_proxy_edict_t *edicts;
    int           max_edicts;
    bool          shutting_down;  /* suppress Com_Error on call failure during teardown */
} g_br;

/* ---- timing / IPC counters (perf gate + game32_bridge_info) ---- */
static struct {
    double   freq;             /* QPC ticks per ms */
    double   rf_last, rf_max, rf_sum;   /* RunFrame wall-clock, ms */
    double   ct_last, ct_max, ct_sum;   /* ClientThink wall-clock, ms */
    uint64_t rf_count;
    uint64_t ct_count;
    uint64_t ipc_calls;        /* total nested CALL_ENGINE round-trips */
    uint64_t ipc_frame;        /* CALL_ENGINE in the current game call */
    uint64_t rf_ipc_sum;       /* sum of ipc_frame over RunFrames (for avg) */
    uint64_t ct_ipc_sum;       /* sum of ipc_frame over ClientThinks (for avg) */
    uint64_t sync_bytes;       /* total snapshot bytes received */
    uint64_t game_calls;
} g_stats;

static double g32_now_ms(void)
{
    LARGE_INTEGER c;
    if (g_stats.freq <= 0) {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_stats.freq = (double)f.QuadPart / 1000.0;
    }
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / g_stats.freq;
}

static edict_t *g32_proxy_ent(int i)
{
    if (i < 0 || !g_br.edicts || i >= g_br.max_edicts) return NULL;
    return &g_br.edicts[i].e;
}
static int g32_proxy_index(const edict_t *e)
{
    if (!e || !g_br.edicts) return Q2X_G32_ENTNULL;
    return (int)((const game32_proxy_edict_t *)e - g_br.edicts);
}
static void wv(const q2x_vec3 *w, vec3_t v) { v[0] = w->x; v[1] = w->y; v[2] = w->z; }
static void vw(const vec3_t v, q2x_vec3 *w) { w->x = v[0]; w->y = v[1]; w->z = v[2]; }

static void g32_reconcile_client_origin(game32_proxy_edict_t *pr)
{
    edict_t *pe = &pr->e;
    gclient_old_t *cl = &pr->client_old;
    vec3_t ps_origin;

    /* For a bridged old-API client, the player_state prefix is the value the
    * 64-bit server packs into frame->ps and the client renders as the camera.
     * Keep the proxy entity origin consistent with that authoritative network
     * origin.  This also covers legacy mods whose pusher/Pmove path updates the
     * ps prefix before the public edict origin we mirror into the proxy. */
    for (int k = 0; k < 3; k++)
        ps_origin[k] = SHORT2COORD(cl->ps.pmove.origin[k]);
    if (VectorCompare(ps_origin, vec3_origin) && !VectorCompare(pe->s.origin, vec3_origin))
        return;
    VectorCopy(ps_origin, pe->s.origin);
}

static int g32_pm_passent = Q2X_G32_ENTNULL;
static int g32_pm_clipmask = MASK_PLAYERSOLID;

static trace_t q_gameabi g32_pmove_trace(const vec3_t start, const vec3_t mins,
                                         const vec3_t maxs, const vec3_t end)
{
    return g_br.imp.trace(start, mins, maxs, end, g32_proxy_ent(g32_pm_passent),
                          g32_pm_clipmask);
}

static int g32_pmove_pointcontents(const vec3_t point)
{
    return g_br.imp.pointcontents(point);
}

void SV_Game32Bridge_DebugPackedClientFrame(const void *edict, const void *packed_ps)
{
    if (!g_br.active || !g_br.debug || !g_br.edicts || !edict || !packed_ps)
        return;

    const edict_t *e = (const edict_t *)edict;
    int idx = g32_proxy_index(e);
    if (idx <= 0 || idx >= g_br.max_edicts || !e->client)
        return;

    const player_packed_t *ps = (const player_packed_t *)packed_ps;
    const gclient_old_t *cl = (const gclient_old_t *)e->client;
    static int last_z[MAX_CLIENTS];
    static uint64_t last_frame[MAX_CLIENTS];
    int slot = idx - 1;
    if (slot < 0 || slot >= MAX_CLIENTS)
        return;

    int z = ps->pmove.origin[2];
    int dz = z - last_z[slot];
    if (last_frame[slot] != g_stats.rf_count && abs(dz) >= 8) {
        Com_Printf("[g32 packframe] rf=%llu e%d s.z=%.1f clientps.z=%.1f packed.z=%.1f dz=%d\n",
                   (unsigned long long)g_stats.rf_count, idx, e->s.origin[2],
                   SHORT2COORD(cl->ps.pmove.origin[2]),
                   SHORT2COORD(ps->pmove.origin[2]), dz);
        last_frame[slot] = g_stats.rf_count;
    }
    last_z[slot] = z;
}

/* Service one nested gi.* import requested by the running game. */
static void g32_handle_engine_call(const q2x_g32_engcall_t *c, q2x_g32_engret_t *r)
{
    memset(r, 0, sizeof(*r));
    game_import_t *gi = &g_br.imp;
    switch (c->op) {
    case Q2X_G32_ENG_BPRINTF:       gi->bprintf(c->i0, "%s", c->s0); break;
    case Q2X_G32_ENG_DPRINTF:       gi->dprintf("%s", c->s0); break;
    case Q2X_G32_ENG_CPRINTF:       gi->cprintf(g32_proxy_ent(c->ent), c->i0, "%s", c->s0); break;
    case Q2X_G32_ENG_CENTERPRINTF:  gi->centerprintf(g32_proxy_ent(c->ent), "%s", c->s0); break;
    case Q2X_G32_ENG_SOUND:         gi->sound(g32_proxy_ent(c->ent), c->i0, c->i1, c->f0, c->f1, c->f2); break;
    case Q2X_G32_ENG_POSITIONED_SOUND: { vec3_t o; wv(&c->v0, o); gi->positioned_sound(o, g32_proxy_ent(c->ent), c->i0, c->i1, c->f0, c->f1, c->f2); } break;
    case Q2X_G32_ENG_CONFIGSTRING:  gi->configstring(c->i0, c->s0); break;
    case Q2X_G32_ENG_ERROR:         gi->error("%s", c->s0); break;   /* ERR_DROP (noreturn) */
    case Q2X_G32_ENG_MODELINDEX:    r->iret = gi->modelindex(c->s0); break;
    case Q2X_G32_ENG_SOUNDINDEX:    r->iret = gi->soundindex(c->s0); break;
    case Q2X_G32_ENG_IMAGEINDEX:    r->iret = gi->imageindex(c->s0); break;
    case Q2X_G32_ENG_SETMODEL: {
        edict_t *pe = g32_proxy_ent(c->ent);
        if (pe) {
            gi->setmodel(pe, c->s0);
            /* setmodel mutates the edict (modelindex + bmodel bounds); ship them
             * back so the helper's real edict matches (the snapshot would
             * otherwise overwrite the proxy with the helper's stale values).
             * Reuse engret trace vecs: endpos=mins, plane_normal=maxs. */
            r->iret = pe->s.modelindex;
            vw(pe->mins, &r->trace.endpos);
            vw(pe->maxs, &r->trace.plane_normal);
        }
    } break;
    case Q2X_G32_ENG_TRACE: {
        vec3_t s, mn, mx, e; wv(&c->v0, s); wv(&c->v1, mn); wv(&c->v2, mx); wv(&c->v3, e);
        trace_t tr = gi->trace(s, mn, mx, e, g32_proxy_ent(c->ent), c->i0);
        r->trace.allsolid = tr.allsolid; r->trace.startsolid = tr.startsolid; r->trace.fraction = tr.fraction;
        vw(tr.endpos, &r->trace.endpos); vw(tr.plane.normal, &r->trace.plane_normal);
        r->trace.plane_dist = tr.plane.dist; r->trace.plane_type = tr.plane.type; r->trace.plane_signbits = tr.plane.signbits;
        r->trace.contents = tr.contents;
        if (tr.surface) { r->trace.surf_known = 1; Q_strlcpy(r->trace.surf_name, tr.surface->name, sizeof(r->trace.surf_name)); r->trace.surf_flags = tr.surface->flags; r->trace.surf_value = tr.surface->value; }
        r->trace.ent = g32_proxy_index(tr.ent);
    } break;
    case Q2X_G32_ENG_POINTCONTENTS: { vec3_t p; wv(&c->v0, p); r->iret = gi->pointcontents(p); } break;
    case Q2X_G32_ENG_INPVS: { vec3_t a, b; wv(&c->v0, a); wv(&c->v1, b); r->iret = gi->inPVS(a, b); } break;
    case Q2X_G32_ENG_INPHS: { vec3_t a, b; wv(&c->v0, a); wv(&c->v1, b); r->iret = gi->inPHS(a, b); } break;
    case Q2X_G32_ENG_SETAREAPORTALSTATE: gi->SetAreaPortalState(c->i0, c->i1); break;
    case Q2X_G32_ENG_AREASCONNECTED: r->iret = gi->AreasConnected(c->i0, c->i1); break;
    case Q2X_G32_ENG_LINKENTITY: {
        edict_t *pe = g32_proxy_ent(c->ent);
        if (pe) {
            /* push the fields the engine links from (helper sends them with the
             * call); the rest of the public state rides the post-call snapshot. */
            wv(&c->v0, pe->s.origin);
            wv(&c->v1, pe->mins);
            wv(&c->v2, pe->maxs);
            pe->solid = c->i0;
            pe->svflags = c->i1;
            pe->inuse = c->i2;   /* must be set: SV_LinkEdict early-returns if !inuse
                                  * (the snapshot that sets inuse runs after this) */
            pe->clipmask = c->i3;
            pe->owner = (c->ent2 >= 0 && c->ent2 < g_br.max_edicts)
                      ? &g_br.edicts[c->ent2].e : NULL;
            gi->linkentity(pe);
            /* full link-owned writeback (see contract table). s.solid is the packed
             * solid the CLIENT uses for vertical-mover prediction — must round-trip,
             * else the helper snapshot overwrites the proxy's s.solid with 0. */
            r->link.s_solid     = pe->s.solid;
            r->link.linkcount   = pe->linkcount;
            r->link.areanum     = pe->areanum;
            r->link.areanum2    = pe->areanum2;
            r->link.num_clusters = pe->num_clusters;
            r->link.headnode    = pe->headnode;
            for (int k = 0; k < Q2X_G32_MAX_CLUSTERS && k < MAX_ENT_CLUSTERS; k++)
                r->link.clusternums[k] = pe->clusternums[k];
            vw(pe->s.old_origin, &r->link.s_old_origin);
            vw(pe->absmin, &r->link.absmin);
            vw(pe->absmax, &r->link.absmax);
            vw(pe->size,   &r->link.size);
            if (g_br.debug && pe->solid == SOLID_BSP && pe->s.solid != PACKED_BSP)
                Com_Printf("  [g32 contract] SOLID_BSP e%d but s.solid=%d (expected PACKED_BSP=%d)\n",
                           c->ent, pe->s.solid, PACKED_BSP);
        }
    } break;
    case Q2X_G32_ENG_UNLINKENTITY: { edict_t *pe = g32_proxy_ent(c->ent); if (pe) gi->unlinkentity(pe); } break;
    case Q2X_G32_ENG_BOXEDICTS: {
        vec3_t mn, mx; wv(&c->v0, mn); wv(&c->v1, mx);
        edict_t *list[64]; int mc = c->i0; if (mc > 64) mc = 64; if (mc < 0) mc = 0;
        int n = gi->BoxEdicts(mn, mx, list, mc, c->i1);
        if (n > mc) n = mc; r->count = n;
        for (int i = 0; i < n; i++) r->ents[i] = g32_proxy_index(list[i]);
    } break;
    case Q2X_G32_ENG_MULTICAST: { vec3_t o; wv(&c->v0, o); gi->multicast(o, c->i0); } break;
    case Q2X_G32_ENG_UNICAST:   gi->unicast(g32_proxy_ent(c->ent), c->i0); break;
    case Q2X_G32_ENG_WRITECHAR:  gi->WriteChar(c->i0); break;
    case Q2X_G32_ENG_WRITEBYTE:  gi->WriteByte(c->i0); break;
    case Q2X_G32_ENG_WRITESHORT: gi->WriteShort(c->i0); break;
    case Q2X_G32_ENG_WRITELONG:  gi->WriteLong(c->i0); break;
    case Q2X_G32_ENG_WRITEFLOAT: gi->WriteFloat(c->f0); break;
    case Q2X_G32_ENG_WRITESTRING: gi->WriteString(c->s0); break;
    case Q2X_G32_ENG_WRITEPOSITION: { vec3_t p; wv(&c->v0, p); gi->WritePosition(p); } break;
    case Q2X_G32_ENG_WRITEDIR: { vec3_t p; wv(&c->v0, p); gi->WriteDir(p); } break;
    case Q2X_G32_ENG_WRITEANGLE: gi->WriteAngle(c->f0); break;
    case Q2X_G32_ENG_CVAR:
    case Q2X_G32_ENG_CVAR_SET:
    case Q2X_G32_ENG_CVAR_FORCESET: {
        /* s0 carries "name\nvalue" (value may be empty). */
        char name[128] = {0}, value[256] = {0};
        const char *nl = strchr(c->s0, '\n');
        if (nl) { size_t nlen = (size_t)(nl - c->s0); if (nlen >= sizeof(name)) nlen = sizeof(name) - 1; memcpy(name, c->s0, nlen); name[nlen] = 0; Q_strlcpy(value, nl + 1, sizeof(value)); }
        else    { Q_strlcpy(name, c->s0, sizeof(name)); }
        cvar_t *cv = (c->op == Q2X_G32_ENG_CVAR)     ? gi->cvar(name, value, c->i0)
                   : (c->op == Q2X_G32_ENG_CVAR_SET) ? gi->cvar_set(name, value)
                                                      : gi->cvar_forceset(name, value);
        if (cv) {
            r->cvar.found = 1;
            r->cvar.value = cv->value;
            r->cvar.intval = (int)cv->value;
            Q_strlcpy(r->cvar.string, cv->string ? cv->string : "", sizeof(r->cvar.string));
        }
    } break;
    case Q2X_G32_ENG_ARGC: r->iret = gi->argc(); break;
    case Q2X_G32_ENG_ARGV: Q_strlcpy(r->s0, gi->argv(c->i0), sizeof(r->s0)); break;
    case Q2X_G32_ENG_ARGS: Q_strlcpy(r->s0, gi->args(), sizeof(r->s0)); break;
    case Q2X_G32_ENG_ADDCOMMANDSTRING: gi->AddCommandString(c->s0); break;
    case Q2X_G32_ENG_DEBUGGRAPH: gi->DebugGraph(c->f0, c->i0); break;
    case Q2X_G32_ENG_PMOVE_OLD: {
        q2x_g32_pmove_old_t w;
        memcpy(&w, c->s0, sizeof(w));
        pmove_old_t pm;
        memset(&pm, 0, sizeof(pm));
        pm.s = w.s;
        pm.cmd = w.cmd;
        pm.snapinitial = w.snapinitial;
        pm.trace = g32_pmove_trace;
        pm.pointcontents = g32_pmove_pointcontents;
        g32_pm_passent = c->ent;
        g32_pm_clipmask = c->i0 ? c->i0 : MASK_PLAYERSOLID;
        gi->Pmove(&pm);
        g32_pm_passent = Q2X_G32_ENTNULL;
        w.s = pm.s;
        w.cmd = pm.cmd;
        w.snapinitial = pm.snapinitial;
        w.numtouch = pm.numtouch;
        if (w.numtouch < 0) w.numtouch = 0;
        if (w.numtouch > MAXTOUCH) w.numtouch = MAXTOUCH;
        for (int i = 0; i < w.numtouch; i++)
            w.touchents[i] = g32_proxy_index(pm.touchents[i]);
        vw(pm.viewangles, &w.viewangles);
        w.viewheight = pm.viewheight;
        vw(pm.mins, &w.mins);
        vw(pm.maxs, &w.maxs);
        w.groundentity = g32_proxy_index(pm.groundentity);
        w.watertype = pm.watertype;
        w.waterlevel = pm.waterlevel;
        memcpy(r->s0, &w, sizeof(w));
    } break;
    default: break;
    }
}

/* Copy one synced public edict from the helper into proxy edict `i`.
 * Only GAME-owned fields are merged.  The engine OWNS the collision/PVS fields
 * (absmin/absmax/size, areanum/areanum2, num_clusters/clusternums/headnode,
 * linkcount): it
 * computes them in gi.linkentity on the proxy edict (driven by the helper's
 * linkentity calls), so clobbering them here with the helper's uncomputed copies
 * would break visibility. */
static void g32_apply_pub(int i, const q2x_g32_edict_pub_t *pub)
{
    game32_proxy_edict_t *pr = &g_br.edicts[i];
    edict_t *pe = &pr->e;
    bool relink_client = pub->has_client && pub->inuse
        && (pe->inuse != pub->inuse
            || pe->svflags != pub->svflags
            || pe->solid != pub->solid
            || !VectorCompare(pe->s.origin, (const vec_t *)&pub->s.origin)
            || !VectorCompare(pe->mins, (const vec_t *)&pub->mins)
            || !VectorCompare(pe->maxs, (const vec_t *)&pub->maxs));

    pe->s        = pub->s;
    pe->inuse    = pub->inuse;
    pe->svflags  = pub->svflags;
    pe->solid    = pub->solid;
    pe->clipmask = pub->clipmask;
    pe->owner    = (pub->owner_index >= 0 && pub->owner_index < g_br.max_edicts)
                 ? &g_br.edicts[pub->owner_index].e : NULL;
    wv(&pub->mins, pe->mins);   wv(&pub->maxs, pe->maxs);

    if (pub->has_client) {
        pe->client = &pr->client_old;       /* edict.client is void* */
        pr->client_old.ps        = pub->ps;
        pr->client_old.ping      = pub->ping;
        pr->client_old.clientNum = (pub->clientNum >= -1 && pub->clientNum < g_br.max_edicts - 1)
                                 ? pub->clientNum : i - 1;
        g32_reconcile_client_origin(pr);
    } else {
        pe->client = NULL;
    }

    if (relink_client && pe->solid != SOLID_NOT)
        g_br.imp.linkentity(pe);
}

/* Read an indexed public-edict snapshot trailing a RETURN. ClientThink records
 * can be sparse and non-contiguous (for example, player + picked-up item). */
static bool g32_read_snapshot(uint32_t rest, int mode, int count, int max_edicts)
{
    if (mode != Q2X_G32_SNAPSHOT_INDEXED || count < 0 || max_edicts < 0
        || max_edicts > MAX_EDICTS || count > max_edicts
        || rest != (uint32_t)count * (uint32_t)sizeof(q2x_g32_edict_pub_t))
        return false;

    for (int i = 0; i < count; i++) {
        q2x_g32_edict_pub_t pub;
        if (!g32_read_full(g_br.pipes.b_read, &pub, sizeof(pub)))
            return false;
        if (pub.ent_index < 0 || pub.ent_index >= max_edicts)
            return false;
        if (g_br.edicts && pub.ent_index < g_br.max_edicts)
            g32_apply_pub(pub.ent_index, &pub);
    }
    return true;
}

/* After a CALL_GAME is sent, pump nested CALL_ENGINE requests until the RETURN. */
static bool g32_pump(q2x_g32_gameret_t *gret)
{
    for (;;) {
        q2x_g32_msghdr_t hdr;
        if (!g32_read_full(g_br.pipes.b_read, &hdr, sizeof(hdr)) || hdr.magic != Q2X_G32_MAGIC)
            return false;
        if (hdr.type == Q2X_G32_MSG_CALL_ENGINE && hdr.length == sizeof(q2x_g32_engcall_t)) {
            q2x_g32_engcall_t c;
            if (!g32_read_full(g_br.pipes.b_read, &c, sizeof(c))) return false;
            g_stats.ipc_calls++; g_stats.ipc_frame++;
            q2x_g32_engret_t r;
            g32_handle_engine_call(&c, &r);
            if (!g32_send(g_br.pipes.a_write, Q2X_G32_MSG_RETURN, &r, sizeof(r))) return false;
        } else if (hdr.type == Q2X_G32_MSG_RETURN && hdr.length >= sizeof(*gret)) {
            if (!g32_read_full(g_br.pipes.b_read, gret, sizeof(*gret))) return false;
            if (gret->num_edicts32 < 0 || gret->num_edicts32 > gret->max_edicts32)
                return false;
            g_stats.sync_bytes += hdr.length - (uint32_t)sizeof(*gret);
            return g32_read_snapshot(hdr.length - (uint32_t)sizeof(*gret),
                                     gret->snapshot_mode, gret->snapshot_count,
                                     gret->max_edicts32);
        } else {
            return false;   /* protocol error */
        }
    }
}

static void g32_game_call_blob(q2x_g32_gamecall_t *gc, const void *blob,
                               uint32_t bloblen, q2x_g32_gameret_t *gret)
{
    memset(gret, 0, sizeof(*gret));
    if (!g_br.active)
        return;
    g_stats.ipc_frame = 0;
    double t0 = g32_now_ms();
    q2x_g32_msghdr_t hdr = { Q2X_G32_MAGIC, Q2X_G32_MSG_CALL_GAME, 0, (uint32_t)sizeof(*gc) + bloblen };
    bool ok = g32_write_full(g_br.pipes.a_write, &hdr, sizeof(hdr))
           && g32_write_full(g_br.pipes.a_write, gc, sizeof(*gc))
           && (bloblen == 0 || g32_write_full(g_br.pipes.a_write, blob, bloblen))
           && g32_pump(gret);
    if (!ok) {
        g_br.active = false;
        if (!g_br.shutting_down)
            Com_Error(ERR_DROP, "32-bit game bridge process exited unexpectedly");
        return;
    }
    double dt = g32_now_ms() - t0;
    g_stats.game_calls++;
    if (gc->op == Q2X_G32_GAME_RUNFRAME) {
        g_stats.rf_last = dt;
        if (dt > g_stats.rf_max) g_stats.rf_max = dt;
        g_stats.rf_sum += dt;
        g_stats.rf_ipc_sum += g_stats.ipc_frame;
        g_stats.rf_count++;
    } else if (gc->op == Q2X_G32_GAME_CLIENTTHINK) {
        g_stats.ct_last = dt;
        if (dt > g_stats.ct_max) g_stats.ct_max = dt;
        g_stats.ct_sum += dt;
        g_stats.ct_ipc_sum += g_stats.ipc_frame;
        g_stats.ct_count++;
    }
    g_br.proxy.edict_size = sizeof(game32_proxy_edict_t);
    g_br.proxy.num_edicts = gret->num_edicts32;
}
static void g32_game_call(q2x_g32_gamecall_t *gc, q2x_g32_gameret_t *gret)
{
    g32_game_call_blob(gc, NULL, 0, gret);
}

/* ----- proxy export entry points ----- */
static q2x_g32_gamecall_t g32_mkgame(uint16_t op) { q2x_g32_gamecall_t gc; memset(&gc, 0, sizeof(gc)); gc.op = op; return gc; }

static void p_Init(void)
{
    q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_INIT);
    q2x_g32_gameret_t gret;
    g32_game_call(&gc, &gret);

    int me = gret.max_edicts32;
    if (me <= 0) me = 1024;
    if (me > MAX_EDICTS) me = MAX_EDICTS;
    g_br.max_edicts = me;
    g_br.edicts = calloc((size_t)me, sizeof(game32_proxy_edict_t));
    if (!g_br.edicts)
        Com_Error(ERR_DROP, "game32 bridge: out of memory for %d proxy edicts", me);

    g_br.proxy.edicts     = &g_br.edicts[0].e;
    g_br.proxy.edict_size = sizeof(game32_proxy_edict_t);
    g_br.proxy.num_edicts = gret.num_edicts32;
    g_br.proxy.max_edicts = me;

    if (g_br.debug)
        Com_Printf("game32 bridge: Init ran in helper; edict_size32=%d max_edicts=%d "
                   "(proxy stride=%u)\n", gret.edict_size32, me,
                   (unsigned)sizeof(game32_proxy_edict_t));
}
static void p_Shutdown(void)      { g_br.shutting_down = true; q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_SHUTDOWN); q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }
static void p_SpawnEntities(const char *mapname, const char *entstring, const char *spawnpoint)
{
    q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_SPAWNENTITIES);
    Q_strlcpy(gc.s0, mapname ? mapname : "", sizeof(gc.s0));
    Q_strlcpy(gc.s2, spawnpoint ? spawnpoint : "", sizeof(gc.s2));
    uint32_t blen = entstring ? (uint32_t)strlen(entstring) + 1 : 0;
    gc.blob_len = blen;
    q2x_g32_gameret_t gr; g32_game_call_blob(&gc, entstring, blen, &gr);
}
static void p_WriteGame(const char *fn, qboolean autosave) { q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_WRITEGAME); Q_strlcpy(gc.s0, fn ? fn : "", sizeof(gc.s0)); gc.i0 = autosave; q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }
static void p_ReadGame(const char *fn)  { q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_READGAME);  Q_strlcpy(gc.s0, fn ? fn : "", sizeof(gc.s0)); q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }
static void p_WriteLevel(const char *fn) { q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_WRITELEVEL); Q_strlcpy(gc.s0, fn ? fn : "", sizeof(gc.s0)); q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }
static void p_ReadLevel(const char *fn)  { q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_READLEVEL);  Q_strlcpy(gc.s0, fn ? fn : "", sizeof(gc.s0)); q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }
static qboolean p_ClientConnect(edict_t *ent, char *userinfo)
{
    q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_CLIENTCONNECT);
    gc.ent_index = g32_proxy_index(ent);
    Q_strlcpy(gc.s0, userinfo ? userinfo : "", sizeof(gc.s0));
    q2x_g32_gameret_t gr; g32_game_call(&gc, &gr);
    if (userinfo) Q_strlcpy(userinfo, gr.s0, MAX_INFO_STRING);
    return gr.iret;
}
static void p_ClientBegin(edict_t *ent) { q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_CLIENTBEGIN); gc.ent_index = g32_proxy_index(ent); q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }
static void p_ClientUserinfoChanged(edict_t *ent, char *userinfo) { q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_CLIENTUSERINFOCHANGED); gc.ent_index = g32_proxy_index(ent); Q_strlcpy(gc.s0, userinfo ? userinfo : "", sizeof(gc.s0)); q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }
static void p_ClientDisconnect(edict_t *ent) { q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_CLIENTDISCONNECT); gc.ent_index = g32_proxy_index(ent); q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }
static void p_ClientCommand(edict_t *ent) { q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_CLIENTCOMMAND); gc.ent_index = g32_proxy_index(ent); q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }
static void p_ClientThink(edict_t *ent, usercmd_t *cmd)
{
    q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_CLIENTTHINK);
    gc.ent_index = g32_proxy_index(ent);
    gc.usercmd_len = sizeof(usercmd_t) < sizeof(gc.usercmd) ? sizeof(usercmd_t) : sizeof(gc.usercmd);
    if (cmd) memcpy(gc.usercmd, cmd, gc.usercmd_len);
    q2x_g32_gameret_t gr; g32_game_call(&gc, &gr);
}
static void p_RunFrame(void)        { q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_RUNFRAME); q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }
static void p_ServerCommand(void)   { q2x_g32_gamecall_t gc = g32_mkgame(Q2X_G32_GAME_SERVERCOMMAND); q2x_g32_gameret_t gr; g32_game_call(&gc, &gr); }

static void g32_print_stats(void)
{
    if (!g_br.active && !g_stats.game_calls) {
        Com_Printf("game32 bridge: not running\n");
        return;
    }
    double rf_avg = g_stats.rf_count ? g_stats.rf_sum / (double)g_stats.rf_count : 0.0;
    double ipc_avg = g_stats.rf_count ? (double)g_stats.rf_ipc_sum / (double)g_stats.rf_count : 0.0;
    double ct_avg = g_stats.ct_count ? g_stats.ct_sum / (double)g_stats.ct_count : 0.0;
    double ct_ipc_avg = g_stats.ct_count ? (double)g_stats.ct_ipc_sum / (double)g_stats.ct_count : 0.0;
    Com_Printf("---- game32 bridge stats ----\n");
    Com_Printf("status        : %s\n", g_br.active ? "active" : "stopped");
    Com_Printf("game calls    : %llu (proxy edicts %d/%d)\n",
               (unsigned long long)g_stats.game_calls, g_br.proxy.num_edicts, g_br.max_edicts);
    Com_Printf("RunFrame ms   : last %.3f  avg %.3f  max %.3f  (%llu frames)\n",
               g_stats.rf_last, rf_avg, g_stats.rf_max, (unsigned long long)g_stats.rf_count);
    Com_Printf("ClientThink ms: last %.3f  avg %.3f  max %.3f  (%llu moves)\n",
               g_stats.ct_last, ct_avg, g_stats.ct_max, (unsigned long long)g_stats.ct_count);
    Com_Printf("IPC imports   : %llu total, %.1f avg/frame, %.1f avg/clientthink\n",
               (unsigned long long)g_stats.ipc_calls, ipc_avg, ct_ipc_avg);
    Com_Printf("edict sync    : %.2f MiB total\n", (double)g_stats.sync_bytes / (1024.0 * 1024.0));

    if (g_br.edicts) {
        int inuse = 0, model = 0, trig = 0, solidbox = 0, snd = 0, evt = 0, noclient = 0;
        int n = g_br.proxy.num_edicts;
        if (n > g_br.max_edicts) n = g_br.max_edicts;
        for (int i = 0; i < n; i++) {
            edict_t *e = &g_br.edicts[i].e;
            if (!e->inuse) continue;
            inuse++;
            if (e->s.modelindex) model++;
            if (e->solid == SOLID_TRIGGER) trig++;
            if (e->solid == SOLID_BBOX) solidbox++;
            if (e->s.sound) snd++;
            if (e->s.event) evt++;
            if (e->svflags & SVF_NOCLIENT) noclient++;
        }
        Com_Printf("proxy edicts  : %d inuse, %d w/model, %d trigger, %d bbox, %d noclient, %d sound, %d event\n",
                   inuse, model, trig, solidbox, noclient, snd, evt);
        for (int i = 1; i < n; i++) {
            edict_t *e = &g_br.edicts[i].e;
            if (!e->inuse || (!e->client && e->s.modelindex != MODELINDEX_PLAYER)) continue;
            const gclient_old_t *cl = (const gclient_old_t *)e->client;
            Com_Printf("  PLAYER e%-3d inuse=%d client=%d svf=%d solid=%d model=%d/%d skin=%d frame=%d area=%d/%d s.org=(%.1f %.1f %.1f)",
                       i,
                       e->inuse, e->client != NULL, e->svflags, (int)e->solid,
                       e->s.modelindex, e->s.modelindex2, e->s.skinnum, e->s.frame,
                       e->areanum, e->areanum2,
                       e->s.origin[0], e->s.origin[1], e->s.origin[2]);
            if (cl) {
                Com_Printf(" ps.org=(%.1f %.1f %.1f) clientNum=%d pm_type=%d healthstat=%d\n",
                           SHORT2COORD(cl->ps.pmove.origin[0]),
                           SHORT2COORD(cl->ps.pmove.origin[1]),
                           SHORT2COORD(cl->ps.pmove.origin[2]),
                           cl->clientNum, (int)cl->ps.pmove.pm_type,
                           cl->ps.stats[STAT_HEALTH]);
            } else {
                Com_Printf("\n");
            }
        }
        for (int i = 1; i < n; i++) {
            edict_t *e = &g_br.edicts[i].e;
            if (!e->inuse || e->solid != SOLID_BSP) continue;
            Com_Printf("  BSP e%-4d solid=%d s.solid=%d (PACKED_BSP=%d) model=%d nclust=%d org=(%.1f %.1f %.1f) abs=(%.1f %.1f %.1f)-(%.1f %.1f %.1f)\n",
                       i, (int)e->solid, e->s.solid, PACKED_BSP, e->s.modelindex, e->num_clusters,
                       e->s.origin[0], e->s.origin[1], e->s.origin[2],
                       e->absmin[0], e->absmin[1], e->absmin[2],
                       e->absmax[0], e->absmax[1], e->absmax[2]);
        }
    }
}
static void g32_bridge_info_cmd(void) { g32_print_stats(); }

void *SV_Game32Bridge_Load(const void *engine_import, const void *pmove_params,
                           int pmove_params_size, const char *dll_path,
                           int timeout_ms, int debug)
{
    SV_Game32Bridge_Shutdown();     /* drop any stale bridge first */
    memset(&g_br, 0, sizeof(g_br));
    g_br.debug = debug;

    q2x_g32_ready_t ready;
    char err[256];
    if (!g32_spawn(dll_path, timeout_ms, debug, &g_br.pipes, &ready, err, sizeof(err))) {
        Com_Printf("game32 bridge: %s\n", err);
        g32_close_pipes(&g_br.pipes, true);
        return NULL;
    }
    if (!ready.ok) {
        Com_Printf("game32 bridge: helper could not load the DLL: %s\n",
                   ready.error[0] ? ready.error : "unknown");
        q2x_g32_msghdr_t sh = { Q2X_G32_MAGIC, Q2X_G32_MSG_SHUTDOWN, 0, 0 };
        g32_write_full(g_br.pipes.a_write, &sh, sizeof(sh));
        g32_close_pipes(&g_br.pipes, true);
        return NULL;
    }

    memcpy(&g_br.imp, engine_import, sizeof(game_import_t));
    g_br.active = true;
    Cvar_Set("sys_game32_bridge_active", "1");

    { double f = g_stats.freq; memset(&g_stats, 0, sizeof(g_stats)); g_stats.freq = f; }
    Cmd_AddCommand("game32_bridge_info", g32_bridge_info_cmd);

    /* Push the server's pmove params so the helper's local Pmove matches the
     * engine (sent now, while the helper idles before the first CALL_GAME). */
    if (pmove_params && pmove_params_size > 0) {
        q2x_g32_msghdr_t ph = { Q2X_G32_MAGIC, Q2X_G32_MSG_SETPMP, 0, (uint32_t)pmove_params_size };
        if (!g32_write_full(g_br.pipes.a_write, &ph, sizeof(ph))
         || !g32_write_full(g_br.pipes.a_write, pmove_params, (DWORD)pmove_params_size))
            Com_Printf("game32 bridge: warning, failed to push pmove params\n");
    }

    memset(&g_br.proxy, 0, sizeof(g_br.proxy));
    g_br.proxy.apiversion = ready.game_api_version;
    g_br.proxy.Init = p_Init;
    g_br.proxy.Shutdown = p_Shutdown;
    g_br.proxy.SpawnEntities = p_SpawnEntities;
    g_br.proxy.WriteGame = p_WriteGame;
    g_br.proxy.ReadGame = p_ReadGame;
    g_br.proxy.WriteLevel = p_WriteLevel;
    g_br.proxy.ReadLevel = p_ReadLevel;
    g_br.proxy.ClientConnect = p_ClientConnect;
    g_br.proxy.ClientBegin = p_ClientBegin;
    g_br.proxy.ClientUserinfoChanged = p_ClientUserinfoChanged;
    g_br.proxy.ClientDisconnect = p_ClientDisconnect;
    g_br.proxy.ClientCommand = p_ClientCommand;
    g_br.proxy.ClientThink = p_ClientThink;
    g_br.proxy.RunFrame = p_RunFrame;
    g_br.proxy.ServerCommand = p_ServerCommand;
    /* edicts/edict_size/max_edicts filled by p_Init() (called next by the server). */

    Com_Printf("game32 bridge active: legacy 32-bit game (API %d) running in helper for %s\n",
               ready.game_api_version, dll_path);
    return &g_br.proxy;
}

void SV_Game32Bridge_Shutdown(void)
{
    Cvar_Set("sys_game32_bridge_active", "0");
    if (!g_br.pipes.proc && !g_br.edicts)
        return;
    if (g_br.debug && g_stats.rf_count)
        g32_print_stats();
    Cmd_RemoveCommand("game32_bridge_info");
    g_br.shutting_down = true;
    if (g_br.pipes.a_write) {
        q2x_g32_msghdr_t sh = { Q2X_G32_MAGIC, Q2X_G32_MSG_SHUTDOWN, 0, 0 };
        g32_write_full(g_br.pipes.a_write, &sh, sizeof(sh));
        if (g_br.pipes.proc) WaitForSingleObject(g_br.pipes.proc, 800);
    }
    g32_close_pipes(&g_br.pipes, true);
    free(g_br.edicts);
    g_br.edicts = NULL;
    g_br.active = false;
    g_br.max_edicts = 0;
}

#else  /* !_WIN64 */

bool SV_Game32Bridge_Probe(const char *dll_path, int timeout_ms, int debug, sv_game32_handshake_t *out)
{ (void)dll_path; (void)timeout_ms; (void)debug; if (out) memset(out, 0, sizeof(*out)); return false; }
void *SV_Game32Bridge_Load(const void *engine_import, const void *pmove_params,
                           int pmove_params_size, const char *dll_path,
                           int timeout_ms, int debug)
{
    (void)engine_import; (void)pmove_params; (void)pmove_params_size;
    (void)dll_path; (void)timeout_ms; (void)debug;
    return NULL;
}
void SV_Game32Bridge_Shutdown(void) { }

#endif /* _WIN64 */
