// Conway's Life on a torus. A cell holds its age (0 = dead, saturating at
// 255) so the picture has colour; the rule only looks at alive/dead, and the
// whole kernel is integer arithmetic, so every GPU computes the same bits.
extern "C" __global__ void life_step(const unsigned *in, unsigned *out, int w, int h)
{
    int x = blockIdx.x * blockDim.x + threadIdx.x;
    int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h)
        return;
    int xm = x == 0 ? w - 1 : x - 1, xp = x == w - 1 ? 0 : x + 1;
    int ym = y == 0 ? h - 1 : y - 1, yp = y == h - 1 ? 0 : y + 1;
    unsigned n = (in[ym * w + xm] != 0) + (in[ym * w + x] != 0) + (in[ym * w + xp] != 0) +
                 (in[y * w + xm] != 0) + (in[y * w + xp] != 0) +
                 (in[yp * w + xm] != 0) + (in[yp * w + x] != 0) + (in[yp * w + xp] != 0);
    unsigned age = in[y * w + x];
    unsigned next = 0;
    if (n == 3 && age == 0)
        next = 1;
    else if ((n == 2 || n == 3) && age != 0)
        next = age < 255 ? age + 1 : 255;
    out[y * w + x] = next;
}

// Deterministic soup: a hash of (x, y, seed) decides each starting cell.
extern "C" __global__ void life_seed(unsigned *grid, int w, int h, unsigned seed, unsigned density)
{
    int x = blockIdx.x * blockDim.x + threadIdx.x;
    int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h)
        return;
    unsigned v = (unsigned)(y * w + x) * 0x9E3779B1u ^ seed;
    v ^= v >> 16;
    v *= 0x85EBCA6Bu;
    v ^= v >> 13;
    v *= 0xC2B2AE35u;
    v ^= v >> 16;
    grid[y * w + x] = (v & 255u) < density ? 1u : 0u;
}
