#ifndef AUDIO_FIFO_FAST_H
#define AUDIO_FIFO_FAST_H
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
/* Only for byte FIFOs with power-of-two depth, non-overwriting, little-endian PCM,
   one producer and one consumer on the same core. Called in audio IRQ; the other
   side runs in the lower-priority USB interrupt or task. No DMA accesses these software rings. */
static inline bool audio_fifo_read_frame(tu_fifo_t *f, int16_t frame[2]) {
    if (!f) return false;
    unsigned depth=f->depth, r=f->rd_idx, w=f->wr_idx;
    if (((w-r)&(2U*depth-1U))<4U) return false;
    __atomic_signal_fence(__ATOMIC_ACQUIRE);
    memcpy(frame,f->buffer+(r&(depth-1U)),4);
    __atomic_signal_fence(__ATOMIC_RELEASE);
    f->rd_idx=(r+4U)&(2U*depth-1U);
    return true;
}
static inline bool audio_fifo_write_sample(tu_fifo_t *f, int16_t sample) {
    if (!f) return false;
    unsigned depth=f->depth, r=f->rd_idx, w=f->wr_idx;
    if (((w-r)&(2U*depth-1U))>depth-2U) return false;
    __atomic_signal_fence(__ATOMIC_ACQUIRE);
    memcpy(f->buffer+(w&(depth-1U)),&sample,2);
    __atomic_signal_fence(__ATOMIC_RELEASE);
    f->wr_idx=(w+2U)&(2U*depth-1U);
    return true;
}
#endif
