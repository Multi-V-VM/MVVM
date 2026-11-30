/* Guest side of the MVVM hetGPU ABI: a wasm32 program calls PTX kernels
 * through the `hetgpu` import module (a CUDA-driver-like subset) and talks to
 * its host through `mvvm`. The same .wasm runs on native MVVM
 * (mvvm_hetgpu_runner: WAMR + hetgpu_wgpu on Vulkan/Metal/DX12) and in the
 * browser (web/mvvm-hetgpu.js: hetgpu.js on WebGPU).
 *
 * Every `hetgpu.*` import and `mvvm.frame` is an Asyncify suspension point
 * (build.sh runs `wasm-opt --asyncify`): the host can stop the guest before
 * any of them, snapshot it, and resume it later, in another process or on
 * the other host. Imports return 0 or a CUresult-compatible error code. */
#ifndef MVVM_HETGPU_GUEST_H
#define MVVM_HETGPU_GUEST_H

#include <stddef.h>
#include <stdint.h>

#define HG_IMPORT(m, n) __attribute__((import_module(m), import_name(n)))
#define HG_EXPORT(n) __attribute__((export_name(n)))

typedef uint64_t hg_dptr;
typedef uint32_t hg_module;
typedef uint32_t hg_function;

HG_IMPORT("hetgpu", "module_load") int32_t hg_module_load(hg_module *out, const char *ptx, uint32_t len);
HG_IMPORT("hetgpu", "module_get_function")
int32_t hg_module_get_function(hg_function *out, hg_module m, const char *name, uint32_t len);
HG_IMPORT("hetgpu", "mem_alloc") int32_t hg_mem_alloc(hg_dptr *out, uint64_t bytes);
HG_IMPORT("hetgpu", "mem_free") int32_t hg_mem_free(hg_dptr p);
HG_IMPORT("hetgpu", "memcpy_htod") int32_t hg_memcpy_htod(hg_dptr dst, const void *src, uint32_t n);
HG_IMPORT("hetgpu", "memcpy_dtoh") int32_t hg_memcpy_dtoh(void *dst, hg_dptr src, uint32_t n);
HG_IMPORT("hetgpu", "memset_d8") int32_t hg_memset_d8(hg_dptr dst, uint32_t value, uint32_t n);
/* params[i] points at the value of kernel parameter i, as in cuLaunchKernel. */
HG_IMPORT("hetgpu", "launch_kernel")
int32_t hg_launch_kernel(hg_function f, uint32_t gx, uint32_t gy, uint32_t gz, uint32_t bx, uint32_t by, uint32_t bz,
                         uint32_t shared_bytes, void **params);
HG_IMPORT("hetgpu", "synchronize") int32_t hg_synchronize(void);

HG_IMPORT("mvvm", "log") void mvvm_log(const char *msg, uint32_t len);
HG_IMPORT("mvvm", "now_ns") uint64_t mvvm_now_ns(void);
/* Hands the host a w*h grid of u32 cells to show; the browser host waits for
 * the next animation frame. A non-zero return asks the guest to stop. */
HG_IMPORT("mvvm", "frame") int32_t mvvm_frame(const uint32_t *cells, uint32_t w, uint32_t h, uint32_t generation);
/* Writes the device name, returns its length. */
HG_IMPORT("mvvm", "device_name") uint32_t mvvm_device_name(char *buf, uint32_t cap);
/* Shows w*h RGBA8 (premultiplied) pixels that are in device memory at fb,
 * stride_px pixels per row (a multiple of 64); the browser host copies them
 * straight to a WebGPU canvas. Not a suspension point. */
HG_IMPORT("mvvm", "present")
int32_t mvvm_present(hg_dptr fb, uint32_t w, uint32_t h, uint32_t stride_px, uint32_t frame);

#ifndef HG_NO_ASYNCIFY
/* Asyncify's save area ({cur, end} then the buffer). The host calls
 * mvvm_async_data() before unwinding; a snapshot stores the area as part of
 * linear memory. Reactor guests (HG_NO_ASYNCIFY) only stop between calls. */
static struct {
    uint32_t cur, end;
    uint8_t buf[64 << 10];
} mvvm_async;

HG_EXPORT("mvvm_async_data") void *mvvm_async_data(void)
{
    mvvm_async.cur = (uint32_t)(uintptr_t)mvvm_async.buf;
    mvvm_async.end = (uint32_t)(uintptr_t)(mvvm_async.buf + sizeof mvvm_async.buf);
    return &mvvm_async;
}
#endif

#ifndef HG_HOSTED
/* Freestanding helpers: clang may emit calls to these. A guest built
 * against a libc defines HG_HOSTED and gets them from there. */
void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dd = d;
    const uint8_t *ss = s;
    while (n--)
        *dd++ = *ss++;
    return d;
}

void *memset(void *d, int c, size_t n)
{
    uint8_t *dd = d;
    while (n--)
        *dd++ = (uint8_t)c;
    return d;
}
#endif

static inline uint32_t hg_strlen(const char *s)
{
    uint32_t n = 0;
    while (s[n])
        n++;
    return n;
}

/* A tiny formatter for log lines: %s %d %u %x %llu %f(3 decimals). */
typedef struct {
    char b[512];
    uint32_t n;
} hg_line;

static void hg_put(hg_line *l, char c)
{
    if (l->n < sizeof l->b)
        l->b[l->n++] = c;
}

static void hg_puts(hg_line *l, const char *s)
{
    while (*s)
        hg_put(l, *s++);
}

static void hg_putu(hg_line *l, uint64_t v, unsigned base)
{
    char t[24];
    int i = 0;
    do {
        t[i++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v);
    while (i)
        hg_put(l, t[--i]);
}

static void hg_puti(hg_line *l, int64_t v)
{
    if (v < 0) {
        hg_put(l, '-');
        hg_putu(l, (uint64_t)-v, 10);
    } else {
        hg_putu(l, (uint64_t)v, 10);
    }
}

static void hg_putf(hg_line *l, double v)
{
    if (v < 0) {
        hg_put(l, '-');
        v = -v;
    }
    uint64_t whole = (uint64_t)v;
    uint64_t frac = (uint64_t)((v - (double)whole) * 1000.0 + 0.5);
    if (frac >= 1000) {
        whole++;
        frac -= 1000;
    }
    hg_putu(l, whole, 10);
    hg_put(l, '.');
    hg_put(l, (char)('0' + frac / 100));
    hg_put(l, (char)('0' + frac / 10 % 10));
    hg_put(l, (char)('0' + frac % 10));
}

static void hg_emit(hg_line *l)
{
    mvvm_log(l->b, l->n);
    l->n = 0;
}

#define HG_CHECK(call)                                                                                                 \
    do {                                                                                                               \
        int32_t hg_rc_ = (call);                                                                                       \
        if (hg_rc_) {                                                                                                  \
            hg_line hg_l_ = {.n = 0};                                                                                  \
            hg_puts(&hg_l_, "hetgpu error ");                                                                          \
            hg_puti(&hg_l_, hg_rc_);                                                                                   \
            hg_puts(&hg_l_, " at " #call);                                                                             \
            hg_emit(&hg_l_);                                                                                           \
            return -hg_rc_;                                                                                            \
        }                                                                                                              \
    } while (0)

#endif
