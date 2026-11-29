/*
 * mvvm_wasix: runs a WASIX module (wasix_32v1 + wasi-threads, e.g. the
 * wasix build of Node.js) on MVVM's WAMR with the pass-through shim in
 * wasix_shim.c. Accepts plain .wasm (interpreter) and wamrc .aot files.
 *
 * When started as PID 1 (rdinit=/sbin/mvvm on an unkernel guest) it is
 * the guest's init instead: it brings up the base system the way the stock
 * unkernel /init + busybox init do, runs the program listed in
 * /etc/mvvm/cmdline on the console and keeps reaping children.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "wasm_export.h"
#include "wasix_shim.h"

#define MVVM_WASIX_VERSION "0.1.0"

extern char **environ;

/* ------------------------------------------------------------------ */
/* runner                                                              */

typedef struct {
    const char *module;
    const char *cwd;
    const char *argv0;
    int inherit_env;
    char **envs;
    int nenvs;
    uint32_t stack_size;
    uint32_t max_memory_pages;
    uint32_t max_threads;
    size_t native_stack;
    int verbose;
    int guest_argc;
    char **guest_argv;
} Opts;

typedef struct {
    wasm_module_t module;
    const Opts *o;
} GuestMain;

static void
die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("mvvm_wasix: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void
usage(FILE *f)
{
    fputs(
        "usage: mvvm_wasix [options] module.{wasm,aot} [args...]\n"
        "  --env=KEY=VALUE      add or override a guest environment variable\n"
        "  --no-inherit-env     do not pass the host environment to the guest\n"
        "  --cwd=DIR            change to DIR before starting the guest\n"
        "  --argv0=NAME         guest argv[0] (default: the module path)\n"
        "  --stack-size=SIZE    wasm stack per guest thread (default 1M)\n"
        "  --native-stack=SIZE  native stack of the guest main thread "
        "(default 256M)\n"
        "  --max-memory=SIZE    cap the guest linear memory (default: module "
        "maximum)\n"
        "  --max-threads=N      maximum guest threads (default 128)\n"
        "  -v, --verbose        WAMR warnings and load information\n"
        "  --version, --help\n"
        "Guest fds are host fds and fd 3 is a preopen of \"/\".\n"
        "As PID 1 this program is an init; see wasix/README.md.\n",
        f);
}

static uint64_t
parse_size(const char *s, const char *what)
{
    char *end;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno || end == s)
        die("bad %s: %s", what, s);
    switch (*end) {
        case 'k': case 'K': v <<= 10; end++; break;
        case 'm': case 'M': v <<= 20; end++; break;
        case 'g': case 'G': v <<= 30; end++; break;
        default: break;
    }
    if (*end)
        die("bad %s: %s", what, s);
    return v;
}

static const char *
opt_value(const char *arg, const char *name)
{
    size_t n = strlen(name);
    if (strncmp(arg, name, n) == 0 && arg[n] == '=')
        return arg + n + 1;
    return NULL;
}

static void
parse_opts(int argc, char **argv, Opts *o)
{
    memset(o, 0, sizeof *o);
    o->inherit_env = 1;
    o->stack_size = 1 << 20;
    o->max_threads = 128;
    o->native_stack = 256u << 20;
    o->envs = calloc((size_t)argc + 1, sizeof *o->envs);
    if (!o->envs)
        die("out of memory");

    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i], *v;
        if (a[0] != '-' || a[1] == 0)
            break;
        if (!strcmp(a, "--")) {
            i++;
            break;
        }
        if ((v = opt_value(a, "--env"))) {
            if (!strchr(v, '='))
                die("--env needs KEY=VALUE: %s", v);
            o->envs[o->nenvs++] = (char *)v;
        }
        else if (!strcmp(a, "--no-inherit-env"))
            o->inherit_env = 0;
        else if ((v = opt_value(a, "--cwd")))
            o->cwd = v;
        else if ((v = opt_value(a, "--argv0")))
            o->argv0 = v;
        else if ((v = opt_value(a, "--stack-size"))) {
            uint64_t s = parse_size(v, "stack size");
            if (s < 64 * 1024 || s > UINT32_MAX)
                die("stack size out of range: %s", v);
            o->stack_size = (uint32_t)s;
        }
        else if ((v = opt_value(a, "--native-stack"))) {
            uint64_t s = parse_size(v, "native stack");
            if (s < (1u << 20) || s > (4ull << 30))
                die("native stack out of range: %s", v);
            o->native_stack = (size_t)s;
        }
        else if ((v = opt_value(a, "--max-memory"))) {
            uint64_t s = parse_size(v, "max memory");
            uint64_t pages = (s + 65535) / 65536;
            if (!pages || pages > 65536)
                die("max memory out of range: %s", v);
            o->max_memory_pages = (uint32_t)pages;
        }
        else if ((v = opt_value(a, "--max-threads"))) {
            uint64_t n = parse_size(v, "max threads");
            if (!n || n > 4096)
                die("max threads out of range: %s", v);
            o->max_threads = (uint32_t)n;
        }
        else if (!strcmp(a, "-v") || !strcmp(a, "--verbose"))
            o->verbose = 1;
        else if (!strcmp(a, "--version")) {
            uint32_t ma, mi, pa;
            wasm_runtime_get_version(&ma, &mi, &pa);
            printf("mvvm_wasix %s (WAMR %u.%u.%u)\n", MVVM_WASIX_VERSION, ma,
                   mi, pa);
            exit(0);
        }
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(stdout);
            exit(0);
        }
        else {
            fprintf(stderr, "mvvm_wasix: unknown option %s\n", a);
            usage(stderr);
            exit(2);
        }
    }
    if (i >= argc) {
        usage(stderr);
        exit(2);
    }
    o->module = argv[i];
    o->guest_argc = argc - i;
    o->guest_argv = argv + i;
}

static size_t
env_key_len(const char *kv)
{
    const char *eq = strchr(kv, '=');
    return eq ? (size_t)(eq - kv) : strlen(kv);
}

/* Sets KEY=VALUE in a NULL-terminated array with room for one more entry. */
static void
env_put(char **env, int *n, char *kv)
{
    size_t k = env_key_len(kv);
    for (int i = 0; i < *n; i++)
        if (env_key_len(env[i]) == k && !strncmp(env[i], kv, k)) {
            env[i] = kv;
            return;
        }
    env[(*n)++] = kv;
    env[*n] = NULL;
}

static char **
guest_env(const Opts *o)
{
    int cap = o->nenvs + 1, n = 0;
    if (o->inherit_env)
        for (char **e = environ; *e; e++)
            cap++;
    char **env = calloc((size_t)cap, sizeof *env);
    if (!env)
        die("out of memory");
    if (o->inherit_env)
        for (char **e = environ; *e; e++)
            env_put(env, &n, *e);
    for (int i = 0; i < o->nenvs; i++)
        env_put(env, &n, o->envs[i]);
    return env;
}

static void *
map_module(const char *path, uint32_t *size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        die("%s: %s", path, strerror(errno));
    struct stat st;
    if (fstat(fd, &st))
        die("%s: %s", path, strerror(errno));
    if (!S_ISREG(st.st_mode) || st.st_size < 8 || st.st_size > UINT32_MAX)
        die("%s: not a wasm or aot module", path);
    /* private + writable: the loaders may patch the buffer in place, and it
     * stays mapped for the life of the process */
    void *p = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        die("%s: mmap: %s", path, strerror(errno));
    *size = (uint32_t)st.st_size;
    return p;
}

/* fds 0-2 stay as given, everything else is closed and fd 3 becomes the
 * "/" preopen the guest's libc looks for. */
static void
setup_fds(void)
{
    for (int fd = 0; fd < 3; fd++)
        if (fcntl(fd, F_GETFD) < 0) {
            int n = open("/dev/null", O_RDWR);
            if (n >= 0 && n != fd) {
                dup2(n, fd);
                close(n);
            }
        }
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 3u, ~0u, 0u) != 0)
#endif
    {
        long max = sysconf(_SC_OPEN_MAX);
        if (max < 0 || max > 65536)
            max = 65536;
        for (int fd = 3; fd < max; fd++)
            close(fd);
    }
    int root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root < 0)
        die("open /: %s", strerror(errno));
    if (root != WASIX_PREOPEN_FD) {
        if (dup3(root, WASIX_PREOPEN_FD, O_CLOEXEC) < 0)
            die("dup3: %s", strerror(errno));
        close(root);
    }
}

static _Noreturn void
guest_exit(int code)
{
    wasix_shim_restore_tty();
    fflush(stdout);
    fflush(stderr);
    _exit(code);
}

static void *
guest_main(void *arg)
{
    GuestMain *g = arg;
    const Opts *o = g->o;
    char err[256] = { 0 };

    sigset_t handled;
    wasix_shim_handled_signals(&handled);
    pthread_sigmask(SIG_UNBLOCK, &handled, NULL);

    if (!wasm_runtime_init_thread_env())
        die("cannot init the thread environment");

    InstantiationArgs ia;
    memset(&ia, 0, sizeof ia);
    ia.default_stack_size = o->stack_size;
    ia.host_managed_heap_size = 0;
    ia.max_memory_pages = o->max_memory_pages;
    wasm_module_inst_t inst =
        wasm_runtime_instantiate_ex(g->module, &ia, err, sizeof err);
    if (!inst)
        die("instantiate %s: %s", o->module, err);
    wasix_shim_set_main(inst);

    wasm_exec_env_t env = wasm_runtime_create_exec_env(inst, o->stack_size);
    if (!env)
        die("cannot create the execution environment");

    wasm_function_inst_t start = wasm_runtime_lookup_function(inst, "_start");
    if (!start)
        die("%s has no _start export (not a command module)", o->module);

    if (!wasm_runtime_call_wasm(env, start, 0, NULL)) {
        const char *ex = wasm_runtime_get_exception(inst);
        fprintf(stderr, "mvvm_wasix: %s\n", ex ? ex : "guest trapped");
        guest_exit(1);
    }
    /* returning from _start is exit(0); other guest threads end with us */
    guest_exit(0);
}

static int
run_module(int argc, char **argv)
{
    Opts o;
    parse_opts(argc, argv, &o);

    /* only the guest main thread takes the forwarded signals */
    sigset_t handled;
    wasix_shim_handled_signals(&handled);
    pthread_sigmask(SIG_BLOCK, &handled, NULL);
    wasix_shim_install_signal_handlers();

    if (o.cwd && chdir(o.cwd))
        die("cd %s: %s", o.cwd, strerror(errno));

    char **genv = guest_env(&o);
    if (o.argv0)
        o.guest_argv[0] = (char *)o.argv0;
    wasix_shim_set_args(o.guest_argc, o.guest_argv, genv);

    uint32_t size;
    void *buf = map_module(o.module, &size);
    setup_fds();

    RuntimeInitArgs ri;
    memset(&ri, 0, sizeof ri);
    ri.mem_alloc_type = Alloc_With_System_Allocator;
    ri.max_thread_num = o.max_threads;
    if (!wasm_runtime_full_init(&ri))
        die("cannot initialise the WAMR runtime");
    wasm_runtime_set_log_level(o.verbose ? WASM_LOG_LEVEL_VERBOSE
                                         : WASM_LOG_LEVEL_ERROR);
    if (!wasix_shim_register())
        die("cannot register the WASIX host functions");

    char err[256] = { 0 };
    wasm_module_t module = wasm_runtime_load(buf, size, err, sizeof err);
    if (!module)
        die("load %s: %s", o.module, err);

    GuestMain g = { module, &o };
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (pthread_attr_setstacksize(&attr, o.native_stack))
        die("bad native stack size");
    pthread_t t;
    int e = pthread_create(&t, &attr, guest_main, &g);
    if (e)
        die("cannot start the guest thread: %s", strerror(e));
    pthread_attr_destroy(&attr);
    /* guest_main always ends the process */
    pthread_join(t, NULL);
    return 1;
}

/* ------------------------------------------------------------------ */
/* PID 1                                                               */

#define INIT_TAG "mvvm-init: "
#define MAX_ITEMS 256

static void
ilog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs(INIT_TAG, stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static void
mkdir_p(const char *path, mode_t mode)
{
    char buf[PATH_MAX];
    if (snprintf(buf, sizeof buf, "%s", path) >= (int)sizeof buf)
        return;
    for (char *p = buf + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            mkdir(buf, mode);
            *p = '/';
        }
    mkdir(buf, mode);
}

static void
mount_fs(const char *src, const char *dst, const char *type,
         unsigned long flags, const char *data)
{
    mkdir_p(dst, 0755);
    if (mount(src, dst, type, flags, data) && errno != EBUSY)
        ilog("mount %s on %s: %s", type, dst, strerror(errno));
}

static void
write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    size_t n = strlen(text);
    while (n) {
        ssize_t w = write(fd, text, n);
        if (w <= 0)
            break;
        text += w;
        n -= (size_t)w;
    }
    close(fd);
}

/* Reads a file of one item per line; blank lines and # comments are
 * skipped. Returns the number of items. */
static int
read_lines(const char *path, char **items, int max)
{
    FILE *f = fopen(path, "re");
    if (!f)
        return 0;
    int n = 0;
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    while (n < max && (len = getline(&line, &cap, f)) >= 0) {
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = 0;
        char *s = line;
        while (*s == ' ' || *s == '\t')
            s++;
        if (!*s || *s == '#')
            continue;
        items[n++] = strdup(s);
    }
    free(line);
    fclose(f);
    return n;
}

static const char *
env_get(char **env, const char *key)
{
    size_t k = strlen(key);
    for (; *env; env++)
        if (!strncmp(*env, key, k) && (*env)[k] == '=')
            return *env + k + 1;
    return NULL;
}

/* Built-in defaults < /etc/mvvm/env < /etc/mvvm/session.env < the kernel's
 * environment (KEY=VALUE words of the kernel command line). session.env is
 * for per-boot values (e.g. credentials) that a host appends to the
 * initramfs instead of putting them on the command line. The kernel always
 * adds HOME=/ and TERM=linux; those only apply if nothing else set the
 * variable. */
static char **
init_env(void)
{
    static const char *const files[] = { "/etc/mvvm/env",
                                         "/etc/mvvm/session.env" };
    static char *env[MAX_ITEMS * 2 + 8];
    int n = 0;
    env[0] = NULL;
    env_put(env, &n, "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin");
    env_put(env, &n, "HOME=/workspace");
    env_put(env, &n, "TERM=xterm-256color");
    char *file[MAX_ITEMS];
    int nf = 0;
    for (size_t f = 0; f < sizeof(files) / sizeof(files[0]); f++)
        nf += read_lines(files[f], file + nf, MAX_ITEMS - nf);
    for (int i = 0; i < nf; i++)
        if (strchr(file[i], '='))
            env_put(env, &n, file[i]);
    for (char **e = environ; *e && n < MAX_ITEMS * 2; e++) {
        if (!strchr(*e, '='))
            continue;
        if (!strcmp(*e, "HOME=/") || !strcmp(*e, "TERM=linux"))
            continue;
        env_put(env, &n, *e);
    }
    return env;
}

static void
child_defaults(void)
{
    sigset_t all;
    sigemptyset(&all);
    sigprocmask(SIG_SETMASK, &all, NULL);
    for (int s = 1; s < NSIG; s++)
        signal(s, SIG_DFL);
}

static void
attach_tty(const char *tty)
{
    int fd = open(tty, O_RDWR | O_NOCTTY);
    if (fd < 0)
        return;
    ioctl(fd, TIOCSCTTY, 1);
    dup2(fd, 0);
    dup2(fd, 1);
    dup2(fd, 2);
    if (fd > 2)
        close(fd);
}

/* fork + exec in a new session; tty == NULL keeps init's console. */
static pid_t
spawn(const char *path, char *const argv[], char *const envp[],
      const char *tty, const char *dir)
{
    pid_t p = fork();
    if (p != 0) {
        if (p < 0)
            ilog("fork: %s", strerror(errno));
        return p;
    }
    child_defaults();
    setsid();
    if (tty)
        attach_tty(tty);
    if (dir && chdir(dir) && chdir("/"))
        _exit(126);
    execve(path, argv, envp);
    fprintf(stderr, INIT_TAG "exec %s: %s\n", path, strerror(errno));
    _exit(127);
}

/* Runs a command on init's console and waits up to timeout_s seconds
 * (0 = forever). Returns its exit status, or -1. */
static int
run_wait(char *const argv[], char *const envp[], int timeout_s)
{
    pid_t p = spawn(argv[0], argv, envp, NULL, "/");
    if (p < 0)
        return -1;
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        int st;
        pid_t r = waitpid(p, &st, timeout_s ? WNOHANG : 0);
        if (r == p)
            return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        if (r < 0 && errno != EINTR)
            return -1;
        if (timeout_s) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - t0.tv_sec >= timeout_s) {
                ilog("%s: still running after %ds, moving on", argv[0],
                     timeout_s);
                return -1;
            }
            struct timespec d = { 0, 50 * 1000 * 1000 };
            nanosleep(&d, NULL);
        }
    }
}

static int
exists(const char *path)
{
    return access(path, F_OK) == 0;
}

/* Like the stock /init in base-shell mode plus /kw/lib/sysinit. */
static void
init_system(char **env)
{
    mount_fs("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755");
    mount_fs("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
    mount_fs("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
    mount_fs("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755");

    /* the kw scripts find busybox at /run/kw-lower/bin */
    if (symlink("/", "/run/kw-lower") && errno != EEXIST)
        ilog("symlink /run/kw-lower: %s", strerror(errno));
    write_file("/run/kw-base", "name=\nimage=\nupper=none\n"
                               "why=mvvm init (rdinit=/sbin/mvvm)\n"
                               "state=\ndev=\nfstype=\n");

    if (exists("/usr/lib/kw/rc")) {
        char *rc[] = { "/usr/lib/kw/rc", NULL };
        run_wait(rc, env, 30);
    }
    mount_fs("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777");
    if (exists("/usr/lib/kw/net")) {
        char *net[] = { "/usr/lib/kw/net", "background", NULL };
        run_wait(net, env, 30);
    }
}

typedef struct {
    const char *name;
    pid_t pid;
    struct timespec started;
} Service;

static double
since(const struct timespec *t)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - t->tv_sec)
           + (double)(now.tv_nsec - t->tv_nsec) / 1e9;
}

static void
start_service(Service *s, const char *path, char *const argv[],
              char *const envp[], const char *tty, const char *dir)
{
    /* do not spin on a service that dies at once */
    if (s->pid == 0 && s->started.tv_sec && since(&s->started) < 2.0)
        sleep(2);
    clock_gettime(CLOCK_MONOTONIC, &s->started);
    s->pid = spawn(path, argv, envp, tty, dir);
    if (s->pid < 0)
        s->pid = 0;
}

static _Noreturn void
power(int how)
{
    sync();
    reboot(how);
    for (;;)
        pause();
}

static int
init_main(int argc, char **argv)
{
    char **env = init_env();
    init_system(env);

    const char *tty_name = env_get(env, "MVVM_TTY");
    char tty[64];
    if (!tty_name)
        tty_name = exists("/dev/hvc0") ? "hvc0" : "console";
    snprintf(tty, sizeof tty, "%s%s", tty_name[0] == '/' ? "" : "/dev/",
             tty_name);
    const char *on_exit = env_get(env, "MVVM_ON_EXIT");
    if (!on_exit)
        on_exit = "shell";
    const char *home = env_get(env, "HOME");
    if (home)
        mkdir_p(home, 0755);

    /* the program: init's own arguments (kernel command line words after
     * "--") or else /etc/mvvm/cmdline, run by this binary in runner mode */
    static char *margv[MAX_ITEMS + 2];
    char self[PATH_MAX];
    ssize_t sl = readlink("/proc/self/exe", self, sizeof self - 1);
    if (sl <= 0)
        snprintf(self, sizeof self, "%s", argv[0]);
    else
        self[sl] = 0;
    int mc = 0;
    margv[mc++] = "mvvm";
    if (argc > 1)
        for (int i = 1; i < argc && mc <= MAX_ITEMS; i++)
            margv[mc++] = argv[i];
    else
        mc += read_lines("/etc/mvvm/cmdline", margv + mc, MAX_ITEMS);
    margv[mc] = NULL;

    /* kwbox tty serve carries vm.exec / file transfer for the host */
    Service serve = { "kwbox", 0, { 0, 0 } };
    char *serve_argv[] = {
        "/bin/sh", "-c",
        "/usr/lib/kw/net wait 2>/dev/null; exec /usr/bin/kwbox tty serve", NULL
    };
    int have_serve = exists("/usr/bin/kwbox");
    if (have_serve)
        start_service(&serve, serve_argv[0], serve_argv, env, NULL, "/");

    int net_wait = 20;
    const char *nw = env_get(env, "MVVM_NET_WAIT");
    if (nw)
        net_wait = atoi(nw);
    if (net_wait > 0 && exists("/usr/lib/kw/net")) {
        char *w[] = { "/usr/lib/kw/net", "wait", NULL };
        run_wait(w, env, net_wait);
    }

    Service prog = { "program", 0, { 0, 0 } };
    Service shell = { "shell", 0, { 0, 0 } };
    char *shell_argv[] = { "-sh", NULL };
    const char *shell_path = exists("/bin/sh") ? "/bin/sh" : "/bin/busybox";
    if (mc > 1) {
        /* runner options are single "-x"/"--name=value" words, maybe ended
         * by "--" */
        int mi = 1;
        while (mi < mc - 1 && margv[mi][0] == '-' && margv[mi][1]
               && strcmp(margv[mi], "--"))
            mi++;
        if (!strcmp(margv[mi], "--") && mi < mc - 1)
            mi++;
        ilog("starting %s on %s", margv[mi], tty);
        start_service(&prog, self, margv, env, tty, home ? home : "/");
    }
    else
        start_service(&shell, shell_path, shell_argv, env, tty, home);

    for (;;) {
        int st;
        pid_t p = waitpid(-1, &st, 0);
        if (p < 0) {
            if (errno != EINTR)
                pause();
            continue;
        }
        if (p == prog.pid) {
            prog.pid = 0;
            int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            ilog("program exited with status %d", code);
            if (!strcmp(on_exit, "poweroff"))
                power(RB_POWER_OFF);
            if (!strcmp(on_exit, "reboot"))
                power(RB_AUTOBOOT);
            if (!strcmp(on_exit, "restart"))
                start_service(&prog, self, margv, env, tty, home ? home : "/");
            else
                start_service(&shell, shell_path, shell_argv, env, tty, home);
        }
        else if (p == shell.pid) {
            shell.pid = 0;
            start_service(&shell, shell_path, shell_argv, env, tty, home);
        }
        else if (have_serve && p == serve.pid) {
            serve.pid = 0;
            start_service(&serve, serve_argv[0], serve_argv, env, NULL, "/");
        }
    }
}

int
main(int argc, char **argv)
{
    if (getpid() == 1 && !getenv("MVVM_NOT_INIT"))
        return init_main(argc, argv);
    return run_module(argc, argv);
}
