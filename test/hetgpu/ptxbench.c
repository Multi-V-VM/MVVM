/* Runs the six kernels of bench.cu (as PTX) from wasm32 and checks them
 * against a CPU reference computed in the guest. run(vec_n, mat_n, bodies,
 * reps): for each kernel one checked launch, then `reps` timed launches
 * (ending with hetgpu.synchronize). Prints one JSON line per kernel and
 * returns the number of failed checks. */
#include "hetgpu_guest.h"
#include "bench_ptx.h"

#define MAX_VEC (1 << 21)

static float va[MAX_VEC], vb[MAX_VEC], vo[MAX_VEC];

static uint32_t lcg_state;
static float rnd(void)
{
    lcg_state = lcg_state * 1664525u + 1013904223u;
    return (float)(lcg_state >> 8) / (float)(1u << 24) - 0.5f;
}

static void fill(float *v, uint32_t n, uint32_t seed)
{
    lcg_state = seed;
    for (uint32_t i = 0; i < n; i++)
        v[i] = rnd();
}

static double dabs(double x)
{
    return x < 0 ? -x : x;
}

static int failures;
static hg_module mod;

static int32_t report(const char *name, uint32_t n, uint32_t reps, uint64_t ns, double work, const char *unit,
                      double maxerr, int ok)
{
    hg_line l = {.n = 0};
    double ms = (double)ns / 1e6 / (double)reps;
    hg_puts(&l, "{\"bench\":\"");
    hg_puts(&l, name);
    hg_puts(&l, "\",\"n\":");
    hg_putu(&l, n, 10);
    hg_puts(&l, ",\"reps\":");
    hg_putu(&l, reps, 10);
    hg_puts(&l, ",\"ms\":");
    hg_putf(&l, ms);
    hg_puts(&l, ",\"");
    hg_puts(&l, unit);
    hg_puts(&l, "\":");
    hg_putf(&l, ms > 0 ? work / (ms * 1e6) : 0);
    hg_puts(&l, ",\"maxerr_e6\":");
    hg_putf(&l, maxerr * 1e6);
    hg_puts(&l, ",\"ok\":");
    hg_puts(&l, ok ? "true}" : "false}");
    hg_emit(&l);
    failures += !ok;
    return 0;
}

static int32_t fn(hg_function *f, const char *name)
{
    HG_CHECK(hg_module_get_function(f, mod, name, hg_strlen(name)));
    return 0;
}

static int32_t up(hg_dptr *d, const float *v, uint32_t n)
{
    HG_CHECK(hg_mem_alloc(d, (uint64_t)n * 4));
    HG_CHECK(hg_memcpy_htod(*d, v, n * 4));
    return 0;
}

#define TRY(x)                                                                                                         \
    do {                                                                                                               \
        int32_t rc_ = (x);                                                                                             \
        if (rc_)                                                                                                       \
            return rc_;                                                                                                \
    } while (0)

static int32_t timed(hg_function f, uint32_t gx, uint32_t gy, uint32_t bx, uint32_t by, void **p, uint32_t reps,
                     uint64_t *ns)
{
    uint64_t t0 = mvvm_now_ns();
    for (uint32_t r = 0; r < reps; r++)
        HG_CHECK(hg_launch_kernel(f, gx, gy, 1, bx, by, 1, 0, p));
    HG_CHECK(hg_synchronize());
    *ns = mvvm_now_ns() - t0;
    return 0;
}

HG_EXPORT("run") int32_t run(int32_t vec_n, int32_t mat_n, int32_t bodies, int32_t reps)
{
    if (vec_n <= 0 || vec_n > MAX_VEC || mat_n <= 0 || mat_n * mat_n > MAX_VEC || bodies <= 0 ||
        bodies * 4 > MAX_VEC || reps <= 0)
        return -1;
    failures = 0;
    char dev[128];
    uint32_t dn = mvvm_device_name(dev, sizeof dev - 1);
    dev[dn < sizeof dev ? dn : sizeof dev - 1] = 0;
    hg_line l = {.n = 0};
    hg_puts(&l, "{\"device\":\"");
    hg_puts(&l, dev);
    hg_puts(&l, "\"}");
    hg_emit(&l);
    HG_CHECK(hg_module_load(&mod, bench_ptx, sizeof bench_ptx - 1));
    uint32_t n = (uint32_t)vec_n, R = (uint32_t)reps;
    uint64_t ns;

    /* vecadd */
    hg_function f;
    TRY(fn(&f, "vecadd"));
    fill(va, n, 1);
    fill(vb, n, 2);
    hg_dptr da, db, dc;
    TRY(up(&da, va, n));
    TRY(up(&db, vb, n));
    HG_CHECK(hg_mem_alloc(&dc, (uint64_t)n * 4));
    uint32_t g = (n + 255) / 256;
    void *pv[] = {&da, &db, &dc, &vec_n};
    HG_CHECK(hg_launch_kernel(f, g, 1, 1, 256, 1, 1, 0, pv));
    HG_CHECK(hg_memcpy_dtoh(vo, dc, n * 4));
    double err = 0;
    for (uint32_t i = 0; i < n; i++)
        if (vo[i] != va[i] + vb[i])
            err = 1;
    TRY(timed(f, g, 1, 256, 1, pv, R, &ns));
    report("vecadd", n, R, ns, 12.0 * n, "GBps", err, err == 0);

    /* saxpy: y = 2.5 x + y */
    TRY(fn(&f, "saxpy"));
    float alpha = 2.5f;
    void *ps[] = {&vec_n, &alpha, &da, &db};
    HG_CHECK(hg_launch_kernel(f, g, 1, 1, 256, 1, 1, 0, ps));
    HG_CHECK(hg_memcpy_dtoh(vo, db, n * 4));
    err = 0;
    for (uint32_t i = 0; i < n; i++) {
        double want = (double)alpha * va[i] + vb[i];
        double e = dabs(vo[i] - want) / (1 + dabs(want));
        if (e > err)
            err = e;
    }
    TRY(timed(f, g, 1, 256, 1, ps, R, &ns));
    report("saxpy", n, R, ns, 12.0 * n, "GBps", err, err < 1e-6);

    /* reduce_sum: 1024 partial sums */
    TRY(fn(&f, "reduce_sum"));
    uint32_t blocks = 1024;
    hg_dptr dp;
    HG_CHECK(hg_mem_alloc(&dp, blocks * 4));
    void *pr[] = {&da, &dp, &vec_n};
    HG_CHECK(hg_launch_kernel(f, blocks, 1, 1, 256, 1, 1, 0, pr));
    HG_CHECK(hg_memcpy_dtoh(vo, dp, blocks * 4));
    double sum = 0, want = 0, mag = 0;
    for (uint32_t i = 0; i < blocks; i++)
        sum += vo[i];
    for (uint32_t i = 0; i < n; i++) {
        want += va[i];
        mag += dabs(va[i]);
    }
    err = dabs(sum - want) / (1 + mag);
    TRY(timed(f, blocks, 1, 256, 1, pr, R, &ns));
    report("reduce_sum", n, R, ns, 4.0 * n, "GBps", err, err < 1e-5);
    HG_CHECK(hg_mem_free(dp));
    HG_CHECK(hg_mem_free(da));
    HG_CHECK(hg_mem_free(db));
    HG_CHECK(hg_mem_free(dc));

    /* matmul: 256 sampled entries checked in double */
    uint32_t k = (uint32_t)mat_n;
    fill(va, k * k, 3);
    fill(vb, k * k, 4);
    hg_dptr dA, dB, dC;
    TRY(up(&dA, va, k * k));
    TRY(up(&dB, vb, k * k));
    HG_CHECK(hg_mem_alloc(&dC, (uint64_t)k * k * 4));
    const char *mm[] = {"matmul_naive", "matmul_tiled"};
    for (int which = 0; which < 2; which++) {
        TRY(fn(&f, mm[which]));
        HG_CHECK(hg_memset_d8(dC, 0, k * k * 4));
        uint32_t gm = (k + 15) / 16;
        void *pm[] = {&dA, &dB, &dC, &mat_n};
        HG_CHECK(hg_launch_kernel(f, gm, gm, 1, 16, 16, 1, 0, pm));
        HG_CHECK(hg_memcpy_dtoh(vo, dC, k * k * 4));
        err = 0;
        lcg_state = 99;
        for (int s = 0; s < 256; s++) {
            lcg_state = lcg_state * 1664525u + 1013904223u;
            uint32_t i = (lcg_state >> 8) % k;
            lcg_state = lcg_state * 1664525u + 1013904223u;
            uint32_t j = (lcg_state >> 8) % k;
            double w = 0, m = 0;
            for (uint32_t t = 0; t < k; t++) {
                w += (double)va[i * k + t] * vb[t * k + j];
                m += dabs((double)va[i * k + t] * vb[t * k + j]);
            }
            double e = dabs(vo[i * k + j] - w) / (1 + m);
            if (e > err)
                err = e;
        }
        TRY(timed(f, gm, gm, 16, 16, pm, R, &ns));
        report(mm[which], k, R, ns, 2.0 * k * k * k, "GFLOPs", err, err < 1e-5);
    }
    HG_CHECK(hg_mem_free(dA));
    HG_CHECK(hg_mem_free(dB));
    HG_CHECK(hg_mem_free(dC));

    /* nbody: 64 sampled bodies checked in double */
    uint32_t nb = (uint32_t)bodies;
    lcg_state = 5;
    for (uint32_t i = 0; i < nb; i++) {
        va[i * 4 + 0] = rnd();
        va[i * 4 + 1] = rnd();
        va[i * 4 + 2] = rnd();
        float w = rnd();
        va[i * 4 + 3] = (w < 0 ? -w : w) + 0.1f;
    }
    TRY(fn(&f, "nbody"));
    hg_dptr dpos, dacc;
    TRY(up(&dpos, va, nb * 4));
    HG_CHECK(hg_mem_alloc(&dacc, (uint64_t)nb * 16));
    float eps2 = 0.01f;
    void *pn[] = {&dpos, &dacc, &bodies, &eps2};
    uint32_t gn = (nb + 127) / 128;
    HG_CHECK(hg_launch_kernel(f, gn, 1, 1, 128, 1, 1, 0, pn));
    HG_CHECK(hg_memcpy_dtoh(vo, dacc, nb * 16));
    err = 0;
    for (uint32_t s = 0; s < 64; s++) {
        uint32_t i = s * (nb / 64 ? nb / 64 : 1) % nb;
        double acc[3] = {0, 0, 0}, m = 0;
        for (uint32_t j = 0; j < nb; j++) {
            double d[3], d2 = eps2;
            for (int c = 0; c < 3; c++) {
                d[c] = (double)va[j * 4 + c] - va[i * 4 + c];
                d2 += d[c] * d[c];
            }
            double inv = 1 / __builtin_sqrt(d2);
            double sc = va[j * 4 + 3] * inv * inv * inv;
            for (int c = 0; c < 3; c++) {
                acc[c] += d[c] * sc;
                m += dabs(d[c] * sc);
            }
        }
        for (int c = 0; c < 3; c++) {
            double e = dabs(vo[i * 4 + c] - acc[c]) / (1 + m);
            if (e > err)
                err = e;
        }
    }
    TRY(timed(f, gn, 1, 128, 1, pn, R, &ns));
    report("nbody", nb, R, ns, 20.0 * nb * nb, "GFLOPs", err, err < 1e-4);
    HG_CHECK(hg_mem_free(dpos));
    HG_CHECK(hg_mem_free(dacc));
    return failures;
}
