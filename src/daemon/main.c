#include "daemon/webrd_server.h"
#include "webr/webr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage: webrd [OPTION]...\n"
            "  --version                  Print WebR version and ABI information\n"
            "  --self-test                Run built-in M1 HTML/CSS/APIR/Action/JS self-test\n"
            "  --socket <path>            Bind Unix Domain Socket (chmod 0600)\n"
            "                             Default: $XDG_RUNTIME_DIR/webrd.sock or /tmp/webrd.sock\n"
            "  --listen <host:port>       Bind TCP listener (loopback only unless --unsafe-bind-all)\n"
            "  --unsafe-bind-all          Allow binding wildcard addresses (0.0.0.0 / ::)\n"
            "  --token <token>            Require Authorization: Bearer <token>\n"
            "  --token-env [VAR]          Read Bearer token from env var (default: WEBRD_TOKEN)\n"
            "  --isolation <mode>         Isolation mode: thread | external | process (default: thread)\n"
            "  --block-private-ips=0|1    Block private/loopback IPs for SSRF defense (default: 1)\n"
            "  --help                     Display this help message\n");
}

static bool parse_host_port(const char *arg, char *out_host, size_t host_cap, uint16_t *out_port) {
    if (!arg || !*arg) {
        return false;
    }
    const char *colon = NULL;
    if (arg[0] == '[') {
        const char *rb = strchr(arg, ']');
        if (!rb || rb[1] != ':') {
            return false;
        }
        size_t hlen = (size_t)(rb - arg - 1);
        if (hlen == 0 || hlen >= host_cap) {
            return false;
        }
        memcpy(out_host, arg + 1, hlen);
        out_host[hlen] = '\0';
        colon = rb + 1;
    } else {
        colon = strrchr(arg, ':');
        if (!colon || colon == arg) {
            return false;
        }
        size_t hlen = (size_t)(colon - arg);
        if (hlen >= host_cap) {
            return false;
        }
        memcpy(out_host, arg, hlen);
        out_host[hlen] = '\0';
    }

    char *endp = NULL;
    unsigned long port = strtoul(colon + 1, &endp, 10);
    if (!endp || *endp != '\0' || port == 0 || port > 65535ul) {
        return false;
    }
    *out_port = (uint16_t)port;
    return true;
}

static int run_self_test(void) {
    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);

    webr_engine_t   *engine   = NULL;
    webr_session_t  *session  = NULL;
    webr_page_t     *page     = NULL;
    webr_snapshot_t *snap     = NULL;
    webr_buf_t       js_out   = { NULL, 0 };
    webr_buf_t       apir_a   = { NULL, 0 };
    webr_buf_t       apir_b   = { NULL, 0 };
    webr_buf_t       act_out  = { NULL, 0 };
    webr_buf_t       apir_c   = { NULL, 0 };
    int              rc       = 1;

    if (webr_engine_create(&cfg, &engine) != WEBR_OK) {
        fprintf(stderr, "self-test FAIL: webr_engine_create\n");
        goto cleanup;
    }
    if (webr_session_create(engine, &session) != WEBR_OK) {
        fprintf(stderr, "self-test FAIL: webr_session_create\n");
        goto cleanup;
    }
    if (webr_page_create(session, &page) != WEBR_OK) {
        fprintf(stderr, "self-test FAIL: webr_page_create\n");
        goto cleanup;
    }

    static const char sample_html[] =
        "<!DOCTYPE html>"
        "<html lang=\"zh-CN\">"
        "<head>"
        "<meta charset=\"utf-8\">"
        "<title>WebR 自检页面</title>"
        "<style>.hidden { display: none; }</style>"
        "</head>"
        "<body>"
        "<nav aria-label=\"主导航\"><a href=\"/docs\">文档</a></nav>"
        "<main>"
        "<h1>WebR 引擎自检</h1>"
        "<p>Hello WebR / 你好世界</p>"
        "<form action=\"/search\">"
        "<input type=\"search\" name=\"q\" placeholder=\"搜索\" value=\"agent\">"
        "<button type=\"submit\">提交</button>"
        "</form>"
        "<div hidden>should not appear</div>"
        "<div class=\"hidden\">css hidden should not appear</div>"
        "</main>"
        "</body>"
        "</html>";

    if (webr_page_load_html(page, sample_html, sizeof(sample_html) - 1u,
                            "https://webr.local/selftest") != WEBR_OK) {
        const webr_error_info_t *err = webr_session_last_error(session);
        fprintf(stderr, "self-test FAIL: load_html: %s\n", err ? err->message : "unknown");
        goto cleanup;
    }

    /* Track A: zero-copy snapshot + JSON conversion */
    webr_snapshot_opts_t snap_opts;
    webr_snapshot_opts_init(&snap_opts);
    if (webr_page_snapshot(page, &snap_opts, &snap) != WEBR_OK) {
        fprintf(stderr, "self-test FAIL: webr_page_snapshot\n");
        goto cleanup;
    }

    size_t   count  = webr_snapshot_node_count(snap);
    uint64_t epoch0 = webr_snapshot_dom_epoch(snap);
    if (count < 4u || epoch0 == 0) {
        fprintf(stderr, "self-test FAIL: unexpected snapshot count=%zu epoch=%llu\n",
                count, (unsigned long long)epoch0);
        goto cleanup;
    }
    for (size_t i = 0; i < count; i++) {
        webr_agent_node_view_t view;
        if (!webr_snapshot_get_node(snap, i, &view)) {
            fprintf(stderr, "self-test FAIL: webr_snapshot_get_node(%zu)\n", i);
            goto cleanup;
        }
    }

    if (webr_snapshot_to_json(snap, &apir_a) != WEBR_OK || !apir_a.data || apir_a.len == 0) {
        fprintf(stderr, "self-test FAIL: webr_snapshot_to_json\n");
        goto cleanup;
    }

    /* Track B: one-shot JSON snapshot */
    if (webr_page_snapshot_json(page, &snap_opts, &apir_b) != WEBR_OK || !apir_b.data || apir_b.len == 0) {
        fprintf(stderr, "self-test FAIL: webr_page_snapshot_json\n");
        goto cleanup;
    }

    if (apir_a.len != apir_b.len || memcmp(apir_a.data, apir_b.data, apir_a.len) != 0) {
        fprintf(stderr, "self-test FAIL: Track A and Track B JSON outputs diverged\n");
        goto cleanup;
    }
    if (strstr(apir_a.data, "WebR 引擎自检") == NULL ||
        strstr(apir_a.data, "should not appear") != NULL ||
        strstr(apir_a.data, "css hidden should not appear") != NULL) {
        fprintf(stderr, "self-test FAIL: APIR content assertion failed\n");
        goto cleanup;
    }

    /* Mode A renderless action: fill search box via semantic locator */
    static const char fill_act[] =
        "{\"op\":\"fill\",\"locator\":{\"role\":\"searchbox\",\"name\":\"搜索\"},\"value\":\"webr-m1\"}";
    if (webr_page_act_json(page, fill_act, sizeof(fill_act) - 1u, &act_out) != WEBR_OK) {
        const webr_error_info_t *err = webr_session_last_error(session);
        fprintf(stderr, "self-test FAIL: webr_page_act_json: %s\n", err ? err->message : "unknown");
        goto cleanup;
    }
    if (!act_out.data || strstr(act_out.data, "\"ok\":true") == NULL) {
        fprintf(stderr, "self-test FAIL: unexpected act_json output: %s\n",
                act_out.data ? act_out.data : "(null)");
        goto cleanup;
    }
    if (webr_page_snapshot_json(page, &snap_opts, &apir_c) != WEBR_OK ||
        !apir_c.data || strstr(apir_c.data, "webr-m1") == NULL) {
        fprintf(stderr, "self-test FAIL: post-action snapshot did not reflect dirty value\n");
        goto cleanup;
    }

    /* Evaluate JS via QuickJS-NG */
    static const char js_expr[] = "1 + 2";
    if (webr_page_eval_js(page, js_expr, sizeof(js_expr) - 1u, &js_out) != WEBR_OK) {
        const webr_error_info_t *err = webr_session_last_error(session);
        fprintf(stderr, "self-test FAIL: eval_js: %s\n", err ? err->message : "unknown");
        goto cleanup;
    }
    if (!js_out.data || strcmp(js_out.data, "3") != 0) {
        fprintf(stderr, "self-test FAIL: expected JS result '3', got '%s'\n",
                js_out.data ? js_out.data : "(null)");
        goto cleanup;
    }

    printf("webrd self-test PASS: version=%s nodes=%zu js(1+2)=%s apir_bytes=%zu\n",
           webr_version_string(), count, js_out.data, apir_a.len);
    rc = 0;

cleanup:
    webr_buf_free(&apir_c);
    webr_buf_free(&act_out);
    webr_buf_free(&apir_b);
    webr_buf_free(&apir_a);
    webr_buf_free(&js_out);
    webr_snapshot_destroy(snap);
    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);
    return rc;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(stdout);
        return 0;
    }

    webrd_config_t cfg;
    webrd_config_init(&cfg);

    char default_sock[256];
    char host_buf[128];
    bool use_tcp = false;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--version") == 0 || strcmp(arg, "-v") == 0) {
            printf("webrd %s (ABI 0x%08x)\n", webr_version_string(), WEBR_ABI_VERSION);
            return 0;
        }
        if (strcmp(arg, "--self-test") == 0) {
            return run_self_test();
        }
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage(stdout);
            return 0;
        }
        if (strcmp(arg, "--socket") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "webrd: --socket requires a path argument\n");
                return 1;
            }
            cfg.socket_path = argv[++i];
            use_tcp         = false;
            continue;
        }
        if (strncmp(arg, "--socket=", 9) == 0) {
            cfg.socket_path = arg + 9;
            use_tcp         = false;
            continue;
        }
        if (strcmp(arg, "--listen") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "webrd: --listen requires host:port\n");
                return 1;
            }
            if (!parse_host_port(argv[++i], host_buf, sizeof(host_buf), &cfg.listen_port)) {
                fprintf(stderr, "webrd: invalid --listen value '%s' (expected host:port)\n", argv[i]);
                return 1;
            }
            cfg.listen_host = host_buf;
            use_tcp         = true;
            continue;
        }
        if (strncmp(arg, "--listen=", 9) == 0) {
            if (!parse_host_port(arg + 9, host_buf, sizeof(host_buf), &cfg.listen_port)) {
                fprintf(stderr, "webrd: invalid --listen value '%s' (expected host:port)\n", arg + 9);
                return 1;
            }
            cfg.listen_host = host_buf;
            use_tcp         = true;
            continue;
        }
        if (strcmp(arg, "--unsafe-bind-all") == 0) {
            cfg.unsafe_bind_all = true;
            continue;
        }
        if (strcmp(arg, "--token") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "webrd: --token requires a value\n");
                return 1;
            }
            cfg.bearer_token = argv[++i];
            continue;
        }
        if (strncmp(arg, "--token=", 8) == 0) {
            cfg.bearer_token = arg + 8;
            continue;
        }
        if (strcmp(arg, "--token-env") == 0) {
            const char *env_name = "WEBRD_TOKEN";
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                env_name = argv[++i];
            }
            const char *val = getenv(env_name);
            if (!val || val[0] == '\0') {
                fprintf(stderr, "webrd: env var '%s' is not set or empty\n", env_name);
                return 1;
            }
            cfg.bearer_token = val;
            continue;
        }
        if (strncmp(arg, "--token-env=", 12) == 0) {
            const char *env_name = arg + 12;
            const char *val      = getenv(env_name);
            if (!val || val[0] == '\0') {
                fprintf(stderr, "webrd: env var '%s' is not set or empty\n", env_name);
                return 1;
            }
            cfg.bearer_token = val;
            continue;
        }
        if (strcmp(arg, "--isolation") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "webrd: --isolation requires thread|external|process\n");
                return 1;
            }
            const char *mode = argv[++i];
            if (strcmp(mode, "thread") == 0) {
                cfg.isolation = WEBRD_ISOLATION_THREAD;
            } else if (strcmp(mode, "external") == 0) {
                cfg.isolation = WEBRD_ISOLATION_EXTERNAL;
            } else if (strcmp(mode, "process") == 0) {
                cfg.isolation = WEBRD_ISOLATION_PROCESS;
            } else {
                fprintf(stderr, "webrd: invalid --isolation '%s'\n", mode);
                return 1;
            }
            continue;
        }
        if (strncmp(arg, "--isolation=", 12) == 0) {
            const char *mode = arg + 12;
            if (strcmp(mode, "thread") == 0) {
                cfg.isolation = WEBRD_ISOLATION_THREAD;
            } else if (strcmp(mode, "external") == 0) {
                cfg.isolation = WEBRD_ISOLATION_EXTERNAL;
            } else if (strcmp(mode, "process") == 0) {
                cfg.isolation = WEBRD_ISOLATION_PROCESS;
            } else {
                fprintf(stderr, "webrd: invalid --isolation '%s'\n", mode);
                return 1;
            }
            continue;
        }
        if (strcmp(arg, "--block-private-ips=0") == 0) {
            cfg.block_private_ips = false;
            continue;
        }
        if (strcmp(arg, "--block-private-ips=1") == 0) {
            cfg.block_private_ips = true;
            continue;
        }

        fprintf(stderr, "webrd: unknown option '%s'\n", arg);
        print_usage(stderr);
        return 1;
    }

    if (!cfg.bearer_token) {
        const char *env_tok = getenv("WEBRD_TOKEN");
        if (env_tok && env_tok[0] != '\0') {
            cfg.bearer_token = env_tok;
        }
    }

    if (!use_tcp && !cfg.socket_path) {
#if defined(_WIN32)
        snprintf(host_buf, sizeof(host_buf), "127.0.0.1");
        cfg.listen_host = host_buf;
        cfg.listen_port = 9223;
        use_tcp         = true;
#else
        const char *xdg = getenv("XDG_RUNTIME_DIR");
        if (xdg && xdg[0] != '\0') {
            snprintf(default_sock, sizeof(default_sock), "%s/webrd.sock", xdg);
        } else {
            snprintf(default_sock, sizeof(default_sock), "/tmp/webrd.sock");
        }
        cfg.socket_path = default_sock;
#endif
    }

    if (use_tcp) {
        cfg.socket_path = NULL;
    } else {
        cfg.listen_host = NULL;
        cfg.listen_port = 0;
    }

    return webrd_server_run(&cfg);
}
