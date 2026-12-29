#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Single-producer/single-consumer byte ring guarded by a short-lived mutex. */
typedef struct {
    uint8_t *storage;
    size_t capacity;
    size_t head;
    size_t tail;
    size_t used;
    void *lock;
} pcm_ring_t;

esp_err_t pcm_ring_init(pcm_ring_t *ring, uint8_t *storage, size_t capacity);
void pcm_ring_deinit(pcm_ring_t *ring);
size_t pcm_ring_write(pcm_ring_t *ring, const void *data, size_t len);
size_t pcm_ring_read(pcm_ring_t *ring, void *data, size_t max_len, uint32_t timeout_ms);
size_t pcm_ring_used(pcm_ring_t *ring);
size_t pcm_ring_free(pcm_ring_t *ring);
void pcm_ring_reset(pcm_ring_t *ring);

#ifdef __cplusplus
}
#endif
