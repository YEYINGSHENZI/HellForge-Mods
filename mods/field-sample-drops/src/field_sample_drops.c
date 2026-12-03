#include "drops.h"

#include <stdatomic.h>
#include <string.h>

static atomic_bool armed;
/* The remaining state is private to the game thread. */
static bool scanned, conflict, bound;
static float next_scan;

static bool legacy_loaded(HfMod *mod)
{
    /* TODO: SDK_GAP native enumeration cannot read the legacy Lua variant flags. */
    const HfApi *hf = HF_API(mod);
    for (uint32_t index = 0; ; ++index) {
        HfModInfo info = {.size = sizeof info};
        if (!hf->mods(mod, index, &info)) break;
        if (!info.loaded || info.kind != HF_MOD_LUA || !info.name) continue;
        if (!strcmp(info.name, "field_sample_drops") ||
            !strcmp(info.name, "monster_sample_drop") ||
            !strcmp(info.name, "mods/custom/field_sample_drops") ||
            !strcmp(info.name, "mods/custom/monster_sample_drop")) return true;
    }
    return false;
}

static bool available(HfMod *mod, float dt)
{
    if (!world_is_host(mod)) {
        if (scanned) drops_reset();
        scanned = false;
        conflict = false;
        return false;
    }
    next_scan -= dt;
    if (!scanned || next_scan <= 0.0f) {
        const HfApi *hf = HF_API(mod);
        bool found = legacy_loaded(mod);
        if (found && (!scanned || !conflict)) {
            drops_reset();
            hf->log(mod, "stage=coexistence Paused while a Lua sample-drop mod is active.");
        }
        conflict = found;
        scanned = true;
        next_scan = 2.0f;
        if (!bound && !conflict) bound = world_bind(mod);
    }
    return bound && !conflict;
}

static void tick(HfMod *mod, float dt, void *user)
{
    if (atomic_load(&armed) && available(mod, dt)) drops_tick(mod, dt, user);
}

static void killed(HfMod *mod, const HfKillEvent *event, void *user)
{
    if (atomic_load(&armed) && available(mod, 0))
        drops_kill(mod, event, user);
}

static void spawned(HfMod *mod, const HfSpawnEvent *event, void *user)
{
    (void)user;
    if (atomic_load(&armed) && !conflict) world_note_spawn(mod, event);
}

static void boundary(HfMod *mod, const HfStateEvent *event, void *user)
{
    if (!atomic_load(&armed)) return;
    drops_boundary(mod, event, user);
    if (event->info.kind == HF_ON_MISSION_START || event->info.kind == HF_ON_MISSION_END ||
        event->to == HF_STATE_SHIP || event->to == HF_STATE_PREPARE_SHIP) {
        scanned = false;
        conflict = false;
    }
}

HF_MOD_EXPORT int hellforge_mod_init(const HfApi *hf, HfMod *mod)
{
    if (!hf || !mod || hf->version < 20 ||
        hf->size < offsetof(HfApi, entity_of_network) + sizeof hf->entity_of_network ||
        !hf->build_id || !hf->game_state || !hf->session || !hf->global || !hf->function ||
        !hf->read || !hf->get_live || !hf->record || !hf->entity_of_network || !hf->load_package ||
        !hf->mods || !hf->log || !hf->subscribe || !hf->on_game_thread) return 1;
    const char *build = hf->build_id();
    if (!build || strcmp(build, "25480438")) return 1;
    if (hf_on_mission_start(mod, boundary, NULL, 0) ||
        hf_on_mission_end(mod, boundary, NULL, 0) ||
        hf_on_state(mod, boundary, NULL, 0) ||
        hf_on_spawn(mod, spawned, NULL, 0) ||
        hf_on_kill(mod, killed, NULL, 0) ||
        !hf->on_game_thread(mod, tick, NULL) || !settings_init(mod)) return 1;
    atomic_store(&armed, true);
    return 0;
}
