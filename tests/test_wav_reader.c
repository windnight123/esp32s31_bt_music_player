#include "wav_reader.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void w16(FILE *f, uint16_t v) { fputc(v & 255, f); fputc(v >> 8, f); }
static void w32(FILE *f, uint32_t v) { for (int i = 0; i < 4; i++) fputc((v >> (8 * i)) & 255, f); }

static FILE *make_wav(uint16_t tag, uint16_t ch, uint32_t sr, uint16_t bits, size_t frames,
                      const uint8_t *samples, size_t data_bytes, int extensible, int with_junk)
{
    (void)frames;
    FILE *f = tmpfile(); assert(f);
    fwrite("RIFF", 1, 4, f); w32(f, 0); fwrite("WAVE", 1, 4, f);
    if (with_junk) { fwrite("JUNK", 1, 4, f); w32(f, 5); fwrite("abcdeX", 1, 6, f); }
    uint16_t align = (uint16_t)(ch * bits / 8);
    size_t fmt_size = extensible ? 40 : 16;
    fwrite("fmt ", 1, 4, f); w32(f, (uint32_t)fmt_size);
    uint16_t actual_tag = extensible ? 0xFFFE : tag;
    w16(f, actual_tag); w16(f, ch); w32(f, sr); w32(f, sr * align); w16(f, align); w16(f, bits);
    if (extensible) { w16(f, 22); w16(f, bits); w32(f, 3); w16(f, tag); for (int i = 0; i < 14; i++) fputc(0, f); }
    fwrite("data", 1, 4, f); w32(f, (uint32_t)data_bytes);
    if (samples && data_bytes) fwrite(samples, 1, data_bytes, f);
    if (data_bytes & 1) fputc(0, f);
    fflush(f); rewind(f);
    return f;
}

static void test_pcm16_stereo(void)
{
    uint8_t d[8] = {0x00,0x00, 0xFF,0x7F, 0x00,0x80, 0x00,0x40};
    FILE *f = make_wav(1, 2, 44100, 16, 2, d, sizeof(d), 0, 1);
    wav_reader_t w; assert(wav_reader_open(&w, f) == WAV_OK);
    assert(w.channels == 2 && w.sample_rate == 44100 && w.bits_per_sample == 16);
    int16_t out[8]; uint8_t scratch[64]; size_t frames = 0;
    assert(wav_reader_read_s16(&w, out, 2, &frames, scratch, sizeof(scratch)) == WAV_OK);
    assert(frames == 2 && out[0] == 0 && out[1] == 32767 && out[2] == -32768 && out[3] == 16384);
    assert(wav_reader_read_s16(&w, out, 2, &frames, scratch, sizeof(scratch)) == WAV_EOF);
    assert(wav_reader_seek_frame(&w, 1) == WAV_OK);
    assert(wav_reader_read_s16(&w, out, 2, &frames, scratch, sizeof(scratch)) == WAV_OK);
    assert(frames == 1 && out[0] == -32768 && out[1] == 16384);
    assert(wav_reader_seek_frame(&w, 2) == WAV_OK);
    assert(wav_reader_read_s16(&w, out, 2, &frames, scratch, sizeof(scratch)) == WAV_EOF);
    assert(wav_reader_seek_frame(&w, 0) == WAV_OK);
    assert(wav_reader_read_s16(&w, out, 1, &frames, scratch, sizeof(scratch)) == WAV_OK && frames == 1 && out[0] == 0);
    assert(wav_reader_seek_frame(&w, 999) == WAV_OK);
    assert(wav_reader_read_s16(&w, out, 2, &frames, scratch, sizeof(scratch)) == WAV_EOF);
    fclose(f);
}

static void test_pcm8_mono_and_chunks(void)
{
    uint8_t d[5] = {0, 128, 255, 64, 192};
    FILE *f = make_wav(1, 1, 8000, 8, 5, d, 5, 0, 1);
    wav_reader_t w; assert(wav_reader_open(&w, f) == WAV_OK);
    int16_t out[8]; uint8_t scratch[16]; size_t frames = 0;
    assert(wav_reader_read_s16(&w, out, 2, &frames, scratch, sizeof(scratch)) == WAV_OK && frames == 2);
    assert(out[0] == -32768 && out[1] == 0);
    assert(wav_reader_read_s16(&w, out + 2, 4, &frames, scratch, sizeof(scratch)) == WAV_OK && frames == 3);
    assert(out[2] == 32512 && out[3] == -16384 && out[4] == 16384);
    fclose(f);
}

static void test_pcm24(void)
{
    uint8_t d[6] = {0x00,0x00,0x80, 0xFF,0xFF,0x7F}; /* -8388608, 8388607 */
    FILE *f = make_wav(1, 1, 48000, 24, 2, d, sizeof(d), 0, 0);
    wav_reader_t w; assert(wav_reader_open(&w, f) == WAV_OK);
    int16_t out[2]; uint8_t scratch[32]; size_t frames = 0;
    assert(wav_reader_read_s16(&w, out, 2, &frames, scratch, sizeof(scratch)) == WAV_OK && frames == 2);
    assert(out[0] == -32768 && out[1] == 32767);
    fclose(f);
}

static void test_float_and_extensible(void)
{
    float vals[2] = {0.5f, -0.5f}; uint8_t data[8]; memcpy(data, vals, sizeof(data));
    FILE *f = make_wav(3, 2, 16000, 32, 1, data, sizeof(data), 0, 0);
    wav_reader_t w; assert(wav_reader_open(&w, f) == WAV_OK);
    int16_t out[2]; uint8_t scratch[32]; size_t frames = 0;
    assert(wav_reader_read_s16(&w, out, 2, &frames, scratch, sizeof(scratch)) == WAV_OK && frames == 1);
    assert(out[0] >= 16383 && out[0] <= 16384 && out[1] <= -16383 && out[1] >= -16384);
    fclose(f);
    uint8_t pcm[4] = {0x34,0x12,0x78,0x56};
    f = make_wav(1, 2, 44100, 16, 1, pcm, sizeof(pcm), 1, 0);
    assert(wav_reader_open(&w, f) == WAV_OK);
    assert(wav_reader_read_s16(&w, out, 2, &frames, scratch, sizeof(scratch)) == WAV_OK && frames == 1);
    assert(out[0] == 0x1234 && out[1] == 0x5678);
    fclose(f);
}

static void test_rejects(void)
{
    uint8_t d[24] = {0}; uint8_t scratch[64]; int16_t out[8]; size_t frames; wav_reader_t w;
    FILE *f = make_wav(1, 3, 44100, 16, 1, d, 6, 0, 0); assert(wav_reader_open(&w, f) == WAV_ERR_UNSUPPORTED); fclose(f);
    f = make_wav(6, 1, 44100, 16, 1, d, 2, 0, 0); assert(wav_reader_open(&w, f) == WAV_ERR_UNSUPPORTED); fclose(f);
    f = make_wav(3, 1, 44100, 24, 1, d, 3, 0, 0); assert(wav_reader_open(&w, f) == WAV_ERR_UNSUPPORTED); fclose(f);
    f = make_wav(1, 2, 44100, 24, 1, d, 6, 0, 0); assert(wav_reader_open(&w, f) == WAV_OK);
    assert(wav_reader_read_s16(&w, out, 2, &frames, scratch, 3) == WAV_ERR_FORMAT); fclose(f);
    f = tmpfile(); fwrite("RIFF", 1, 4, f); fclose(f); f = tmpfile(); fwrite("not a wav", 1, 9, f); rewind(f);
    assert(wav_reader_open(&w, f) == WAV_ERR_FORMAT); fclose(f);
}

int main(void)
{
    test_pcm16_stereo(); test_pcm8_mono_and_chunks(); test_pcm24(); test_float_and_extensible(); test_rejects();
    puts("test_wav_reader PASS");
    return 0;
}
