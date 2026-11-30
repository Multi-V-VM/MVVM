/* Conway's Life computed by PTX kernels (life.cu) called from wasm32.
 * run(w, h, generations, frame_every, seed) seeds the board on the GPU, steps
 * it `generations` times and every `frame_every` generations copies it back
 * and shows it with mvvm.frame. Returns the FNV-1a hash of the final board,
 * which is the same on every GPU, so an interrupted, migrated run can be
 * compared bit-for-bit with an uninterrupted one. */
#include "hetgpu_guest.h"
#include "life_ptx.h"

#define MAX_CELLS (1024 * 1024)

static uint32_t cells[MAX_CELLS];

static uint32_t fnv1a(const uint32_t *v, uint32_t n)
{
    uint32_t h = 2166136261u;
    const uint8_t *b = (const uint8_t *)v;
    for (uint32_t i = 0; i < n * 4; i++)
        h = (h ^ b[i]) * 16777619u;
    return h;
}

static uint32_t population(const uint32_t *v, uint32_t n)
{
    uint32_t p = 0;
    for (uint32_t i = 0; i < n; i++)
        p += v[i] != 0;
    return p;
}

HG_EXPORT("run") int32_t run(int32_t w, int32_t h, int32_t generations, int32_t frame_every, uint32_t seed)
{
    if (w <= 0 || h <= 0 || (uint64_t)w * (uint64_t)h > MAX_CELLS || generations < 0)
        return -1;
    uint32_t n = (uint32_t)(w * h);
    hg_line l = {.n = 0};
    char dev[128];
    uint32_t dn = mvvm_device_name(dev, sizeof dev - 1);
    dev[dn < sizeof dev ? dn : sizeof dev - 1] = 0;
    hg_puts(&l, "life: ");
    hg_putu(&l, (uint32_t)w, 10);
    hg_put(&l, 'x');
    hg_putu(&l, (uint32_t)h, 10);
    hg_puts(&l, " gens=");
    hg_putu(&l, (uint32_t)generations, 10);
    hg_puts(&l, " on ");
    hg_puts(&l, dev);
    hg_emit(&l);

    hg_module m;
    hg_function step, seedk;
    HG_CHECK(hg_module_load(&m, life_ptx, sizeof life_ptx - 1));
    HG_CHECK(hg_module_get_function(&step, m, "life_step", 9));
    HG_CHECK(hg_module_get_function(&seedk, m, "life_seed", 9));
    hg_dptr grid[2];
    HG_CHECK(hg_mem_alloc(&grid[0], (uint64_t)n * 4));
    HG_CHECK(hg_mem_alloc(&grid[1], (uint64_t)n * 4));

    uint32_t gx = ((uint32_t)w + 15) / 16, gy = ((uint32_t)h + 15) / 16;
    uint32_t density = 80;
    void *sp[] = {&grid[0], &w, &h, &seed, &density};
    HG_CHECK(hg_launch_kernel(seedk, gx, gy, 1, 16, 16, 1, 0, sp));

    uint64_t t0 = mvvm_now_ns();
    int cur = 0;
    for (int32_t g = 0; g < generations; g++) {
        void *p[] = {&grid[cur], &grid[cur ^ 1], &w, &h};
        HG_CHECK(hg_launch_kernel(step, gx, gy, 1, 16, 16, 1, 0, p));
        cur ^= 1;
        if (frame_every > 0 && (g + 1) % frame_every == 0) {
            HG_CHECK(hg_memcpy_dtoh(cells, grid[cur], n * 4));
            if (mvvm_frame(cells, (uint32_t)w, (uint32_t)h, (uint32_t)(g + 1)))
                break;
        }
    }
    HG_CHECK(hg_synchronize());
    uint64_t t1 = mvvm_now_ns();
    HG_CHECK(hg_memcpy_dtoh(cells, grid[cur], n * 4));
    uint32_t hash = fnv1a(cells, n);
    hg_puts(&l, "life: done population=");
    hg_putu(&l, population(cells, n), 10);
    hg_puts(&l, " fnv1a=0x");
    hg_putu(&l, hash, 16);
    hg_puts(&l, " ms_since_seed=");
    hg_putf(&l, (double)(t1 - t0) / 1e6);
    hg_emit(&l);
    HG_CHECK(hg_mem_free(grid[0]));
    HG_CHECK(hg_mem_free(grid[1]));
    return (int32_t)hash;
}
