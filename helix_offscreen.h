#ifndef HELIX_OFFSCREEN_H
#define HELIX_OFFSCREEN_H

#include <stdint.h>

/* Must match the layout written by make_story.py: struct.pack('<8s6I4f', ...) */
typedef struct {
  char     magic[8];      /* "HELIXSN1" */
  uint32_t nframes;
  uint32_t fps;
  uint32_t width;
  uint32_t height;
  uint32_t ss;            /* supersample factor for the accumulation buffer */
  uint32_t seed;
  float    bpm;
  float    period;        /* beat period, seconds */
  float    first_beat;
  float    start;         /* audio start offset in seconds */
} SyncHeader;

/* struct.pack('<6fI', ...) per frame -> 28 bytes */
typedef struct {
  float    onset;         /* 0..1 smoothed onset strength */
  float    beat;          /* decaying impulse at each beat (tau = 0.18s) */
  float    energy;        /* 0..1 normalized RMS */
  float    bass;          /* 0..1 normalized band energy */
  float    mid;
  float    high;
  uint32_t flags;         /* bit 0: new phrase / pattern boundary */
} SyncFrame;

#define SYNC_FLAG_NEW_PATTERN 0x1u

typedef struct HelixState HelixState;

HelixState *helix_create(int out_w, int out_h, int ss, uint32_t seed,
                         int fps);
void        helix_destroy(HelixState *st);
void        helix_set_period(HelixState *st, float beat_period);
void        helix_advance(HelixState *st, double dt, const SyncFrame *sf);
void        helix_compose(HelixState *st, const SyncFrame *sf, double t,
                          uint8_t *rgb);

#endif /* HELIX_OFFSCREEN_H */
