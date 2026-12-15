/*
 * mp3.c: an MPEG audio Layer III decoder (see mp3.h), written from the published descriptions of the format: ISO/IEC 11172-3 (MPEG-1 audio),
 * ISO/IEC 13818-3 (the lower sample rates of MPEG-2), the MPEG-2.5 extension (the same with the rates halved again), the Xing/Info and
 * VBRI headers and the LAME header's delay and padding fields as their authors describe them, and the ID3 tagging specifications (ID3v1,
 * ID3v2.2, 2.3, 2.4). No code of any other decoder was looked at.
 *
 * The decoding steps, in the order of 11172-3's decoder description (2.4.3.4):
 *
 *   frame header -> side information (per granule and channel: how long the data is, which Huffman tables, the block type, the gains)
 *   main data, from the bit reservoir (main_data_begin bytes back into the frames before) -> scale factors -> Huffman decoding (big values
 *   in pairs with up to three tables and escape bits, then quadruples of -1/0/1) -> requantization (|is|^(4/3) * 2^(gain/4)) -> stereo
 *   (mid/side, intensity) -> reordering of short blocks -> alias reduction (butterflies between neighbouring subbands of long blocks) ->
 *   IMDCT (36 points, or three of 12 for short blocks) with the window of the block type, overlapped with the previous granule ->
 *   frequency inversion (odd subbands, odd time slots) -> the polyphase synthesis filterbank (32 subbands into 32 samples, 18 times a granule).
 *
 * Arithmetic is single precision floating point. The tables that a formula gives are computed at the first open by this file's own sine,
 * cosine and cube root (Taylor series and Newton's method in double precision), never by the C library, so the host build and the guest build
 * give the same samples bit for bit (tests/case_mp3.py compares the guest's `play -w` with the host decoder). The tables that no formula
 * gives are in mp3tab.h.
 */
#include <mp3.h>
#include <stdlib.h>
#include <string.h>

#include "mp3tab.h"

/* Coverage counters for the host tests (tests/host/mp3tool.c builds with -DMP3_STATS): which paths and which Huffman code words a set of streams
 * exercised. Not compiled into the system. */
#ifdef MP3_STATS
#include "mp3stats.h"
#include <stdio.h>
Mp3Stats mp3_stats;
#define STAT(x) (x)
#else
#define STAT(x) ((void)0)
#endif

#define RES_MAX   (511 + 2048)                  /* the bit reservoir: up to 511 bytes of earlier frames, then this frame's main data */
#define READ_BUF  65536
#define FIND_LIMIT 65536                        /* bytes searched for the first frame after the tags */
#define TAG_LIMIT (16u << 20)                   /* an ID3v2 tag bigger than this is skipped unread */

/* ================================================================================================ arithmetic */

static const double PI = 3.14159265358979323846;

/* cos(x): reduced to [0, pi/4] by symmetry, then the Taylor series up to x^22 (its first omitted term is below 1e-23 there). */
static double m_cos(double x) {
    if (x < 0) x = -x;
    const double two_pi = 2 * PI;
    if (x >= two_pi) x -= two_pi * (double)(long long)(x / two_pi);
    if (x > PI) x = two_pi - x;
    double sign = 1;
    if (x > PI / 2) { x = PI - x; sign = -1; }
    double r;
    if (x > PI / 4) {                                                   /* sin(pi/2 - x) */
        double t = PI / 2 - x, t2 = t * t, term = t;
        r = t;
        for (int k = 1; k <= 11; k++) { term *= -t2 / ((2 * k) * (2 * k + 1)); r += term; }
    } else {
        double t2 = x * x, term = 1;
        r = 1;
        for (int k = 1; k <= 11; k++) { term *= -t2 / ((2 * k - 1) * (2 * k)); r += term; }
    }
    return sign * r;
}

static double m_sin(double x) { return m_cos(x - PI / 2); }

/* The cube root of a non-negative number by Newton's method from above (it then falls monotonically to the root). */
static double m_cbrt(double x) {
    if (x <= 0) return 0;
    double y = 1;
    while (y * y * y < x) y *= 2;
    for (int i = 0; i < 200; i++) {
        double n = y - (y * y * y - x) / (3 * y * y);
        if (!(n < y)) break;
        y = n;
    }
    return y;
}

/* 2^e as a float for any e (0 far below the smallest float). Built from the bits: exact. */
static float pow2i(int e) {
    if (e > 127) e = 127;
    if (e < -149) return 0;
    union { uint32_t u; float f; } v;
    if (e >= -126) { v.u = (uint32_t)(e + 127) << 23; return v.f; }
    v.u = 1u << (e + 149);                                              /* a subnormal power of two */
    return v.f;
}

/* ==================================================================================================== tables */

static bool g_ready;
static float g_pow43[8207];                     /* |is|^(4/3) for 0 .. 8191 + 15 */
static float g_frac4[4];                        /* 2^(0/4), 2^(1/4), 2^(2/4), 2^(3/4) */
static float g_win[4][36];                      /* the IMDCT windows of block types 0, 1, 2 (the short window in [0..11]), 3 */
static float g_imdct_l[18][18];                 /* cos(pi/72 (2i + 19)(2k + 1)) for the 18 outputs i that are not mirrors of others */
static float g_imdct_s[12][6];                  /* cos(pi/24 (2i + 7)(2k + 1)) */
static float g_dct_f[32];                       /* the fast DCT's factors: [h + k] = 1 / (2 cos((2k + 1) pi / 4h)) for h = 1, 2, 4, 8, 16 */
static float g_synth_d[512];                    /* the synthesis window D[i] */
static float g_cs[8], g_ca[8];                  /* alias reduction butterflies */
static float g_is1[7][2];                       /* MPEG-1 intensity stereo: the left and right factors of is_pos 0..6 */
static float g_is2[2][32];                      /* MPEG-2 intensity stereo: io^k for intensity_scale 0 and 1 */
static float g_ms;                              /* 1/sqrt(2) */
static uint16_t g_reorder[9][576];              /* short blocks: [18 s + 6 w + k] = where coefficient k of window w of subband s is in decoded order */

/* Huffman decoding trees: pairs of children; a child >= 0 is the next node, < 0 is -(symbol + 1), HOLE marks a missing code word. */
#define HOLE  INT16_MAX
#define NODES 3072
static int16_t g_tree[NODES][2];
static int g_nodes;
static int16_t g_root[33];                      /* by the table's code word set: 1..24 (see mp3_huff_spec) and 32 for count1 table A */
static bool g_tables_bad;

static int tree_node(void) {
    if (g_nodes >= NODES) return -1;
    g_tree[g_nodes][0] = g_tree[g_nodes][1] = HOLE;
    return g_nodes++;
}

/* Builds the tree of one code word set and checks that it is a complete prefix code (false if not: a table typo). */
static bool tree_build(int slot, const uint8_t *len, const uint16_t *code, unsigned n) {
    int root = tree_node();
    if (root < 0) return false;
    g_root[slot] = (int16_t)root;
    for (unsigned s = 0; s < n; s++) {
        int node = root, L = len[s];
        if (L < 1 || L > 19 || code[s] >= (1u << L)) return false;
        for (int b = L - 1; b >= 0; b--) {
            int bit = (code[s] >> b) & 1;
            int16_t c = g_tree[node][bit];
            if (b == 0) {
                if (c != HOLE) return false;                            /* this word is the beginning of another, or a duplicate */
                g_tree[node][bit] = (int16_t)-(int)(s + 1);
            } else {
                if (c == HOLE) {
                    int nn = tree_node();
                    if (nn < 0) return false;
                    g_tree[node][bit] = (int16_t)nn;
                    c = (int16_t)nn;
                } else if (c < 0) return false;                         /* another word is the beginning of this one */
                node = c;
            }
        }
    }
    for (int i = root; i < g_nodes; i++)
        if (g_tree[i][0] == HOLE || g_tree[i][1] == HOLE) return false; /* not complete */
    return true;
}

static void tables_init(void) {
    if (g_ready) return;
    for (int i = 0; i < 8207; i++) g_pow43[i] = (float)((double)i * m_cbrt((double)i));
    double r2 = __builtin_sqrt(2.0), r4 = __builtin_sqrt(r2);
    g_frac4[0] = 1.0f;
    g_frac4[1] = (float)r4;
    g_frac4[2] = (float)r2;
    g_frac4[3] = (float)(r2 * r4);
    g_ms = (float)(1.0 / r2);
    for (int i = 0; i < 36; i++) {
        double l = m_sin(PI / 36 * (i + 0.5));
        g_win[0][i] = (float)l;
        g_win[1][i] = i < 18 ? (float)l : i < 24 ? 1.0f : i < 30 ? (float)m_sin(PI / 12 * (i - 18 + 0.5)) : 0.0f;
        g_win[3][i] = i < 6 ? 0.0f : i < 12 ? (float)m_sin(PI / 12 * (i - 6 + 0.5)) : i < 18 ? 1.0f : (float)l;
        g_win[2][i] = i < 12 ? (float)m_sin(PI / 12 * (i + 0.5)) : 0.0f;
    }
    for (int r = 0; r < 18; r++) {
        int i = r < 9 ? r : r + 9;                                      /* outputs 0..8 and 18..26 */
        for (int k = 0; k < 18; k++) g_imdct_l[r][k] = (float)m_cos(PI / 72 * (2 * i + 19) * (2 * k + 1));
    }
    for (int i = 0; i < 12; i++)
        for (int k = 0; k < 6; k++) g_imdct_s[i][k] = (float)m_cos(PI / 24 * (2 * i + 7) * (2 * k + 1));
    for (int h = 1; h <= 16; h *= 2)
        for (int k = 0; k < h; k++) g_dct_f[h + k] = (float)(1.0 / (2.0 * m_cos(PI * (2 * k + 1) / (4.0 * h))));
    for (int i = 0; i < 512; i++) {
        int32_t d;
        if (i <= 256) d = mp3_synth_window[i];
        else d = (i % 64) ? -mp3_synth_window[512 - i] : mp3_synth_window[512 - i];
        g_synth_d[i] = (float)d / 65536.0f;
    }
    static const double c[8] = { -0.6, -0.535, -0.33, -0.185, -0.095, -0.041, -0.0142, -0.0037 };
    for (int i = 0; i < 8; i++) {
        double s = __builtin_sqrt(1.0 + c[i] * c[i]);
        g_cs[i] = (float)(1.0 / s);
        g_ca[i] = (float)(c[i] / s);
    }
    for (int p = 0; p < 7; p++) {
        if (p == 6) { g_is1[p][0] = 1.0f; g_is1[p][1] = 0.0f; continue; }
        double t = m_sin(p * PI / 12) / m_cos(p * PI / 12);              /* tan(is_pos * pi / 12) */
        g_is1[p][0] = (float)(t / (1 + t));
        g_is1[p][1] = (float)(1 / (1 + t));
    }
    for (int k = 0; k < 32; k++) {
        double a = 1, b = 1;
        for (int j = 0; j < k; j++) { a /= r4; b /= r2; }               /* io = 2^(-1/4) or 2^(-1/2), to the power k */
        g_is2[0][k] = (float)a;
        g_is2[1][k] = (float)b;
    }
    for (int r = 0; r < 9; r++) {
        /* a short block's lines are stored band by band, each band window by window: line l of window w of band b is at
         * 3 * start(b) + w * width(b) + (l - start(b)) */
        const uint8_t *sb = mp3_sfb_short[r];
        for (unsigned s = 0; s < 32; s++)
            for (unsigned w = 0; w < 3; w++)
                for (unsigned k = 0; k < 6; k++) {
                    unsigned line = 6 * s + k, b = 0;
                    while (b < 12 && sb[b + 1] <= line) b++;
                    g_reorder[r][18 * s + 6 * w + k] = (uint16_t)(3u * sb[b] + w * (unsigned)(sb[b + 1] - sb[b]) + (line - sb[b]));
                }
    }
    g_nodes = 0;
    bool ok = true;
    for (int t = 1; t < 32; t++) {
        const Mp3HuffSpec *h = &mp3_huff_spec[t];
        if (!h->size || t != h->words) continue;                        /* each code word set once */
        ok = ok && tree_build(t, h->len, h->code, (unsigned)h->size * h->size);
    }
    ok = ok && tree_build(32, mp3_hlA, mp3_hcA, 16);
    g_tables_bad = !ok;
    g_ready = true;
}

/* ============================================================================================== frame headers */

static const uint16_t BITRATE[2][3][16] = {                             /* [lsf][layer - 1][index], kbit/s */
    { { 0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0 },
      { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0 },
      { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 } },
    { { 0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0 },
      { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 },
      { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 } },
};
static const uint32_t RATES[9] = { 44100, 48000, 32000, 22050, 24000, 16000, 11025, 12000, 8000 };

typedef struct {
    unsigned version;                           /* 10, 20, 25 */
    unsigned lsf;                               /* 0 for MPEG-1, 1 for MPEG-2 and 2.5 */
    unsigned layer;                             /* 1, 2, 3 */
    unsigned crc;                               /* 1: a CRC-16 follows the header */
    unsigned bitrate;                           /* kbit/s; 0 = free format */
    unsigned sri;                               /* 0..8, index into RATES and the band tables */
    unsigned padding, mode, mode_ext, channels;
    unsigned size;                              /* bytes of the frame, header included (0 for free format) */
    unsigned spf;                               /* samples per frame */
} Hdr;

static bool parse_header(const uint8_t *p, Hdr *h) {
    uint32_t w = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    if ((w & 0xFFE00000u) != 0xFFE00000u) return false;
    unsigned ver = (w >> 19) & 3, lay = (w >> 17) & 3, bri = (w >> 12) & 15, sr = (w >> 10) & 3;
    if (ver == 1 || lay == 0 || bri == 15 || sr == 3) return false;
    if ((w & 3) == 2) return false;                                     /* emphasis 2 is reserved */
    h->version = ver == 3 ? 10 : ver == 2 ? 20 : 25;
    h->lsf = ver != 3;
    h->layer = 4 - lay;
    h->crc = !((w >> 16) & 1);
    h->bitrate = BITRATE[h->lsf][h->layer - 1][bri];
    h->sri = sr + (ver == 3 ? 0 : ver == 2 ? 3 : 6);
    h->padding = (w >> 9) & 1;
    h->mode = (w >> 6) & 3;
    h->mode_ext = (w >> 4) & 3;
    h->channels = h->mode == 3 ? 1 : 2;
    uint32_t rate = RATES[h->sri];
    if (h->layer == 1) { h->spf = 384; h->size = h->bitrate ? (12000 * h->bitrate / rate + h->padding) * 4 : 0; }
    else if (h->layer == 2) { h->spf = 1152; h->size = h->bitrate ? 144000 * h->bitrate / rate + h->padding : 0; }
    else { h->spf = h->lsf ? 576 : 1152; h->size = h->bitrate ? (h->lsf ? 72000 : 144000) * h->bitrate / rate + h->padding : 0; }
    return true;
}

/* Two headers belong to one stream when version, layer, sample rate and the number of channels agree. */
static bool same_stream(const Hdr *a, const Hdr *b) {
    return a->version == b->version && a->layer == b->layer && a->sri == b->sri && a->channels == b->channels;
}

/* ================================================================================================== the decoder */

typedef struct {
    unsigned part23, big_values, global_gain, sfc, wsf, block_type, mixed, table[3], subgain[3], r0, r1, preflag, sfscale, c1table;
} GrInfo;

struct Mp3 {
    Mp3IO io;
    Mp3Info info;
    Hdr first;                                  /* the first audio frame's header: what every frame must agree with */
    uint64_t audio_start;                       /* file offset of the first audio frame (after a Xing/Info/VBRI frame) */

    /* the read buffer: bytes [buf_off, buf_off + buf_len) of the file */
    uint8_t *buf;
    uint64_t buf_off;
    size_t buf_len;
    uint64_t at;                                /* file offset of the next frame to look at */
    bool eof;

    /* frame offsets for seeking: index[k] = file offset of audio frame k (a frame after junk counts from where it was found) */
    uint32_t *index;
    size_t index_len, index_cap;
    bool index_complete;                        /* index_len is every frame of the file */
    uint64_t frame_no;                          /* the number of the next audio frame */

    /* decoding state */
    uint8_t res[RES_MAX + 8];
    unsigned res_len;
    float overlap[2][32][18];
    float synth_v[2][1024];
    unsigned synth_off[2];
    int32_t is[576];
    float xr[2][576];
    unsigned nonzero[2];                        /* lines up to the last non-zero one, per channel of the granule being decoded */
    uint8_t sf_l[2][22], sf_s[2][13][3];        /* scale factors of the granule (granule 0's long ones stay for scfsi) */
    uint8_t is_max_l[22], is_max_s[13];         /* MPEG-2 intensity stereo: the "illegal" position of each band of the right channel */
    unsigned is_scale;                          /* MPEG-2 intensity_scale */

    /* output */
    float pcm[1152 * 2];
    unsigned pcm_len, pcm_pos;                  /* frames */
    uint64_t dpos;                              /* decoded-sample number of pcm[pcm_pos] (counting from the first audio frame) */
    uint64_t skip;                              /* decoded samples before the first delivered one (encoder delay + decoder delay) */
    uint64_t limit;                             /* delivered samples at most (UINT64_MAX: as many as there are) */
    int pending;                                /* a damage report waiting for its turn */
    uint32_t errors;
    uint64_t concealed;
};

const char *mp3_strerror(int code) {
    switch (code) {
    case MP3_OK: return "no error";
    case MP3_E_IO: return "read error";
    case MP3_E_NOMEM: return "out of memory";
    case MP3_E_NOTMP3: return "not an MP3 file (no MPEG audio frames)";
    case MP3_E_UNSUPPORTED: return "an MPEG audio stream this decoder does not handle (Layer I or II, or free format)";
    case MP3_E_ARG: return "bad argument";
    case MP3_E_SYNC: return "bytes that are not MPEG audio frames were skipped";
    case MP3_E_CRC: return "a frame failed its CRC check (played as silence)";
    case MP3_E_FRAME: return "a damaged frame (played as silence)";
    case MP3_E_RESERVOIR: return "a frame refers to data before the start of the stream (played as silence)";
    case MP3_E_TRUNCATED: return "the file ends in the middle of a frame";
    default: return "unknown error";
    }
}

/* ----------------------------------------------------------------------------------------------- file access */

/* Makes bytes [off, off + n) available in the buffer if the file has them; returns a pointer and the number that are there (<= n). */
static const uint8_t *peek(Mp3 *m, uint64_t off, size_t n, size_t *got) {
    *got = 0;
    if (n > READ_BUF) n = READ_BUF;
    if (off >= m->io.size) return NULL;
    if (off >= m->buf_off && off + n <= m->buf_off + m->buf_len) { *got = n; return m->buf + (off - m->buf_off); }
    if (off >= m->buf_off && off < m->buf_off + m->buf_len && m->buf_off + m->buf_len >= m->io.size) {
        *got = (size_t)(m->buf_off + m->buf_len - off);                 /* the buffer already holds the end of the file */
        return m->buf + (off - m->buf_off);
    }
    if (m->io.seek(m->io.ctx, off) != 0) return NULL;
    size_t len = 0;
    while (len < READ_BUF) {
        ssize_t r = m->io.read(m->io.ctx, m->buf + len, READ_BUF - len);
        if (r <= 0) break;
        len += (size_t)r;
    }
    m->buf_off = off;
    m->buf_len = len;
    *got = len < n ? len : n;
    return len ? m->buf : NULL;
}

/* A header at `off` that is a frame of the stream `ref` (any Layer III frame when ref is NULL) and is followed by another such header or by
 * the end of the audio. Free format frames are not accepted (their length is not in the header). */
static bool frame_at(Mp3 *m, uint64_t off, const Hdr *ref, Hdr *h, uint64_t end) {
    size_t got;
    const uint8_t *p = peek(m, off, 4, &got);
    if (got < 4 || !parse_header(p, h) || !h->size) return false;
    if (ref ? !same_stream(ref, h) : h->layer != 3) return false;
    if (off + h->size > end) return false;
    if (off + h->size == end) return true;
    Hdr n;
    p = peek(m, off + h->size, 4, &got);
    if (got < 4) return off + h->size + got >= end;
    return parse_header(p, &n) && n.size && same_stream(h, &n);
}

/* --------------------------------------------------------------------------------------------- text of tags */

/* Appends one Unicode character as UTF-8 (control characters as a space) if it fits. */
static void put_utf8(char *d, size_t cap, size_t *o, uint32_t c) {
    char t[4];
    size_t k;
    if (c < 0x20 || c == 0x7F || (c >= 0xD800 && c < 0xE000) || c > 0x10FFFF) c = c == 0 ? 0 : ' ';
    if (!c) return;
    if (c < 0x80) { t[0] = (char)c; k = 1; }
    else if (c < 0x800) { t[0] = (char)(0xC0 | c >> 6); t[1] = (char)(0x80 | (c & 0x3F)); k = 2; }
    else if (c < 0x10000) { t[0] = (char)(0xE0 | c >> 12); t[1] = (char)(0x80 | ((c >> 6) & 0x3F)); t[2] = (char)(0x80 | (c & 0x3F)); k = 3; }
    else { t[0] = (char)(0xF0 | c >> 18); t[1] = (char)(0x80 | ((c >> 12) & 0x3F)); t[2] = (char)(0x80 | ((c >> 6) & 0x3F)); t[3] = (char)(0x80 | (c & 0x3F)); k = 4; }
    if (*o + k >= cap) { *o = cap; return; }                            /* full: stop at a whole character */
    memcpy(d + *o, t, k);
    *o += k;
}

/* Tag text in ID3's encodings (0 Latin-1, 1 UTF-16 with a byte order mark, 2 UTF-16 big endian, 3 UTF-8) to UTF-8; the first string only. */
static void tag_text(char *d, size_t cap, const uint8_t *s, size_t n, unsigned enc) {
    size_t o = 0;
    if (!cap) return;
    if (enc == 1 || enc == 2) {
        bool be = enc == 2;
        size_t i = 0;
        if (enc == 1 && n >= 2) {
            if (s[0] == 0xFF && s[1] == 0xFE) { be = false; i = 2; }
            else if (s[0] == 0xFE && s[1] == 0xFF) { be = true; i = 2; }
        }
        for (; i + 1 < n && o < cap; i += 2) {
            uint32_t c = be ? (uint32_t)s[i] << 8 | s[i + 1] : (uint32_t)s[i + 1] << 8 | s[i];
            if (!c) break;
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < n) {               /* a surrogate pair */
                uint32_t c2 = be ? (uint32_t)s[i + 2] << 8 | s[i + 3] : (uint32_t)s[i + 3] << 8 | s[i + 2];
                if (c2 >= 0xDC00 && c2 < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (c2 - 0xDC00); i += 2; }
            }
            put_utf8(d, cap, &o, c);
        }
    } else {
        bool utf8 = enc == 3;
        if (utf8) {                                                     /* invalid UTF-8 is taken for Latin-1 */
            for (size_t i = 0; i < n && s[i] && utf8;) {
                unsigned c = s[i], k = c < 0x80 ? 1 : c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
                if (!k || i + k > n) { utf8 = false; break; }
                for (unsigned j = 1; j < k; j++) if ((s[i + j] & 0xC0) != 0x80) utf8 = false;
                i += k;
            }
        }
        for (size_t i = 0; i < n && s[i] && o < cap;) {
            uint32_t c = s[i];
            if (utf8 && c >= 0x80) {
                unsigned k = c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
                c &= k == 2 ? 0x1F : k == 3 ? 0x0F : 0x07;
                for (unsigned j = 1; j < k; j++) c = c << 6 | (s[i + j] & 0x3F);
                i += k;
            } else i++;
            put_utf8(d, cap, &o, c);
        }
    }
    if (o >= cap) o = cap - 1;
    while (o > 0 && d[o - 1] == ' ') o--;
    size_t lead = 0;
    while (lead < o && d[lead] == ' ') lead++;
    if (lead) memmove(d, d + lead, o - lead);
    d[o - lead] = 0;
}

/* ------------------------------------------------------------------------------------------------------ ID3v2 */

static uint32_t syncsafe(const uint8_t *p) { return (uint32_t)(p[0] & 0x7F) << 21 | (uint32_t)(p[1] & 0x7F) << 14 | (uint32_t)(p[2] & 0x7F) << 7 | (p[3] & 0x7F); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* Removes the unsynchronisation (0xFF 0x00 -> 0xFF) in place; returns the new length. */
static size_t unsync(uint8_t *p, size_t n) {
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        p[o++] = p[i];
        if (p[i] == 0xFF && i + 1 < n && p[i + 1] == 0x00) i++;
    }
    return o;
}

static void id3_text_frame(Mp3Tags *t, const char *id, const uint8_t *d, size_t n) {
    if (n < 1) return;
    char *dst = NULL;
    size_t cap = 0;
    if (!strcmp(id, "TIT2") || !strcmp(id, "TT2")) { dst = t->title; cap = sizeof t->title; }
    else if (!strcmp(id, "TPE1") || !strcmp(id, "TP1")) { dst = t->artist; cap = sizeof t->artist; }
    else if (!strcmp(id, "TALB") || !strcmp(id, "TAL")) { dst = t->album; cap = sizeof t->album; }
    else if (!strcmp(id, "TRCK") || !strcmp(id, "TRK")) { dst = t->track; cap = sizeof t->track; }
    else if (!strcmp(id, "TYER") || !strcmp(id, "TDRC") || !strcmp(id, "TYE")) { dst = t->date; cap = sizeof t->date; }
    else if (!strcmp(id, "TCON") || !strcmp(id, "TCO")) { dst = t->genre; cap = sizeof t->genre; }
    if (!dst || dst[0]) return;                                         /* the first frame of a kind wins */
    tag_text(dst, cap, d + 1, n - 1, d[0]);
}

/* A picture frame: APIC (encoding, MIME type, picture type, description, data) or ID3v2.2's PIC (encoding, three-letter format, type,
 * description, data). `off` is the file offset of d[0], or UINT64_MAX when the bytes are not stored as they are in the file. */
static void id3_picture(Mp3Tags *t, bool v22, const uint8_t *d, size_t n, uint64_t off) {
    if (off == UINT64_MAX || n < 4) return;
    unsigned enc = d[0];
    size_t i = 1;
    char mime[32] = "";
    if (v22) {
        if (n < 5) return;
        if (!memcmp(d + 1, "JPG", 3)) strcpy(mime, "image/jpeg");
        else if (!memcmp(d + 1, "PNG", 3)) strcpy(mime, "image/png");
        else { memcpy(mime, d + 1, 3); mime[3] = 0; }
        i = 4;
    } else {
        size_t s = i;
        while (i < n && d[i]) i++;
        if (i >= n) return;
        size_t l = i - s < sizeof mime - 1 ? i - s : sizeof mime - 1;
        memcpy(mime, d + s, l);
        mime[l] = 0;
        for (size_t k = 0; k < l; k++) if (mime[k] >= 'A' && mime[k] <= 'Z') mime[k] = (char)(mime[k] + 32);
        if (!strcmp(mime, "jpg") || !strcmp(mime, "image/jpg")) strcpy(mime, "image/jpeg");
        if (!strcmp(mime, "png")) strcpy(mime, "image/png");
        i++;
    }
    if (i >= n) return;
    uint8_t type = d[i++];
    if (enc == 1 || enc == 2) {                                         /* a UTF-16 description ends with two zero bytes */
        while (i + 1 < n && (d[i] || d[i + 1])) i += 2;
        i += 2;
    } else {
        while (i < n && d[i]) i++;
        i++;
    }
    if (i >= n) return;
    bool better = !t->picture_size || (type == 3 && t->picture_type != 3);
    if (!better) return;
    t->picture_offset = off + i;
    t->picture_size = (uint32_t)(n - i);
    t->picture_type = type;
    memcpy(t->picture_mime, mime, sizeof t->picture_mime);
}

/* Reads one ID3v2 tag at `off` (the caller saw "ID3"); returns its total length (0 if it is not a usable tag). */
static uint64_t read_id3v2(Mp3 *m, uint64_t off) {
    uint8_t h[10];
    size_t got;
    const uint8_t *p = peek(m, off, 10, &got);
    if (got < 10 || memcmp(p, "ID3", 3)) return 0;
    memcpy(h, p, 10);
    unsigned major = h[3];
    if (major < 2 || major > 4 || h[4] == 0xFF || (h[6] | h[7] | h[8] | h[9]) & 0x80) return 0;
    uint64_t size = syncsafe(h + 6), total = 10 + size + ((major == 4 && (h[5] & 0x10)) ? 10 : 0);
    if (off + total > m->io.size) total = m->io.size - off;
    Mp3Tags *t = &m->info.tags;
    if (size > TAG_LIMIT || t->id3v2) return total;                     /* only the first tag's fields are read */
    uint8_t *tag = malloc((size_t)size + 1);
    if (!tag) return total;
    size_t len = 0;
    if (m->io.seek(m->io.ctx, off + 10) == 0) {
        while (len < size) {
            ssize_t r = m->io.read(m->io.ctx, tag + len, (size_t)size - len);
            if (r <= 0) break;
            len += (size_t)r;
        }
    }
    m->buf_len = 0;                                                     /* the file position moved under the buffer */
    bool whole_unsync = (h[5] & 0x80) && major < 4;
    bool stored_as_is = !(h[5] & 0x80);
    if (whole_unsync) len = unsync(tag, len);
    size_t i = 0;
    if ((h[5] & 0x40) && major >= 3) {                                  /* an extended header */
        if (len < 4) { free(tag); return total; }
        uint32_t ext = major == 4 ? syncsafe(tag) : be32(tag) + 4;
        if (ext > len) { free(tag); return total; }
        i = ext;
    }
    t->id3v2 = (uint8_t)major;
    const size_t fh = major == 2 ? 6 : 10;
    while (i + fh <= len) {
        char id[5] = { 0 };
        uint32_t fsize;
        unsigned flags = 0;
        if (major == 2) {
            memcpy(id, tag + i, 3);
            fsize = (uint32_t)tag[i + 3] << 16 | (uint32_t)tag[i + 4] << 8 | tag[i + 5];
        } else {
            memcpy(id, tag + i, 4);
            fsize = major == 4 ? syncsafe(tag + i + 4) : be32(tag + i + 4);
            flags = (unsigned)tag[i + 8] << 8 | tag[i + 9];
        }
        if (!id[0] || id[0] == 0) break;                                /* padding */
        bool idok = true;
        for (int k = 0; id[k]; k++) if (!((id[k] >= 'A' && id[k] <= 'Z') || (id[k] >= '0' && id[k] <= '9'))) idok = false;
        if (!idok || fsize > len - i - fh) break;
        uint8_t *d = tag + i + fh;
        size_t n = fsize;
        uint64_t foff = stored_as_is ? off + 10 + (i + fh) : UINT64_MAX;
        bool skip = false;
        if (major == 3 && (flags & 0x00C0)) skip = true;                /* compressed or encrypted */
        if (major == 4) {
            if (flags & 0x000C) skip = true;                            /* compressed or encrypted */
            if (flags & 0x0001) { if (n < 4) skip = true; else { d += 4; n -= 4; if (foff != UINT64_MAX) foff += 4; } }   /* data length indicator */
            if (!skip && (flags & 0x0002)) { n = unsync(d, n); foff = UINT64_MAX; }
        }
        if (!skip) {
            if (id[0] == 'T') id3_text_frame(t, id, d, n);
            else if (!strcmp(id, "APIC")) id3_picture(t, false, d, n, foff);
            else if (!strcmp(id, "PIC")) id3_picture(t, true, d, n, foff);
        }
        i += fh + fsize;
    }
    free(tag);
    return total;
}

/* ID3v1 (and an APE tag before it or at the end): sets audio_end. */
static void read_tail_tags(Mp3 *m) {
    uint64_t end = m->io.size;
    uint8_t b[128];
    size_t got;
    const uint8_t *p;
    if (end >= 128 && (p = peek(m, end - 128, 128, &got)) && got == 128 && !memcmp(p, "TAG", 3)) {
        memcpy(b, p, 128);
        Mp3Tags *t = &m->info.tags;
        Mp3Tags v1;
        memset(&v1, 0, sizeof v1);
        tag_text(v1.title, sizeof v1.title, b + 3, 30, 0);
        tag_text(v1.artist, sizeof v1.artist, b + 33, 30, 0);
        tag_text(v1.album, sizeof v1.album, b + 63, 30, 0);
        tag_text(v1.date, sizeof v1.date, b + 93, 4, 0);
        if (b[125] == 0 && b[126] != 0) {                               /* ID3v1.1: the last byte of the comment is the track */
            unsigned tr = b[126], k = 0;
            char s[4];
            do { s[k++] = (char)('0' + tr % 10); tr /= 10; } while (tr);
            for (unsigned j = 0; j < k; j++) v1.track[j] = s[k - 1 - j];
            v1.track[k] = 0;
        }
        if (!t->title[0]) memcpy(t->title, v1.title, sizeof t->title);
        if (!t->artist[0]) memcpy(t->artist, v1.artist, sizeof t->artist);
        if (!t->album[0]) memcpy(t->album, v1.album, sizeof t->album);
        if (!t->date[0]) memcpy(t->date, v1.date, sizeof t->date);
        if (!t->track[0]) memcpy(t->track, v1.track, sizeof t->track);
        t->id3v1 = 1;
        end -= 128;
    }
    if (end >= 32 && (p = peek(m, end - 32, 32, &got)) && got == 32 && !memcmp(p, "APETAGEX", 8)) {
        uint32_t size = (uint32_t)p[12] | (uint32_t)p[13] << 8 | (uint32_t)p[14] << 16 | (uint32_t)p[15] << 24;
        uint32_t flags = (uint32_t)p[20] | (uint32_t)p[21] << 8 | (uint32_t)p[22] << 16 | (uint32_t)p[23] << 24;
        uint64_t whole = (uint64_t)size + ((flags & 0x80000000u) ? 32 : 0);  /* the size counts the footer, not the header */
        if (whole <= end) end -= whole;
    }
    m->info.audio_end = end;
}

/* ------------------------------------------------------------------------------------------- Xing, Info, VBRI */

static void read_info_frame(Mp3 *m, uint64_t off, const Hdr *h, bool *is_info) {
    *is_info = false;
    size_t got;
    const uint8_t *p = peek(m, off, h->size, &got);
    if (!p || got < h->size) return;
    size_t side = h->lsf ? (h->channels == 1 ? 9 : 17) : (h->channels == 1 ? 17 : 32);
    size_t x = 4 + (h->crc ? 2 : 0) + side;
    Mp3Info *in = &m->info;
    if (x + 8 <= got && (!memcmp(p + x, "Xing", 4) || !memcmp(p + x, "Info", 4))) {
        *is_info = true;
        bool vbr = !memcmp(p + x, "Xing", 4);
        uint32_t flags = be32(p + x + 4);
        size_t q = x + 8;
        uint32_t frames = 0;
        if (flags & 1) { if (q + 4 > got) return; frames = be32(p + q); q += 4; }
        if (flags & 2) q += 4;
        if (flags & 4) q += 100;
        if (flags & 8) q += 4;
        if (frames) { in->frames = frames; in->length_exact = true; }
        in->vbr = vbr;
        memcpy(in->encoder, vbr ? "Xing" : "Info", 5);
        if (q + 24 <= got) {                                            /* a LAME header: the encoder's name, then delay and padding at +21 */
            const uint8_t *l = p + q;
            bool name = true;
            for (int k = 0; k < 4; k++) if (l[k] < 0x20 || l[k] > 0x7E) name = false;
            if (name) {
                size_t k = 0;
                while (k < 9 && l[k] >= 0x20 && l[k] <= 0x7E) { in->encoder[k] = (char)l[k]; k++; }
                while (k > 0 && in->encoder[k - 1] == ' ') k--;
                in->encoder[k] = 0;
                uint32_t delay = (uint32_t)l[21] << 4 | l[22] >> 4, pad = (uint32_t)(l[22] & 0x0F) << 8 | l[23];
                if ((!memcmp(l, "LAME", 4) || !memcmp(l, "Lavc", 4) || !memcmp(l, "Lavf", 4) || !memcmp(l, "GOGO", 4))
                    && (uint64_t)delay + pad < (uint64_t)in->frames * h->spf) {
                    in->enc_delay = delay;
                    in->enc_padding = pad;
                }
            }
        }
        return;
    }
    if (36 + 26 <= got && !memcmp(p + 36, "VBRI", 4)) {
        *is_info = true;
        uint32_t frames = be32(p + 36 + 14);
        if (frames) { in->frames = frames; in->length_exact = true; }
        in->vbr = true;
        memcpy(in->encoder, "VBRI", 5);
    }
}

/* ------------------------------------------------------------------------------------------------------- open */

static bool index_add(Mp3 *m, uint64_t frame_no, uint64_t off) {
    if (frame_no != m->index_len) return true;                          /* already known (or a gap: not recorded) */
    if (off > UINT32_MAX) return false;
    if (m->index_len == m->index_cap) {
        size_t cap = m->index_cap ? m->index_cap * 2 : 1024;
        uint32_t *n = realloc(m->index, cap * sizeof *n);
        if (!n) return false;
        m->index = n;
        m->index_cap = cap;
    }
    m->index[m->index_len++] = (uint32_t)off;
    return true;
}

static void reset_state(Mp3 *m) {
    m->res_len = 0;
    memset(m->overlap, 0, sizeof m->overlap);
    memset(m->synth_v, 0, sizeof m->synth_v);
    m->synth_off[0] = m->synth_off[1] = 0;
    m->pcm_len = m->pcm_pos = 0;
}

Mp3 *mp3_open(const Mp3IO *io, int *err) {
    int dummy;
    if (!err) err = &dummy;
    *err = MP3_E_ARG;
    if (!io || !io->read || !io->seek) return NULL;
    tables_init();
    if (g_tables_bad) { *err = MP3_E_UNSUPPORTED; return NULL; }        /* cannot happen with the tables as published (tests check it) */
    Mp3 *m = calloc(1, sizeof *m);
    if (!m) { *err = MP3_E_NOMEM; return NULL; }
    m->io = *io;
    m->buf = malloc(READ_BUF);
    if (!m->buf) { free(m); *err = MP3_E_NOMEM; return NULL; }
    Mp3Info *in = &m->info;
    in->layer = 3;

    /* tags in front (several ID3v2 tags may follow each other) */
    uint64_t off = 0;
    for (int k = 0; k < 4; k++) {
        size_t got;
        const uint8_t *p = peek(m, off, 10, &got);
        if (got < 10 || memcmp(p, "ID3", 3)) break;
        uint64_t l = read_id3v2(m, off);
        if (!l) break;
        off += l;
    }
    in->id3v2_bytes = off > UINT32_MAX ? UINT32_MAX : (uint32_t)off;
    read_tail_tags(m);
    uint64_t end = in->audio_end;

    /* the first frame: a header followed by another of the same stream, within FIND_LIMIT bytes */
    Hdr h;
    uint64_t first = UINT64_MAX;
    bool other_layer = false, free_format = false;
    for (uint64_t o = off; o < end && o < off + FIND_LIMIT; o++) {
        size_t got;
        const uint8_t *p = peek(m, o, 4, &got);
        if (got < 4) break;
        if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) continue;
        Hdr t;
        if (parse_header(p, &t)) {
            if (t.layer != 3) {
                Hdr n;
                if (t.size && frame_at(m, o + t.size, &t, &n, end)) other_layer = true;
            } else if (!t.size) free_format = true;
        }
        if (frame_at(m, o, NULL, &h, end)) { first = o; break; }
    }
    if (first == UINT64_MAX) {
        *err = other_layer || free_format ? MP3_E_UNSUPPORTED : MP3_E_NOTMP3;
        mp3_close(m);
        return NULL;
    }
    m->first = h;
    in->first_frame_offset = first;
    in->rate = RATES[h.sri];
    in->channels = h.channels;
    in->version = h.version;
    in->samples_per_frame = h.spf;
    in->bitrate = h.bitrate;
    in->crc = h.crc;
    static const char *const modes[4] = { "stereo", "joint stereo", "dual channel", "mono" };
    strcpy(in->mode, modes[h.mode]);

    bool is_info;
    read_info_frame(m, first, &h, &is_info);
    m->audio_start = is_info ? first + h.size : first;
    if (is_info) {
        Hdr n;                                                          /* the stream goes on after the info frame? */
        if (!frame_at(m, m->audio_start, &h, &n, end) && m->audio_start < end) { m->audio_start = first; is_info = false; }
    }
    if (!in->length_exact) {
        /* an estimate from the size: constant bit rate is assumed until the frames are counted */
        uint64_t bytes = end > m->audio_start ? end - m->audio_start : 0;
        uint64_t avg = (uint64_t)(h.lsf ? 72000 : 144000) * h.bitrate;        /* bytes per frame, times the rate */
        in->frames = avg ? (uint32_t)((bytes * in->rate + avg / 2) / avg) : 0;
        if (!in->frames && bytes) in->frames = 1;
    } else if (in->frames && in->vbr) {
        uint64_t bytes = end > m->audio_start ? end - m->audio_start : 0;
        uint64_t dur_ms = (uint64_t)in->frames * h.spf * 1000 / in->rate;
        if (dur_ms) in->bitrate = (uint32_t)(bytes * 8 / dur_ms);
    }
    uint64_t all = (uint64_t)in->frames * h.spf;
    if (in->enc_delay || in->enc_padding) {
        m->skip = (uint64_t)in->enc_delay + 529;                        /* the encoder's delay and the decoder's own (528 + 1 samples) */
        in->total_samples = all > (uint64_t)in->enc_delay + in->enc_padding ? all - in->enc_delay - in->enc_padding : 0;
        m->limit = in->total_samples;
    } else {
        m->skip = 0;
        in->total_samples = all;
        m->limit = in->length_exact ? all : UINT64_MAX;
    }
    m->at = m->audio_start;
    m->frame_no = 0;
    reset_state(m);
    *err = MP3_OK;
    return m;
}

void mp3_close(Mp3 *m) {
    if (!m) return;
    free(m->buf);
    free(m->index);
    free(m);
}

const Mp3Info *mp3_info(const Mp3 *m) { return &m->info; }
uint64_t mp3_concealed(const Mp3 *m) { return m->concealed; }
uint32_t mp3_errors(const Mp3 *m) { return m->errors; }

/* ================================================================================================= bit reading */

typedef struct { const uint8_t *p; uint32_t len, pos; } Bits;          /* len and pos in bits; p is padded with 4 readable bytes */

static inline unsigned get1(Bits *b) {
    unsigned v = b->pos < b->len ? (b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1 : 0;
    b->pos++;
    return v;
}

static unsigned getn(Bits *b, unsigned n) {                             /* n <= 24; zeros past the end */
    if (!n) return 0;
    if (b->pos + n <= b->len) {
        const uint8_t *q = b->p + (b->pos >> 3);
        uint32_t w = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3];
        w <<= b->pos & 7;
        b->pos += n;
        return w >> (32 - n);
    }
    unsigned v = 0;
    while (n--) v = v << 1 | get1(b);
    return v;
}

static inline int huff(Bits *b, int node) {
    for (int depth = 0; depth < 20; depth++) {
        int c = g_tree[node][get1(b)];
        if (c < 0) return -c - 1;
        if (c == HOLE) return -1;
        node = c;
    }
    return -1;
}

/* ============================================================================================== side information */

static bool read_side(const Hdr *h, const uint8_t *p, unsigned *main_begin, unsigned scfsi[2], GrInfo gr[2][2]) {
    uint8_t pad[40] = { 0 };
    size_t side = h->lsf ? (h->channels == 1 ? 9 : 17) : (h->channels == 1 ? 17 : 32);
    memcpy(pad, p, side);
    Bits b = { pad, (uint32_t)side * 8, 0 };
    const unsigned nch = h->channels, ngr = h->lsf ? 1 : 2;
    if (h->lsf) {
        *main_begin = getn(&b, 8);
        getn(&b, nch == 1 ? 1 : 2);
        scfsi[0] = scfsi[1] = 0;
    } else {
        *main_begin = getn(&b, 9);
        getn(&b, nch == 1 ? 5 : 3);
        for (unsigned c = 0; c < nch; c++) scfsi[c] = getn(&b, 4);
    }
    for (unsigned g = 0; g < ngr; g++)
        for (unsigned c = 0; c < nch; c++) {
            GrInfo *gi = &gr[g][c];
            gi->part23 = getn(&b, 12);
            gi->big_values = getn(&b, 9);
            gi->global_gain = getn(&b, 8);
            gi->sfc = getn(&b, h->lsf ? 9 : 4);
            gi->wsf = getn(&b, 1);
            if (gi->wsf) {
                gi->block_type = getn(&b, 2);
                gi->mixed = getn(&b, 1);
                gi->table[0] = getn(&b, 5);
                gi->table[1] = getn(&b, 5);
                gi->table[2] = 0;
                for (int w = 0; w < 3; w++) gi->subgain[w] = getn(&b, 3);
                if (gi->block_type == 0) return false;                  /* window switching with a normal block is forbidden */
                gi->r0 = gi->block_type == 2 && !gi->mixed ? 8 : 7;
                gi->r1 = 36;                                            /* no region 2 */
            } else {
                gi->block_type = 0;
                gi->mixed = 0;
                for (int t = 0; t < 3; t++) gi->table[t] = getn(&b, 5);
                gi->subgain[0] = gi->subgain[1] = gi->subgain[2] = 0;
                gi->r0 = getn(&b, 4);
                gi->r1 = getn(&b, 3);
            }
            gi->preflag = h->lsf ? 0 : getn(&b, 1);
            gi->sfscale = getn(&b, 1);
            gi->c1table = getn(&b, 1);
            if (gi->big_values > 288) return false;
        }
    return true;
}

/* ============================================================================================== scale factors */

/* MPEG-1 (11172-3 2.4.2.7): returns false if the bits run out. */
static void read_sf_mpeg1(Mp3 *m, Bits *b, const GrInfo *gi, unsigned ch, unsigned gr, unsigned scfsi) {
    const unsigned s1 = mp3_slen[0][gi->sfc], s2 = mp3_slen[1][gi->sfc];
    uint8_t *l = m->sf_l[ch];
    if (gi->block_type == 2) {
        unsigned sfb = 0;
        if (gi->mixed) {
            for (; sfb < 8; sfb++) l[sfb] = (uint8_t)getn(b, s1);
            for (sfb = 3; sfb < 6; sfb++) for (int w = 0; w < 3; w++) m->sf_s[ch][sfb][w] = (uint8_t)getn(b, s1);
        } else
            for (; sfb < 6; sfb++) for (int w = 0; w < 3; w++) m->sf_s[ch][sfb][w] = (uint8_t)getn(b, s1);
        for (sfb = 6; sfb < 12; sfb++) for (int w = 0; w < 3; w++) m->sf_s[ch][sfb][w] = (uint8_t)getn(b, s2);
        for (int w = 0; w < 3; w++) m->sf_s[ch][12][w] = 0;
        return;
    }
    static const uint8_t group[5] = { 0, 6, 11, 16, 21 };
    for (int g = 0; g < 4; g++) {
        if (gr == 1 && (scfsi & (8u >> g))) continue;                   /* the same as granule 0's */
        for (unsigned sfb = group[g]; sfb < group[g + 1]; sfb++) l[sfb] = (uint8_t)getn(b, g < 2 ? s1 : s2);
    }
    l[21] = 0;
}

/* MPEG-2 (13818-3 2.4.3.2): scalefac_compress gives four bit lengths and the partition of the bands; the right channel of intensity stereo
 * has its own reading and its "illegal" positions. */
static void read_sf_mpeg2(Mp3 *m, Bits *b, const GrInfo *gi, unsigned ch, bool is_right) {
    unsigned slen[4] = { 0, 0, 0, 0 }, row, sfc = gi->sfc;
    bool preflag = false;
    if (!is_right) {
        if (sfc < 400) { slen[0] = (sfc >> 4) / 5; slen[1] = (sfc >> 4) % 5; slen[2] = (sfc & 15) >> 2; slen[3] = sfc & 3; row = 0; }
        else if (sfc < 500) { sfc -= 400; slen[0] = (sfc >> 2) / 5; slen[1] = (sfc >> 2) % 5; slen[2] = sfc & 3; row = 1; }
        else { sfc -= 500; slen[0] = sfc / 3; slen[1] = sfc % 3; row = 2; preflag = true; }
    } else {
        m->is_scale = sfc & 1;
        sfc >>= 1;
        if (sfc < 180) { slen[0] = sfc / 36; slen[1] = (sfc % 36) / 6; slen[2] = (sfc % 36) % 6; row = 3; }
        else if (sfc < 244) { sfc -= 180; slen[0] = (sfc & 63) >> 4; slen[1] = (sfc & 15) >> 2; slen[2] = sfc & 3; row = 4; }
        else { sfc -= 244; slen[0] = sfc / 3; slen[1] = sfc % 3; row = 5; }
    }
    unsigned kind = gi->block_type != 2 ? 0 : gi->mixed ? 2 : 1;
    const uint8_t *nr = mp3_nr_sfb[row][kind];
    uint8_t vals[39], maxv[39];
    unsigned n = 0;
    for (int p = 0; p < 4; p++)
        for (unsigned k = 0; k < nr[p] && n < 39; k++, n++) {
            vals[n] = (uint8_t)getn(b, slen[p]);
            maxv[n] = (uint8_t)((1u << slen[p]) - 1);
        }
    while (n < 39) { vals[n] = 0; maxv[n] = 0; n++; }
    /* the values go to the bands in order: long bands, or short bands window by window, or (mixed) 6 long bands then short bands from 3 */
    unsigned i = 0;
    if (kind == 0) {
        for (unsigned sfb = 0; sfb < 21; sfb++, i++) {
            m->sf_l[ch][sfb] = (uint8_t)(vals[i] + (preflag ? mp3_pretab[sfb] : 0));
            if (is_right) m->is_max_l[sfb] = maxv[i];
        }
        m->sf_l[ch][21] = 0;
    } else {
        unsigned sfb = 0;
        if (kind == 2) {
            for (; sfb < 6; sfb++, i++) { m->sf_l[ch][sfb] = vals[i]; if (is_right) m->is_max_l[sfb] = maxv[i]; }
            sfb = 3;
        }
        for (; sfb < 12; sfb++) {
            for (int w = 0; w < 3; w++, i++) m->sf_s[ch][sfb][w] = vals[i];
            if (is_right) m->is_max_s[sfb] = maxv[i - 1];
        }
        for (int w = 0; w < 3; w++) m->sf_s[ch][12][w] = 0;
    }
}

/* ============================================================================================= Huffman decoding */

/* Where region 1 of a mixed block starts: after eight entries of the block's list of bands (see read_huffman). */
static unsigned mixed_region1(unsigned sri) {
    const uint16_t *lb = mp3_sfb_long[sri];
    const uint8_t *sb = mp3_sfb_short[sri];
    unsigned n = 0, line = 0, b = 0;
    while (n < 8 && lb[b + 1] <= 36) { line = lb[++b]; n++; }
    for (b = 0; b < 13 && 3u * sb[b] < 36; b++) {}
    for (; n < 8 && b < 13; b++)
        for (unsigned w = 0; w < 3 && n < 8; w++) { line += (unsigned)(sb[b + 1] - sb[b]); n++; }
    return line;
}

/* Decodes the big values and count1 regions of one granule of one channel into m->is[], stopping at bit `end`. Returns false when the
 * data does not hold together (a bad table number, a hole in a code, big values running past the end). */
static bool read_huffman(Mp3 *m, Bits *b, const GrInfo *gi, const Hdr *h, uint32_t end, unsigned *nonzero) {
    int32_t *is = m->is;
    const uint16_t *lb = mp3_sfb_long[h->sri];
    unsigned bv = gi->big_values * 2, r1, r2;
    if (gi->wsf) {
        /* region0_count (7, or 8 for a short block) counts the bands of the block, and region 1 starts after that many: after short band 3 (counting each
         * of its three windows) in a short block, after long band 8 in a start or stop block, and in a mixed block after eight entries of its own list of
         * bands, which is the long bands up to line 36 followed by the short bands, one entry per window: line 36 in MPEG-1 (eight long bands), line 48
         * at the MPEG-2 rates (six long bands and two windows of short band 3). Windows' decoder agrees on all of them (tests/host/mp3_reference_check.py,
         * "g-mixed-*", "g-startstop-*"; for MPEG-2 mixed blocks it showed the rule: neither 36 nor long band 8 decodes its streams). */
        if (gi->block_type != 2) r1 = lb[8];
        else if (!gi->mixed) r1 = 3u * mp3_sfb_short[h->sri][3];
        else r1 = mixed_region1(h->sri);
        r2 = 576;
    } else {
        unsigned a = gi->r0 + 1, c = gi->r0 + gi->r1 + 2;
        r1 = a > 22 ? 576 : lb[a];
        r2 = c > 22 ? 576 : lb[c];
    }
    if (r1 > bv) r1 = bv;
    if (r2 > bv) r2 = bv;
    unsigned i = 0, last = 0;
    for (int reg = 0; reg < 3; reg++) {
        unsigned stop = reg == 0 ? r1 : reg == 1 ? r2 : bv;
        unsigned t = gi->table[reg];
        if (i >= stop) continue;
        const Mp3HuffSpec *hs = &mp3_huff_spec[t];
        if (t == 0) { for (; i < stop; i++) is[i] = 0; continue; }
        if (!hs->size) return false;                                    /* tables 4 and 14 do not exist */
        const int root = g_root[hs->words];
        const unsigned lin = hs->linbits, size = hs->size;
        for (; i < stop; i += 2) {
            int s = huff(b, root);
            if (s < 0) return false;
            STAT(mp3_stats.pairs[t]++);
            STAT(mp3_stats.words[hs->words][s]++);
            int x = s / (int)size, y = s % (int)size;
            STAT(mp3_stats.escapes += lin && (x == 15) + (y == 15));
            if (lin && x == 15) x += (int)getn(b, lin);
            if (x && get1(b)) x = -x;
            if (lin && y == 15) y += (int)getn(b, lin);
            if (y && get1(b)) y = -y;
            is[i] = x;
            is[i + 1] = y;
            if (x || y) last = i + 2;
        }
        if (b->pos > end) return false;
    }
    /* count1: quadruples of -1, 0, 1 until the bits of this granule are used up */
    const int root = g_root[32];
    while (i + 4 <= 576 && b->pos < end) {
        int q;
        if (gi->c1table) q = (int)(getn(b, 4) ^ 15);
        else if ((q = huff(b, root)) < 0) return false;
        STAT(mp3_stats.quads[gi->c1table]++);
        STAT(gi->c1table ? (void)0 : (void)mp3_stats.words[32][q]++);
        int v[4] = { (q >> 3) & 1, (q >> 2) & 1, (q >> 1) & 1, q & 1 };
        for (int k = 0; k < 4; k++) if (v[k] && get1(b)) v[k] = -1;
        if (b->pos > end) break;                                        /* the last quadruple ran past the end: it is not part of the data */
        for (int k = 0; k < 4; k++) is[i + k] = v[k];
        if (v[0] | v[1] | v[2] | v[3]) last = i + 4;
        i += 4;
    }
    for (; i < 576; i++) is[i] = 0;
    *nonzero = last;
    return true;
}

/* ============================================================================================== requantization */

static inline float gain(int q) {                                       /* 2^(q/4) */
    int e = q >= 0 ? q / 4 : -((-q + 3) / 4);
    return g_frac4[q - 4 * e] * pow2i(e);
}

static void requantize(Mp3 *m, const GrInfo *gi, const Hdr *h, unsigned ch, unsigned nonzero) {
    float *xr = m->xr[ch];
    const int32_t *is = m->is;
    const int base = (int)gi->global_gain - 210, mul = gi->sfscale ? 4 : 2;
    const uint16_t *lb = mp3_sfb_long[h->sri];
    const uint8_t *sb = mp3_sfb_short[h->sri];
    unsigned i = 0;
    if (gi->block_type != 2 || gi->mixed) {                             /* long bands (all, or up to line 36 of a mixed block) */
        unsigned top = gi->block_type == 2 ? 36 : 576;
        for (unsigned sfb = 0; sfb < 22 && i < top; sfb++) {
            int sf = m->sf_l[ch][sfb] + (gi->preflag ? mp3_pretab[sfb] : 0);
            float g = gain(base - mul * sf);
            unsigned e = lb[sfb + 1] < top ? lb[sfb + 1] : top;
            for (; i < e; i++) {
                int v = is[i];
                xr[i] = v == 0 ? 0.0f : v > 0 ? g_pow43[v] * g : -(g_pow43[-v] * g);
            }
        }
    }
    if (gi->block_type == 2) {                                          /* short bands, in the order sfb, window, line */
        unsigned sfb0 = 0;
        if (gi->mixed) { sfb0 = 3; i = 36; }
        for (unsigned sfb = sfb0; sfb < 13; sfb++) {
            unsigned w_len = sb[sfb + 1] - sb[sfb];
            for (int w = 0; w < 3; w++) {
                float g = gain(base - 8 * (int)gi->subgain[w] - mul * m->sf_s[ch][sfb][w]);
                for (unsigned k = 0; k < w_len && i < 576; k++, i++) {
                    int v = is[i];
                    xr[i] = v == 0 ? 0.0f : v > 0 ? g_pow43[v] * g : -(g_pow43[-v] * g);
                }
            }
        }
    }
    for (; i < 576; i++) xr[i] = 0;
    (void)nonzero;
}

/* ================================================================================================== stereo */

/* The decoded (sfb, window, line) order of short bands: where line l of window w of a short block starts. */
static unsigned short_index(const uint8_t *sb, unsigned sfb, unsigned w, unsigned k) {
    return 3u * sb[sfb] + w * (unsigned)(sb[sfb + 1] - sb[sfb]) + k;
}

/* Mid/side and intensity stereo (11172-3 2.4.3.4.9, 13818-3 2.4.3.2). Intensity stereo starts above the right channel's last non-zero value (per window in
 * short blocks); a band's position is the right channel's scale factor of that band, and an "illegal" position (7 in MPEG-1, the largest value its bit
 * length can hold in MPEG-2) leaves the band to mid/side or plain left/right. The highest band of all (long band 21, short band 12) has no scale factor in
 * the stream: its position is 0, the value of a scale factor that is not sent, which is a legal position (in MPEG-1 the whole band goes to the right
 * channel, in MPEG-2 to both at full level). Windows' decoder does exactly that (tests/host/mp3_reference_check.py, "g-is-*"); copying the position of
 * the band below, as one might read the text, gives a different sound wherever the left channel has anything in that band. */
static void stereo(Mp3 *m, const GrInfo *gi, const Hdr *h) {
    float *l = m->xr[0], *r = m->xr[1];
    const bool ms = h->mode == 1 && (h->mode_ext & 2), is_on = h->mode == 1 && (h->mode_ext & 1);
    if (!ms && !is_on) return;
    /* which lines get intensity stereo: none below the right channel's last non-zero value */
    bool is_line[576];
    memset(is_line, 0, sizeof is_line);
    float kl[576], kr[576];
    if (is_on) {
        const uint16_t *lb = mp3_sfb_long[h->sri];
        const uint8_t *sb = mp3_sfb_short[h->sri];
        const int32_t *ris = m->is;                                     /* the right channel was decoded last: its values are still in m->is */
        if (gi->block_type == 2) {
            /* short (or the short part of mixed): per window, above the highest band with a non-zero value in that window */
            bool any_short_nonzero = false;
            unsigned sfb0 = gi->mixed ? 3 : 0;
            for (unsigned w = 0; w < 3; w++) {
                int top = -1;
                for (unsigned sfb = sfb0; sfb < 13; sfb++)
                    for (unsigned k = 0; k < (unsigned)(sb[sfb + 1] - sb[sfb]); k++)
                        if (ris[short_index(sb, sfb, w, k)]) top = (int)sfb;
                if (top >= 0) any_short_nonzero = true;
                for (unsigned sfb = (unsigned)(top + 1) > sfb0 ? (unsigned)(top + 1) : sfb0; sfb < 13; sfb++) {
                    unsigned pos = sfb < 12 ? m->sf_s[1][sfb][w] : 0;
                    bool legal = sfb == 12 || (h->lsf ? pos != m->is_max_s[sfb] : pos < 7);
                    if (!legal) continue;
                    for (unsigned k = 0; k < (unsigned)(sb[sfb + 1] - sb[sfb]); k++) {
                        unsigned i = short_index(sb, sfb, w, k);
                        is_line[i] = true;
                        if (h->lsf) {
                            kl[i] = pos == 0 ? 1.0f : (pos & 1) ? g_is2[m->is_scale][(pos + 1) / 2] : 1.0f;
                            kr[i] = pos == 0 ? 1.0f : (pos & 1) ? 1.0f : g_is2[m->is_scale][pos / 2];
                        } else { kl[i] = g_is1[pos][0]; kr[i] = g_is1[pos][1]; }
                    }
                }
            }
            if (gi->mixed && !any_short_nonzero) {
                /* the whole short part is intensity coded; the long bands below 36 follow the long rule */
                int top = -1;
                for (unsigned sfb = 0; sfb < 8 && lb[sfb] < 36; sfb++)
                    for (unsigned i = lb[sfb]; i < lb[sfb + 1] && i < 36; i++) if (ris[i]) top = (int)sfb;
                for (unsigned sfb = (unsigned)(top + 1); sfb < 22 && lb[sfb] < 36; sfb++) {
                    unsigned pos = m->sf_l[1][sfb];
                    bool legal = h->lsf ? pos != m->is_max_l[sfb] : pos < 7;
                    if (!legal) continue;
                    for (unsigned i = lb[sfb]; i < lb[sfb + 1] && i < 36; i++) {
                        is_line[i] = true;
                        if (h->lsf) {
                            kl[i] = pos == 0 ? 1.0f : (pos & 1) ? g_is2[m->is_scale][(pos + 1) / 2] : 1.0f;
                            kr[i] = pos == 0 ? 1.0f : (pos & 1) ? 1.0f : g_is2[m->is_scale][pos / 2];
                        } else { kl[i] = g_is1[pos][0]; kr[i] = g_is1[pos][1]; }
                    }
                }
            }
        } else {
            int top = -1;
            for (unsigned sfb = 0; sfb < 22; sfb++)
                for (unsigned i = lb[sfb]; i < lb[sfb + 1]; i++) if (ris[i]) top = (int)sfb;
            for (unsigned sfb = (unsigned)(top + 1); sfb < 22; sfb++) {
                unsigned pos = sfb < 21 ? m->sf_l[1][sfb] : 0;
                bool legal = sfb == 21 || (h->lsf ? pos != m->is_max_l[sfb] : pos < 7);
                if (!legal) continue;
                for (unsigned i = lb[sfb]; i < lb[sfb + 1]; i++) {
                    is_line[i] = true;
                    if (h->lsf) {
                        kl[i] = pos == 0 ? 1.0f : (pos & 1) ? g_is2[m->is_scale][(pos + 1) / 2] : 1.0f;
                        kr[i] = pos == 0 ? 1.0f : (pos & 1) ? 1.0f : g_is2[m->is_scale][pos / 2];
                    } else { kl[i] = g_is1[pos][0]; kr[i] = g_is1[pos][1]; }
                }
            }
        }
    }
    for (unsigned i = 0; i < 576; i++) {
        if (is_line[i]) {
            STAT(mp3_stats.is_lines++);
            float v = l[i];
            l[i] = v * kl[i];
            r[i] = v * kr[i];
        } else if (ms) {
            float a = l[i], b = r[i];
            l[i] = (a + b) * g_ms;
            r[i] = (a - b) * g_ms;
        }
    }
}

/* ========================================================================== reorder, alias reduction, IMDCT */

static void hybrid(Mp3 *m, const GrInfo *gi, const Hdr *h, unsigned ch, unsigned nonzero, float out[18][32]) {
    float *xr = m->xr[ch];
    const bool shortb = gi->block_type == 2;
    const unsigned long_sbs = !shortb ? 32 : gi->mixed ? 2 : 0;
    /* alias reduction between neighbouring long subbands; subbands above the last non-zero line (and the one the butterflies spill into) are
     * zero and need no transform */
    unsigned used = (nonzero + 17) / 18 + 1;
    if (used > 32) used = 32;
    unsigned bounds = !shortb ? 31 : gi->mixed ? 1 : 0;
    if (bounds > used - 1) bounds = used - 1;
    for (unsigned s = 0; s < bounds; s++)
        for (int i = 0; i < 8; i++) {
            float bu = xr[18 * s + 17 - i], bd = xr[18 * s + 18 + i];
            xr[18 * s + 17 - i] = bu * g_cs[i] - bd * g_ca[i];
            xr[18 * s + 18 + i] = bd * g_cs[i] + bu * g_ca[i];
        }
    if (shortb) used = 32;                                              /* short lines are spread over the subbands by the reordering */
    for (unsigned s = 0; s < 32; s++) {
        float *ov = m->overlap[ch][s];
        float y[36];
        if (s >= used) {
            for (int i = 0; i < 18; i++) { out[i][s] = ov[i]; ov[i] = 0; }
        } else if (s < long_sbs) {
            const float *X = xr + 18 * s;
            const float *win = g_win[shortb ? 0 : gi->block_type];
            float t[18];
            for (int r = 0; r < 18; r++) {
                float acc = 0;
                for (int k = 0; k < 18; k++) acc += X[k] * g_imdct_l[r][k];
                t[r] = acc;
            }
            for (int i = 0; i < 9; i++) { y[i] = t[i]; y[17 - i] = -t[i]; y[18 + i] = t[9 + i]; y[35 - i] = t[9 + i]; }
            for (int i = 0; i < 36; i++) y[i] *= win[i];
            for (int i = 0; i < 18; i++) { out[i][s] = y[i] + ov[i]; ov[i] = y[18 + i]; }
        } else {
            for (int i = 0; i < 36; i++) y[i] = 0;
            const uint16_t *map = g_reorder[h->sri] + 18 * s;
            for (unsigned w = 0; w < 3; w++) {
                float X[6], x[12];
                for (unsigned k = 0; k < 6; k++) X[k] = xr[map[6 * w + k]];
                for (int i = 0; i < 12; i++) {
                    float acc = 0;
                    for (int k = 0; k < 6; k++) acc += X[k] * g_imdct_s[i][k];
                    x[i] = acc * g_win[2][i];
                }
                for (int i = 0; i < 12; i++) y[6 + 6 * w + i] += x[i];
            }
            for (int i = 0; i < 18; i++) { out[i][s] = y[i] + ov[i]; ov[i] = y[18 + i]; }
        }
        if (s & 1)
            for (int i = 1; i < 18; i += 2) out[i][s] = -out[i][s];
    }
}

/* ================================================================================================== synthesis */

/* The DCT-II of n = 2h values, X[j] = sum x[k] cos(j (2k + 1) pi / 2n), by halves: the even outputs are the DCT of the sums x[k] + x[n-1-k], and the
 * odd ones, X[2m+1] = B[m] + B[m+1], come from the DCT B of the differences scaled by 1/(2 cos((2k + 1) pi / 2n)) (because cos((2m+1)a) 2 cos a =
 * cos(2ma) + cos((2m+2)a)). For n = 32 that is 80 products instead of 1024. */
static void dct(const float *x, float *X, unsigned n) {
    if (n == 2) {
        X[0] = x[0] + x[1];
        X[1] = (x[0] - x[1]) * g_dct_f[1];
        return;
    }
    const unsigned h = n / 2;
    const float *f = g_dct_f + h;
    float a[16], b[16], A[16], B[17];
    unsigned k = 0;
    do {                                                                /* (h >= 2: a do loop tells the compiler that a and b are filled) */
        a[k] = x[k] + x[n - 1 - k];
        b[k] = (x[k] - x[n - 1 - k]) * f[k];
    } while (++k < h);
    dct(a, A, h);
    dct(b, B, h);
    B[h] = 0;
    for (unsigned j = 0; j < h; j++) {
        X[2 * j] = A[j];
        X[2 * j + 1] = B[j] + B[j + 1];
    }
}

static void synthesis(Mp3 *m, unsigned ch, const float S[32], float *pcm, unsigned stride) {
    float A[33];
    dct(S, A, 32);                                                      /* A[j] = sum S[k] cos(j (2k + 1) pi / 64) */
    A[32] = 0;
    float *v = m->synth_v[ch];
    const unsigned off = m->synth_off[ch] = (m->synth_off[ch] - 64) & 1023;   /* V moves on by 64 values a slot: the newest are at off */
    for (int i = 0; i < 64; i++) {
        float x = i <= 16 ? A[16 + i] : i <= 48 ? -A[48 - i] : -A[i - 48];
        v[(off + (unsigned)i) & 1023] = x;
    }
    for (int j = 0; j < 32; j++) {
        float acc = 0;
        for (int mm = 0; mm < 8; mm++) {
            acc += v[(off + 128 * mm + j) & 1023] * g_synth_d[64 * mm + j];
            acc += v[(off + 128 * mm + 96 + j) & 1023] * g_synth_d[64 * mm + 32 + j];
        }
        pcm[j * stride] = acc;
    }
}

/* ============================================================================================ frames */

static uint16_t crc16(uint16_t crc, const uint8_t *p, size_t n) {       /* CRC-16, polynomial 0x8005, MSB first */
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)(p[i] << 8);
        for (int k = 0; k < 8; k++) crc = (crc & 0x8000) ? (uint16_t)(crc << 1 ^ 0x8005) : (uint16_t)(crc << 1);
    }
    return crc;
}

/* Decodes the frame whose bytes are f[0 .. h->size); fills m->pcm. Returns 0 or a damage code (the audio is then silence where it failed).
 * With `decode` false only the main data goes into the reservoir (the frames walked over before a seek target). */
static int decode_frame(Mp3 *m, const Hdr *h, const uint8_t *f, bool decode) {
    const unsigned nch = h->channels, ngr = h->lsf ? 1 : 2;
    const size_t side = h->lsf ? (nch == 1 ? 9 : 17) : (nch == 1 ? 17 : 32);
    const size_t hdr = 4 + (h->crc ? 2 : 0);
    int rc = 0;
    m->pcm_len = h->spf;
    m->pcm_pos = 0;
    if (h->size < hdr + side) {
        memset(m->pcm, 0, sizeof(float) * h->spf * nch);
        return MP3_E_FRAME;
    }
    unsigned main_begin, scfsi[2];
    GrInfo gr[2][2];
    memset(gr, 0, sizeof gr);
    bool side_ok = read_side(h, f + hdr, &main_begin, scfsi, gr);
    if (h->crc && decode) {
        uint16_t c = crc16(0xFFFF, f + 2, 2);
        c = crc16(c, f + hdr, side);
        if (c != ((uint16_t)f[4] << 8 | f[5])) rc = MP3_E_CRC;
    }
    /* the reservoir: keep what the next frames may refer to, append this frame's main data */
    const unsigned main_len = (unsigned)(h->size - hdr - side);
    const unsigned keep_max = h->lsf ? 255 : 511;
    unsigned prev = m->res_len;
    if (prev > keep_max) {
        memmove(m->res, m->res + prev - keep_max, keep_max);
        prev = keep_max;
    }
    unsigned add = main_len > RES_MAX - prev ? RES_MAX - prev : main_len;
    memcpy(m->res + prev, f + hdr + side, add);
    m->res_len = prev + add;
    memset(m->res + m->res_len, 0, 8);
    if (!decode) return 0;

    bool data_ok = side_ok && rc == 0;
    if (data_ok && main_begin > prev) { rc = MP3_E_RESERVOIR; data_ok = false; }
    STAT(mp3_stats.frames++);
    STAT(mp3_stats.reservoir += main_begin > 0);
    STAT(mp3_stats.crc += h->crc);
    STAT(mp3_stats.ms_frames += nch == 2 && h->mode == 1 && (h->mode_ext & 2));
    STAT(mp3_stats.is_frames += nch == 2 && h->mode == 1 && (h->mode_ext & 1));
    unsigned start = data_ok ? prev - main_begin : 0;
    uint32_t avail = (uint32_t)(m->res_len - start) * 8;
    if (data_ok) {
        uint32_t need = 0;
        for (unsigned g = 0; g < ngr; g++) for (unsigned c = 0; c < nch; c++) need += gr[g][c].part23;
        if (need > avail) { rc = MP3_E_FRAME; data_ok = false; }
    }
    if (!side_ok && !rc) rc = MP3_E_FRAME;
    Bits b = { m->res + start, avail, 0 };
    float out[18][32];
    for (unsigned g = 0; g < ngr; g++) {
        bool ok = data_ok;
        for (unsigned c = 0; c < nch && ok; c++) {
            GrInfo *gi = &gr[g][c];
            uint32_t begin = b.pos, end = begin + gi->part23;
            STAT(mp3_stats.granules++);
            STAT(mp3_stats.block_types[gi->block_type]++);
            STAT(mp3_stats.mixed += gi->mixed);
            STAT(mp3_stats.preflag += gi->preflag);
            STAT(mp3_stats.sfscale += gi->sfscale);
            STAT(mp3_stats.subgain += (gi->subgain[0] | gi->subgain[1] | gi->subgain[2]) != 0);
            STAT(mp3_stats.scfsi += g == 1 && scfsi[c] != 0);
            STAT(mp3_stats.lsf += h->lsf);
#ifdef MP3_STATS
            if (mp3_stats.trace)
                fprintf(stderr, "trace frame=%llu gr=%u ch=%u bt=%u mixed=%u gain=%u sfc=%u sfscale=%u preflag=%u subgain=%u,%u,%u part23=%u bv=%u tables=%u,%u,%u r0=%u r1=%u c1=%u mode_ext=%u\n",
                        (unsigned long long)m->frame_no, g, c, gi->block_type, gi->mixed, gi->global_gain, gi->sfc, gi->sfscale, gi->preflag, gi->subgain[0],
                        gi->subgain[1], gi->subgain[2], gi->part23, gi->big_values, gi->table[0], gi->table[1], gi->table[2], gi->r0, gi->r1, gi->c1table, h->mode_ext);
#endif
            if (h->lsf) read_sf_mpeg2(m, &b, gi, c, c == 1 && h->mode == 1 && (h->mode_ext & 1));
            else read_sf_mpeg1(m, &b, gi, c, g, scfsi[c]);
            if (b.pos > end) { ok = false; break; }
            unsigned nz;
            if (!read_huffman(m, &b, gi, h, end, &nz)) { ok = false; break; }
            m->nonzero[c] = nz;
            requantize(m, gi, h, c, nz);
            b.pos = end;
        }
        if (!ok) {
            if (!rc) rc = MP3_E_FRAME;
            data_ok = false;
            for (unsigned c = 0; c < nch; c++) { memset(m->xr[c], 0, sizeof m->xr[c]); m->nonzero[c] = 0; }
        } else if (nch == 2 && h->mode == 1 && (h->mode_ext & 3)) {
            /* joint stereo works on the lines in their decoded order; the bands of intensity stereo are the right channel's */
            stereo(m, &gr[g][1], h);
            unsigned nz = m->nonzero[0] > m->nonzero[1] ? m->nonzero[0] : m->nonzero[1];   /* (intensity stereo copies only the left's lines) */
            m->nonzero[0] = m->nonzero[1] = nz;
        }
        for (unsigned c = 0; c < nch; c++) {
            const GrInfo *gi = &gr[g][c];
            GrInfo zero;
            if (!ok) { memset(&zero, 0, sizeof zero); gi = &zero; }
            hybrid(m, gi, h, c, m->nonzero[c], out);
            float *pcm = m->pcm + (size_t)g * 576 * nch + c;
            for (int t = 0; t < 18; t++) synthesis(m, c, out[t], pcm + (size_t)t * 32 * nch, nch);
        }
    }
    return rc;
}

/* Where the decoder finds the frame that follows one that ended at `off` (decoding and indexing both walk the stream this way, so a seek
 * lands where a decode from the start would be). Returns 0: a frame of the stream starts right at off (*pos = off); 1: bytes that are not a
 * frame were skipped to the next header that is followed by another one (*pos); 2: there is no further frame (bytes after the last frame,
 * an unknown tag for example, are not an error); 3: the file ends inside the frame that starts at off. */
static int locate(Mp3 *m, uint64_t off, uint64_t *pos, Hdr *h) {
    const uint64_t end = m->info.audio_end;
    size_t got;
    if (off >= end) return 2;
    const uint8_t *p = peek(m, off, 4, &got);
    if (p && got == 4 && parse_header(p, h) && h->size && same_stream(&m->first, h)) {
        if (off + h->size <= end) { *pos = off; return 0; }
        return 3;
    }
    for (uint64_t o = off + 1; o + 4 <= end; o++) {
        p = peek(m, o, 4, &got);
        if (got < 4) break;
        if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) continue;
        if (frame_at(m, o, &m->first, h, end)) { *pos = o; return 1; }
    }
    return 2;
}

/* Finds the next frame and decodes it. Returns 0, a damage code, or 1 at the end of the stream. */
static int next_frame(Mp3 *m) {
    const uint64_t end = m->info.audio_end;
    uint64_t pos;
    Hdr h;
    int k = locate(m, m->at, &pos, &h);
    if (k == 2) { m->at = end; return 1; }
    if (k == 3) { m->at = end; m->errors++; return MP3_E_TRUNCATED; }
    size_t got;
    const uint8_t *f = peek(m, pos, h.size, &got);
    if (!f || got < h.size) { m->at = end; m->errors++; return MP3_E_IO; }
    index_add(m, m->frame_no, pos);
    int d = decode_frame(m, &h, f, true);
    m->at = pos + h.size;
    m->frame_no++;
    int rc = k == 1 ? MP3_E_SYNC : 0;
    if (d) {
        m->concealed += h.spf;
        if (!rc) rc = d;
    }
    if (rc) m->errors++;
    return rc;
}

/* ======================================================================================================= reading */

static ssize_t read_any(Mp3 *m, int16_t *o16, float *of, size_t frames) {
    if (m->pending) { int e = m->pending; m->pending = 0; return e; }
    const unsigned nch = m->info.channels;
    size_t done = 0;
    while (done < frames) {
        if (m->pcm_pos >= m->pcm_len) {
            if (m->dpos >= m->skip && m->dpos - m->skip >= m->limit) break;
            int rc = next_frame(m);
            if (rc == 1) break;
            if (rc < 0) {
                if (done) { m->pending = rc; break; }
                return rc;
            }
            continue;
        }
        /* samples before the start (encoder delay) are dropped; samples past the limit end the stream */
        if (m->dpos < m->skip) {
            uint64_t drop = m->skip - m->dpos;
            unsigned have = m->pcm_len - m->pcm_pos;
            unsigned d = drop < have ? (unsigned)drop : have;
            m->pcm_pos += d;
            m->dpos += d;
            continue;
        }
        uint64_t left = m->limit - (m->dpos - m->skip);
        if (!left) break;
        size_t n = m->pcm_len - m->pcm_pos;
        if (n > frames - done) n = frames - done;
        if (n > left) n = (size_t)left;
        const float *src = m->pcm + (size_t)m->pcm_pos * nch;
        if (of) memcpy(of + done * nch, src, n * nch * sizeof(float));
        else
            for (size_t i = 0; i < n * nch; i++) {
                float x = src[i] * 32768.0f;
                /* Clipped in floating point first: a damaged stream can decode to huge samples (or a NaN), and converting such a float to int is
                 * undefined (the lead's fuzz run of 2026-12-15 negated INT_MIN here); a NaN is silence. */
                if (x != x) x = 0.0f;
                else if (x > 32767.0f) x = 32767.0f;
                else if (x < -32768.0f) x = -32768.0f;
                int v = x >= 0 ? (int)(x + 0.5f) : -(int)(-x + 0.5f);
                o16[done * nch + i] = (int16_t)(v > 32767 ? 32767 : v);
            }
        done += n;
        m->pcm_pos += (unsigned)n;
        m->dpos += n;
    }
    return (ssize_t)done;
}

ssize_t mp3_read(Mp3 *m, int16_t *out, size_t frames) { return read_any(m, out, NULL, frames); }
ssize_t mp3_read_float(Mp3 *m, float *out, size_t frames) { return read_any(m, NULL, out, frames); }

uint64_t mp3_tell(const Mp3 *m) { return m->dpos > m->skip ? m->dpos - m->skip : 0; }

/* ======================================================================================================== seeking */

/* Walks frame headers from the last indexed frame until frame `want` is indexed or the stream ends (the same walk as next_frame's). */
static void index_upto(Mp3 *m, uint64_t want) {
    while (!m->index_complete && m->index_len <= want) {
        uint64_t off = m->audio_start, pos;
        Hdr h;
        if (m->index_len) {
            size_t got;
            const uint8_t *p = peek(m, m->index[m->index_len - 1], 4, &got);
            if (!p || got < 4 || !parse_header(p, &h) || !h.size) { m->index_complete = true; return; }
            off = m->index[m->index_len - 1] + h.size;
        }
        if (locate(m, off, &pos, &h) >= 2) { m->index_complete = true; return; }
        if (!index_add(m, m->index_len, pos)) return;
    }
}

int mp3_scan(Mp3 *m) {
    index_upto(m, UINT64_MAX - 1);
    Mp3Info *in = &m->info;
    if (!m->index_complete) return MP3_E_NOMEM;
    if (in->length_exact) return 0;                                     /* the header's count stands */
    in->frames = (uint32_t)m->index_len;
    in->total_samples = (uint64_t)in->frames * in->samples_per_frame;
    in->length_exact = true;                                            /* (no limit is set: the end of a cut file must still be reported) */
    return 0;
}

int mp3_seek(Mp3 *m, uint64_t sample) {
    const unsigned spf = m->info.samples_per_frame;
    if (m->limit != UINT64_MAX && sample > m->limit) sample = m->limit;
    uint64_t d = sample + m->skip;
    uint64_t f = d / spf;
    index_upto(m, f);
    m->pending = 0;
    reset_state(m);
    if (f >= m->index_len) {                                            /* past the last frame: the end */
        m->at = m->info.audio_end;
        m->frame_no = m->index_len;
        m->dpos = (uint64_t)m->index_len * spf;
        if (m->dpos < d && m->limit == UINT64_MAX) { /* nothing more */ }
        return 0;
    }
    /* The output of frame f depends on the two granules before it: the IMDCT overlap of the last one, and the synthesis filter's memory, which holds
     * the subband samples of the last 16 time slots, and those include the overlap from the granule before that. So the frames that hold the two granules
     * before f are decoded and their output thrown away (frame f - 1 in MPEG-1, which has two granules a frame; f - 2 and f - 1 in MPEG-2), after the bit
     * reservoir has been filled from as far back as the first of them may refer to (only the main data of those frames is read, nothing is decoded). */
    uint64_t dec0 = f;
    if (f > 0) dec0 = f - 1;
    if (m->first.lsf && f > 1) dec0 = f - 2;
    uint64_t start = dec0;
    {
        unsigned acc = 0, need = m->first.lsf ? 255 : 511;
        size_t side = m->first.lsf ? (m->first.channels == 1 ? 9 : 17) : (m->first.channels == 1 ? 17 : 32);
        size_t hdr = 4 + (m->first.crc ? 2 : 0);
        while (start > 0 && acc < need) {
            start--;
            uint64_t a = m->index[start], b = m->index[start + 1];
            acc += b - a > hdr + side ? (unsigned)(b - a - hdr - side) : 0;
        }
    }
    for (uint64_t k = start; k < f; k++) {
        Hdr h;
        size_t got;
        const uint8_t *p = peek(m, m->index[k], 4, &got);
        if (got < 4 || !parse_header(p, &h) || !h.size) continue;
        const uint8_t *fr = peek(m, m->index[k], h.size, &got);
        if (!fr || got < h.size) continue;
        decode_frame(m, &h, fr, k >= dec0);
    }
    m->pcm_len = m->pcm_pos = 0;
    m->at = m->index[f];
    m->frame_no = f;
    m->dpos = f * spf;
    /* the samples of frame f before the target are decoded and dropped by read_any's skip logic: */
    if (d > m->dpos) {
        int rc = next_frame(m);
        if (rc < 0 && rc != MP3_E_SYNC) m->pending = rc;
        if (rc == 1) return 0;
        m->pcm_pos = (unsigned)(d - m->dpos);
        m->dpos = d;
    }
    return 0;
}

/* ======================================================================================================= sniffing */

bool mp3_sniff(const uint8_t *buf, size_t n) {
    if (n < 4) return false;
    Hdr h, t;
    if (!parse_header(buf, &h) || h.layer != 3 || !h.size) return false;
    if (h.size == n) return true;                                       /* a file of one frame */
    return h.size + 4 <= n && parse_header(buf + h.size, &t) && same_stream(&h, &t);
}
