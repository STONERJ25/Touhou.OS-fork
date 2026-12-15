#!/usr/bin/env python3
"""The MP3 decoder (user/lib/audio/src/mp3.c) against Windows' own MP3 encoder and decoder (Windows only: PowerShell and Media Foundation, Windows 10 1607
or later; and WSL's Ubuntu with gcc, which builds the decoder as tests/host/mp3tool.c).

  python tests/host/mp3_reference_check.py              (about two minutes; everything it makes is under build/mp3-reference/)
  python tests/host/mp3_reference_check.py --keep       (reuse the MP3 files and Windows' decodes of an earlier run)

How the oracle works. Nothing on this PC decodes MP3 except Windows, and nothing may be downloaded, so:

  1. Synthetic signals (tones, sweeps, noise, silence, clicks that force short blocks, a square wave, near full scale, chords; mono and stereo; every
     sample rate of MPEG-1, MPEG-2 and MPEG-2.5) are written as WAV files.
  2. Windows encodes them (tests/host/mp3_mf.ps1 -EncodeList: Windows.Media.Transcoding with MediaEncodingProfile.CreateMp3, Media Foundation's MP3
     encoder) at several bit rates. Those are the MP3 files: made on this PC from signals made on this PC.
  3. Windows decodes them to 32-bit floating point (mp3_mf.ps1 -DecodeList: a Media Foundation source reader, the MP3 decoder MFT behind it).
  4. This decoder decodes them to floating point too (mp3tool decode --float, in WSL).
  5. The two are compared after aligning them (and after clipping this decoder's floating point output to full scale, as Windows' is): Windows' decoder leaves out the first 528 samples (the delay of the hybrid filterbank) and this one
     does not (it gives every sample of every frame, as the standard's decoder does, unless a LAME header says how much to cut), so the lag that
     gives the smallest difference is searched and must be 528. The RMS and the largest difference are reported in units of a 16-bit sample.

MP3 decoders are not bit-exact with each other: ISO/IEC 11172-4 measures a decoder by the RMS of its difference to the reference decoder (less than
2^-15/sqrt(12) of full scale, about 0.29 of a 16-bit step, for "full accuracy"; 2^-11/sqrt(12), about 4.6 steps, for "limited accuracy"). Windows'
decoder itself is not at full accuracy (the difference to this float decoder is white noise of about 0.4 of a step, the same on every kind of signal,
which is what a decoder that rounds to about 16 bits inside looks like), so the bound used here is: RMS below 1 step and no difference above 8 steps.
A wrong table entry, a wrong window, a wrong stereo rule shows up as differences of hundreds or thousands of steps.

The coverage line at the end (mp3tool stats) says which paths of the decoder and which Huffman code words these streams used.

Part 2 does the same with streams that no encoder makes: tests/host/mp3gen.py writes granules of chosen quantized values into valid frames, so every
code word of every one of the 29 Huffman tables is used (each table number once, with its own escape bits), and so are mixed blocks (MPEG-1 and MPEG-2),
scale factor selection information, CRC-protected frames, count1 table B, intensity stereo at every position (MPEG-1 and both scales of MPEG-2, with
the "illegal" positions), mid/side together with intensity stereo, preemphasis, scalefac_scale, subblock gains, a variable bit rate behind a Xing
frame, and a bit reservoir used to its limit. Windows' decoder reads them; the two decodes must agree the same way. The writer reads its tables from the decoder's own mp3tab.h, so where
both agree with Windows the tables are right.
"""
import random
import os
import subprocess
import sys
import wave
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import wslcap  # noqa: E402
sys.path.insert(0, str(HERE))
import mp3gen as mg  # noqa: E402

WORK = ROOT / "build" / "mp3-reference"
TOOL = ROOT / "build" / "host-mp3" / "mp3tool"
SOURCES = [HERE / "mp3tool.c", ROOT / "user/lib/audio/src/mp3.c", ROOT / "user/lib/audio/src/mp3tab.h", ROOT / "user/lib/audio/src/mp3stats.h",
           ROOT / "user/lib/audio/include/mp3.h"]
POWERSHELL = "powershell.exe"
RMS_LIMIT = 1.0
PEAK_LIMIT = 8.0
WINDOWS_LAG = 528


def wsl_path(p):
    p = Path(p).resolve()
    return f"/mnt/{p.drive[:1].lower()}/" + str(p)[3:].replace("\\", "/")


def wsl(cmd, timeout=900):
    r = wslcap.run(["sh", "-c", cmd], light=True, capture_output=True, text=True, timeout=timeout)
    return r


def build_tool():
    if TOOL.exists() and TOOL.stat().st_mtime >= max(s.stat().st_mtime for s in SOURCES):
        return
    TOOL.parent.mkdir(parents=True, exist_ok=True)
    r = wsl(f"cd {wsl_path(ROOT)} && gcc -O1 -g -DMP3_STATS -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Werror "
            f"-Wno-unused-parameter -Iuser/lib/audio/include tests/host/mp3tool.c user/lib/audio/src/mp3.c -o build/host-mp3/mp3tool")
    if r.returncode:
        raise SystemExit("cannot build the decoder tool:\n" + r.stdout + r.stderr)


# ------------------------------------------------------------------------------------------------------------ signals

def signal(kind, rate, seconds, channels, seed=1):
    """A test signal as float64 samples (n, channels) in [-1, 1]."""
    n = int(rate * seconds)
    t = np.arange(n) / rate
    rng = np.random.default_rng(seed)
    if kind == "sine":
        x = np.stack([0.5 * np.sin(2 * np.pi * 1000 * t), 0.3 * np.sin(2 * np.pi * 440 * t)], 1)
    elif kind == "sweep":                                           # logarithmic, 30 Hz to 0.45 of the rate, the right channel a little later
        f0, f1 = 30.0, 0.45 * rate
        k = np.log(f1 / f0) / seconds
        ph = 2 * np.pi * f0 * (np.exp(k * t) - 1) / k
        x = np.stack([0.5 * np.sin(ph), 0.4 * np.sin(ph - 0.7)], 1)
    elif kind == "noise":                                           # independent white noise in the two channels
        x = rng.normal(0, 0.15, (n, 2))
    elif kind == "noisecorr":                                       # one noise in both channels, a little quieter on the right: mid/side and intensity material
        v = rng.normal(0, 0.15, n)
        x = np.stack([v, 0.7 * v + 0.05 * rng.normal(0, 0.15, n)], 1)
    elif kind == "silence":
        x = np.zeros((n, 2))
    elif kind == "clicks":                                          # 3 ms bursts of noise four times a second over a quiet tone: short blocks
        x = np.stack([0.02 * np.sin(2 * np.pi * 300 * t)] * 2, 1)
        for start in range(int(0.1 * rate), n, int(0.25 * rate)):
            b = rng.normal(0, 0.4, (min(int(0.003 * rate), n - start), 2))
            x[start:start + len(b)] += b
    elif kind == "square":
        x = np.stack([0.4 * np.sign(np.sin(2 * np.pi * 220 * t)), 0.4 * np.sign(np.sin(2 * np.pi * 330 * t))], 1)
    elif kind == "loud":                                            # near full scale: the decoder's output has to be clipped, not wrapped
        x = np.stack([0.97 * np.sin(2 * np.pi * 150 * t), 0.97 * np.sin(2 * np.pi * 150 * t + 1)], 1) + rng.normal(0, 0.02, (n, 2))
    elif kind == "chord":                                           # a few tones with a slow tremolo, panned
        v = sum(np.sin(2 * np.pi * f * t) for f in (261.6, 329.6, 392.0, 523.3)) * (0.6 + 0.4 * np.sin(2 * np.pi * 3 * t)) * 0.15
        x = np.stack([v, np.roll(v, 37) * 0.8], 1)
    else:
        raise ValueError(kind)
    x = np.clip(x, -1, 1)
    return x[:, :channels]


def write_wav(path, x, rate):
    ints = np.clip(np.round(x * 32767), -32768, 32767).astype("<i2")
    with wave.open(str(path), "wb") as w:
        w.setnchannels(x.shape[1])
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(ints.tobytes())


# What Windows encodes: (signal, rate, channels, bit rate in bit/s). Windows picks the nearest bit rate it supports for the mode.
MATRIX = [(k, 44100, 2, 128000) for k in ("sine", "sweep", "noise", "noisecorr", "silence", "clicks", "square", "loud", "chord")] + [
    ("sweep", 44100, 1, 64000), ("clicks", 44100, 1, 96000), ("noise", 44100, 2, 320000), ("noise", 44100, 2, 32000), ("sweep", 44100, 2, 320000),
    ("chord", 44100, 2, 64000), ("noisecorr", 44100, 2, 64000),
    ("sweep", 48000, 2, 192000), ("clicks", 48000, 2, 256000), ("noise", 32000, 2, 96000), ("clicks", 32000, 1, 48000),
    ("sweep", 22050, 2, 64000), ("noise", 22050, 2, 128000), ("clicks", 24000, 2, 64000), ("noisecorr", 24000, 2, 32000), ("sweep", 16000, 1, 32000),
    ("noise", 16000, 2, 64000),
    ("sweep", 11025, 2, 32000), ("noise", 12000, 1, 32000), ("clicks", 8000, 1, 16000), ("sweep", 8000, 2, 16000),
]


def ps(*args):
    r = subprocess.run([POWERSHELL, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(HERE / "mp3_mf.ps1"), *map(str, args)],
                       capture_output=True, text=True)
    return r.returncode, (r.stdout + r.stderr)


def make_files(keep):
    """Writes the WAVs, has Windows encode and decode them. Returns [(name, info)]."""
    WORK.mkdir(parents=True, exist_ok=True)
    jobs, names = [], []
    for i, (kind, rate, ch, br) in enumerate(MATRIX):
        name = f"{i:02d}-{kind}-{rate}-{ch}ch-{br // 1000}k"
        names.append(name)
        mp3 = WORK / f"{name}.mp3"
        if keep and mp3.exists() and (WORK / f"{name}.mf.f32").exists():
            continue
        write_wav(WORK / f"{name}.wav", signal(kind, rate, 3.0, ch, seed=i + 1), rate)
        jobs.append(f"{WORK / (name + '.wav')}|{mp3}|{br}|{rate}|{ch}")
    if jobs:
        (WORK / "encode.txt").write_text("\n".join(jobs) + "\n")
        rc, out = ps("-EncodeList", WORK / "encode.txt")
        bad = [line for line in out.splitlines() if "FAILED" in line]
        if bad:
            raise SystemExit("Windows could not encode:\n" + "\n".join(bad))
        dec = [f"{WORK / (n + '.mp3')}|{WORK / (n + '.mf.f32')}" for n in names]
        (WORK / "decode.txt").write_text("\n".join(dec) + "\n")
        rc, out = ps("-DecodeList", WORK / "decode.txt", "-Float")
        bad = [line for line in out.splitlines() if "FAILED" in line]
        if bad:
            raise SystemExit("Windows could not decode:\n" + "\n".join(bad))
    return names


# ------------------------------------------------------------------------------------------------- part 2: generated streams

def gain_for(maxv, target=0.02):
    """A global gain that makes the largest line about `target` of full scale."""
    import math
    return max(0, min(255, int(round(210 + 4 * math.log2(target / max(1.0, maxv ** (4.0 / 3.0)))))))


def rand_sf(rng, bits):
    return rng.randrange(1 << bits) if bits else 0


def long_granule(rng, table, pairs, ones=40, sfc=None, preflag=0, sfscale=0, c1=0, block_type=0, target=0.02, lsf=False):
    v = mg.random_values(rng, table, pairs, ones_after=ones)
    if lsf:                                                                   # MPEG-2: four partitions of bands, each with its bit length
        sfc = rng.randrange(512) if sfc is None else sfc
        slen, row, _ = mg.lsf_slen(sfc, False)
        sf = []
        for p in range(4):
            sf += [rand_sf(rng, slen[p]) for _ in range(mg.NR_SFB[row][0][p])]
        sf = (sf + [0] * 22)[:22]
        preflag = 0
    else:
        sfc = rng.randrange(16) if sfc is None else sfc
        s1, s2 = mg.SLEN[0][sfc], mg.SLEN[1][sfc]
        sf = [rand_sf(rng, s1) if b < 11 else rand_sf(rng, s2) for b in range(21)] + [0]
    maxv = max(abs(x) for x in v) or 1
    return mg.Granule(values=v, global_gain=gain_for(maxv, target), scalefac_compress=sfc, tables=(table, table, table), region0=rng.randrange(8),
                      region1=rng.randrange(4), preflag=preflag, scalefac_scale=sfscale, count1table=c1, sf_long=sf, block_type=block_type,
                      subblock_gain=(0, 0, 0))


def short_values(rng, sri, table, mixed, lines=420):
    """Values in decoded order for a short (or mixed) block: random up to `lines`."""
    v = mg.random_values(rng, table, lines // 2)
    return v


def generated_corpus():
    """[(name, bytes)] of streams made by mp3gen.py."""
    rng = random.Random(2026)
    out = []
    # every code word of every table number: one frame per table, MPEG-1 mono 320 kbit/s; the second granule is the same table with small values
    frames = []
    for t in [1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15] + list(range(16, 32)):
        v, n = mg.every_word(t, rng)
        maxv = max(abs(x) for x in v)
        g0 = mg.Granule(values=v, global_gain=gain_for(maxv), tables=(t, t, t))
        g1 = long_granule(rng, t if t < 16 else 16, 100, ones=60, c1=1)
        frames.append([[g0], [g1]])
    out.append(("g-every-word-mono", mg.write_stream(frames, version=1, rate=44100, channels=1, bitrate=320)))
    # the same for MPEG-2 (one granule a frame), the small tables only (a granule of table 13's 256 pairs fits too)
    frames = []
    for t in [1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15, 16, 24]:
        v, n = mg.every_word(t, rng)
        frames.append([[mg.Granule(values=v, global_gain=gain_for(max(abs(x) for x in v)), tables=(t, t, t), scalefac_compress=rng.randrange(500))]])
    out.append(("g-every-word-lsf", mg.write_stream(frames, version=2, rate=22050, channels=1, bitrate=160)))
    # long blocks with random scale factors, preemphasis, scalefac_scale, both count1 tables, scfsi (MPEG-1 stereo)
    frames = []
    for f in range(24):
        grans = []
        for gr in range(2):
            ch = []
            for c in range(2):
                ch.append(long_granule(rng, rng.choice([7, 9, 13, 15, 17, 24, 26]), rng.randrange(20, 200), ones=rng.randrange(0, 120), preflag=rng.randrange(2),
                                       sfscale=rng.randrange(2), c1=rng.randrange(2)))
            grans.append(ch)
        for c in range(2):                                                    # granule 1 shares some scale factor groups (scfsi) with granule 0
            g0, g1 = grans[0][c], grans[1][c]
            g1.sfc = g0.sfc
            s1, s2 = mg.SLEN[0][g0.sfc], mg.SLEN[1][g0.sfc]
            g1.sf_long = [rand_sf(rng, s1) if b < 11 else rand_sf(rng, s2) for b in range(21)] + [0]
            for lo, hi, bit in ((0, 6, 8), (6, 11, 4), (11, 16, 2), (16, 21, 1)):
                if (f + c) & 1 or bit in (8, 1):
                    g1.sf_long[lo:hi] = g0.sf_long[lo:hi]
        frames.append(grans)

    def scfsi(f, c):
        return 0b1001 | (0b0110 if (f + c) & 1 else 0)
    out.append(("g-long-scfsi", mg.write_stream(frames, version=1, rate=48000, channels=2, bitrate=320, mode=0, scfsi=scfsi)))
    # CRC-protected frames, MPEG-1 and MPEG-2
    frames = [[[long_granule(rng, 15, 150)] for _ in range(2)] for _ in range(12)]
    out.append(("g-crc-mpeg1", mg.write_stream(frames, version=1, rate=32000, channels=1, bitrate=256, crc=True)))
    frames = [[[long_granule(rng, 13, 120, lsf=True)]] for _ in range(12)]
    out.append(("g-crc-mpeg2", mg.write_stream(frames, version=2, rate=24000, channels=1, bitrate=128, crc=True)))
    # short, start and stop blocks and mixed blocks with subblock gains and scale factors, MPEG-1 and MPEG-2 (mono)
    for version, rate, br, name in ((1, 44100, 320, "g-blocks-mpeg1"), (2, 22050, 160, "g-blocks-mpeg2"), (2, 11025, 160, "g-blocks-mpeg25")):
        frames = []
        seq = [0, 1, 2, 2, 3, 0, 1, 2, 3, 0, 1, 2, 2, 2, 3, 0]
        for f in range(len(seq) // (1 if version != 1 else 2)):
            grans = []
            for gr in range(1 if version != 1 else 2):
                bt = seq[(f * (1 if version != 1 else 2) + gr) % len(seq)]
                mixed = 1 if bt == 2 and f % 3 == 1 else 0
                if version == 2 and rate == 11025 and mixed:
                    mixed = 0                                                 # MPEG-2.5 8 kHz-style mixed blocks are not well defined: not at these rates either
                t = rng.choice([5, 9, 12, 15, 18])
                g = long_granule(rng, t, rng.randrange(30, 200), ones=40, lsf=version != 1, block_type=bt)
                g.mixed = mixed
                if bt == 2:
                    g.subblock_gain = (rng.randrange(8), rng.randrange(8), rng.randrange(8))
                    if version == 1:
                        s1, s2 = mg.SLEN[0][g.sfc], mg.SLEN[1][g.sfc]
                        g.sf_short = [[rand_sf(rng, s1 if sfb < 6 else s2) for _ in range(3)] for sfb in range(13)]
                        g.sf_long = [rand_sf(rng, s1) for _ in range(8)] + [0] * 14
                    for w in range(3):
                        g.sf_short[12][w] = 0
                    if version != 1:
                        g.sfc = rng.randrange(400)                            # partitions of 4 bit lengths: values up to 2^slen - 1 must fit
                        slen = mg.lsf_slen(g.sfc, False)[0]
                        g.sf_short = [[rand_sf(rng, min(slen)) if min(slen) else 0 for _ in range(3)] for _ in range(13)]
                        g.sf_long = [rand_sf(rng, min(slen)) if min(slen) else 0 for _ in range(8)] + [0] * 14
                grans.append([g])
            frames.append(grans)
        out.append((name, mg.write_stream(frames, version=version, rate=rate, channels=1, bitrate=br)))
    # intensity stereo (and mid/side with it), MPEG-1: the right channel ends early, its scale factors are the positions 0..7 (7: not intensity coded)
    for mode_ext, name in ((1, "g-is-mpeg1"), (3, "g-is-ms-mpeg1")):
        frames = []
        for f in range(16):
            grans = []
            for gr in range(2):
                bt = 2 if f % 4 == 3 else 0
                left = long_granule(rng, 15, 250, ones=60, block_type=bt)
                right = long_granule(rng, 9, rng.choice([0, 10, 40, 80]), ones=0, sfc=15 if bt == 0 else 13, block_type=bt)
                if bt == 0:
                    right.sf_long = [rng.randrange(8) for _ in range(21)] + [0]
                else:
                    right.subblock_gain = left.subblock_gain = (0, 1, 2)
                    right.sf_short = [[rng.randrange(8) for _ in range(3)] for _ in range(13)]
                    left.sf_short = [[rng.randrange(4) for _ in range(3)] for _ in range(13)]
                    left.sfc = right.sfc = 13
                    for g in (left, right):
                        for w in range(3):
                            g.sf_short[12][w] = 0
                grans.append([left, right])
            frames.append(grans)
        out.append((name, mg.write_stream(frames, version=1, rate=44100, channels=2, bitrate=320, mode=1, mode_ext=mode_ext)))
    # intensity stereo, MPEG-2: the right channel's 9-bit scalefac_compress carries intensity_scale and its own partitions
    frames = []
    for f in range(20):
        left = long_granule(rng, 13, 200, ones=40, lsf=True)
        rsfc = rng.choice([rng.randrange(0, 360), rng.randrange(360, 488), rng.randrange(488, 512)])
        right = long_granule(rng, 7, rng.choice([0, 15, 50]), ones=0, sfc=rsfc, lsf=True)
        slen_r, row, _ = mg.lsf_slen(rsfc, True)
        nr = mg.NR_SFB[row][0]
        vals = []
        for p in range(4):
            vals += [rng.randrange(1 << slen_r[p]) if slen_r[p] else 0 for _ in range(nr[p])]
        right.sf_long = (vals + [0] * 22)[:22]
        frames.append([[left, right]])
    out.append(("g-is-mpeg2", mg.write_stream(frames, version=2, rate=16000, channels=2, bitrate=160, mode=1, mode_ext=1)))
    # mixed blocks in every granule (the two lowest subbands long, the rest short), MPEG-1 stereo with mid/side and MPEG-2 mono; "same" uses one Huffman table
    # in both regions (so the place where region 1 starts does not matter), "diff" two tables (so it does)
    for version, rate, br, nch, tabs, name in ((1, 48000, 320, 2, (15, 15), "g-mixed-mpeg1-same"), (1, 44100, 320, 1, (15, 7), "g-mixed-mpeg1-diff"),
                                               (2, 24000, 160, 1, (13, 13), "g-mixed-mpeg2-same"), (2, 22050, 160, 1, (13, 6), "g-mixed-mpeg2-diff")):
        frames = []
        for f in range(10):
            grans = []
            for gr in range(1 if version != 1 else 2):
                chans = []
                for c in range(nch):
                    v = mg.random_values(rng, tabs[1], 90 if nch == 2 else 160)
                    for i in range(36):                                        # the long part with the first table's values
                        x = rng.randrange(mg.table_size(tabs[0]))
                        v[i] = -x if rng.random() < 0.5 else x
                    g = mg.Granule(values=v, global_gain=gain_for(15), block_type=2, mixed=1, tables=(tabs[0], tabs[1], 0),
                                   subblock_gain=(rng.randrange(4), rng.randrange(4), rng.randrange(4)))
                    if version == 1:
                        g.sfc = rng.randrange(16)
                        s1, s2 = mg.SLEN[0][g.sfc], mg.SLEN[1][g.sfc]
                        g.sf_long = [rand_sf(rng, s1) for _ in range(8)] + [0] * 14
                        g.sf_short = [[rand_sf(rng, s1 if sfb < 6 else s2) for _ in range(3)] for sfb in range(12)] + [[0, 0, 0]]
                    else:
                        g.sfc = rng.randrange(400)
                        slen, row, _ = mg.lsf_slen(g.sfc, False)
                        vals = []
                        for p in range(4):
                            vals += [rand_sf(rng, slen[p]) for _ in range(mg.NR_SFB[row][2][p])]
                        g.sf_long = vals[:6] + [0] * 16
                        rest = vals[6:]
                        g.sf_short = [[0, 0, 0] for _ in range(13)]
                        k = 0
                        for sfb in range(3, 12):
                            for w in range(3):
                                g.sf_short[sfb][w] = rest[k]
                                k += 1
                    chans.append(g)
                grans.append(chans)
            frames.append(grans)
        out.append((name, mg.write_stream(frames, version=version, rate=rate, channels=nch, bitrate=br, mode=1 if nch == 2 else None, mode_ext=2 if nch == 2 else 0)))
    # start and stop blocks with two Huffman tables, MPEG-2 (where long band 8, where region 1 starts, is not line 36)
    for rate, name in ((22050, "g-startstop-mpeg2"), (8000, "g-startstop-mpeg25")):
        frames = []
        for f in range(12):
            v = mg.random_values(rng, 6, 140)                                 # (values that both tables can code beyond line 36: where the switch is shows)
            for i in range(36):
                x = rng.randrange(16)
                v[i] = -x if rng.random() < 0.5 else x
            g = mg.Granule(values=v, global_gain=gain_for(15), block_type=1 if f % 2 else 3, tables=(13, 6, 0), scalefac_compress=0)
            frames.append([[g]])
        out.append((name, mg.write_stream(frames, version=2, rate=rate, channels=1, bitrate=160 if rate > 8000 else 64)))
    # variable bit rate: each frame at the bit rate its granules need (from 32 to 320 kbit/s), with a Xing header that gives the frame count
    frames, rates = [], []
    choices = [32, 48, 64, 96, 128, 160, 192, 256, 320]
    for f in range(24):
        pairs = rng.choice([4, 20, 60, 120, 200])
        grans = [[long_granule(rng, 13 if pairs > 20 else 5, pairs, ones=10)] for _ in range(2)]
        need = sum(len(mg._huffman(g[0], 0)[0].tobytes()) + 20 for g in grans) + 21
        rates.append(next(r for r in choices if mg.frame_size(1, 44100, r, 0) >= need) if need < mg.frame_size(1, 44100, 320, 0) else 320)
        frames.append(grans)
    out.append(("g-vbr-xing", mg.write_stream(frames, version=1, rate=44100, channels=1, bitrate=128, bitrate_fn=lambda f: rates[f], reservoir=False,
                                              info={"frames": 24, "delay": 0, "padding": 0, "tag": "Xing", "lame": "\x01\x01\x01\x01"})))
    # the reservoir at its limit: small frames, big granules (main_data_begin up to 511), with the padding bit on every third frame
    frames = []
    for f in range(30):
        g = long_granule(rng, 13 if f % 2 else 1, 30 if f % 3 else 200, ones=30)
        frames.append([[g], [long_granule(rng, 2, 10, ones=8)]])
    out.append(("g-reservoir", mg.write_stream(frames, version=1, rate=44100, channels=1, bitrate=128, pad_pattern=lambda f: 1 if f % 3 == 0 else 0)))
    return out


def compare(mine, theirs, channels):
    """Aligns the two decodes (theirs starts `lag` samples into mine) and returns (lag, rms, peak, n, over) in 16-bit steps. Windows clips its floating
    point output to [-1, 1] and mp3_read_float does not (mp3_read does, when it rounds to 16 bits), so this decoder's output is clipped the same way
    before the comparison; `over` is how many of its samples were beyond full scale."""
    a = mine.reshape(-1, channels).astype(np.float64)
    over = int((np.abs(a) > 1).sum())
    a = np.clip(a, -1, 1)
    b = theirs.reshape(-1, channels).astype(np.float64)
    best = None
    probe = min(len(b), 8192)
    for lag in range(0, min(2400, len(a))):
        n = min(len(a) - lag, probe)
        if n < probe:
            break
        e = a[lag:lag + n] - b[:n]
        r = float(np.sqrt((e * e).mean()))
        if best is None or r < best[0]:
            best = (r, lag)
    lag = best[1] if best else 0
    n = min(len(a) - lag, len(b))
    e = (a[lag:lag + n] - b[:n]) * 32768
    return lag, float(np.sqrt((e * e).mean())) if n else 0.0, float(np.abs(e).max()) if n else 0.0, n, over


def make_generated():
    """Writes the generated streams and has Windows decode them. Returns their names."""
    WORK.mkdir(parents=True, exist_ok=True)
    names = []
    for name, data in generated_corpus():
        (WORK / f"{name}.mp3").write_bytes(data)
        names.append(name)
    dec = [f"{WORK / (n + '.mp3')}|{WORK / (n + '.mf.f32')}" for n in names]
    (WORK / "decode-gen.txt").write_text("\n".join(dec) + "\n")
    rc, out = ps("-DecodeList", WORK / "decode-gen.txt", "-Float")
    bad = [line for line in out.splitlines() if "FAILED" in line]
    if bad:
        print("Windows could not decode:\n" + "\n".join(bad))
    return names


def main():
    keep = "--keep" in sys.argv
    build_tool()
    names = make_files(keep) + make_generated()
    # this decoder, every file in one WSL call
    script = " && ".join(f"{wsl_path(TOOL)} decode --float {wsl_path(WORK / (n + '.mp3'))} {wsl_path(WORK / (n + '.my.f32'))} > {wsl_path(WORK / (n + '.my.txt'))}"
                         for n in names)
    r = wsl(script)
    if r.returncode:
        raise SystemExit("the decoder failed:\n" + r.stdout + r.stderr)
    infos = {}
    r = wsl(" ; ".join(f"echo '== {n}'; {wsl_path(TOOL)} info {wsl_path(WORK / (n + '.mp3'))}" for n in names))
    cur = None
    for line in r.stdout.splitlines():
        if line.startswith("== "):
            cur = line[3:]
            infos[cur] = {}
        elif "=" in line and cur:
            k, v = line.split("=", 1)
            infos[cur][k] = v
    bad = 0
    print(f"{'file':34} {'MPEG':>4} {'mode':>12} {'kbit/s':>6} {'lag':>4} {'RMS':>7} {'peak':>6} {'samples':>8} {'>1.0':>5}  result")
    worst_rms = worst_peak = 0.0
    for n in names:
        inf = infos.get(n, {})
        ch = int(inf.get("channels", "2"))
        mine = np.fromfile(WORK / f"{n}.my.f32", "<f4")
        theirs = np.fromfile(WORK / f"{n}.mf.f32", "<f4")
        summary = (WORK / f"{n}.my.txt").read_text().strip()
        lag, rms, peak, cnt, over = compare(mine, theirs, ch)
        ok = lag == WINDOWS_LAG and rms < RMS_LIMIT and peak <= PEAK_LIMIT and "errors=0" in summary and cnt > 0
        if "silence" in n:
            ok = "errors=0" in summary and not np.any(mine) and not np.any(theirs)
            lag = WINDOWS_LAG
        bad += not ok
        worst_rms = max(worst_rms, rms)
        worst_peak = max(worst_peak, peak)
        ver = {"10": "1", "20": "2", "25": "2.5"}.get(inf.get("version", ""), "?")
        print(f"{n:34} {ver:>4} {inf.get('mode', '?'):>12} {inf.get('bitrate', '?'):>6} {lag:4d} {rms:7.3f} {peak:6.2f} {cnt:8d} {over:5d}  {'ok' if ok else 'BAD'}"
              + ("" if ok else f"   ({summary})"))
    r = wsl(f"{wsl_path(TOOL)} stats " + " ".join(wsl_path(WORK / (n + '.mp3')) for n in names))
    print("coverage of the decoder by these streams:")
    for line in r.stdout.splitlines():
        print("  " + line)
    print(f"{len(names)} files, {bad} bad; the largest RMS difference {worst_rms:.3f} and the largest single difference {worst_peak:.2f} of a 16-bit step")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
