/*
 * WASI preview1 + wasix_32v1 host functions for MVVM (WAMR), pass-through
 * edition: guest fds are host fds and guest paths are host paths. See
 * wasix_shim.h.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "wasm_export.h"
#include "wasm_runtime.h"
#include "wasm_shared_memory.h"
#include "wasix_shim.h"

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "the shim copies little-endian guest structs as host values"
#endif

typedef wasm_exec_env_t Env;

/* WASI errno values */
enum {
    WE_OK = 0,
    WE_AFNOSUPPORT = 5,
    WE_BADF = 8,
    WE_FAULT = 21,
    WE_INTR = 27,
    WE_INVAL = 28,
    WE_IO = 29,
    WE_NAMETOOLONG = 37,
    WE_NOENT = 44,
    WE_NOPROTOOPT = 50,
    WE_NOSYS = 52,
    WE_NOTSUP = 58,
    WE_PIPE = 64,
    WE_RANGE = 68,
};

/* rights */
#define R_FD_READ (1ULL << 1)
#define R_FD_SEEK (1ULL << 2)
#define R_FD_TELL (1ULL << 5)
#define R_FD_WRITE (1ULL << 6)
#define R_FD_READDIR (1ULL << 14)

/* filetype */
enum {
    FT_UNKNOWN = 0,
    FT_BLOCK = 1,
    FT_CHAR = 2,
    FT_DIR = 3,
    FT_REG = 4,
    FT_SOCK_DGRAM = 5,
    FT_SOCK_STREAM = 6,
    FT_SYMLINK = 7,
    FT_SOCK_RAW = 8,
    FT_SOCK_SEQPACKET = 9,
};

/* fdflags */
#define FDF_APPEND 1
#define FDF_DSYNC 2
#define FDF_NONBLOCK 4
#define FDF_RSYNC 8
#define FDF_SYNC 16

#define IOV_CAP 1024

/* ------------------------------------------------------------------ */
/* process-wide state                                                  */

static int g_argc;
static char **g_argv;
static char **g_envp;

static pthread_t g_main_thread;
static atomic_int g_main_set;
static wasm_module_inst_t g_main_inst;
static wasm_function_inst_t g_sig_func;
static atomic_ullong g_pending;
static int g_in_delivery;
static sigset_t g_handled;

static pthread_mutex_t g_tty_lock = PTHREAD_MUTEX_INITIALIZER;
static struct termios g_tty_saved;
static int g_tty_saved_valid;

static int32_t (*g_orig_thread_spawn)(Env, uint32_t);

static const int k_handled_signals[] = {
    SIGINT,  SIGTERM,   SIGHUP,  SIGQUIT, SIGUSR1, SIGUSR2,
    SIGALRM, SIGWINCH,  SIGVTALRM, SIGPROF, SIGIO, SIGPWR,
};

void
wasix_shim_set_args(int argc, char **argv, char **envp)
{
    g_argc = argc;
    g_argv = argv;
    g_envp = envp;
}

void
wasix_shim_handled_signals(sigset_t *set)
{
    sigemptyset(set);
    for (size_t i = 0; i < sizeof k_handled_signals / sizeof *k_handled_signals;
         i++)
        sigaddset(set, k_handled_signals[i]);
}

static void
on_host_signal(int sig)
{
    atomic_fetch_or(&g_pending, 1ULL << sig);
}

void
wasix_shim_install_signal_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_host_signal;
    sigfillset(&sa.sa_mask);
    /* no SA_RESTART: blocking calls on the main thread return EINTR so the
     * signal reaches the guest promptly */
    for (size_t i = 0; i < sizeof k_handled_signals / sizeof *k_handled_signals;
         i++)
        sigaction(k_handled_signals[i], &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    wasix_shim_handled_signals(&g_handled);
}

void
wasix_shim_set_main(wasm_module_inst_t inst)
{
    g_main_thread = pthread_self();
    g_main_inst = inst;
    atomic_store(&g_main_set, 1);
}

static inline int
is_main(void)
{
    return atomic_load(&g_main_set) && pthread_equal(pthread_self(), g_main_thread);
}

void
wasix_shim_restore_tty(void)
{
    pthread_mutex_lock(&g_tty_lock);
    if (g_tty_saved_valid)
        tcsetattr(0, TCSANOW, &g_tty_saved);
    pthread_mutex_unlock(&g_tty_lock);
}

static _Noreturn void
shim_exit(int code)
{
    wasix_shim_restore_tty();
    _exit(code);
}

static void
default_signal_action(int sig)
{
    switch (sig) {
        case SIGCHLD:
        case SIGWINCH:
        case SIGURG:
        case SIGCONT:
            return;
        default:
            shim_exit(128 + sig);
    }
}

/* Runs the guest's signal callback for every pending signal. Main thread
 * only, at points where the guest is blocked in a host call. */
static int
deliver_signals(Env env)
{
    if (!is_main() || g_in_delivery)
        return 0;
    unsigned long long pend = atomic_exchange(&g_pending, 0);
    if (!pend)
        return 0;
    g_in_delivery = 1;
    for (int sig = 1; sig < 64; sig++) {
        if (!(pend & (1ULL << sig)))
            continue;
        if (!g_sig_func) {
            default_signal_action(sig);
            continue;
        }
        uint32_t argv[1] = { (uint32_t)sig };
        if (!wasm_runtime_call_wasm(env, g_sig_func, 1, argv)) {
            /* the guest's default disposition for fatal signals traps */
            shim_exit(128 + sig);
        }
    }
    g_in_delivery = 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* guest memory                                                        */

typedef struct {
    uint8_t *base;
    uint64_t size;
} Mem;

static inline Mem
mem_of(Env env)
{
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    wasm_memory_inst_t m = wasm_runtime_get_default_memory(inst);
    Mem r = { NULL, 0 };
    if (m) {
        r.base = (uint8_t *)wasm_memory_get_base_address(m);
        r.size = wasm_memory_get_cur_page_count(m)
                 * (uint64_t)wasm_memory_get_bytes_per_page(m);
    }
    return r;
}

#define MEM Mem M = mem_of(env)
#define IN(off, len) ((uint64_t)(uint32_t)(off) + (uint64_t)(len) <= M.size)
#define NEED(off, len)            \
    do {                          \
        if (!IN(off, len))        \
            return WE_FAULT;       \
    } while (0)
#define P(off) (M.base + (uint32_t)(off))

static inline uint16_t ld16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t ld32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t ld64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline void st16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static inline void st32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void st64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

static uint32_t
get_str(Mem *m, uint32_t ptr, uint32_t len, char *out, size_t cap)
{
    if (len >= cap)
        return WE_NAMETOOLONG;
    if ((uint64_t)ptr + len > m->size)
        return WE_FAULT;
    memcpy(out, m->base + ptr, len);
    out[len] = 0;
    if (memchr(out, 0, len))
        return WE_INVAL;
    return WE_OK;
}

static uint32_t
get_path(Mem *m, uint32_t ptr, uint32_t len, char *out)
{
    uint32_t e = get_str(m, ptr, len, out, PATH_MAX);
    if (!e && !out[0])
        strcpy(out, ".");
    return e;
}

static int
get_iovs(Mem *m, uint32_t iovs, uint32_t n, struct iovec *out)
{
    if (n > IOV_CAP)
        n = IOV_CAP;
    if ((uint64_t)iovs + (uint64_t)n * 8 > m->size)
        return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t b = ld32(m->base + iovs + i * 8);
        uint32_t l = ld32(m->base + iovs + i * 8 + 4);
        if ((uint64_t)b + l > m->size)
            return -1;
        out[i].iov_base = m->base + b;
        out[i].iov_len = l;
    }
    return (int)n;
}

/* ------------------------------------------------------------------ */
/* conversions                                                         */

static uint32_t
werr(int e)
{
    switch (e) {
        case 0: return 0;
        case E2BIG: return 1;
        case EACCES: return 2;
        case EADDRINUSE: return 3;
        case EADDRNOTAVAIL: return 4;
        case EAFNOSUPPORT: return 5;
        case EAGAIN: return 6;
        case EALREADY: return 7;
        case EBADF: return 8;
        case EBADMSG: return 9;
        case EBUSY: return 10;
        case ECANCELED: return 11;
        case ECHILD: return 12;
        case ECONNABORTED: return 13;
        case ECONNREFUSED: return 14;
        case ECONNRESET: return 15;
        case EDEADLK: return 16;
        case EDESTADDRREQ: return 17;
        case EDOM: return 18;
        case EDQUOT: return 19;
        case EEXIST: return 20;
        case EFAULT: return 21;
        case EFBIG: return 22;
        case EHOSTUNREACH: return 23;
        case EIDRM: return 24;
        case EILSEQ: return 25;
        case EINPROGRESS: return 26;
        case EINTR: return 27;
        case EINVAL: return 28;
        case EIO: return 29;
        case EISCONN: return 30;
        case EISDIR: return 31;
        case ELOOP: return 32;
        case EMFILE: return 33;
        case EMLINK: return 34;
        case EMSGSIZE: return 35;
        case EMULTIHOP: return 36;
        case ENAMETOOLONG: return 37;
        case ENETDOWN: return 38;
        case ENETRESET: return 39;
        case ENETUNREACH: return 40;
        case ENFILE: return 41;
        case ENOBUFS: return 42;
        case ENODEV: return 43;
        case ENOENT: return 44;
        case ENOEXEC: return 45;
        case ENOLCK: return 46;
        case ENOLINK: return 47;
        case ENOMEM: return 48;
        case ENOMSG: return 49;
        case ENOPROTOOPT: return 50;
        case ENOSPC: return 51;
        case ENOSYS: return 52;
        case ENOTCONN: return 53;
        case ENOTDIR: return 54;
        case ENOTEMPTY: return 55;
        case ENOTRECOVERABLE: return 56;
        case ENOTSOCK: return 57;
        case ENOTSUP: return 58;
        case ENOTTY: return 59;
        case ENXIO: return 60;
        case EOVERFLOW: return 61;
        case EOWNERDEAD: return 62;
        case EPERM: return 63;
        case EPIPE: return 64;
        case EPROTO: return 65;
        case EPROTONOSUPPORT: return 66;
        case EPROTOTYPE: return 67;
        case ERANGE: return 68;
        case EROFS: return 69;
        case ESPIPE: return 70;
        case ESRCH: return 71;
        case ESTALE: return 72;
        case ETIMEDOUT: return 73;
        case ETXTBSY: return 74;
        case EXDEV: return 75;
        case ESHUTDOWN: return 77;
        default: return WE_IO;
    }
}

/* errno of the last failed call; EINTR on the main thread delivers the
 * pending signals first */
static uint32_t
fail(Env env)
{
    int e = errno;
    if (e == EINTR)
        deliver_signals(env);
    return werr(e);
}

static uint8_t
sock_filetype(int fd)
{
    int t = 0;
    socklen_t l = sizeof t;
    if (fd >= 0 && getsockopt(fd, SOL_SOCKET, SO_TYPE, &t, &l) == 0) {
        switch (t) {
            case SOCK_DGRAM: return FT_SOCK_DGRAM;
            case SOCK_RAW: return FT_SOCK_RAW;
            case SOCK_SEQPACKET: return FT_SOCK_SEQPACKET;
            default: break;
        }
    }
    return FT_SOCK_STREAM;
}

/* FIFOs have no WASI filetype; as character devices that keep the seek
 * rights they read as plain files to wasix-libc's isatty and libuv. */
static uint8_t
filetype_of(mode_t mode, int fd)
{
    if (S_ISREG(mode)) return FT_REG;
    if (S_ISDIR(mode)) return FT_DIR;
    if (S_ISCHR(mode)) return FT_CHAR;
    if (S_ISBLK(mode)) return FT_BLOCK;
    if (S_ISLNK(mode)) return FT_SYMLINK;
    if (S_ISFIFO(mode)) return FT_CHAR;
    if (S_ISSOCK(mode)) return sock_filetype(fd);
    return FT_UNKNOWN;
}

static uint64_t
ts_ns(struct timespec ts)
{
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void
put_filestat(uint8_t *p, const struct stat *st, int fd)
{
    memset(p, 0, 64);
    st64(p + 0, (uint64_t)st->st_dev);
    st64(p + 8, (uint64_t)st->st_ino);
    p[16] = filetype_of(st->st_mode, fd);
    st64(p + 24, (uint64_t)st->st_nlink);
    st64(p + 32, (uint64_t)st->st_size);
    st64(p + 40, ts_ns(st->st_atim));
    st64(p + 48, ts_ns(st->st_mtim));
    st64(p + 56, ts_ns(st->st_ctim));
}

static uint32_t
make_times(uint64_t atim, uint64_t mtim, uint32_t fst, struct timespec ts[2])
{
    if (((fst & 1) && (fst & 2)) || ((fst & 4) && (fst & 8)))
        return WE_INVAL;
    ts[0].tv_sec = 0;
    ts[0].tv_nsec = UTIME_OMIT;
    ts[1] = ts[0];
    if (fst & 2)
        ts[0].tv_nsec = UTIME_NOW;
    else if (fst & 1) {
        ts[0].tv_sec = (time_t)(atim / 1000000000ULL);
        ts[0].tv_nsec = (long)(atim % 1000000000ULL);
    }
    if (fst & 8)
        ts[1].tv_nsec = UTIME_NOW;
    else if (fst & 4) {
        ts[1].tv_sec = (time_t)(mtim / 1000000000ULL);
        ts[1].tv_nsec = (long)(mtim % 1000000000ULL);
    }
    return WE_OK;
}

static clockid_t
clock_of(uint32_t id, int *ok)
{
    *ok = 1;
    switch (id) {
        case 0: return CLOCK_REALTIME;
        case 1: return CLOCK_MONOTONIC;
        case 2: return CLOCK_PROCESS_CPUTIME_ID;
        case 3: return CLOCK_THREAD_CPUTIME_ID;
        default: *ok = 0; return CLOCK_REALTIME;
    }
}

static uint64_t
mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts_ns(ts);
}

/* addr_port_t (110 bytes) <-> sockaddr */
static int
addr_from_wasi(const uint8_t *a, struct sockaddr_storage *ss, socklen_t *len)
{
    memset(ss, 0, sizeof *ss);
    switch (a[0]) {
        case 1: {
            struct sockaddr_in *s = (struct sockaddr_in *)ss;
            s->sin_family = AF_INET;
            s->sin_port = htons(ld16(a + 2));
            memcpy(&s->sin_addr, a + 4, 4);
            *len = sizeof *s;
            return 0;
        }
        case 2: {
            struct sockaddr_in6 *s = (struct sockaddr_in6 *)ss;
            s->sin6_family = AF_INET6;
            s->sin6_port = htons(ld16(a + 2));
            memcpy(&s->sin6_addr, a + 4, 16);
            s->sin6_flowinfo = ((uint32_t)ld16(a + 20) << 16) | ld16(a + 22);
            s->sin6_scope_id = ((uint32_t)ld16(a + 24) << 16) | ld16(a + 26);
            *len = sizeof *s;
            return 0;
        }
        case 3: {
            struct sockaddr_un *s = (struct sockaddr_un *)ss;
            s->sun_family = AF_UNIX;
            memcpy(s->sun_path, a + 2, sizeof s->sun_path - 1);
            s->sun_path[sizeof s->sun_path - 1] = 0;
            *len = (socklen_t)(offsetof(struct sockaddr_un, sun_path)
                               + strlen(s->sun_path) + 1);
            return 0;
        }
        default:
            return -1;
    }
}

static void
addr_to_wasi(const struct sockaddr_storage *ss, socklen_t len, uint8_t *a)
{
    memset(a, 0, 110);
    if (ss->ss_family == AF_INET && len >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *s = (const struct sockaddr_in *)ss;
        a[0] = 1;
        st16(a + 2, ntohs(s->sin_port));
        memcpy(a + 4, &s->sin_addr, 4);
    }
    else if (ss->ss_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *s = (const struct sockaddr_in6 *)ss;
        a[0] = 2;
        st16(a + 2, ntohs(s->sin6_port));
        memcpy(a + 4, &s->sin6_addr, 16);
        st16(a + 20, (uint16_t)(s->sin6_flowinfo >> 16));
        st16(a + 22, (uint16_t)s->sin6_flowinfo);
        st16(a + 24, (uint16_t)(s->sin6_scope_id >> 16));
        st16(a + 26, (uint16_t)s->sin6_scope_id);
    }
    else if (ss->ss_family == AF_UNIX) {
        const struct sockaddr_un *s = (const struct sockaddr_un *)ss;
        size_t n = len > offsetof(struct sockaddr_un, sun_path)
                       ? len - offsetof(struct sockaddr_un, sun_path)
                       : 0;
        if (n > 107)
            n = 107;
        a[0] = 3;
        memcpy(a + 2, s->sun_path, n);
    }
}

/* ------------------------------------------------------------------ */
/* wasi_snapshot_preview1: args, environment, clocks, random           */

static uint32_t
strings_sizes(Env env, char **v, int count, uint32_t count_p, uint32_t size_p)
{
    MEM;
    NEED(count_p, 4);
    NEED(size_p, 4);
    uint64_t sz = 0;
    for (int i = 0; i < count; i++)
        sz += strlen(v[i]) + 1;
    st32(P(count_p), (uint32_t)count);
    st32(P(size_p), (uint32_t)sz);
    return WE_OK;
}

static uint32_t
strings_get(Env env, char **v, int count, uint32_t ptrs, uint32_t buf)
{
    MEM;
    NEED(ptrs, (uint64_t)count * 4);
    uint32_t off = 0;
    for (int i = 0; i < count; i++) {
        size_t l = strlen(v[i]) + 1;
        NEED(buf + off, l);
        memcpy(P(buf + off), v[i], l);
        st32(P(ptrs + i * 4), buf + off);
        off += (uint32_t)l;
    }
    return WE_OK;
}

static int
env_count(void)
{
    int n = 0;
    while (g_envp && g_envp[n])
        n++;
    return n;
}

static uint32_t
args_sizes_get(Env env, uint32_t c, uint32_t s)
{
    return strings_sizes(env, g_argv, g_argc, c, s);
}

static uint32_t
args_get(Env env, uint32_t p, uint32_t b)
{
    return strings_get(env, g_argv, g_argc, p, b);
}

static uint32_t
environ_sizes_get(Env env, uint32_t c, uint32_t s)
{
    return strings_sizes(env, g_envp, env_count(), c, s);
}

static uint32_t
environ_get(Env env, uint32_t p, uint32_t b)
{
    return strings_get(env, g_envp, env_count(), p, b);
}

static uint32_t
clock_res_get(Env env, uint32_t id, uint32_t res_p)
{
    MEM;
    int ok;
    struct timespec ts;
    clockid_t c = clock_of(id, &ok);
    if (!ok)
        return WE_INVAL;
    NEED(res_p, 8);
    if (clock_getres(c, &ts))
        return werr(errno);
    st64(P(res_p), ts_ns(ts));
    return WE_OK;
}

static uint32_t
clock_time_get(Env env, uint32_t id, uint64_t precision, uint32_t time_p)
{
    MEM;
    int ok;
    struct timespec ts;
    clockid_t c = clock_of(id, &ok);
    (void)precision;
    if (!ok)
        return WE_INVAL;
    NEED(time_p, 8);
    if (clock_gettime(c, &ts))
        return werr(errno);
    st64(P(time_p), ts_ns(ts));
    return WE_OK;
}

static uint32_t
random_get(Env env, uint32_t buf, uint32_t len)
{
    MEM;
    NEED(buf, len);
    uint8_t *p = P(buf);
    while (len) {
        ssize_t n = getrandom(p, len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return werr(errno);
        }
        p += n;
        len -= (uint32_t)n;
    }
    return WE_OK;
}

static void
proc_exit(Env env, uint32_t code)
{
    (void)env;
    shim_exit((int)code);
}

static uint32_t
sched_yield_w(Env env)
{
    deliver_signals(env);
    sched_yield();
    return WE_OK;
}

/* ------------------------------------------------------------------ */
/* file descriptors                                                    */

static uint32_t
fd_advise(Env env, uint32_t fd, uint64_t off, uint64_t len, uint32_t advice)
{
    static const int map[] = { POSIX_FADV_NORMAL,   POSIX_FADV_SEQUENTIAL,
                               POSIX_FADV_RANDOM,   POSIX_FADV_WILLNEED,
                               POSIX_FADV_DONTNEED, POSIX_FADV_NOREUSE };
    (void)env;
    if (advice > 5)
        return WE_INVAL;
    int r = posix_fadvise((int)fd, (off_t)off, (off_t)len, map[advice]);
    return r == ESPIPE ? WE_OK : werr(r);
}

static uint32_t
fd_close(Env env, uint32_t fd)
{
    (void)env;
    if (fd == WASIX_PREOPEN_FD)
        return WE_OK;
    if (close((int)fd) && errno != EINTR)
        return werr(errno);
    return WE_OK;
}

static uint32_t
fd_fdstat_get(Env env, uint32_t fd, uint32_t buf)
{
    MEM;
    struct stat st;
    NEED(buf, 24);
    if (fstat((int)fd, &st))
        return werr(errno);
    int fl = fcntl((int)fd, F_GETFL);
    if (fl < 0)
        return werr(errno);
    uint8_t ft = filetype_of(st.st_mode, (int)fd);
    uint16_t flags = 0;
    if (fl & O_APPEND) flags |= FDF_APPEND;
    if (fl & O_NONBLOCK) flags |= FDF_NONBLOCK;
    if ((fl & O_SYNC) == O_SYNC) flags |= FDF_SYNC;
    else if (fl & O_DSYNC) flags |= FDF_DSYNC;
    uint64_t rights = ~0ULL;
    int acc = fl & O_ACCMODE;
    if (acc == O_WRONLY)
        rights &= ~(R_FD_READ | R_FD_READDIR);
    else if (acc == O_RDONLY)
        rights &= ~R_FD_WRITE;
    if (S_ISCHR(st.st_mode) && isatty((int)fd))
        rights &= ~(R_FD_SEEK | R_FD_TELL);
    uint8_t *p = P(buf);
    memset(p, 0, 24);
    p[0] = ft;
    st16(p + 2, flags);
    st64(p + 8, rights);
    st64(p + 16, ~0ULL);
    return WE_OK;
}

static uint32_t
fd_fdstat_set_flags(Env env, uint32_t fd, uint32_t flags)
{
    (void)env;
    int fl = fcntl((int)fd, F_GETFL);
    if (fl < 0)
        return werr(errno);
    fl &= ~(O_APPEND | O_NONBLOCK);
    if (flags & FDF_APPEND) fl |= O_APPEND;
    if (flags & FDF_NONBLOCK) fl |= O_NONBLOCK;
    if (fcntl((int)fd, F_SETFL, fl))
        return werr(errno);
    return WE_OK;
}

static uint32_t
fd_filestat_get(Env env, uint32_t fd, uint32_t buf)
{
    MEM;
    struct stat st;
    NEED(buf, 64);
    if (fstat((int)fd, &st))
        return werr(errno);
    put_filestat(P(buf), &st, (int)fd);
    return WE_OK;
}

static uint32_t
fd_filestat_set_size(Env env, uint32_t fd, uint64_t size)
{
    (void)env;
    if (ftruncate((int)fd, (off_t)size))
        return werr(errno);
    return WE_OK;
}

static uint32_t
fd_filestat_set_times(Env env, uint32_t fd, uint64_t atim, uint64_t mtim,
                      uint32_t fst)
{
    struct timespec ts[2];
    uint32_t e = make_times(atim, mtim, fst, ts);
    (void)env;
    if (e)
        return e;
    if (futimens((int)fd, ts))
        return werr(errno);
    return WE_OK;
}

static uint32_t
fd_pread(Env env, uint32_t fd, uint32_t iovs, uint32_t n, uint64_t off,
         uint32_t nread_p)
{
    MEM;
    struct iovec iov[IOV_CAP];
    NEED(nread_p, 4);
    int cnt = get_iovs(&M, iovs, n, iov);
    if (cnt < 0)
        return WE_FAULT;
    ssize_t r = preadv((int)fd, iov, cnt, (off_t)off);
    if (r < 0)
        return fail(env);
    st32(P(nread_p), (uint32_t)r);
    return WE_OK;
}

static uint32_t
fd_pwrite(Env env, uint32_t fd, uint32_t iovs, uint32_t n, uint64_t off,
          uint32_t nw_p)
{
    MEM;
    struct iovec iov[IOV_CAP];
    NEED(nw_p, 4);
    int cnt = get_iovs(&M, iovs, n, iov);
    if (cnt < 0)
        return WE_FAULT;
    ssize_t r = pwritev((int)fd, iov, cnt, (off_t)off);
    if (r < 0)
        return fail(env);
    st32(P(nw_p), (uint32_t)r);
    return WE_OK;
}

static uint32_t
fd_read(Env env, uint32_t fd, uint32_t iovs, uint32_t n, uint32_t nread_p)
{
    MEM;
    struct iovec iov[IOV_CAP];
    NEED(nread_p, 4);
    int cnt = get_iovs(&M, iovs, n, iov);
    if (cnt < 0)
        return WE_FAULT;
    ssize_t r = readv((int)fd, iov, cnt);
    if (r < 0)
        return fail(env);
    st32(P(nread_p), (uint32_t)r);
    return WE_OK;
}

static uint32_t
fd_write(Env env, uint32_t fd, uint32_t iovs, uint32_t n, uint32_t nw_p)
{
    MEM;
    struct iovec iov[IOV_CAP];
    NEED(nw_p, 4);
    int cnt = get_iovs(&M, iovs, n, iov);
    if (cnt < 0)
        return WE_FAULT;
    ssize_t r = writev((int)fd, iov, cnt);
    if (r < 0)
        return fail(env);
    st32(P(nw_p), (uint32_t)r);
    return WE_OK;
}

static uint32_t
fd_prestat_get(Env env, uint32_t fd, uint32_t buf)
{
    MEM;
    if (fd != WASIX_PREOPEN_FD)
        return WE_BADF;
    NEED(buf, 8);
    memset(P(buf), 0, 8);
    st32(P(buf + 4), 1);
    return WE_OK;
}

static uint32_t
fd_prestat_dir_name(Env env, uint32_t fd, uint32_t path, uint32_t len)
{
    MEM;
    if (fd != WASIX_PREOPEN_FD)
        return WE_BADF;
    if (len < 1)
        return WE_NAMETOOLONG;
    NEED(path, 1);
    *P(path) = '/';
    return WE_OK;
}

static uint8_t
dirent_type(unsigned char t)
{
    switch (t) {
        case DT_BLK: return FT_BLOCK;
        case DT_CHR: return FT_CHAR;
        case DT_DIR: return FT_DIR;
        case DT_REG: return FT_REG;
        case DT_LNK: return FT_SYMLINK;
        case DT_SOCK: return FT_SOCK_STREAM;
        case DT_FIFO: return FT_CHAR;
        default: return FT_UNKNOWN;
    }
}

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

static uint32_t
fd_readdir(Env env, uint32_t fd, uint32_t buf, uint32_t buf_len,
           uint64_t cookie, uint32_t used_p)
{
    MEM;
    static _Thread_local char tmp[32768] __attribute__((aligned(8)));
    NEED(buf, buf_len);
    NEED(used_p, 4);
    if (lseek((int)fd, (off_t)cookie, SEEK_SET) < 0)
        return werr(errno);
    uint32_t used = 0;
    while (used < buf_len) {
        long n = syscall(SYS_getdents64, (int)fd, tmp, sizeof tmp);
        if (n < 0)
            return werr(errno);
        if (n == 0)
            break;
        for (long off = 0; off < n && used < buf_len;) {
            struct linux_dirent64 *d = (struct linux_dirent64 *)(tmp + off);
            off += d->d_reclen;
            uint32_t namlen = (uint32_t)strlen(d->d_name);
            uint8_t ent[24];
            memset(ent, 0, sizeof ent);
            st64(ent, (uint64_t)d->d_off);
            st64(ent + 8, d->d_ino);
            st32(ent + 16, namlen);
            ent[20] = dirent_type(d->d_type);
            uint32_t c = buf_len - used < 24 ? buf_len - used : 24;
            memcpy(P(buf + used), ent, c);
            used += c;
            c = buf_len - used < namlen ? buf_len - used : namlen;
            memcpy(P(buf + used), d->d_name, c);
            used += c;
        }
    }
    st32(P(used_p), used);
    return WE_OK;
}

static uint32_t
fd_renumber(Env env, uint32_t from, uint32_t to)
{
    (void)env;
    if (to == WASIX_PREOPEN_FD)
        return WE_NOTSUP;
    /* wasix-libc's dup2 is fd_renumber: the source stays open */
    if (from != to && dup2((int)from, (int)to) < 0)
        return werr(errno);
    return WE_OK;
}

static uint32_t
fd_seek(Env env, uint32_t fd, int64_t off, uint32_t whence, uint32_t new_p)
{
    MEM;
    NEED(new_p, 8);
    if (whence > 2)
        return WE_INVAL;
    off_t r = lseek((int)fd, (off_t)off,
                    whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0)
        return werr(errno);
    st64(P(new_p), (uint64_t)r);
    return WE_OK;
}

static uint32_t
fd_sync(Env env, uint32_t fd)
{
    (void)env;
    if (fsync((int)fd))
        return werr(errno);
    return WE_OK;
}

static uint32_t
fd_tell(Env env, uint32_t fd, uint32_t off_p)
{
    MEM;
    NEED(off_p, 8);
    off_t r = lseek((int)fd, 0, SEEK_CUR);
    if (r < 0)
        return werr(errno);
    st64(P(off_p), (uint64_t)r);
    return WE_OK;
}

/* ------------------------------------------------------------------ */
/* paths                                                               */

#define PATH_ARG(name, ptr, len)                    \
    char name[PATH_MAX];                            \
    do {                                            \
        uint32_t e_ = get_path(&M, ptr, len, name); \
        if (e_)                                     \
            return e_;                              \
    } while (0)

static uint32_t
path_create_directory(Env env, uint32_t fd, uint32_t p, uint32_t l)
{
    MEM;
    PATH_ARG(path, p, l);
    if (mkdirat((int)fd, path, 0777))
        return werr(errno);
    return WE_OK;
}

static uint32_t
path_remove_directory(Env env, uint32_t fd, uint32_t p, uint32_t l)
{
    MEM;
    PATH_ARG(path, p, l);
    if (unlinkat((int)fd, path, AT_REMOVEDIR))
        return werr(errno);
    return WE_OK;
}

static uint32_t
path_unlink_file(Env env, uint32_t fd, uint32_t p, uint32_t l)
{
    MEM;
    PATH_ARG(path, p, l);
    if (unlinkat((int)fd, path, 0))
        return werr(errno);
    return WE_OK;
}

static uint32_t
path_filestat_get(Env env, uint32_t fd, uint32_t flags, uint32_t p, uint32_t l,
                  uint32_t buf)
{
    MEM;
    struct stat st;
    PATH_ARG(path, p, l);
    NEED(buf, 64);
    if (fstatat((int)fd, path, &st, (flags & 1) ? 0 : AT_SYMLINK_NOFOLLOW))
        return werr(errno);
    put_filestat(P(buf), &st, -1);
    return WE_OK;
}

static uint32_t
path_filestat_set_times(Env env, uint32_t fd, uint32_t flags, uint32_t p,
                        uint32_t l, uint64_t atim, uint64_t mtim, uint32_t fst)
{
    MEM;
    struct timespec ts[2];
    PATH_ARG(path, p, l);
    uint32_t e = make_times(atim, mtim, fst, ts);
    if (e)
        return e;
    if (utimensat((int)fd, path, ts, (flags & 1) ? 0 : AT_SYMLINK_NOFOLLOW))
        return werr(errno);
    return WE_OK;
}

static uint32_t
path_link(Env env, uint32_t ofd, uint32_t oflags, uint32_t op, uint32_t ol,
          uint32_t nfd, uint32_t np, uint32_t nl)
{
    MEM;
    PATH_ARG(from, op, ol);
    PATH_ARG(to, np, nl);
    if (linkat((int)ofd, from, (int)nfd, to, (oflags & 1) ? AT_SYMLINK_FOLLOW : 0))
        return werr(errno);
    return WE_OK;
}

static uint32_t
path_readlink(Env env, uint32_t fd, uint32_t p, uint32_t l, uint32_t buf,
              uint32_t buf_len, uint32_t used_p)
{
    MEM;
    char out[PATH_MAX];
    PATH_ARG(path, p, l);
    NEED(buf, buf_len);
    NEED(used_p, 4);
    ssize_t n = readlinkat((int)fd, path, out, sizeof out);
    if (n < 0)
        return werr(errno);
    if ((uint64_t)n > buf_len)
        n = buf_len;
    memcpy(P(buf), out, (size_t)n);
    st32(P(used_p), (uint32_t)n);
    return WE_OK;
}

static uint32_t
path_rename(Env env, uint32_t ofd, uint32_t op, uint32_t ol, uint32_t nfd,
            uint32_t np, uint32_t nl)
{
    MEM;
    PATH_ARG(from, op, ol);
    PATH_ARG(to, np, nl);
    if (renameat((int)ofd, from, (int)nfd, to))
        return werr(errno);
    return WE_OK;
}

static uint32_t
path_symlink(Env env, uint32_t op, uint32_t ol, uint32_t fd, uint32_t np,
             uint32_t nl)
{
    MEM;
    char target[PATH_MAX];
    uint32_t e = get_str(&M, op, ol, target, sizeof target);
    if (e)
        return e;
    PATH_ARG(link, np, nl);
    if (symlinkat(target, (int)fd, link))
        return werr(errno);
    return WE_OK;
}

static uint32_t
path_open2(Env env, uint32_t fd, uint32_t dirflags, uint32_t p, uint32_t l,
           uint32_t oflags, uint64_t rights, uint64_t rights_inh,
           uint32_t fdflags, uint32_t fdflagsext, uint32_t ret_p)
{
    MEM;
    (void)rights_inh;
    PATH_ARG(path, p, l);
    NEED(ret_p, 4);
    int rd = (rights & R_FD_READ) != 0, wr = (rights & R_FD_WRITE) != 0;
    int fl = O_NOCTTY | (rd && wr ? O_RDWR : wr ? O_WRONLY : O_RDONLY);
    if (oflags & 1) fl |= O_CREAT;
    if (oflags & 2) fl |= O_DIRECTORY;
    if (oflags & 4) fl |= O_EXCL;
    if (oflags & 8) fl |= O_TRUNC;
    if (fdflags & FDF_APPEND) fl |= O_APPEND;
    if (fdflags & FDF_DSYNC) fl |= O_DSYNC;
    if (fdflags & FDF_NONBLOCK) fl |= O_NONBLOCK;
    if (fdflags & FDF_RSYNC) fl |= O_RSYNC;
    if (fdflags & FDF_SYNC) fl |= O_SYNC;
    if (fdflagsext & 1) fl |= O_CLOEXEC;
    if (!(dirflags & 1)) fl |= O_NOFOLLOW;
    int nfd = openat((int)fd, path, fl, 0666);
    if (nfd < 0 && errno == EISDIR && !(fl & (O_CREAT | O_TRUNC))) {
        fl = (fl & ~O_ACCMODE) | O_RDONLY;
        nfd = openat((int)fd, path, fl, 0666);
    }
    if (nfd < 0)
        return fail(env);
    st32(P(ret_p), (uint32_t)nfd);
    return WE_OK;
}

/* ------------------------------------------------------------------ */
/* poll_oneoff                                                         */

/* ppoll that lets the guest main thread take pending signals without a
 * wakeup race: the handled signals are blocked while the pending mask is
 * checked and unblocked atomically by ppoll itself. */
static int
poll_with_signals(struct pollfd *fds, nfds_t n, const struct timespec *ts)
{
    if (!is_main())
        return ppoll(fds, n, ts, NULL);
    sigset_t old;
    pthread_sigmask(SIG_BLOCK, &g_handled, &old);
    if (atomic_load(&g_pending)) {
        pthread_sigmask(SIG_SETMASK, &old, NULL);
        errno = EINTR;
        return -1;
    }
    int r = ppoll(fds, n, ts, &old);
    int e = errno;
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    errno = e;
    return r;
}

static uint64_t
readable_bytes(int fd)
{
    int n = 0;
    if (ioctl(fd, FIONREAD, &n) == 0 && n > 0)
        return (uint64_t)n;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        off_t pos = lseek(fd, 0, SEEK_CUR);
        if (pos >= 0 && st.st_size > pos)
            return (uint64_t)(st.st_size - pos);
    }
    return 0;
}

static uint32_t
sock_error(int fd)
{
    int e = 0;
    socklen_t l = sizeof e;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &l) == 0 && e)
        return werr(e);
    return WE_IO;
}

static uint32_t
poll_oneoff(Env env, uint32_t in, uint32_t out, uint32_t nsubs,
            uint32_t nevents_p)
{
    MEM;
    if (nsubs == 0)
        return WE_INVAL;
    NEED(in, (uint64_t)nsubs * 48);
    NEED(out, (uint64_t)nsubs * 32);
    NEED(nevents_p, 4);

    struct pollfd sfds[16];
    uint32_t sidx[16];
    int64_t srel[16];
    struct pollfd *fds = sfds;
    uint32_t *idx = sidx;
    int64_t *rel = srel;
    if (nsubs > 16) {
        fds = malloc(sizeof *fds * nsubs);
        idx = malloc(sizeof *idx * nsubs);
        rel = malloc(sizeof *rel * nsubs);
        if (!fds || !idx || !rel) {
            free(fds);
            free(idx);
            free(rel);
            return werr(ENOMEM);
        }
    }

    uint32_t nev = 0, nfds = 0, result = WE_OK;
    int64_t min_rel = -1;
    uint8_t *outp = P(out);

    for (uint32_t i = 0; i < nsubs; i++) {
        const uint8_t *s = P(in + i * 48);
        uint8_t tag = s[8];
        rel[i] = -1;
        if (tag == 0) {
            int ok;
            uint32_t id = ld32(s + 16);
            uint64_t timeout = ld64(s + 24);
            uint16_t flags = ld16(s + 40);
            clockid_t c = clock_of(id, &ok);
            if (!ok) {
                uint8_t *e = outp + nev++ * 32;
                memset(e, 0, 32);
                memcpy(e, s, 8);
                st16(e + 8, WE_INVAL);
                e[10] = 0;
                continue;
            }
            int64_t r = (int64_t)(timeout > INT64_MAX ? INT64_MAX : timeout);
            if (flags & 1) {
                struct timespec now;
                clock_gettime(c, &now);
                uint64_t n = ts_ns(now);
                r = timeout > n ? (int64_t)(timeout - n) : 0;
            }
            rel[i] = r;
            if (min_rel < 0 || r < min_rel)
                min_rel = r;
        }
        else if (tag == 1 || tag == 2) {
            fds[nfds].fd = (int)ld32(s + 16);
            fds[nfds].events = tag == 1 ? POLLIN : POLLOUT;
            fds[nfds].revents = 0;
            idx[nfds++] = i;
        }
        else {
            uint8_t *e = outp + nev++ * 32;
            memset(e, 0, 32);
            memcpy(e, s, 8);
            st16(e + 8, WE_INVAL);
            e[10] = tag;
        }
    }

    if (nev) {
        /* invalid subscriptions complete immediately */
        if (min_rel != 0)
            min_rel = 0;
    }

    struct timespec ts, *tsp = NULL;
    if (min_rel >= 0) {
        ts.tv_sec = (time_t)(min_rel / 1000000000LL);
        ts.tv_nsec = (long)(min_rel % 1000000000LL);
        tsp = &ts;
    }
    uint64_t start = mono_ns();
    int r = poll_with_signals(fds, nfds, tsp);
    if (r < 0) {
        int e = errno;
        if (e == EINTR) {
            deliver_signals(env);
            result = WE_INTR;
        }
        else
            result = werr(e);
        goto done;
    }
    uint64_t elapsed = mono_ns() - start;

    for (uint32_t k = 0; k < nfds; k++) {
        short re = fds[k].revents;
        if (!re)
            continue;
        const uint8_t *s = P(in + idx[k] * 48);
        uint8_t *e = outp + nev++ * 32;
        uint8_t tag = s[8];
        memset(e, 0, 32);
        memcpy(e, s, 8);
        e[10] = tag;
        if (re & POLLNVAL) {
            st16(e + 8, WE_BADF);
            continue;
        }
        if (tag == 1) {
            if ((re & POLLERR) && !(re & POLLIN))
                st16(e + 8, (uint16_t)sock_error(fds[k].fd));
            else
                st64(e + 16, readable_bytes(fds[k].fd));
        }
        else {
            if ((re & POLLHUP) && !(re & POLLOUT))
                st16(e + 8, WE_PIPE);
            else if ((re & POLLERR) && !(re & POLLOUT))
                st16(e + 8, (uint16_t)sock_error(fds[k].fd));
        }
        if (re & POLLHUP)
            st16(e + 24, 1);
    }

    int fired_clock = 0;
    for (uint32_t i = 0; i < nsubs; i++) {
        if (rel[i] < 0 || (uint64_t)rel[i] > elapsed)
            continue;
        const uint8_t *s = P(in + i * 48);
        uint8_t *e = outp + nev++ * 32;
        memset(e, 0, 32);
        memcpy(e, s, 8);
        fired_clock = 1;
    }
    if (r == 0 && !fired_clock && min_rel >= 0) {
        /* the poll timed out a hair early by our clock: fire the nearest */
        for (uint32_t i = 0; i < nsubs; i++) {
            if (rel[i] == min_rel) {
                uint8_t *e = outp + nev++ * 32;
                memset(e, 0, 32);
                memcpy(e, P(in + i * 48), 8);
                break;
            }
        }
    }
    st32(P(nevents_p), nev);

done:
    if (fds != sfds) {
        free(fds);
        free(idx);
        free(rel);
    }
    return result;
}

/* ------------------------------------------------------------------ */
/* sockets (preview1 part)                                             */

static int
recv_flags(uint32_t ri)
{
    int f = 0;
    if (ri & 1) f |= MSG_PEEK;
    if (ri & 2) f |= MSG_WAITALL;
    if (ri & 8) f |= MSG_DONTWAIT;
    return f;
}

static uint32_t
do_recv(Env env, uint32_t fd, uint32_t iovs, uint32_t n, uint32_t ri,
        uint32_t len_p, uint32_t flags_p, uint32_t addr_p)
{
    MEM;
    struct iovec iov[IOV_CAP];
    struct sockaddr_storage ss;
    NEED(len_p, 4);
    NEED(flags_p, 2);
    if (addr_p)
        NEED(addr_p, 110);
    int cnt = get_iovs(&M, iovs, n, iov);
    if (cnt < 0)
        return WE_FAULT;
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    memset(&ss, 0, sizeof ss);
    mh.msg_iov = iov;
    mh.msg_iovlen = (size_t)cnt;
    if (addr_p) {
        mh.msg_name = &ss;
        mh.msg_namelen = sizeof ss;
    }
    ssize_t r = recvmsg((int)fd, &mh, recv_flags(ri));
    if (r < 0)
        return fail(env);
    st32(P(len_p), (uint32_t)r);
    st16(P(flags_p), (mh.msg_flags & MSG_TRUNC) ? 1 : 0);
    if (addr_p)
        addr_to_wasi(&ss, mh.msg_namelen, P(addr_p));
    return WE_OK;
}

static uint32_t
do_send(Env env, uint32_t fd, uint32_t iovs, uint32_t n, uint32_t si,
        uint32_t addr_p, uint32_t len_p)
{
    MEM;
    struct iovec iov[IOV_CAP];
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    NEED(len_p, 4);
    int cnt = get_iovs(&M, iovs, n, iov);
    if (cnt < 0)
        return WE_FAULT;
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = iov;
    mh.msg_iovlen = (size_t)cnt;
    if (addr_p) {
        NEED(addr_p, 110);
        if (addr_from_wasi(P(addr_p), &ss, &sl) == 0) {
            mh.msg_name = &ss;
            mh.msg_namelen = sl;
        }
    }
    ssize_t r = sendmsg((int)fd, &mh, MSG_NOSIGNAL | ((si & 1) ? MSG_DONTWAIT : 0));
    if (r < 0)
        return fail(env);
    st32(P(len_p), (uint32_t)r);
    return WE_OK;
}

static uint32_t
sock_recv(Env env, uint32_t fd, uint32_t iovs, uint32_t n, uint32_t ri,
          uint32_t len_p, uint32_t flags_p)
{
    return do_recv(env, fd, iovs, n, ri, len_p, flags_p, 0);
}

static uint32_t
sock_send(Env env, uint32_t fd, uint32_t iovs, uint32_t n, uint32_t si,
          uint32_t len_p)
{
    return do_send(env, fd, iovs, n, si, 0, len_p);
}

static uint32_t
sock_shutdown(Env env, uint32_t fd, uint32_t how)
{
    (void)env;
    int h;
    switch (how & 3) {
        case 1: h = SHUT_RD; break;
        case 2: h = SHUT_WR; break;
        case 3: h = SHUT_RDWR; break;
        default: return WE_INVAL;
    }
    if (shutdown((int)fd, h))
        return werr(errno);
    return WE_OK;
}

/* ------------------------------------------------------------------ */
/* wasix_32v1: descriptors, cwd, tty                                   */

static uint32_t
fd_dup(Env env, uint32_t fd, uint32_t ret_p)
{
    MEM;
    NEED(ret_p, 4);
    int r = dup((int)fd);
    if (r < 0)
        return werr(errno);
    st32(P(ret_p), (uint32_t)r);
    return WE_OK;
}

static uint32_t
fd_dup2(Env env, uint32_t fd, uint32_t min_fd, uint32_t cloexec, uint32_t ret_p)
{
    MEM;
    NEED(ret_p, 4);
    int r = fcntl((int)fd, cloexec ? F_DUPFD_CLOEXEC : F_DUPFD, (int)min_fd);
    if (r < 0)
        return werr(errno);
    st32(P(ret_p), (uint32_t)r);
    return WE_OK;
}

static uint32_t
fd_pipe(Env env, uint32_t r0_p, uint32_t r1_p)
{
    MEM;
    int fds[2];
    NEED(r0_p, 4);
    NEED(r1_p, 4);
    if (pipe(fds))
        return werr(errno);
    st32(P(r0_p), (uint32_t)fds[0]);
    st32(P(r1_p), (uint32_t)fds[1]);
    return WE_OK;
}

static uint32_t
fd_fdflags_get(Env env, uint32_t fd, uint32_t ret_p)
{
    MEM;
    NEED(ret_p, 2);
    int f = fcntl((int)fd, F_GETFD);
    if (f < 0)
        return werr(errno);
    st16(P(ret_p), (f & FD_CLOEXEC) ? 1 : 0);
    return WE_OK;
}

static uint32_t
fd_fdflags_set(Env env, uint32_t fd, uint32_t flags)
{
    (void)env;
    if (fcntl((int)fd, F_SETFD, (flags & 1) ? FD_CLOEXEC : 0))
        return werr(errno);
    return WE_OK;
}

static uint32_t
getcwd_w(Env env, uint32_t buf, uint32_t len_p)
{
    MEM;
    char cwd[PATH_MAX];
    NEED(len_p, 4);
    if (!getcwd(cwd, sizeof cwd))
        return werr(errno);
    uint32_t n = (uint32_t)strlen(cwd);
    uint32_t max = ld32(P(len_p));
    if (max < n + 1) {
        st32(P(len_p), n + 1);
        return WE_RANGE;
    }
    NEED(buf, n + 1);
    memcpy(P(buf), cwd, n + 1);
    st32(P(len_p), n);
    return WE_OK;
}

static uint32_t
chdir_w(Env env, uint32_t p, uint32_t l)
{
    MEM;
    PATH_ARG(path, p, l);
    if (chdir(path))
        return werr(errno);
    return WE_OK;
}

static uint32_t
tty_get(Env env, uint32_t p_)
{
    MEM;
    NEED(p_, 24);
    struct winsize ws;
    memset(&ws, 0, sizeof ws);
    if (ioctl(1, TIOCGWINSZ, &ws) && ioctl(0, TIOCGWINSZ, &ws)
        && ioctl(2, TIOCGWINSZ, &ws))
        memset(&ws, 0, sizeof ws);
    uint8_t *p = P(p_);
    memset(p, 0, 24);
    st32(p + 0, ws.ws_col ? ws.ws_col : 80);
    st32(p + 4, ws.ws_row ? ws.ws_row : 24);
    st32(p + 8, ws.ws_xpixel);
    st32(p + 12, ws.ws_ypixel);
    p[16] = isatty(0) ? 1 : 0;
    p[17] = isatty(1) ? 1 : 0;
    p[18] = isatty(2) ? 1 : 0;
    struct termios t;
    if (tcgetattr(0, &t) == 0) {
        p[19] = (t.c_lflag & ECHO) ? 1 : 0;
        p[20] = (t.c_lflag & ICANON) ? 1 : 0;
    }
    else {
        p[19] = 1;
        p[20] = 1;
    }
    p[21] = 1;
    return WE_OK;
}

static uint32_t
tty_set(Env env, uint32_t p_)
{
    MEM;
    NEED(p_, 24);
    const uint8_t *p = P(p_);
    int echo = p[19] != 0, line = p[20] != 0;
    struct termios t;
    if (!isatty(0) || tcgetattr(0, &t))
        return WE_OK;
    pthread_mutex_lock(&g_tty_lock);
    if (!g_tty_saved_valid) {
        g_tty_saved = t;
        g_tty_saved_valid = 1;
    }
    if (line) {
        t.c_iflag = g_tty_saved.c_iflag;
        t.c_lflag = g_tty_saved.c_lflag;
        memcpy(t.c_cc, g_tty_saved.c_cc, sizeof t.c_cc);
    }
    else {
        t.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
        t.c_lflag &= ~(tcflag_t)(ICANON | IEXTEN | ISIG);
        t.c_cflag |= CS8;
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
    }
    if (echo)
        t.c_lflag |= ECHO;
    else
        t.c_lflag &= ~(tcflag_t)ECHO;
    int r = tcsetattr(0, TCSANOW, &t);
    pthread_mutex_unlock(&g_tty_lock);
    return r ? werr(errno) : WE_OK;
}

/* ------------------------------------------------------------------ */
/* wasix_32v1: process, signals, threads                               */

static void
callback_signal(Env env, uint32_t p, uint32_t l)
{
    Mem M = mem_of(env);
    char name[256];
    if (get_str(&M, p, l, name, sizeof name))
        return;
    wasm_module_inst_t inst = g_main_inst ? g_main_inst : wasm_runtime_get_module_inst(env);
    g_sig_func = wasm_runtime_lookup_function(inst, name);
}

static uint32_t
thread_parallelism(Env env, uint32_t ret_p)
{
    MEM;
    NEED(ret_p, 4);
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    st32(P(ret_p), n > 0 ? (uint32_t)n : 1);
    return WE_OK;
}

static void
raise_in_guest(Env env, uint32_t sig)
{
    if (sig == SIGKILL || sig == SIGSTOP)
        shim_exit(128 + (int)sig);
    if (sig == 0 || sig >= 64)
        return;
    atomic_fetch_or(&g_pending, 1ULL << sig);
    deliver_signals(env);
}

static uint32_t
thread_signal(Env env, uint32_t tid, uint32_t sig)
{
    (void)tid;
    raise_in_guest(env, sig);
    return WE_OK;
}

static uint32_t
proc_signal(Env env, uint32_t pid, uint32_t sig)
{
    if (pid == 0 || (pid_t)pid == getpid()) {
        raise_in_guest(env, sig);
        return WE_OK;
    }
    if (kill((pid_t)pid, (int)sig))
        return werr(errno);
    return WE_OK;
}

static uint32_t
proc_id(Env env, uint32_t ret_p)
{
    MEM;
    NEED(ret_p, 4);
    st32(P(ret_p), (uint32_t)getpid());
    return WE_OK;
}

static uint32_t
proc_parent(Env env, uint32_t pid, uint32_t ret_p)
{
    MEM;
    NEED(ret_p, 4);
    if ((pid_t)pid == getpid()) {
        st32(P(ret_p), (uint32_t)getppid());
        return WE_OK;
    }
    char path[64], buf[512];
    snprintf(path, sizeof path, "/proc/%u/stat", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return werr(errno);
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0)
        return WE_IO;
    buf[n] = 0;
    char *rp = strrchr(buf, ')');
    int ppid = 0;
    char state;
    if (!rp || sscanf(rp + 1, " %c %d", &state, &ppid) != 2)
        return WE_IO;
    st32(P(ret_p), (uint32_t)ppid);
    return WE_OK;
}

static uint32_t
proc_signals_get(Env env, uint32_t buf)
{
    (void)env;
    (void)buf;
    return WE_OK;
}

static uint32_t
proc_signals_sizes_get(Env env, uint32_t ret_p)
{
    MEM;
    NEED(ret_p, 4);
    st32(P(ret_p), 0);
    return WE_OK;
}

static uint32_t
proc_exec3(Env env, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e,
           uint32_t f, uint32_t g, uint32_t h, uint32_t i)
{
    (void)env; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g;
    (void)h; (void)i;
    return WE_NOSYS;
}

static uint32_t
futex_wait(Env env, uint32_t addr, uint32_t expected, uint32_t timeout_p,
           uint32_t woken_p)
{
    MEM;
    if (addr & 3)
        return WE_INVAL;
    NEED(addr, 4);
    NEED(woken_p, 1);
    int64_t left = -1;
    if (timeout_p) {
        NEED(timeout_p, 16);
        if (*P(timeout_p) == 1) {
            uint64_t t = ld64(P(timeout_p + 8));
            left = t > INT64_MAX ? INT64_MAX : (int64_t)t;
        }
    }
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    void *na = P(addr);
    uint8_t woken = 0;
    if (!is_main()) {
        uint32_t r = wasm_runtime_atomic_wait(inst, na, expected, left, false);
        woken = r == 0;
    }
    else {
        /* wait in slices so signals reach the guest while it blocks */
        for (;;) {
            if (deliver_signals(env)) {
                woken = 1;
                break;
            }
            int64_t slice = 100000000;
            if (left >= 0 && left < slice)
                slice = left;
            uint32_t r = wasm_runtime_atomic_wait(inst, na, expected, slice, false);
            if (r == 0) {
                woken = 1;
                break;
            }
            if (r != 2)
                break;
            if (left >= 0 && (left -= slice) <= 0)
                break;
        }
    }
    *P(woken_p) = woken;
    return WE_OK;
}

static uint32_t
futex_wake_n(Env env, uint32_t addr, uint32_t count, uint32_t woken_p)
{
    MEM;
    if (addr & 3)
        return WE_INVAL;
    NEED(addr, 4);
    NEED(woken_p, 1);
    uint32_t r = wasm_runtime_atomic_notify(wasm_runtime_get_module_inst(env),
                                            P(addr), count);
    *P(woken_p) = (r != (uint32_t)-1 && r > 0) ? 1 : 0;
    return WE_OK;
}

static uint32_t
futex_wake(Env env, uint32_t addr, uint32_t woken_p)
{
    return futex_wake_n(env, addr, 1, woken_p);
}

static uint32_t
futex_wake_all(Env env, uint32_t addr, uint32_t woken_p)
{
    return futex_wake_n(env, addr, UINT32_MAX, woken_p);
}

static void
thread_exit(Env env, uint32_t code)
{
    if (is_main())
        shim_exit((int)code);
    /* End only this thread: a local exception unwinds its wasm frames and
     * lib-wasi-threads' thread_start then releases the thread. */
    WASMModuleInstance *mi =
        (WASMModuleInstance *)wasm_runtime_get_module_inst(env);
    exception_lock(mi);
    snprintf(mi->cur_exception, sizeof mi->cur_exception,
             "Exception: wasix thread exit");
    exception_unlock(mi);
}

static int32_t
thread_spawn(Env env, uint32_t arg)
{
    /* new threads inherit a mask with the handled signals blocked, so the
     * kernel routes them to the guest main thread */
    sigset_t old;
    pthread_sigmask(SIG_BLOCK, &g_handled, &old);
    int32_t r = g_orig_thread_spawn(env, arg);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return r;
}

/* ------------------------------------------------------------------ */
/* wasix_32v1: sockets                                                 */

static uint32_t
sock_open(Env env, uint32_t af, uint32_t type, uint32_t proto, uint32_t ret_p)
{
    MEM;
    NEED(ret_p, 4);
    int d, t;
    switch (af) {
        case 1: d = AF_INET; break;
        case 2: d = AF_INET6; break;
        case 3: d = AF_UNIX; break;
        default: return WE_AFNOSUPPORT;
    }
    switch (type) {
        case 1: t = SOCK_STREAM; break;
        case 2: t = SOCK_DGRAM; break;
        case 3: t = SOCK_RAW; break;
        case 4: t = SOCK_SEQPACKET; break;
        default: return WE_INVAL;
    }
    int fd = socket(d, t, d == AF_UNIX ? 0 : (int)proto);
    if (fd < 0)
        return werr(errno);
    st32(P(ret_p), (uint32_t)fd);
    return WE_OK;
}

static uint32_t
sock_pair(Env env, uint32_t af, uint32_t type, uint32_t proto, uint32_t r0_p,
          uint32_t r1_p)
{
    MEM;
    (void)af;
    (void)proto;
    NEED(r0_p, 4);
    NEED(r1_p, 4);
    int t = type == 2 ? SOCK_DGRAM : type == 4 ? SOCK_SEQPACKET : SOCK_STREAM;
    int fds[2];
    if (socketpair(AF_UNIX, t, 0, fds))
        return werr(errno);
    st32(P(r0_p), (uint32_t)fds[0]);
    st32(P(r1_p), (uint32_t)fds[1]);
    return WE_OK;
}

static uint32_t
sock_bind(Env env, uint32_t fd, uint32_t addr_p)
{
    MEM;
    struct sockaddr_storage ss;
    socklen_t sl;
    NEED(addr_p, 110);
    if (addr_from_wasi(P(addr_p), &ss, &sl))
        return WE_AFNOSUPPORT;
    if (bind((int)fd, (struct sockaddr *)&ss, sl))
        return werr(errno);
    return WE_OK;
}

static uint32_t
sock_connect(Env env, uint32_t fd, uint32_t addr_p)
{
    MEM;
    struct sockaddr_storage ss;
    socklen_t sl;
    NEED(addr_p, 110);
    if (addr_from_wasi(P(addr_p), &ss, &sl))
        return WE_AFNOSUPPORT;
    if (connect((int)fd, (struct sockaddr *)&ss, sl))
        return fail(env);
    return WE_OK;
}

static uint32_t
sock_listen(Env env, uint32_t fd, uint32_t backlog)
{
    (void)env;
    if (listen((int)fd, (int)backlog))
        return werr(errno);
    return WE_OK;
}

static uint32_t
sock_accept_v2(Env env, uint32_t fd, uint32_t fdflags, uint32_t fd_p,
               uint32_t addr_p)
{
    MEM;
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    NEED(fd_p, 4);
    NEED(addr_p, 110);
    int r = accept4((int)fd, (struct sockaddr *)&ss, &sl,
                    (fdflags & FDF_NONBLOCK) ? SOCK_NONBLOCK : 0);
    if (r < 0)
        return fail(env);
    st32(P(fd_p), (uint32_t)r);
    addr_to_wasi(&ss, sl, P(addr_p));
    return WE_OK;
}

static uint32_t
sock_addr_common(Env env, uint32_t fd, uint32_t addr_p, int peer)
{
    MEM;
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    NEED(addr_p, 110);
    memset(&ss, 0, sizeof ss);
    if ((peer ? getpeername : getsockname)((int)fd, (struct sockaddr *)&ss, &sl))
        return werr(errno);
    addr_to_wasi(&ss, sl, P(addr_p));
    return WE_OK;
}

static uint32_t
sock_addr_local(Env env, uint32_t fd, uint32_t addr_p)
{
    return sock_addr_common(env, fd, addr_p, 0);
}

static uint32_t
sock_addr_peer(Env env, uint32_t fd, uint32_t addr_p)
{
    return sock_addr_common(env, fd, addr_p, 1);
}

static uint32_t
sock_recv_from(Env env, uint32_t fd, uint32_t iovs, uint32_t n, uint32_t ri,
               uint32_t len_p, uint32_t flags_p, uint32_t addr_p)
{
    return do_recv(env, fd, iovs, n, ri, len_p, flags_p, addr_p);
}

static uint32_t
sock_send_to(Env env, uint32_t fd, uint32_t iovs, uint32_t n, uint32_t si,
             uint32_t addr_p, uint32_t len_p)
{
    return do_send(env, fd, iovs, n, si, addr_p, len_p);
}

static uint32_t
sock_send_file(Env env, uint32_t out_fd, uint32_t in_fd, uint64_t off,
               uint64_t count, uint32_t ret_p)
{
    MEM;
    NEED(ret_p, 8);
    if (lseek((int)in_fd, (off_t)off, SEEK_SET) < 0)
        return werr(errno);
    ssize_t r = sendfile((int)out_fd, (int)in_fd, NULL, (size_t)count);
    if (r < 0)
        return fail(env);
    st64(P(ret_p), (uint64_t)r);
    return WE_OK;
}

enum {
    SO_W_NOOP = 0,
    SO_W_REUSE_PORT = 1,
    SO_W_REUSE_ADDR = 2,
    SO_W_NO_DELAY = 3,
    SO_W_DONT_ROUTE = 4,
    SO_W_ONLY_V6 = 5,
    SO_W_BROADCAST = 6,
    SO_W_MCAST_LOOP_V4 = 7,
    SO_W_MCAST_LOOP_V6 = 8,
    SO_W_PROMISCUOUS = 9,
    SO_W_LISTENING = 10,
    SO_W_LAST_ERROR = 11,
    SO_W_KEEP_ALIVE = 12,
    SO_W_LINGER = 13,
    SO_W_OOB_INLINE = 14,
    SO_W_RECV_BUF_SIZE = 15,
    SO_W_SEND_BUF_SIZE = 16,
    SO_W_RECV_LOWAT = 17,
    SO_W_SEND_LOWAT = 18,
    SO_W_RECV_TIMEOUT = 19,
    SO_W_SEND_TIMEOUT = 20,
    SO_W_CONNECT_TIMEOUT = 21,
    SO_W_ACCEPT_TIMEOUT = 22,
    SO_W_TTL = 23,
    SO_W_MULTICAST_TTL_V4 = 24,
    SO_W_TYPE = 25,
    SO_W_PROTO = 26,
};

static int
sockopt_of(uint32_t opt, int *level, int *name)
{
    *level = SOL_SOCKET;
    switch (opt) {
        case SO_W_REUSE_PORT: *name = SO_REUSEPORT; return 0;
        case SO_W_REUSE_ADDR: *name = SO_REUSEADDR; return 0;
        case SO_W_NO_DELAY: *level = IPPROTO_TCP; *name = TCP_NODELAY; return 0;
        case SO_W_DONT_ROUTE: *name = SO_DONTROUTE; return 0;
        case SO_W_ONLY_V6: *level = IPPROTO_IPV6; *name = IPV6_V6ONLY; return 0;
        case SO_W_BROADCAST: *name = SO_BROADCAST; return 0;
        case SO_W_MCAST_LOOP_V4: *level = IPPROTO_IP; *name = IP_MULTICAST_LOOP; return 0;
        case SO_W_MCAST_LOOP_V6: *level = IPPROTO_IPV6; *name = IPV6_MULTICAST_LOOP; return 0;
        case SO_W_LISTENING: *name = SO_ACCEPTCONN; return 0;
        case SO_W_LAST_ERROR: *name = SO_ERROR; return 0;
        case SO_W_KEEP_ALIVE: *name = SO_KEEPALIVE; return 0;
        case SO_W_LINGER: *name = SO_LINGER; return 0;
        case SO_W_OOB_INLINE: *name = SO_OOBINLINE; return 0;
        case SO_W_RECV_BUF_SIZE: *name = SO_RCVBUF; return 0;
        case SO_W_SEND_BUF_SIZE: *name = SO_SNDBUF; return 0;
        case SO_W_RECV_LOWAT: *name = SO_RCVLOWAT; return 0;
        case SO_W_SEND_LOWAT: *name = SO_SNDLOWAT; return 0;
        case SO_W_RECV_TIMEOUT: *name = SO_RCVTIMEO; return 0;
        case SO_W_SEND_TIMEOUT: *name = SO_SNDTIMEO; return 0;
        case SO_W_TTL: *level = IPPROTO_IP; *name = IP_TTL; return 0;
        case SO_W_MULTICAST_TTL_V4: *level = IPPROTO_IP; *name = IP_MULTICAST_TTL; return 0;
        case SO_W_TYPE: *name = SO_TYPE; return 0;
        case SO_W_PROTO: *name = SO_PROTOCOL; return 0;
        default: return -1;
    }
}

static uint32_t
sock_set_opt_flag(Env env, uint32_t fd, uint32_t opt, uint32_t flag)
{
    (void)env;
    int level, name, v = flag ? 1 : 0;
    if (opt == SO_W_NOOP)
        return WE_OK;
    if (sockopt_of(opt, &level, &name))
        return WE_NOPROTOOPT;
    if (setsockopt((int)fd, level, name, &v, sizeof v))
        return werr(errno);
    return WE_OK;
}

static uint32_t
sock_get_opt_flag(Env env, uint32_t fd, uint32_t opt, uint32_t ret_p)
{
    MEM;
    int level, name, v = 0;
    socklen_t l = sizeof v;
    NEED(ret_p, 1);
    if (sockopt_of(opt, &level, &name))
        return WE_NOPROTOOPT;
    if (getsockopt((int)fd, level, name, &v, &l))
        return werr(errno);
    *P(ret_p) = v ? 1 : 0;
    return WE_OK;
}

static uint32_t
sock_set_opt_time(Env env, uint32_t fd, uint32_t opt, uint32_t ts_p)
{
    MEM;
    NEED(ts_p, 16);
    int some = *P(ts_p) == 1;
    uint64_t ns = some ? ld64(P(ts_p + 8)) : 0;
    if (opt == SO_W_CONNECT_TIMEOUT || opt == SO_W_ACCEPT_TIMEOUT)
        return WE_OK;
    if (opt == SO_W_LINGER) {
        struct linger lg = { some, (int)(ns / 1000000000ULL) };
        if (setsockopt((int)fd, SOL_SOCKET, SO_LINGER, &lg, sizeof lg))
            return werr(errno);
        return WE_OK;
    }
    if (opt == SO_W_RECV_TIMEOUT || opt == SO_W_SEND_TIMEOUT) {
        struct timeval tv = { (time_t)(ns / 1000000000ULL),
                              (suseconds_t)((ns % 1000000000ULL) / 1000) };
        if (setsockopt((int)fd, SOL_SOCKET,
                       opt == SO_W_RECV_TIMEOUT ? SO_RCVTIMEO : SO_SNDTIMEO, &tv,
                       sizeof tv))
            return werr(errno);
        return WE_OK;
    }
    return WE_NOPROTOOPT;
}

static uint32_t
sock_get_opt_time(Env env, uint32_t fd, uint32_t opt, uint32_t ret_p)
{
    MEM;
    NEED(ret_p, 16);
    uint8_t *p = P(ret_p);
    memset(p, 0, 16);
    if (opt == SO_W_CONNECT_TIMEOUT || opt == SO_W_ACCEPT_TIMEOUT)
        return WE_OK;
    if (opt == SO_W_LINGER) {
        struct linger lg;
        socklen_t l = sizeof lg;
        if (getsockopt((int)fd, SOL_SOCKET, SO_LINGER, &lg, &l))
            return werr(errno);
        if (lg.l_onoff) {
            p[0] = 1;
            st64(p + 8, (uint64_t)lg.l_linger * 1000000000ULL);
        }
        return WE_OK;
    }
    if (opt == SO_W_RECV_TIMEOUT || opt == SO_W_SEND_TIMEOUT) {
        struct timeval tv;
        socklen_t l = sizeof tv;
        if (getsockopt((int)fd, SOL_SOCKET,
                       opt == SO_W_RECV_TIMEOUT ? SO_RCVTIMEO : SO_SNDTIMEO, &tv,
                       &l))
            return werr(errno);
        if (tv.tv_sec || tv.tv_usec) {
            p[0] = 1;
            st64(p + 8, (uint64_t)tv.tv_sec * 1000000000ULL
                            + (uint64_t)tv.tv_usec * 1000ULL);
        }
        return WE_OK;
    }
    return WE_NOPROTOOPT;
}

static uint32_t
sock_set_opt_size(Env env, uint32_t fd, uint32_t opt, uint64_t size)
{
    (void)env;
    int level, name, v = size > INT_MAX ? INT_MAX : (int)size;
    if (opt == SO_W_NOOP)
        return WE_OK;
    if (sockopt_of(opt, &level, &name))
        return WE_NOPROTOOPT;
    if (setsockopt((int)fd, level, name, &v, sizeof v))
        return werr(errno);
    return WE_OK;
}

static uint32_t
sock_get_opt_size(Env env, uint32_t fd, uint32_t opt, uint32_t ret_p)
{
    MEM;
    int level, name, v = 0;
    socklen_t l = sizeof v;
    NEED(ret_p, 8);
    if (sockopt_of(opt, &level, &name))
        return WE_NOPROTOOPT;
    if (getsockopt((int)fd, level, name, &v, &l))
        return werr(errno);
    uint64_t out = (uint64_t)(int64_t)v;
    if (opt == SO_W_LAST_ERROR)
        out = werr(v);
    else if (opt == SO_W_TYPE)
        out = v == SOCK_DGRAM ? 2 : v == SOCK_RAW ? 3 : v == SOCK_SEQPACKET ? 4 : 1;
    st64(P(ret_p), out);
    return WE_OK;
}

/* ------------------------------------------------------------------ */
/* resolve: numeric, localhost, /etc/hosts, then DNS (UDP, TCP)        */

typedef struct {
    uint8_t (*out)[18];
    uint32_t max, n;
} Addrs;

static void
addrs_add(Addrs *a, int v6, const void *bytes)
{
    for (uint32_t i = 0; i < a->n; i++)
        if (a->out[i][0] == (v6 ? 2 : 1)
            && !memcmp(a->out[i] + 2, bytes, v6 ? 16 : 4))
            return;
    if (a->n >= a->max)
        return;
    memset(a->out[a->n], 0, 18);
    a->out[a->n][0] = v6 ? 2 : 1;
    memcpy(a->out[a->n] + 2, bytes, v6 ? 16 : 4);
    a->n++;
}

static void
hosts_lookup(const char *name, Addrs *a)
{
    FILE *f = fopen("/etc/hosts", "re");
    char line[1024];
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        char *h = strchr(line, '#');
        if (h)
            *h = 0;
        char *save, *ip = strtok_r(line, " \t\r\n", &save);
        if (!ip)
            continue;
        for (char *t; (t = strtok_r(NULL, " \t\r\n", &save));) {
            if (strcasecmp(t, name))
                continue;
            uint8_t b[16];
            if (inet_pton(AF_INET, ip, b) == 1)
                addrs_add(a, 0, b);
            else if (inet_pton(AF_INET6, ip, b) == 1)
                addrs_add(a, 1, b);
            break;
        }
    }
    fclose(f);
}

static int
dns_query(uint8_t *q, const char *name, uint16_t id, uint16_t type)
{
    memset(q, 0, 12);
    q[0] = (uint8_t)(id >> 8);
    q[1] = (uint8_t)id;
    q[2] = 1; /* RD */
    q[5] = 1; /* QDCOUNT */
    int pos = 12;
    const char *s = name;
    while (*s) {
        const char *dot = strchr(s, '.');
        size_t l = dot ? (size_t)(dot - s) : strlen(s);
        if (l == 0 || l > 63 || pos + (int)l + 6 > 300)
            return -1;
        q[pos++] = (uint8_t)l;
        memcpy(q + pos, s, l);
        pos += (int)l;
        s += l;
        if (*s == '.')
            s++;
    }
    q[pos++] = 0;
    q[pos++] = (uint8_t)(type >> 8);
    q[pos++] = (uint8_t)type;
    q[pos++] = 0;
    q[pos++] = 1; /* IN */
    return pos;
}

static int
dns_skip_name(const uint8_t *r, int len, int pos)
{
    while (pos < len) {
        uint8_t c = r[pos];
        if (c == 0)
            return pos + 1;
        if ((c & 0xC0) == 0xC0)
            return pos + 2;
        pos += c + 1;
    }
    return -1;
}

/* 1 = answered (maybe with no records), 0 = not a reply to id */
static int
dns_parse(const uint8_t *r, int len, uint16_t id, Addrs *a)
{
    if (len < 12 || ((r[0] << 8) | r[1]) != id || !(r[2] & 0x80))
        return 0;
    int qd = (r[4] << 8) | r[5], an = (r[6] << 8) | r[7], pos = 12;
    for (int i = 0; i < qd; i++) {
        pos = dns_skip_name(r, len, pos);
        if (pos < 0 || (pos += 4) > len)
            return 1;
    }
    for (int i = 0; i < an; i++) {
        pos = dns_skip_name(r, len, pos);
        if (pos < 0 || pos + 10 > len)
            return 1;
        int type = (r[pos] << 8) | r[pos + 1];
        int rdlen = (r[pos + 8] << 8) | r[pos + 9];
        pos += 10;
        if (pos + rdlen > len)
            return 1;
        if (type == 1 && rdlen == 4)
            addrs_add(a, 0, r + pos);
        else if (type == 28 && rdlen == 16)
            addrs_add(a, 1, r + pos);
        pos += rdlen;
    }
    return 1;
}

static int
read_nameservers(struct sockaddr_storage *ns, socklen_t *nl, int max)
{
    FILE *f = fopen("/etc/resolv.conf", "re");
    char line[512];
    int n = 0;
    if (f) {
        while (n < max && fgets(line, sizeof line, f)) {
            char addr[256];
            if (sscanf(line, " nameserver %255s", addr) != 1)
                continue;
            memset(&ns[n], 0, sizeof ns[n]);
            struct sockaddr_in *s4 = (struct sockaddr_in *)&ns[n];
            struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ns[n];
            if (inet_pton(AF_INET, addr, &s4->sin_addr) == 1) {
                s4->sin_family = AF_INET;
                s4->sin_port = htons(53);
                nl[n++] = sizeof *s4;
            }
            else if (inet_pton(AF_INET6, addr, &s6->sin6_addr) == 1) {
                s6->sin6_family = AF_INET6;
                s6->sin6_port = htons(53);
                nl[n++] = sizeof *s6;
            }
        }
        fclose(f);
    }
    if (n == 0) {
        struct sockaddr_in *s4 = (struct sockaddr_in *)&ns[0];
        memset(&ns[0], 0, sizeof ns[0]);
        s4->sin_family = AF_INET;
        s4->sin_port = htons(53);
        s4->sin_addr.s_addr = htonl(0x7f000001);
        nl[0] = sizeof *s4;
        n = 1;
    }
    return n;
}

static int
dns_udp(const struct sockaddr_storage *ns, socklen_t nl, const char *name,
        Addrs *a, int timeout_ms)
{
    uint8_t q4[320], q6[320], resp[1500];
    uint16_t id4 = (uint16_t)(mono_ns() & 0xffff), id6 = (uint16_t)(id4 ^ 0x5a5a);
    int l4 = dns_query(q4, name, id4, 1), l6 = dns_query(q6, name, id6, 28);
    if (l4 < 0 || l6 < 0)
        return -1;
    int fd = socket(ns->ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    if (connect(fd, (const struct sockaddr *)ns, nl)) {
        close(fd);
        return -1;
    }
    int got4 = 0, got6 = 0;
    for (int attempt = 0; attempt < 2 && !(got4 && got6); attempt++) {
        if (!got4)
            send(fd, q4, (size_t)l4, MSG_NOSIGNAL);
        if (!got6)
            send(fd, q6, (size_t)l6, MSG_NOSIGNAL);
        uint64_t deadline = mono_ns() + (uint64_t)timeout_ms * 1000000ULL;
        while (!(got4 && got6)) {
            uint64_t now = mono_ns();
            if (now >= deadline)
                break;
            struct pollfd pfd = { fd, POLLIN, 0 };
            int left = (int)((deadline - now) / 1000000ULL) + 1;
            if (poll(&pfd, 1, left) <= 0)
                break;
            ssize_t n = recv(fd, resp, sizeof resp, 0);
            if (n <= 0)
                break;
            if (!got4 && dns_parse(resp, (int)n, id4, a))
                got4 = 1;
            else if (!got6 && dns_parse(resp, (int)n, id6, a))
                got6 = 1;
        }
    }
    close(fd);
    return (got4 || got6) ? 0 : -1;
}

static int
read_full(int fd, uint8_t *buf, size_t len, uint64_t deadline)
{
    size_t got = 0;
    while (got < len) {
        uint64_t now = mono_ns();
        if (now >= deadline)
            return -1;
        struct pollfd pfd = { fd, POLLIN, 0 };
        if (poll(&pfd, 1, (int)((deadline - now) / 1000000ULL) + 1) <= 0)
            return -1;
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n <= 0)
            return -1;
        got += (size_t)n;
    }
    return 0;
}

static int
dns_tcp(const struct sockaddr_storage *ns, socklen_t nl, const char *name,
        Addrs *a, int timeout_ms)
{
    static const uint16_t types[2] = { 1, 28 };
    int ok = 0;
    for (int t = 0; t < 2; t++) {
        uint8_t q[322], *resp;
        uint16_t id = (uint16_t)((mono_ns() >> 4) & 0xffff);
        int l = dns_query(q + 2, name, id, types[t]);
        if (l < 0)
            return -1;
        q[0] = (uint8_t)(l >> 8);
        q[1] = (uint8_t)l;
        int fd = socket(ns->ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return -1;
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        uint64_t deadline = mono_ns() + (uint64_t)timeout_ms * 1000000ULL;
        uint8_t lenb[2];
        if (connect(fd, (const struct sockaddr *)ns, nl)
            || send(fd, q, (size_t)l + 2, MSG_NOSIGNAL) != l + 2
            || read_full(fd, lenb, 2, deadline)) {
            close(fd);
            continue;
        }
        int rl = (lenb[0] << 8) | lenb[1];
        if ((resp = malloc((size_t)rl))) {
            if (!read_full(fd, resp, (size_t)rl, deadline)
                && dns_parse(resp, rl, id, a))
                ok = 1;
            free(resp);
        }
        close(fd);
    }
    return ok ? 0 : -1;
}

static void
resolve_name(const char *name, Addrs *a)
{
    uint8_t b[16];
    if (inet_pton(AF_INET, name, b) == 1) {
        addrs_add(a, 0, b);
        return;
    }
    if (inet_pton(AF_INET6, name, b) == 1) {
        addrs_add(a, 1, b);
        return;
    }
    size_t l = strlen(name);
    if (!strcasecmp(name, "localhost")
        || (l > 10 && !strcasecmp(name + l - 10, ".localhost"))) {
        static const uint8_t lo4[4] = { 127, 0, 0, 1 };
        static const uint8_t lo6[16] = { [15] = 1 };
        addrs_add(a, 0, lo4);
        addrs_add(a, 1, lo6);
        return;
    }
    hosts_lookup(name, a);
    if (a->n)
        return;
    struct sockaddr_storage ns[3];
    socklen_t nl[3];
    int nns = read_nameservers(ns, nl, 3);
    for (int i = 0; i < nns && !a->n; i++)
        if (dns_udp(&ns[i], nl[i], name, a, 2000) == 0 && a->n)
            return;
    for (int i = 0; i < nns && !a->n; i++)
        dns_tcp(&ns[i], nl[i], name, a, 4000);
}

static uint32_t
resolve(Env env, uint32_t host_p, uint32_t host_len, uint32_t port,
        uint32_t addrs_p, uint32_t naddrs, uint32_t ret_p)
{
    MEM;
    char name[256];
    (void)port;
    uint32_t e = get_str(&M, host_p, host_len, name, sizeof name);
    if (e)
        return e;
    NEED(addrs_p, (uint64_t)naddrs * 18);
    NEED(ret_p, 4);
    size_t l = strlen(name);
    if (l && name[l - 1] == '.')
        name[l - 1] = 0;
    uint8_t (*tmp)[18] = calloc(naddrs ? naddrs : 1, 18);
    if (!tmp)
        return werr(ENOMEM);
    Addrs a = { tmp, naddrs, 0 };
    resolve_name(name, &a);
    /* IPv4 first: most guests have no IPv6 route */
    uint32_t k = 0;
    for (int fam = 1; fam <= 2; fam++)
        for (uint32_t i = 0; i < a.n; i++)
            if (tmp[i][0] == fam)
                memcpy(P(addrs_p + 18 * k++), tmp[i], 18);
    free(tmp);
    st32(P(ret_p), k);
    return k ? WE_OK : WE_NOENT;
}

/* ------------------------------------------------------------------ */
/* registration                                                        */

#define F(name, sig) { #name, (void *)name, sig, NULL }
#define FN(name, fn, sig) { name, (void *)fn, sig, NULL }

static NativeSymbol preview1[] = {
    F(args_get, "(ii)i"),
    F(args_sizes_get, "(ii)i"),
    F(environ_get, "(ii)i"),
    F(environ_sizes_get, "(ii)i"),
    F(clock_res_get, "(ii)i"),
    F(clock_time_get, "(iIi)i"),
    F(fd_advise, "(iIIi)i"),
    F(fd_close, "(i)i"),
    F(fd_fdstat_get, "(ii)i"),
    F(fd_fdstat_set_flags, "(ii)i"),
    F(fd_filestat_get, "(ii)i"),
    F(fd_filestat_set_size, "(iI)i"),
    F(fd_filestat_set_times, "(iIIi)i"),
    F(fd_pread, "(iiiIi)i"),
    F(fd_pwrite, "(iiiIi)i"),
    F(fd_prestat_get, "(ii)i"),
    F(fd_prestat_dir_name, "(iii)i"),
    F(fd_read, "(iiii)i"),
    F(fd_write, "(iiii)i"),
    F(fd_readdir, "(iiiIi)i"),
    F(fd_renumber, "(ii)i"),
    F(fd_seek, "(iIii)i"),
    F(fd_sync, "(i)i"),
    F(fd_tell, "(ii)i"),
    F(path_create_directory, "(iii)i"),
    F(path_remove_directory, "(iii)i"),
    F(path_unlink_file, "(iii)i"),
    F(path_filestat_get, "(iiiii)i"),
    F(path_filestat_set_times, "(iiiiIIi)i"),
    F(path_link, "(iiiiiii)i"),
    F(path_readlink, "(iiiiii)i"),
    F(path_rename, "(iiiiii)i"),
    F(path_symlink, "(iiiii)i"),
    F(poll_oneoff, "(iiii)i"),
    F(proc_exit, "(i)"),
    FN("sched_yield", sched_yield_w, "()i"),
    F(random_get, "(ii)i"),
    F(sock_recv, "(iiiiii)i"),
    F(sock_send, "(iiiii)i"),
    F(sock_shutdown, "(ii)i"),
};

static NativeSymbol wasix32[] = {
    F(fd_dup, "(ii)i"),
    F(fd_dup2, "(iiii)i"),
    F(fd_pipe, "(ii)i"),
    F(fd_fdflags_get, "(ii)i"),
    F(fd_fdflags_set, "(ii)i"),
    F(tty_get, "(i)i"),
    F(tty_set, "(i)i"),
    FN("getcwd", getcwd_w, "(ii)i"),
    FN("chdir", chdir_w, "(ii)i"),
    F(callback_signal, "(ii)"),
    F(thread_parallelism, "(i)i"),
    F(thread_signal, "(ii)i"),
    F(thread_exit, "(i)"),
    F(futex_wait, "(iiii)i"),
    F(futex_wake, "(ii)i"),
    F(futex_wake_all, "(ii)i"),
    F(path_open2, "(iiiiiIIiii)i"),
    F(proc_exec3, "(iiiiiiiii)i"),
    F(proc_id, "(i)i"),
    F(proc_parent, "(ii)i"),
    F(proc_signal, "(ii)i"),
    F(proc_signals_get, "(i)i"),
    F(proc_signals_sizes_get, "(i)i"),
    F(sock_open, "(iiii)i"),
    F(sock_pair, "(iiiii)i"),
    F(sock_bind, "(ii)i"),
    F(sock_connect, "(ii)i"),
    F(sock_listen, "(ii)i"),
    F(sock_accept_v2, "(iiii)i"),
    F(sock_addr_local, "(ii)i"),
    F(sock_addr_peer, "(ii)i"),
    F(sock_recv_from, "(iiiiiii)i"),
    F(sock_send_to, "(iiiiii)i"),
    F(sock_send_file, "(iiIIi)i"),
    F(sock_set_opt_flag, "(iii)i"),
    F(sock_get_opt_flag, "(iii)i"),
    F(sock_set_opt_time, "(iii)i"),
    F(sock_get_opt_time, "(iii)i"),
    F(sock_set_opt_size, "(iiI)i"),
    F(sock_get_opt_size, "(iii)i"),
    F(resolve, "(iiiiii)i"),
};

static NativeSymbol wasi_threads[] = {
    FN("thread-spawn", thread_spawn, "(i)i"),
};

extern uint32_t
get_lib_wasi_threads_export_apis(NativeSymbol **p);

bool
wasix_shim_register(void)
{
    NativeSymbol *orig = NULL;
    uint32_t n = get_lib_wasi_threads_export_apis(&orig);
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(orig[i].symbol, "thread-spawn"))
            g_orig_thread_spawn = (int32_t(*)(Env, uint32_t))orig[i].func_ptr;
    if (!g_orig_thread_spawn)
        return false;
    wasix_shim_handled_signals(&g_handled);
    return wasm_runtime_register_natives("wasi_snapshot_preview1", preview1,
                                         sizeof preview1 / sizeof *preview1)
           && wasm_runtime_register_natives("wasix_32v1", wasix32,
                                            sizeof wasix32 / sizeof *wasix32)
           && wasm_runtime_register_natives("wasi", wasi_threads,
                                            sizeof wasi_threads
                                                / sizeof *wasi_threads);
}
