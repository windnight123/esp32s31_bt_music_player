#include "resampler.h"
#include <string.h>

void stereo_resampler_init(stereo_resampler_t *r, uint32_t in_rate)
{
    memset(r, 0, sizeof(*r));
    r->in_rate = in_rate;
    if (in_rate != 0) {
        r->step_q32 = (((uint64_t)in_rate) << 32) / RESAMPLER_OUTPUT_HZ;
    }
}

static inline int16_t lerp_s16(int32_t a, int32_t b, uint32_t frac_q32)
{
    int64_t diff = (int64_t)b - (int64_t)a;
    int64_t v = (int64_t)a + ((diff * (int64_t)frac_q32 + (1LL << 31)) >> 32);
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return (int16_t)v;
}

size_t stereo_resampler_process(stereo_resampler_t *r, const int16_t *in,
                                size_t in_frames, int16_t *out, size_t out_cap_frames)
{
    if (r == NULL || in == NULL || out == NULL || in_frames == 0 || r->in_rate == 0) {
        return 0;
    }
    if (r->in_rate == RESAMPLER_OUTPUT_HZ) {
        size_t n = in_frames < out_cap_frames ? in_frames : out_cap_frames;
        memcpy(out, in, n * 2U * sizeof(int16_t));
        return n;
    }
    uint64_t needed = (((uint64_t)in_frames * r->in_rate + (RESAMPLER_OUTPUT_HZ - 1U)) /
                       RESAMPLER_OUTPUT_HZ) + 2U;
    if (out_cap_frames < needed) {
        return 0;
    }

    if (!r->has_prev) {
        r->prev_l = in[0];
        r->prev_r = in[1];
        r->has_prev = true;
        r->phase_q32 = 0;
    }

    int64_t phase = r->phase_q32;
    const int64_t end = ((int64_t)(in_frames - 1U)) << 32;
    const int64_t step = (int64_t)r->step_q32;
    size_t produced = 0;
    while (phase < end) {
        int32_t s0l, s0r, s1l, s1r;
        uint32_t frac;
        if (phase < 0) {
            /* Only the previous frame is needed for the carry interval [-1, 0). */
            s0l = r->prev_l;
            s0r = r->prev_r;
            s1l = in[0];
            s1r = in[1];
            frac = (uint32_t)(phase + (1LL << 32));
        } else {
            size_t idx = (size_t)(phase >> 32);
            s0l = in[idx * 2U];
            s0r = in[idx * 2U + 1U];
            s1l = in[(idx + 1U) * 2U];
            s1r = in[(idx + 1U) * 2U + 1U];
            frac = (uint32_t)phase;
        }
        out[produced * 2U] = lerp_s16(s0l, s1l, frac);
        out[produced * 2U + 1U] = lerp_s16(s0r, s1r, frac);
        produced++;
        phase += step;
    }
    r->prev_l = in[(in_frames - 1U) * 2U];
    r->prev_r = in[(in_frames - 1U) * 2U + 1U];
    r->phase_q32 = phase - (((int64_t)in_frames) << 32);
    return produced;
}
