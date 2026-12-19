#ifndef AUDIO_FIFO_FAST_H
#define AUDIO_FIFO_FAST_H
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* Application-owned SPSC byte ring. Both indices wrap naturally at 65536;
 * capacity is a power of two < 32768. On Cortex-M a naturally aligned 16-bit
 * load/store is atomic. No DMA or second core accesses these rings. */
typedef struct {
    uint8_t *buffer;
    uint16_t depth;
    volatile uint16_t head, tail;
} audio_ring_t;
static inline uint16_t audio_ring_count(const audio_ring_t *f) {
    return (uint16_t)(f->head-f->tail);
}
/* Only called when the audio IRQ is disabled and the producer stopped. */
static inline void audio_ring_clear(audio_ring_t *f) { f->head=f->tail=0; }
static inline bool audio_fifo_read_frame(audio_ring_t *f, int16_t frame[2]) {
    uint16_t r=f->tail, w=f->head;
    if ((uint16_t)(w-r)<4U) return false;
    __atomic_signal_fence(__ATOMIC_ACQUIRE);
    memcpy(frame,f->buffer+(r&(f->depth-1U)),4);
    __atomic_signal_fence(__ATOMIC_RELEASE);
    f->tail=r+4U;
    return true;
}
static inline bool audio_fifo_write_sample(audio_ring_t *f, int16_t sample) {
    uint16_t r=f->tail, w=f->head;
    if ((uint16_t)(w-r)>f->depth-2U) return false;
    __atomic_signal_fence(__ATOMIC_ACQUIRE);
    memcpy(f->buffer+(w&(f->depth-1U)),&sample,2);
    __atomic_signal_fence(__ATOMIC_RELEASE);
    f->head=w+2U;
    return true;
}
/* Consumer snapshots head before reading. Producer cannot overwrite unread data. */
static inline uint16_t audio_ring_read(audio_ring_t *f, void *dest, uint16_t wanted) {
    uint16_t r=f->tail, count=(uint16_t)(f->head-r);
    if (wanted>count) wanted=count;
    __atomic_signal_fence(__ATOMIC_ACQUIRE);
    uint16_t offset=r&(f->depth-1U), first=f->depth-offset;
    if (first>wanted) first=wanted;
    memcpy(dest,f->buffer+offset,first);
    if (wanted>first) memcpy((uint8_t*)dest+first,f->buffer,wanted-first);
    __atomic_signal_fence(__ATOMIC_RELEASE);
    f->tail=r+wanted;
    return wanted;
}
#endif
