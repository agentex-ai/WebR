#include "webr_base.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void webr_sbuf_init(webr_sbuf_t *sb, webr_budget_t *budget) {
    if (!sb) {
        return;
    }
    sb->data   = NULL;
    sb->len    = 0;
    sb->cap    = 0;
    sb->budget = budget;
}

bool webr_sbuf_reserve(webr_sbuf_t *sb, size_t additional) {
    if (!sb) {
        return false;
    }
    if (additional > SIZE_MAX - sb->len - 1u) {
        if (sb->budget) {
            sb->budget->oom_count++;
        }
        return false;
    }
    size_t needed = sb->len + additional + 1u; /* include trailing NUL */
    if (needed <= sb->cap) {
        return true;
    }

    size_t new_cap = (sb->cap == 0) ? 64u : sb->cap;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = needed;
            break;
        }
        new_cap *= 2u;
    }

    /* Clamp growth to remaining budget if exact needed fits */
    if (sb->budget && sb->budget->limit_bytes > 0) {
        size_t rem = (sb->budget->limit_bytes > sb->budget->used_bytes)
                         ? (sb->budget->limit_bytes - sb->budget->used_bytes)
                         : 0;
        size_t max_cap = (rem > SIZE_MAX - sb->cap) ? SIZE_MAX : (sb->cap + rem);
        if (needed > max_cap) {
            sb->budget->oom_count++;
            return false;
        }
        if (new_cap > max_cap) {
            new_cap = max_cap;
        }
    }

    char *next = (char *)webr_budget_realloc(sb->budget, sb->data, sb->cap, new_cap);
    if (!next) {
        return false;
    }
    sb->data        = next;
    sb->cap         = new_cap;
    sb->data[sb->len] = '\0';
    return true;
}

bool webr_sbuf_append(webr_sbuf_t *sb, const void *bytes, size_t len) {
    if (!sb || (!bytes && len > 0)) {
        return false;
    }
    if (len == 0) {
        return true;
    }
    if (!webr_sbuf_reserve(sb, len)) {
        return false;
    }
    memcpy(sb->data + sb->len, bytes, len);
    sb->len += len;
    sb->data[sb->len] = '\0';
    return true;
}

bool webr_sbuf_append_str(webr_sbuf_t *sb, const char *cstr) {
    if (!sb || !cstr) {
        return false;
    }
    return webr_sbuf_append(sb, cstr, strlen(cstr));
}

bool webr_sbuf_append_char(webr_sbuf_t *sb, char c) {
    if (!sb) {
        return false;
    }
    if (!webr_sbuf_reserve(sb, 1u)) {
        return false;
    }
    sb->data[sb->len++] = c;
    sb->data[sb->len]   = '\0';
    return true;
}

bool webr_sbuf_vappendf(webr_sbuf_t *sb, const char *fmt, va_list ap) {
    if (!sb || !fmt) {
        return false;
    }
    va_list copy;
    va_copy(copy, ap);
    int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) {
        return false;
    }
    size_t add = (size_t)needed;
    if (!webr_sbuf_reserve(sb, add)) {
        return false;
    }
    int written = vsnprintf(sb->data + sb->len, add + 1u, fmt, ap);
    if (written < 0) {
        sb->data[sb->len] = '\0';
        return false;
    }
    sb->len += add;
    sb->data[sb->len] = '\0';
    return true;
}

bool webr_sbuf_appendf(webr_sbuf_t *sb, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    bool ok = webr_sbuf_vappendf(sb, fmt, ap);
    va_end(ap);
    return ok;
}

void webr_sbuf_clear(webr_sbuf_t *sb) {
    if (!sb) {
        return;
    }
    sb->len = 0;
    if (sb->data) {
        sb->data[0] = '\0';
    }
}

bool webr_sbuf_detach(webr_sbuf_t *sb, webr_buf_t *out_buf) {
    if (!sb || !out_buf) {
        return false;
    }
    if (!sb->data) {
        char *empty = (char *)malloc(1u);
        if (!empty) {
            return false;
        }
        empty[0]      = '\0';
        out_buf->data = empty;
        out_buf->len  = 0;
        return true;
    }
    /* Transfer ownership to caller (freed via webr_buf_free); release budget tracking */
    webr_budget_release(sb->budget, sb->cap);
    out_buf->data = sb->data;
    out_buf->len  = sb->len;
    sb->data      = NULL;
    sb->len       = 0;
    sb->cap       = 0;
    return true;
}

void webr_sbuf_free(webr_sbuf_t *sb) {
    if (!sb) {
        return;
    }
    webr_budget_free(sb->budget, sb->data, sb->cap);
    sb->data = NULL;
    sb->len  = 0;
    sb->cap  = 0;
}
