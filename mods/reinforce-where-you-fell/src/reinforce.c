#include "mod_runtime.h"
#include <math.h>

enum { PLAYER_ID = 0x08, PLAYER_FLAGS = 0x14, QUEUE_XY = 0x10c, QUEUE_TIMER = 0x12c };

typedef struct Snapshot {
    uintptr_t manager, player;
    uint32_t count, id, state, network;
    float countdown, xy[2];
} Snapshot;

typedef struct Reinforcement {
    uintptr_t manager;
    uint32_t player_id;
    float death_xy[2];
    bool enabled, has_position, dead, reported, fault;
} Reinforcement;

static Reinforcement tracking;
static HfFn_UnitFromHandle unit_from_handle;
static HfFn_UnitNodeWorldPosition world_position;
static volatile LONG enabled_setting = 1;

HF_MOD_EXPORT int hellforge_menu_get_v1(unsigned index)
{
    return index == 0 ? InterlockedCompareExchange(&enabled_setting, 0, 0) != 0 : -1;
}

HF_MOD_EXPORT int hellforge_menu_set_v1(unsigned index, int value)
{
    if (index != 0 || (value != 0 && value != 1))
        return 0;
    InterlockedExchange(&enabled_setting, value);
    return 1;
}

static bool finite_xy(const float xy[2])
{
    return fabsf(xy[0]) < 100000.0f && fabsf(xy[1]) < 100000.0f;
}

static bool snapshot(HfMod *mod, Snapshot *out)
{
    // The original v14 queue field was identified for slot zero only.
    *out = (Snapshot){.manager = (uintptr_t)hf_global_PlayerManager(mod)};
    uintptr_t manager = out->manager;
    uintptr_t user = (uintptr_t)hf_global_LocalUser(mod);
    uint64_t local_peer = 0, queue_peer;
    uint8_t flags;
    if (!read_data(mod, manager + 0x84, &out->count, sizeof out->count) ||
        out->count < 1 || out->count > 4)
        return false;
    read_data(mod, user + offsetof(HfLocalUser, peer), &local_peer, sizeof local_peer);
    if (out->count > 1 && !local_peer)
        return false;
    if (local_peer && (!read_data(mod, manager + 0x2c8, &queue_peer, sizeof queue_peer) ||
                       queue_peer != local_peer))
        return false;
    return read_data(mod, manager + 0xe8, &out->player, sizeof out->player) &&
        read_data(mod, out->player + PLAYER_ID, &out->id, sizeof out->id) &&
        valid_id(out->id) &&
        read_data(mod, out->player + PLAYER_FLAGS, &flags, sizeof flags) && (flags & 1u) &&
        read_data(mod, manager + 0x2e0, &out->state, sizeof out->state) && out->state <= 3 &&
        read_data(mod, manager + 0x3a8, &out->network, sizeof out->network) &&
        read_data(mod, manager + QUEUE_TIMER, &out->countdown, sizeof out->countdown) &&
        fabsf(out->countdown) < 1000.0f;
}

static void reset_position(void)
{
    tracking.has_position = false;
    tracking.dead = false;
    tracking.reported = false;
}

static bool queue_open(HfMod *mod, Snapshot *s)
{
    return s->state == 2 && s->countdown > 0.1f && s->countdown <= 5.1f &&
        read_data(mod, s->manager + QUEUE_XY, s->xy, sizeof s->xy) && finite_xy(s->xy);
}

static bool near_xy(const float a[2], const float b[2])
{
    return fabsf(a[0] - b[0]) < 0.05f && fabsf(a[1] - b[1]) < 0.05f;
}

static void correct_queue(HfMod *mod, Snapshot *s)
{
    if (!queue_open(mod, s) || near_xy(s->xy, tracking.death_xy))
        return;
    Snapshot fresh;
    if (!snapshot(mod, &fresh) || !queue_open(mod, &fresh) || fresh.manager != s->manager ||
        fresh.player != s->player || fresh.id != s->id || fresh.count != s->count ||
        fresh.network != s->network || !near_xy(s->xy, fresh.xy))
        return;

    uintptr_t target = fresh.manager + QUEUE_XY;
    MEMORY_BASIC_INFORMATION region;
    if (VirtualQuery((const void *)target, &region, sizeof region) != sizeof region ||
        region.State != MEM_COMMIT || region.Type != MEM_PRIVATE || region.Protect != PAGE_READWRITE ||
        region.RegionSize < sizeof fresh.xy ||
        target - (uintptr_t)region.BaseAddress > region.RegionSize - sizeof fresh.xy)
        return;

    const HfApi *hf = HF_API(mod);
    float readback[2];
    if (hf->write(target, tracking.death_xy, sizeof tracking.death_xy) != 0 ||
        !read_data(mod, target, readback, sizeof readback) || !near_xy(readback, tracking.death_xy)) {
        tracking.fault = true;
        hf->log(mod, "The queue XY write or readback failed. Further changes disabled for this session.");
    } else if (!tracking.reported) {
        tracking.reported = true;
        hf->log(mod, "Queued reinforcement XY updated to (%.2f, %.2f).",
                (double)readback[0], (double)readback[1]);
    }
}

static void tick(HfMod *mod, float dt, void *user)
{
    if (!tracking.enabled || tracking.fault)
        return;
    const HfApi *hf = HF_API(mod);
    if (!hellforge_menu_get_v1(0) || hf->game_state(mod) != HF_STATE_MISSION) {
        reset_position();
        tracking.manager = 0;
        return;
    }
    Snapshot s;
    if (!snapshot(mod, &s))
        return;
    if (tracking.manager != s.manager || tracking.player_id != s.id || s.state == 0) {
        reset_position();
        tracking.manager = s.manager;
        tracking.player_id = s.id;
    }
    if (s.state == 3) {
        Entity avatar;
        float position[3];
        if (tracking.dead)
            reset_position();
        if (valid_id(s.network) && read_entity(mod, hf->entity_of_network(mod, s.network), &avatar) &&
            (avatar.flags & 1u) && valid_id(avatar.unit) && unit_from_handle(avatar.unit) &&
            read_data(mod, (uintptr_t)world_position(avatar.unit, 0), position, sizeof position) &&
            finite_xy(position) && fabsf(position[2]) < 100000.0f) {
            tracking.dead = false;
            tracking.reported = false;
            tracking.has_position = true;
            memcpy(tracking.death_xy, position, sizeof tracking.death_xy);
        }
    } else if (tracking.has_position && (s.state == 1 || s.state == 2)) {
        tracking.dead = true;
        if (s.state == 2)
            correct_queue(mod, &s);
    }
}

static void game_loaded(HfMod *mod, HfEvent event, void *user)
{
    const HfApi *hf = HF_API(mod);
    if (!supported_game_build(mod))
        return;
    unit_from_handle = hf_fn_UnitFromHandle(mod);
    world_position = hf_fn_UnitNodeWorldPosition(mod);
    tracking.enabled = unit_from_handle && world_position;
    if (!tracking.enabled || !hf->on_game_thread(mod, tick, NULL))
        hf->log(mod, "Reinforcement callback unavailable.");
}

HF_MOD_EXPORT int hellforge_mod_init(const HfApi *hf, HfMod *mod)
{
    if (hf->version < 20)
        return 1;
    return hf->on(mod, HF_EVENT_GAME_LOADED, game_loaded, NULL);
}
