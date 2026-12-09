/*
 * A sequence count (SMP phase B, docs/SMP.md "One TSC clock across the cores"): one writer (it must exclude other writers itself: for the clock,
 * only CPU 0's tick writes), any number of readers that never block it. The writer makes the count odd, changes the data and makes it even again;
 * a reader takes the count, reads, and reads again if the count was odd or has changed meanwhile.
 *
 *     u32 s;
 *     do { s = seq_read_begin(&sc); copy = data; } while (seq_read_retry(&sc, s));
 *
 * A reader inside the writer's own section (on the same CPU, say an interrupt handler that interrupted the writer) would retry for ever: code that
 * can run there reads the data directly. The orderings are the C11 fences the compiler turns into nothing more than compiler barriers on x86-64
 * (stores are not reordered with stores, nor loads with loads).
 */
#ifndef K_SEQCOUNT_H
#define K_SEQCOUNT_H

#include "types.h"

typedef struct { volatile u32 seq; } SeqCount;

static inline void seq_write_begin(SeqCount *s) {
    __atomic_store_n(&s->seq, s->seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void seq_write_end(SeqCount *s) {
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&s->seq, s->seq + 1, __ATOMIC_RELAXED);
}

static inline u32 seq_read_begin(const SeqCount *s) {
    return __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
}

static inline bool seq_read_retry(const SeqCount *s, u32 start) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return (start & 1) || __atomic_load_n(&s->seq, __ATOMIC_RELAXED) != start;
}

#endif
