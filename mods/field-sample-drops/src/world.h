#pragma once

#include "settings.h"

typedef enum {
    DROP_WAITING,        /* No engine submission. Safe to retry. */
    DROP_CONFIRMED,
    DROP_UNCONFIRMED     /* Submitted. Never retry this pickup. */
} DropResult;

/* Game-thread only. All positions are in metres, Z up. */
bool world_bind(HfMod *mod);
bool world_is_host(HfMod *mod);
unsigned world_player_count(HfMod *mod);
unsigned world_difficulty(HfMod *mod);
bool world_qualify(HfMod *mod, const HfKillEvent *kill, unsigned radius_m,
                   float position[3], unsigned *players);
DropResult world_spawn(HfMod *mod, unsigned tier, const float position[3]);
void world_prepare(HfMod *mod, unsigned tier);
void world_note_spawn(HfMod *mod, const HfSpawnEvent *event);
bool world_observed(unsigned tier);
void world_reset(void);
