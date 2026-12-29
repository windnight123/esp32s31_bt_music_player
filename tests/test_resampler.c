#include "resampler.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <assert.h>

static size_t run_chunks(stereo_resampler_t *r, const int16_t *in, size_t frames,
                         size_t chunk, int16_t *out, size_t cap)
{
    size_t ip = 0, op = 0;
    while (ip < frames) {
        size_t n = frames - ip;
        if (n > chunk) n = chunk;
        size_t made = stereo_resampler_process(r, in + ip * 2, n,
                                               out + op * 2, cap - op);
        assert(made > 0 || n == 1);
        ip += n;
        op += made;
    }
    return op;
}

int main(void)
{
    const uint32_t rates[] = {44100, 48000, 32000, 22050, 16000, 8000, 96000};
    int16_t *in = calloc(96000 * 2, sizeof(int16_t));
    int16_t *out = calloc(200000 * 2, sizeof(int16_t));
    assert(in && out);
    for (size_t ri = 0; ri < sizeof(rates) / sizeof(rates[0]); ri++) {
        uint32_t sr = rates[ri];
        const size_t frames = sr; /* one second */
        for (size_t i = 0; i < frames; i++) {
            int16_t v = (int16_t)(12000.0 * sin(2.0 * 3.141592653589793 * 440.0 * i / sr));
            in[i * 2] = v;
            in[i * 2 + 1] = (int16_t)-v;
        }
        stereo_resampler_t r;
        stereo_resampler_init(&r, sr);
        size_t n = run_chunks(&r, in, frames, 1152, out, 200000);
        size_t expect = (size_t)llround((double)frames * 44100.0 / sr);
        if (n + 8 < expect || n > expect + 8) {
            fprintf(stderr, "count mismatch sr=%u got=%zu expect=%zu\n", sr, n, expect);
            return 1;
        }
        long long energy = 0;
        for (size_t i = 0; i < n; i++) {
            assert(out[i * 2] >= -32768 && out[i * 2] <= 32767);
            energy += (long long)out[i * 2] * out[i * 2];
        }
        double rms = sqrt((double)energy / (double)(n ? n : 1));
        if (rms < 3000.0) { fprintf(stderr, "rms too low sr=%u rms=%.1f\n", sr, rms); return 2; }
        printf("sr=%u frames=%zu out=%zu rms=%.1f\n", sr, frames, n, rms);
    }

    /* Constant signal must not glitch across arbitrary chunk boundaries. */
    for (size_t i = 0; i < 5000 * 2; i++) in[i] = (i & 1) ? -5000 : 5000;
    stereo_resampler_t r; stereo_resampler_init(&r, 48000);
    size_t n = run_chunks(&r, in, 5000, 137, out, 200000);
    for (size_t i = 0; i < n * 2; i++) assert(out[i] == ((i & 1) ? -5000 : 5000));

    /* Insufficient output capacity must reject the call without changing state. */
    stereo_resampler_t small; stereo_resampler_init(&small, 8000);
    int16_t o[8]; assert(stereo_resampler_process(&small, in, 100, o, 8) == 0);
    stereo_resampler_t fresh; stereo_resampler_init(&fresh, 8000);
    assert(small.phase_q32 == fresh.phase_q32 && small.has_prev == fresh.has_prev);

    free(in); free(out);
    puts("test_resampler PASS");
    return 0;
}
