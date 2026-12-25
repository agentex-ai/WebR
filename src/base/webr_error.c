#include "webr_base.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool err_copy_str(char **buf, size_t *cap, const char *src) {
    if (!src) {
        if (*buf) {
            (*buf)[0] = '\0';
        }
        return true;
    }
    size_t len    = strlen(src);
    size_t needed = len + 1u;

    /* Allocate fresh buffer first to avoid aliasing/data loss on OOM */
    if (needed > *cap || *buf == src) {
        char *next = (char *)malloc(needed);
        if (!next) {
            return false;
        }
        memcpy(next, src, needed);
        free(*buf);
        *buf = next;
        *cap = needed;
        return true;
    }
    memmove(*buf, src, needed);
    return true;
}

void webr_err_init(webr_err_state_t *err) {
    if (!err) {
        return;
    }
    err->info.code              = WEBR_OK;
    err->info.escalation_reason = WEBR_ESC_NONE;
    err->info.http_status       = 0;
    err->info.message           = "";
    err->info.detail_json       = NULL;
    err->msg_buf                = NULL;
    err->msg_cap                = 0;
    err->detail_buf             = NULL;
    err->detail_cap             = 0;
}

void webr_err_clear(webr_err_state_t *err) {
    if (!err) {
        return;
    }
    err->info.code              = WEBR_OK;
    err->info.escalation_reason = WEBR_ESC_NONE;
    err->info.http_status       = 0;
    err->info.message           = "";
    err->info.detail_json       = NULL;
    if (err->msg_buf) {
        err->msg_buf[0] = '\0';
    }
    if (err->detail_buf) {
        err->detail_buf[0] = '\0';
    }
}

void webr_err_set_ex(webr_err_state_t *err, webr_status_t code,
                     webr_escalation_reason_t esc, int32_t http_status,
                     const char *message, const char *detail_json) {
    if (!err) {
        return;
    }
    err->info.code              = code;
    err->info.escalation_reason = esc;
    err->info.http_status       = http_status;

    if (!message || message[0] == '\0') {
        err->info.message = "";
        if (err->msg_buf) {
            err->msg_buf[0] = '\0';
        }
    } else if (err_copy_str(&err->msg_buf, &err->msg_cap, message)) {
        err->info.message = err->msg_buf;
    } else {
        err->info.message = "out of memory while recording error";
    }

    if (!detail_json || detail_json[0] == '\0') {
        err->info.detail_json = NULL;
        if (err->detail_buf) {
            err->detail_buf[0] = '\0';
        }
    } else if (err_copy_str(&err->detail_buf, &err->detail_cap, detail_json)) {
        err->info.detail_json = err->detail_buf;
    } else {
        err->info.detail_json = NULL;
    }
}

void webr_err_set(webr_err_state_t *err, webr_status_t code, const char *message) {
    webr_err_set_ex(err, code, WEBR_ESC_NONE, 0, message, NULL);
}

void webr_err_setf(webr_err_state_t *err, webr_status_t code, const char *fmt, ...) {
    if (!err) {
        return;
    }
    if (!fmt) {
        webr_err_set(err, code, "");
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    va_list copy;
    va_copy(copy, ap);
    int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) {
        va_end(ap);
        webr_err_set(err, code, "error formatting message");
        return;
    }
    size_t sz  = (size_t)needed + 1u;
    char  *tmp = (char *)malloc(sz);
    if (!tmp) {
        va_end(ap);
        webr_err_set(err, code, "out of memory while formatting error");
        return;
    }
    (void)vsnprintf(tmp, sz, fmt, ap);
    va_end(ap);

    err->info.code              = code;
    err->info.escalation_reason = WEBR_ESC_NONE;
    err->info.http_status       = 0;
    free(err->msg_buf);
    err->msg_buf          = tmp;
    err->msg_cap          = sz;
    err->info.message     = err->msg_buf;
    err->info.detail_json = NULL;
}

const webr_error_info_t *webr_err_get(const webr_err_state_t *err) {
    if (!err) {
        return NULL;
    }
    return &err->info;
}

void webr_err_destroy(webr_err_state_t *err) {
    if (!err) {
        return;
    }
    free(err->msg_buf);
    free(err->detail_buf);
    err->msg_buf          = NULL;
    err->msg_cap          = 0;
    err->detail_buf       = NULL;
    err->detail_cap       = 0;
    err->info.code        = WEBR_OK;
    err->info.message     = "";
    err->info.detail_json = NULL;
}
