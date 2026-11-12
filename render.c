/* Frame renderer: reads a sync.bin timeline, writes raw RGB24 to stdout. */

#include "helix_offscreen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
die (const char *msg)
{
  fprintf (stderr, "render: %s\n", msg);
  exit (1);
}

int
main (int argc, char **argv)
{
  const char *sync_path = 0;
  FILE *fp;
  SyncHeader hdr;
  SyncFrame *frames;
  uint8_t *rgb;
  size_t i, nbytes;
  double fps;

  for (i = 1; i < (size_t) argc; i++)
    {
      if (!strcmp (argv[i], "--sync") && i + 1 < (size_t) argc)
        sync_path = argv[++i];
      else
        {
          fprintf (stderr,
                   "usage: render --sync sync.bin > frames.raw\n");
          return 2;
        }
    }
  if (!sync_path) die ("--sync is required");

  fp = fopen (sync_path, "rb");
  if (!fp) die ("cannot open sync file");
  if (fread (&hdr, sizeof (hdr), 1, fp) != 1) die ("bad sync header");
  if (memcmp (hdr.magic, "HELIXSN1", 8)) die ("bad magic");
  if (!hdr.nframes || !hdr.width || !hdr.height || !hdr.ss)
    die ("bad dimensions");

  frames = (SyncFrame *) calloc (hdr.nframes, sizeof (SyncFrame));
  if (!frames) die ("oom frames");
  if (fread (frames, sizeof (SyncFrame), hdr.nframes, fp) != hdr.nframes)
    die ("short sync read");
  fclose (fp);

  nbytes = (size_t) hdr.width * hdr.height * 3;
  rgb = (uint8_t *) malloc (nbytes);
  if (!rgb) die ("oom rgb");

  {
    HelixState *st = helix_create ((int) hdr.width, (int) hdr.height,
                                   (int) hdr.ss, hdr.seed, (int) hdr.fps);
    if (!st) die ("helix_create failed");
    helix_set_period (st, hdr.period);
    fps = hdr.fps;

    for (i = 0; i < hdr.nframes; i++)
      {
        double t = (double) i / fps;
        helix_advance (st, 1.0 / fps, &frames[i]);
        helix_compose (st, &frames[i], t, rgb);
        if (fwrite (rgb, 1, nbytes, stdout) != nbytes)
          die ("stdout write failed");
      }

    helix_destroy (st);
  }

  free (rgb);
  free (frames);
  return 0;
}
