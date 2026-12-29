#include "pcm_ring.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static SemaphoreHandle_t ring_lock(pcm_ring_t *r) { return (SemaphoreHandle_t)r->lock; }

esp_err_t pcm_ring_init(pcm_ring_t *ring, uint8_t *storage, size_t capacity)
{
    if (ring == NULL || storage == NULL || capacity == 0) return ESP_ERR_INVALID_ARG;
    memset(ring, 0, sizeof(*ring));
    ring->lock = xSemaphoreCreateMutex();
    if (ring->lock == NULL) return ESP_ERR_NO_MEM;
    ring->storage = storage;
    ring->capacity = capacity;
    return ESP_OK;
}

void pcm_ring_deinit(pcm_ring_t *ring)
{
    if (ring != NULL && ring->lock != NULL) {
        vSemaphoreDelete(ring_lock(ring));
        ring->lock = NULL;
    }
}

size_t pcm_ring_write(pcm_ring_t *ring, const void *data, size_t len)
{
    if (ring == NULL || ring->lock == NULL || data == NULL || len == 0 || ring->used >= ring->capacity) {
        return 0;
    }
    if (xSemaphoreTake(ring_lock(ring), portMAX_DELAY) != pdTRUE) return 0;
    size_t avail = ring->capacity - ring->used;
    if (len > avail) len = avail;
    const uint8_t *src = (const uint8_t *)data;
    size_t first = ring->capacity - ring->tail;
    if (first > len) first = len;
    memcpy(ring->storage + ring->tail, src, first);
    if (len > first) memcpy(ring->storage, src + first, len - first);
    ring->tail = (ring->tail + len) % ring->capacity;
    ring->used += len;
    xSemaphoreGive(ring_lock(ring));
    return len;
}

size_t pcm_ring_read(pcm_ring_t *ring, void *data, size_t max_len, uint32_t timeout_ms)
{
    if (ring == NULL || ring->lock == NULL || data == NULL || max_len == 0) return 0;
    TickType_t ticks = (timeout_ms == 0) ? 0 : pdMS_TO_TICKS(timeout_ms);
    if (timeout_ms != 0 && ticks == 0) ticks = 1;
    if (xSemaphoreTake(ring_lock(ring), ticks) != pdTRUE) return 0;
    size_t n = ring->used < max_len ? ring->used : max_len;
    uint8_t *dst = (uint8_t *)data;
    size_t first = ring->capacity - ring->head;
    if (first > n) first = n;
    memcpy(dst, ring->storage + ring->head, first);
    if (n > first) memcpy(dst + first, ring->storage, n - first);
    ring->head = (ring->head + n) % ring->capacity;
    ring->used -= n;
    xSemaphoreGive(ring_lock(ring));
    return n;
}

size_t pcm_ring_used(pcm_ring_t *ring)
{
    if (ring == NULL || ring->lock == NULL) return 0;
    if (xSemaphoreTake(ring_lock(ring), pdMS_TO_TICKS(20)) != pdTRUE) return 0;
    size_t used = ring->used;
    xSemaphoreGive(ring_lock(ring));
    return used;
}

size_t pcm_ring_free(pcm_ring_t *ring)
{
    if (ring == NULL || ring->lock == NULL) return 0;
    if (xSemaphoreTake(ring_lock(ring), pdMS_TO_TICKS(20)) != pdTRUE) return 0;
    size_t free_bytes = ring->capacity - ring->used;
    xSemaphoreGive(ring_lock(ring));
    return free_bytes;
}

void pcm_ring_reset(pcm_ring_t *ring)
{
    if (ring == NULL || ring->lock == NULL) return;
    if (xSemaphoreTake(ring_lock(ring), pdMS_TO_TICKS(100)) == pdTRUE) {
        ring->head = 0;
        ring->tail = 0;
        ring->used = 0;
        xSemaphoreGive(ring_lock(ring));
    }
}
