#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { WAV_OK = 0, WAV_EOF = 1, WAV_ERR_IO = -1, WAV_ERR_FORMAT = -2, WAV_ERR_UNSUPPORTED = -3 };

typedef struct {
    FILE *file;
    uint16_t format_tag;      /* 1 = PCM, 3 = IEEE float */
    uint16_t channels;
    uint32_t sample_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t data_remaining;
} wav_reader_t;

/** Parse a RIFF/WAVE header. Only uncompressed PCM and 32-bit float are accepted. */
int wav_reader_open(wav_reader_t *w, FILE *file);

/** Seek to a PCM frame (0-based). Updates data_remaining for subsequent reads. */
int wav_reader_seek_frame(wav_reader_t *w, uint32_t frame_index);

/**
 * Read up to max_frames interleaved frames, converting to signed 16-bit PCM.
 * The caller supplies a scratch buffer of at least frames*block_align bytes.
 * Returns WAV_OK, WAV_EOF, WAV_ERR_IO or WAV_ERR_FORMAT.
 */
int wav_reader_read_s16(wav_reader_t *w, int16_t *pcm, size_t max_frames,
                        size_t *frames_out, uint8_t *scratch, size_t scratch_bytes);

#ifdef __cplusplus
}
#endif
