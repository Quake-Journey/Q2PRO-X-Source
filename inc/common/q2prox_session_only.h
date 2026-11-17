/*
Q2PRO-X — session-only diagnostic cvar policy.

PO decision, 2026-08-09 (binding, project-wide): a built-in Q2PRO-X cvar whose
purpose is debugging, diagnostics, tracing, verbose logging, profiling,
instrumentation, test visualization, performance measurement, fault injection
or a developer-only A/B path must NEVER be persistent.  It may be changed for
the current process from the command line, from a direct local console or
keybinding, or from the menu.  A cfg file must never activate it, and a fresh
process starts from the production-safe default again.

The registry below is a compile-time, EXACT-NAME classification consulted by
the common cvar layer before any subsystem registers.  Names are never matched
by `_debug`/`perf` spelling: a substring guess is not a decision.  The
independent audit (`tools/check_q2prox_session_only_cvars.py`) cross-checks
this registry against real source registrations and against the cvar-info
debug metadata, so drift in either direction fails.
*/

#pragma once

#include <stdbool.h>

typedef struct cvar_s cvar_t;

/* True when `name` is classified session-only (diagnostics or an explicitly
 * transient UI mode such as ui_personal_menu_edit). Safe to call
 * before Cvar_Init and before any subsystem registration. */
bool Q2PROX_SessionOnly_IsName(const char *name);

/* Stamp the semantic flag and strip every persistence bit.  Idempotent, and
 * re-applied after any path that merges flags into an existing cvar
 * (Cvar_Get, Cvar_FullSet, seta, menu writes, migration scope stamping) so no
 * late path can resurrect persistence. */
void Q2PROX_SessionOnly_Apply(cvar_t *var);

/* Count of classified names — used by the audit and by `cvar_info`. */
int Q2PROX_SessionOnly_Count(void);

/* Enumerate the registry (0 <= index < count), for audits and diagnostics. */
const char *Q2PROX_SessionOnly_NameAt(int index);

/* One bounded summary per rejecting source instead of a line per stale
 * assignment.  `source` is a qpath or a short origin label. */
void Q2PROX_SessionOnly_NoteRejected(const char *source, const char *name);
void Q2PROX_SessionOnly_FlushRejected(void);

/* Names rejected so far this process, for the read-only info command. */
int Q2PROX_SessionOnly_RejectedCount(void);
int Q2PROX_SessionOnly_RejectedDropped(void);
const char *Q2PROX_SessionOnly_RejectedNameAt(int index);
const char *Q2PROX_SessionOnly_RejectedSourceAt(int index);
