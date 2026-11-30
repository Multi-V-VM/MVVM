/* hgcdemo: a WASI reactor that paints a browser-like scene with hgc.
 *
 * The layers (tab strip, a scrolling page, a floating card, a spinner that
 * is repainted every frame) are rasterized on the CPU in wasm and composited
 * on the GPU by hgc's PTX kernels; the host calls render_frame once per
 * display frame and shows what hgc_present hands it. Frame N depends only
 * on N, so every host and GPU must produce the same pixels.
 *
 * Exports: init(width, height), render_frame(frame_no, time_ms). */
#include "hgc.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#define HG_HOSTED
#define HG_NO_ASYNCIFY
#include "hetgpu_guest.h"

typedef struct {
    uint32_t *px;
    int w, h;
} image;

enum { TOOLBAR_H = 84, PAGE_W = 1024, PAGE_H = 1600, CARD_W = 320, CARD_H = 200, SPIN = 160 };
enum { L_PAGE, L_TOOLBAR, L_CARD, L_SPINNER, L_THUMB };

static uint32_t page_px[PAGE_W * PAGE_H], toolbar_px[PAGE_W * TOOLBAR_H], card_px[CARD_W * CARD_H],
    spin_px[SPIN * SPIN], thumb_px[8 * 96];
static image page = {page_px, PAGE_W, PAGE_H}, toolbar = {toolbar_px, PAGE_W, TOOLBAR_H},
             card = {card_px, CARD_W, CARD_H}, spinner = {spin_px, SPIN, SPIN}, thumb = {thumb_px, 8, 96};
static uint32_t fb_w, fb_h;

/* ------------------------------------------------------------ raster */

static uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    return (r * a + 127) / 255 | (g * a + 127) / 255 << 8 | (b * a + 127) / 255 << 16 | a << 24;
}

static uint32_t lerp_rgba(uint32_t c0, uint32_t c1, float t)
{
    uint32_t out = 0;
    for (int s = 0; s < 32; s += 8) {
        float a = (float)(c0 >> s & 255), b = (float)(c1 >> s & 255);
        out |= (uint32_t)(a + (b - a) * t + 0.5f) << s;
    }
    return out;
}

/* Source-over of premultiplied src scaled by coverage (0..1). */
static void plot(image *im, int x, int y, uint32_t src, float cov)
{
    if (x < 0 || y < 0 || x >= im->w || y >= im->h || cov <= 0)
        return;
    uint32_t k = cov >= 1 ? 256 : (uint32_t)(cov * 256 + 0.5f);
    uint32_t *d = &im->px[y * im->w + x], out = 0;
    uint32_t sa = ((src >> 24) * k) >> 8;
    for (int s = 0; s < 32; s += 8) {
        uint32_t sc = ((src >> s & 255) * k) >> 8, dc = *d >> s & 255;
        uint32_t v = sc + (dc * (255 - sa) + 127) / 255;
        out |= (v > 255 ? 255 : v) << s;
    }
    *d = out;
}

static void fill(image *im, uint32_t c)
{
    for (int i = 0; i < im->w * im->h; i++)
        im->px[i] = c;
}

/* Anti-aliased rounded rectangle with a vertical gradient c0 -> c1. */
static void round_rect(image *im, float x, float y, float w, float h, float r, uint32_t c0, uint32_t c1)
{
    float cx = x + w / 2, cy = y + h / 2, hx = w / 2 - r, hy = h / 2 - r;
    for (int py = (int)floorf(y); py < (int)ceilf(y + h); py++) {
        uint32_t c = lerp_rgba(c0, c1, h > 1 ? ((float)py + 0.5f - y) / h : 0);
        for (int px = (int)floorf(x); px < (int)ceilf(x + w); px++) {
            float qx = fabsf((float)px + 0.5f - cx) - hx, qy = fabsf((float)py + 0.5f - cy) - hy;
            float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
            float d = sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0) - r;
            plot(im, px, py, c, 0.5f - d);
        }
    }
}

static void circle(image *im, float cx, float cy, float r, uint32_t c)
{
    for (int py = (int)(cy - r - 1); py <= (int)(cy + r + 1); py++)
        for (int px = (int)(cx - r - 1); px <= (int)(cx + r + 1); px++) {
            float dx = (float)px + 0.5f - cx, dy = (float)py + 0.5f - cy;
            plot(im, px, py, c, r + 0.5f - sqrtf(dx * dx + dy * dy));
        }
}

/* A ring segment from angle a0 to a1 (radians, clockwise from 12 o'clock). */
static void arc(image *im, float cx, float cy, float r, float width, float a0, float a1, uint32_t c)
{
    for (int py = (int)(cy - r - width); py <= (int)(cy + r + width); py++)
        for (int px = (int)(cx - r - width); px <= (int)(cx + r + width); px++) {
            float dx = (float)px + 0.5f - cx, dy = (float)py + 0.5f - cy;
            float a = atan2f(dx, -dy);
            if (a < 0)
                a += 6.2831853f;
            float in = a1 - a0 >= 6.2831853f || (a0 <= a && a <= a1) || (a + 6.2831853f <= a1);
            if (!in)
                continue;
            float d = fabsf(sqrtf(dx * dx + dy * dy) - r);
            plot(im, px, py, c, width / 2 + 0.5f - d);
        }
}

/* 5x7 glyphs: seven rows, bit 4 is the leftmost column. */
static const char glyph_chars[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789./+-:";
static const uint8_t glyphs[][7] = {
    {0, 0, 0, 0, 0, 0, 0},
    {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E},
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11},
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}, {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
    {0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0, 0, 0, 0, 0, 0x0C, 0x0C},                {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10},
    {0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0},       {0, 0, 0, 0x1F, 0, 0, 0},
    {0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0},
};

static void text(image *im, int x, int y, int scale, uint32_t c, const char *s)
{
    for (; *s; s++, x += 6 * scale) {
        char ch = *s >= 'a' && *s <= 'z' ? (char)(*s - 32) : *s;
        const char *g = strchr(glyph_chars, ch);
        if (!g || !ch)
            continue;
        const uint8_t *rows = glyphs[g - glyph_chars];
        for (int r = 0; r < 7; r++)
            for (int col = 0; col < 5; col++)
                if (rows[r] >> (4 - col) & 1)
                    for (int dy = 0; dy < scale; dy++)
                        for (int dx = 0; dx < scale; dx++)
                            plot(im, x + col * scale + dx, y + r * scale + dy, c, 1);
    }
}

/* ------------------------------------------------------------ scene */

static void paint_toolbar(void)
{
    image *im = &toolbar;
    fill(im, rgba(222, 225, 230, 255));
    round_rect(im, 12, 8, 300, 34, 10, rgba(255, 255, 255, 255), rgba(248, 249, 250, 255));
    circle(im, 32, 25, 7, rgba(66, 133, 244, 255));
    text(im, 48, 18, 2, rgba(60, 64, 67, 255), "Chromium on WASIX32");
    text(im, 334, 18, 2, rgba(95, 99, 104, 255), "+");
    fill(&(image){im->px + 42 * im->w, im->w, 42}, rgba(255, 255, 255, 255));
    for (int i = 0; i < 3; i++)
        circle(im, 24 + 30 * (float)i, 63, 9, rgba(95, 99, 104, 255));
    round_rect(im, 112, 48, 860, 30, 15, rgba(241, 243, 244, 255), rgba(241, 243, 244, 255));
    text(im, 132, 56, 2, rgba(32, 33, 36, 255), "asplos.dev/MVVM/chromium/");
    circle(im, 1000, 63, 11, rgba(26, 115, 232, 255));
    for (int x = 0; x < im->w; x++)
        im->px[(TOOLBAR_H - 1) * im->w + x] = rgba(218, 220, 224, 255);
}

static void paint_page(void)
{
    image *im = &page;
    fill(im, rgba(255, 255, 255, 255));
    round_rect(im, 0, 0, PAGE_W, 260, 0, rgba(103, 58, 183, 255), rgba(33, 150, 243, 255));
    text(im, 64, 70, 6, rgba(255, 255, 255, 255), "MVVM + hetGPU");
    text(im, 66, 140, 3, rgba(232, 234, 246, 255), "wasm32 paints, PTX composites");
    text(im, 66, 180, 2, rgba(232, 234, 246, 255), "WebGPU in the browser. Vulkan, Metal, DX12 natively.");
    static const uint32_t accents[][2] = {{0xff5722, 0xffc107}, {0x009688, 0x8bc34a}, {0x3f51b5, 0x00bcd4},
                                          {0xe91e63, 0x9c27b0}, {0x795548, 0xff9800}, {0x607d8b, 0x03a9f4}};
    for (int i = 0; i < 12; i++) {
        float x = 64 + (float)(i % 3) * 304, y = 300 + (float)(i / 3) * 300;
        const uint32_t *a = accents[i % 6];
        round_rect(im, x - 2, y - 2, 284, 264, 14, rgba(0, 0, 0, 24), rgba(0, 0, 0, 24));
        round_rect(im, x, y, 280, 260, 12, rgba(250, 250, 250, 255), rgba(250, 250, 250, 255));
        round_rect(im, x, y, 280, 140, 12, rgba(a[0] >> 16, a[0] >> 8 & 255, a[0] & 255, 255),
                   rgba(a[1] >> 16, a[1] >> 8 & 255, a[1] & 255, 255));
        circle(im, x + 220, y + 70, 36, rgba(255, 255, 255, 90));
        static const char *titles[] = {"Layer tree", "Raster", "Composite", "Present", "Snapshot", "Migrate"};
        text(im, (int)x + 16, (int)y + 156, 3, rgba(32, 33, 36, 255), titles[i % 6]);
        for (int l = 0; l < 3; l++)
            round_rect(im, x + 16, y + 192 + (float)l * 20, l == 2 ? 150 : 248, 10, 5, rgba(189, 193, 198, 255),
                       rgba(189, 193, 198, 255));
    }
    text(im, 64, PAGE_H - 60, 2, rgba(95, 99, 104, 255), "Rendered by a wasm32 guest on MVVM.");
}

static void paint_card(void)
{
    image *im = &card;
    fill(im, 0);
    round_rect(im, 0, 0, CARD_W, CARD_H, 20, rgba(0, 0, 0, 60), rgba(0, 0, 0, 30));
    round_rect(im, 4, 2, CARD_W - 8, CARD_H - 10, 18, rgba(255, 193, 7, 255), rgba(255, 87, 34, 255));
    circle(im, 260, 54, 30, rgba(255, 255, 255, 110));
    text(im, 24, 30, 3, rgba(255, 255, 255, 255), "GPU");
    text(im, 24, 64, 3, rgba(255, 255, 255, 255), "composited");
    text(im, 24, 130, 2, rgba(255, 255, 255, 230), "affine + opacity");
    text(im, 24, 152, 2, rgba(255, 255, 255, 230), "PTX on WebGPU");
}

static void paint_spinner(uint32_t frame)
{
    image *im = &spinner;
    fill(im, 0);
    circle(im, 80, 80, 76, rgba(32, 33, 36, 200));
    float a0 = (float)(frame % 90) * (6.2831853f / 90);
    float len = 1.5f + 1.2f * sinf((float)frame * 0.05f);
    arc(im, 80, 80, 54, 12, a0, a0 + len, rgba(66, 133, 244, 255));
    char num[8];
    int n = 0;
    uint32_t v = frame % 1000;
    num[n++] = (char)('0' + v / 100);
    num[n++] = (char)('0' + v / 10 % 10);
    num[n++] = (char)('0' + v % 10);
    num[n] = 0;
    text(im, 80 - 27, 80 - 10, 3, rgba(255, 255, 255, 255), num);
}

#define CHECK(call)                                                                                                    \
    do {                                                                                                               \
        int rc_ = (call);                                                                                              \
        if (rc_)                                                                                                       \
            return rc_;                                                                                                \
    } while (0)

HG_EXPORT("init") int init(uint32_t width, uint32_t height)
{
    fb_w = width;
    fb_h = height;
    CHECK(hgc_init(width, height));
    paint_page();
    paint_toolbar();
    paint_card();
    round_rect(&thumb, 0, 0, 8, 96, 4, rgba(0, 0, 0, 110), rgba(0, 0, 0, 110));
    image *layers[] = {&page, &toolbar, &card, &spinner, &thumb};
    for (uint32_t i = 0; i < 5; i++) {
        CHECK(hgc_layer(i, (uint32_t)layers[i]->w, (uint32_t)layers[i]->h));
        if (i != L_SPINNER)
            CHECK(hgc_layer_upload(i, layers[i]->px, (uint32_t)layers[i]->w * 4));
    }
    char name[96];
    uint32_t n = mvvm_device_name(name, sizeof name);
    hg_line l = {.n = 0};
    hg_puts(&l, "hgcdemo: ");
    hg_putu(&l, width, 10);
    hg_put(&l, 'x');
    hg_putu(&l, height, 10);
    hg_puts(&l, " on ");
    for (uint32_t i = 0; i < n; i++)
        hg_put(&l, name[i]);
    hg_emit(&l);
    return 0;
}

HG_EXPORT("render_frame") int render_frame(uint32_t frame_no, double time_ms)
{
    (void)time_ms; /* animation follows frame_no so every host draws the same frames */
    float t = (float)frame_no / 60.0f;
    float view_h = (float)fb_h - TOOLBAR_H, max_scroll = PAGE_H - view_h;
    float scroll = max_scroll > 0 ? (0.5f - 0.5f * cosf(t * 0.6f)) * max_scroll : 0;
    scroll = floorf(scroll);

    paint_spinner(frame_no);
    CHECK(hgc_layer_upload(L_SPINNER, spinner.px, SPIN * 4));

    CHECK(hgc_clear(0xffffffffu));
    hgc_affine m = {1, 0, 0, 1, 0, (float)TOOLBAR_H - scroll};
    CHECK(hgc_draw(L_PAGE, &m, 1, 0, TOOLBAR_H, (int32_t)fb_w, (int32_t)view_h));

    float ang = 0.21f * sinf(t * 1.3f), sc = 1 + 0.06f * sinf(t * 2.1f);
    float ca = cosf(ang) * sc, sa = sinf(ang) * sc;
    float cx = (float)fb_w - 220, cy = (float)fb_h - 150;
    m = (hgc_affine){ca, sa, -sa, ca, cx - ca * CARD_W / 2 + sa * CARD_H / 2, cy - sa * CARD_W / 2 - ca * CARD_H / 2};
    CHECK(hgc_draw(L_CARD, &m, 0.8f + 0.2f * sinf(t * 0.9f), 0, 0, 0, 0));

    m = (hgc_affine){1, 0, 0, 1, 24, (float)fb_h - SPIN - 24};
    CHECK(hgc_draw(L_SPINNER, &m, 0.92f, 0, 0, 0, 0));

    float thumb_y = TOOLBAR_H + 4 + (max_scroll > 0 ? scroll / max_scroll : 0) * (view_h - 96 - 8);
    m = (hgc_affine){1, 0, 0, 1, (float)fb_w - 12, floorf(thumb_y)};
    CHECK(hgc_draw(L_THUMB, &m, 1, 0, 0, 0, 0));

    m = (hgc_affine){1, 0, 0, 1, 0, 0};
    CHECK(hgc_draw(L_TOOLBAR, &m, 1, 0, 0, 0, 0));
    return hgc_present(frame_no);
}
