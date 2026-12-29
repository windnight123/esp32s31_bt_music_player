#include "wav_reader.h"
#include <stdbool.h>
#include <string.h>

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int id_eq(const uint8_t *p, const char *id) { return memcmp(p, id, 4) == 0; }

int wav_reader_open(wav_reader_t *w, FILE *file)
{
    if (w == NULL || file == NULL) return WAV_ERR_FORMAT;
    memset(w, 0, sizeof(*w));
    w->file = file;
    if (fseek(file, 0, SEEK_SET) != 0) return WAV_ERR_IO;
    uint8_t riff[12];
    if (fread(riff, 1, sizeof(riff), file) != sizeof(riff)) return WAV_ERR_FORMAT;
    if (!id_eq(riff, "RIFF") || !id_eq(riff + 8, "WAVE")) return WAV_ERR_FORMAT;

    bool have_fmt = false;
    bool found_data = false;
    while (!found_data) {
        uint8_t ch[8];
        size_t n = fread(ch, 1, sizeof(ch), file);
        if (n == 0) break;
        if (n != sizeof(ch)) return WAV_ERR_FORMAT;
        uint32_t size = rd32(ch + 4);
        if (id_eq(ch, "fmt ")) {
            if (size < 16 || size > 4096) return WAV_ERR_FORMAT;
            uint8_t fmt[40];
            memset(fmt, 0, sizeof(fmt));
            size_t take = size < sizeof(fmt) ? size : sizeof(fmt);
            if (fread(fmt, 1, take, file) != take) return WAV_ERR_FORMAT;
            if (size > take && fseek(file, (long)(size - take), SEEK_CUR) != 0) return WAV_ERR_IO;
            w->format_tag = rd16(fmt);
            w->channels = rd16(fmt + 2);
            w->sample_rate = rd32(fmt + 4);
            w->block_align = rd16(fmt + 12);
            w->bits_per_sample = rd16(fmt + 14);
            uint16_t valid_bits = w->bits_per_sample;
            if (w->format_tag == 0xFFFE) {
                if (size < 40 || take < 40 || rd16(fmt + 16) < 22) return WAV_ERR_FORMAT;
                valid_bits = rd16(fmt + 18);
                w->format_tag = rd16(fmt + 24);
            }
            if (valid_bits != w->bits_per_sample) return WAV_ERR_UNSUPPORTED;
            have_fmt = true;
        } else if (id_eq(ch, "data")) {
            if (!have_fmt) return WAV_ERR_FORMAT;
            long pos = ftell(file);
            if (pos < 0) return WAV_ERR_IO;
            w->data_offset = (uint32_t)pos;
            w->data_size = size;
            w->data_remaining = size;
            found_data = true;
            break;
        } else {
            long skip = (long)size + (long)(size & 1U);
            if (fseek(file, skip, SEEK_CUR) != 0) return WAV_ERR_IO;
            continue;
        }
        if (size & 1U) {
            if (fseek(file, 1, SEEK_CUR) != 0) return WAV_ERR_IO;
        }
    }
    if (!have_fmt || !found_data) return WAV_ERR_FORMAT;
    if (w->format_tag != 1 && w->format_tag != 3) return WAV_ERR_UNSUPPORTED;
    if (w->channels < 1 || w->channels > 2) return WAV_ERR_UNSUPPORTED;
    if (w->sample_rate < 8000 || w->sample_rate > 192000) return WAV_ERR_UNSUPPORTED;
    if (w->bits_per_sample != 8 && w->bits_per_sample != 16 &&
        w->bits_per_sample != 24 && w->bits_per_sample != 32) return WAV_ERR_UNSUPPORTED;
    if (w->format_tag == 3 && w->bits_per_sample != 32) return WAV_ERR_UNSUPPORTED;
    uint16_t bytes_per_sample = (uint16_t)(w->bits_per_sample / 8U);
    if (w->block_align != (uint16_t)(w->channels * bytes_per_sample)) return WAV_ERR_UNSUPPORTED;
    if (w->data_size > 0 && w->data_remaining == 0) return WAV_ERR_FORMAT;
    return WAV_OK;
}

int wav_reader_seek_frame(wav_reader_t *w, uint32_t frame_index)
{
    if (w == NULL || w->file == NULL || w->block_align == 0) return WAV_ERR_FORMAT;
    uint32_t total_frames = w->data_size / w->block_align;
    if (frame_index > total_frames) frame_index = total_frames;
    uint64_t off = (uint64_t)frame_index * w->block_align;
    if (off > w->data_size) return WAV_ERR_FORMAT;
    if (fseek(w->file, (long)(w->data_offset + off), SEEK_SET) != 0) return WAV_ERR_IO;
    w->data_remaining = (uint32_t)(w->data_size - off);
    return WAV_OK;
}

static int16_t sample_pcm(const uint8_t *p, uint16_t bits)
{
    if (bits == 8) return (int16_t)(((int32_t)p[0] - 128) << 8);
    if (bits == 16) return (int16_t)rd16(p);
    if (bits == 24) {
        int32_t v = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
        if (v & 0x800000) v |= ~0xFFFFFF;
        return (int16_t)(v >> 8);
    }
    int32_t v = (int32_t)rd32(p);
    return (int16_t)(v >> 16);
}

static int16_t sample_float32(const uint8_t *p)
{
    uint32_t u = rd32(p);
    float f;
    memcpy(&f, &u, sizeof(f));
    if (!(f == f)) return 0;
    if (f > 1.0f) f = 1.0f;
    if (f < -1.0f) f = -1.0f;
    int32_t v = (int32_t)(f * 32767.0f + (f >= 0.0f ? 0.5f : -0.5f));
    return (int16_t)v;
}

int wav_reader_read_s16(wav_reader_t *w, int16_t *pcm, size_t max_frames,
                        size_t *frames_out, uint8_t *scratch, size_t scratch_bytes)
{
    if (frames_out != NULL) *frames_out = 0;
    if (w == NULL || w->file == NULL || pcm == NULL || frames_out == NULL || scratch == NULL) return WAV_ERR_FORMAT;
    if (w->block_align == 0 || w->data_remaining < w->block_align) return WAV_EOF;
    size_t frames = max_frames;
    size_t by_data = w->data_remaining / w->block_align;
    if (frames > by_data) frames = by_data;
    size_t max_scratch = scratch_bytes / w->block_align;
    if (frames > max_scratch) frames = max_scratch;
    if (frames == 0) return WAV_ERR_FORMAT;
    size_t bytes = frames * w->block_align;
    size_t got = fread(scratch, 1, bytes, w->file);
    if (got == 0) {
        if (ferror(w->file)) return WAV_ERR_IO;
        return WAV_EOF;
    }
    w->data_remaining -= (uint32_t)(got <= w->data_remaining ? got : w->data_remaining);
    size_t got_frames = got / w->block_align;
    if (got_frames == 0) return WAV_EOF;
    uint16_t bps = (uint16_t)(w->bits_per_sample / 8U);
    size_t samples = got_frames * w->channels;
    for (size_t i = 0; i < samples; i++) {
        const uint8_t *p = scratch + i * bps;
        pcm[i] = (w->format_tag == 3) ? sample_float32(p) : sample_pcm(p, w->bits_per_sample);
    }
    *frames_out = got_frames;
    return WAV_OK;
}
