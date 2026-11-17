#ifndef Q2PROX_HTTP_PROGRESS_CORE_H
#define Q2PROX_HTTP_PROGRESS_CORE_H

#include <stdbool.h>
#include <stdint.h>

#define Q2PX_HTTP_PROGRESS_MAX_SOURCES 16

/* A queue entry outlives the reusable CURL handle which downloads it. */
typedef uintptr_t q2px_http_progress_id_t;

typedef enum {
    Q2PX_HTTP_PROGRESS_RESET = 0,
    Q2PX_HTTP_PROGRESS_RUNNING,
    Q2PX_HTTP_PROGRESS_SUCCESS,
    Q2PX_HTTP_PROGRESS_FAILURE
} q2px_http_progress_event_kind_t;

typedef struct {
    q2px_http_progress_event_kind_t kind;
    unsigned                        source;
    q2px_http_progress_id_t         id;
    int64_t                         transferred;
    int64_t                         total;
} q2px_http_progress_event_t;

typedef struct {
    bool                        active;
    q2px_http_progress_id_t     id;
    int64_t                     transferred;
    int64_t                     total;
} q2px_http_progress_source_t;

typedef struct {
    q2px_http_progress_source_t sources[Q2PX_HTTP_PROGRESS_MAX_SOURCES];
    q2px_http_progress_id_t     visible_id;
    bool                        terminal_valid;
    bool                        terminal_locked;
    q2px_http_progress_id_t     terminal_id;
    int64_t                     terminal_transferred;
} q2px_http_progress_model_t;

typedef struct {
    bool                        visible;
    bool                        terminal;
    q2px_http_progress_id_t     id;
    int                         percent;
    int64_t                     transferred;
} q2px_http_progress_view_t;

void Q2PX_HttpProgressEvent(q2px_http_progress_model_t *model,
                            const q2px_http_progress_event_t *event);
q2px_http_progress_view_t
Q2PX_HttpProgressView(q2px_http_progress_model_t *model);
void Q2PX_HttpProgressDrawn(q2px_http_progress_model_t *model,
                            q2px_http_progress_id_t id);

#endif /* Q2PROX_HTTP_PROGRESS_CORE_H */
