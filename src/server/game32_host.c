/*
 * Q2PRO-X 2026-06-22 — 32-bit game-DLL bridge helper (q2pro-x-bridge32.exe).
 *
 * Standalone x86 (WOW64) process. Loads a legacy 32-bit gamex86.dll, presents it
 * a real (vanilla Quake II old-API) game_import_t, and marshals the game's
 * export/import calls to/from the 64-bit Q2PRO-X server over two inherited
 * anonymous pipes (protocol: game32_bridge_proto.h).
 *
 * ABI source of truth: the engine's own shared/shared.h + shared/game.h compiled
 * `-m32` with USE_PROTOCOL_EXTENSIONS=0 (vanilla edict/entity_state) and
 * USE_NEW_GAME_API=1 (only so game.h compiles; OLD types used explicitly). The
 * helper links nothing from the engine — it implements all imports itself.
 *
 * Local-in-helper imports (never bounced to the engine): TagMalloc/TagFree/
 * FreeTags (the game keeps those pointers), cvar/cvar_set/cvar_forceset (mirror
 * cvars), Pmove (deferred — see note). Everything else forwards via CALL_ENGINE.
 */
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>

#include "shared/shared.h"
#include "shared/game.h"
#include "common/pmove.h"
#include "game32_bridge_proto.h"
#include "game32_snapshot.h"

_Static_assert(MAX_ENT_CLUSTERS == Q2X_G32_MAX_CLUSTERS, "bridge cluster count mismatch");
_Static_assert(sizeof(q2x_g32_pmove_old_t) <= Q2X_G32_STRMAX, "bridge pmove payload too large");

typedef game_export_t *(*GetGameAPI_t)(game_import_t *import);

static HANDLE g_read  = NULL;   /* engine -> helper (pipe A) */
static HANDLE g_write = NULL;   /* helper -> engine (pipe B) */
static game_export_t *ge = NULL;
static game_import_t  gi_table;

/* ---------------- raw pipe IO ---------------- */
static int read_full(HANDLE h, void *buf, DWORD n)
{
    char *p = (char *)buf;
    while (n) { DWORD got = 0; if (!ReadFile(h, p, n, &got, NULL) || got == 0) return 0; p += got; n -= got; }
    return 1;
}
static int write_full(HANDLE h, const void *buf, DWORD n)
{
    const char *p = (const char *)buf;
    while (n) { DWORD wr = 0; if (!WriteFile(h, p, n, &wr, NULL) || wr == 0) return 0; p += wr; n -= wr; }
    return 1;
}
static int send_msg(uint16_t type, const void *payload, uint32_t len)
{
    q2x_g32_msghdr_t h; h.magic = Q2X_G32_MAGIC; h.type = type; h._pad = 0; h.length = len;
    if (!write_full(g_write, &h, sizeof(h))) return 0;
    if (len && !write_full(g_write, payload, len)) return 0;
    return 1;
}

/* ---------------- entity index <-> pointer ---------------- */
static int ent_to_index(const edict_t *e)
{
    if (!e || !ge || !ge->edicts || ge->edict_size <= 0)
        return Q2X_G32_ENTNULL;
    return (int)(((const byte *)e - (const byte *)ge->edicts) / ge->edict_size);
}
static edict_t *index_to_ent(int i)
{
    if (i < 0 || !ge || !ge->edicts)
        return NULL;
    return (edict_t *)((byte *)ge->edicts + (size_t)i * ge->edict_size);
}
static void v_to_wire(const vec3_t v, q2x_vec3 *w) { if (v) { w->x = v[0]; w->y = v[1]; w->z = v[2]; } else { w->x = w->y = w->z = 0; } }
static void wire_to_v(const q2x_vec3 *w, vec3_t v) { v[0] = w->x; v[1] = w->y; v[2] = w->z; }

/* ---------------- nested engine import call ---------------- */
static q2x_g32_engret_t eng_call(q2x_g32_engcall_t *c)
{
    q2x_g32_engret_t r;
    memset(&r, 0, sizeof(r));
    if (!send_msg(Q2X_G32_MSG_CALL_ENGINE, c, sizeof(*c)))
        return r;
    q2x_g32_msghdr_t hdr;
    if (!read_full(g_read, &hdr, sizeof(hdr)) || hdr.magic != Q2X_G32_MAGIC
     || hdr.type != Q2X_G32_MSG_RETURN || hdr.length != sizeof(r)
     || !read_full(g_read, &r, sizeof(r)))
        memset(&r, 0, sizeof(r));
    return r;
}
static q2x_g32_engcall_t mk(uint16_t op) { q2x_g32_engcall_t c; memset(&c, 0, sizeof(c)); c.op = op; return c; }

/* ---- engine-internal callbacks pulled in by the linked shared.c / pmove code.
 * Route them over the bridge so messages/errors surface on the 64-bit side. ---- */
void Com_LPrintf(print_type_t type, const char *fmt, ...)
{
    (void)type;
    char buf[1024]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    q2x_g32_engcall_t c = mk(Q2X_G32_ENG_DPRINTF);
    strncpy(c.s0, buf, sizeof(c.s0) - 1); c.s0[sizeof(c.s0) - 1] = 0;
    (void)eng_call(&c);
}
void Com_Error(error_type_t code, const char *fmt, ...)
{
    (void)code;
    char buf[1024]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    q2x_g32_engcall_t c = mk(Q2X_G32_ENG_ERROR);
    strncpy(c.s0, buf, sizeof(c.s0) - 1); c.s0[sizeof(c.s0) - 1] = 0;
    (void)eng_call(&c);
    ExitProcess(8);
    for (;;) { }   /* q_noreturn */
}

/* ---------------- print imports (varargs -> formatted string) ---------------- */
static void g32_vsend(uint16_t op, int ent, int level, const char *fmt, va_list ap)
{
    q2x_g32_engcall_t c = mk(op);
    c.ent = ent; c.i0 = level;
    vsnprintf(c.s0, sizeof(c.s0), fmt, ap);
    c.s0[sizeof(c.s0) - 1] = 0;
    (void)eng_call(&c);
}
static void g32_bprintf(int level, const char *fmt, ...) { va_list ap; va_start(ap, fmt); g32_vsend(Q2X_G32_ENG_BPRINTF, Q2X_G32_ENTNULL, level, fmt, ap); va_end(ap); }
static void g32_dprintf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); g32_vsend(Q2X_G32_ENG_DPRINTF, Q2X_G32_ENTNULL, 0, fmt, ap); va_end(ap); }
static void g32_cprintf(edict_t *e, int level, const char *fmt, ...) { va_list ap; va_start(ap, fmt); g32_vsend(Q2X_G32_ENG_CPRINTF, ent_to_index(e), level, fmt, ap); va_end(ap); }
static void g32_centerprintf(edict_t *e, const char *fmt, ...) { va_list ap; va_start(ap, fmt); g32_vsend(Q2X_G32_ENG_CENTERPRINTF, ent_to_index(e), 0, fmt, ap); va_end(ap); }
static q_noreturn void g32_error(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    g32_vsend(Q2X_G32_ENG_ERROR, Q2X_G32_ENTNULL, 0, fmt, ap);
    va_end(ap);
    /* The engine ERR_DROPs on its side; the helper can no longer run the game. */
    ExitProcess(8);
}

/* ---------------- sound / config / indices ---------------- */
static void g32_sound(edict_t *e, int ch, int si, float vol, float att, float tof)
{ q2x_g32_engcall_t c = mk(Q2X_G32_ENG_SOUND); c.ent = ent_to_index(e); c.i0 = ch; c.i1 = si; c.f0 = vol; c.f1 = att; c.f2 = tof; (void)eng_call(&c); }
static void g32_positioned_sound(const vec3_t org, edict_t *e, int ch, int si, float vol, float att, float tof)
{ q2x_g32_engcall_t c = mk(Q2X_G32_ENG_POSITIONED_SOUND); v_to_wire(org, &c.v0); c.ent = ent_to_index(e); c.i0 = ch; c.i1 = si; c.f0 = vol; c.f1 = att; c.f2 = tof; (void)eng_call(&c); }
static void g32_configstring(int num, const char *s)
{ q2x_g32_engcall_t c = mk(Q2X_G32_ENG_CONFIGSTRING); c.i0 = num; if (s) { strncpy(c.s0, s, sizeof(c.s0) - 1); c.s0[sizeof(c.s0)-1] = 0; } (void)eng_call(&c); }
static int g32_index(uint16_t op, const char *name)
{ q2x_g32_engcall_t c = mk(op); if (name) { strncpy(c.s0, name, sizeof(c.s0) - 1); c.s0[sizeof(c.s0)-1] = 0; } return eng_call(&c).iret; }
static int g32_modelindex(const char *n) { return g32_index(Q2X_G32_ENG_MODELINDEX, n); }
static int g32_soundindex(const char *n) { return g32_index(Q2X_G32_ENG_SOUNDINDEX, n); }
static int g32_imageindex(const char *n) { return g32_index(Q2X_G32_ENG_IMAGEINDEX, n); }
static void g32_setmodel(edict_t *e, const char *n)
{
    q2x_g32_engcall_t c = mk(Q2X_G32_ENG_SETMODEL);
    c.ent = ent_to_index(e);
    if (n) { strncpy(c.s0, n, sizeof(c.s0)-1); c.s0[sizeof(c.s0)-1]=0; }
    q2x_g32_engret_t r = eng_call(&c);
    if (e) {
        /* writeback engine-computed modelindex; bmodel bounds only for "*N"
         * (PF_setmodel sets mins/maxs only for inline models). endpos=mins, plane_normal=maxs. */
        e->s.modelindex = r.iret;
        if (n && n[0] == '*') {
            wire_to_v(&r.trace.endpos, e->mins);
            wire_to_v(&r.trace.plane_normal, e->maxs);
        }
    }
}

/* ---------------- collision / world ---------------- */
static csurface_t g32_trace_surf;   /* persistent storage for trace.surface */
static trace_t q_gameabi g32_trace(const vec3_t start, const vec3_t mins, const vec3_t maxs,
                                   const vec3_t end, edict_t *passent, int contentmask)
{
    q2x_g32_engcall_t c = mk(Q2X_G32_ENG_TRACE);
    v_to_wire(start, &c.v0); v_to_wire(mins, &c.v1); v_to_wire(maxs, &c.v2); v_to_wire(end, &c.v3);
    c.ent = ent_to_index(passent); c.i0 = contentmask;
    q2x_g32_engret_t r = eng_call(&c);

    trace_t tr; memset(&tr, 0, sizeof(tr));
    tr.allsolid = r.trace.allsolid; tr.startsolid = r.trace.startsolid;
    tr.fraction = r.trace.fraction; wire_to_v(&r.trace.endpos, tr.endpos);
    wire_to_v(&r.trace.plane_normal, tr.plane.normal);
    tr.plane.dist = r.trace.plane_dist;
    tr.plane.type = (byte)r.trace.plane_type; tr.plane.signbits = (byte)r.trace.plane_signbits;
    tr.contents = r.trace.contents;
    if (r.trace.surf_known) {
        memset(&g32_trace_surf, 0, sizeof(g32_trace_surf));
        strncpy(g32_trace_surf.name, r.trace.surf_name, sizeof(g32_trace_surf.name) - 1);
        g32_trace_surf.flags = r.trace.surf_flags; g32_trace_surf.value = r.trace.surf_value;
        tr.surface = &g32_trace_surf;
    } else {
        tr.surface = NULL;
    }
    tr.ent = index_to_ent(r.trace.ent);
    return tr;
}
static int g32_pointcontents(const vec3_t p) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_POINTCONTENTS); v_to_wire(p, &c.v0); return eng_call(&c).iret; }
static qboolean g32_inPVS(const vec3_t a, const vec3_t b) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_INPVS); v_to_wire(a,&c.v0); v_to_wire(b,&c.v1); return eng_call(&c).iret; }
static qboolean g32_inPHS(const vec3_t a, const vec3_t b) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_INPHS); v_to_wire(a,&c.v0); v_to_wire(b,&c.v1); return eng_call(&c).iret; }
static void g32_SetAreaPortalState(int n, qboolean open) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_SETAREAPORTALSTATE); c.i0 = n; c.i1 = open; (void)eng_call(&c); }
static qboolean g32_AreasConnected(int a, int b) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_AREASCONNECTED); c.i0 = a; c.i1 = b; return eng_call(&c).iret; }

/* linkentity pushes the fields the engine needs to link the proxy edict
 * (origin/mins/maxs/solid/svflags) so the engine's PVS/areas/collision for that
 * entity are correct; the full per-frame public state (s, ps, ...) rides the
 * post-call snapshot. */
static void g32_linkentity(edict_t *e)
{
    q2x_g32_engcall_t c = mk(Q2X_G32_ENG_LINKENTITY);
    c.ent = ent_to_index(e);
    if (e) {
        v_to_wire(e->s.origin, &c.v0);
        v_to_wire(e->mins, &c.v1);
        v_to_wire(e->maxs, &c.v2);
        c.i0 = e->solid;
        c.i1 = e->svflags;
        c.i2 = e->inuse;   /* engine's SV_LinkEdict early-returns if !inuse, and the
                            * proxy's inuse isn't synced until after this call */
        c.i3 = e->clipmask;
        c.ent2 = ent_to_index(e->owner);
    }
    q2x_g32_engret_t r = eng_call(&c);
    if (e) {
        /* full link-owned writeback (see contract table in the proto). s.solid is
         * the packed solid the CLIENT uses for prediction — it MUST round-trip, or
         * the next snapshot (pub->s = e->s) overwrites the proxy's s.solid with 0
         * and the client can't predict riding vertical movers (plats). */
        e->s.solid     = r.link.s_solid;
        e->linkcount   = r.link.linkcount;
        e->areanum     = r.link.areanum;
        e->areanum2    = r.link.areanum2;
        e->num_clusters = r.link.num_clusters;
        e->headnode    = r.link.headnode;
        for (int k = 0; k < MAX_ENT_CLUSTERS && k < Q2X_G32_MAX_CLUSTERS; k++)
            e->clusternums[k] = r.link.clusternums[k];
        wire_to_v(&r.link.s_old_origin, e->s.old_origin);
        wire_to_v(&r.link.absmin, e->absmin);
        wire_to_v(&r.link.absmax, e->absmax);
        wire_to_v(&r.link.size, e->size);
        e->area.next = e->area.prev = &e->area;
    }
}
static void g32_unlinkentity(edict_t *e)
{
    q2x_g32_engcall_t c = mk(Q2X_G32_ENG_UNLINKENTITY);
    c.ent = ent_to_index(e);
    (void)eng_call(&c);
    if (e)
        e->area.next = e->area.prev = NULL;
}
static int g32_BoxEdicts(const vec3_t mins, const vec3_t maxs, edict_t **list, int maxcount, int areatype)
{
    q2x_g32_engcall_t c = mk(Q2X_G32_ENG_BOXEDICTS);
    v_to_wire(mins, &c.v0); v_to_wire(maxs, &c.v1); c.i0 = maxcount; c.i1 = areatype;
    q2x_g32_engret_t r = eng_call(&c);
    int n = r.count; if (n > maxcount) n = maxcount; if (n > 64) n = 64;
    for (int i = 0; i < n; i++) list[i] = index_to_ent(r.ents[i]);
    return n;
}

/* ---------------- messaging ---------------- */
static void g32_multicast(const vec3_t org, multicast_t to) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_MULTICAST); v_to_wire(org,&c.v0); c.i0 = to; (void)eng_call(&c); }
static void g32_unicast(edict_t *e, qboolean reliable) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_UNICAST); c.ent = ent_to_index(e); c.i0 = reliable; (void)eng_call(&c); }
static void g32_wi(uint16_t op, int v) { q2x_g32_engcall_t c = mk(op); c.i0 = v; (void)eng_call(&c); }
static void g32_WriteChar(int v) { g32_wi(Q2X_G32_ENG_WRITECHAR, v); }
static void g32_WriteByte(int v) { g32_wi(Q2X_G32_ENG_WRITEBYTE, v); }
static void g32_WriteShort(int v) { g32_wi(Q2X_G32_ENG_WRITESHORT, v); }
static void g32_WriteLong(int v) { g32_wi(Q2X_G32_ENG_WRITELONG, v); }
static void g32_WriteFloat(float f) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_WRITEFLOAT); c.f0 = f; (void)eng_call(&c); }
static void g32_WriteString(const char *s) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_WRITESTRING); if (s) { strncpy(c.s0,s,sizeof(c.s0)-1); c.s0[sizeof(c.s0)-1]=0; } (void)eng_call(&c); }
static void g32_WritePosition(const vec3_t p) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_WRITEPOSITION); v_to_wire(p,&c.v0); (void)eng_call(&c); }
static void g32_WriteDir(const vec3_t p) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_WRITEDIR); v_to_wire(p,&c.v0); (void)eng_call(&c); }
static void g32_WriteAngle(float f) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_WRITEANGLE); c.f0 = f; (void)eng_call(&c); }

/* ---------------- local managed memory (game keeps these pointers) ---------------- */
#define G32_TAG_MAX 8192
typedef struct { void *ptr; unsigned tag; } g32_alloc_t;
static g32_alloc_t g32_allocs[G32_TAG_MAX];
static int g32_alloc_count;
static void *g32_TagMalloc(unsigned size, unsigned tag)
{
    void *p = calloc(1, size ? size : 1);
    if (p && g32_alloc_count < G32_TAG_MAX) { g32_allocs[g32_alloc_count].ptr = p; g32_allocs[g32_alloc_count].tag = tag; g32_alloc_count++; }
    return p;
}
static void g32_TagFree(void *block)
{
    if (!block) return;
    for (int i = 0; i < g32_alloc_count; i++) if (g32_allocs[i].ptr == block) {
        free(block); g32_allocs[i] = g32_allocs[--g32_alloc_count]; return;
    }
    free(block);
}
static void g32_FreeTags(unsigned tag)
{
    for (int i = 0; i < g32_alloc_count; ) {
        if (g32_allocs[i].tag == tag) { free(g32_allocs[i].ptr); g32_allocs[i] = g32_allocs[--g32_alloc_count]; }
        else i++;
    }
}

/* ---------------- mirror cvars (game caches the cvar_t*) ---------------- */
#define G32_CVAR_MAX 1024
static cvar_t g32_cvars[G32_CVAR_MAX];
static int g32_cvar_count;
static void g32_cvar_apply(cvar_t *cv, const q2x_g32_cvarval_t *val)
{
    free(cv->string);
    cv->string = _strdup(val->string);
    cv->value = val->value;
#if USE_NEW_GAME_API
    cv->integer = val->intval;
#endif
    cv->modified = qtrue;
}
static cvar_t *g32_cvar_lookup_or_make(const char *name)
{
    for (int i = 0; i < g32_cvar_count; i++)
        if (g32_cvars[i].name && !strcmp(g32_cvars[i].name, name)) return &g32_cvars[i];
    if (g32_cvar_count >= G32_CVAR_MAX) return &g32_cvars[0];
    cvar_t *cv = &g32_cvars[g32_cvar_count++];
    memset(cv, 0, sizeof(*cv));
    cv->name = _strdup(name);
    cv->string = _strdup("");
    return cv;
}
static cvar_t *g32_cvar_common(uint16_t op, const char *name, const char *value, int flags)
{
    if (!name) return NULL;
    cvar_t *cv = g32_cvar_lookup_or_make(name);
    q2x_g32_engcall_t c = mk(op);
    c.i0 = flags;
    strncpy(c.s0, name, sizeof(c.s0) - 1); c.s0[sizeof(c.s0)-1] = 0;
    /* value goes in v0.x? no — reuse a separate string field: pack value after name with NUL sep is messy.
     * Simplest: put name in s0; the engine side reads value from a second string we stash in surf-less ret.
     * To keep one string slot, encode "name\0value" is fragile; instead send value via i1=len + reuse?
     * We send value in the trailing part of s0 after a NUL is unsafe. Use c.i1 as has_value and a second
     * field: we cannot add easily, so put value into c.s0 is taken. Use a dedicated approach: pack value
     * into the ret request by appending — not available. => put value in c.v0 as not string.
     * Pragmatic: most cvar() callers pass numeric-ish defaults; we send value as string in a second call slot. */
    /* We carry the value string in the unused vector area by reinterpreting is ugly; instead send it in i2/i3? no.
     * Final approach: append value into s0 after name using a separator the engine splits on. */
    size_t nl = strlen(c.s0);
    if (value && nl + 1 < sizeof(c.s0)) {
        c.s0[nl] = '\n';                      /* separator: name '\n' value */
        strncpy(c.s0 + nl + 1, value, sizeof(c.s0) - nl - 2);
        c.s0[sizeof(c.s0)-1] = 0;
    }
    q2x_g32_engret_t r = eng_call(&c);
    if (r.cvar.found || op != Q2X_G32_ENG_CVAR)
        g32_cvar_apply(cv, &r.cvar);
    cv->flags = flags;
    return cv;
}
static cvar_t *g32_cvar(const char *n, const char *v, int f) { return g32_cvar_common(Q2X_G32_ENG_CVAR, n, v, f); }
static cvar_t *g32_cvar_set(const char *n, const char *v) { return g32_cvar_common(Q2X_G32_ENG_CVAR_SET, n, v, 0); }
static cvar_t *g32_cvar_forceset(const char *n, const char *v) { return g32_cvar_common(Q2X_G32_ENG_CVAR_FORCESET, n, v, 0); }

/* ---------------- command args ---------------- */
static char g32_argv_buf[Q2X_G32_STRMAX];
static int  g32_argc(void) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_ARGC); return eng_call(&c).iret; }
static char *g32_argv(int n) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_ARGV); c.i0 = n; q2x_g32_engret_t r = eng_call(&c); strncpy(g32_argv_buf, r.s0, sizeof(g32_argv_buf)-1); g32_argv_buf[sizeof(g32_argv_buf)-1]=0; return g32_argv_buf; }
static char *g32_args(void) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_ARGS); q2x_g32_engret_t r = eng_call(&c); strncpy(g32_argv_buf, r.s0, sizeof(g32_argv_buf)-1); g32_argv_buf[sizeof(g32_argv_buf)-1]=0; return g32_argv_buf; }
static void g32_AddCommandString(const char *s) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_ADDCOMMANDSTRING); if (s) { strncpy(c.s0,s,sizeof(c.s0)-1); c.s0[sizeof(c.s0)-1]=0; } (void)eng_call(&c); }
static void g32_DebugGraph(float v, int color) { q2x_g32_engcall_t c = mk(Q2X_G32_ENG_DEBUGGRAPH); c.f0 = v; c.i0 = color; (void)eng_call(&c); }

/* Pmove: deferred. Old mods only call it inside ClientThink; a no-op keeps Init/
 * RunFrame safe. Implemented locally with the vanilla pmove in a later step. */
/* Pmove runs LOCALLY in the helper: the game sets pm->trace/pointcontents to its
 * own callbacks (which call gi.trace/pointcontents -> forwarded over the bridge),
 * so the engine's old Pmove (compiled in here) drives them. g_pmp mirrors the
 * server's svs.pmp, pushed via Q2X_G32_MSG_SETPMP (PmoveInit defaults until then). */
static pmoveParams_t g_pmp;
static int g_dbg;
static int g_current_clientthink_ent = Q2X_G32_ENTNULL;
static void g32_Pmove(void *pmove)
{
    pmove_old_t *pm = (pmove_old_t *)pmove;
    q2x_g32_pmove_old_t w;
    memset(&w, 0, sizeof(w));
    w.s = pm->s;
    w.cmd = pm->cmd;
    w.snapinitial = pm->snapinitial;
    q2x_g32_engcall_t c = mk(Q2X_G32_ENG_PMOVE_OLD);
    c.ent = g_current_clientthink_ent;
    c.i0 = (pm->s.pm_type == PM_DEAD || pm->s.pm_type == PM_GIB) ? MASK_DEADSOLID : MASK_PLAYERSOLID;
    memcpy(c.s0, &w, sizeof(w));

    int gz0 = pm->s.origin[2];
    q2x_g32_engret_t r = eng_call(&c);
    memcpy(&w, r.s0, sizeof(w));

    pm->s = w.s;
    pm->cmd = w.cmd;
    pm->snapinitial = w.snapinitial;
    pm->numtouch = w.numtouch;
    if (pm->numtouch < 0) pm->numtouch = 0;
    if (pm->numtouch > MAXTOUCH) pm->numtouch = MAXTOUCH;
    for (int i = 0; i < pm->numtouch; i++)
        pm->touchents[i] = index_to_ent(w.touchents[i]);
    wire_to_v(&w.viewangles, pm->viewangles);
    pm->viewheight = w.viewheight;
    wire_to_v(&w.mins, pm->mins);
    wire_to_v(&w.maxs, pm->maxs);
    pm->groundentity = index_to_ent(w.groundentity);
    pm->watertype = w.watertype;
    pm->waterlevel = w.waterlevel;
    if (g_dbg) {
        static int n;
        edict_t *gnd = pm->groundentity;
        int gidx = gnd ? ent_to_index(gnd) : -1;
        int gsolid = gnd ? (int)gnd->solid : -1;
        /* log when standing on a non-world solid (a plat) or every ~32 calls */
        if ((gnd && gsolid == SOLID_BSP && gidx > 0) || (++n % 32 == 0))
            Com_LPrintf(PRINT_ALL, "[g32 pmove] z %d->%d ground=e%d solid=%d cmd(f=%d u=%d)\n",
                        gz0, pm->s.origin[2], gidx, gsolid, pm->cmd.forwardmove, pm->cmd.upmove);
    }
}

static void install_imports(void)
{
    memset(&gi_table, 0, sizeof(gi_table));
    gi_table.bprintf = g32_bprintf;
    gi_table.dprintf = g32_dprintf;
    gi_table.cprintf = g32_cprintf;
    gi_table.centerprintf = g32_centerprintf;
    gi_table.sound = g32_sound;
    gi_table.positioned_sound = g32_positioned_sound;
    gi_table.configstring = g32_configstring;
    gi_table.error = g32_error;
    gi_table.modelindex = g32_modelindex;
    gi_table.soundindex = g32_soundindex;
    gi_table.imageindex = g32_imageindex;
    gi_table.setmodel = g32_setmodel;
    gi_table.trace = g32_trace;
    gi_table.pointcontents = g32_pointcontents;
    gi_table.inPVS = g32_inPVS;
    gi_table.inPHS = g32_inPHS;
    gi_table.SetAreaPortalState = g32_SetAreaPortalState;
    gi_table.AreasConnected = g32_AreasConnected;
    gi_table.linkentity = g32_linkentity;
    gi_table.unlinkentity = g32_unlinkentity;
    gi_table.BoxEdicts = g32_BoxEdicts;
    gi_table.Pmove = g32_Pmove;
    gi_table.multicast = g32_multicast;
    gi_table.unicast = g32_unicast;
    gi_table.WriteChar = g32_WriteChar;
    gi_table.WriteByte = g32_WriteByte;
    gi_table.WriteShort = g32_WriteShort;
    gi_table.WriteLong = g32_WriteLong;
    gi_table.WriteFloat = g32_WriteFloat;
    gi_table.WriteString = g32_WriteString;
    gi_table.WritePosition = g32_WritePosition;
    gi_table.WriteDir = g32_WriteDir;
    gi_table.WriteAngle = g32_WriteAngle;
    gi_table.TagMalloc = g32_TagMalloc;
    gi_table.TagFree = g32_TagFree;
    gi_table.FreeTags = g32_FreeTags;
    gi_table.cvar = g32_cvar;
    gi_table.cvar_set = g32_cvar_set;
    gi_table.cvar_forceset = g32_cvar_forceset;
    gi_table.argc = g32_argc;
    gi_table.argv = g32_argv;
    gi_table.args = g32_args;
    gi_table.AddCommandString = g32_AddCommandString;
    gi_table.DebugGraph = g32_DebugGraph;
}

/* ---------- public-edict snapshot (helper -> engine) ---------- */
static q2x_g32_edict_pub_t *g_snap = NULL;
static q2x_g32_edict_pub_t *g_current = NULL;
static q2x_g32_edict_pub_t *g_published = NULL;
static int                   g_snap_cap = 0;
static int                   g_published_count = 0;

static int reserve_snapshot_arrays(int count)
{
    if (count <= g_snap_cap)
        return 1;

    q2x_g32_edict_pub_t *n = (q2x_g32_edict_pub_t *)realloc(
        g_snap, (size_t)count * sizeof(*g_snap));
    if (!n)
        return 0;
    g_snap = n;

    n = (q2x_g32_edict_pub_t *)realloc(
        g_current, (size_t)count * sizeof(*g_current));
    if (!n)
        return 0;
    g_current = n;

    n = (q2x_g32_edict_pub_t *)realloc(
        g_published, (size_t)count * sizeof(*g_published));
    if (!n)
        return 0;
    g_published = n;
    g_snap_cap = count;
    return 1;
}

static void capture_edict_pub(int entnum, q2x_g32_edict_pub_t *pub)
{
    edict_t *e = index_to_ent(entnum);

    memset(pub, 0, sizeof(*pub));
    pub->ent_index = entnum;
    if (!e)
        return;

    pub->inuse     = e->inuse;
    pub->svflags   = e->svflags;
    pub->solid     = e->solid;
    pub->clipmask  = e->clipmask;
    pub->linkcount = e->linkcount;
    pub->owner_index = e->owner ? ent_to_index(e->owner) : Q2X_G32_ENTNULL;
    pub->areanum   = e->areanum;
    pub->areanum2  = e->areanum2;
    pub->num_clusters = e->num_clusters;
    pub->headnode  = e->headnode;
    for (int c = 0; c < MAX_ENT_CLUSTERS; c++)
        pub->clusternums[c] = e->clusternums[c];
    v_to_wire(e->mins, &pub->mins);
    v_to_wire(e->maxs, &pub->maxs);
    v_to_wire(e->absmin, &pub->absmin);
    v_to_wire(e->absmax, &pub->absmax);
    v_to_wire(e->size, &pub->size);
    pub->s = e->s;
    if (e->client) {
        gclient_old_t *cl = (gclient_old_t *)e->client;
        pub->has_client = 1;
        pub->ps        = cl->ps;
        pub->ping      = cl->ping;
        pub->clientNum = cl->clientNum;
    }
}

static void send_game_return(q2x_g32_gameret_t *ret, int clear_events,
                             int dirty_only)
{
    int ne = ge->num_edicts;
    if (ne < 0) ne = 0;
    if (ne > ge->max_edicts) ne = ge->max_edicts;

    ret->edict_size32 = ge->edict_size;
    ret->num_edicts32 = ne;
    ret->max_edicts32 = ge->max_edicts;
    ret->snapshot_mode = Q2X_G32_SNAPSHOT_INDEXED;
    ret->snapshot_count = 0;

    if (reserve_snapshot_arrays(ne)) {
        for (int i = 0; i < ne; i++) {
            edict_t *e = index_to_ent(i);
            capture_edict_pub(i, &g_current[i]);

            /* Events last one server frame. Capture first, then clear the
             * helper copy exactly as the in-process server does. */
            if (clear_events && e)
                e->s.event = 0;
        }

        if (dirty_only) {
            ret->snapshot_count = Q2X_G32_CollectDirty(
                g_current, ne, g_published, g_published_count, g_snap);
        } else {
            if (ne > 0) {
                memcpy(g_snap, g_current, (size_t)ne * sizeof(*g_snap));
                memcpy(g_published, g_current, (size_t)ne * sizeof(*g_published));
            }
            ret->snapshot_count = ne;
        }
        g_published_count = ne;
    } else if (clear_events) {
        for (int i = 0; i < ne; i++) {
            edict_t *e = index_to_ent(i);
            if (e)
                e->s.event = 0;
        }
    }

    int snapshot_count = ret->snapshot_count;
    uint32_t snaplen = (uint32_t)snapshot_count * (uint32_t)sizeof(q2x_g32_edict_pub_t);
    q2x_g32_msghdr_t h;
    h.magic = Q2X_G32_MAGIC;
    h.type = Q2X_G32_MSG_RETURN;
    h._pad = 0;
    h.length = (uint32_t)sizeof(*ret) + snaplen;
    write_full(g_write, &h, sizeof(h));
    write_full(g_write, ret, sizeof(*ret));
    if (snaplen)
        write_full(g_write, g_snap, snaplen);
}

static void free_snapshot_arrays(void)
{
    free(g_snap);
    free(g_current);
    free(g_published);
    g_snap = NULL;
    g_current = NULL;
    g_published = NULL;
    g_snap_cap = 0;
    g_published_count = 0;
}

/* ---------------- game-call dispatch ---------------- */
static void dispatch_game_call(const q2x_g32_gamecall_t *gc, const char *blob, uint32_t bloblen)
{
    (void)bloblen;
    q2x_g32_gameret_t ret; memset(&ret, 0, sizeof(ret));

    switch (gc->op) {
    case Q2X_G32_GAME_INIT:
        ge->Init();
        break;
    case Q2X_G32_GAME_SHUTDOWN:
        ge->Shutdown();
        break;
    case Q2X_G32_GAME_SPAWNENTITIES:
        ge->SpawnEntities(gc->s0, blob ? blob : "", gc->s2);
        break;
    case Q2X_G32_GAME_CLIENTCONNECT: {
        char userinfo[Q2X_G32_STRMAX];
        strncpy(userinfo, gc->s0, sizeof(userinfo) - 1); userinfo[sizeof(userinfo)-1] = 0;
        ret.iret = ge->ClientConnect(index_to_ent(gc->ent_index), userinfo);
        strncpy(ret.s0, userinfo, sizeof(ret.s0) - 1); ret.s0[sizeof(ret.s0)-1] = 0;
        break;
    }
    case Q2X_G32_GAME_CLIENTBEGIN:
        ge->ClientBegin(index_to_ent(gc->ent_index));
        break;
    case Q2X_G32_GAME_CLIENTUSERINFOCHANGED: {
        char userinfo[Q2X_G32_STRMAX];
        strncpy(userinfo, gc->s0, sizeof(userinfo) - 1); userinfo[sizeof(userinfo)-1] = 0;
        ge->ClientUserinfoChanged(index_to_ent(gc->ent_index), userinfo);
        break;
    }
    case Q2X_G32_GAME_CLIENTDISCONNECT:
        ge->ClientDisconnect(index_to_ent(gc->ent_index));
        break;
    case Q2X_G32_GAME_CLIENTCOMMAND:
        ge->ClientCommand(index_to_ent(gc->ent_index));
        break;
    case Q2X_G32_GAME_CLIENTTHINK: {
        usercmd_t cmd; memset(&cmd, 0, sizeof(cmd));
        memcpy(&cmd, gc->usercmd, gc->usercmd_len < sizeof(cmd) ? gc->usercmd_len : sizeof(cmd));
        g_current_clientthink_ent = gc->ent_index;
        ge->ClientThink(index_to_ent(gc->ent_index), &cmd);
        g_current_clientthink_ent = Q2X_G32_ENTNULL;
        break;
    }
    case Q2X_G32_GAME_RUNFRAME:
        ge->RunFrame();
        break;
    case Q2X_G32_GAME_SERVERCOMMAND:
        ge->ServerCommand();
        break;
    case Q2X_G32_GAME_WRITEGAME:  ge->WriteGame(gc->s0, gc->i0);  break;
    case Q2X_G32_GAME_READGAME:   ge->ReadGame(gc->s0);           break;
    case Q2X_G32_GAME_WRITELEVEL: ge->WriteLevel(gc->s0);         break;
    case Q2X_G32_GAME_READLEVEL:  ge->ReadLevel(gc->s0);          break;
    default: break;
    }

    /* After SHUTDOWN the game has freed its edicts, so a post-call snapshot would
     * read freed memory — send a bare return (no snapshot) instead. */
    if (gc->op == Q2X_G32_GAME_SHUTDOWN) {
        ret.edict_size32 = 0; ret.num_edicts32 = 0; ret.max_edicts32 = 0;
        ret.snapshot_mode = Q2X_G32_SNAPSHOT_INDEXED;
        free_snapshot_arrays();
        send_msg(Q2X_G32_MSG_RETURN, &ret, sizeof(ret));
    } else {
        /* clear events once per server frame, i.e. after RunFrame (matches the
         * engine clearing s.event after building the client frame). */
        send_game_return(&ret, gc->op == Q2X_G32_GAME_RUNFRAME,
                         gc->op == Q2X_G32_GAME_CLIENTTHINK);
    }
}

int main(int argc, char **argv)
{
    const char *dll = NULL;
    uintptr_t rh = 0, wh = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dll") && i + 1 < argc)              dll = argv[++i];
        else if (!strcmp(argv[i], "--read-handle") && i + 1 < argc)  rh = (uintptr_t)strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--write-handle") && i + 1 < argc) wh = (uintptr_t)strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--working-dir") && i + 1 < argc) SetCurrentDirectoryA(argv[++i]);
        else if (!strcmp(argv[i], "--debug")) g_dbg = 1;
    }
    g_read = (HANDLE)rh; g_write = (HANDLE)wh;
    if (!g_read || !g_write || !dll) return 2;

    q2x_g32_msghdr_t hdr;
    q2x_g32_hello_t hello;
    if (!read_full(g_read, &hdr, sizeof(hdr)) || hdr.magic != Q2X_G32_MAGIC
     || hdr.type != Q2X_G32_MSG_HELLO || hdr.length != sizeof(hello)
     || !read_full(g_read, &hello, sizeof(hello)))
        return 3;

    q2x_g32_ready_t ready; memset(&ready, 0, sizeof(ready));
    ready.proto_version = Q2X_G32_PROTO_VERSION;
    memcpy(ready.token, hello.token, Q2X_G32_TOKEN_LEN); ready.token[Q2X_G32_TOKEN_LEN-1] = 0;
    if (hello.proto_version != Q2X_G32_PROTO_VERSION) {
        ready.ok = 0; snprintf(ready.error, sizeof(ready.error), "proto mismatch helper=%u engine=%u", Q2X_G32_PROTO_VERSION, hello.proto_version);
        send_msg(Q2X_G32_MSG_READY, &ready, sizeof(ready)); return 4;
    }

    HMODULE mod = LoadLibraryA(dll);
    if (!mod) { ready.ok=0; snprintf(ready.error,sizeof(ready.error),"LoadLibrary(\"%s\") failed (err %lu)",dll,(unsigned long)GetLastError()); send_msg(Q2X_G32_MSG_READY,&ready,sizeof(ready)); return 5; }
    GetGameAPI_t getapi = (GetGameAPI_t)(void *)GetProcAddress(mod, "GetGameAPI");
    if (!getapi) { ready.ok=0; snprintf(ready.error,sizeof(ready.error),"GetGameAPI not exported"); send_msg(Q2X_G32_MSG_READY,&ready,sizeof(ready)); FreeLibrary(mod); return 6; }

    PmoveInit(&g_pmp);          /* defaults until the engine pushes svs.pmp */
    install_imports();
    ge = getapi(&gi_table);
    if (!ge) { ready.ok=0; snprintf(ready.error,sizeof(ready.error),"GetGameAPI returned NULL"); send_msg(Q2X_G32_MSG_READY,&ready,sizeof(ready)); FreeLibrary(mod); return 7; }

    ready.ok = 1; ready.game_api_version = ge->apiversion;
    ready.edict_size32 = ge->edict_size; ready.max_edicts32 = ge->max_edicts;
    send_msg(Q2X_G32_MSG_READY, &ready, sizeof(ready));

    for (;;) {
        if (!read_full(g_read, &hdr, sizeof(hdr)) || hdr.magic != Q2X_G32_MAGIC) break;
        if (hdr.type == Q2X_G32_MSG_SHUTDOWN) break;
        if (hdr.type == Q2X_G32_MSG_SETPMP && hdr.length == sizeof(g_pmp)) {
            if (!read_full(g_read, &g_pmp, sizeof(g_pmp))) break;
            continue;
        }
        if (hdr.type == Q2X_G32_MSG_CALL_GAME && hdr.length >= sizeof(q2x_g32_gamecall_t)) {
            q2x_g32_gamecall_t gc;
            if (!read_full(g_read, &gc, sizeof(gc))) break;
            uint32_t bloblen = hdr.length - (uint32_t)sizeof(gc);
            char *blob = NULL;
            if (bloblen) {
                blob = (char *)malloc(bloblen + 1);
                if (!blob || !read_full(g_read, blob, bloblen)) { free(blob); break; }
                blob[bloblen] = 0;
            }
            dispatch_game_call(&gc, blob, bloblen);
            free(blob);
        } else if (hdr.length) {
            /* drain unexpected payload */
            static unsigned char drain[65536];
            uint32_t n = hdr.length;
            while (n) { uint32_t c = n > sizeof(drain) ? (uint32_t)sizeof(drain) : n; if (!read_full(g_read, drain, c)) goto done; n -= c; }
        }
    }
done:
    /* The engine drives ge->Shutdown() via a CALL_GAME(SHUTDOWN) before sending
     * MSG_SHUTDOWN, so we must NOT call it again here.  On an abnormal pipe drop
     * the Job Object reaps us anyway. */
    FreeLibrary(mod);
    return 0;
}
