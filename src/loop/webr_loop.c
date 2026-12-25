#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "loop/webr_loop.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#  define WEBR_LOOP_BACKEND_EPOLL 1
#  include <sys/epoll.h>
#  include <sys/eventfd.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#  define WEBR_LOOP_BACKEND_KQUEUE 1
#  include <sys/event.h>
#  include <sys/time.h>
#else
#  define WEBR_LOOP_BACKEND_POLL 1
#endif

/* ==========================================================================
 * Internal Types
 * ========================================================================== */

#define WEBR_LOOP_MAX_EVENTS       64
#define WEBR_LOOP_INIT_WATCH_CAP   16u
#define WEBR_LOOP_INIT_HEAP_CAP    16u
#define WEBR_LOOP_INIT_TMAP_CAP    32u
#define WEBR_LOOP_INIT_QUEUE_CAP   16u

#if defined(WEBR_LOOP_BACKEND_KQUEUE)
#  define WEBR_KQUEUE_WAKE_IDENT   ((uintptr_t)1u)
#endif

typedef struct webr_fd_watcher {
    webr_fd_t  fd;
    uint32_t   gen;
    uint32_t   events;
    webr_io_cb cb;
    void      *ud;
    bool       occupied;
    bool       tombstone;
} webr_fd_watcher_t;

typedef struct webr_timer_entry {
    webr_timer_id_t id;
    uint64_t        fire_at_ms;
    uint64_t        repeat_ms;
    uint64_t        seq;
    webr_timer_cb   cb;
    void           *ud;
    size_t          heap_idx;
    bool            in_heap;
    bool            in_queue;
    bool            cancelled;
} webr_timer_entry_t;

typedef struct webr_timer_map_slot {
    webr_timer_id_t     id; /* 0 = empty, UINT64_MAX = tombstone */
    webr_timer_entry_t *entry;
} webr_timer_map_slot_t;

#define WEBR_TMAP_TOMBSTONE UINT64_MAX

typedef struct webr_task_item {
    webr_task_cb        cb;
    void               *ud;
    webr_timer_entry_t *timer; /* non-NULL for internal timer tasks */
} webr_task_item_t;

typedef struct webr_task_queue {
    webr_task_item_t *items;
    size_t            head;
    size_t            len;
    size_t            cap;
} webr_task_queue_t;

struct webr_loop {
    webr_budget_t         *budget;
    webr_atomic_bool_t     cancelled;

#if defined(WEBR_LOOP_BACKEND_EPOLL)
    int                    epoll_fd;
    int                    wake_fd;
#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
    int                    kq_fd;
#else
    webr_fd_t              wake_pair[2]; /* [0]=read (polled), [1]=write (wakeup) */
    webr_pollfd_t         *poll_fds;
    webr_fd_t             *poll_raw_fds;
    uint32_t              *poll_gens;
    size_t                 poll_cap;
#endif

    /* FD watcher open-addressing hash table */
    webr_fd_watcher_t     *watchers;
    size_t                 watcher_cap;
    size_t                 watcher_count;
    size_t                 watcher_used; /* occupied + tombstones */
    uint32_t               next_watch_gen;

    /* Binary min-heap of timers */
    webr_timer_entry_t   **heap;
    size_t                 heap_len;
    size_t                 heap_cap;
    webr_timer_id_t        next_timer_id;
    uint64_t               next_timer_seq;

    /* Timer ID -> entry lookup map for O(1) lookup + O(log N) cancel */
    webr_timer_map_slot_t *tmap;
    size_t                 tmap_cap;
    size_t                 tmap_count;
    size_t                 tmap_used;

    /* 4-priority Macrotask FIFO ring-buffer queues */
    webr_task_queue_t      queues[WEBR_TASK_PRIO_COUNT];

    /* Microtask checkpoint callback */
    webr_microtask_cb      microtask_cb;
    void                  *microtask_ud;
};

/* ==========================================================================
 * Backend-Specific Helpers
 * ========================================================================== */

#if defined(WEBR_LOOP_BACKEND_EPOLL)

static uint32_t webr_to_epoll_events(uint32_t ev) {
    uint32_t mask = 0;
    if (ev & WEBR_IO_READ) {
        mask |= EPOLLIN;
    }
    if (ev & WEBR_IO_WRITE) {
        mask |= EPOLLOUT;
    }
    return mask;
}

static uint32_t epoll_to_webr_events(uint32_t mask) {
    uint32_t ev = 0;
    if (mask & (EPOLLIN | EPOLLPRI)) {
        ev |= WEBR_IO_READ;
    }
    if (mask & EPOLLOUT) {
        ev |= WEBR_IO_WRITE;
    }
    if (mask & (EPOLLERR | EPOLLHUP)) {
        ev |= WEBR_IO_ERR;
    }
    return ev;
}

static uint64_t pack_epoll_data(webr_fd_t fd, uint32_t gen) {
    return ((uint64_t)gen << 32) | (uint64_t)(uint32_t)(int)fd;
}

static webr_fd_t unpack_epoll_fd(uint64_t data) {
    return (webr_fd_t)(int)(uint32_t)(data & 0xFFFFFFFFu);
}

static uint32_t unpack_epoll_gen(uint64_t data) {
    return (uint32_t)(data >> 32);
}

static void drain_eventfd(int fd) {
    uint64_t val = 0;
    for (;;) {
        ssize_t n = read(fd, &val, sizeof(val));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
    }
}

#elif defined(WEBR_LOOP_BACKEND_KQUEUE)

static bool kqueue_apply_fd(int kq_fd, webr_fd_t fd, uint32_t old_ev, uint32_t new_ev, uint32_t gen) {
    struct kevent ch;
    bool had_r  = (old_ev & WEBR_IO_READ) != 0;
    bool want_r = (new_ev & WEBR_IO_READ) != 0;
    bool had_w  = (old_ev & WEBR_IO_WRITE) != 0;
    bool want_w = (new_ev & WEBR_IO_WRITE) != 0;

    if (want_r) {
        EV_SET(&ch, (uintptr_t)fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0,
               (void *)(uintptr_t)gen);
        if (kevent(kq_fd, &ch, 1, NULL, 0, NULL) != 0) {
            return false;
        }
    } else if (had_r) {
        EV_SET(&ch, (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        (void)kevent(kq_fd, &ch, 1, NULL, 0, NULL);
    }

    if (want_w) {
        EV_SET(&ch, (uintptr_t)fd, EVFILT_WRITE, EV_ADD | EV_ENABLE, 0, 0,
               (void *)(uintptr_t)gen);
        if (kevent(kq_fd, &ch, 1, NULL, 0, NULL) != 0) {
            return false;
        }
    } else if (had_w) {
        EV_SET(&ch, (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
        (void)kevent(kq_fd, &ch, 1, NULL, 0, NULL);
    }

    return true;
}

static void kqueue_remove_fd(int kq_fd, webr_fd_t fd, uint32_t old_ev) {
    struct kevent ch;
    if (old_ev & WEBR_IO_READ) {
        EV_SET(&ch, (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
        (void)kevent(kq_fd, &ch, 1, NULL, 0, NULL);
    }
    if (old_ev & WEBR_IO_WRITE) {
        EV_SET(&ch, (uintptr_t)fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
        (void)kevent(kq_fd, &ch, 1, NULL, 0, NULL);
    }
}

#else /* WEBR_LOOP_BACKEND_POLL (Windows WSAPoll / generic POSIX poll) */

static short webr_to_poll_events(uint32_t ev) {
    short mask = 0;
    if (ev & WEBR_IO_READ) {
        mask |= POLLIN;
    }
    if (ev & WEBR_IO_WRITE) {
        mask |= POLLOUT;
    }
    return mask;
}

static uint32_t poll_to_webr_events(short revents) {
    uint32_t ev = 0;
    if (revents & POLLIN) {
        ev |= WEBR_IO_READ;
    }
    if (revents & POLLOUT) {
        ev |= WEBR_IO_WRITE;
    }
    if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
        ev |= WEBR_IO_ERR;
    }
    return ev;
}

static void drain_wake_socket(webr_fd_t fd) {
    char buf[64];
    for (;;) {
        intptr_t n = webr_sock_recv(fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
    }
}

static bool poll_ensure_cap(webr_loop_t *loop, size_t need) {
    if (need <= loop->poll_cap) {
        return true;
    }
    size_t new_cap = (loop->poll_cap == 0) ? 16u : loop->poll_cap;
    while (new_cap < need) {
        new_cap *= 2u;
    }
    webr_pollfd_t *nfds = (webr_pollfd_t *)webr_budget_malloc(
        loop->budget, new_cap * sizeof(webr_pollfd_t));
    webr_fd_t *nraw = (webr_fd_t *)webr_budget_malloc(
        loop->budget, new_cap * sizeof(webr_fd_t));
    uint32_t *ngens = (uint32_t *)webr_budget_malloc(
        loop->budget, new_cap * sizeof(uint32_t));
    if (!nfds || !nraw || !ngens) {
        if (nfds)  webr_budget_free(loop->budget, nfds,  new_cap * sizeof(webr_pollfd_t));
        if (nraw)  webr_budget_free(loop->budget, nraw,  new_cap * sizeof(webr_fd_t));
        if (ngens) webr_budget_free(loop->budget, ngens, new_cap * sizeof(uint32_t));
        return false;
    }
    if (loop->poll_fds) {
        webr_budget_free(loop->budget, loop->poll_fds, loop->poll_cap * sizeof(webr_pollfd_t));
    }
    if (loop->poll_raw_fds) {
        webr_budget_free(loop->budget, loop->poll_raw_fds, loop->poll_cap * sizeof(webr_fd_t));
    }
    if (loop->poll_gens) {
        webr_budget_free(loop->budget, loop->poll_gens, loop->poll_cap * sizeof(uint32_t));
    }
    loop->poll_fds     = nfds;
    loop->poll_raw_fds = nraw;
    loop->poll_gens    = ngens;
    loop->poll_cap     = new_cap;
    return true;
}

#endif

/* ==========================================================================
 * Helpers: FD Watcher Hash Table
 * ========================================================================== */

static size_t fd_hash(webr_fd_t fd, size_t cap) {
    uint64_t x = (uint64_t)(uintptr_t)fd;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (size_t)x & (cap - 1u);
}

static bool watchers_rehash(webr_loop_t *loop, size_t new_cap) {
    webr_fd_watcher_t *next = (webr_fd_watcher_t *)webr_budget_calloc(
        loop->budget, new_cap, sizeof(webr_fd_watcher_t));
    if (!next) {
        return false;
    }
    for (size_t i = 0; i < loop->watcher_cap; i++) {
        if (loop->watchers[i].occupied) {
            size_t idx = fd_hash(loop->watchers[i].fd, new_cap);
            while (next[idx].occupied) {
                idx = (idx + 1u) & (new_cap - 1u);
            }
            next[idx]           = loop->watchers[i];
            next[idx].tombstone = false;
        }
    }
    if (loop->watchers) {
        webr_budget_free(loop->budget, loop->watchers,
                         loop->watcher_cap * sizeof(webr_fd_watcher_t));
    }
    loop->watchers     = next;
    loop->watcher_cap  = new_cap;
    loop->watcher_used = loop->watcher_count;
    return true;
}

static webr_fd_watcher_t *watchers_find(const webr_loop_t *loop, webr_fd_t fd) {
    if (!loop || loop->watcher_cap == 0 || loop->watcher_count == 0) {
        return NULL;
    }
    size_t mask = loop->watcher_cap - 1u;
    size_t idx  = fd_hash(fd, loop->watcher_cap);
    for (size_t probe = 0; probe < loop->watcher_cap; probe++) {
        webr_fd_watcher_t *slot = &loop->watchers[idx];
        if (!slot->occupied && !slot->tombstone) {
            return NULL;
        }
        if (slot->occupied && slot->fd == fd) {
            return slot;
        }
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static webr_fd_watcher_t *watchers_insert(webr_loop_t *loop, webr_fd_t fd) {
    if (loop->watcher_cap == 0 || (loop->watcher_used + 1u) * 4u > loop->watcher_cap * 3u) {
        size_t new_cap = (loop->watcher_cap == 0) ? WEBR_LOOP_INIT_WATCH_CAP : loop->watcher_cap;
        if ((loop->watcher_count + 1u) * 2u > new_cap) {
            new_cap *= 2u;
        }
        if (!watchers_rehash(loop, new_cap)) {
            return NULL;
        }
    }
    size_t             mask       = loop->watcher_cap - 1u;
    size_t             idx        = fd_hash(fd, loop->watcher_cap);
    webr_fd_watcher_t *first_tomb = NULL;

    for (size_t probe = 0; probe < loop->watcher_cap; probe++) {
        webr_fd_watcher_t *slot = &loop->watchers[idx];
        if (slot->occupied) {
            if (slot->fd == fd) {
                return slot;
            }
        } else if (slot->tombstone) {
            if (!first_tomb) {
                first_tomb = slot;
            }
        } else {
            webr_fd_watcher_t *dst = first_tomb ? first_tomb : slot;
            if (!dst->tombstone) {
                loop->watcher_used++;
            }
            dst->occupied  = true;
            dst->tombstone = false;
            dst->fd        = fd;
            loop->watcher_count++;
            return dst;
        }
        idx = (idx + 1u) & mask;
    }
    if (first_tomb) {
        first_tomb->occupied  = true;
        first_tomb->tombstone = false;
        first_tomb->fd        = fd;
        loop->watcher_count++;
        return first_tomb;
    }
    return NULL;
}

static bool watchers_remove(webr_loop_t *loop, webr_fd_t fd, uint32_t *out_old_ev) {
    webr_fd_watcher_t *slot = watchers_find(loop, fd);
    if (!slot) {
        return false;
    }
    if (out_old_ev) {
        *out_old_ev = slot->events;
    }
    slot->occupied  = false;
    slot->tombstone = true;
    slot->cb        = NULL;
    slot->ud        = NULL;
    slot->events    = 0;
    loop->watcher_count--;
    return true;
}

/* ==========================================================================
 * Helpers: Timer ID Map & Binary Min-Heap
 * ========================================================================== */

static size_t tmap_hash(webr_timer_id_t id, size_t cap) {
    uint64_t x = id;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (size_t)x & (cap - 1u);
}

static bool tmap_rehash(webr_loop_t *loop, size_t new_cap) {
    webr_timer_map_slot_t *next = (webr_timer_map_slot_t *)webr_budget_calloc(
        loop->budget, new_cap, sizeof(webr_timer_map_slot_t));
    if (!next) {
        return false;
    }
    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < loop->tmap_cap; i++) {
        webr_timer_id_t id = loop->tmap[i].id;
        if (id != 0 && id != WEBR_TMAP_TOMBSTONE) {
            size_t idx = tmap_hash(id, new_cap);
            while (next[idx].id != 0) {
                idx = (idx + 1u) & mask;
            }
            next[idx] = loop->tmap[i];
        }
    }
    if (loop->tmap) {
        webr_budget_free(loop->budget, loop->tmap,
                         loop->tmap_cap * sizeof(webr_timer_map_slot_t));
    }
    loop->tmap      = next;
    loop->tmap_cap  = new_cap;
    loop->tmap_used = loop->tmap_count;
    return true;
}

static bool tmap_put(webr_loop_t *loop, webr_timer_id_t id, webr_timer_entry_t *entry) {
    if (loop->tmap_cap == 0 || (loop->tmap_used + 1u) * 4u > loop->tmap_cap * 3u) {
        size_t new_cap = (loop->tmap_cap == 0) ? WEBR_LOOP_INIT_TMAP_CAP : loop->tmap_cap;
        if ((loop->tmap_count + 1u) * 2u > new_cap) {
            new_cap *= 2u;
        }
        if (!tmap_rehash(loop, new_cap)) {
            return false;
        }
    }
    size_t                 mask       = loop->tmap_cap - 1u;
    size_t                 idx        = tmap_hash(id, loop->tmap_cap);
    webr_timer_map_slot_t *first_tomb = NULL;

    for (size_t probe = 0; probe < loop->tmap_cap; probe++) {
        webr_timer_map_slot_t *slot = &loop->tmap[idx];
        if (slot->id == 0) {
            webr_timer_map_slot_t *dst = first_tomb ? first_tomb : slot;
            if (dst->id == 0) {
                loop->tmap_used++;
            }
            dst->id    = id;
            dst->entry = entry;
            loop->tmap_count++;
            return true;
        }
        if (slot->id == WEBR_TMAP_TOMBSTONE) {
            if (!first_tomb) {
                first_tomb = slot;
            }
        } else if (slot->id == id) {
            slot->entry = entry;
            return true;
        }
        idx = (idx + 1u) & mask;
    }
    if (first_tomb) {
        first_tomb->id    = id;
        first_tomb->entry = entry;
        loop->tmap_count++;
        return true;
    }
    return false;
}

static webr_timer_entry_t *tmap_remove(webr_loop_t *loop, webr_timer_id_t id) {
    if (loop->tmap_cap == 0 || loop->tmap_count == 0 || id == 0 || id == WEBR_TMAP_TOMBSTONE) {
        return NULL;
    }
    size_t mask = loop->tmap_cap - 1u;
    size_t idx  = tmap_hash(id, loop->tmap_cap);
    for (size_t probe = 0; probe < loop->tmap_cap; probe++) {
        webr_timer_map_slot_t *slot = &loop->tmap[idx];
        if (slot->id == 0) {
            return NULL;
        }
        if (slot->id == id) {
            webr_timer_entry_t *e = slot->entry;
            slot->id              = WEBR_TMAP_TOMBSTONE;
            slot->entry           = NULL;
            loop->tmap_count--;
            return e;
        }
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static bool timer_less(const webr_timer_entry_t *a, const webr_timer_entry_t *b) {
    if (a->fire_at_ms != b->fire_at_ms) {
        return a->fire_at_ms < b->fire_at_ms;
    }
    return a->seq < b->seq;
}

static void heap_swap(webr_loop_t *loop, size_t i, size_t j) {
    webr_timer_entry_t *tmp = loop->heap[i];
    loop->heap[i]           = loop->heap[j];
    loop->heap[j]           = tmp;
    loop->heap[i]->heap_idx = i;
    loop->heap[j]->heap_idx = j;
}

static void heap_sift_up(webr_loop_t *loop, size_t idx) {
    while (idx > 0) {
        size_t parent = (idx - 1u) / 2u;
        if (!timer_less(loop->heap[idx], loop->heap[parent])) {
            break;
        }
        heap_swap(loop, idx, parent);
        idx = parent;
    }
}

static void heap_sift_down(webr_loop_t *loop, size_t idx) {
    for (;;) {
        size_t left     = 2u * idx + 1u;
        size_t right    = 2u * idx + 2u;
        size_t smallest = idx;

        if (left < loop->heap_len && timer_less(loop->heap[left], loop->heap[smallest])) {
            smallest = left;
        }
        if (right < loop->heap_len && timer_less(loop->heap[right], loop->heap[smallest])) {
            smallest = right;
        }
        if (smallest == idx) {
            break;
        }
        heap_swap(loop, idx, smallest);
        idx = smallest;
    }
}

static bool heap_push(webr_loop_t *loop, webr_timer_entry_t *t) {
    if (loop->heap_len == loop->heap_cap) {
        size_t new_cap = (loop->heap_cap == 0) ? WEBR_LOOP_INIT_HEAP_CAP : loop->heap_cap * 2u;
        webr_timer_entry_t **next = (webr_timer_entry_t **)webr_budget_realloc(
            loop->budget, loop->heap,
            loop->heap_cap * sizeof(webr_timer_entry_t *),
            new_cap * sizeof(webr_timer_entry_t *));
        if (!next) {
            return false;
        }
        loop->heap     = next;
        loop->heap_cap = new_cap;
    }
    size_t idx         = loop->heap_len++;
    loop->heap[idx]    = t;
    t->heap_idx        = idx;
    t->in_heap         = true;
    heap_sift_up(loop, idx);
    return true;
}

static webr_timer_entry_t *heap_remove_at(webr_loop_t *loop, size_t idx) {
    if (idx >= loop->heap_len) {
        return NULL;
    }
    webr_timer_entry_t *removed = loop->heap[idx];
    loop->heap_len--;
    if (idx < loop->heap_len) {
        loop->heap[idx]           = loop->heap[loop->heap_len];
        loop->heap[idx]->heap_idx = idx;
        if (idx > 0 && timer_less(loop->heap[idx], loop->heap[(idx - 1u) / 2u])) {
            heap_sift_up(loop, idx);
        } else {
            heap_sift_down(loop, idx);
        }
    }
    removed->in_heap  = false;
    removed->heap_idx = SIZE_MAX;
    return removed;
}

static webr_timer_entry_t *heap_pop(webr_loop_t *loop) {
    if (loop->heap_len == 0) {
        return NULL;
    }
    return heap_remove_at(loop, 0);
}

/* ==========================================================================
 * Helpers: Priority Macrotask Ring-Buffer Queues
 * ========================================================================== */

static bool queue_push(webr_loop_t *loop, webr_task_prio_t prio, webr_task_item_t item) {
    webr_task_queue_t *q = &loop->queues[prio];
    if (q->len == q->cap) {
        size_t            new_cap = (q->cap == 0) ? WEBR_LOOP_INIT_QUEUE_CAP : q->cap * 2u;
        webr_task_item_t *next    = (webr_task_item_t *)webr_budget_malloc(
            loop->budget, new_cap * sizeof(webr_task_item_t));
        if (!next) {
            return false;
        }
        for (size_t i = 0; i < q->len; i++) {
            next[i] = q->items[(q->head + i) & (q->cap - 1u)];
        }
        if (q->items) {
            webr_budget_free(loop->budget, q->items, q->cap * sizeof(webr_task_item_t));
        }
        q->items = next;
        q->head  = 0;
        q->cap   = new_cap;
    }
    size_t tail    = (q->head + q->len) & (q->cap - 1u);
    q->items[tail] = item;
    q->len++;
    return true;
}

static bool queue_pop(webr_task_queue_t *q, webr_task_item_t *out) {
    if (q->len == 0) {
        return false;
    }
    *out    = q->items[q->head];
    q->head = (q->head + 1u) & (q->cap - 1u);
    q->len--;
    return true;
}

static void drain_expired_timers(webr_loop_t *loop) {
    if (loop->heap_len == 0) {
        return;
    }
    uint64_t now = webr_now_ms();
    while (loop->heap_len > 0 && loop->heap[0]->fire_at_ms <= now) {
        webr_timer_entry_t *t = loop->heap[0];
        webr_task_item_t    item;
        item.cb    = NULL;
        item.ud    = NULL;
        item.timer = t;

        if (!queue_push(loop, WEBR_TASK_P3_TIMER, item)) {
            break;
        }
        (void)heap_pop(loop);
        t->in_queue = true;
    }
}

static bool pop_next_macrotask(webr_loop_t *loop, webr_task_item_t *out) {
    for (int p = 0; p < (int)WEBR_TASK_PRIO_COUNT; p++) {
        webr_task_queue_t *q = &loop->queues[p];
        while (queue_pop(q, out)) {
            if (out->timer && out->timer->cancelled) {
                webr_budget_free(loop->budget, out->timer, sizeof(webr_timer_entry_t));
                continue;
            }
            return true;
        }
    }
    return false;
}

static void run_macrotask(webr_loop_t *loop, webr_task_item_t item) {
    if (item.timer) {
        webr_timer_entry_t *t = item.timer;
        if (t->cancelled) {
            t->in_queue = false;
            webr_budget_free(loop->budget, t, sizeof(webr_timer_entry_t));
            return;
        }
        webr_timer_id_t id        = t->id;
        webr_timer_cb   cb        = t->cb;
        void           *ud        = t->ud;
        uint64_t        repeat_ms = t->repeat_ms;

        if (repeat_ms == 0) {
            (void)tmap_remove(loop, id);
            t->in_queue = false;
            webr_budget_free(loop->budget, t, sizeof(webr_timer_entry_t));
            if (cb) {
                cb(id, ud);
            }
        } else {
            if (cb) {
                cb(id, ud);
            }
            t->in_queue = false;
            if (t->cancelled) {
                webr_budget_free(loop->budget, t, sizeof(webr_timer_entry_t));
            } else {
                t->fire_at_ms = webr_now_ms() + repeat_ms;
                t->seq        = ++loop->next_timer_seq;
                if (!heap_push(loop, t)) {
                    (void)tmap_remove(loop, id);
                    webr_budget_free(loop->budget, t, sizeof(webr_timer_entry_t));
                }
            }
        }
    } else if (item.cb) {
        item.cb(item.ud);
    }
}

static void run_microtask_checkpoint(webr_loop_t *loop) {
    if (loop->microtask_cb) {
        loop->microtask_cb(loop->microtask_ud);
    }
}

/* ==========================================================================
 * Public API
 * ========================================================================== */

webr_loop_t *webr_loop_create(webr_budget_t *budget) {
    if (!webr_platform_net_init()) {
        return NULL;
    }

    webr_loop_t *loop = (webr_loop_t *)webr_budget_calloc(budget, 1u, sizeof(webr_loop_t));
    if (!loop) {
        return NULL;
    }
    loop->budget         = budget;
    loop->next_watch_gen = 1u;
    webr_atomic_bool_init(&loop->cancelled, false);

#if defined(WEBR_LOOP_BACKEND_EPOLL)
    loop->epoll_fd = -1;
    loop->wake_fd  = -1;

    loop->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (loop->epoll_fd < 0) {
        webr_budget_free(budget, loop, sizeof(webr_loop_t));
        return NULL;
    }

    loop->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (loop->wake_fd < 0) {
        close(loop->epoll_fd);
        webr_budget_free(budget, loop, sizeof(webr_loop_t));
        return NULL;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events   = EPOLLIN;
    ev.data.u64 = pack_epoll_data((webr_fd_t)loop->wake_fd, 0u);
    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_ADD, loop->wake_fd, &ev) != 0) {
        close(loop->wake_fd);
        close(loop->epoll_fd);
        webr_budget_free(budget, loop, sizeof(webr_loop_t));
        return NULL;
    }
#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
    loop->kq_fd = kqueue();
    if (loop->kq_fd < 0) {
        webr_budget_free(budget, loop, sizeof(webr_loop_t));
        return NULL;
    }
    (void)webr_sock_set_cloexec((webr_fd_t)loop->kq_fd);

    struct kevent kev;
    EV_SET(&kev, WEBR_KQUEUE_WAKE_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    if (kevent(loop->kq_fd, &kev, 1, NULL, 0, NULL) != 0) {
        close(loop->kq_fd);
        webr_budget_free(budget, loop, sizeof(webr_loop_t));
        return NULL;
    }
#else
    loop->wake_pair[0] = WEBR_INVALID_FD;
    loop->wake_pair[1] = WEBR_INVALID_FD;
    if (!webr_sock_pair(loop->wake_pair, true)) {
        webr_budget_free(budget, loop, sizeof(webr_loop_t));
        return NULL;
    }
#endif

    return loop;
}

void webr_loop_destroy(webr_loop_t *loop) {
    if (!loop) {
        return;
    }

    for (int p = 0; p < (int)WEBR_TASK_PRIO_COUNT; p++) {
        webr_task_queue_t *q = &loop->queues[p];
        for (size_t i = 0; i < q->len; i++) {
            webr_task_item_t *it = &q->items[(q->head + i) & (q->cap - 1u)];
            if (it->timer) {
                webr_budget_free(loop->budget, it->timer, sizeof(webr_timer_entry_t));
            }
        }
        if (q->items) {
            webr_budget_free(loop->budget, q->items, q->cap * sizeof(webr_task_item_t));
        }
    }

    for (size_t i = 0; i < loop->heap_len; i++) {
        webr_budget_free(loop->budget, loop->heap[i], sizeof(webr_timer_entry_t));
    }
    if (loop->heap) {
        webr_budget_free(loop->budget, loop->heap, loop->heap_cap * sizeof(webr_timer_entry_t *));
    }
    if (loop->tmap) {
        webr_budget_free(loop->budget, loop->tmap, loop->tmap_cap * sizeof(webr_timer_map_slot_t));
    }
    if (loop->watchers) {
        webr_budget_free(loop->budget, loop->watchers,
                         loop->watcher_cap * sizeof(webr_fd_watcher_t));
    }

#if defined(WEBR_LOOP_BACKEND_EPOLL)
    if (loop->wake_fd >= 0) {
        close(loop->wake_fd);
    }
    if (loop->epoll_fd >= 0) {
        close(loop->epoll_fd);
    }
#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
    if (loop->kq_fd >= 0) {
        close(loop->kq_fd);
    }
#else
    if (loop->poll_fds) {
        webr_budget_free(loop->budget, loop->poll_fds, loop->poll_cap * sizeof(webr_pollfd_t));
    }
    if (loop->poll_raw_fds) {
        webr_budget_free(loop->budget, loop->poll_raw_fds, loop->poll_cap * sizeof(webr_fd_t));
    }
    if (loop->poll_gens) {
        webr_budget_free(loop->budget, loop->poll_gens, loop->poll_cap * sizeof(uint32_t));
    }
    webr_sock_close(loop->wake_pair[0]);
    webr_sock_close(loop->wake_pair[1]);
#endif

    webr_budget_free(loop->budget, loop, sizeof(webr_loop_t));
}

int webr_loop_get_epoll_fd(const webr_loop_t *loop) {
    if (!loop) {
        return -1;
    }
#if defined(WEBR_LOOP_BACKEND_EPOLL)
    return loop->epoll_fd;
#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
    return loop->kq_fd;
#else
    return -1;
#endif
}

void webr_loop_wakeup(webr_loop_t *loop) {
    if (!loop) {
        return;
    }
#if defined(WEBR_LOOP_BACKEND_EPOLL)
    if (loop->wake_fd < 0) {
        return;
    }
    uint64_t one = 1ULL;
    for (;;) {
        ssize_t r = write(loop->wake_fd, &one, sizeof(one));
        if (r < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
    if (loop->kq_fd < 0) {
        return;
    }
    struct kevent kev;
    EV_SET(&kev, WEBR_KQUEUE_WAKE_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    (void)kevent(loop->kq_fd, &kev, 1, NULL, 0, NULL);
#else
    if (loop->wake_pair[1] == WEBR_INVALID_FD) {
        return;
    }
    char byte = 1;
    (void)webr_sock_send(loop->wake_pair[1], &byte, 1u);
#endif
}

void webr_loop_cancel(webr_loop_t *loop) {
    if (!loop) {
        return;
    }
    webr_atomic_bool_store(&loop->cancelled, true);
    webr_loop_wakeup(loop);
}

void webr_loop_reset_cancel(webr_loop_t *loop) {
    if (!loop) {
        return;
    }
    webr_atomic_bool_store(&loop->cancelled, false);
}

bool webr_loop_is_cancelled(const webr_loop_t *loop) {
    if (!loop) {
        return false;
    }
    return webr_atomic_bool_load(&loop->cancelled);
}

bool webr_loop_watch_fd(webr_loop_t *loop, webr_fd_t fd, uint32_t events, webr_io_cb cb, void *ud) {
    if (!loop || fd == WEBR_INVALID_FD || !cb) {
        return false;
    }
#if defined(WEBR_LOOP_BACKEND_EPOLL)
    if (fd == (webr_fd_t)loop->wake_fd || fd == (webr_fd_t)loop->epoll_fd) {
        return false;
    }
#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
    if (fd == (webr_fd_t)loop->kq_fd) {
        return false;
    }
#else
    if (fd == loop->wake_pair[0] || fd == loop->wake_pair[1]) {
        return false;
    }
#endif

    if (watchers_find(loop, fd) != NULL) {
        return webr_loop_mod_fd(loop, fd, events, cb, ud);
    }

    uint32_t gen = loop->next_watch_gen++;
    if (gen == 0) {
        gen = loop->next_watch_gen++;
    }

#if defined(WEBR_LOOP_BACKEND_EPOLL)
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events   = webr_to_epoll_events(events);
    ev.data.u64 = pack_epoll_data(fd, gen);
    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_ADD, (int)fd, &ev) != 0) {
        return false;
    }
#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
    if (!kqueue_apply_fd(loop->kq_fd, fd, 0u, events, gen)) {
        return false;
    }
#endif

    webr_fd_watcher_t *w = watchers_insert(loop, fd);
    if (!w) {
#if defined(WEBR_LOOP_BACKEND_EPOLL)
        (void)epoll_ctl(loop->epoll_fd, EPOLL_CTL_DEL, (int)fd, NULL);
#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
        kqueue_remove_fd(loop->kq_fd, fd, events);
#endif
        return false;
    }
    w->gen    = gen;
    w->events = events;
    w->cb     = cb;
    w->ud     = ud;
    return true;
}

bool webr_loop_mod_fd(webr_loop_t *loop, webr_fd_t fd, uint32_t events, webr_io_cb cb, void *ud) {
    if (!loop || fd == WEBR_INVALID_FD || !cb) {
        return false;
    }
    webr_fd_watcher_t *w = watchers_find(loop, fd);
    if (!w) {
        return false;
    }

#if defined(WEBR_LOOP_BACKEND_EPOLL)
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events   = webr_to_epoll_events(events);
    ev.data.u64 = pack_epoll_data(fd, w->gen);
    if (epoll_ctl(loop->epoll_fd, EPOLL_CTL_MOD, (int)fd, &ev) != 0) {
        return false;
    }
#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
    if (!kqueue_apply_fd(loop->kq_fd, fd, w->events, events, w->gen)) {
        return false;
    }
#endif

    w->events = events;
    w->cb     = cb;
    w->ud     = ud;
    return true;
}

bool webr_loop_unwatch_fd(webr_loop_t *loop, webr_fd_t fd) {
    if (!loop || fd == WEBR_INVALID_FD) {
        return false;
    }
    uint32_t old_ev = 0;
    if (!watchers_remove(loop, fd, &old_ev)) {
        return false;
    }
#if defined(WEBR_LOOP_BACKEND_EPOLL)
    (void)epoll_ctl(loop->epoll_fd, EPOLL_CTL_DEL, (int)fd, NULL);
#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
    kqueue_remove_fd(loop->kq_fd, fd, old_ev);
#else
    (void)old_ev;
#endif
    return true;
}

webr_timer_id_t webr_loop_timer_add(webr_loop_t *loop, uint64_t delay_ms, uint64_t repeat_ms,
                                    webr_timer_cb cb, void *ud) {
    if (!loop || !cb) {
        return 0;
    }

    webr_timer_entry_t *t = (webr_timer_entry_t *)webr_budget_calloc(
        loop->budget, 1u, sizeof(webr_timer_entry_t));
    if (!t) {
        return 0;
    }

    webr_timer_id_t id = ++loop->next_timer_id;
    if (id == 0 || id == WEBR_TMAP_TOMBSTONE) {
        id = loop->next_timer_id = 1u;
    }

    uint64_t now  = webr_now_ms();
    t->id         = id;
    t->fire_at_ms = (delay_ms > UINT64_MAX - now) ? UINT64_MAX : (now + delay_ms);
    t->repeat_ms  = repeat_ms;
    t->seq        = ++loop->next_timer_seq;
    t->cb         = cb;
    t->ud         = ud;
    t->heap_idx   = SIZE_MAX;

    if (!tmap_put(loop, id, t)) {
        webr_budget_free(loop->budget, t, sizeof(webr_timer_entry_t));
        return 0;
    }
    if (!heap_push(loop, t)) {
        (void)tmap_remove(loop, id);
        webr_budget_free(loop->budget, t, sizeof(webr_timer_entry_t));
        return 0;
    }
    return id;
}

bool webr_loop_timer_cancel(webr_loop_t *loop, webr_timer_id_t id) {
    if (!loop || id == 0) {
        return false;
    }
    webr_timer_entry_t *t = tmap_remove(loop, id);
    if (!t) {
        return false;
    }
    t->cancelled = true;
    if (t->in_heap) {
        (void)heap_remove_at(loop, t->heap_idx);
    }
    if (!t->in_queue) {
        webr_budget_free(loop->budget, t, sizeof(webr_timer_entry_t));
    }
    return true;
}

bool webr_loop_post_task(webr_loop_t *loop, webr_task_prio_t prio, webr_task_cb cb, void *ud) {
    if (!loop || !cb || prio < WEBR_TASK_P0_ACTION || prio >= WEBR_TASK_PRIO_COUNT) {
        return false;
    }
    webr_task_item_t item;
    item.cb    = cb;
    item.ud    = ud;
    item.timer = NULL;
    return queue_push(loop, prio, item);
}

bool webr_loop_has_pending_tasks(const webr_loop_t *loop) {
    if (!loop) {
        return false;
    }
    for (int p = 0; p < (int)WEBR_TASK_PRIO_COUNT; p++) {
        if (loop->queues[p].len > 0) {
            return true;
        }
    }
    if (loop->heap_len > 0 && loop->heap[0]->fire_at_ms <= webr_now_ms()) {
        return true;
    }
    return false;
}

void webr_loop_set_microtask_cb(webr_loop_t *loop, webr_microtask_cb cb, void *ud) {
    if (!loop) {
        return;
    }
    loop->microtask_cb = cb;
    loop->microtask_ud = ud;
}

webr_status_t webr_loop_step(webr_loop_t *loop, int timeout_ms) {
    if (!loop) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (webr_loop_is_cancelled(loop)) {
        return WEBR_ERR_CANCELLED;
    }

    /* 1. Drain expired timers into P3 queue */
    drain_expired_timers(loop);

    /* 2. Run at most 1 highest-priority ready macrotask + microtask checkpoint */
    webr_task_item_t item;
    if (pop_next_macrotask(loop, &item)) {
        run_macrotask(loop, item);
        run_microtask_checkpoint(loop);
        return webr_loop_is_cancelled(loop) ? WEBR_ERR_CANCELLED : WEBR_OK;
    }

    /* 3. Compute effective wait timeout = min(timeout_ms, next_timer_ms) */
    int wait_ms = timeout_ms;
    if (loop->heap_len > 0) {
        uint64_t now     = webr_now_ms();
        uint64_t next_ms = (loop->heap[0]->fire_at_ms > now)
                               ? (loop->heap[0]->fire_at_ms - now)
                               : 0ULL;
        int next_int = (next_ms > (uint64_t)INT_MAX) ? INT_MAX : (int)next_ms;
        if (wait_ms < 0 || next_int < wait_ms) {
            wait_ms = next_int;
        }
    }

    int  n             = 0;
    bool dispatched_io = false;

#if defined(WEBR_LOOP_BACKEND_EPOLL)
    struct epoll_event events[WEBR_LOOP_MAX_EVENTS];
    n = epoll_wait(loop->epoll_fd, events, WEBR_LOOP_MAX_EVENTS, wait_ms);
    if (n < 0) {
        if (errno == EINTR) {
            return webr_loop_is_cancelled(loop) ? WEBR_ERR_CANCELLED : WEBR_OK;
        }
        return WEBR_ERR_INTERNAL;
    }

    for (int i = 0; i < n; i++) {
        webr_fd_t fd  = unpack_epoll_fd(events[i].data.u64);
        uint32_t  gen = unpack_epoll_gen(events[i].data.u64);

        if (fd == (webr_fd_t)loop->wake_fd) {
            drain_eventfd(loop->wake_fd);
            continue;
        }

        webr_fd_watcher_t *w = watchers_find(loop, fd);
        if (!w || w->gen != gen || !w->cb) {
            continue;
        }
        webr_io_cb cb       = w->cb;
        void      *ud       = w->ud;
        uint32_t   webr_evs = epoll_to_webr_events(events[i].events);
        dispatched_io       = true;
        cb(fd, webr_evs, ud);
    }

#elif defined(WEBR_LOOP_BACKEND_KQUEUE)
    struct kevent   events[WEBR_LOOP_MAX_EVENTS];
    struct timespec ts;
    struct timespec *tsp = NULL;
    if (wait_ms >= 0) {
        ts.tv_sec  = wait_ms / 1000;
        ts.tv_nsec = (long)(wait_ms % 1000) * 1000000L;
        tsp        = &ts;
    }
    n = kevent(loop->kq_fd, NULL, 0, events, WEBR_LOOP_MAX_EVENTS, tsp);
    if (n < 0) {
        if (errno == EINTR) {
            return webr_loop_is_cancelled(loop) ? WEBR_ERR_CANCELLED : WEBR_OK;
        }
        return WEBR_ERR_INTERNAL;
    }

    for (int i = 0; i < n; i++) {
        if (events[i].filter == EVFILT_USER && events[i].ident == WEBR_KQUEUE_WAKE_IDENT) {
            continue;
        }
        webr_fd_t fd  = (webr_fd_t)events[i].ident;
        uint32_t  gen = (uint32_t)(uintptr_t)events[i].udata;

        webr_fd_watcher_t *w = watchers_find(loop, fd);
        if (!w || w->gen != gen || !w->cb) {
            continue;
        }
        uint32_t webr_evs = 0;
        if (events[i].filter == EVFILT_READ) {
            webr_evs |= WEBR_IO_READ;
        } else if (events[i].filter == EVFILT_WRITE) {
            webr_evs |= WEBR_IO_WRITE;
        }
        if (events[i].flags & (EV_ERROR | EV_EOF)) {
            webr_evs |= WEBR_IO_ERR;
        }
        webr_io_cb cb = w->cb;
        void      *ud = w->ud;
        dispatched_io = true;
        cb(fd, webr_evs, ud);
    }

#else /* WEBR_LOOP_BACKEND_POLL (Windows WSAPoll) */
    size_t nfds = 1u + loop->watcher_count;
    if (!poll_ensure_cap(loop, nfds)) {
        return WEBR_ERR_OOM;
    }

    size_t idx = 0;
#if defined(_WIN32)
    loop->poll_fds[idx].fd      = (SOCKET)loop->wake_pair[0];
#else
    loop->poll_fds[idx].fd      = (int)loop->wake_pair[0];
#endif
    loop->poll_fds[idx].events  = POLLIN;
    loop->poll_fds[idx].revents = 0;
    loop->poll_raw_fds[idx]     = loop->wake_pair[0];
    loop->poll_gens[idx]        = 0u;
    idx++;

    for (size_t i = 0; i < loop->watcher_cap; i++) {
        if (loop->watchers[i].occupied) {
#if defined(_WIN32)
            loop->poll_fds[idx].fd      = (SOCKET)loop->watchers[i].fd;
#else
            loop->poll_fds[idx].fd      = (int)loop->watchers[i].fd;
#endif
            loop->poll_fds[idx].events  = webr_to_poll_events(loop->watchers[i].events);
            loop->poll_fds[idx].revents = 0;
            loop->poll_raw_fds[idx]     = loop->watchers[i].fd;
            loop->poll_gens[idx]        = loop->watchers[i].gen;
            idx++;
        }
    }

    n = webr_sock_poll(loop->poll_fds, idx, wait_ms);
    if (n < 0) {
        if (webr_sock_err_intr(webr_sock_last_errno())) {
            return webr_loop_is_cancelled(loop) ? WEBR_ERR_CANCELLED : WEBR_OK;
        }
        return WEBR_ERR_INTERNAL;
    }

    if (n > 0) {
        if (loop->poll_fds[0].revents & POLLIN) {
            drain_wake_socket(loop->wake_pair[0]);
        }
        for (size_t i = 1; i < idx; i++) {
            short rev = loop->poll_fds[i].revents;
            if (rev == 0) {
                continue;
            }
            webr_fd_t fd  = loop->poll_raw_fds[i];
            uint32_t  gen = loop->poll_gens[i];

            webr_fd_watcher_t *w = watchers_find(loop, fd);
            if (!w || w->gen != gen || !w->cb) {
                continue;
            }
            webr_io_cb cb       = w->cb;
            void      *ud       = w->ud;
            uint32_t   webr_evs = poll_to_webr_events(rev);
            dispatched_io       = true;
            cb(fd, webr_evs, ud);
        }
    }
#endif

    if (dispatched_io) {
        run_microtask_checkpoint(loop);
    } else if (n == 0 && !webr_loop_is_cancelled(loop)) {
        drain_expired_timers(loop);
        if (pop_next_macrotask(loop, &item)) {
            run_macrotask(loop, item);
            run_microtask_checkpoint(loop);
        }
    }

    return webr_loop_is_cancelled(loop) ? WEBR_ERR_CANCELLED : WEBR_OK;
}

webr_status_t webr_loop_run_until(webr_loop_t *loop, webr_pred_cb pred, void *ud, uint64_t deadline_ms) {
    if (!loop) {
        return WEBR_ERR_INVALID_ARG;
    }
    for (;;) {
        if (webr_loop_is_cancelled(loop)) {
            return WEBR_ERR_CANCELLED;
        }
        if (pred && pred(ud)) {
            return WEBR_OK;
        }

        int step_timeout = -1;
        if (deadline_ms > 0) {
            uint64_t now = webr_now_ms();
            if (now >= deadline_ms) {
                return WEBR_ERR_TIMEOUT;
            }
            uint64_t rem = deadline_ms - now;
            step_timeout = (rem > (uint64_t)INT_MAX) ? INT_MAX : (int)rem;
        }

        webr_status_t st = webr_loop_step(loop, step_timeout);
        if (st != WEBR_OK) {
            return st;
        }
    }
}
