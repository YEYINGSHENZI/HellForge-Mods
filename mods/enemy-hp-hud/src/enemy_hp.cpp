#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "hellforge_mod.h"
#include "hellforge_functions.h"
#include "hellforge_globals.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <vector>

namespace {
constexpr uint32_t Invalid = 0xffffffffu;
constexpr size_t ZoneCount = 38;
constexpr int MaxPlausibleHp = 10000000;
constexpr double DeathSeconds = 1.5;
constexpr int ViewHeight = 1080;

struct Settings {
    bool autoDamage = true, parts = true, multi = false;
    int minimum = 0, opacity = 100, width = 172, offset = -40;
    float scale = 1.0f, duration = 3.0f;
};

struct Descriptor {
    uint64_t resource;
    uint32_t entity, unit, network, flags;
};
static_assert(sizeof(Descriptor) == 24);

struct Identity {
    Descriptor data{};
    uintptr_t address = 0;
    bool operator==(const Identity& rhs) const {
        return address == rhs.address && data.resource == rhs.data.resource &&
               data.entity == rhs.data.entity && data.unit == rhs.data.unit && data.network == rhs.data.network;
    }
};

struct Health {
    Identity id;
    int hp, max;
    uint64_t creditor;
    uint32_t life;
    std::array<int, ZoneCount> zones;
};

struct Part {
    size_t index = 0;
    int hp = 0, max = 0;
    const char* label = nullptr;
    double hit = 0, expires = 0;
    bool fatal = false, downed = false;
};

struct Spot { uint32_t marker = 0; float radius = 1.0f; };
struct Mark { uint32_t entity = 0; float age = 0; };
struct Target {
    Identity id;
    uint64_t serial = 0;
    int hp = 0, max = 0;
    Spot spot;
    bool manual = false, positioned = false;
    double born = 0, expires = 0, death = 0, lost = 0;
    float x = 0, y = 0;
    std::array<Part, ZoneCount> parts{};
};

struct Card {
    uint64_t serial = 0;
    float x = 0, y = 0, alpha = 0;
    int hp = 0, max = 1;
    bool dead = false;
    uint32_t marker = 0;
    std::array<Part, 3> parts{};
    size_t partCount = 0;
};

struct PartName { uint32_t hash; const char* name; };
constexpr PartName PartNames[] = {
#include "part_names.inc"
};

HfMod* owner = nullptr;
const HfApi* api = nullptr;
uintptr_t game = 0;
HfFn_MainWorld mainWorld = nullptr;
HfFn_UnitAlive unitAlive = nullptr;
HfFn_UnitNumCameras cameraCount = nullptr;
HfFn_UnitNodeWorldPosition positionOf = nullptr;
HfFn_CameraWorldToScreen project = nullptr;
HfFn_HealthSettings healthSettings = nullptr;
using GetCamera = void* (*)(uint32_t, uint32_t);
GetCamera getCamera = nullptr;
uint64_t cameraResource = 0;
int settingsScreen = 0;
std::atomic<int> viewWidth{1920};
std::atomic<bool> settingsOpen{false};
std::mutex sharedMutex;
Settings settings, draft;
Card card;
wchar_t settingsPath[MAX_PATH]{};

// Owned exclusively by the game thread.
uintptr_t world = 0, manager = 0;
uint32_t cameraUnit = Invalid;
uint64_t serial = 0, previousPeer = 0;
double nextSample = 0, nextCamera = 0;
bool baseline = false;
bool projectionReported = false;
Target target;
std::array<Mark, 128> seen{};
std::vector<uintptr_t> pointers, worldUnits;
std::vector<unsigned char> records, extended;
std::vector<Health> previous, sample;

bool readBytes(uintptr_t address, void* output, size_t size) {
    return address >= 0x10000 && api->read(address, output, size) == 0;
}

template<class T> T at(uintptr_t address) {
    T value{};
    readBytes(address, &value, sizeof value);
    return value;
}

template<class T> T field(const unsigned char* base, size_t offset) {
    T value;
    std::memcpy(&value, base + offset, sizeof value);
    return value;
}

double seconds() { return static_cast<double>(GetTickCount64()) / 1000.0; }
float unitRange(float value) { return std::clamp(value, 0.0f, 1.0f); }
bool validHp(int hp) { return hp >= 0 && hp <= MaxPlausibleHp; }

void loadSettings() {
    wchar_t base[MAX_PATH];
    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", base, _countof(base));
    if (!length || length >= _countof(base)) return;
    wchar_t original[MAX_PATH];
    if (swprintf_s(original, L"%ls\\Hd2EnemyHp\\enemy_hp.cfg", base) < 0 ||
        swprintf_s(settingsPath, L"%ls\\HellForge.EnemyHpHud.ini", base) < 0) return;
    auto readFile = [](const wchar_t* path) {
        FILE* file = nullptr;
        if (_wfopen_s(&file, path, L"rt") != 0) return;
        char line[160], key[40];
        float v;
        while (std::fgets(line, sizeof line, file)) {
            if (sscanf_s(line, " %39[a-z_] = %f", key, static_cast<unsigned>(_countof(key)), &v) != 2) continue;
            if (strcmp(key, "auto_damage") == 0 && (v == 0 || v == 1)) settings.autoDamage = v != 0;
            if (strcmp(key, "part_hud") == 0 && (v == 0 || v == 1)) settings.parts = v != 0;
            if (strcmp(key, "multi_parts") == 0 && (v == 0 || v == 1)) settings.multi = v != 0;
            if (strcmp(key, "auto_min_hp") == 0 && (v == 0 || v == 500 || v == 1000)) settings.minimum = static_cast<int>(v);
            if (strcmp(key, "opacity") == 0 && v >= 0 && v <= 100) settings.opacity = static_cast<int>(v);
            if (strcmp(key, "offset") == 0 && v >= -400 && v <= 400) settings.offset = static_cast<int>(v);
            if (strcmp(key, "width") == 0 && v >= 120 && v <= 320) settings.width = static_cast<int>(v);
            if (strcmp(key, "scale") == 0 && v >= 0.5f && v <= 2.0f) settings.scale = v;
            if (strcmp(key, "damage_duration") == 0 && v >= 0.5f && v <= 10.0f) settings.duration = v;
        }
        fclose(file);
    };
    readFile(original);
    readFile(settingsPath);
}

void saveSettings(const Settings& options) {
    wchar_t temporary[MAX_PATH];
    FILE* file = nullptr;
    if (!*settingsPath || swprintf_s(temporary, L"%ls.tmp", settingsPath) < 0 ||
        _wfopen_s(&file, temporary, L"wt") != 0) {
        api->log(owner, "Could not open the HUD settings file.");
        return;
    }
    int written = fprintf(file, "auto_damage=%d\nauto_min_hp=%d\npart_hud=%d\nmulti_parts=%d\n"
        "opacity=%d\nwidth=%d\noffset=%d\nscale=%.2f\ndamage_duration=%.2f\n", options.autoDamage,
        options.minimum, options.parts, options.multi, options.opacity, options.width, options.offset,
        options.scale, options.duration);
    bool closed = fclose(file) == 0;
    if (written < 0 || !closed || !MoveFileExW(temporary, settingsPath, MOVEFILE_REPLACE_EXISTING))
        api->log(owner, "Could not save the HUD settings file.");
}

bool readHealth(uintptr_t object) {
    if (!object) return false;
    auto count = at<uint32_t>(object + offsetof(HfHealthManager, count));
    auto descriptors = at<uintptr_t>(object + offsetof(HfHealthManager, descriptors));
    auto health = at<uintptr_t>(object + offsetof(HfHealthManager, records));
    auto ext = at<uintptr_t>(object + offsetof(HfHealthManager, ext));
    constexpr size_t HealthStride = 0x1b8, ExtStride = 0x1c;
    sample.clear();
    if (count > 4096 || !descriptors || !health) return false;
    if (!count) return true;
    pointers.resize(count);
    records.resize(count * HealthStride);
    extended.resize(count * ExtStride);
    if (!readBytes(descriptors, pointers.data(), pointers.size() * sizeof(pointers[0])) ||
        !readBytes(health, records.data(), records.size())) return false;
    const bool haveExtended = readBytes(ext, extended.data(), extended.size());
    sample.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        Health row{};
        row.id.address = pointers[i];
        auto& id = row.id.data;
        if (!readBytes(row.id.address, &id, sizeof id) || id.entity == 0 || id.entity == Invalid || id.unit == Invalid) continue;
        const auto* bytes = records.data() + HealthStride * i;
        row.hp = field<int>(bytes, 0x14);
        if (!validHp(std::max(0, row.hp))) continue;
        row.max = haveExtended ? field<int>(extended.data() + ExtStride * i, 0x14) : 0;
        if (!validHp(row.max)) row.max = 0;
        row.life = field<uint32_t>(bytes, 0x19c);
        row.creditor = field<uint64_t>(bytes, 0x38);
        std::memcpy(row.zones.data(), bytes + 0xf8, sizeof row.zones);
        sample.push_back(row);
    }
    if (at<uint32_t>(object + offsetof(HfHealthManager, count)) != count ||
        at<uintptr_t>(object + offsetof(HfHealthManager, descriptors)) != descriptors ||
        at<uintptr_t>(object + offsetof(HfHealthManager, records)) != health) return false;
    std::sort(sample.begin(), sample.end(), [](const Health& a, const Health& b) { return a.id.data.unit < b.id.data.unit; });
    return true;
}

const Health* findUnit(const std::vector<Health>& rows, const Identity& id) {
    auto it = std::lower_bound(rows.begin(), rows.end(), id.data.unit,
        [](const Health& row, uint32_t unit) { return row.id.data.unit < unit; });
    return it != rows.end() && it->id == id ? &*it : nullptr;
}

uintptr_t configuration(const Health& row) {
    Descriptor current{};
    if (!healthSettings || !readBytes(row.id.address, &current, sizeof current) ||
        !(row.id == Identity{current, row.id.address})) return 0;
    return reinterpret_cast<uintptr_t>(healthSettings(reinterpret_cast<void*>(row.id.address)));
}

int maximumHp(const Health& row, int before = 0) {
    int maximum = row.max;
    if (!maximum) maximum = at<int>(configuration(row));
    if (!validHp(maximum)) maximum = 0;
    return std::max({1, maximum, before, row.hp});
}

Spot spottable(uint64_t resource) {
    constexpr uint32_t Component = 0x0a5e53db, Magic = 0x444c444c, Slots = 1386;
    const auto entity = reinterpret_cast<uintptr_t>(hf_global_EntityManager(owner));
    if (!entity) return {};
    const auto index = at<uintptr_t>(entity + offsetof(HfEntityManager, component_tables) + 125 * sizeof(uintptr_t));
    std::array<uint32_t, 8> header{};
    if (!index || !readBytes(index - 32, header.data(), sizeof header) || header[1] != Component || header[2] != Magic ||
        header[3] != 1 || header[4] != Component || header[5] < Slots * 16 || header[5] > 64 * 1024 * 1024) return {};
    struct Entry { uint64_t key; uint32_t row, unused; };
    size_t slot = resource % Slots;
    for (size_t attempt = 0; attempt < Slots; ++attempt, slot = (slot + 1) % Slots) {
        Entry entry = at<Entry>(index + slot * sizeof(Entry));
        if (!entry.key) break;
        if (entry.key != resource) continue;
        size_t offset = Slots * sizeof(Entry) + size_t(entry.row) * 72;
        if (offset + 24 > header[5]) {
            MEMORY_BASIC_INFORMATION range{};
            if (!VirtualQuery(reinterpret_cast<void*>(index), &range, sizeof range) || range.State != MEM_COMMIT ||
                range.Type != MEM_PRIVATE || index != reinterpret_cast<uintptr_t>(range.AllocationBase) + 32 ||
                index + offset + 24 > reinterpret_cast<uintptr_t>(range.BaseAddress) + range.RegionSize) return {};
        }
        unsigned char row[24];
        if (!readBytes(index + offset, row, sizeof row)) return {};
        auto marker = field<uint32_t>(row, 20);
        auto radius = field<float>(row, 4);
        return {marker < 64 ? marker : 0, radius >= 0 && radius <= 100 ? radius : 1.0f};
    }
    return {};
}

void selectTarget(const Health& row, bool manual, Spot spot, double now, int maximum) {
    target = {};
    target.id = row.id;
    target.serial = ++serial;
    target.manual = manual;
    target.spot = spot;
    target.hp = std::max(0, row.hp);
    target.max = maximum;
    target.born = now;
}

uint32_t localAvatar() {
    const auto actors = at<uintptr_t>(game + 0x3326d20);
    if (!actors) return 0;
    const auto count = at<uint32_t>(actors + 0x70);
    if (count > 16) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto desc = at<Descriptor>(at<uintptr_t>(actors + 0x110 + i * sizeof(uintptr_t)));
        if ((desc.flags & 3) == 1 && desc.entity != Invalid) return desc.entity;
    }
    return 0;
}

void readMarks(double now) {
    const uint32_t creator = localAvatar();
    const auto ring = at<uintptr_t>(game + 0x347ce30);
    const auto header = at<std::array<uint32_t, 4>>(ring);
    const uint32_t head = header[2], tail = header[3];
    bool maintained = false;
    size_t newestSlot = seen.size();
    Mark newest{};
    std::array<Mark, 128> live{};
    if (creator && (header[0] & 0xff) == 1 && head < live.size() && tail < live.size()) {
        for (size_t slot = head; slot != tail; slot = (slot + 1) % live.size()) {
            unsigned char bytes[0x24];
            if (!readBytes(ring + 16 + slot * 0x58, bytes, sizeof bytes)) continue;
            const auto kind = field<uint32_t>(bytes, 0), sender = field<uint32_t>(bytes, 0x18);
            const auto entity = field<uint32_t>(bytes, 0x20);
            const float age = field<float>(bytes, 0x14), duration = field<float>(bytes, 0x10);
            if (kind == 0 || kind == 24 || sender != creator || entity == creator || !entity || entity == Invalid ||
                !(age >= 0 && age < duration)) continue;
            live[slot] = {entity, age};
            if (target.manual && target.id.data.entity == entity) maintained = true;
            if (newestSlot == seen.size() || age < newest.age) {
                newest = {entity, age};
                newestSlot = slot;
            }
        }
    }
    if (target.manual && !target.death) {
        if (maintained) { target.expires = now + 0.5; target.lost = 0; }
        else if (!target.lost) target.lost = now;
    }
    if (newestSlot != seen.size() && (seen[newestSlot].entity != newest.entity || newest.age < seen[newestSlot].age - 0.05f)) {
        auto row = std::find_if(sample.begin(), sample.end(), [&](const Health& h) { return h.id.data.entity == newest.entity; });
        if (row != sample.end() && row->life < 2 && row->hp > 0) {
            selectTarget(*row, true, spottable(row->id.data.resource), now, maximumHp(*row));
            target.expires = now + 0.5;
        } else {
            live[newestSlot] = seen[newestSlot]; // Retry a mark whose health descriptor has yet to appear.
        }
    }
    seen = live;
}

void describePart(Part& part, uintptr_t config) {
    part.max = 0;
    part.label = nullptr;
    part.fatal = part.downed = false;
    unsigned char metadata[0xf5];
    if (!config || !readBytes(config + 0x208 + part.index * 0x228, metadata, sizeof metadata)) return;
    const int maximum = field<int>(metadata, 0xe8);
    if (maximum < -1 || maximum > MaxPlausibleHp || metadata[0xf3] > 1 || metadata[0xf4] > 1) return;
    part.max = maximum;
    part.downed = metadata[0xf3] == 1;
    part.fatal = metadata[0xf4] == 1;
    const auto hash = field<uint32_t>(metadata, 0x60);
    auto it = std::lower_bound(std::begin(PartNames), std::end(PartNames), hash,
        [](const PartName& row, uint32_t key) { return row.hash < key; });
    if (it != std::end(PartNames) && it->hash == hash) part.label = it->name;
}

using Hits = std::array<bool, ZoneCount>;
int damageScore(const Health& old, const Health& row, bool partsEnabled, Hits& hits) {
    int score = old.hp > 0 ? std::max(0, old.hp - std::max(0, row.hp)) : 0;
    if (!partsEnabled) return score;
    for (size_t z = 0; z < hits.size(); ++z) {
        const int before = old.zones[z], hp = row.zones[z];
        if (validHp(before) && hp >= 0 && hp < before) {
            hits[z] = true;
            score = std::max(score, before - hp);
        }
    }
    return score;
}

void observeDamage(const Settings& options, uint64_t peer, double now) {
    if ((!options.autoDamage && !target.manual) || !baseline || !peer || peer != previousPeer) return;
    const bool manualLock = target.manual && !target.death && !target.lost;
    const Health* best = nullptr;
    int bestScore = 0, bestMax = 0;
    Hits bestHits{};
    Spot bestSpot{};
    bool preferred = false;
    for (const auto& row : sample) {
        if (row.creditor != peer) continue;
        const bool selected = target.serial && !target.death && row.id == target.id;
        if (manualLock && !selected) continue;
        const Health* old = findUnit(previous, row.id);
        if (!old || old->life >= 2) continue;
        Hits hits{};
        const int score = damageScore(*old, row, options.parts, hits);
        if (!score && row.life != 2) continue;
        if (best && (preferred == selected ? score <= bestScore : preferred)) continue;
        const int maximum = selected ? target.max : maximumHp(row, old->hp);
        if (!manualLock && (!options.autoDamage || maximum < options.minimum)) continue;
        const Spot spot = selected ? target.spot : spottable(row.id.data.resource);
        if (spot.marker < 1 || spot.marker > 4) continue;
        best = &row;
        bestMax = maximum;
        bestScore = score;
        preferred = selected;
        bestHits = hits;
        bestSpot = spot;
    }
    if (!best) return;
    if (!manualLock) {
        if (!preferred || target.manual) selectTarget(*best, false, bestSpot, now, bestMax);
        target.expires = now + options.duration;
    }
    if (!options.parts || bestMax < 775 || best->life == 2) return;
    const auto config = configuration(*best);
    for (size_t z = 0; z < bestHits.size(); ++z) {
        if (!bestHits[z]) continue;
        Part& part = target.parts[z];
        part.index = z;
        part.hp = best->zones[z];
        part.hit = now;
        part.expires = now + options.duration;
        describePart(part, config);
    }
}

void pollHealth(const Settings& options, double now) {
    const auto active = reinterpret_cast<uintptr_t>(hf_global_HealthManager(owner));
    auto local = reinterpret_cast<uintptr_t>(hf_global_LocalUser(owner));
    const uint64_t peer = at<uint64_t>(local + offsetof(HfLocalUser, peer));
    if (active != manager) {
        target = {};
        seen = {};
        baseline = false;
        manager = active;
    }
    if (!readHealth(active)) { baseline = false; return; }
    readMarks(now);
    observeDamage(options, peer, now);
    if (target.serial && !target.death) {
        const Health* row = findUnit(sample, target.id);
        if (!row) target = {};
        else if (row->life == 2) {
            target.hp = 0;
            target.death = now;
        } else {
            target.hp = std::max(0, row->hp);
            target.max = std::max({target.hp, target.max, row->max});
            for (auto& part : target.parts) {
                if (part.expires <= now) continue;
                int hp = row->zones[part.index];
                if (validHp(hp)) part.hp = hp;
                else part.expires = 0;
            }
        }
    }
    previous.swap(sample);
    previousPeer = peer;
    baseline = true;
}

void* findCamera(double now) {
    if (cameraUnit != Invalid && (!unitAlive(cameraUnit) || !cameraCount(cameraUnit))) cameraUnit = Invalid;
    if (cameraUnit == Invalid && now >= nextCamera) {
        nextCamera = now + 0.7;
        const auto count = at<uint32_t>(world + 0x2305b8);
        const auto list = at<uintptr_t>(world + 0x2305c0);
        if (count && count <= 65536) {
            worldUnits.resize(count);
            if (readBytes(list, worldUnits.data(), worldUnits.size() * sizeof(worldUnits[0]))) {
                for (auto unit : worldUnits) {
                    const auto data = at<uintptr_t>(unit + 0x30);
                    if (at<uint64_t>(data) != cameraResource) continue;
                    const auto handle = at<uint32_t>(unit + 8);
                    if (handle && unitAlive(handle) && cameraCount(handle)) { cameraUnit = handle; break; }
                }
            }
        }
    }
    return cameraUnit == Invalid ? nullptr : getCamera(cameraUnit, 0);
}

bool projectTarget(double now) {
    if (!unitAlive(target.id.data.unit)) return false;
    auto camera = findCamera(now);
    if (!camera) return false;
    float point[3];
    if (!readBytes(reinterpret_cast<uintptr_t>(positionOf(target.id.data.unit, 0)), point, sizeof point)) return false;
    point[2] += target.spot.radius * 0.9f;
    // The projector returns unsigned depth. Reject points behind the rendered view with its world pose.
    float pose[16];
    if (!readBytes(world + 0x230920, pose, sizeof pose)) return false;
    float front = 0;
    for (size_t axis = 0; axis < 3; ++axis) front += (point[axis] - pose[12 + axis]) * pose[4 + axis];
    if (!(front > 0.5f)) return false;
    float screen[3];
    const int width = viewWidth.load(std::memory_order_relaxed);
    project(screen, camera, point, width, ViewHeight);
    const float x = screen[0] / static_cast<float>(width), y = 1.0f - screen[1] / ViewHeight;
    if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1)) return false;
    target.x = x;
    target.y = y;
    target.positioned = true;
    if (!projectionReported) {
        api->log(owner, "Enemy HP HUD+: first target projected, HP %d/%d.", target.hp, target.max);
        projectionReported = true;
    }
    return true;
}

Card buildCard(const Settings& options, double now) {
    if (!target.serial) return {};
    if ((!target.death && ((!target.manual && now > target.expires) || (target.lost && now > target.lost + 0.15))) ||
        (target.death && now > target.death + DeathSeconds)) { target = {}; return {}; }
    if ((target.lost && !target.death) || (target.death ? !target.positioned : !projectTarget(now))) return {};
    Card result;
    result.serial = target.serial;
    result.x = target.x;
    result.y = target.y;
    result.hp = target.hp;
    result.max = target.max;
    result.marker = target.spot.marker;
    result.dead = target.death != 0;
    result.alpha = unitRange(static_cast<float>((now - target.born) / 0.12));
    if (result.dead) result.alpha *= unitRange(static_cast<float>((target.death + DeathSeconds - now) / 0.45));
    if (!options.parts || result.dead || result.max < 775) return result;
    std::array<Part, ZoneCount> active;
    size_t count = 0;
    for (const auto& part : target.parts) if (part.expires > now) active[count++] = part;
    std::sort(active.begin(), active.begin() + count, [&](const Part& a, const Part& b) {
        if (options.multi && a.fatal != b.fatal) return a.fatal;
        return a.hit == b.hit ? a.index < b.index : a.hit > b.hit;
    });
    result.partCount = std::min(count, size_t(options.multi ? 3 : 1));
    std::copy_n(active.begin(), result.partCount, result.parts.begin());
    return result;
}

void tick(HfMod* mod, float, void*) {
    const auto activeWorld = api->game_state(mod) == HF_STATE_MISSION ? reinterpret_cast<uintptr_t>(mainWorld()) : 0;
    if (world != activeWorld) {
        world = activeWorld;
        manager = 0;
        cameraUnit = Invalid;
        target = {};
        seen = {};
        baseline = false;
        nextSample = nextCamera = 0;
    }
    Settings options;
    {
        std::lock_guard<std::mutex> lock(sharedMutex);
        options = settings;
    }
    Card next;
    if (world && !settingsOpen.load()) {
        const double now = seconds();
        if (target.serial && !target.manual && (!options.autoDamage || target.max < options.minimum)) target = {};
        if (!options.parts) target.parts = {};
        if (now >= nextSample) {
            nextSample = now + 0.125;
            pollHealth(options, now);
        }
        next = buildCard(options, now);
    } else {
        baseline = false;
    }
    std::lock_guard<std::mutex> lock(sharedMutex);
    card = next;
}

int drawHud(void*, const HfDraw* draw, const HfInput* input, float dt) {
    if (input->closing) return 0;
    viewWidth.store(std::max(1, static_cast<int>(std::lround(draw->width))), std::memory_order_relaxed);
    if (settingsOpen.load()) return 1;
    Card current;
    Settings options;
    {
        std::lock_guard<std::mutex> lock(sharedMutex);
        current = card;
        options = settings;
    }
    if (!current.serial || !options.opacity) return 1;
    const float scale = options.scale;
    const float opacity = current.alpha * static_cast<float>(options.opacity) / 100.0f;
    auto color = [=](int r, int g, int b, int alpha = 255) { return HF_RGBA(r, g, b, std::lround(alpha * opacity)); };
    const auto white = color(240, 240, 226), red = color(235, 76, 62), gold = color(230, 192, 119);
    const auto black = color(12, 13, 15, 235), grey = color(160, 161, 151);
    auto accent = white;
    if (current.marker >= 1 && current.marker <= 4) accent = red;
    if (current.marker == 17 || current.marker == 18) accent = color(255, 213, 0);
    if (current.marker == 16) accent = color(255, 150, 40);
    const float ratio = unitRange(static_cast<float>(current.hp) / current.max);
    static uint64_t lastSerial = 0;
    static float trail = 1, held = 0, lastRatio = 1;
    if (lastSerial != current.serial) { lastSerial = current.serial; trail = lastRatio = ratio; held = 0; }
    if (ratio < lastRatio) held = 0.16f;
    const float frame = std::clamp(dt, 0.0f, 0.1f);
    held = std::max(0.0f, held - frame);
    if (ratio >= trail) trail = ratio;
    else if (held == 0) trail = std::max(ratio, trail - frame * 0.8f);
    lastRatio = ratio;

    char hp[32], percent[16];
    snprintf(hp, sizeof hp, "%d / %d", current.hp, current.max);
    snprintf(percent, sizeof percent, "%ld%%", std::lround(ratio * 100));
    std::array<std::array<char, 96>, 3> labels{};
    std::array<std::array<char, 48>, 3> values{};
    float width = std::max(options.width * scale, draw->text_width(hp, 19 * scale, HF_FACE_TITLE) +
        draw->text_width(percent, 13 * scale, HF_FACE_BODY) + 18 * scale);
    for (size_t i = 0; i < current.partCount; ++i) {
        const Part& part = current.parts[i];
        const char* tag = part.fatal ? "［致命］" : part.downed ? "［损毁］" : "";
        if (part.label) snprintf(labels[i].data(), labels[i].size(), "%s%s", part.label, tag);
        else snprintf(labels[i].data(), labels[i].size(), "部位 %zu%s", part.index + 1, tag);
        if (part.max > 0) snprintf(values[i].data(), values[i].size(), "%d / %d 生命值", part.hp, part.max);
        else snprintf(values[i].data(), values[i].size(), "%d 生命值%s", part.hp, part.max == -1 ? "（共用）" : "");
        width = std::max(width, draw->text_width(labels[i].data(), 13 * scale, HF_FACE_BODY) +
            draw->text_width(values[i].data(), 13 * scale, HF_FACE_BODY) + 12 * scale);
    }
    const float margin = std::min(12 * scale, draw->width * 0.1f);
    width = std::min(width, draw->width - margin * 2);
    const float x = std::clamp(current.x * draw->width - width / 2, margin, std::max(margin, draw->width - (width + margin)));
    const float bottom = (28 + 32 * static_cast<float>(current.partCount)) * scale;
    const float y = std::clamp(current.y * draw->height - options.offset, 24 * scale, draw->height - bottom);
    auto bar = [&](float top, float height, float fill, float delayed, HfColour foreground, HfColour outline) {
        const float edge = scale, inside = std::max(0.0f, width - edge * 2);
        draw->rect(x, top, x + width, top + height, black, outline, edge);
        if (delayed > fill) draw->rect(x + edge, top + edge, x + edge + inside * delayed, top + height - edge,
            color(124, 42, 40, 240), 0, 0);
        if (fill > 0) draw->rect(x + edge, top + edge, x + edge + inside * fill, top + height - edge, foreground, 0, 0);
    };
    if (current.dead) draw->text(x + width / 2, y, "已消灭", 17 * scale, HF_FACE_TITLE, HF_ALIGN_CENTRE, red);
    else {
        draw->text(x, y, hp, 19 * scale, HF_FACE_TITLE, HF_ALIGN_LEFT, white);
        draw->text(x + width, y, percent, 13 * scale, HF_FACE_BODY, HF_ALIGN_RIGHT, grey);
    }
    bar(y + 12 * scale, 7 * scale, ratio, trail, ratio <= 0.25f ? red : white, accent);
    for (size_t i = 0; i < current.partCount; ++i) {
        const Part& part = current.parts[i];
        const float row = y + (33 + 32 * static_cast<float>(i)) * scale;
        const auto tint = part.hp == 0 ? red : gold;
        draw->text(x, row, labels[i].data(), 13 * scale, HF_FACE_BODY, HF_ALIGN_LEFT, tint);
        draw->text(x + width, row, values[i].data(), 13 * scale, HF_FACE_BODY, HF_ALIGN_RIGHT, white);
        if (part.max > 0) bar(row + 10 * scale, 6 * scale, unitRange(static_cast<float>(part.hp) / part.max), 0, tint, grey);
    }
    return 1;
}

void openedSettings(void*, int open) {
    settingsOpen.store(open != 0);
    if (open) {
        std::lock_guard<std::mutex> lock(sharedMutex);
        draft = settings;
    }
}

int drawSettings(void*, const HfDraw* draw, const HfInput* input, float) {
    if (input->closing) return 0;
    const float cx = draw->width / 2, cy = draw->height / 2;
    const float half = std::min(cx * 0.96f, 295.0f);
    const float left = cx - half, right = cx + half, top = cy - 247;
    const auto white = HF_RGBA(240, 240, 226, 255), muted = HF_RGBA(167, 174, 182, 255);
    const auto border = HF_RGBA(78, 91, 102, 255), light = HF_RGBA(229, 197, 100, 255);
    draw->backdrop(0.38f, 0.35f, 0);
    draw->rect(left, top, right, top + 494, HF_RGBA(20, 25, 31, 255), border, 1.5f);
    draw->text(left + 24, top + 34, "敌人血条", 27, HF_FACE_TITLE, HF_ALIGN_LEFT, white);
    auto button = [&](float x0, float x1, float y, const char* title, bool highlight = false) {
        const bool hovered = input->x >= x0 && input->x <= x1 && input->y >= y - 14 && input->y <= y + 14;
        draw->rect(x0, y - 14, x1, y + 14, hovered ? HF_RGBA(61, 73, 86, 255) : HF_RGBA(34, 44, 54, 255),
            highlight ? light : border, 1);
        draw->text((x0 + x1) / 2, y, title, 14, HF_FACE_BODY, HF_ALIGN_CENTRE, highlight ? light : white);
        return hovered && (input->pressed & HF_MOUSE_LEFT);
    };
    float y = top + 82;
    const float value = right - 136;
    auto toggle = [&](const char* label, bool& option, const char* enabled, const char* disabled) {
        draw->text(left + 24, y, label, 16, HF_FACE_BODY, HF_ALIGN_LEFT, white);
        if (button(right - 116, right - 24, y, option ? enabled : disabled)) option = !option;
        y += 39;
    };
    auto adjust = [&](const char* label, const char* current) {
        draw->text(left + 24, y, label, 16, HF_FACE_BODY, HF_ALIGN_LEFT, white);
        draw->text(value + 22, y, current, 15, HF_FACE_TITLE, HF_ALIGN_CENTRE, muted);
        const bool minus = button(value - 54, value - 20, y, "-");
        const bool plus = button(right - 58, right - 24, y, "+");
        y += 39;
        return int(plus) - int(minus);
    };
    char text[32];
    toggle("造成伤害时显示", draft.autoDamage, "开启", "关闭");
    snprintf(text, sizeof text, "%d", draft.minimum);
    draft.minimum = std::clamp(draft.minimum + 500 * adjust("目标血量下限", text), 0, 1000);
    toggle("显示部位血量", draft.parts, "开启", "关闭");
    toggle("部位显示行数", draft.multi, "三行", "一行");
    snprintf(text, sizeof text, "%d%%", draft.opacity);
    draft.opacity = std::clamp(draft.opacity + 5 * adjust("不透明度", text), 0, 100);
    snprintf(text, sizeof text, "%.2f", draft.scale);
    draft.scale = std::clamp(draft.scale + 0.1f * adjust("缩放", text), 0.5f, 2.0f);
    snprintf(text, sizeof text, "%d", draft.width);
    draft.width = std::clamp(draft.width + 4 * adjust("血条宽度", text), 120, 320);
    snprintf(text, sizeof text, "%d", draft.offset);
    draft.offset = std::clamp(draft.offset + 5 * adjust("垂直偏移", text), -400, 400);
    snprintf(text, sizeof text, "%.1f 秒", draft.duration);
    draft.duration = std::clamp(draft.duration + 0.5f * adjust("伤害显示时长", text), 0.5f, 10.0f);
    const bool reset = button(left + 24, left + 111, top + 455, "恢复默认");
    const bool cancel = button(right - 207, right - 126, top + 455, "取消");
    const bool apply = button(right - 109, right - 24, top + 455, "应用", true);
    if (reset) draft = {};
    if (apply) {
        {
            std::lock_guard<std::mutex> lock(sharedMutex);
            settings = draft;
        }
        saveSettings(draft);
    }
    if (apply || cancel) api->screen_show(owner, settingsScreen, 0);
    return 1;
}

void loaded(HfMod* mod, HfEvent, void*) {
    constexpr uintptr_t UnitAliveRva = 0x1feeb0;
    constexpr uintptr_t CameraCountRva = 0x1fc3c0;
    constexpr uintptr_t CameraAtRva = 0x1fc410;
    game = api->module_base("game.dll", nullptr);
    const auto executable = api->module_base("helldivers2.exe", nullptr);
    // The SDK headers describe these unit functions, but some SDK 20 loaders do not map them by name.
    if (!game || !executable || !api->code_matches(executable + UnitAliveRva,
            "48 83 EC 28 E8 07 EA E9 FF 48 85 C0 0F 95 C0 48 83 C4 28 C3") ||
        !api->code_matches(executable + CameraCountRva,
            "48 83 EC 28 E8 F7 14 EA FF 48 8B C8 48 8B 10 48 83 C4 28 48 FF A2 60 01 00 00") ||
        !api->code_matches(executable + CameraAtRva,
            "48 89 5C 24 08 57 48 83 EC 20 8B FA E8 9F 14 EA FF")) {
        api->log(mod, "Enemy HP HUD+: unsupported engine layout; HUD disabled.");
        return;
    }
    mainWorld = hf_fn_MainWorld(mod);
    positionOf = hf_fn_UnitNodeWorldPosition(mod);
    project = hf_fn_CameraWorldToScreen(mod);
    healthSettings = hf_fn_HealthSettings(mod);
    const auto hash = hf_fn_MurmurHash64A(mod);
    if (!mainWorld || !positionOf || !project || !healthSettings || !hash) {
        api->log(mod, "Enemy HP HUD+: required SDK mapping missing; HUD disabled.");
        return;
    }
    constexpr char CameraPath[] = "core/units/camera";
    cameraResource = hash(CameraPath, sizeof CameraPath - 1, 0);
    unitAlive = reinterpret_cast<HfFn_UnitAlive>(executable + UnitAliveRva);
    cameraCount = reinterpret_cast<HfFn_UnitNumCameras>(executable + CameraCountRva);
    getCamera = reinterpret_cast<GetCamera>(executable + CameraAtRva);
    const HfScreen hud{sizeof(HfScreen), "敌人血条", 0, 0, nullptr, drawHud, nullptr, nullptr};
    const int hudScreen = api->add_screen(mod, &hud);
    if (!hudScreen || hf_on_game_thread(mod, tick, nullptr) != 0) {
        api->log(mod, "Enemy HP HUD+: overlay or game-thread callback unavailable.");
        return;
    }
    constexpr uint32_t keys[] = {VK_F7, VK_F6, VK_F8};
    for (const auto key : keys) {
        const HfScreen menu{sizeof(HfScreen), "敌人血条设置", key, HF_SCREEN_MODAL,
            nullptr, drawSettings, openedSettings, nullptr};
        settingsScreen = api->add_screen(mod, &menu);
        if (settingsScreen) {
            char status[96];
            snprintf(status, sizeof status, "Enemy HP HUD+ C++ ready. Settings key: F%u.", key - VK_F1 + 1);
            api->log(mod, status);
            break;
        }
    }
    if (!settingsScreen) api->log(mod, "Enemy HP HUD+ C++ ready. Settings keys are occupied; config file is available.");
    api->screen_show(mod, hudScreen, 1);
}
} // namespace

extern "C" HF_MOD_EXPORT int hellforge_mod_init(const HfApi* hf, HfMod* mod) {
    if (hf->version < 20 || hf->size < offsetof(HfApi, screen_show) + sizeof(hf->screen_show)) return 1;
    owner = mod;
    api = hf;
    loadSettings();
    return hf_on_game_loaded(mod, loaded, nullptr);
}
