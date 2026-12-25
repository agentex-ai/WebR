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

static bool sv_eq(webr_str_view_t sv, const char *s) {
    size_t slen = strlen(s);
    return sv.ptr && sv.len == slen && memcmp(sv.ptr, s, slen) == 0;
}

static bool sv_contains(webr_str_view_t sv, const char *sub) {
    if (!sv.ptr || !sub) {
        return false;
    }
    size_t nlen = strlen(sub);
    if (nlen == 0) {
        return true;
    }
    if (sv.len < nlen) {
        return false;
    }
    for (size_t i = 0; i <= sv.len - nlen; i++) {
        if (memcmp(sv.ptr + i, sub, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static bool extract_ref_for_role_name(const webr_snapshot_t *snap, webr_role_t role,
                                      const char *name, char *out_ref, size_t out_cap) {
    size_t count = webr_snapshot_node_count(snap);
    for (size_t i = 0; i < count; i++) {
        webr_agent_node_view_t v;
        if (!webr_snapshot_get_node(snap, i, &v)) {
            continue;
        }
        if (v.role == role && (!name || sv_eq(v.name, name) || sv_contains(v.name, name))) {
            (void)snprintf(out_ref, out_cap, "n%u", v.ref_id);
            return true;
        }
    }
    return false;
}

static webr_engine_t *make_loopback_engine(void) {
    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.block_private_ips  = false;
    cfg.default_timeout_ms = 5000u;
    webr_engine_t *eng = NULL;
    if (webr_engine_create(&cfg, &eng) != WEBR_OK) {
        return NULL;
    }
    return eng;
}

/* ==========================================================================
 * In-Process Loopback HTTP/1.1 Test Server
 * ========================================================================== */

typedef struct http_server {
    test_sock_t       listen_fd;
    uint16_t          port;
    test_thread_t     thread;
    test_atomic_int_t stop;
} http_server_t;

static void send_all(test_sock_t fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = test_sock_send(fd, data + off, len - off);
        if (n <= 0) {
            break;
        }
        off += (size_t)n;
    }
}

static void send_resp(test_sock_t fd, int status, const char *reason,
                      const char *content_type, const char *extra_headers,
                      const char *body, size_t body_len) {
    char hdr[1024];
    int  hlen = snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 %d %s\r\n"
                         "Content-Type: %s\r\n"
                         "%s"
                         "Content-Length: %zu\r\n"
                         "Connection: close\r\n\r\n",
                         status, reason, content_type,
                         extra_headers ? extra_headers : "", body_len);
    if (hlen > 0) {
        send_all(fd, hdr, (size_t)hlen);
    }
    if (body && body_len > 0) {
        send_all(fd, body, body_len);
    }
}

static void sleep_ms(int ms) {
    if (ms > 0) {
        test_sleep_ms((uint32_t)ms);
    }
}

static void handle_client(test_sock_t fd) {
    char    req[8192];
    ssize_t n = test_sock_recv(fd, req, sizeof(req) - 1u);
    if (n <= 0) {
        return;
    }
    req[n] = '\0';

    char method[16] = { 0 };
    char path[256]  = { 0 };
    if (sscanf(req, "%15s %255s", method, path) != 2) {
        send_resp(fd, 400, "Bad Request", "text/plain", NULL, "bad req", 7u);
        return;
    }

    if (strcmp(path, "/spa-shell") == 0) {
        static const char k_html[] =
            "<!doctype html><html><head><title>SPA Shell</title></head>"
            "<body><div id=\"root\"></div>"
            "<script>"
            "var root = document.getElementById('root');"
            "var obsLog = [];"
            "var mo = new MutationObserver(function(muts) {"
            "  for (var i = 0; i < muts.length; i++) obsLog.push(muts[i].type);"
            "  root.setAttribute('data-obs-count', String(obsLog.length));"
            "});"
            "mo.observe(root, { childList: true, subtree: true });"
            "var ch = new MessageChannel();"
            "ch.port1.onmessage = function(ev) {"
            "  var h = document.createElement('h1');"
            "  h.textContent = 'Hydrated: ' + ev.data;"
            "  root.appendChild(h);"
            "  var p = document.createElement('p');"
            "  p.id = 'obs-status';"
            "  p.textContent = 'Mutations:' + obsLog.length;"
            "  root.appendChild(p);"
            "};"
            "ch.port2.postMessage('ReactReady');"
            "</script></body></html>";
        send_resp(fd, 200, "OK", "text/html; charset=utf-8", NULL, k_html, sizeof(k_html) - 1u);
    } else if (strcmp(path, "/todomvc") == 0) {
        /* Include enough static filler items so adding/toggling/deleting 1 item stays < 35% delta ratio */
        static const char k_html[] =
            "<!doctype html><html><head><title>TodoMVC SPA</title></head>"
            "<body><div id=\"root\">"
            "<main>"
            "<h1>Todos</h1>"
            "<p>Static note 1</p><p>Static note 2</p><p>Static note 3</p><p>Static note 4</p>"
            "<p>Static note 5</p><p>Static note 6</p><p>Static note 7</p><p>Static note 8</p>"
            "<p>Static note 9</p><p>Static note 10</p>"
            "<input id=\"todo-input\" type=\"text\" aria-label=\"New todo\" />"
            "<button id=\"add-btn\" type=\"button\">Add</button>"
            "<ul id=\"todo-list\">"
            "<li data-id=\"1\"><input type=\"checkbox\" aria-label=\"Toggle Alpha\" /><span>Alpha</span><button type=\"button\" data-del=\"1\">Delete Alpha</button></li>"
            "<li data-id=\"2\"><input type=\"checkbox\" aria-label=\"Toggle Beta\" /><span>Beta</span><button type=\"button\" data-del=\"2\">Delete Beta</button></li>"
            "</ul>"
            "</main>"
            "</div>"
            "<script>"
            "var inp = document.getElementById('todo-input');"
            "var list = document.getElementById('todo-list');"
            "var nextId = 3;"
            "inp._valueTracker = { getValue: function() { return ''; }, setValue: function(v) { this._v = v; }, _v: '' };"
            "document.getElementById('add-btn').addEventListener('click', function() {"
            "  var txt = (inp.value || '').trim();"
            "  if (!txt) return;"
            "  var id = String(nextId++);"
            "  var li = document.createElement('li');"
            "  li.setAttribute('data-id', id);"
            "  li.innerHTML = '<input type=\"checkbox\" aria-label=\"Toggle ' + txt + '\" />' +"
            "    '<span>' + txt + '</span>' +"
            "    '<button type=\"button\" data-del=\"' + id + '\">Delete ' + txt + '</button>';"
            "  list.appendChild(li);"
            "  inp.value = '';"
            "});"
            "list.addEventListener('click', function(ev) {"
            "  var t = ev.target;"
            "  if (t && t.getAttribute && t.getAttribute('data-del')) {"
            "    var li = t.parentNode;"
            "    if (li && li.parentNode) li.parentNode.removeChild(li);"
            "  }"
            "});"
            "</script></body></html>";
        send_resp(fd, 200, "OK", "text/html; charset=utf-8", NULL, k_html, sizeof(k_html) - 1u);
    } else if (strcmp(path, "/fetch-spa") == 0) {
        static const char k_html[] =
            "<!doctype html><html><head><title>Fetch SPA</title></head>"
            "<body><div id=\"root\">"
            "<button id=\"load-btn\" type=\"button\">Load Items</button>"
            "<div id=\"status\">Idle</div>"
            "<ul id=\"items\"></ul>"
            "</div>"
            "<script>"
            "document.getElementById('load-btn').addEventListener('click', function() {"
            "  document.getElementById('status').textContent = 'Loading';"
            "  fetch('/api/items').then(function(r) { return r.json(); }).then(function(data) {"
            "    var ul = document.getElementById('items');"
            "    for (var i = 0; i < data.items.length; i++) {"
            "      var li = document.createElement('li');"
            "      li.textContent = data.items[i];"
            "      ul.appendChild(li);"
            "    }"
            "    document.getElementById('status').textContent = 'Loaded ' + data.items.length;"
            "  });"
            "});"
            "</script></body></html>";
        send_resp(fd, 200, "OK", "text/html; charset=utf-8", NULL, k_html, sizeof(k_html) - 1u);
    } else if (strcmp(path, "/api/items") == 0) {
        sleep_ms(50);
        static const char k_json[] = "{\"items\":[\"Widget\",\"Gadget\",\"Gizmo\"]}";
        send_resp(fd, 200, "OK", "application/json", NULL, k_json, sizeof(k_json) - 1u);
    } else if (strcmp(path, "/apis") == 0) {
        static const char k_html[] =
            "<!doctype html><html><head><title>WebAPIs</title>"
            "<style>#box { color: rgb(255, 0, 0); display: block; }</style>"
            "</head><body>"
            "<div id=\"box\" style=\"visibility: visible;\">Measured</div>"
            "<script>"
            "window.__apiResults = {};"
            "var box = document.getElementById('box');"
            "var rect = box.getBoundingClientRect();"
            "window.__apiResults.hasRect = (typeof rect.width === 'number' && rect.width > 0);"
            "var cs = getComputedStyle(box);"
            "window.__apiResults.display = cs.display;"
            "window.__apiResults.cookie = document.cookie;"
            "localStorage.setItem('theme', 'dark');"
            "window.__apiResults.theme = localStorage.getItem('theme');"
            "var ioCalled = false;"
            "var io = new IntersectionObserver(function(entries) {"
            "  if (entries.length > 0 && entries[0].isIntersecting) ioCalled = true;"
            "  window.__apiResults.ioCalled = ioCalled;"
            "});"
            "io.observe(box);"
            "document.cookie = 'js_visible=yes; path=/';"
            "window.__apiResults.cookieAfter = document.cookie;"
            "</script></body></html>";
        static const char k_hdr[] =
            "Set-Cookie: sess_secret=topsecret; HttpOnly; Path=/\r\n"
            "Set-Cookie: pub_pref=light; Path=/\r\n";
        send_resp(fd, 200, "OK", "text/html; charset=utf-8", k_hdr, k_html, sizeof(k_html) - 1u);
    } else if (strcmp(path, "/webmcp") == 0) {
        static const char k_html[] =
            "<!doctype html><html><head><title>WebMCP Page</title></head>"
            "<body><div id=\"root\"><h1>Shop</h1></div>"
            "<script>"
            "document.modelContext.registerTool({"
            "  name: 'get_balance',"
            "  description: 'Return current account balance',"
            "  inputSchema: { type: 'object', properties: {} },"
            "  annotations: { readOnlyHint: true, consequentialHint: false },"
            "  execute: function(args) { return { balance: 420 }; }"
            "});"
            "document.modelContext.registerTool({"
            "  name: 'place_order',"
            "  description: 'Place a paid order',"
            "  inputSchema: { type: 'object', properties: { item: { type: 'string' } } },"
            "  annotations: { readOnlyHint: false, consequentialHint: true },"
            "  execute: function(args) { return { ordered: args.item || 'default', total: 99 }; }"
            "});"
            "</script></body></html>";
        send_resp(fd, 200, "OK", "text/html; charset=utf-8", NULL, k_html, sizeof(k_html) - 1u);
    } else if (strcmp(path, "/ssr-hot") == 0) {
        static const char k_html[] =
            "<!doctype html><html><head><title>SSR Article</title></head>"
            "<body><article><h1>Server Rendered Headline</h1>"
            "<p>This article is rich enough to stay in Tier 0 on initial load without booting JS.</p>"
            "<p>Additional readable content ensures the heuristic detector keeps Tier 0 fast and lean.</p>"
            "<p>Clicking the interactive button below should hot-promote the page to Tier 1 on demand.</p>"
            "<button id=\"like-btn\" type=\"button\" onclick=\"document.getElementById('likes').textContent = 'Likes: 1';\">Like</button>"
            "<span id=\"likes\">Likes: 0</span>"
            "</article></body></html>";
        send_resp(fd, 200, "OK", "text/html; charset=utf-8", NULL, k_html, sizeof(k_html) - 1u);
    } else {
        send_resp(fd, 404, "Not Found", "text/plain", NULL, "not found", 9u);
    }
}

static void *server_main(void *arg) {
    http_server_t *srv = (http_server_t *)arg;
    while (!test_atomic_load(&srv->stop)) {
        int pr = test_sock_poll_read(srv->listen_fd, 50);
        if (pr <= 0) {
            continue;
        }
        test_sock_t cfd = test_tcp_accept(srv->listen_fd);
        if (cfd != TEST_INVALID_SOCK) {
            handle_client(cfd);
            test_sock_close(cfd);
        }
    }
    return NULL;
}

static bool server_start(http_server_t *srv) {
    memset(srv, 0, sizeof(*srv));
    srv->listen_fd = test_tcp_listen_loopback(&srv->port);
    if (srv->listen_fd == TEST_INVALID_SOCK) {
        return false;
    }
    test_atomic_init(&srv->stop, 0);

    if (!test_thread_create(&srv->thread, server_main, srv)) {
        test_sock_close(srv->listen_fd);
        srv->listen_fd = TEST_INVALID_SOCK;
        return false;
    }
    return true;
}

static void server_stop(http_server_t *srv) {
    test_atomic_store(&srv->stop, 1);
    test_thread_join(srv->thread);
    test_sock_close(srv->listen_fd);
    srv->listen_fd = TEST_INVALID_SOCK;
}

static http_server_t g_srv;

/* ==========================================================================
 * Test 1: SPA Empty-Shell Auto-Promotion to Tier 1
 * ========================================================================== */

static void test_spa_shell_auto_promotion(void) {
    webr_engine_t *eng = make_loopback_engine();
    ASSERT_TRUE(eng != NULL);
    webr_session_t *sess = NULL;
    ASSERT_EQ_U64(webr_session_create(eng, &sess), WEBR_OK);
    webr_page_t *page = NULL;
    ASSERT_EQ_U64(webr_page_create(sess, &page), WEBR_OK);

    char url[128];
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/spa-shell", g_srv.port);

    webr_nav_opts_t nopts;
    webr_nav_opts_init(&nopts);
    ASSERT_EQ_U64(webr_page_navigate(page, url, &nopts), WEBR_OK);

    webr_buf_t json = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &json), WEBR_OK);
    ASSERT_TRUE(json.data != NULL);
    ASSERT_TRUE(strstr(json.data, "\"tier\":1") != NULL);
    ASSERT_TRUE(strstr(json.data, "Hydrated: ReactReady") != NULL);
    ASSERT_TRUE(strstr(json.data, "Mutations:") != NULL);
    webr_buf_free(&json);

    webr_page_destroy(page);
    webr_session_destroy(sess);
    webr_engine_destroy(eng);
}

/* ==========================================================================
 * Test 2: Dynamic TodoMVC-style SPA + APIR Delta
 * ========================================================================== */

static void test_todomvc_spa_and_delta(void) {
    webr_engine_t *eng = make_loopback_engine();
    ASSERT_TRUE(eng != NULL);
    webr_session_t *sess = NULL;
    ASSERT_EQ_U64(webr_session_create(eng, &sess), WEBR_OK);
    webr_page_t *page = NULL;
    ASSERT_EQ_U64(webr_page_create(sess, &page), WEBR_OK);

    char url[128];
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/todomvc", g_srv.port);

    webr_nav_opts_t nopts;
    webr_nav_opts_init(&nopts);
    nopts.tier_policy = WEBR_TIER_FORCE_JS;
    ASSERT_EQ_U64(webr_page_navigate(page, url, &nopts), WEBR_OK);

    webr_snapshot_t *snap0 = NULL;
    ASSERT_EQ_U64(webr_page_snapshot(page, NULL, &snap0), WEBR_OK);
    uint64_t epoch0 = webr_snapshot_dom_epoch(snap0);
    ASSERT_TRUE(epoch0 > 0);
    webr_snapshot_destroy(snap0);

    /* Fill input (Mode B resets _valueTracker) */
    webr_buf_t  act_res = { NULL, 0 };
    const char *fill_js = "{\"op\":\"fill\",\"locator\":{\"selector\":\"#todo-input\"},\"value\":\"Gamma\"}";
    ASSERT_EQ_U64(webr_page_act_json(page, fill_js, strlen(fill_js), &act_res), WEBR_OK);
    webr_buf_free(&act_res);

    /* Click Add button */
    const char *add_js = "{\"op\":\"click\",\"locator\":{\"selector\":\"#add-btn\"}}";
    ASSERT_EQ_U64(webr_page_act_json(page, add_js, strlen(add_js), &act_res), WEBR_OK);
    webr_buf_free(&act_res);

    /* Request APIR Delta since epoch0 */
    webr_snapshot_opts_t dopts;
    webr_snapshot_opts_init(&dopts);
    dopts.since_epoch = epoch0;
    webr_buf_t delta_json = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, &dopts, &delta_json), WEBR_OK);
    ASSERT_TRUE(delta_json.data != NULL);
    ASSERT_TRUE(strstr(delta_json.data, "\"mode\":\"delta\"") != NULL);
    ASSERT_TRUE(strstr(delta_json.data, "\"added\"") != NULL);
    ASSERT_TRUE(strstr(delta_json.data, "Gamma") != NULL);
    webr_buf_free(&delta_json);

    /* Toggle checkbox for Gamma */
    webr_snapshot_t *snap1 = NULL;
    ASSERT_EQ_U64(webr_page_snapshot(page, NULL, &snap1), WEBR_OK);
    uint64_t epoch1 = webr_snapshot_dom_epoch(snap1);
    char     cb_ref[32] = { 0 };
    ASSERT_TRUE(extract_ref_for_role_name(snap1, WEBR_ROLE_CHECKBOX, "Toggle Gamma", cb_ref, sizeof(cb_ref)));
    webr_snapshot_destroy(snap1);

    char check_act[128];
    (void)snprintf(check_act, sizeof(check_act),
                   "{\"op\":\"check\",\"locator\":{\"ref\":\"%s\"}}", cb_ref);
    ASSERT_EQ_U64(webr_page_act_json(page, check_act, strlen(check_act), &act_res), WEBR_OK);
    webr_buf_free(&act_res);

    dopts.since_epoch = epoch1;
    ASSERT_EQ_U64(webr_page_snapshot_json(page, &dopts, &delta_json), WEBR_OK);
    ASSERT_TRUE(delta_json.data != NULL);
    ASSERT_TRUE(strstr(delta_json.data, "\"mode\":\"delta\"") != NULL);
    ASSERT_TRUE(strstr(delta_json.data, "\"updated\"") != NULL);
    ASSERT_TRUE(strstr(delta_json.data, "checked") != NULL);
    webr_buf_free(&delta_json);

    /* Delete Gamma via event delegation */
    webr_snapshot_t *snap2 = NULL;
    ASSERT_EQ_U64(webr_page_snapshot(page, NULL, &snap2), WEBR_OK);
    uint64_t epoch2 = webr_snapshot_dom_epoch(snap2);
    char     del_ref[32] = { 0 };
    ASSERT_TRUE(extract_ref_for_role_name(snap2, WEBR_ROLE_BUTTON, "Delete Gamma", del_ref, sizeof(del_ref)));
    webr_snapshot_destroy(snap2);

    char del_act[128];
    (void)snprintf(del_act, sizeof(del_act),
                   "{\"op\":\"click\",\"locator\":{\"ref\":\"%s\"}}", del_ref);
    ASSERT_EQ_U64(webr_page_act_json(page, del_act, strlen(del_act), &act_res), WEBR_OK);
    webr_buf_free(&act_res);

    dopts.since_epoch = epoch2;
    ASSERT_EQ_U64(webr_page_snapshot_json(page, &dopts, &delta_json), WEBR_OK);
    ASSERT_TRUE(delta_json.data != NULL);
    ASSERT_TRUE(strstr(delta_json.data, "\"mode\":\"delta\"") != NULL);
    ASSERT_TRUE(strstr(delta_json.data, "\"removed\"") != NULL);
    webr_buf_free(&delta_json);

    /* Full snapshot must no longer contain Gamma */
    webr_buf_t full_json = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &full_json), WEBR_OK);
    ASSERT_TRUE(strstr(full_json.data, "Gamma") == NULL);
    webr_buf_free(&full_json);

    webr_page_destroy(page);
    webr_session_destroy(sess);
    webr_engine_destroy(eng);
}

/* ==========================================================================
 * Test 3: Async fetch() + Promise + Action Settlement
 * ========================================================================== */

static void test_async_fetch_settlement(void) {
    webr_engine_t *eng = make_loopback_engine();
    ASSERT_TRUE(eng != NULL);
    webr_session_t *sess = NULL;
    ASSERT_EQ_U64(webr_session_create(eng, &sess), WEBR_OK);
    webr_page_t *page = NULL;
    ASSERT_EQ_U64(webr_page_create(sess, &page), WEBR_OK);

    char url[128];
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/fetch-spa", g_srv.port);

    webr_nav_opts_t nopts;
    webr_nav_opts_init(&nopts);
    nopts.tier_policy = WEBR_TIER_FORCE_JS;
    ASSERT_EQ_U64(webr_page_navigate(page, url, &nopts), WEBR_OK);

    /* Click button without any manual sleep — Mode B action settlement waits for fetch */
    webr_buf_t  act_res = { NULL, 0 };
    const char *click_j = "{\"op\":\"click\",\"locator\":{\"selector\":\"#load-btn\"}}";
    ASSERT_EQ_U64(webr_page_act_json(page, click_j, strlen(click_j), &act_res), WEBR_OK);
    webr_buf_free(&act_res);

    webr_buf_t json = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &json), WEBR_OK);
    ASSERT_TRUE(json.data != NULL);
    ASSERT_TRUE(strstr(json.data, "Loaded 3") != NULL);
    ASSERT_TRUE(strstr(json.data, "Widget") != NULL);
    ASSERT_TRUE(strstr(json.data, "Gadget") != NULL);
    ASSERT_TRUE(strstr(json.data, "Gizmo") != NULL);
    webr_buf_free(&json);

    webr_page_destroy(page);
    webr_session_destroy(sess);
    webr_engine_destroy(eng);
}

/* ==========================================================================
 * Test 4: Virtual Geometry, IntersectionObserver, getComputedStyle,
 *         localStorage & HttpOnly cookie isolation
 * ========================================================================== */

static void test_webapis_geometry_storage_cookies(void) {
    webr_engine_t *eng = make_loopback_engine();
    ASSERT_TRUE(eng != NULL);
    webr_session_t *sess = NULL;
    ASSERT_EQ_U64(webr_session_create(eng, &sess), WEBR_OK);
    webr_page_t *page = NULL;
    ASSERT_EQ_U64(webr_page_create(sess, &page), WEBR_OK);

    char url[128];
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/apis", g_srv.port);

    webr_nav_opts_t nopts;
    webr_nav_opts_init(&nopts);
    nopts.tier_policy = WEBR_TIER_FORCE_JS;
    ASSERT_EQ_U64(webr_page_navigate(page, url, &nopts), WEBR_OK);

    webr_buf_t  eval_res = { NULL, 0 };
    const char *probe_js = "window.__apiResults";
    ASSERT_EQ_U64(webr_page_eval_js(page, probe_js, strlen(probe_js), &eval_res), WEBR_OK);
    ASSERT_TRUE(eval_res.data != NULL);
    ASSERT_TRUE(strstr(eval_res.data, "\"hasRect\":true") != NULL);
    ASSERT_TRUE(strstr(eval_res.data, "\"display\":\"block\"") != NULL);
    ASSERT_TRUE(strstr(eval_res.data, "\"theme\":\"dark\"") != NULL);
    ASSERT_TRUE(strstr(eval_res.data, "\"ioCalled\":true") != NULL);
    ASSERT_TRUE(strstr(eval_res.data, "pub_pref=light") != NULL);
    ASSERT_TRUE(strstr(eval_res.data, "js_visible=yes") != NULL);
    /* HttpOnly cookie MUST be hidden from JS document.cookie */
    ASSERT_TRUE(strstr(eval_res.data, "sess_secret") == NULL);
    ASSERT_TRUE(strstr(eval_res.data, "topsecret") == NULL);
    webr_buf_free(&eval_res);

    webr_page_destroy(page);
    webr_session_destroy(sess);
    webr_engine_destroy(eng);
}

/* ==========================================================================
 * Test 5: W3C WebMCP Tool Discovery & Consequential Guard
 * ========================================================================== */

static void test_webmcp_tools_and_consequential_guard(void) {
    webr_engine_t *eng = make_loopback_engine();
    ASSERT_TRUE(eng != NULL);
    webr_session_t *sess = NULL;
    ASSERT_EQ_U64(webr_session_create(eng, &sess), WEBR_OK);
    webr_page_t *page = NULL;
    ASSERT_EQ_U64(webr_page_create(sess, &page), WEBR_OK);

    char url[128];
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/webmcp", g_srv.port);

    webr_nav_opts_t nopts;
    webr_nav_opts_init(&nopts);
    ASSERT_EQ_U64(webr_page_navigate(page, url, &nopts), WEBR_OK);

    webr_buf_t json = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &json), WEBR_OK);
    ASSERT_TRUE(json.data != NULL);
    ASSERT_TRUE(strstr(json.data, "get_balance") != NULL);
    ASSERT_TRUE(strstr(json.data, "place_order") != NULL);
    webr_buf_free(&json);

    /* Read-only tool executes without confirmation */
    webr_buf_t tool_res = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_call_tool(page, "get_balance", "{}", 2u, false, &tool_res), WEBR_OK);
    ASSERT_TRUE(tool_res.data != NULL);
    ASSERT_TRUE(strstr(tool_res.data, "420") != NULL);
    webr_buf_free(&tool_res);

    /* Consequential tool MUST return WEBR_STATUS_CONFIRMATION_REQ when allow_consequential=false */
    const char   *order_args = "{\"item\":\"Keyboard\"}";
    webr_status_t st         = webr_page_call_tool(page, "place_order", order_args,
                                                   strlen(order_args), false, &tool_res);
    ASSERT_EQ_U64(st, WEBR_STATUS_CONFIRMATION_REQ);
    webr_buf_free(&tool_res);

    /* Consequential tool succeeds when allow_consequential=true */
    ASSERT_EQ_U64(webr_page_call_tool(page, "place_order", order_args,
                                      strlen(order_args), true, &tool_res), WEBR_OK);
    ASSERT_TRUE(tool_res.data != NULL);
    ASSERT_TRUE(strstr(tool_res.data, "Keyboard") != NULL);
    ASSERT_TRUE(strstr(tool_res.data, "99") != NULL);
    webr_buf_free(&tool_res);

    webr_page_destroy(page);
    webr_session_destroy(sess);
    webr_engine_destroy(eng);
}

/* ==========================================================================
 * Test 6: SSR Reads Tier 0 + On-Action Hot Promotion to Tier 1
 * ========================================================================== */

static void test_ssr_tier0_hot_promotion_on_action(void) {
    webr_engine_t *eng = make_loopback_engine();
    ASSERT_TRUE(eng != NULL);
    webr_session_t *sess = NULL;
    ASSERT_EQ_U64(webr_session_create(eng, &sess), WEBR_OK);
    webr_page_t *page = NULL;
    ASSERT_EQ_U64(webr_page_create(sess, &page), WEBR_OK);

    char url[128];
    (void)snprintf(url, sizeof(url), "http://127.0.0.1:%u/ssr-hot", g_srv.port);

    webr_nav_opts_t nopts;
    webr_nav_opts_init(&nopts);
    ASSERT_EQ_U64(webr_page_navigate(page, url, &nopts), WEBR_OK);

    /* Initial load must stay in Tier 0 */
    webr_buf_t json = { NULL, 0 };
    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &json), WEBR_OK);
    ASSERT_TRUE(json.data != NULL);
    ASSERT_TRUE(strstr(json.data, "\"tier\":0") != NULL);
    ASSERT_TRUE(strstr(json.data, "Likes: 0") != NULL);
    webr_buf_free(&json);

    /* Clicking button with inline onclick hot-promotes to Tier 1 */
    webr_buf_t  act_res = { NULL, 0 };
    const char *click_j = "{\"op\":\"click\",\"locator\":{\"selector\":\"#like-btn\"}}";
    ASSERT_EQ_U64(webr_page_act_json(page, click_j, strlen(click_j), &act_res), WEBR_OK);
    webr_buf_free(&act_res);

    ASSERT_EQ_U64(webr_page_snapshot_json(page, NULL, &json), WEBR_OK);
    ASSERT_TRUE(json.data != NULL);
    ASSERT_TRUE(strstr(json.data, "\"tier\":1") != NULL);
    ASSERT_TRUE(strstr(json.data, "Likes: 1") != NULL);
    webr_buf_free(&json);

    webr_page_destroy(page);
    webr_session_destroy(sess);
    webr_engine_destroy(eng);
}

/* ==========================================================================
 * Test 7: 1,000-Iteration Cross-Page Load + JS Eval + Dual-Track Snapshot Soak
 * ========================================================================== */

static void test_soak_1000_iterations_no_leaks(void) {
    webr_engine_t *eng = make_loopback_engine();
    ASSERT_TRUE(eng != NULL);
    webr_session_t *sess = NULL;
    ASSERT_EQ_U64(webr_session_create(eng, &sess), WEBR_OK);
    webr_page_t *page = NULL;
    ASSERT_EQ_U64(webr_page_create(sess, &page), WEBR_OK);

    static const char k_html[] =
        "<!doctype html><html><body><div id=\"c\">0</div>"
        "<button id=\"b\" type=\"button\">Go</button></body></html>";

    for (int i = 0; i < 1000; i++) {
        char base[64];
        (void)snprintf(base, sizeof(base), "http://example.invalid/iter/%d", i);
        ASSERT_EQ_U64(webr_page_load_html(page, k_html, sizeof(k_html) - 1u, base), WEBR_OK);

        char js[96];
        (void)snprintf(js, sizeof(js),
                       "document.getElementById('c').textContent = 'n=%d'; %d + 1;", i, i);
        webr_buf_t eres = { NULL, 0 };
        ASSERT_EQ_U64(webr_page_eval_js(page, js, strlen(js), &eres), WEBR_OK);
        webr_buf_free(&eres);

        webr_snapshot_t *snap = NULL;
        ASSERT_EQ_U64(webr_page_snapshot(page, NULL, &snap), WEBR_OK);
        ASSERT_TRUE(webr_snapshot_node_count(snap) > 0);
        webr_buf_t sjson = { NULL, 0 };
        ASSERT_EQ_U64(webr_snapshot_to_json(snap, &sjson), WEBR_OK);
        webr_buf_free(&sjson);
        webr_snapshot_destroy(snap);
    }

    webr_page_destroy(page);
    webr_session_destroy(sess);
    webr_engine_destroy(eng);
}

int main(void) {
    if (!server_start(&g_srv)) {
        fprintf(stderr, "FATAL: failed to start loopback HTTP test server\n");
        return 1;
    }

    RUN_TEST(test_spa_shell_auto_promotion);
    RUN_TEST(test_todomvc_spa_and_delta);
    RUN_TEST(test_async_fetch_settlement);
    RUN_TEST(test_webapis_geometry_storage_cookies);
    RUN_TEST(test_webmcp_tools_and_consequential_guard);
    RUN_TEST(test_ssr_tier0_hot_promotion_on_action);
    RUN_TEST(test_soak_1000_iterations_no_leaks);

    server_stop(&g_srv);

    printf("\nClass B acceptance summary: %d/%d passed\n",
           g_tests_run - g_tests_failed, g_tests_run);
    return (g_tests_failed == 0) ? 0 : 1;
}
