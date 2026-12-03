#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "hellforge_mod.h"

enum { FSD_COMMON, FSD_RARE, FSD_SUPER, FSD_TIERS };

typedef struct {
    bool enabled;
    unsigned distance_m;
    bool tier_enabled[FSD_TIERS];
    uint32_t base_threshold[FSD_TIERS];
    bool scale_by_player_count;
    float player_scale_factor;
    bool show_ui;
} Settings;

/* Initialize settings and the HUD. Publish game-thread snapshots to the render thread. */
bool settings_init(HfMod *mod);
Settings settings_current(void);
void settings_progress(bool visible, const uint64_t counts[FSD_TIERS],
                       const uint64_t thresholds[FSD_TIERS]);
