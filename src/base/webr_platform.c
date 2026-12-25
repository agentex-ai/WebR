#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "base/webr_platform.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#  include <bcrypt.h>
#elif defined(__linux__)
#  include <sys/random.h>
#endif

/* ==========================================================================
 * 1. Network Initialization & Sockets
 * ========================================================================== */

#if defined(_WIN32)

static webr_once_t g_wsa_once = WEBR_ONCE_INIT;
static bool        g_wsa_ok   = false;

static void wsa_init_once_fn(void) {
    WSADATA wsa;
    g_wsa_ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
}

bool webr_platform_net_init(void) {
    webr_call_once(&g_wsa_once, wsa_init_once_fn);
    return g_wsa_ok;
}

#else

bool webr_platform_net_init(void) {
    return true;
}

#endif

bool webr_sock_set_nonblock(webr_fd_t fd, bool enable) {
    if (fd == WEBR_INVALID_FD) {
        return false;
    }
#if defined(_WIN32)
    u_long mode = enable ? 1UL : 0UL;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl((int)fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    if (enable) {
        flags |= O_NONBLOCK;
    } else {
        flags &= ~O_NONBLOCK;
    }
    return fcntl((int)fd, F_SETFL, flags) == 0;
#endif
}

bool webr_sock_set_cloexec(webr_fd_t fd) {
    if (fd == WEBR_INVALID_FD) {
        return false;
    }
#if defined(_WIN32)
    return SetHandleInformation((HANDLE)(SOCKET)fd, HANDLE_FLAG_INHERIT, 0) != 0;
#else
    int flags = fcntl((int)fd, F_GETFD, 0);
    if (flags < 0) {
        return false;
    }
    return fcntl((int)fd, F_SETFD, flags | FD_CLOEXEC) == 0;
#endif
}

bool webr_sock_set_nodelay(webr_fd_t fd) {
    if (fd == WEBR_INVALID_FD) {
        return false;
    }
    int one = 1;
#if defined(_WIN32)
    return setsockopt((SOCKET)fd, IPPROTO_TCP, TCP_NODELAY,
                      (const char *)&one, (int)sizeof(one)) == 0;
#else
    return setsockopt((int)fd, IPPROTO_TCP, TCP_NODELAY,
                      &one, (socklen_t)sizeof(one)) == 0;
#endif
}

bool webr_sock_set_reuseaddr(webr_fd_t fd) {
    if (fd == WEBR_INVALID_FD) {
        return false;
    }
    int one = 1;
#if defined(_WIN32)
    return setsockopt((SOCKET)fd, SOL_SOCKET, SO_REUSEADDR,
                      (const char *)&one, (int)sizeof(one)) == 0;
#else
    return setsockopt((int)fd, SOL_SOCKET, SO_REUSEADDR,
                      &one, (socklen_t)sizeof(one)) == 0;
#endif
}

static void sock_suppress_sigpipe(webr_fd_t fd) {
#if defined(SO_NOSIGPIPE) && !defined(_WIN32)
    int one = 1;
    (void)setsockopt((int)fd, SOL_SOCKET, SO_NOSIGPIPE, &one, (socklen_t)sizeof(one));
#else
    (void)fd;
#endif
}

webr_fd_t webr_sock_create(int family, int socktype, int protocol,
                           bool nonblock, bool cloexec) {
    if (!webr_platform_net_init()) {
        return WEBR_INVALID_FD;
    }
#if defined(_WIN32)
    DWORD flags = WSA_FLAG_OVERLAPPED;
#  ifdef WSA_FLAG_NO_HANDLE_INHERIT
    if (cloexec) {
        flags |= WSA_FLAG_NO_HANDLE_INHERIT;
    }
#  endif
    SOCKET s = WSASocketW(family, socktype, protocol, NULL, 0, flags);
    if (s == INVALID_SOCKET) {
        s = socket(family, socktype, protocol);
        if (s == INVALID_SOCKET) {
            return WEBR_INVALID_FD;
        }
        if (cloexec) {
            (void)webr_sock_set_cloexec((webr_fd_t)s);
        }
    }
    webr_fd_t fd = (webr_fd_t)s;
    if (nonblock && !webr_sock_set_nonblock(fd, true)) {
        webr_sock_close(fd);
        return WEBR_INVALID_FD;
    }
    return fd;
#else
    int type_flags = socktype;
#  if defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    if (nonblock) {
        type_flags |= SOCK_NONBLOCK;
    }
    if (cloexec) {
        type_flags |= SOCK_CLOEXEC;
    }
#  endif
    int s = socket(family, type_flags, protocol);
    if (s < 0) {
        return WEBR_INVALID_FD;
    }
    webr_fd_t fd = (webr_fd_t)s;
#  if !defined(SOCK_NONBLOCK) || !defined(SOCK_CLOEXEC)
    if (cloexec) {
        (void)webr_sock_set_cloexec(fd);
    }
    if (nonblock && !webr_sock_set_nonblock(fd, true)) {
        webr_sock_close(fd);
        return WEBR_INVALID_FD;
    }
#  endif
    sock_suppress_sigpipe(fd);
    return fd;
#endif
}

webr_fd_t webr_sock_accept(webr_fd_t listen_fd, struct sockaddr *addr,
                           socklen_t *addrlen, bool nonblock, bool cloexec) {
    if (listen_fd == WEBR_INVALID_FD) {
        return WEBR_INVALID_FD;
    }
#if defined(_WIN32)
    int    al = addrlen ? (int)(*addrlen) : 0;
    SOCKET s  = accept((SOCKET)listen_fd, addr, addrlen ? &al : NULL);
    if (s == INVALID_SOCKET) {
        return WEBR_INVALID_FD;
    }
    if (addrlen) {
        *addrlen = (socklen_t)al;
    }
    webr_fd_t fd = (webr_fd_t)s;
    if (cloexec) {
        (void)webr_sock_set_cloexec(fd);
    }
    if (nonblock && !webr_sock_set_nonblock(fd, true)) {
        webr_sock_close(fd);
        return WEBR_INVALID_FD;
    }
    return fd;
#else
    int s = accept((int)listen_fd, addr, addrlen);
    if (s < 0) {
        return WEBR_INVALID_FD;
    }
    webr_fd_t fd = (webr_fd_t)s;
    if (cloexec) {
        (void)webr_sock_set_cloexec(fd);
    }
    if (nonblock && !webr_sock_set_nonblock(fd, true)) {
        webr_sock_close(fd);
        return WEBR_INVALID_FD;
    }
    sock_suppress_sigpipe(fd);
    return fd;
#endif
}

void webr_sock_close(webr_fd_t fd) {
    if (fd == WEBR_INVALID_FD) {
        return;
    }
#if defined(_WIN32)
    (void)closesocket((SOCKET)fd);
#else
    (void)close((int)fd);
#endif
}

int webr_sock_get_error(webr_fd_t fd) {
    if (fd == WEBR_INVALID_FD) {
        return -1;
    }
    int so_err = 0;
#if defined(_WIN32)
    int slen = (int)sizeof(so_err);
    if (getsockopt((SOCKET)fd, SOL_SOCKET, SO_ERROR, (char *)&so_err, &slen) != 0) {
        return WSAGetLastError();
    }
    return so_err;
#else
    socklen_t slen = (socklen_t)sizeof(so_err);
    if (getsockopt((int)fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0) {
        return errno;
    }
    return so_err;
#endif
}

intptr_t webr_sock_send(webr_fd_t fd, const void *buf, size_t len) {
    if (fd == WEBR_INVALID_FD) {
        return -1;
    }
#if defined(_WIN32)
    int chunk = (len > (size_t)INT_MAX) ? INT_MAX : (int)len;
    return (intptr_t)send((SOCKET)fd, (const char *)buf, chunk, 0);
#elif defined(MSG_NOSIGNAL)
    return (intptr_t)send((int)fd, buf, len, MSG_NOSIGNAL);
#else
    return (intptr_t)send((int)fd, buf, len, 0);
#endif
}

intptr_t webr_sock_recv(webr_fd_t fd, void *buf, size_t len) {
    if (fd == WEBR_INVALID_FD) {
        return -1;
    }
#if defined(_WIN32)
    int chunk = (len > (size_t)INT_MAX) ? INT_MAX : (int)len;
    return (intptr_t)recv((SOCKET)fd, (char *)buf, chunk, 0);
#else
    return (intptr_t)recv((int)fd, buf, len, 0);
#endif
}

int webr_sock_last_errno(void) {
#if defined(_WIN32)
    return WSAGetLastError();
#else
    return errno;
#endif
}

bool webr_sock_err_wouldblock(int err) {
#if defined(_WIN32)
    return err == WSAEWOULDBLOCK;
#else
    return err == EAGAIN || err == EWOULDBLOCK;
#endif
}

bool webr_sock_err_inprogress(int err) {
#if defined(_WIN32)
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
#else
    return err == EINPROGRESS || err == EAGAIN || err == EWOULDBLOCK;
#endif
}

bool webr_sock_err_intr(int err) {
#if defined(_WIN32)
    return err == WSAEINTR;
#else
    return err == EINTR;
#endif
}

const char *webr_sock_strerror(int err, char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return "";
    }
#if defined(_WIN32)
    DWORD n = FormatMessageA(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL, (DWORD)err, 0, buf, (DWORD)cap, NULL);
    if (n > 0) {
        while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == ' ')) {
            buf[--n] = '\0';
        }
        return buf;
    }
    (void)snprintf(buf, cap, "WSA error %d", err);
    return buf;
#else
    const char *msg = strerror(err);
    (void)snprintf(buf, cap, "%s", msg ? msg : "unknown error");
    return buf;
#endif
}

int webr_sock_poll(webr_pollfd_t *fds, size_t nfds, int timeout_ms) {
#if defined(_WIN32)
    if (nfds == 0 || !fds) {
        if (timeout_ms > 0) {
            Sleep((DWORD)timeout_ms);
        }
        return 0;
    }
    return WSAPoll(fds, (ULONG)nfds, timeout_ms);
#else
    return poll(fds, (nfds_t)nfds, timeout_ms);
#endif
}

bool webr_sock_pair(webr_fd_t out_fds[2], bool nonblock) {
    if (!out_fds) {
        return false;
    }
    out_fds[0] = WEBR_INVALID_FD;
    out_fds[1] = WEBR_INVALID_FD;

#if !defined(_WIN32)
    int sv[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        return false;
    }
    (void)webr_sock_set_cloexec((webr_fd_t)sv[0]);
    (void)webr_sock_set_cloexec((webr_fd_t)sv[1]);
    sock_suppress_sigpipe((webr_fd_t)sv[0]);
    sock_suppress_sigpipe((webr_fd_t)sv[1]);
    if (nonblock) {
        if (!webr_sock_set_nonblock((webr_fd_t)sv[0], true) ||
            !webr_sock_set_nonblock((webr_fd_t)sv[1], true)) {
            close(sv[0]);
            close(sv[1]);
            return false;
        }
    }
    out_fds[0] = (webr_fd_t)sv[0];
    out_fds[1] = (webr_fd_t)sv[1];
    return true;
#else
    if (!webr_platform_net_init()) {
        return false;
    }
    webr_fd_t listener = webr_sock_create(AF_INET, SOCK_STREAM, IPPROTO_TCP, false, true);
    if (listener == WEBR_INVALID_FD) {
        return false;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0;

    if (bind((SOCKET)listener, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0 ||
        listen((SOCKET)listener, 1) != 0) {
        webr_sock_close(listener);
        return false;
    }

    int alen = (int)sizeof(addr);
    if (getsockname((SOCKET)listener, (struct sockaddr *)&addr, &alen) != 0) {
        webr_sock_close(listener);
        return false;
    }

    webr_fd_t client = webr_sock_create(AF_INET, SOCK_STREAM, IPPROTO_TCP, false, true);
    if (client == WEBR_INVALID_FD) {
        webr_sock_close(listener);
        return false;
    }

    if (connect((SOCKET)client, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0) {
        webr_sock_close(client);
        webr_sock_close(listener);
        return false;
    }

    webr_fd_t server = webr_sock_accept(listener, NULL, NULL, false, true);
    webr_sock_close(listener);
    if (server == WEBR_INVALID_FD) {
        webr_sock_close(client);
        return false;
    }

    (void)webr_sock_set_nodelay(server);
    (void)webr_sock_set_nodelay(client);
    if (nonblock) {
        if (!webr_sock_set_nonblock(server, true) ||
            !webr_sock_set_nonblock(client, true)) {
            webr_sock_close(server);
            webr_sock_close(client);
            return false;
        }
    }
    out_fds[0] = server;
    out_fds[1] = client;
    return true;
#endif
}

/* ==========================================================================
 * 2. One-Time Init, Threading & Sleep
 * ========================================================================== */

#if defined(_WIN32)

static BOOL CALLBACK win_once_trampoline(PINIT_ONCE init_once, PVOID param, PVOID *ctx) {
    (void)init_once;
    (void)ctx;
    void (*fn)(void) = (void (*)(void))(uintptr_t)param;
    if (fn) {
        fn();
    }
    return TRUE;
}

void webr_call_once(webr_once_t *once, void (*fn)(void)) {
    (void)InitOnceExecuteOnce(once, win_once_trampoline, (PVOID)(uintptr_t)fn, NULL);
}

typedef struct webr_win_thread_arg {
    void *(*fn)(void *);
    void *arg;
} webr_win_thread_arg_t;

static unsigned __stdcall win_thread_trampoline(void *raw) {
    webr_win_thread_arg_t *a = (webr_win_thread_arg_t *)raw;
    void *(*fn)(void *)      = a->fn;
    void *arg                = a->arg;
    free(a);
    if (fn) {
        (void)fn(arg);
    }
    return 0u;
}

bool webr_thread_create(webr_thread_t *out, void *(*fn)(void *), void *arg) {
    if (!out || !fn) {
        return false;
    }
    webr_win_thread_arg_t *wrap = (webr_win_thread_arg_t *)malloc(sizeof(*wrap));
    if (!wrap) {
        return false;
    }
    wrap->fn  = fn;
    wrap->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, win_thread_trampoline, wrap, 0, NULL);
    if (h == 0) {
        free(wrap);
        return false;
    }
    *out = (HANDLE)h;
    return true;
}

void webr_thread_join(webr_thread_t thr) {
    if (thr) {
        (void)WaitForSingleObject(thr, INFINITE);
        (void)CloseHandle(thr);
    }
}

void webr_sleep_ms(uint32_t ms) {
    Sleep((DWORD)ms);
}

#else

bool webr_thread_create(webr_thread_t *out, void *(*fn)(void *), void *arg) {
    if (!out || !fn) {
        return false;
    }
    return pthread_create(out, NULL, fn, arg) == 0;
}

void webr_thread_join(webr_thread_t thr) {
    (void)pthread_join(thr, NULL);
}

void webr_sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec  = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

#endif

/* ==========================================================================
 * 3. OS Cryptographic Random Bytes
 * ========================================================================== */

bool webr_random_bytes(uint8_t *buf, size_t len) {
    if (!buf && len > 0) {
        return false;
    }
    if (len == 0) {
        return true;
    }
#if defined(_WIN32)
    size_t off = 0;
    while (off < len) {
        size_t rem   = len - off;
        ULONG  chunk = (rem > (size_t)ULONG_MAX) ? ULONG_MAX : (ULONG)rem;
        NTSTATUS st  = BCryptGenRandom(NULL, (PUCHAR)(buf + off), chunk,
                                       BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (st != 0) {
            return false;
        }
        off += (size_t)chunk;
    }
    return true;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(buf, len);
    return true;
#elif defined(__linux__)
    size_t off = 0;
    while (off < len) {
        ssize_t n = getrandom(buf + off, len - off, 0);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        while (off < len) {
            ssize_t r = read(fd, buf + off, len - off);
            if (r > 0) {
                off += (size_t)r;
                continue;
            }
            if (r < 0 && errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        close(fd);
        return true;
    }
    return true;
#else
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t r = read(fd, buf + off, len - off);
        if (r > 0) {
            off += (size_t)r;
            continue;
        }
        if (r < 0 && errno == EINTR) {
            continue;
        }
        close(fd);
        return false;
    }
    close(fd);
    return true;
#endif
}
