#ifndef WEBR_LOOP_H
#define WEBR_LOOP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/webr_base.h"
#include "base/webr_platform.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * WebR Single-Threaded Cross-Platform Event Loop (RFC-0002 §5)
 *   - Linux:   epoll + eventfd
 *   - macOS:   kqueue + EVFILT_USER
 *   - Windows: WSAPoll + loopback wakeup socketpair
 * ========================================================================== */

typedef struct webr_loop webr_loop_t;

/* Non-blocking FD/socket interest flags */
enum {
    WEBR_IO_READ  = 1u << 0,
    WEBR_IO_WRITE = 1u << 1,
    WEBR_IO_ERR   = 1u << 2
};

/* Macrotask priority queues (RFC-0002 §5.2) */
typedef enum webr_task_prio {
    WEBR_TASK_P0_ACTION  = 0, /* Host-injected user actions */
    WEBR_TASK_P1_CHANNEL = 1, /* MessageChannel / postMessage (React 18+ scheduler) */
    WEBR_TASK_P2_IO      = 2, /* Network I/O completions */
    WEBR_TASK_P3_TIMER   = 3, /* Timers / virtual rAF */
    WEBR_TASK_PRIO_COUNT = 4
} webr_task_prio_t;

typedef uint64_t webr_timer_id_t;

typedef void (*webr_io_cb)(webr_fd_t fd, uint32_t events, void *ud);
typedef void (*webr_task_cb)(void *ud);
typedef void (*webr_timer_cb)(webr_timer_id_t id, void *ud);
typedef void (*webr_microtask_cb)(void *ud);
typedef bool (*webr_pred_cb)(void *ud);

/* Lifecycle */
webr_loop_t *webr_loop_create(webr_budget_t *budget);
void         webr_loop_destroy(webr_loop_t *loop);

/* Underlying OS poll fd for external host / AIOS integration:
 *   Linux: epoll fd | macOS/BSD: kqueue fd | Windows: -1
 */
int          webr_loop_get_epoll_fd(const webr_loop_t *loop);

/* Thread-safe cancellation & wakeup */
void         webr_loop_wakeup(webr_loop_t *loop);
void         webr_loop_cancel(webr_loop_t *loop);
void         webr_loop_reset_cancel(webr_loop_t *loop);
bool         webr_loop_is_cancelled(const webr_loop_t *loop);

/* File descriptor / socket registration */
bool         webr_loop_watch_fd(webr_loop_t *loop, webr_fd_t fd, uint32_t events, webr_io_cb cb, void *ud);
bool         webr_loop_mod_fd(webr_loop_t *loop, webr_fd_t fd, uint32_t events, webr_io_cb cb, void *ud);
bool         webr_loop_unwatch_fd(webr_loop_t *loop, webr_fd_t fd);

/* Min-heap timer wheel */
webr_timer_id_t webr_loop_timer_add(webr_loop_t *loop, uint64_t delay_ms, uint64_t repeat_ms,
                                    webr_timer_cb cb, void *ud);
bool            webr_loop_timer_cancel(webr_loop_t *loop, webr_timer_id_t id);

/* Priority macrotask FIFO queues */
bool         webr_loop_post_task(webr_loop_t *loop, webr_task_prio_t prio, webr_task_cb cb, void *ud);
bool         webr_loop_has_pending_tasks(const webr_loop_t *loop);

/* Microtask checkpoint callback (invoked after every macrotask & I/O dispatch) */
void         webr_loop_set_microtask_cb(webr_loop_t *loop, webr_microtask_cb cb, void *ud);

/* Drive loop:
 * - step: executes at most one ready macrotask (or polls OS mux up to timeout_ms) + microtasks.
 * - run_until: drives loop until pred(ud) returns true, deadline_ms expires, or cancelled.
 */
webr_status_t webr_loop_step(webr_loop_t *loop, int timeout_ms);
webr_status_t webr_loop_run_until(webr_loop_t *loop, webr_pred_cb pred, void *ud, uint64_t deadline_ms);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_LOOP_H */
