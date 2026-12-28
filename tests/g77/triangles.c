/* triangles: are triangles lost when jobs overlap? The desktop loses a run of them now and then (icons of the Dock, cut along their diagonal).
 * Pictures of 1024 triangles through the compositor, several of them queued at once. Every triangle has its own colour, another one in every
 * picture, and every one is looked for: this counts what screenshots show only now and then.
 *   triangles SECONDS [MODE]      for each mode, or only that one. On the software GPU, or on the real one (device-triangles) */
#define main compositor_test_main
#include "test_mfws.c"
#undef main
#undef W
#undef H
#include <time.h>
#include <unistd.h>
void mfws_set_deep_ring(int on);
enum { W = 1024, H = 512, CELL = 32, QUADS = W / CELL * (H / CELL), TRIANGLES = QUADS * 2, MOST = 12, TOLD = 10 };
/* each: quads in a draw; layers: that many are drawn first and covered; picture: textured and blended, like an icon */
static const struct mode { const char *name; int open, each, layers, picture; } modes[] = {
   { "one at a time", 1, 4, 0, 1 },
   { "2 queued", 2, 4, 0, 1 },
   { "4 queued", 4, 4, 0, 1 },
   { "12 queued", 12, 4, 0, 1 },
   { "12 queued, plain", 12, 4, 0, 0 },
   { "4 queued, covered layers", 4, 8, 3, 1 },
   { "12 queued, covered layers", 12, 8, 3, 1 },
   { "12 queued, one big draw", 12, QUADS, 0, 1 },
};
static struct mf_iokit g_kio;
static struct mf_bo *g_to[MOST], *g_white;

static uint32_t colour(uint32_t picture, int t) { return 0xff000000u | (picture % 251 + 1) << 16 | (uint32_t)(t + 1); }
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

static bool layer(const struct mfws_surface *dst, const struct mode *m, uint32_t picture, bool last)
{
   static struct mfws_vertex v[QUADS * 6];
   for (int t = 0; t < TRIANGLES; t++) {
      const int x = t / 2 % (W / CELL) * CELL, y = t / 2 / (W / CELL) * CELL;
      const uint32_t c = last ? colour(picture, t) : 0xff00ffff;
      for (int i = 0; i < 3; i++) { /* the lower right one first, as in an icon */
         const int cx = t & 1 ? i == 1 : i != 0, cy = t & 1 ? i == 2 : i != 1;
         v[t * 3 + i] = (struct mfws_vertex){ x + cx * CELL, y + cy * CELL, cx, cy, 0, 0, (c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, 1 };
      }
   }
   for (int q = 0; q < QUADS; q += m->each) {
      struct mfws_draw d;
      memset(&d, 0, sizeof(d));
      d.dst = *dst; d.op = MFWS_OP_COLOR; d.blend = MFWS_BLEND_NONE;
      if (m->picture) {
         d.op = MFWS_OP_IMG; d.in[0] = MFWS_IN_TEX; d.blend = MFWS_BLEND_SOVER;
         d.tex[0] = surf(g_white, 64, 64, 256, 4); d.tex[0].fmt = MFWS_FMT_BGRA8; d.tex[0].normalized = d.tex[0].linear = 1;
      }
      d.clip_x1 = W; d.clip_y1 = H; d.verts = v + q * 6; d.count = m->each * 6;
      if (!mfws_draw(g_kio.conn, &d)) return printf("a draw went to the CPU\n"), false;
   }
   return true;
}

/* the triangles whose colour is not there, near the right angle of each */
static unsigned check(const struct mode *m, const uint32_t *px, uint32_t picture, unsigned *told)
{
   unsigned lost = 0;
   int from = -1;
   uint32_t was = 0;
   for (int t = 0; t <= TRIANGLES; t++) {
      bool gone = false;
      if (t < TRIANGLES) {
         const int i = t & 1 ? 4 : CELL - 5;
         const uint32_t p = px[(t / 2 / (W / CELL) * CELL + i) * W + t / 2 % (W / CELL) * CELL + i];
         gone = p != colour(picture, t); lost += gone;
         if (gone && from < 0) from = t, was = p;
      }
      if (!gone && from >= 0) {
         if ((*told)++ < TOLD) printf("  %s, picture %u: triangles %d to %d, the first has %08x for %08x\n", m->name, picture, from, t - 1, was, colour(picture, from));
         from = -1;
      }
   }
   return lost;
}

int main(int argc, char **argv)
{
   const double seconds = argc > 1 ? atof(argv[1]) : 10;
   unsigned long long all = 0;
   uint32_t picture = 0;
   setvbuf(stdout, NULL, _IOLBF, 0);
   if (!mf_iokit_open(&g_kio, stdout) || !mf_device_init(&g_dev, &mf_iokit_ops, &g_kio)) return printf("no GPU\n"), 2;
   for (int i = 0; i < MOST; i++) if (!(g_to[i] = mf_bo_create(&g_dev, W * H * 4, "picture"))) return 2;
   if (!(g_white = mf_bo_create(&g_dev, 64 * 64 * 4, "white"))) return 2;
   memset(g_white->map, 255, 64 * 64 * 4);
   mfws_set_deep_ring(1);
   for (unsigned k = 0; k < sizeof(modes) / sizeof(modes[0]); k++) {
      const struct mode *m = &modes[k];
      if (argc > 2 && atoi(argv[2]) != (int)k) continue;
      unsigned pictures = 0, faulty = 0, told = 0;
      unsigned long long lost = 0;
      const double start = now();
      while (now() - start < seconds) {
         const uint32_t first = picture;
         for (int s = 0; s < m->open; s++, picture++) {
            const struct mfws_surface dst = surf(g_to[s], W, H, W * 4, 4);
            for (int l = 0; l <= m->layers; l++) if (!layer(&dst, m, picture, l == m->layers)) return 2;
         }
         mfws_flush();
         for (int s = 0; s < m->open; s++) {
            const unsigned n = check(m, g_to[s]->map, first + s, &told);
            lost += n; faulty += n != 0; pictures++;
         }
      }
      printf("%s: %u pictures, %u faulty, %llu of %llu triangles lost, %.0f pictures a second\n", m->name, pictures, faulty, lost,
             (unsigned long long)pictures * TRIANGLES, pictures / (now() - start));
      all += lost;
   }
   puts(mfws_stats());
   printf("triangles: %s\n", all ? "FAILED" : "PASSED");
   return all != 0;
}
