/* Thumbnails drawn smaller, or larger, than they are: what the vectorized resampling
 * writes is, pixel for pixel, what the plain one below does (the levels, the
 * mix of two of them, the edges and the rounded corners). What is drawn at
 * two sizes in turn is made once for each.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later */

/* the functions looked at are the file's own */
#include "../src/texture.c"

#include <stdio.h>

static void ref_bilinear(const uint32_t *px, int w, int h, float u, float v, float out[4])
{
  u -= 0.5f;
  v -= 0.5f;
  const int x0 = (int)floorf(u), y0 = (int)floorf(v);
  const float fx = u - (float)x0, fy = v - (float)y0;
  for (int k = 0; k < 4; k++) {
    out[k] = 0.0f;
  }
  for (int j = 0; j < 2; j++) {
    const int y = BK_MAX(0, BK_MIN(h - 1, y0 + j));
    for (int i = 0; i < 2; i++) {
      const int x = BK_MAX(0, BK_MIN(w - 1, x0 + i));
      const float wgt = (i ? fx : 1.0f - fx) * (j ? fy : 1.0f - fy);
      const uint32_t p = px[(size_t)y * w + x];
      out[0] += wgt * (float)(p >> 24);
      out[1] += wgt * (float)((p >> 16) & 255);
      out[2] += wgt * (float)((p >> 8) & 255);
      out[3] += wgt * (float)(p & 255);
    }
  }
}

static uint32_t ref_pack(const float c[4])
{
  uint32_t v[4];
  for (int k = 0; k < 4; k++) {
    const float f = c[k] + 0.5f;
    v[k] = f <= 0.0f ? 0u : f >= 255.0f ? 255u : (uint32_t)f;
  }
  for (int k = 1; k < 4; k++) {
    v[k] = v[k] > v[0] ? v[0] : v[k];
  }
  return v[0] << 24 | v[1] << 16 | v[2] << 8 | v[3];
}

/* texture_sampled, one pixel at a time and nothing left out */
static void reference(AwraTexture *t, float bx, float by, float bw, float bh, const float src[4], float radius,
                      bool mips, uint32_t *out)
{
  const int X0 = (int)floorf(bx), Y0 = (int)floorf(by);
  const int dw = (int)ceilf(bx + bw) - X0, dh = (int)ceilf(by + bh) - Y0;
  const float sx = src[2] / bw, sy = src[3] / bh;
  const float lambda = log2f(fmaxf(sx, sy));
  const int d1 = mips ? BK_MAX(0, BK_MIN(t->nmips, (int)floorf(lambda))) : 0;
  const int d2 = mips ? BK_MIN(t->nmips, d1 + 1) : 0;
  const float mix = d2 > d1 ? fminf(1.0f, fmaxf(0.0f, lambda - floorf(lambda))) : 0.0f;
  int w1, h1, w2, h2;
  const uint32_t *l1 = level(t, d1, &w1, &h1), *l2 = level(t, d2, &w2, &h2);
  for (int y = 0; y < dh; y++) {
    const float py = (float)(Y0 + y) + 0.5f;
    const float v = (src[1] + (py - by) * sy) / t->h;
    for (int x = 0; x < dw; x++) {
      const float px = (float)(X0 + x) + 0.5f;
      const float cov = gsk_coverage(px, py, bx, by, bx + bw, by + bh, radius);
      const float u = (src[0] + (px - bx) * sx) / t->w;
      float a[4], b[4];
      ref_bilinear(l1, w1, h1, u * w1, v * h1, a);
      if (mix > 0.0f) {
        ref_bilinear(l2, w2, h2, u * w2, v * h2, b);
        for (int k = 0; k < 4; k++) {
          a[k] += (b[k] - a[k]) * mix;
        }
      }
      for (int k = 0; k < 4; k++) {
        a[k] *= cov;
      }
      out[(size_t)y * dw + x] = cov <= 0.0f ? 0 : ref_pack(a);
    }
  }
}

int main(void)
{
  awra_init("org.awra.TestTextureReduced");
  enum { W = 257, H = 190 };
  static uint32_t px[W * H];
  uint32_t seed = 1;
  for (int i = 0; i < W * H; i++) {
    seed = seed * 1664525u + 1013904223u;
    const uint32_t a = i % 3 ? 255 : seed >> 24;
    const uint32_t r = ((seed >> 16) & 255) * a / 255, g = ((seed >> 8) & 255) * a / 255, b = (seed & 255) * a / 255;
    px[i] = a << 24 | r << 16 | g << 8 | b;
  }
  static uint32_t want[W * H * 4];
  int failures = 0, cases = 0;
  for (int size = 9; size <= 420; size += 13) {
    for (int k = 0; k < 6; k++) {
      AwraTexture *t = awra_texture_new_argb(px, W, H);
      const float bx = 3.0f + (k % 3) * 0.37f, by = 5.0f + (k % 2) * 0.5f;
      const float bw = (float)size + (k % 2) * 0.25f, bh = bw * H / W;
      const float src[4] = {(k == 4) * 20.0f, (k == 4) * 10.0f, W - (k == 4) * 40.0f, H - (k == 4) * 20.0f};
      const float radius = k < 2 ? 0.0f : k * 3.0f;
      const bool mips = src[2] > 2.0f * bw;
      int X, Y;
      const AwraKept *kept = texture_sampled(t, bx, by, bw, bh, src, radius, mips, false, &X, &Y);
      if (!kept) {
        fprintf(stderr, "FAIL size %d case %d: not sampled\n", size, k);
        failures++;
        awra_texture_unref(t);
        continue;
      }
      reference(t, bx, by, bw, bh, src, radius, mips, want);
      int off = 0;
      for (int i = 0; i < kept->w * kept->h; i++) {
        off += kept->px[i] != want[i];
      }
      if (off) {
        fprintf(stderr, "FAIL size %d case %d: %d pixels of %d differ\n", size, k, off, kept->w * kept->h);
        failures++;
      }
      cases++;
      awra_texture_unref(t);
    }
  }
  {
    AwraTexture *t = awra_texture_new_argb(px, W, H);
    const float src[4] = {0.0f, 0.0f, W, H};
    const uint32_t *first[2] = {NULL, NULL};
    int X, Y, made = 0;
    for (int frame = 0; frame < 6; frame++) {
      for (int k = 0; k < 2; k++) {
        const AwraKept *kept = texture_sampled(t, 0, 0, 120.0f + 40 * k, 90.0f + 30 * k, src, 5, false, true, &X, &Y);
        /* the first time it may be moving: drawn directly */
        if ((kept != NULL) != (frame > 0)) {
          failures++;
        }
        if (kept && kept->px != first[k]) {
          first[k] = kept->px;
          made++;
        }
      }
    }
    if (failures || made != 2) {
      fprintf(stderr, "FAIL two sizes in turn: made %d times, %d failures\n", made, failures);
      failures++;
    }
    awra_texture_unref(t);
  }
  printf("texture reduced: %s (%d cases)\n", failures ? "FAILED" : "ok", cases);
  return failures ? 1 : 0;
}
