#ifndef WEBR_TEST_COMPAT_H
#define WEBR_TEST_COMPAT_H

/* ==========================================================================
 * Self-Contained Cross-Platform Test Harness Compat Header
 * (Zero internal WebR headers — keeps Class A/B/C public-ABI purity intact)
 * ========================================================================== */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <process.h>
#  if defined(_MSC_VER)
#    include <BaseTsd.h>
#    ifndef WEBR_TEST_SSIZE_T_DEFINED
#      define WEBR_TEST_SSIZE_T_DEFINED 1
       typedef SSIZE_T ssize_t;
#    endif
#    ifndef strcasecmp
#      define strcasecmp _stricmp
#    endif
#    ifndef strncasecmp
#      define strncasecmp _strnicmp
#    endif
#  else
#    include <strings.h>
#    include <sys/types.h>
#  endif
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <poll.h>
#  include <pthread.h>
#  include <signal.h>
#  include <strings.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <time.h>
#  include <unistd.h>
#endif

#if !defined(_MSC_VER)
#  include <stdatomic.h>
#endif

typedef intptr_t test_sock_t;
#define TEST_INVALID_SOCK ((test_sock_t)-1)

static inline void test_net_init(void) {
#if defined(_WIN32)
    static volatile LONG s_inited = 0;
    if (InterlockedCompareExchange(&s_inited, 1, 0) == 0) {
        WSADATA wsa;
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    }
#endif
}

static inline void test_sock_close(test_sock_t s) {
    if (s == TEST_INVALID_SOCK) {
        return;
    }
#if defined(_WIN32)
    (void)closesocket((SOCKET)s);
#else
    (void)close((int)s);
#endif
}

static inline int test_sock_poll_read(test_sock_t s, int timeout_ms) {
#if defined(_WIN32)
    WSAPOLLFD pfd;
    pfd.fd      = (SOCKET)s;
    pfd.events  = POLLIN;
    pfd.revents = 0;
    return WSAPoll(&pfd, 1, timeout_ms);
#else
    struct pollfd pfd;
    pfd.fd      = (int)s;
    pfd.events  = POLLIN;
    pfd.revents = 0;
    return poll(&pfd, 1, timeout_ms);
#endif
}

static inline ssize_t test_sock_send(test_sock_t s, const void *buf, size_t len) {
#if defined(_WIN32)
    return (ssize_t)send((SOCKET)s, (const char *)buf, (int)len, 0);
#elif defined(MSG_NOSIGNAL)
    return send((int)s, buf, len, MSG_NOSIGNAL);
#else
    return send((int)s, buf, len, 0);
#endif
}

static inline ssize_t test_sock_recv(test_sock_t s, void *buf, size_t len) {
#if defined(_WIN32)
    return (ssize_t)recv((SOCKET)s, (char *)buf, (int)len, 0);
#else
    return recv((int)s, buf, len, 0);
#endif
}

static inline bool test_sock_last_intr(void) {
#if defined(_WIN32)
    return WSAGetLastError() == WSAEINTR;
#else
    return errno == EINTR;
#endif
}

static inline test_sock_t test_tcp_listen_loopback(uint16_t *out_port) {
    test_net_init();
#if defined(_WIN32)
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        return TEST_INVALID_SOCK;
    }
    int opt = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, (int)sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0;
    if (bind(s, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0 || listen(s, 32) != 0) {
        (void)closesocket(s);
        return TEST_INVALID_SOCK;
    }
    int alen = (int)sizeof(addr);
    if (getsockname(s, (struct sockaddr *)&addr, &alen) != 0) {
        (void)closesocket(s);
        return TEST_INVALID_SOCK;
    }
    if (out_port) {
        *out_port = ntohs(addr.sin_port);
    }
    return (test_sock_t)s;
#else
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        return TEST_INVALID_SOCK;
    }
    int opt = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#  ifdef SO_NOSIGPIPE
    (void)setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &opt, sizeof(opt));
#  endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0;
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(s, 32) != 0) {
        close(s);
        return TEST_INVALID_SOCK;
    }
    socklen_t alen = sizeof(addr);
    if (getsockname(s, (struct sockaddr *)&addr, &alen) != 0) {
        close(s);
        return TEST_INVALID_SOCK;
    }
    if (out_port) {
        *out_port = ntohs(addr.sin_port);
    }
    return (test_sock_t)s;
#endif
}

static inline test_sock_t test_tcp_accept(test_sock_t listen_fd) {
#if defined(_WIN32)
    SOCKET c = accept((SOCKET)listen_fd, NULL, NULL);
    return (c == INVALID_SOCKET) ? TEST_INVALID_SOCK : (test_sock_t)c;
#else
    int c = accept((int)listen_fd, NULL, NULL);
    if (c < 0) {
        return TEST_INVALID_SOCK;
    }
#  ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#  endif
    return (test_sock_t)c;
#endif
}

static inline test_sock_t test_tcp_connect_loopback(uint16_t port) {
    test_net_init();
#if defined(_WIN32)
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        return TEST_INVALID_SOCK;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(port);
    if (connect(s, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0) {
        (void)closesocket(s);
        return TEST_INVALID_SOCK;
    }
    return (test_sock_t)s;
#else
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        return TEST_INVALID_SOCK;
    }
#  ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#  endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(port);
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(s);
        return TEST_INVALID_SOCK;
    }
    return (test_sock_t)s;
#endif
}

static inline void test_sleep_ms(uint32_t ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec  = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    (void)nanosleep(&ts, NULL);
#endif
}

static inline double test_monotonic_ms(void) {
#if defined(_WIN32)
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
#endif
}

/* Mutex & Thread helpers */
#if defined(_WIN32)
typedef SRWLOCK test_mutex_t;
static inline void test_mutex_init(test_mutex_t *m)    { InitializeSRWLock(m); }
static inline void test_mutex_destroy(test_mutex_t *m) { (void)m; }
static inline void test_mutex_lock(test_mutex_t *m)    { AcquireSRWLockExclusive(m); }
static inline void test_mutex_unlock(test_mutex_t *m)  { ReleaseSRWLockExclusive(m); }

typedef HANDLE test_thread_t;
typedef struct test_win_thr_arg {
    void *(*fn)(void *);
    void *arg;
} test_win_thr_arg_t;

static unsigned __stdcall test_win_thr_trampoline(void *raw) {
    test_win_thr_arg_t *a = (test_win_thr_arg_t *)raw;
    void *(*fn)(void *)   = a->fn;
    void *arg             = a->arg;
    free(a);
    if (fn) {
        (void)fn(arg);
    }
    return 0u;
}

static inline bool test_thread_create(test_thread_t *out, void *(*fn)(void *), void *arg) {
    test_win_thr_arg_t *w = (test_win_thr_arg_t *)malloc(sizeof(*w));
    if (!w) return false;
    w->fn  = fn;
    w->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, test_win_thr_trampoline, w, 0, NULL);
    if (h == 0) { free(w); return false; }
    *out = (HANDLE)h;
    return true;
}

static inline void test_thread_join(test_thread_t t) {
    if (t) {
        (void)WaitForSingleObject(t, INFINITE);
        (void)CloseHandle(t);
    }
}
#else
typedef pthread_mutex_t test_mutex_t;
static inline void test_mutex_init(test_mutex_t *m)    { (void)pthread_mutex_init(m, NULL); }
static inline void test_mutex_destroy(test_mutex_t *m) { (void)pthread_mutex_destroy(m); }
static inline void test_mutex_lock(test_mutex_t *m)    { (void)pthread_mutex_lock(m); }
static inline void test_mutex_unlock(test_mutex_t *m)  { (void)pthread_mutex_unlock(m); }

typedef pthread_t test_thread_t;
static inline bool test_thread_create(test_thread_t *out, void *(*fn)(void *), void *arg) {
    return pthread_create(out, NULL, fn, arg) == 0;
}
static inline void test_thread_join(test_thread_t t) {
    (void)pthread_join(t, NULL);
}
#endif

/* Atomic int/bool helpers compatible with MSVC */
#if defined(_MSC_VER)
typedef volatile LONG test_atomic_int_t;
static inline void test_atomic_init(test_atomic_int_t *a, int v)  { *a = (LONG)v; }
static inline void test_atomic_store(test_atomic_int_t *a, int v) { (void)InterlockedExchange(a, (LONG)v); }
static inline int  test_atomic_load(const test_atomic_int_t *a)   { return (int)InterlockedCompareExchange((volatile LONG *)a, 0, 0); }
static inline int  test_atomic_inc(test_atomic_int_t *a)          { return (int)InterlockedIncrement(a) - 1; }
#else
typedef _Atomic int test_atomic_int_t;
static inline void test_atomic_init(test_atomic_int_t *a, int v)  { atomic_init(a, v); }
static inline void test_atomic_store(test_atomic_int_t *a, int v) { atomic_store_explicit(a, v, memory_order_release); }
static inline int  test_atomic_load(const test_atomic_int_t *a)   { return atomic_load_explicit(a, memory_order_acquire); }
static inline int  test_atomic_inc(test_atomic_int_t *a)          { return atomic_fetch_add(a, 1); }
#endif

#endif /* WEBR_TEST_COMPAT_H */
