"""Host tests of the MP3 decoder (user/lib/audio/src/mp3.c), without QEMU.

  python tools/hosttest.py discover -s tests/host -p "test_mp3.py"          (on Windows this runs in WSL's Ubuntu: it needs gcc)
  python tools/hosttest.py discover -s tests/host -p "test_mp3.py" -k Damage

The decoder is built for the host by tests/host/mp3tool.c with AddressSanitizer and UndefinedBehaviorSanitizer (build/host-mp3/mp3tool). The streams come
from tests/host/mp3gen.py, a Layer III writer of this project that puts chosen granules into valid frames (no MP3 file is kept in the tree), and, for the
class AgainstWindows, from Windows' own encoder: tests/host/mp3_reference_check.py (Windows) makes those and has Windows' decoder decode them into
build/mp3-reference; this class decodes them again here and compares (it is skipped when that directory is empty).

What is independent of the decoder here: the Huffman tables are checked as codes (every table a complete prefix code), the synthesis window against the
smoothness and symmetry of its prototype filter, the tag parsers against tags built byte by byte; seeking is checked against a full decode, damage against
the undamaged stream (a cut stream gives exactly the frames before the cut, junk between frames costs no sample, a damaged frame is silence of its own
length). A mutation fuzz shows that a damaged stream costs an error code and nothing worse.
"""
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import unittest
from fractions import Fraction
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))
import mp3files as mf  # noqa: E402
import mp3gen as mg  # noqa: E402

TOOL = ROOT / "build" / "host-mp3" / "mp3tool-hosttest"              # its own binary: mp3_reference_check.py and case_mp3.py build "mp3tool" from Windows
WORK = ROOT / "build" / "mp3-tests"
REFERENCE = ROOT / "build" / "mp3-reference"
SRC = ROOT / "user" / "lib" / "audio"
SOURCES = [HERE / "mp3tool.c", SRC / "src" / "mp3.c", SRC / "src" / "mp3tab.h", SRC / "src" / "mp3stats.h", SRC / "include" / "mp3.h"]
HAVE_GCC = shutil.which("gcc") is not None
ENV = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=0:exitcode=77", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
E_SYNC, E_CRC, E_FRAME, E_RESERVOIR, E_TRUNCATED, E_NOTMP3, E_UNSUPPORTED = -6, -7, -8, -9, -10, -3, -4


def build_tool():
    newest = max(p.stat().st_mtime for p in SOURCES)
    if TOOL.exists() and TOOL.stat().st_mtime >= newest:
        return
    TOOL.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["gcc", "-O1", "-g", "-DMP3_STATS", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Wall", "-Wextra", "-Werror",
           "-Wno-unused-parameter", "-I", str(SRC / "include"), str(HERE / "mp3tool.c"), str(SRC / "src" / "mp3.c"), "-o", str(TOOL)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("cannot build tests/host/mp3tool.c:\n" + r.stdout + r.stderr)


def tool(*args, timeout=600):
    r = subprocess.run([str(TOOL), *map(str, args)], capture_output=True, timeout=timeout, env=ENV)
    err = r.stderr.decode("utf-8", "replace")
    if r.returncode < 0 or r.returncode >= 77 or "runtime error" in err or "AddressSanitizer" in err or "LeakSanitizer" in err:
        raise AssertionError(f"mp3tool {' '.join(map(str, args))}: status {r.returncode}\n{err[-3000:]}")
    return r.returncode, r.stdout.decode("utf-8", "replace")


def write(name, data):
    WORK.mkdir(parents=True, exist_ok=True)
    p = WORK / name
    p.write_bytes(data)
    return p


def info(data, name="i.mp3"):
    status, text = tool("info", write(name, data))
    d = {}
    for line in text.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            d[k] = v
    return status, d


def decode(data, name="d.mp3", flt=False):
    """(int16 or float32 samples, interleaved; the summary dict; the error codes in order)"""
    p = write(name, data)
    out = WORK / (name + ".pcm")
    if out.exists():
        out.unlink()                                                                    # a file the decoder refuses leaves none
    status, text = tool("decode", *(["--float"] if flt else []), p, out)
    errors = [int(m) for m in re.findall(r"^error at=\d+ code=(-?\d+)", text, re.M)]
    last = [line for line in text.splitlines() if line.startswith("frames=")]
    summary = dict(w.split("=", 1) for w in last[-1].split()) if last else {}
    pcm = np.fromfile(out, "<f4" if flt else "<i2") if out.exists() else np.zeros(0)
    return pcm, summary, errors


# ------------------------------------------------------------------------------------------------------------------ streams

def stream(seed=1, frames=12, version=1, rate=44100, channels=2, bitrate=320, crc=False, info=None, mode=None, mode_ext=0, blocks=True):
    """A stream of random granules (the writer's), with long, start, short and stop blocks if `blocks`."""
    rng = random.Random(seed)
    lsf = version != 1
    out = []
    seq = [0, 0, 1, 2, 3, 0] if blocks else [0]
    for f in range(frames):
        grans = []
        for gr in range(1 if lsf else 2):
            bt = seq[(f * (1 if lsf else 2) + gr) % len(seq)]
            chans = []
            for c in range(channels):
                t = rng.choice([1, 5, 7, 9, 13, 15, 17, 24])
                v = mg.random_values(rng, t, rng.randrange(20, 110 if channels == 2 else 160), ones_after=rng.randrange(0, 60))
                g = mg.Granule(values=v, global_gain=150, block_type=bt, tables=(t, t, t), scalefac_compress=rng.randrange(400) if lsf else rng.randrange(16),
                               region0=rng.randrange(8), region1=rng.randrange(4), count1table=rng.randrange(2))
                if lsf:
                    g.sf_long = [0] * 22
                else:
                    s1, s2 = mg.SLEN[0][g.sfc], mg.SLEN[1][g.sfc]
                    g.sf_long = [rng.randrange(1 << s1) if s1 else 0 for _ in range(11)] + [rng.randrange(1 << s2) if s2 else 0 for _ in range(10)] + [0]
                    g.sf_short = [[rng.randrange(1 << (s1 if b < 6 else s2)) if (s1 if b < 6 else s2) else 0 for _ in range(3)] for b in range(12)] + [[0, 0, 0]]
                chans.append(g)
            grans.append(chans)
        out.append(grans)
    return mg.write_stream(out, version=version, rate=rate, channels=channels, bitrate=bitrate, crc=crc, info=info, mode=mode, mode_ext=mode_ext)


def silence(frames=6, version=1, rate=44100, channels=2, bitrate=128):
    z = mg.Granule()
    per = 1 if version != 1 else 2
    return mg.write_stream([[[z] * channels for _ in range(per)] for _ in range(frames)], version=version, rate=rate, channels=channels, bitrate=bitrate)


@unittest.skipUnless(HAVE_GCC, "needs gcc (run through tools/hosttest.py on Windows)")
class Mp3Case(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build_tool()


# ------------------------------------------------------------------------------------------------------------------ the tables

class Tables(unittest.TestCase):
    """The tables of mp3tab.h checked as what they are, without the decoder."""

    def test_huffman_tables_are_complete_prefix_codes(self):
        for name, words in mg.HUFF.items():
            n = len(words)
            self.assertIn(n, (4, 9, 16, 36, 64, 256), name)
            self.assertEqual(sum(Fraction(1, 2 ** ln) for ln, _ in words), 1, f"table {name}: the Kraft sum of a complete code is 1")
            codes = [format(c, f"0{ln}b") for ln, c in words]
            for (ln, c), s in zip(words, codes):
                self.assertLess(c, 1 << ln, name)
            srt = sorted(codes)
            for a, b in zip(srt, srt[1:]):
                self.assertFalse(b.startswith(a), f"table {name}: {a} is the beginning of {b}")

    def test_synthesis_window(self):
        src = (SRC / "src" / "mp3tab.h").read_text()
        d = [int(x) for x in re.findall(r"-?\d+", re.search(r"mp3_synth_window\[257\]\s*=\s*\{(.*?)\};", src, re.S).group(1))]
        self.assertEqual(len(d), 257)
        self.assertEqual((d[0], d[1], d[64], d[128], d[192], d[256]), (0, -1, 213, 2037, 6574, 75038))   # 11172-3 Table 3-B.3 times 65536
        h = [d[n] * (-1) ** (n // 64) for n in range(257)]                    # the prototype lowpass filter: smooth, symmetric around 256, peak there
        self.assertEqual(max(h), h[256])
        d3 = [h[n + 3] - 3 * h[n + 2] + 3 * h[n + 1] - h[n] for n in range(254)]
        self.assertLess(max(abs(x) for x in d3), 12, "a typo in the window shows as a spike in the third differences of the prototype")

    def test_band_tables(self):
        for i in range(9):
            lb, sb = mg.SFB_LONG[i], mg.SFB_SHORT[i]
            self.assertEqual((lb[0], lb[-1], len(lb)), (0, 576, 23))
            self.assertEqual((sb[0], sb[-1], len(sb)), (0, 192, 14))
            self.assertTrue(all(a < b for a, b in zip(lb, lb[1:])) and all(a < b for a, b in zip(sb, sb[1:])))
        self.assertEqual(mg.SFB_LONG[0][8], 36)
        self.assertEqual([mg.mixed_region1(i) for i in range(6)], [36, 36, 36, 48, 48, 48])


# ------------------------------------------------------------------------------------------------------------------ decoding

class Decoding(Mp3Case):
    def test_silence_is_silence(self):
        for version, rate, ch in ((1, 44100, 2), (2, 22050, 1), (2, 8000, 2)):
            pcm, s, errors = decode(silence(version=version, rate=rate, channels=ch, bitrate=128 if version == 1 else 64))
            spf = 1152 if version == 1 else 576
            self.assertEqual((errors, int(s["frames"])), ([], 6 * spf))
            self.assertFalse(np.any(pcm), "silence decodes to zeros")

    def test_every_code_word_of_every_table(self):
        rng = random.Random(3)
        frames = []
        for t in [1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15] + list(range(16, 32)):
            v, n = mg.every_word(t, rng)                                                # (big_values given: table 1's values would fit the count1 region)
            frames.append([[mg.Granule(values=v, global_gain=100, tables=(t, t, t), big_values=n)], [mg.Granule()]])
        _, s, errors = decode(mg.write_stream(frames, version=1, rate=44100, channels=1, bitrate=320))
        self.assertEqual(errors, [])
        status, text = tool("stats", WORK / "d.mp3")
        self.assertIn("words 1:4/4 2:9/9 3:9/9 5:16/16 6:16/16 7:36/36 8:36/36 9:36/36 10:64/64 11:64/64 12:64/64 13:256/256 15:256/256 16:256/256 24:256/256", text)

    def test_every_kind_of_stream_decodes_without_damage(self):
        for kw in (dict(), dict(crc=True), dict(version=2, rate=24000, bitrate=160), dict(version=2, rate=11025, bitrate=160, channels=1), dict(channels=1, bitrate=256),
                   dict(mode=1, mode_ext=2), dict(mode=2)):
            pcm, s, errors = decode(stream(**kw))
            self.assertEqual(errors, [], kw)

    def test_float_and_int16_agree(self):
        data = stream(seed=4)
        f, _, _ = decode(data, "f.mp3", flt=True)
        i, _, _ = decode(data, "i.mp3")
        want = np.clip(np.where(f >= 0, np.floor(f * 32768 + 0.5), -np.floor(-f * 32768 + 0.5)), -32768, 32767).astype(np.int16)
        self.assertTrue(np.array_equal(want, i), "mp3_read is mp3_read_float rounded to the nearest and clipped")

    def test_layer_1_2_and_free_format_are_refused(self):
        frame = bytearray(522)
        frame[0:4] = bytes([0xFF, 0xFD, 0x90, 0x00])                                       # MPEG-1 Layer II, 160 kbit/s at 44.1 kHz: 522 bytes
        status, d = info(bytes(frame) * 4)
        self.assertEqual((status, d.get("error")), (1, str(E_UNSUPPORTED)), d)
        frame[1] = 0xFB
        frame[2] = 0x00                                                                     # Layer III, free format
        status, d = info(bytes(frame) * 4)
        self.assertEqual((status, d.get("error")), (1, str(E_UNSUPPORTED)), d)
        for junk in (b"", b"hello world\n" * 30, bytes(random.Random(1).getrandbits(8) for _ in range(5000)), b"\xff\xfb\x90\x00" + bytes(100)):
            status, d = info(junk)
            self.assertEqual((status, d.get("error")), (1, str(E_NOTMP3)), junk[:20])


# ------------------------------------------------------------------------------------------------------------------ length

class Length(Mp3Case):
    def test_info_frame_with_lame_delay_and_padding(self):
        plain = stream(seed=5, frames=20)
        delay, padding = 576, 1100
        tagged = stream(seed=5, frames=20, info={"frames": 20, "delay": delay, "padding": padding})
        st, d = info(tagged)
        total = 20 * 1152 - delay - padding
        self.assertEqual((d["length_exact"], d["total_samples"], d["enc_delay"], d["enc_padding"], d["encoder"], d["frames"]),
                         ("1", str(total), str(delay), str(padding), "LAME3.100", "20"))
        a, sa, _ = decode(plain, "plain.mp3")
        b, sb, errors = decode(tagged, "tagged.mp3")
        self.assertEqual(errors, [])
        self.assertEqual(int(sb["frames"]), total)
        skip = (delay + 529) * 2
        self.assertTrue(np.array_equal(b, a[skip:skip + total * 2]), "the decoder's and the encoder's delay are cut at the start, the padding at the end")

    def test_xing_without_lame(self):
        data = stream(seed=6, frames=10, info={"frames": 10, "delay": 0, "padding": 0, "tag": "Xing", "lame": "\x01\x02\x03\x04"})
        st, d = info(data)
        self.assertEqual((d["length_exact"], d["total_samples"], d["vbr"], d["enc_delay"]), ("1", str(10 * 1152), "1", "0"))

    def test_vbri_header(self):
        data = bytearray(stream(seed=7, frames=8))
        first = bytearray(len(data[:417 + 1]))
        size = mf.parse_header(data[:4])[5]
        vbri = bytearray(size)
        vbri[0:4] = data[0:4]
        vbri[36:40] = b"VBRI"
        vbri[40:42] = (1).to_bytes(2, "big")
        vbri[46:50] = (len(data)).to_bytes(4, "big")
        vbri[50:54] = (8).to_bytes(4, "big")
        st, d = info(bytes(vbri) + bytes(data))
        self.assertEqual((d["length_exact"], d["frames"], d["encoder"], d["first_frame_offset"]), ("1", "8", "VBRI", "0"))
        _, s, errors = decode(bytes(vbri) + bytes(data))
        self.assertEqual((errors, s["frames"]), ([], str(8 * 1152)))

    def test_estimate_then_scan(self):
        data = mf.id3v2([("TIT2", mf.text_payload("x", 0))]) + stream(seed=8, frames=30) + mf.id3v1(title="t")
        st, d = info(data)
        self.assertEqual(d["length_exact"], "0")
        self.assertLess(abs(int(d["frames"]) - 30), 2, "the estimate from the size and the first frame's bit rate")
        st, text = tool("scan", WORK / "i.mp3")
        self.assertIn(f"frames=30 total_samples={30 * 1152} length_exact=1", text)


# ------------------------------------------------------------------------------------------------------------------ tags

class Tags(Mp3Case):
    BODY = None

    def body(self):
        if Tags.BODY is None:
            Tags.BODY = stream(seed=9, frames=6)
        return Tags.BODY

    def test_id3v23_text_encodings_and_picture(self):
        pic = mf.cover_png(20)
        tag = mf.id3v2([("TIT2", mf.text_payload("Ünicode títle ✓", 1)), ("TPE1", mf.text_payload("Artïst", 0)), ("TALB", mf.text_payload("Album", 1)),
                        ("TRCK", mf.text_payload("3/12", 0)), ("TYER", mf.text_payload("2026", 0)), ("TCON", mf.text_payload("(13)", 0)),
                        ("APIC", mf.apic_payload(pic, desc="front"))], version=3)
        data = tag + self.body()
        st, d = info(data)
        self.assertEqual((d["title"], d["artist"], d["album"], d["track"], d["date"], d["genre"], d["id3v2"]), ("Ünicode títle ✓", "Artïst", "Album", "3/12", "2026", "(13)", "3"))
        off, size = int(d["picture_offset"]), int(d["picture_size"])
        self.assertEqual((data[off:off + size], d["picture_mime"], d["picture_type"]), (pic, "image/png", "3"))
        self.assertEqual(int(d["first_frame_offset"]), len(tag))

    def test_id3v24_utf8_utf16be_footer_extended_and_frame_unsync(self):
        pic = b"\xff\xd8\xff\xe0" + bytes(range(256)) * 3 + b"\xff\xd9"                    # bytes that unsynchronisation changes
        tag = mf.id3v2([("TIT2", mf.text_payload("UTF-8 ✓ title", 3)), ("TPE1", mf.text_payload("Be artist", 2)), ("TALB", mf.text_payload("ÿÿ album", 0)),
                        ("APIC", mf.apic_payload(pic, mime="image/jpeg", ptype=0))], version=4, footer=True, extended=True, frame_unsync=("TALB", "APIC"))
        st, d = info(tag + self.body())
        self.assertEqual((d["title"], d["artist"], d["album"], d["id3v2"]), ("UTF-8 ✓ title", "Be artist", "ÿÿ album", "4"))
        self.assertEqual(d["picture_size"], "0", "an unsynchronised picture is not stored as it is: not given")
        st, d = info(mf.id3v2([("APIC", mf.apic_payload(pic, mime="image/jpeg", ptype=0))], version=4) + self.body())
        self.assertEqual((d["picture_size"], d["picture_mime"], d["picture_type"]), (str(len(pic)), "image/jpeg", "0"))

    def test_id3v23_whole_tag_unsynchronisation(self):
        tag = mf.id3v2([("TIT2", mf.text_payload("ÿ\u00ff title ÿ", 0)), ("APIC", mf.apic_payload(b"\xff\xd8\xff\xe0" + bytes(40)))], version=3, unsync=True)
        self.assertIn(b"\xff\x00", tag)
        st, d = info(tag + self.body())
        self.assertEqual((d["title"], d["picture_size"]), ("ÿÿ title ÿ", "0"))

    def test_id3v22(self):
        pic = mf.cover_png(8)
        tag = mf.id3v2([("TT2", mf.text_payload("Old title", 0)), ("TP1", mf.text_payload("Old artist", 1)), ("TAL", mf.text_payload("Old album", 0)),
                        ("TRK", mf.text_payload("7", 0)), ("TYE", mf.text_payload("1999", 0)), ("PIC", mf.apic_payload(pic, v22=True))], version=2)
        data = tag + self.body()
        st, d = info(data)
        self.assertEqual((d["title"], d["artist"], d["album"], d["track"], d["date"], d["id3v2"]), ("Old title", "Old artist", "Old album", "7", "1999", "2"))
        off, size = int(d["picture_offset"]), int(d["picture_size"])
        self.assertEqual((data[off:off + size], d["picture_mime"]), (pic, "image/png"))

    def test_id3v1_and_its_track(self):
        st, d = info(self.body() + mf.id3v1(title="One title", artist="One artist", album="One album", year="1997", track=5))
        self.assertEqual((d["title"], d["artist"], d["album"], d["date"], d["track"], d["id3v1"], d["id3v2"]), ("One title", "One artist", "One album", "1997", "5", "1", "0"))
        self.assertEqual(int(d["audio_end"]), len(self.body()))
        st, d = info(self.body() + mf.id3v1(title="Caf\xe9", comment="a comment of 30 characters!!!"))
        self.assertEqual((d["title"], d["track"]), ("Café", ""))

    def test_id3v2_wins_over_id3v1_and_the_first_v2_tag_wins(self):
        data = (mf.id3v2([("TIT2", mf.text_payload("first", 0))]) + mf.id3v2([("TIT2", mf.text_payload("second", 0)), ("TALB", mf.text_payload("second album", 0))])
                + self.body() + mf.id3v1(title="v1", artist="v1 artist"))
        st, d = info(data)
        self.assertEqual((d["title"], d["artist"], d["album"]), ("first", "v1 artist", ""))
        _, s, errors = decode(data)
        self.assertEqual(errors, [])

    def test_ape_tag_and_padding(self):
        body = self.body()
        data = mf.id3v2([("TIT2", mf.text_payload("t", 0))]) + bytes(300) + body + mf.ape_tag() + mf.id3v1(title="t1")
        st, d = info(data)
        self.assertEqual(int(d["audio_end"]), len(data) - 128 - len(mf.ape_tag()))
        a, _, _ = decode(body, "b.mp3")
        b, s, errors = decode(data, "t.mp3")
        self.assertEqual(errors, [])
        self.assertTrue(np.array_equal(a, b), "tags and padding around the frames change nothing in the audio")

    def test_hostile_tags(self):
        rng = random.Random(4)
        body = self.body()
        for k in range(300):
            frames = [(rng.choice(["TIT2", "APIC", "TPE1", "TXXX", "PIC", "TT2"]), bytes(rng.getrandbits(8) for _ in range(rng.randrange(0, 60)))) for _ in range(rng.randrange(1, 5))]
            try:
                tag = bytearray(mf.id3v2(frames, version=rng.choice([2, 3, 4]), unsync=rng.random() < 0.3, extended=rng.random() < 0.2))
            except Exception:
                continue
            for _ in range(rng.randrange(0, 4)):
                tag[rng.randrange(len(tag))] = rng.getrandbits(8)
            st, d = info(bytes(tag) + body, "h.mp3")                                         # whatever the tag says: no fault (the sanitizers watch)


# ------------------------------------------------------------------------------------------------------------------ seeking

class Seeking(Mp3Case):
    def test_random_seeks_equal_a_full_decode(self):
        cases = {"mpeg1-stereo": stream(seed=10, frames=40), "mpeg1-reservoir": mg.write_stream(
                     [[[mg.Granule(values=mg.random_values(random.Random(f), 13, 150 if f % 2 else 10), global_gain=140, tables=(13, 13, 13))],
                       [mg.Granule(values=mg.random_values(random.Random(f + 99), 1, 20), global_gain=150)]] for f in range(40)],
                     version=1, rate=48000, channels=1, bitrate=96, pad_pattern=lambda f: f % 2),
                 "mpeg2": stream(seed=11, frames=60, version=2, rate=22050, bitrate=160), "mpeg25-mono": stream(seed=12, frames=60, version=2, rate=8000, channels=1, bitrate=64),
                 "lame": stream(seed=13, frames=40, info={"frames": 40, "delay": 1105, "padding": 1500}),
                 "tagged": mf.id3v2([("TIT2", mf.text_payload("t", 0))]) + stream(seed=14, frames=30) + mf.id3v1()}
        for name, data in cases.items():
            p = write(f"seek-{name}.mp3", data)
            st, text = tool("seektest", p, 7, 300)
            self.assertIn("bad=0", text, f"{name}: {text[-2000:]}")


# ------------------------------------------------------------------------------------------------------------------ damage

class Damage(Mp3Case):
    def setUp(self):
        self.data = stream(seed=20, frames=30)
        self.frames = mf.frames(self.data)
        self.full, s, errors = decode(self.data, "full.mp3")
        self.assertEqual(errors, [])

    def test_a_cut_stream_gives_the_frames_before_the_cut(self):
        rng = random.Random(1)
        cuts = [rng.randrange(1, len(self.data)) for _ in range(40)] + [o + 1 for o, _ in self.frames[:5]] + [o + s for o, s in self.frames[3:6]]
        for cut in cuts:
            pcm, s, errors = decode(self.data[:cut], "cut.mp3")
            whole = sum(1 for o, size in self.frames if o + size <= cut)
            if whole == 0:                                                              # not one whole frame: not an MP3 file at all
                self.assertEqual((len(pcm), s), (0, {}), f"cut at {cut}")
                continue
            self.assertEqual(len(pcm), whole * 1152 * 2, f"cut at {cut}: the whole frames before it")
            self.assertTrue(np.array_equal(pcm, self.full[:len(pcm)]), f"cut at {cut}")
            inside = any(o < cut < o + size for o, size in self.frames) and cut - max(o for o, _ in self.frames if o < cut) >= 4
            self.assertEqual(errors, [E_TRUNCATED] if inside else [], f"cut at {cut}: {errors}")

    def test_junk_between_frames_costs_no_sample(self):
        o = self.frames[12][0]
        for junk in (bytes(range(256)), b"\xff" * 50, bytes(5), b"\xff\xfa" + bytes(60)):
            pcm, s, errors = decode(self.data[:o] + junk + self.data[o:], "junk.mp3")
            self.assertEqual(errors, [E_SYNC], junk[:8])
            self.assertTrue(np.array_equal(pcm, self.full), "every frame decodes as before (junk does not enter the bit reservoir)")
        # Junk that starts with a valid header where the next frame is expected is a frame for any decoder: it is decoded (silence here), the real
        # frame it overlaps is lost to the resynchronisation, the frames that refer to its main data decode wrongly, and from there on all is exact.
        pcm, s, errors = decode(self.data[:o] + b"\xff\xfb\x90\x00" + bytes(30) + self.data[o:], "fake.mp3")
        self.assertEqual((errors, len(pcm)), ([E_SYNC], len(self.full)))
        later = 15 * 1152 * 2
        self.assertTrue(np.array_equal(pcm[:12 * 2304], self.full[:12 * 2304]) and np.array_equal(pcm[later:], self.full[later:]))

    def test_a_damaged_frame_is_silence_of_its_length(self):
        o, size = self.frames[10]
        bad = bytearray(self.data)
        bad[o + 4] |= 0x7F                                                                   # main_data_begin points far back: more than the reservoir has... or
        bad[o + 6] = 0xFF                                                                    # part2_3_length of granule 0 runs past the data
        pcm, s, errors = decode(bytes(bad), "bad.mp3")
        self.assertEqual(len(errors), 1, errors)
        self.assertIn(errors[0], (E_FRAME, E_RESERVOIR))
        self.assertEqual((len(pcm), int(s["concealed"])), (len(self.full), 1152))
        n = 10 * 1152 * 2
        self.assertTrue(np.array_equal(pcm[:n], self.full[:n]), "everything before the damaged frame is exact")
        later = 13 * 1152 * 2                                                                # two frames later the reservoir and the overlap no longer reach back to it
        self.assertTrue(np.array_equal(pcm[later:], self.full[later:]), "and everything after it, once nothing refers to it")

    def test_crc_mismatch(self):
        data = stream(seed=21, frames=10, crc=True)
        fr = mf.frames(data)
        full, _, errors = decode(data, "crc.mp3")
        self.assertEqual(errors, [])
        bad = bytearray(data)
        bad[fr[4][0] + 8] ^= 0x10                                                            # a bit of the side information
        pcm, s, errors = decode(bytes(bad), "crcbad.mp3")
        self.assertEqual((errors, int(s["concealed"])), ([E_CRC], 1152))
        self.assertTrue(np.array_equal(pcm[:4 * 2304], full[:4 * 2304]))

    def test_a_stream_cut_out_of_a_longer_one(self):
        data = mg.write_stream([[[mg.Granule(values=mg.random_values(random.Random(f), 13, 120), global_gain=140, tables=(13, 13, 13))], [mg.Granule()]] for f in range(20)],
                               version=1, rate=44100, channels=1, bitrate=128)
        fr = mf.frames(data)
        tail = data[fr[6][0]:]
        pcm, s, errors = decode(tail, "tail.mp3")
        self.assertTrue(errors and all(e == E_RESERVOIR for e in errors), errors)
        self.assertEqual(len(pcm), len(fr[6:]) * 1152)

    def test_mutation_fuzz(self):
        corpus = [write("fz1.mp3", stream(seed=30, frames=8)), write("fz2.mp3", stream(seed=31, frames=8, version=2, rate=16000, bitrate=128, crc=True)),
                  write("fz3.mp3", mf.id3v2([("TIT2", mf.text_payload("x", 1)), ("APIC", mf.apic_payload(mf.cover_png(4)))]) + stream(seed=32, frames=6, info={"frames": 6, "delay": 100, "padding": 200}) + mf.id3v1()),
                  write("fz4.mp3", stream(seed=33, frames=8, mode=1, mode_ext=3, channels=2))]
        for name in ("05-clicks-44100-2ch-128k", "23-noisecorr-24000-2ch-32k", "28-clicks-8000-1ch-16k"):   # Windows' encoder's, when they are there
            src = REFERENCE / f"{name}.mp3"
            if src.exists():
                corpus.append(write(f"fzw-{name}.mp3", src.read_bytes()[:12000]))
        count = int(os.environ.get("MP3_FUZZ", "4000"))
        st, text = tool("fuzz", 1, count, *corpus, timeout=3600)
        self.assertIn(f"fuzz iterations={count}", text)


# ------------------------------------------------------------------------------------------------------------------ Windows

@unittest.skipUnless(HAVE_GCC and REFERENCE.exists() and any(REFERENCE.glob("*.mf.f32")),
                     "run tests/host/mp3_reference_check.py on Windows first: it makes the streams and Windows' decodes")
class AgainstWindows(Mp3Case):
    """The streams Windows' encoder made (and the generated ones), decoded here and compared with Windows' decoder: RMS below one 16-bit step, no sample more
    than 8 steps apart, after Windows' 528 samples of decoder delay and its clipping to full scale."""

    def test_every_reference_stream(self):
        names = sorted(p.name[:-len(".mf.f32")] for p in REFERENCE.glob("*.mf.f32") if (REFERENCE / (p.name[:-len(".mf.f32")] + ".mp3")).exists())
        self.assertGreater(len(names), 20)
        worst = 0.0
        for n in names:
            src = REFERENCE / f"{n}.mp3"
            out = WORK / f"ref-{n}.f32"
            WORK.mkdir(parents=True, exist_ok=True)
            st, text = tool("decode", "--float", src, out)
            self.assertIn("errors=0", text, n)
            st, d = info(src.read_bytes(), "ri.mp3")
            ch = int(d["channels"])
            a = np.clip(np.fromfile(out, "<f4").reshape(-1, ch).astype(np.float64), -1, 1)[528:]
            b = np.fromfile(REFERENCE / f"{n}.mf.f32", "<f4").reshape(-1, ch).astype(np.float64)
            k = min(len(a), len(b))
            self.assertGreater(k, 1000, n)
            e = (a[:k] - b[:k]) * 32768
            rms, peak = float(np.sqrt((e * e).mean())), float(np.abs(e).max())
            worst = max(worst, rms)
            self.assertTrue(rms < 1.0 and peak <= 8.0, f"{n}: RMS {rms:.3f}, largest difference {peak:.2f} of a 16-bit step")


if __name__ == "__main__":
    unittest.main()
