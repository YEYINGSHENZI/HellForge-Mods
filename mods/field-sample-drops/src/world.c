#include <windows.h>
#include <malloc.h>
#include <math.h>
#include <string.h>
#include "world.h"
#include "enemy_resources.h"

enum {
    PLAYER_LIMIT = 4,
    PLAYER_SPAWNED = 3,
    HEALTH_SLOT_LIMIT = 4096,
    NO_NETWORK = 0x7fff,
    BIND_RETRY_MS = 2000,
    PACKAGE_RETRY_MS = 5000,
    PACKAGE_PROBE_MS = 250,
    REQUESTS_PER_BLOCK = 16
};

enum {
    LOG_REGISTRATION = 1u << 0,
    LOG_RESIDENCY = 1u << 1,
    LOG_CONFIRMED = 1u << 2,
    LOG_UNCONFIRMED = 1u << 3
};

typedef struct {
    uintptr_t local_user_cell, game_mode_cell, player_cell, game_cell, health_cell;
    HfFn_PlayerSlot player_slot;
    HfFn_EntityDescriptor descriptor;
    HfFn_UnitFromHandle unit_from_handle;
    HfFn_UnitNodeWorldPosition unit_position;
    HfFn_RequestEntitySpawn request_spawn;
    HfFn_PackageHasLoaded package_has_loaded;
    uint64_t next_bind, next_delivery, next_local_user, next_game_mode;
    bool ready;
} WorldBindings;

typedef struct {
    uint64_t peer;
    uint32_t player, lifecycle, network;
} RosterEntry;

typedef struct {
    uint64_t package, next_probe, next_residency_check;
    unsigned reported;
    bool observed, checked_record, hold_refused, held, resident;
} PickupReadiness;

typedef struct {
    uint32_t entity, index;
    uint64_t resource, next_scan;
    bool has_index, is_avatar, checked_resource_record;
} AvatarHealthSlot;

typedef struct {
    _Alignas(16) unsigned char descriptor[0x58];
    _Alignas(16) unsigned char context[0x8a0];
    uint32_t entity;
} SpawnStorage;

typedef struct SpawnBlock {
    struct SpawnBlock *previous;
    unsigned used;
    SpawnStorage requests[REQUESTS_PER_BLOCK];
} SpawnBlock;

static const uint64_t sample_resources[FSD_TIERS] = {
    UINT64_C(0x64b49b9d8a445266), UINT64_C(0xdefe062c2567c23d), HF_ENTITY_SUPER_SAMPLE
};

/* Vanilla package IDs corroborated by the SDK 20 session's FieldSampleDrops and AssetShare logs. */
static const uint64_t stock_packages[FSD_TIERS] = {
    UINT64_C(0xbb6ac645c30f0266), UINT64_C(0xb4bc0833706d87e0), UINT64_C(0xfb0ebe9bdee158d6)
};

static WorldBindings world;
static PickupReadiness pickups[FSD_TIERS];
static AvatarHealthSlot avatar_health[PLAYER_LIMIT];
static SpawnBlock *requests;
static bool reported_delivery_unavailable, reported_allocation_failure;

static bool read_at(const HfApi *hf, uintptr_t base, size_t offset, void *out, size_t size)
{
    return base && offset <= UINTPTR_MAX - base && size <= UINTPTR_MAX - (base + offset) &&
           hf->read(base + offset, out, size) == 0;
}

static uint64_t host_peer(HfMod *mod)
{
    const HfApi *hf = HF_API(mod);
    if (hf->game_state(mod) != HF_STATE_MISSION) return 0;

    HfSession session = {.role = UINT32_MAX};
    hf->session(mod, &session);
    if (session.role != HF_SESSION_HOST && session.role != HF_SESSION_SOLO) return 0;

    if (!world.local_user_cell) {
        const uint64_t now = GetTickCount64();
        if (now < world.next_local_user) return 0;
        world.next_local_user = now + BIND_RETRY_MS;
        world.local_user_cell = hf->global(mod, "LocalUser");
    }

    uintptr_t user;
    uint64_t peer, host;
    if (!read_at(hf, world.local_user_cell, 0, &user, sizeof user) ||
        !read_at(hf, user, offsetof(HfLocalUser, peer), &peer, sizeof peer) ||
        !read_at(hf, user, offsetof(HfLocalUser, host_peer), &host, sizeof host) ||
        !peer || peer != host)
        return 0;

    /* The backend and peer data can lag migration. Require the engine's mission authority bit. */
    if (!world.game_mode_cell) {
        const uint64_t now = GetTickCount64();
        if (now < world.next_game_mode) return 0;
        world.next_game_mode = now + BIND_RETRY_MS;
        world.game_mode_cell = hf->global(mod, "GameMode");
    }
    uintptr_t game_mode, mission;
    uint32_t mode, flags;
    if (!read_at(hf, world.game_mode_cell, 0, &game_mode, sizeof game_mode) ||
        !read_at(hf, game_mode, offsetof(HfGameMode, mode), &mode, sizeof mode) || mode != 1 ||
        !read_at(hf, game_mode, offsetof(HfGameMode, mission), &mission, sizeof mission) ||
        !read_at(hf, mission, 0x14, &flags, sizeof flags) || !(flags & 1u))
        return 0;
    return peer;
}

bool world_is_host(HfMod *mod)
{
    return host_peer(mod) != 0;
}

static bool bind_for_host(HfMod *mod)
{
    if (world.ready) return true;
    const uint64_t now = GetTickCount64();
    if (now < world.next_bind) return false;
    world.next_bind = now + BIND_RETRY_MS;

    const HfApi *hf = HF_API(mod);
    if (!world.player_cell) world.player_cell = hf->global(mod, "PlayerManager");
    if (!world.game_cell) world.game_cell = hf->global(mod, "Game");
    if (!world.health_cell) world.health_cell = hf->global(mod, "HealthManager");
    if (!world.player_slot) world.player_slot = hf_fn_PlayerSlot(mod);
    if (!world.descriptor) world.descriptor = hf_fn_EntityDescriptor(mod);
    if (!world.unit_from_handle) world.unit_from_handle = hf_fn_UnitFromHandle(mod);
    if (!world.unit_position) world.unit_position = hf_fn_UnitNodeWorldPosition(mod);
    world.ready = world.player_cell && world.game_cell && world.health_cell &&
                  world.player_slot && world.descriptor && world.unit_from_handle && world.unit_position;
    return world.ready;
}

bool world_bind(HfMod *mod)
{
    return world_is_host(mod) && bind_for_host(mod);
}

static bool bind_delivery(HfMod *mod)
{
    if (world.request_spawn && world.package_has_loaded) return true;
    const uint64_t now = GetTickCount64();
    if (now < world.next_delivery) return false;
    world.next_delivery = now + BIND_RETRY_MS;
    if (!world.request_spawn) world.request_spawn = hf_fn_RequestEntitySpawn(mod);
    if (!world.package_has_loaded) world.package_has_loaded = hf_fn_PackageHasLoaded(mod);
    if (world.request_spawn && world.package_has_loaded) return true;

    if (!reported_delivery_unavailable) {
        HF_API(mod)->log(mod, "stage=spawn_wait reason=checked delivery binding unavailable");
        reported_delivery_unavailable = true;
    }
    return false;
}

static bool entity_id(uint32_t id)
{
    return id != 0 && id != UINT32_MAX;
}

/* HfFn_EntityDescriptor and HfEntityManager document the shared 24-byte record. */
static bool describe_entity(const HfApi *hf, uint32_t entity, uint64_t *resource, uint32_t *unit)
{
    if (!entity_id(entity)) return false;
    const uintptr_t descriptor = (uintptr_t)world.descriptor(entity);
    uint32_t current;
    return read_at(hf, descriptor, 0, resource, sizeof *resource) && *resource != 0 &&
           read_at(hf, descriptor, 8, &current, sizeof current) && current == entity &&
           (!unit || read_at(hf, descriptor, 0x0c, unit, sizeof *unit));
}

static bool finite_position(const float position[3])
{
    return position && isfinite(position[0]) && isfinite(position[1]) && isfinite(position[2]) &&
           fabsf(position[0]) <= 100000.0f && fabsf(position[1]) <= 100000.0f &&
           fabsf(position[2]) <= 100000.0f;
}

static bool unit_position(const HfApi *hf, uint32_t unit, float position[3])
{
    if (!entity_id(unit) || !world.unit_from_handle(unit)) return false;
    const float *root = world.unit_position(unit, 0);
    return read_at(hf, (uintptr_t)root, 0, position, 3 * sizeof *position) &&
           finite_position(position);
}

static unsigned read_roster(HfMod *mod, uint64_t local_peer, RosterEntry list[PLAYER_LIMIT])
{
    const HfApi *hf = HF_API(mod);
    HfPlayerManager *manager;
    uint32_t count;
    if (!read_at(hf, world.player_cell, 0, &manager, sizeof manager) ||
        !read_at(hf, (uintptr_t)manager, offsetof(HfPlayerManager, count), &count, sizeof count) ||
        count == 0 || count > PLAYER_LIMIT)
        return 0;

    /*
     * TODO: SDK_GAP: no relocation-aware player snapshot. Check the SDK's standard slots
     * against the engine's player-slot lookup and count when available. A failed proof
     * discards this roster. Arbitrary roster expansions are unsupported.
     */
    HfPassives passives = {0};
    if (hf->get_passives && hf->get_passives(mod, &passives) && passives.players != count)
        return 0;
    unsigned slots = 0;
    bool found_local = false;
    for (uint32_t i = 0; i < count; ++i) {
        RosterEntry *entry = &list[i];
        uintptr_t player_descriptor;
        const uintptr_t base = (uintptr_t)manager;
        if (!read_at(hf, base, 0x2c8 + 0x38 * i, &entry->peer, sizeof entry->peer) ||
            !entry->peer ||
            !read_at(hf, base, 0x2e0 + 0x38 * i, &entry->lifecycle, sizeof entry->lifecycle) ||
            entry->lifecycle > PLAYER_SPAWNED ||
            !read_at(hf, base, 0x3a8 + 0x20 * i, &entry->network, sizeof entry->network) ||
            !read_at(hf, base, 0xe8 + sizeof player_descriptor * i, &player_descriptor,
                     sizeof player_descriptor) ||
            !read_at(hf, player_descriptor, 8, &entry->player, sizeof entry->player) ||
            !entity_id(entry->player))
            return 0;

        uint64_t player_resource;
        if (!describe_entity(hf, entry->player, &player_resource, NULL)) return 0;
        const uint32_t slot = world.player_slot(manager, entry->player);
        if (slot >= PLAYER_LIMIT || (slots & (1u << slot))) return 0;
        slots |= 1u << slot;
        for (uint32_t j = 0; j < i; ++j)
            if (list[j].peer == entry->peer) return 0;
        if (entry->peer == local_peer) found_local = true;
    }
    return found_local ? count : 0;
}

unsigned world_player_count(HfMod *mod)
{
    const uint64_t peer = host_peer(mod);
    RosterEntry list[PLAYER_LIMIT];
    return peer && bind_for_host(mod) ? read_roster(mod, peer, list) : 0;
}

unsigned world_difficulty(HfMod *mod)
{
    const HfApi *hf = HF_API(mod);
    if (!world_bind(mod)) return 0;

    uintptr_t game, level;
    uint8_t difficulty;
    /* TODO: SDK_GAP: the level exposes difficulty; its live sample quotas are unavailable. */
    if (!read_at(hf, world.game_cell, 0, &game, sizeof game) ||
        !read_at(hf, game, offsetof(HfGame, level), &level, sizeof level) ||
        !read_at(hf, level, 0xf9, &difficulty, sizeof difficulty) ||
        difficulty < 1 || difficulty > 11)
        return 0;
    return difficulty;
}

static bool hostile_resource(uint64_t resource)
{
    /* TODO: SDK_GAP: only catalogued hostile vanilla resources qualify. A mod that
     * changes an entity's faction while keeping its vanilla resource can evade this check. */
    size_t lo = 0;
    size_t hi = sizeof hostile_resources / sizeof hostile_resources[0];
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (hostile_resources[mid] == resource) return true;
        if (hostile_resources[mid] < resource) lo = mid + 1;
        else hi = mid;
    }
    return false;
}

static bool avatar_resource(HfMod *mod, AvatarHealthSlot *slot)
{
    const HfApi *hf = HF_API(mod);
    const HfField avatar_field = HF_FIELD(Avatar, direction_factor);
    HfLiveValue value;
    if (hf->get_live(mod, slot->resource, &avatar_field, &value)) return true;
    if (slot->checked_resource_record) return false;
    slot->checked_resource_record = true;
    return hf_record(mod, slot->resource, HfAvatar) != NULL;
}

static bool health_slot_matches(const HfApi *hf, uintptr_t descriptors, uint32_t index,
                                uint32_t entity)
{
    uintptr_t descriptor;
    uint32_t current;
    return read_at(hf, descriptors, index * sizeof descriptor, &descriptor, sizeof descriptor) &&
           read_at(hf, descriptor, 8, &current, sizeof current) && current == entity;
}

/* On spawn/respawn, compare the pointers in blocks before following individual
 * descriptors. Normal health records reference the same live entity descriptor. */
static bool find_health_slot(const HfApi *hf, uintptr_t descriptors, uint32_t count,
                             uint32_t entity, uint32_t *index)
{
    const uintptr_t target = (uintptr_t)world.descriptor(entity);
    if (!target) return false;
    uintptr_t block[128];
    for (uint32_t first = 0; first < count; first += 128) {
        uint32_t n = count - first;
        if (n > 128) n = 128;
        if (!read_at(hf, descriptors, first * sizeof *block, block, n * sizeof *block))
            return false;
        for (uint32_t j = 0; j < n; ++j) {
            if (block[j] == target) {
                *index = first + j;
                return true;
            }
        }
    }
    /* Fall back to the full instance ID when no descriptor pointer matches. */
    for (uint32_t i = 0; i < count; ++i) {
        if (health_slot_matches(hf, descriptors, i, entity)) {
            *index = i;
            return true;
        }
    }
    return false;
}

static bool avatar_alive(HfMod *mod, uintptr_t health, unsigned roster_slot, uint32_t entity,
                        uint64_t resource)
{
    const HfApi *hf = HF_API(mod);
    uintptr_t descriptors, records;
    uint32_t count;
    if (!read_at(hf, health, offsetof(HfHealthManager, count), &count, sizeof count) ||
        !count || count > HEALTH_SLOT_LIMIT ||
        !read_at(hf, health, offsetof(HfHealthManager, descriptors), &descriptors,
                 sizeof descriptors) || !descriptors ||
        !read_at(hf, health, offsetof(HfHealthManager, records), &records, sizeof records) ||
        !records)
        return false;

    AvatarHealthSlot *slot = &avatar_health[roster_slot];
    if (slot->entity != entity || slot->resource != resource)
        *slot = (AvatarHealthSlot){.entity = entity, .resource = resource};

    if (!slot->has_index || slot->index >= count ||
        !health_slot_matches(hf, descriptors, slot->index, entity)) {
        slot->has_index = false;
        const uint64_t now = GetTickCount64();
        if (now < slot->next_scan) return false;
        slot->next_scan = now + BIND_RETRY_MS;
        if (!slot->is_avatar) slot->is_avatar = avatar_resource(mod, slot);
        if (!slot->is_avatar) return false;

        slot->has_index = find_health_slot(hf, descriptors, count, entity, &slot->index);
    }

    uint32_t life;
    return slot->has_index &&
           read_at(hf, records, 0x1b8 * slot->index + 0x19c, &life, sizeof life) &&
           life == 0;
}

static bool avatar_position(HfMod *mod, uintptr_t health, unsigned roster_slot,
                            const RosterEntry *entry, float position[3])
{
    /* TODO: SDK_GAP: spawned lifecycle is the SDK's landing witness. It cannot
     * establish current foot contact, altitude, or an airborne diver's next landing. */
    if (entry->lifecycle != PLAYER_SPAWNED || !entry->network ||
        entry->network == NO_NETWORK || entry->network == UINT32_MAX)
        return false;

    const HfApi *hf = HF_API(mod);
    const uint32_t avatar = hf->entity_of_network(mod, entry->network);
    uint32_t unit;
    uint64_t resource;
    if (avatar == entry->player || !describe_entity(hf, avatar, &resource, &unit)) return false;
    return avatar_alive(mod, health, roster_slot, avatar, resource) &&
           unit_position(hf, unit, position);
}

bool world_qualify(HfMod *mod, const HfKillEvent *kill, unsigned radius_m,
                   float position[3], unsigned *players)
{
    if (!kill || !kill->creditor || !position || !players || radius_m < 1 || radius_m > 300)
        return false;
    const uint64_t peer = host_peer(mod);
    if (!peer || !bind_for_host(mod)) return false;
    const HfApi *hf = HF_API(mod);

    /* TODO: SDK_GAP: kills carry the credited peer but no attribution chain or
     * death position snapshot. Read the victim's current root immediately. If
     * the event arrived after the victim disappeared, its position is lost. */
    uint32_t unit;
    uint64_t resource;
    float death[3];
    if (!describe_entity(hf, kill->victim, &resource, &unit) || !hostile_resource(resource) ||
        !unit_position(hf, unit, death))
        return false;

    RosterEntry list[PLAYER_LIMIT];
    const unsigned count = read_roster(mod, peer, list);
    bool credited = false;
    for (unsigned i = 0; i < count; ++i)
        if (list[i].peer == kill->creditor) credited = true;
    if (!credited) return false;

    uintptr_t health;
    if (!read_at(hf, world.health_cell, 0, &health, sizeof health) || !health) return false;
    const double radius_squared = (double)radius_m * radius_m;
    for (unsigned i = 0; i < count; ++i) {
        float avatar[3];
        if (!avatar_position(mod, health, i, &list[i], avatar)) continue;
        const double dx = (double)death[0] - avatar[0];
        const double dy = (double)death[1] - avatar[1];
        const double dz = (double)death[2] - avatar[2];
        if (dx * dx + dy * dy + dz * dz > radius_squared) continue;
        memcpy(position, death, sizeof death);
        *players = count;
        return true;
    }
    return false;
}

void world_note_spawn(HfMod *mod, const HfSpawnEvent *spawn)
{
    if (!spawn || !entity_id(spawn->entity)) return;
    for (unsigned tier = 0; tier < FSD_TIERS; ++tier) {
        if (spawn->resource == sample_resources[tier]) {
            if (world_is_host(mod)) pickups[tier].observed = true;
            break;
        }
    }
}

bool world_observed(unsigned tier)
{
    return tier < FSD_TIERS && pickups[tier].observed;
}

static uint64_t lookup_package(HfMod *mod, unsigned tier)
{
    const HfApi *hf = HF_API(mod);
    const HfField package_field = HF_FIELD(LoadoutPackage, package);
    HfLiveValue value = {0};
    if (hf->get_live(mod, sample_resources[tier], &package_field, &value) &&
        value.now.type == HF_TYPE_U64 && value.now.u64)
        return value.now.u64;

    PickupReadiness *pickup = &pickups[tier];
    if (!pickup->checked_record) {
        pickup->checked_record = true;
        const HfLoadoutPackage *record = hf_record(mod, sample_resources[tier], HfLoadoutPackage);
        uint64_t package;
        if (read_at(hf, (uintptr_t)record, offsetof(HfLoadoutPackage, package), &package,
                    sizeof package) && package) return package;
    }
    /* Some loaders read only 1/4-byte live values, and hf_record can refuse a
     * shared row. Reading a scalar still witnesses this resource's component.
     * The stock package is checked separately for residency on this build. */
    const HfField tag = HF_FIELD(LoadoutPackage, bundle_tag);
    if (hf->get_live(mod, sample_resources[tier], &tag, &value) && value.now.type == HF_TYPE_U32)
        return stock_packages[tier];
    return 0;
}

static bool prepare(HfMod *mod, unsigned tier, bool recheck)
{
    const HfApi *hf = HF_API(mod);
    PickupReadiness *pickup = &pickups[tier];
    const uint64_t now = GetTickCount64();
    if (!pickup->package && now >= pickup->next_probe) {
        pickup->next_probe = now + PACKAGE_RETRY_MS;
        pickup->package = lookup_package(mod, tier);
    }

    /* An engine spawn of this vanilla resource also proves registration in this mission. */
    const uint64_t package = pickup->package ? pickup->package :
                             pickup->observed ? stock_packages[tier] : 0;
    if (!package) {
        if (!(pickup->reported & LOG_REGISTRATION)) {
            hf->log(mod, "stage=spawn_wait tier=%u reason=pickup registration unavailable", tier + 1);
            pickup->reported |= LOG_REGISTRATION;
        }
        return false;
    }

    /*
     * TODO: SDK_GAP: package holds do not establish remote residency. The catalogue
     * accepts the stock super package. Common and rare use local residency evidence.
     */
    const bool scheduled = now >= pickup->next_residency_check;
    if (!scheduled && !recheck) return pickup->resident;
    if (scheduled) {
        pickup->next_residency_check = now + PACKAGE_PROBE_MS;
        if (tier == FSD_SUPER && package == stock_packages[tier] && !pickup->held &&
            !pickup->hold_refused) {
            const int status = hf->load_package(mod, package);
            pickup->held = status == HF_PACKAGE_RESIDENT;
            pickup->hold_refused = status == 0;
        }
    }
    pickup->resident = world.package_has_loaded(package) == 1;
    if (!pickup->resident && !(pickup->reported & LOG_RESIDENCY)) {
        hf->log(mod, "stage=spawn_wait tier=%u reason=pickup package not resident", tier + 1);
        pickup->reported |= LOG_RESIDENCY;
    }
    return pickup->resident;
}

void world_prepare(HfMod *mod, unsigned tier)
{
    if (tier < FSD_TIERS && world_is_host(mod) && bind_delivery(mod))
        (void)prepare(mod, tier, false);
}

static SpawnStorage *retain_request(void)
{
    if (!requests || requests->used == REQUESTS_PER_BLOCK) {
        SpawnBlock *block = _aligned_malloc(sizeof *block, _Alignof(SpawnBlock));
        if (!block) return NULL;
        memset(block, 0, sizeof *block);
        block->previous = requests;
        requests = block;
    }
    return &requests->requests[requests->used++];
}

DropResult world_spawn(HfMod *mod, unsigned tier, const float position[3])
{
    if (tier >= FSD_TIERS || !finite_position(position) || !world_bind(mod) || !bind_delivery(mod) ||
        !prepare(mod, tier, true))
        return DROP_WAITING;

    const HfApi *hf = HF_API(mod);
    SpawnStorage *request = retain_request();
    if (!request) {
        if (!reported_allocation_failure) {
            hf->log(mod, "stage=spawn_wait reason=cannot retain spawn request storage");
            reported_allocation_failure = true;
        }
        return DROP_WAITING;
    }

    /* TODO: SDK_GAP: the mapped spawn has no typed request builder, terrain query, or
     * remote delivery acknowledgement. The caller supplies the placement in world Z. */
    request->descriptor[0] = 1;
    const uint32_t network = NO_NETWORK;
    memcpy(request->descriptor + 4, &network, sizeof network);
    const float pose[16] = {
        1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, position[0], position[1], position[2], 1
    };
    memcpy(request->descriptor + 8, pose, sizeof pose);
    void *context = request->context;
    memcpy(request->descriptor + 0x48, &context, sizeof context);

    if (!world_is_host(mod)) {
        --requests->used;
        return DROP_WAITING;
    }
    uint32_t *out = world.request_spawn(&request->entity, sample_resources[tier], request->descriptor);
    uint64_t resource;
    PickupReadiness *pickup = &pickups[tier];
    if (out != &request->entity || !describe_entity(hf, request->entity, &resource, NULL) ||
        resource != sample_resources[tier]) {
        if (!(pickup->reported & LOG_UNCONFIRMED)) {
            hf->log(mod, "stage=spawn_unconfirmed tier=%u reason=local entity unconfirmed not retried",
                    tier + 1);
            pickup->reported |= LOG_UNCONFIRMED;
        }
        return DROP_UNCONFIRMED;
    }
    if (!(pickup->reported & LOG_CONFIRMED)) {
        hf->log(mod, "stage=spawn_confirmed tier=%u entity=%u scope=host_world",
                tier + 1, request->entity);
        pickup->reported |= LOG_CONFIRMED;
    }
    return DROP_CONFIRMED;
}

void world_reset(void)
{
    memset(pickups, 0, sizeof pickups);
    memset(avatar_health, 0, sizeof avatar_health);
    reported_delivery_unavailable = false;
    reported_allocation_failure = false;
    /* The SDK gives no release notification for descriptors or contexts handed to the engine.
     * Keep them for the game process lifetime, across mission boundaries. */
}
