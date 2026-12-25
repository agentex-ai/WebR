#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

/* Public C11 ABI ONLY — zero internal WebR headers! */
#include "webr/webr.h"
#include "../test_compat.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * Minimal Zero-Dependency C11 Acceptance Test Harness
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
            fflush(stdout);                                                          \
        }                                                                            \
    } while (0)

static double monotonic_ms(void) {
    return test_monotonic_ms();
}

/* ==========================================================================
 * In-Process Loopback HTTP/1.1 Test Fixture Server
 * ========================================================================== */

typedef struct fixture_server {
    test_sock_t       listen_fd;
    uint16_t          port;
    test_atomic_int_t stop;
    test_atomic_int_t forbidden_hits;
    test_atomic_int_t css_hits;
    test_mutex_t      mu;
    char              last_post_ct[128];
    char              last_post_body[2048];
    char              authed_user[64];
    char              authed_plan[64];
    test_thread_t     thread;
} fixture_server_t;

static fixture_server_t g_srv;

static void srv_send_all(test_sock_t fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t n = test_sock_send(fd, p, len);
        if (n <= 0) {
            if (n < 0 && test_sock_last_intr()) {
                continue;
            }
            break;
        }
        p   += n;
        len -= (size_t)n;
    }
}

static bool srv_find_header(const char *req, const char *hdr_name, char *out, size_t out_cap) {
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
            const char *eol  = strstr(v, "\r\n");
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

static void srv_send_response(test_sock_t cfd, const char *status, const char *ct,
                              const char *extra_headers, const void *body, size_t body_len) {
    char hdr[1024];
    int  hlen = snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 %s\r\n"
                         "Content-Type: %s\r\n"
                         "Content-Length: %zu\r\n"
                         "Connection: close\r\n"
                         "%s"
                         "\r\n",
                         status, ct, body_len, extra_headers ? extra_headers : "");
    if (hlen > 0) {
        srv_send_all(cfd, hdr, (size_t)hlen);
    }
    if (body && body_len > 0) {
        srv_send_all(cfd, body, body_len);
    }
}

static bool form_param_equals(const char *body, const char *key, const char *expected_raw_val) {
    size_t klen = strlen(key);
    size_t vlen = strlen(expected_raw_val);
    const char *p = body;
    while (p && *p) {
        const char *amp  = strchr(p, '&');
        size_t      plen = amp ? (size_t)(amp - p) : strlen(p);
        if (plen == klen + 1u + vlen &&
            memcmp(p, key, klen) == 0 &&
            p[klen] == '=' &&
            memcmp(p + klen + 1u, expected_raw_val, vlen) == 0) {
            return true;
        }
        p = amp ? (amp + 1u) : NULL;
    }
    return false;
}

static void srv_handle_client(fixture_server_t *srv, test_sock_t cfd) {
    char   req[8192];
    size_t total      = 0;
    char  *hdr_end    = NULL;
    size_t content_len = 0;

    /* 1. Read full HTTP headers */
    while (total + 1u < sizeof(req)) {
        if (test_sock_poll_read(cfd, 1000) <= 0) {
            break;
        }
        ssize_t n = test_sock_recv(cfd, req + total, sizeof(req) - 1u - total);
        if (n <= 0) {
            break;
        }
        total      += (size_t)n;
        req[total]  = '\0';
        hdr_end     = strstr(req, "\r\n\r\n");
        if (hdr_end) {
            break;
        }
    }
    if (!hdr_end) {
        return;
    }

    size_t hdr_bytes = (size_t)((hdr_end + 4) - req);
    char   cl_str[32];
    if (srv_find_header(req, "Content-Length", cl_str, sizeof(cl_str))) {
        long cl = strtol(cl_str, NULL, 10);
        if (cl > 0) {
            content_len = (size_t)cl;
        }
    }

    /* 2. Read remaining POST body bytes if needed */
    while (total < hdr_bytes + content_len && total + 1u < sizeof(req)) {
        if (test_sock_poll_read(cfd, 1000) <= 0) {
            break;
        }
        ssize_t n = test_sock_recv(cfd, req + total, sizeof(req) - 1u - total);
        if (n <= 0) {
            break;
        }
        total      += (size_t)n;
        req[total]  = '\0';
    }

    const char *body     = req + hdr_bytes;
    size_t      body_len = (total > hdr_bytes) ? (total - hdr_bytes) : 0u;
    if (body_len > content_len) {
        body_len = content_len;
    }

    char method[16] = { 0 };
    char target[256] = { 0 };
    if (sscanf(req, "%15s %255s", method, target) != 2) {
        return;
    }

    /* Route 1: GB18030 Chinese SSR article + external stylesheet */
    if (strcmp(method, "GET") == 0 && strcmp(target, "/cn-article") == 0) {
        /* GB18030 byte sequences:
         * "中文测试标题" = D6 D0 CE C4 B2 E2 CA D4 B1 EA CC E2
         * "中文正文内容" = D6 D0 CE C4 D5 FD CE C4 C4 DA C8 DD
         */
        static const unsigned char gb_html[] =
            "<!DOCTYPE html><html lang=\"zh-CN\"><head>"
            "<meta charset=\"gb18030\">"
            "<title>\xD6\xD0\xCE\xC4\xB2\xE2\xCA\xD4\xB1\xEA\xCC\xE2</title>"
            "<link rel=\"stylesheet\" href=\"/style.css\">"
            "</head><body>"
            "<main>"
            "<h1>\xD6\xD0\xCE\xC4\xB2\xE2\xCA\xD4\xB1\xEA\xCC\xE2</h1>"
            "<p>\xD6\xD0\xCE\xC4\xD5\xFD\xCE\xC4\xC4\xDA\xC8\xDD</p>"
            "<div class=\"hidden-drawer\">"
            "  <p>Secret Drawer Text</p>"
            "  <button>Hidden Drawer Button</button>"
            "</div>"
            "<div class=\"vis-parent\">"
            "  Invisible Parent Text"
            "  <button class=\"vis-child\">Recovered Visible Button</button>"
            "</div>"
            "</main>"
            "</body></html>";
        srv_send_response(cfd, "200 OK", "text/html; charset=gb18030", NULL,
                          gb_html, sizeof(gb_html) - 1u);
        return;
    }

    /* Route 2: External stylesheet */
    if (strcmp(method, "GET") == 0 && strcmp(target, "/style.css") == 0) {
        test_atomic_inc(&srv->css_hits);
        static const char css[] =
            ".hidden-drawer { display: none; }\n"
            ".vis-parent { visibility: hidden; }\n"
            ".vis-child { visibility: visible; }\n";
        srv_send_response(cfd, "200 OK", "text/css; charset=utf-8", NULL,
                          css, sizeof(css) - 1u);
        return;
    }

    /* Route 3: Shift-JIS Japanese SSR page */
    if (strcmp(method, "GET") == 0 && strcmp(target, "/jp-page") == 0) {
        /* Shift-JIS byte sequences:
         * "日本語テスト" = 93 FA 96 7B 8C EA 83 65 83 58 83 67
         */
        static const unsigned char sjis_html[] =
            "<!DOCTYPE html><html lang=\"ja\"><head>"
            "<title>\x93\xFA\x96\x7B\x8C\xEA\x83\x65\x83\x58\x83\x67</title>"
            "</head><body>"
            "<main>"
            "<h1>\x93\xFA\x96\x7B\x8C\xEA\x83\x65\x83\x58\x83\x67</h1>"
            "<p>\x83\x65\x83\x58\x83\x67</p>"
            "</main>"
            "</body></html>";
        srv_send_response(cfd, "200 OK", "text/html; charset=shift_jis", NULL,
                          sjis_html, sizeof(sjis_html) - 1u);
        return;
    }

    /* Route 4: Login Form (GET) */
    if (strcmp(method, "GET") == 0 && strcmp(target, "/login") == 0) {
        static const char login_html[] =
            "<!DOCTYPE html><html lang=\"en\"><head><title>Sign In</title></head><body>"
            "<main><h1>Member Login</h1>"
            "<form action=\"/login\" method=\"POST\">"
            "  <input type=\"hidden\" name=\"_csrf\" value=\"tok_98765\">"
            "  <label for=\"u\">Username</label>"
            "  <input id=\"u\" type=\"text\" name=\"user\">"
            "  <label for=\"p\">Password</label>"
            "  <input id=\"p\" type=\"password\" name=\"pass\">"
            "  <label for=\"rem\">Remember Me</label>"
            "  <input id=\"rem\" type=\"checkbox\" name=\"remember\" value=\"on\">"
            "  <label for=\"pl\">Plan</label>"
            "  <select id=\"pl\" name=\"plan\">"
            "    <option value=\"free\" selected>Free</option>"
            "    <option value=\"pro\">Pro</option>"
            "  </select>"
            "  <button type=\"submit\" name=\"submit_btn\" value=\"Sign In\">Sign In</button>"
            "</form></main></body></html>";
        srv_send_response(cfd, "200 OK", "text/html; charset=utf-8", NULL,
                          login_html, sizeof(login_html) - 1u);
        return;
    }

    /* Route 5: Login Submit (POST -> 302 /dashboard + HttpOnly cookie) */
    if (strcmp(method, "POST") == 0 && strcmp(target, "/login") == 0) {
        char ct_hdr[128] = { 0 };
        (void)srv_find_header(req, "Content-Type", ct_hdr, sizeof(ct_hdr));

        char body_copy[2048];
        size_t clen = (body_len < sizeof(body_copy) - 1u) ? body_len : (sizeof(body_copy) - 1u);
        memcpy(body_copy, body, clen);
        body_copy[clen] = '\0';

        test_mutex_lock(&srv->mu);
        snprintf(srv->last_post_ct, sizeof(srv->last_post_ct), "%s", ct_hdr);
        snprintf(srv->last_post_body, sizeof(srv->last_post_body), "%s", body_copy);
        test_mutex_unlock(&srv->mu);

        bool ok = (strstr(ct_hdr, "application/x-www-form-urlencoded") != NULL) &&
                  form_param_equals(body_copy, "_csrf", "tok_98765") &&
                  form_param_equals(body_copy, "user", "alice") &&
                  form_param_equals(body_copy, "pass", "s3cr3t%21") &&
                  form_param_equals(body_copy, "remember", "on") &&
                  form_param_equals(body_copy, "plan", "pro") &&
                  form_param_equals(body_copy, "submit_btn", "Sign+In");

        if (ok) {
            test_mutex_lock(&srv->mu);
            snprintf(srv->authed_user, sizeof(srv->authed_user), "alice");
            snprintf(srv->authed_plan, sizeof(srv->authed_plan), "pro");
            test_mutex_unlock(&srv->mu);

            srv_send_response(cfd, "302 Found", "text/plain",
                              "Location: /dashboard\r\n"
                              "Set-Cookie: sid=sess_xyz; HttpOnly; Path=/\r\n",
                              "", 0u);
        } else {
            static const char bad[] = "<html><body><h1>Login Failed</h1></body></html>";
            srv_send_response(cfd, "403 Forbidden", "text/html; charset=utf-8", NULL,
                              bad, sizeof(bad) - 1u);
        }
        return;
    }

    /* Route 6: Authenticated Dashboard */
    if (strcmp(method, "GET") == 0 && strcmp(target, "/dashboard") == 0) {
        char cookie_hdr[512] = { 0 };
        bool has_cookie = srv_find_header(req, "Cookie", cookie_hdr, sizeof(cookie_hdr));
        if (has_cookie && strstr(cookie_hdr, "sid=sess_xyz") != NULL) {
            char user[64], plan[64];
            test_mutex_lock(&srv->mu);
            snprintf(user, sizeof(user), "%s", srv->authed_user[0] ? srv->authed_user : "alice");
            snprintf(plan, sizeof(plan), "%s", srv->authed_plan[0] ? srv->authed_plan : "pro");
            test_mutex_unlock(&srv->mu);

            char dash[512];
            int  dlen = snprintf(dash, sizeof(dash),
                                 "<!DOCTYPE html><html><head><title>Dashboard</title></head><body>"
                                 "<main><h1>Dashboard</h1><p>Welcome, %s (%s)</p></main>"
                                 "</body></html>",
                                 user, plan);
            srv_send_response(cfd, "200 OK", "text/html; charset=utf-8", NULL, dash, (size_t)dlen);
        } else {
            static const char unauth[] =
                "<!DOCTYPE html><html><body><h1>Unauthorized</h1></body></html>";
            srv_send_response(cfd, "401 Unauthorized", "text/html; charset=utf-8", NULL,
                              unauth, sizeof(unauth) - 1u);
        }
        return;
    }

    /* Route 7: Article with JSON-LD, OpenGraph, rel="next" & pagination link */
    if (strcmp(method, "GET") == 0 && strcmp(target, "/article") == 0) {
        static const char art1[] =
            "<!DOCTYPE html><html lang=\"en\"><head>"
            "<title>WebR Architecture</title>"
            "<link rel=\"canonical\" href=\"/article\">"
            "<link rel=\"next\" href=\"/article?page=2\">"
            "<meta property=\"og:title\" content=\"WebR Architecture\">"
            "<meta property=\"og:type\" content=\"article\">"
            "<script type=\"application/ld+json\">"
            "{\"@context\":\"https://schema.org\",\"@type\":\"Article\","
            "\"headline\":\"WebR Class A Engine\"}"
            "</script>"
            "</head><body>"
            "<main>"
            "<h1>WebR Architecture</h1>"
            "<p>Page 1 overview text.</p>"
            "<nav><a href=\"/article?page=2\">Next Page</a></nav>"
            "</main>"
            "</body></html>";
        srv_send_response(cfd, "200 OK", "text/html; charset=utf-8", NULL, art1, sizeof(art1) - 1u);
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(target, "/article?page=2") == 0) {
        static const char art2[] =
            "<!DOCTYPE html><html lang=\"en\"><head><title>WebR Architecture - Page 2</title></head>"
            "<body><main>"
            "<h1>WebR Architecture - Page 2</h1>"
            "<p>Second page details.</p>"
            "</main></body></html>";
        srv_send_response(cfd, "200 OK", "text/html; charset=utf-8", NULL, art2, sizeof(art2) - 1u);
        return;
    }

    /* Route 8: RSS 2.0 Feed */
    if (strcmp(method, "GET") == 0 && strcmp(target, "/feed.xml") == 0) {
        static const char rss[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<rss version=\"2.0\"><channel>"
            "<title>WebR Releases</title>"
            "<link>http://127.0.0.1/article</link>"
            "<description>WebR Changelog</description>"
            "<item>"
            "  <title>WebR M1 Ready</title>"
            "  <link>http://127.0.0.1/article</link>"
            "  <description>Class A SSR &amp; Forms</description>"
            "  <guid>webr-m1</guid>"
            "</item>"
            "<item>"
            "  <title>WebR M0 Base</title>"
            "  <link>http://127.0.0.1/article?page=2</link>"
            "  <description>Foundation</description>"
            "  <guid>webr-m0</guid>"
            "</item>"
            "</channel></rss>";
        srv_send_response(cfd, "200 OK", "application/rss+xml; charset=utf-8", NULL,
                          rss, sizeof(rss) - 1u);
        return;
    }

    /* Route 9: XML Sitemap */
    if (strcmp(method, "GET") == 0 && strcmp(target, "/sitemap.xml") == 0) {
        static const char sm[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<urlset xmlns=\"http://www.sitemaps.org/schemas/sitemap/0.9\">"
            "  <url><loc>http://127.0.0.1/article</loc><lastmod>2026-12-01</lastmod></url>"
            "  <url><loc>http://127.0.0.1/login</loc><lastmod>2026-12-02</lastmod></url>"
            "</urlset>";
        srv_send_response(cfd, "200 OK", "application/xml; charset=utf-8", NULL,
                          sm, sizeof(sm) - 1u);
        return;
    }

    /* Route 10: Forbidden endpoint (must be blocked by AIOS policy_check_url) */
    if (strcmp(target, "/forbidden") == 0) {
        test_atomic_inc(&srv->forbidden_hits);
        static const char secret[] = "<html><body>TOP SECRET</body></html>";
        srv_send_response(cfd, "200 OK", "text/html; charset=utf-8", NULL,
                          secret, sizeof(secret) - 1u);
        return;
    }

    static const char not_found[] = "<html><body>404</body></html>";
    srv_send_response(cfd, "404 Not Found", "text/html; charset=utf-8", NULL,
                      not_found, sizeof(not_found) - 1u);
}

static void *srv_thread_fn(void *arg) {
    fixture_server_t *srv = (fixture_server_t *)arg;
    while (!test_atomic_load(&srv->stop)) {
        int pr = test_sock_poll_read(srv->listen_fd, 50);
        if (pr <= 0) {
            continue;
        }
        test_sock_t cfd = test_tcp_accept(srv->listen_fd);
        if (cfd == TEST_INVALID_SOCK) {
            continue;
        }
        srv_handle_client(srv, cfd);
        test_sock_close(cfd);
    }
    return NULL;
}

static bool fixture_server_start(fixture_server_t *srv) {
    memset(srv, 0, sizeof(*srv));
    srv->listen_fd = test_tcp_listen_loopback(&srv->port);
    if (srv->listen_fd == TEST_INVALID_SOCK) {
        return false;
    }
    test_mutex_init(&srv->mu);
    test_atomic_init(&srv->stop, 0);
    test_atomic_init(&srv->forbidden_hits, 0);
    test_atomic_init(&srv->css_hits, 0);

    if (!test_thread_create(&srv->thread, srv_thread_fn, srv)) {
        test_mutex_destroy(&srv->mu);
        test_sock_close(srv->listen_fd);
        srv->listen_fd = TEST_INVALID_SOCK;
        return false;
    }
    return true;
}

static void fixture_server_stop(fixture_server_t *srv) {
    if (srv->listen_fd == TEST_INVALID_SOCK) {
        return;
    }
    test_atomic_store(&srv->stop, 1);
    test_thread_join(srv->thread);
    test_sock_close(srv->listen_fd);
    srv->listen_fd = TEST_INVALID_SOCK;
    test_mutex_destroy(&srv->mu);
}

/* ==========================================================================
 * 1. GB18030 Chinese SSR Article + External Stylesheet + Latency < 15 ms
 * ========================================================================== */

static void test_class_a_gb18030_and_external_css(void) {
    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.block_private_ips = false;

    webr_engine_t  *engine  = NULL;
    webr_session_t *session = NULL;
    webr_page_t    *page    = NULL;
    ASSERT_EQ_U64(webr_engine_create(&cfg, &engine), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(engine, &session), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(session, &page), WEBR_OK);
#if !defined(_WIN32)
    ASSERT_TRUE(webr_session_get_epoll_fd(session) >= 0);
#else
    ASSERT_TRUE(webr_session_get_epoll_fd(session) == -1);
#endif

    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/cn-article", (unsigned)g_srv.port);

    webr_nav_opts_t nav_opts;
    webr_nav_opts_init(&nav_opts);
    nav_opts.load_stylesheets = true;

    /* Warm up curl/DNS once on loopback before measuring steady-state Class A latency */
    ASSERT_EQ_U64(webr_page_navigate(page, url, &nav_opts), WEBR_OK);

    double t0 = monotonic_ms();
    ASSERT_EQ_U64(webr_page_navigate(page, url, &nav_opts), WEBR_OK);

    webr_snapshot_opts_t snap_opts;
    webr_snapshot_opts_init(&snap_opts);
    webr_buf_t apir = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, &snap_opts, &apir), WEBR_OK);
    double elapsed_ms = monotonic_ms() - t0;

    printf("  [metric] GB18030 + external CSS navigate+snapshot: %.2f ms\n", elapsed_ms);
#if defined(_WIN32) || defined(__APPLE__)
    const double latency_budget_ms = 100.0;
#else
    const double latency_budget_ms = getenv("CI") ? 100.0 : 15.0;
#endif
    ASSERT_TRUE(elapsed_ms < latency_budget_ms);
    ASSERT_TRUE(test_atomic_load(&g_srv.css_hits) >= 1);

    /* Expected UTF-8 Chinese strings:
     * "中文测试标题" = E4 B8 AD E6 96 87 E6 B5 8B E8 AF 95 E6 A0 87 E9 A2 98
     * "中文正文内容" = E4 B8 AD E6 96 87 E6 AD A3 E6 96 87 E5 86 85 E5 AE B9
     */
    static const char expected_title[] =
        "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB5\x8B\xE8\xAF\x95\xE6\xA0\x87\xE9\xA2\x98";
    static const char expected_body[] =
        "\xE4\xB8\xAD\xE6\x96\x87\xE6\xAD\xA3\xE6\x96\x87\xE5\x86\x85\xE5\xAE\xB9";
    static const char utf8_replacement[] = "\xEF\xBF\xBD";

    ASSERT_TRUE(apir.data != NULL);
    ASSERT_TRUE(strstr(apir.data, expected_title) != NULL);
    ASSERT_TRUE(strstr(apir.data, expected_body) != NULL);
    ASSERT_TRUE(strstr(apir.data, utf8_replacement) == NULL); /* zero mojibake */

    /* External /style.css: .hidden-drawer { display: none; } completely pruned */
    ASSERT_TRUE(strstr(apir.data, "Secret Drawer Text") == NULL);
    ASSERT_TRUE(strstr(apir.data, "Hidden Drawer Button") == NULL);

    /* External /style.css: visibility: hidden parent omitted, visibility: visible child recovered */
    ASSERT_TRUE(strstr(apir.data, "Invisible Parent Text") == NULL);
    ASSERT_TRUE(strstr(apir.data, "Recovered Visible Button") != NULL);

    webr_buf_free(&apir);
    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);
}

/* ==========================================================================
 * 2. Shift-JIS Japanese SSR Page
 * ========================================================================== */

static void test_class_a_shift_jis(void) {
    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.block_private_ips = false;

    webr_engine_t  *engine  = NULL;
    webr_session_t *session = NULL;
    webr_page_t    *page    = NULL;
    ASSERT_EQ_U64(webr_engine_create(&cfg, &engine), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(engine, &session), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(session, &page), WEBR_OK);

    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/jp-page", (unsigned)g_srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url, NULL), WEBR_OK);

    webr_buf_t apir = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &apir), WEBR_OK);

    /* Expected UTF-8: "日本語テスト" */
    static const char expected_jp[] =
        "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88";
    static const char utf8_replacement[] = "\xEF\xBF\xBD";

    ASSERT_TRUE(apir.data != NULL);
    ASSERT_TRUE(strstr(apir.data, expected_jp) != NULL);
    ASSERT_TRUE(strstr(apir.data, utf8_replacement) == NULL);

    webr_buf_free(&apir);
    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);
}

/* ==========================================================================
 * 3. Full E2E Cookie + _csrf Form Login & Session State Export / Import
 * ========================================================================== */

static void test_class_a_login_cookies_and_session_state(void) {
    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.block_private_ips = false;

    webr_engine_t  *engine  = NULL;
    webr_session_t *session = NULL;
    webr_page_t    *page    = NULL;
    ASSERT_EQ_U64(webr_engine_create(&cfg, &engine), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(engine, &session), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(session, &page), WEBR_OK);

    char login_url[128];
    char dash_url[128];
    snprintf(login_url, sizeof(login_url), "http://127.0.0.1:%u/login", (unsigned)g_srv.port);
    snprintf(dash_url, sizeof(dash_url), "http://127.0.0.1:%u/dashboard", (unsigned)g_srv.port);

    ASSERT_EQ_U64(webr_page_navigate(page, login_url, NULL), WEBR_OK);

    /* Verify APIR exposes _csrf presence without leaking secret, and masks password */
    webr_buf_t login_apir = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &login_apir), WEBR_OK);
    ASSERT_TRUE(strstr(login_apir.data, "\"name\":\"_csrf\"") != NULL);
    ASSERT_TRUE(strstr(login_apir.data, "\"present\":true") != NULL);
    ASSERT_TRUE(strstr(login_apir.data, "tok_98765") == NULL); /* secret NEVER leaked */
    ASSERT_TRUE(strstr(login_apir.data, "\"masked\":true") != NULL);
    webr_buf_free(&login_apir);

    /* Fill username, fill password, check remember-me, select plan, click Submit */
    webr_buf_t act_res = { NULL, 0 };

    static const char a_user[] =
        "{\"op\":\"fill\",\"locator\":{\"role\":\"textbox\",\"name\":\"Username\"},\"value\":\"alice\"}";
    ASSERT_EQ_U64(webr_page_act_json(page, a_user, sizeof(a_user) - 1u, &act_res), WEBR_OK);
    ASSERT_TRUE(strstr(act_res.data, "\"navigated\":false") != NULL);
    webr_buf_free(&act_res);

    static const char a_pass[] =
        "{\"op\":\"fill\",\"locator\":{\"role\":\"password\",\"name\":\"Password\"},\"value\":\"s3cr3t!\"}";
    ASSERT_EQ_U64(webr_page_act_json(page, a_pass, sizeof(a_pass) - 1u, &act_res), WEBR_OK);
    webr_buf_free(&act_res);

    static const char a_rem[] =
        "{\"op\":\"check\",\"locator\":{\"role\":\"checkbox\",\"name\":\"Remember Me\"}}";
    ASSERT_EQ_U64(webr_page_act_json(page, a_rem, sizeof(a_rem) - 1u, &act_res), WEBR_OK);
    webr_buf_free(&act_res);

    static const char a_plan[] =
        "{\"op\":\"select\",\"locator\":{\"role\":\"combobox\",\"name\":\"Plan\"},\"value\":\"pro\"}";
    ASSERT_EQ_U64(webr_page_act_json(page, a_plan, sizeof(a_plan) - 1u, &act_res), WEBR_OK);
    webr_buf_free(&act_res);

    static const char a_sub[] =
        "{\"op\":\"click\",\"locator\":{\"role\":\"button\",\"name\":\"Sign In\"}}";
    ASSERT_EQ_U64(webr_page_act_json(page, a_sub, sizeof(a_sub) - 1u, &act_res), WEBR_OK);
    ASSERT_TRUE(strstr(act_res.data, "\"navigated\":true") != NULL);
    ASSERT_TRUE(strstr(act_res.data, "/dashboard") != NULL);
    ASSERT_TRUE(strstr(act_res.data, "\"http_status\":200") != NULL);
    ASSERT_TRUE(strstr(act_res.data, "\"dom_epoch\":1") != NULL);
    webr_buf_free(&act_res);

    /* Confirm server received exact urlencoded POST body */
    test_mutex_lock(&g_srv.mu);
    ASSERT_TRUE(strstr(g_srv.last_post_ct, "application/x-www-form-urlencoded") != NULL);
    ASSERT_TRUE(form_param_equals(g_srv.last_post_body, "_csrf", "tok_98765"));
    ASSERT_TRUE(form_param_equals(g_srv.last_post_body, "user", "alice"));
    ASSERT_TRUE(form_param_equals(g_srv.last_post_body, "pass", "s3cr3t%21"));
    ASSERT_TRUE(form_param_equals(g_srv.last_post_body, "remember", "on"));
    ASSERT_TRUE(form_param_equals(g_srv.last_post_body, "plan", "pro"));
    ASSERT_TRUE(form_param_equals(g_srv.last_post_body, "submit_btn", "Sign+In"));
    test_mutex_unlock(&g_srv.mu);

    /* Confirm /dashboard shows authenticated welcome */
    webr_buf_t dash_apir = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &dash_apir), WEBR_OK);
    ASSERT_TRUE(strstr(dash_apir.data, "Welcome, alice (pro)") != NULL);
    webr_buf_free(&dash_apir);

    /* Export session state: redacted vs full */
    webr_buf_t state_redacted = { NULL, 0 };
    ASSERT_EQ_U64(webr_session_export_state(session, false, &state_redacted), WEBR_OK);
    ASSERT_TRUE(strstr(state_redacted.data, "\"version\":1") != NULL);
    ASSERT_TRUE(strstr(state_redacted.data, "\"cookies\"") != NULL);
    ASSERT_TRUE(strstr(state_redacted.data, "\"localStorage\"") != NULL);
    ASSERT_TRUE(strstr(state_redacted.data, "\"sid\"") != NULL);
    ASSERT_TRUE(strstr(state_redacted.data, "[REDACTED]") != NULL);
    ASSERT_TRUE(strstr(state_redacted.data, "sess_xyz") == NULL);
    webr_buf_free(&state_redacted);

    webr_buf_t state_full = { NULL, 0 };
    ASSERT_EQ_U64(webr_session_export_state(session, true, &state_full), WEBR_OK);
    ASSERT_TRUE(strstr(state_full.data, "sess_xyz") != NULL);

    /* Import into a BRAND NEW session and navigate directly to /dashboard authenticated */
    webr_session_t *session2 = NULL;
    webr_page_t    *page2    = NULL;
    ASSERT_EQ_U64(webr_session_create(engine, &session2), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(session2, &page2), WEBR_OK);
    ASSERT_EQ_U64(webr_session_import_state(session2, state_full.data, state_full.len), WEBR_OK);
    webr_buf_free(&state_full);

    ASSERT_EQ_U64(webr_page_navigate(page2, dash_url, NULL), WEBR_OK);
    webr_buf_t dash2_apir = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page2, NULL, &dash2_apir), WEBR_OK);
    ASSERT_TRUE(strstr(dash2_apir.data, "Welcome, alice (pro)") != NULL);
    ASSERT_TRUE(strstr(dash2_apir.data, "\"http_status\":200") != NULL);
    webr_buf_free(&dash2_apir);

    webr_page_destroy(page2);
    webr_session_destroy(session2);
    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);
}

/* ==========================================================================
 * 4. JSON-LD, OpenGraph, rel="next" Pagination Click & RSS 2.0 / Sitemap
 * ========================================================================== */

static void test_class_a_structured_data_pagination_and_feeds(void) {
    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.block_private_ips = false;

    webr_engine_t  *engine  = NULL;
    webr_session_t *session = NULL;
    webr_page_t    *page    = NULL;
    ASSERT_EQ_U64(webr_engine_create(&cfg, &engine), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(engine, &session), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(session, &page), WEBR_OK);

    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/article", (unsigned)g_srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url, NULL), WEBR_OK);

    webr_buf_t apir = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &apir), WEBR_OK);
    ASSERT_TRUE(strstr(apir.data, "\"structured_data\"") != NULL);
    ASSERT_TRUE(strstr(apir.data, "\"json_ld\"") != NULL);
    ASSERT_TRUE(strstr(apir.data, "WebR Class A Engine") != NULL);
    ASSERT_TRUE(strstr(apir.data, "\"open_graph\"") != NULL);
    ASSERT_TRUE(strstr(apir.data, "\"title\":\"WebR Architecture\"") != NULL);
    ASSERT_TRUE(strstr(apir.data, "\"next\":") != NULL);
    ASSERT_TRUE(strstr(apir.data, "/article?page=2") != NULL);
    webr_buf_free(&apir);

    /* Click Next Page link via semantic locator */
    static const char click_next[] =
        "{\"op\":\"click\",\"locator\":{\"role\":\"link\",\"name\":\"Next Page\"}}";
    webr_buf_t act_res = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_act_json(page, click_next, sizeof(click_next) - 1u, &act_res), WEBR_OK);
    ASSERT_TRUE(strstr(act_res.data, "\"navigated\":true") != NULL);
    ASSERT_TRUE(strstr(act_res.data, "/article?page=2") != NULL);
    webr_buf_free(&act_res);

    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &apir), WEBR_OK);
    ASSERT_TRUE(strstr(apir.data, "WebR Architecture - Page 2") != NULL);
    ASSERT_TRUE(strstr(apir.data, "Second page details.") != NULL);
    webr_buf_free(&apir);

    /* RSS 2.0 feed */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/feed.xml", (unsigned)g_srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url, NULL), WEBR_OK);
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &apir), WEBR_OK);
    ASSERT_TRUE(strstr(apir.data, "\"feed\"") != NULL);
    ASSERT_TRUE(strstr(apir.data, "\"format\":\"rss\"") != NULL);
    ASSERT_TRUE(strstr(apir.data, "WebR M1 Ready") != NULL);
    ASSERT_TRUE(strstr(apir.data, "Class A SSR & Forms") != NULL);
    ASSERT_TRUE(strstr(apir.data, "WebR M0 Base") != NULL);
    webr_buf_free(&apir);

    /* XML Sitemap */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/sitemap.xml", (unsigned)g_srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url, NULL), WEBR_OK);
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &apir), WEBR_OK);
    ASSERT_TRUE(strstr(apir.data, "\"feed\"") != NULL);
    ASSERT_TRUE(strstr(apir.data, "\"format\":\"sitemap\"") != NULL);
    ASSERT_TRUE(strstr(apir.data, "http://127.0.0.1/article") != NULL);
    ASSERT_TRUE(strstr(apir.data, "http://127.0.0.1/login") != NULL);
    webr_buf_free(&apir);

    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);
}

/* ==========================================================================
 * 5. Security: Default SSRF Guard & AIOS host_hooks.policy_check_url
 * ========================================================================== */

static bool aios_deny_forbidden_cb(void *ud, const char *url, const char *resolved_ip, const char *method) {
    (void)resolved_ip;
    (void)method;
    int *calls = (int *)ud;
    if (calls) {
        (*calls)++;
    }
    if (url && strstr(url, "/forbidden") != NULL) {
        return false;
    }
    return true;
}

static void test_class_a_security_ssrf_and_policy_hook(void) {
    char url[128];

    /* 5a. Default block_private_ips=true rejects 127.0.0.1 with WEBR_ERR_SSRF_BLOCKED */
    webr_engine_config_t default_cfg;
    webr_engine_config_init(&default_cfg);
    ASSERT_TRUE(default_cfg.block_private_ips);

    webr_engine_t  *eng1  = NULL;
    webr_session_t *sess1 = NULL;
    webr_page_t    *page1 = NULL;
    ASSERT_EQ_U64(webr_engine_create(&default_cfg, &eng1), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(eng1, &sess1), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(sess1, &page1), WEBR_OK);

    snprintf(url, sizeof(url), "http://127.0.0.1:%u/article", (unsigned)g_srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page1, url, NULL), WEBR_ERR_SSRF_BLOCKED);
    ASSERT_EQ_U64(webr_session_last_error(sess1)->code, WEBR_ERR_SSRF_BLOCKED);

    webr_page_destroy(page1);
    webr_session_destroy(sess1);
    webr_engine_destroy(eng1);

    /* 5b. AIOS host_hooks.policy_check_url rejects /forbidden with WEBR_ERR_POLICY_DENIED */
    int               policy_calls = 0;
    webr_host_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.struct_size      = (uint32_t)sizeof(hooks);
    hooks.user_data        = &policy_calls;
    hooks.policy_check_url = aios_deny_forbidden_cb;

    webr_engine_config_t hook_cfg;
    webr_engine_config_init(&hook_cfg);
    hook_cfg.block_private_ips = false;
    hook_cfg.host_hooks        = &hooks;

    webr_engine_t  *eng2  = NULL;
    webr_session_t *sess2 = NULL;
    webr_page_t    *page2 = NULL;
    ASSERT_EQ_U64(webr_engine_create(&hook_cfg, &eng2), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(eng2, &sess2), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(sess2, &page2), WEBR_OK);

    snprintf(url, sizeof(url), "http://127.0.0.1:%u/forbidden", (unsigned)g_srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page2, url, NULL), WEBR_ERR_POLICY_DENIED);
    ASSERT_EQ_U64(webr_session_last_error(sess2)->code, WEBR_ERR_POLICY_DENIED);
    ASSERT_EQ_U64((uint64_t)test_atomic_load(&g_srv.forbidden_hits), 0u);
    ASSERT_TRUE(policy_calls >= 1);

    /* Allowed route still passes policy hook cleanly */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/article", (unsigned)g_srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page2, url, NULL), WEBR_OK);

    webr_page_destroy(page2);
    webr_session_destroy(sess2);
    webr_engine_destroy(eng2);
}

int main(void) {
    if (!fixture_server_start(&g_srv)) {
        fprintf(stderr, "FATAL: failed to start loopback HTTP/1.1 fixture server\n");
        return 1;
    }

    RUN_TEST(test_class_a_gb18030_and_external_css);
    RUN_TEST(test_class_a_shift_jis);
    RUN_TEST(test_class_a_login_cookies_and_session_state);
    RUN_TEST(test_class_a_structured_data_pagination_and_feeds);
    RUN_TEST(test_class_a_security_ssrf_and_policy_hook);

    fixture_server_stop(&g_srv);

    printf("========================================\n");
    printf("WebR M1 Class A acceptance tests: %d run, %d failed\n",
           g_tests_run, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
