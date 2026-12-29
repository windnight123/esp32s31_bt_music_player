#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RESAMPLER_OUTPUT_HZ 44100U

/** Streaming stereo 16-bit resampler. Input is interleaved L,R. */
typedef struct {
    uint32_t in_rate;
    uint64_t step_q32;
    int64_t phase_q32;
    int32_t prev_l;
    int32_t prev_r;
    bool has_prev;
} stereo_resampler_t;

void stereo_resampler_init(stereo_resampler_t *r, uint32_t in_rate);

/**
 * Resample one consecutive input block to 44.1 kHz.
 * out_cap_frames must be at least ceil(in_frames*in_rate/44100)+2;
 * otherwise 0 is returned and internal state is left untouched.
 */
size_t stereo_resampler_process(stereo_resampler_t *r, const int16_t *in,
                                size_t in_frames, int16_t *out, size_t out_cap_frames);

#ifdef __cplusplus
}
#endif
