#pragma once

#include <stdint.h>
#include "hellforge_mod.h"

/* Optional ModOptionsMenu adapter ABI, mirrored in field_sample_drops_options.lua.
 * Read and change may be called independently of the game thread. */
typedef struct {
    const char *id, *label;
    uint32_t slider;
    double current, min, max, step;
} FsdMenuOption;

typedef struct {
    uint32_t size, version, count;
    const char *name, *mod_id;
    int (*read)(uint32_t index, FsdMenuOption *out);
    int (*change)(uint32_t index, double value);
} FsdMenuApi;

HF_ASSERT_SIZE(FsdMenuOption, 56);
HF_ASSERT_OFFSET(FsdMenuOption, current, 24);
HF_ASSERT_SIZE(FsdMenuApi, 48);
HF_ASSERT_OFFSET(FsdMenuApi, read, 32);

HF_MOD_EXPORT const FsdMenuApi *field_sample_drops_menu_v1(void);
