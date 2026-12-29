#pragma once
#include <stdbool.h>
#include "esp_err.h"
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Serializes USB Serial/JTAG initialization; start() creates the reader task. */
esp_err_t protocol_init(void);
void protocol_start(void);
bool protocol_is_ready(void);
/* Takes ownership of data (may be NULL) and emits {"event":event,"data":data}. */
void protocol_emit_event(const char *event, cJSON *data);

#ifdef __cplusplus
}
#endif
