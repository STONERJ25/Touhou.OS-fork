/* mp3stats.h: coverage counters of the MP3 decoder, compiled only into the host tests' tool (-DMP3_STATS; see mp3.c). */
#ifndef LIBAUDIO_MP3STATS_H
#define LIBAUDIO_MP3STATS_H
#include <stdint.h>
typedef struct {
    uint64_t frames, granules, lsf, crc, reservoir, ms_frames, is_frames, is_lines;
    uint64_t block_types[4], mixed, preflag, sfscale, subgain, scfsi;
    uint64_t pairs[32], quads[2], escapes;
    uint64_t words[33][256];
    int trace;                                  /* print a line per granule to stderr */                    /* by code word set (1..24 as in mp3_huff_spec, 32 = count1 table A) and symbol */
} Mp3Stats;
extern Mp3Stats mp3_stats;
#endif
