#ifndef MSS_STRATAGEM_SLOTS_V1_H
#define MSS_STRATAGEM_SLOTS_V1_H

#include <stdint.h>

#define MSS_STRATAGEM_MAX 68u
#define MSS_EAGLE_MAX_USES 32u
#define MSS_SLOT_VISIBLE 1u
#define MSS_SLOT_PAGED 2u
#define MSS_SLOT_PARKED 4u
#define MSS_SLOT_EAGLE 8u
#define MSS_SLOT_NO_PAGE UINT32_MAX

typedef struct {
    uint32_t key, type, uses, initial_uses;
    uint32_t flags, page; /* Pages are zero-based; MSS_SLOT_NO_PAGE means a shared or parked entry. */
    uint64_t cooldown_end;
} MssStratagemSlot;

typedef struct {
    uint32_t count, vanilla_eagle_rearm;
    MssStratagemSlot slots[MSS_STRATAGEM_MAX];
} MssStratagemScan;

typedef struct {
    uint32_t key, type, expected_uses, limit;
} MssEagleRefill;

/* One entry point for local, game-thread access. With no changes, fills out and returns 1 on success.
 * With changes, out may be null; only local Eagles can be refilled. Returns the number applied, 0 if rejected,
 * or -1 if a write failed. Keys identify entries within the current mission. */
typedef int (*MssStratagemSlotsV1)(uint64_t peer, uintptr_t loadout, uint64_t now, MssStratagemScan* out,
                                   const MssEagleRefill* changes, uint32_t change_count);

#endif
