#include <crypto.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <gensokyo.h>

/* ------------------------------------------------------------------ SHA-256 */

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_ctx *c, const uint8_t *p) {
    uint32_t w[64], a, b, cc, d, e, f, g, h;
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void sha256_init(sha256_ctx *c) {
    static const uint32_t init[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(c->h, init, sizeof init);
    c->len = 0;
    c->n = 0;
}

void sha256_update(sha256_ctx *c, const void *data, size_t n) {
    const uint8_t *p = data;
    c->len += n;
    while (n) {
        size_t take = 64 - c->n < n ? 64 - c->n : n;
        memcpy(c->buf + c->n, p, take);
        c->n += take; p += take; n -= take;
        if (c->n == 64) { sha256_block(c, c->buf); c->n = 0; }
    }
}

void sha256_final(sha256_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80;
    sha256_update(c, &pad, 1);
    pad = 0;
    while (c->n != 56) sha256_update(c, &pad, 1);
    uint8_t lenbuf[8];
    for (int i = 0; i < 8; i++) lenbuf[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(c, lenbuf, 8);
    for (int i = 0; i < 8; i++) { out[i * 4] = (uint8_t)(c->h[i] >> 24); out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16); out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8); out[i * 4 + 3] = (uint8_t)c->h[i]; }
}

/* ------------------------------------------------------------------ MD5 */

static const uint32_t K5[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};

static void md5_block(md5_ctx *c, const uint8_t *p) {
    static const uint8_t S[64] = { 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                                   4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
    uint32_t m[16], a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    for (int i = 0; i < 16; i++) m[i] = (uint32_t)p[i * 4] | (uint32_t)p[i * 4 + 1] << 8 | (uint32_t)p[i * 4 + 2] << 16 | (uint32_t)p[i * 4 + 3] << 24;
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16) { f = (b & cc) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & cc); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ cc ^ d; g = (3 * i + 5) & 15; }
        else { f = cc ^ (b | ~d); g = (7 * i) & 15; }
        uint32_t tmp = d;
        d = cc; cc = b;
        uint32_t x = a + f + K5[i] + m[g];
        b = b + ((x << S[i]) | (x >> (32 - S[i])));
        a = tmp;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
}

void md5_init(md5_ctx *c) {
    c->h[0] = 0x67452301; c->h[1] = 0xefcdab89; c->h[2] = 0x98badcfe; c->h[3] = 0x10325476;
    c->len = 0;
    c->n = 0;
}

void md5_update(md5_ctx *c, const void *data, size_t n) {
    const uint8_t *p = data;
    c->len += n;
    while (n) {
        size_t take = 64 - c->n < n ? 64 - c->n : n;
        memcpy(c->buf + c->n, p, take);
        c->n += take; p += take; n -= take;
        if (c->n == 64) { md5_block(c, c->buf); c->n = 0; }
    }
}

void md5_final(md5_ctx *c, uint8_t out[16]) {
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80;
    md5_update(c, &pad, 1);
    pad = 0;
    while (c->n != 56) md5_update(c, &pad, 1);
    uint8_t lenbuf[8];
    for (int i = 0; i < 8; i++) lenbuf[i] = (uint8_t)(bits >> (8 * i));
    md5_update(c, lenbuf, 8);
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) out[i * 4 + j] = (uint8_t)(c->h[i] >> (8 * j));
}

/* ------------------------------------------------------------------ CRC-32 (the zlib/PNG polynomial) */

uint32_t crc32_update(uint32_t crc, const void *data, size_t n) {
    static uint32_t table[256];
    if (!table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    }
    const uint8_t *p = data;
    crc = ~crc;
    while (n--) crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/* ------------------------------------------------------------------ SHA-512 (FIPS 180-4) */

static const uint64_t K512[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull, 0x3956c25bf348b538ull, 0x59f111f1b605d019ull,
    0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull, 0xd807aa98a3030242ull, 0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull, 0xc19bf174cf692694ull, 0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull,
    0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull, 0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
    0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull, 0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
    0x06ca6351e003826full, 0x142929670a0e6e70ull, 0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
    0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull, 0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull,
    0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull, 0xd192e819d6ef5218ull, 0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull, 0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull,
    0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull, 0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull, 0xca273eceea26619cull, 0xd186b8c721c0c207ull,
    0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull, 0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
    0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull, 0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull,
    0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull,
};

#define ROR64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

static void gap_sha512_block(gap_sha512_ctx *c, const uint8_t *p) {
    uint64_t w[80], a, b, cc, d, e, f, g, h;
    for (int i = 0; i < 16; i++) {
        w[i] = 0;
        for (int k = 0; k < 8; k++) w[i] = w[i] << 8 | p[i * 8 + k];
    }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = ROR64(w[i - 15], 1) ^ ROR64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ROR64(w[i - 2], 19) ^ ROR64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (int i = 0; i < 80; i++) {
        uint64_t S1 = ROR64(e, 14) ^ ROR64(e, 18) ^ ROR64(e, 41);
        uint64_t ch = (e & f) ^ (~e & g);
        uint64_t t1 = h + S1 + ch + K512[i] + w[i];
        uint64_t S0 = ROR64(a, 28) ^ ROR64(a, 34) ^ ROR64(a, 39);
        uint64_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint64_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void gap_sha512_init(gap_sha512_ctx *c) {
    static const uint64_t init[8] = { 0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
                                      0x510e527fade682d1ull, 0x9b05688c2b3e6c1full, 0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull };
    memcpy(c->h, init, sizeof init);
    c->len = 0;
    c->n = 0;
}

void gap_sha512_update(gap_sha512_ctx *c, const void *data, size_t n) {
    const uint8_t *p = data;
    c->len += n;
    while (n) {
        size_t take = 128 - c->n < n ? 128 - c->n : n;
        memcpy(c->buf + c->n, p, take);
        c->n += take; p += take; n -= take;
        if (c->n == 128) { gap_sha512_block(c, c->buf); c->n = 0; }
    }
}

void gap_sha512_final(gap_sha512_ctx *c, uint8_t out[64]) {
    uint64_t bits = c->len * 8;                                         /* (the length field is 128 bits: the upper 64 are 0 for any message this holds) */
    uint8_t pad = 0x80;
    gap_sha512_update(c, &pad, 1);
    pad = 0;
    while (c->n != 112) gap_sha512_update(c, &pad, 1);
    uint8_t lenbuf[16] = { 0 };
    for (int i = 0; i < 8; i++) lenbuf[8 + i] = (uint8_t)(bits >> (56 - 8 * i));
    gap_sha512_update(c, lenbuf, 16);
    for (int i = 0; i < 8; i++) for (int k = 0; k < 8; k++) out[i * 8 + k] = (uint8_t)(c->h[i] >> (56 - 8 * k));
}

/* ------------------------------------------------------------------ SHA-crypt: $6$ (SHA-512) and $5$ (SHA-256)
 * Written from Ulrich Drepper's public specification "Unix crypt using SHA-256 and SHA-512" (2007), the scheme glibc's and libxcrypt's crypt(3), Linux-PAM's
 * pam_unix and the shadow tools read and write: "$6$" [ "rounds=N$" ] SALT "$" HASH, SALT at most 16 characters, N from 1000 to 999999999 (5000 when absent),
 * HASH the final digest in the crypt base-64 alphabet with the byte order the specification fixes. */

typedef struct { int len; void (*init)(void *); void (*update)(void *, const void *, size_t); void (*final)(void *, uint8_t *); } ShaKind;
typedef union { sha256_ctx s256; gap_sha512_ctx s512; } ShaCtx;

static void k256_init(void *c) { sha256_init(c); }
static void k256_update(void *c, const void *d, size_t n) { sha256_update(c, d, n); }
static void k256_final(void *c, uint8_t *o) { sha256_final(c, o); }
static void k512_init(void *c) { gap_sha512_init(c); }
static void k512_update(void *c, const void *d, size_t n) { gap_sha512_update(c, d, n); }
static void k512_final(void *c, uint8_t *o) { gap_sha512_final(c, o); }
static const ShaKind SHA256K = { 32, k256_init, k256_update, k256_final }, SHA512K = { 64, k512_init, k512_update, k512_final };

static const char B64[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

static char *b64_from_24(char *o, uint8_t b2, uint8_t b1, uint8_t b0, int n) {
    uint32_t w = (uint32_t)b2 << 16 | (uint32_t)b1 << 8 | b0;
    while (n-- > 0) { *o++ = B64[w & 0x3f]; w >>= 6; }
    return o;
}

/* "Repeat" the digest D (L bytes) to n bytes into out (steps 16 and 20 of the specification). */
static void repeat_digest(const uint8_t *d, int L, size_t n, uint8_t *out) {
    for (size_t i = 0; i < n; i++) out[i] = d[i % (size_t)L];
}

/* SPEC is "$6$..." or "$5$..." (a stored hash or a salt setting). Writes the whole crypt string into out; 0, or -1 for a malformed setting. */
static int sha_crypt(const char *password, const char *spec, char *out, size_t outsz) {
    const ShaKind *k = spec[1] == '6' ? &SHA512K : &SHA256K;
    const char *s = spec + 3;
    unsigned long rounds = 5000;
    bool custom = false;
    if (!strncmp(s, "rounds=", 7)) {
        const char *q = s + 7;
        unsigned long v = 0;
        if (*q < '0' || *q > '9') return -1;
        while (*q >= '0' && *q <= '9') { v = v * 10 + (unsigned long)(*q - '0'); if (v > 999999999ul) v = 999999999ul; q++; }
        if (*q != '$') return -1;
        rounds = v < 1000 ? 1000 : v;
        custom = true;
        s = q + 1;
    }
    size_t sl = strcspn(s, "$");
    if (sl > 16) sl = 16;
    size_t pl = strlen(password);
    const int L = k->len;
    ShaCtx ctx, alt;
    uint8_t A[64], B[64], DP[64], DS[64];

    k->init(&alt);                                                      /* B = H(P S P) */
    k->update(&alt, password, pl);
    k->update(&alt, s, sl);
    k->update(&alt, password, pl);
    k->final(&alt, B);

    k->init(&ctx);                                                      /* A = H(P S, B repeated to the length of P, then B or P by the bits of that length) */
    k->update(&ctx, password, pl);
    k->update(&ctx, s, sl);
    size_t cnt;
    for (cnt = pl; cnt > (size_t)L; cnt -= (size_t)L) k->update(&ctx, B, (size_t)L);
    k->update(&ctx, B, cnt);
    for (cnt = pl; cnt > 0; cnt >>= 1) {
        if (cnt & 1) k->update(&ctx, B, (size_t)L);
        else k->update(&ctx, password, pl);
    }
    k->final(&ctx, A);

    k->init(&alt);                                                      /* DP = H(P repeated as often as P is long); the sequence P' is DP repeated to that length */
    for (size_t i = 0; i < pl; i++) k->update(&alt, password, pl);
    k->final(&alt, DP);
    uint8_t *Pseq = malloc(pl + 1);
    if (!Pseq) return -1;
    repeat_digest(DP, L, pl, Pseq);

    k->init(&alt);                                                      /* DS = H(S repeated 16 + A[0] times); S' is DS repeated to the length of S */
    for (int i = 0; i < 16 + A[0]; i++) k->update(&alt, s, sl);
    k->final(&alt, DS);
    uint8_t Sseq[16];
    repeat_digest(DS, L, sl, Sseq);

    uint8_t C[64];
    memcpy(C, A, (size_t)L);
    for (unsigned long r = 0; r < rounds; r++) {                       /* the rounds */
        k->init(&ctx);
        if (r & 1) k->update(&ctx, Pseq, pl); else k->update(&ctx, C, (size_t)L);
        if (r % 3) k->update(&ctx, Sseq, sl);
        if (r % 7) k->update(&ctx, Pseq, pl);
        if (r & 1) k->update(&ctx, C, (size_t)L); else k->update(&ctx, Pseq, pl);
        k->final(&ctx, C);
    }
    memset(Pseq, 0, pl);
    free(Pseq);

    char enc[100], *o = enc;
    if (L == 64) {
        static const uint8_t ord[21][3] = { { 0, 21, 42 }, { 22, 43, 1 }, { 44, 2, 23 }, { 3, 24, 45 }, { 25, 46, 4 }, { 47, 5, 26 }, { 6, 27, 48 },
                                            { 28, 49, 7 }, { 50, 8, 29 }, { 9, 30, 51 }, { 31, 52, 10 }, { 53, 11, 32 }, { 12, 33, 54 }, { 34, 55, 13 },
                                            { 56, 14, 35 }, { 15, 36, 57 }, { 37, 58, 16 }, { 59, 17, 38 }, { 18, 39, 60 }, { 40, 61, 19 }, { 62, 20, 41 } };
        for (int i = 0; i < 21; i++) o = b64_from_24(o, C[ord[i][0]], C[ord[i][1]], C[ord[i][2]], 4);
        o = b64_from_24(o, 0, 0, C[63], 2);
    } else {
        static const uint8_t ord[10][3] = { { 0, 10, 20 }, { 21, 1, 11 }, { 12, 22, 2 }, { 3, 13, 23 }, { 24, 4, 14 }, { 15, 25, 5 }, { 6, 16, 26 },
                                            { 27, 7, 17 }, { 18, 28, 8 }, { 9, 19, 29 } };
        for (int i = 0; i < 10; i++) o = b64_from_24(o, C[ord[i][0]], C[ord[i][1]], C[ord[i][2]], 4);
        o = b64_from_24(o, 0, C[31], C[30], 3);
    }
    *o = 0;
    char rbuf[24] = "";
    if (custom) snprintf(rbuf, sizeof rbuf, "rounds=%lu$", rounds);
    snprintf(out, outsz, "$%c$%s%.*s$%s", spec[1], rbuf, (int)sl, s, enc);
    memset(C, 0, sizeof C);
    memset(A, 0, sizeof A);
    return 0;
}

/* ------------------------------------------------------------------ passwords
 * Since 2026-12-08 a new password is stored as SHA-crypt with SHA-512 ("$6$", above), which the Linux distribution's su, sudo, passwd and login read through
 * pam_unix, so both sides check the same /etc/shadow (docs/UNIFIED_ROOT.md, "State: Linux privileges"). TouhouOS's older scheme "$gap$SALT$HEX" (3001 rounds of
 * SHA-256 over the digest, the salt and the password) is still checked, so an account keeps working until its password is set again. */

#define HASH_ROUNDS 3000

static void to_hex(const uint8_t *in, size_t n, char *out) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[i * 2] = hex[in[i] >> 4]; out[i * 2 + 1] = hex[in[i] & 15]; }
    out[n * 2] = 0;
}

static bool is_sha_crypt(const char *s) { return s[0] == '$' && (s[1] == '5' || s[1] == '6') && s[2] == '$'; }

void gap_hash_password(const char *password, const char *salt, char *out, size_t outsz) {
    if (is_sha_crypt(salt)) {                                           /* a "$6$..." or "$5$..." setting or hash */
        if (sha_crypt(password, salt, out, outsz) < 0 && outsz) out[0] = 0;
        return;
    }
    if (strncmp(salt, "$gap$", 5)) {                                    /* a plain salt: a new hash, SHA-512 crypt */
        char spec[24];
        snprintf(spec, sizeof spec, "$6$%.16s", salt);
        if (sha_crypt(password, spec, out, outsz) < 0 && outsz) out[0] = 0;
        return;
    }
    char s[24];
    salt += 5;
    size_t sl = strcspn(salt, "$");
    if (sl > sizeof s - 1) sl = sizeof s - 1;
    memcpy(s, salt, sl);
    s[sl] = 0;
    uint8_t digest[32];
    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, s, sl);
    sha256_update(&c, password, strlen(password));
    sha256_final(&c, digest);
    for (int i = 0; i < HASH_ROUNDS; i++) {
        sha256_init(&c);
        sha256_update(&c, digest, 32);
        sha256_update(&c, s, sl);
        sha256_update(&c, password, strlen(password));
        sha256_final(&c, digest);
    }
    char hex[65];
    to_hex(digest, 32, hex);
    snprintf(out, outsz, "$gap$%s$%s", s, hex);
}

/* Compares without stopping at the first difference: how long a check takes says nothing about how much of a guess was right. */
static bool same_text(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned diff = (unsigned)(la ^ lb);
    for (size_t i = 0; i < la && i < lb; i++) diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}

int gap_check_password(const char *password, const char *stored) {
    if (!stored || !*stored) return 0;
    if (!strncmp(stored, "$gap$", 5) || is_sha_crypt(stored)) {
        char out[160];
        gap_hash_password(password, stored, out, sizeof out);
        bool ok = out[0] && same_text(out, stored);
        memset(out, 0, sizeof out);
        return ok;
    }
    return 0;                                   /* "x", "*" and "!" mean no password login; another scheme ("$y$": yescrypt) is not checked here */
}

void gap_make_salt(char *out, size_t n) {
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    unsigned char r[16];
    if (n > 17) n = 17;
    gap_getrandom(r, n - 1);
    for (size_t i = 0; i + 1 < n; i++) out[i] = alphabet[r[i] % 62];
    out[n - 1] = 0;
}
