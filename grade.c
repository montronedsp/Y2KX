/* Shared visual grade: accumulation buffer, line drawing, phrase dissolve,
 * screen-space bloom, ambient background/vignette/grain compose.
 * Extracted from the helix offscreen port so every hack backend looks alike. */

#include "grade.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ PRNG */

uint32_t
xs32 (uint64_t *s)
{
  uint64_t x = *s;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *s = x;
  return (uint32_t) ((x * 0x2545F4914F6CDD1DULL) >> 33) & 0x7fffffff;
}

double
frand_u (uint64_t *s, double x)
{
  return x * ((double) xs32 (s) / (double) 0x7fffffff);
}

/* ------------------------------------------------------- hsv (utils/hsv.c) */

void
hsv_to_rgb (int h, double s, double v,
            unsigned short *r, unsigned short *g, unsigned short *b)
{
  double H, S, V, R, G, B;
  double p1, p2, p3, f;
  int i;

  if (s < 0) s = 0;
  if (v < 0) v = 0;
  if (s > 1) s = 1;
  if (v > 1) v = 1;

  S = s; V = v;
  H = (h % 360) / 60.0;
  i = H;
  f = H - i;
  p1 = V * (1 - S);
  p2 = V * (1 - (S * f));
  p3 = V * (1 - (S * (1 - f)));
  if      (i == 0) { R = V;  G = p3; B = p1; }
  else if (i == 1) { R = p2; G = V;  B = p1; }
  else if (i == 2) { R = p1; G = V;  B = p3; }
  else if (i == 3) { R = p1; G = p2; B = V;  }
  else if (i == 4) { R = p3; G = p1; B = V;  }
  else             { R = V;  G = p1; B = p2; }
  *r = R * 65535;
  *g = G * 65535;
  *b = B * 65535;
}

/* -------------------------------------------------------- line rasterizer */

void
plot (GradeState *g, int x, int y, const uint8_t col[3])
{
  unsigned char *p;
  if (x < 0 || y < 0 || x >= g->aw || y >= g->ah) return;
  p = g->acc + ((size_t) y * g->aw + x) * 3;
  /* additive: crossings and overlaps glow brighter (neon look) */
  {
    int r = p[0] + col[0], gg = p[1] + col[1], b = p[2] + col[2];
    p[0] = (unsigned char) (r > 255 ? 255 : r);
    p[1] = (unsigned char) (gg > 255 ? 255 : gg);
    p[2] = (unsigned char) (b > 255 ? 255 : b);
  }
  g->age[(size_t) y * g->aw + x] = 0;
}

void
draw_line (GradeState *g, int x0, int y0, int x1, int y1,
           int th, const uint8_t col[3])
{
  int dx = abs (x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -abs (y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  int len = dx - dy;
  int k;

  if (th < 1) th = 1;

  for (;;)
    {
      if (th == 1)
        {
          plot (g, x0, y0, col);
        }
      else
        {
          for (k = 0; k < th; k++)
            {
              double off = k - (th - 1) / 2.0;
              int ox = 0, oy = 0;
              if (len > 0)
                {
                  ox = (int) lround (off * (-(double) dy) / len);
                  oy = (int) lround (off * ( (double) dx) / len);
                }
              plot (g, x0 + ox, y0 + oy, col);
            }
        }
      if (x0 == x1 && y0 == y1) break;
      {
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
      }
    }
}

/* Color of newly drawn segments: phrase-progress hue drift + music gain. */
void
line_color (GradeState *g, uint8_t col[3], const SyncFrame *sf,
            double base_hue, double sat, double val,
            double progress, double t)
{
  double s = 0.68;
  double hue;
  unsigned short r, gg, b;
  int h;

  (void) g;
  if (sf)
    s = 0.68 + 0.32 * sf->energy + 0.45 * sf->onset;
  if (s < 0.40) s = 0.40;
  if (s > 1.00) s = 1.00;

  /* hue sweeps ~50 deg across the phrase, plus a slow drift */
  hue = base_hue + 50.0 * progress + 6.0 * sin (t * 0.6);
  h = ((int) hue % 360 + 360) % 360;

  hsv_to_rgb (h, sat, val, &r, &gg, &b);
  col[0] = (uint8_t) (r / 65535.0 * s * 255.0 + 0.5);
  col[1] = (uint8_t) (gg / 65535.0 * s * 255.0 + 0.5);
  col[2] = (uint8_t) (b / 65535.0 * s * 255.0 + 0.5);
}

/* ---------------------------------------------------------------- lifecycle */

int
grade_init (GradeState *g, int out_w, int out_h, int ss, int fps,
            uint32_t seed)
{
  memset (g, 0, sizeof (*g));
  if (ss < 1) ss = 1;
  if (fps < 1) fps = 30;

  g->out_w = out_w;
  g->out_h = out_h;
  g->ss = ss;
  g->fps = fps;
  g->age_gate = (int) (DISSOLVE_SEC * fps + 0.5);
  g->aw = out_w * ss;
  g->ah = out_h * ss;
  g->acc = (unsigned char *) calloc ((size_t) g->aw * g->ah, 3);
  g->age = (uint16_t *) malloc ((size_t) g->aw * g->ah * sizeof (uint16_t));
  if (!g->acc || !g->age)
    {
      grade_destroy (g);
      return 0;
    }
  memset (g->age, 0xFF, (size_t) g->aw * g->ah * sizeof (uint16_t));

  /* elliptical framing: pattern fills PAD of the frame in both axes */
  {
    double base = (g->aw < g->ah ? g->aw : g->ah) / 2.0;
    g->xscale = (g->aw / 2.0 * PAD) / base;
    g->yscale = (g->ah / 2.0 * PAD) / base;
  }

  /* bloom scratch at BLOOM_DIV downscale of the output */
  g->bw = out_w / BLOOM_DIV;
  g->bh = out_h / BLOOM_DIV;
  if (g->bw > 1 && g->bh > 1)
    {
      size_t bn = (size_t) g->bw * g->bh * 3;
      g->bloom_a = (float *) malloc (bn * sizeof (float));
      g->bloom_b = (float *) malloc (bn * sizeof (float));
      if (!g->bloom_a || !g->bloom_b)
        {
          grade_destroy (g);
          return 0;
        }
    }

  g->rng = seed ? (uint64_t) seed * 0x9E3779B97F4A7C15ULL + 1
                : 0x853C49E6748FEA9BULL;

  return 1;
}

void
grade_destroy (GradeState *g)
{
  if (!g) return;
  if (g->acc) free (g->acc);
  if (g->age) free (g->age);
  if (g->bloom_a) free (g->bloom_a);
  if (g->bloom_b) free (g->bloom_b);
  g->acc = 0;
  g->age = 0;
  g->bloom_a = g->bloom_b = 0;
}

void
grade_mark_old (GradeState *g)
{
  /* everything on screen right now is "old": mark it for the dissolve */
  memset (g->age, 0xFF, (size_t) g->aw * g->ah * sizeof (uint16_t));
}

void
grade_dissolve (GradeState *g, double dt, double t, double dissolve_until)
{
  double kf;
  int k, gate;
  size_t n, i;
  unsigned char *p;
  uint16_t *a;

  if (t >= dissolve_until) return;

  kf = exp (-dt / DISSOLVE_TAU) * 256.0;
  k = (int) kf;
  gate = g->age_gate;
  n = (size_t) g->aw * g->ah;
  p = g->acc;
  a = g->age;

  if (k < 1) k = 1;
  if (k > 256) k = 256;

  for (i = 0; i < n; i++, p += 3)
    {
      if (p[0] | p[1] | p[2])
        {
          if (a[i] < 0xFFFF) a[i]++;
          if (a[i] > (uint16_t) gate)
            {
              p[0] = (unsigned char) ((p[0] * k) >> 8);
              p[1] = (unsigned char) ((p[1] * k) >> 8);
              p[2] = (unsigned char) ((p[2] * k) >> 8);
            }
        }
    }
}

/* ------------------------------------------------------- screen-space bloom
 * Downsample the finished frame, blur, add back: lines get a soft halo. */

static void
add_bloom (GradeState *g, uint8_t *out, double strength)
{
  int W = g->out_w, H = g->out_h;
  int bw = g->bw, bh = g->bh;
  float *a = g->bloom_a, *b = g->bloom_b;
  int x, y, c, pass;

  if (!a || !b || bw < 2 || bh < 2) return;

  /* downsample (BLOOM_DIV x BLOOM_DIV box) with a soft threshold */
  for (y = 0; y < bh; y++)
    for (x = 0; x < bw; x++)
      {
        int x0 = x * BLOOM_DIV, x1 = x0 + BLOOM_DIV;
        int y0 = y * BLOOM_DIV, y1 = y0 + BLOOM_DIV;
        double s[3] = { 0, 0, 0 };
        int n, yy, xx;
        if (x1 > W) x1 = W;
        if (y1 > H) y1 = H;
        n = (x1 - x0) * (y1 - y0);
        if (n <= 0) continue;
        for (yy = y0; yy < y1; yy++)
          for (xx = x0; xx < x1; xx++)
            {
              const uint8_t *p = out + ((size_t) yy * W + xx) * 3;
              s[0] += p[0]; s[1] += p[1]; s[2] += p[2];
            }
        for (c = 0; c < 3; c++)
          {
            double v = s[c] / n - BLOOM_THRESH;
            a[(y * bw + x) * 3 + c] = v > 0 ? (float) v : 0.0f;
          }
      }

  /* two box-blur iterations (radius 3), horizontal then vertical */
  for (pass = 0; pass < 2; pass++)
    {
      for (y = 0; y < bh; y++)
        for (x = 0; x < bw; x++)
          for (c = 0; c < 3; c++)
            {
              float sum = 0; int n = 0, k;
              for (k = -3; k <= 3; k++)
                {
                  int xx = x + k;
                  if (xx < 0 || xx >= bw) continue;
                  sum += a[(y * bw + xx) * 3 + c];
                  n++;
                }
              b[(y * bw + x) * 3 + c] = sum / n;
            }
      for (y = 0; y < bh; y++)
        for (x = 0; x < bw; x++)
          for (c = 0; c < 3; c++)
            {
              float sum = 0; int n = 0, k;
              for (k = -3; k <= 3; k++)
                {
                  int yy = y + k;
                  if (yy < 0 || yy >= bh) continue;
                  sum += b[(yy * bw + x) * 3 + c];
                  n++;
                }
              a[(y * bw + x) * 3 + c] = sum / n;
            }
    }

  /* bilinear upsample and add */
  for (y = 0; y < H; y++)
    {
      double fy = ((y + 0.5) * bh / (double) H) - 0.5;
      int y0 = (int) fy; double wy = fy - y0;
      uint8_t *row = out + (size_t) y * W * 3;
      if (y0 < 0) { y0 = 0; wy = 0; }
      if (y0 > bh - 2) { y0 = bh - 2; wy = 1; }
      for (x = 0; x < W; x++)
        {
          double fx = ((x + 0.5) * bw / (double) W) - 0.5;
          int x0 = (int) fx; double wx = fx - x0;
          double bl[3];
          int c2;
          if (x0 < 0) { x0 = 0; wx = 0; }
          if (x0 > bw - 2) { x0 = bw - 2; wx = 1; }
          for (c2 = 0; c2 < 3; c2++)
            {
              float v00 = a[((y0) * bw + (x0)) * 3 + c2];
              float v10 = a[((y0) * bw + (x0 + 1)) * 3 + c2];
              float v01 = a[((y0 + 1) * bw + (x0)) * 3 + c2];
              float v11 = a[((y0 + 1) * bw + (x0 + 1)) * 3 + c2];
              bl[c2] = v00 * (1 - wx) * (1 - wy) + v10 * wx * (1 - wy)
                     + v01 * (1 - wx) * wy       + v11 * wx * wy;
            }
          for (c2 = 0; c2 < 3; c2++)
            {
              double v = row[x * 3 + c2] + strength * bl[c2];
              row[x * 3 + c2] = (uint8_t) (v > 255.0 ? 255.0 : v);
            }
        }
    }
}

static inline uint32_t
hash32 (uint32_t x)
{
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return x;
}

/* ---------------------------------------------------------------- compose */

void
grade_compose (GradeState *g, const SyncFrame *sf, double t, uint8_t *out)
{
  int y;
  const int W = g->out_w, H = g->out_h;
  const int AW = g->aw, AH = g->ah;
  const double SS = (double) g->ss;
  double z, th, c, s;
  double cx = W / 2.0, cy = H / 2.0;
  double acx = AW / 2.0, acy = AH / 2.0;
  double gr, gg, gb, flash;
  float onset = sf ? sf->onset : 0.0f;
  float beat  = sf ? sf->beat  : 0.0f;
  float bass  = sf ? sf->bass  : 0.0f;
  float mid   = sf ? sf->mid   : 0.0f;
  int frame_i;

  z = 1.0 + 0.030 * beat + 0.012 * onset + 0.008 * sin (t * 0.7);
  th = 0.020 * sin (t * 0.30) + 0.012 * sin (t * 0.80) + 0.010 * onset;

  gr = 1.0 + 0.22 * bass;
  gg = 1.0 + 0.10 * mid;
  gb = 1.0 + 0.22 * (sf ? sf->high : 0.0f);
  flash = 0.40 * onset + 0.30 * beat;

  c = cos (th);
  s = sin (th);
  frame_i = (int) (t * g->fps + 0.5);

#ifdef _OPENMP
#pragma omp parallel for schedule(static)
#endif
  for (y = 0; y < H; y++)
    {
      int x;
      double dy0 = (y + 0.5) - cy;
      uint8_t *row = out + (size_t) y * W * 3;

      for (x = 0; x < W; x++)
        {
          double dx0 = (x + 0.5) - cx;
          double sx = acx + z * SS * ( c * dx0 + s * dy0);
          double sy = acy + z * SS * (-s * dx0 + c * dy0);
          double r = 0, gg2 = 0, b = 0;
          int ix, iy;
          double fx, fy;
          double dxn, dyn, d2, glow, vig;

          if (sx >= 0 && sy >= 0 && sx <= AW - 1 && sy <= AH - 1)
            {
              ix = (int) sx;
              iy = (int) sy;
              fx = sx - ix;
              fy = sy - iy;
              if (ix > AW - 2) { ix = AW - 2; fx = sx - ix; }
              if (iy > AH - 2) { iy = AH - 2; fy = sy - iy; }
              {
                unsigned char *p00 = g->acc + ((size_t) iy * AW + ix) * 3;
                unsigned char *p10 = p00 + 3;
                unsigned char *p01 = p00 + (size_t) AW * 3;
                unsigned char *p11 = p01 + 3;
                double w00 = (1 - fx) * (1 - fy);
                double w10 = fx * (1 - fy);
                double w01 = (1 - fx) * fy;
                double w11 = fx * fy;
                r = p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
                gg2 = p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
                b = p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;
              }
            }

          r *= gr;
          gg2 *= gg;
          b *= gb;

          /* ambient background: soft radial glow, warmer with the bass */
          dxn = (x + 0.5) / W * 2.0 - 1.0;
          dyn = (y + 0.5) / H * 2.0 - 1.0;
          d2 = dxn * dxn + dyn * dyn;             /* 0 center .. 2 corner */
          glow = 1.0 - d2 * 0.5;
          if (glow < 0) glow = 0;
          glow *= glow;
          r += glow * (5.0 + 16.0 * bass);
          gg2 += glow * (5.0 + 7.0 * mid);
          b += glow * (10.0 + 16.0 * (1.0 - bass));

          /* vignette */
          vig = 1.0 / (1.0 + 0.30 * d2);
          r *= vig;
          gg2 *= vig;
          b *= vig;

          if (flash > 0)
            {
              /* content-weighted flash: lines pop, background stays moody */
              double luma = (r * 0.299 + gg2 * 0.587 + b * 0.114) / 255.0;
              double f = flash * (0.10 + 0.90 * luma) * 255.0;
              r += f;
              gg2 += f;
              b += f;
            }

          row[x * 3 + 0] = (uint8_t) (r > 255.0 ? 255.0 : r);
          row[x * 3 + 1] = (uint8_t) (gg2 > 255.0 ? 255.0 : gg2);
          row[x * 3 + 2] = (uint8_t) (b > 255.0 ? 255.0 : b);
        }
    }

  add_bloom (g, out, BLOOM_STR);

  /* fine grain: dithers gradients, keeps H.264 from banding */
#ifdef _OPENMP
#pragma omp parallel for schedule(static)
#endif
  for (y = 0; y < H; y++)
    {
      int x;
      uint8_t *row = out + (size_t) y * W * 3;
      for (x = 0; x < W; x++)
        {
          int n = (int) (hash32 ((uint32_t) (x * 1973 ^ y * 9277
                                             ^ frame_i * 26699)) % 5) - 2;
          int v;
          v = row[x * 3 + 0] + n; row[x * 3 + 0] = (uint8_t) (v < 0 ? 0 : v > 255 ? 255 : v);
          v = row[x * 3 + 1] + n; row[x * 3 + 1] = (uint8_t) (v < 0 ? 0 : v > 255 ? 255 : v);
          v = row[x * 3 + 2] + n; row[x * 3 + 2] = (uint8_t) (v < 0 ? 0 : v > 255 ? 255 : v);
        }
    }
}
