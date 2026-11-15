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
 *
 * Visual grade (buffers, line drawing, dissolve, bloom, compose) lives in
 * grade.c, shared with the other hack backends.
 */

#include "helix_offscreen.h"
#include "grade.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PHRASE_BEATS   8      /* new pattern every 8 beats (2 bars 4/4)  */
#define MAX_LOOPS      2.0    /* cap on draw-progress overshoot          */

enum { MODE_HELIX = 0, MODE_TRIG = 1 };

struct HelixState {
  GradeState g;

  double sins[360];
  double coss[360];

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

  const SyncFrame *sf;
};

#define min2(a,b) ((a)<(b)?(a):(b))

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
  int xmid = st->g.aw / 2;
  int ymid = st->g.ah / 2;
  double r1 = st->radius1 * st->breath * st->g.xscale;
  double r2 = st->radius2 * st->breath * st->g.yscale;
  uint8_t col[3];
  int tmp;

#define pmod(x,y) (tmp=((x) % (y)), (tmp >= 0 ? tmp : (tmp + (y))))
  line_color (&st->g, col, st->sf, st->base_hue, st->sat, st->val,
              st->progress, st->t);
  st->x1 = xmid + (r1 * st->sins [pmod ((st->angle * st->factor1), 360)]);
  st->y1 = ymid + (r2 * st->coss [pmod ((st->angle * st->factor2), 360)]);
  draw_line (&st->g, st->x1, st->y1, st->x2, st->y2, st->g.ss * 2, col);
  st->x2 = xmid + (r2 * st->sins [pmod ((st->angle * st->factor3), 360)]);
  st->y2 = ymid + (r1 * st->coss [pmod ((st->angle * st->factor4), 360)]);
  draw_line (&st->g, st->x1, st->y1, st->x2, st->y2, st->g.ss * 2, col);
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
  double rx = st->g.aw / 2 * PAD * st->breath;
  double ry = st->g.ah / 2 * PAD * st->breath;
  int cx = st->g.aw / 2, cy = st->g.ah / 2;
  uint8_t col[3];
  int tmp;
  int angle = st->d_angle + st->d_angle_offset;

#define pmod(x,y) (tmp=((x) % (y)), (tmp >= 0 ? tmp : (tmp + (y))))
  line_color (&st->g, col, st->sf, st->base_hue, st->sat, st->val,
              st->progress, st->t);
  st->x1 = (st->sins [pmod(angle * st->factor1, 360)] * rx) + cx;
  st->y1 = (st->coss [pmod(angle * st->factor1, 360)] * ry) + cy;
  st->x2 = (st->sins [pmod(angle * st->factor2 + st->offset, 360)] * rx) + cx;
  st->y2 = (st->coss [pmod(angle * st->factor2 + st->offset, 360)] * ry) + cy;
  draw_line (&st->g, st->x1, st->y1, st->x2, st->y2, st->g.ss * 2, col);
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
      st->d_angle_offset = (st->d_angle_offset + 47 + (int) (xs32 (&st->g.rng) % 23)) % 360;
      st->offset = ((xs32 (&st->g.rng) % ((360 / 4) - 1)) + 1) / 4;
    }
}

/* parameter randomization from random_helix(), minus the screen clear */
static void
random_helix_params (HelixState *st)
{
  int radius;
  double divisor;

  radius = min2 (st->g.aw, st->g.ah) / 2;   /* PAD applied via xscale */

  st->i = 0;
  st->d_angle = 0;
  st->factor1 = 2;
  st->factor2 = 2;
  st->factor3 = 2;
  st->factor4 = 2;

  divisor = ((frand_u (&st->g.rng, 3.0) + 1)
             * (((xs32 (&st->g.rng) & 1) * 2) - 1));

  if ((xs32 (&st->g.rng) & 1) == 0)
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
    st->d_angle = xs32 (&st->g.rng) % 360;

#define random_factor()                             \
  (((xs32 (&st->g.rng) % 7) ? ((xs32 (&st->g.rng) & 1) + 1) : 3) \
   * (((xs32 (&st->g.rng) & 1) * 2) - 1))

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
  st->factor1 = (xs32 (&st->g.rng) % 8) + 1;
  do {
    st->factor2 = (xs32 (&st->g.rng) % 8) + 1;
  } while (st->factor1 == st->factor2);

  st->dir = (xs32 (&st->g.rng) & 1) ? 1 : -1;
  st->d_angle_offset = xs32 (&st->g.rng) % 360;
  st->offset = ((xs32 (&st->g.rng) % ((360 / 4) - 1)) + 1) / 4;
  st->density = 1 << ((xs32 (&st->g.rng) % 4) + 4);

  tmp = (int) 360 / (2 * st->density * st->factor1 * st->factor2);
  if (tmp == 0) tmp = 1;
  st->trig_total = 360 / tmp + 1;
}

/* new phrase: new geometry + hue; old layer will dissolve */
static void
begin_layer (HelixState *st)
{
  st->mode = (xs32 (&st->g.rng) & 1) ? MODE_HELIX : MODE_TRIG;
  if (st->mode == MODE_HELIX)
    random_helix_params (st);
  else
    random_trig_params (st);

  st->base_hue = (double) (xs32 (&st->g.rng) % 360);
  st->sat = frand_u (&st->g.rng, 1.0);
  st->val = frand_u (&st->g.rng, 0.5) + 0.5;

  /* chain first chords at the current angle (0 on the very first layer) */
  {
    int xmid = st->g.aw / 2, ymid = st->g.ah / 2;
    int tmp;
#define pmod(x,y) (tmp=((x) % (y)), (tmp >= 0 ? tmp : (tmp + (y))))
    if (st->mode == MODE_HELIX)
      {
        double r1 = st->radius1 * st->breath * st->g.xscale;
        double r2 = st->radius2 * st->breath * st->g.yscale;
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

  grade_mark_old (&st->g);
}

/* ---------------------------------------------------------------- public */

HelixState *
helix_create (int out_w, int out_h, int ss, uint32_t seed, int fps)
{
  HelixState *st;
  int i;

  st = (HelixState *) calloc (1, sizeof (*st));
  if (!st) return 0;

  if (!grade_init (&st->g, out_w, out_h, ss, fps, seed))
    {
      free (st);
      return 0;
    }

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
  grade_dissolve (&st->g, dt, st->t, st->dissolve_until);
}

void
helix_compose (HelixState *st, const SyncFrame *sf, double t, uint8_t *out)
{
  grade_compose (&st->g, sf, t, out);
}
