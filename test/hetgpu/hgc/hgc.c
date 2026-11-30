/* hgc: see hgc.h. Kernels: compositor.cu (checked in as compositor.ptx and
 * embedded in compositor_ptx.h; regenerate both with test/hetgpu/ptx.sh). */
#define HG_HOSTED      /* memcpy/memset come from the guest's libc or main TU */
#define HG_NO_ASYNCIFY /* compositing never suspends */
#include "hgc.h"

#include "compositor_ptx.h"
#include "hetgpu_guest.h"

#define HGC_INVALID 1 /* CUDA_ERROR_INVALID_VALUE */
#define HGC_TILE 16

typedef struct {
    hg_dptr mem;
    uint32_t w, h;
} hgc_surface;

static struct {
    int ready;
    hg_module module;
    hg_function fill, blend;
    hgc_surface fb;
    uint32_t stride; /* framebuffer pixels per row: a multiple of 64 */
    hgc_surface layers[HGC_MAX_LAYERS];
} hgc;

static int hgc_alloc(hgc_surface *s, uint32_t w, uint32_t h, uint32_t stride)
{
    if (s->mem && s->w == w && s->h == h)
        return 0;
    if (s->mem) {
        int32_t rc = hg_mem_free(s->mem);
        s->mem = 0;
        if (rc)
            return rc;
    }
    uint64_t bytes = (uint64_t)stride * h * 4;
    int32_t rc = hg_mem_alloc(&s->mem, bytes ? bytes : 4);
    if (rc) {
        s->mem = 0;
        return rc;
    }
    s->w = w;
    s->h = h;
    return 0;
}

int hgc_init(uint32_t width, uint32_t height)
{
    if (!width || !height || width > 16384 || height > 16384)
        return HGC_INVALID;
    if (!hgc.ready) {
        int32_t rc = hg_module_load(&hgc.module, compositor_ptx, sizeof compositor_ptx - 1);
        if (!rc)
            rc = hg_module_get_function(&hgc.fill, hgc.module, "hgc_fill", 8);
        if (!rc)
            rc = hg_module_get_function(&hgc.blend, hgc.module, "hgc_blend", 9);
        if (rc)
            return rc;
        hgc.ready = 1;
    }
    uint32_t stride = (width + 63) & ~63u;
    if (hgc.fb.mem && stride != hgc.stride) {
        int32_t rc = hg_mem_free(hgc.fb.mem);
        hgc.fb.mem = 0;
        if (rc)
            return rc;
    }
    hgc.stride = stride;
    return hgc_alloc(&hgc.fb, width, height, stride);
}

int hgc_layer(uint32_t id, uint32_t w, uint32_t h)
{
    if (!hgc.ready || id >= HGC_MAX_LAYERS || !w || !h || w > 16384 || h > 16384)
        return HGC_INVALID;
    return hgc_alloc(&hgc.layers[id], w, h, w);
}

int hgc_layer_upload_rect(uint32_t id, const void *rgba, uint32_t stride, uint32_t x, uint32_t y, uint32_t w,
                          uint32_t h)
{
    if (id >= HGC_MAX_LAYERS || !hgc.layers[id].mem)
        return HGC_INVALID;
    hgc_surface *l = &hgc.layers[id];
    if (x > l->w || y > l->h || w > l->w - x || h > l->h - y || stride < w * 4)
        return HGC_INVALID;
    if (!w || !h)
        return 0;
    const uint8_t *src = rgba;
    hg_dptr dst = l->mem + ((uint64_t)y * l->w + x) * 4;
    if (x == 0 && w == l->w && stride == w * 4)
        return hg_memcpy_htod(dst, src, w * h * 4);
    for (uint32_t r = 0; r < h; r++) {
        int32_t rc = hg_memcpy_htod(dst + (uint64_t)r * l->w * 4, src + (uint64_t)r * stride, w * 4);
        if (rc)
            return rc;
    }
    return 0;
}

int hgc_layer_upload(uint32_t id, const void *rgba, uint32_t stride)
{
    if (id >= HGC_MAX_LAYERS || !hgc.layers[id].mem)
        return HGC_INVALID;
    return hgc_layer_upload_rect(id, rgba, stride, 0, 0, hgc.layers[id].w, hgc.layers[id].h);
}

static int32_t hgc_launch(hg_function f, int32_t x0, int32_t y0, int32_t x1, int32_t y1, void **params)
{
    uint32_t gx = (uint32_t)(x1 - x0 + HGC_TILE - 1) / HGC_TILE, gy = (uint32_t)(y1 - y0 + HGC_TILE - 1) / HGC_TILE;
    return hg_launch_kernel(f, gx, gy, 1, HGC_TILE, HGC_TILE, 1, 0, params);
}

int hgc_clear(uint32_t rgba)
{
    if (!hgc.fb.mem)
        return HGC_INVALID;
    int32_t stride = (int32_t)hgc.stride, x0 = 0, y0 = 0, x1 = (int32_t)hgc.fb.w, y1 = (int32_t)hgc.fb.h;
    void *params[] = {&hgc.fb.mem, &stride, &x0, &y0, &x1, &y1, &rgba};
    return hgc_launch(hgc.fill, x0, y0, x1, y1, params);
}

static int32_t hgc_fixed(double v)
{
    v *= 65536.0;
    if (v > 2147483647.0)
        return 2147483647;
    if (v < -2147483648.0)
        return (int32_t)0x80000000u;
    return (int32_t)(v >= 0 ? v + 0.5 : v - 0.5);
}

static int32_t hgc_floor(double v) { return (int32_t)v - ((double)(int32_t)v > v); }

int hgc_draw(uint32_t id, const hgc_affine *m, float opacity, int32_t clip_x, int32_t clip_y, int32_t clip_w,
             int32_t clip_h)
{
    if (!hgc.fb.mem || id >= HGC_MAX_LAYERS || !hgc.layers[id].mem)
        return HGC_INVALID;
    hgc_surface *l = &hgc.layers[id];
    hgc_affine t = m ? *m : (hgc_affine){1, 0, 0, 1, 0, 0};
    if (!(opacity > 0))
        return 0;
    uint32_t alpha = opacity >= 1 ? 256u : (uint32_t)(opacity * 256.0f + 0.5f);
    if (!alpha)
        return 0;

    double a = t.a, b = t.b, c = t.c, d = t.d, e = t.e, f = t.f;
    double det = a * d - b * c;
    if (!(det > 1e-9 || det < -1e-9))
        return 0;

    /* Framebuffer bounds of the transformed layer, one pixel wider for the
     * bilinear fringe, clipped to the framebuffer and the clip rectangle. */
    double xs[4] = {0, l->w, 0, l->w}, ys[4] = {0, 0, l->h, l->h};
    double minx = 1e30, miny = 1e30, maxx = -1e30, maxy = -1e30;
    for (int i = 0; i < 4; i++) {
        double px = a * xs[i] + c * ys[i] + e, py = b * xs[i] + d * ys[i] + f;
        minx = px < minx ? px : minx;
        maxx = px > maxx ? px : maxx;
        miny = py < miny ? py : miny;
        maxy = py > maxy ? py : maxy;
    }
    if (minx < -65536 || miny < -65536 || maxx > 65536 || maxy > 65536)
        return HGC_INVALID;
    int32_t x0 = hgc_floor(minx) - 1, y0 = hgc_floor(miny) - 1, x1 = hgc_floor(maxx) + 2, y1 = hgc_floor(maxy) + 2;
    int32_t cx0 = 0, cy0 = 0, cx1 = (int32_t)hgc.fb.w, cy1 = (int32_t)hgc.fb.h;
    if (clip_w > 0) {
        int32_t ch = clip_h > 0 ? clip_h : 0;
        cx0 = clip_x > cx0 ? clip_x : cx0;
        cy0 = clip_y > cy0 ? clip_y : cy0;
        cx1 = clip_x + clip_w < cx1 ? clip_x + clip_w : cx1;
        cy1 = clip_y + ch < cy1 ? clip_y + ch : cy1;
    }
    x0 = x0 > cx0 ? x0 : cx0;
    y0 = y0 > cy0 ? y0 : cy0;
    x1 = x1 < cx1 ? x1 : cx1;
    y1 = y1 < cy1 ? y1 : cy1;
    if (x0 >= x1 || y0 >= y1)
        return 0;

    /* Inverse transform, sampling at pixel centres (texel centres sit at
     * integer + 0.5 in layer space). */
    double ia = d / det, ic = -c / det, ie = (c * f - d * e) / det;
    double ib = -b / det, id_ = a / det, if_ = (b * e - a * f) / det;
    int32_t m00 = hgc_fixed(ia), m01 = hgc_fixed(ic), m02 = hgc_fixed(0.5 * ia + 0.5 * ic + ie - 0.5);
    int32_t m10 = hgc_fixed(ib), m11 = hgc_fixed(id_), m12 = hgc_fixed(0.5 * ib + 0.5 * id_ + if_ - 0.5);

    int32_t fb_stride = (int32_t)hgc.stride, sw = (int32_t)l->w, sh = (int32_t)l->h, src_stride = (int32_t)l->w;
    void *params[] = {&hgc.fb.mem, &fb_stride, &l->mem, &sw,  &sh,  &src_stride, &x0,  &y0,  &x1,
                      &y1,         &m00,       &m01,    &m02, &m10, &m11,        &m12, &alpha};
    return hgc_launch(hgc.blend, x0, y0, x1, y1, params);
}

int hgc_present(uint32_t frame_no)
{
    if (!hgc.fb.mem)
        return HGC_INVALID;
    return mvvm_present(hgc.fb.mem, hgc.fb.w, hgc.fb.h, hgc.stride, frame_no);
}
