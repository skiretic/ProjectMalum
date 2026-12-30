/* SPDX-License-Identifier: MIT */
/* triangles: are triangles lost when jobs overlap? The desktop loses a run of them now and then (icons of the Dock, cut along their diagonal).
 * Pictures of 1024 to 4096 triangles through the compositor, several of them queued at once. Every triangle has its own colour, another one in
 * every picture, and every one is looked for: this counts what screenshots show only now and then. Each mode after the first adds one thing that
 * WindowServer has.
 *   triangles SECONDS [MODE]      for each mode, or only that one. On the software GPU, or on the real one (device-triangles) */
#define main compositor_test_main
#include "test_mfws.c"
#undef main
#undef W
#undef H
#include "nir_builder.h"
#include <pthread.h>
#include <time.h>
#include <unistd.h>
void mfws_set_deep_ring(int on);
void mfws_submit_pending(void);
enum { BIG_W = 1344, BIG_H = 768, MOST = 12, TOLD = 10, MOST_QUADS = 2048, PEEK = 64 };
enum { CHURN = 1, SYNCS = 2, KERNELS = 4, PAUSES = 8, COPIES = 16, SIZES = 32, HALF = 64 };
/* w, h: the picture; cell: a quad of two triangles; open: pictures queued before any is looked at; each: quads in a draw; layers: drawn first, covered */
static const struct mode { const char *name; int w, h, cell, open, each, layers, with; } modes[] = {
   { "12 queued", 1024, 512, 32, 12, 4, 0, 0 },
   { "many vertices", 256, 128, 4, 12, 16, 0, 0 },
   { "buffers come and go", 256, 128, 4, 12, 16, 0, CHURN },
   { "caches cleaned", 256, 128, 4, 12, 16, 0, SYNCS },
   { "kernels between", 256, 128, 4, 12, 16, 0, KERNELS },
   { "pauses", 256, 128, 4, 12, 16, 0, PAUSES },
   { "draws of every size", 256, 128, 4, 12, 16, 1, SIZES },
   { "half-float picture", BIG_W, BIG_H, 32, 3, 4, 0, HALF },
   { "half-float picture, copies out of it", BIG_W, BIG_H, 32, 3, 4, 0, HALF | COPIES },
   { "all of it, small", 256, 128, 4, 12, 16, 1, CHURN | SYNCS | KERNELS | PAUSES | SIZES },
   { "all of it, half-float", BIG_W, BIG_H, 32, 3, 4, 0, HALF | COPIES | CHURN | SYNCS | KERNELS | PAUSES | SIZES },
};
static struct mf_iokit g_kio;
static struct mf_device g_churn_dev, g_copy_dev;
static struct mf_bo *g_to[MOST], *g_small[MOST][3], *g_white, *g_from;
static _Atomic int g_with, g_stop;
static _Atomic unsigned g_churned, g_cleanings;
static uint32_t g_random = 1;
static uint32_t rnd(uint32_t n) { g_random = g_random * 1664525u + 1013904223u; return (g_random >> 12) % n; }

static uint32_t colour(uint32_t picture, int t) { return 0xff000000u | (picture % 251 + 1) << 16 | (uint32_t)(t + 1); }
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

/* another thread of the same process: buffers that come and go change its address space, and cleaning goes through the kernel */
static void *beside(void *unused)
{
   uint32_t seed = 7;
   struct mf_bo *have[8] = { 0 };
   for (unsigned n = 0; !g_stop; n++) {
      const int with = g_with;
      if (!(with & (CHURN | SYNCS))) { usleep(2000); continue; }
      seed = seed * 1664525u + 1013904223u;
      if (with & CHURN) {
         struct mf_bo **b = &have[n % 8];
         if (*b) mf_bo_destroy(&g_churn_dev, *b);
         *b = mf_bo_create_ex(&g_churn_dev, 4096u << (seed >> 20) % 11, "comes and goes", seed >> 30 & 1);
         if (*b && (*b)->map) memset((*b)->map, 0xa5, 4096);
         g_churned++;
      }
      if (with & SYNCS) mf_iokit_cache_sync(&g_kio, g_white), g_cleanings++;
      usleep(seed >> 25);
   }
   for (int i = 0; i < 8; i++) if (have[i]) mf_bo_destroy(&g_churn_dev, have[i]);
   return NULL;
}

static struct mfws_surface target(const struct mode *m, int s)
{
   const int bpp = m->with & HALF ? 8 : 4;
   struct mfws_surface d = surf(g_to[s], m->w, m->h, m->w * bpp, bpp);
   if (m->with & HALF) d.fmt = MFWS_FMT_RGBA16F;
   return d;
}
/* one quad's cell, both triangles, copied out of the unfinished picture */
static bool peek(const struct mode *m, int s, int n, int quad)
{
   const int columns = m->w / m->cell, x = quad % columns * m->cell, y = quad / columns * m->cell;
   struct mfws_vertex v[4];
   struct mfws_draw d;
   memset(&d, 0, sizeof(d));
   for (int i = 0; i < 4; i++) {
      const int cx = i & 1, cy = i >> 1;
      v[i] = (struct mfws_vertex){ cx * m->cell, cy * m->cell, (float)(x + cx * m->cell) / m->w, (float)(y + cy * m->cell) / m->h, 0, 0, 1, 1, 1, 1 };
   }
   d.dst = surf(g_small[s][n], PEEK, PEEK, PEEK * 4, 4); d.op = MFWS_OP_IMG; d.in[0] = MFWS_IN_TEX; d.blend = MFWS_BLEND_NONE;
   d.tex[0] = target(m, s); d.tex[0].fmt = MFWS_FMT_RGBA16F_RAW; d.tex[0].normalized = 1;
   d.clip_x1 = d.clip_y1 = PEEK; d.verts = v; d.count = 4; d.strip = 1;
   return mfws_draw(g_kio.conn, &d);
}
/* a small kernel on the compute slot, next to the pictures: adds one to 4096 words */
static bool kernel(void)
{
   static struct mf_compute_pipeline p;
   if (!p.cs.bo) {
      nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, mf_nir_options(&g_copy_dev), "add one");
      b.shader->info.workgroup_size[0] = 64; b.shader->info.workgroup_size[1] = b.shader->info.workgroup_size[2] = 1;
      nir_def *at = nir_ishl_imm(&b, nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0), 2);
      nir_def *v = nir_load_ssbo(&b, 1, 32, nir_imm_int(&b, 0), at, .align_mul = 4);
      nir_store_ssbo(&b, nir_iadd_imm(&b, v, 1), nir_imm_int(&b, 0), at, .write_mask = 1, .align_mul = 4);
      if (!mf_compute_compile(&g_copy_dev, b.shader, 0, &p, stdout)) return printf("the kernel does not compile\n"), false;
   }
   struct mf_compute_dispatch d;
   memset(&d, 0, sizeof(d));
   d.pipeline = &p; d.wg_x = 64; d.wg_y = d.wg_z = 1; d.ssbo_bo[0] = g_from;
   /* Not waited for, so each has arguments of its own: 64 of them are more than one client may have queued. */
   static struct mf_bo *args[64];
   static unsigned turn;
   struct mf_bo **a = &args[turn++ % 64];
   if (!*a && !(*a = mf_bo_create(&g_copy_dev, mf_compute_uniform_bytes(&p), "arguments"))) return printf("no memory for arguments\n"), false;
   d.unif_bo = *a;
   g_from->no_post_sync = g_kio.csd_async = true;
   g_kio.last_kr = 0;
   if (mf_compute_run(&g_copy_dev, &d)) return true;
   printf("the kernel does not run: %#x, program %u, arguments %u\n", g_kio.last_kr, p.cs.bo ? p.cs.bo->handle : 0, (*a)->handle);
   return false;
}

static int g_peeks[MOST][3]; /* the quads they look at */
static bool layer(const struct mode *m, int s, uint32_t picture, bool last)
{
   static struct mfws_vertex v[MOST_QUADS * 6];
   const int columns = m->w / m->cell, quads = columns * (m->h / m->cell);
   for (int t = 0; t < quads * 2; t++) {
      const int x = t / 2 % columns * m->cell, y = t / 2 / columns * m->cell;
      const uint32_t c = last ? colour(picture, t) : 0xff00ffff;
      for (int i = 0; i < 3; i++) { /* the lower right one first, as in an icon */
         const int cx = t & 1 ? i == 1 : i != 0, cy = t & 1 ? i == 2 : i != 1;
         v[t * 3 + i] = (struct mfws_vertex){ x + cx * m->cell, y + cy * m->cell, cx, cy, 0, 0, (c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, 1 };
      }
   }
   int peeks = 0;
   for (int q = 0, n; q < quads; q += n) {
      struct mfws_draw d;
      memset(&d, 0, sizeof(d));
      n = m->with & SIZES ? 1 + (int)rnd(rnd(8) ? 12 : quads / 2) : m->each;
      if (n > quads - q) n = quads - q;
      d.dst = target(m, s); d.op = MFWS_OP_IMG; d.in[0] = MFWS_IN_TEX; d.blend = MFWS_BLEND_SOVER;
      d.tex[0] = surf(g_white, 64, 64, 256, 4); d.tex[0].fmt = MFWS_FMT_BGRA8; d.tex[0].normalized = d.tex[0].linear = 1;
      d.clip_x1 = m->w; d.clip_y1 = m->h; d.verts = v + q * 6; d.count = n * 6;
      if (!mfws_draw(g_kio.conn, &d)) return printf("a draw went to the CPU\n"), false;
      while (m->with & COPIES && last && peeks < 3 && q + n >= quads * (peeks + 2) / 4) { /* a long draw may pass several of these places */
         g_peeks[s][peeks] = (int)rnd(q + n);
         if (!peek(m, s, peeks, g_peeks[s][peeks])) return printf("a copy went to the CPU\n"), false;
         peeks++;
      }
   }
   return true;
}

static uint32_t from_half(const __fp16 *p)
{
   uint32_t out = 0;
   for (int i = 0; i < 4; i++) out |= (uint32_t)lrintf(fminf(1, fmaxf(0, p[i])) * 255) << (i == 3 ? 24 : 16 - 8 * i);
   return out;
}
/* the triangles whose colour is not there, near the right angle of each */
static unsigned check(const struct mode *m, int s, uint32_t picture, unsigned *told)
{
   const int columns = m->w / m->cell, triangles = columns * (m->h / m->cell) * 2, corner[2] = { m->cell - 1 - m->cell / 8, m->cell / 8 };
   unsigned lost = 0;
   int from = -1;
   uint32_t was = 0;
   for (int t = 0; t <= triangles; t++) {
      bool gone = false;
      if (t < triangles) {
         const size_t at = (size_t)(t / 2 / columns * m->cell + corner[t & 1]) * m->w + t / 2 % columns * m->cell + corner[t & 1];
         const uint32_t p = m->with & HALF ? from_half((const __fp16 *)g_to[s]->map + 4 * at) : ((const uint32_t *)g_to[s]->map)[at];
         gone = p != colour(picture, t); lost += gone;
         if (gone && from < 0) from = t, was = p;
      }
      if (!gone && from >= 0) {
         if ((*told)++ < TOLD) printf("  %s, picture %u: triangles %d to %d, the first has %08x for %08x\n", m->name, picture, from, t - 1, was, colour(picture, from));
         from = -1;
      }
   }
   for (int n = 0; n < 3 && m->with & COPIES; n++) for (int k = 0; k < 2; k++) {
      const uint32_t p = ((const uint32_t *)g_small[s][n]->map)[corner[k] * PEEK + corner[k]], want = colour(picture, g_peeks[s][n] * 2 + k);
      if (p == want) continue;
      lost++;
      if ((*told)++ < TOLD) printf("  %s, picture %u, copy %d: triangle %d has %08x for %08x\n", m->name, picture, n, g_peeks[s][n] * 2 + k, p, want);
   }
   return lost;
}

int main(int argc, char **argv)
{
   const double seconds = argc > 1 ? atof(argv[1]) : 5;
   unsigned long long all = 0;
   uint32_t picture = 0;
   setvbuf(stdout, NULL, _IOLBF, 0);
   if (!mf_iokit_open(&g_kio, stdout) || !mf_device_init(&g_dev, &mf_iokit_ops, &g_kio) || !mf_device_init(&g_churn_dev, &mf_iokit_ops, &g_kio) ||
       !mf_device_init(&g_copy_dev, &mf_iokit_ops, &g_kio)) return printf("no GPU\n"), 2;
   for (int i = 0; i < MOST; i++) {
      if (!(g_to[i] = mf_bo_create(&g_dev, i < 3 ? BIG_W * BIG_H * 8 : 1024 * 512 * 4, "picture"))) return 2;
      for (int n = 0; n < 3; n++) if (!(g_small[i][n] = mf_bo_create(&g_dev, PEEK * PEEK * 4, "copy"))) return 2;
   }
   if (!(g_white = mf_bo_create(&g_dev, 64 * 64 * 4, "white")) || !(g_from = mf_bo_create(&g_dev, 128 * 1024, "from"))) return 2;
   memset(g_white->map, 255, 64 * 64 * 4);
   mfws_set_deep_ring(1);
   pthread_t thread;
   if (pthread_create(&thread, NULL, beside, NULL)) return 2;
   for (unsigned k = 0; k < sizeof(modes) / sizeof(modes[0]); k++) {
      const struct mode *m = &modes[k];
      if (argc > 2 && atoi(argv[2]) != (int)k) continue;
      unsigned pictures = 0, faulty = 0, told = 0;
      unsigned long long lost = 0;
      const unsigned long long triangles = 2ull * (m->w / m->cell) * (m->h / m->cell);
      g_churned = g_cleanings = 0; g_with = m->with;
      const double start = now();
      while (now() - start < seconds) {
         const uint32_t first = picture;
         for (int s = 0; s < m->open; s++, picture++) {
            for (int l = 0; l <= m->layers; l++) if (!layer(m, s, picture, l == m->layers)) return 2;
            if (m->with & KERNELS && !kernel()) return printf("no kernel, picture %u of '%s'\n", picture, m->name), 2;
            if (m->with & PAUSES && !rnd(4)) mfws_submit_pending(), usleep(rnd(3) ? rnd(300) : rnd(20000));
         }
         mfws_flush();
         for (int s = 0; s < m->open; s++) {
            const unsigned n = check(m, s, first + s, &told);
            lost += n; faulty += n != 0; pictures++;
         }
      }
      g_with = 0;
      printf("%s: %u pictures, %u faulty, %llu of %llu triangles lost, %.0f pictures a second; %u buffers, %u cleanings\n", m->name, pictures, faulty, lost,
             pictures * triangles, pictures / (now() - start), g_churned, g_cleanings);
      all += lost;
   }
   g_stop = 1; pthread_join(thread, NULL);
   puts(mfws_stats());
   printf("triangles: %s\n", all ? "FAILED" : "PASSED");
   return all != 0;
}
