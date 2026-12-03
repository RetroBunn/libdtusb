#!/usr/bin/env python3
"""
compare.py - compare a recording of a real DECtalk USB with libdtusb output.

    python tools/compare.py RECORDING [--text-file demo.txt | --emulated emu.wav]
                            [--lang us|uk|cs|la|fr|de] [--save-emulated out.wav]

RECORDING is any file ffmpeg can read (or a WAV file). The emulated side is
either rendered from the demo text (through dtusb.dll / libdtusb.so) or given
as a WAV made earlier, e.g. with dtsay -o.

Reported:
  * speech duration and median pitch of both (voice / rate settings check);
  * the real unit's frequency response relative to the raw DAC samples, in
    1/3-octave bands normalised to 1 kHz:
      - "LTAS": long-term average spectrum ratio; works with any text,
      - "coherent": cross-spectrum of the aligned signals; needs the same
        text and settings, and also prints the coherence per band
        (near 1 = trustworthy);
  * the best-fitting low-shelf model of that response (--free-hp adds a
    high-pass).

The response includes everything after the DAC: codec tone controls, the
unit's analog stage and whatever was used to record it (a microphone and
speaker colour the result much more than a line/headphone connection).

Needs numpy and scipy; ffmpeg for non-WAV input.
"""
import argparse
import ctypes
import os
import shutil
import subprocess
import sys

import numpy as np
from scipy import signal
from scipy.io import wavfile

FS = 11025
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MODULES = {"us": "DTUUSENG.BIN", "uk": "DTUUKENG.BIN", "cs": "DTUCSPAN.BIN",
           "la": "DTULSPAN.BIN", "fr": "DTUFRNCH.BIN", "de": "DTUGERMN.BIN"}


# ---------------------------------------------------------------- loading

def load_audio(path):
    """mono float64 at FS"""
    rate = data = None
    try:
        rate, data = wavfile.read(path)
    except Exception:
        pass
    if data is None:
        ff = shutil.which("ffmpeg")
        if not ff:
            sys.exit(f"cannot read {path}: not a plain WAV file and ffmpeg is not installed")
        raw = subprocess.run([ff, "-v", "error", "-i", path, "-ac", "1", "-ar", "44100",
                              "-f", "f32le", "-"], capture_output=True, check=True).stdout
        rate, data = 44100, np.frombuffer(raw, dtype="<f4")
    data = np.asarray(data)
    if data.dtype.kind in "iu":
        data = data.astype(np.float64) / float(np.iinfo(data.dtype).max)
    data = data.astype(np.float64)
    if data.ndim == 2:  # use the louder channel rather than a sum (avoids phase cancellation)
        data = data[:, np.argmax(np.sqrt((data ** 2).mean(axis=0)))]
    if rate != FS:
        g = np.gcd(int(rate), FS)
        data = signal.resample_poly(data, FS // g, int(rate) // g)
    return data


def find_library(given):
    names = ["dtusb.dll"] if os.name == "nt" else ["libdtusb.so", "dtusb.so", "libdtusb.dylib"]
    dirs = [os.path.join(ROOT, "build", "cmake"), os.path.join(ROOT, "build"), ROOT]
    for c in ([given] if given else [os.path.join(d, n) for d in dirs for n in names]):
        if c and os.path.exists(c):
            return c
    sys.exit("dtusb shared library not found; build it or pass --lib")


def render_text(text_bytes, module, lib_path, flags=1):
    lib = ctypes.CDLL(lib_path)
    lib.dtusb_open.restype = ctypes.c_void_p
    lib.dtusb_open.argtypes = [ctypes.c_char_p, ctypes.c_uint]
    lib.dtusb_last_error.restype = ctypes.c_char_p
    lib.dtusb_write.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.dtusb_render.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int16), ctypes.c_size_t]
    lib.dtusb_render.restype = ctypes.c_size_t
    lib.dtusb_busy.argtypes = [ctypes.c_void_p]
    lib.dtusb_close.argtypes = [ctypes.c_void_p]
    d = lib.dtusb_open(module.encode(), flags)  # 1 = DTUSB_SKIP_GREETING, 2 = output filter
    if not d:
        sys.exit("dtusb_open failed: " + lib.dtusb_last_error().decode(errors="replace"))
    data = text_bytes + b"\x0b"
    lib.dtusb_write(d, data, len(data))
    chunk, out = 4096, []
    buf = (ctypes.c_int16 * chunk)()
    while True:
        lib.dtusb_render(d, buf, chunk)
        out.append(np.frombuffer(buf, dtype=np.int16).copy())
        if not lib.dtusb_busy(d) or len(out) * chunk > FS * 3600:
            break
    lib.dtusb_close(d)
    return np.concatenate(out).astype(np.float64) / 32768.0


# ---------------------------------------------------------------- analysis

def active_mask(x, frame=256, below_peak_db=40.0):
    """per-frame mask of frames carrying speech"""
    n = len(x) // frame
    e = (x[: n * frame].reshape(n, frame) ** 2).mean(axis=1) + 1e-20
    edb = 10 * np.log10(e)
    return edb > edb.max() - below_peak_db, frame


def ltas(x, nfft=1024):
    """average power spectrum over active frames"""
    mask, frame = active_mask(x)
    f, t, z = signal.stft(x, FS, window="hann", nperseg=nfft, noverlap=nfft * 3 // 4, boundary=None)
    p = np.abs(z) ** 2
    centres = (t * FS).astype(int) // frame
    keep = np.array([mask[min(c, len(mask) - 1)] for c in centres])
    return f, p[:, keep].mean(axis=1)


def median_f0(x):
    mask, frame = active_mask(x, frame=512, below_peak_db=25.0)
    lo, hi = FS // 400, FS // 60
    f0 = []
    for i in np.nonzero(mask)[0]:
        seg = x[i * frame:(i + 1) * frame]
        seg = seg - seg.mean()
        ac = np.correlate(seg, seg, "full")[frame - 1:]
        if ac[0] <= 0:
            continue
        ac = ac / ac[0]
        k = lo + int(np.argmax(ac[lo:hi]))
        if ac[k] > 0.5:  # clearly voiced
            f0.append(FS / k)
    return float(np.median(f0)) if f0 else float("nan"), len(f0)


def speech_seconds(x):
    mask, frame = active_mask(x)
    return mask.sum() * frame / FS


def align(ref, emu):
    """lag (in samples) of emu inside ref, from envelope cross-correlation"""
    def env(v):
        return signal.resample_poly(np.abs(v), 1, 16)
    a, b = env(ref), env(emu)
    c = signal.fftconvolve(a, b[::-1], mode="full")
    return (int(np.argmax(c)) - (len(b) - 1)) * 16


def block_lags(ref, emu, lag0, block, win):
    """(emu position, lag, peak correlation) of each speech block"""
    out = []
    for s in range(0, len(emu) - block, block // 2):
        e = emu[s:s + block]
        if np.sqrt((e ** 2).mean()) < 1e-3:
            continue
        r0 = s + lag0 - win
        if r0 < 0 or r0 + block + 2 * win > len(ref):
            continue
        r = ref[r0:r0 + block + 2 * win]
        c = signal.correlate(r, e, mode="valid")
        k = int(np.argmax(np.abs(c)))
        norm = np.sqrt((e ** 2).sum() * (r[k:k + block] ** 2).sum()) + 1e-30
        frac = 0.0
        if 0 < k < len(c) - 1:  # parabolic refinement of the peak
            y0, y1, y2 = np.abs(c[k - 1:k + 2])
            den = y0 - 2 * y1 + y2
            if den < 0:
                frac = float(np.clip(0.5 * (y0 - y2) / den, -0.5, 0.5))
        out.append((s, lag0 - win + k + frac, abs(c[k]) / norm))
    return out


def take(x, start, n):
    """x[start:start+n] for a fractional start (band-limited shift)"""
    i = int(np.floor(start))
    frac = start - i
    pad = 16
    seg = x[max(i - pad, 0):i + n + pad]
    if i - pad < 0:
        seg = np.concatenate([np.zeros(pad - i), seg])
    if len(seg) < n + 2 * pad:
        seg = np.concatenate([seg, np.zeros(n + 2 * pad - len(seg))])
    if frac:
        spec = np.fft.rfft(seg)
        spec *= np.exp(2j * np.pi * np.fft.rfftfreq(len(seg)) * frac)
        seg = np.fft.irfft(spec, len(seg))
    return seg[pad:pad + n]


def remove_drift(ref, emu):
    """resample `ref` so its time base matches `emu`. The unit's sample clock
    (96 MHz / 34 / 256 = 11029.4 Hz) and the recorder's clock differ slightly,
    which slowly shifts the alignment. Returns (ref, speed ratio) or None."""
    lag0 = align(ref, emu)
    pts = [p for p in block_lags(ref, emu, lag0, FS, 400) if p[2] > 0.3]
    if len(pts) < 4:
        return None
    s = np.array([p[0] for p in pts], float)
    lag = np.array([p[1] for p in pts], float)
    slope, icept = np.polyfit(s, lag, 1)
    resid = np.abs(lag - (slope * s + icept))
    keep = resid < max(3 * np.median(resid), 2)
    slope, icept = np.polyfit(s[keep], lag[keep], 1)
    ratio = 1 + slope  # ref advances `ratio` samples per emulator sample
    if abs(slope) > 1e-6:
        ref = signal.resample(ref, int(round(len(ref) / ratio)))
    return ref, ratio


def coherent_response(ref, emu, nfft=4096, block=2 * FS):
    """cross-spectral estimate of H = ref/emu after drift removal and
    per-block re-alignment"""
    d = remove_drift(ref, emu)
    if d is None:
        return None
    ref, ratio = d
    lag0 = align(ref, emu)
    pts = [p for p in block_lags(ref, emu, lag0, FS, 64) if p[2] > 0.3]
    if pts:  # envelope alignment is coarse; use the waveform lags
        lag0 = int(round(np.median([p[1] for p in pts])))
    pxy = np.zeros(nfft // 2 + 1, complex)
    pxx = np.zeros(nfft // 2 + 1)
    pyy = np.zeros(nfft // 2 + 1)
    used = 0
    for s, lag, _ in block_lags(ref, emu, lag0, block, 32):
        e = emu[s:s + block]
        rr = take(ref, s + lag, block)
        f, sxy = signal.csd(e, rr, FS, nperseg=nfft)
        _, sxx = signal.welch(e, FS, nperseg=nfft)
        _, syy = signal.welch(rr, FS, nperseg=nfft)
        pxy += sxy
        pxx += sxx
        pyy += syy
        used += 1
    if not used:
        return None
    f = np.fft.rfftfreq(nfft, 1 / FS)
    h = np.abs(pxy) / (pxx + 1e-30)
    coh = np.abs(pxy) ** 2 / (pxx * pyy + 1e-30)
    return f, h ** 2, coh, used, lag0, ratio


BANDS = [63, 80, 100, 125, 160, 200, 250, 315, 400, 500, 630, 800, 1000, 1250, 1600,
         2000, 2500, 3150, 4000, 5000]


def to_bands(f, power_ratio, weight=None):
    out = []
    for fc in BANDS:
        sel = (f >= fc / 2 ** (1 / 6)) & (f < fc * 2 ** (1 / 6))
        if not sel.any():
            out.append(np.nan)
            continue
        out.append(float(np.average(power_ratio[sel], weights=None if weight is None else weight[sel])))
    out = 10 * np.log10(np.maximum(np.array(out), 1e-20))
    return out - out[BANDS.index(1000)]


def model_db(f, hp, g, fc):
    """1st-order high-pass at hp, plus a 1st-order low shelf of g dB
    (half-gain point fc), normalised to 0 dB at 1 kHz"""
    def h(x):
        s = 1j * x
        a = 10 ** (g / 20)
        return (s / (s + hp)) * (s + fc * np.sqrt(a)) / (s + fc / np.sqrt(a))
    return 20 * np.log10(np.abs(h(f)) / np.abs(h(1000.0)))


def fit(bands_db, free_hp=False):
    f = np.array(BANDS, float)
    ok = np.isfinite(bands_db) & (f >= 80) & (f <= 4000)
    best = None
    for hp in (np.geomspace(20, 400, 40) if free_hp else [0.0]):
        for g in np.arange(-20, 20.01, 0.25):
            for fc in np.geomspace(40, 1500, 50):
                err = np.mean((model_db(f[ok], hp, g, fc) - bands_db[ok]) ** 2)
                if best is None or err < best[0]:
                    best = (err, hp, g, fc)
    return best


# ---------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("recording")
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--text-file", help="demo text (UTF-8 or Latin-1); sent to the emulator as Latin-1")
    src.add_argument("--emulated", help="WAV already rendered by the emulator")
    ap.add_argument("--lang", default="us", choices=sorted(MODULES))
    ap.add_argument("--firmware-dir", default=os.environ.get("DTUSB_FIRMWARE") or ".",
                    help="folder with the speech modules (default: $DTUSB_FIRMWARE, else the current directory)")
    ap.add_argument("--lib", help="path to dtusb.dll / libdtusb.so")
    ap.add_argument("--save-emulated", help="write the rendered emulator audio to this WAV")
    ap.add_argument("--filter", action="store_true", help="render with the output filter on (should then measure flat)")
    ap.add_argument("--free-hp", action="store_true",
                    help="also fit a first-order high-pass (default: low shelf only)")
    a = ap.parse_args()

    ref = load_audio(a.recording)
    if a.emulated:
        emu = load_audio(a.emulated)
    else:
        raw = open(a.text_file, "rb").read()
        try:
            text = raw.decode("utf-8-sig")
        except UnicodeDecodeError:
            text = raw.decode("latin-1")
        emu = render_text(text.encode("latin-1", errors="replace"),
                          os.path.join(a.firmware_dir, MODULES[a.lang]), find_library(a.lib), 1 | (2 if a.filter else 0))
        if a.save_emulated:
            wavfile.write(a.save_emulated, FS, (np.clip(emu, -1, 1) * 32767).astype(np.int16))

    print(f"{'':22}{'recording':>12}{'emulator':>12}")
    print(f"{'length (s)':22}{len(ref) / FS:12.2f}{len(emu) / FS:12.2f}")
    print(f"{'speech (s)':22}{speech_seconds(ref):12.2f}{speech_seconds(emu):12.2f}")
    fr, nr = median_f0(ref)
    fe, ne = median_f0(emu)
    print(f"{'median pitch (Hz)':22}{fr:12.1f}{fe:12.1f}   ({nr} / {ne} voiced frames)")
    peak = 20 * np.log10(np.abs(ref).max() + 1e-12)
    print(f"{'recording peak (dBFS)':22}{peak:12.1f}" + ("   (clipping likely)" if peak > -0.1 else ""))

    f, lr = ltas(ref)
    _, le = ltas(emu)
    l_db = to_bands(f, lr / (le + 1e-30))
    coh = coherent_response(ref, emu)
    usable = False
    if coh is not None:
        fc_, h2, cf, used, lag0, ratio = coh
        c_db = to_bands(fc_, h2)
        c_coh = [float(np.mean(cf[(fc_ >= b / 2 ** (1 / 6)) & (fc_ < b * 2 ** (1 / 6))])) for b in BANDS]
        usable = np.median([c_coh[i] for i, b in enumerate(BANDS) if 200 <= b <= 3000]) > 0.5
    if usable:
        print(f"\nsame speech found: starts {lag0 / FS:+.3f} s into the recording; {used} blocks")
        print(f"unit's sample clock vs 11025 Hz, as seen by the recorder: {(1 / ratio - 1) * 1e6:+.0f} ppm "
              f"(nominal hardware rate 11029.4 Hz = +399 ppm)")
    else:
        print("\nthe recording does not line up with the emulator output (different text or "
              "settings?), so only the LTAS column is available")

    print("\nresponse of the real unit relative to the emulator (dB, 0 at 1 kHz)")
    print(f"{'band (Hz)':>10}{'LTAS':>8}" + (f"{'coherent':>10}{'coherence':>11}" if usable else ""))
    for i, b in enumerate(BANDS):
        line = f"{b:10d}{l_db[i]:8.1f}"
        if usable:
            line += f"{c_db[i]:10.1f}{c_coh[i]:11.2f}"
        print(line)

    for name, curve in (("LTAS", l_db),) + ((("coherent", c_db),) if usable else ()):
        err, hp, g, fcs = fit(curve, a.free_hp)
        print(f"best fit ({name}): " + (f"high-pass {hp:.0f} Hz, " if hp else "") + f"low shelf {g:+.1f} dB, half-gain at ~{fcs:.0f} Hz "
              f"(rms error {np.sqrt(err):.1f} dB)")


if __name__ == "__main__":
    main()
