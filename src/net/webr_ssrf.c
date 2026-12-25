#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "net/webr_net.h"
#include "base/webr_platform.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lexbor/url/url.h>

/* ==========================================================================
 * Helpers
 * ========================================================================== */

static lxb_status_t sbuf_lxb_cb(const lxb_char_t *data, size_t len, void *ctx) {
    webr_sbuf_t *sb = (webr_sbuf_t *)ctx;
    if (len == 0) {
        return LXB_STATUS_OK;
    }
    return webr_sbuf_append(sb, data, len) ? LXB_STATUS_OK : LXB_STATUS_ERROR_MEMORY_ALLOCATION;
}

static char *dup_cstr_range(const char *src, size_t len) {
    char *out = (char *)malloc(len + 1u);
    if (!out) {
        return NULL;
    }
    if (len > 0) {
        memcpy(out, src, len);
    }
    out[len] = '\0';
    return out;
}

static void lowercase_ascii(char *s) {
    if (!s) {
        return;
    }
    for (; *s; s++) {
        if (*s >= 'A' && *s <= 'Z') {
            *s = (char)(*s + ('a' - 'A'));
        }
    }
}

static uint16_t default_port_for_scheme(const char *scheme) {
    if (strcmp(scheme, "http") == 0 || strcmp(scheme, "ws") == 0) {
        return 80u;
    }
    if (strcmp(scheme, "https") == 0 || strcmp(scheme, "wss") == 0) {
        return 443u;
    }
    if (strcmp(scheme, "ftp") == 0) {
        return 21u;
    }
    return 0u;
}

static bool has_origin_scheme(const char *scheme) {
    return strcmp(scheme, "http") == 0 ||
           strcmp(scheme, "https") == 0 ||
           strcmp(scheme, "ws") == 0 ||
           strcmp(scheme, "wss") == 0 ||
           strcmp(scheme, "ftp") == 0;
}

/* ==========================================================================
 * 1. URL Parsing & Origin Utilities (Lexbor-backed)
 * ========================================================================== */

bool webr_url_parse(const char *url, const char *base_url, webr_parsed_url_t *out) {
    if (!url || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    lxb_url_parser_t parser;
    memset(&parser, 0, sizeof(parser));
    if (lxb_url_parser_init(&parser, NULL) != LXB_STATUS_OK) {
        return false;
    }

    bool         ok       = false;
    lxb_url_t   *lxb_base = NULL;
    lxb_url_t   *lxb_u    = NULL;
    webr_sbuf_t  tmp;
    webr_sbuf_init(&tmp, NULL);

    if (base_url && base_url[0] != '\0') {
        lxb_base = lxb_url_parse(&parser, NULL,
                                 (const lxb_char_t *)base_url, strlen(base_url));
        if (!lxb_base) {
            goto cleanup;
        }
        lxb_url_parser_clean(&parser);
    }

    lxb_u = lxb_url_parse(&parser, lxb_base, (const lxb_char_t *)url, strlen(url));
    if (!lxb_u) {
        goto cleanup;
    }

    /* Scheme (lowercase) */
    const lexbor_str_t *scheme = lxb_url_scheme(lxb_u);
    if (!scheme || !scheme->data || scheme->length == 0 ||
        scheme->length >= sizeof(out->scheme)) {
        goto cleanup;
    }
    memcpy(out->scheme, scheme->data, scheme->length);
    out->scheme[scheme->length] = '\0';
    lowercase_ascii(out->scheme);

    /* Host (lowercase ASCII / punycode, without surrounding brackets for IPv6) */
    const lxb_url_host_t *host = lxb_url_host(lxb_u);
    webr_sbuf_clear(&tmp);
    if (host && host->type == LXB_URL_HOST_TYPE_IPV6) {
        if (lxb_url_serialize_host_ipv6(host->u.ipv6, sbuf_lxb_cb, &tmp) != LXB_STATUS_OK) {
            goto cleanup;
        }
    } else if (host && host->type != LXB_URL_HOST_TYPE_EMPTY &&
               host->type != LXB_URL_HOST_TYPE__UNDEF) {
        if (lxb_url_serialize_host(host, sbuf_lxb_cb, &tmp) != LXB_STATUS_OK) {
            goto cleanup;
        }
    }
    if (tmp.len >= sizeof(out->host)) {
        goto cleanup;
    }
    if (tmp.len > 0) {
        memcpy(out->host, tmp.data, tmp.len);
        out->host[tmp.len] = '\0';
        lowercase_ascii(out->host);
    }

    /* Port */
    if (lxb_url_has_port(lxb_u)) {
        out->port              = lxb_url_port(lxb_u);
        out->has_explicit_port = true;
    } else {
        out->port              = default_port_for_scheme(out->scheme);
        out->has_explicit_port = false;
    }

    /* Path (always starts with '/') */
    webr_sbuf_clear(&tmp);
    if (lxb_url_serialize_path(lxb_url_path(lxb_u), sbuf_lxb_cb, &tmp) != LXB_STATUS_OK) {
        goto cleanup;
    }
    if (tmp.len == 0) {
        out->path = dup_cstr_range("/", 1u);
    } else if (tmp.data[0] != '/') {
        out->path = (char *)malloc(tmp.len + 2u);
        if (out->path) {
            out->path[0] = '/';
            memcpy(out->path + 1u, tmp.data, tmp.len);
            out->path[tmp.len + 1u] = '\0';
        }
    } else {
        out->path = dup_cstr_range(tmp.data, tmp.len);
    }
    if (!out->path) {
        goto cleanup;
    }

    /* Query (without '?'; NULL if absent) */
    const lexbor_str_t *query = lxb_url_query(lxb_u);
    if (query && query->data != NULL) {
        out->query = dup_cstr_range((const char *)query->data, query->length);
        if (!out->query) {
            goto cleanup;
        }
    }

    /* Fragment (without '#'; NULL if absent; read directly to avoid Lexbor serialize_fragment bug) */
    const lexbor_str_t *frag = lxb_url_fragment(lxb_u);
    if (frag && frag->data != NULL) {
        out->fragment = dup_cstr_range((const char *)frag->data, frag->length);
        if (!out->fragment) {
            goto cleanup;
        }
    }

    /* Canonical href */
    webr_sbuf_clear(&tmp);
    if (lxb_url_serialize(lxb_u, sbuf_lxb_cb, &tmp, false) != LXB_STATUS_OK) {
        goto cleanup;
    }
    out->href = dup_cstr_range(tmp.data ? tmp.data : "", tmp.len);
    if (!out->href) {
        goto cleanup;
    }

    ok = true;

cleanup:
    webr_sbuf_free(&tmp);
    lxb_url_parser_memory_destroy(&parser);
    lxb_url_parser_destroy(&parser, false);
    if (!ok) {
        webr_url_free(out);
    }
    return ok;
}

void webr_url_free(webr_parsed_url_t *u) {
    if (!u) {
        return;
    }
    free(u->path);
    free(u->query);
    free(u->fragment);
    free(u->href);
    memset(u, 0, sizeof(*u));
}

bool webr_url_extract_origin(const char *url, webr_sbuf_t *out_origin) {
    if (!url || !out_origin) {
        return false;
    }
    webr_parsed_url_t parsed;
    if (!webr_url_parse(url, NULL, &parsed)) {
        return false;
    }
    bool ok = false;
    if (has_origin_scheme(parsed.scheme) && parsed.host[0] != '\0') {
        uint16_t def_port = default_port_for_scheme(parsed.scheme);
        bool     is_ipv6  = (strchr(parsed.host, ':') != NULL);
        webr_sbuf_clear(out_origin);
        if (parsed.port != 0 && parsed.port != def_port) {
            if (is_ipv6) {
                ok = webr_sbuf_appendf(out_origin, "%s://[%s]:%u",
                                       parsed.scheme, parsed.host, (unsigned)parsed.port);
            } else {
                ok = webr_sbuf_appendf(out_origin, "%s://%s:%u",
                                       parsed.scheme, parsed.host, (unsigned)parsed.port);
            }
        } else {
            if (is_ipv6) {
                ok = webr_sbuf_appendf(out_origin, "%s://[%s]", parsed.scheme, parsed.host);
            } else {
                ok = webr_sbuf_appendf(out_origin, "%s://%s", parsed.scheme, parsed.host);
            }
        }
    }
    webr_url_free(&parsed);
    return ok;
}

bool webr_url_same_origin(const char *url_a, const char *url_b) {
    if (!url_a || !url_b) {
        return false;
    }
    webr_parsed_url_t a;
    webr_parsed_url_t b;
    if (!webr_url_parse(url_a, NULL, &a)) {
        return false;
    }
    if (!webr_url_parse(url_b, NULL, &b)) {
        webr_url_free(&a);
        return false;
    }
    bool same = false;
    if (has_origin_scheme(a.scheme) && a.host[0] != '\0' && b.host[0] != '\0') {
        same = (strcmp(a.scheme, b.scheme) == 0) &&
               (strcmp(a.host, b.host) == 0) &&
               (a.port == b.port);
    }
    webr_url_free(&a);
    webr_url_free(&b);
    return same;
}

bool webr_url_is_allowed_scheme(const char *scheme) {
    if (!scheme || scheme[0] == '\0') {
        return false;
    }
    return strcasecmp(scheme, "http") == 0 ||
           strcasecmp(scheme, "https") == 0 ||
           strcasecmp(scheme, "about") == 0 ||
           strcasecmp(scheme, "data") == 0;
}

/* ==========================================================================
 * 2. SSRF IP Address Validation & DNS Resolution with Pinning
 * ========================================================================== */

static bool is_blocked_ipv4_host_order(uint32_t ip) {
    /* 0.0.0.0/8 (this network / unspecified) */
    if ((ip & 0xFF000000u) == 0x00000000u) {
        return true;
    }
    /* 10.0.0.0/8 (RFC 1918) */
    if ((ip & 0xFF000000u) == 0x0A000000u) {
        return true;
    }
    /* 100.64.0.0/10 (RFC 6598 CGNAT) */
    if ((ip & 0xFFC00000u) == 0x64400000u) {
        return true;
    }
    /* 127.0.0.0/8 (loopback) */
    if ((ip & 0xFF000000u) == 0x7F000000u) {
        return true;
    }
    /* 169.254.0.0/16 (link-local & cloud metadata 169.254.169.254) */
    if ((ip & 0xFFFF0000u) == 0xA9FE0000u) {
        return true;
    }
    /* 172.16.0.0/12 (RFC 1918) */
    if ((ip & 0xFFF00000u) == 0xAC100000u) {
        return true;
    }
    /* 192.168.0.0/16 (RFC 1918) */
    if ((ip & 0xFFFF0000u) == 0xC0A80000u) {
        return true;
    }
    /* 224.0.0.0/4 (multicast) & 240.0.0.0/4 (reserved / broadcast 255.255.255.255) */
    if ((ip & 0xE0000000u) == 0xE0000000u) {
        return true;
    }
    return false;
}

static bool is_blocked_ipv6_bytes(const uint8_t b[16]) {
    /* :: (unspecified) and ::1 (loopback) */
    bool all_zero_prefix = true;
    for (int i = 0; i < 15; i++) {
        if (b[i] != 0) {
            all_zero_prefix = false;
            break;
        }
    }
    if (all_zero_prefix && (b[15] == 0u || b[15] == 1u)) {
        return true;
    }

    /* ::ffff:0:0/96 (IPv4-mapped IPv6) -> inspect embedded IPv4 */
    bool is_v4_mapped = true;
    for (int i = 0; i < 10; i++) {
        if (b[i] != 0) {
            is_v4_mapped = false;
            break;
        }
    }
    if (is_v4_mapped && b[10] == 0xFFu && b[11] == 0xFFu) {
        uint32_t v4 = ((uint32_t)b[12] << 24) |
                      ((uint32_t)b[13] << 16) |
                      ((uint32_t)b[14] << 8)  |
                      (uint32_t)b[15];
        return is_blocked_ipv4_host_order(v4);
    }

    /* fc00::/7 (Unique Local Addresses) */
    if ((b[0] & 0xFEu) == 0xFCu) {
        return true;
    }

    /* fe80::/10 (Link-local unicast: fe80..febf) */
    if (b[0] == 0xFEu && (b[1] & 0xC0u) == 0x80u) {
        return true;
    }

    /* ff00::/8 (Multicast) */
    if (b[0] == 0xFFu) {
        return true;
    }

    return false;
}

bool webr_ssrf_is_blocked_ip(const char *ip_str) {
    if (!ip_str || ip_str[0] == '\0') {
        return true;
    }

    /* Strip optional surrounding '[' ']' and IPv6 zone index '%iface' */
    const char *start = ip_str;
    size_t      len   = strlen(ip_str);
    if (len >= 2u && start[0] == '[' && start[len - 1u] == ']') {
        start++;
        len -= 2u;
    }
    const char *pct = (const char *)memchr(start, '%', len);
    if (pct) {
        len = (size_t)(pct - start);
    }

    char clean[128];
    if (len == 0 || len >= sizeof(clean)) {
        return true;
    }
    memcpy(clean, start, len);
    clean[len] = '\0';

    struct in_addr v4;
    if (inet_pton(AF_INET, clean, &v4) == 1) {
        return is_blocked_ipv4_host_order(ntohl(v4.s_addr));
    }

    struct in6_addr v6;
    if (inet_pton(AF_INET6, clean, &v6) == 1) {
        return is_blocked_ipv6_bytes(v6.s6_addr);
    }

    /* Unparseable IP string: fail closed */
    return true;
}

#define WEBR_MIN_IP_STR_CAP 46u

webr_status_t webr_net_resolve_host(const char *host, uint16_t port, bool block_private_ips,
                                    char *out_ip, size_t out_ip_cap, webr_err_state_t *err) {
    if (!host || host[0] == '\0' || !out_ip || out_ip_cap < WEBR_MIN_IP_STR_CAP) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "invalid arguments to webr_net_resolve_host");
        return WEBR_ERR_INVALID_ARG;
    }

    if (!webr_platform_net_init()) {
        webr_err_set(err, WEBR_ERR_NETWORK, "network subsystem initialization failed");
        return WEBR_ERR_NETWORK;
    }

    char        port_buf[16];
    const char *service = NULL;
    if (port > 0) {
        (void)snprintf(port_buf, sizeof(port_buf), "%u", (unsigned)port);
        service = port_buf;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    int              rc  = getaddrinfo(host, service, &hints, &res);
    if (rc != 0 || !res) {
        webr_err_setf(err, WEBR_ERR_NETWORK, "DNS resolution failed for '%s': %s",
                      host, gai_strerror(rc));
        return WEBR_ERR_NETWORK;
    }

    char first_v4[INET6_ADDRSTRLEN];
    char first_v6[INET6_ADDRSTRLEN];
    first_v4[0] = '\0';
    first_v6[0] = '\0';

    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        char        ip_buf[INET6_ADDRSTRLEN];
        const void *addr_ptr = NULL;

        if (ai->ai_family == AF_INET) {
            const struct sockaddr_in *sa4 = (const struct sockaddr_in *)ai->ai_addr;
            addr_ptr                      = &sa4->sin_addr;
        } else if (ai->ai_family == AF_INET6) {
            const struct sockaddr_in6 *sa6 = (const struct sockaddr_in6 *)ai->ai_addr;
            addr_ptr                       = &sa6->sin6_addr;
        } else {
            continue;
        }

        if (!inet_ntop(ai->ai_family, addr_ptr, ip_buf, sizeof(ip_buf))) {
            continue;
        }

        /* Enforce SSRF check across ALL returned A and AAAA records (fail closed). */
        if (block_private_ips && webr_ssrf_is_blocked_ip(ip_buf)) {
            webr_err_setf(err, WEBR_ERR_SSRF_BLOCKED,
                          "SSRF blocked private/reserved IP '%s' for host '%s'", ip_buf, host);
            freeaddrinfo(res);
            return WEBR_ERR_SSRF_BLOCKED;
        }

        if (ai->ai_family == AF_INET && first_v4[0] == '\0') {
            (void)snprintf(first_v4, sizeof(first_v4), "%s", ip_buf);
        } else if (ai->ai_family == AF_INET6 && first_v6[0] == '\0') {
            (void)snprintf(first_v6, sizeof(first_v6), "%s", ip_buf);
        }
    }

    freeaddrinfo(res);

    /* Prefer validated IPv4 on dual-stack hosts (avoids ::1 vs 127.0.0.1 mismatch on Win/macOS). */
    const char *chosen_ip = (first_v4[0] != '\0') ? first_v4 : first_v6;
    if (chosen_ip[0] == '\0') {
        webr_err_setf(err, WEBR_ERR_NETWORK, "no usable IP addresses resolved for '%s'", host);
        return WEBR_ERR_NETWORK;
    }

    size_t ip_len = strlen(chosen_ip);
    if (ip_len + 1u > out_ip_cap) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "out_ip buffer too small");
        return WEBR_ERR_INVALID_ARG;
    }
    memcpy(out_ip, chosen_ip, ip_len + 1u);
    return WEBR_OK;
}
