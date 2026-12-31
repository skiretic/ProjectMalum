/* SPDX-License-Identifier: MIT */
/* frame: complete frames of a desktop through the renderer's compositor and the last pass, on the software
 * GPU, or on the real one (build.sh device): 1334x750 and the scaled 2000x1124, as 8-bit and as half-float pictures, whole and with small damage.
 * The CPU references are those of the compositor's own test (tests/graphics/test_mfws.c), which this includes.
 *   frame [directory]   also writes the pictures and panels there, as PPM */
#define main compositor_test_main
#include "test_mfws.c"
#undef main
#include "mfv9_present.h"

enum { PW = 750, PH = 1334, PSTRIDE = 3008 };
static struct mf_iokit g_kio;
static int g_bad;
static uint32_t *g_ref;
static int g_w, g_h;
static struct mfws_surface g_dst;
static int g_clip[4];

/* one draw, on the GPU and on the reference, inside g_clip */
static void
both(const struct rdraw *r, const struct mfws_surface *t)
{
   struct mfws_vertex v[4];
   struct mfws_draw d;
   memset(&d, 0, sizeof(d));
   for (int i = 0; i < 4; i++) {
      const int ix = i & 1, iy = i >> 1;
      v[i] = (struct mfws_vertex){ ix ? r->x1 : r->x0, iy ? r->y1 : r->y0, r->uv[0][ix ? 2 : 0], r->uv[0][iy ? 3 : 1],
                                   r->uv[1][ix ? 2 : 0], r->uv[1][iy ? 3 : 1], r->col[0], r->col[1], r->col[2], r->col[3] };
   }
   d.dst = g_dst; d.op = r->op; d.in[0] = r->in[0]; d.in[1] = r->in[1];
   if (r->t[0]) d.tex[0] = *t;
   d.blend = r->blend; memcpy(d.blend_state, r->bs, 6);
   d.clip_x0 = g_clip[0]; d.clip_y0 = g_clip[1]; d.clip_x1 = g_clip[2]; d.clip_y1 = g_clip[3];
   d.verts = v; d.count = 4; d.strip = 1;
   if (!mfws_draw(g_kio.conn, &d)) { printf("FAIL: a draw (op %d, blend %d) went to the CPU\n", r->op, r->blend); g_bad++; }
   static uint32_t *tmp;
   tmp = realloc(tmp, (size_t)g_w * g_h * 4);
   memcpy(tmp, g_ref, (size_t)g_w * g_h * 4);
   ref_draw(tmp, g_w, 0, r);
   for (int y = g_clip[1]; y < g_clip[3]; y++)
      memcpy(g_ref + (size_t)y * g_w + g_clip[0], tmp + (size_t)y * g_w + g_clip[0], (size_t)(g_clip[2] - g_clip[0]) * 4);
}

static struct mf_bo *desk, *shade, *glyphs, *arrow, *small;
static struct rtex r_desk, r_shade, r_glyphs, r_arrow, r_small;
static struct mfws_surface s_desk, s_shade, s_glyphs, s_arrow, s_small;

static struct mf_bo *
make(uint32_t bytes, const char *name) { return mf_bo_create(&g_dev, bytes, name); }

static void
pictures(void)
{
   desk = make(667 * 375 * 4 + 64, "desk"); shade = make(64 * 64, "shade"); glyphs = make(256 * 16, "glyphs");
   arrow = make(32 * 32 * 4, "arrow"); small = make(256 * 4 * 128, "small");
   uint32_t *d = desk->map;
   for (int y = 0; y < 375; y++) for (int x = 0; x < 667; x++) /* hills, sky and a fine grid that shows a wrong scale */
      d[y * 667 + x] = pack(y > 200 + 40 * sinf(x / 60.f) ? 0.2f : 0.35f + y / 900.f, y > 200 + 40 * sinf(x / 60.f) ? 0.45f + x / 2000.f : 0.55f,
                            0.3f + 0.5f * (375 - y) / 375, 1) ^ ((x / 8 + y / 8) & 1 ? 0x00040404 : 0);
   for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) {
      const float q = 1 - fminf(1, hypotf(x - 31.5f, y - 31.5f) / 32);
      ((uint8_t *)shade->map)[y * 64 + x] = (uint8_t)(180 * q);
   }
   for (int y = 0; y < 16; y++) for (int x = 0; x < 256; x++)
      ((uint8_t *)glyphs->map)[y * 256 + x] = ((x * 7 + (x / 8) * 31 + y * y * (1 + x / 16 % 3)) % 11 < 4 && x % 8 && y > 2 && y < 13) ? 255 - 9 * y : 0;
   for (int y = 0; y < 32; y++) for (int x = 0; x < 32; x++)
      ((uint32_t *)arrow->map)[y * 32 + x] = x < y && x + y < 40 ? (x == 0 || x == y - 1 ? 0xffffffff : 0xff000000) : 0;
#define TEX(n, b, w_, h_, p, f, bp, l) \
   r_##n = (struct rtex){ b->map, w_, h_, p, f, 1, l }; s_##n = surf(b, w_, h_, p, bp); s_##n.fmt = f; s_##n.normalized = 1; s_##n.linear = l
   TEX(desk, desk, 667, 375, 667 * 4, MFWS_FMT_BGRA8, 4, 1);
   TEX(shade, shade, 64, 64, 64, MFWS_FMT_R8, 1, 1);
   TEX(glyphs, glyphs, 256, 16, 256, MFWS_FMT_R8, 1, 0);
   TEX(arrow, arrow, 32, 32, 128, MFWS_FMT_BGRA8, 4, 0);
   TEX(small, small, 256, 128, 1024, MFWS_FMT_BGRA8, 4, 1);
}

static void
image(int x0, int y0, int x1, int y1, const struct rtex *r, const struct mfws_surface *s, int in, int blend, float cr, float cg, float cb, float ca)
{
   const struct rdraw d = { .x0 = x0, .y0 = y0, .x1 = x1, .y1 = y1, .uv = { { 0, 0, 1, 1 } }, .col = { cr, cg, cb, ca },
                            .op = r ? MFWS_OP_IMG : MFWS_OP_COLOR, .in = { in }, .t = { r }, .blend = blend };
   both(&d, s);
}

/* everything on the screen, in points times k / 4; only what is inside g_clip changes */
static void
desktop(int k, int cx, int cy)
{
#define P(v) ((v) * k / 4)
   image(0, 0, g_w, g_h, &r_desk, &s_desk, MFWS_IN_TEX, MFWS_BLEND_NONE, 1, 1, 1, 1);
   image(0, 0, g_w, P(24), NULL, NULL, 0, MFWS_BLEND_SOVER, .5f, .5f, .5f, .6f);          /* menu bar */
   image(P(90), P(60), P(610), P(360), &r_shade, &s_shade, MFWS_IN_AAAA, MFWS_BLEND_SOVER, 0, 0, 0, .8f); /* shadow */
   image(P(120), P(80), P(580), P(330), NULL, NULL, 0, MFWS_BLEND_SOVER, .9f, .9f, .92f, .95f);  /* window */
   for (int row = 0; row < 12; row++)
      image(P(140), P(110 + 16 * row), P(140) + 256, P(110 + 16 * row) + 16, &r_glyphs, &s_glyphs, MFWS_IN_AAAA, MFWS_BLEND_SOVER, .1f, .1f, .1f, 1);
   {  /* a selection that darkens (reads the picture), and a blend the hardware lacks */
      struct rdraw d = { .x0 = P(140), .y0 = P(142), .x1 = P(400), .y1 = P(158), .col = { .2f, .3f, .4f, .4f }, .op = MFWS_OP_COLOR,
                         .blend = MFWS_BLEND_PLUS_DARKER };
      both(&d, NULL);
      struct rdraw e = { .x0 = P(420), .y0 = P(200), .x1 = P(560), .y1 = P(300), .col = { .4f, .2f, .1f, .5f }, .op = MFWS_OP_COLOR,
                         .blend = MFWS_BLEND_STATE, .bs = { 6, 5, 0, 1, 5, 0 } }; /* s * d + d * (1 - sa) */
      both(&e, NULL);
   }
   image(P(cx), P(cy), P(cx) + 32, P(cy) + 32, &r_arrow, &s_arrow, MFWS_IN_TEX, MFWS_BLEND_SOVER, 1, 1, 1, 1);
}

static int
differs(const uint32_t *a, uint32_t b, int tol, const char *what, int x, int y)
{
   if (close_px(*a, b, tol)) return 0;
   if (g_bad < 12) printf("  %s (%d,%d): 0x%08x, reference 0x%08x\n", what, x, y, *a, b);
   g_bad++;
   return 1;
}

static uint32_t
average(const uint32_t *p, int w, int h, int stride, int ox, int oy) /* of the 1.5 x 1.5 pixels, in thirds */
{
   uint32_t out = 0;
   for (int c = 0; c < 4; c++) {
      float sum = 0;
      for (int j = 0; j < 3; j++) for (int i = 0; i < 3; i++) {
         int x = (3 * ox + i) / 2, y = (3 * oy + j) / 2;
         if (x >= w) x = w - 1;
         if (y >= h) y = h - 1;
         sum += p[y * stride + x] >> 8 * c & 255;
      }
      out |= (uint32_t)lrintf(sum / 9) << 8 * c;
   }
   return out;
}

static void
ppm(const char *dir, const char *name, const uint32_t *p, int w, int h, int stride)
{
   char path[1024];
   if (!dir) return;
   snprintf(path, sizeof(path), "%s/%s.ppm", dir, name);
   FILE *f = fopen(path, "wb");
   if (!f) return;
   fprintf(f, "P6\n%d %d\n255\n", w, h);
   for (int y = 0; y < h; y++) for (int x = 0; x < w; x++)
      fwrite((uint8_t[]){ p[y * stride + x] >> 16, p[y * stride + x] >> 8, p[y * stride + x] }, 1, 3, f);
   fclose(f);
}

static struct mfv9_present g_present;

static void
present(const struct mf_surface *src, const struct mf_surface *dst, const struct mf_rect *damage)
{
   struct mf_submit_cl sub;
   bool post;
   uint64_t seq = 0;
   if (!mfv9_present_encode(&g_present, src, dst, damage, damage ? 1 : 0, &sub) || !(seq = mf_iokit_submit_cl_async(&g_kio, &sub, &post)) ||
       !mf_iokit_finish_cl(&g_kio, &sub, seq, post)) { printf("FAIL: the last pass did not run\n"); g_bad++; }
}

static void
frame(const char *dir, const char *name, int w, int h, int half)
{
   const int before = g_bad, scaled = w != PH, k = scaled ? 12 : 8;
   const uint32_t stride = (w * 4 + 63) & ~63u, stride16 = (w * 8 + 63) & ~63u;
   struct mf_bo *bgra = make(stride * h, "picture"), *f16 = half ? make(stride16 * h, "picture16") : NULL, *panel = make(PSTRIDE * PH, "panel");
   struct mfws_surface out = surf(bgra, w, h, stride, 4);
   g_w = w; g_h = h;
   g_ref = calloc((size_t)w * h, 4);
   g_dst = out;
   if (half) {
      g_dst = surf(f16, w, h, stride16, 8);
      g_dst.fmt = MFWS_FMT_RGBA16F;
      mfws_onepass_pair(&g_dst, &out);
   }
   const uint32_t px = stride / 4;
   uint32_t *pic = bgra->map, *pan = panel->map;
   for (int i = 0; i < PSTRIDE / 4 * PH; i++) pan[i] = 0x5a5a5a5a;
   struct { int rect[4], cx, cy; } step[3] = { { { 0, 0, w, h }, 300, 200 }, { { P(298), P(198), P(298) + 60, P(198) + 60 }, 305, 206 },
                                               { { P(440), P(2), P(520), P(20) }, 305, 206 } };
   for (int n = 0; n < 3; n++) {
      memcpy(g_clip, step[n].rect, sizeof(g_clip));
      desktop(k, step[n].cx, step[n].cy);
      if (half && !n) { /* another surface takes a part of the unfinished picture, and it comes back into it */
         const struct mfws_surface big = g_dst;
         struct mfws_surface from = g_dst;
         uint32_t *whole = g_ref, part[256 * 128];
         struct rtex r = { (const uint8_t *)whole, w, h, w * 4, MFWS_FMT_BGRA8, 0, 0 };
         struct rdraw d = { .x0 = 0, .y0 = 0, .x1 = 256, .y1 = 128, .uv = { { 200, 100, 456, 228 } }, .col = { 1, 1, 1, 1 },
                            .op = MFWS_OP_IMG, .t = { &r } };
         from.fmt = MFWS_FMT_RGBA16F_RAW;
         g_dst = surf(small, 256, 128, 1024, 4);
         memset(part, 0, sizeof(part));
         g_ref = part; g_w = 256; g_h = 128;
         int keep[4]; memcpy(keep, g_clip, sizeof(keep));
         memcpy(g_clip, (int[4]){ 0, 0, 256, 128 }, sizeof(keep));
         both(&d, &from);
         g_dst = big; g_ref = whole; g_w = w; g_h = h; memcpy(g_clip, keep, sizeof(keep));
         r_small.base = (const uint8_t *)part;
         image(P(600), P(250), P(600) + 128, P(250) + 64, &r_small, &s_small, MFWS_IN_TEX, MFWS_BLEND_SOVER, .7f, .7f, .7f, .7f);
      }
      int rects[1][4]; memcpy(rects, step[n].rect, sizeof(rects));
      if (half && !mfws_onepass(&g_dst, out.handle, rects, 1)) { printf("FAIL: no copy in the same pass\n"); g_bad++; }
      mfws_flush();
      int wrong = 0;
      for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) wrong += differs(&pic[y * px + x], g_ref[y * w + x], half ? 4 : 2, "picture", x, y);
      /* the last pass */
      struct mf_surface src, dst;
      mf_surface_init_raster(&src, bgra, 0, w, h, stride, MF_FORMAT_BGRA8_UNORM);
      mf_surface_init_raster(&dst, panel, 0, PW, PH, PSTRIDE, MF_FORMAT_BGRA8_UNORM);
      const struct mf_rect r = { step[n].rect[0], step[n].rect[1], step[n].rect[2], step[n].rect[3] };
      const struct mf_rect on = mfv9_present_rect(&src, &dst, r);
      if (n == 2) for (int y = 0; y < PH; y++) for (int x = 0; x < PSTRIDE / 4; x++) /* outside of the damage nothing may be written */
         if (x < on.x0 || x >= on.x1 || y < on.y0 || y >= on.y1) pan[y * PSTRIDE / 4 + x] = 0x11223344;
      present(&src, &dst, n ? &r : NULL);
      int turned = 0;
      for (int y = 0; y < PH; y++) for (int x = 0; x < PSTRIDE / 4; x++) {
         const uint32_t *got = &pan[y * PSTRIDE / 4 + x];
         if (x >= PW) turned += differs(got, n == 2 ? 0x11223344 : 0x5a5a5a5a, 0, "beside the panel", x, y);
         else if (n == 2 && (x < on.x0 || x >= on.x1 || y < on.y0 || y >= on.y1)) turned += differs(got, 0x11223344, 0, "outside of the damage", x, y);
         else turned += differs(got, scaled ? average(pic, w, h, px, y, PW - 1 - x) : pic[(PW - 1 - x) * px + y], scaled ? 1 : 0, "panel", x, y);
      }
      printf("%s, %s: picture %d wrong, panel %d wrong\n", name, n == 0 ? "whole" : n == 1 ? "arrow moved" : "menu bar", wrong, turned);
      char file[64];
      snprintf(file, sizeof(file), "%s-%d-picture", name, n);
      if (n < 2) ppm(dir, file, pic, w, h, px);
      snprintf(file, sizeof(file), "%s-%d-panel", name, n);
      if (n < 2) ppm(dir, file, pan, PW, PH, PSTRIDE / 4);
   }
   if (!half) { /* small changes at every kind of edge: what a pass leaves out stays wrong until the end */
      struct mf_surface src, dst;
      mf_surface_init_raster(&src, bgra, 0, w, h, stride, MF_FORMAT_BGRA8_UNORM);
      mf_surface_init_raster(&dst, panel, 0, PW, PH, PSTRIDE, MF_FORMAT_BGRA8_UNORM);
      present(&src, &dst, NULL);
      srand(3);
      for (int n = 0; n < 40; n++) {
         const int rw = 1 + rand() % 5, rh = 1 + rand() % 5, x0 = n == 0 ? 0 : n == 1 ? w - rw : rand() % (w - rw), y0 = n == 0 ? 0 : n == 1 ? h - rh : rand() % (h - rh);
         const uint32_t colour = 0xff000000u | (uint32_t)rand();
         for (int y = y0; y < y0 + rh; y++) for (int x = x0; x < x0 + rw; x++) pic[y * px + x] = colour;
         present(&src, &dst, &(struct mf_rect){ x0, y0, x0 + rw, y0 + rh });
      }
      int stale = 0;
      for (int y = 0; y < PH; y++) for (int x = 0; x < PW; x++)
         stale += differs(&pan[y * PSTRIDE / 4 + x], scaled ? average(pic, w, h, px, y, PW - 1 - x) : pic[(PW - 1 - x) * px + y], scaled ? 1 : 0, "small change", x, y);
      printf("%s, 40 small changes: panel %d wrong\n", name, stale);
   }
   if (half) { /* a frame that ends without its copy: the 8-bit picture has to stay as it was */
      uint32_t *old = malloc(stride * h);
      memcpy(old, pic, stride * h);
      memcpy(g_clip, (int[4]){ 100, 100, 400, 300 }, sizeof(g_clip));
      image(100, 100, 400, 300, NULL, NULL, 0, MFWS_BLEND_SOVER, .5f, .1f, .1f, .5f);
      mfws_flush();
      int changed = 0;
      for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) changed += differs(&pic[y * px + x], old[y * px + x], 0, "not copied", x, y);
      printf("%s, no copy: picture %d changed\n", name, changed);
      free(old);
      mfws_onepass_forget(out.handle);
   }
   free(g_ref);
   mf_bo_destroy(&g_dev, panel); mf_bo_destroy(&g_dev, bgra); if (f16) mf_bo_destroy(&g_dev, f16);
   if (g_bad == before) printf("%s: PASS\n", name);
}

/* A part of the unfinished picture is copied to another surface, as for the glass of a Dock. The picture's job goes on, and a small
 * job draws its part once more into memory for such copies (tilesnap). Memory holds the last one there, with an icon; the
 * new one has been drawn on in part only. What the copy reads has to come from the picture everywhere. */
extern int mfws_force_merge;
static void
part_copied(void)
{
   enum { w = 1344, h = 752, n = 128, x0 = 160, y0 = 96 };
   struct mf_bo *pic = make(w * 8 * h, "picture16"), *to = make(n * 4 * n, "part");
   const int before = g_bad;
   for (int merge = 0; merge < 2; merge++) {
      mfws_force_merge = merge;
      struct mfws_surface big = surf(pic, w, h, w * 8, 8), from, part = surf(to, n, n, n * 4, 4);
      big.fmt = MFWS_FMT_RGBA16F; from = big; from.fmt = MFWS_FMT_RGBA16F_RAW;
      uint32_t *whole = g_ref = calloc(w * h, 4), *copy = calloc(n * n, 4);
      const struct rtex r = { (const uint8_t *)whole, w, h, w * 4, MFWS_FMT_BGRA8, 0, 0 };
      const struct rdraw d = { .x1 = n, .y1 = n, .uv = { { x0, y0, x0 + n, y0 + n } }, .col = { 1, 1, 1, 1 }, .op = MFWS_OP_IMG, .t = { &r } };
      memset(pic->map, 0, w * 8 * h);
      for (int step = 0; step < 2; step++) {
         g_dst = big; g_w = w; g_h = h; memcpy(g_clip, (int[4]){ 0, 0, w, h }, sizeof(g_clip));
         image(0, 0, w, h, NULL, NULL, 0, MFWS_BLEND_NONE, .2f, .5f, .3f, 1);
         if (!step) image(x0, y0, x0 + n, y0 + n, NULL, NULL, 0, MFWS_BLEND_NONE, 1, .1f, .1f, 1); /* an icon */
         else {
            mfws_flush(); /* the background is in memory, and the next job draws in one corner */
            image(x0, y0, x0 + 40, y0 + 40, NULL, NULL, 0, MFWS_BLEND_NONE, .2f, .4f, .8f, 1);
         }
         g_dst = part; g_ref = copy; g_w = g_h = n; memcpy(g_clip, (int[4]){ 0, 0, n, n }, sizeof(g_clip));
         both(&d, &from);
         g_dst = big; g_ref = whole; g_w = w; g_h = h; memcpy(g_clip, (int[4]){ 0, 0, w, h }, sizeof(g_clip));
         image(x0 + 60, y0 + 60, x0 + 90, y0 + 90, NULL, NULL, 0, MFWS_BLEND_NONE, 0, 0, 0, 1); /* the picture goes on */
         mfws_flush();
         int wrong = 0;
         for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) wrong += differs(&((uint32_t *)to->map)[y * n + x], copy[y * n + x], 2, "copy", x, y);
         printf("a part copied, %s, %s: %d of %d wrong\n", merge ? "the picture's job stays open" : "after the picture's job", step ? "drawn on in part" : "with an icon", wrong, n * n);
      }
      free(whole); free(copy);
   }
   mfws_force_merge = -1;
   mf_bo_destroy(&g_dev, to); mf_bo_destroy(&g_dev, pic);
   if (g_bad == before) puts("a part copied: PASS");
}

int
main(int argc, char **argv)
{
   const char *dir = argc > 1 ? argv[1] : NULL;
   if (!mf_iokit_open(&g_kio, stdout) || !mf_device_init(&g_dev, &mf_iokit_ops, &g_kio) || !mfv9_present_init(&g_present, &g_dev)) return 2;
   pictures();
   part_copied();
   frame(dir, "1334x750", 1334, 750, 0);
   frame(dir, "2000x1124", 2000, 1124, 0);
   frame(dir, "1334x750-half", 1334, 750, 1);
   frame(dir, "2000x1124-half", 2000, 1124, 1);
   for (int i = 0; i < 4; i++) if (g_present.pipe[i].ok)
      printf("last pass, %s: %u instructions\n", g_present.pipe[i].scaled ? "scaled" : "1:1", g_present.pipe[i].p.fs.qpu_count);
   mfv9_present_finish(&g_present);
   puts(mfws_stats());
   puts(g_bad ? "FAILED" : "PASSED: complete frames, turned");
   return g_bad != 0;
}
