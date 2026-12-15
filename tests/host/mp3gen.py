"""mp3gen.py: an MPEG audio Layer III *writer* for the tests of the MP3 decoder (user/lib/audio/src/mp3.c), written from the same published descriptions
(ISO/IEC 11172-3 and 13818-3). It is not an encoder: there is no psychoacoustic model and no transform. It writes the granules it is given, quantized
values, scale factors, gains, block types, Huffman tables and all, into valid frames with a bit reservoir, a CRC, a Xing/Info frame with a LAME header if
asked. That is what an encoder never does on purpose: use every code word of every Huffman table, mixed blocks, scale factor selection information,
count1 table B, intensity stereo at every position, the reservoir at its limits.

The Huffman tables and the band tables are read from user/lib/audio/src/mp3tab.h, the decoder's own, so a wrong entry there would be wrong here too and
the two would agree: that is why tests/host/mp3_reference_check.py has *Windows'* decoder read what this writes and compares the result with this
decoder's. The host tests (test_mp3.py) use the writer for streams whose decoding is checked against the decoder itself (seeking against a full decode,
damage against the undamaged stream, tags, the info frame's delay and padding).

    g = Granule(block_type=0, global_gain=150, values=[...576 ints...], tables=(15, 15, 15))
    data = write_stream([[[g, g], [g, g]], ...], version=1, rate=44100, channels=2, bitrate=320)     # frames of granules of channels
"""
import random
import re
from pathlib import Path

HERE = Path(__file__).resolve().parent
TAB_H = HERE.parent.parent / "user" / "lib" / "audio" / "src" / "mp3tab.h"


def _arr(src, name):
    m = re.search(r"\b" + name + r"\[[^\]]*\](?:\[[^\]]*\])*\s*=\s*\{(.*?)\};", src, re.S)
    return [int(x) for x in re.findall(r"-?\d+", m.group(1))]


def _load():
    src = TAB_H.read_text()
    huff = {}
    for t in ("1", "2", "3", "5", "6", "7", "8", "9", "10", "11", "12", "13", "15", "16", "24", "A"):
        huff[t] = list(zip(_arr(src, "mp3_hl" + t), _arr(src, "mp3_hc" + t)))
    sfb_long = _arr(src, "mp3_sfb_long")
    sfb_short = _arr(src, "mp3_sfb_short")
    return huff, [sfb_long[i * 23:(i + 1) * 23] for i in range(9)], [sfb_short[i * 14:(i + 1) * 14] for i in range(9)], _arr(src, "mp3_pretab")


HUFF, SFB_LONG, SFB_SHORT, PRETAB = _load()
LINBITS = {16: 1, 17: 2, 18: 3, 19: 4, 20: 6, 21: 8, 22: 10, 23: 13, 24: 4, 25: 5, 26: 6, 27: 7, 28: 8, 29: 9, 30: 11, 31: 13}
SIZE = {1: 2, 2: 3, 3: 3, 5: 4, 6: 4, 7: 6, 8: 6, 9: 6, 10: 8, 11: 8, 12: 8, 13: 16, 15: 16}
SLEN = ([0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4], [0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3])
NR_SFB = [[[6, 5, 5, 5], [9, 9, 9, 9], [6, 9, 9, 9]], [[6, 5, 7, 3], [9, 9, 12, 6], [6, 9, 12, 6]], [[11, 10, 0, 0], [18, 18, 0, 0], [15, 18, 0, 0]],
          [[7, 7, 7, 0], [12, 12, 12, 0], [6, 15, 12, 0]], [[6, 6, 6, 3], [12, 9, 9, 6], [6, 12, 9, 6]], [[8, 8, 5, 0], [15, 12, 9, 0], [6, 18, 9, 0]]]
RATES = {44100: (3, 0, 0), 48000: (3, 1, 1), 32000: (3, 2, 2), 22050: (2, 0, 3), 24000: (2, 1, 4), 16000: (2, 2, 5), 11025: (0, 0, 6), 12000: (0, 1, 7), 8000: (0, 2, 8)}
BITRATES = {False: [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320], True: [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160]}


def table_words(t):
    """The (length, code) of each symbol x * size + y of table t (16 and up: the code word set of 16 or 24)."""
    key = "16" if 16 <= t <= 23 else "24" if t >= 24 else str(t)
    return HUFF[key]


def table_size(t):
    return 16 if t >= 13 else SIZE[t]


class Bits:
    def __init__(self):
        self.v = 0
        self.n = 0

    def put(self, value, n):
        if n:
            assert 0 <= value < (1 << n), (value, n)
            self.v = (self.v << n) | value
            self.n += n

    def extend(self, other):
        self.put(other.v, other.n) if other.n else None

    def tobytes(self, pad_to_byte=True):
        n = self.n
        v = self.v
        if pad_to_byte and n % 8:
            v <<= 8 - n % 8
            n += 8 - n % 8
        return v.to_bytes(n // 8, "big") if n else b""


class Granule:
    """One granule of one channel. values: 576 quantized lines in decoded order (short blocks: band by band, window by window). sf_long: 22 scale factors,
    sf_short: 13 x 3. For MPEG-1, slen comes from scalefac_compress (0..15); for MPEG-2 from the 9-bit scalefac_compress (the writer checks they fit)."""

    def __init__(self, values=None, global_gain=150, scalefac_compress=0, block_type=0, mixed=0, tables=(1, 1, 1), region0=7, region1=7, subblock_gain=(0, 0, 0),
                 preflag=0, scalefac_scale=0, count1table=0, sf_long=None, sf_short=None, big_values=None, stuffing=0):
        self.values = list(values) if values is not None else [0] * 576
        self.global_gain = global_gain
        self.sfc = scalefac_compress
        self.block_type = block_type
        self.mixed = mixed
        self.tables = tables
        self.region0, self.region1 = region0, region1
        self.subblock_gain = subblock_gain
        self.preflag = preflag
        self.sfscale = scalefac_scale
        self.c1 = count1table
        self.sf_long = list(sf_long) if sf_long else [0] * 22
        self.sf_short = [list(r) for r in sf_short] if sf_short else [[0, 0, 0] for _ in range(13)]
        self.big_values = big_values
        self.stuffing = stuffing                                            # extra bits after the Huffman data (part2_3_length covers them)


def mixed_region1(sri):
    """Where region 1 of a mixed block starts: after eight entries of its list of bands (long bands up to line 36, then short bands, one entry per window)."""
    lb, sb = SFB_LONG[sri], SFB_SHORT[sri]
    n = line = b = 0
    while n < 8 and lb[b + 1] <= 36:
        b += 1
        line = lb[b]
        n += 1
    b = 0
    while b < 13 and 3 * sb[b] < 36:
        b += 1
    while n < 8 and b < 13:
        for w in range(3):
            if n < 8:
                line += sb[b + 1] - sb[b]
                n += 1
        b += 1
    return line


def _regions(g, sri):
    lb = SFB_LONG[sri]
    if g.block_type:
        r1 = (mixed_region1(sri) if g.mixed else 3 * SFB_SHORT[sri][3]) if g.block_type == 2 else lb[8]
        return r1, 576
    a, c = g.region0 + 1, g.region0 + g.region1 + 2
    return (lb[a] if a <= 22 else 576), (lb[c] if c <= 22 else 576)


def _huffman(g, sri):
    """The Huffman data of a granule (part 3) and its big_values."""
    v = g.values
    last_big = 0
    for i in range(576):
        if abs(v[i]) > 1:
            last_big = i + 1
    last_nz = max([i + 1 for i in range(576) if v[i]] or [0])
    bv = g.big_values if g.big_values is not None else (last_big + 1) // 2
    if bv * 2 < last_big:
        raise ValueError("big_values too small for the values")
    while True:                                                           # the count1 region holds whole quadruples and ends within 576 lines
        c1_end = bv * 2
        while c1_end < last_nz:
            c1_end += 4
        if c1_end <= 576:
            break
        bv += 1
    r1, r2 = _regions(g, sri)
    b = Bits()
    for i in range(0, bv * 2, 2):
        t = g.tables[0] if i < r1 else g.tables[1] if i < r2 else g.tables[2]
        x, y = v[i], v[i + 1]
        if t == 0:
            if x or y:
                raise ValueError("table 0 with values")
            continue
        size = table_size(t)
        lin = LINBITS.get(t, 0)
        ax, ay = abs(x), abs(y)
        cx, cy = (min(ax, 15), min(ay, 15)) if lin else (ax, ay)
        if cx >= size or cy >= size or (lin and ((ax >= 15 and ax - 15 >= (1 << lin)) or (ay >= 15 and ay - 15 >= (1 << lin)))):
            raise ValueError(f"value out of range of table {t}: {x}, {y}")
        ln, code = table_words(t)[cx * size + cy]
        b.put(code, ln)
        if lin and cx == 15:
            b.put(ax - 15, lin)
        if x:
            b.put(1 if x < 0 else 0, 1)
        if lin and cy == 15:
            b.put(ay - 15, lin)
        if y:
            b.put(1 if y < 0 else 0, 1)
    for i in range(bv * 2, c1_end, 4):
        q = [v[i + k] if i + k < 576 else 0 for k in range(4)]
        if any(abs(z) > 1 for z in q):
            raise ValueError("count1 value beyond 1")
        sym = (abs(q[0]) << 3) | (abs(q[1]) << 2) | (abs(q[2]) << 1) | abs(q[3])
        if g.c1:
            b.put(sym ^ 15, 4)
        else:
            ln, code = HUFF["A"][sym]
            b.put(code, ln)
        for z in q:
            if z:
                b.put(1 if z < 0 else 0, 1)
    if g.stuffing:
        b.put(0, g.stuffing)
    return b, bv


def _sf_mpeg1(g, gr, scfsi):
    s1, s2 = SLEN[0][g.sfc], SLEN[1][g.sfc]
    b = Bits()
    if g.block_type == 2:
        if g.mixed:
            for sfb in range(8):
                b.put(g.sf_long[sfb], s1)
            for sfb in range(3, 6):
                for w in range(3):
                    b.put(g.sf_short[sfb][w], s1)
        else:
            for sfb in range(6):
                for w in range(3):
                    b.put(g.sf_short[sfb][w], s1)
        for sfb in range(6, 12):
            for w in range(3):
                b.put(g.sf_short[sfb][w], s2)
        return b
    for k, (lo, hi) in enumerate(((0, 6), (6, 11), (11, 16), (16, 21))):
        if gr == 1 and scfsi & (8 >> k):
            continue
        for sfb in range(lo, hi):
            b.put(g.sf_long[sfb], s1 if k < 2 else s2)
    return b


def lsf_slen(sfc, is_right):
    """MPEG-2: (slen[4], row, preflag) of a 9-bit scalefac_compress (13818-3 2.4.3.2)."""
    if not is_right:
        if sfc < 400:
            return [(sfc >> 4) // 5, (sfc >> 4) % 5, (sfc & 15) >> 2, sfc & 3], 0, 0
        if sfc < 500:
            s = sfc - 400
            return [(s >> 2) // 5, (s >> 2) % 5, s & 3, 0], 1, 0
        s = sfc - 500
        return [s // 3, s % 3, 0, 0], 2, 1
    s = sfc >> 1
    if s < 180:
        return [s // 36, (s % 36) // 6, (s % 36) % 6, 0], 3, 0
    if s < 244:
        s -= 180
        return [(s & 63) >> 4, (s & 15) >> 2, s & 3, 0], 4, 0
    s -= 244
    return [s // 3, s % 3, 0, 0], 5, 0


def _sf_mpeg2(g, is_right):
    slen, row, _ = lsf_slen(g.sfc, is_right)
    kind = 0 if g.block_type != 2 else 2 if g.mixed else 1
    nr = NR_SFB[row][kind]
    if kind == 0:
        vals = g.sf_long[:21]
    elif kind == 1:
        vals = [g.sf_short[sfb][w] for sfb in range(12) for w in range(3)]
    else:
        vals = g.sf_long[:6] + [g.sf_short[sfb][w] for sfb in range(3, 12) for w in range(3)]
    b = Bits()
    i = 0
    for p in range(4):
        for _ in range(nr[p]):
            b.put(vals[i] if i < len(vals) else 0, slen[p])
            i += 1
    return b


def crc16(data, crc=0xFFFF):
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x8005) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def header(version, rate, bitrate, channels, padding=0, crc=False, mode=None, mode_ext=0):
    ver_bits, sri_bits, _ = RATES[rate]
    lsf = version != 1
    bri = BITRATES[lsf].index(bitrate)
    if mode is None:
        mode = 3 if channels == 1 else 1
    h = 0xFFE00000 | ver_bits << 19 | 1 << 17 | (0 if crc else 1) << 16 | bri << 12 | sri_bits << 10 | padding << 9 | mode << 6 | mode_ext << 4 | 1 << 2
    return h.to_bytes(4, "big")


def frame_size(version, rate, bitrate, padding):
    return (72000 if version != 1 else 144000) * bitrate // rate + padding


def write_stream(frames, version=1, rate=44100, channels=2, bitrate=320, crc=False, mode=None, mode_ext=0, scfsi=None, reservoir=True, info=None, pad_pattern=None,
                 main_data_begin_cap=None, bitrate_fn=None):
    """frames: a list of frames, each a list of granules (2 for MPEG-1, 1 for MPEG-2/2.5), each a list of `channels` Granule objects. scfsi: a function
    (frame, channel) -> 4 bits (MPEG-1). info: None, or {"frames": n, "delay": d, "padding": p, "tag": "Info" or "Xing", "lame": "LAME3.100"} for a first frame
    that carries the Xing/Info and LAME headers. bitrate_fn: frame -> bit rate (variable bit rate; the info frame has `bitrate`). Returns the bytes."""
    lsf = version != 1
    sri = RATES[rate][2]
    side_len = (9 if channels == 1 else 17) if lsf else (17 if channels == 1 else 32)
    hdr_len = 4 + (2 if crc else 0)
    cap_mdb = main_data_begin_cap if main_data_begin_cap is not None else (255 if lsf else 511)
    out = bytearray()
    if info:
        size = frame_size(version, rate, bitrate, 0)
        fr = bytearray(size)
        fr[0:4] = header(version, rate, bitrate, channels, 0, False, mode, mode_ext)
        x = 4 + side_len
        payload = (info.get("tag", "Info").encode() + (0x0F).to_bytes(4, "big") + info["frames"].to_bytes(4, "big") + (info.get("bytes", 0)).to_bytes(4, "big")
                   + bytes(range(100)) + (0).to_bytes(4, "big"))
        lame = info.get("lame", "LAME3.100").encode().ljust(9, b" ")[:9] + bytes(12) + bytes([info["delay"] >> 4, ((info["delay"] & 15) << 4) | (info["padding"] >> 8),
                                                                                               info["padding"] & 255]) + bytes(12)
        fr[x:x + len(payload) + len(lame)] = payload + lame
        out += fr
    # main data of each frame
    datas, sides = [], []
    for f, grans in enumerate(frames):
        main = Bits()
        sinfo = []
        for gi, gr in enumerate(grans):
            for ch, g in enumerate(gr):
                if lsf:
                    p2 = _sf_mpeg2(g, ch == 1 and mode_ext & 1 and (mode is None or mode == 1))
                else:
                    p2 = _sf_mpeg1(g, gi, scfsi(f, ch) if scfsi else 0)
                p3, bv = _huffman(g, sri)
                main.extend(p2)
                main.extend(p3)
                sinfo.append((g, p2.n + p3.n, bv))
        datas.append(main.tobytes())
        sides.append(sinfo)
    # place the main data with the reservoir and write the frames
    slots, mdbs, sizes, paddings = [], [], [], []
    acc = 0
    rates = [bitrate_fn(f) if bitrate_fn else bitrate for f in range(len(frames))]
    for f in range(len(frames)):
        pad = pad_pattern(f) if pad_pattern else 0
        size = frame_size(version, rate, rates[f], pad)
        sizes.append(size)
        paddings.append(pad)
        slots.append(size - hdr_len - side_len)
    buf = bytearray(sum(slots))
    starts = [sum(slots[:f]) for f in range(len(frames))]
    tail = 0
    for f, d in enumerate(datas):
        b = min(tail, cap_mdb) if reservoir else 0
        if len(d) > b + slots[f]:
            raise ValueError(f"frame {f}: {len(d)} bytes of main data do not fit ({b} in the reservoir, {slots[f]} in the frame)")
        at = starts[f] - b
        buf[at:at + len(d)] = d
        mdbs.append(b)
        tail = b + slots[f] - len(d)
    for f in range(len(frames)):
        side = Bits()
        nch = channels
        if lsf:
            side.put(mdbs[f], 8)
            side.put(0, 1 if nch == 1 else 2)
        else:
            side.put(mdbs[f], 9)
            side.put(0, 5 if nch == 1 else 3)
            for ch in range(nch):
                side.put(scfsi(f, ch) if scfsi else 0, 4)
        for (g, bits, bv) in sides[f]:
            side.put(bits, 12)
            side.put(bv, 9)
            side.put(g.global_gain, 8)
            side.put(g.sfc, 9 if lsf else 4)
            if g.block_type:
                side.put(1, 1)
                side.put(g.block_type, 2)
                side.put(g.mixed, 1)
                side.put(g.tables[0], 5)
                side.put(g.tables[1], 5)
                for w in range(3):
                    side.put(g.subblock_gain[w], 3)
            else:
                side.put(0, 1)
                for t in range(3):
                    side.put(g.tables[t], 5)
                side.put(g.region0, 4)
                side.put(g.region1, 3)
            if not lsf:
                side.put(g.preflag, 1)
            side.put(g.sfscale, 1)
            side.put(g.c1, 1)
        sb = side.tobytes()
        assert len(sb) == side_len, (len(sb), side_len)
        h = header(version, rate, rates[f], channels, paddings[f], crc, mode, mode_ext)
        fr = bytearray(h)
        if crc:
            c = crc16(h[2:4] + sb)
            fr += c.to_bytes(2, "big")
        fr += sb + buf[starts[f]:starts[f] + slots[f]]
        assert len(fr) == sizes[f]
        out += fr
    return bytes(out)


# ------------------------------------------------------------------------------------------------------------- material

def random_values(rng, table, n_pairs, start=0, ones_after=0):
    """576 values whose first n_pairs pairs fit `table` (escapes up to its linbits), then ones_after count1 values of -1/0/1."""
    v = [0] * 576
    size = table_size(table)
    lin = LINBITS.get(table, 0)
    for k in range(n_pairs):
        for j in (0, 1):
            m = rng.randrange(size)
            if lin and m == 15:
                m = 15 + rng.randrange(1 << min(lin, 13))
            v[start + 2 * k + j] = -m if rng.random() < 0.5 else m
    for k in range(ones_after):
        i = start + 2 * n_pairs + k
        if i < 576:
            v[i] = rng.choice((-1, 0, 0, 1))
    return v


def every_word(table, rng, scale_escapes=True):
    """Values that use every code word of `table`: all (x, y) pairs once, in a shuffled order, with random signs (and random escape values)."""
    size = table_size(table)
    lin = LINBITS.get(table, 0)
    pairs = [(x, y) for x in range(size) for y in range(size)]
    rng.shuffle(pairs)
    v = [0] * 576
    for k, (x, y) in enumerate(pairs):
        if lin and x == 15:
            x = 15 + rng.randrange(1 << lin)
        if lin and y == 15:
            y = 15 + rng.randrange(1 << lin)
        v[2 * k] = -x if rng.random() < 0.5 else x
        v[2 * k + 1] = -y if rng.random() < 0.5 else y
    return v, len(pairs)
