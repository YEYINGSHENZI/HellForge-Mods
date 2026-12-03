#include "rearm.h"

#include <ctype.h>
#include <math.h>
#include <stddef.h>
#include <string.h>

const RearmConfig rearm_defaults = {1, 150, 30, 10, 1};
const char rearm_default_text[] =
    "# Eagle Auto Rearm. Save this file to apply while the game is running.\r\n"
    "enabled=1\r\n"
    "# 60..300 seconds, in steps of 5. Stock 150, Pit Crew Hazard Pay 120.\r\n"
    "rearm_seconds=150\r\n"
    "# 0.10..0.50 in steps of 0.05.\r\n"
    "rearm_ratio=0.30\r\n"
    "# 5..15 seconds.\r\n"
    "dive_seconds=10\r\n"
    "hud_text=1\r\n";

static const char *skip_space(const char *p, const char *end)
{
    while (p < end && isspace((unsigned char)*p)) ++p;
    return p;
}

/* Parse decimal hundredths independently of the host's locale and binary rounding. */
static int hundredths(const char *p, const char *end)
{
    unsigned whole = 0, fraction = 0, place = 100;
    bool seen_digit = false;
    while (p < end && *p >= '0' && *p <= '9') {
        whole = whole * 10 + (unsigned)(*p++ - '0');
        if (whole > 300) return -1;
        seen_digit = true;
    }
    if (p < end && *p == '.') {
        ++p;
        while (p < end && *p >= '0' && *p <= '9') {
            place /= 10;
            if (!place && *p != '0') return -1;
            fraction += (unsigned)(*p++ - '0') * place;
            seen_digit = true;
        }
    }
    p = skip_space(p, end);
    if (!seen_digit || (p != end && *p != '#' && *p != ';')) return -1;
    return (int)(whole * 100 + fraction);
}

void rearm_parse(RearmConfig *config, const char *text)
{
    const struct {
        const char *key;
        int *value;
        int minimum, maximum, step, scale;
    } options[] = {
        {"enabled", &config->enabled, 0, 100, 100, 100},
        {"rearm_seconds", &config->rearm_seconds, 6000, 30000, 500, 100},
        {"rearm_ratio", &config->ratio_percent, 10, 50, 5, 1},
        {"dive_seconds", &config->dive_seconds, 500, 1500, 100, 100},
        {"hud_text", &config->hud_text, 0, 100, 100, 100}
    };
    if (strncmp(text, "\xEF\xBB\xBF", 3) == 0) text += 3;
    while (*text) {
        const char *end = strchr(text, '\n');
        if (!end) end = text + strlen(text);
        const char *key = skip_space(text, end);
        for (size_t i = 0; i < sizeof options / sizeof options[0]; ++i) {
            size_t length = strlen(options[i].key);
            if ((size_t)(end - key) < length || memcmp(key, options[i].key, length) != 0) continue;
            const char *equal = skip_space(key + length, end);
            if (equal == end || *equal != '=') continue;
            int value = hundredths(skip_space(equal + 1, end), end);
            if (value >= options[i].minimum && value <= options[i].maximum && value % options[i].step == 0)
                *options[i].value = value / options[i].scale;
            break;
        }
        text = *end ? end + 1 : end;
    }
}

int rearm_interval(const RearmConfig *config)
{
    return (config->rearm_seconds * config->ratio_percent + 50) / 100 + config->dive_seconds;
}

void rearm_pause(RearmState *state)
{
    state->deadline = 0;
}

static bool same_eagles(const RearmLoadout *a, const RearmLoadout *b)
{
    if (a->count != b->count) return false;
    for (uint32_t i = 0; i < a->count; ++i) {
        if (a->slots[i].type != b->slots[i].type || a->slots[i].base_uses != b->slots[i].base_uses)
            return false;
    }
    return true;
}

bool rearm_sample(RearmState *state, const RearmConfig *config, const RearmLoadout *loadout,
                  double now, bool pending_vanilla_rearm)
{
    bool same = same_eagles(&state->previous, loadout);
    bool used = false, all_empty = true, below_cap = false;
    for (uint32_t i = 0; i < loadout->count; ++i) {
        const RearmSlot *slot = &loadout->slots[i];
        uint32_t cap = same ? state->caps[i] : slot->base_uses;
        if (cap < slot->charges) cap = slot->charges;
        state->caps[i] = cap;
        used = used || (same && slot->charges < state->previous.slots[i].charges);
        all_empty = all_empty && slot->charges == 0;
        below_cap = below_cap || slot->charges < cap;
    }
    state->previous = *loadout;

    int interval = rearm_interval(config);
    if (!same || interval != state->interval) rearm_pause(state);
    state->interval = interval;
    if (!config->enabled || all_empty || !below_cap || pending_vanilla_rearm) {
        rearm_pause(state);
        return false;
    }
    if (used || state->deadline == 0) state->deadline = now + interval;
    return now >= state->deadline;
}

void rearm_refilled(RearmState *state, const RearmConfig *config, const RearmLoadout *loadout,
                    double now)
{
    rearm_pause(state);
    rearm_sample(state, config, loadout, now, false);
}

int rearm_hud(const RearmState *state, const RearmConfig *config, double now)
{
    if (!config->hud_text) return REARM_HUD_HIDDEN;
    if (!state->previous.count) return REARM_HUD_NO_EAGLES;
    return state->deadline > now ? (int)ceil(state->deadline - now) : REARM_HUD_IDLE;
}
