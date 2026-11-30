// hgc: a layer compositor for wasm guests, as PTX. A guest rasterizes layers
// on the CPU (e.g. with Skia), uploads them, and these kernels transform and
// blend them into a framebuffer that the host shows (mvvm.present).
//
// Pixels are RGBA8, premultiplied, one u32 per pixel (R in the low byte).
// All arithmetic is integer: 16.16 fixed-point sampling and exact /255
// blending, so every GPU (and the browser and native hosts) produce the same
// bits for the same frame.

__device__ __forceinline__ unsigned texel(const unsigned *src, int w, int h, int stride, int x, int y)
{
    return (x < 0 || y < 0 || x >= w || y >= h) ? 0u : src[y * stride + x];
}

__device__ __forceinline__ unsigned div255(unsigned v)
{
    v += 128u;
    return (v + (v >> 8)) >> 8;
}

// Fills [x0, x1) x [y0, y1) of the framebuffer with one colour.
extern "C" __global__ void hgc_fill(unsigned *fb, int stride, int x0, int y0, int x1, int y1, unsigned rgba)
{
    int x = x0 + (int)(blockIdx.x * blockDim.x + threadIdx.x);
    int y = y0 + (int)(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= x1 || y >= y1)
        return;
    fb[y * stride + x] = rgba;
}

// Draws a layer over [x0, x1) x [y0, y1) of the framebuffer (source-over).
// (m00 m01 m02; m10 m11 m12) is the inverse transform in 16.16, already
// offset for pixel centres: the layer sample for framebuffer pixel (x, y) is
// at (m00*x + m01*y + m02, m10*x + m11*y + m12), bilinearly filtered, with
// transparent black outside the layer. opacity is 0..256.
extern "C" __global__ void hgc_blend(unsigned *fb, int fb_stride, const unsigned *src, int sw, int sh, int src_stride,
                                     int x0, int y0, int x1, int y1, int m00, int m01, int m02, int m10, int m11,
                                     int m12, unsigned opacity)
{
    int x = x0 + (int)(blockIdx.x * blockDim.x + threadIdx.x);
    int y = y0 + (int)(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= x1 || y >= y1)
        return;
    int sx = m00 * x + m01 * y + m02;
    int sy = m10 * x + m11 * y + m12;
    int ix = sx >> 16, iy = sy >> 16;
    if (ix < -1 || iy < -1 || ix >= sw || iy >= sh)
        return;
    unsigned fx = ((unsigned)sx >> 8) & 255u, fy = ((unsigned)sy >> 8) & 255u;
    unsigned p00 = texel(src, sw, sh, src_stride, ix, iy);
    unsigned p10 = texel(src, sw, sh, src_stride, ix + 1, iy);
    unsigned p01 = texel(src, sw, sh, src_stride, ix, iy + 1);
    unsigned p11 = texel(src, sw, sh, src_stride, ix + 1, iy + 1);
    if ((p00 | p10 | p01 | p11) == 0u)
        return;
    unsigned w00 = (256u - fx) * (256u - fy), w10 = fx * (256u - fy), w01 = (256u - fx) * fy, w11 = fx * fy;
    unsigned s[4];
    for (int c = 0; c < 4; c++) {
        unsigned sh8 = 8u * (unsigned)c;
        unsigned v = ((p00 >> sh8) & 255u) * w00 + ((p10 >> sh8) & 255u) * w10 + ((p01 >> sh8) & 255u) * w01 +
                     ((p11 >> sh8) & 255u) * w11;
        v = (v + 32768u) >> 16;
        s[c] = (v * opacity + 128u) >> 8;
    }
    unsigned d = fb[y * fb_stride + x];
    unsigned inv = 255u - s[3];
    unsigned out = 0;
    for (int c = 0; c < 4; c++) {
        unsigned sh8 = 8u * (unsigned)c;
        unsigned v = s[c] + div255(((d >> sh8) & 255u) * inv);
        out |= (v > 255u ? 255u : v) << sh8;
    }
    fb[y * fb_stride + x] = out;
}
