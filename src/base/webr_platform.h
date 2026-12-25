#ifndef WEBR_PLATFORM_H
#define WEBR_PLATFORM_H

/* ==========================================================================
 * WebR Cross-Platform Abstraction Layer (Linux, macOS/BSD, Windows)
 *
 * Centralizes OS differences for:
 *   - Non-blocking sockets, poll/WSAPoll, socketpairs, error helpers
 *   - Mutexes (pthread_mutex_t / SRWLOCK), one-time init, threads, atomics
 *   - Cryptographic randomness (getrandom / arc4random_buf / BCryptGenRandom)
 *   - Portable ASCII strcasecmp/strncasecmp, sleep, and compiler hints
 * ========================================================================== */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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
#    ifndef WEBR_SSIZE_T_DEFINED
#      define WEBR_SSIZE_T_DEFINED 1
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
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <pthread.h>
#  include <strings.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <unistd.h>
#endif

#if !defined(_MSC_VER)
#  include <stdatomic.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. Cross-Platform Socket Handle & Poll Types
 * ========================================================================== */

typedef intptr_t webr_fd_t;
#define WEBR_INVALID_FD ((webr_fd_t)-1)

#if defined(_WIN32)
typedef WSAPOLLFD webr_pollfd_t;
#else
typedef struct pollfd webr_pollfd_t;
#endif

bool      webr_platform_net_init(void);
webr_fd_t webr_sock_create(int family, int socktype, int protocol,
                           bool nonblock, bool cloexec);
webr_fd_t webr_sock_accept(webr_fd_t listen_fd, struct sockaddr *addr,
                           socklen_t *addrlen, bool nonblock, bool cloexec);
void      webr_sock_close(webr_fd_t fd);
bool      webr_sock_set_nonblock(webr_fd_t fd, bool enable);
bool      webr_sock_set_cloexec(webr_fd_t fd);
bool      webr_sock_set_nodelay(webr_fd_t fd);
bool      webr_sock_set_reuseaddr(webr_fd_t fd);
int       webr_sock_get_error(webr_fd_t fd);
intptr_t  webr_sock_send(webr_fd_t fd, const void *buf, size_t len);
intptr_t  webr_sock_recv(webr_fd_t fd, void *buf, size_t len);
int       webr_sock_last_errno(void);
bool      webr_sock_err_wouldblock(int err);
bool      webr_sock_err_inprogress(int err);
bool      webr_sock_err_intr(int err);
const char *webr_sock_strerror(int err, char *buf, size_t cap);
int       webr_sock_poll(webr_pollfd_t *fds, size_t nfds, int timeout_ms);
bool      webr_sock_pair(webr_fd_t out_fds[2], bool nonblock);

/* ==========================================================================
 * 2. Mutex, Once, Atomic Bool, Threading & Sleep
 * ========================================================================== */

#if defined(_WIN32)

typedef SRWLOCK webr_mutex_t;
#define WEBR_MUTEX_INITIALIZER SRWLOCK_INIT

static inline bool webr_mutex_init(webr_mutex_t *m) {
    InitializeSRWLock(m);
    return true;
}
static inline void webr_mutex_destroy(webr_mutex_t *m) {
    (void)m;
}
static inline void webr_mutex_lock(webr_mutex_t *m) {
    AcquireSRWLockExclusive(m);
}
static inline void webr_mutex_unlock(webr_mutex_t *m) {
    ReleaseSRWLockExclusive(m);
}

typedef INIT_ONCE webr_once_t;
#define WEBR_ONCE_INIT INIT_ONCE_STATIC_INIT
void webr_call_once(webr_once_t *once, void (*fn)(void));

typedef HANDLE webr_thread_t;

#else

typedef pthread_mutex_t webr_mutex_t;
#define WEBR_MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER

static inline bool webr_mutex_init(webr_mutex_t *m) {
    return pthread_mutex_init(m, NULL) == 0;
}
static inline void webr_mutex_destroy(webr_mutex_t *m) {
    (void)pthread_mutex_destroy(m);
}
static inline void webr_mutex_lock(webr_mutex_t *m) {
    (void)pthread_mutex_lock(m);
}
static inline void webr_mutex_unlock(webr_mutex_t *m) {
    (void)pthread_mutex_unlock(m);
}

typedef pthread_once_t webr_once_t;
#define WEBR_ONCE_INIT PTHREAD_ONCE_INIT

static inline void webr_call_once(webr_once_t *once, void (*fn)(void)) {
    (void)pthread_once(once, fn);
}

typedef pthread_t webr_thread_t;

#endif

bool webr_thread_create(webr_thread_t *out, void *(*fn)(void *), void *arg);
void webr_thread_join(webr_thread_t thr);
void webr_sleep_ms(uint32_t ms);

/* Atomic boolean (compatible with MSVC without /experimental:c11atomics) */
#if defined(_MSC_VER)
typedef struct webr_atomic_bool {
    volatile LONG value;
} webr_atomic_bool_t;

static inline void webr_atomic_bool_init(webr_atomic_bool_t *a, bool v) {
    a->value = v ? 1L : 0L;
}
static inline void webr_atomic_bool_store(webr_atomic_bool_t *a, bool v) {
    (void)InterlockedExchange(&a->value, v ? 1L : 0L);
}
static inline bool webr_atomic_bool_load(const webr_atomic_bool_t *a) {
    return InterlockedCompareExchange((volatile LONG *)&a->value, 0L, 0L) != 0L;
}
#else
typedef struct webr_atomic_bool {
    _Atomic bool value;
} webr_atomic_bool_t;

static inline void webr_atomic_bool_init(webr_atomic_bool_t *a, bool v) {
    atomic_init(&a->value, v);
}
static inline void webr_atomic_bool_store(webr_atomic_bool_t *a, bool v) {
    atomic_store_explicit(&a->value, v, memory_order_release);
}
static inline bool webr_atomic_bool_load(const webr_atomic_bool_t *a) {
    return atomic_load_explicit(&a->value, memory_order_acquire);
}
#endif

/* ==========================================================================
 * 3. Cryptographic Random Bytes (OS CSPRNG)
 * ========================================================================== */

bool webr_random_bytes(uint8_t *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_PLATFORM_H */
