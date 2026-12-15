"""Test files for the MP3 decoder (user/lib/audio/src/mp3.c): MP3 streams made on this PC from synthetic signals, ID3 tags, cover pictures, the WAV files
the guest's `play -w` writes. Shared by tests/host/test_mp3.py (WSL), tests/host/mp3_reference_check.py (Windows) and tests/case_mp3.py (QEMU).

Streams come from two places: Windows' own MP3 encoder (Media Foundation through tests/host/mp3_mf.ps1; Windows only, cached under build/mp3-cache so that
the QEMU tests do not need it twice), and tests/host/mp3gen.py, a Layer III *writer* of this project (no psychoacoustics: it puts chosen quantized
values into valid frames, which is what the tests of paths no encoder takes need). No MP3 file is kept in the tree.
"""
import hashlib
import os
import struct
import subprocess
import sys
import wave
import zlib
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
CACHE = ROOT / "build" / "mp3-cache"


# ------------------------------------------------------------------------------------------------------------- signals

def signal(kind, rate, seconds, channels, seed=1):
    """A test signal as float64 samples (n, channels) in [-1, 1] (the same kinds as mp3_reference_check.py)."""
    n = int(rate * seconds)
    t = np.arange(n) / rate
    rng = np.random.default_rng(seed)
    if kind == "sine":
        x = np.stack([0.5 * np.sin(2 * np.pi * 1000 * t), 0.3 * np.sin(2 * np.pi * 440 * t)], 1)
    elif kind == "sweep":
        f0, f1 = 30.0, 0.45 * rate
        k = np.log(f1 / f0) / seconds
        ph = 2 * np.pi * f0 * (np.exp(k * t) - 1) / k
        x = np.stack([0.5 * np.sin(ph), 0.4 * np.sin(ph - 0.7)], 1)
    elif kind == "noise":
        x = rng.normal(0, 0.15, (n, 2))
    elif kind == "noisecorr":
        v = rng.normal(0, 0.15, n)
        x = np.stack([v, 0.7 * v + 0.05 * rng.normal(0, 0.15, n)], 1)
    elif kind == "silence":
        x = np.zeros((n, 2))
    elif kind == "clicks":
        x = np.stack([0.02 * np.sin(2 * np.pi * 300 * t)] * 2, 1)
        for start in range(int(0.1 * rate), n, int(0.25 * rate)):
            b = rng.normal(0, 0.4, (min(int(0.003 * rate), n - start), 2))
            x[start:start + len(b)] += b
    elif kind == "square":
        x = np.stack([0.4 * np.sign(np.sin(2 * np.pi * 220 * t)), 0.4 * np.sign(np.sin(2 * np.pi * 330 * t))], 1)
    elif kind == "loud":
        x = np.stack([0.97 * np.sin(2 * np.pi * 150 * t), 0.97 * np.sin(2 * np.pi * 150 * t + 1)], 1) + rng.normal(0, 0.02, (n, 2))
    elif kind == "chord":
        v = sum(np.sin(2 * np.pi * f * t) for f in (261.6, 329.6, 392.0, 523.3)) * (0.6 + 0.4 * np.sin(2 * np.pi * 3 * t)) * 0.15
        x = np.stack([v, np.roll(v, 37) * 0.8], 1)
    elif kind == "music":                                          # tones that change every quarter of a second, some noise: what a song might be
        v = np.zeros(n)
        for i, start in enumerate(range(0, n, max(1, rate // 4))):
            f = 220 * 2 ** (((i * 5) % 12) / 12)
            seg = slice(start, min(n, start + rate // 4))
            v[seg] = 0.3 * np.sin(2 * np.pi * f * t[seg]) * np.exp(-3 * (t[seg] - t[start]))
        v += rng.normal(0, 0.01, n)
        x = np.stack([v, np.roll(v, 101)], 1)
    else:
        raise ValueError(kind)
    return np.clip(x, -1, 1)[:, :channels]


def write_wav(path, x, rate):
    ints = np.clip(np.round(x * 32767), -32768, 32767).astype("<i2")
    with wave.open(str(path), "wb") as w:
        w.setnchannels(x.shape[1])
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(ints.tobytes())


# --------------------------------------------------------------------------------------------------- Windows' encoder

def windows_encode(kind, rate, channels, bitrate, seconds=3.0, seed=1):
    """An MP3 made by Windows' encoder from signal(kind, ...), cached in build/mp3-cache. Returns the bytes. Windows only."""
    CACHE.mkdir(parents=True, exist_ok=True)
    name = f"{kind}-{rate}-{channels}-{bitrate}-{seconds:g}-{seed}"
    mp3 = CACHE / f"{name}.mp3"
    if not mp3.exists():
        wav = CACHE / f"{name}.wav"
        write_wav(wav, signal(kind, rate, seconds, channels, seed), rate)
        r = subprocess.run(["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(HERE / "mp3_mf.ps1"), "-Encode", "-Wav", str(wav), "-Out", str(mp3),
                            "-Bitrate", str(bitrate), "-Rate", str(rate), "-Channels", str(channels)], capture_output=True, text=True)
        if r.returncode or not mp3.exists():
            raise RuntimeError(f"Windows could not encode {name}: {r.stdout}{r.stderr}")
        wav.unlink()
    return mp3.read_bytes()


def strip_id3v2(data):
    """The bytes after the ID3v2 tag(s) at the start (Windows' encoder writes one)."""
    while data[:3] == b"ID3" and len(data) >= 10:
        size = (data[6] & 0x7F) << 21 | (data[7] & 0x7F) << 14 | (data[8] & 0x7F) << 7 | (data[9] & 0x7F)
        data = data[10 + size + (10 if data[5] & 0x10 else 0):]
    return data


# ------------------------------------------------------------------------------------------------------------- frames

BITRATES = {(0, 3): [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320], (1, 3): [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160]}
RATES = [[44100, 48000, 32000], [22050, 24000, 16000], [11025, 12000, 8000]]


def parse_header(b):
    """(lsf, rate, bitrate kbit/s, padding, channels, frame size, crc) of a Layer III header, or None."""
    if len(b) < 4 or b[0] != 0xFF or (b[1] & 0xE0) != 0xE0:
        return None
    ver, lay, bri, sri = (b[1] >> 3) & 3, (b[1] >> 1) & 3, b[2] >> 4, (b[2] >> 2) & 3
    if ver == 1 or lay != 1 or bri in (0, 15) or sri == 3:
        return None
    lsf = ver != 3
    rate = RATES[0 if ver == 3 else 1 if ver == 2 else 2][sri]
    br = BITRATES[(1 if lsf else 0, 3)][bri]
    pad = (b[2] >> 1) & 1
    ch = 1 if (b[3] >> 6) == 3 else 2
    size = (72000 if lsf else 144000) * br // rate + pad
    return lsf, rate, br, pad, ch, size, not (b[1] & 1)


def frames(data):
    """[(offset, size)] of the frames of a stream that starts with a frame (tags stripped)."""
    out, at = [], 0
    while at + 4 <= len(data):
        h = parse_header(data[at:at + 4])
        if not h or at + h[5] > len(data):
            break
        out.append((at, h[5]))
        at += h[5]
    return out


# ---------------------------------------------------------------------------------------------------------- ID3 tags

def syncsafe(n):
    return bytes([(n >> 21) & 0x7F, (n >> 14) & 0x7F, (n >> 7) & 0x7F, n & 0x7F])


def unsynchronise(b):
    """ID3v2 unsynchronisation: a 0x00 after every 0xFF that is followed by 0xE0 or more or by 0x00 (and after a final 0xFF)."""
    out = bytearray()
    for i, c in enumerate(b):
        out.append(c)
        if c == 0xFF and (i + 1 == len(b) or b[i + 1] >= 0xE0 or b[i + 1] == 0):
            out.append(0)
    return bytes(out)


def text_payload(text, enc):
    if enc == 0:
        return b"\x00" + text.encode("latin-1")
    if enc == 1:
        return b"\x01" + b"\xff\xfe" + text.encode("utf-16-le")
    if enc == 2:
        return b"\x02" + text.encode("utf-16-be")
    return b"\x03" + text.encode("utf-8")


def apic_payload(picture, mime="image/png", ptype=3, desc="cover", enc=0, v22=False):
    head = bytes([enc])
    head += (b"PNG" if mime == "image/png" else b"JPG") if v22 else mime.encode("latin-1") + b"\x00"
    head += bytes([ptype])
    head += (desc.encode("utf-16-le") + b"\x00\x00") if enc in (1, 2) else desc.encode("latin-1") + b"\x00"
    return head + picture


def id3v2(frames_, version=3, unsync=False, extended=False, footer=False, padding=64, frame_unsync=()):
    """An ID3v2 tag of `version` (2, 3, 4) holding frames [(id, payload)]. unsync: the v2.3 whole-tag unsynchronisation (or, in v2.4, every frame's);
    frame_unsync: ids of v2.4 frames that are unsynchronised by themselves."""
    body = b""
    for fid, payload in frames_:
        if version == 2:
            body += fid.encode() + len(payload).to_bytes(3, "big") + payload
        elif version == 3:
            body += fid.encode() + len(payload).to_bytes(4, "big") + b"\x00\x00" + payload
        else:
            flags = 0
            if unsync or fid in frame_unsync:
                payload = unsynchronise(payload)
                flags |= 0x0002
            body += fid.encode() + syncsafe(len(payload)) + flags.to_bytes(2, "big") + payload
    if extended and version == 3:
        body = (6).to_bytes(4, "big") + b"\x00\x00" + (0).to_bytes(4, "big") + body
    if extended and version == 4:
        body = syncsafe(6) + b"\x01\x00" + body
    if unsync and version < 4:
        body = unsynchronise(body)
    body += bytes(0 if footer else padding)
    flags = (0x80 if unsync else 0) | (0x40 if extended else 0) | (0x10 if footer and version == 4 else 0)
    tag = b"ID3" + bytes([version, 0, flags]) + syncsafe(len(body)) + body
    if footer and version == 4:
        tag += b"3DI" + bytes([version, 0, flags]) + syncsafe(len(body))
    return tag


def id3v1(title="", artist="", album="", year="", comment="", track=None, genre=255):
    def f(s, n):
        return s.encode("latin-1")[:n].ljust(n, b"\x00")
    c = f(comment, 28) + b"\x00" + bytes([track]) if track is not None else f(comment, 30)
    return b"TAG" + f(title, 30) + f(artist, 30) + f(album, 30) + f(year, 4) + c + bytes([genre])


def ape_tag(items=(("Title", "ape title"),)):
    """An APEv2 tag with a header and a footer (what some taggers put before the ID3v1 tag)."""
    body = b""
    for k, v in items:
        val = v.encode()
        body += len(val).to_bytes(4, "little") + (0).to_bytes(4, "little") + k.encode() + b"\x00" + val
    size = len(body) + 32
    def block(is_header):
        flags = 0x80000000 | (0x20000000 if is_header else 0) | 0x40000000 if is_header else 0x80000000
        return b"APETAGEX" + (2000).to_bytes(4, "little") + size.to_bytes(4, "little") + len(items).to_bytes(4, "little") + flags.to_bytes(4, "little") + bytes(8)
    return block(True) + body + block(False)


# -------------------------------------------------------------------------------------------------------------- PNG

def png(w, h, pixel):
    """A small RGB PNG; pixel(x, y) -> (r, g, b)."""
    raw = b"".join(b"\x00" + bytes(c for x in range(w) for c in pixel(x, y)) for y in range(h))
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")


def cover_png(size=120):
    """A cover that a screenshot can find: a red field with a blue square in the middle."""
    def px(x, y):
        inner = size // 4 <= x < 3 * size // 4 and size // 4 <= y < 3 * size // 4
        return (30, 60, 220) if inner else (220, 40, 40)
    return png(size, size, px)


# -------------------------------------------------------------------------------------------------------------- WAV

def wav_bytes(pcm16, rate, channels):
    """The WAV file afile_render_wav writes for 16-bit audio of one or two channels (plain WAVE_FORMAT_PCM, 44-byte header)."""
    data = np.asarray(pcm16, dtype="<i2").tobytes()
    block = channels * 2
    head = b"RIFF" + struct.pack("<I", 36 + len(data) + (len(data) & 1)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, channels, rate, rate * block, block, 16)
    return head + b"data" + struct.pack("<I", len(data)) + data + (b"\x00" if len(data) & 1 else b"")


def md5(b):
    return hashlib.md5(b).hexdigest()
