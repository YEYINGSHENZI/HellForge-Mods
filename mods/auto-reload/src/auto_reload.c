#include "mod_runtime.h"

enum { TACTICAL_RELOAD = 1 };
enum {
    INPUT_MANAGER_CELL = 0x347CF18, FIRE_DOWN = 0x1C88, BLOCK_ACTION = 0x12FD250,
    MOVE_AXIS = 0x1B6C, ACTION_STRIDE = 0x20, BLOCK_COUNT = 0xA7D34,
    BLOCK_CAPACITY = (0xA9340 - 0xA7D38) / 24, STATIONARY_REQUEST_MS = 160
};
static const uint64_t fire_action = UINT64_C(0x900000002);
static const uint64_t move_actions[] = {
    UINT64_C(0x000000002), UINT64_C(0x100000002), UINT64_C(0x200000002), UINT64_C(0x300000002)
};

typedef struct Ammo {
    uint32_t rounds, chamber, capacity;
    bool per_round, chamber_blocked, heat, stationary;
} Ammo;

typedef struct Tactical {
    uint64_t resource;
    uint32_t limit;
    bool per_round, total;
} Tactical;

static const Tactical tactical_rules[] = {
#include "tactical_rules.inc"
};

static const uint64_t attack_only[] = {
    UINT64_C(0x11c27d3babb38956), UINT64_C(0x9f80d67a12a7e40f),
    UINT64_C(0x2152d5147b0ac418), UINT64_C(0xcd00bdc1149c2928),
    UINT64_C(0x26e40437ea275296), UINT64_C(0x25aa2fd4643cf4ee),
    UINT64_C(0xcc786f6491fe7e65), UINT64_C(0xd54b9505c0f72873),
    UINT64_C(0xe8d5f49ad7780e54)
};

static struct {
    Entity weapon;
    uint32_t avatar;
    float delay, cooldown;
    ULONGLONG stationary_request_until;
    bool was_firing, enabled, pending;
} reload;

static HfFn_EntityDescriptor descriptor;
static HfFn_WeaponReloadRecord reload_record;
static HfFn_WeaponRoundsRecord rounds_record;
static HfFn_WeaponHeatRecord heat_record;
static HfFn_MagazineCapacity magazine_capacity;
static HfFn_WeaponReloadBusy busy;
static HfFn_CanReload can_reload;
static uintptr_t game_base;
typedef SHORT (WINAPI *KeyState)(int key);
typedef HWND (WINAPI *ForegroundWindow)(void);
typedef DWORD (WINAPI *WindowProcess)(HWND window, DWORD *process);
typedef UINT (WINAPI *SendInputFn)(UINT count, LPINPUT input, int size);
typedef UINT (WINAPI *MapKey)(UINT code, UINT type);
typedef void (*BlockAction)(void *input, uint64_t action, uint32_t mode, float seconds);
static KeyState key_state;
static ForegroundWindow foreground;
static WindowProcess window_process;
static SendInputFn send_input;
static BlockAction block_action;
static bool fire_input_verified, move_input_verified;
static wchar_t settings_path[MAX_PATH];
static WORD reload_scancode = 0x13;
static int reload_key = 'R';
static ULONGLONG release_at;
static volatile LONG key_is_down, block_fire_setting = 1, settings_open;

static bool setting_on(volatile LONG *flag)
{
    return InterlockedCompareExchange(flag, 0, 0) != 0;
}

static void load_settings(void)
{
    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", settings_path, ARRAYSIZE(settings_path));
    static const wchar_t suffix[] = L"\\HellForge.AutoReload.ini";
    if (!length || length >= ARRAYSIZE(settings_path) || length + ARRAYSIZE(suffix) > ARRAYSIZE(settings_path)) {
        settings_path[0] = L'\0';
        return;
    }
    memcpy(settings_path + length, suffix, sizeof suffix);
    InterlockedExchange(&block_fire_setting,
        GetPrivateProfileIntW(L"AutoReload", L"BlockFireDuringReload", 1, settings_path) != 0);
    UINT scancode = GetPrivateProfileIntW(L"AutoReload", L"ReloadScanCode", 0x13, settings_path);
    if (scancode > 0 && scancode <= 0x7F)
        reload_scancode = (WORD)scancode;
}

static void settings_opened(void *user, int open)
{
    InterlockedExchange(&settings_open, open != 0);
}

static int draw_settings(void *user, const HfDraw *draw, const HfInput *input, float dt)
{
    if (input->closing)
        return 0;
    const HfMod *owner = user;
    const float x = draw->width * 0.5f - 220.0f;
    const float y = 430.0f;
    const HfColour text = HF_RGBA(246, 246, 242, 255);
    const HfColour yellow = HF_RGBA(249, 222, 100, 255);
    bool selected = setting_on(&block_fire_setting);
    bool hover = input->x >= x + 16 && input->x <= x + 424 && input->y >= y + 62 && input->y <= y + 111;
    if (block_action && hover && (input->released & HF_MOUSE_LEFT)) {
        selected = !selected;
        InterlockedExchange(&block_fire_setting, selected);
        if (settings_path[0] && !WritePrivateProfileStringW(L"AutoReload", L"BlockFireDuringReload",
                                                             selected ? L"1" : L"0", settings_path))
            HF_API(owner)->log((HfMod *)owner, "Could not save the Auto Reload setting.");
    }
    draw->rect(x, y, x + 440, y + 130, HF_RGBA(18, 20, 22, 247), HF_RGBA(125, 127, 128, 255), 1);
    draw->text(x + 20, y + 31, "自动换弹", 29, HF_FACE_TITLE, HF_ALIGN_LEFT, text);
    draw->rect(x + 16, y + 62, x + 424, y + 111, hover ? HF_RGBA(50, 53, 55, 255) : HF_RGBA(31, 34, 36, 255),
               HF_RGBA(90, 93, 95, 255), 1);
    draw->text(x + 29, y + 86, "换弹时禁止开火", 23, HF_FACE_BODY, HF_ALIGN_LEFT, text);
    draw->text(x + 409, y + 86, block_action ? (selected ? "开启" : "关闭") : "不可用", 21, HF_FACE_TITLE,
               HF_ALIGN_RIGHT, block_action && selected ? yellow : HF_RGBA(160, 165, 168, 255));
    return 1;
}

static bool send_reload_key(bool down)
{
    INPUT event = {.type = INPUT_KEYBOARD};
    event.ki.wScan = reload_scancode;
    event.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
    return send_input && send_input(1, &event, sizeof event) == 1;
}

static void release_reload_key(void)
{
    if (InterlockedExchange(&key_is_down, 0) && !send_reload_key(false))
        InterlockedExchange(&key_is_down, 1);
}

static void session_end(HfMod *mod, HfEvent event, void *user)
{
    release_reload_key();
}

static bool game_window_focused(void)
{
    HWND window = foreground();
    DWORD process = 0;
    return window && window_process(window, &process) && process == GetCurrentProcessId();
}

static uintptr_t input_manager(HfMod *mod)
{
    uintptr_t pointer;
    return read_data(mod, game_base + INPUT_MANAGER_CELL, &pointer, sizeof pointer) ? pointer : 0;
}

static bool fire_is_held(HfMod *mod, uintptr_t input)
{
    uint8_t native_down;
    return (key_state(VK_LBUTTON) & 0x8000) != 0 ||
        (fire_input_verified && input && read_data(mod, input + FIRE_DOWN, &native_down, sizeof native_down) && native_down);
}

static bool block_room(HfMod *mod, uintptr_t input, uint32_t actions)
{
    uint32_t block_count;
    return block_action && input && read_data(mod, input + BLOCK_COUNT, &block_count, sizeof block_count) &&
        block_count <= BLOCK_CAPACITY - actions;
}

static void block_reload_fire(HfMod *mod, uintptr_t input)
{
    if (fire_input_verified && setting_on(&block_fire_setting) && block_room(mod, input, 1))
        block_action((void *)input, fire_action, 1, 0.10f);
}

static void block_reload_movement(uintptr_t input)
{
    // Mode 1 clears the action state, including analog axes. This timeout is renewed only while needed.
    for (size_t i = 0; i < ARRAYSIZE(move_actions); ++i)
        block_action((void *)input, move_actions[i], 1, 0.08f);
}

static bool movement_released(HfMod *mod, uintptr_t input)
{
    if (!input) return false;
    for (size_t i = 0; i < ARRAYSIZE(move_actions); ++i) {
        float axis;
        if (!read_data(mod, input + MOVE_AXIS + i * ACTION_STRIDE, &axis, sizeof axis) ||
            !(axis >= -0.05f && axis <= 0.05f)) return false;
    }
    return true;
}

static bool reload_move_rule(HfMod *mod, void *entity, bool *stationary)
{
    const uintptr_t config = entity ? (uintptr_t)reload_record(entity) : 0;
    uint32_t ability;
    uint8_t allow_move;
    if (!config || !read_data(mod, config + offsetof(HfWeaponReload, ability), &ability, sizeof ability) || !ability ||
        !read_data(mod, config + offsetof(HfWeaponReload, allow_move), &allow_move, sizeof allow_move) || allow_move > 1)
        return false;
    *stationary = allow_move == 0;
    return true;
}

static void update_reload_movement(HfMod *mod, uintptr_t input, uint32_t weapon)
{
    bool stationary;
    if (move_input_verified && reload_move_rule(mod, descriptor(weapon), &stationary) && stationary &&
        block_room(mod, input, ARRAYSIZE(move_actions))) block_reload_movement(input);
}

static bool handle_reload_activity(HfMod *mod, uintptr_t input, uint32_t weapon, ULONGLONG now)
{
    const bool active = busy(0, weapon) != 0;
    const bool awaiting_start = !active && now < reload.stationary_request_until;
    if (!awaiting_start) reload.stationary_request_until = 0;
    if (active || awaiting_start) update_reload_movement(mod, input, weapon);
    if (active) {
        reload.pending = false;
        block_reload_fire(mod, input);
    }
    return active || awaiting_start;
}

static bool is_stationary(HfMod *mod, const Entity *avatar)
{
    const uintptr_t motion = (uintptr_t)hf_global_MotionManager(mod);
    uintptr_t descriptors, entity, records;
    uint32_t index, count, id;
    float velocity[3];
    return motion && read_instance(mod, motion + 0x48A0, avatar->id, &index) &&
        read_data(mod, motion + offsetof(HfMotionManager, count), &count, sizeof count) && index < count &&
        read_data(mod, motion + offsetof(HfMotionManager, descriptors), &descriptors, sizeof descriptors) && descriptors &&
        read_data(mod, descriptors + index * sizeof entity, &entity, sizeof entity) && entity &&
        read_data(mod, entity + offsetof(Entity, id), &id, sizeof id) && id == avatar->id &&
        read_data(mod, motion + offsetof(HfMotionManager, records), &records, sizeof records) && records &&
        read_data(mod, records + (size_t)index * 0x84, velocity, sizeof velocity) &&
        velocity[0] * velocity[0] + velocity[1] * velocity[1] + velocity[2] * velocity[2] < 0.04f;
}

static bool get_held_weapon(HfMod *mod, const Entity *avatar, Entity *weapon)
{
    uintptr_t inventory = (uintptr_t)hf_global_InventoryManager(mod);
    uintptr_t wielder = (uintptr_t)hf_global_WielderManager(mod);
    uintptr_t entries, seater;
    uint32_t index, count, inventory_row[8], hand[2];
    if (!read_data(mod, game_base + 0x3326d78, &seater, sizeof seater) || !seater)
        return false;
    if (read_instance(mod, seater + 0x20, avatar->id, &index)) {
        uint8_t changing_seat;
        uint32_t seat[3];
        if (!read_data(mod, seater + 0x10, &count, sizeof count) || index >= count || index >= 256 ||
            !read_data(mod, seater + 0x48, &entries, sizeof entries) || !entries ||
            !read_data(mod, entries + index * 64u, seat, sizeof seat) ||
            !read_data(mod, entries + index * 64u + 0x30, &changing_seat, sizeof changing_seat) ||
            changing_seat || (valid_id(seat[0]) && seat[2]))
            return false;
    }
    if (!read_instance(mod, inventory + 0x28, avatar->id, &index) || index >= 4096 ||
        !read_data(mod, inventory + 0x14, &count, sizeof count) || index >= count ||
        !read_data(mod, inventory + 0x50, &entries, sizeof entries) ||
        !read_data(mod, entries + index * 0x30u, inventory_row, sizeof inventory_row) ||
        !read_instance(mod, wielder + 0x30, avatar->id, &index) || index >= 4096 ||
        !read_data(mod, wielder + 0x60, &entries, sizeof entries) ||
        !read_data(mod, entries + index * 0x1d0u, hand, sizeof hand))
        return false;
    uint32_t selection = inventory_row[7];
    if (selection < 1 || selection > 3 || hand[0] != inventory_row[selection - 1])
        return false;
    uint32_t active = valid_id(hand[1]) ? hand[1] : hand[0];
    return read_entity(mod, active, weapon) && (weapon->flags & 1u);
}

static bool ammo_rows(HfMod *mod, const Entity *weapon, uintptr_t manager, uint32_t map_offset,
                      uint32_t descriptors_offset, uint32_t counters_offset, uint32_t counter_size,
                      uintptr_t expected, uint32_t *index, uintptr_t *counters)
{
    uintptr_t records, instance, base;
    if (!read_instance(mod, manager + map_offset, weapon->id, index) || *index >= 4096 ||
        !read_data(mod, manager + descriptors_offset, &records, sizeof records) ||
        !read_data(mod, records + *index * sizeof instance, &instance, sizeof instance) ||
        instance != expected ||
        !read_data(mod, manager + counters_offset, &base, sizeof base) || !base)
        return false;
    *counters = base + *index * counter_size;
    return true;
}

static bool query_ammo(HfMod *mod, const Entity *weapon, Ammo *out)
{
    HfWeaponReloads *reloads = hf_global_WeaponReloads(mod);
    uint8_t *entity = descriptor(weapon->id);
    uint32_t index;
    bool stationary;
    uintptr_t rows;
    const void *config;
    *out = (Ammo){0};
    if (!reload_move_rule(mod, entity, &stationary) ||
        !read_instance(mod, (uintptr_t)reloads + 0x20, weapon->id, &index))
        return false;

    uintptr_t manager = (uintptr_t)hf_global_WeaponRoundsManager(mod);
    if (ammo_rows(mod, weapon, manager, 0x28, 0x40, 0x50, 24, (uintptr_t)entity, &index, &rows)) {
        uintptr_t live;
        uint32_t counters[6], selected;
        float capacity;
        uint8_t chambered, blocked;
        config = rounds_record(entity);
        if (!config || !read_data(mod, rows, counters, sizeof counters) ||
            !read_data(mod, manager + 0x58, &live, sizeof live) || !live ||
            !read_data(mod, live + index * 20u + 4, &selected, sizeof selected) || selected > 1 ||
            !read_data(mod, live + index * 20u + 0x11, &blocked, sizeof blocked) ||
            !read_data(mod, (uintptr_t)config + 0x68, &chambered, sizeof chambered) || chambered > 1 ||
            !read_data(mod, (uintptr_t)config + 0x48 + 4 * selected, &capacity, sizeof capacity) ||
            !(capacity >= 1.0f && capacity <= 100000.0f) || counters[1 + selected] > (uint32_t)capacity)
            return false;
        *out = (Ammo){counters[1 + selected], chambered && counters[4], (uint32_t)capacity,
                      true, blocked != 0, false, stationary};
        return true;
    }

    manager = (uintptr_t)hf_global_WeaponMagazines(mod);
    if (ammo_rows(mod, weapon, manager, 0x20, 0x38, 0x48, 16, (uintptr_t)entity, &index, &rows)) {
        uint32_t counters[4];
        int32_t capacity = magazine_capacity(NULL, weapon->id);
        if (capacity <= 0 || capacity > 100000 || !read_data(mod, rows, counters, sizeof counters) ||
            counters[0] > (uint32_t)capacity)
            return false;
        *out = (Ammo){counters[0], counters[2] != 0, (uint32_t)capacity, false, false, false, stationary};
        return true;
    }

    manager = (uintptr_t)hf_global_WeaponHeats(mod);
    if (ammo_rows(mod, weapon, manager, 0x28, 0x40, 0x58, 12, (uintptr_t)entity, &index, &rows)) {
        uint8_t overheated, locks_when_hot, manual_reset;
        config = heat_record(entity);
        if (!config || !read_data(mod, rows + 8, &overheated, sizeof overheated) || overheated != 1 ||
            !read_data(mod, (uintptr_t)config + 0x50, &locks_when_hot, sizeof locks_when_hot) ||
            !read_data(mod, (uintptr_t)config + 0x90, &manual_reset, sizeof manual_reset) ||
            locks_when_hot != 1 || manual_reset != 1)
            return false;
        *out = (Ammo){.heat = true, .stationary = stationary};
        return true;
    }
    return false;
}

static bool requires_attack(uint64_t resource)
{
    for (size_t i = 0; i < sizeof attack_only / sizeof attack_only[0]; ++i)
        if (resource == attack_only[i])
            return true;
    return !TACTICAL_RELOAD && resource == UINT64_C(0xa8cffb316f0b5c5f);
}

static bool should_reload(uint64_t resource, const Ammo *ammo)
{
    bool empty = ammo->heat || (ammo->rounds == 0 &&
        (!ammo->chamber || (ammo->per_round && ammo->chamber_blocked)));
    if (empty || !TACTICAL_RELOAD)
        return empty;
    if (resource == UINT64_C(0xa8cffb316f0b5c5f) && ammo->per_round)
        return ammo->rounds == 0 && ammo->chamber == 1;
    for (size_t i = 0; i < sizeof tactical_rules / sizeof tactical_rules[0]; ++i) {
        const Tactical *rule = &tactical_rules[i];
        if (rule->resource != resource || rule->per_round != ammo->per_round)
            continue;
        if (ammo->rounds >= ammo->capacity)
            return false;
        uint32_t count = ammo->rounds + (rule->total ? ammo->chamber : 0);
        return rule->limit && count <= rule->limit;
    }
    return false;
}

static void tick(HfMod *mod, float dt, void *user)
{
    if (!reload.enabled)
        return;
    ULONGLONG now = GetTickCount64();
    if (setting_on(&key_is_down) && now >= release_at)
        release_reload_key();

    Entity avatar, weapon;
    if (setting_on(&settings_open) || HF_API(mod)->game_state(mod) != HF_STATE_MISSION || !game_window_focused() ||
        !get_local_avatar(mod, &avatar) || !get_held_weapon(mod, &avatar, &weapon)) {
        release_reload_key();
        reload.avatar = 0;
        reload.pending = false;
        reload.stationary_request_until = 0;
        reload.was_firing = true;
        return;
    }

    const uintptr_t input = input_manager(mod);
    bool firing = fire_is_held(mod, input);
    bool new_attack = firing && !reload.was_firing;
    reload.was_firing = firing;
    if (avatar.id != reload.avatar || weapon.id != reload.weapon.id ||
        weapon.unit != reload.weapon.unit || weapon.resource != reload.weapon.resource) {
        release_reload_key();
        reload.avatar = avatar.id;
        reload.weapon = weapon;
        reload.pending = false;
        reload.cooldown = 0.0f;
        reload.stationary_request_until = 0;
        new_attack = false;
    }

    if (handle_reload_activity(mod, input, weapon.id, now))
        return;
    if (!(dt > 0.0f && dt < 0.5f))
        return;

    reload.cooldown -= dt;
    Ammo ammo;
    bool on_attack = requires_attack(weapon.resource);
    if (!query_ammo(mod, &weapon, &ammo) || !should_reload(weapon.resource, &ammo) ||
        (firing && !on_attack)) {
        reload.pending = false;
        return;
    }
    if (!reload.pending) {
        if (reload.cooldown > 0.0f || (on_attack && !new_attack))
            return;
        reload.pending = true;
        reload.delay = 0.12f;
        return;
    }
    if (ammo.stationary && (!move_input_verified || !block_room(mod, input, ARRAYSIZE(move_actions)) ||
        !movement_released(mod, input) || !is_stationary(mod, &avatar))) {
        reload.delay = 0.12f;
        return;
    }
    if ((reload.delay -= dt) > 0.0f)
        return;
    HfWeaponReloads *reloads = ammo.stationary && can_reload ? hf_global_WeaponReloads(mod) : NULL;
    if ((!ammo.stationary || !can_reload || (reloads && can_reload(reloads, weapon.id, 0, 0))) &&
        !setting_on(&key_is_down) && !(key_state(reload_key) & 0x8000) && game_window_focused() &&
        send_reload_key(true)) {
        release_at = now + 80;
        InterlockedExchange(&key_is_down, 1);
        if (ammo.stationary) {
            reload.stationary_request_until = now + STATIONARY_REQUEST_MS;
            block_reload_movement(input);
        }
    }
    reload.pending = false;
    reload.cooldown = 0.5f;
}

static void game_loaded(HfMod *mod, HfEvent event, void *user)
{
    const HfApi *hf = HF_API(mod);
    if (!supported_game_build(mod))
        return;
    descriptor = hf_fn_EntityDescriptor(mod);
    reload_record = hf_fn_WeaponReloadRecord(mod);
    rounds_record = hf_fn_WeaponRoundsRecord(mod);
    heat_record = hf_fn_WeaponHeatRecord(mod);
    magazine_capacity = hf_fn_MagazineCapacity(mod);
    busy = hf_fn_WeaponReloadBusy(mod);
    can_reload = hf_fn_CanReload(mod);
    game_base = hf->module_base("game.dll", NULL);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        key_state = (KeyState)GetProcAddress(user32, "GetAsyncKeyState");
        foreground = (ForegroundWindow)GetProcAddress(user32, "GetForegroundWindow");
        window_process = (WindowProcess)GetProcAddress(user32, "GetWindowThreadProcessId");
        send_input = (SendInputFn)GetProcAddress(user32, "SendInput");
        MapKey map_key = (MapKey)GetProcAddress(user32, "MapVirtualKeyW");
        UINT virtual_key = map_key ? map_key(reload_scancode, MAPVK_VSC_TO_VK_EX) : 0;
        if (virtual_key)
            reload_key = (int)virtual_key;
    }
    if (game_base && hf->code_matches(game_base + BLOCK_ACTION,
            "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 56 41 57 48 83 EC 20"))
        block_action = (BlockAction)(game_base + BLOCK_ACTION);
    fire_input_verified = block_action && hf->code_matches(game_base + 0xA45514,
        "49 BD 02 00 00 00 09 00 00 00 49 8B CD E8 5A 06 B4 FF 4C 8B A4 24 80 00 00 00 44 8B C8 49 C1 E1 05 47 38 B4 21 68 1B 00 00");
    move_input_verified = block_action &&
        hf->code_matches(game_base + 0xA8781A, "48 B9 02 00 00 00 02 00 00 00 E8 57 E3 AF FF 44 8B C8 49 C1 E1 05 F3 41 0F 10 84 19 6C 1B 00 00") &&
        hf->code_matches(game_base + 0xA87864, "B9 02 00 00 00 E8 12 E3 AF FF 44 8B C8 49 C1 E1 05 F3 41 0F 10 84 19 6C 1B 00 00") &&
        hf->code_matches(game_base + 0x12FB986, "48 C1 E7 05 0F 57 C0 42 0F 11 04 27 42 0F 11 44 27 10");
    if (!fire_input_verified)
        hf->log(mod, "The game's fire input block could not be verified.");

    if (!descriptor || !reload_record || !rounds_record || !heat_record || !magazine_capacity ||
        !busy || !game_base || !key_state || !foreground || !window_process || !send_input ||
        hf->on(mod, HF_EVENT_SESSION_END, session_end, NULL) || !hf->on_game_thread(mod, tick, NULL)) {
        hf->log(mod, "Auto Reload callback or required SDK function unavailable.");
        return;
    }

    const HfScreen screen = {
        .size = sizeof(HfScreen), .name = "自动换弹设置", .key = VK_F9, .flags = HF_SCREEN_MODAL,
        .user = mod, .draw = draw_settings, .opened = settings_opened
    };
    int screen_id = hf->add_screen(mod, &screen);
    hf->log(mod, "Auto Reload ready: reload scan code %u, fire block %s, stationary movement lock %s, settings screen %s.",
            (unsigned)reload_scancode, fire_input_verified ? "available" : "unavailable",
            move_input_verified ? "available" : "unavailable", screen_id ? "F9" : "unavailable");
    reload.enabled = true;
}

HF_MOD_EXPORT int hellforge_mod_init(const HfApi *hf, HfMod *mod)
{
    if (hf->version < 20)
        return 1;
    load_settings();
    return hf->on(mod, HF_EVENT_GAME_LOADED, game_loaded, NULL);
}
