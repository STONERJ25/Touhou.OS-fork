# Sound

The sound system belongs to the Kappa/Nitori hardware crowd (kernel log tag `Nitori`). Reimu's Jukebox is the music player,
staged in the Prismriver Concert Hall.

```
 Jukebox  beep  play  volume  panel speaker  desktop sounds     user/bin/jukebox/, user/bin/kappabox/audio.c, hakurei-shell
        |  libaudio  (device, WAV, generators, songs and the synthesizer, module player, system sounds)    user/lib/audio/
        v  /dev/audio (write PCM, ioctls) and /proc/audio
 audio core  kernel/drivers/audio/audio.c     streams, software mixer, volume, limiter, mixer thread
        |  AudioBackend: a looping 48 kHz 16-bit stereo DMA ring + "where is the hardware now?"
        v
 hda.c + hda_graph.c  Intel High Definition Audio (QEMU intel-hda; the Dell's 8086:a171 + Realtek codec)      ac97.c  AC'97
```

## Status (read this first)

| Piece | State |
|---|---|
| Audio core: `/dev/audio`, mixer, per-stream and master volume, mute, soft limiter, `/proc/audio`, underruns are silence, instant flush | done, tested in QEMU |
| Intel HDA driver: generic codec graph walk, output planner, auto-mute, immediate-command and position-buffer fallbacks | done, tested in QEMU (`hda-output`, `hda-duplex`, `hda-micro`, and a controller with no codec) and, for the planner, against invented Realtek-style codecs; **never run on real hardware** |
| AC'97 driver | done, tested in QEMU (`AC97`); never run on real hardware |
| libaudio: device, WAV reader/writer, tone and noise generators, system sounds | done |
| Song engine: pulse / triangle / saw / noise / 2-operator FM voices, the `.tms` pattern format, parser, sequencer | done, tested (pitch, tempo, bar alignment) |
| Five original songs (`/ScarletDevilMansion/share/music/*.tms`) | done; **nobody has listened to them**: the checks are measurements, not ears |
| ProTracker `.mod` player (4 to 32 channels, the usual effects, Amiga panning) | done, tested with generated modules (pitch, panning, seeking and twenty effects, each against a model); **never run on a real tracker tune**. `.s3m`, `.xm`, `.it` and 15-sample modules: **not done** |
| Sound file formats (`afile`): FLAC (RFC 9639), WAV (PCM, float, A-law, mu-law, IMA and Microsoft ADPCM, extensible, RF64/BW64), AIFF and AIFF-C, Sun `.au` | done; FLAC checked against Microsoft's decoder and the reference libFLAC, see "Sound file formats" below; Ogg Vorbis, Opus, AAC: **not done** |
| MP3 (MPEG-1, 2 and 2.5 Audio Layer III) with ID3v1/ID3v2 tags and cover pictures, in `afile`, `play` and the Jukebox | done (2026-12-15); checked against Windows' own MP3 decoder on 49 streams (30 from Windows' encoder, 19 written to use every Huffman code word and every rare path): RMS difference at most 0.57 of a 16-bit step; 12 to 19 times real time in the QEMU guest. See "MP3" below. Layers I and II, free format: **not done** |
| `beep`, `play` (sound files, raw, songs, modules; `-i`, `-w`, `-V`), `volume` | done |
| Reimu's Jukebox (playlist, play/pause/stop/seek, volume, level display, `~/Music`, tags of sound files, gapless albums) | done, GUI-tested |
| System sounds (login, dialog, error, shutdown) in the shell, greeter, lock screen, Kappa dialogs, switch `nosounds` / `HAKUREI_SOUNDS` / `/Hakurei/etc/hakurei/sounds` | done, tested |
| Volume control in the panel | done, tested |
| Recording (capture) | not done (the task called it optional) |
| Tests | `tests/case_audio.py` (19 tests), `tests/case_audio_formats.py` (`audio_fmt_*`, 7 tests), `tests/case_mp3.py` (`mp3_*`, 6 tests), `tests/audiotools.py`, `tests/modtools.py`, `tests/host/hdatest.c`, `tests/guitext.py`; host tests `tests/host/test_flac.py` (52), `tests/host/test_audio_formats.py` (48) and `tests/host/test_mp3.py` (28); `tests/host/mp3_reference_check.py` (Windows' decoder) (see Tests) |

## The device

`/dev/audio` (character device, group `shrine`, mode 0660) exists only when a sound controller with a usable output was found.
Without hardware, or with `noaudio` on the kernel command line, opening it fails with `ENOENT` and every tool says
"this machine has no sound device".

Each `open()` is a stream. Nothing is allocated in the hardware until the first `write()`; opening only to change the
master volume (`volume` does this) costs nothing. Per stream:

* a format: 8-bit unsigned, 16/24/32-bit signed little endian (24-bit is packed in three bytes), 1 or 2 channels,
  4000 to 192000 Hz. Default 48 kHz stereo 16-bit. `AUDIO_SET_FORMAT` fails with `EBUSY` while bytes are queued.
* a 256 KiB byte queue. `write()` blocks until everything fits (or returns what fits with `O_NONBLOCK`, `-EAGAIN` if
  nothing does); `poll()` reports `POLLOUT` when a quarter of the queue is free. Writes may be any number of bytes; the
  mixer assembles frames.
* a volume (0 to 100 per channel) and a mute flag.

`close()` never blocks and never cuts off sound already written: the stream stays until its queue has been played out.
`AUDIO_FLUSH` throws the queue away (and, when no other program has sound waiting, the 100 ms that are already mixed, so
pause, seek and stop are heard at once); `AUDIO_DRAIN` waits until everything has been heard.

ioctls are in `shared/audio_abi.h`: `AUDIO_SET_FORMAT`, `AUDIO_GET_FORMAT`, `AUDIO_SET_VOLUME`, `AUDIO_GET_VOLUME`,
`AUDIO_SET_MASTER`, `AUDIO_GET_MASTER`, `AUDIO_GET_INFO`, `AUDIO_GET_STATUS` (bytes queued, frames mixed, how far ahead of the
speakers the hardware ring is: what the Jukebox uses to know where the music is), `AUDIO_DRAIN`, `AUDIO_FLUSH`. No new
system calls are used (the numbers 100-105 stay free).

## The mixer

One kernel thread (`audio`, wakes every 5 ms while sound is playing, sleeps otherwise) keeps the hardware ring filled
about 100 ms ahead of the play position:

```
ring (65536 frames = 1.4 s):  [ played: zeroed ][ hw reads here ... mixed audio ... produced ][ zeros ]
```

The ring is long on purpose: the hardware keeps playing at wall-clock speed even when the (emulated) CPU is starved for a
second, and the only stale sound it could ever repeat is what is still in the ring when it laps it.

* For every stream it converts to 48 kHz stereo (linear interpolation, 16.16 fixed point), applies the stream volume and
  the master volume, and adds into a 32-bit accumulator. Everything is integer (the kernel has no SSE).
* A soft limiter (linear up to 28000 of 32767, then a rational knee that never reaches full scale) replaces hard
  clipping, so two loud programs do not wrap around into noise.
* The frames behind the hardware position are zeroed as soon as the hardware has passed them. If the thread is late, the
  hardware plays zeros, never old sound ("an underrun is silence"). A burst of sound after silence starts 20 ms ahead of
  the play position so its first samples are not lost.
* If the hardware position stops moving for 400 ms while sound is waiting (a controller that does not run), the core logs
  one line and discards sound at the right speed instead of letting programs hang. `/proc/audio` says "stalled".
* When nothing has played for 3 s (`audio.idle=MS` on the command line) the DMA engine is stopped and the ring cleared.
* The master volume (default 60) lives in the kernel and lasts until the next boot. The curve is quadratic: the gain is
  `(v/100)^2`, so 50 is a quarter of the amplitude of 100. The hardware amplifiers are set to 0 dB and left alone.

## Intel HDA

Two files. `kernel/drivers/audio/hda.c` talks to the hardware; `hda_graph.c` / `hda_graph.h` is pure logic that decides
from the codec's widget graph which pins to drive and how (it has no hardware or kernel calls, which is what lets
`hdatest` run it against made-up codecs, see Tests). Polled; there are no interrupts and no MSI.

**Controller.** PCI class 0x0403; memory space and bus master are enabled (`pci_enable`), and on Intel the traffic class
select (config 0x44) is cleared and the no-snoop bit (0x78 bit 11) turned off, as Linux does. The link is reset
(`GCTL.CRST` low, at most 100 ms, 2 ms pause, high, at most 200 ms, 2 ms) and `STATESTS` is polled for up to a second for
codecs to announce themselves; if none does, the reset is done once more. CORB and RIRB sizes come from the capability
bits (256, 16 or 2 entries), the base address registers get the upper 32 bits only if `GCAP.OK64` is set (all DMA memory
is below 4 GiB anyway), the read pointer reset handshake is done, and the response-count flag in `RIRBSTS` is acknowledged
after every command (QEMU stops reading commands until it is). If the rings do not answer, the first command is retried
through the immediate command registers (`ICOI/IRII/ICIS`) and those are used from then on. Three commands in a row without
an answer mark the codec dead: the driver logs one line and gives up, so a missing or unpowered codec (the HDMI codec on a
machine without a graphics driver, say) costs a fraction of a second and never hangs the boot. The stream position is read
from LPIB; the DMA position buffer is switched on as well and takes over if LPIB stands still while the buffer moves.

**Codec.** For each present codec the audio function group is taken to D0 (polling the actual power state) and every widget
is read into an `HdaGraph`: type and capabilities, connection list (short and long form, ranges), pin capabilities and
default configuration, amplifier capabilities and PCM rates/sizes (the function group's values where the widget has no
override of its own). `hda_plan_outputs()` then chooses:

* Output pins: output capable, not marked "no physical connection", and declared by the BIOS as line out, speaker or
  headphone. Of the line-out pins that share a default association (a 5.1 board's green, black and orange jacks) only
  the one with the lowest sequence number is driven; the others would repeat the stereo signal. If the BIOS declared no
  output at all, one pin of the device type "other" is tried, and `/proc/audio` says it is a guess.
* For each pin a path pin <- mixers/selectors <- converter by depth-first search (at most 10 widgets deep, cycles and
  dangling connections are skipped; pins are never stepping stones). The converter must be analog (not an S/PDIF/HDMI
  converter) and able to do 16-bit 48 kHz PCM; one nobody else uses is preferred, and a selector (or a pin with several
  sources) is never asked to pick two different inputs for two pins. Several pins may end up sharing a converter when the
  graph leaves no choice; every converter that carries the stream listens to the same stream tag.

`hda.c` then powers every widget on the paths (D0, polled), closes all inputs of every mixer on a path, selects the
connections (`SET_CONNECT_SEL` on selectors and multi-input pins) and opens exactly the mixer/selector inputs the paths
need (two pins may share a mixer: one path must not close the input the other uses), unmutes every output amplifier at its
0 dB step, and switches the pins on (`OUT_EN`, plus `HP_EN` on headphone-drive capable headphone pins, plus EAPD where the
pin has it). One output stream (tag 1, 48 kHz 16-bit stereo) loops over a 256 KiB ring described by 16 buffer descriptors;
the converter format is read back after it is set and a mismatch is logged.

**Jacks.** Pins that can sense a jack (presence detect, a jack or jack-and-fixed connection) are polled four times a second
while sound plays (pins that say "trigger required" are asked to sense first). `hda_plan_automute()`: headphones plugged in
switch the speaker and the line out off, a plugged line out switches the speaker off, pins that cannot sense count as
plugged, and if that would leave every pin off they are all switched on (a silent machine because jack sensing is broken is
worse than sound on an empty jack).

**Failure is quiet and loud enough to diagnose.** A codec that stops answering, has no analog output, or a controller that
will not reset gives one `[Nitori]` log line and no `/dev/audio`. `cat /proc/audio` prints the controller (streams, DMA width,
command path, position source), the codec ids, every chosen pin with its configuration word, jack state and path, and every
other pin with its configuration and capabilities; with `hda.dump` on the kernel command line every widget of the codec is
logged (`dmesg | grep 'hda:  0x'`). With that and `dmesg | grep Nitori` a silent jack on the real machine can be diagnosed
without a debugger. Two more command line words exercise the fallbacks on any machine: `hda.imm` (immediate commands instead
of CORB/RIRB) and `hda.posbuf` (position from the DMA position buffer).

**Not verified, not done.** Everything above ran only against QEMU's three codecs `hda-output`, `hda-duplex` and `hda-micro`
(one converter and one output pin each);
the Realtek-style trees in `hdatest` are invented, not recorded from a real machine, so they show that the planner copes
with those shapes (mixers that add converters and input pins, selectors in front of pins, bidirectional pins, a digital
converter, jack associations), not that it is right for the Dell's ALC3xxx. Never exercised on anything but QEMU: a
controller with fewer than 256 ring entries, LPIB vs. position buffer disagreement, a real multi-codec machine, jack sensing
and the auto-mute switch-over (QEMU's codecs have no jack sense), EAPD, headphone amp enable. Not implemented: vendor
specific coefficient programming (Realtek `COEF` tweaks some laptops and the headset-mode jacks need), GPIO controlled
external amplifiers, digital outputs (S/PDIF, HDMI), input streams (recording), powering down idle widgets, more than
two channels. The Intel PCI quirks above are from memory of Linux's `hda_intel.c`, not tested on a Kaby Lake PCH.

## AC'97

`kernel/drivers/audio/ac97.c`. Class 0x0401 with two I/O windows (mixer and bus master). Leaves cold reset, waits for the
primary codec, resets the mixer, sets master, headphone, mono and PCM volumes to 0 dB (AC'97 volumes are attenuations: 0 is
loudest), and loops the PCM-out engine over a 256 KiB ring of 32 descriptors; the poll keeps the last valid index one behind
the current one so the list is circular, and restarts the engine if it halted.

## libaudio

`#include <audio.h>` (and `<music.h>` for songs and modules, `<chip.h>` / `<modplay.h>` for each kind on its own), linked
into every program. `audio_open(flags)` returns NULL when the machine
has no sound (errno says why, `audio_strerror()` says it in words), `audio_set_format`, `audio_write` (blocking, or
`AUDIO_NONBLOCK` and it returns what fits), `audio_drain`, `audio_flush`, `audio_status`, `audio_get_master` /
`audio_set_master`; plain PCM WAV files (`audio_wav_open` / `_read` / `_seek`, `audio_wav_save`: the older reader, kept); every kind of
sampled-sound file through `<afile.h>` (`afile_open` / `_read` / `_seek`, see Sound file formats), MP3 among them (the decoder alone is `<mp3.h>`); tone and noise generators; the
system sounds (`audio_event`, `audio_event_wait`, `audio_events_enabled`).

## System sounds

Four short sounds, synthesized on the spot (`user/lib/audio/src/events.c`): `login` (a rising bell: C E G, then a high C),
`dialog` (one small bell, E6), `error` (two low buzzes, A3 and E3), `shutdown` (the login tune backwards). They play from
`hakurei-shell` when the desktop opens (and on *Log out*, *Shut down*, *Restart*, where the machine waits for the tune to
end), from Kappa dialogs (`k_messagebox`, `k_confirm_dialog` with an error icon buzzes, `k_input_dialog`), from the login
screen (wrong password: error, shutdown buttons: the tune) and the lock screen (wrong password: error, unlocked: the bell).

The switch, first match wins: the environment variable `HAKUREI_SOUNDS` (`on` or `off`), the file `/Hakurei/etc/hakurei/sounds`
(`on` or `off`), `nosounds` or `sounds=off` on the kernel command line; otherwise they are on. `beep -E NAME` plays one the
way the desktop does, `beep -e NAME` plays it whatever the switch says. The test harness adds `nosounds` to every kernel
command line unless a test passes `Qemu(sounds=True)`.

## Songs and the synthesizer

A song is a text file (`.tms`, documented in the manual page `tms(5)`): a header (`title`, `mood`, `author`, `tempo`,
`loop`), optional instrument definitions, up to six channels (each with a starting instrument, pan and gain), named patterns
and an order list:

```
tms 1
title Shrine Steps at Dawn
tempo 84
channel lead  inst=fm-lead pan=-0.15
channel bass  inst=bass
pattern A
  lead: o5 e4 g8 a8 g4 e4 | o5 d4 e8 g8 e2
  bass: o2 [c4 g4]2 | [a4 >e4 <]2
order A A
```

The notes of a channel are written in a small music macro language: `c d e f g a b` with `+`/`-` and a length (`4` quarter,
`8` eighth, dots), `r` rests, `o4 < >` octaves, `l8` default length, `v12` volume, `q7` gate (staccato to legato), `@name`
instrument, `&` tie, `[ ... ]3` repeat, `w48` wait. Each pattern restarts every channel from `o4 l8 v12 q7` and its own
instrument; channels shorter than the pattern are padded with silence, and `play -i` reports it as a note so a song
is checked for bar alignment before anyone plays it.

The synthesizer (`user/lib/audio/src/chip.c`) gives every channel one monophonic voice: a pulse (50, 25 or 12.5 %, band
limited with PolyBLEP), triangle, saw or noise generator, or a two-operator FM voice (a modulator at a frequency ratio with
feedback bends the carrier's phase, and the bending fades by its own decay: bells, electric pianos, plucks, brass) under an
attack-decay-sustain-release envelope with optional vibrato. There is a ready-made bank of 19 instruments (`lead`, `pulse`,
`bass`, `hat`, `snare`, `kick`, `pad`, `pluck`, `tri-bell`, `thin`, `saw`, `open-hat`, `fm-bell`, `fm-epiano`, `fm-bass`,
`fm-pad`, `fm-pluck`, `fm-lead`, `fm-brass`); a song may define more with `inst N kind key=value ...`. Rendering is 32 kHz
stereo floating point in userland; in the QEMU guest it runs at about ten times real time, so playing and seeking are
cheap (`chip_seek` repositions the event cursors, nothing is replayed). One tempo per song, no tempo changes.

The songs that ship with the system are in `initrd/ScarletDevilMansion/share/music` (installed as
`/ScarletDevilMansion/share/music`): all original, written for this project in made-up scales and progressions, none of
them taken from or modelled on any Touhou melody (the project follows ZUN's fan-work guidelines, see ASSETS.md).

| File | Title | Tempo | Length | Character |
|---|---|---|---|---|
| `shrine-steps.tms` | Shrine Steps at Dawn | 84 | 1:32 | C major pentatonic, FM lead, music-box arpeggios, soft beat |
| `bamboo-lantern.tms` | Bamboo Lantern Walk | 96 | 1:40 | A minor, sixteenth-note arpeggios, FM bells, backbeat |
| `kappa-workshop.tms` | Kappa Workshop Rush | 132 | 1:20 | F major chiptune: square lead, pulse stabs, octave-bouncing bass |
| `moonlit-lake.tms` | Moonlit Lake Ripples | 66 | 1:49 | D minor, slow, FM electric piano, no drums |
| `netherworld-tea.tms` | Netherworld Tea Party | 104 | 1:03 | a waltz (3/4) in E minor and G, FM pluck like a koto |

Write your own with the Notebook, put it in `~/Music` and the Jukebox finds it; `play -i file.tms` checks it first.

## Tracker modules

`user/lib/audio/src/mod.c` (`modplay.h`) plays ProTracker modules, and `music.c` (`music.h`) is the one front that `play` and the
Jukebox use for both kinds: `music_open()` recognises a song or a module by its name or its first bytes (`tms` at the start, a
signature at byte 1080), `music_render()` gives 16-bit stereo frames, `music_seek()` and `music_length()` work for both.

* Read: the 31-sample format with the signatures `M.K.`, `M!K!`, `FLT4`, `4CHN`, `6CHN`, `8CHN`, `OCTA`, `CD81`, `xxCH`
  (10 to 32 channels) and `TDZx`. The whole file is read into memory (at most 12 MiB); a module that is cut short, or whose
  song length or signature is wrong, is refused with a message, a sample that is cut short is padded with silence.
* Played: arpeggio, slide up and down, tone portamento (also with volume slide), vibrato (also with volume slide), tremolo,
  sample offset, volume slide, position jump, set volume, pattern break, set speed and tempo, and from `Exy` fine slides, the
  vibrato and tremolo waveforms, finetune, pattern loop, retrigger, fine volume slides, note cut, note delay and pattern
  delay. Samples are mixed in floating point with linear interpolation at the period's rate (the PAL Amiga clock), channels
  are panned left, right, right, left with 30 % crosstalk, and the sum goes through a soft limiter.
* Not played: `E0x` filter, `E3x` glissando control, `E8x` panning, `EFx` funk repeat, 15-sample modules, S3M, XM and IT
  files, and the quirks of individual trackers (each plays a few effects a little differently). The effects follow the usual
  description of ProTracker's, written from memory; they were not compared with its replay routine sample by sample, and
  **no real tracker tune has been played through the player**: the tests use modules generated by `tests/modtools.py`.
* Tested, against a tick by tick model of each effect that is written down again in Python (`audio_mod_effects`): slide
  up and down, tone portamento (with its speed remembered), vibrato, tremolo, volume slide, speed and tempo, note cut,
  note delay, retrigger, sample offset, pattern loop, finetune, fine slides, position jump, pattern break, pattern delay,
  arpeggio, the end of a song that jumps back, channel panning, pitch and seeking (`audio_mod_module`). Not tested: the
  combined effects `5xy` and `6xy`, the vibrato and tremolo waveforms (`E4x`, `E7x`), fine volume slides (`EAx`, `EBx`), a
  pattern break to a row other than the first, and modules with more than four channels or with finetuned samples.
* The length is found by running the song once without mixing. A position jump back to a row that was already played is
  taken as the end of the song, so a tune that loops for ever is played once and has the length of one pass.
* Seeking runs the song's rows without mixing any sound, which is cheap; voices that were sounding at the target start at
  the right place inside their samples.

`tests/modtools.py` builds the test modules from scratch (`ModBuilder`: a 64-byte sine sample, a short burst, a sample that
starts with silence, patterns of 64 rows by 4 channels) so that every number a test checks can be worked out by hand.

## Sound file formats

`<afile.h>` (`user/lib/audio/src/afile.c` is the front; `flac.c`, `wavext.c`, `aiff.c`, `au.c`, `mp3.c` are the formats) reads the sampled-sound
files that a Touhou music collection or a recording tool leaves on a stick. The kind of a file is found by its first bytes, never by its
name (`afile_probe`); `afile_open` fills an `AudioFileInfo` (format, codec, rate, channels, significant bits, channel mask, length, tags,
and the sample format `afile_read` delivers); `afile_read` gives whole frames in the sound device's own sample format; `afile_seek`;
`afile_render_wav` writes the native decode as a WAV (that is what `play -w` is); `afile_verify` is `play -V`.

The FLAC decoder alone is `<flac.h>`, plain C with no operating-system calls (it reads through a `FlacIO` of a read and an optional seek
callback, which is how the host tests link it to a file or a block of memory): `flac_open(&io, &err)` reads the metadata and gives the
stream's `FlacInfo` (rate, channels, bits, length, MD5, tags, channel mask, seek points); `flac_read(f, out, frames, flags)` returns
interleaved frames as `int32_t` (each sample the plain integer of its bit depth) or, with `FLAC_READ_S16`, as `int16_t`, 0 at the end, or one
negative `FLAC_E_*` code for each damaged spot (already skipped: call again); `flac_seek`, `flac_tell`, `flac_concealed`, `flac_errors`;
`flac_verify` (decode everything, compare the MD5 and the sample count); `flac_strerror`; and the MD5 it needs (`flac_md5_*`).

Every format is decoded to integers (compressed and companded ones to 16 bits, floating point to 32 by rounding and clipping), then packed
into the smallest device format that holds the significant bits: 8-bit unsigned, or signed 16, 24 or 32; a 12-bit sample goes into 16 bits
shifted up, a 20-bit one into 24. More than two channels are mixed down to stereo for playing (`AFILE_DOWNMIX`) by the speaker positions
the file names (or the usual layout for the channel count): front pair 1, centre 0.707 to both, back and side 0.707 to their side, back
centre 0.5 to both, the low frequency channel left out, everything divided by the larger of the two sums so that a loud source cannot clip;
`play -w` and `play -i` keep every channel. A source that is not at 4000 to 192000 Hz cannot be played (the Jukebox lists it with a
warning, `play` says so); `play -w` renders it anyway.

| Format | State |
|---|---|
| FLAC, RFC 9639 | all channel assignments, 1 to 8 channels, 4 to 32 bits per sample (the 33-bit side channel of 32-bit stereo too), every rate and block size code, fixed and variable block size, CONSTANT / VERBATIM / FIXED / LPC (order 1 to 32, any precision and shift), wasted bits, Rice methods 0 and 1 with every partition order and escape codes, CRC-8 and CRC-16 checked, STREAMINFO / SEEKTABLE / VORBIS_COMMENT read, every other block skipped, an ID3v2 tag in front skipped, a stream cut out of a longer one, no length (0 samples declared); **works**. Not done: Ogg FLAC. Tags read: `TITLE` `ARTIST` `ALBUM` `DATE` `GENRE` `TRACKNUMBER` `WAVEFORMATEXTENSIBLE_CHANNEL_MASK` |
| WAV: PCM | 8 bits unsigned, 16, 24, 32; containers wider than the significant bits (12 in 16, 20 or 24 in 32 ...) in a plain or an extensible header; **works** |
| WAV: IEEE float | 32 and 64 bits; **works with a difference**: converted to a 32-bit integer (x * 2^31, rounded, clipped, NaN is silence) because the sound device has no floating point format |
| WAV: A-law, mu-law | **works**, decoded to 16 bits as ITU-T G.711 defines it |
| WAV: IMA ADPCM, Microsoft ADPCM | **works**, decoded to 16 bits, seeking by block, the `fact` chunk trims the padded last block; a block the decoder cannot read (a predictor index that does not exist) is replaced by silence and reported. Microsoft ADPCM's predictor is an arithmetic shift (floor), which Windows' own codec confirmed (reading the specification's "/ 256" as C division gave a different sample for a quarter of the samples: see the verification list) |
| WAV: WAVE_FORMAT_EXTENSIBLE, RF64, BW64 | speaker mask, valid bits, the PCM, float, A-law and mu-law sub formats, a `ds64` chunk; **works**. An extensible header with another sub format is refused with a sentence |
| WAV: a data chunk of size 0 or 0xFFFFFFFF, odd chunk padding, `LIST`/`INFO` tags, chunks after the data | **works** (`INAM` `IART` `IPRD` `ITRK`/`IPRT` `ICRD`; a tag that is not UTF-8 is taken for Latin-1) |
| WAV: other codecs (MP3, WMA, AAC, GSM, ...) | **not done**; named in the error message |
| AIFF, AIFF-C | PCM 1 to 32 bits big endian (left-justified in whole bytes), `NONE` `twos` `in24` `in32` `sowt` `raw ` `fl32` `FL32` `fl64` `FL64` `ulaw` `ULAW` `alaw` `ALAW`; the 80-bit sample rate; `NAME` and `AUTH` as title and artist; **works**. `ima4` and the other compressions: **not done** |
| Sun .au | encodings 1 (mu-law), 2 to 5 (PCM of 8, 16, 24 and 32 bits), 6 and 7 (float), 27 (A-law); unknown data size; **works**. The G.721 and G.723 ADPCM encodings: **not done** |
| MP3: MPEG-1, MPEG-2 and MPEG-2.5 Audio Layer III | every bit rate, CBR and VBR, mono, stereo, dual channel, joint stereo (mid/side, intensity stereo of both kinds), every block type, mixed blocks, the bit reservoir, CRC; Xing/Info, VBRI and LAME headers (length, encoder delay and padding); ID3v1, ID3v1.1, ID3v2.2, 2.3, 2.4 (title, artist, album, track, date, genre, the cover picture), an APE tag at the end; **works**, see "MP3" below. Layers I and II and free format: **not done** (refused with a sentence) |
| Ogg Vorbis, Opus, AAC, WMA | **not done** (see "MP3" below for why Vorbis is harder to check) |

**A bad file.** Every number a file gives is checked before it is used (sizes against the file, counts against the data, channel counts,
rates, partition orders against block sizes, predictor orders, shifts, escape widths, every reconstructed FLAC sample against its bit
depth, which also keeps the 64-bit arithmetic of the predictors from overflowing). A truncated file plays what is there. A FLAC frame that
fails its CRC, a header that is not one or a frame body that is not valid is reported once (`flac_read` returns a negative code, `play`
and the Jukebox say it once and carry on), the decoder looks for the next frame header that checks out, and the samples that were lost
stand as silence (known exactly from the sample or frame number of the next good frame) so the position stays right; a damaged *last*
frame is lost, not replaced. Bytes after the last frame (an ID3v1 or APE tag) are not an error when STREAMINFO says how long the audio is.
A work limit keeps a file made of frame-like headers from costing a whole frame per byte.

**Memory.** A 128 KiB read buffer (it grows to hold one frame if a stream lies about its frame size, 8 MiB at most) and one decoded block of
at most 65535 samples of 8 channels in 64 bits (usually tens of KiB). A 4 GiB FLAC needs no more than a small one.

**Speed.** In the QEMU guest on the development PC (software emulation, no hardware virtualization) a 30 s, 16-bit stereo, 44.1 kHz FLAC
(LPC 8, mid/side, 93 KiB/s of FLAC) is decoded and checked against its MD5 (`play -V`) at 22 to 41 times real time (the PC was busier in
the slow run), and rendered to a WAV (`play -w`, decoding, packing and writing) at 25 to 40 times (test `audio_fmt_flac_speed`, which asserts
only 3 times): decoding such a file takes 2.5 to 5 percent of one CPU, before the Jukebox draws anything.

**Gapless.** When the next track of the Jukebox has the same sample rate, channels and sample size as the one that ends, it is opened and
fed behind what is still queued (the last 300 ms), the counters of the chain go on, and the device stream is never emptied (the title and
the trace line change up to 300 ms before the new music is heard). FLAC has no encoder delay, so an album plays without a gap; a format
change (44.1 kHz to 48 kHz, 16 bits to 24) goes the ordinary way, with a pause.

**How it was verified, and what that does and does not show.**

* `tests/host/test_flac.py` (52 tests, built with AddressSanitizer and UBSan by `tests/host/flactool.c`): `tests/host/flacenc.py` is a FLAC
  *encoder* written from the same RFC that can be told to take every path (all four channel assignments; 4 to 32 bits; 1 to 8 channels;
  every sample rate form; block sizes 1 to 65535, variable block size; FIXED 0 to 4; LPC order 1 to 32 with every precision 1 to 15 and
  shifts; Rice methods 0 and 1, partition orders 0 to 15, every parameter, escape partitions of every width 0 to 31 bits; wasted bits;
  CONSTANT and VERBATIM; silence, one sample, none; full scale noise; 32-bit side channels; SEEKTABLE with placeholders, VORBIS_COMMENT,
  a 5 MiB PICTURE, ID3v2); the PCM that goes in is the oracle and so is the MD5 the encoder writes (hashlib). Damage: a flipped bit in a
  frame body, in a header, in the CRC; a damaged first or last frame; many damaged frames; junk between frames; truncation at every kind
  of place; a lying STREAMINFO (MD5, length, block sizes, frame sizes, channels, bits, rate); absurd metadata; hand-built frames that break one rule
  each with correct CRCs; tiny inputs; a seek table that lies; 300 random seeks in one open stream checked against a full decode;
  and a **mutation fuzz** of 8000 random changes of valid streams (bit flips, bytes, truncations, deleted and duplicated chunks, extreme
  values; each opened, read to the end, seeked in and verified): no fault, no hang.
* `tests/host/test_audio_formats.py` (the WAV family, AIFF, AU and the front): `tests/host/audiogen.py` makes every kind of file and says
  what it must decode to; the C reader must give exactly that, bit for bit, in the delivered format, and `afile_render_wav` must write
  byte for byte the WAV the generator models; seeking, tags, detection by magic bytes, downmixing and damage are checked; a **mutation
  fuzz** of 40000 changes of files of every kind (it found a signed overflow in the Microsoft ADPCM step, fixed). **Independent references**
  (class `Independent`): Python's `audioop` computes G.711 and IMA ADPCM, `wave`, `aifc`, `sunau` and `scipy.io.wavfile` read the files the
  generator writes, so the generator's model of those formats agrees with other implementations. The class `JukeboxScan` runs the Jukebox's
  own folder scan (`add_directory` in `user/bin/jukebox/playlist.c`, cut out of the source and put in front of a stub that prints the path,
  sanitizers on) on trees made for it: byte order, hidden entries and other files left out, music in the folders inside a folder down to three
  levels and no further, the caps (1024 entries read from one folder, 2000 tracks in all), a loop of symbolic links, a missing folder.
* **`tests/host/flac_reference_check.py`** (Windows only): the part a pair written by one person from one text cannot show. Microsoft's own
  FLAC decoder (Media Foundation, `flac_mf_decode.ps1`) reads 13 streams of the test encoder and gives the input PCM byte for byte
  (every channel assignment, LPC 32 at precision 15, both Rice methods, escapes, wasted bits, variable block size, verbatim and constant
  subframes, 8, 12, 16 and 24 bits, 6 channels). Windows' FLAC *encoder* is the reference libFLAC 1.5.0 (it writes `reference libFLAC
  1.5.0 20250211` in its comment block): `flac_mf_encode.ps1` encodes 12 generated files (44.1 to 192 kHz, 16 and 24 bits, 1, 2, 3 and 6
  channels, silence, noise, a sine) and this decoder reads every one with no damage and finds the MD5 libFLAC computed; where the encoder
  did not resample that MD5 is also the MD5 of the PCM that went in, and 200 random seeks in each stream agree with a full decode. So: known
  PCM, through the reference encoder, through this decoder, gives the same PCM. A differential fuzz in the same script makes random valid
  streams (random predictors of every kind with random orders, precisions and shifts, Rice methods, partition orders, escapes, wasted
  bits, a channel assignment per frame, 1 to 6 channels, 8, 16 and 24 bits, variable block sizes from 16 samples): Microsoft's decoder
  and this one both give back the input PCM for every one (631 streams in the first run, 185 in the script). The same script has Windows' own IMA ADPCM, Microsoft
  ADPCM, A-law and mu-law codecs (the same Media Foundation script reads any file Windows knows) decode generated WAV files, mono and
  stereo, and they agree sample for sample with the generator's model. That check found a mistake: Microsoft ADPCM's predictor is an
  arithmetic shift (floor), and the first model, which read the specification's "/ 256" as C division, was wrong for a quarter of the
  samples (fixed in `wavext.c` and `audiogen.py`; the host tests could not have shown it, the reader and the model shared the reading).
* `tests/case_audio_formats.py` (QEMU, prefix `audio_fmt_`): the same files in the guest. `audio_fmt_flac` and `audio_fmt_wav_family` run
  `play -w` on about 40 files and compare the md5 of the WAV that came out with the host's model (so: the guest gives back the PCM that made
  each file, bit for bit, at its own rate), check `play -i`, `play -V`, seeking with `play -s -t -w`; `audio_fmt_damage` (a flipped bit in a frame
  and in a header, a cut file, an MP3-in-WAV, junk, a damaged ADPCM block, the Jukebox list); `audio_fmt_device` plays six files through the
  HDA card and the capture backend and finds the tones at the right pitch, level and side; `audio_fmt_jukebox_list`; `audio_fmt_jukebox_gapless`
  (GUI: two FLAC files are one stretch of sound); `audio_fmt_flac_speed`.

What is **not** shown: nothing here was played on a real sound card or heard by a person; real FLAC files from other encoders than libFLAC
(1.5.0, through Windows' wrapper) were not available; Windows' ADPCM codec takes only the standard seven coefficient pairs, so a Microsoft
ADPCM file with a table of its own is checked against the generator only; the downmix gains are a design choice (checked against a model
of the same formulas); the AIFF 80-bit rate is checked only against the generator (and against `aifc`'s own parsing of the same files).
AIFF, AU, float WAV, RF64 and the tags have no Windows check (Python's `aifc`, `sunau`, `scipy` and the generator are the references).

### MP3

`user/lib/audio/src/mp3.c` (`<mp3.h>`; the tables that no formula gives are in `mp3tab.h`) decodes MPEG audio Layer III, written from the published
descriptions of ISO/IEC 11172-3 (MPEG-1) and 13818-3 (the lower rates of MPEG-2), the MPEG-2.5 extension, the Xing, VBRI and LAME header layouts and the
ID3 specifications; no other decoder's code was looked at. Like `flac.c` it is plain C without operating-system calls (an `Mp3IO` of a read and a seek
callback), so the host tests link the very same source. `afile` wraps it: format `MP3`, codec `MPEG-1 Layer III` (or 2, 2.5), 16-bit samples (rounded to
the nearest, clipped), the bit rate and the cover picture in `AudioFileInfo`.

* **Decoded.** Frame headers of all three versions and all nine sample rates (8 to 48 kHz), every bit rate, CBR and VBR; side information, the bit
  reservoir (`main_data_begin`, checked against what the stream has: a stream cut out of a longer one reports the frames whose data is missing and plays
  them as silence); MPEG-1 scale factors with scale factor selection information (`scfsi`), MPEG-2 scale factors with their four partitions and the
  intensity stereo variant; Huffman decoding with all 29 tables (escape bits up to 13) and both count1 tables; requantization with preemphasis
  (`pretab`), `scalefac_scale` and subblock gains; mid/side and intensity stereo (MPEG-1 positions 0 to 6, MPEG-2 positions with both scales and the
  "illegal" positions), also together; reordering of short blocks; alias reduction; the IMDCT with the windows of all four block types and mixed
  blocks; frequency inversion; the polyphase synthesis filterbank. CRC-16 of protected frames is checked. The length comes from a Xing/Info or VBRI
  frame count when there is one (that frame is not audio); a LAME header's encoder delay plus the decoder's own 529 samples are cut at the start and
  its padding at the end, so an album encoded by LAME plays without gaps. Without such a header `afile_open` counts the frames (it reads the file's
  frame headers once: `play -i`, `-w`, `-V` and playing get the exact length), except with `AFILE_QUICK`, which the Jukebox uses for its list and for
  playing (a gapless switch must not wait for a whole file to be read): then the length is an estimate from the size and the first frame's bit rate,
  shown but never taken as the end. Nothing is cut without a LAME header: the output is every sample of every frame, as the standard's decoder gives it.
* **Tags.** ID3v2.2, 2.3 and 2.4 in front (several tags after each other, an extended header, a footer, unsynchronisation of the whole tag or of one
  frame, the data length indicator, compressed and encrypted frames skipped), text in Latin-1, UTF-16 with either byte order mark, UTF-16BE and UTF-8:
  `TIT2` `TPE1` `TALB` `TRCK` `TYER`/`TDRC` `TCON` (`TT2` `TP1` `TAL` `TRK` `TYE` `TCO` in 2.2); the picture (`APIC`, 2.2's `PIC`): the front cover if there
  is one, else the first, given as an offset and a size in the file (a picture whose bytes are unsynchronised is not given). ID3v1 and v1.1 (the track) at
  the end; ID3v2 wins where both say something. An APE tag before the ID3v1 tag is left out of the audio (its fields are not read).
* **Refused.** Layers I and II, free format (bit rate index 0), a stream that changes its sample rate or its number of channels (the frames of the other
  kind are skipped as junk). **Approximated:** mixed blocks at 8 kHz (MPEG-2.5), whose band tables do not line up with the 36 lines of the long part:
  decoded with the same rules as the other rates, never seen in a real file and not compared with anything.
* **Arithmetic.** Single precision floating point. The tables that a formula gives (the IMDCT and synthesis cosines and windows, `x^(4/3)`, the powers of
  `2^(1/4)`, the alias and intensity factors) are computed at the first open by the decoder's own sine, cosine and cube root (Taylor series and Newton's
  method in double precision), never by the C library, and no expression depends on contraction or reassociation, so gcc on the host and clang in the
  guest give the same samples bit for bit (`mp3_render` and `mp3_speed` compare them). The synthesis computes its 32-point DCT by halves (Lee's
  factorization), the IMDCT uses the symmetries of its output (18 sums of 18 products), and subbands above the last non-zero line are not transformed.
* **Damage.** A frame whose side information or Huffman data does not hold together, or whose CRC fails, is reported once (`mp3_read` returns a
  negative code; `play` and the Jukebox say it once and carry on) and decoded as silence of its own length, so the position stays right; bytes that are
  not a frame are skipped to the next header that is followed by another one (no samples are lost: junk never enters the bit reservoir); a file cut in
  the middle of a frame says so and gives the whole frames before the cut; bytes after the last frame that are not a frame (an unknown tag) end the
  stream quietly. Every value from the stream is checked before it is used (big values, region boundaries, table numbers, `part2_3_length` against the
  data there is, scale factor band indexes, the reservoir, tag sizes).
* **Memory.** A 64 KiB read buffer, the decoder's state (about 30 KiB: the reservoir, the overlap, the synthesis filter's memory, one frame of output)
  and, once a file has been seeked in or its frames counted, the file offsets of its frames (4 bytes a frame, about 550 KiB for an hour at 44.1 kHz).
  Tables: about 60 KiB, shared by every decoder of the program.
* **Seeking** is exact: the frames before the target are walked header by header (and remembered), the bit reservoir is refilled from as far back as
  the target's previous frame may refer to, that previous frame is decoded and thrown away (which brings the overlap of the IMDCT and the synthesis
  filter to the state a decode from the start would have), and the samples of the target's frame before the target are dropped: what is read after a
  seek is bit for bit what a decode from the start gives there (`seektest`: 300 random seeks in each of six kinds of stream).
* **Speed.** In the QEMU guest on the development PC (software emulation, a PC busy with other agents' guests): a 30 s, 128 kbit/s, 44.1 kHz stereo file
  is decoded (`play -V`) at 12 to 16 times real time and rendered to a WAV (`play -w`) at 12 to 19 times (two runs of `mp3_speed`, which asserts 1.5,
  with the other agents' guests running: 15.5 and 18.6, then 12.4 and 12.0): 5 to 8 percent of one CPU while the Jukebox plays it. Before the synthesis's DCT was done by halves (80 products a time slot instead of 1024) it was 11.8 and 10.9
  times; the IMDCT (324 products a subband) is now about half of the work and the next thing to make faster.

**How it was checked.** MP3 decoders are not bit-exact with each other: ISO/IEC 11172-4 judges a decoder by the RMS of its difference from the reference
decoder, less than 2^-15/sqrt(12) of full scale (0.29 of a 16-bit step) for "full accuracy" and 2^-11/sqrt(12) (4.6 steps) for "limited accuracy". There is
no MP3 tool in WSL and nothing may be downloaded, but Windows has an MP3 encoder and an MP3 decoder (Media Foundation), and that is the oracle:

* `tests/host/mp3_reference_check.py` (Windows; about two minutes) writes synthetic signals as WAV files (tones, a logarithmic sweep, white noise, one
  noise in both channels, silence, clicks that force short blocks, a square wave, a signal near full scale, chords; mono and stereo; every sample rate),
  has **Windows' encoder** make 30 MP3 files of them (`tests/host/mp3_mf.ps1 -EncodeList`: `Windows.Media.Transcoding` with
  `MediaEncodingProfile.CreateMp3`; it writes MPEG-1, MPEG-2 and MPEG-2.5 streams, joint stereo with mid/side and intensity stereo, all four block
  types), has **Windows' decoder** decode them to 32-bit floating point (`-DecodeList -Float`: a Media Foundation source reader), decodes them with this
  decoder (`tests/host/mp3tool.c decode --float` in WSL) and compares. Windows' decoder leaves out the first 528 samples (the filterbank's delay) and
  clips its floating point output to full scale; the comparison finds the lag (it must be 528) and clips this decoder's output the same way.
* The same script has `tests/host/mp3gen.py`, a Layer III *writer* of this project (not an encoder: it puts chosen quantized values, scale factors and
  block types into valid frames), make 19 more streams that use what Windows' encoder does not: **every code word of all 29 Huffman tables** (each table
  number with its own escape bits), mixed blocks (MPEG-1 and MPEG-2, one and two tables), start and stop blocks of MPEG-2 and 2.5 with two tables, scale
  factor selection information, CRC-protected frames of MPEG-1 and 2, intensity stereo with every position in long and short blocks (MPEG-1, also with
  mid/side; MPEG-2 with both scales and illegal positions), a variable bit rate stream (32 to 256 kbit/s frame by frame) behind a Xing frame, and a bit
  reservoir used to its limit with the padding bit on and off. The writer reads its
  tables from the decoder's `mp3tab.h`, so a wrong table entry would be wrong in both: Windows' decoder reading the writer's streams is what shows that the
  tables are right.
* **Result (2026-12-15): all 49 streams agree.** The largest RMS difference is 0.574 of a 16-bit step and the largest single difference 1.02 steps; the
  difference is white noise of 0.4 to 0.57 steps on every kind of signal, which is Windows' decoder rounding inside (it is not at "full accuracy"
  itself; this decoder computes in floating point throughout). Per stream: sine 0.407, sweep 0.392, white noise 0.494, correlated noise 0.510, silence
  0 (both exactly zero), clicks 0.563, square 0.315, near full scale 0.434 (689 samples beyond full scale), chords 0.506 (44.1 kHz stereo at 128 kbit/s);
  44.1 kHz mono 0.377 and 0.563; 320 and 32 kbit/s 0.486 and 0.504; 48 kHz 0.388 and 0.568; 32 kHz 0.494 and 0.564; MPEG-2 at 16, 22.05 and 24 kHz 0.376
  to 0.574; MPEG-2.5 at 8, 11.025 and 12 kHz 0.391 to 0.562; the generated streams 0.511 to 0.558 (the full table: `build/mp3-reference/report.txt`).
* **What the comparison found**, both cases where the text can be read two ways: (1) intensity stereo in the highest band (long band 21, short band 12),
  which has no scale factor in the stream: Windows takes its position as 0 (the value of a scale factor that is not sent), not the position of the band
  below; the first version copied the band below and differed wherever the left channel had anything above 16 kHz. (2) Where region 1 of the Huffman
  data starts in an MPEG-2 mixed block: after eight entries of the block's own band list (the long bands up to line 36, then the short bands one window at
  a time), line 48 at 16 to 24 kHz; line 36 and long band 8 (54) both decode Windows' streams wrongly, which streams written with each candidate showed.
* `tests/host/test_mp3.py` (WSL, sanitizers): the Huffman tables are complete prefix codes (Kraft sum exactly 1, no word the beginning of another), the
  synthesis window's prototype filter is smooth and peaks in the middle, the band tables are sane; every code word decodes; silence is exactly zero; the
  LAME delay and padding cut exactly what they say; Xing and VBRI frame counts; the estimate and the count of frames; ID3v2.2/2.3/2.4 in every text encoding,
  unsynchronisation, footers, extended headers, pictures at the right offset, ID3v1/1.1, APE, padding (the audio is the same with and without tags); 300
  random seeks in each of six kinds of stream equal a full decode; a stream cut at 48 places gives exactly the frames before the cut; junk between frames
  costs no sample; a damaged frame is silence of its own length and everything two frames on is exact again; a CRC failure; a stream cut out of a longer
  one; a mutation fuzz of 4000 damaged streams (bit flips, bytes, cuts, deleted and duplicated chunks, extreme values; each opened, read to the end,
  seeked in, scanned; of the writer's streams with tags, CRC, a LAME header and joint stereo, and of three of Windows' when they are there) with no
  fault and no hang; and the class `AgainstWindows` compares the files `mp3_reference_check.py` left in `build/mp3-reference`.
* `tests/case_mp3.py` (QEMU): `mp3_render` (ten files of every version, tags of 2.3 and 2.4: the guest's `play -w` equals the host decoder bit for bit,
  `play -V`, four seeks with `play -s -t -w`, `play -i`), `mp3_damage` (cut, junk, a damaged frame, a fake: the same samples as the host, the messages,
  `play -V`, the Jukebox's list), `mp3_jukebox_list`, `mp3_jukebox_cover` (GUI: the trace names the cover, the screen shows it), `mp3_device` (`play`
  through the HDA card and the capture backend: 1000 Hz at 0.5 on the left, 440 Hz at 0.3 on the right, then an MPEG-2 sweep), `mp3_speed`. All six
  pass (2026-12-15, on the branch's last build).

What is **not** shown: no MP3 from another encoder (LAME, ffmpeg, iTunes) was available, so the LAME header's delay and padding are checked only against
the writer's own headers (the layout is the one LAME documents, not compared with a LAME file), and so are VBRI headers; Windows' encoder writes neither
(it writes an ID3v2 tag with an iTunes gapless comment, which is not read). Free format and Layers I and II are not decoded. Nothing was played on a real
sound card or heard by a person.

**Vorbis** is harder: nothing independent is installed (no libvorbis, no ffmpeg; the Web Media Extensions are not part of Windows 10/11 by default), so a
Vorbis decoder could only be tested against an encoder written for the purpose.

## Reimu's Jukebox

`user/bin/jukebox/` (`jukebox.h` state, `player.c` loading, feeding and analysis, `playlist.c`, `ui.c`, `main.c`); listed in
the start menu as *Reimu's Jukebox*, window title "Jukebox - <song>". The window is the Prismriver Concert Hall: a stage with
curtains and spotlights where Lunasa (violin, the low part of the sound), Merlin (trumpet, the middle) and Lyrica (keyboard,
the high part) bob and glow with the music, and an orchestra pit below that is a 32 band spectrum with peak caps. On the left
the playlist (the shipped songs, then `~/Music` and the folders inside it, three levels deep, each sorted by name: `*.tms`, `*.mod`, `*.flac`, `*.wav`, `*.aif`/`*.aiff`/`*.aifc`, `*.au`, `*.mp3`; then anything opened with *Open music...*); under the stage
the title and mood, a seek bar with the time, previous / play-pause / stop / next, and the master volume with a mute
button. Keys and options are in `jukebox(1)`; `--trace` prints one line per event (the tests read those), `--list` prints the
playlist and exits.

How it plays: no thread and no helper process. The window's tick (45 ms while playing) asks the kernel how much is queued
(`AUDIO_GET_STATUS`), renders or reads more until about 450 ms are queued, and writes it with a non-blocking stream. The
position shown is what has been rendered minus what is still queued and in the hardware ring. Pausing, seeking and stopping
flush the stream (heard at once) and, on resume, seek the source to the remembered position. The levels come from a 512
point FFT of the audio around the position being heard. Sound files (FLAC, WAV in all its kinds, AIFF, AU, MP3: see Sound file
formats) stream from disk through `afile`; their tags give the list entry its title ("Artist - Title") and the album and format
(`FLAC 44.1 kHz 16-bit stereo`, `MP3 128 kbit/s 44.1 kHz stereo`) go on the second line; an MP3's cover picture (ID3v2 `APIC`, decoded by libimg when the
track is loaded) is shown small in front of the title and, when the stage has room above the sisters, in a gold frame on the back wall (`--list` prints
a second line for a file with a cover: the album and format and the picture's kind and size); a file that does not parse stays in the list with a warning icon and
the decoder's message (a song or module likewise); a file the user names, or opens with *Open music...*, is looked into whatever its name is.
A damaged spot in a FLAC file is skipped and said once in the status line. When the next track has the same rate, channels and sample
size, it is opened behind the one that ends and the stream is never emptied (gapless, see above).

## The panel's volume control

`user/bin/hakurei-shell/volume.c`: a speaker in the tray, drawn only if `/dev/audio` exists. Click for a small popup with a
slider and a Mute button, scroll over it to change the volume by 5, middle click to mute. It reads the kernel's master
volume twice a second, so `volume 30` in a terminal shows up there.

## Debugging on a real machine

* `cat /proc/audio`: state (idle, running, stalled), the controller and codec, every pin with its configuration word, jack
  sense and path, counters (mixed, played, underruns), one line per open stream.
* `dmesg | grep Nitori`: what the drivers decided. Kernel command line words: `noaudio` (no sound drivers), `audio.idle=MS`,
  `hda.dump`, `hda.imm`, `hda.posbuf`, `nosounds`.
* `volume`, `beep`, `beep -w noise -a 10`, `play -i song.tms` (needs no device), `play song.tms`.
* No sound from a jack that `/proc/audio` lists as `on`: check `volume` (not muted?), try the other jack, look at the `other
  pin` lines (a pin the BIOS declared unused is never driven) and send the `hda.dump` output.
* No `/dev/audio` and no `hda ...: looking for a codec` line in `dmesg | grep Nitori`: the driver only looks at PCI class
  0x0403 (HD Audio). If the BIOS presents the controller as class 0x0401 ("multimedia audio", the Intel DSP mode that some
  BIOSes offer), it is not looked at; `lspci`-style output of the machine (`cat /proc/pci` if there is one) would show it. Set
  the BIOS option to plain HD Audio, or extend `hda_init()` to try 0x0401 devices from Intel.

## Tests

`python tests/run_all.py audio_` runs `tests/case_audio.py` (about ten minutes; `tests/modtools.py` builds the tracker modules
it plays). The harness (`tools/qemu.py`) takes
`Qemu(audio="hda" | "hda-duplex" | "hda-micro" | "hda-nocodec" | "ac97", sounds=True|False)`: a sound card and an `-audiodev wav` backend writing
`build/<name>-audio.wav`; the file is complete once `vm.stop()` has run. The host side parses it with numpy
(`tests/audiotools.py`: loud segments, dominant frequency, peak, band power). The guest clock can be several times slower
than wall time, so tests never depend on how long the guest takes: they find the loud stretches of the recording and measure
those. `tests/guitext.py` finds text on a screenshot by rendering it with the desktop's own 8x16 font.

A host that is busy with other things can starve the guest for longer than the mixer's 100 ms lead; the hardware then plays
silence (that is the design: an underrun is silence), and the recording has gaps and jumps that are not faults. The tests
that look at the waveform ask the guest for the `underruns` counter in `/proc/audio` before they stop it, and a test that
fails while the counter is not zero is run again, up to three times (`starved_retry` in `tests/case_audio.py`); a real fault
repeats every time. The GUI tests (`audio_jukebox`, `audio_desktop_sounds`, `audio_panel_volume`) are not wrapped that way.

* `audio_hda_tone` -- a 440 Hz `beep` has the right pitch, level (0.5 at volume 100) and purity; `/proc/audio` names the card.
* `audio_mix_two_clients` -- two programs at once: both frequencies are present; two full-scale tones that beat against each
  other are limited below full scale and never wrap around.
* `audio_volume_and_mute` -- `volume` reads back, the quadratic curve, mute, relative changes, clamping, usage errors.
* `audio_format_conversion` -- mono 22050 Hz 8-bit, stereo 44100 Hz 16-bit and mono 11025 Hz 24-bit streams come out at the
  right pitch and level.
* `audio_underrun_is_silence` -- `play -g 2000 a.wav b.wav` keeps the stream open and starved for two seconds: the gap in the
  capture is exact silence, the underrun is counted, both tones are intact.
* `audio_no_device` -- no sound card: no `/dev/audio`, no `/proc/audio`, no `[Nitori]` line, and `beep`, `play` and `volume`
  say "no sound device" with status 1; `beep -o file.wav` still works.
* `audio_hda_no_codec` -- an HDA controller with nothing on its link (`hda-nocodec`): the driver logs "no codec answered",
  there is no `/dev/audio`, the tools say so, and the machine carries on.
* `audio_hda_micro_codec` -- QEMU's third codec, `hda-micro` (a speaker pin and a microphone pin): the speaker is chosen, the
  microphone is listed and left alone, and the tone is right.
* `audio_hda_graph` -- boots the guest and runs `hdatest` (`tests/host/hdatest.c`, built as the guest program
  `user/bin/hdatest` because the Windows host has no C library headers): 62 checks of the output planner on twelve codec
  descriptions, most of them invented Realtek-style trees (desktop and laptop shapes, a shared selector, loops, HDMI-only, a
  converter without 48 kHz, ...).
* `audio_hda_fallbacks` -- the duplex codec, immediate commands instead of CORB/RIRB, the position buffer instead of LPIB,
  `hda.dump`.
* `audio_songs` -- every shipped song parses, is bar-aligned (no padding notes), has a length of 45 s to 4 min and a sane
  level, and is listed by `jukebox --list`; broken song files give the right messages.
* `audio_song_timing_and_pitch` -- four quarter notes at 120 bpm are 0.5 s apart and A4, B4, C5; an FM whole note lasts about
  2 s and sounds at E5.
* `audio_mod_effects` -- a second generated module (`tests/modtools.py`) has one section for each effect, with silence
  between them; it is rendered to a WAV file with `play -w` (so the guest's speed cannot starve the playing), played, and
  the recording is compared with a model of what each effect does tick by tick: the measured pitches agree with the model to
  a tenth of a hertz, the tremolo peaks to three decimals, the speed, tempo, cut, delay and retrigger timings to 5 ms.
* `audio_mod_module` -- a module made by the test (one 64-byte sine sample, 4 channels, two patterns) is described by
  `play -i` (title, channels, 23 rows of 120 ms), listed by `jukebox --list`, recognised by its signature under another
  name and refused when it is junk; played, it has 259 Hz on the left, 518 Hz after the octave jump, 259 Hz on the right,
  then an arpeggio with three equal spectral peaks, and `play -s` lands on the same arpeggio.
* `audio_jukebox` -- starts the Jukebox on the desktop, sees the song title in the window (font-rendered match), checks that
  the music reaches the sound card, pauses, skips, seeks with the mouse, sets the volume with the mouse, mutes, quits; then
  starts it again with a generated `.mod` first in the list, which is heard at the right pitches and followed by the next song.
* `audio_system_sounds` -- the switch: `nosounds`, `HAKUREI_SOUNDS=on|off`, `beep -E` and `beep -e`; the bell is E6, the error
  sound is low, the shutdown tune ends on C5.
* `audio_desktop_sounds` -- the desktop plays the login chime when it opens; the login screen buzzes at a wrong password.
* `audio_panel_volume` -- click the speaker in the panel, drag the slider, `volume` agrees; Mute and Unmute.
* `audio_ac97_tone` -- the AC'97 path, with a 22050 Hz 8-bit client as well.

`python tests/run_all.py audio_fmt_` runs `tests/case_audio_formats.py` (about three minutes; the FLAC files are encoded by the host in pure Python
the first time and cached in `build/audiofmt-cache`): `audio_fmt_flac`, `audio_fmt_wav_family`, `audio_fmt_damage`, `audio_fmt_device`,
`audio_fmt_jukebox_list`, `audio_fmt_jukebox_gapless`, `audio_fmt_flac_speed` (see Sound file formats for what each does). The host tests need
no QEMU: `python tools/hosttest.py discover -s tests/host -p "test_flac.py"` and `-p "test_audio_formats.py"` (WSL's Ubuntu with gcc and Python 3.12,
which still has `audioop`, `aifc` and `sunau`); `python tests/host/flac_reference_check.py` (Windows) checks the FLAC decoder against Microsoft's
decoder and the reference libFLAC.

MP3 (see "MP3" under Sound file formats for what each test shows):

* `python tools/qemu-slot.py --slots 3 -- python tests/run_all.py mp3_` runs `tests/case_mp3.py` (about four minutes; the MP3 files are made by Windows'
  encoder the first time and cached in `build/mp3-cache`, so these tests run on Windows only): `mp3_render`, `mp3_damage`, `mp3_jukebox_list`,
  `mp3_jukebox_cover`, `mp3_device`, `mp3_speed`.
* `python tests/host/mp3_reference_check.py` (Windows, about two minutes; `--keep` reuses the files and Windows' decodes of an earlier run): the 49
  streams against Windows' decoder, a table of the differences, and the coverage of the decoder's paths and code words (`mp3tool stats`).
* `python tools/hosttest.py discover -s tests/host -p "test_mp3.py"` (WSL, about five minutes, most of it the fuzz; `MP3_FUZZ=N` sets its size): 28
  tests; the class `AgainstWindows` uses what `mp3_reference_check.py` left in `build/mp3-reference` and is skipped without it.
* Tools: `tests/host/mp3tool.c` (the decoder on the host: `info`, `decode [--float]`, `seek`, `seektest`, `scan`, `fuzz`, `stats`; `MP3_TRACE=1` prints a
  line per granule), `tests/host/mp3gen.py` (the Layer III writer), `tests/host/mp3files.py` (signals, Windows' encoder with its cache, ID3 tags, a PNG
  writer for covers), `tests/host/mp3_mf.ps1` (Windows' encoder and decoder from PowerShell, no SDK).

## Known limits and what is left

* Nothing has run on real hardware (see "Not verified" under Intel HDA). The first thing to do on the Dell is
  `cat /proc/audio`, `dmesg | grep Nitori` and `beep`.
* The songs were never listened to; they are written to be bar-aligned, in key, and at sane levels, which is what is
  measured. The mix is quiet at the default master volume of 60 (peaks around 0.2 of full scale): turn it up.
* Ogg Vorbis, Opus, AAC and WMA files are not read, nor MP3's Layers I and II (see Sound file formats); Ogg FLAC is not either.
* Only ProTracker `.mod` files are read (see Tracker modules); S3M, XM and IT are not, and the `.mod` player has been
  heard by no one: no real tracker tune has been played through it. One tempo per `.tms` song. Voices are monophonic
  (chords are written as arpeggios or on several channels). No recording, no per-application volume in the panel (the
  Jukebox and the panel move the master volume).
* `play -g` exists because gapsh's `( a; b ) | cmd` closes the pipe after the first command of the group; not looked into.
* A guest that the host starves for more than a second can still make the hardware lap the ring and repeat old sound
  (`underruns` in `/proc/audio` counts the dry spells).

## State when paused

**Merged into main on 2026-11-03** (`integration/2026-11-03o`, with the Jukebox's launcher icon changed to the moon because the Browser has the torii, and
`audio_jukebox` calibrated to the desktop's proportional font). What follows is the state at the pause; the tests (`audio_*`, 19 of them) pass on the merge in QEMU.
The generic codec path walk has not run on real hardware since the merge: check `beep` on the Dell after the next push.

Branch `worktree-agent-a3d380c78d6285728`; its head is a few documentation-only commits on top of `37ba4c7`,
the working tree is clean, and it builds with `python tools/build.py`. The last
merge of `main` (up to `3265225`: USB mass storage, network drivers, Explorer, priorities, job control) is in; it merged
without conflicts in code (one in `docs/REAL_HARDWARE.md`, resolved by keeping both sides). Nothing is pushed.
`main` has moved on since (`6be638f`, with the media work): merging it now conflicts in one place,
`user/bin/hakurei-shell/launch.c`, where `main` adds *Gensokyo Gallery* and this branch adds *Reimu's Jukebox* after the
Sketchbook; keep both lines.

* **Done**: everything in the Status table above: the audio core, the HDA driver with the codec graph planner and its unit
  tests, the AC'97 driver, libaudio, `beep` / `play` / `volume`, the chiptune and FM song engine with five original songs, the
  ProTracker module player, Reimu's Jukebox, the system sounds, the panel's volume control, the manual pages, this document.
* **Half done**: nothing is left half done in the tree.
* **Not started**: S3M, XM and IT readers, recording (capture), digital outputs (S/PDIF, HDMI), Realtek `COEF` and GPIO
  quirks, looking at an HD Audio controller that the BIOS shows as class 0x0401 (Intel DSP mode), a shutdown hook that stops
  the DMA engine.
* **Tests**: `python tests/run_all.py manual,audio_`: 20 of 20 pass (19 audio tests and the manual-page test), run on the
  tree before the last merge of `main`. A full run of the whole suite on the final merged tree was stopped by the pause: 207
  tests passed, none failed, and 39 were not reached (the last `usb_*`, all `usbstor_*` and the `vi_*` tests, none of which
  touch sound). The full run before that (192 tests, `main` as of `b5cbb37`) had one failure, `audio_mix_two_clients`: the
  busy host had starved the guest, the recording had two stretches of silence (an underrun is silence by design) and the
  test saw them as jumps; the waveform tests now ask the guest for its `underruns` counter and run again when it was not
  zero (`starved_retry`), and the test passes since. GUI tests (`audio_panel_volume` once) can fail when the host is
  busy because the mouse pointer lags; the panel test now tries up to three times.

## How to resume

1. `git status` (clean), `python tools/build.py`.
2. `python tests/run_all.py manual,audio_` (about five minutes on a quiet host). Then the tests that the pause cut off:
   `python tests/run_all.py usb,vi_`.
3. To hear it on the host: `tools/qemu.py run` has no audio option yet. The tests use `Qemu(audio="hda")`, which records
   into a WAV file; for a live sound output give QEMU an `-audiodev` of the host (for example `dsound` on Windows; not tried
   here) together with `-device intel-hda,id=hda0 -device hda-output,bus=hda0.0,audiodev=NAME`, then `beep`, `volume`,
   `play /ScarletDevilMansion/share/music/*.tms` or the Jukebox from the start menu.
4. The next steps in order of value: run it on the Dell (`cat /proc/audio`, `dmesg | grep Nitori`, `beep`; send the output of
   `hda.dump` on the kernel command line if there is no sound), then listen to the songs and the module player and fix what
   the ears find, then the S3M reader, then recording.
