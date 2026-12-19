#ifndef TX_DSP_H
#define TX_DSP_H
#include <stdint.h>
#include <stdbool.h>
#define TX_DELAY_CAPACITY 9600U  /* 200 ms at 48 kHz, mono signed PCM */
typedef struct {
    int16_t samples[TX_DELAY_CAPACITY];
    uint16_t length, index, filled;
} TxDelay;
static inline void TXDelay_Reset(TxDelay *d, uint32_t length) {
    d->length = length>TX_DELAY_CAPACITY?TX_DELAY_CAPACITY:length;
    d->index=d->filled=0;
}
static inline int16_t TXDelay_Push(TxDelay *d,int16_t sample) {
    if (!d->length) return sample;
    int16_t out=d->filled==d->length?d->samples[d->index]:0;
    if (d->filled<d->length) d->filled++;
    d->samples[d->index]=sample;
    if (++d->index==d->length) d->index=0;
    return out;
}
static inline int16_t PCMScale(int16_t sample,uint16_t volume) {
    if (volume==65535U) return sample; /* exact unity with original rounding */
    if (!volume) return 0;
    return (int16_t)(((int32_t)sample*volume+(sample>0?32768:-32768))/65536);
}
static inline int16_t PCMMix(int16_t l,int16_t r,uint8_t mode) {
    return mode==1?l:mode==2?r:((int32_t)l+r)/2;
}
static inline uint32_t TXHoldSamples(uint32_t rate,uint32_t tailTicks,uint16_t delay) {
    if (tailTicks<1) tailTicks=1;
    if (tailTicks>65535) tailTicks=65535;
    return (uint32_t)((rate* (uint64_t)tailTicks +15999U)/16000U)+delay;
}
#endif
