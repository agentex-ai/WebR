#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "base/webr_base.h"
#include "base/webr_platform.h"
#include "loop/webr_loop.h"
#include "net/webr_net.h"
#include "../test_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * Minimal Zero-Dependency C11 Test Harness
 * ========================================================================== */

static int g_tests_run    = 0;
static int g_tests_failed = 0;
static int g_cur_failed   = 0;

#define ASSERT_TRUE(cond)                                                            \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "  FAIL %s:%d: expected true: %s\n", __FILE__, __LINE__, \
                    #cond);                                                          \
            g_cur_failed = 1;                                                        \
            return;                                                                  \
        }                                                                            \
    } while (0)

#define ASSERT_EQ_U64(actual, expected)                                              \
    do {                                                                             \
        uint64_t _a = (uint64_t)(actual);                                            \
        uint64_t _e = (uint64_t)(expected);                                          \
        if (_a != _e) {                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s (%llu) != %s (%llu)\n",                \
                    __FILE__, __LINE__, #actual, (unsigned long long)_a,             \
                    #expected, (unsigned long long)_e);                              \
            g_cur_failed = 1;                                                        \
            return;                                                                  \
        }                                                                            \
    } while (0)

#define ASSERT_EQ_I64(actual, expected)                                              \
    do {                                                                             \
        int64_t _a = (int64_t)(actual);                                              \
        int64_t _e = (int64_t)(expected);                                            \
        if (_a != _e) {                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s (%lld) != %s (%lld)\n",                \
                    __FILE__, __LINE__, #actual, (long long)_a,                      \
                    #expected, (long long)_e);                                       \
            g_cur_failed = 1;                                                        \
            return;                                                                  \
        }                                                                            \
    } while (0)

#define ASSERT_STR_EQ(actual, expected)                                              \
    do {                                                                             \
        const char *_a = (actual);                                                   \
        const char *_e = (expected);                                                 \
        if (!_a || !_e || strcmp(_a, _e) != 0) {                                     \
            fprintf(stderr, "  FAIL %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,      \
                    _a ? _a : "(null)", _e ? _e : "(null)");                         \
            g_cur_failed = 1;                                                        \
            return;                                                                  \
        }                                                                            \
    } while (0)

#define RUN_TEST(fn)                                                                 \
    do {                                                                             \
        g_tests_run++;                                                               \
        g_cur_failed = 0;                                                            \
        fn();                                                                        \
        if (g_cur_failed) {                                                          \
            g_tests_failed++;                                                        \
            fprintf(stderr, "[FAIL] %s\n", #fn);                                     \
        } else {                                                                     \
            printf("[PASS] %s\n", #fn);                                              \
        }                                                                            \
    } while (0)

static void free_buf_local(webr_buf_t *b) {
    if (!b) {
        return;
    }
    free(b->data);
    b->data = NULL;
    b->len  = 0;
}

/* ==========================================================================
 * 1. Event Loop Tests (Priorities, Microtasks, Timers, IO, Cross-Thread Cancel)
 * ========================================================================== */

typedef struct prio_log {
    char   seq[128];
    size_t len;
} prio_log_t;

typedef struct prio_task_arg {
    prio_log_t *log;
    char        tag;
} prio_task_arg_t;

static void prio_task_cb(void *ud) {
    prio_task_arg_t *a = (prio_task_arg_t *)ud;
    if (a->log->len + 1u < sizeof(a->log->seq)) {
        a->log->seq[a->log->len++] = a->tag;
        a->log->seq[a->log->len]   = '\0';
    }
}

static void prio_microtask_cb(void *ud) {
    prio_log_t *log = (prio_log_t *)ud;
    if (log->len + 1u < sizeof(log->seq)) {
        log->seq[log->len++] = 'm';
        log->seq[log->len]   = '\0';
    }
}

static void test_loop_priorities_and_microtasks(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 0);

    webr_loop_t *loop = webr_loop_create(&budget);
    ASSERT_TRUE(loop != NULL);
#if !defined(_WIN32)
    ASSERT_TRUE(webr_loop_get_epoll_fd(loop) >= 0);
#else
    ASSERT_TRUE(webr_loop_get_epoll_fd(loop) == -1);
#endif

    prio_log_t log;
    memset(&log, 0, sizeof(log));
    webr_loop_set_microtask_cb(loop, prio_microtask_cb, &log);

    prio_task_arg_t a_p3  = { &log, '3' };
    prio_task_arg_t a_p2  = { &log, '2' };
    prio_task_arg_t a_p1a = { &log, '1' };
    prio_task_arg_t a_p1b = { &log, 'b' };
    prio_task_arg_t a_p0a = { &log, '0' };
    prio_task_arg_t a_p0b = { &log, 'a' };

    ASSERT_TRUE(webr_loop_post_task(loop, WEBR_TASK_P3_TIMER, prio_task_cb, &a_p3));
    ASSERT_TRUE(webr_loop_post_task(loop, WEBR_TASK_P2_IO, prio_task_cb, &a_p2));
    ASSERT_TRUE(webr_loop_post_task(loop, WEBR_TASK_P1_CHANNEL, prio_task_cb, &a_p1a));
    ASSERT_TRUE(webr_loop_post_task(loop, WEBR_TASK_P1_CHANNEL, prio_task_cb, &a_p1b));
    ASSERT_TRUE(webr_loop_post_task(loop, WEBR_TASK_P0_ACTION, prio_task_cb, &a_p0a));
    ASSERT_TRUE(webr_loop_post_task(loop, WEBR_TASK_P0_ACTION, prio_task_cb, &a_p0b));

    ASSERT_TRUE(webr_loop_has_pending_tasks(loop));

    /* Each step executes strictly 1 macrotask followed immediately by microtask checkpoint */
    for (int i = 0; i < 6; i++) {
        ASSERT_EQ_U64(webr_loop_step(loop, 0), WEBR_OK);
        ASSERT_EQ_U64(log.len, (size_t)((i + 1) * 2));
    }
    ASSERT_TRUE(!webr_loop_has_pending_tasks(loop));
    ASSERT_STR_EQ(log.seq, "0mam1mbm2m3m");

    webr_loop_destroy(loop);
    ASSERT_EQ_U64(budget.used_bytes, 0);
}

typedef struct timer_test_ctx {
    webr_loop_t    *loop;
    int             order[8];
    int             order_len;
    int             repeat_hits;
    bool            cancelled_hit;
    webr_timer_id_t repeat_id;
} timer_test_ctx_t;

static void timer_oneshot_10(webr_timer_id_t id, void *ud) {
    (void)id;
    timer_test_ctx_t *ctx = (timer_test_ctx_t *)ud;
    ctx->order[ctx->order_len++] = 10;
}

static void timer_oneshot_30(webr_timer_id_t id, void *ud) {
    (void)id;
    timer_test_ctx_t *ctx = (timer_test_ctx_t *)ud;
    ctx->order[ctx->order_len++] = 30;
}

static void timer_oneshot_55(webr_timer_id_t id, void *ud) {
    (void)id;
    timer_test_ctx_t *ctx = (timer_test_ctx_t *)ud;
    ctx->order[ctx->order_len++] = 55;
}

static void timer_cancelled_cb(webr_timer_id_t id, void *ud) {
    (void)id;
    timer_test_ctx_t *ctx = (timer_test_ctx_t *)ud;
    ctx->cancelled_hit = true;
}

static void timer_repeat_cb(webr_timer_id_t id, void *ud) {
    timer_test_ctx_t *ctx = (timer_test_ctx_t *)ud;
    ctx->repeat_hits++;
    if (ctx->repeat_hits >= 3) {
        (void)webr_loop_timer_cancel(ctx->loop, id);
    }
}

static bool timer_test_done_pred(void *ud) {
    const timer_test_ctx_t *ctx = (const timer_test_ctx_t *)ud;
    return ctx->order_len == 3 && ctx->repeat_hits == 3;
}

static bool never_true_pred(void *ud) {
    (void)ud;
    return false;
}

static void test_loop_timers_and_timeout(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 0);

    webr_loop_t *loop = webr_loop_create(&budget);
    ASSERT_TRUE(loop != NULL);

    timer_test_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.loop = loop;

    webr_timer_id_t t55 = webr_loop_timer_add(loop, 55, 0, timer_oneshot_55, &ctx);
    webr_timer_id_t t10 = webr_loop_timer_add(loop, 10, 0, timer_oneshot_10, &ctx);
    webr_timer_id_t tc  = webr_loop_timer_add(loop, 15, 0, timer_cancelled_cb, &ctx);
    webr_timer_id_t t30 = webr_loop_timer_add(loop, 30, 0, timer_oneshot_30, &ctx);
    ctx.repeat_id       = webr_loop_timer_add(loop, 5, 10, timer_repeat_cb, &ctx);

    ASSERT_TRUE(t55 != 0 && t10 != 0 && tc != 0 && t30 != 0 && ctx.repeat_id != 0);
    ASSERT_TRUE(webr_loop_timer_cancel(loop, tc));
    ASSERT_TRUE(!webr_loop_timer_cancel(loop, tc)); /* double cancel returns false */

    uint64_t      deadline = webr_now_ms() + 2000u;
    webr_status_t st       = webr_loop_run_until(loop, timer_test_done_pred, &ctx, deadline);
    ASSERT_EQ_U64(st, WEBR_OK);
    ASSERT_EQ_I64(ctx.order_len, 3);
    ASSERT_EQ_I64(ctx.order[0], 10);
    ASSERT_EQ_I64(ctx.order[1], 30);
    ASSERT_EQ_I64(ctx.order[2], 55);
    ASSERT_EQ_I64(ctx.repeat_hits, 3);
    ASSERT_TRUE(!ctx.cancelled_hit);

    /* Verify deadline timeout */
    uint64_t short_dl = webr_now_ms() + 30u;
    ASSERT_EQ_U64(webr_loop_run_until(loop, never_true_pred, NULL, short_dl), WEBR_ERR_TIMEOUT);

    webr_loop_destroy(loop);
    ASSERT_EQ_U64(budget.used_bytes, 0);
}

typedef struct pipe_io_ctx {
    int  got_bytes;
    char buf[32];
} pipe_io_ctx_t;

static void pipe_read_cb(webr_fd_t fd, uint32_t events, void *ud) {
    pipe_io_ctx_t *ctx = (pipe_io_ctx_t *)ud;
    if (events & WEBR_IO_READ) {
        intptr_t n = webr_sock_recv(fd, ctx->buf, sizeof(ctx->buf) - 1u);
        if (n > 0) {
            ctx->got_bytes           = (int)n;
            ctx->buf[ctx->got_bytes] = '\0';
        }
    }
}

static void *cancel_thread_fn(void *arg) {
    webr_loop_t *loop = (webr_loop_t *)arg;
    test_sleep_ms(35u);
    webr_loop_cancel(loop);
    return NULL;
}

static void test_loop_io_and_cross_thread_cancel(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 0);

    webr_loop_t *loop = webr_loop_create(&budget);
    ASSERT_TRUE(loop != NULL);

    /* Test OS event loop FD watching with a cross-platform non-blocking socketpair */
    webr_fd_t fds[2] = { WEBR_INVALID_FD, WEBR_INVALID_FD };
    ASSERT_TRUE(webr_sock_pair(fds, true));

    pipe_io_ctx_t pctx;
    memset(&pctx, 0, sizeof(pctx));
    ASSERT_TRUE(webr_loop_watch_fd(loop, fds[0], WEBR_IO_READ, pipe_read_cb, &pctx));
    ASSERT_TRUE(webr_sock_send(fds[1], "ping", 4u) == 4);
    ASSERT_EQ_U64(webr_loop_step(loop, 100), WEBR_OK);
    ASSERT_EQ_I64(pctx.got_bytes, 4);
    ASSERT_STR_EQ(pctx.buf, "ping");
    ASSERT_TRUE(webr_loop_unwatch_fd(loop, fds[0]));
    webr_sock_close(fds[0]);
    webr_sock_close(fds[1]);

    /* Test cross-thread cancellation */
    test_thread_t thr;
    ASSERT_TRUE(test_thread_create(&thr, cancel_thread_fn, loop));

    uint64_t      t0 = webr_now_ms();
    webr_status_t st = webr_loop_run_until(loop, never_true_pred, NULL, t0 + 5000u);
    uint64_t      dt = webr_now_ms() - t0;

    test_thread_join(thr);
    ASSERT_EQ_U64(st, WEBR_ERR_CANCELLED);
    ASSERT_TRUE(webr_loop_is_cancelled(loop));
    ASSERT_TRUE(dt < 1000u);

    webr_loop_reset_cancel(loop);
    ASSERT_TRUE(!webr_loop_is_cancelled(loop));

    webr_loop_destroy(loop);
    ASSERT_EQ_U64(budget.used_bytes, 0);
}

/* ==========================================================================
 * 2. URL & SSRF Guard Tests
 * ========================================================================== */

static void test_url_parse_origin_and_schemes(void) {
    webr_parsed_url_t u;
    ASSERT_TRUE(webr_url_parse("HTTPS://Example.COM/a/b?k=v&x=1#frag", NULL, &u));
    ASSERT_STR_EQ(u.scheme, "https");
    ASSERT_STR_EQ(u.host, "example.com");
    ASSERT_EQ_U64(u.port, 443u);
    ASSERT_TRUE(!u.has_explicit_port);
    ASSERT_STR_EQ(u.path, "/a/b");
    ASSERT_STR_EQ(u.query, "k=v&x=1");
    ASSERT_STR_EQ(u.fragment, "frag");
    ASSERT_STR_EQ(u.href, "https://example.com/a/b?k=v&x=1#frag");
    webr_url_free(&u);

    /* Relative resolution + fragment without query (guards against Lexbor bug) */
    ASSERT_TRUE(webr_url_parse("../next#sec2", "http://LOCALHOST:8080/dir/page.html", &u));
    ASSERT_STR_EQ(u.scheme, "http");
    ASSERT_STR_EQ(u.host, "localhost");
    ASSERT_EQ_U64(u.port, 8080u);
    ASSERT_TRUE(u.has_explicit_port);
    ASSERT_STR_EQ(u.path, "/next");
    ASSERT_TRUE(u.query == NULL);
    ASSERT_STR_EQ(u.fragment, "sec2");
    ASSERT_STR_EQ(u.href, "http://localhost:8080/next#sec2");
    webr_url_free(&u);

    /* IPv6 URL host without brackets */
    ASSERT_TRUE(webr_url_parse("http://[::1]:9090/status", NULL, &u));
    ASSERT_STR_EQ(u.scheme, "http");
    ASSERT_STR_EQ(u.host, "::1");
    ASSERT_EQ_U64(u.port, 9090u);
    ASSERT_STR_EQ(u.path, "/status");
    webr_url_free(&u);

    /* Origin extraction and same-origin comparison */
    webr_sbuf_t orig;
    webr_sbuf_init(&orig, NULL);
    ASSERT_TRUE(webr_url_extract_origin("https://Example.COM:443/path", &orig));
    ASSERT_STR_EQ(orig.data, "https://example.com");
    ASSERT_TRUE(webr_url_extract_origin("http://127.0.0.1:8080/a", &orig));
    ASSERT_STR_EQ(orig.data, "http://127.0.0.1:8080");
    ASSERT_TRUE(webr_url_extract_origin("http://[::1]:8080/a", &orig));
    ASSERT_STR_EQ(orig.data, "http://[::1]:8080");
    ASSERT_TRUE(!webr_url_extract_origin("about:blank", &orig));
    webr_sbuf_free(&orig);

    ASSERT_TRUE(webr_url_same_origin("https://example.com:443/a", "https://EXAMPLE.com/b"));
    ASSERT_TRUE(!webr_url_same_origin("http://example.com/a", "https://example.com/a"));
    ASSERT_TRUE(!webr_url_same_origin("http://127.0.0.1:8080/a", "http://127.0.0.1:8081/a"));
    ASSERT_TRUE(!webr_url_same_origin("about:blank", "about:blank"));

    /* Allowed schemes */
    ASSERT_TRUE(webr_url_is_allowed_scheme("http"));
    ASSERT_TRUE(webr_url_is_allowed_scheme("https"));
    ASSERT_TRUE(webr_url_is_allowed_scheme("about"));
    ASSERT_TRUE(webr_url_is_allowed_scheme("data"));
    ASSERT_TRUE(!webr_url_is_allowed_scheme("file"));
    ASSERT_TRUE(!webr_url_is_allowed_scheme("ftp"));
    ASSERT_TRUE(!webr_url_is_allowed_scheme("gopher"));
    ASSERT_TRUE(!webr_url_is_allowed_scheme("javascript"));
}

static void test_ssrf_ip_ranges_and_resolve(void) {
    /* Blocked IPv4 ranges */
    static const char *const k_blocked_ips[] = {
        "0.0.0.0", "0.255.255.255",
        "10.0.0.1", "10.255.255.254",
        "100.64.0.1", "100.127.255.254",
        "127.0.0.1", "127.255.255.254",
        "169.254.169.254", "169.254.0.1",
        "172.16.0.1", "172.31.255.254",
        "192.168.0.1", "192.168.255.254",
        "224.0.0.1", "239.255.255.255", "240.0.0.1", "255.255.255.255",
        /* Blocked IPv6 */
        "::", "::1", "[::1]",
        "fc00::1", "fd12:3456:789a::1",
        "fe80::1", "fe80::1%eth0", "febf::1",
        "ff00::1", "ff02::1",
        /* IPv4-mapped IPv6 wrapping private/loopback/metadata */
        "::ffff:127.0.0.1",
        "::ffff:169.254.169.254",
        "::ffff:10.0.0.1",
        "::ffff:172.16.0.5",
        "::ffff:192.168.1.1",
        "::ffff:100.64.1.1",
        "::ffff:0.0.0.0",
        /* Malformed */
        "", "not-an-ip"
    };
    for (size_t i = 0; i < sizeof(k_blocked_ips) / sizeof(k_blocked_ips[0]); i++) {
        ASSERT_TRUE(webr_ssrf_is_blocked_ip(k_blocked_ips[i]));
    }
    ASSERT_TRUE(webr_ssrf_is_blocked_ip(NULL));

    /* Public IPs must be allowed */
    static const char *const k_allowed_ips[] = {
        "1.1.1.1", "8.8.8.8", "93.184.216.34",
        "100.63.255.255", "100.128.0.1",
        "172.15.255.255", "172.32.0.1",
        "192.167.1.1", "11.0.0.1", "223.255.255.254",
        "2606:2800:220:1:248:1893:25c8:1946",
        "2001:4860:4860::8888",
        "::ffff:93.184.216.34",
        "::ffff:1.1.1.1"
    };
    for (size_t i = 0; i < sizeof(k_allowed_ips) / sizeof(k_allowed_ips[0]); i++) {
        ASSERT_TRUE(!webr_ssrf_is_blocked_ip(k_allowed_ips[i]));
    }

    /* DNS resolution + SSRF guard */
    webr_err_state_t err;
    webr_err_init(&err);
    char ip[64];

    ASSERT_EQ_U64(webr_net_resolve_host("127.0.0.1", 80, true, ip, sizeof(ip), &err),
                  WEBR_ERR_SSRF_BLOCKED);
    ASSERT_EQ_U64(webr_net_resolve_host("localhost", 80, true, ip, sizeof(ip), &err),
                  WEBR_ERR_SSRF_BLOCKED);
    ASSERT_EQ_U64(webr_net_resolve_host("::1", 80, true, ip, sizeof(ip), &err),
                  WEBR_ERR_SSRF_BLOCKED);

    ASSERT_EQ_U64(webr_net_resolve_host("127.0.0.1", 8080, false, ip, sizeof(ip), &err), WEBR_OK);
    ASSERT_STR_EQ(ip, "127.0.0.1");

    ASSERT_EQ_U64(webr_net_resolve_host("93.184.216.34", 443, true, ip, sizeof(ip), &err), WEBR_OK);
    ASSERT_STR_EQ(ip, "93.184.216.34");

    webr_err_destroy(&err);
}

/* ==========================================================================
 * 3. RFC 6265bis Cookie Jar Tests
 * ========================================================================== */

static void test_cookie_jar_rfc6265_and_psl(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 0);

    webr_cookie_jar_t *jar = webr_cookie_jar_create(&budget);
    ASSERT_TRUE(jar != NULL);

    /* Public Suffix List */
    ASSERT_TRUE(webr_cookie_is_public_suffix("com"));
    ASSERT_TRUE(webr_cookie_is_public_suffix(".org"));
    ASSERT_TRUE(webr_cookie_is_public_suffix("co.uk"));
    ASSERT_TRUE(webr_cookie_is_public_suffix("com.cn"));
    ASSERT_TRUE(webr_cookie_is_public_suffix("github.io"));
    ASSERT_TRUE(webr_cookie_is_public_suffix("vercel.app"));
    ASSERT_TRUE(webr_cookie_is_public_suffix("pages.dev"));
    ASSERT_TRUE(webr_cookie_is_public_suffix("herokuapp.com"));
    ASSERT_TRUE(!webr_cookie_is_public_suffix("example.com"));
    ASSERT_TRUE(!webr_cookie_is_public_suffix("app.github.io"));

    /* Supercookie rejected by PSL */
    ASSERT_TRUE(!webr_cookie_jar_set(jar, "https://app.github.io/",
                                     "evil=1; Domain=github.io; Path=/", 31, false));
    ASSERT_TRUE(!webr_cookie_jar_set(jar, "https://shop.co.uk/",
                                     "evil=1; Domain=co.uk; Path=/", 28, false));
    ASSERT_TRUE(!webr_cookie_jar_set(jar, "https://a.example.com/",
                                     "evil=1; Domain=com; Path=/", 26, false));
    ASSERT_EQ_U64(webr_cookie_jar_count(jar), 0u);

    /* Domain matching (host-only vs domain-suffix) + Path matching + longest-path sort */
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://app.example.com/v1/items",
                                    "hostonly=1; Path=/", 18, false));
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://app.example.com/v1/items",
                                    "shared=2; Domain=example.com; Path=/", 36, false));
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://app.example.com/v1/items",
                                    "deep=3; Domain=example.com; Path=/v1", 36, false));

    webr_sbuf_t hdr;
    webr_sbuf_init(&hdr, NULL);

    ASSERT_TRUE(webr_cookie_jar_build_header(jar, "https://app.example.com/v1/x",
                                             false, true, true, &hdr));
    /* /v1 sorted ahead of / cookies */
    ASSERT_STR_EQ(hdr.data, "deep=3; hostonly=1; shared=2");

    /* Subdomain sees domain cookies, NOT host-only; /v10 must NOT match /v1 */
    ASSERT_TRUE(webr_cookie_jar_build_header(jar, "https://sub.example.com/v10",
                                             false, true, true, &hdr));
    ASSERT_STR_EQ(hdr.data, "shared=2");

    /* Unrelated domain gets nothing */
    ASSERT_TRUE(webr_cookie_jar_build_header(jar, "https://notexample.com/v1",
                                             false, true, true, &hdr));
    ASSERT_EQ_U64(hdr.len, 0u);

    /* Secure + HttpOnly + JS isolation (distinct domain so shared=2 does not interfere) */
    ASSERT_TRUE(!webr_cookie_jar_set(jar, "http://sec.test.org/",
                                     "s=1; Secure", 11, false)); /* Secure over HTTP rejected */
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://sec.test.org/",
                                    "secret=abc; Secure; HttpOnly; Path=/", 36, false));
    /* JS cannot overwrite HttpOnly cookie */
    ASSERT_TRUE(!webr_cookie_jar_set(jar, "https://sec.test.org/",
                                     "secret=hijack; Path=/", 21, true));
    /* JS ignores HttpOnly attribute when creating its own cookie */
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://sec.test.org/",
                                    "jsval=ok; HttpOnly; Path=/", 26, true));
    ASSERT_TRUE(webr_cookie_jar_build_header(jar, "https://sec.test.org/",
                                             true, true, true, &hdr));
    ASSERT_STR_EQ(hdr.data, "jsval=ok");
    ASSERT_TRUE(webr_cookie_jar_build_header(jar, "https://sec.test.org/",
                                             false, true, true, &hdr));
    ASSERT_STR_EQ(hdr.data, "secret=abc; jsval=ok");
    /* Secure cookie not sent over HTTP */
    ASSERT_TRUE(webr_cookie_jar_build_header(jar, "http://sec.test.org/",
                                             false, true, true, &hdr));
    ASSERT_STR_EQ(hdr.data, "jsval=ok");

    /* SameSite=Strict / Lax (default) / None */
    ASSERT_TRUE(!webr_cookie_jar_set(jar, "https://ss.test.org/",
                                     "bad=1; SameSite=None", 20, false)); /* None needs Secure */
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://ss.test.org/",
                                    "st=1; SameSite=Strict; Path=/", 29, false));
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://ss.test.org/",
                                    "lx=2; Path=/", 12, false)); /* default Lax */
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://ss.test.org/",
                                    "nn=3; SameSite=None; Secure; Path=/", 35, false));

    /* Cross-site top-level nav: Lax + None sent, Strict omitted */
    ASSERT_TRUE(webr_cookie_jar_build_header(jar, "https://ss.test.org/",
                                             false, false, true, &hdr));
    ASSERT_STR_EQ(hdr.data, "lx=2; nn=3");
    /* Cross-site subresource: only None sent */
    ASSERT_TRUE(webr_cookie_jar_build_header(jar, "https://ss.test.org/",
                                             false, false, false, &hdr));
    ASSERT_STR_EQ(hdr.data, "nn=3");

    /* __Secure- and __Host- prefixes */
    ASSERT_TRUE(!webr_cookie_jar_set(jar, "https://pfx.test.org/",
                                     "__Secure-a=1; Path=/", 20, false)); /* missing Secure */
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://pfx.test.org/",
                                    "__Secure-a=1; Secure; Path=/", 28, false));
    ASSERT_TRUE(!webr_cookie_jar_set(jar, "https://pfx.test.org/",
                                     "__Host-h=1; Secure; Domain=pfx.test.org; Path=/",
                                     47, false)); /* Domain forbidden */
    ASSERT_TRUE(!webr_cookie_jar_set(jar, "https://pfx.test.org/",
                                     "__Host-h=1; Secure; Path=/sub", 29, false)); /* Path != / */
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://pfx.test.org/",
                                    "__Host-h=1; Secure; Path=/", 26, false));

    /* Oversized cookie (> 4096 bytes) must be rejected */
    char oversized[4200];
    oversized[0] = 'k';
    oversized[1] = '=';
    memset(oversized + 2, 'z', 4100u);
    oversized[4102] = '\0';
    ASSERT_TRUE(!webr_cookie_jar_set(jar, "https://pfx.test.org/", oversized, 4102u, false));

    /* Expires (IMF-fixdate / RFC850 / asctime) & Max-Age precedence */
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://exp.test.org/",
                                    "e1=v1; Expires=Wed, 21 Oct 2037 07:28:00 GMT; Path=/",
                                    52, false));
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://exp.test.org/",
                                    "e2=v2; Expires=Sunday, 06-Nov-37 08:49:37 GMT; Path=/",
                                    53, false));
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://exp.test.org/",
                                    "e3=v3; Expires=Sun Nov  6 08:49:37 2037; Path=/",
                                    47, false));
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://exp.test.org/",
                                    "old=x; Expires=Sun, 06 Nov 1994 08:49:37 GMT; Path=/",
                                    52, false));
    ASSERT_TRUE(webr_cookie_jar_build_header(jar, "https://exp.test.org/",
                                             false, true, true, &hdr));
    ASSERT_STR_EQ(hdr.data, "e1=v1; e2=v2; e3=v3");
    /* Max-Age=0 overrides future Expires and deletes e1 */
    ASSERT_TRUE(webr_cookie_jar_set(jar, "https://exp.test.org/",
                                    "e1=del; Expires=Wed, 21 Oct 2037 07:28:00 GMT; Max-Age=0; Path=/",
                                    64, false));
    ASSERT_TRUE(webr_cookie_jar_build_header(jar, "https://exp.test.org/",
                                             false, true, true, &hdr));
    ASSERT_STR_EQ(hdr.data, "e2=v2; e3=v3");

    /* JSON export redaction & full round-trip */
    webr_buf_t redacted = { NULL, 0 };
    ASSERT_EQ_U64(webr_cookie_jar_export_json(jar, false, &redacted), WEBR_OK);
    ASSERT_TRUE(strstr(redacted.data, "secret") != NULL);
    ASSERT_TRUE(strstr(redacted.data, "abc") == NULL); /* secret value redacted */
    ASSERT_TRUE(strstr(redacted.data, "[REDACTED]") != NULL);
    free_buf_local(&redacted);

    webr_buf_t full = { NULL, 0 };
    ASSERT_EQ_U64(webr_cookie_jar_export_json(jar, true, &full), WEBR_OK);
    ASSERT_TRUE(strstr(full.data, "abc") != NULL);

    webr_cookie_jar_t *jar2 = webr_cookie_jar_create(&budget);
    ASSERT_TRUE(jar2 != NULL);
    ASSERT_EQ_U64(webr_cookie_jar_import_json(jar2, full.data, full.len), WEBR_OK);
    ASSERT_EQ_U64(webr_cookie_jar_count(jar2), webr_cookie_jar_count(jar));
    ASSERT_TRUE(webr_cookie_jar_build_header(jar2, "https://sec.test.org/",
                                             false, true, true, &hdr));
    ASSERT_STR_EQ(hdr.data, "secret=abc; jsval=ok");
    free_buf_local(&full);

    /* Per-domain cap (150) & non-secure LRU eviction */
    webr_cookie_jar_destroy(jar2);
    jar2 = webr_cookie_jar_create(&budget);
    ASSERT_TRUE(jar2 != NULL);
    ASSERT_TRUE(webr_cookie_jar_set(jar2, "https://cap.test.org/",
                                    "keep_sec=1; Secure; Path=/", 26, false));
    ASSERT_TRUE(webr_cookie_jar_set(jar2, "https://cap.test.org/hot",
                                    "hot_ns=1; Path=/hot", 19, false));
    char cbuf[64];
    for (int i = 0; i < 155; i++) {
        if (i == 100) {
            /* Refresh hot_ns LRU timestamp without touching /cold cookies */
            ASSERT_TRUE(webr_cookie_jar_build_header(jar2, "https://cap.test.org/hot",
                                                     false, true, true, &hdr));
        }
        int n = snprintf(cbuf, sizeof(cbuf), "c%d=v%d; Path=/cold", i, i);
        ASSERT_TRUE(webr_cookie_jar_set(jar2, "https://cap.test.org/cold", cbuf, (size_t)n, false));
    }
    ASSERT_EQ_U64(webr_cookie_jar_count(jar2), 150u);
    ASSERT_TRUE(webr_cookie_jar_build_header(jar2, "https://cap.test.org/hot",
                                             false, true, true, &hdr));
    /* Secure cookie and recently-accessed hot_ns survived */
    ASSERT_TRUE(strstr(hdr.data, "keep_sec=1") != NULL);
    ASSERT_TRUE(strstr(hdr.data, "hot_ns=1") != NULL);
    ASSERT_TRUE(webr_cookie_jar_build_header(jar2, "https://cap.test.org/cold",
                                             false, true, true, &hdr));
    /* Untouched oldest c0 was evicted; newest c154 survived */
    ASSERT_TRUE(strstr(hdr.data, "c0=v0") == NULL);
    ASSERT_TRUE(strstr(hdr.data, "c154=v154") != NULL);

    webr_sbuf_free(&hdr);
    webr_cookie_jar_destroy(jar2);
    webr_cookie_jar_destroy(jar);
    ASSERT_EQ_U64(budget.used_bytes, 0);
}

/* ==========================================================================
 * 4. Origin-Partitioned Storage Tests
 * ========================================================================== */

static void test_storage_isolation_quota_and_json(void) {
    webr_budget_t budget;
    webr_budget_init(&budget, 0);

    webr_storage_t *st = webr_storage_create(&budget, 64u); /* tight 64-byte per-origin quota */
    ASSERT_TRUE(st != NULL);

    ASSERT_EQ_U64(webr_storage_set(st, "https://a.example", "token", "12345", 5), WEBR_OK);
    ASSERT_EQ_U64(webr_storage_set(st, "https://b.example", "token", "99999", 5), WEBR_OK);

    webr_str_view_t v = { NULL, 0 };
    ASSERT_TRUE(webr_storage_get(st, "https://a.example", "token", &v));
    ASSERT_STR_EQ(v.ptr, "12345");
    ASSERT_EQ_U64(v.len, 5u);

    ASSERT_TRUE(webr_storage_get(st, "https://b.example", "token", &v));
    ASSERT_STR_EQ(v.ptr, "99999");
    ASSERT_TRUE(!webr_storage_get(st, "http://a.example", "token", &v));

    /* Quota limit enforcement on origin A must NOT affect origin B or clobber existing key */
    char big[60];
    memset(big, 'x', sizeof(big));
    ASSERT_EQ_U64(webr_storage_set(st, "https://a.example", "overflow", big, sizeof(big)),
                  WEBR_ERR_RESOURCE_LIMIT);
    ASSERT_EQ_U64(webr_storage_origin_count(st, "https://a.example"), 1u);
    ASSERT_TRUE(webr_storage_get(st, "https://a.example", "token", &v));
    ASSERT_STR_EQ(v.ptr, "12345");

    /* Overwrite within quota succeeds */
    ASSERT_EQ_U64(webr_storage_set(st, "https://a.example", "token", "abcdef", 6), WEBR_OK);
    ASSERT_TRUE(webr_storage_get(st, "https://a.example", "token", &v));
    ASSERT_STR_EQ(v.ptr, "abcdef");

    /* Export/Import JSON round-trip */
    webr_buf_t json = { NULL, 0 };
    ASSERT_EQ_U64(webr_storage_export_json(st, &json), WEBR_OK);
    ASSERT_TRUE(strstr(json.data, "https://a.example") != NULL);
    ASSERT_TRUE(strstr(json.data, "abcdef") != NULL);

    webr_storage_t *st2 = webr_storage_create(&budget, 64u);
    ASSERT_TRUE(st2 != NULL);
    ASSERT_EQ_U64(webr_storage_import_json(st2, json.data, json.len), WEBR_OK);
    ASSERT_TRUE(webr_storage_get(st2, "https://a.example", "token", &v));
    ASSERT_STR_EQ(v.ptr, "abcdef");
    ASSERT_TRUE(webr_storage_get(st2, "https://b.example", "token", &v));
    ASSERT_STR_EQ(v.ptr, "99999");
    free_buf_local(&json);

    /* Remove & Clear */
    ASSERT_TRUE(webr_storage_remove(st, "https://a.example", "token"));
    ASSERT_EQ_U64(webr_storage_origin_count(st, "https://a.example"), 0u);
    webr_storage_clear_origin(st, "https://b.example");
    ASSERT_EQ_U64(webr_storage_origin_count(st, "https://b.example"), 0u);

    webr_storage_destroy(st2);
    webr_storage_destroy(st);
    ASSERT_EQ_U64(budget.used_bytes, 0);
}

/* ==========================================================================
 * 5. In-Process Loopback POSIX HTTP/1.1 Test Server & libcurl Integration Tests
 * ========================================================================== */

typedef struct http_test_server {
    test_sock_t       listen_fd;
    uint16_t          port;
    uint16_t          peer_port; /* second server port for cross-origin redirect */
    test_atomic_int_t stop;
    test_atomic_int_t blocked_hits;
    test_thread_t     thread;
} http_test_server_t;

static void send_all(test_sock_t fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t n = test_sock_send(fd, p, len);
        if (n <= 0) {
            if (n < 0 && test_sock_last_intr()) {
                continue;
            }
            break;
        }
        p += n;
        len -= (size_t)n;
    }
}

static bool find_header_value(const char *req, const char *hdr_name, char *out, size_t out_cap) {
    size_t      nlen = strlen(hdr_name);
    const char *p    = req;
    while ((p = strstr(p, "\r\n")) != NULL) {
        p += 2;
        if (p[0] == '\r' && p[1] == '\n') {
            break;
        }
        if (strncasecmp(p, hdr_name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            while (*v == ' ' || *v == '\t') {
                v++;
            }
            const char *eol = strstr(v, "\r\n");
            size_t      vlen = eol ? (size_t)(eol - v) : strlen(v);
            if (vlen >= out_cap) {
                vlen = out_cap - 1u;
            }
            memcpy(out, v, vlen);
            out[vlen] = '\0';
            return true;
        }
    }
    return false;
}

static void handle_client_conn(http_test_server_t *srv, test_sock_t cfd) {
    char   req[4096];
    size_t total = 0;

    while (total + 1u < sizeof(req)) {
        int pr = test_sock_poll_read(cfd, 500);
        if (pr <= 0) {
            break;
        }
        ssize_t n = test_sock_recv(cfd, req + total, sizeof(req) - 1u - total);
        if (n <= 0) {
            break;
        }
        total += (size_t)n;
        req[total] = '\0';
        if (strstr(req, "\r\n\r\n") != NULL) {
            break;
        }
    }
    if (total == 0) {
        return;
    }

    char method[16] = { 0 };
    char path[256]  = { 0 };
    (void)sscanf(req, "%15s %255s", method, path);

    char resp[1024];

    if (strcmp(path, "/hello") == 0) {
        const char *body = "<html><body>Hello WebR M1!</body></html>";
        int hlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 200 OK\r\n"
                            "Content-Type: text/html; charset=\"utf-8\"\r\n"
                            "X-WebR-Test: m1-ok\r\n"
                            "Content-Length: %zu\r\n"
                            "Connection: close\r\n\r\n",
                            strlen(body));
        send_all(cfd, resp, (size_t)hlen);
        /* Send in two writes to exercise streaming chunks */
        send_all(cfd, body, 12u);
        send_all(cfd, body + 12u, strlen(body) - 12u);
    } else if (strcmp(path, "/login") == 0) {
        int hlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 302 Found\r\n"
                            "Location: /protected\r\n"
                            "Set-Cookie: sess=tok_999; Path=/; HttpOnly; SameSite=Lax\r\n"
                            "Content-Length: 11\r\n"
                            "Connection: close\r\n\r\n"
                            "redirecting");
        send_all(cfd, resp, (size_t)hlen);
    } else if (strcmp(path, "/protected") == 0) {
        char cookie[256] = { 0 };
        bool ok          = find_header_value(req, "Cookie", cookie, sizeof(cookie)) &&
                           strstr(cookie, "sess=tok_999") != NULL;
        const char *body = ok ? "welcome-authed" : "unauthorized";
        int hlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 %s\r\n"
                            "Content-Type: text/plain; charset=utf-8\r\n"
                            "Content-Length: %zu\r\n"
                            "Connection: close\r\n\r\n%s",
                            ok ? "200 OK" : "401 Unauthorized",
                            strlen(body), body);
        send_all(cfd, resp, (size_t)hlen);
    } else if (strcmp(path, "/cross") == 0) {
        int hlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 302 Found\r\n"
                            "Location: http://127.0.0.1:%u/inspect\r\n"
                            "Content-Length: 0\r\n"
                            "Connection: close\r\n\r\n",
                            (unsigned)srv->peer_port);
        send_all(cfd, resp, (size_t)hlen);
    } else if (strcmp(path, "/inspect") == 0) {
        char auth[256]   = { 0 };
        char custom[256] = { 0 };
        bool has_auth    = find_header_value(req, "Authorization", auth, sizeof(auth));
        bool has_custom  = find_header_value(req, "X-Custom", custom, sizeof(custom));
        char body[512];
        int blen = snprintf(body, sizeof(body), "auth=%s;custom=%s",
                            has_auth ? auth : "NONE",
                            has_custom ? custom : "NONE");
        int hlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 200 OK\r\n"
                            "Content-Type: text/plain\r\n"
                            "Content-Length: %d\r\n"
                            "Connection: close\r\n\r\n",
                            blen);
        send_all(cfd, resp, (size_t)hlen);
        send_all(cfd, body, (size_t)blen);
    } else if (strcmp(path, "/post-redir") == 0) {
        int hlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 302 Found\r\n"
                            "Location: /method-echo\r\n"
                            "Content-Length: 0\r\n"
                            "Connection: close\r\n\r\n");
        send_all(cfd, resp, (size_t)hlen);
    } else if (strcmp(path, "/post-307") == 0) {
        int hlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 307 Temporary Redirect\r\n"
                            "Location: /method-echo\r\n"
                            "Content-Length: 0\r\n"
                            "Connection: close\r\n\r\n");
        send_all(cfd, resp, (size_t)hlen);
    } else if (strcmp(path, "/loop") == 0) {
        int hlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 302 Found\r\n"
                            "Location: /loop\r\n"
                            "Content-Length: 0\r\n"
                            "Connection: close\r\n\r\n");
        send_all(cfd, resp, (size_t)hlen);
    } else if (strcmp(path, "/slow") == 0) {
        test_sleep_ms(250u);
        const char *r = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nslow";
        send_all(cfd, r, strlen(r));
    } else if (strcmp(path, "/method-echo") == 0) {
        int hlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 200 OK\r\n"
                            "Content-Type: text/plain\r\n"
                            "Content-Length: %zu\r\n"
                            "Connection: close\r\n\r\n%s",
                            strlen(method), method);
        send_all(cfd, resp, (size_t)hlen);
    } else if (strcmp(path, "/blocked") == 0) {
        test_atomic_inc(&srv->blocked_hits);
        const char *r = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
        send_all(cfd, r, strlen(r));
    } else if (strcmp(path, "/big") == 0) {
        const size_t total_body = 65536u;
        int hlen = snprintf(resp, sizeof(resp),
                            "HTTP/1.1 200 OK\r\n"
                            "Content-Type: application/octet-stream\r\n"
                            "Content-Length: %zu\r\n"
                            "Connection: close\r\n\r\n",
                            total_body);
        send_all(cfd, resp, (size_t)hlen);
        char chunk[4096];
        memset(chunk, 'A', sizeof(chunk));
        for (size_t sent = 0; sent < total_body; sent += sizeof(chunk)) {
            ssize_t n = test_sock_send(cfd, chunk, sizeof(chunk));
            if (n <= 0) {
                break;
            }
        }
    } else {
        const char *r = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nnot found";
        send_all(cfd, r, strlen(r));
    }
}

static void *server_thread_fn(void *arg) {
    http_test_server_t *srv = (http_test_server_t *)arg;
    while (!test_atomic_load(&srv->stop)) {
        int pr = test_sock_poll_read(srv->listen_fd, 20);
        if (pr <= 0) {
            continue;
        }
        test_sock_t cfd = test_tcp_accept(srv->listen_fd);
        if (cfd == TEST_INVALID_SOCK) {
            continue;
        }
        handle_client_conn(srv, cfd);
        test_sock_close(cfd);
    }
    return NULL;
}

static bool start_test_server(http_test_server_t *srv) {
    memset(srv, 0, sizeof(*srv));
    srv->listen_fd = test_tcp_listen_loopback(&srv->port);
    if (srv->listen_fd == TEST_INVALID_SOCK) {
        return false;
    }
    test_atomic_init(&srv->stop, 0);
    test_atomic_init(&srv->blocked_hits, 0);

    if (!test_thread_create(&srv->thread, server_thread_fn, srv)) {
        test_sock_close(srv->listen_fd);
        srv->listen_fd = TEST_INVALID_SOCK;
        return false;
    }
    return true;
}

static void stop_test_server(http_test_server_t *srv) {
    if (srv->listen_fd == TEST_INVALID_SOCK) {
        return;
    }
    test_atomic_store(&srv->stop, 1);
    test_thread_join(srv->thread);
    test_sock_close(srv->listen_fd);
    srv->listen_fd = TEST_INVALID_SOCK;
}

typedef struct stream_capture {
    int         headers_calls;
    int         chunk_calls;
    bool        headers_before_chunks;
    int32_t     seen_status;
    webr_sbuf_t data;
} stream_capture_t;

static bool test_on_headers(const webr_http_resp_t *meta, void *ud) {
    stream_capture_t *cap = (stream_capture_t *)ud;
    cap->headers_calls++;
    cap->seen_status = meta->status_code;
    if (cap->chunk_calls == 0) {
        cap->headers_before_chunks = true;
    }
    return true;
}

static bool test_on_chunk(const char *data, size_t len, void *ud) {
    stream_capture_t *cap = (stream_capture_t *)ud;
    cap->chunk_calls++;
    return webr_sbuf_append(&cap->data, data, len);
}

static bool test_policy_hook(void *ud, const char *url, const char *resolved_ip, const char *method) {
    int *calls = (int *)ud;
    (*calls)++;
    (void)resolved_ip;
    (void)method;
    if (strstr(url, "/blocked") != NULL) {
        return false;
    }
    return true;
}

static void test_net_http_client_e2e(void) {
    http_test_server_t srv_a;
    http_test_server_t srv_b;
    ASSERT_TRUE(start_test_server(&srv_a));
    ASSERT_TRUE(start_test_server(&srv_b));
    srv_a.peer_port = srv_b.port;
    srv_b.peer_port = srv_a.port;

    webr_budget_t budget;
    webr_budget_init(&budget, 0);
    webr_err_state_t err;
    webr_err_init(&err);

    webr_loop_t       *loop    = webr_loop_create(&budget);
    webr_cookie_jar_t *cookies = webr_cookie_jar_create(&budget);
    ASSERT_TRUE(loop != NULL && cookies != NULL);

    int policy_calls = 0;
    webr_host_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.struct_size      = (uint32_t)sizeof(hooks);
    hooks.user_data        = &policy_calls;
    hooks.policy_check_url = test_policy_hook;

    webr_net_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.user_agent         = "WebR-Test/1.0";
    cfg.block_private_ips  = false; /* allow loopback for local test servers */
    cfg.default_timeout_ms = 5000u;
    cfg.host_hooks         = &hooks;

    webr_net_client_t *client = webr_net_client_create(loop, cookies, &budget, &err, &cfg);
    ASSERT_TRUE(client != NULL);

    char url[256];

    /* Test 1: GET streaming body + headers + charset parsing */
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/hello", (unsigned)srv_a.port);
    webr_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method           = "GET";
    req.url              = url;
    req.follow_redirects = true;
    req.is_top_level_nav = true;
    req.send_cookies     = true;

    stream_capture_t cap;
    memset(&cap, 0, sizeof(cap));
    webr_sbuf_init(&cap.data, NULL);

    webr_http_resp_t resp;
    ASSERT_EQ_U64(webr_net_fetch_sync(client, &req, test_on_headers, test_on_chunk, &cap, &resp),
                  WEBR_OK);
    ASSERT_EQ_I64(resp.status_code, 200);
    ASSERT_EQ_I64(cap.headers_calls, 1);
    ASSERT_TRUE(cap.headers_before_chunks);
    ASSERT_TRUE(cap.chunk_calls >= 1);
    ASSERT_EQ_I64(cap.seen_status, 200);
    ASSERT_STR_EQ(cap.data.data, "<html><body>Hello WebR M1!</body></html>");
    ASSERT_TRUE(resp.body == NULL); /* streaming mode does not duplicate body */
    ASSERT_STR_EQ(resp.charset, "utf-8");
    ASSERT_STR_EQ(webr_http_resp_header(&resp, "x-webr-test"), "m1-ok");
    webr_http_resp_free(&resp);
    webr_sbuf_free(&cap.data);

    /* Test 2: 302 redirect setting HttpOnly cookie & following to /protected */
    (void)snprintf(url, sizeof(url), "http://localhost:%u/login", (unsigned)srv_a.port);
    memset(&req, 0, sizeof(req));
    req.method           = "GET";
    req.url              = url;
    req.follow_redirects = true;
    req.is_top_level_nav = true;
    req.send_cookies     = true;

    ASSERT_EQ_U64(webr_net_fetch_sync(client, &req, NULL, NULL, NULL, &resp), WEBR_OK);
    ASSERT_EQ_I64(resp.status_code, 200);
    ASSERT_EQ_U64(resp.redirect_count, 1u);
    ASSERT_STR_EQ(resp.body, "welcome-authed");
    ASSERT_TRUE(strstr(resp.final_url, "/protected") != NULL);
    webr_http_resp_free(&resp);

    /* Verify HttpOnly cookie is hidden from JS but visible to HTTP */
    webr_sbuf_t chdr;
    webr_sbuf_init(&chdr, NULL);
    ASSERT_TRUE(webr_cookie_jar_build_header(cookies, url, true, true, true, &chdr));
    ASSERT_EQ_U64(chdr.len, 0u);
    ASSERT_TRUE(webr_cookie_jar_build_header(cookies, url, false, true, true, &chdr));
    ASSERT_STR_EQ(chdr.data, "sess=tok_999");
    webr_sbuf_free(&chdr);

    /* Test 3: Cross-origin redirect strips Authorization header (port A -> port B) */
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/cross", (unsigned)srv_a.port);
    webr_http_header_t req_hdrs[2];
    req_hdrs[0].name  = "Authorization";
    req_hdrs[0].value = "Bearer top-secret-token";
    req_hdrs[1].name  = "X-Custom";
    req_hdrs[1].value = "keep-me";

    memset(&req, 0, sizeof(req));
    req.method           = "GET";
    req.url              = url;
    req.headers          = req_hdrs;
    req.header_count     = 2u;
    req.follow_redirects = true;
    req.is_top_level_nav = true;
    req.send_cookies     = true;

    ASSERT_EQ_U64(webr_net_fetch_sync(client, &req, NULL, NULL, NULL, &resp), WEBR_OK);
    ASSERT_EQ_I64(resp.status_code, 200);
    ASSERT_EQ_U64(resp.redirect_count, 1u);
    ASSERT_STR_EQ(resp.body, "auth=NONE;custom=keep-me");
    webr_http_resp_free(&resp);

    /* Test 3b: POST -> GET conversion on 302 redirect & POST preservation on 307 */
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/post-redir", (unsigned)srv_a.port);
    memset(&req, 0, sizeof(req));
    req.method           = "POST";
    req.url              = url;
    req.body             = "a=1";
    req.body_len         = 3u;
    req.content_type     = "application/x-www-form-urlencoded";
    req.follow_redirects = true;
    req.send_cookies     = true;

    ASSERT_EQ_U64(webr_net_fetch_sync(client, &req, NULL, NULL, NULL, &resp), WEBR_OK);
    ASSERT_EQ_I64(resp.status_code, 200);
    ASSERT_STR_EQ(resp.body, "GET");
    webr_http_resp_free(&resp);

    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/post-307", (unsigned)srv_a.port);
    req.url = url;
    ASSERT_EQ_U64(webr_net_fetch_sync(client, &req, NULL, NULL, NULL, &resp), WEBR_OK);
    ASSERT_EQ_I64(resp.status_code, 200);
    ASSERT_STR_EQ(resp.body, "POST");
    webr_http_resp_free(&resp);

    /* Test 3c: Redirect loop capped at WEBR_NET_MAX_REDIRECTS */
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/loop", (unsigned)srv_a.port);
    memset(&req, 0, sizeof(req));
    req.method           = "GET";
    req.url              = url;
    req.follow_redirects = true;
    ASSERT_EQ_U64(webr_net_fetch_sync(client, &req, NULL, NULL, NULL, &resp), WEBR_ERR_NETWORK);
    webr_http_resp_free(&resp);

    /* Test 3d: Request timeout returns WEBR_ERR_TIMEOUT */
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/slow", (unsigned)srv_a.port);
    memset(&req, 0, sizeof(req));
    req.method     = "GET";
    req.url        = url;
    req.timeout_ms = 60u;
    ASSERT_EQ_U64(webr_net_fetch_sync(client, &req, NULL, NULL, NULL, &resp), WEBR_ERR_TIMEOUT);
    webr_http_resp_free(&resp);

    /* Test 4: policy_check_url hook blocks /blocked with WEBR_ERR_POLICY_DENIED */
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/blocked", (unsigned)srv_a.port);
    memset(&req, 0, sizeof(req));
    req.method           = "GET";
    req.url              = url;
    req.follow_redirects = true;

    ASSERT_EQ_U64(webr_net_fetch_sync(client, &req, NULL, NULL, NULL, &resp),
                  WEBR_ERR_POLICY_DENIED);
    ASSERT_EQ_I64(test_atomic_load(&srv_a.blocked_hits), 0);
    ASSERT_TRUE(policy_calls > 0);
    webr_http_resp_free(&resp);

    /* Test 5: max_resp_bytes streaming cap aborts cleanly with WEBR_ERR_RESOURCE_LIMIT */
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/big", (unsigned)srv_a.port);
    memset(&req, 0, sizeof(req));
    req.method           = "GET";
    req.url              = url;
    req.max_resp_bytes   = 4096u;
    req.follow_redirects = true;

    ASSERT_EQ_U64(webr_net_fetch_sync(client, &req, NULL, NULL, NULL, &resp),
                  WEBR_ERR_RESOURCE_LIMIT);
    webr_http_resp_free(&resp);

    /* Test 6: SSRF guard enabled blocks loopback request before connecting */
    webr_net_config_t strict_cfg;
    memset(&strict_cfg, 0, sizeof(strict_cfg));
    strict_cfg.block_private_ips  = true;
    strict_cfg.default_timeout_ms = 5000u;

    webr_net_client_t *strict_client = webr_net_client_create(loop, cookies, &budget, &err, &strict_cfg);
    ASSERT_TRUE(strict_client != NULL);

    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/hello", (unsigned)srv_a.port);
    memset(&req, 0, sizeof(req));
    req.method = "GET";
    req.url    = url;
    ASSERT_EQ_U64(webr_net_fetch_sync(strict_client, &req, NULL, NULL, NULL, &resp),
                  WEBR_ERR_SSRF_BLOCKED);
    webr_http_resp_free(&resp);

    webr_net_client_destroy(strict_client);
    webr_net_client_destroy(client);
    webr_cookie_jar_destroy(cookies);
    webr_loop_destroy(loop);
    webr_err_destroy(&err);

    stop_test_server(&srv_b);
    stop_test_server(&srv_a);

    ASSERT_EQ_U64(budget.used_bytes, 0);
}

typedef struct async_capture {
    int           called;
    webr_status_t status;
    int32_t       http_status;
    uint32_t      redirect_count;
    char          body[512];
    char          final_url[256];
    char          err_msg[256];
} async_capture_t;

static void async_done_cb(webr_status_t status, webr_http_resp_t *resp,
                          const char *err_msg, void *ud) {
    async_capture_t *cap = (async_capture_t *)ud;
    cap->called++;
    cap->status = status;
    if (resp) {
        cap->http_status    = resp->status_code;
        cap->redirect_count = resp->redirect_count;
        if (resp->body && resp->body_len > 0) {
            size_t n = resp->body_len < sizeof(cap->body) - 1u
                           ? resp->body_len
                           : sizeof(cap->body) - 1u;
            memcpy(cap->body, resp->body, n);
            cap->body[n] = '\0';
        }
        if (resp->final_url) {
            (void)snprintf(cap->final_url, sizeof(cap->final_url), "%s", resp->final_url);
        }
    }
    if (err_msg) {
        (void)snprintf(cap->err_msg, sizeof(cap->err_msg), "%s", err_msg);
    }
}

static bool inflight_zero_pred(void *ud) {
    const webr_net_client_t *client = (const webr_net_client_t *)ud;
    return webr_net_client_inflight_count(client) == 0u;
}

static void test_net_async_concurrent_and_cancel(void) {
    http_test_server_t srv_a;
    http_test_server_t srv_b;
    http_test_server_t srv_c;
    ASSERT_TRUE(start_test_server(&srv_a));
    ASSERT_TRUE(start_test_server(&srv_b));
    ASSERT_TRUE(start_test_server(&srv_c));
    srv_a.peer_port = srv_b.port;
    srv_b.peer_port = srv_a.port;
    srv_c.peer_port = srv_a.port;

    webr_budget_t budget;
    webr_budget_init(&budget, 0);
    webr_err_state_t err;
    webr_err_init(&err);

    webr_loop_t       *loop    = webr_loop_create(&budget);
    webr_cookie_jar_t *cookies = webr_cookie_jar_create(&budget);
    ASSERT_TRUE(loop != NULL && cookies != NULL);

    int policy_calls = 0;
    webr_host_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.struct_size      = (uint32_t)sizeof(hooks);
    hooks.user_data        = &policy_calls;
    hooks.policy_check_url = test_policy_hook;

    webr_net_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.user_agent         = "WebR-Async-Test/1.0";
    cfg.block_private_ips  = false;
    cfg.default_timeout_ms = 5000u;
    cfg.host_hooks         = &hooks;

    webr_net_client_t *client = webr_net_client_create(loop, cookies, &budget, &err, &cfg);
    ASSERT_TRUE(client != NULL);
    ASSERT_EQ_U64(webr_net_client_inflight_count(client), 0u);
    ASSERT_EQ_U64(webr_net_client_inflight_count(NULL), 0u);

    /* 1. Launch 2 concurrent /slow fetches + 3rd in-flight /slow fetch to cancel */
    async_capture_t cap1;
    async_capture_t cap2;
    async_capture_t cap3;
    memset(&cap1, 0, sizeof(cap1));
    memset(&cap2, 0, sizeof(cap2));
    memset(&cap3, 0, sizeof(cap3));

    webr_net_async_req_t *r1 = NULL;
    webr_net_async_req_t *r2 = NULL;
    webr_net_async_req_t *r3 = NULL;

    uint64_t t0 = webr_now_ms();
    {
        /* Stack-allocated req structs & URL buffers scrubbed right after call */
        char url1[128];
        char url2[128];
        char url3[128];
        (void)snprintf(url1, sizeof(url1), "http://127.0.0.1:%u/slow", (unsigned)srv_a.port);
        (void)snprintf(url2, sizeof(url2), "http://127.0.0.1:%u/slow", (unsigned)srv_b.port);
        (void)snprintf(url3, sizeof(url3), "http://127.0.0.1:%u/slow", (unsigned)srv_c.port);

        webr_http_req_t req;
        memset(&req, 0, sizeof(req));
        req.method           = "GET";
        req.url              = url1;
        req.follow_redirects = true;
        req.send_cookies     = true;
        r1                   = webr_net_fetch_async(client, &req, async_done_cb, &cap1);

        req.url = url2;
        r2      = webr_net_fetch_async(client, &req, async_done_cb, &cap2);

        req.url = url3;
        r3      = webr_net_fetch_async(client, &req, async_done_cb, &cap3);

        memset(url1, 'X', sizeof(url1));
        memset(url2, 'X', sizeof(url2));
        memset(url3, 'X', sizeof(url3));
        memset(&req, 0xA5, sizeof(req));
    }

    ASSERT_TRUE(r1 != NULL && r2 != NULL && r3 != NULL);
    /* Never re-entrant */
    ASSERT_EQ_I64(cap1.called, 0);
    ASSERT_EQ_I64(cap2.called, 0);
    ASSERT_EQ_I64(cap3.called, 0);
    ASSERT_EQ_U64(webr_net_client_inflight_count(client), 3u);

    /* Pump the loop briefly so all 3 connections are genuinely in-flight on epoll */
    ASSERT_EQ_U64(webr_loop_step(loop, 20), WEBR_OK);
    ASSERT_EQ_I64(cap3.called, 0);

    /* Cancel the 3rd in-flight request */
    webr_net_fetch_cancel(r3);
    ASSERT_EQ_U64(webr_net_client_inflight_count(client), 2u);

    /* Wait for the 2 concurrent requests to finish */
    webr_status_t lst = webr_loop_run_until(loop, inflight_zero_pred, client, t0 + 3000u);
    uint64_t      dt  = webr_now_ms() - t0;

    ASSERT_EQ_U64(lst, WEBR_OK);
    ASSERT_EQ_U64(webr_net_client_inflight_count(client), 0u);
    ASSERT_EQ_I64(cap1.called, 1);
    ASSERT_EQ_U64(cap1.status, WEBR_OK);
    ASSERT_EQ_I64(cap1.http_status, 200);
    ASSERT_STR_EQ(cap1.body, "slow");
    ASSERT_EQ_I64(cap2.called, 1);
    ASSERT_EQ_U64(cap2.status, WEBR_OK);
    ASSERT_EQ_I64(cap2.http_status, 200);
    ASSERT_STR_EQ(cap2.body, "slow");
    ASSERT_EQ_I64(cap3.called, 0); /* cancelled request must not invoke on_done */
    /* Two 250ms requests running concurrently should complete well under 470ms */
    ASSERT_TRUE(dt < 470u);

    /* 2. Async redirect + cookie + cross-origin header strip + POST redirects + policy + cap + timeout */
    async_capture_t cap_redir;
    async_capture_t cap_cross;
    async_capture_t cap_post302;
    async_capture_t cap_post307;
    async_capture_t cap_policy;
    async_capture_t cap_big;
    async_capture_t cap_to;
    memset(&cap_redir, 0, sizeof(cap_redir));
    memset(&cap_cross, 0, sizeof(cap_cross));
    memset(&cap_post302, 0, sizeof(cap_post302));
    memset(&cap_post307, 0, sizeof(cap_post307));
    memset(&cap_policy, 0, sizeof(cap_policy));
    memset(&cap_big, 0, sizeof(cap_big));
    memset(&cap_to, 0, sizeof(cap_to));

    {
        char url_buf[128];
        webr_http_req_t req;

        /* Redirect + Set-Cookie + DNS pinning for localhost */
        (void)snprintf(url_buf, sizeof(url_buf), "http://localhost:%u/login", (unsigned)srv_a.port);
        memset(&req, 0, sizeof(req));
        req.method           = "GET";
        req.url              = url_buf;
        req.follow_redirects = true;
        req.is_top_level_nav = true;
        req.send_cookies     = true;
        ASSERT_TRUE(webr_net_fetch_async(client, &req, async_done_cb, &cap_redir) != NULL);

        /* Cross-origin redirect strips Authorization but preserves X-Custom */
        char h_auth_k[] = "Authorization";
        char h_auth_v[] = "Bearer async-secret";
        char h_cust_k[] = "X-Custom";
        char h_cust_v[] = "async-keep";
        webr_http_header_t hdrs[2];
        hdrs[0].name  = h_auth_k;
        hdrs[0].value = h_auth_v;
        hdrs[1].name  = h_cust_k;
        hdrs[1].value = h_cust_v;
        (void)snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%u/cross", (unsigned)srv_a.port);
        memset(&req, 0, sizeof(req));
        req.method           = "GET";
        req.url              = url_buf;
        req.headers          = hdrs;
        req.header_count     = 2u;
        req.follow_redirects = true;
        req.send_cookies     = true;
        ASSERT_TRUE(webr_net_fetch_async(client, &req, async_done_cb, &cap_cross) != NULL);
        /* Scrub stack header strings immediately to prove deep-copy */
        memset(h_auth_v, 'Z', sizeof(h_auth_v) - 1u);
        memset(h_cust_v, 'Z', sizeof(h_cust_v) - 1u);

        /* Async POST + body + content_type: 302 converts to GET, 307 preserves POST */
        char post_body[] = "k=val";
        char post_ct[]   = "application/x-www-form-urlencoded";
        (void)snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%u/post-redir",
                       (unsigned)srv_a.port);
        memset(&req, 0, sizeof(req));
        req.method           = "POST";
        req.url              = url_buf;
        req.body             = post_body;
        req.body_len         = 5u;
        req.content_type     = post_ct;
        req.follow_redirects = true;
        req.send_cookies     = true;
        ASSERT_TRUE(webr_net_fetch_async(client, &req, async_done_cb, &cap_post302) != NULL);

        (void)snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%u/post-307",
                       (unsigned)srv_a.port);
        req.url = url_buf;
        ASSERT_TRUE(webr_net_fetch_async(client, &req, async_done_cb, &cap_post307) != NULL);
        memset(post_body, 'Q', sizeof(post_body) - 1u);
        memset(post_ct, 'Q', sizeof(post_ct) - 1u);

        /* Policy-denied URL must fail asynchronously (never re-entrantly) */
        (void)snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%u/blocked", (unsigned)srv_a.port);
        memset(&req, 0, sizeof(req));
        req.method = "GET";
        req.url    = url_buf;
        ASSERT_TRUE(webr_net_fetch_async(client, &req, async_done_cb, &cap_policy) != NULL);
        ASSERT_EQ_I64(cap_policy.called, 0); /* must be deferred to P2 task */

        /* Streaming response cap */
        (void)snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%u/big", (unsigned)srv_a.port);
        memset(&req, 0, sizeof(req));
        req.method         = "GET";
        req.url            = url_buf;
        req.max_resp_bytes = 4096u;
        ASSERT_TRUE(webr_net_fetch_async(client, &req, async_done_cb, &cap_big) != NULL);

        /* Per-request timeout via webr_loop_timer_add */
        (void)snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%u/slow", (unsigned)srv_b.port);
        memset(&req, 0, sizeof(req));
        req.method     = "GET";
        req.url        = url_buf;
        req.timeout_ms = 60u;
        ASSERT_TRUE(webr_net_fetch_async(client, &req, async_done_cb, &cap_to) != NULL);
    }

    ASSERT_EQ_U64(webr_net_client_inflight_count(client), 7u);
    ASSERT_EQ_U64(webr_loop_run_until(loop, inflight_zero_pred, client, webr_now_ms() + 3000u),
                  WEBR_OK);
    ASSERT_EQ_U64(webr_net_client_inflight_count(client), 0u);

    ASSERT_EQ_I64(cap_redir.called, 1);
    ASSERT_EQ_U64(cap_redir.status, WEBR_OK);
    ASSERT_EQ_I64(cap_redir.http_status, 200);
    ASSERT_EQ_U64(cap_redir.redirect_count, 1u);
    ASSERT_STR_EQ(cap_redir.body, "welcome-authed");

    ASSERT_EQ_I64(cap_cross.called, 1);
    ASSERT_EQ_U64(cap_cross.status, WEBR_OK);
    ASSERT_STR_EQ(cap_cross.body, "auth=NONE;custom=async-keep");

    ASSERT_EQ_I64(cap_post302.called, 1);
    ASSERT_EQ_U64(cap_post302.status, WEBR_OK);
    ASSERT_STR_EQ(cap_post302.body, "GET");

    ASSERT_EQ_I64(cap_post307.called, 1);
    ASSERT_EQ_U64(cap_post307.status, WEBR_OK);
    ASSERT_STR_EQ(cap_post307.body, "POST");

    ASSERT_EQ_I64(cap_policy.called, 1);
    ASSERT_EQ_U64(cap_policy.status, WEBR_ERR_POLICY_DENIED);
    ASSERT_EQ_I64(test_atomic_load(&srv_a.blocked_hits), 0);

    ASSERT_EQ_I64(cap_big.called, 1);
    ASSERT_EQ_U64(cap_big.status, WEBR_ERR_RESOURCE_LIMIT);

    ASSERT_EQ_I64(cap_to.called, 1);
    ASSERT_EQ_U64(cap_to.status, WEBR_ERR_TIMEOUT);

    /* 3. SSRF guard on strict client fails asynchronously */
    webr_net_config_t strict_cfg;
    memset(&strict_cfg, 0, sizeof(strict_cfg));
    strict_cfg.block_private_ips  = true;
    strict_cfg.default_timeout_ms = 5000u;
    webr_net_client_t *strict_client = webr_net_client_create(loop, cookies, &budget, &err,
                                                              &strict_cfg);
    ASSERT_TRUE(strict_client != NULL);

    async_capture_t cap_ssrf;
    memset(&cap_ssrf, 0, sizeof(cap_ssrf));
    {
        char url_buf[128];
        (void)snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%u/hello", (unsigned)srv_a.port);
        webr_http_req_t req;
        memset(&req, 0, sizeof(req));
        req.method = "GET";
        req.url    = url_buf;
        ASSERT_TRUE(webr_net_fetch_async(strict_client, &req, async_done_cb, &cap_ssrf) != NULL);
        ASSERT_EQ_I64(cap_ssrf.called, 0);
    }
    ASSERT_EQ_U64(webr_loop_run_until(loop, inflight_zero_pred, strict_client,
                                      webr_now_ms() + 1000u),
                  WEBR_OK);
    ASSERT_EQ_I64(cap_ssrf.called, 1);
    ASSERT_EQ_U64(cap_ssrf.status, WEBR_ERR_SSRF_BLOCKED);
    ASSERT_EQ_U64(webr_net_client_inflight_count(strict_client), 0u);
    webr_net_client_destroy(strict_client);

    /* 4. webr_net_client_destroy cancels & frees still-active async requests (0 leaks, 0 UAF) */
    async_capture_t cap_orphan;
    async_capture_t cap_orphan_queued;
    memset(&cap_orphan, 0, sizeof(cap_orphan));
    memset(&cap_orphan_queued, 0, sizeof(cap_orphan_queued));
    {
        char url_slow[128];
        char url_blk[128];
        (void)snprintf(url_slow, sizeof(url_slow), "http://127.0.0.1:%u/slow", (unsigned)srv_c.port);
        (void)snprintf(url_blk, sizeof(url_blk), "http://127.0.0.1:%u/blocked", (unsigned)srv_a.port);
        webr_http_req_t req;
        memset(&req, 0, sizeof(req));
        req.method = "GET";
        req.url    = url_slow;
        ASSERT_TRUE(webr_net_fetch_async(client, &req, async_done_cb, &cap_orphan) != NULL);
        req.url = url_blk;
        ASSERT_TRUE(webr_net_fetch_async(client, &req, async_done_cb, &cap_orphan_queued) != NULL);
    }
    ASSERT_EQ_U64(webr_net_client_inflight_count(client), 2u);
    webr_net_client_destroy(client);

    /* Drain any previously queued P2 tasks on the still-alive loop to confirm 0 UAF */
    while (webr_loop_has_pending_tasks(loop)) {
        ASSERT_EQ_U64(webr_loop_step(loop, 0), WEBR_OK);
    }
    ASSERT_EQ_I64(cap_orphan.called, 0);
    ASSERT_EQ_I64(cap_orphan_queued.called, 0);

    webr_cookie_jar_destroy(cookies);
    webr_loop_destroy(loop);
    webr_err_destroy(&err);

    stop_test_server(&srv_c);
    stop_test_server(&srv_b);
    stop_test_server(&srv_a);

    ASSERT_EQ_U64(budget.used_bytes, 0);
}

int main(void) {
    RUN_TEST(test_loop_priorities_and_microtasks);
    RUN_TEST(test_loop_timers_and_timeout);
    RUN_TEST(test_loop_io_and_cross_thread_cancel);
    RUN_TEST(test_url_parse_origin_and_schemes);
    RUN_TEST(test_ssrf_ip_ranges_and_resolve);
    RUN_TEST(test_cookie_jar_rfc6265_and_psl);
    RUN_TEST(test_storage_isolation_quota_and_json);
    RUN_TEST(test_net_http_client_e2e);
    RUN_TEST(test_net_async_concurrent_and_cancel);

    printf("========================================\n");
    printf("WebR M1/M2 loop & net tests: %d run, %d failed\n", g_tests_run, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
