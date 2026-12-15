"""MP3 in the guest: `play -w`, `play -i`, `play -V`, seeking, damage, the Jukebox's list and its cover picture, the decoding speed.

The streams are made on the host from synthetic signals by Windows' own MP3 encoder (tests/host/mp3files.py, cached in build/mp3-cache; this PC is Windows) and by
tests/host/mp3gen.py (the paths no encoder takes), wrapped in ID3 tags made by the test, and put into a copy of the initrd. What the guest must give back is what the
host build of the same decoder gives (tests/host/mp3tool.c in WSL): the guest's `play -w` must equal it bit for bit, so the code that runs in the guest is the code
the host tests check (tests/host/test_mp3.py) and the code that agrees with Windows' decoder (tests/host/mp3_reference_check.py).

  python tools/qemu-slot.py --slots 3 -- python tests/run_all.py mp3_
"""
import re
import sys
import time
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "host"))
sys.path.insert(0, str(HERE.parent / "tools"))
import mp3files as mf  # noqa: E402
import test_shell  # noqa: E402
import wslcap  # noqa: E402
from case_audio_formats import audio_esp  # noqa: E402
from harness import Qemu, BUILD, test, scaled  # noqa: E402

WORK = BUILD / "mp3-qemu"
TOOL = BUILD / "host-mp3" / "mp3tool"
SRC = HERE.parent / "user" / "lib" / "audio"


def wsl_path(p):
    p = Path(p).resolve()
    return f"/mnt/{p.drive[:1].lower()}/" + str(p)[3:].replace("\\", "/")


def build_tool():
    sources = [HERE / "host" / "mp3tool.c", SRC / "src" / "mp3.c", SRC / "src" / "mp3tab.h", SRC / "src" / "mp3stats.h", SRC / "include" / "mp3.h"]
    if TOOL.exists() and TOOL.stat().st_mtime >= max(s.stat().st_mtime for s in sources):
        return
    TOOL.parent.mkdir(parents=True, exist_ok=True)
    root = wsl_path(HERE.parent)
    r = wslcap.run(["sh", "-c", f"cd {root} && gcc -O1 -g -DMP3_STATS -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Werror "
                                f"-Wno-unused-parameter -Iuser/lib/audio/include tests/host/mp3tool.c user/lib/audio/src/mp3.c -o build/host-mp3/mp3tool"],
                   light=True, capture_output=True, text=True, timeout=600)
    assert r.returncode == 0, "cannot build tests/host/mp3tool.c:\n" + r.stdout + r.stderr


def host(*args):
    """Runs the host build of the decoder in WSL; returns its standard output."""
    r = wslcap.run([wsl_path(TOOL), *[wsl_path(a) if isinstance(a, Path) else str(a) for a in args]], light=True, capture_output=True, text=True, timeout=600)
    assert r.returncode in (0, 1), f"mp3tool {args}: {r.returncode}\n{r.stdout}{r.stderr}"
    return r.stdout


def host_info(path):
    return dict(line.split("=", 1) for line in host("info", path).splitlines() if "=" in line)


def host_wav_md5(name, data, start=None, count=None):
    """The md5 of the WAV the guest's `play -w` must write for this stream (the host decoder's samples), and the decoder's summary line."""
    WORK.mkdir(parents=True, exist_ok=True)
    src = WORK / name
    src.write_bytes(data)
    out = WORK / (name + ".pcm")
    info = host_info(src)
    ch, rate = int(info["channels"]), int(info["rate"])
    if start is None:
        text = host("decode", src, out)
    else:
        text = host("seek", src, start, count, out)
    pcm = np.fromfile(out, "<i2")
    return mf.md5(mf.wav_bytes(pcm, rate, ch)), text, info


def sh(vm, cmd, timeout=120):
    return test_shell.run(vm, cmd, timeout=timeout)


def play_wav(vm, path, extra="", timeout=300):
    out = "/tmp/o.wav"
    text, _rc = sh(vm, f"rm -f {out}; play -q {extra} -w {out} {path} 2>&1; echo rc=$?; md5sum {out} 2>&1", timeout=timeout)
    m = re.search(r"rc=(\d+)", text)
    h = re.search(r"([0-9a-f]{32})\s+" + re.escape(out), text)
    return int(m.group(1)) if m else -1, text, h.group(1) if h else None


# ------------------------------------------------------------------------------------------------------------------ streams

def tagged(frames_data, title, artist, album, track, cover=None, version=3, v1=False):
    fr = [("TIT2", mf.text_payload(title, 1 if version == 3 else 3)), ("TPE1", mf.text_payload(artist, 0)), ("TALB", mf.text_payload(album, 0)),
          ("TRCK", mf.text_payload(track, 0)), ("TYER" if version == 3 else "TDRC", mf.text_payload("2026", 0))]
    if cover:
        fr.append(("APIC", mf.apic_payload(cover)))
    data = mf.id3v2(fr, version=version) + frames_data
    if v1:
        data += mf.id3v1(title="v1 title", artist="v1 artist", album="v1 album", year="1999", track=9)
    return data


def corpus():
    """{guest name: bytes} of the streams the render test decodes, all from Windows' encoder."""
    c = {}
    c["sweep44s.mp3"] = mf.windows_encode("sweep", 44100, 2, 128000)
    c["clicks48s.mp3"] = mf.windows_encode("clicks", 48000, 2, 256000)            # short blocks, start and stop blocks
    c["clicks44m.mp3"] = mf.windows_encode("clicks", 44100, 1, 96000)
    c["noise22s.mp3"] = mf.windows_encode("noise", 22050, 2, 128000)              # MPEG-2
    c["corr24s.mp3"] = mf.windows_encode("noisecorr", 24000, 2, 32000)            # MPEG-2 with intensity stereo
    c["sweep8m.mp3"] = mf.windows_encode("sweep", 8000, 1, 16000)                 # MPEG-2.5
    c["loud44s.mp3"] = mf.windows_encode("loud", 44100, 2, 128000)                # beyond full scale: clipped, not wrapped
    c["chord32s.mp3"] = mf.windows_encode("chord", 32000, 2, 96000)
    return c


# ------------------------------------------------------------------------------------------------------------------ tests

@test
def mp3_render():
    """`play -w` of MP3 files of every MPEG version (Windows' encoder) equals the host decoder's output bit for bit; `play -V` reads them; `play -s -t -w` seeks
    to the sample the host decoder seeks to; `play -i` describes a tagged file (ID3v2.3 with a cover, ID3v1 behind) and a plain one."""
    build_tool()
    files = corpus()
    cover = mf.cover_png(64)
    body = mf.strip_id3v2(files["sweep44s.mp3"])
    files["tagged.mp3"] = tagged(body, "Shrine Sweep", "Reimu Hakurei", "Gensokyo Tests", "3/12", cover=cover, v1=True)
    files["v24.mp3"] = tagged(mf.strip_id3v2(files["sweep8m.mp3"]), "Tëst ünicode ✓", "Marisa", "Kirisame", "1", version=4)
    expect = {name: host_wav_md5(name, data) for name, data in files.items()}
    seeks = [("sweep44s.mp3", 44100 + 123, 30000), ("clicks48s.mp3", 1152 * 7 + 5, 9000), ("noise22s.mp3", 20000, 4000), ("sweep8m.mp3", 3000, 2000)]
    seek_md5 = {(n, s): host_wav_md5(n, files[n], s, k)[0] for n, s, k in seeks}
    esp = audio_esp({f"mp3/{n}": d for n, d in files.items()}, "esp-mp3-render")
    with Qemu(cmdline="text", name="t-mp3-render", esp=esp, mem="512M") as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        for name in files:
            rc, text, h = play_wav(vm, f"/mp3/{name}")
            want, summary, _ = expect[name]
            assert rc == 0 and h == want, f"{name}: the guest wrote a WAV with md5 {h} (status {rc}), the host decoder's is {want} ({summary.strip()})\n{text}"
        out, rc = sh(vm, "for f in /mp3/*.mp3; do play -V $f; done")
        assert out.count(": OK, MP3 has no checksum of the audio; every frame decodes") == len(files), out
        for (name, start), want in seek_md5.items():
            count = dict((n, k) for n, s, k in seeks if (n, s) == (name, start))[name]
            rate = int(expect[name][2]["rate"])
            rc, text, h = play_wav(vm, f"/mp3/{name}", f"-s {(start + 0.001) / rate:.9f} -t {(count + 0.001) / rate:.9f}")
            assert rc == 0 and h == want, f"{name} from sample {start}: md5 {h}, the host's is {want}\n{text}"
        out, rc = sh(vm, "play -i /mp3/tagged.mp3")
        info = expect["tagged.mp3"][2]
        for part in ("/mp3/tagged.mp3: MP3 (MPEG-1 Layer III), 44100 Hz, 128 kbit/s, stereo", f"{int(info['total_samples'])} frames", "title: Shrine Sweep",
                     "artist: Reimu Hakurei", "album: Gensokyo Tests", "track: 3/12", "date: 2026", f"picture: image/png, {len(cover)} bytes"):
            assert part in out, f"{part!r} missing from:\n{out}"
        out, rc = sh(vm, "play -i /mp3/v24.mp3; play -i /mp3/sweep8m.mp3; play -i /mp3/corr24s.mp3")
        for part in ("MP3 (MPEG-2.5 Layer III), 8000 Hz, 16 kbit/s, mono", "title: Tëst ünicode ✓", "artist: Marisa", "MP3 (MPEG-2 Layer III), 24000 Hz, 32 kbit/s, stereo"):
            assert part in out, f"{part!r} missing from:\n{out}"


@test
def mp3_damage():
    """A cut MP3, one with junk between its frames and one with a damaged frame: `play -w` says so, exits with 1 and writes what the host decoder gives for the same
    bytes (the rest of the audio exact, the damaged frame as silence); `play -V` fails them; the Jukebox lists them; a file that only looks like MP3 is refused."""
    build_tool()
    clean = mf.strip_id3v2(mf.windows_encode("music", 44100, 2, 128000))
    fr = mf.frames(clean)
    cut = clean[:fr[20][0] + fr[20][1] // 2]
    junk = clean[:fr[10][0]] + bytes(range(256)) * 3 + clean[fr[10][0]:]
    bad = bytearray(clean)
    o, size = fr[15]
    for k in range(40, size, 7):                                                   # the main data of frame 15 (its own part of it) is scrambled
        bad[o + k] ^= 0x5A
    bad[o + 4] ^= 0x01                                                              # and a bit of its side information
    files = {"cut.mp3": cut, "junk.mp3": junk, "bad.mp3": bytes(bad), "fake.mp3": b"ID3\x03\x00\x00\x00\x00\x00\x10" + bytes(16) + b"\xff\xfb\x90\x00" + bytes(50)}
    expect = {n: host_wav_md5(n, d) for n, d in files.items() if n != "fake.mp3"}
    esp = audio_esp({f"mp3/{n}": d for n, d in files.items()}, "esp-mp3-damage")
    with Qemu(cmdline="text", name="t-mp3-damage", esp=esp, mem="512M") as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        for name, (want, summary, _) in expect.items():
            rc, text, h = play_wav(vm, f"/mp3/{name}")
            assert "errors=0" not in summary, f"{name}: the host decoder found no damage: {summary}"
            assert rc == 1 and h == want, f"{name}: status {rc}, md5 {h}; the host decoder's is {want} ({summary.strip()})\n{text}"
        rc, text, h = play_wav(vm, "/mp3/cut.mp3")
        assert "ends in the middle of a frame" in text, text
        rc, text, h = play_wav(vm, "/mp3/junk.mp3")
        assert "were skipped" in text, text
        out, rc = sh(vm, "play -V /mp3/cut.mp3; play -V /mp3/junk.mp3; play -V /mp3/bad.mp3; play -i /mp3/fake.mp3 2>&1; echo rc=$?")
        assert out.count("FAILED") == 3 and "need a sound file" in out and "rc=1" in out, out
        out, rc = sh(vm, "jukebox --list /mp3/cut.mp3 /mp3/fake.mp3 2>&1")
        assert "/mp3/cut.mp3" in out and "/mp3/fake.mp3 -- not a FLAC, WAV, AIFF, AU or MP3 file" in out, out      # listed with the reason, as other files are


def album():
    """Three tracks of an album with ID3v2 tags and a cover, in a folder of ~/Music."""
    cover = mf.cover_png(120)
    tracks = []
    for i, (kind, title) in enumerate((("music", "Dawn at the Shrine"), ("chord", "Lanterns"), ("sweep", "Moonlit Steps"))):
        body = mf.strip_id3v2(mf.windows_encode(kind, 44100, 2, 128000, seconds=4.0, seed=10 + i))
        tracks.append((f"mp3/Music/Prismriver Live/{i + 1:02d} {title}.mp3", tagged(body, title, "Prismriver Sisters", "Live at the Hall", f"{i + 1}/3", cover=cover)))
    return cover, tracks


@test
def mp3_jukebox_list():
    """`jukebox --list` shows the MP3 album in ~/Music with its tags (artist - title), its length, the album and the format, and the cover picture."""
    build_tool()
    cover, tracks = album()
    esp = audio_esp(dict(tracks), "esp-mp3-list")
    with Qemu(cmdline="text", name="t-mp3-list", esp=esp, mem="512M") as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        out, rc = sh(vm, "HOME=/mp3 jukebox --list 2>&1 | tail -6")
        for i, (path, data) in enumerate(tracks):
            title = path.split("/")[-1][3:-4]
            assert re.search(rf"^\s*\d+\. Prismriver Sisters - {re.escape(title)} \(0:0[45]\) /{re.escape(path)}$", out, re.M), f"{title}:\n{out}"
        assert out.count(f"Live at the Hall (MP3 128 kbit/s 44.1 kHz stereo); cover picture image/png, {len(cover)} bytes") == 3, out


@test
def mp3_jukebox_cover():
    """The Jukebox plays the MP3 album: the trace names the track and the cover it decoded, and the screen shows the cover (red with a blue square) next to the title
    and on the stage wall."""
    from guitools import Gui
    build_tool()
    cover, tracks = album()
    esp = audio_esp(dict(tracks), "esp-mp3-cover")
    with Qemu(cmdline="text", name="t-mp3-cover", esp=esp, mem="768M", audio="hda") as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        vm.send("\n")
        g = Gui(vm)
        g.start_desktop()
        vm.send("HOME=/mp3 jukebox --trace -p '/mp3/Music/Prismriver Live' &\n")
        vm.expect(r"jukebox: playing Prismriver Sisters - Dawn at the Shrine", timeout=180)
        vm.expect(rf"jukebox: cover 120x120 \(image/png, {len(cover)} bytes\) for Prismriver Sisters - Dawn at the Shrine", timeout=60)
        time.sleep(scaled(2))
        shot = g.screen()
        g.shot("jukebox-mp3")
        red = g.count_pixels((0, 0, 1024, 768), (220, 40, 40), tol=30, shot=shot, step=2)
        blue = g.count_pixels((0, 0, 1024, 768), (30, 60, 220), tol=30, shot=shot, step=2)
        assert red > 150 and blue > 60, f"the cover is not on the screen: {red} red and {blue} blue pixels (every second one counted)"
        vm.key("q", ctrl=True)


@test
def mp3_device():
    """Through the real device path (HDA card, capture backend), as `play` plays them: a 44.1 kHz stereo MP3 (1000 Hz on the left at half scale, 440 Hz on the
    right at 0.3) and an MPEG-2 mono one (a sweep: only that it is heard) come out on the right sides at the right pitch and level."""
    import case_audio
    import audiotools as at
    from case_audio import capture
    build_tool()
    sine = mf.windows_encode("sine", 44100, 2, 192000, seconds=2.0)
    sweep = mf.windows_encode("sweep", 22050, 1, 64000, seconds=1.5)
    esp = audio_esp({"mp3/sine.mp3": sine, "mp3/sweep.mp3": sweep}, "esp-mp3-device")
    for tries in range(3):
        case_audio.STARVED[0] = False
        with Qemu(cmdline="text", name="t-mp3-device", esp=esp, mem="512M", audio="hda") as vm:
            vm.expect(test_shell.PROMPT, timeout=120)
            sh(vm, "volume 100")
            for name in ("sine.mp3", "sweep.mp3"):
                out, rc = sh(vm, f"play -q /mp3/{name}; echo rc=$?; sleep 1", timeout=300)
                assert "rc=0" in out, f"{name}: {out}"
            rate, x = capture(vm, check=True, mono=False)
        segs = at.segments(x, rate, merge_ms=400)
        if len(segs) == 2 or not case_audio.STARVED[0]:
            break
    assert len(segs) == 2, f"expected two sounds, found {segs}"
    a, b = segs[0]
    seg = x[a:b]
    lf = at.dominant_freq(at.trimmed(seg[:, 0], rate), rate)
    rf = at.dominant_freq(at.trimmed(seg[:, 1], rate), rate)
    assert abs(lf - 1000) < 8 and abs(rf - 440) < 5, f"left {lf:.1f} Hz and right {rf:.1f} Hz, expected 1000 and 440"
    lp, rp = at.peak(at.trimmed(seg[:, 0], rate)), at.peak(at.trimmed(seg[:, 1], rate))
    assert abs(lp - 0.5) < 0.07 and abs(rp - 0.3) < 0.07, f"peaks {lp:.2f} and {rp:.2f}, expected 0.5 and 0.3"
    d = (segs[1][1] - segs[1][0]) / rate
    assert 1.2 < d < 1.9, f"the sweep lasted {d:.2f} s"


@test
def mp3_speed():
    """How fast the guest decodes MP3: 30 seconds of 44.1 kHz stereo at 128 kbit/s decoded and checked (`play -V`) and rendered to a WAV (`play -w`); the speeds in
    times real time are printed. They have to beat real time with room to spare (the Jukebox decodes while it plays)."""
    build_tool()
    secs = 30
    data = mf.windows_encode("music", 44100, 2, 128000, seconds=float(secs), seed=5)
    want, _, info = host_wav_md5("speed.mp3", data)
    esp = audio_esp({"mp3/speed.mp3": data}, "esp-mp3-speed")
    with Qemu(cmdline="text", name="t-mp3-speed", esp=esp, mem="512M") as vm:
        vm.expect(test_shell.PROMPT, timeout=120)

        def uptime():
            o, _ = sh(vm, "cat /proc/uptime")
            return float(re.match(r"\s*(\d+\.\d+)", o.strip()).group(1))

        results = {}
        for label, cmd in (("verify", "play -V /mp3/speed.mp3"), ("render", "play -q -w /tmp/s.wav /mp3/speed.mp3")):
            t0 = uptime()
            out, rc = sh(vm, cmd, timeout=1800)
            t1 = uptime()
            assert rc == 0, f"{cmd}: {out}"
            results[label] = secs / max(t1 - t0, 0.001)
        out, rc = sh(vm, "md5sum /tmp/s.wav")
        assert want in out, f"the rendered WAV differs from the host decoder's ({want}): {out}"
    print(f"\n     decode speed of 128 kbit/s 44.1 kHz stereo MP3 in the guest: `play -V` {results['verify']:.1f}x real time (decoding), `play -w` {results['render']:.1f}x "
          f"(decoding, packing and writing a WAV file)")
    assert results["verify"] > 1.5 and results["render"] > 1.5, f"decoding is slower than 1.5x real time: {results}"
