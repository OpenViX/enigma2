#ifndef __EXT3_HOST_WIRE_H__
#define __EXT3_HOST_WIRE_H__

/* the graphic subtitles on fd 4 of enigma2_ext3host, to enigma2 (both sides are built together, native byte order) */

#include <stdint.h>

#define EXT3_GFX_MAGIC 0x33545845u

typedef struct
{
    uint32_t magic;
    uint32_t track;
    int64_t start_ms;
    int64_t end_ms;
    uint32_t count;
    int32_t window_w;
    int32_t window_h;
    uint32_t reserved;
} ext3_gfx_header;

typedef struct
{
    int32_t x, y, w, h;
} ext3_gfx_rect;

#endif
