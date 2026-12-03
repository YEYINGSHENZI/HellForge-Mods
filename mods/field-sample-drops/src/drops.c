#include "drops.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* A burst can earn several pickups at one corpse after a threshold change.
 * Keep the position and scatter seed until all of those pickups are serviced. */
typedef struct PendingDrop {
    struct PendingDrop *next;
    uint64_t remaining;
    uint32_t seed;
    float death[3];
} PendingDrop;

typedef struct {
    uint64_t count;
    PendingDrop *first;
    PendingDrop *last;
} TierProgress;

typedef struct {
    bool active;
    unsigned difficulty;
    uint32_t *victims;
    size_t slots, used;
    TierProgress tier[FSD_TIERS];
    float wait;
    bool hud_visible;
    uint64_t hud_counts[FSD_TIERS], hud_thresholds[FSD_TIERS];
} SharedKillState;

static SharedKillState mission;
static uint64_t mission_epoch;
static const unsigned minimum_level[FSD_TIERS] = {1, 4, 6};
/* TODO: SDK_GAP no native mission sample-quota feed for the old Treasure Map
 * overrides. Use the archive's difficulty fallback for each unknown tier. */
static bool tier_available(unsigned tier)
{
    return mission.difficulty >= minimum_level[tier] || world_observed(tier);
}

uint64_t effective_threshold(uint32_t base, unsigned players, const Settings *settings)
{
    if (!base) base = 1;
    if (!settings->scale_by_player_count || players <= 1) return base;
    return (uint64_t)ceil((double)base * (1.0 + (players - 1) * (double)settings->player_scale_factor));
}

static void discard_pending(TierProgress *tier)
{
    while (tier->first) {
        PendingDrop *next = tier->first->next;
        free(tier->first);
        tier->first = next;
    }
    tier->last = NULL;
    tier->count = 0;
}

void drops_reset(void)
{
    ++mission_epoch;
    world_reset();
    if (!mission.active) return;
    for (unsigned i = 0; i < FSD_TIERS; ++i) discard_pending(&mission.tier[i]);
    free(mission.victims);
    if (mission.hud_visible) settings_progress(false, NULL, NULL);
    mission = (SharedKillState){0};
}

void drops_boundary(HfMod *mod, const HfStateEvent *event, void *user)
{
    (void)mod;
    (void)user;
    if (event->info.kind == HF_ON_MISSION_START || event->info.kind == HF_ON_MISSION_END ||
        event->to == HF_STATE_SHIP || event->to == HF_STATE_PREPARE_SHIP)
        drops_reset();
}

static bool host_mission(HfMod *mod)
{
    if (!world_is_host(mod)) {
        if (mission.active) drops_reset();
        return false;
    }
    mission.active = true;
    return true;
}

static size_t victim_slot(uint32_t *table, size_t slots, uint32_t victim)
{
    size_t slot = (victim * UINT32_C(2654435761)) & (slots - 1);
    while (table[slot] && table[slot] != victim) slot = (slot + 1) & (slots - 1);
    return slot;
}

/* Full instance IDs include the generation. Keep them through reinforcement. */
static bool first_death(uint32_t victim)
{
    if (!victim || victim == UINT32_MAX) return false;
    if (mission.used >= mission.slots / 2) {
        if (mission.slots > SIZE_MAX / 2 / sizeof *mission.victims) return false;
        size_t capacity = mission.slots ? mission.slots * 2 : 128;
        uint32_t *table = calloc(capacity, sizeof *table);
        if (!table) return false;
        for (size_t i = 0; i < mission.slots; ++i) {
            uint32_t id = mission.victims[i];
            if (id) table[victim_slot(table, capacity, id)] = id;
        }
        free(mission.victims);
        mission.victims = table;
        mission.slots = capacity;
    }
    size_t slot = victim_slot(mission.victims, mission.slots, victim);
    if (mission.victims[slot]) return false;
    mission.victims[slot] = victim;
    ++mission.used;
    return true;
}

static void resolve_difficulty(HfMod *mod)
{
    if (mission.difficulty || !world_is_host(mod)) return;
    unsigned level = world_difficulty(mod);
    if (level < 1 || level > 11) return;
    mission.difficulty = level;
    /* Early kills used their original settings/position. Discard only the
     * provisional tiers this mission cannot deliver. */
    for (unsigned i = 0; i < FSD_TIERS; ++i)
        if (!tier_available(i)) discard_pending(&mission.tier[i]);
}

static void credit_kill(TierProgress *tier, uint64_t threshold, uint32_t seed, const float death[3])
{
    if (tier->count != UINT64_MAX) ++tier->count;
    if (tier->count < threshold) return;
    PendingDrop *batch = malloc(sizeof *batch);
    if (!batch) return; /* Keep all credit for the next qualifying death. */
    batch->remaining = tier->count / threshold;
    tier->count -= batch->remaining * threshold;
    batch->seed = seed ? seed : UINT32_C(0x926bd473);
    memcpy(batch->death, death, sizeof batch->death);
    batch->next = NULL;
    if (tier->last) tier->last->next = batch;
    else tier->first = batch;
    tier->last = batch;
}

void drops_kill(HfMod *mod, const HfKillEvent *event, void *user)
{
    (void)user;
    if (!host_mission(mod)) return;
    Settings settings = settings_current();
    if (!settings.enabled || !event->creditor) return;

    float death[3];
    unsigned players = 0;
    if (!world_qualify(mod, event, settings.distance_m, death, &players) || !players) return;
    resolve_difficulty(mod);
    if (!world_is_host(mod) || !first_death(event->victim)) return;
    for (unsigned i = 0; i < FSD_TIERS; ++i) {
        if (!settings.tier_enabled[i] || (mission.difficulty && !tier_available(i))) continue;
        if (!world_is_host(mod)) return;
        uint64_t threshold = effective_threshold(settings.base_threshold[i], players, &settings);
        uint32_t seed = event->victim * UINT32_C(0x85ebca6b) ^
                        (uint32_t)event->info.update ^ ((i + 1) * UINT32_C(0x9e3779b9));
        credit_kill(&mission.tier[i], threshold, seed, death);
    }
}

static uint32_t random_word(uint32_t *seed)
{
    uint32_t x = *seed;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *seed = x;
}

static void scatter(const float death[3], uint32_t *seed, float result[3])
{
    double angle = random_word(seed) * (6.283185307179586 / 4294967296.0);
    double radius = 0.5 + random_word(seed) * (0.7 / 4294967296.0);
    result[0] = death[0] + (float)(radius * cos(angle));
    result[1] = death[1] + (float)(radius * sin(angle));
    /* TODO: SDK_GAP no live ground raycast. World Z is up. */
    result[2] = death[2] + 0.35f;
}

static void service_tier(HfMod *mod, unsigned i)
{
    TierProgress *tier = &mission.tier[i];
    if (!mission.active || !world_is_host(mod)) return;
    world_prepare(mod, i);
    /* Bound game-thread work and give loading tiers independent retries. */
    for (unsigned budget = 0; budget < 4 && tier->first; ++budget) {
        PendingDrop *batch = tier->first;
        float position[3];
        uint32_t seed = batch->seed;
        scatter(batch->death, &seed, position);
        if (!world_is_host(mod)) return;
        /* An engine call can synchronously dispatch other game listeners. */
        uint64_t epoch = mission_epoch;
        DropResult submitted = world_spawn(mod, i, position);
        if (epoch != mission_epoch) return;
        if (submitted == DROP_WAITING) break;
        batch->seed = seed;
        if (--batch->remaining) continue;
        tier->first = batch->next;
        if (!tier->first) tier->last = NULL;
        free(batch);
    }
}

static void update_hud(const Settings *settings, unsigned players)
{
    bool visible = settings->enabled && settings->show_ui;
    uint64_t counts[FSD_TIERS] = {0}, thresholds[FSD_TIERS] = {0};
    if (visible) {
        /* The original HUD always displays all three counters. Eligibility
         * affects accrual and delivery only. */
        for (unsigned i = 0; i < FSD_TIERS; ++i) {
            counts[i] = mission.tier[i].count;
            thresholds[i] = effective_threshold(settings->base_threshold[i], players, settings);
        }
    }
    if (visible != mission.hud_visible ||
        (visible && (memcmp(counts, mission.hud_counts, sizeof counts) ||
                     memcmp(thresholds, mission.hud_thresholds, sizeof thresholds)))) {
        settings_progress(visible, counts, thresholds);
        mission.hud_visible = visible;
        memcpy(mission.hud_counts, counts, sizeof counts);
        memcpy(mission.hud_thresholds, thresholds, sizeof thresholds);
    }
}

void drops_tick(HfMod *mod, float dt, void *user)
{
    (void)user;
    if (!host_mission(mod)) return;
    mission.wait -= dt;
    if (mission.wait > 0.0f) return;
    mission.wait = 0.25f;
    Settings settings = settings_current();
    resolve_difficulty(mod);
    unsigned players = world_player_count(mod);
    if (settings.enabled && players) {
        for (unsigned i = 0; i < FSD_TIERS; ++i)
            if (settings.tier_enabled[i] && tier_available(i)) service_tier(mod, i);
    }
    if (!mission.active) return;
    if (!world_is_host(mod)) drops_reset();
    else update_hud(&settings, players);
}
