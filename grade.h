#ifndef GRADE_H
#define GRADE_H

/* Shared visual grade for the offscreen hack backends (helix, xspiro, ...):
 * accumulation buffer + line drawing + phrase dissolve + screen-space
 * bloom + ambient background/vignette/grain compose. */

#include "helix_offscreen.h"   /* SyncFrame */

#include <stdint.h>

#define DISSOLVE_SEC   1.50   /* old layer fade time on phrase boundary  */
#define DISSOLVE_TAU   0.655  /* exponential fade time constant          */
#define PAD            0.90   /* pattern fills this fraction of the frame */

#define BLOOM_DIV      4      /* bloom downsample factor                 */
#define BLOOM_THRESH   16.0   /* ignore pixels darker than this          */
#define BLOOM_STR      0.55   /* bloom add strength                      */
#define GRAIN_AMP      2      /* +/- dither to avoid banding             */

typedef struct {
  unsigned char *acc;         /* supersampled RGB accumulation buffer    */
  uint16_t      *age;         /* frames since pixel was drawn            */
  int aw, ah;                 /* accumulation dimensions (pattern space) */
  int out_w, out_h, ss, fps;
  int age_gate;               /* protected age during dissolve, frames   */

  double xscale, yscale;      /* circular pattern -> elliptical framing  */

  /* bloom scratch (at BLOOM_DIV downscale of the output) */
  int bw, bh;
  float *bloom_a, *bloom_b;

  uint64_t rng;
} GradeState;

int  grade_init (GradeState *g, int out_w, int out_h, int ss, int fps,
                 uint32_t seed);
void grade_destroy (GradeState *g);
void grade_mark_old (GradeState *g);
void grade_dissolve (GradeState *g, double dt, double t, double dissolve_until);
void grade_compose (GradeState *g, const SyncFrame *sf, double t, uint8_t *out);

void plot (GradeState *g, int x, int y, const uint8_t col[3]);
void draw_line (GradeState *g, int x0, int y0, int x1, int y1, int th,
                const uint8_t col[3]);
void line_color (GradeState *g, uint8_t col[3], const SyncFrame *sf,
                 double base_hue, double sat, double val,
                 double progress, double t);

/* utils */
uint32_t xs32 (uint64_t *s);
double   frand_u (uint64_t *s, double x);
void     hsv_to_rgb (int h, double s, double v,
                     unsigned short *r, unsigned short *g, unsigned short *b);

#endif /* GRADE_H */
