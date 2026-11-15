/* Offscreen port of XScreenSaver's "xspirograph" hack
 * (hacks/xspirograph.c, Rohit Singh 2000), music-synced like helix.
 *
 * Faithful to the original: the hypotrochoid equation (a disk rolling
 * inside a hollow rim, with the author's "delta" imperfection term),
 * divisor/distance randomization, mirror-flip pairs, 1-degree steps,
 * the 100-revolution cap.
 *
 * Changed for the video: no linger/erase states. A curve draws itself
 * across a musical phrase (8 beats) at an energy-driven rate, radius
 * breathing with the bass; on the phrase boundary the next layer starts
 * (new geometry + hue on even layers, mirrored on odd layers) while the
 * old one dissolves. Same neon grade as helix via grade.c.
 *
 * Implements the shared helix_* backend API used by render.c.
 */

#include "helix_offscreen.h"
#include "grade.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PHRASE_BEATS   8      /* new pattern every 8 beats (2 bars 4/4)  */
#define MAX_STEPS      36000  /* original cap: 360 * 100 degrees         */
#define MAX_LOOPS      1.0    /* one curve per phrase, no retrace        */

struct HelixState {            /* shared backend API type (see header)    */
  GradeState g;

  /* hypotrochoid params, unit space (r1 == 1); fixed per geometry layer */
  double r2;                   /* base radius ratio (divisor sign)        */
  double r2_eff;               /* this layer's sign: base * mirror flip   */
  double d;                    /* pen distance from disk centre           */
  double extent;               /* |1 - r2_eff| + d, for normalization     */
  double kx0, ky0;             /* unit -> accumulation pixels (pre-breath)*/

  int theta;                   /* degrees, 1 .. MAX_STEPS                */
  double firstx, firsty;       /* first point (unit), for closure check  */
  int have_first;
  int px, py;                  /* previous point (pixels)                */

  int counter;                 /* phrase counter (drives the mirror flip) */
  int flip;
  long long drawn;             /* steps drawn this phrase                */

  double base_hue, sat, val;
  double progress;             /* 0..MAX_LOOPS across the phrase         */
  double phrase_len;           /* seconds per phrase                     */
  double period;               /* beat period, seconds                   */
  double breath;               /* bass-driven scale multiplier           */

  double t;
  double dissolve_until;

  const SyncFrame *sf;
};

/* ---------------------------------------------------- original pick_new() */

static void
pick_new (HelixState *st)
{
  double divisor;

  divisor = ((frand_u (&st->g.rng, 3.0) + 1)
             * (((xs32 (&st->g.rng) & 1) * 2) - 1));
  st->r2 = 1.0 / divisor;

  /* original: distance = 100 + rand()%200 px on a min(w,h)/2 radius;
   * same ratio, expressed against the unit radius */
  st->d = 0.25 + frand_u (&st->g.rng, 0.40);
}

/* ---------------------------------------------------------------- step */

/* one hypotrochoid segment; equation straight from go() in xspirograph.c
 * (theta in degrees, delta = 1), evaluated in unit space then mapped to
 * the elliptical frame. Returns 1 when the curve closed or hit the cap. */
static int
spiro_step (HelixState *st)
{
  GradeState *g = &st->g;
  double thdeg = (double) st->theta;
  /* (radius1 * theta - delta) / radius2, with radius1 = 1 */
  double phase = ((thdeg - 1.0) / st->r2_eff) * M_PI / 180.0;
  double tx, ty;
  int x1, y1;
  uint8_t col[3];

  tx = (1.0 - st->r2_eff) * cos (thdeg * M_PI / 180.0) + st->d * cos (phase);
  ty = (1.0 - st->r2_eff) * sin (thdeg * M_PI / 180.0) + st->d * sin (phase);

  x1 = (int) lround (g->aw / 2.0 + tx * st->breath * st->kx0);
  y1 = (int) lround (g->ah / 2.0 + ty * st->breath * st->ky0);

  if (st->theta == 1)
    {
      /* start anchor: remember the first point, draw nothing yet */
      st->firstx = tx;
      st->firsty = ty;
      st->have_first = 1;
      st->px = x1;
      st->py = y1;
      st->theta = 2;
      return 0;
    }

  line_color (g, col, st->sf, st->base_hue, st->sat, st->val,
              st->progress, st->t);
  /* the dense weave stacks far more than helix's chords: half gain keeps
   * the ring from saturating to white within a phrase */
  col[0] >>= 1;
  col[1] >>= 1;
  col[2] >>= 1;
  draw_line (g, st->px, st->py, x1, y1, g->ss * 2, col);
  st->px = x1;
  st->py = y1;
  st->drawn++;

  /* closed the curve? (original: exact float equality with the first
   * point) -- checked in unit space so bass-breathing doesn't mask it */
  if (st->have_first
      && fabs (tx - st->firstx) < 1e-6
      && fabs (ty - st->firsty) < 1e-6)
    {
      st->theta = 1;
      st->have_first = 0;
      return 1;
    }

  st->theta++;
  if (st->theta > MAX_STEPS)         /* original: 360 * 100 degrees */
    {
      st->theta = 1;
      st->have_first = 0;
      return 1;
    }
  return 0;
}

/* new phrase: next layer; old layer will dissolve */
static void
begin_layer (HelixState *st)
{
  int flip_before = st->counter & 1;

  st->flip = flip_before;
  if (!flip_before)
    pick_new (st);                   /* even layer: fresh geometry */
  st->counter++;

  /* original go() draws with radius2 or -radius2 per layer parity */
  st->r2_eff = st->flip ? -st->r2 : st->r2;
  st->extent = fabs (1.0 - st->r2_eff) + st->d;
  st->kx0 = (st->g.aw / 2.0) * PAD / st->extent;
  st->ky0 = (st->g.ah / 2.0) * PAD / st->extent;
  /* depth jitter: not every layer hugs the frame edge, so layers don't
   * stack into one hot annulus */
  {
    double sc = 0.82 + frand_u (&st->g.rng, 0.18);
    st->kx0 *= sc;
    st->ky0 *= sc;
  }

  st->base_hue = (double) (xs32 (&st->g.rng) % 360);
  st->sat = frand_u (&st->g.rng, 1.0);
  st->val = frand_u (&st->g.rng, 0.5) + 0.5;

  st->theta = 1;
  st->have_first = 0;
  st->progress = 0.0;
  st->drawn = 0;
  st->dissolve_until = st->t + DISSOLVE_SEC;

  grade_mark_old (&st->g);
}

/* ---------------------------------------------------------------- public */

HelixState *
helix_create (int out_w, int out_h, int ss, uint32_t seed, int fps)
{
  HelixState *st;

  st = (HelixState *) calloc (1, sizeof (*st));
  if (!st) return 0;

  if (!grade_init (&st->g, out_w, out_h, ss, fps, seed))
    {
      free (st);
      return 0;
    }

  /* first layer gets geometry immediately (flip_before = 0 at counter 0) */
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
  grade_destroy (&st->g);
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
  int new_layer;

  st->sf = sf;
  st->t += dt;

  new_layer = (st->theta == 0);      /* very first frame */
  if (sf)
    {
      energy = sf->energy;
      onset = sf->onset;
      bass = sf->bass;
      if (sf->flags & SYNC_FLAG_NEW_PATTERN)
        new_layer = 1;
    }
  if (new_layer)
    begin_layer (st);

  /* draw rate follows the music: races in the drop, eases in the break */
  speed = 0.70 + 0.60 * energy + 0.30 * onset;
  st->breath = 1.0 + 0.05 * bass + 0.02 * onset;

  st->progress += (dt * speed) / st->phrase_len;
  if (st->progress > MAX_LOOPS)
    st->progress = MAX_LOOPS;

  target = (double) MAX_STEPS * st->progress;
  tsteps = (long long) target;
  while (st->drawn < tsteps && guard++ < 1500)
    {
      if (spiro_step (st))
        {
          /* curve closed early: keep the phrase budget going on the
           * restart (drawn already advanced; loop continues) */
        }
    }

  /* dissolve the old layer (ages were reset to "old" at begin_layer) */
  grade_dissolve (&st->g, dt, st->t, st->dissolve_until);
}

void
helix_compose (HelixState *st, const SyncFrame *sf, double t, uint8_t *out)
{
  grade_compose (&st->g, sf, t, out);
}
