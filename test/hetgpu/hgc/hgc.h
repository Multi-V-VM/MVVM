/* hgc: GPU layer compositing for wasm32 guests on MVVM + hetGPU.
 *
 * A guest rasterizes layers on the CPU (e.g. with Skia), uploads them, and
 * draws them with an affine transform, opacity and a clip rectangle into a
 * framebuffer in device memory; hgc_present() hands that framebuffer to the
 * host (mvvm.present), which shows it on a canvas (browser) or saves it
 * (native runner). Compositing runs as PTX kernels (compositor.cu) through
 * the hetgpu imports, so it runs on WebGPU in the browser and on
 * Vulkan/Metal/DX12 natively, with bit-identical results.
 *
 * Pixels are RGBA8, premultiplied alpha, byte order R, G, B, A. Every call
 * returns 0 or a hetgpu (CUresult-compatible) error code; none of them
 * blocks on the GPU, so they can run inside one render call of a reactor.
 * Single-threaded. */
#ifndef HGC_H
#define HGC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* x' = a*x + c*y + e, y' = b*x + d*y + f (the order of Canvas2D setTransform). */
typedef struct {
    float a, b, c, d, e, f;
} hgc_affine;

#define HGC_MAX_LAYERS 64

/* Creates (or resizes) the width x height framebuffer and loads the kernels. */
int hgc_init(uint32_t width, uint32_t height);
/* Creates or resizes layer id (< HGC_MAX_LAYERS) to w x h; contents are
 * undefined until uploaded. */
int hgc_layer(uint32_t id, uint32_t w, uint32_t h);
/* Uploads the whole layer; stride is in bytes. */
int hgc_layer_upload(uint32_t id, const void *rgba, uint32_t stride);
/* Uploads the w x h rectangle at (x, y) of the layer; rgba points at its
 * first pixel, stride is in bytes. */
int hgc_layer_upload_rect(uint32_t id, const void *rgba, uint32_t stride, uint32_t x, uint32_t y, uint32_t w,
                          uint32_t h);
/* Fills the framebuffer; rgba is 0xAABBGGRR (premultiplied). */
int hgc_clear(uint32_t rgba);
/* Draws layer id with transform m (NULL: identity), opacity 0..1, clipped
 * to the framebuffer rectangle (clip_x, clip_y, clip_w, clip_h); clip_w <= 0
 * means no clip. Source-over, bilinear filtering. */
int hgc_draw(uint32_t id, const hgc_affine *m, float opacity, int32_t clip_x, int32_t clip_y, int32_t clip_w,
             int32_t clip_h);
/* Shows the framebuffer. */
int hgc_present(uint32_t frame_no);

#ifdef __cplusplus
}
#endif

#endif
