#include "http_progress_core.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static int checks;
static int failures;

#define CHECK(condition, ...) do {                                      \
        checks++;                                                       \
        if (!(condition)) {                                             \
            failures++;                                                 \
            printf("FAIL: ");                                          \
            printf(__VA_ARGS__);                                        \
            printf("\n");                                              \
        }                                                               \
    } while (0)

static void send_event(q2px_http_progress_model_t *model,
                       q2px_http_progress_event_kind_t kind,
                       unsigned source, q2px_http_progress_id_t id,
                       int64_t transferred, int64_t total)
{
    q2px_http_progress_event_t event;

    event.kind = kind;
    event.source = source;
    event.id = id;
    event.transferred = transferred;
    event.total = total;
    Q2PX_HttpProgressEvent(model, &event);
}

static void reset(q2px_http_progress_model_t *model)
{
    send_event(model, Q2PX_HTTP_PROGRESS_RESET, 0, 0, 0, 0);
}

static void expect_view(q2px_http_progress_model_t *model,
                        bool visible, q2px_http_progress_id_t id,
                        int percent, int64_t transferred, bool terminal,
                        const char *label)
{
    q2px_http_progress_view_t view = Q2PX_HttpProgressView(model);

    CHECK(view.visible == visible, "%s visibility: got %d want %d",
          label, (int)view.visible, (int)visible);
    CHECK(view.id == id, "%s id: got %" PRIuPTR " want %" PRIuPTR,
          label, view.id, id);
    CHECK(view.percent == percent, "%s percent: got %d want %d",
          label, view.percent, percent);
    CHECK(view.transferred == transferred,
          "%s bytes: got %" PRId64 " want %" PRId64,
          label, view.transferred, transferred);
    CHECK(view.terminal == terminal, "%s terminal: got %d want %d",
          label, (int)view.terminal, (int)terminal);
}

static void test_stable_running_owner_and_terminal_ack(void)
{
    q2px_http_progress_model_t model;

    memset(&model, 0xa5, sizeof(model));
    reset(&model);
    send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, 0, 1, 50, 100);
    send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, 1, 2, 0, 0);
    expect_view(&model, true, 1, 50, 50, false,
                "A50 plus B0 keeps A visible");

    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 0, 1, 100, 100);
    send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, 1, 2, 7, 0);
    expect_view(&model, true, 1, 100, 100, true,
                "A success is a terminal frame");

    Q2PX_HttpProgressDrawn(&model, 2);
    expect_view(&model, true, 1, 100, 100, true,
                "wrong draw acknowledgement cannot clear A");

    Q2PX_HttpProgressDrawn(&model, 1);
    expect_view(&model, true, 2, 0, 7, false,
                "B becomes visible only after A was drawn");
}

static void test_unknown_total_and_zero_byte_success(void)
{
    q2px_http_progress_model_t model;

    reset(&model);
    send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, 7, 7, 37, 0);
    expect_view(&model, true, 7, 0, 37, false,
                "unknown total reports bytes without fake progress");
    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 7, 7, 37, 0);
    expect_view(&model, true, 7, 100, 37, true,
                "unknown total still reaches terminal success");
    Q2PX_HttpProgressDrawn(&model, 7);
    expect_view(&model, false, 0, 0, 0, false,
                "drawn success leaves no stale row");

    reset(&model);
    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 8, 8, 0, 0);
    expect_view(&model, true, 8, 100, 0, true,
                "zero-byte HTTP 200 is complete");
}

static void test_failures_and_reset(void)
{
    q2px_http_progress_model_t model;

    reset(&model);
    send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, 3, 3, 12, 24);
    send_event(&model, Q2PX_HTTP_PROGRESS_FAILURE, 3, 3, 12, 24);
    expect_view(&model, false, 0, 0, 0, false,
                "failed transfer never becomes terminal success");

    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 4, 4, 9, 9);
    expect_view(&model, true, 4, 100, 9, true,
                "success exists before reset");
    reset(&model);
    expect_view(&model, false, 0, 0, 0, false,
                "reset clears terminal and running state");
}

static void test_terminal_priority_and_parallel_order(void)
{
    q2px_http_progress_model_t model;

    reset(&model);
    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 10, 10, 10, 10);
    expect_view(&model, true, 10, 100, 10, true,
                "first success latches when viewed");
    send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, 11, 11, 5, 10);
    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 11, 11, 10, 10);
    send_event(&model, Q2PX_HTTP_PROGRESS_FAILURE, 10, 10, 10, 10);
    expect_view(&model, true, 10, 100, 10, true,
                "latched terminal wins over later callbacks");
    Q2PX_HttpProgressDrawn(&model, 10);
    expect_view(&model, false, 0, 0, 0, false,
                "later completions do not create a visual backlog");

    reset(&model);
    send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, 0, 20, 50, 100);
    expect_view(&model, true, 20, 50, 50, false,
                "A is the visible owner");
    send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, 1, 21, 0, 100);
    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 1, 21, 100, 100);
    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 0, 20, 100, 100);
    expect_view(&model, true, 20, 100, 100, true,
                "visible owner wins simultaneous success");

    reset(&model);
    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 1, 31, 1, 1);
    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 0, 30, 1, 1);
    expect_view(&model, true, 31, 100, 1, true,
                "without owner success event order is stable");
}

static void test_source_reuse_and_fixed_capacity(void)
{
    q2px_http_progress_model_t model;
    unsigned source;

    reset(&model);
    send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, 0, 40, 4, 8);
    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS, 0, 40, 8, 8);
    send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, 0, 41, 3, 10);
    expect_view(&model, true, 40, 100, 8, true,
                "reused handle cannot overwrite its terminal queue entry");
    Q2PX_HttpProgressDrawn(&model, 40);
    expect_view(&model, true, 41, 30, 3, false,
                "reused handle owns the new running queue entry");

    reset(&model);
    for (source = 0; source < Q2PX_HTTP_PROGRESS_MAX_SOURCES; source++)
        send_event(&model, Q2PX_HTTP_PROGRESS_RUNNING, source,
                   (q2px_http_progress_id_t)source + 1, source + 1, 100);
    send_event(&model, Q2PX_HTTP_PROGRESS_SUCCESS,
               Q2PX_HTTP_PROGRESS_MAX_SOURCES, 99, 99, 99);
    expect_view(&model, true, 1, 1, 1, false,
                "out-of-range source cannot displace bounded state");
}

int main(void)
{
    test_stable_running_owner_and_terminal_ack();
    test_unknown_total_and_zero_byte_success();
    test_failures_and_reset();
    test_terminal_priority_and_parallel_order();
    test_source_reuse_and_fixed_capacity();

    printf("HTTP progress core: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
