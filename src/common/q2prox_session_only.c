/*
Q2PRO-X — session-only diagnostic cvar registry and policy application.

See `inc/common/q2prox_session_only.h` for the binding PO rule.  This file is
the single authority the runtime consumes; the repository audit
(`tools/check_q2prox_session_only_cvars.py`) is an independent oracle that
compares it against real registrations and the cvar-info debug metadata.

Classification is SEMANTIC, one name at a time.  A cvar lands here when its
whole purpose is to observe, trace, measure, visualize, inject or A/B the
engine.  A cvar does NOT land here merely because its name contains "debug":
rendering-quality budgets, product profiles, gameplay preferences, screenshot
settings and passive counters stay persistent.  Where a single cvar carries
both a production value domain and a diagnostic mode, the diagnostic mode is
split into its own session-only control and the production domain keeps
persisting (see the split section at the end).
*/

#include "shared/shared.h"
#include "common/cvar.h"
#include "common/common.h"
#include "common/q2prox_session_only.h"

void Q2PROX_SessionOnly_Apply(cvar_t *var)
{
    if (!var || !var->name)
        return;
    if (!Q2PROX_SessionOnly_IsName(var->name))
        return;

    /* Semantic flag first, then strip EVERY persistence bit.  This runs again
     * after each flag-merging path, so a late `Cvar_Get` with CVAR_ARCHIVE, a
     * `Cvar_FullSet`, a `seta`, a menu write or migration scope stamping
     * cannot resurrect persistence. */
    var->flags |= CVAR_SESSION_ONLY;
    var->flags &= ~(CVAR_ARCHIVE | CVAR_Q2PROXCFG_GLOBAL | CVAR_Q2PROXCFG_LOCAL);
}

/* ------------------------------------------------------------------------ */
/* Bounded rejection reporting: one summary per source, never a line per      */
/* stale assignment.  Exact names stay available through the info command.    */
/* ------------------------------------------------------------------------ */

#define Q2PX_SO_MAX_REJECTED    64

static struct {
    char    name[64];
    char    source[MAX_QPATH];
} q2px_so_rejected_[Q2PX_SO_MAX_REJECTED];
static int  q2px_so_rejected_count_;
static int  q2px_so_rejected_dropped_;

static char q2px_so_pending_source_[MAX_QPATH];
static int  q2px_so_pending_count_;
static int  q2px_so_pending_first_ = -1;   /* index of the first entry in this run */
static int  q2px_so_pending_total_;        /* includes entries past the store cap */

void Q2PROX_SessionOnly_NoteRejected(const char *source, const char *name)
{
    if (!name)
        name = "?";
    if (!source || !source[0])
        source = "config";

    if (q2px_so_rejected_count_ < Q2PX_SO_MAX_REJECTED) {
        Q_strlcpy(q2px_so_rejected_[q2px_so_rejected_count_].name, name,
                  sizeof(q2px_so_rejected_[0].name));
        Q_strlcpy(q2px_so_rejected_[q2px_so_rejected_count_].source, source,
                  sizeof(q2px_so_rejected_[0].source));
        q2px_so_rejected_count_++;
    } else {
        q2px_so_rejected_dropped_++;
    }

    /* A new source flushes the previous summary so console ordering still
     * matches the order the files executed in.
     *
     * 2026-08-09: the count is derived from the RECORDED entries, not from a
     * second counter that could drift.  Three rejections printed "ignored 2"
     * because the two numbers were maintained separately; a summary that
     * disagrees with its own evidence is worse than no summary. */
    if (strcmp(q2px_so_pending_source_, source)) {
        Q2PROX_SessionOnly_FlushRejected();
        Q_strlcpy(q2px_so_pending_source_, source,
                  sizeof(q2px_so_pending_source_));
        q2px_so_pending_first_ = q2px_so_rejected_count_ - 1;
    }
    if (q2px_so_pending_first_ < 0)
        q2px_so_pending_first_ = q2px_so_rejected_count_ - 1;
    q2px_so_pending_count_ = q2px_so_rejected_count_ - q2px_so_pending_first_;
    q2px_so_pending_total_++;
}

void Q2PROX_SessionOnly_FlushRejected(void)
{
    if (!q2px_so_pending_count_)
        return;
    Com_Printf("Q2PRO-X: ignored %d session-only diagnostic assignment%s from "
               "\"%s\" (diagnostics never load from a cfg; "
               "see cvar_session_only_info)\n",
               q2px_so_pending_total_,
               q2px_so_pending_total_ == 1 ? "" : "s",
               q2px_so_pending_source_);
    q2px_so_pending_count_ = 0;
    q2px_so_pending_total_ = 0;
    q2px_so_pending_first_ = -1;
    q2px_so_pending_source_[0] = 0;
}

int Q2PROX_SessionOnly_RejectedCount(void)
{
    return q2px_so_rejected_count_;
}

int Q2PROX_SessionOnly_RejectedDropped(void)
{
    return q2px_so_rejected_dropped_;
}

const char *Q2PROX_SessionOnly_RejectedNameAt(int index)
{
    if (index < 0 || index >= q2px_so_rejected_count_)
        return NULL;
    return q2px_so_rejected_[index].name;
}

const char *Q2PROX_SessionOnly_RejectedSourceAt(int index)
{
    if (index < 0 || index >= q2px_so_rejected_count_)
        return NULL;
    return q2px_so_rejected_[index].source;
}
