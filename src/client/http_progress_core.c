#include "http_progress_core.h"

#include <string.h>

static int64_t nonnegative(int64_t value)
{
    return value > 0 ? value : 0;
}

static void clear_source(q2px_http_progress_source_t *source)
{
    memset(source, 0, sizeof(*source));
}

static int source_rank(const q2px_http_progress_source_t *source)
{
    if (source->transferred > 0 && source->total > 0)
        return 3;
    if (source->transferred > 0)
        return 2;
    return 1;
}

static q2px_http_progress_source_t *find_visible_source(
    q2px_http_progress_model_t *model)
{
    unsigned i;

    if (!model->visible_id)
        return NULL;

    for (i = 0; i < Q2PX_HTTP_PROGRESS_MAX_SOURCES; i++) {
        q2px_http_progress_source_t *source = &model->sources[i];

        if (source->active && source->id == model->visible_id)
            return source;
    }

    return NULL;
}

void Q2PX_HttpProgressEvent(q2px_http_progress_model_t *model,
                            const q2px_http_progress_event_t *event)
{
    q2px_http_progress_source_t *source;
    int64_t transferred;

    if (!model || !event)
        return;

    if (event->kind == Q2PX_HTTP_PROGRESS_RESET) {
        memset(model, 0, sizeof(*model));
        return;
    }

    if (event->source >= Q2PX_HTTP_PROGRESS_MAX_SOURCES || !event->id)
        return;

    source = &model->sources[event->source];
    transferred = nonnegative(event->transferred);

    switch (event->kind) {
    case Q2PX_HTTP_PROGRESS_RUNNING:
        if (source->active && source->id != event->id &&
            model->visible_id == source->id)
            model->visible_id = 0;
        source->active = true;
        source->id = event->id;
        source->transferred = transferred;
        source->total = nonnegative(event->total);
        break;

    case Q2PX_HTTP_PROGRESS_SUCCESS:
        if (source->active && source->id == event->id)
            clear_source(source);

        /* One completed row is enough: it proves completion without creating
         * a visual backlog when many tiny parallel files finish together.
         * Before publication, the currently visible transfer has priority;
         * once View() publishes a row it stays immutable until Drawn(). */
        if (!model->terminal_locked &&
            (!model->terminal_valid ||
             (event->id == model->visible_id &&
              model->terminal_id != model->visible_id))) {
            model->terminal_valid = true;
            model->terminal_id = event->id;
            model->terminal_transferred = transferred;
        }
        break;

    case Q2PX_HTTP_PROGRESS_FAILURE:
        if (source->active && source->id == event->id) {
            clear_source(source);
            if (model->visible_id == event->id)
                model->visible_id = 0;
        }
        break;

    default:
        break;
    }
}

q2px_http_progress_view_t
Q2PX_HttpProgressView(q2px_http_progress_model_t *model)
{
    q2px_http_progress_view_t view;
    q2px_http_progress_source_t *best;
    int best_rank;
    unsigned i;

    memset(&view, 0, sizeof(view));
    if (!model)
        return view;

    if (model->terminal_valid) {
        model->terminal_locked = true;
        view.visible = true;
        view.terminal = true;
        view.id = model->terminal_id;
        view.percent = 100; /* terminal success */
        view.transferred = model->terminal_transferred;
        return view;
    }

    best = find_visible_source(model);
    best_rank = best ? source_rank(best) : 0;
    for (i = 0; i < Q2PX_HTTP_PROGRESS_MAX_SOURCES; i++) {
        q2px_http_progress_source_t *candidate = &model->sources[i];
        int rank;

        if (!candidate->active)
            continue;
        rank = source_rank(candidate);
        if (!best || rank > best_rank) {
            best = candidate;
            best_rank = rank;
        }
    }

    if (!best) {
        model->visible_id = 0;
        return view;
    }

    model->visible_id = best->id;
    view.visible = true;
    view.id = best->id;
    view.transferred = best->transferred;
    if (best->total > 0) {
        if (best->transferred >= best->total)
            view.percent = 99;
        else
            view.percent = (int)(best->transferred * 100 / best->total);
    }
    return view;
}

void Q2PX_HttpProgressDrawn(q2px_http_progress_model_t *model,
                            q2px_http_progress_id_t id)
{
    if (!model || !model->terminal_valid || !model->terminal_locked ||
        model->terminal_id != id)
        return;

    model->terminal_valid = false;
    model->terminal_locked = false;
    model->terminal_id = 0;
    model->terminal_transferred = 0;
    if (model->visible_id == id)
        model->visible_id = 0;
}
