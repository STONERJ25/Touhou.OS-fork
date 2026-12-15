/*
 * mp3.h: an MPEG audio Layer III decoder ("MP3": MPEG-1, ISO/IEC 11172-3; the lower sample rates of MPEG-2, ISO/IEC 13818-3; and the
 * MPEG-2.5 extension), written from the published descriptions of the format and nothing else, plus the ID3 tags MP3 files carry.
 *
 * Like flac.h, the core (src/mp3.c) is plain C with no operating-system calls: it reads through an Mp3IO (a read callback and a seek
 * callback), so the very same source runs in a user program (src/afile.c wraps a file descriptor) and in the host tests
 * (tests/host/mp3tool.c wraps a FILE or a block of memory, with AddressSanitizer and UBSan on).
 *
 *     Mp3IO io = { ctx, my_read, my_seek, file_size };
 *     int err;
 *     Mp3 *m = mp3_open(&io, &err);                   // tags, the first frame, the Xing/Info/VBRI/LAME header; NULL and an MP3_E_* code otherwise
 *     const Mp3Info *in = mp3_info(m);                // rate, channels, length, bit rate, tags, where the cover picture is
 *     int16_t pcm[1152 * 2];
 *     for (;;) {
 *         ssize_t n = mp3_read(m, pcm, 1152);         // interleaved frames; 0 at the end; a negative code is one damaged spot
 *         if (n == 0) break;                          //   (already skipped: call again)
 *         if (n < 0) { log(mp3_strerror(n)); continue; }
 *         use(pcm, n);
 *     }
 *     mp3_close(m);
 *
 * What is decoded: Layer III of MPEG-1 (32, 44.1, 48 kHz), MPEG-2 (16, 22.05, 24 kHz) and MPEG-2.5 (8, 11.025, 12 kHz), every bit rate,
 * constant and variable, mono, stereo, dual channel and joint stereo (mid/side and intensity stereo, both versions of intensity
 * stereo), long, short, start, stop and mixed blocks, the bit reservoir, every Huffman table with its escape bits, both count1 tables,
 * scale factor selection information, preemphasis of the scale factors (pretab), subblock gains, CRC-protected frames (the CRC is
 * checked). The length comes from a Xing/Info or VBRI header when there is one (and a LAME header's encoder delay and padding are
 * taken off, so albums play without gaps), otherwise from the frame headers. Not decoded: free-format streams (bit rate index 0) and
 * Layers I and II, which are refused with a sentence.
 *
 * Arithmetic is single precision floating point, written so that the host build (gcc) and the guest build (clang) give the same
 * samples bit for bit: the tables are computed by the decoder's own routines (no libm), and no expression depends on contraction or
 * reassociation. Output is 16-bit PCM, rounded to the nearest and clipped (mp3_read), or the floating point samples before that
 * (mp3_read_float, full scale = 1.0).
 *
 * Damage is survivable: a frame whose header, side information or Huffman data does not hold together, or whose CRC fails, is
 * reported once (mp3_read returns a negative code), its granules are decoded as silence (the overlap of the previous one fades out as
 * it would), and the position stays right; bytes that are not a frame are skipped to the next frame header that is followed by
 * another one. Every value from the stream is checked before it is used.
 */
#ifndef LIBAUDIO_MP3_H
#define LIBAUDIO_MP3_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/types.h>

#define MP3_TAG_MAX 128

typedef struct Mp3 Mp3;                                 /* a decoder (opaque) */

typedef struct Mp3IO {
    void *ctx;
    ssize_t (*read)(void *ctx, void *buf, size_t n);    /* bytes read (may be fewer than n), 0 at the end of the data, negative on error */
    int (*seek)(void *ctx, uint64_t offset);            /* absolute; 0 on success, negative on error (required) */
    uint64_t size;                                      /* length of the file in bytes (required: tags at the end, the length estimate) */
} Mp3IO;

typedef struct Mp3Tags {                                /* UTF-8, control characters replaced, cut at a character; "" if absent */
    char title[MP3_TAG_MAX], artist[MP3_TAG_MAX], album[MP3_TAG_MAX], date[32], genre[64], track[16];
    /* The front cover (or, without one, the first picture) of an ID3v2 tag: where its bytes are in the file. A picture of a tag with
     * unsynchronisation is not given (its bytes are not stored as they are). */
    uint64_t picture_offset;
    uint32_t picture_size;                              /* 0: none */
    char     picture_mime[32];                          /* "image/jpeg", "image/png", ... (ID3v2.2's "JPG" and "PNG" are translated) */
    uint8_t  picture_type;                              /* 3 = front cover, ... (ID3v2's APIC picture types) */
    uint8_t  id3v1, id3v2;                              /* 1 if an ID3v1 tag was read; the major version (2, 3, 4) of an ID3v2 tag that was read, or 0 */
} Mp3Tags;

typedef struct Mp3Info {
    uint32_t rate;                                      /* Hz */
    uint32_t channels;                                  /* 1 or 2 */
    uint32_t version;                                   /* 10 = MPEG-1, 20 = MPEG-2, 25 = MPEG-2.5 */
    uint32_t layer;                                     /* 3 */
    uint32_t samples_per_frame;                         /* 1152 (MPEG-1) or 576 */
    uint32_t bitrate;                                   /* kbit/s: of the first frame, or the average when the stream is VBR and its length is known */
    bool     vbr;                                       /* a Xing or VBRI header says so (or the bit rate changes between the first frames) */
    char     mode[16];                                  /* "stereo", "joint stereo", "dual channel", "mono" */
    uint64_t total_samples;                             /* per channel, what mp3_read will deliver; an estimate when !length_exact */
    bool     length_exact;                              /* from a Xing/Info/VBRI frame count or from counting the frames */
    uint32_t frames;                                    /* audio frames (from the header that says so, or counted, or estimated) */
    uint32_t enc_delay, enc_padding;                    /* samples, from a LAME header (0 without one): taken off the start and the end */
    char     encoder[24];                               /* "LAME3.100", "Xing", "VBRI", or "" */
    bool     crc;                                       /* the frames carry a CRC-16 (checked) */
    uint64_t first_frame_offset;                        /* file offset of the first frame (the Xing/Info/VBRI frame if there is one) */
    uint64_t audio_end;                                 /* file offset where the frames end (an ID3v1 or APE tag after them is left out) */
    uint32_t id3v2_bytes;                               /* ID3v2 tags in front of the stream */
    Mp3Tags  tags;
} Mp3Info;

/* Negative values: every one from MP3_E_SYNC on is a damaged spot in the audio that mp3_read has already skipped. */
enum {
    MP3_OK            = 0,
    MP3_E_IO          = -1,     /* the read or seek callback failed */
    MP3_E_NOMEM       = -2,
    MP3_E_NOTMP3      = -3,     /* no two MPEG audio frame headers in a row near the start */
    MP3_E_UNSUPPORTED = -4,     /* Layer I or II, free format, a reserved sample rate */
    MP3_E_ARG         = -5,
    MP3_E_SYNC        = -6,     /* bytes that are not a frame were skipped to find the next one */
    MP3_E_CRC         = -7,     /* a frame failed its CRC-16: decoded as silence */
    MP3_E_FRAME       = -8,     /* the side information or the Huffman data of a frame do not hold together: decoded as silence */
    MP3_E_RESERVOIR   = -9,     /* a frame needs bytes of the bit reservoir that the stream never had (it was cut out of a longer one) */
    MP3_E_TRUNCATED   = -10     /* the stream ends in the middle of a frame */
};

const char *mp3_strerror(int code);

Mp3 *mp3_open(const Mp3IO *io, int *err);
void mp3_close(Mp3 *m);
const Mp3Info *mp3_info(const Mp3 *m);

/* Reads up to `frames` frames (one sample per channel) as interleaved int16_t (mp3_read) or float (mp3_read_float, before rounding and
 * clipping). Returns the number of frames, 0 at the end, or a negative MP3_E_* code that reports one damaged spot (nothing was written
 * by that call; the spot has been skipped and stands as silence of its own length; call again). */
ssize_t mp3_read(Mp3 *m, int16_t *out, size_t frames);
ssize_t mp3_read_float(Mp3 *m, float *out, size_t frames);

/* Seeks to a sample (per channel), exactly: the samples read after it are the ones a read from the start would give there. The frames
 * before it are walked once (header by header, nothing decoded) and remembered, so the second seek into the same stretch is cheap.
 * Seeking past the end puts the position at the end. 0 or a negative code. */
int      mp3_seek(Mp3 *m, uint64_t sample);
uint64_t mp3_tell(const Mp3 *m);
uint64_t mp3_concealed(const Mp3 *m);                   /* samples of silence that stand in for damaged audio so far */
uint32_t mp3_errors(const Mp3 *m);                      /* damaged spots reported so far */

/* Counts the frames from the first to the last (headers only) and makes the length exact (a stream without a Xing/Info/VBRI header
 * has only an estimate from its size until then). Returns 0 or a negative code; the position is kept. */
int      mp3_scan(Mp3 *m);

/* Do these bytes start with MPEG audio Layer III frames? A frame header (MPEG-1, 2 or 2.5) whose frame is followed by another frame header of the
 * same stream, or whose frame is exactly the n bytes given (pass the first 4 KiB of a file, or the whole file when it is shorter; an ID3v2 tag in
 * front has to be skipped by the caller). */
bool mp3_sniff(const uint8_t *buf, size_t n);

#endif
