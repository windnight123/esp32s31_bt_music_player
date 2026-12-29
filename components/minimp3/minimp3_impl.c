/* Single translation unit that instantiates the vendored minimp3 decoder and EX API. */
#include <stdlib.h>
#include "esp_heap_caps.h"

/* minimp3_ex needs a 128 KiB IO window plus a frame index. Keep both in PSRAM so
 * MP3 duration/seek support does not consume the small internal heap. */
#define MINIMP3_IO_SIZE (32 * 1024)
#define MINIMP3_MALLOC(sz) heap_caps_malloc((sz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define MINIMP3_REALLOC(p, newsz) heap_caps_realloc((p), (newsz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define MINIMP3_FREE(p) heap_caps_free(p)

#include "minimp3.h"
#include "minimp3_ex.h"
