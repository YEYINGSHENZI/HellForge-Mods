#pragma once

#include <inttypes.h>
#include <stdio.h>
#include "settings.h"

static inline void draw_sample_progress(const HfDraw *draw, const uint64_t counts[FSD_TIERS],
                                        const uint64_t thresholds[FSD_TIERS])
{
    if (!draw->rect || !draw->text || !(draw->width > 0) || !(draw->height > 0)) return;
    float scale_x = draw->width / 1920.0f;
    float scale_y = draw->height / 1080.0f;
    float scale = scale_x < scale_y ? scale_x : scale_y;
    float left = draw->width * 0.02f;
    /* Stingray places the rectangle from its lower-left corner, with Y up. */
    float bottom = 240.0f * scale;
    float font_size = 13.0f * scale;
    draw->rect(left, bottom - 24.0f * scale, left + 210.0f * scale, bottom,
               HF_RGBA(10, 15, 20, 140), 0, 0.0f);

    char line[160];
    snprintf(line, sizeof line,
             "SAMPLE: %" PRIu64 "/%" PRIu64 " | %" PRIu64 "/%" PRIu64 " | %" PRIu64 "/%" PRIu64,
             counts[FSD_COMMON], thresholds[FSD_COMMON], counts[FSD_RARE], thresholds[FSD_RARE],
             counts[FSD_SUPER], thresholds[FSD_SUPER]);
    /* SDK_GAP: HfDraw cannot select Stingray's debug material/font. Move
     * from the original baseline to HfDraw's cap-centered anchor. */
    draw->text(left + 6.0f * scale, bottom - 4.0f * scale - font_size * 0.5f, line, font_size,
               HF_FACE_BODY, HF_ALIGN_LEFT, HF_RGBA(230, 230, 230, 230));
}
