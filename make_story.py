#!/usr/bin/env python3
"""Instagram Story video from XScreenSaver hacks, synced to music.

Pipeline:
  1. pick an audio start (auto, avoiding silent intros)
  2. beat/onset analysis (numpy only)  -> sync.bin timeline
  3. C renderer (hack port)            -> raw RGB24 frames on a pipe
  4. ffmpeg                            -> 1080x1920 H.264 + AAC .mp4

Hacks: helix (default), xspiro
"""

import argparse
import os
import struct
import subprocess
import sys

import numpy as np

MAGIC = b"HELIXSN1"
FLAG_NEW_PATTERN = 0x1
HDR_FMT = "<8s6I4f"          # must match SyncHeader in helix_offscreen.h
FRM_FMT = "<6fI"             # must match SyncFrame  in helix_offscreen.h
HDR_SIZE = struct.calcsize(HDR_FMT)
FRM_SIZE = struct.calcsize(FRM_FMT)

HERE = os.path.dirname(os.path.abspath(__file__))
RENDER_BINS = {
    "helix": os.path.join(HERE, "render"),
    "xspiro": os.path.join(HERE, "render_xspiro"),
}


def run(cmd, **kw):
    return subprocess.run(cmd, check=True, **kw)


# ---------------------------------------------------------------- audio I/O

def decode(path, start, dur, sr):
    cmd = ["ffmpeg", "-v", "error", "-ss", f"{start:.3f}", "-t", f"{dur:.3f}",
           "-i", path, "-f", "f32le", "-ac", "1", "-ar", str(sr), "-"]
    out = subprocess.run(cmd, check=True, capture_output=True).stdout
    x = np.frombuffer(out, dtype=np.float32).astype(np.float64)
    if x.size == 0:
        sys.exit("error: no audio decoded")
    return x


def find_start(path, need, sr=8000):
    """First moment where energy is sustained, with a little pre-roll."""
    cmd = ["ffmpeg", "-v", "error", "-i", path,
           "-f", "f32le", "-ac", "1", "-ar", str(sr), "-"]
    x = np.frombuffer(subprocess.run(cmd, check=True,
                                     capture_output=True).stdout,
                      dtype=np.float32).astype(np.float64)
    total = x.size / sr
    if total <= need:
        return 0.0

    hop = int(0.1 * sr)
    n = x.size // hop
    rms = np.sqrt(np.mean(x[:n * hop].reshape(n, hop) ** 2, axis=1))
    k = 10
    sm = np.convolve(rms, np.ones(k) / k, mode="same")
    p90 = float(np.percentile(sm, 90))
    if p90 <= 1e-9:
        return 0.0

    thr = 0.20 * p90
    above = (sm > thr).astype(np.int32)
    run10 = np.convolve(above, np.ones(10, np.int32), mode="valid")
    idx = int(np.argmax(run10 == 10)) if np.any(run10 == 10) else 0

    start = max(0.0, idx * 0.1 - 0.30)
    if start + need > total:
        start = max(0.0, total - need)
    return round(start, 2)


# ------------------------------------------------------------ beat analysis

def stft_mag(x, sr, nfft=1024, hop=512):
    if x.size < nfft:
        x = np.pad(x, (0, nfft - x.size))
    frames = np.lib.stride_tricks.sliding_window_view(x, nfft)[::hop]
    win = np.hanning(nfft)
    mag = np.abs(np.fft.rfft(frames * win, axis=1))
    t = (np.arange(mag.shape[0]) * hop + nfft / 2.0) / sr
    return mag, t


def onset_envelope(mag, t):
    flux = np.maximum(0.0, np.diff(mag, axis=0)).sum(axis=1)
    t = t[1:]
    norm = float(np.percentile(flux, 98))
    if norm > 0:
        flux = np.clip(flux / norm, 0.0, 1.0)
    # light smoothing
    flux = np.convolve(flux, np.ones(3) / 3.0, mode="same")
    return flux, t


def estimate_period(env, tsamp, lo=0.30, hi=1.50):
    """Tempo via autocorrelation; resolve octave errors toward faster beat."""
    e = env - env.mean()
    n = e.size
    F = np.fft.rfft(e, 2 * n)
    ac = np.fft.irfft(F * np.conj(F), 2 * n)[:n]
    if ac[0] != 0:
        ac = ac / ac[0]
    lags = np.arange(n) * tsamp
    mask = (lags >= lo) & (lags <= hi)
    if not np.any(mask):
        return 0.5
    acm = np.where(mask, ac, -np.inf)

    # local maxima
    cand = []
    for i in range(1, n - 1):
        if mask[i] and acm[i] >= acm[i - 1] and acm[i] > acm[i + 1]:
            cand.append(i)
    if not cand:
        cand = [int(np.argmax(acm))]
    best = max(ac[c] for c in cand)
    # among candidates close to the best, prefer the shortest lag (double tempo
    # if its correlation is comparable)
    strong = [c for c in cand if ac[c] >= 0.80 * best]
    pick = min(strong)
    return float(lags[pick])


def best_phase(env, t_env, period, dur, steps=72):
    best_phi, best_score = 0.0, -1.0
    for phi in np.linspace(0.0, period, steps, endpoint=False):
        grid = np.arange(phi, dur, period)
        if grid.size == 0:
            continue
        score = float(np.interp(grid, t_env, env).sum() / np.sqrt(grid.size))
        if score > best_score:
            best_score, best_phi = score, float(phi)
    return best_phi


def smooth_env(e, rise=0.03, fall=0.25):
    """Attack/release EMA: fast rise on hits, smooth decay (no frame flicker)."""
    y = np.empty_like(e)
    ar = float(np.exp(-1.0 / max(rise, 1e-6) * (1.0 / 30.0))) if rise > 0 else 0.0
    af = float(np.exp(-1.0 / max(fall, 1e-6) * (1.0 / 30.0))) if fall > 0 else 0.0
    prev = 0.0
    for i, v in enumerate(e):
        a = ar if v > prev else af
        prev = a * prev + (1.0 - a) * v
        y[i] = prev
    return y


def analyze(x, sr, fps, nframes, dur):
    mag, t_mag = stft_mag(x, sr)
    flux, t_flux = onset_envelope(mag, t_mag)

    tsamp = (t_flux[1] - t_flux[0]) if t_flux.size > 1 else 512 / sr
    period = estimate_period(flux, tsamp)
    period = float(np.clip(period, 0.25, 2.0))
    bpm = 60.0 / period
    first_beat = best_phase(flux, t_flux, period, dur)

    t_f = (np.arange(nframes) + 0.5) / fps
    onset = np.interp(t_f, t_flux, flux, left=flux[0], right=flux[-1])
    onset = np.clip(onset, 0.0, 1.0)
    onset = smooth_env(onset, rise=0.02, fall=0.22)
    omax = float(onset.max())
    if omax > 0:
        onset = np.clip(onset / omax, 0.0, 1.0)

    # decaying beat impulse (tau = 0.18 s)
    beats = np.arange(first_beat, dur, period)
    beat_env = np.zeros(nframes)
    if beats.size:
        k = np.searchsorted(beats, t_f, side="right") - 1
        valid = k >= 0
        kk = np.clip(k, 0, beats.size - 1)
        dt = np.where(valid, t_f - beats[kk], 0.0)
        beat_env = np.where(valid, np.exp(-dt / 0.18), 0.0)

    # per-frame RMS energy
    win = max(1, int(round(sr / fps)))
    energy = np.zeros(nframes)
    for i in range(nframes):
        i0 = int(round(i * win))
        i1 = min(x.size, i0 + win)
        if i1 > i0:
            energy[i] = np.sqrt(np.mean(x[i0:i1] ** 2))
    e95 = float(np.percentile(energy, 95))
    energy = np.clip(energy / e95, 0.0, 1.0) if e95 > 0 else energy

    # band energies from the same STFT
    freqs = np.fft.rfftfreq(1024, 1.0 / sr)
    def band(masksel):
        b = mag[:, masksel].mean(axis=1)
        n95 = float(np.percentile(b, 95))
        b = np.clip(b / n95, 0.0, 1.0) if n95 > 0 else b * 0.0
        return np.interp(t_f, t_mag, b, left=b[0], right=b[-1])

    bass = band((freqs >= 25) & (freqs < 120))
    mid = band((freqs >= 120) & (freqs < 2000))
    high = band((freqs >= 2000) & (freqs < 9000))
    bass = smooth_env(bass, rise=0.05, fall=0.30)
    mid = smooth_env(mid, rise=0.05, fall=0.30)
    high = smooth_env(high, rise=0.05, fall=0.30)

    # new pattern every 8 beats (2 bars @ 4/4)
    flags = np.zeros(nframes, dtype=np.uint32)
    for j in range(0, beats.size, 8):
        idx = int(round(beats[j] * fps))
        if 0 <= idx < nframes:
            flags[idx] |= FLAG_NEW_PATTERN
    flags[0] |= FLAG_NEW_PATTERN

    sync = {
        "onset": onset.astype(np.float32),
        "beat": beat_env.astype(np.float32),
        "energy": energy.astype(np.float32),
        "bass": np.clip(bass, 0, 1).astype(np.float32),
        "mid": np.clip(mid, 0, 1).astype(np.float32),
        "high": np.clip(high, 0, 1).astype(np.float32),
        "flags": flags,
    }
    return sync, bpm, period, first_beat, int(beats.size)


def write_sync(path, sync, meta):
    with open(path, "wb") as f:
        f.write(struct.pack(HDR_FMT, MAGIC,
                            meta["nframes"], meta["fps"],
                            meta["w"], meta["h"], meta["ss"], meta["seed"],
                            meta["bpm"], meta["period"],
                            meta["first_beat"], meta["start"]))
        n = meta["nframes"]
        for i in range(n):
            f.write(struct.pack(
                FRM_FMT,
                float(sync["onset"][i]), float(sync["beat"][i]),
                float(sync["energy"][i]), float(sync["bass"][i]),
                float(sync["mid"][i]), float(sync["high"][i]),
                int(sync["flags"][i])))


# ------------------------------------------------------------------ encoder

def probe_duration(path):
    out = subprocess.run(
        ["ffprobe", "-v", "error", "-show_entries", "format=duration",
         "-of", "default=nw=1:nk=1", path],
        check=True, capture_output=True).stdout.strip()
    return float(out)


def mux(raw_pipe, audio, out, start, dur, w, h, fps, crf):
    cmd = [
        "ffmpeg", "-y", "-v", "error",
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{w}x{h}",
        "-r", str(fps), "-i", "pipe:0",
        "-ss", f"{start:.3f}", "-t", f"{dur:.3f}", "-i", audio,
        "-map", "0:v:0", "-map", "1:a:0",
        "-c:v", "libx264", "-preset", "medium", "-crf", str(crf),
        "-pix_fmt", "yuv420p", "-profile:v", "high", "-level", "4.0",
        "-c:a", "aac", "-b:a", "192k", "-ar", "48000",
        "-movflags", "+faststart",
        "-t", f"{dur:.3f}",
        out,
    ]
    return subprocess.run(cmd, check=False, stdin=raw_pipe)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--audio", required=True)
    ap.add_argument("--hack", choices=sorted(RENDER_BINS), default="helix",
                    help="which xscreensaver hack to render")
    ap.add_argument("--out", default=None,
                    help="default: <hack>_story.mp4 or <hack>_story_full.mp4")
    ap.add_argument("--dur", default="30",
                    help="seconds, or 'full' for the entire track")
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--w", type=int, default=None,
                    help="default: 1080 (story) / 1920 (full)")
    ap.add_argument("--h", type=int, default=None,
                    help="default: 1920 (story) / 1080 (full)")
    ap.add_argument("--ss", type=int, default=2, help="supersample factor")
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--start", type=float, default=None,
                    help="audio start seconds (default: auto)")
    ap.add_argument("--crf", type=int, default=16)
    ap.add_argument("--sync", default=os.path.join(HERE, "sync.bin"))
    args = ap.parse_args()

    render_bin = RENDER_BINS[args.hack]
    if not os.path.exists(render_bin):
        sys.exit(f"error: {render_bin} missing - run `make` first")

    if str(args.dur).lower() == "full":
        dur = probe_duration(args.audio)
        full = True
    else:
        dur = float(args.dur)
        full = False

    # full track = 16:9 landscape; story = 9:16 portrait
    if args.w is None:
        args.w = 1920 if full else 1080
    if args.h is None:
        args.h = 1080 if full else 1920
    if args.out is None:
        args.out = os.path.join(
            HERE, f"{args.hack}_story_full.mp4" if full
            else f"{args.hack}_story.mp4")

    if args.w % 2 or args.h % 2:
        sys.exit("error: width/height must be even")
    fps = args.fps
    nframes = int(round(dur * fps))
    sr = 22050

    start = args.start
    if start is None:
        start = 0.0 if full else find_start(args.audio, dur)
    print(f"[1/4] audio start = {start:.2f}s  (dur {dur:.2f}s)")

    x = decode(args.audio, start, dur, sr)
    print(f"[2/4] decoded {x.size / sr:.2f}s @ {sr}Hz, analyzing beats...")
    sync, bpm, period, first_beat, nbeats = analyze(x, sr, fps, nframes, dur)
    npatterns = int(np.count_nonzero(sync["flags"] & FLAG_NEW_PATTERN))
    print(f"      bpm={bpm:.1f}  period={period:.3f}s  "
          f"first_beat={first_beat:.3f}s  beats={nbeats}  "
          f"pattern_changes={npatterns}")

    meta = dict(nframes=nframes, fps=fps, w=args.w, h=args.h,
                ss=args.ss, seed=args.seed, bpm=bpm, period=period,
                first_beat=first_beat, start=start)
    write_sync(args.sync, sync, meta)
    print(f"[3/4] wrote {args.sync} ({HDR_SIZE + nframes * FRM_SIZE} bytes), "
          f"rendering {nframes} frames...")

    rp = subprocess.Popen([render_bin, "--sync", args.sync],
                          stdout=subprocess.PIPE)
    mp = mux(rp.stdout, args.audio, args.out, start, dur,
             args.w, args.h, fps, args.crf)
    rp.stdout.close()
    rret = rp.wait()
    if mp.returncode != 0:
        sys.exit(f"error: ffmpeg exited {mp.returncode}")
    if rret != 0:
        sys.exit(f"error: render exited {rret}")

    size = os.path.getsize(args.out)
    print(f"[4/4] wrote {args.out}  ({size / 1e6:.1f} MB)")


if __name__ == "__main__":
    main()
