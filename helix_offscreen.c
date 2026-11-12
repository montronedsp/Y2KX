/* Offscreen port of XScreenSaver's "helix" hack (hacks/helix.c, jwz),
 * reworked for music-synced continuous animation.
 *
 * Faithful to the original: helix()/trig() chord math, parameter
 * randomization, gcd-limited step counts, hsv color choice.
 *
 * Changed for the story video: no linger/erase states. A pattern draws
 * itself continuously across a musical phrase (8 beats), modulated by
 * energy/bass, with hue drifting as it draws; on the phrase boundary the
 * old layer dissolves while the new one is already being drawn on top.
 */

#include "helix_offscreen.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DISSOLVE_SEC   1.50   /* old layer fade time on phrase boundary  */
#define DISSOLVE_TAU   0.655  /* exponential fade time constant          */
#define PHRASE_BEATS   8      /* new pattern every 8 beats (2 bars 4/4)  */
#define MAX_LOOPS      2.0    /* cap on draw-progress overshoot          */
#define PAD            0.90   /* pattern fills this fraction of the frame */

#define BLOOM_DIV      4      /* bloom downsample factor                 */
#define BLOOM_THRESH   16.0   /* ignore pixels darker than this          */
#define BLOOM_STR      0.55   /* bloom add strength                      */
#define GRAIN_AMP      2      /* +/- dither to avoid banding             */

enum { MODE_HELIX = 0, MODE_TRIG = 1 };

struct HelixState {
  double sins[360];
  double coss[360];

  unsigned char *acc;          /* supersampled RGB accumulation buffer */
  uint16_t      *age;          /* frames since pixel was drawn         */
  int aw, ah;
  int width, height;           /* pattern space == accum dims */
  int out_w, out_h, ss;
  int fps;
  int age_gate;                /* protected age during dissolve, frames */

  double xscale, yscale;       /* circular pattern -> elliptical framing */

  /* bloom scratch (at BLOOM_DIV downscale of the output) */
  int bw, bh;
  float *bloom_a, *bloom_b;

  int mode;

  /* pattern params (original helix.c names) */
  int x1, y1, x2, y2, angle, i;
  int radius1, radius2, d_angle, factor1, factor2, factor3, factor4;
  int d_angle_offset;
  int offset, dir, density;
  int limit;                   /* helix: steps to complete one pass     */
  int trig_total;              /* trig: steps to complete one pass      */
  long long drawn;             /* steps drawn this phrase               */

  double base_hue, sat, val;
  double progress;             /* 0..MAX_LOOPS across the phrase        */
  double phrase_len;           /* seconds per phrase                    */
  double period;               /* beat period, seconds                  */
  double breath;               /* bass-driven radius multiplier         */

  double t;                    /* scene time                             */
  double dissolve_until;

  uint64_t rng;
  const SyncFrame *sf;
};

/* ------------------------------------------------------------------ PRNG */

static uint32_t
xs32 (uint64_t *s)
{
  uint64_t x = *s;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *s = x;
  return (uint32_t) ((x * 0x2545F4914F6CDD1DULL) >> 33) & 0x7fffffff;
}

static double
frand (HelixState *st, double x)
{
  return x * ((double) xs32 (&st->rng) / (double) 0x7fffffff);
}

/* ------------------------------------------------------- hsv (utils/hsv.c) */

static void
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

static void
plot (HelixState *st, int x, int y, const uint8_t col[3])
{
  unsigned char *p;
  if (x < 0 || y < 0 || x >= st->aw || y >= st->ah) return;
  p = st->acc + ((size_t) y * st->aw + x) * 3;
  /* additive: crossings and overlaps glow brighter (neon look) */
  {
    int r = p[0] + col[0], g = p[1] + col[1], b = p[2] + col[2];
    p[0] = (unsigned char) (r > 255 ? 255 : r);
    p[1] = (unsigned char) (g > 255 ? 255 : g);
    p[2] = (unsigned char) (b > 255 ? 255 : b);
  }
  st->age[(size_t) y * st->aw + x] = 0;
}

static void
draw_line (HelixState *st, int x0, int y0, int x1, int y1,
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
          plot (st, x0, y0, col);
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
              plot (st, x0 + ox, y0 + oy, col);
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
static void
line_color (HelixState *st, uint8_t col[3])
{
  const SyncFrame *sf = st->sf;
  double s = 0.68;
  double hue;
  unsigned short r, g, b;
  int h;

  if (sf)
    s = 0.68 + 0.32 * sf->energy + 0.45 * sf->onset;
  if (s < 0.40) s = 0.40;
  if (s > 1.00) s = 1.00;

  /* hue sweeps ~50 deg across the phrase, plus a slow drift */
  hue = st->base_hue + 50.0 * st->progress + 6.0 * sin (st->t * 0.6);
  h = ((int) hue % 360 + 360) % 360;

  hsv_to_rgb (h, st->sat, st->val, &r, &g, &b);
  col[0] = (uint8_t) (r / 65535.0 * s * 255.0 + 0.5);
  col[1] = (uint8_t) (g / 65535.0 * s * 255.0 + 0.5);
  col[2] = (uint8_t) (b / 65535.0 * s * 255.0 + 0.5);
}

/* ------------------------------------------------- original helix.c logic */

static int
gcd (int a, int b)
{
  while (b > 0)
    {
      int tmp = a % b;
      a = b;
      b = tmp;
    }
  return (a < 0 ? -a : a);
}

/* one helix step: two chords, angle advance; loops back at limit,
 * continuing the angle so successive passes keep chaining */
static void
helix_step (HelixState *st)
{
  int xmid = st->width / 2;
  int ymid = st->height / 2;
  double r1 = st->radius1 * st->breath * st->xscale;
  double r2 = st->radius2 * st->breath * st->yscale;
  uint8_t col[3];
  int tmp;

#define pmod(x,y) (tmp=((x) % (y)), (tmp >= 0 ? tmp : (tmp + (y))))
  line_color (st, col);
  st->x1 = xmid + (r1 * st->sins [pmod ((st->angle * st->factor1), 360)]);
  st->y1 = ymid + (r2 * st->coss [pmod ((st->angle * st->factor2), 360)]);
  draw_line (st, st->x1, st->y1, st->x2, st->y2, st->ss * 2, col);
  st->x2 = xmid + (r2 * st->sins [pmod ((st->angle * st->factor3), 360)]);
  st->y2 = ymid + (r1 * st->coss [pmod ((st->angle * st->factor4), 360)]);
  draw_line (st, st->x1, st->y1, st->x2, st->y2, st->ss * 2, col);
#undef pmod

  st->angle += st->d_angle;
  st->i++;
  st->drawn++;
  if (st->i >= st->limit)
    st->i = 0;                  /* keep chaining, no reset of angle */
}

/* one trig chord step; restarts the sweep with a jittered offset */
static void
trig_step (HelixState *st)
{
  double rx = st->width / 2 * PAD * st->breath;
  double ry = st->height / 2 * PAD * st->breath;
  int cx = st->width / 2, cy = st->height / 2;
  uint8_t col[3];
  int tmp;
  int angle = st->d_angle + st->d_angle_offset;

#define pmod(x,y) (tmp=((x) % (y)), (tmp >= 0 ? tmp : (tmp + (y))))
  line_color (st, col);
  st->x1 = (st->sins [pmod(angle * st->factor1, 360)] * rx) + cx;
  st->y1 = (st->coss [pmod(angle * st->factor1, 360)] * ry) + cy;
  st->x2 = (st->sins [pmod(angle * st->factor2 + st->offset, 360)] * rx) + cx;
  st->y2 = (st->coss [pmod(angle * st->factor2 + st->offset, 360)] * ry) + cy;
  draw_line (st, st->x1, st->y1, st->x2, st->y2, st->ss * 2, col);
#undef pmod

  tmp = (int) 360 / (2 * st->density * st->factor1 * st->factor2);
  if (tmp == 0)
    tmp = 1;
  st->d_angle += st->dir * tmp;
  st->drawn++;

  if (st->d_angle < -360 || st->d_angle > 360)
    {
      /* restart the sweep with a shifted phase so geometry keeps evolving */
      st->d_angle = 0;
      st->d_angle_offset = (st->d_angle_offset + 47 + (int) (xs32 (&st->rng) % 23)) % 360;
      st->offset = ((xs32 (&st->rng) % ((360 / 4) - 1)) + 1) / 4;
    }
}

#define min2(a,b) ((a)<(b)?(a):(b))

/* parameter randomization from random_helix(), minus the screen clear */
static void
random_helix_params (HelixState *st)
{
  int radius;
  double divisor;

  radius = min2 (st->width, st->height) / 2;   /* PAD applied via xscale */

  st->i = 0;
  st->d_angle = 0;
  st->factor1 = 2;
  st->factor2 = 2;
  st->factor3 = 2;
  st->factor4 = 2;

  divisor = ((frand (st, 3.0) + 1) * (((xs32 (&st->rng) & 1) * 2) - 1));

  if ((xs32 (&st->rng) & 1) == 0)
    {
      st->radius1 = radius;
      st->radius2 = (int) (radius / divisor);
    }
  else
    {
      st->radius2 = radius;
      st->radius1 = (int) (radius / divisor);
    }

  while (gcd (360, st->d_angle) >= 2)
    st->d_angle = xs32 (&st->rng) % 360;

#define random_factor()                             \
  (((xs32 (&st->rng) % 7) ? ((xs32 (&st->rng) & 1) + 1) : 3) \
   * (((xs32 (&st->rng) & 1) * 2) - 1))

  while (gcd (gcd (gcd (st->factor1, st->factor2), st->factor3), st->factor4) != 1)
    {
      st->factor1 = random_factor ();
      st->factor2 = random_factor ();
      st->factor3 = random_factor ();
      st->factor4 = random_factor ();
    }
#undef random_factor

  st->limit = 1 + (360 / gcd (360, st->d_angle));
}

/* parameter randomization from random_trig(), minus the screen clear */
static void
random_trig_params (HelixState *st)
{
  int tmp;

  st->d_angle = 0;
  st->factor1 = (xs32 (&st->rng) % 8) + 1;
  do {
    st->factor2 = (xs32 (&st->rng) % 8) + 1;
  } while (st->factor1 == st->factor2);

  st->dir = (xs32 (&st->rng) & 1) ? 1 : -1;
  st->d_angle_offset = xs32 (&st->rng) % 360;
  st->offset = ((xs32 (&st->rng) % ((360 / 4) - 1)) + 1) / 4;
  st->density = 1 << ((xs32 (&st->rng) % 4) + 4);

  tmp = (int) 360 / (2 * st->density * st->factor1 * st->factor2);
  if (tmp == 0) tmp = 1;
  st->trig_total = 360 / tmp + 1;
}

/* new phrase: new geometry + hue; old layer will dissolve */
static void
begin_layer (HelixState *st)
{
  st->mode = (xs32 (&st->rng) & 1) ? MODE_HELIX : MODE_TRIG;
  if (st->mode == MODE_HELIX)
    random_helix_params (st);
  else
    random_trig_params (st);

  st->base_hue = (double) (xs32 (&st->rng) % 360);
  st->sat = frand (st, 1.0);
  st->val = frand (st, 0.5) + 0.5;

  /* chain first chords at the current angle (0 on the very first layer) */
  {
    int xmid = st->width / 2, ymid = st->height / 2;
    int tmp;
#define pmod(x,y) (tmp=((x) % (y)), (tmp >= 0 ? tmp : (tmp + (y))))
    if (st->mode == MODE_HELIX)
      {
        double r1 = st->radius1 * st->breath * st->xscale;
        double r2 = st->radius2 * st->breath * st->yscale;
        st->x1 = xmid + (r1 * st->sins [pmod ((st->angle * st->factor1), 360)]);
        st->y1 = ymid + (r2 * st->coss [pmod ((st->angle * st->factor2), 360)]);
        st->x2 = xmid + (r2 * st->sins [pmod ((st->angle * st->factor3), 360)]);
        st->y2 = ymid + (r1 * st->coss [pmod ((st->angle * st->factor4), 360)]);
      }
#undef pmod
  }

  st->progress = 0.0;
  st->drawn = 0;
  st->dissolve_until = st->t + DISSOLVE_SEC;

  /* everything on screen right now is "old": mark it for the dissolve */
  memset (st->age, 0xFF, (size_t) st->aw * st->ah * sizeof (uint16_t));
}

/* ---------------------------------------------------------------- public */

HelixState *
helix_create (int out_w, int out_h, int ss, uint32_t seed, int fps)
{
  HelixState *st;
  int i;

  if (ss < 1) ss = 1;
  if (fps < 1) fps = 30;
  st = (HelixState *) calloc (1, sizeof (*st));
  if (!st) return 0;

  st->out_w = out_w;
  st->out_h = out_h;
  st->ss = ss;
  st->fps = fps;
  st->age_gate = (int) (DISSOLVE_SEC * fps + 0.5);
  st->aw = out_w * ss;
  st->ah = out_h * ss;
  st->width = st->aw;
  st->height = st->ah;
  st->acc = (unsigned char *) calloc ((size_t) st->aw * st->ah, 3);
  st->age = (uint16_t *) malloc ((size_t) st->aw * st->ah * sizeof (uint16_t));
  if (!st->acc || !st->age)
    {
      helix_destroy (st);
      return 0;
    }
  memset (st->age, 0xFF, (size_t) st->aw * st->ah * sizeof (uint16_t));

  /* elliptical framing: pattern fills PAD of the frame in both axes */
  {
    double base = min2 (st->width, st->height) / 2.0;
    st->xscale = (st->width / 2.0 * PAD) / base;
    st->yscale = (st->height / 2.0 * PAD) / base;
  }

  /* bloom scratch at BLOOM_DIV downscale of the output */
  st->bw = out_w / BLOOM_DIV;
  st->bh = out_h / BLOOM_DIV;
  if (st->bw > 1 && st->bh > 1)
    {
      size_t bn = (size_t) st->bw * st->bh * 3;
      st->bloom_a = (float *) malloc (bn * sizeof (float));
      st->bloom_b = (float *) malloc (bn * sizeof (float));
      if (!st->bloom_a || !st->bloom_b)
        {
          helix_destroy (st);
          return 0;
        }
    }

  st->rng = seed ? (uint64_t) seed * 0x9E3779B97F4A7C15ULL + 1
                 : 0x853C49E6748FEA9BULL;

  for (i = 0; i < 360; i++)
    {
      st->sins[i] = sin ((((double) i) / 180.0) * M_PI);
      st->coss[i] = cos ((((double) i) / 180.0) * M_PI);
    }

  st->period = 0.5f;
  st->phrase_len = PHRASE_BEATS * st->period;
  st->breath = 1.0;
  st->t = 0.0;
  return st;
}

void
helix_destroy (HelixState *st)
{
  if (!st) return;
  if (st->acc) free (st->acc);
  if (st->age) free (st->age);
  if (st->bloom_a) free (st->bloom_a);
  if (st->bloom_b) free (st->bloom_b);
  free (st);
}

void
helix_set_period (HelixState *st, float beat_period)
{
  if (beat_period <= 0.01f) return;
  st->period = beat_period;
  st->phrase_len = PHRASE_BEATS * st->period;
}

void
helix_advance (HelixState *st, double dt, const SyncFrame *sf)
{
  double energy = 0.5, onset = 0.0, bass = 0.5;
  double speed, target;
  long long tsteps;
  int guard = 0;

  st->sf = sf;
  st->t += dt;

  if (sf)
    {
      energy = sf->energy;
      onset = sf->onset;
      bass = sf->bass;
      if (sf->flags & SYNC_FLAG_NEW_PATTERN)
        begin_layer (st);
    }

  /* draw rate follows the music: races in the drop, eases in the break */
  speed = 0.70 + 0.60 * energy + 0.30 * onset;
  st->breath = 1.0 + 0.05 * bass + 0.02 * onset;

  st->progress += (dt * speed) / st->phrase_len;
  if (st->progress > MAX_LOOPS)
    st->progress = MAX_LOOPS;

  target = (st->mode == MODE_HELIX ? st->limit : st->trig_total) * st->progress;
  tsteps = (long long) target;
  while (st->drawn < tsteps && guard++ < 500)
    {
      if (st->mode == MODE_HELIX)
        helix_step (st);
      else
        trig_step (st);
    }

  /* dissolve the old layer (ages were reset to "old" at begin_layer) */
  if (st->t < st->dissolve_until)
    {
      double kf = exp (-dt / DISSOLVE_TAU) * 256.0;
      int k = (int) kf;
      int gate = st->age_gate;
      size_t n = (size_t) st->aw * st->ah;
      unsigned char *p = st->acc;
      uint16_t *a = st->age;
      size_t i;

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
}

/* ------------------------------------------------------- screen-space bloom
 * Downsample the finished frame, blur, add back: lines get a soft halo. */

static void
add_bloom (HelixState *st, uint8_t *out, double strength)
{
  int W = st->out_w, H = st->out_h;
  int bw = st->bw, bh = st->bh;
  float *a = st->bloom_a, *b = st->bloom_b;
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
helix_compose (HelixState *st, const SyncFrame *sf, double t, uint8_t *out)
{
  int y;
  const int W = st->out_w, H = st->out_h;
  const int AW = st->aw, AH = st->ah;
  const double SS = (double) st->ss;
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
  frame_i = (int) (t * st->fps + 0.5);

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
          double r = 0, g = 0, b = 0;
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
                unsigned char *p00 = st->acc + ((size_t) iy * AW + ix) * 3;
                unsigned char *p10 = p00 + 3;
                unsigned char *p01 = p00 + (size_t) AW * 3;
                unsigned char *p11 = p01 + 3;
                double w00 = (1 - fx) * (1 - fy);
                double w10 = fx * (1 - fy);
                double w01 = (1 - fx) * fy;
                double w11 = fx * fy;
                r = p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
                g = p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
                b = p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;
              }
            }

          r *= gr;
          g *= gg;
          b *= gb;

          /* ambient background: soft radial glow, warmer with the bass */
          dxn = (x + 0.5) / W * 2.0 - 1.0;
          dyn = (y + 0.5) / H * 2.0 - 1.0;
          d2 = dxn * dxn + dyn * dyn;             /* 0 center .. 2 corner */
          glow = 1.0 - d2 * 0.5;
          if (glow < 0) glow = 0;
          glow *= glow;
          r += glow * (5.0 + 16.0 * bass);
          g += glow * (5.0 + 7.0 * mid);
          b += glow * (10.0 + 16.0 * (1.0 - bass));

          /* vignette */
          vig = 1.0 / (1.0 + 0.30 * d2);
          r *= vig;
          g *= vig;
          b *= vig;

          if (flash > 0)
            {
              /* content-weighted flash: lines pop, background stays moody */
              double luma = (r * 0.299 + g * 0.587 + b * 0.114) / 255.0;
              double f = flash * (0.10 + 0.90 * luma) * 255.0;
              r += f;
              g += f;
              b += f;
            }

          row[x * 3 + 0] = (uint8_t) (r > 255.0 ? 255.0 : r);
          row[x * 3 + 1] = (uint8_t) (g > 255.0 ? 255.0 : g);
          row[x * 3 + 2] = (uint8_t) (b > 255.0 ? 255.0 : b);
        }
    }

  add_bloom (st, out, BLOOM_STR);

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
