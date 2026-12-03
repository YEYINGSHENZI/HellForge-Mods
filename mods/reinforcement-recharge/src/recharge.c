#include <stdbool.h>
#include <string.h>
#include <windows.h>
#include "hellforge_mod.h"
#include "hellforge_functions.h"
#include "hellforge_globals.h"

/* Player reinforcement budget in the stock game.dll for build 25480438.
 * The native updater only grants a ticket while the budget fraction is zero.
 * Keep its first grant and use the same game clock, rules and replicated field
 * for subsequent grants. The mission's authority check is the game's own. */
enum {
    GAME_MODE_UPDATE = 0x8F3730,
    GET_RULES = 0x4F3E30,
    GET_TICKET_LIMIT = 0x8F39F0,
    GET_REMAINING_TICKETS = 0x8F3B10,
    SEND_COOLDOWN = 0xBE2580,
    BOOSTER_MULTIPLIER = 0x32FDBE8,

    MODE_DEADLINE = 0x50,
    MODE_BUDGET = 0x60,
    MISSION_NETWORK_ID = 0x10,
    MISSION_AUTHORITY = 0x14,
    USER_MISSION_PHASE = 0x166D8,
    MISSION_IN_PROGRESS = 2,
    DIRECTOR_ACTIVE = 0x680,
    DIRECTOR_BLOCKS_RECHARGE = 0x5194C,
    RULES_CAN_RECHARGE = 8,
    RULES_RECHARGE_SECONDS = 0x1C,
    RULES_ALTERNATE_BUDGET = 0x2C,
    REPLICATED_BUDGET = 0x5B6AC15B,
};

typedef void (*UpdateBudget)(void *mode);
typedef uintptr_t (*GetRules)(uintptr_t mission);
typedef uint32_t (*GetLimit)(void);
typedef uint32_t (*GetRemaining)(void *mode);
typedef void (*SendCooldown)(uint64_t recipient, float seconds);

typedef struct Budget {
    uintptr_t mission;
    uint32_t network;
    uint64_t now, deadline;
    float fraction;
} Budget;

typedef struct Recharge {
    uintptr_t mission;
    uint32_t network;
    uint64_t deadline;
} Recharge;

static HfMod *mod;
static uintptr_t game_base;
static UpdateBudget original_update;
static GetRules get_rules;
static GetLimit get_limit;
static GetRemaining get_remaining;
static SendCooldown send_cooldown;
static HfFn_IsBoosterActive booster_active;
static HfFn_QueueFieldWrite queue_field_write;
static Recharge active;
static bool faulted;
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

static bool read_value(uintptr_t address, void *value, size_t size)
{
    return address >= 0x10000 && HF_API(mod)->read(address, value, size) == 0;
}

static bool sample_budget(void *mode, Budget *out)
{
    const HfApi *hf = HF_API(mod);
    HfGameMode *current = hf_global_GameMode(mod);
    if (mode != current || !current || hf->game_state(mod) != HF_STATE_MISSION)
        return false;
    const uintptr_t clock = (uintptr_t)hf_global_Clock(mod);
    const uintptr_t user = (uintptr_t)hf_global_LocalUser(mod);
    const uintptr_t address = (uintptr_t)mode;
    uint32_t mode_count, phase;
    uint8_t authority;
    return read_value(address + offsetof(HfGameMode, mode), &mode_count, sizeof mode_count) &&
        mode_count > 0 &&
        read_value(address + offsetof(HfGameMode, mission), &out->mission, sizeof out->mission) &&
        out->mission &&
        read_value(out->mission + MISSION_AUTHORITY, &authority, sizeof authority) &&
        (authority & 1u) &&
        read_value(out->mission + MISSION_NETWORK_ID, &out->network, sizeof out->network) &&
        out->network != 0x7fffu && out->network != UINT32_MAX &&
        read_value(user + USER_MISSION_PHASE, &phase, sizeof phase) && phase == MISSION_IN_PROGRESS &&
        read_value(clock + offsetof(HfClock, now), &out->now, sizeof out->now) &&
        read_value(address + MODE_DEADLINE, &out->deadline, sizeof out->deadline) &&
        read_value(address + MODE_BUDGET, &out->fraction, sizeof out->fraction) &&
        out->fraction >= 0.0f && out->fraction <= 1.0f;
}

static bool cooldown_for(const Budget *budget, float *seconds)
{
    const uintptr_t players = (uintptr_t)hf_global_PlayerManager(mod);
    const uintptr_t director = (uintptr_t)hf_global_HiveMindManager(mod);
    uint32_t count, director_active;
    uint8_t blocked, allowed, alternate;
    if (!read_value(players + offsetof(HfPlayerManager, count), &count, sizeof count) || !count ||
        !read_value(director + DIRECTOR_ACTIVE, &director_active, sizeof director_active) ||
        (director_active && (!read_value(director + DIRECTOR_BLOCKS_RECHARGE, &blocked, sizeof blocked) || blocked)))
        return false;

    const uintptr_t rules = get_rules(budget->mission);
    if (!rules || !read_value(rules + RULES_CAN_RECHARGE, &allowed, sizeof allowed) || !allowed ||
        !read_value(rules + RULES_ALTERNATE_BUDGET, &alternate, sizeof alternate) || alternate ||
        !read_value(rules + RULES_RECHARGE_SECONDS, seconds, sizeof *seconds))
        return false;
    if (booster_active(0, HF_BOOSTER_FLEXIBLE_REINFORCEMENT_BUDGET)) {
        float multiplier;
        if (!read_value(game_base + BOOSTER_MULTIPLIER, &multiplier, sizeof multiplier) ||
            !(multiplier > 0.0f && multiplier <= 1.0f))
            return false;
        *seconds *= multiplier;
    }
    return *seconds >= 0.01f && *seconds <= 10000.0f;
}

static void stop_cycle(void)
{
    active = (Recharge){0};
}

static void fail_cycle(const char *reason)
{
    stop_cycle();
    faulted = true;
    HF_API(mod)->log(mod, "Continuous reinforcement disabled for this session: %s", reason);
}

static void process_recharge(void *mode, const Budget *before, const Budget *after)
{
    const HfApi *hf = HF_API(mod);
    const uintptr_t address = (uintptr_t)mode;
    if (active.mission != after->mission || active.network != after->network)
        stop_cycle();
    if (after->fraction == 1.0f) {
        stop_cycle();
        return;
    }

    bool native_refill = before->fraction == 0.0f && before->deadline != 0 &&
        after->now > before->deadline && after->fraction > 0.0f;
    bool extra_due = active.mission && after->deadline != 0 && after->now > after->deadline &&
        after->fraction > 0.0f;
    if (!native_refill && !extra_due)
        return;

    float seconds;
    if (!cooldown_for(after, &seconds))
        return;
    uint32_t limit = get_limit();
    uint32_t remaining = get_remaining(mode);
    if (!limit || limit > 10000 || remaining >= limit) {
        stop_cycle();
        return;
    }

    if (!native_refill) {
        const uint32_t next = remaining + 1u;
        const float fraction = (float)next / (float)limit;
        uintptr_t field = address + MODE_BUDGET;
        if (hf->write(field, &fraction, sizeof fraction) != 0) {
            fail_cycle("the reinforcement budget could not be written");
            return;
        }
        if (get_remaining(mode) != next) {
            int restored = hf->write(field, &after->fraction, sizeof after->fraction);
            fail_cycle(restored ? "the reinforcement budget failed verification and rollback" :
                                   "the reinforcement budget failed verification");
            return;
        }
        queue_field_write(after->network, REPLICATED_BUDGET, (void *)field);
        remaining = next;
        hf->log(mod, "Reinforcement recovered: %u / %u", remaining, limit);
    }
    if (remaining == limit) {
        stop_cycle();
        send_cooldown(UINT64_MAX - 1, 0.0f);
        return;
    }

    const uint64_t duration = (uint64_t)(seconds * 1000000.0f);
    if (after->now > UINT64_MAX - duration) {
        fail_cycle("the reinforcement clock was out of range");
        return;
    }
    const uint64_t deadline = after->now + duration;
    if (hf->write(address + MODE_DEADLINE, &deadline, sizeof deadline) != 0) {
        fail_cycle("the next reinforcement deadline could not be set");
        return;
    }
    if (!active.mission)
        hf->log(mod, "Reinforcement recharge continuing: %u / %u; next in %.2f s",
                remaining, limit, (double)seconds);
    active = (Recharge){after->mission, after->network, deadline};
    // This recipient is the value used by the game's own cooldown broadcast.
    send_cooldown(UINT64_MAX - 1, seconds);
}

static void update_budget(void *mode)
{
    Budget before, after;
    bool tracking = !faulted && (hellforge_menu_get_v1(0) || active.mission) && sample_budget(mode, &before);
    original_update(mode);
    if (!tracking || !sample_budget(mode, &after) || before.mission != after.mission ||
        before.network != after.network || after.now < before.now) {
        stop_cycle();
        return;
    }
    if (!hellforge_menu_get_v1(0)) {
        /* Clear only the mod's live timer. At zero tickets the game owns the next refill. */
        if (active.mission == after.mission && active.network == after.network &&
            active.deadline == after.deadline && after.deadline != 0 && after.fraction > 0.0f) {
            const uint64_t cleared = 0;
            if (HF_API(mod)->write((uintptr_t)mode + MODE_DEADLINE, &cleared, sizeof cleared) != 0) {
                fail_cycle("the mod's pending cooldown could not be cleared");
                return;
            }
            send_cooldown(UINT64_MAX - 1, 0.0f);
        }
        stop_cycle();
        return;
    }
    process_recharge(mode, &before, &after);
}

static void game_loaded(HfMod *owner, HfEvent event, void *user)
{
    const HfApi *hf = HF_API(owner);
    const char *build = hf->build_id();
    game_base = hf->module_base("game.dll", NULL);
    if (!build || strcmp(build, "25480438") != 0 || !game_base ||
        !hf->code_matches(game_base + GAME_MODE_UPDATE,
            "48 8B C4 53 48 83 EC 60 83 79 08 00 48 8B D9 0F 84 DA 01 00 00") ||
        !hf->code_matches(game_base + 0x8F38A3,
            "83 7B 08 00 74 0C F3 0F 10 43 60 0F 2E C6 7A 4F 75 4D 48 8B 05 8C 2A A3 02") ||
        !hf->code_matches(game_base + 0x8F36A9,
            "48 8B 4E 38 E8 7E 07 C0 FF 80 78 08 00 74 62 F3 0F 10 48 1C BA 06 00 00 00") ||
        !hf->code_matches(game_base + GET_RULES,
            "48 83 EC 28 4C 8B D1 48 85 C9 75 07 33 C0 48 83 C4 28 C3") ||
        !hf->code_matches(game_base + GET_TICKET_LIMIT,
            "48 83 EC 28 48 8B 0D A5 2C A3 02 E8 20 00 00 00 8B C8") ||
        !hf->code_matches(game_base + GET_REMAINING_TICKETS,
            "40 53 48 83 EC 20 8B 41 08 48 8B D9 85 C0 0F 84 9B 00 00 00") ||
        !hf->code_matches(game_base + SEND_COOLDOWN,
            "F3 0F 11 4C 24 10 48 83 EC 38 48 8D 44 24 48 C7 44 24 20 02 00 00 00")) {
        hf->log(owner, "Continuous reinforcement disabled: the budget code does not match build 25480438.");
        return;
    }
    get_rules = (GetRules)(game_base + GET_RULES);
    get_limit = (GetLimit)(game_base + GET_TICKET_LIMIT);
    get_remaining = (GetRemaining)(game_base + GET_REMAINING_TICKETS);
    send_cooldown = (SendCooldown)(game_base + SEND_COOLDOWN);
    booster_active = hf_fn_IsBoosterActive(owner);
    queue_field_write = hf_fn_QueueFieldWrite(owner);
    if (!booster_active || !queue_field_write ||
        hf->hook(owner, game_base + GAME_MODE_UPDATE, (void *)update_budget, (void **)&original_update)) {
        hf->log(owner, "Continuous reinforcement disabled: the budget hook could not be installed.");
        return;
    }
    hf->log(owner, "Continuous reinforcement ready. The mission owner recovers one ticket per stock cooldown after exhaustion.");
}

HF_MOD_EXPORT int hellforge_mod_init(const HfApi *hf, HfMod *owner)
{
    if (hf->version < 20)
        return 1;
    mod = owner;
    return hf->on(owner, HF_EVENT_GAME_LOADED, game_loaded, NULL);
}
