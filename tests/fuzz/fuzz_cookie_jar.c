#include "base/webr_base.h"
#include "net/webr_net.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void fuzz_free_buf(webr_buf_t *b) {
    if (!b) {
        return;
    }
    free(b->data);
    b->data = NULL;
    b->len  = 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!data && size > 0) {
        return 0;
    }
    if (size > 65536u) {
        return 0;
    }

    webr_budget_t budget;
    webr_budget_init(&budget, 4u * 1024u * 1024u);

    webr_cookie_jar_t *jar = webr_cookie_jar_create(&budget);
    if (!jar) {
        return 0;
    }

    static const char *const k_urls[] = {
        "https://app.example.com/v1/items",
        "http://app.example.com/v1/items",
        "https://sub.github.io/path/to/page"
    };

    const char *raw = data ? (const char *)data : "";

    /* Direct full-buffer Set-Cookie ingestion (HTTP and JS paths) */
    for (size_t i = 0; i < sizeof(k_urls) / sizeof(k_urls[0]); i++) {
        (void)webr_cookie_jar_set(jar, k_urls[i], raw, size, false);
        (void)webr_cookie_jar_set(jar, k_urls[i], raw, size, true);
    }

    /* Multi-line Set-Cookie batching (splits on '\n', up to 16 headers) */
    size_t pos   = 0;
    size_t lines = 0;
    while (pos < size && lines < 16u) {
        size_t start = pos;
        while (pos < size && raw[pos] != '\n') {
            pos++;
        }
        size_t llen = pos - start;
        if (llen > 0 && raw[start + llen - 1u] == '\r') {
            llen--;
        }
        const char *u = k_urls[lines % (sizeof(k_urls) / sizeof(k_urls[0]))];
        (void)webr_cookie_jar_set(jar, u, raw + start, llen, (lines & 1u) != 0u);
        if (pos < size && raw[pos] == '\n') {
            pos++;
        }
        lines++;
    }

    /* Build Cookie headers across JS/HTTP, same-site/cross-site, nav/subresource */
    webr_sbuf_t hdr;
    webr_sbuf_init(&hdr, NULL);
    for (size_t i = 0; i < sizeof(k_urls) / sizeof(k_urls[0]); i++) {
        (void)webr_cookie_jar_build_header(jar, k_urls[i], false, true, true, &hdr);
        (void)webr_cookie_jar_build_header(jar, k_urls[i], true, true, true, &hdr);
        (void)webr_cookie_jar_build_header(jar, k_urls[i], false, false, true, &hdr);
        (void)webr_cookie_jar_build_header(jar, k_urls[i], false, false, false, &hdr);
    }
    webr_sbuf_free(&hdr);

    /* Exercise JSON export (redacted + full) and arbitrary JSON import */
    webr_buf_t exported = { NULL, 0 };
    if (webr_cookie_jar_export_json(jar, false, &exported) == WEBR_OK) {
        fuzz_free_buf(&exported);
    }
    if (webr_cookie_jar_export_json(jar, true, &exported) == WEBR_OK) {
        webr_cookie_jar_t *jar2 = webr_cookie_jar_create(&budget);
        if (jar2) {
            (void)webr_cookie_jar_import_json(jar2, exported.data, exported.len);
            (void)webr_cookie_jar_import_json(jar2, raw, size);
            webr_cookie_jar_destroy(jar2);
        }
        fuzz_free_buf(&exported);
    }

    webr_cookie_jar_destroy(jar);
    if (budget.used_bytes != 0u) {
        fprintf(stderr, "FATAL: cookie jar budget leak: %zu bytes remaining\n", budget.used_bytes);
        abort();
    }
    return 0;
}

#ifdef WEBR_FUZZ_STANDALONE

static uint32_t fuzz_xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void run_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return;
    }
    long sz = ftell(fp);
    if (sz < 0 || sz > 65536L) {
        fclose(fp);
        return;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (buf) {
        size_t n = fread(buf, 1u, (size_t)sz, fp);
        LLVMFuzzerTestOneInput(buf, n);
        free(buf);
    }
    fclose(fp);
}

int main(int argc, char **argv) {
    static const char *const k_seeds[] = {
        "",
        "a=b",
        "sid=abc123; Path=/; HttpOnly; Secure; SameSite=Strict",
        "pref=dark; Domain=example.com; Path=/v1; Max-Age=3600; SameSite=Lax",
        "cross=1; SameSite=None; Secure; Path=/",
        "cross_bad=1; SameSite=None; Path=/",
        "__Host-id=tok; Secure; Path=/",
        "__Host-bad=tok; Secure; Domain=app.example.com; Path=/",
        "__Secure-x=1; Secure; Domain=.example.com; Path=/v1",
        "super=1; Domain=co.uk; Path=/",
        "super2=1; Domain=github.io; Path=/",
        "super3=1; Domain=.com; Path=/",
        "e1=v1; Expires=Wed, 21 Oct 2037 07:28:00 GMT; Path=/",
        "e2=v2; Expires=Sunday, 06-Nov-37 08:49:37 GMT; Path=/",
        "e3=v3; Expires=Sun Nov  6 08:49:37 2037; Path=/",
        "expired=1; Expires=Thu, 01 Jan 1970 00:00:00 GMT; Max-Age=-99999999999999999999",
        "huge_ma=1; Max-Age=99999999999999999999999999999999; Path=/",
        "bad_date=1; Expires=NotADate 99 ZZZ 99999 99:99:99 GMT",
        "=emptyname; Path=/; Domain=",
        "nonamevalueonly; ; ; ; ;",
        "a=1; Path=/\nb=2; Domain=example.com; Path=/v1\na=updated; Max-Age=0; Path=/\n__Host-c=3; Secure; Path=/",
        "{\"cookies\":[{\"name\":\"k\",\"value\":\"v\",\"domain\":\"app.example.com\",\"path\":\"/\",\"secure\":true,\"http_only\":true}]}",
        "{\"cookies\":[{\"name\":123,\"value\":null,\"domain\":\"\",\"max_age\":-1}]}",
    };

    size_t ran = 0;
    for (size_t i = 0; i < sizeof(k_seeds) / sizeof(k_seeds[0]); i++) {
        LLVMFuzzerTestOneInput((const uint8_t *)k_seeds[i], strlen(k_seeds[i]));
        ran++;
    }

    /* Oversized >4096-byte cookie rejection stress seed */
    {
        char big[4300];
        big[0] = 'k';
        big[1] = '=';
        memset(big + 2, 'A', sizeof(big) - 20u);
        memcpy(big + sizeof(big) - 18u, "; Path=/; Secure", 16u);
        LLVMFuzzerTestOneInput((const uint8_t *)big, sizeof(big) - 2u);
        ran++;
    }

    /* Embedded NUL and control characters */
    {
        static const uint8_t k_ctrl[] = {
            'k', '=', 'v', '\0', '1', ';', ' ', 'P', 'a', 't', 'h', '=', '/', '\x01', '\x7F', 0xFF
        };
        LLVMFuzzerTestOneInput(k_ctrl, sizeof(k_ctrl));
        ran++;
    }

    /* Deterministic byte mutations */
    uint32_t rng = 0xCAFEBABEu;
    uint8_t  mut[512];
    for (size_t iter = 0; iter < 150u; iter++) {
        size_t idx = (size_t)(fuzz_xorshift32(&rng) % (sizeof(k_seeds) / sizeof(k_seeds[0])));
        size_t len = strlen(k_seeds[idx]);
        if (len > sizeof(mut)) {
            len = sizeof(mut);
        }
        if (len > 0) {
            memcpy(mut, k_seeds[idx], len);
            size_t flips = 1u + (size_t)(fuzz_xorshift32(&rng) % 6u);
            for (size_t f = 0; f < flips; f++) {
                size_t p = (size_t)(fuzz_xorshift32(&rng) % len);
                mut[p] ^= (uint8_t)(fuzz_xorshift32(&rng) & 0xFFu);
            }
            if ((fuzz_xorshift32(&rng) & 3u) == 0u && len > 1u) {
                len = (size_t)(fuzz_xorshift32(&rng) % len);
            }
        }
        LLVMFuzzerTestOneInput(mut, len);
        ran++;
    }

    for (int i = 1; i < argc; i++) {
        run_file(argv[i]);
        ran++;
    }

    printf("[PASS] fuzz_cookie_jar standalone: %zu inputs executed cleanly\n", ran);
    return 0;
}

#endif /* WEBR_FUZZ_STANDALONE */
