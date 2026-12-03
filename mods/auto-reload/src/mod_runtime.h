#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <stdbool.h>
#include <string.h>
#include "hellforge_mod.h"
#include "hellforge_functions.h"
#include "hellforge_globals.h"

typedef struct Entity {
    uint64_t resource;
    uint32_t id;
    uint32_t unit;
    uint8_t reserved[4];
    uint8_t flags;
    uint8_t padding[3];
} Entity;

typedef struct InstanceMap {
    uintptr_t entries;
    uint32_t capacity, empty, multiplier;
} InstanceMap;

static inline bool read_data(HfMod *mod, uintptr_t address, void *out, size_t size)
{
    return address >= 0x10000 && HF_API(mod)->read(address, out, size) == 0;
}

static inline bool read_instance(HfMod *mod, uintptr_t address, uint32_t id, uint32_t *out)
{
    InstanceMap map;
    if (!read_data(mod, address, &map, sizeof map) || !map.capacity ||
        map.capacity > 65536 || (map.capacity & (map.capacity - 1)) || id == map.empty)
        return false;
    uint32_t mask = map.capacity - 1;
    uint32_t start = id * map.multiplier;
    for (uint32_t i = 0; i < map.capacity && i < 128; ++i) {
        uint32_t entry[2];
        if (!read_data(mod, map.entries + 8u * ((start + i) & mask), entry, sizeof entry) ||
            entry[0] == map.empty)
            return false;
        if (entry[0] == id) {
            *out = entry[1];
            return entry[1] != UINT32_MAX;
        }
    }
    return false;
}

static inline bool valid_id(uint32_t id)
{
    return id && id != 0x7fffu && id != UINT32_MAX;
}

static inline bool read_entity(HfMod *mod, uint32_t id, Entity *entity)
{
    HfFn_EntityDescriptor descriptor = hf_fn_EntityDescriptor(mod);
    return valid_id(id) && descriptor &&
        read_data(mod, (uintptr_t)descriptor(id), entity, sizeof *entity) && entity->id == id;
}

static inline bool get_local_avatar(HfMod *mod, Entity *avatar)
{
    const HfApi *hf = HF_API(mod);
    uintptr_t manager = (uintptr_t)hf_global_PlayerManager(mod);
    uintptr_t user = (uintptr_t)hf_global_LocalUser(mod);
    uint32_t count;
    uint64_t peer = 0;
    if (!read_data(mod, manager + 0x84, &count, sizeof count) || count < 1 || count > 4)
        return false;
    read_data(mod, user + offsetof(HfLocalUser, peer), &peer, sizeof peer);
    if (!peer && count != 1)
        return false;
    for (uint32_t slot = 0; slot < count; slot++) {
        uint64_t candidate;
        uint32_t state, network;
        if (peer && (!read_data(mod, manager + 0x2c8 + 0x38 * slot, &candidate, sizeof candidate) ||
                     candidate != peer))
            continue;
        return read_data(mod, manager + 0x2e0 + 0x38 * slot, &state, sizeof state) && state == 3 &&
            read_data(mod, manager + 0x3a8 + 0x20 * slot, &network, sizeof network) &&
            valid_id(network) && read_entity(mod, hf->entity_of_network(mod, network), avatar) &&
            (avatar->flags & 1u) != 0;
    }
    return false;
}

static inline bool module_matches(HMODULE module, const uint8_t expected[32], HMODULE bcrypt)
{
    if (!module || !bcrypt)
        return false;
    typedef NTSTATUS (WINAPI *OpenAlgorithm)(BCRYPT_ALG_HANDLE *, LPCWSTR, LPCWSTR, ULONG);
    typedef NTSTATUS (WINAPI *CloseAlgorithm)(BCRYPT_ALG_HANDLE, ULONG);
    typedef NTSTATUS (WINAPI *CreateHash)(BCRYPT_ALG_HANDLE, BCRYPT_HASH_HANDLE *, PUCHAR, ULONG,
                                          PUCHAR, ULONG, ULONG);
    typedef NTSTATUS (WINAPI *DestroyHash)(BCRYPT_HASH_HANDLE);
    typedef NTSTATUS (WINAPI *HashBytes)(BCRYPT_HASH_HANDLE, PUCHAR, ULONG, ULONG);
    OpenAlgorithm open_alg = (OpenAlgorithm)GetProcAddress(bcrypt, "BCryptOpenAlgorithmProvider");
    CloseAlgorithm close_alg = (CloseAlgorithm)GetProcAddress(bcrypt, "BCryptCloseAlgorithmProvider");
    CreateHash create_hash = (CreateHash)GetProcAddress(bcrypt, "BCryptCreateHash");
    DestroyHash destroy_hash = (DestroyHash)GetProcAddress(bcrypt, "BCryptDestroyHash");
    HashBytes hash_data = (HashBytes)GetProcAddress(bcrypt, "BCryptHashData");
    HashBytes finish_hash = (HashBytes)GetProcAddress(bcrypt, "BCryptFinishHash");
    if (!open_alg || !close_alg || !create_hash || !destroy_hash || !hash_data || !finish_hash)
        return false;

    wchar_t path[32768];
    DWORD length = GetModuleFileNameW(module, path, ARRAYSIZE(path));
    if (length == 0 || length >= ARRAYSIZE(path))
        return false;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return false;

    BCRYPT_ALG_HANDLE algorithm = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    uint8_t chunk[64 * 1024], digest[32];
    bool ok = false;
    if (open_alg(&algorithm, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0 ||
        create_hash(algorithm, &hash, NULL, 0, NULL, 0, 0) != 0)
        goto cleanup;
    for (;;) {
        DWORD count;
        if (!ReadFile(file, chunk, sizeof chunk, &count, NULL))
            goto cleanup;
        if (!count)
            break;
        if (hash_data(hash, chunk, count, 0) != 0)
            goto cleanup;
    }
    ok = finish_hash(hash, digest, sizeof digest, 0) == 0 &&
        memcmp(digest, expected, sizeof digest) == 0;

cleanup:
    if (hash)
        destroy_hash(hash);
    if (algorithm)
        close_alg(algorithm, 0);
    CloseHandle(file);
    return ok;
}

static inline bool supported_game_build(HfMod *mod)
{
    static const uint8_t game_hash[32] = {
        0x2e,0x2c,0x3b,0x7c,0x25,0x00,0x64,0x6d,0xad,0xd5,0xf2,0xb4,0xc6,0xe0,0x50,0x4d,
        0xbb,0x7e,0x78,0x96,0x13,0x9f,0x64,0xcd,0xdc,0x0d,0x18,0x13,0xc7,0x18,0xf5,0x1e
    };
    static const uint8_t exe_hash[32] = {
        0xf5,0xfe,0xe0,0x3d,0xcf,0xdb,0x2e,0x55,0x3a,0x47,0x52,0xc2,0x83,0x59,0x09,0x50,
        0xac,0x13,0x31,0x6b,0x37,0x6d,0x81,0x96,0xaa,0x55,0x6f,0xf0,0x40,0x0d,0x5f,0x06
    };
    const HfApi *hf = HF_API(mod);
    HMODULE bcrypt = LoadLibraryExW(L"bcrypt.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    bool ok = bcrypt && module_matches((HMODULE)hf->module_base("game.dll", NULL), game_hash, bcrypt) &&
        module_matches(GetModuleHandleW(NULL), exe_hash, bcrypt);
    if (bcrypt)
        FreeLibrary(bcrypt);
    if (!ok)
        hf->log(mod, "Disabled: SHA-256 checks for game build 25480438 failed.");
    return ok;
}
