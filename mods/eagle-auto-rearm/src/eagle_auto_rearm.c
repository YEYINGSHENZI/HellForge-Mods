#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "hellforge_mod.h"
#include "rearm.h"
#include "mss_stratagem_slots_v1.h"

#if HF_MOD_SDK_VERSION != 20
#error Eagle Auto Rearm requires the HellForge SDK 20 headers.
#endif

/* PlayerHistory and LocalUser are named SDK globals. The remaining record fields
 * are from the SDK's PlayerHistory note and the reviewed 25480438 slot layout. */
enum {
    HISTORY_MAX = 32,
    ENTRY_SIZE = 0x1690,
    ACTIVE_LOADOUT = 0x38,
    LOADED_COPY = 0xA28,
    SLOT_ARRAY = 0x188,
    SLOT_COUNT = 0x788,
    COOLDOWN_ROUTINE = 0x135C2C0,
    LOADOUT_ROUTINE = 0x1364C00
};

typedef struct {
    uint32_t type, charges;
    uint8_t reserved[0x10];
    uint64_t cooldown_end;
    uint8_t tail[0x10];
} GameSlot;

_Static_assert(sizeof(GameSlot) == 0x30 && offsetof(GameSlot, charges) == 4 &&
               offsetof(GameSlot, cooldown_end) == 0x18, "Unexpected slot layout");
_Static_assert(SLOT_ARRAY + REARM_MAX_SLOTS * sizeof(GameSlot) == SLOT_COUNT &&
               LOADED_COPY + SLOT_COUNT + sizeof(uint32_t) <= ENTRY_SIZE, "Invalid slot bounds");

typedef struct {
    uintptr_t entry;
    uint32_t count;
    GameSlot slots[REARM_MAX_SLOTS];
    RearmLoadout eagles;
    bool vanilla_rearm;
} Snapshot;

typedef struct {
    uintptr_t address;
    uint32_t type, before;
} ChargeChange;

_Static_assert(REARM_MAX_USES == MSS_EAGLE_MAX_USES, "Eagle charge limits must agree");

static const HfApi *hf;
static RearmConfig config;
static RearmState rearm;
static uint64_t landed_peer, last_clock;
static uint32_t local_avatar;
static uintptr_t current_entry;
static double until_sample;
static int layout;
static bool in_mission, paged_sample, write_fault;
static volatile LONG active, hud_value = REARM_HUD_HIDDEN;
static const char *last_status;
static wchar_t config_path[1024];
static ULONGLONG next_config_read;
static unsigned refill_logs, stage_logs;

static void status(HfMod *mod, const char *value)
{
    if (last_status && strcmp(last_status, value) == 0) return;
    last_status = value;
    hf->set_status(mod, value);
    if (!in_mission || stage_logs++ < 16) hf->log(mod, "%s", value);
}

static bool read_game(uintptr_t address, void *result, size_t size)
{
    return address >= 0x10000u && size <= UINTPTR_MAX - address && hf->read(address, result, size) == 0;
}

static bool image_matches(void)
{
    size_t size = 0;
    uintptr_t base = hf->module_base("game.dll", &size);
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS64 nt;
    return size == 0x4744000u && read_game(base, &dos, sizeof dos) &&
           dos.e_magic == IMAGE_DOS_SIGNATURE && dos.e_lfanew >= (LONG)sizeof dos &&
           (uint32_t)dos.e_lfanew <= 4096u && read_game(base + (uint32_t)dos.e_lfanew, &nt, sizeof nt) &&
           nt.Signature == IMAGE_NT_SIGNATURE && nt.FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
           nt.FileHeader.TimeDateStamp == 0x6AB3B43Fu && nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
           nt.OptionalHeader.SizeOfImage == size &&
           hf->code_matches(base + COOLDOWN_ROUTINE,
               "40 53 41 54 41 57 48 83 EC 40 48 8B D9 45 8B E0 33 C9 4C 8B FA 44 8B 93 00 D2 02 00") &&
           hf->code_matches(base + LOADOUT_ROUTINE,
               "40 55 56 41 57 48 83 EC 30 48 8B F1 4C 89 4C 24 28 45 84 C0 4C 89 74 24 60 48 8D 0D");
}

static void init_config_path(void)
{
    static const wchar_t *const directories[] = {L"\\CowboyBingus", L"\\Helldivers2", L"\\Logs"};
    const wchar_t file[] = L"\\EagleAutoRearm.cfg";
    const size_t capacity = sizeof config_path / sizeof config_path[0];
    size_t length = GetEnvironmentVariableW(L"LOCALAPPDATA", config_path, (DWORD)capacity);
    if (!length || length >= capacity) {
        config_path[0] = L'\0';
        return;
    }
    for (size_t i = 0; i < sizeof directories / sizeof directories[0]; ++i) {
        size_t part = wcslen(directories[i]);
        if (part >= capacity - length) {
            config_path[0] = L'\0';
            return;
        }
        wmemcpy(config_path + length, directories[i], part + 1);
        length += part;
        CreateDirectoryW(config_path, NULL);
    }
    if (sizeof file / sizeof file[0] <= capacity - length)
        wmemcpy(config_path + length, file, sizeof file / sizeof file[0]);
    else
        config_path[0] = L'\0';
}

static void read_config(HfMod *mod)
{
    if (!config_path[0]) return;
    ULONGLONG now = GetTickCount64();
    if (now < next_config_read) return;
    next_config_read = now + 2000;
    HANDLE handle = CreateFileW(config_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND) {
        handle = CreateFileW(config_path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (handle != INVALID_HANDLE_VALUE) {
            DWORD written;
            DWORD length = (DWORD)strlen(rearm_default_text);
            if (!WriteFile(handle, rearm_default_text, length, &written, NULL) || written != length)
                hf->log(mod, "stage=config default cfg write failed");
            CloseHandle(handle);
        }
        return;
    }
    if (handle == INVALID_HANDLE_VALUE) return;
    char text[16385];
    DWORD read = 0;
    bool ok = ReadFile(handle, text, (DWORD)sizeof text, &read, NULL) && read < sizeof text;
    CloseHandle(handle);
    if (ok && read && !memchr(text, '\0', read)) {
        text[read] = '\0';
        rearm_parse(&config, text);
    }
}

static bool is_eagle_type(uint32_t type)
{
    /* Selectable stock Eagles. The two internal Eagle variants used outside a
     * loadout, EagleRearm and EagleRearmBeacon are outside this allowlist. */
    switch (type) {
        case HF_STRATAGEM_EAGLE_STRAFING_RUN:
        case HF_STRATAGEM_EAGLE_AIRSTRIKE:
        case HF_STRATAGEM_EAGLE_CLUSTER_BOMB:
        case HF_STRATAGEM_EAGLE_NAPALM_AIRSTRIKE:
        case HF_STRATAGEM_EAGLE_SMOKE_STRIKE:
        case HF_STRATAGEM_EAGLE_110MM_ROCKET_PODS:
        case HF_STRATAGEM_EAGLE_500KG_BOMB:
        case HF_STRATAGEM_EAGLE_GAS_AIRSTRIKE:
            return true;
        default:
            return false;
    }
}

static bool definition_uses(HfMod *mod, uint32_t type, uint32_t *base_uses)
{
    const HfField delivery = HF_FIELD(StratagemSettings, delivery);
    const HfField linked = HF_FIELD(StratagemSettings, linked_type);
    const HfField uses = HF_FIELD(StratagemSettings, uses);
    HfLiveValue value;
    if (!hf->get_live(mod, type, &delivery, &value) || value.now.number != 0 ||
        !hf->get_live(mod, type, &linked, &value) || value.now.number != HF_STRATAGEM_EAGLE_REARM ||
        !hf->get_live(mod, type, &uses, &value) || value.now.type != HF_TYPE_U32 ||
        !(value.now.number >= 1 && value.now.number <= REARM_MAX_USES))
        return false;
    *base_uses = (uint32_t)value.now.number;
    return value.now.number == *base_uses;
}

/* The mission can already have a usable local avatar even if the spawn callback was missed. */
static bool read_local_avatar(HfMod *mod, uint64_t *peer, uint32_t *avatar)
{
    uintptr_t user = (uintptr_t)hf_global_LocalUser(mod);
    uintptr_t manager = (uintptr_t)hf_global_PlayerManager(mod);
    uint32_t count;
    const HfFn_EntityDescriptor descriptor = hf_fn_EntityDescriptor(mod);
    if (!user || !manager || !descriptor ||
        !read_game(user + offsetof(HfLocalUser, peer), peer, sizeof *peer) || !*peer ||
        !read_game(manager + offsetof(HfPlayerManager, count), &count, sizeof count) || count == 0 || count > 4)
        return false;

    uint32_t network = 0;
    bool matched = false;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t candidate;
        if (!read_game(manager + 0x2c8 + 0x38 * i, &candidate, sizeof candidate)) return false;
        if (candidate != *peer) continue;
        uint32_t state;
        if (matched || !read_game(manager + 0x2e0 + 0x38 * i, &state, sizeof state) || state != 3 ||
            !read_game(manager + 0x3a8 + 0x20 * i, &network, sizeof network) ||
            !network || network == 0x7fffu || network == UINT32_MAX) return false;
        matched = true;
    }
    if (!matched) return false;
    uint32_t entity = hf->entity_of_network(mod, network), actual;
    uint8_t flags;
    if (!entity || entity == 0x7fffu || entity == UINT32_MAX) return false;
    const uintptr_t entry = (uintptr_t)descriptor(entity);
    if (!entry || !read_game(entry + 8, &actual, sizeof actual) || actual != entity ||
        !read_game(entry + 20, &flags, sizeof flags) || (flags & 1u) == 0) return false;
    *avatar = entity;
    return true;
}

static uintptr_t local_entry(HfMod *mod)
{
    uintptr_t user = (uintptr_t)hf_global_LocalUser(mod);
    uintptr_t history = (uintptr_t)hf_global_PlayerHistory(mod);
    uint32_t count;
    uint64_t peer;
    if (!user || !history ||
        !read_game(user + offsetof(HfLocalUser, peer), &peer, sizeof peer) || peer != landed_peer ||
        !read_game(history + offsetof(HfPlayerHistory, count), &count, sizeof count) ||
        count == 0 || count > HISTORY_MAX)
        return 0;

    uintptr_t match = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uintptr_t entry = history + i * ENTRY_SIZE;
        uint64_t candidate;
        if (!read_game(entry, &candidate, sizeof candidate)) return 0;
        if (candidate == peer) {
            if (match) return 0;
            match = entry;
        }
    }
    return match;
}

static bool read_slots(uintptr_t loadout, GameSlot *slots, uint32_t *count)
{
    return read_game(loadout + SLOT_COUNT, count, sizeof *count) &&
           *count > 0 && *count <= REARM_MAX_SLOTS &&
           read_game(loadout + SLOT_ARRAY, slots, *count * sizeof *slots);
}

static bool capture(HfMod *mod, MssStratagemSlotsV1 pager, uint64_t clock, Snapshot *snapshot)
{
    snapshot->entry = local_entry(mod);
    if (!snapshot->entry ||
        !read_slots(snapshot->entry + ACTIVE_LOADOUT, snapshot->slots, &snapshot->count))
        return false;
    if (pager) {
        MssStratagemScan scan = {0};
        if (pager(landed_peer, snapshot->entry + ACTIVE_LOADOUT, clock, &scan, NULL, 0) != 1 || scan.count > MSS_STRATAGEM_MAX)
            return false;
        snapshot->vanilla_rearm = scan.vanilla_eagle_rearm != 0;
        for (uint32_t i = 0; i < scan.count; ++i) {
            const MssStratagemSlot *slot = &scan.slots[i];
            if (!(slot->flags & MSS_SLOT_EAGLE) || !is_eagle_type(slot->type)) continue;
            uint32_t uses;
            if (snapshot->eagles.count == REARM_MAX_SLOTS || !definition_uses(mod, slot->type, &uses) || slot->uses > REARM_MAX_USES ||
                slot->initial_uses > REARM_MAX_USES) return false;
            if (slot->initial_uses > uses) uses = slot->initial_uses;
            snapshot->eagles.slots[snapshot->eagles.count++] = (RearmSlot){slot->key, slot->type, slot->uses, uses};
        }
        return true;
    }
    for (uint32_t i = 0; i < snapshot->count; ++i) {
        const GameSlot *slot = &snapshot->slots[i];
        if (slot->type == HF_STRATAGEM_EAGLE_REARM && slot->cooldown_end > clock && slot->cooldown_end != UINT64_MAX)
            snapshot->vanilla_rearm = true;
        if (!is_eagle_type(slot->type)) continue;
        uint32_t uses;
        if (!definition_uses(mod, slot->type, &uses) || slot->charges > REARM_MAX_USES) return false;
        snapshot->eagles.slots[snapshot->eagles.count++] = (RearmSlot){i, slot->type, slot->charges, uses};
    }
    return true;
}

static bool same_snapshot(const Snapshot *a, const Snapshot *b)
{
    if (a->entry != b->entry || a->count != b->count || a->eagles.count != b->eagles.count ||
        b->vanilla_rearm) return false;
    for (uint32_t i = 0; i < a->count; ++i) {
        if (a->slots[i].type != b->slots[i].type) return false;
    }
    for (uint32_t i = 0; i < a->eagles.count; ++i) {
        const RearmSlot *before = &a->eagles.slots[i], *after = &b->eagles.slots[i];
        if (before->index != after->index || before->type != after->type ||
            before->charges != after->charges || before->base_uses != after->base_uses) return false;
    }
    return true;
}

static bool writable_charge(uintptr_t address)
{
    MEMORY_BASIC_INFORMATION page;
    if ((address % sizeof(LONG)) != 0 ||
        VirtualQuery((const void *)address, &page, sizeof page) != sizeof page ||
        page.State != MEM_COMMIT || page.Type != MEM_PRIVATE || page.Protect != PAGE_READWRITE)
        return false;
    return address - (uintptr_t)page.BaseAddress <= page.RegionSize - sizeof(LONG);
}

static bool charge_matches(const ChargeChange *change, uint32_t expected)
{
    uint32_t words[2];
    return writable_charge(change->address) &&
           read_game(change->address - sizeof(uint32_t), words, sizeof words) &&
           words[0] == change->type && words[1] == expected;
}

static bool replace_charge(const ChargeChange *change, uint32_t expected, uint32_t value)
{
    return charge_matches(change, expected) &&
           InterlockedCompareExchange((volatile LONG *)change->address, (LONG)value,
                                      (LONG)expected) == (LONG)expected;
}

/* This callback owns the transaction on the game thread. Preflight every word
 * before mutating any. On failure undo only the increments still owned by us. */
static unsigned refill(HfMod *mod, MssStratagemSlotsV1 pager, uint64_t clock, Snapshot *snapshot)
{
    Snapshot current = {0};
    if (hf->game_state(mod) != HF_STATE_MISSION || !capture(mod, pager, clock, &current) ||
        !same_snapshot(snapshot, &current))
        return 0;

    if (pager) {
        MssEagleRefill changes[REARM_MAX_SLOTS];
        uint32_t count = 0;
        for (uint32_t i = 0; i < snapshot->eagles.count; ++i) {
            const RearmSlot *slot = &snapshot->eagles.slots[i];
            if (slot->charges < rearm.caps[i])
                changes[count++] = (MssEagleRefill){slot->index, slot->type, slot->charges, rearm.caps[i]};
        }
        if (!count) return 0;
        const int applied = pager(landed_peer, snapshot->entry + ACTIVE_LOADOUT, clock, NULL, changes, count);
        if (applied < 0) {
            write_fault = true;
            hf->log(mod, "stage=write-fault paged Eagle transaction failed; attempted rollback");
        }
        if (applied != (int)count) return 0;
        for (uint32_t i = 0; i < snapshot->eagles.count; ++i) {
            RearmSlot *slot = &snapshot->eagles.slots[i];
            if (slot->charges < rearm.caps[i]) ++slot->charges;
        }
        return count;
    }

    uintptr_t copy = snapshot->entry + LOADED_COPY;
    uint32_t copy_count;
    GameSlot mirror[REARM_MAX_SLOTS];
    bool matching_copy = read_slots(copy, mirror, &copy_count) && copy_count == snapshot->count;
    for (uint32_t i = 0; matching_copy && i < copy_count; ++i)
        matching_copy = mirror[i].type == snapshot->slots[i].type;

    ChargeChange changes[2 * REARM_MAX_SLOTS];
    unsigned count = 0, refilled = 0;
    for (uint32_t i = 0; i < snapshot->eagles.count; ++i) {
        const RearmSlot *slot = &snapshot->eagles.slots[i];
        if (slot->charges >= rearm.caps[i]) continue;
        size_t offset = SLOT_ARRAY + slot->index * sizeof(GameSlot) + offsetof(GameSlot, charges);
        changes[count++] = (ChargeChange){snapshot->entry + ACTIVE_LOADOUT + offset, slot->type, slot->charges};
        if (matching_copy && mirror[slot->index].charges == slot->charges)
            changes[count++] = (ChargeChange){copy + offset, slot->type, slot->charges};
        ++refilled;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (!charge_matches(&changes[i], changes[i].before)) return 0;
    }
    unsigned applied = 0;
    for (; applied < count; ++applied) {
        const ChargeChange *change = &changes[applied];
        if (!replace_charge(change, change->before, change->before + 1)) break;
    }
    bool verified = applied == count;
    for (unsigned i = 0; verified && i < count; ++i)
        verified = charge_matches(&changes[i], changes[i].before + 1);
    if (!verified) {
        bool restored = true;
        while (applied) {
            const ChargeChange *change = &changes[--applied];
            if (!replace_charge(change, change->before + 1, change->before)) restored = false;
        }
        write_fault = true;
        hf->log(mod, "stage=write-fault rollback=%s", restored ? "complete" : "conflict");
        return 0;
    }
    for (uint32_t i = 0; i < snapshot->eagles.count; ++i) {
        RearmSlot *slot = &snapshot->eagles.slots[i];
        if (slot->charges < rearm.caps[i]) ++slot->charges;
    }
    return refilled;
}

static int draw_hud(void *user, const HfDraw *draw, const HfInput *input, float dt)
{
    (void)user;
    (void)dt;
    if (input->closing) return 0;
    LONG value = InterlockedCompareExchange(&hud_value, 0, 0);
    if (value == REARM_HUD_HIDDEN) return 1;
    char text[32];
    if (value >= 0) snprintf(text, sizeof text, "飞鹰装填 %d 秒", (int)value);
    else snprintf(text, sizeof text, "%s", value == REARM_HUD_NO_EAGLES ? "未携带飞鹰" : "飞鹰装填 --");
    float x = fmaxf(24.0f, draw->width * 0.0375f);
    float y = draw->height * 0.74f;
    draw->text(x + 1, y + 1, text, 24, HF_FACE_BODY, HF_ALIGN_LEFT, HF_RGBA(12, 15, 18, 255));
    draw->text(x, y, text, 24, HF_FACE_BODY, HF_ALIGN_LEFT, HF_RGBA(238, 243, 235, 255));
    return 1;
}

static void reset_mission(void)
{
    in_mission = paged_sample = write_fault = false;
    landed_peer = last_clock = 0;
    local_avatar = 0;
    current_entry = 0;
    until_sample = 0;
    refill_logs = stage_logs = 0;
    rearm = (RearmState){0};
    InterlockedExchange(&hud_value, REARM_HUD_HIDDEN);
}

static void exit_mission(HfMod *mod, const HfStateEvent *event, void *user)
{
    (void)event;
    (void)user;
    reset_mission();
    if (layout >= 0 && InterlockedCompareExchange(&active, 0, 0))
        status(mod, "stage=waiting for local mission landing");
}

static void player_landed(HfMod *mod, const HfPlayerEvent *event, void *user)
{
    (void)user;
    if (event->local && hf->game_state(mod) == HF_STATE_MISSION) until_sample = 0;
}

static bool has_pager(HfMod *mod)
{
    HfModInfo other = {.size = sizeof other};
    for (uint32_t i = 0; hf->mods(mod, i, &other); ++i) {
        if (other.loaded && other.id && strcmp(other.id, "hariyomari.more-stratagem-slots") == 0)
            return true;
    }
    return false;
}

static void sample_loadout(HfMod *mod, MssStratagemSlotsV1 pager)
{
    uintptr_t clock_object = (uintptr_t)hf_global_Clock(mod);
    uint64_t clock;
    Snapshot snapshot = {0};
    if (!clock_object || !read_game(clock_object + offsetof(HfClock, now), &clock, sizeof clock) ||
        !clock || !capture(mod, pager, clock, &snapshot)) {
        rearm_pause(&rearm);
        InterlockedExchange(&hud_value, REARM_HUD_HIDDEN);
        status(mod, pager ? "stage=waiting local paged Eagle slots" : "stage=waiting local mission loadout or definition unavailable");
        return;
    }
    if (current_entry != snapshot.entry || clock < last_clock || paged_sample != (pager != NULL)) {
        current_entry = snapshot.entry;
        paged_sample = pager != NULL;
        rearm = (RearmState){0};
    }
    last_clock = clock;
    double now = (double)clock / 1000000.0;
    if (snapshot.eagles.count == 0) status(mod, "stage=ready no equipped Eagle stratagems");
    else status(mod, pager ? "stage=ready local Eagle slots across pages" : "stage=ready local mission loadout");
    if (rearm_sample(&rearm, &config, &snapshot.eagles, now, snapshot.vanilla_rearm)) {
        unsigned changed = refill(mod, pager, clock, &snapshot);
        if (changed) {
            rearm_refilled(&rearm, &config, &snapshot.eagles, now);
            if (refill_logs++ < 16) hf->log(mod, "stage=refill slots=%u interval=%ds pages=%s", changed, rearm.interval,
                                         pager ? "yes" : "no");
        } else {
            rearm_pause(&rearm);
            if (refill_logs++ < 16) hf->log(mod, "stage=refill-skipped loadout changed or charge guard refused it");
        }
    }
    InterlockedExchange(&hud_value, write_fault ? REARM_HUD_HIDDEN : rearm_hud(&rearm, &config, now));
}

static void tick(HfMod *mod, float dt, void *user)
{
    (void)user;
    if (!InterlockedCompareExchange(&active, 0, 0) || layout < 0) return;
    if (hf->game_state(mod) != HF_STATE_MISSION) {
        if (in_mission || landed_peer) reset_mission();
        return;
    }
    if (!in_mission) {
        in_mission = true;
        HfSession session = {0};
        hf->session(mod, &session);
        hf->log(mod, "stage=mission role=%u", session.role);
    }
    if (write_fault) {
        status(mod, "stage=off charge transaction failed this mission");
        return;
    }
    if (isfinite(dt) && dt > 0) until_sample -= dt;
    if (until_sample > 0) return;
    until_sample = 0.20;

    if (!layout) {
        layout = image_matches() ? 1 : -1;
        if (layout < 0) {
            status(mod, "stage=off game image or loadout signature mismatch");
            return;
        }
    }
    read_config(mod);
    uint64_t peer;
    uint32_t avatar;
    if (!read_local_avatar(mod, &peer, &avatar)) {
        landed_peer = 0;
        local_avatar = 0;
        current_entry = 0;
        rearm_pause(&rearm);
        InterlockedExchange(&hud_value, REARM_HUD_HIDDEN);
        status(mod, "stage=waiting for active local mission avatar");
        return;
    }
    if (landed_peer != peer || local_avatar != avatar) {
        landed_peer = peer;
        local_avatar = avatar;
        current_entry = 0;
        hf->log(mod, "stage=local-avatar-ready entity=%u", avatar);
    }
    if (!has_pager(mod)) {
        sample_loadout(mod, NULL);
        return;
    }

    HMODULE module = NULL;
    MssStratagemSlotsV1 pager = NULL;
    if (GetModuleHandleExW(0, L"stratagem_slots.dll", &module))
        pager = (MssStratagemSlotsV1)(void *)GetProcAddress(module, "mss_stratagem_slots_v1");
    if (pager) sample_loadout(mod, pager);
    else {
        rearm_pause(&rearm);
        InterlockedExchange(&hud_value, REARM_HUD_HIDDEN);
        status(mod, "stage=waiting for a compatible More Stratagem Slots version");
    }
    if (module) FreeLibrary(module);
}

HF_MOD_EXPORT int hellforge_mod_init(const HfApi *api, HfMod *mod)
{
    if (api->version < 20 || api->size < offsetof(HfApi, screen_show) + sizeof api->screen_show ||
        !api->build_id() || strcmp(api->build_id(), "25480438") != 0)
        return 1;
    hf = api;
    config = rearm_defaults;
    init_config_path();
    read_config(mod);
    if (hf_on_player_spawn(mod, player_landed, NULL, 0) ||
        hf_on_mission_end(mod, exit_mission, NULL, 0) ||
        hf_on_game_thread(mod, tick, NULL)) {
        status(mod, "stage=off SDK callback registration failed");
        return 1;
    }
    const HfScreen screen = {.size = sizeof screen, .name = "飞鹰装填倒计时", .draw = draw_hud};
    int screen_id = hf->add_screen(mod, &screen);
    if (screen_id) hf->screen_show(mod, screen_id, 1);
    else hf->log(mod, "stage=hud unavailable; charge logic active");
    status(mod, "stage=waiting for local mission landing");
    InterlockedExchange(&active, 1);
    return 0;
}
