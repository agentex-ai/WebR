#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

/* Public C11 ABI ONLY — zero internal WebR headers! */
#include "webr/webr.h"
#include "../test_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * Minimal Zero-Dependency C11 Acceptance Test Harness (Class C — M3)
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

/* ==========================================================================
 * In-Process Loopback HTTP/1.1 Test Server (supports multiple origins)
 * ========================================================================== */

typedef struct test_server {
    test_sock_t       listen_fd;
    uint16_t          port;
    test_thread_t     thread;
    test_atomic_int_t stop;
    int               server_id; /* 'A' or 'B' */
    char              last_auth[256];
    char              last_cookie[512];
    char              last_path[256];
    test_mutex_t      mu;
} test_server_t;

static void extract_header_value(const char *raw_req, const char *hdr_name,
                                 char *out, size_t out_cap) {
    out[0] = '\0';
    size_t nlen = strlen(hdr_name);
    const char *p = raw_req;
    while (*p) {
        const char *eol = strstr(p, "\r\n");
        if (!eol || eol == p) {
            break;
        }
        size_t line_len = (size_t)(eol - p);
        if (line_len > nlen + 1u && strncasecmp(p, hdr_name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1u;
            while (v < eol && (*v == ' ' || *v == '\t')) {
                v++;
            }
            size_t vlen = (size_t)(eol - v);
            if (vlen >= out_cap) {
                vlen = out_cap - 1u;
            }
            memcpy(out, v, vlen);
            out[vlen] = '\0';
            return;
        }
        p = eol + 2u;
    }
}

static bool write_all(test_sock_t fd, const void *buf, size_t len) {
    const unsigned char *p    = (const unsigned char *)buf;
    size_t               sent = 0;
    while (sent < len) {
        ssize_t n = test_sock_send(fd, p + sent, len - sent);
        if (n < 0) {
            if (test_sock_last_intr()) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static void send_http_resp(test_sock_t fd, int status, const char *status_text,
                           const char *content_type, const char *body) {
    char   hdr[512];
    size_t body_len = body ? strlen(body) : 0u;
    int    hlen     = snprintf(hdr, sizeof(hdr),
                               "HTTP/1.1 %d %s\r\n"
                               "Content-Type: %s\r\n"
                               "Content-Length: %zu\r\n"
                               "Connection: close\r\n\r\n",
                               status, status_text, content_type, body_len);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hdr)) {
        return;
    }
    if (!write_all(fd, hdr, (size_t)hlen)) {
        return;
    }
    if (body_len > 0) {
        (void)write_all(fd, body, body_len);
    }
}

static void handle_client(test_server_t *srv, test_sock_t cfd) {
    char    req[4096];
    ssize_t n = test_sock_recv(cfd, req, sizeof(req) - 1u);
    if (n <= 0) {
        return;
    }
    req[n] = '\0';

    char method[16] = { 0 };
    char path[256]  = { 0 };
    (void)sscanf(req, "%15s %255s", method, path);

    char auth[256];
    char cookie[512];
    extract_header_value(req, "Authorization", auth, sizeof(auth));
    extract_header_value(req, "Cookie", cookie, sizeof(cookie));

    test_mutex_lock(&srv->mu);
    (void)snprintf(srv->last_auth, sizeof(srv->last_auth), "%s", auth);
    (void)snprintf(srv->last_cookie, sizeof(srv->last_cookie), "%s", cookie);
    (void)snprintf(srv->last_path, sizeof(srv->last_path), "%s", path);
    test_mutex_unlock(&srv->mu);

    if (strcmp(path, "/echo") == 0) {
        char body[1024];
        (void)snprintf(body, sizeof(body),
                       "<!doctype html><html><body>"
                       "<p id='info'>srv=%c auth=%s cookie=%s</p>"
                       "<script>window.__docCookie = document.cookie;</script>"
                       "</body></html>",
                       (char)srv->server_id,
                       auth[0] ? auth : "NONE",
                       cookie[0] ? cookie : "NONE");
        send_http_resp(cfd, 200, "OK", "text/html; charset=utf-8", body);
    } else if (strcmp(path, "/allowed") == 0) {
        send_http_resp(cfd, 200, "OK", "text/html; charset=utf-8",
                       "<!doctype html><html><body><h1>Allowed</h1></body></html>");
    } else if (strcmp(path, "/denied") == 0) {
        send_http_resp(cfd, 200, "OK", "text/html; charset=utf-8",
                       "<!doctype html><html><body><h1>Denied</h1></body></html>");
    } else if (strcmp(path, "/webmcp") == 0) {
        send_http_resp(cfd, 200, "OK", "text/html; charset=utf-8",
                       "<!doctype html><html><body><h1>WebMCP</h1>"
                       "<script>"
                       "document.modelContext.registerTool({"
                       "  name: 'wireTransfer',"
                       "  description: 'Transfer funds',"
                       "  inputSchema: { type: 'object', properties: { amount: { type: 'number' } } },"
                       "  annotations: { consequentialHint: true },"
                       "  execute: function(args) { return { transferred: args.amount }; }"
                       "});"
                       "</script></body></html>");
    } else if (strcmp(path, "/challenge") == 0) {
        send_http_resp(cfd, 403, "Forbidden", "text/html; charset=utf-8",
                       "<!doctype html><html><body>"
                       "<h1>Verify you are human</h1>"
                       "<div class='cf-turnstile' data-sitekey='test'></div>"
                       "</body></html>");
    } else if (strcmp(path, "/popup") == 0) {
        send_http_resp(cfd, 200, "OK", "text/html; charset=utf-8",
                       "<!doctype html><html><body>"
                       "<p>Signing in...</p>"
                       "<script>window.open('https://idp.example.com/oauth');</script>"
                       "</body></html>");
    } else if (strcmp(path, "/protected") == 0) {
        if (strstr(cookie, "handoff_auth=ok_token") != NULL) {
            send_http_resp(cfd, 200, "OK", "text/html; charset=utf-8",
                           "<!doctype html><html><body><h1>Authenticated</h1></body></html>");
        } else {
            send_http_resp(cfd, 401, "Unauthorized", "text/html; charset=utf-8",
                           "<!doctype html><html><body><h1>Please Login</h1></body></html>");
        }
    } else {
        send_http_resp(cfd, 404, "Not Found", "text/plain", "not found");
    }
}

static void *server_loop(void *arg) {
    test_server_t *srv = (test_server_t *)arg;
    while (!test_atomic_load(&srv->stop)) {
        int rc = test_sock_poll_read(srv->listen_fd, 50);
        if (rc <= 0) {
            continue;
        }
        test_sock_t cfd = test_tcp_accept(srv->listen_fd);
        if (cfd == TEST_INVALID_SOCK) {
            continue;
        }
        handle_client(srv, cfd);
        test_sock_close(cfd);
    }
    return NULL;
}

static bool server_start(test_server_t *srv, int server_id) {
    memset(srv, 0, sizeof(*srv));
    srv->server_id = server_id;
    test_mutex_init(&srv->mu);
    test_atomic_init(&srv->stop, 0);

    srv->listen_fd = test_tcp_listen_loopback(&srv->port);
    if (srv->listen_fd == TEST_INVALID_SOCK) {
        return false;
    }
    return test_thread_create(&srv->thread, server_loop, srv);
}

static void server_stop(test_server_t *srv) {
    test_atomic_store(&srv->stop, 1);
    test_thread_join(srv->thread);
    test_sock_close(srv->listen_fd);
    srv->listen_fd = TEST_INVALID_SOCK;
    test_mutex_destroy(&srv->mu);
}

/* ==========================================================================
 * Test 1: Identity Relay & Strict Origin Scoping
 * ========================================================================== */

static void test_identity_relay_origin_scoping(void) {
    test_server_t srv_a, srv_b;
    ASSERT_TRUE(server_start(&srv_a, 'A'));
    ASSERT_TRUE(server_start(&srv_b, 'B'));

    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.block_private_ips = false;

    webr_engine_t  *eng  = NULL;
    webr_session_t *sess = NULL;
    webr_page_t    *page = NULL;

    ASSERT_EQ_U64(webr_engine_create(&cfg, &eng), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(eng, &sess), WEBR_OK);

    char grant_json[512];
    (void)snprintf(grant_json, sizeof(grant_json),
                   "{"
                   "  \"allowed_origins\": [\"http://127.0.0.1:%u\"],"
                   "  \"cookies\": [ { \"name\": \"vault_sid\", \"value\": \"vs_secret_42\", "
                   "                   \"domain\": \"127.0.0.1\", \"path\": \"/\", \"httpOnly\": false } ],"
                   "  \"headers\": { \"Authorization\": \"Bearer secret_tok\" },"
                   "  \"redact_from_js\": true,"
                   "  \"redact_from_apir\": true"
                   "}",
                   (unsigned)srv_a.port);
    ASSERT_EQ_U64(webr_session_add_identity_grant(sess, grant_json, strlen(grant_json)), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(sess, &page), WEBR_OK);

    /* (a) Navigate to origin A: must receive BOTH Authorization header and vault_sid cookie */
    char url_a[128];
    (void)snprintf(url_a, sizeof(url_a), "http://127.0.0.1:%u/echo", (unsigned)srv_a.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url_a, NULL), WEBR_OK);

    test_mutex_lock(&srv_a.mu);
    ASSERT_TRUE(strcmp(srv_a.last_auth, "Bearer secret_tok") == 0);
    ASSERT_TRUE(strstr(srv_a.last_cookie, "vault_sid=vs_secret_42") != NULL);
    test_mutex_unlock(&srv_a.mu);

    /* (b) Untrusted JS document.cookie MUST NOT see vault_sid (forced HttpOnly) */
    webr_buf_t js_out = { NULL, 0 };
    const char *expr = "document.cookie";
    ASSERT_EQ_U64(webr_page_eval_js(page, expr, strlen(expr), &js_out), WEBR_OK);
    ASSERT_TRUE(js_out.data != NULL);
    ASSERT_TRUE(strstr(js_out.data, "vault_sid") == NULL);
    webr_buf_free(&js_out);

    /* (c) Navigate to cross-origin B (distinct host localhost): must receive NEITHER Authorization NOR vault_sid */
    char url_b[128];
    (void)snprintf(url_b, sizeof(url_b), "http://localhost:%u/echo", (unsigned)srv_b.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url_b, NULL), WEBR_OK);

    test_mutex_lock(&srv_b.mu);
    ASSERT_TRUE(srv_b.last_auth[0] == '\0');
    ASSERT_TRUE(strstr(srv_b.last_cookie, "vault_sid") == NULL);
    test_mutex_unlock(&srv_b.mu);

    webr_page_destroy(page);
    webr_session_destroy(sess);
    webr_engine_destroy(eng);
    server_stop(&srv_a);
    server_stop(&srv_b);
}

/* ==========================================================================
 * Test 2: AIOS webr_host_hooks_t Full Governance
 * ========================================================================== */

typedef struct aios_test_ctx {
    bool allow_consequential;
    int  policy_denied_count;
    int  confirm_called_count;
    int  telemetry_nav_count;
    int  telemetry_webmcp_count;
    int  persist_called_count;
    size_t persisted_len;
} aios_test_ctx_t;

static bool hook_policy_check_url(void *ud, const char *url, const char *resolved_ip, const char *method) {
    (void)resolved_ip;
    (void)method;
    aios_test_ctx_t *ctx = (aios_test_ctx_t *)ud;
    if (url && strstr(url, "/denied") != NULL) {
        ctx->policy_denied_count++;
        return false;
    }
    return true;
}

static bool hook_confirm_action(void *ud, const char *page_url, const char *summary_json, size_t len) {
    (void)page_url;
    (void)summary_json;
    (void)len;
    aios_test_ctx_t *ctx = (aios_test_ctx_t *)ud;
    ctx->confirm_called_count++;
    return ctx->allow_consequential;
}

static void hook_on_telemetry(void *ud, const char *event_name, const char *payload_json, size_t len) {
    (void)payload_json;
    (void)len;
    aios_test_ctx_t *ctx = (aios_test_ctx_t *)ud;
    if (event_name && strcmp(event_name, "navigation") == 0) {
        ctx->telemetry_nav_count++;
    } else if (event_name && strcmp(event_name, "webmcp_call") == 0) {
        ctx->telemetry_webmcp_count++;
    }
}

static webr_status_t hook_persist_state(void *ud, const char *session_key, const char *state_json, size_t len) {
    (void)session_key;
    (void)state_json;
    aios_test_ctx_t *ctx = (aios_test_ctx_t *)ud;
    ctx->persist_called_count++;
    ctx->persisted_len = len;
    return WEBR_OK;
}

static void test_aios_host_hooks_governance(void) {
    test_server_t srv;
    ASSERT_TRUE(server_start(&srv, 'A'));

    aios_test_ctx_t actx;
    memset(&actx, 0, sizeof(actx));
    actx.allow_consequential = false;

    webr_host_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.struct_size      = (uint32_t)sizeof(hooks);
    hooks.user_data        = &actx;
    hooks.policy_check_url = hook_policy_check_url;
    hooks.confirm_action   = hook_confirm_action;
    hooks.on_telemetry     = hook_on_telemetry;
    hooks.persist_state    = hook_persist_state;

    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.block_private_ips = false;
    cfg.host_hooks        = &hooks;

    webr_engine_t  *eng  = NULL;
    webr_session_t *sess = NULL;
    webr_page_t    *page = NULL;

    ASSERT_EQ_U64(webr_engine_create(&cfg, &eng), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(eng, &sess), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(sess, &page), WEBR_OK);

    /* policy_check_url blocks /denied */
    char url[128];
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/denied", (unsigned)srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url, NULL), WEBR_ERR_POLICY_DENIED);
    ASSERT_TRUE(actx.policy_denied_count >= 1);

    /* Navigate to /webmcp (allowed, force Tier 1 so script registers WebMCP tool) */
    webr_nav_opts_t nav_js;
    webr_nav_opts_init(&nav_js);
    nav_js.tier_policy = WEBR_TIER_FORCE_JS;
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/webmcp", (unsigned)srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url, &nav_js), WEBR_OK);
    ASSERT_TRUE(actx.telemetry_nav_count >= 1);

    /* Reject consequential WebMCP tool call */
    const char *args = "{\"amount\":500}";
    webr_buf_t  tres = { NULL, 0 };
    actx.allow_consequential = false;
    ASSERT_EQ_U64(webr_page_call_tool(page, "wireTransfer", args, strlen(args), false, &tres),
                  WEBR_STATUS_CONFIRMATION_REQ);
    ASSERT_TRUE(actx.confirm_called_count == 1);
    webr_buf_free(&tres);

    /* Approve consequential WebMCP tool call */
    actx.allow_consequential = true;
    ASSERT_EQ_U64(webr_page_call_tool(page, "wireTransfer", args, strlen(args), false, &tres),
                  WEBR_OK);
    ASSERT_TRUE(actx.confirm_called_count == 2);
    ASSERT_TRUE(tres.data != NULL && strstr(tres.data, "500") != NULL);
    ASSERT_TRUE(actx.telemetry_webmcp_count == 2);
    webr_buf_free(&tres);

    webr_page_destroy(page);
    webr_session_destroy(sess);
    ASSERT_TRUE(actx.persist_called_count == 1);
    ASSERT_TRUE(actx.persisted_len > 0);

    webr_engine_destroy(eng);
    server_stop(&srv);
}

/* ==========================================================================
 * Test 3: Tier-2 Escalation Detection & Handoff Round-Trip
 * ========================================================================== */

static void test_tier2_escalation_and_handoff(void) {
    test_server_t srv;
    ASSERT_TRUE(server_start(&srv, 'A'));

    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.block_private_ips = false;

    webr_engine_t  *eng  = NULL;
    webr_session_t *sess = NULL;
    webr_page_t    *page = NULL;

    ASSERT_EQ_U64(webr_engine_create(&cfg, &eng), WEBR_OK);
    ASSERT_EQ_U64(webr_session_create(eng, &sess), WEBR_OK);
    ASSERT_EQ_U64(webr_page_create(sess, &page), WEBR_OK);

    /* (a) Turnstile 403 challenge -> WEBR_STATUS_ESCALATION_REQUIRED + WEBR_ESC_CHALLENGE */
    char url[128];
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/challenge", (unsigned)srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url, NULL), WEBR_STATUS_ESCALATION_REQUIRED);
    const webr_error_info_t *err = webr_session_last_error(sess);
    ASSERT_TRUE(err != NULL);
    ASSERT_EQ_U64(err->escalation_reason, WEBR_ESC_CHALLENGE);

    /* (b) window.open(...) -> WEBR_STATUS_ESCALATION_REQUIRED + WEBR_ESC_AUTH_POPUP */
    webr_nav_opts_t nav_js;
    webr_nav_opts_init(&nav_js);
    nav_js.tier_policy = WEBR_TIER_FORCE_JS;
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/popup", (unsigned)srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url, &nav_js), WEBR_STATUS_ESCALATION_REQUIRED);
    err = webr_session_last_error(sess);
    ASSERT_TRUE(err != NULL);
    ASSERT_EQ_U64(err->escalation_reason, WEBR_ESC_AUTH_POPUP);

    /* (c) Export handoff bundle: include_secrets=false redacts cookies; true includes them */
    char grant_json[256];
    (void)snprintf(grant_json, sizeof(grant_json),
                   "{\"allowed_origins\":[\"http://127.0.0.1:%u\"],"
                   " \"cookies\":[{\"name\":\"pre_sid\",\"value\":\"top_secret_val\","
                   " \"domain\":\"127.0.0.1\",\"path\":\"/\"}]}",
                   (unsigned)srv.port);
    ASSERT_EQ_U64(webr_session_add_identity_grant(sess, grant_json, strlen(grant_json)), WEBR_OK);

    webr_buf_t h_redacted = { NULL, 0 };
    webr_buf_t h_full     = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_export_handoff(page, false, &h_redacted), WEBR_OK);
    ASSERT_EQ_U64(webr_page_export_handoff(page, true, &h_full), WEBR_OK);

    ASSERT_TRUE(h_redacted.data != NULL);
    ASSERT_TRUE(strstr(h_redacted.data, "\"handoff_version\":\"1.0\"") != NULL);
    ASSERT_TRUE(strstr(h_redacted.data, "WEBR_ESC_AUTH_POPUP") != NULL);
    ASSERT_TRUE(strstr(h_redacted.data, "top_secret_val") == NULL);
    ASSERT_TRUE(strstr(h_redacted.data, "[REDACTED]") != NULL);

    ASSERT_TRUE(h_full.data != NULL);
    ASSERT_TRUE(strstr(h_full.data, "top_secret_val") != NULL);

    webr_buf_free(&h_redacted);
    webr_buf_free(&h_full);

    /* (d) Import simulated full-browser authenticated state -> /protected succeeds */
    char state_json[256];
    (void)snprintf(state_json, sizeof(state_json),
                   "{\"version\":1,\"cookies\":[{\"name\":\"handoff_auth\",\"value\":\"ok_token\","
                   "\"domain\":\"127.0.0.1\",\"path\":\"/\",\"secure\":false,\"http_only\":true}]}");
    ASSERT_EQ_U64(webr_session_import_state(sess, state_json, strlen(state_json)), WEBR_OK);

    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/protected", (unsigned)srv.port);
    ASSERT_EQ_U64(webr_page_navigate(page, url, NULL), WEBR_OK);

    webr_buf_t snap = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &snap), WEBR_OK);
    ASSERT_TRUE(snap.data != NULL && strstr(snap.data, "Authenticated") != NULL);
    webr_buf_free(&snap);

    webr_page_destroy(page);
    webr_session_destroy(sess);
    webr_engine_destroy(eng);
    server_stop(&srv);
}

int main(void) {
    printf("=== WebR Class C Acceptance Tests (M3) ===\n");
    RUN_TEST(test_identity_relay_origin_scoping);
    RUN_TEST(test_aios_host_hooks_governance);
    RUN_TEST(test_tier2_escalation_and_handoff);
    printf("=== Results: %d run, %d failed ===\n", g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
