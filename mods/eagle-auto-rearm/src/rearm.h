#ifndef EAGLE_AUTO_REARM_H
#define EAGLE_AUTO_REARM_H

#include <stdbool.h>
#include <stdint.h>

#define REARM_MAX_SLOTS 32u
#define REARM_MAX_USES 32u

enum {
    REARM_HUD_HIDDEN = -3,
    REARM_HUD_NO_EAGLES = -2,
    REARM_HUD_IDLE = -1
};

typedef struct {
    int enabled;
    int rearm_seconds;
    int ratio_percent;
    int dive_seconds;
    int hud_text;
} RearmConfig;

typedef struct {
    uint32_t index;
    uint32_t type;
    uint32_t charges;
    uint32_t base_uses;
} RearmSlot;

typedef struct {
    uint32_t count;
    RearmSlot slots[REARM_MAX_SLOTS];
} RearmLoadout;

typedef struct {
    RearmLoadout previous;
    uint32_t caps[REARM_MAX_SLOTS];
    double deadline;
    int interval;
} RearmState;

extern const RearmConfig rearm_defaults;
extern const char rearm_default_text[];

void rearm_parse(RearmConfig *config, const char *text);
int rearm_interval(const RearmConfig *config);
void rearm_pause(RearmState *state);
bool rearm_sample(RearmState *state, const RearmConfig *config, const RearmLoadout *loadout,
                  double now, bool pending_vanilla_rearm);
void rearm_refilled(RearmState *state, const RearmConfig *config, const RearmLoadout *loadout,
                    double now);
int rearm_hud(const RearmState *state, const RearmConfig *config, double now);

#endif
