#pragma once

#include "world.h"

uint64_t effective_threshold(uint32_t base, unsigned players, const Settings *settings);

/* All callbacks and the private SharedKillState have game-thread ownership. */
void drops_reset(void);
void drops_boundary(HfMod *mod, const HfStateEvent *event, void *user);
void drops_kill(HfMod *mod, const HfKillEvent *event, void *user);
void drops_tick(HfMod *mod, float dt, void *user);
