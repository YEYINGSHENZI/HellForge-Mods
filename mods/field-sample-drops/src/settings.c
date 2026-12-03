#include "settings.h"
#include "menu_bridge.h"
#include "progress_hud.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum { MAX_DISTANCE = 300, MAX_CONFIG_BYTES = 4096 };

typedef struct {
    bool visible;
    uint64_t counts[FSD_TIERS];
    uint64_t thresholds[FSD_TIERS];
} Progress;

typedef enum { CONFIG_MISSING, CONFIG_READ, CONFIG_ERROR } ConfigRead;

static const Settings defaults = {
    .enabled = true,
    .distance_m = 30,
    .tier_enabled = {true, true, true},
    .base_threshold = {20, 40, 75},
    .scale_by_player_count = false,
    .player_scale_factor = 0.5f,
    .show_ui = true
};
static const char *const tier_keys[FSD_TIERS] = {"tier_1_enabled", "tier_2_enabled", "tier_3_enabled"};
static const char *const threshold_keys[FSD_TIERS] = {"threshold_1", "threshold_2", "threshold_3"};

static HfMod *settings_mod;
static wchar_t config_dir[MAX_PATH];
static wchar_t config_path[MAX_PATH];

/* Menu callbacks edit the draft. The game thread writes and publishes settings. */
static SRWLOCK state_lock = SRWLOCK_INIT;
static Settings current, draft;
static Progress progress;
static bool pending, saving, save_failed;
static atomic_bool menu_ready;

typedef enum { OPTION_TOGGLE, OPTION_INTEGER, OPTION_FACTOR } OptionKind;
typedef struct {
    const char *id, *label;
    OptionKind kind;
    size_t offset;
    double min, max, step;
} Option;

#define ROW(key, name, label, kind, min, max, step) \
    {"field_sample_drops_c." key, label, kind, offsetof(Settings, name), min, max, step}
static const Option options[] = {
    ROW("enabled", enabled, "Enable sample drops", OPTION_TOGGLE, 0, 1, 1),
    ROW("drop_radius_m", distance_m, "Maximum kill distance (m)", OPTION_INTEGER, 1, 300, 1),
    ROW("tier_1_enabled", tier_enabled[FSD_COMMON], "Enable common samples", OPTION_TOGGLE, 0, 1, 1),
    ROW("threshold_1", base_threshold[FSD_COMMON], "Kills per common sample", OPTION_INTEGER, 1, 200, 1),
    ROW("tier_2_enabled", tier_enabled[FSD_RARE], "Enable rare samples", OPTION_TOGGLE, 0, 1, 1),
    ROW("threshold_2", base_threshold[FSD_RARE], "Kills per rare sample", OPTION_INTEGER, 1, 200, 1),
    ROW("tier_3_enabled", tier_enabled[FSD_SUPER], "Enable super samples", OPTION_TOGGLE, 0, 1, 1),
    ROW("threshold_3", base_threshold[FSD_SUPER], "Kills per super sample", OPTION_INTEGER, 1, 200, 1),
    ROW("scale_by_player_count", scale_by_player_count, "Scale thresholds by squad size", OPTION_TOGGLE, 0, 1, 1),
    ROW("player_scale_factor", player_scale_factor, "Threshold increase per extra squadmate", OPTION_FACTOR, 0, 10, 0.05),
    ROW("show_ui", show_ui, "Show progress HUD", OPTION_TOGGLE, 0, 1, 1),
};
#undef ROW
#define OPTION_COUNT (sizeof options / sizeof options[0])

static double option_value(const Settings *settings, const Option *option)
{
    const unsigned char *field = (const unsigned char *)settings + option->offset;
    if (option->kind == OPTION_TOGGLE) {
        bool value;
        memcpy(&value, field, sizeof value);
        return value;
    }
    if (option->kind == OPTION_FACTOR) {
        float value;
        memcpy(&value, field, sizeof value);
        return value;
    }
    uint32_t value;
    memcpy(&value, field, sizeof value);
    return value;
}

static void set_option(Settings *settings, const Option *option, double value)
{
    unsigned char *field = (unsigned char *)settings + option->offset;
    if (option->kind == OPTION_TOGGLE) {
        bool toggle = value != 0.0;
        memcpy(field, &toggle, sizeof toggle);
    } else if (option->kind == OPTION_FACTOR) {
        float factor = (float)value;
        memcpy(field, &factor, sizeof factor);
    } else {
        uint32_t integer = (uint32_t)value;
        memcpy(field, &integer, sizeof integer);
    }
}

static int menu_read(uint32_t index, FsdMenuOption *out)
{
    if (!out || index >= OPTION_COUNT) return 0;
    const Option *option = &options[index];
    AcquireSRWLockShared(&state_lock);
    double value = option_value(pending || saving ? &draft : &current, option);
    ReleaseSRWLockShared(&state_lock);
    *out = (FsdMenuOption){
        .id = option->id, .label = option->label, .slider = option->kind != OPTION_TOGGLE,
        .current = value, .min = option->min, .max = fmax(option->max, value), .step = option->step,
    };
    return 1;
}

static int menu_change(uint32_t index, double value)
{
    if (index >= OPTION_COUNT || !isfinite(value)) return 0;
    const Option *option = &options[index];
    double max = option->max == 200 ? INT32_MAX : option->max;
    if (value < option->min || value > max ||
        (option->kind != OPTION_FACTOR && value != floor(value))) return 0;
    if (option->kind == OPTION_FACTOR) value = (float)value;
    AcquireSRWLockExclusive(&state_lock);
    Settings next = pending || saving ? draft : current;
    if (option_value(&next, option) != value) {
        set_option(&next, option, value);
        draft = next;
        pending = true;
    }
    ReleaseSRWLockExclusive(&state_lock);
    return 1;
}

HF_MOD_EXPORT const FsdMenuApi *field_sample_drops_menu_v1(void)
{
    static const FsdMenuApi api = {
        .size = sizeof api, .version = 1, .count = OPTION_COUNT,
        .name = "FieldSampleDrops", .mod_id = "local.field-sample-drops",
        .read = menu_read, .change = menu_change,
    };
    return atomic_load(&menu_ready) ? &api : NULL;
}

static bool parse_uint(const char *text, uint32_t minimum, uint32_t maximum, uint32_t *out)
{
    if (!*text) return false;
    uint32_t value = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return false;
        uint32_t digit = (uint32_t)(*text - '0');
        if (value > maximum / 10 || (value == maximum / 10 && digit > maximum % 10)) return false;
        value = value * 10 + digit;
    }
    if (value < minimum) return false;
    *out = value;
    return true;
}

static bool parse_factor(const char *text, float *out)
{
    char *end;
    double value = strtod(text, &end);
    if (end == text || *end || !isfinite(value) || value < 0 || value > 10) return false;
    *out = (float)value;
    return true;
}

static char *trim(char *text)
{
    while (isspace((unsigned char)*text)) ++text;
    char *end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) --end;
    *end = '\0';
    return text;
}

static void read_setting(Settings *config, char *line, bool legacy)
{
    char *comment = strpbrk(line, ";#");
    if (comment) *comment = '\0';
    char *value = strchr(line, '=');
    if (!value) return;
    *value++ = '\0';
    const char *key = trim(line);
    value = trim(value);

    uint32_t number;
    for (int tier = 0; tier < FSD_TIERS; ++tier) {
        if (strcmp(key, threshold_keys[tier]) == 0) {
            if (parse_uint(value, 1, INT32_MAX, &number)) config->base_threshold[tier] = number;
            return;
        }
        if (!legacy && strcmp(key, tier_keys[tier]) == 0) {
            if (parse_uint(value, 0, 1, &number)) config->tier_enabled[tier] = number != 0;
            return;
        }
    }

    if (strcmp(key, "drop_radius_m") == 0 && parse_uint(value, 1, MAX_DISTANCE, &number))
        config->distance_m = number;
    else if (strcmp(key, "show_ui") == 0 && parse_uint(value, 0, legacy ? UINT32_MAX : 1, &number))
        config->show_ui = number != 0;
    else if (!legacy && strcmp(key, "enabled") == 0 && parse_uint(value, 0, 1, &number))
        config->enabled = number != 0;
    else if (!legacy && strcmp(key, "scale_by_player_count") == 0 && parse_uint(value, 0, 1, &number))
        config->scale_by_player_count = number != 0;
    else if (!legacy && strcmp(key, "player_scale_factor") == 0)
        parse_factor(value, &config->player_scale_factor);
}

static ConfigRead read_config(const wchar_t *path, Settings *config, bool legacy)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? CONFIG_MISSING : CONFIG_ERROR;
    }

    char text[MAX_CONFIG_BYTES + 1];
    DWORD length = 0;
    BOOL read = ReadFile(file, text, sizeof text, &length, NULL);
    CloseHandle(file);
    if (!read || length >= sizeof text || memchr(text, '\0', length)) return CONFIG_ERROR;
    text[length] = '\0';

    char *line = strncmp(text, "\xef\xbb\xbf", 3) == 0 ? text + 3 : text;
    while (*line) {
        char *end = strchr(line, '\n');
        if (end) *end = '\0';
        read_setting(config, line, legacy);
        if (!end) break;
        line = end + 1;
    }
    return CONFIG_READ;
}

static bool config_paths(wchar_t legacy_path[MAX_PATH])
{
    /* TODO: SDK_GAP no persistent native mod-option store. MODS changes
     * are saved to this per-user file. */
    static const wchar_t parent[] = L"\\CowboyBingus";
    static const wchar_t directory[] = L"\\Helldivers2";
    static const wchar_t filename[] = L"\\FieldSampleDrops-C.ini";
    static const wchar_t legacy[] = L"\\FieldSampleDrops_CONFIG.ini";
    size_t length = GetEnvironmentVariableW(L"LOCALAPPDATA", config_dir, MAX_PATH);
    if (!length || length >= MAX_PATH ||
        length + wcslen(parent) + wcslen(directory) + wcslen(legacy) >= MAX_PATH)
        return false;

    wcscat(config_dir, parent);
    CreateDirectoryW(config_dir, NULL);
    wcscat(config_dir, directory);
    CreateDirectoryW(config_dir, NULL);
    wcscpy(config_path, config_dir);
    wcscat(config_path, filename);
    wcscpy(legacy_path, config_dir);
    wcscat(legacy_path, legacy);
    return true;
}

static bool save_config(const Settings *config, bool replace)
{
    if (!config_path[0]) return false;
    char text[512];
    int length = snprintf(text, sizeof text,
        "enabled=%d\r\ndrop_radius_m=%u\r\n"
        "tier_1_enabled=%d\r\nthreshold_1=%" PRIu32 "\r\n"
        "tier_2_enabled=%d\r\nthreshold_2=%" PRIu32 "\r\n"
        "tier_3_enabled=%d\r\nthreshold_3=%" PRIu32 "\r\n"
        "scale_by_player_count=%d\r\nplayer_scale_factor=%.9g\r\nshow_ui=%d\r\n",
        config->enabled, config->distance_m,
        config->tier_enabled[FSD_COMMON], config->base_threshold[FSD_COMMON],
        config->tier_enabled[FSD_RARE], config->base_threshold[FSD_RARE],
        config->tier_enabled[FSD_SUPER], config->base_threshold[FSD_SUPER],
        config->scale_by_player_count, (double)config->player_scale_factor, config->show_ui);
    if (length <= 0 || (size_t)length >= sizeof text) return false;

    wchar_t temporary[MAX_PATH];
    if (!GetTempFileNameW(config_dir, L"fsd", 0, temporary)) return false;
    HANDLE file = CreateFileW(temporary, GENERIC_WRITE, 0, NULL, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    bool ok = false;
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        ok = WriteFile(file, text, (DWORD)length, &written, NULL) && written == (DWORD)length && FlushFileBuffers(file);
        if (!CloseHandle(file)) ok = false;
    }
    DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
    if (ok && MoveFileExW(temporary, config_path, flags)) return true;
    DeleteFileW(temporary);
    return false;
}

Settings settings_current(void)
{
    AcquireSRWLockShared(&state_lock);
    Settings result = current;
    ReleaseSRWLockShared(&state_lock);
    return result;
}

void settings_progress(bool visible, const uint64_t counts[FSD_TIERS], const uint64_t thresholds[FSD_TIERS])
{
    AcquireSRWLockExclusive(&state_lock);
    progress.visible = visible && counts && thresholds;
    if (progress.visible) {
        memcpy(progress.counts, counts, sizeof progress.counts);
        memcpy(progress.thresholds, thresholds, sizeof progress.thresholds);
    }
    ReleaseSRWLockExclusive(&state_lock);
}

static void save_pending(HfMod *mod, float dt, void *user)
{
    (void)mod;
    (void)dt;
    (void)user;
    AcquireSRWLockExclusive(&state_lock);
    if (!pending) {
        ReleaseSRWLockExclusive(&state_lock);
        return;
    }
    Settings next = draft;
    pending = false;
    saving = true;
    ReleaseSRWLockExclusive(&state_lock);

    bool saved = save_config(&next, true);

    AcquireSRWLockExclusive(&state_lock);
    if (saved) current = next;
    saving = false;
    bool report = !saved && !save_failed;
    save_failed = !saved;
    ReleaseSRWLockExclusive(&state_lock);
    if (report) HF_API(settings_mod)->log(settings_mod, "stage=settings.save-failed");
}

static int draw_progress(void *user, const HfDraw *draw, const HfInput *input, float dt)
{
    (void)user;
    (void)dt;
    if (input->closing) return 0;

    AcquireSRWLockShared(&state_lock);
    Progress snapshot = progress;
    Settings config = current;
    ReleaseSRWLockShared(&state_lock);
    if (!snapshot.visible || !config.enabled || !config.show_ui) return 1;

    draw_sample_progress(draw, snapshot.counts, snapshot.thresholds);
    return 1;
}

bool settings_init(HfMod *mod)
{
    settings_mod = mod;
    const HfApi *api = HF_API(mod);
    Settings boot = defaults;
    bool failed = false;
    wchar_t legacy_path[MAX_PATH];
    if (config_paths(legacy_path)) {
        ConfigRead result = read_config(config_path, &boot, false);
        if (result == CONFIG_MISSING) {
            read_config(legacy_path, &boot, true);
            if (!save_config(&boot, false)) {
                boot = defaults;
                failed = read_config(config_path, &boot, false) != CONFIG_READ;
            }
        } else {
            failed = result == CONFIG_ERROR;
        }
    } else {
        failed = true;
    }

    AcquireSRWLockExclusive(&state_lock);
    current = boot;
    save_failed = failed;
    ReleaseSRWLockExclusive(&state_lock);
    if (failed) api->log(mod, "stage=settings.config-unavailable");

    if (hf_on_game_thread(mod, save_pending, NULL) == 0)
        atomic_store(&menu_ready, true);
    else
        api->log(mod, "stage=settings.menu-save-unavailable");

    if (api->size < offsetof(HfApi, screen_show) + sizeof api->screen_show ||
        !api->add_screen || !api->screen_show) return true;
    const HfScreen hud = {.size = sizeof hud, .name = "FieldSampleDrops progress", .draw = draw_progress};
    int screen = api->add_screen(mod, &hud);
    if (screen) api->screen_show(mod, screen, 1);
    else api->log(mod, "stage=settings.hud-unavailable");
    return true;
}
