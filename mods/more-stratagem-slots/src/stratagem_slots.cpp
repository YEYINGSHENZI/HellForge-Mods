/* More Stratagem Slots, four-slot loadout variant (based on 0.2.1).
 * The game builds and edits its original four loadout slots. Preserve existing
 * extra picks in the loadout record, and group the mission pager by category.
 * Game build: 25480438. */
#include <algorithm>
#include <array>
#include <numeric>
#include <string.h>
#include <windows.h>
#include "hellforge_mod.h"
#include "mss_stratagem_slots_v1.h"

#ifdef _MSC_VER
#include <intrin.h>
#define CALLER_ADDRESS() _ReturnAddress()
#else
#define CALLER_ADDRESS() __builtin_return_address(0)
#endif

/* ---- the game -------------------------------------------------------------------------------------------------- */

#define RVA_COMMIT 0x18966A0u
#define RVA_NODE_SET_POSITION 0x14476A0u
#define RVA_NODE_SET_PIVOT 0x144F160u
#define RVA_NODE_SET_ANCHOR 0x144F0D0u
#define RVA_NODE_ADD_CHILD 0x144C5C0u
#define RVA_SPECIAL_MODE 0x11DF110u /* the refresh skips types 77 and 90 while this is true */
#define RVA_STRATAGEM_INFO 0x37CB600u /* StratagemInfo* [type] */
#define RVA_G_STRATAGEM_ROWS 0x348E3FCu /* u32: the info rows the game loaded (149). With mods' stratagems HellForge
                                         * writes the number of types there (the game's 150 and the mods') */
#define RVA_STABLE_TO_TYPE 0x11F2490u
#define RVA_PLAY_SOUND 0x1327F50u     /* (_, sound id) */
/* The game's limit of 16 */
#define RVA_AUGMENT 0xB4EEC0u         /* (record): the game's systems append their entries after the picks (linked
                                         types like Eagle Rearm, mission stratagems...), unchecked */
#define RVA_PROFILE_LOAD 0x17514C0u   /* (record) -> record: fills it from the profile at boot, but only up to 4 slots'
                                       * cost (StratagemInfo+0xBC summed, 0x17521CD) and 16 entries */
#define RVA_PROFILE_KEEP_A 0x11F507Bu   /* the return addresses of the load's two callers that keep the loadout; its */
#define RVA_PROFILE_KEEP_B 0x1754122u   /* other three (0x10853B3, 0x1088CD0, 0x136BCEA) feed the player history */
#define RVA_PROFILE_LOAD_PROFILE 0x17515E6u /* mov r14, [game + RVA_G_PROFILE]; cmp [r14 + 0x3C], dil */
#define RVA_G_PROFILE 0x347CDD8u      /* pointer: the profile; +0x3C a loadout is saved, +0x4C 32 {stable id, uses} */
#define RVA_BROADCAST_COMMIT 0x189D24Du /* LobbyCard_CommitAndBroadcast: lea rcx, [rbx + 0x5B78]; call commit (a local copy
                                         * it then packs into lists of 16, unchecked); returns to RVA_BROADCAST_RETURN */
#define RVA_BROADCAST_RETURN 0x189D259u
#define RVA_LOAD_ASSETS 0x1364C00u    /* PlayerHistory_LoadLoadout(entry, stage, ack, peer, _): requests the packages of
                                       * the entry's list by type, keeps a copy at +0xA28 that the release walks */
#define RVA_ACTIVATE 0x66E6D0u        /* StratagemInput_ActivateMatch(_, peer, {type, slot}, where, _): uses that slot */
#define RVA_RESET 0x66EFD0u           /* PlayerHistory_ResetStratagems(_, peer u32, preset, _): the list's count to 0 */
#define RVA_LIST_OPEN 0x1835630u      /* HudStratagemList_SetOpen(hud, open): the in-mission list (held stratagem key) */
#define RVA_G_HISTORY 0x347CE50u      /* pointer: PlayerHistory, entries of 5776 bytes, their count at +184832 */
#define RVA_LOCAL_PEER_READ 0x189D231u /* mov rax, [game + RVA_G_NETWORK]; ...; mov rcx, [rax + 0xB398] */
#define RVA_G_NETWORK 0x347CEF0u      /* pointer; +0xB398 u64 the local player's id (PlayerHistory entries' +0) */
#define NETWORK_LOCAL_PEER 0xB398u
#define RVA_COPY_LOADOUT 0x1361F40u   /* PlayerHistory_CopyLoadout(_, out, peer) -> out: out[0] = found, out + 8 the
                                       * player's list as a record (the lobby takes the loadouts back after a mission) */
#define RVA_HISTORY 0x13620A0u        /* (_, peer, record, _): copies the record's entries into stack lists of 16,
                                         unchecked; more crash in 0x11E82D0 (ready-up, mission start) */
/* The page label: a text node of the game's own kind under the in-mission list's first row, set up the way the row
 * sets up its name (HudStratagemRow_Init 0x18358D0, at row + 8232) and given text the way the row update does */
#define RVA_LIST_UPDATE 0x1834A10u    /* HudStratagemList_Update(list, float, u32, float): every frame */
#define RVA_TEXT_INIT 0x143D390u      /* (node): a text node (kind 9) */
#define RVA_TEXT_FONT 0x11F7340u      /* (node, style, 1, 1, scale, 0): the list's names are style 3 at 1.0 */
#define RVA_NODE_LAYOUT 0x144E1A0u    /* (node): a text node measures its text (its size, for the pivot) */
#define RVA_TEXT_CHANGED 0x143DE70u   /* (node): its text changed */
#define RVA_TEXT_RELEASE 0x12ED700u   /* (_, cache): frees a text node's cache (node + 272), on a change of text */
#define RVA_NODE_SET_LAYER 0x14491F0u /* (node, u16): the names are 553 */
#define RVA_NODE_SET_ALPHA 0x1448AD0u /* (node, float) */
#define RVA_NODE_SET_COLOR 0x1448690u /* (node, float rgb[3]) */
#define RVA_NODE_SET_VISIBLE 0x14508E0u /* (node, u8): flag 0x10 */

/* Eagles (the game's rule): type 49 is Eagle Rearm, and an Eagle is a type whose linked type (info + 200) is 49. A
 * cooldown starting on an Eagle gives every other Eagle in the list the same end; one starting on Eagle Rearm also
 * refills their uses. */
#define RVA_COOLDOWN 0x135C2C0u       /* PlayerHistory_StartStratagemCooldown(history, peer, slot, set start, seconds) */
#define RVA_COOLDOWN_TABLE 0x135C312u /* lea r13, [the stratagem info table]: HellForge moves the table for stratagem
                                       * mods and patches this lea, so the table is read from it */
#define RVA_COOLDOWN_TIME 0x135C351u  /* mov rax, [game + RVA_G_CLOCK]; mov rcx, [rax + 0x18] */
#define RVA_G_CLOCK 0x3326348u        /* pointer; +0x18 u64 the game's clock in microseconds */
#define RVA_COOLDOWN_SYSTEMS 0xB9A6D0u /* PlayerHistory_SetStratagemCooldown(peer, slot, set start, seconds): the same
                                       * for every PlayerHistory system (a network message, type 28's) */
#define RVA_EAGLES_SPENT 0x66E580u    /* PlayerHistory_AllEagleUsesExhausted(_, player u32) -> 1: no Eagle in the list
                                       * has uses left; an Eagle's use then starts Eagle Rearm by itself */
#define RVA_EAGLES_USED 0x66D650u     /* Loadout_HasSpentEagleUses(_, list) -> 1: an Eagle in the list is below its
                                       * full uses */
#define RVA_ARMED_QUERY 0x69FC60u     /* (list, peer, row) -> 1: a record {+16 peer, +24 row, +1 0} of the system at
                                       * [game + RVA_G_ARMED] names that row; the HUD row then shows state 2. The row
                                       * is a list index (the stratagem in hand, and perhaps thrown), not a type */
#define RVA_G_ARMED 0x3326D98u        /* pointer; +28 u32 count, +96 records of 40 bytes */

/* Parking (see "parking"): what the game asks about a list entry before it shows or takes it */
#define RVA_AVAILABLE 0x66C920u       /* (stratagems, list, row) -> 1: the entry can be used where the player is now (an
                                       * objective's stratagem only in its objective's area, Eagle Rearm only with a
                                       * spent Eagle...). Reads the entry's type and the list's player id (+0x9E8); the
                                       * HUD row hides an entry without it (HudStratagemRow_Update, 0x183764B) and the
                                       * input skips it (0x66C880) */
#define RVA_STRATAGEMS_READ 0x66D8F1u /* mov rsi, [game + RVA_G_STRATAGEMS] */
#define RVA_G_STRATAGEMS 0x33266D0u   /* pointer: what RVA_AVAILABLE takes first */

/* Following the stratagem in hand (see "the stratagem in hand"): where the game keeps a list row past the frame */
#define RVA_HAND_SET 0x6A3560u        /* (_, ball, {type, row, player}): a stratagem goes in hand. Its record (40 bytes,
                                       * at the in-hand system's +96) gets the type +8, the peer +16 and the row +24;
                                       * the record's twin (76 bytes, at the system's +80) the type +0, the row +4 and
                                       * the player's u32 id +8. The row is what RVA_ARMED_QUERY and the input's check
                                       * (0x66D200) compare a list row with */
#define RVA_HAND_SET_TWIN 0x6A35E7u   /* imul rsi, r14, 76; add rsi, [rdi + 80] */
#define RVA_HAND_SET_ROW 0x6A3655u    /* mov rcx, [rdi + 96]; ...; mov eax, [r12 + 4]; mov [rbx + rcx + 24], eax */
#define RVA_HAND_SET_TYPE 0x6A3682u   /* mov rcx, [rdi + 96]; ...; mov eax, [r12]; mov [rbx + rcx + 8], eax */
#define RVA_HAND_SET_FIELDS 0x6A36AEu /* movsd xmm0, [r12]; ...; movsd [rsi], xmm0; mov eax, [r12 + 8]; mov [rsi + 8], eax */
#define RVA_BALL_ENDED 0x66EE10u      /* (_, player u32, {type, row, player}): a thrown stratagem ended without being
                                       * activated. Reads the type of the list's entry `row`, stamps the time on that
                                       * entry (+0x28: the HUD row then shows state 6 for 2 s) and sends the row */

static const struct { uint32_t rva; const char* pattern; const char* name; } kCode[] = {
    { RVA_COMMIT, "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 81 EC 50 0A 00 00 48 8B 05 ?? ?? ?? ?? 48 33", "commit" },
    { RVA_NODE_SET_POSITION, "48 89 5C 24 18 48 89 6C 24 20 48 89 54 24 10 56 57 41 57 48 83 EC 20 F3", "node position" },
    { RVA_NODE_SET_PIVOT, "48 83 EC 28 F3 0F 10 41 2C 4C 8B C9 48 89 54 24 30 0F 2E 44 24 30 7A 10", "node pivot" },
    { RVA_NODE_SET_ANCHOR, "48 83 EC 28 F3 0F 10 41 3C 4C 8B C9 48 89 54 24 30 0F 2E 44 24 30 7A 10", "node anchor" },
    { RVA_NODE_ADD_CHILD, "40 53 48 83 EC 20 4C 8B CA 48 8B D9 48 8B 91 E0 00 00 00 48 85 D2 74 54", "node add child" },
    { RVA_SPECIAL_MODE, "40 53 48 81 EC 50 08 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4", "special mode" },
    { RVA_STABLE_TO_TYPE, "85 C9 74 65 BA 01 00 00 00 4C 8D 0D ?? ?? ?? ?? 44 8B C2 4D 8B D1", "stable id to type" },
    { RVA_PLAY_SOUND, "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B 05 ?? ?? ?? ?? 8B DA", "play sound" },
    { RVA_AUGMENT, "48 89 5C 24 18 55 56 41 56 48 81 EC 60 06 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4", "loadout additions" },
    { RVA_HISTORY, "48 8B C4 48 89 58 08 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 D8 F5 FF FF 48 81 EC 80 0B 00 00",
      "player history" },
    { RVA_PROFILE_LOAD, "48 89 5C 24 18 55 57 41 56 48 8D AC 24 C0 EB FF FF B8 40 15 00 00 E8", "profile loadout load" },
    { RVA_PROFILE_LOAD_PROFILE, "4C 8B 35 EB B7 D2 01 41 38 7E 3C", "profile loadout load's profile" },
    { RVA_BROADCAST_COMMIT, "48 8D 8B 78 5B 00 00 E8 47 94 FF FF 48 8B 93 F0 ED 01 00", "lobby broadcast's commit" },
    { RVA_LOAD_ASSETS, "40 55 56 41 57 48 83 EC 30 48 8B F1 4C 89 4C 24 28 45 84 C0 4C 89 74 24 60 48 8D 0D",
      "player history load" },
    { RVA_ACTIVATE, "40 55 53 41 54 41 55 41 56 48 8D 6C 24 D1 48 81 EC D0 00 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 "
      "89 45 FF 4C 8B 15 56 E7 E0 02", "stratagem activation" },
    { RVA_RESET, "48 89 5C 24 20 48 89 4C 24 08 55 56 57 41 54 41 55 48 83 EC 20 3B 15", "player history reset" },
    { RVA_LIST_OPEN, "48 8B C4 56 57 48 83 EC 68 0F B6 F2 48 8B F9 38 91 10 77 03 00 0F 84", "stratagem list open" },
    { RVA_LOCAL_PEER_READ, "48 8B 05 B8 FC BD 01 48 8D 95 F0 02 00 00 48 8B 88 98 B3 00 00", "local player id" },
    { RVA_COPY_LOADOUT, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 66 0F 6F 05 ?? ?? "
      "?? ?? 48 8D 8A 50 01 00 00 48 8B 35 E0 AE 11 02", "player history copy" },
};
#define CODE_COUNT (sizeof kCode / sizeof kCode[0])

/* The page label's code: without it the pages still work, with no label. */
static const struct { uint32_t rva; const char* pattern; const char* name; } kLabelCode[] = {
    { RVA_LIST_UPDATE, "40 53 55 56 57 41 56 48 81 EC C0 00 00 00 44 3B 05 ?? ?? ?? ?? 41 8B D8", "stratagem list update" },
    { RVA_TEXT_INIT, "48 89 5C 24 08 57 48 83 EC 20 BA 09 00 00 00 48 8B D9 E8 ?? ?? ?? ?? 33 FF C7 83 18 01 00 00 FF FF "
      "FF FF", "text node init" },
    { RVA_TEXT_FONT, "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 41 56 48 83 EC 30 8B F2 4C 8D 35", "text font" },
    { RVA_NODE_LAYOUT, "40 53 48 83 EC 70 48 8B D9 8B 09 8B C1 C1 E8 12 83 E0 0F 83 F8 0B", "node layout" },
    { RVA_TEXT_CHANGED, "48 83 EC 28 8B 91 B8 00 00 00 4C 8B C9 8B C2 83 C8 02 89 81 B8 00 00 00", "text changed" },
    { RVA_TEXT_RELEASE, "4C 8B 0D ?? ?? ?? ?? 41 8B 89 10 80 03 00 85 C9 0F 84", "text cache release" },
    { RVA_NODE_SET_LAYER, "48 83 EC 28 4C 8B C9 66 39 91 BC 00 00 00 75 07 32 C0", "node layer" },
    { RVA_NODE_SET_ALPHA, "40 57 48 83 EC 20 F3 0F 10 41 44 48 8B F9 0F 2E C1", "node alpha" },
    { RVA_NODE_SET_COLOR, "48 89 5C 24 10 48 89 6C 24 18 56 57 41 57 48 83 EC 20 F3 0F 10 41 48 48 8B F2 0F 2E 02",
      "node colour" },
    { RVA_NODE_SET_VISIBLE, "48 83 EC 28 44 8B 01 4C 8B D1 41 8B C0 45 8B C8 83 E0 EF 41 83 C9 10 84 D2", "node visible" },
};
#define LABEL_CODE_COUNT (sizeof kLabelCode / sizeof kLabelCode[0])

/* The Eagles' code: without it the pages still work, and Eagle Rearm reaches only the page shown. */
static const struct { uint32_t rva; const char* pattern; const char* name; } kEagleCode[] = {
    { RVA_COOLDOWN, "40 53 41 54 41 57 48 83 EC 40 48 8B D9 45 8B E0 33 C9 4C 8B FA 44 8B 93 00 D2 02 00",
      "stratagem cooldown" },
    { RVA_COOLDOWN_TABLE, "4C 8D 2D ?? ?? ?? ?? 48 C1 E7 04", "stratagem cooldown's info table" },
    { RVA_COOLDOWN_TIME, "48 8B 05 F0 9F FC 01 48 8B 48 18 48 89 8C 1F D0 01 00 00", "stratagem cooldown's clock" },
    { RVA_COOLDOWN_SYSTEMS, "48 8B C4 44 88 40 18 89 50 10 56 41 54 41 55 48 81 EC C0 00 00 00 48 8B 35",
      "stratagem cooldown (systems)" },
    { RVA_EAGLES_SPENT, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 3B 15",
      "Eagle uses spent" },
    { RVA_EAGLES_USED, "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 41 56 48 83 EC 20 33 DB 48 8B F2 39 9A 88 07 00 00",
      "Eagle uses below full" },
    { RVA_ARMED_QUERY, "48 8B 05 31 71 C8 02 45 33 C9 44 8B 50 1C 45 85 D2 74 2F 4C 8B 58 60", "stratagem in hand by row" },
};
#define EAGLE_CODE_COUNT (sizeof kEagleCode / sizeof kEagleCode[0])

/* Parking's code: without it (or without the label's and the Eagles', which it uses) nothing is parked. */
static const struct { uint32_t rva; const char* pattern; const char* name; } kParkCode[] = {
    { RVA_AVAILABLE, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 EC 70 48 8B 05 ?? ?? "
      "?? ?? 48 33 C4 48 89 44 24 60 41 8B C0 45 33", "stratagem available" },
    { RVA_STRATAGEMS_READ, "48 8B 35 D8 8D CB 02 45 33 F6 3B 15", "stratagem input's system" },
};
#define PARK_CODE_COUNT (sizeof kParkCode / sizeof kParkCode[0])

/* The in-hand record's layout, as the game's setter writes it: without it (or without the Eagles' code, which finds the
 * records) the pages can't follow a stratagem in hand, and are locked while one is being activated instead. */
static const struct { uint32_t rva; const char* pattern; const char* name; } kHandCode[] = {
    { RVA_HAND_SET, "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 56 41 57 48 83 EC 20 48 8B 3D",
      "stratagem in hand" },
    { RVA_HAND_SET_TWIN, "49 6B F6 4C 48 03 77 50 E8", "stratagem in hand's twin record" },
    { RVA_HAND_SET_ROW, "48 8B 4F 60 BA ?? ?? ?? ?? 41 8B 44 24 04 89 44 0B 18", "stratagem in hand's row" },
    { RVA_HAND_SET_TYPE, "48 8B 4F 60 BA ?? ?? ?? ?? 41 8B 04 24 89 44 0B 08", "stratagem in hand's type" },
    { RVA_HAND_SET_FIELDS, "F2 41 0F 10 04 24 48 8B 5C 24 40 48 8B 6C 24 48 48 8B 7C 24 58 F2 0F 11 06 41 8B 44 24 08 89 46 "
      "08", "stratagem in hand's twin fields" },
};
#define HAND_CODE_COUNT (sizeof kHandCode / sizeof kHandCode[0])

/* Without it a thrown stratagem that ends without being activated, after a page change, marks the wrong row for 2 s. */
static const char kBallEndedCode[] = "41 56 48 83 EC 50 3B 15 ?? ?? ?? ?? 4D 8B F0 4C 8B 15 ?? ?? ?? ?? 0F 84 8C 01 00 00 45 "
                                     "8B 4A 60 45 8B 5A 68";

/* The loadout record */
#define LOADOUT_SLOTS 0x188u
#define LOADOUT_SLOT 0x30u
#define LOADOUT_COUNT 0x788u
#define LOADOUT_MAX 32u
#define LOADOUT_SIZE 2544u       /* the screen keeps its records 2544 bytes apart; the commit reads up to +0x9E8 */

/* The profile */
#define PROFILE_HAS_LOADOUT 0x3Cu /* u8: 0 means the game builds the default loadout instead */
#define PROFILE_PAIRS 0x4Cu       /* 32 {u32 stable id, u32 uses}; the game skips a pair whose uses are 0 */
#define PROFILE_PAIR_COUNT 32u

#define STRATAGEM_TYPES 0x96u
#define INFO_FLAGS 128u          /* the refresh shows a type only with bit 2 set here */

#define GAME_SLOTS 4u
/* The game holds the in-mission list in lists of 16, unchecked (research/audit-findings.md), and adds its own entries
 * to the picks (mission stratagems in front, linked ones like Eagle Rearm after). So the list never gets more than 16:
 * past that the picks go in pages that take turns in it (see "pages"). The record holds 32 in all, picks and the
 * game's additions, and nothing in the game checks that: 20 picks leave room for 12 additions (the mission group up to
 * 6, linked types, boosters' and the mission's). */
#define MAX_SLOTS 20u
#define MAX_EXTRA (MAX_SLOTS - GAME_SLOTS)
#define GAME_LIST_MAX 16u        /* entries the game's lists hold: picks plus its own additions */
#define LIST_SPARE 2u            /* rows a page leaves free for what the mission grants later (its appends clamp at 16) */
#define MIN_PAGE 4u              /* fewer picks a page than this: no pages, the guard trims */
#define PARK_FROM 8u             /* this many entries of the game's at ready-up, in a loadout that needs pages: those
                                  * the player can't use yet are parked (see "parking"). A mission of the game's own
                                  * has had 4 or 5; HellForge's level 11 (two missions in one) 11 */
#define PARK_EVERY_MS 100u       /* how often the parked entries are asked about */

/* PlayerHistory: one entry per player, the in-mission list at +56 (the record's layout) */
#define HISTORY_COUNT 184832u
#define HISTORY_STRIDE 5776u
#define HISTORY_LIST 56u
#define HISTORY_MAX 32u
#define HUD_LIST_OPEN 227088u    /* u8, what SetOpen sets */
#define HUD_ROW0 272u            /* the list's 16 rows (14176 bytes each); row 0 shows entry 0, at the top */

/* UI nodes (the label) */
#define NODE_SIZE_X 12u          /* floats: a node's size */
#define NODE_CONTEXT 248u        /* u64: UI context */
#define NODE_FIRST_CHILD 224u    /* u64; the children are linked by NODE_NEXT, in address order */
#define NODE_NEXT 232u
#define NODE_PARENT 240u
#define TEXT_NODE_SIZE 1152u     /* the row's name node: row + 8232 to row + 9384 */
#define TEXT_CACHE 272u          /* u64 */
#define TEXT_BUFFER 284u         /* UTF-8, 805 bytes; the game writes at most 804 */
#define TEXT_MAX 804u
#define TEXT_STYLE_ROW 3u
#define LAYER_ROW_TEXT 553u

typedef void* (*CommitFn)(uint8_t* panel, uint8_t* loadout);
typedef void (*NodeVec2Fn)(uint8_t* node, uint64_t xy);
typedef uint64_t (*NodeAddChildFn)(uint8_t* parent, uint8_t* child, uint64_t unused);
typedef uint8_t (*SpecialModeFn)(void);
typedef uint32_t (*StableToTypeFn)(uint32_t stable);
#define SOUND_MOVE 3716460101u

typedef void (*PlaySoundFn)(uint64_t unused, uint32_t sound);
typedef void (*AugmentFn)(uint8_t* record);
typedef uint8_t* (*ProfileLoadFn)(uint8_t* record);
typedef void (*LoadAssetsFn)(uint8_t* entry, uint32_t stage, uint8_t ack, uint64_t by, uint32_t extra);
typedef uint64_t (*ActivateFn)(uint64_t unused, uint64_t peer, uint32_t* armed, void* where, uint8_t flag);
typedef uint64_t (*ResetFn)(uint64_t unused, uint32_t peer, uint8_t preset, uint32_t group);
typedef void (*ListOpenFn)(uint8_t* hud, uint8_t open);
typedef uint8_t* (*CopyLoadoutFn)(uint64_t unused, uint8_t* out, uint64_t peer);
typedef void (*ListUpdateFn)(uint8_t* list, float a, uint32_t b, float c);
typedef void (*NodeFn)(uint8_t* node);
typedef void (*TextFontFn)(uint8_t* node, uint32_t style, uint32_t a, uint32_t b, float scale, uint8_t flag);
typedef void (*TextReleaseFn)(uint64_t unused, uint64_t cache);
typedef uint8_t (*NodeSetLayerFn)(uint8_t* node, uint16_t layer);
typedef void (*NodeSetAlphaFn)(uint8_t* node, float alpha);
typedef void (*NodeSetColorFn)(uint8_t* node, const float* rgb);
typedef void (*NodeSetVisibleFn)(uint8_t* node, uint8_t visible);
typedef void (*CooldownFn)(uint8_t* history, uint64_t peer, uint32_t slot, uint8_t set_start, float seconds);
typedef void (*CooldownSystemsFn)(uint64_t peer, uint32_t slot, uint8_t set_start, float seconds);
typedef uint8_t (*EaglesSpentFn)(uint8_t* unused, uint32_t player);
typedef uint8_t (*EaglesUsedFn)(uint8_t* unused, uint8_t* list);
typedef uint8_t (*AvailableFn)(const uint8_t* stratagems, const uint8_t* list, uint32_t row);
typedef void (*BallEndedFn)(uint64_t unused, uint32_t player, uint32_t* ball);

/* ---- state ------------------------------------------------------------------------------------------------------- */

static const HfApi* hf;
static HfMod* self;
static uintptr_t game;
static uint32_t g_saved_slots = 8;

static CommitFn g_commit;
static NodeVec2Fn node_set_position, node_set_pivot, node_set_anchor;
static NodeAddChildFn node_add_child;
static SpecialModeFn special_mode;
static StableToTypeFn stable_to_type;
static PlaySoundFn play_sound;
static AugmentFn g_augment;
static ProfileLoadFn g_profile_load;
static LoadAssetsFn g_load_assets;
static ActivateFn g_activate;
static ResetFn g_reset;
static ListOpenFn g_list_open;
static CopyLoadoutFn g_copy_loadout;
static ListUpdateFn g_list_update;
static NodeFn text_init, node_layout, text_changed;
static TextFontFn text_font;
static TextReleaseFn text_release;
static NodeSetLayerFn node_set_layer;
static NodeSetAlphaFn node_set_alpha;
static NodeSetColorFn node_set_color;
static NodeSetVisibleFn node_set_visible;
static CooldownFn g_cooldown;
static CooldownSystemsFn g_cooldown_systems;
static EaglesSpentFn g_eagles_spent;
static EaglesUsedFn g_eagles_used;
static int g_eagles_ok;           /* the Eagles' code matched and is hooked */
static AvailableFn g_available;
static int g_park_ok;             /* parking's code matched (and the label's hook and the Eagles' are there) */
static int g_activating_local;    /* inside the game's activation of a local player's stratagem */
static uint32_t g_key_prev = 'Q', g_key_next = 'E'; /* virtual-key codes */
static int g_wheel_on = 1;        /* page_wheel: the mouse wheel changes pages too */
static int g_wheel_invert;        /* page_wheel_invert: wheel up is the previous page, not the next */
static int g_page_lock;           /* page_lock: no page change while a stratagem of the page is called in or in hand */
static int g_follow_ok;           /* the in-hand record's code matched (and the Eagles' is there): the pages can follow
                                   * a stratagem in hand */
static BallEndedFn g_ball_ended;
static uint32_t g_local_player;   /* the local player's u32 id, as the in-hand record's twin holds it (0: not seen yet) */
static int g_page_added = 1;      /* page_added: loadout stratagems other mods add to the list go in the pages too */
static int g_page_rearm = 1;      /* page_rearm: Eagle Rearm shows on every page, not only on those that hold an Eagle */
static volatile LONG64 g_list_seen; /* GetTickCount64 when the list's update last saw it open */

/* Log lines per kind, so a session's log shows the first few of each without filling up. */
enum { LOG_COMMIT, LOG_GUARD, LOG_PROFILE, LOG_PAGE, LOG_LABEL, LOG_COPY, LOG_EAGLE,
       LOG_ROWS, LOG_WHEEL, LOG_PARK, LOG_HAND, LOG_HUD, LOG_REARM, LOG_KINDS };
static uint32_t g_logged[LOG_KINDS];
static const uint32_t kLogLimit[LOG_KINDS] = { 40, 40, 16, 500, 24, 6, 40, 600, 12, 120, 600, 200, 120 };
#define LOG_ONCE(kind, ...) do { if (g_logged[kind] < kLogLimit[kind]) { g_logged[kind]++; hf->log(self, __VA_ARGS__); } } while (0)

static uint32_t Get32(const uint8_t* at) { uint32_t v; memcpy(&v, at, 4); return v; }
static void Put32(uint8_t* at, uint32_t v) { memcpy(at, &v, 4); }
static uint64_t Get64(const uint8_t* at) { uint64_t v; memcpy(&v, at, 8); return v; }
static void Put64(uint8_t* at, uint64_t v) { memcpy(at, &v, 8); }

static uint64_t Vec2(float x, float y)
{
    uint32_t bx, by;
    memcpy(&bx, &x, 4);
    memcpy(&by, &y, 4);
    return (uint64_t)by << 32 | bx;
}

/* Would the refresh show this type? (its own filter: a known type with the flag, not 77 or 90 in the special mode) */
static int Shown(uint32_t type)
{
    if (type == 0 || type >= STRATAGEM_TYPES) return 0;
    const uint8_t* info = *(uint8_t* const*)(game + RVA_STRATAGEM_INFO + 8u * type);
    if (info == NULL || (info[INFO_FLAGS] & 2) == 0) return 0;
    if ((type == 77 || type == 90) && special_mode()) return 0;
    return 1;
}

/* The record's shown entries after the first four, the way the refresh counts them: each one's index into the record. */
static uint32_t ExtraEntries(const uint8_t* loadout, uint32_t* index, uint32_t* count_out)
{
    uint32_t count = Get32(loadout + LOADOUT_COUNT), shown = 0, found = 0;
    if (count > LOADOUT_MAX) count = LOADOUT_MAX;
    for (uint32_t j = 0; j < count && found < g_saved_slots - GAME_SLOTS; j++)
    {
        if (!Shown(Get32(loadout + LOADOUT_SLOTS + j * LOADOUT_SLOT))) continue;
        if (shown++ < GAME_SLOTS) continue; /* one of the game's four */
        index[found++] = j;
    }
    if (count_out != NULL) *count_out = count;
    return found;
}

static void* Commit(uint8_t* panel, uint8_t* loadout)
{
    /* The game rewrites the editable slots. Save the previously equipped extras
     * so they can go back into the record after the four editable slots. */
    uint8_t saved_entries[MAX_EXTRA][LOADOUT_SLOT];
    uint32_t index[MAX_EXTRA], saved = 0, before = 0;
    if (loadout != NULL)
    {
        saved = ExtraEntries(loadout, index, &before);
        for (uint32_t k = 0; k < saved; k++)
            memcpy(saved_entries[k], loadout + LOADOUT_SLOTS + index[k] * LOADOUT_SLOT, LOADOUT_SLOT);
    }

    void* result = g_commit(panel, loadout);
    if (loadout == NULL) return result;
    uint32_t count = Get32(loadout + LOADOUT_COUNT), game_count = count;
    if (count > LOADOUT_MAX) return result;

    for (uint32_t k = 0; k < saved && count < g_saved_slots; k++, count++)
        memcpy(loadout + LOADOUT_SLOTS + count * LOADOUT_SLOT, saved_entries[k], LOADOUT_SLOT);
    /* The lobby broadcast commits into a copy of its own first and packs that copy into lists of 16 without a check:
     * the copy gets the first 16 (the card's own record, its second commit, keeps them all). */
    const NT_TIB* tib = (const NT_TIB*)NtCurrentTeb();
    int on_stack = (uintptr_t)loadout >= (uintptr_t)tib->StackLimit && (uintptr_t)loadout < (uintptr_t)tib->StackBase;
    if (count > GAME_LIST_MAX && (on_stack || (uintptr_t)CALLER_ADDRESS() == game + RVA_BROADCAST_RETURN))
    {
        memset(loadout + LOADOUT_SLOTS + GAME_LIST_MAX * LOADOUT_SLOT, 0, (size_t)(count - GAME_LIST_MAX) * LOADOUT_SLOT);
        LOG_ONCE(LOG_GUARD, "lobby broadcast: its copy %p gets the first 16 of %u", (void*)loadout, count);
        count = GAME_LIST_MAX;
    }
    Put32(loadout + LOADOUT_COUNT, count);
    if (count > game_count)
    {
        char list[MAX_EXTRA * 24] = "";
        for (uint32_t j = game_count; j < count; j++)
        {
            char one[24];
            wsprintfA(one, " %u:%u", Get32(loadout + LOADOUT_SLOTS + j * LOADOUT_SLOT),
                      Get32(loadout + LOADOUT_SLOTS + j * LOADOUT_SLOT + 4));
            lstrcatA(list, one);
        }
        LOG_ONCE(LOG_COMMIT, "commit panel %p into %p: %u before, the game wrote %u, %u after restoring extras (type:uses%s)",
                 (void*)panel, (void*)loadout, before, game_count, count, list);
    }
    return result;
}

/* ---- the game's limit of 16 -------------------------------------------------------------------------------------- */

/* The types of a record's entries first..last-1, for the log. */
static void TypeList(const uint8_t* record, uint32_t first, uint32_t last, char* out, size_t size)
{
    out[0] = 0;
    for (uint32_t j = first; j < last && (size_t)lstrlenA(out) + 12 < size; j++)
    {
        char one[12];
        wsprintfA(one, j > first ? " %u" : "%u", Get32(record + LOADOUT_SLOTS + j * LOADOUT_SLOT));
        lstrcatA(out, one);
    }
}

/* ---- pages ------------------------------------------------------------------------------------------------------- */

/* The in-mission list never holds more than 16: the game's own entries (mission stratagems, linked ones like Eagle
 * Rearm, whatever it adds during the mission) stay in it, and the picks take turns in it a page at a time (slots 1..k,
 * then k+1..2k, ...; k = 16 - the game's entries at ready-up). A pick's uses and cooldown live in its own entry, so a
 * pick out of the list keeps them here (its cooldown is an end time: it runs on). The page changes with the keys while
 * the list is open. A stratagem in hand stays in the list through a change (see "the stratagem in hand"); only when it
 * finds no row there does the page change by itself, to the one that holds it. */
#define MAX_ITEMS (MAX_SLOTS + GAME_LIST_MAX)
typedef struct
{
    int active;                   /* a loadout's picks went to the mission and were found again in its record */
    int paged;                    /* its list has been in pages (more than one page, or an entry taken in) */
    uint32_t picks;               /* the loadout's picks: items 0..picks-1 */
    uint32_t items;               /* the picks, then the entries taken in during the mission (page_added) */
    uint32_t per_page, pages, page;
    bool layout_dirty;            /* the live list needs the grouped order applied */
    bool layout_applied;          /* the live list was grouped even if it fits on one page */
    uint32_t display_order[MAX_ITEMS], display_position[MAX_ITEMS]; /* display index <-> stable item index */
    uint32_t in_record;           /* the picks the record went to the mission with (page 1 at ready-up) */
    int checked;                  /* those picks were seen in the local player's list (the record was this player's) */
    uint32_t fixed_types[GAME_LIST_MAX], fixed; /* the game's entries at ready-up: on every page */
    uint8_t fresh[MAX_ITEMS][LOADOUT_SLOT]; /* each item's entry at ready-up (or when it was taken in) */
    uint8_t state[MAX_ITEMS][LOADOUT_SLOT]; /* its entry now (for the items in the list: as of the last page change) */
    uint8_t gone[MAX_ITEMS];      /* left the list during the mission (used up): not put back */
    uint8_t shown[MAX_ITEMS];     /* put in the list by the last page change (or at ready-up) */
    uint8_t held[MAX_ITEMS];      /* ... though not of the page shown: in hand, landing or still being called in (see
                                   * "the stratagem in hand") */
    uint64_t held_until[MAX_ITEMS]; /* GetTickCount64: a held item stays at least until then after it left the hand */
    uint8_t rearm[MAX_ITEMS];     /* spent, and its uses come back when its cooldown ends (see "uses that rearm") */
    /* parking: the game's entries taken out of the record at ready-up, each in the list only while it can be used */
    uint32_t parks;
    uint8_t park_fresh[GAME_LIST_MAX][LOADOUT_SLOT]; /* its entry at ready-up */
    uint8_t park_state[GAME_LIST_MAX][LOADOUT_SLOT]; /* its entry now (in the list: as of the last change) */
    uint8_t park_in[GAME_LIST_MAX];   /* put in the list by the last change */
    uint8_t park_gone[GAME_LIST_MAX]; /* left the list during the mission (used up) */
    uint8_t park_rearm[GAME_LIST_MAX]; /* spent, and its uses come back when its cooldown ends, as a pick's do */
    volatile uint8_t park_want[GAME_LIST_MAX]; /* the game would show it now (ParkAsk, in the HUD list's update) */
} Pager;
static Pager g_pager;
static int g_list_is_open;
static int g_refitting;           /* the page change under way is the update's own (room in the list), not the player's */
static int g_park_refit;          /* ... and only for the parked entries: the page stays as it is */
static volatile LONG g_in_mission; /* Tick saw the mission's state */

static uint32_t EntryType(const uint8_t* list, uint32_t i) { return Get32(list + LOADOUT_SLOTS + i * LOADOUT_SLOT); }

/* The local player's id, as PlayerHistory entries hold it at +0 (0: none). */
static uint64_t LocalPeer(void)
{
    const uint8_t* network = *(const uint8_t* const*)(game + RVA_G_NETWORK);
    return network != NULL ? Get64(network + NETWORK_LOCAL_PEER) : 0;
}

/* The local player's in-mission list (the record layout), or NULL. */
static uint8_t* LocalList(void)
{
    uint8_t* history = *(uint8_t* const*)(game + RVA_G_HISTORY);
    uint64_t peer = LocalPeer();
    if (history == NULL || peer == 0) return NULL;
    uint32_t n = Get32(history + HISTORY_COUNT);
    for (uint32_t i = 0; i < n && i < HISTORY_MAX; i++)
    {
        uint8_t* entry = history + (size_t)i * HISTORY_STRIDE;
        if (Get64(entry) == peer) return entry + HISTORY_LIST;
    }
    return NULL;
}

static uint32_t PageFirst(uint32_t page) { return page * g_pager.per_page; }

static const uint8_t* Info(uint32_t type); /* with the Eagles */

enum class Group { Defensive, Offensive, SupportWeapon, Supply, Other };

static Group GroupOf(const uint8_t* info)
{
    if (info == nullptr) return Group::Other;
    if ((Get32(info + 0x104) & HF_TRAIT_SUPPORT_WEAPON) != 0) return Group::SupportWeapon;
    switch (Get32(info + 0xb8) + 1)
    {
    case HF_CATEGORY_DEFENSIVE: return Group::Defensive;
    case HF_CATEGORY_OFFENSIVE: return Group::Offensive;
    case HF_CATEGORY_SUPPLY: return Group::Supply;
    default: return Group::Other;
    }
}

/* Only this table is sorted. Item indices still identify state, remaining uses and the saved loadout slots. */
static bool OrderItems()
{
    auto* order = g_pager.display_order;
    std::iota(order, order + g_pager.items, 0u);
    std::array<Group, MAX_ITEMS> groups;
    for (uint32_t item = 0; item < g_pager.items; ++item)
        groups[item] = GroupOf(g_eagles_ok ? Info(Get32(g_pager.fresh[item])) : nullptr);
    std::sort(order, order + g_pager.items, [&groups](uint32_t a, uint32_t b) {
        return groups[a] == groups[b] ? a < b : groups[a] < groups[b];
    });
    bool reordered = false;
    for (uint32_t position = 0; position < g_pager.items; ++position)
    {
        g_pager.display_position[order[position]] = position;
        reordered |= order[position] != position;
    }
    return reordered;
}

static uint32_t ItemPage(uint32_t item)
{
    return g_pager.per_page != 0 ? g_pager.display_position[item] / g_pager.per_page : 0;
}

/* A stratagem a player can put in a loadout: a stable id, and the flag the loadout's own refresh shows a type by. The
 * mission's own (Reinforce, Resupply, Eagle Rearm, objective stratagems) are not. */
#define INFO_STABLE 4u
static int Selectable(uint32_t type)
{
    const uint8_t* info = g_eagles_ok ? Info(type) : NULL;
    return info != NULL && Get32(info + INFO_STABLE) != 0 && (Get32(info + INFO_FLAGS) & 2) != 0;
}

/* ---- parking ------------------------------------------------------------------------------------------------------ */

/* A mission with many objectives (HellForge's level 11 is two missions in one) starts with all its objectives'
 * stratagems in the list: 11 of the game's own entries, and so 5 rows for the picks. The game shows and takes such an
 * entry only where it can be used (RVA_AVAILABLE: in its objective's area, mostly), and never adds or removes it. So,
 * from PARK_FROM entries of the game's on, those are parked: taken out of the record at ready-up and kept here with
 * their state, like a pick on another page. The HUD list's update asks the game about each (ParkAsk); one that can be
 * used goes back in the list, after the page's picks (so no pick's row moves), and out again when it can't. They take
 * the rows a page leaves free first (LIST_SPARE); a page gets smaller only when more of them are in at once.
 *
 * Never parked: what a loadout can hold (a level's own stratagem, like level 11's FRV), and the entries the game finds
 * by type by itself or that the player expects on every page: */
static int Parkable(uint32_t type)
{
    switch (type)
    {
    case 124u: /* Reinforce */
    case 123u: /* (its other kind: 0x66A1440 knows both) */
    case 145u: /* SOS Beacon */
    case 33u:  /* Resupply */
    case 128u: /* Upload Discovery */
    case 49u:  /* Eagle Rearm: the game starts it by itself when the Eagles are spent */
        return 0;
    }
    return g_eagles_ok && Info(type) != NULL && !Selectable(type);
}

/* The parked entries that are in the list: each one's row (or -1), by type among the rows not taken, which it takes.
 * Returns how many. */
static uint32_t FindParks(const uint8_t* list, uint32_t n, uint8_t* taken, int* row)
{
    uint32_t in = 0;
    for (uint32_t c = 0; c < g_pager.parks; c++)
    {
        row[c] = -1;
        if (g_pager.park_gone[c]) continue;
        uint32_t type = Get32(g_pager.park_state[c]), i = 0;
        while (i < n && (taken[i] || Get32(list + LOADOUT_SLOTS + i * LOADOUT_SLOT) != type)) i++;
        if (i == n) continue;
        taken[i] = 1;
        row[c] = (int)i;
        in++;
    }
    return in;
}

/* A parked entry that was put in the list and is not there any more was used up, as a pick is. Not when the list was
 * full: then an entry appended since has its row (the game's appends write over row 16), and it is still this mod's to
 * put back, as it was at the last change. */
static int ParkUsedUp(uint32_t c, const int* row, uint32_t n)
{
    return g_pager.park_in[c] && row[c] < 0 && n < GAME_LIST_MAX;
}

/* A parked entry is not where the game would have it now (in the list or out of it). */
static int ParkPending(void)
{
    for (uint32_t c = 0; c < g_pager.parks; c++)
        if (!g_pager.park_gone[c] && (g_pager.park_want[c] != 0) != (g_pager.park_in[c] != 0)) return 1;
    return 0;
}

/* The list against the pages. Its entries are the items in it, the game's own from ready-up, and whatever was added
 * since (by the mission, or by another mod such as P.S.S.). With page_added, an added loadout stratagem is taken into
 * the page order by category; anything else stays on every page. A page is as many items
 * as fit beside the entries that stay, less LIST_SPARE rows left free for the next addition, so the pages are counted
 * again from the list as it is now. Returns the page's items in the list (not those held from another page, which are
 * in the rows the page leaves free). */
static uint32_t FitPages(const uint8_t* list)
{
    uint32_t n = Get32(list + LOADOUT_COUNT);
    if (n > GAME_LIST_MAX || g_pager.per_page == 0) return 0;
    uint8_t taken[GAME_LIST_MAX] = { 0 };
    uint32_t ours = 0, held = 0;
    const uint32_t previous_items = g_pager.items;
    for (uint32_t k = 0; k < g_pager.items; k++)
    {
        if (!g_pager.shown[k] || g_pager.gone[k]) continue;
        uint32_t type = Get32(g_pager.state[k]), i = 0;
        while (i < n && (taken[i] || Get32(list + LOADOUT_SLOTS + i * LOADOUT_SLOT) != type)) i++;
        if (i == n) continue;
        taken[i] = 1;
        ours++;
        if (g_pager.held[k]) held++;
    }
    /* the parked entries in the list are neither the picks' nor entries that stay; those the game would show now
     * get rows whether they are in yet or not */
    int park_row[GAME_LIST_MAX];
    uint32_t parked_in = FindParks(list, n, taken, park_row), wanted = 0;
    for (uint32_t c = 0; c < g_pager.parks; c++)
        if (!g_pager.park_gone[c] && g_pager.park_want[c] && !ParkUsedUp(c, park_row, n)) wanted++;
    uint32_t fixed_types[GAME_LIST_MAX];
    memcpy(fixed_types, g_pager.fixed_types, sizeof fixed_types);
    for (uint32_t i = 0; i < n; i++)
    {
        if (taken[i]) continue;
        const uint8_t* e = list + LOADOUT_SLOTS + i * LOADOUT_SLOT;
        uint32_t type = Get32(e), j = 0, k = 0;
        while (j < g_pager.fixed && fixed_types[j] != type) j++;
        if (j < g_pager.fixed) { fixed_types[j] = 0xFFFFFFFFu; continue; }
        g_pager.paged = 1; /* something was added: from here on the pages leave rows free for the next */
        if (!g_page_added || !Selectable(type)) continue;
        /* an item out of the list that was added again (P.S.S. after a change of players) is that item; else a new one */
        while (k < g_pager.items && (g_pager.shown[k] || g_pager.gone[k] || Get32(g_pager.state[k]) != type)) k++;
        if (k == g_pager.items)
        {
            if (g_pager.items >= MAX_ITEMS) continue;
            g_pager.items++;
            memcpy(g_pager.fresh[k], e, LOADOUT_SLOT);
            g_pager.gone[k] = 0;
            LOG_ONCE(LOG_PAGE, "pages: type %u in row %u was added to the grouped list as item %u", type,
                     i + 1, k + 1);
        }
        memcpy(g_pager.state[k], e, LOADOUT_SLOT);
        g_pager.shown[k] = 1;
        taken[i] = 1;
        ours++;
        g_pager.paged = 1;
    }
    const uint32_t first = PageFirst(g_pager.page);
    const uint32_t anchor = first < previous_items ? g_pager.display_order[first] : 0;
    if (previous_items != g_pager.items)
    {
        OrderItems();
        g_pager.layout_dirty = true;
    }
    uint32_t others = n - ours - parked_in, room = GAME_LIST_MAX - others;
    /* a loadout that fits and has had nothing added keeps its one page, with whatever rows are free */
    uint32_t spare = g_pager.paged ? LIST_SPARE : 0;
    if (wanted > spare) spare = wanted; /* the parked entries shown take the free rows first, then the page's */
    uint32_t per = room > spare ? room - spare : 1;
    uint32_t pages = (g_pager.items + per - 1) / per;
    if (pages == 0) pages = 1;
    if (per != g_pager.per_page || pages != g_pager.pages)
    {
        LOG_ONCE(LOG_PAGE, "pages: %u entries stay on every page, %u items: %u pages of %u now (%u of %u before)", others,
                 g_pager.items, pages, per, g_pager.pages, g_pager.per_page);
        if (per != g_pager.per_page && (pages > 1 || g_pager.pages > 1)) g_pager.layout_dirty = true;
        g_pager.per_page = per;
        g_pager.pages = pages;
    }
    if (g_pager.layout_dirty) g_pager.page = ItemPage(anchor);
    if (pages >= 2) g_pager.paged = 1;
    return ours - held;
}

/* A list entry's fields past type (+0) and uses (+4): u64 times on the game's clock (microseconds). */
#define ENTRY_USES 4u
#define ENTRY_START 0x10u        /* its cooldown's start */
#define ENTRY_COOLDOWN_END 0x18u
#define ENTRY_CALL_END 0x20u     /* its call-in's end (set when it is used: now + the call-in time) */
#define CALL_HOLD_US 2000000ull  /* after a call-in ends its row flashes 1.5 s ("activating") */
#define TYPE_EAGLE_REARM 49u
#define INFO_LINKED 200u         /* u32: the type it brings along (an Eagle's is Eagle Rearm) */
#define INFO_VANILLA 150u        /* the types of the game's own info table (0..149) */
#define INFO_MOVED 198u          /* the least a table moved by HellForge holds: the game's 150 and room for 48 more */

static uint64_t g_view_until;    /* the HUD rows are logged until then, after a page change */

/* The game's clock, or 0 (without the Eagles' code, which checks where it is read). */
static uint64_t Now(void)
{
    if (!g_eagles_ok) return 0;
    const uint8_t* clock = *(const uint8_t* const*)(game + RVA_G_CLOCK);
    return clock != NULL ? Get64(clock + 0x18) : 0;
}

/* Being called in, or its row still flashing after: its row must keep showing it. */
static int CallingIn(const uint8_t* entry, uint64_t now)
{
    uint64_t end = Get64(entry + ENTRY_CALL_END);
    return now != 0 && end != 0 && now < end + CALL_HOLD_US;
}

/* The local player's list row named by the game's in-hand records (RVA_ARMED_QUERY), or -1. */
#define ARMED_COUNT 28u
#define ARMED_RECORDS 96u
#define ARMED_STRIDE 40u
#define ARMED_HOLD_MS 10000u     /* a record that holds a page change longer than this is not waited for */
static int ArmedRow(const uint8_t** record)
{
    *record = NULL;
    if (!g_eagles_ok) return -1;
    const uint8_t* system = *(const uint8_t* const*)(game + RVA_G_ARMED);
    if (system == NULL) return -1;
    uint32_t n = Get32(system + ARMED_COUNT);
    const uint8_t* records = *(const uint8_t* const*)(system + ARMED_RECORDS);
    uint64_t peer = LocalPeer();
    if (records == NULL || peer == 0 || n > 1024) return -1;
    for (uint32_t i = 0; i < n; i++)
    {
        const uint8_t* r = records + (size_t)i * ARMED_STRIDE;
        uint32_t row = Get32(r + 24);
        if (Get64(r + 16) == peer && r[1] == 0 && row < GAME_LIST_MAX) { *record = r; return (int)row; }
    }
    return -1;
}

/* ---- the stratagem in hand --------------------------------------------------------------------------------------- */

/* What the game ties to a list row past the frame it reads it in (research/page-change-findings.md):
 *   in hand: the in-hand record names the row (RVA_HAND_SET). The HUD shows that row as the one in hand and the input
 *     keeps it from being taken again, whatever entry is in it;
 *   thrown: the ball carries {type, row} to its activation (RVA_ACTIVATE) or to its end without one (RVA_BALL_ENDED);
 *   called in: nothing. The uses, the cooldown and the call-in's end are in the entry and move with it, and the HUD
 *     row works out "being called in" from its entry every frame. It only holds that state for 1.5 s after the
 *     call-in's end (row + ROW_FLASH), whatever entry it shows then.
 * So a page change needs no holding back (page_lock = off): the entry in hand stays in the list, in a row the page
 * leaves free (it is "held"), and the record is pointed at the row it is in now; the ball's row is pointed at its
 * type's entry when the game uses it, the entry put in the list again first if it is out; and the rows whose entry
 * changed lose their flash. A held entry stays until it has landed and been called in, then leaves the list again.
 * With page_lock = on none of this runs: a change waits, as it did before 0.2.0. */
#define ARMED_TYPE 8u
#define ARMED_PEER 16u
#define ARMED_ROW 24u
#define ARMED_TWINS 80u
#define TWIN_STRIDE 76u
#define TWIN_ROW 4u
#define TWIN_PLAYER 8u
#define HELD_GRACE_MS 6000u      /* a held entry stays this long after it left the hand: the throw's flight */
#define FLASH_LIVE_MS 300u       /* how long the HUD lists' updates clear the flash of the rows that changed */
#define HAND_SETTLE_MS 200u      /* an in-hand record naming a row that holds another entry is believed after this */

typedef struct { uint8_t* record; uint8_t* twin; uint32_t type, row; } Hand;

static int Following(void) { return !g_page_lock && g_follow_ok; }

/* The local player's in-hand record: 1 when a stratagem is in hand. */
static int HandOf(Hand* hand)
{
    memset(hand, 0, sizeof *hand);
    if (!g_follow_ok) return 0;
    uint8_t* system = *(uint8_t* const*)(game + RVA_G_ARMED);
    if (system == NULL) return 0;
    uint32_t n = Get32(system + ARMED_COUNT);
    uint8_t* records = *(uint8_t* const*)(system + ARMED_RECORDS);
    uint8_t* twins = *(uint8_t* const*)(system + ARMED_TWINS);
    uint64_t peer = LocalPeer();
    if (records == NULL || peer == 0 || n > 1024) return 0;
    for (uint32_t i = 0; i < n; i++)
    {
        uint8_t* r = records + (size_t)i * ARMED_STRIDE;
        uint32_t type = Get32(r + ARMED_TYPE), row = Get32(r + ARMED_ROW);
        if (Get64(r + ARMED_PEER) != peer || r[1] != 0 || row >= GAME_LIST_MAX || type == 0) continue;
        hand->record = r;
        hand->type = type;
        hand->row = row;
        uint8_t* twin = twins != NULL ? twins + (size_t)i * TWIN_STRIDE : NULL;
        if (twin != NULL && Get32(twin) == type)
        {
            hand->twin = twin;
            g_local_player = Get32(twin + TWIN_PLAYER);
        }
        return 1;
    }
    return 0;
}

/* The last write to the in-hand record, looked at again an update later (does the game keep it?). */
static struct { int pending; uint32_t type, row; int twin; } g_hand_moved;

/* Points the in-hand record at row `to`, where its entry is now. Only the record this mod expects: the local player's,
 * of that type, naming `from`. The twin (what the thrown ball may take its row from) follows when it names `from`
 * too; either way the ball's row is looked up again by type when the game uses it. */
static int HandMove(uint32_t type, uint32_t from, uint32_t to, uint32_t count, const char* why)
{
    Hand hand;
    if (to >= count || to >= GAME_LIST_MAX || !HandOf(&hand) || hand.type != type || hand.row != from) return 0;
    Put32(hand.record + ARMED_ROW, to);
    int twin = hand.twin != NULL && Get32(hand.twin + TWIN_ROW) == from;
    if (twin) Put32(hand.twin + TWIN_ROW, to);
    g_hand_moved.pending = 1;
    g_hand_moved.type = type;
    g_hand_moved.row = to;
    g_hand_moved.twin = twin;
    LOG_ONCE(LOG_HAND, "in hand: type %u's record now names row %u, where its entry is (it named row %u; %s)%s", type,
             to + 1, from + 1, why, twin ? "" : "; its twin was left as it is");
    return 1;
}

/* The rows whose entry changed: the HUD lists' updates clear their flash and linger for a moment (SettleRows). */
static volatile LONG g_flash_rows;
static volatile LONG64 g_flash_until; /* GetTickCount64 */

static int g_bring = -1;          /* an item the change under way puts in the list whatever the page: its stratagem is
                                   * about to be used by the game (landing, or its end without an activation) */

/* Puts page `to` in the list in place of the current one. The current page's picks are found in the list by type (in
 * order) and kept here; the rest of the list (the game's) stays as it is, and the new page's picks go after it, then
 * the entries held from other pages. 1: changed, 0: not possible, -1: held back.
 * Following a stratagem in hand, only a change that has no free row for the entry in hand is held back. Otherwise
 * (page_lock = on) a change that would move or replace an entry in hand or being called in is, unless forced. */
static int SwitchPage(uint32_t to, const char* why, int force)
{
    uint8_t* list = LocalList();
    if (list == NULL) LOG_ONCE(LOG_PAGE, "page change (%s): no list of the local player (id %llu)", why,
                               (unsigned long long)LocalPeer());
    if (list == NULL) return 0;
    uint32_t n = Get32(list + LOADOUT_COUNT);
    if (n > GAME_LIST_MAX) return 0;
    FitPages(list);
    if (to >= g_pager.pages) return 0;

    int follow = Following();
    ULONGLONG ms = GetTickCount64();
    uint64_t now = Now();
    Hand hand = { 0 };
    /* in hand, and its record names the row its entry is in (the update's FollowHand sees to it when not) */
    int in_hand = follow && HandOf(&hand) && hand.row < n && EntryType(list, hand.row) == hand.type;

    uint8_t keep[GAME_LIST_MAX][LOADOUT_SLOT];
    int keep_src[GAME_LIST_MAX]; /* each one's row in the list now */
    uint32_t kept = 0;
    uint8_t taken[GAME_LIST_MAX] = { 0 };
    uint8_t placed[MAX_ITEMS] = { 0 }; /* the items this change puts in the list */
    int found[MAX_ITEMS]; /* the items in the list now: where each is, or -1 (used up) */
    for (uint32_t k = 0; k < MAX_ITEMS; k++) found[k] = -1;
    for (uint32_t k = 0; k < g_pager.items; k++)
    {
        if (!g_pager.shown[k] || g_pager.gone[k]) continue;
        uint32_t type = Get32(g_pager.state[k]), i = 0;
        while (i < n && (taken[i] || EntryType(list, i) != type)) i++;
        if (i == n) continue; /* the game took it out (used up) */
        taken[i] = 1;
        found[k] = (int)i;
    }
    int park_row[GAME_LIST_MAX]; /* the parked entries in the list now: where each is, or -1 */
    FindParks(list, n, taken, park_row);
    for (uint32_t i = 0; i < n; i++)
    {
        if (taken[i]) continue;
        keep_src[kept] = (int)i;
        memcpy(keep[kept++], list + LOADOUT_SLOTS + i * LOADOUT_SLOT, LOADOUT_SLOT);
    }
    /* whose entry the in-hand record names: a pick's, or a parked entry's */
    int hand_item = -1, hand_park = -1;
    if (in_hand)
    {
        for (uint32_t k = 0; k < g_pager.items; k++)
            if (found[k] == (int)hand.row) hand_item = (int)k;
        for (uint32_t c = 0; c < g_pager.parks; c++)
            if (park_row[c] == (int)hand.row) hand_park = (int)c;
    }
    /* the parked entries the game would show now: after the page, so that one coming or going moves no pick's row.
     * One in hand stays until it is thrown, though the game would not show it any more */
    uint8_t tail[GAME_LIST_MAX][LOADOUT_SLOT];
    int tail_src[GAME_LIST_MAX];
    uint8_t in_tail[GAME_LIST_MAX] = { 0 };
    uint32_t tails = 0;
    for (uint32_t c = 0; c < g_pager.parks && kept + tails < GAME_LIST_MAX; c++)
    {
        if (g_pager.park_gone[c] || (!g_pager.park_want[c] && (int)c != hand_park) || ParkUsedUp(c, park_row, n)) continue;
        tail_src[tails] = park_row[c];
        memcpy(tail[tails++], park_row[c] >= 0 ? list + LOADOUT_SLOTS + (uint32_t)park_row[c] * LOADOUT_SLOT :
               g_pager.park_state[c], LOADOUT_SLOT);
        in_tail[c] = 1;
    }

    /* The items that go in the list, by what puts them there: 1 the page, 2 in hand, 3 asked for (g_bring), 4 held by
     * an earlier change and not done yet (still being called in, or just thrown). */
    uint8_t want[MAX_ITEMS] = { 0 };
    for (uint32_t k = 0; k < g_pager.items; k++)
    {
        /* a pick that was in the list and is not there any more was used up. Not when the list was full: then an entry
         * appended since has its row (the game's appends write over row 16), and it goes back in from its state here */
        if (g_pager.gone[k] || (g_pager.shown[k] && found[k] < 0 && n < GAME_LIST_MAX)) continue;
        if (ItemPage(k) == to) want[k] = 1;
        else if (!follow) continue;
        else if ((int)k == hand_item) want[k] = 2;
        else if ((int)k == g_bring) want[k] = 3;
        else if (g_pager.held[k] && found[k] >= 0 &&
                 (CallingIn(list + LOADOUT_SLOTS + (uint32_t)found[k] * LOADOUT_SLOT, now) || ms < g_pager.held_until[k]))
            want[k] = 4;
    }

    /* The game's entries first, as they are: they always stay. Then the page, after every entry that stays: the HUD
     * draws granted entries (the mission's, another mod's) before the picks, in the list's order, so with the page in
     * front of the game's trailing entries (an objective's stratagem, Eagle Rearm) an added stratagem on the page came
     * before them and they moved from page to page. Then the held entries, in the rows the page leaves free, and the
     * parked ones. */
    uint8_t out[GAME_LIST_MAX][LOADOUT_SLOT];
    int src[GAME_LIST_MAX]; /* each one's row in the list now, or -1 */
    uint8_t held[MAX_ITEMS] = { 0 };
    uint32_t count = 0, put = 0, held_in = 0, room = GAME_LIST_MAX - kept - tails;
    int no_row = 0; /* the entry in hand found no row */
    for (uint32_t i = 0; i < kept; i++)
    {
        src[count] = keep_src[i];
        memcpy(out[count++], keep[i], LOADOUT_SLOT);
    }
    for (uint8_t by = 1; by <= 4; by++)
        for (uint32_t position = 0; position < g_pager.items; ++position)
        {
            const uint32_t k = g_pager.display_order[position];
            if (want[k] != by) continue;
            if (put >= room)
            {
                if (by == 2) no_row = 1;
                continue;
            }
            /* a pick in the list comes from the list (its state here is as of the last change) */
            src[count] = found[k];
            memcpy(out[count++], found[k] >= 0 ? list + LOADOUT_SLOTS + (uint32_t)found[k] * LOADOUT_SLOT : g_pager.state[k],
                   LOADOUT_SLOT);
            placed[k] = 1;
            put++;
            if (by > 1) { held[k] = 1; held_in++; }
        }
    for (uint32_t t = 0; t < tails && count < GAME_LIST_MAX; t++)
    {
        src[count] = tail_src[t];
        memcpy(out[count++], tail[t], LOADOUT_SLOT);
    }

    if (follow)
    {
        if (no_row && !force)
        {
            if (!g_refitting)
                LOG_ONCE(LOG_PAGE, "page change (%s) held back: type %u is in hand and page %u leaves no free row for it "
                         "(the game's %u, %u parked in, %u of the page)", why, hand.type, to + 1, kept, tails, put);
            return -1;
        }
    }
    else
    {
        /* the rows the game ties to a stratagem by their index: named by an in-hand record (which is not waited for
         * longer than ARMED_HOLD_MS, in case it outlives the throw), and those being called in, whose HUD row holds its
         * state for 1.5 s after */
        static ULONGLONG armed_since;
        static const uint8_t* stale;  /* a record not waited for any more, while it names the same row */
        static int stale_row = -1;
        const uint8_t* record = NULL;
        int armed = force ? -1 : ArmedRow(&record);
        if (!force && record == NULL) stale = NULL;
        if (armed >= 0 && record == stale && armed == stale_row) armed = -1;
        else if (armed >= 0 && armed_since != 0 && GetTickCount64() - armed_since > ARMED_HOLD_MS)
        {
            LOG_ONCE(LOG_PAGE, "page change (%s): row %d is still named in hand after %u ms; not waited for", why,
                     armed + 1, ARMED_HOLD_MS);
            stale = record;
            stale_row = armed;
            armed = -1;
        }
        for (uint32_t i = 0; i < n && !force; i++)
        {
            const uint8_t* e = list + LOADOUT_SLOTS + i * LOADOUT_SLOT;
            int calling = CallingIn(e, now);
            if ((!calling && (int)i != armed) || (i < count && Get32(out[i]) == Get32(e))) continue;
            if (calling) armed_since = 0;
            else if (armed_since == 0) armed_since = GetTickCount64();
            /* (the refit asks again every update: not logged) */
            if (!g_refitting)
                LOG_ONCE(LOG_PAGE, "page change (%s) held back: type %u in row %u is %s (call-in ends in %d ms)", why,
                         Get32(e), i + 1, calling ? "being called in" : "in hand",
                         (int)(((int64_t)Get64(e + ENTRY_CALL_END) - (int64_t)now) / 1000));
            return -1;
        }
        armed_since = 0;
    }

    uint32_t old_type[GAME_LIST_MAX];
    for (uint32_t i = 0; i < n; i++) old_type[i] = EntryType(list, i);
    for (uint32_t k = 0; k < g_pager.items; k++)
    {
        if (!g_pager.shown[k] || g_pager.gone[k]) continue;
        if (found[k] < 0)
        {
            if (n < GAME_LIST_MAX) g_pager.gone[k] = 1; /* used up */
            else LOG_ONCE(LOG_PAGE, "pages: type %u lost its row in a full list; kept as it was at the last change",
                          Get32(g_pager.state[k]));
            continue;
        }
        memcpy(g_pager.state[k], list + LOADOUT_SLOTS + (uint32_t)found[k] * LOADOUT_SLOT, LOADOUT_SLOT);
    }
    memcpy(g_pager.shown, placed, sizeof g_pager.shown);
    for (uint32_t k = 0; k < g_pager.items; k++)
    {
        if (held[k] && want[k] != 4) g_pager.held_until[k] = ms + HELD_GRACE_MS; /* in hand, or about to be used */
        if (held[k] && !g_pager.held[k])
            LOG_ONCE(LOG_HAND, "held: type %u of page %u stays in the list on page %u (%s)", Get32(g_pager.state[k]),
                     ItemPage(k) + 1, to + 1,
                     want[k] == 2 ? "in hand" : "about to be used");
        if (!held[k] && g_pager.held[k] && !placed[k])
            LOG_ONCE(LOG_HAND, "held: type %u is done and out of the list again", Get32(g_pager.state[k]));
    }
    memcpy(g_pager.held, held, sizeof g_pager.held);
    /* the parked entries, the same way: one in the list keeps its state from there, in or out */
    uint32_t parked_now = 0;
    for (uint32_t c = 0; c < g_pager.parks; c++)
    {
        if (g_pager.park_gone[c]) continue;
        uint32_t type = Get32(g_pager.park_state[c]);
        if (park_row[c] >= 0)
            memcpy(g_pager.park_state[c], list + LOADOUT_SLOTS + (uint32_t)park_row[c] * LOADOUT_SLOT, LOADOUT_SLOT);
        else if (ParkUsedUp(c, park_row, n))
        {
            g_pager.park_gone[c] = 1;
            LOG_ONCE(LOG_PARK, "parking: type %u left the list (used up); not put back", type);
            continue;
        }
        else if (g_pager.park_in[c])
            LOG_ONCE(LOG_PARK, "parking: type %u lost its row in a full list; kept as it was at the last change", type);
        if (in_tail[c] != (park_row[c] >= 0))
            LOG_ONCE(LOG_PARK, "parking: type %u %s (page %u of %u, %u picks in, list %u -> %u)", type,
                     in_tail[c] ? "can be used: in the list" : "can't be used now: out of the list", to + 1, g_pager.pages,
                     put, n, count);
        g_pager.park_in[c] = in_tail[c];
        if (!in_tail[c]) parked_now++;
    }
    uint8_t* slots = list + LOADOUT_SLOTS;
    memcpy(slots, out, (size_t)count * LOADOUT_SLOT);
    if (count < n) memset(slots + count * LOADOUT_SLOT, 0, (size_t)(n - count) * LOADOUT_SLOT);
    Put32(list + LOADOUT_COUNT, count);
    g_pager.page = to;
    g_pager.layout_applied |= g_pager.layout_dirty;
    g_pager.layout_dirty = false;

    /* the rows that show another entry now must not keep the flash of the one before */
    LONG changed = 0;
    for (uint32_t i = 0; i < GAME_LIST_MAX; i++)
        if ((i < count ? Get32(out[i]) : 0) != (i < n ? old_type[i] : 0)) changed |= (LONG)1 << i;
    if (changed != 0)
    {
        InterlockedExchange64(&g_flash_until, (LONG64)(ms + FLASH_LIVE_MS));
        InterlockedOr(&g_flash_rows, changed);
    }
    /* the in-hand record follows its entry */
    if (in_hand)
    {
        uint32_t j = 0;
        while (j < count && src[j] != (int)hand.row) j++;
        if (j == count)
            LOG_ONCE(LOG_HAND, "in hand: type %u's entry (row %u) is out of the list after this change (%s)", hand.type,
                     hand.row + 1, why);
        else if (j != hand.row) HandMove(hand.type, hand.row, j, count, why);
    }
    if (g_park_refit) return 1; /* the same page, around a parked entry: its own lines above */
    LOG_ONCE(LOG_PAGE, "page %u of %u (%s): %u picks in (%u held from other pages), the game's %u kept, %u parked, list "
             "%u -> %u", to + 1, g_pager.pages, why, put, held_in, kept, parked_now, n, count);
    if (now != 0) g_view_until = now + 8000000ull;
    return 1;
}

/* Before a loadout goes to the mission, the game's systems add their entries: the mission's stratagems in front of the
 * picks, linked ones (Eagle Rearm) and others after. Over 16 in all, the picks past the first page come out of the
 * record into the pages. The additions are what is not a pick, found by type in the picks' order. Without room for a
 * page of at least MIN_PAGE, the last picks are left out instead (the old guard). */
static void Augment(uint8_t* record)
{
    uint32_t picks = record != NULL ? Get32(record + LOADOUT_COUNT) : 0;
    if (record == NULL || picks > MAX_SLOTS)
    {
        g_augment(record);
        /* not a loadout of this mod's: its first 16 at most go on (the player history takes no more) */
        uint32_t now = record != NULL ? Get32(record + LOADOUT_COUNT) : 0;
        if (now > GAME_LIST_MAX && now <= LOADOUT_MAX)
        {
            memset(record + LOADOUT_SLOTS + GAME_LIST_MAX * LOADOUT_SLOT, 0, (size_t)(now - GAME_LIST_MAX) * LOADOUT_SLOT);
            Put32(record + LOADOUT_COUNT, GAME_LIST_MAX);
            LOG_ONCE(LOG_GUARD, "record %p: %u entries after the game's additions; it keeps its first 16", (void*)record,
                     now);
        }
        return;
    }
    uint32_t pick_types[MAX_SLOTS];
    for (uint32_t j = 0; j < picks; j++) pick_types[j] = EntryType(record, j);
    g_augment(record);
    uint32_t after = Get32(record + LOADOUT_COUNT);
    if (after > LOADOUT_MAX) return;

    int pick_of[LOADOUT_MAX]; /* the entry's pick index, or -1 for the game's */
    uint32_t matched = 0;
    for (uint32_t i = 0; i < after; i++)
    {
        pick_of[i] = -1;
        if (matched < picks && EntryType(record, i) == pick_types[matched]) pick_of[i] = (int)matched++;
    }
    uint32_t added = after - matched;
    if (after <= GAME_LIST_MAX)
    {
        /* Every caller applies a loadout to the mission (ready-up, the game's rebuilds). One that fits goes as it is,
         * in one page; the pages start during the mission if other mods add theirs to the list (FitPages). */
        g_pager.active = 0;
        if (picks == 0 || matched != picks || added > GAME_LIST_MAX) return;
        memset(&g_pager, 0, sizeof g_pager);
        g_pager.picks = g_pager.items = g_pager.in_record = picks;
        g_pager.per_page = GAME_LIST_MAX - added > LIST_SPARE ? GAME_LIST_MAX - added - LIST_SPARE : 1;
        if (g_pager.per_page < picks) g_pager.per_page = picks; /* they are all in the list until FitPages counts */
        g_pager.pages = 1;
        for (uint32_t i = 0; i < after; i++)
        {
            const uint8_t* e = record + LOADOUT_SLOTS + i * LOADOUT_SLOT;
            if (pick_of[i] < 0) { g_pager.fixed_types[g_pager.fixed++] = Get32(e); continue; }
            memcpy(g_pager.fresh[pick_of[i]], e, LOADOUT_SLOT);
            memcpy(g_pager.state[pick_of[i]], e, LOADOUT_SLOT);
            g_pager.shown[pick_of[i]] = 1;
        }
        g_pager.layout_dirty = OrderItems();
        g_pager.active = 1;
        LOG_ONCE(LOG_PAGE, "record %p: %u picks and %u the game added: %u in all, one page", (void*)record, picks, added,
                 after);
        return;
    }
    char added_list[LOADOUT_MAX * 12] = "";
    for (uint32_t i = 0; i < after; i++)
        if (pick_of[i] < 0 && lstrlenA(added_list) + 12 < (int)sizeof added_list)
        {
            char one[12];
            wsprintfA(one, added_list[0] ? " %u" : "%u", EntryType(record, i));
            lstrcatA(added_list, one);
        }

    /* With this many entries of the game's, those the player can't use yet don't go to the mission in the list: they
     * are parked (see "parking"), unless that still leaves no room for a page. */
    uint8_t park[LOADOUT_MAX] = { 0 };
    uint32_t parks = 0;
    char parked_list[GAME_LIST_MAX * 12] = "";
    if (g_park_ok && matched == picks && added >= PARK_FROM)
        for (uint32_t i = 0; i < after && parks < GAME_LIST_MAX; i++)
        {
            uint32_t type = EntryType(record, i), j = 0;
            if (pick_of[i] >= 0 || !Parkable(type)) continue;
            while (j < i && !(park[j] && EntryType(record, j) == type)) j++;
            if (j < i) continue; /* a second entry of a type stays */
            park[i] = 1;
            parks++;
            char one[12];
            wsprintfA(one, parked_list[0] ? " %u" : "%u", type);
            lstrcatA(parked_list, one);
        }
    if (g_park_ok && matched == picks && added >= PARK_FROM)
    {
        /* what the choice was made from: each of the game's entries with its info row's loadout flags (+128) and the
         * kind of area it is tied to (+124, which RVA_AVAILABLE looks the player up in) */
        char info_list[LOADOUT_MAX * 28] = "";
        for (uint32_t i = 0; i < after; i++)
        {
            const uint8_t* info = pick_of[i] < 0 ? Info(EntryType(record, i)) : NULL;
            if (info == NULL || lstrlenA(info_list) + 28 >= (int)sizeof info_list) continue;
            char one[28];
            wsprintfA(one, " %u:%X:%u%s", EntryType(record, i), Get32(info + INFO_FLAGS), Get32(info + 124u),
                      park[i] ? "p" : "");
            lstrcatA(info_list, one);
        }
        LOG_ONCE(LOG_PARK, "parking: the game's entries, type:flags:area (p: can be parked):%s", info_list);
    }
    if (parks != 0 && added - parks + LIST_SPARE + MIN_PAGE > GAME_LIST_MAX)
    {
        memset(park, 0, sizeof park);
        parks = 0;
    }
    uint32_t stay = added - parks;

    uint8_t out[GAME_LIST_MAX][LOADOUT_SLOT];
    uint32_t count = 0;
    if (matched == picks && stay + LIST_SPARE + MIN_PAGE <= GAME_LIST_MAX)
    {
        memset(&g_pager, 0, sizeof g_pager);
        g_pager.picks = g_pager.items = picks;
        g_pager.per_page = GAME_LIST_MAX - LIST_SPARE - stay;
        g_pager.in_record = picks < g_pager.per_page ? picks : g_pager.per_page;
        g_pager.pages = (picks + g_pager.per_page - 1) / g_pager.per_page;
        g_pager.paged = 1;
        for (uint32_t i = 0; i < after; i++)
        {
            const uint8_t* e = record + LOADOUT_SLOTS + i * LOADOUT_SLOT;
            if (park[i])
            {
                memcpy(g_pager.park_fresh[g_pager.parks], e, LOADOUT_SLOT);
                memcpy(g_pager.park_state[g_pager.parks++], e, LOADOUT_SLOT);
                continue;
            }
            if (pick_of[i] < 0 && g_pager.fixed < GAME_LIST_MAX) g_pager.fixed_types[g_pager.fixed++] = Get32(e);
            if (pick_of[i] >= 0)
            {
                memcpy(g_pager.fresh[pick_of[i]], e, LOADOUT_SLOT);
                memcpy(g_pager.state[pick_of[i]], e, LOADOUT_SLOT);
                if ((uint32_t)pick_of[i] >= g_pager.per_page) continue;
                g_pager.shown[pick_of[i]] = 1;
            }
            memcpy(out[count++], e, LOADOUT_SLOT);
        }
        g_pager.layout_dirty = OrderItems();
        g_pager.active = 1;
        LOG_ONCE(LOG_PAGE, "record %p: %u picks and %u the game added (types %s): %u pages of %u picks (local player "
                 "id %llu)", (void*)record, picks, added, added_list, g_pager.pages, g_pager.per_page,
                 (unsigned long long)LocalPeer());
        if (parks != 0)
            LOG_ONCE(LOG_PARK, "parking: %u of the game's %u entries are out of the list until they can be used (types "
                     "%s); %u stay", parks, added, parked_list, stay);
    }
    else
    {
        /* drop the last picks (past the game's four) until it fits, then the end */
        uint32_t over = after - GAME_LIST_MAX, dropped = 0;
        for (uint32_t i = after; i-- > 0 && dropped < over;)
            if (pick_of[i] >= (int)GAME_SLOTS) { pick_of[i] = -2; dropped++; }
        for (uint32_t i = 0; i < after && count < GAME_LIST_MAX; i++)
            if (pick_of[i] != -2) memcpy(out[count++], record + LOADOUT_SLOTS + i * LOADOUT_SLOT, LOADOUT_SLOT);
        LOG_ONCE(LOG_GUARD, "record %p: %u picks (%u found again) and %u the game added (types %s): no room for pages; "
                 "left out: %u extra pick(s), %u kept", (void*)record, picks, matched, added, added_list, dropped, count);
    }
    memcpy(record + LOADOUT_SLOTS, out, (size_t)count * LOADOUT_SLOT);
    memset(record + LOADOUT_SLOTS + count * LOADOUT_SLOT, 0, (size_t)(after - count) * LOADOUT_SLOT);
    Put32(record + LOADOUT_COUNT, count);
}

/* A reset of the local player's list (its count drops; the game fills it again from the record after) starts the
 * pages over too: fresh uses and cooldowns, page 1, which is what the record holds. */
static uint64_t Reset(uint64_t unused, uint32_t peer, uint8_t preset, uint32_t group)
{
    const uint8_t* list = g_pager.active ? LocalList() : NULL;
    uint32_t before = list != NULL ? Get32(list + LOADOUT_COUNT) : 0;
    uint64_t result = g_reset(unused, peer, preset, group);
    if (list != NULL && Get32(list + LOADOUT_COUNT) < before)
    {
        memcpy(g_pager.state, g_pager.fresh, sizeof g_pager.state);
        memset(g_pager.gone, 0, sizeof g_pager.gone);
        g_pager.page = 0;
        /* the entries taken in are not in the record: they go, and whoever added them adds them again or not */
        g_pager.items = g_pager.picks;
        if (g_pager.in_record != 0)
        {
            g_pager.per_page = g_pager.in_record;
            g_pager.pages = (g_pager.picks + g_pager.per_page - 1) / g_pager.per_page;
        }
        for (uint32_t k = 0; k < MAX_ITEMS; k++) g_pager.shown[k] = k < g_pager.in_record;
        g_pager.layout_applied = false;
        g_pager.layout_dirty = OrderItems();
        memset(g_pager.held, 0, sizeof g_pager.held);
        memset(g_pager.held_until, 0, sizeof g_pager.held_until);
        memset(g_pager.rearm, 0, sizeof g_pager.rearm);
        /* the parked entries are not in the record either: all out again, as at ready-up */
        memcpy(g_pager.park_state, g_pager.park_fresh, sizeof g_pager.park_state);
        memset(g_pager.park_in, 0, sizeof g_pager.park_in);
        memset(g_pager.park_gone, 0, sizeof g_pager.park_gone);
        memset(g_pager.park_rearm, 0, sizeof g_pager.park_rearm);
        for (uint32_t c = 0; c < GAME_LIST_MAX; c++) g_pager.park_want[c] = 0;
        LOG_ONCE(LOG_PAGE, "pages: the local list was reset (%u before); back to page 1", before);
    }
    return result;
}

/* After a mission the lobby takes each player's loadout back from their in-mission list: the local one gets all its
 * picks again (not the page shown plus the game's own), so the loadout screen and the profile keep every slot. */
static uint8_t* CopyLoadout(uint64_t unused, uint8_t* out, uint64_t peer)
{
    uint8_t* result = g_copy_loadout(unused, out, peer);
    if (!g_pager.active || (!g_pager.paged && !g_pager.layout_applied) ||
        out == NULL || out[0] == 0 || peer != LocalPeer()) return result;
    uint8_t* record = out + 8;
    uint32_t n = Get32(record + LOADOUT_COUNT);
    if (n > LOADOUT_MAX) return result;
    for (uint32_t k = 0; k < g_pager.picks; k++)
        memcpy(record + LOADOUT_SLOTS + k * LOADOUT_SLOT, g_pager.fresh[k], LOADOUT_SLOT);
    if (n > g_pager.picks)
        memset(record + LOADOUT_SLOTS + g_pager.picks * LOADOUT_SLOT, 0, (size_t)(n - g_pager.picks) * LOADOUT_SLOT);
    Put32(record + LOADOUT_COUNT, g_pager.picks);
    /* the game copies it often during a mission too (lookups by type: every pick is there, with its fresh uses) */
    LOG_ONCE(LOG_COPY, "loadout copied from the mission: %u entries there, the %u picks put in its place", n,
             g_pager.picks);
    return result;
}

/* The mission's packages are requested for the list's types when it loads: with every page in the list for that
 * moment, all of them load (and the copy the release walks later holds them all). */
static void LoadAssets(uint8_t* entry, uint32_t stage, uint8_t ack, uint64_t by, uint32_t extra)
{
    uint8_t* list = entry != NULL ? entry + HISTORY_LIST : NULL;
    if (list == NULL || !g_pager.active || Get64(entry) != LocalPeer())
    {
        g_load_assets(entry, stage, ack, by, extra);
        return;
    }
    uint32_t n = Get32(list + LOADOUT_COUNT), count = n;
    if (n > GAME_LIST_MAX)
    {
        g_load_assets(entry, stage, ack, by, extra);
        return;
    }
    for (uint32_t k = 0; k < g_pager.items && count < HISTORY_MAX; k++)
    {
        if (g_pager.gone[k] || g_pager.shown[k]) continue;
        memcpy(list + LOADOUT_SLOTS + count++ * LOADOUT_SLOT, g_pager.state[k], LOADOUT_SLOT);
    }
    for (uint32_t c = 0; c < g_pager.parks && count < HISTORY_MAX; c++) /* and the parked entries */
    {
        if (g_pager.park_gone[c] || g_pager.park_in[c]) continue;
        memcpy(list + LOADOUT_SLOTS + count++ * LOADOUT_SLOT, g_pager.park_state[c], LOADOUT_SLOT);
    }
    Put32(list + LOADOUT_COUNT, count);
    g_load_assets(entry, stage, ack, by, extra);
    memset(list + LOADOUT_SLOTS + n * LOADOUT_SLOT, 0, (size_t)(count - n) * LOADOUT_SLOT);
    Put32(list + LOADOUT_COUNT, n);
    LOG_ONCE(LOG_PAGE, "player history load (stage %u): %u in the list, %u from the other pages with it", stage, n,
             count - n);
}

/* Puts item k in the list as a held entry, the page as it is: 1 when it is there after. */
static int Bring(uint32_t k, const char* why)
{
    if (!Following()) return 0;
    g_bring = (int)k;
    int changed = SwitchPage(g_pager.page, why, 1);
    g_bring = -1;
    return changed > 0 && g_pager.shown[k];
}

/* A thrown stratagem names its slot in the list as it was when its code went in. After a page change that slot may
 * hold another: point it at its type's entry, first putting that entry in the list if it is out (or, when no row is
 * free or the pages are locked, changing to the page that holds it). */
static uint64_t CallActivate(uint64_t unused, uint64_t peer, uint32_t* armed, void* where, uint8_t flag)
{
    int was = g_activating_local;
    g_activating_local = peer == LocalPeer();
    uint64_t result = g_activate(unused, peer, armed, where, flag);
    g_activating_local = was;
    return result;
}

static uint64_t Activate(uint64_t unused, uint64_t peer, uint32_t* armed, void* where, uint8_t flag)
{
    uint8_t* list = g_pager.active && armed != NULL && peer == LocalPeer() ? LocalList() : NULL;
    if (list == NULL) return CallActivate(unused, peer, armed, where, flag);
    uint32_t type = armed[0], slot = armed[1], n = Get32(list + LOADOUT_COUNT);
    const uint8_t* record;
    int in_hand = ArmedRow(&record);
    LOG_ONCE(LOG_HAND, "activation: type %u, slot %u (now type %u there), page %u, in-hand record's row %d", type,
             slot + 1, slot < n && slot < GAME_LIST_MAX ? EntryType(list, slot) : 0, g_pager.page + 1, in_hand + 1);
    if (n > GAME_LIST_MAX || (slot < n && EntryType(list, slot) == type)) return CallActivate(unused, peer, armed, where, flag);

    uint32_t i = 0;
    while (i < n && EntryType(list, i) != type) i++;
    if (i == n) FitPages(list);
    if (i == n)
        for (uint32_t k = 0; k < g_pager.items; k++)
            if (!g_pager.gone[k] && Get32(g_pager.state[k]) == type && !g_pager.shown[k])
            {
                if (Bring(k, "a stratagem landing") || SwitchPage(ItemPage(k), "a stratagem in hand", 1) > 0)
                {
                    n = Get32(list + LOADOUT_COUNT);
                    for (i = 0; i < n && EntryType(list, i) != type; i++) {}
                }
                break;
            }
    if (i >= n)
        for (uint32_t c = 0; c < g_pager.parks; c++)
            if (!g_pager.park_gone[c] && Get32(g_pager.park_state[c]) == type)
            {
                /* in hand since before it was parked: back in the list for its use (ParkAsk parks it again after) */
                g_pager.park_want[c] = 1;
                if (SwitchPage(g_pager.page, "a parked stratagem in hand", 1) > 0)
                {
                    n = Get32(list + LOADOUT_COUNT);
                    for (i = 0; i < n && EntryType(list, i) != type; i++) {}
                }
                break;
            }
    if (i >= n)
    {
        LOG_ONCE(LOG_HAND, "activation: type %u (slot %u) is in no page; left to the game", type, slot + 1);
        return CallActivate(unused, peer, armed, where, flag);
    }
    LOG_ONCE(LOG_HAND, "activation: type %u was slot %u, now %u", type, slot + 1, i + 1);
    armed[1] = i;
    uint64_t result = CallActivate(unused, peer, armed, where, flag);
    armed[1] = slot;
    return result;
}

/* The same for a thrown stratagem that ends without being activated: the game stamps the time on the entry in the
 * ball's slot and the HUD row shows it for 2 s. The local player's ball is told by the player's u32 id, known from the
 * in-hand record's twin once a stratagem has been in hand (any ball that ends was). */
static void BallEnded(uint64_t unused, uint32_t player, uint32_t* ball)
{
    uint8_t* list = g_pager.active && ball != NULL && g_local_player != 0 && player == g_local_player ? LocalList() : NULL;
    uint32_t n = list != NULL ? Get32(list + LOADOUT_COUNT) : 0;
    if (list == NULL || n > GAME_LIST_MAX)
    {
        g_ball_ended(unused, player, ball);
        return;
    }
    uint32_t type = ball[0], slot = ball[1], i = 0;
    LOG_ONCE(LOG_HAND, "a thrown stratagem ended without an activation: type %u, slot %u (now type %u there), page %u",
             type, slot + 1, slot < n ? EntryType(list, slot) : 0, g_pager.page + 1);
    if (slot < n && EntryType(list, slot) == type)
    {
        g_ball_ended(unused, player, ball);
        return;
    }
    while (i < n && EntryType(list, i) != type) i++;
    if (i == n)
        for (uint32_t k = 0; k < g_pager.items; k++)
            if (!g_pager.gone[k] && Get32(g_pager.state[k]) == type && !g_pager.shown[k])
            {
                if (Bring(k, "a thrown stratagem that ended"))
                {
                    n = Get32(list + LOADOUT_COUNT);
                    for (i = 0; i < n && EntryType(list, i) != type; i++) {}
                }
                break;
            }
    if (i >= n)
    {
        LOG_ONCE(LOG_HAND, "a thrown stratagem ended: type %u (slot %u) is not in the list; left to the game", type, slot + 1);
        g_ball_ended(unused, player, ball);
        return;
    }
    LOG_ONCE(LOG_HAND, "a thrown stratagem ended: type %u was slot %u, now %u", type, slot + 1, i + 1);
    ball[1] = i;
    g_ball_ended(unused, player, ball);
    ball[1] = slot;
}

static void ListOpen(uint8_t* hud, uint8_t open)
{
    g_list_open(hud, open);
    g_list_is_open = hud != NULL && hud[HUD_LIST_OPEN] != 0;
}

/* ---- uses that rearm --------------------------------------------------------------------------------------------- */

/* HellForge 0.5's "rearms after uses" (a stats option, its docs/modding/stats-mods.md): a ticked stratagem's uses go
 * with no cooldown between them, the cooldown starts once they are spent, and when it ends they come back. HellForge
 * hooks the cooldown start too (this mod's detour runs first and calls its): spent, it notes the list row, and its
 * update refills that row after the cooldown, but only while the row holds the same type; a row seen with another
 * type is forgotten. A page change puts other entries in the rows, so a stratagem spent on one page would stay at 0
 * uses. The same is done here by entry instead of by row: an entry of this mod's (a pick, or a parked entry) that is
 * spent when its cooldown starts is marked, and the update gives it its uses at ready-up back once the cooldown has
 * ended, in the list on whatever row or out of it. A row that kept its entry is refilled by HellForge (its update
 * runs before the mods'), and the mark just goes. The game's own entries that stay on every page are not kept here:
 * their refill is HellForge's alone.
 * Only RVA_COOLDOWN marks: every use starts its cooldown there (research/page-change-findings.md) and it is the one
 * HellForge hooks; RVA_COOLDOWN_SYSTEMS sets a cooldown without a use.
 * The tick is HellForge's StratagemRearm table (SDK 20's hellforge_components.h: a u32 by stratagem type, 1 ticked),
 * read with get_live when the cooldown starts, since it can change while the game runs. An older HellForge has no
 * such table and is not asked, and a type HellForge refuses the tick on (Eagles, Eagle Rearm, team cooldowns, mods'
 * stratagems) has no row: not ticked, and nothing here runs. */
#define REARM_SDK 20u            /* the first SDK whose loader has the table (an older one logs every read of it) */
static int RearmsAfterUses(uint32_t type)
{
    /* HF_FIELD(StratagemRearm, rearms) spelled out: SDK 16's hellforge_components.h has no HfStratagemRearm */
    static const HfField rearms = { "StratagemRearm", 25480438u, 0, 4, HF_TYPE_U32, __LINE__ };
    HfLiveValue live;
    if (hf->version < REARM_SDK) return 0;
    return hf->get_live(self, type, &rearms, &live) != 0 && (uint32_t)live.now.number == 1u;
}

/* Where this mod's entries in the list are now, as a page change finds them (by type, in order): each item's row and
 * each parked entry's, or -1. */
static void FindEntries(const uint8_t* list, uint32_t n, int* found, int* park_row)
{
    uint8_t taken[GAME_LIST_MAX] = { 0 };
    for (uint32_t k = 0; k < MAX_ITEMS; k++) found[k] = -1;
    for (uint32_t k = 0; k < g_pager.items; k++)
    {
        if (!g_pager.shown[k] || g_pager.gone[k]) continue;
        uint32_t type = Get32(g_pager.state[k]), i = 0;
        while (i < n && (taken[i] || EntryType(list, i) != type)) i++;
        if (i == n) continue;
        taken[i] = 1;
        found[k] = (int)i;
    }
    FindParks(list, n, taken, park_row);
}

/* After the game started a cooldown on the local list's entry `slot`: spent and ticked, it is marked. */
static void RearmMark(uint32_t slot)
{
    const uint8_t* list = LocalList();
    uint32_t n = list != NULL ? Get32(list + LOADOUT_COUNT) : 0;
    if (list == NULL || n > GAME_LIST_MAX || slot >= n) return;
    const uint8_t* e = list + LOADOUT_SLOTS + slot * LOADOUT_SLOT;
    uint32_t type = Get32(e);
    if (Get32(e + ENTRY_USES) != 0 || !RearmsAfterUses(type)) return;
    int found[MAX_ITEMS], park_row[GAME_LIST_MAX];
    FindEntries(list, n, found, park_row);
    uint8_t* mark = NULL;
    const uint8_t* fresh = NULL;
    for (uint32_t k = 0; k < g_pager.items; k++)
        if (found[k] == (int)slot) { mark = &g_pager.rearm[k]; fresh = g_pager.fresh[k]; }
    for (uint32_t c = 0; c < g_pager.parks; c++)
        if (park_row[c] == (int)slot) { mark = &g_pager.park_rearm[c]; fresh = g_pager.park_fresh[c]; }
    if (mark == NULL)
    {
        LOG_ONCE(LOG_REARM, "rearm: type %u in row %u is spent and rearms after uses, but its entry is the game's own "
                 "(not a pick or a parked entry): its refill is left to HellForge", type, slot + 1);
        return;
    }
    uint32_t full = Get32(fresh + ENTRY_USES);
    if (*mark || full == 0) return; /* marked by an earlier call for the same use, or nothing to give back */
    *mark = 1;
    LOG_ONCE(LOG_REARM, "rearm: type %u in row %u (page %u shown) is spent and rearms after uses: marked, its %u uses "
             "come back when its cooldown ends, in %d ms, wherever it is then", type, slot + 1, g_pager.page + 1, full,
             (int)(((int64_t)Get64(e + ENTRY_COOLDOWN_END) - (int64_t)Now()) / 1000));
}

/* One marked entry at `now` (NULL: used up, it left the list), with its row (or -1) and its page (0: a parked entry)
 * for the log: 1 once done with, 0 while its cooldown runs. */
static int RearmDone(uint8_t* entry, const uint8_t* fresh, int row, uint32_t page, uint64_t now)
{
    uint32_t type = Get32(fresh), full = Get32(fresh + ENTRY_USES);
    if (entry == NULL)
    {
        LOG_ONCE(LOG_REARM, "rearm: type %u was used up and left the list before its cooldown ended: not refilled",
                 type);
        return 1;
    }
    uint32_t left = Get32(entry + ENTRY_USES);
    if (left == 0 && now < Get64(entry + ENTRY_COOLDOWN_END)) return 0;
    char where[48];
    if (row >= 0) wsprintfA(where, page != 0 ? "in row %d" : "a parked entry in row %d", row + 1);
    else if (page != 0) wsprintfA(where, "out of the list, on page %u", page);
    else lstrcpyA(where, "parked, out of the list");
    if (left != 0)
    {
        LOG_ONCE(LOG_REARM, "rearm: type %u (%s) has %u uses again, not from this mod (HellForge refills a row that "
                 "kept its entry)", type, where, left);
        return 1;
    }
    Put32(entry + ENTRY_USES, full);
    LOG_ONCE(LOG_REARM, "rearm: type %u (%s) refilled now that its cooldown has ended: %u uses", type, where, full);
    return 1;
}

/* Every update: the marked entries whose cooldown has ended get their uses at ready-up back, wherever they are. */
static void RearmTick(void)
{
    if (memchr(g_pager.rearm, 1, sizeof g_pager.rearm) == NULL &&
        memchr(g_pager.park_rearm, 1, sizeof g_pager.park_rearm) == NULL) return;
    uint8_t* list = LocalList();
    uint32_t n = list != NULL ? Get32(list + LOADOUT_COUNT) : 0;
    uint64_t now = Now();
    if (list == NULL || n > GAME_LIST_MAX || now == 0) return;
    int found[MAX_ITEMS], park_row[GAME_LIST_MAX];
    FindEntries(list, n, found, park_row);
    for (uint32_t k = 0; k < g_pager.items; k++)
    {
        if (!g_pager.rearm[k]) continue;
        uint8_t* entry = found[k] >= 0 ? list + LOADOUT_SLOTS + (uint32_t)found[k] * LOADOUT_SLOT : g_pager.state[k];
        /* used up, as a page change tells it (in a full list its row was written over: its state here is its entry) */
        if (g_pager.gone[k] || (g_pager.shown[k] && found[k] < 0 && n < GAME_LIST_MAX)) entry = NULL;
        if (RearmDone(entry, g_pager.fresh[k], found[k], ItemPage(k) + 1, now))
            g_pager.rearm[k] = 0;
    }
    for (uint32_t c = 0; c < g_pager.parks; c++)
    {
        if (!g_pager.park_rearm[c]) continue;
        uint8_t* entry = park_row[c] >= 0 ? list + LOADOUT_SLOTS + (uint32_t)park_row[c] * LOADOUT_SLOT :
                         g_pager.park_state[c];
        if (g_pager.park_gone[c] || ParkUsedUp(c, park_row, n)) entry = NULL;
        if (RearmDone(entry, g_pager.park_fresh[c], park_row[c], 0, now)) g_pager.park_rearm[c] = 0;
    }
}

/* ---- Eagles ------------------------------------------------------------------------------------------------------ */

/* The game keeps its Eagles together only within the list: a cooldown starting on one Eagle (or on Eagle Rearm) is
 * given to the other Eagles there, and the rearm refills their uses. Eagles on another page get the same here, and
 * they count when the game asks whether any Eagle still has uses left (it starts the rearm by itself when none has) or
 * whether any is below its full uses. */

/* A type's info row from the table the game uses, or NULL. The lea names the table: the game's own, of INFO_VANILLA
 * types, unless a mod adds stratagems. Then HellForge has moved it (and patched the lea) to one with room for
 * INFO_MOVED types (0.4) or more (0.5: 1,024 more than the game's), and RVA_G_STRATAGEM_ROWS holds how many it has.
 * 0.5 keeps that number there; on 0.4 the game sets it back to 149 when it loads its stratagem settings again. */
static const uint8_t* Info(uint32_t type)
{
    const uint8_t* lea = (const uint8_t*)(game + RVA_COOLDOWN_TABLE);
    int32_t disp;
    memcpy(&disp, lea + 3, 4);
    const uint8_t* const* table = (const uint8_t* const*)(lea + 7 + disp);
    uint32_t types = INFO_VANILLA;
    if ((uintptr_t)table != game + RVA_STRATAGEM_INFO)
    {
        types = Get32((const uint8_t*)(game + RVA_G_STRATAGEM_ROWS));
        if (types < INFO_MOVED) types = INFO_MOVED;
    }
    return type != 0 && type < types ? table[type] : NULL;
}

static int IsEagle(uint32_t type)
{
    const uint8_t* info = Info(type);
    return info != NULL && Get32(info + INFO_LINKED) == TYPE_EAGLE_REARM;
}

static int OnPage(uint32_t k) { return k < MAX_ITEMS && g_pager.shown[k]; }

/* After the game started a cooldown on the local list's entry `slot`. */
static void MirrorEagles(uint32_t slot)
{
    const uint8_t* list = g_eagles_ok ? LocalList() : NULL;
    if (list == NULL || slot >= Get32(list + LOADOUT_COUNT) || slot >= GAME_LIST_MAX) return;
    const uint8_t* from = list + LOADOUT_SLOTS + slot * LOADOUT_SLOT;
    uint32_t type = Get32(from);
    int rearm = type == TYPE_EAGLE_REARM;
    if (!rearm && !IsEagle(type)) return;
    uint64_t now = Now(), end = Get64(from + ENTRY_COOLDOWN_END);
    uint32_t followed = 0;
    for (uint32_t k = 0; k < g_pager.items; k++)
    {
        uint32_t t = Get32(g_pager.state[k]);
        if (g_pager.gone[k] || OnPage(k) || t == type || !IsEagle(t)) continue;
        Put64(g_pager.state[k] + ENTRY_COOLDOWN_END, end);
        Put64(g_pager.state[k] + ENTRY_START, now);
        if (rearm) Put32(g_pager.state[k] + ENTRY_USES, Get32(g_pager.fresh[k] + ENTRY_USES));
        followed++;
    }
    if (followed == 0) return;
    LOG_ONCE(LOG_EAGLE, "%s (type %u, row %u): %u Eagle(s) on other pages follow, cooldown ends in %d ms",
             rearm ? "Eagle Rearm" : "Eagle", type, slot + 1, followed, (int)(((int64_t)end - (int64_t)now) / 1000));
    if (!rearm) return;
    /* the game refills the list's Eagles with uses it computes; the other pages' get their uses at ready-up */
    uint32_t n = Get32(list + LOADOUT_COUNT);
    for (uint32_t i = 0; i < n; i++)
    {
        uint32_t t = EntryType(list, i);
        if (!IsEagle(t)) continue;
        for (uint32_t k = 0; k < g_pager.items; k++)
            if (Get32(g_pager.fresh[k]) == t)
                LOG_ONCE(LOG_EAGLE, "Eagle Rearm: type %u in the list has %u uses, %u at ready-up", t,
                         Get32(list + LOADOUT_SLOTS + i * LOADOUT_SLOT + ENTRY_USES),
                         Get32(g_pager.fresh[k] + ENTRY_USES));
    }
}

static void Cooldown(uint8_t* history, uint64_t peer, uint32_t slot, uint8_t set_start, float seconds)
{
    g_cooldown(history, peer, slot, set_start, seconds);
    if (!g_eagles_ok || !g_pager.active || peer != LocalPeer()) return;
    const uint8_t* list = LocalList();
    if (list != NULL && slot < Get32(list + LOADOUT_COUNT) && slot < GAME_LIST_MAX)
    {
        const uint8_t* e = list + LOADOUT_SLOTS + slot * LOADOUT_SLOT;
        LOG_ONCE(LOG_HAND, "used: type %u in row %u (page %u), its call-in ends in %d ms", Get32(e), slot + 1,
                 g_pager.page + 1, (int)(((int64_t)Get64(e + ENTRY_CALL_END) - (int64_t)Now()) / 1000));
    }
    MirrorEagles(slot);
    RearmMark(slot);
}

static void CooldownSystems(uint64_t peer, uint32_t slot, uint8_t set_start, float seconds)
{
    g_cooldown_systems(peer, slot, set_start, seconds);
    if (g_pager.active && peer == LocalPeer()) MirrorEagles(slot);
}

/* An Eagle on another page with uses left. */
static int EagleLeft(int below_full)
{
    for (uint32_t k = 0; k < g_pager.items && g_eagles_ok; k++)
    {
        if (g_pager.gone[k] || OnPage(k) || !IsEagle(Get32(g_pager.state[k]))) continue;
        uint32_t uses = Get32(g_pager.state[k] + ENTRY_USES);
        if (below_full ? uses < Get32(g_pager.fresh[k] + ENTRY_USES) : uses != 0) return 1;
    }
    return 0;
}

/* Asked by the local player's activation (its call that starts the rearm by itself), or by effects. Only the first is
 * answered for the pages: the player's u32 id is not mapped here (the game's own mapping reads out of bounds for an id
 * it doesn't know). */
static uint8_t EaglesSpent(uint8_t* unused, uint32_t player)
{
    uint8_t spent = g_eagles_spent(unused, player);
    if (spent && g_pager.active && g_activating_local && EagleLeft(0))
    {
        LOG_ONCE(LOG_EAGLE, "the list's Eagles are spent, but not those on other pages: no rearm by itself yet");
        return 0;
    }
    return spent;
}

static uint8_t EaglesUsed(uint8_t* unused, uint8_t* list)
{
    uint8_t used = g_eagles_used(unused, list);
    if (used || !g_pager.active || list == NULL || list != LocalList() || !EagleLeft(1)) return used;
    /* an Eagle on another page is below its full uses: Eagle Rearm shows (it is asked for that) on every page, or
     * with page_rearm = off only on the pages that hold an Eagle, as in a list of the game's own */
    if (g_page_rearm) return 1;
    uint32_t n = Get32(list + LOADOUT_COUNT);
    for (uint32_t i = 0; i < n && i < GAME_LIST_MAX; i++)
        if (IsEagle(EntryType(list, i))) return 1;
    return 0;
}

/* ---- the page label ---------------------------------------------------------------------------------------------- */

/* "page/pages" at the top right of the in-mission list, while it is open and the picks are in pages. A text node of
 * the game's own kind, made the way a row makes its name (same font, colour, alpha and layer) and given its text the
 * way the row update gives a name, as a child of the list's first row: anchored and pivoted at the top right, so it
 * sits on the row's top right corner, LABEL_Y above it. All of it happens in the list's own update, on its thread.
 * The UI's y grows upwards. */
#define LABEL_X 0.0f
#define LABEL_Y 26.0f
#define LABEL_ALPHA 0.7f          /* the row names' (0x1835FEB) */
#define LABEL_LISTS 8u

typedef struct { uint8_t* list; uint8_t* node; int logged; } Label;
static Label g_labels[LABEL_LISTS];
static uint32_t g_label_next;
static int g_label_ok;            /* the label's code matched */

static int Linked(const uint8_t* parent, const uint8_t* node)
{
    const uint8_t* child = *(uint8_t* const*)(parent + NODE_FIRST_CHILD);
    for (uint32_t steps = 0; child != NULL && steps < 256; steps++, child = *(uint8_t* const*)(child + NODE_NEXT))
        if (child == node) return 1;
    return 0;
}

static Label* FindLabel(const uint8_t* list)
{
    for (uint32_t i = 0; i < LABEL_LISTS; i++)
        if (g_labels[i].list == list) return &g_labels[i];
    return NULL;
}

/* The label of this list, made (again) when it is not in the first row's children: the first time, and after the list
 * is built again (a row's init empties its children). A list at a new address gets a new node, and an old node is
 * never freed or reused for another list: an old list still alive may still have it in its children. */
static uint8_t* LabelOf(uint8_t* list)
{
    uint8_t* row0 = list + HUD_ROW0;
    if (*(uint8_t* const*)(row0 + NODE_CONTEXT) == NULL) return NULL;
    Label* l = FindLabel(list);
    if (l == NULL)
    {
        uint8_t* node = (uint8_t*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, TEXT_NODE_SIZE);
        if (node == NULL) return NULL;
        l = &g_labels[g_label_next++ % LABEL_LISTS];
        l->list = list;
        l->node = node;
        l->logged = 0;
    }
    uint8_t* node = l->node;
    if (*(uint8_t* const*)(node + NODE_PARENT) == row0 && Linked(row0, node)) return node;

    static const float kColor[3] = { 1.0f, 0.984f, 0.847f }; /* the row names' (0x21E2D20, y z w) */
    memset(node, 0, TEXT_NODE_SIZE);
    text_init(node);
    memcpy(node + NODE_CONTEXT, row0 + NODE_CONTEXT, 8); /* the font comes from the context: the list's */
    text_font(node, TEXT_STYLE_ROW, 1, 1, 1.0f, 0);
    node_set_position(node, Vec2(LABEL_X, LABEL_Y));
    node_set_pivot(node, Vec2(1.0f, 1.0f));
    node_set_anchor(node, Vec2(1.0f, 1.0f));
    node_set_alpha(node, LABEL_ALPHA);
    node_set_color(node, kColor);
    node_set_layer(node, LAYER_ROW_TEXT);
    node_set_visible(node, 0);
    node_add_child(row0, node, 0);
    l->logged = 0;
    LOG_ONCE(LOG_LABEL, "page label made: list %p, first row %p, node %p, context %p", (void*)list, (void*)row0,
             (void*)node, *(void* const*)(row0 + NODE_CONTEXT));
    return node;
}

static void LabelText(uint8_t* node, const char* text)
{
    char* now = (char*)node + TEXT_BUFFER;
    if (strcmp(now, text) == 0) return;
    lstrcpynA(now, text, TEXT_MAX);
    uint64_t cache = Get64(node + TEXT_CACHE);
    if (cache != 0)
    {
        text_release(0, cache);
        memset(node + TEXT_CACHE, 0, 8);
    }
    text_changed(node);
    node_layout(node);
}

/* For the test of a call-in across a page change: for some seconds after a change, each HUD row's entry index, type,
 * state (3: being called in or flashing after), flash time and call-in time left, logged when its type or state
 * changes. */
#define ROW_STRIDE 14176u
#define ROW_INDEX 14152u          /* u32: the list entry it shows */
#define ROW_TYPE 14156u
#define ROW_STATE 14168u
#define ROW_FLASH 14084u          /* float seconds */
#define ROW_CALL_LEFT 14104u      /* float seconds */
#define HUD_ROWS 16u

static void LogRows(const uint8_t* list)
{
    static uint32_t last[HUD_ROWS][2];
    static uint64_t window;
    uint64_t now = Now();
    if (now == 0 || now >= g_view_until) return;
    int first = window != g_view_until; /* the first frame after a change: every row of the list */
    window = g_view_until;
    const uint8_t* local = LocalList();
    uint32_t count = local != NULL ? Get32(local + LOADOUT_COUNT) : HUD_ROWS;
    if (first)
    {
        const uint8_t* record;
        int armed = ArmedRow(&record);
        LOG_ONCE(LOG_ROWS, "HUD after the change: in-hand record's row %d (type %u), list +227100 %d, +227104 %d", armed + 1,
                 record != NULL ? Get32(record + ARMED_TYPE) : 0, (int)Get32(list + 227100u), (int)Get32(list + 227104u));
    }
    for (uint32_t r = 0; r < HUD_ROWS && r < count; r++)
    {
        const uint8_t* row = list + HUD_ROW0 + r * ROW_STRIDE;
        uint32_t type = Get32(row + ROW_TYPE), state = Get32(row + ROW_STATE);
        float flash, left;
        memcpy(&flash, row + ROW_FLASH, 4);
        memcpy(&left, row + ROW_CALL_LEFT, 4);
        int changed = last[r][0] != type || last[r][1] != state;
        last[r][0] = type;
        last[r][1] = state;
        if (!first && !changed) continue;
        LOG_ONCE(LOG_ROWS, "HUD row %u: entry %u, type %u, state %u, flash %d ms, call-in left %d ms (page %u)", r + 1,
                 Get32(row + ROW_INDEX) + 1, type, state, (int)(flash * 1000.0f), (int)(left * 1000.0f),
                 g_pager.page + 1);
    }
}

/* Asks the game about each parked entry, the way it asks about the list's own for the HUD rows, and from the same
 * place (the HUD list's update): a copy of the local list that holds the parked entries instead. The game update
 * (Tick) then puts them in the list or takes them out. Only while the list's update has someone to show, as the game's
 * own rows are only then (it compares its third argument with a global first, 0x1834A1E: cmp r8d, [rip + ...]). */
static void ParkAsk(uint32_t shown)
{
    static ULONGLONG last;
    static uint8_t copy[LOADOUT_SIZE];
    uint32_t parks = g_pager.parks;
    if (!g_park_ok || !g_pager.active || parks == 0 || parks > GAME_LIST_MAX || !g_in_mission) return;
    const uint8_t* cmp = (const uint8_t*)(game + RVA_LIST_UPDATE + 14);
    int32_t disp;
    memcpy(&disp, cmp + 3, 4);
    if (shown == Get32(cmp + 7 + disp)) return;
    ULONGLONG ms = GetTickCount64();
    if (ms - last < PARK_EVERY_MS) return;
    last = ms;
    const uint8_t* list = LocalList();
    const uint8_t* stratagems = *(const uint8_t* const*)(game + RVA_G_STRATAGEMS);
    if (list == NULL || stratagems == NULL) return;
    memcpy(copy, list, LOADOUT_SIZE);
    memset(copy + LOADOUT_SLOTS, 0, GAME_LIST_MAX * LOADOUT_SLOT);
    for (uint32_t c = 0; c < parks; c++) memcpy(copy + LOADOUT_SLOTS + c * LOADOUT_SLOT, g_pager.park_state[c], 8);
    Put32(copy + LOADOUT_COUNT, parks);
    for (uint32_t c = 0; c < parks; c++)
        if (!g_pager.park_gone[c] && Get32(copy + LOADOUT_SLOTS + c * LOADOUT_SLOT) != 0)
            g_pager.park_want[c] = g_available(stratagems, copy, c) != 0;
}

/* What a HUD row keeps of the entry it showed before, after a change of the list:
 *   its flash (row + ROW_FLASH): "being called in" held for 1.5 s after the entry's call-in ended. While it is above 0,
 *     HudStratagemRow_Update keeps the row's state and only counts it down, whatever entry the row shows by then. A
 *     row that had no entry also starts one, for an entry called in at any time before (seen in game, 0.2.0);
 *   its linger (row + ROW_LINGER): the row stays shown with the list closed for 2 or 3 s after its state changed from
 *     "on cooldown" to "ready", or from "in hand" or "being called in" to another. An entry on cooldown replaced by
 *     one that is ready looks like that change: the new entry showed by itself, with its code, after the list closed.
 * The rows that show another entry lose both, before and after the list's update: every list that updates within
 * FLASH_LIVE_MS of the change (so not only the first one to come by, and for the updates the states settle in). */
#define ROW_LINGER 14080u         /* float seconds */
static void SettleRows(uint8_t* list)
{
    LONG rows = g_flash_rows;
    if (rows == 0 || list == NULL) return;
    if (GetTickCount64() > (ULONGLONG)g_flash_until)
    {
        InterlockedAnd(&g_flash_rows, ~rows);
        return;
    }
    for (uint32_t r = 0; r < HUD_ROWS; r++)
    {
        uint8_t* row = list + HUD_ROW0 + r * ROW_STRIDE;
        uint32_t entry = Get32(row + ROW_INDEX);
        float flash, linger;
        memcpy(&flash, row + ROW_FLASH, 4);
        memcpy(&linger, row + ROW_LINGER, 4);
        if (entry >= GAME_LIST_MAX || ((rows >> entry) & 1) == 0) continue;
        if (flash > 0.0f)
        {
            LOG_ONCE(LOG_HUD, "HUD row %u (entry %u, state %u): its flash of %d ms cleared after the change", r + 1,
                     entry + 1, Get32(row + ROW_STATE), (int)(flash * 1000.0f));
            memset(row + ROW_FLASH, 0, 4);
        }
        if (linger > 0.0f)
        {
            LOG_ONCE(LOG_HUD, "HUD row %u (entry %u, state %u): its linger of %d ms cleared after the change", r + 1,
                     entry + 1, Get32(row + ROW_STATE), (int)(linger * 1000.0f));
            memset(row + ROW_LINGER, 0, 4);
        }
    }
}

static void ListUpdate(uint8_t* list, float a, uint32_t b, float c)
{
    SettleRows(list);
    g_list_update(list, a, b, c);
    SettleRows(list);
    ParkAsk(b);
    if (list != NULL && list[HUD_LIST_OPEN] != 0) InterlockedExchange64(&g_list_seen, (LONG64)GetTickCount64());
    if (list != NULL && g_pager.active) LogRows(list);
    if (list == NULL || !g_label_ok) return;
    int show = g_pager.active && g_pager.pages >= 2 && list[HUD_LIST_OPEN] != 0;
    if (!show)
    {
        Label* l = FindLabel(list);
        if (l != NULL && Get64(l->node + NODE_PARENT) == (uint64_t)(uintptr_t)(list + HUD_ROW0))
            node_set_visible(l->node, 0);
        return;
    }
    uint8_t* node = LabelOf(list);
    if (node == NULL) return;
    char text[24];
    wsprintfA(text, "%u/%u", g_pager.page + 1, g_pager.pages);
    LabelText(node, text);
    node_set_visible(node, 1);
    Label* l = FindLabel(list);
    if (l != NULL && l->logged < 2)
    {
        /* the second frame too: the size comes from the layout */
        l->logged++;
        float size[2], row[2];
        memcpy(size, node + NODE_SIZE_X, 8);
        memcpy(row, list + HUD_ROW0 + NODE_SIZE_X, 8);
        LOG_ONCE(LOG_LABEL, "page label shows \"%s\": its size %d x %d, the first row's %d x %d", text, (int)size[0],
                 (int)size[1], (int)row[0], (int)row[1]);
    }
}

static int GameFocused(void)
{
    DWORD pid = 0;
    HWND window = GetForegroundWindow();
    if (window != NULL) GetWindowThreadProcessId(window, &pid);
    return pid == GetCurrentProcessId();
}

/* ---- the mouse wheel --------------------------------------------------------------------------------------------- */

/* GetAsyncKeyState has no wheel, and the mod has no way into the game's own input on its update, so a low-level mouse
 * hook on a thread of the mod's own sees the wheel. While the list is open with pages and the game has focus, each
 * notch (120) counts a step, up = next page (the previous with page_wheel_invert), and the wheel message goes no
 * further (best effort: a game reading raw input may still see it). The game update takes the steps. "Open" expires by itself (g_wheel_until, renewed by
 * every game update that sees the list open and, with the label's hook, drawn), so the wheel is never kept from
 * anything else if the game stops updating or the list goes away without closing. */
#define WHEEL_LIVE_MS 250u
static volatile LONG64 g_wheel_until; /* GetTickCount64 */
static volatile LONG g_wheel_steps;   /* + next, - previous */
static HHOOK g_mouse_hook;
static HANDLE g_wheel_thread;
static DWORD g_wheel_thread_id;

static LRESULT CALLBACK MouseHook(int code, WPARAM message, LPARAM data)
{
    static int rest; /* a high-resolution wheel's part of a notch */
    if (code == HC_ACTION && message == WM_MOUSEWHEEL)
    {
        if (GetTickCount64() >= (ULONGLONG)g_wheel_until || !GameFocused()) rest = 0;
        else
        {
            rest += (short)HIWORD(((const MSLLHOOKSTRUCT*)data)->mouseData);
            LONG up = g_wheel_invert ? -1 : 1;
            for (; rest >= WHEEL_DELTA; rest -= WHEEL_DELTA) InterlockedExchangeAdd(&g_wheel_steps, up);
            for (; rest <= -WHEEL_DELTA; rest += WHEEL_DELTA) InterlockedExchangeAdd(&g_wheel_steps, -up);
            return 1;
        }
    }
    return CallNextHookEx(NULL, code, message, data);
}

static DWORD WINAPI WheelThread(void* unused)
{
    (void)unused;
    HMODULE module = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)(void*)MouseHook, &module);
    MSG msg;
    PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE); /* the thread's message queue, for WM_QUIT */
    g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, MouseHook, module, 0);
    if (g_mouse_hook == NULL)
    {
        LOG_ONCE(LOG_WHEEL, "mouse wheel: no mouse hook (error %lu); the page keys still work", GetLastError());
        return 0;
    }
    while (GetMessageW(&msg, NULL, 0, 0) > 0) DispatchMessageW(&msg);
    UnhookWindowsHookEx(g_mouse_hook);
    g_mouse_hook = NULL;
    return 0;
}

static void StartWheel(void)
{
    if (!g_wheel_on || g_wheel_thread != NULL) return;
    g_wheel_thread = CreateThread(NULL, 0, WheelThread, NULL, 0, &g_wheel_thread_id);
    if (g_wheel_thread == NULL) hf->log(self, "mouse wheel: no thread (error %lu); the page keys still work", GetLastError());
}

static void StopWheel(void)
{
    InterlockedExchange64(&g_wheel_until, 0);
    if (g_wheel_thread == NULL) return;
    PostThreadMessageW(g_wheel_thread_id, WM_QUIT, 0, 0);
    CloseHandle(g_wheel_thread); /* not waited for: the DLL stays loaded, and the hook goes when the thread ends */
    g_wheel_thread = NULL;
}

/* ---- every game update ------------------------------------------------------------------------------------------- */

/* The stratagem in hand, every update: the in-hand record is kept on the row its entry is in, an entry in hand that is
 * out of the list is put in it, and a held entry that is done (not in hand any more, landed and called in) leaves the
 * list again, so the rows the page leaves free are free for the next. */
static void FollowHand(ULONGLONG ms)
{
    Hand hand;
    int in_hand = HandOf(&hand); /* (also learns the local player's id, for BallEnded) */
    if (g_hand_moved.pending)
    {
        /* the record this mod wrote an update ago: does the game keep the row? */
        g_hand_moved.pending = 0;
        if (!in_hand) LOG_ONCE(LOG_HAND, "in hand: an update after type %u's record was pointed at row %u, no record is "
                               "there", g_hand_moved.type, g_hand_moved.row + 1);
        else
            LOG_ONCE(LOG_HAND, "in hand: an update after type %u's record was pointed at row %u, it names type %u, row %u"
                     "; its twin row %d%s", g_hand_moved.type, g_hand_moved.row + 1, hand.type, hand.row + 1,
                     hand.twin != NULL ? (int)Get32(hand.twin + TWIN_ROW) + 1 : 0,
                     hand.type == g_hand_moved.type && hand.row == g_hand_moved.row ? " (kept)" : " (NOT kept)");
    }
    uint8_t* list = Following() ? LocalList() : NULL;
    uint32_t n = list != NULL ? Get32(list + LOADOUT_COUNT) : 0;
    if (list == NULL || n > GAME_LIST_MAX) return;

    /* The record names a row that holds another entry. Not acted on at once: when the stratagem list opens, the record
     * shows for one update with the type and row of the last stratagem thrown, before the game clears it or the next
     * code fills it (seen in game, 0.2.0: that stratagem was put in the list of the page shown, for nothing). */
    static uint32_t odd_type, odd_row;
    static ULONGLONG odd_since;
    int odd = in_hand && !(hand.row < n && EntryType(list, hand.row) == hand.type);
    if (!odd) odd_since = 0;
    else if (odd_since == 0 || odd_type != hand.type || odd_row != hand.row)
    {
        odd_type = hand.type;
        odd_row = hand.row;
        odd_since = ms;
    }
    if (odd && ms - odd_since >= HAND_SETTLE_MS)
    {
        /* still so (the list changed between the code and the hand, or in a way this mod did not make): its type's
         * entry, put in the list first if it is out */
        static ULONGLONG tried;      /* the list is not written again every update for an entry that finds no row */
        static uint32_t said_type, said_row;
        uint32_t i = 0;
        while (i < n && EntryType(list, i) != hand.type) i++;
        if (i == n && ms - tried >= 250)
            for (uint32_t k = 0; k < g_pager.items; k++)
                if (!g_pager.gone[k] && Get32(g_pager.state[k]) == hand.type && !g_pager.shown[k])
                {
                    tried = ms;
                    g_refitting = 1;
                    if (Bring(k, "a stratagem in hand"))
                    {
                        n = Get32(list + LOADOUT_COUNT);
                        for (i = 0; i < n && EntryType(list, i) != hand.type; i++) {}
                    }
                    g_refitting = 0;
                    break;
                }
        if (i < n) HandMove(hand.type, hand.row, i, n, "its row held another entry");
        else if (said_type != hand.type || said_row != hand.row)
        {
            said_type = hand.type;
            said_row = hand.row;
            LOG_ONCE(LOG_HAND, "in hand: type %u's record names row %u, which holds type %u, and the type is not in the "
                     "list", hand.type, hand.row + 1, hand.row < n ? EntryType(list, hand.row) : 0);
        }
    }

    uint64_t now = Now();
    int done = 0;
    for (uint32_t k = 0; k < g_pager.items; k++)
    {
        if (!g_pager.held[k] || g_pager.gone[k]) continue;
        uint32_t type = Get32(g_pager.state[k]), i = 0;
        if (in_hand && hand.type == type)
        {
            g_pager.held_until[k] = ms + HELD_GRACE_MS;
            continue;
        }
        while (i < n && EntryType(list, i) != type) i++;
        if (i < n && CallingIn(list + LOADOUT_SLOTS + i * LOADOUT_SLOT, now)) continue;
        if (ms >= g_pager.held_until[k]) done = 1;
    }
    if (done)
    {
        g_refitting = 1;
        SwitchPage(g_pager.page, "a held stratagem is done", 0);
        g_refitting = 0;
    }
}

/* The list is still the mission's: one of the game's entries it went to the mission with (Reinforce, Resupply...) is
 * in it. When the mission ends the game puts the profile's loadout, picks only, in the same list, some seconds before
 * it resets it and while the game's state is still the mission's. Those picks are the pages' own types, so the update
 * took the list for a page too full and cut it down to one (seen in the logs up to 0.2.0's first build: 16 -> 14, and
 * 16 -> 13 with another page's entries). Nothing was seen to go wrong after, but the list is not this mod's then. */
static int MissionList(const uint8_t* list)
{
    uint32_t n = Get32(list + LOADOUT_COUNT);
    if (g_pager.fixed == 0) return 1;
    for (uint32_t i = 0; i < n && i < GAME_LIST_MAX; i++)
        for (uint32_t j = 0; j < g_pager.fixed; j++)
            if (EntryType(list, i) == g_pager.fixed_types[j]) return 1;
    return 0;
}

struct StratagemTarget {
    MssStratagemSlot slot;
    uint8_t* entry;
    int row;
};

struct StratagemTargets {
    uint8_t* list = nullptr;
    uint32_t rows = 0, count = 0;
    bool vanilla_rearm = false;
    std::array<StratagemTarget, MSS_STRATAGEM_MAX> slots;
};

static_assert(MSS_STRATAGEM_MAX >= MAX_ITEMS + 2 * GAME_LIST_MAX);

static bool CollectStratagemTargets(uint64_t peer, uintptr_t loadout, uint64_t now, StratagemTargets& result)
{
    if (!hf || !g_eagles_ok || !g_pager.active || !g_pager.checked || !peer || !now ||
        hf->game_state(self) != HF_STATE_MISSION || peer != LocalPeer()) return false;
    auto* list = LocalList();
    if (!list || reinterpret_cast<uintptr_t>(list) != loadout || !MissionList(list)) return false;
    const auto n = Get32(list + LOADOUT_COUNT);
    if (n > GAME_LIST_MAX) return false;
    result.list = list;
    result.rows = n;

    int found[MAX_ITEMS], parked[GAME_LIST_MAX];
    FindEntries(list, n, found, parked);
    std::array<bool, GAME_LIST_MAX> taken{};
    auto add = [&](uint32_t key, uint8_t* entry, int row, uint32_t initial, uint32_t flags, uint32_t page) {
        const uint32_t type = Get32(entry);
        const uint64_t end = Get64(entry + ENTRY_COOLDOWN_END);
        if (type == TYPE_EAGLE_REARM && end > now && end != UINT64_MAX) result.vanilla_rearm = true;
        if (row >= 0) flags |= MSS_SLOT_VISIBLE;
        if (!(flags & MSS_SLOT_PARKED) && IsEagle(type)) flags |= MSS_SLOT_EAGLE;
        result.slots[result.count++] = {{key, type, Get32(entry + ENTRY_USES), initial, flags, page, end}, entry, row};
    };
    for (uint32_t k = 0; k < g_pager.items; ++k)
    {
        const int row = found[k];
        if (row >= 0) taken[row] = true;
        if (g_pager.gone[k]) continue;
        if (g_pager.shown[k] && row < 0)
        {
            if (IsEagle(Get32(g_pager.state[k]))) return false;
            if (n < GAME_LIST_MAX) continue; /* A visible entry removed by the game was spent. */
        }
        auto* entry = row >= 0 ? list + LOADOUT_SLOTS + row * LOADOUT_SLOT : g_pager.state[k];
        add(k, entry, row, Get32(g_pager.fresh[k] + ENTRY_USES), MSS_SLOT_PAGED, ItemPage(k));
    }
    for (uint32_t k = 0; k < g_pager.parks; ++k)
    {
        const int row = parked[k];
        if (row >= 0) taken[row] = true;
        if (g_pager.park_gone[k] || ParkUsedUp(k, parked, n)) continue;
        auto* entry = row >= 0 ? list + LOADOUT_SLOTS + row * LOADOUT_SLOT : g_pager.park_state[k];
        add(0x40000000u | k, entry, row, Get32(g_pager.park_fresh[k] + ENTRY_USES), MSS_SLOT_PARKED, MSS_SLOT_NO_PAGE);
    }
    for (uint32_t row = 0; row < n; ++row)
    {
        if (taken[row]) continue;
        auto* entry = list + LOADOUT_SLOTS + row * LOADOUT_SLOT;
        const uint32_t type = Get32(entry);
        uint32_t duplicate = 0;
        for (uint32_t i = 0; i < row; ++i)
            if (!taken[i] && EntryType(list, i) == type) ++duplicate;
        const uint32_t key = 0x80000000u | (type << 4) | duplicate;
        add(key, entry, static_cast<int>(row), 0, 0, MSS_SLOT_NO_PAGE);
    }
    std::sort(result.slots.begin(), result.slots.begin() + result.count,
        [](const StratagemTarget& a, const StratagemTarget& b) { return a.slot.key < b.slot.key; });
    return true;
}

extern "C" HF_MOD_EXPORT int mss_stratagem_slots_v1(uint64_t peer, uintptr_t loadout, uint64_t now,
                                                     MssStratagemScan* out, const MssEagleRefill* changes, uint32_t count)
{
    if ((count ? changes == nullptr || count > MAX_ITEMS : out == nullptr || changes != nullptr)) return 0;
    StratagemTargets targets;
    if (!CollectStratagemTargets(peer, loadout, now, targets)) return 0;
    if (!count)
    {
        out->count = targets.count;
        out->vanilla_eagle_rearm = targets.vanilla_rearm;
        for (uint32_t i = 0; i < targets.count; ++i) out->slots[i] = targets.slots[i].slot;
        return 1;
    }
    if (targets.vanilla_rearm) return 0;

    uint8_t* copy = targets.list + (0xa28u - HISTORY_LIST); /* PlayerHistory's loaded copy */
    bool matching_copy = Get32(copy + LOADOUT_COUNT) == targets.rows;
    for (uint32_t i = 0; matching_copy && i < targets.rows; ++i)
        matching_copy = EntryType(copy, i) == EntryType(targets.list, i);

    struct Word { uint8_t* entry; uint32_t type, before; };
    std::array<Word, 2 * MAX_ITEMS> writes;
    size_t write_count = 0;
    uint32_t match = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto& change = changes[i];
        while (match < targets.count && targets.slots[match].slot.key < change.key) ++match;
        if (match == targets.count) return 0;
        const auto& target = targets.slots[match++];
        if (!(target.slot.flags & MSS_SLOT_EAGLE) || target.slot.key != change.key || target.slot.type != change.type ||
            target.slot.uses != change.expected_uses ||
            change.expected_uses >= change.limit || change.limit > MSS_EAGLE_MAX_USES) return 0;
        writes[write_count++] = {target.entry, change.type, change.expected_uses};
        if (matching_copy && target.row >= 0)
        {
            auto* mirror = copy + LOADOUT_SLOTS + target.row * LOADOUT_SLOT;
            if (Get32(mirror + ENTRY_USES) == change.expected_uses)
                writes[write_count++] = {mirror, change.type, change.expected_uses};
        }
    }
    auto matches = [](const Word& word, uint32_t uses) {
        return Get32(word.entry) == word.type && Get32(word.entry + ENTRY_USES) == uses;
    };
    auto replace = [&](const Word& word, uint32_t before, uint32_t after) {
        return matches(word, before) && InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(word.entry + ENTRY_USES),
            static_cast<LONG>(after), static_cast<LONG>(before)) == static_cast<LONG>(before);
    };
    for (size_t i = 0; i < write_count; ++i)
    {
        const Word& word = writes[i];
        MEMORY_BASIC_INFORMATION page{};
        if (reinterpret_cast<uintptr_t>(word.entry + ENTRY_USES) % alignof(LONG) != 0 ||
            !VirtualQuery(word.entry + ENTRY_USES, &page, sizeof page) || page.State != MEM_COMMIT ||
            (page.Protect != PAGE_READWRITE && page.Protect != PAGE_WRITECOPY) ||
            !matches(word, word.before)) return 0;
    }
    size_t applied = 0;
    while (applied < write_count && replace(writes[applied], writes[applied].before, writes[applied].before + 1)) ++applied;
    bool verified = applied == write_count;
    for (size_t i = 0; verified && i < write_count; ++i) verified = matches(writes[i], writes[i].before + 1);
    if (verified) return static_cast<int>(count);
    while (applied)
    {
        const Word& word = writes[--applied];
        replace(word, word.before + 1, word.before);
    }
    return -1;
}

/* The page keys and the wheel, while the list is open. */
static void Tick(HfMod* mod, float dt, void* user)
{
    (void)mod; (void)dt; (void)user;
    static int was_prev, was_next;
    int prev = (GetAsyncKeyState((int)g_key_prev) & 0x8000) != 0, next = (GetAsyncKeyState((int)g_key_next) & 0x8000) != 0;
    int press_prev = prev && !was_prev, press_next = next && !was_next;
    was_prev = prev;
    was_next = next;
    ULONGLONG ms = GetTickCount64();
    /* What other mods (or the mission) added to the list since the last update: counted, taken into the pages, and if
     * the list is then fuller than a page allows, the page is put in again so the rows left free are free again (the
     * next addition needs them). With page_lock = on, held back like any page change while a stratagem is coming in. */
    int mission = hf->game_state(self) == HF_STATE_MISSION;
    InterlockedExchange(&g_in_mission, mission);
    /* a list that is not the mission's (any more, or yet) is left as it is: no refit, no page change */
    static int was_ours = 1;
    const uint8_t* ours_list = g_pager.active && mission ? LocalList() : NULL;
    int ours = ours_list != NULL && MissionList(ours_list);
    if (ours_list != NULL && ours != was_ours)
    {
        was_ours = ours;
        if (ours) LOG_ONCE(LOG_PAGE, "pages: the list is the mission's again");
        else
            LOG_ONCE(LOG_PAGE, "pages: none of the game's %u entries from ready-up are in the list (%u entries; the "
                     "mission is over?): the list is left as it is", g_pager.fixed, Get32(ours_list + LOADOUT_COUNT));
    }
    if (g_pager.active && mission && ours)
    {
        const uint8_t* now = LocalList();
        uint32_t n = now != NULL ? Get32(now + LOADOUT_COUNT) : 0;
        if (now != NULL && !g_pager.checked && n >= g_pager.in_record && n <= GAME_LIST_MAX)
        {
            /* the record the pages were set up from must be this player's: its picks are in this player's list */
            uint8_t taken[GAME_LIST_MAX] = { 0 };
            uint32_t seen = 0;
            for (uint32_t k = 0; k < g_pager.in_record; k++)
            {
                uint32_t type = Get32(g_pager.state[k]), i = 0;
                while (i < n && (taken[i] || EntryType(now, i) != type)) i++;
                if (i < n) { taken[i] = 1; seen++; }
            }
            g_pager.checked = 1;
            if (seen < g_pager.in_record)
            {
                LOG_ONCE(LOG_PAGE, "pages: only %u of the record's %u picks are in the local list (another player's "
                         "record?): no pages this mission", seen, g_pager.in_record);
                g_pager.active = 0;
            }
        }
        if (now != NULL && g_pager.active && g_pager.checked && g_eagles_ok) RearmTick();
        if (now != NULL && g_pager.active && g_pager.checked && g_follow_ok) FollowHand(ms);
        if (now != NULL && g_pager.active && g_pager.checked &&
            (FitPages(now) > g_pager.per_page || g_pager.layout_dirty))
        {
            g_refitting = 1;
            SwitchPage(g_pager.page, g_pager.layout_dirty ? "grouped layout" : "room in the list", 0);
            g_refitting = 0;
        }
        /* A parked entry the game would show now goes in the list, one it would not goes out (see "parking"): the
         * same page again, around them. Held back like any change of rows, and asked again. */
        static ULONGLONG park_tried;
        if (now != NULL && g_pager.active && g_pager.checked && ParkPending() && ms - park_tried >= PARK_EVERY_MS)
        {
            park_tried = ms;
            g_refitting = g_park_refit = 1;
            SwitchPage(g_pager.page, "a parked stratagem", 0);
            g_refitting = g_park_refit = 0;
        }
    }
    int live = g_pager.active && (!mission || ours) && g_pager.pages >= 2 && g_list_is_open &&
               (!g_label_ok || ms - (ULONGLONG)g_list_seen < WHEEL_LIVE_MS) && GameFocused();
    InterlockedExchange64(&g_wheel_until, live ? (LONG64)(ms + WHEEL_LIVE_MS) : 0);
    LONG wheel = InterlockedExchange(&g_wheel_steps, 0);
    if (!live) return;
    int step = press_next ? 1 : press_prev ? -1 : wheel > 0 ? 1 : wheel < 0 ? -1 : 0; /* a step per update */
    if (step == 0) return;
    if (!press_next && !press_prev && (wheel > 1 || wheel < -1))
        InterlockedExchangeAdd(&g_wheel_steps, wheel - step); /* the rest for the next updates */
    const char* why = press_next ? "next key" : press_prev ? "previous key" :
                      (step > 0) != (g_wheel_invert != 0) ? "wheel up" : "wheel down";
    uint32_t to = step > 0 ? (g_pager.page + 1) % g_pager.pages : (g_pager.page + g_pager.pages - 1) % g_pager.pages;
    if (SwitchPage(to, why, 0) > 0) play_sound(0, SOUND_MOVE);
    else InterlockedExchange(&g_wheel_steps, 0); /* held back: drop the rest of the wheel's steps */
}

/* ---- the profile ------------------------------------------------------------------------------------------------- */

/* At boot the game loads the loadout from the profile, but stops once the slots' cost comes to 4: the extra slots,
 * saved with the rest, came back empty after a restart. The profile's pairs are in slot order, so after the game's
 * load the picks are filled again from all of them, up to the slot setting, the way the game reads a pair (uses 0 is
 * an empty pair, an unknown stable id is skipped). Only when the game's own picks are the first of those: anything
 * else is a choice of the game's this mod does not know, and it is left as it is.
 *
 * The game calls the load from five places. Three hand a copy of the result straight to the player history
 * (0x13620A0: host start, join, the end of the profile's loading), whose lists take 16 and no more: for those, and
 * for a caller this mod does not know, the picks stop at 16. Only the two that keep the loadout get every slot. (A
 * hook on the player history did this before; it changed code that HD2 Transmog checks, which switched its Custom
 * Variants off.) */
static uint8_t* ProfileLoad(uint8_t* record)
{
    uintptr_t from = (uintptr_t)CALLER_ADDRESS() - (uintptr_t)game;
    uint8_t* result = g_profile_load(record);
    const uint8_t* profile = *(const uint8_t* const*)(game + RVA_G_PROFILE);
    if (record == NULL || profile == NULL || profile[PROFILE_HAS_LOADOUT] == 0) return result;
    uint32_t loaded = Get32(record + LOADOUT_COUNT);
    if (loaded > LOADOUT_MAX) return result;

    uint32_t limit = g_saved_slots;
    if (limit > GAME_LIST_MAX)
    {
        if (from == RVA_PROFILE_KEEP_A || from == RVA_PROFILE_KEEP_B)
            LOG_ONCE(LOG_PROFILE, "profile load for 0x%llX: every slot", (unsigned long long)from);
        else
        {
            limit = GAME_LIST_MAX;
            LOG_ONCE(LOG_PROFILE, "profile load for 0x%llX: the first 16 picks at most (the player history's limit)",
                     (unsigned long long)from);
        }
    }

    uint32_t types[MAX_SLOTS], uses[MAX_SLOTS], n = 0;
    for (uint32_t i = 0; i < PROFILE_PAIR_COUNT && n < limit; i++)
    {
        const uint8_t* pair = profile + PROFILE_PAIRS + i * 8u;
        uint32_t stable = Get32(pair), use = Get32(pair + 4);
        if (use == 0) continue;
        uint32_t type = stable_to_type(stable);
        if (type == 0) continue;
        types[n] = type;
        uses[n++] = use;
    }
    if (n <= loaded) return result;

    char game_list[LOADOUT_MAX * 12];
    TypeList(record, 0, loaded, game_list, sizeof game_list);
    for (uint32_t j = 0; j < loaded; j++)
        if (Get32(record + LOADOUT_SLOTS + j * LOADOUT_SLOT) != types[j])
        {
            LOG_ONCE(LOG_PROFILE, "profile load: the game loaded types %s, not the profile's first %u in order; left as "
                     "the game loaded it", game_list, loaded);
            return result;
        }
    for (uint32_t j = loaded; j < n; j++)
    {
        uint8_t* entry = record + LOADOUT_SLOTS + j * LOADOUT_SLOT;
        memset(entry, 0, LOADOUT_SLOT);
        Put32(entry, types[j]);
        Put32(entry + 4, uses[j]);
    }
    Put32(record + LOADOUT_COUNT, n);
    char added[LOADOUT_MAX * 12];
    TypeList(record, loaded, n, added, sizeof added);
    LOG_ONCE(LOG_PROFILE, "profile load: the game loaded %u (types %s); added the profile's next %u (types %s)", loaded,
             game_list, n - loaded, added);
    return result;
}

/* ---- settings ---------------------------------------------------------------------------------------------------- */

static uint32_t Clamp(uint32_t v, uint32_t lo, uint32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

/* The settings file is <installation>\mods\more-stratagem-slots.ini, beside the mod and not in its folder: the folder's
 * files are what co-op compares (an edited setting would make it another mod), a zip install has no folder a player
 * can edit, and an update replaces the folder. Written with the defaults below when missing; they match the variables'
 * own initial values. */
#define SETTINGS_NAME "more-stratagem-slots.ini"

static const char kDefaultSettings[] =
    "# More Stratagem Slots settings. Changes apply the next time the game starts.\r\n"
    "\r\n"
    "# Maximum number of saved loadout picks to keep, from 4 to 20.\r\n"
    "# The loadout screen always has the four original editable slots.\r\n"
    "slots = 8\r\n"
    "\r\n"
    "# Keys for the previous and next page, while the stratagem list is open. A letter, a digit, or a Windows\r\n"
    "# virtual-key code.\r\n"
    "page_prev = Q\r\n"
    "page_next = E\r\n"
    "\r\n"
    "# Lets the mouse wheel switch pages while the stratagem list is open (on or off): wheel up is the next page,\r\n"
    "# wheel down the previous one. With page_wheel_invert on it is the other way around.\r\n"
    "page_wheel = on\r\n"
    "page_wheel_invert = off\r\n"
    "\r\n"
    "# Stops you from switching pages while a stratagem is in your hand or being called in (on). With off you can switch\r\n"
    "# at any time, and a stratagem in your hand stays in the list until it has been called in.\r\n"
    "page_lock = off\r\n"
    "\r\n"
    "# Groups eligible stratagems added by other mods into the mission pages (on). With off they\r\n"
    "# stay on every page, which leaves less room for yours.\r\n"
    "page_added = on\r\n"
    "\r\n"
    "# Shows Eagle Rearm on every page once an Eagle has spent a use (on). With off it only shows on pages that hold an\r\n"
    "# Eagle.\r\n"
    "page_rearm = on\r\n";

/* The file's path: the mod's folder is mods\<folder>, or deeper for a zip (mods\.unpacked\<zip>). */
static int SettingsPath(char* path, size_t size, wchar_t* wide, int wide_count)
{
    const char* folder = hf->mod_folder(self);
    if (folder == NULL || strlen(folder) + sizeof SETTINGS_NAME + 2 > size) return 0;
    memcpy(path, folder, strlen(folder) + 1);
    char* mods = NULL;
    for (char* p = path; *p; p++)
    {
        if (*p == '/') *p = '\\';
        if (*p == '\\' && _strnicmp(p + 1, "mods", 4) == 0 && (p[5] == '\\' || p[5] == '/')) mods = p;
    }
    if (mods != NULL) mods[5] = 0; /* the last "\mods\" in the path: keep "...\mods" */
    else
    {
        char* slash = strrchr(path, '\\');
        if (slash == NULL) return 0;
        *slash = 0; /* the folder's parent */
    }
    memcpy(path + strlen(path), "\\" SETTINGS_NAME, sizeof("\\" SETTINGS_NAME));
    return MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, wide_count) != 0;
}

static void ReadSettings(void)
{
    char path[1024];
    wchar_t wide[1024];
    if (!SettingsPath(path, sizeof path, wide, 1024))
    {
        hf->log(self, "no path for " SETTINGS_NAME "; keeping up to %u saved slots", g_saved_slots);
        return;
    }
    HANDLE file = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();
        int wrote = 0;
        if (error == ERROR_FILE_NOT_FOUND)
        {
            file = CreateFileW(wide, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            if (file != INVALID_HANDLE_VALUE)
            {
                DWORD written = 0;
                wrote = WriteFile(file, kDefaultSettings, sizeof kDefaultSettings - 1, &written, NULL) &&
                        written == sizeof kDefaultSettings - 1;
                CloseHandle(file);
            }
        }
        if (wrote) hf->log(self, "wrote %s with the default limit of %u saved slots", path, g_saved_slots);
        else
            hf->log(self, "%s could not be %s (error %u); keeping up to %u saved slots", path,
                    error == ERROR_FILE_NOT_FOUND ? "written" : "opened",
                    (unsigned)(error == ERROR_FILE_NOT_FOUND ? GetLastError() : error), g_saved_slots);
        return;
    }
    char text[4096];
    DWORD size = 0;
    BOOL ok = ReadFile(file, text, sizeof text - 1, &size, NULL);
    CloseHandle(file);
    if (!ok) return;
    text[size] = 0;

    int old_hold = 0;
    for (char* line = text; line != NULL && *line;)
    {
        char* end = strchr(line, '\n');
        if (end != NULL) *end = 0;
        while (*line == ' ' || *line == '\t') line++;
        char* eq = strchr(line, '=');
        if (*line != '#' && *line != ';' && eq != NULL)
        {
            char* key_end = eq;
            while (key_end > line && (key_end[-1] == ' ' || key_end[-1] == '\t')) key_end--;
            size_t key_len = (size_t)(key_end - line);
            /* page keys: one letter or digit (its key), or a virtual-key code of two digits or more */
            int is_prev = key_len == 9 && memcmp(line, "page_prev", 9) == 0;
            int is_next = key_len == 9 && memcmp(line, "page_next", 9) == 0;
            if (is_prev || is_next)
            {
                const char* v = eq + 1;
                while (*v == ' ' || *v == '\t') v++;
                uint32_t code = 0;
                int one = ((*v >= 'A' && *v <= 'Z') || (*v >= 'a' && *v <= 'z') || (*v >= '0' && *v <= '9')) &&
                          (v[1] == 0 || v[1] == ' ' || v[1] == '\t' || v[1] == '\r' || v[1] == '#');
                if (one) code = (uint32_t)(*v >= 'a' && *v <= 'z' ? *v - 'a' + 'A' : *v);
                else
                    for (; *v >= '0' && *v <= '9' && code < 256; v++) code = code * 10 + (uint32_t)(*v - '0');
                if (code > 0 && code < 256) *(is_prev ? &g_key_prev : &g_key_next) = code;
                line = end != NULL ? end + 1 : NULL;
                continue;
            }
            int is_wheel = key_len == 10 && memcmp(line, "page_wheel", 10) == 0;
            int is_lock = key_len == 9 && memcmp(line, "page_lock", 9) == 0;
            int is_added = key_len == 10 && memcmp(line, "page_added", 10) == 0;
            int is_rearm = key_len == 10 && memcmp(line, "page_rearm", 10) == 0;
            /* (page_hold, 0.1's setting with on as its default, is not read any more: every file made then has it on,
             * and the pages no longer need it) */
            if (key_len == 9 && memcmp(line, "page_hold", 9) == 0) old_hold = 1;
            int is_invert = key_len == 17 && memcmp(line, "page_wheel_invert", 17) == 0;
            if (is_wheel || is_lock || is_added || is_rearm || is_invert)
            {
                const char* v = eq + 1;
                while (*v == ' ' || *v == '\t') v++;
                *(is_wheel ? &g_wheel_on : is_lock ? &g_page_lock : is_added ? &g_page_added : is_rearm ? &g_page_rearm :
                  &g_wheel_invert) =
                    !(_strnicmp(v, "off", 3) == 0 || _strnicmp(v, "no", 2) == 0 || _strnicmp(v, "false", 5) == 0 || *v == '0');
                line = end != NULL ? end + 1 : NULL;
                continue;
            }
            uint32_t value = 0;
            int digits = 0;
            for (const char* v = eq + 1; *v; v++)
            {
                if (*v >= '0' && *v <= '9') { value = value * 10 + (uint32_t)(*v - '0'); digits = 1; if (value > 1000) break; }
                else if (digits || (*v != ' ' && *v != '\t')) break;
            }
            if (digits && key_len == 5 && memcmp(line, "slots", 5) == 0) g_saved_slots = value;
        }
        line = end != NULL ? end + 1 : NULL;
    }
    hf->log(self, "read %s: saved slot limit = %u (before limits), page keys 0x%02X / 0x%02X, page_wheel %s, "
            "page_wheel_invert %s, page_lock %s, page_added %s, page_rearm %s", path, g_saved_slots, g_key_prev,
            g_key_next, g_wheel_on ? "on" : "off", g_wheel_invert ? "on" : "off", g_page_lock ? "on" : "off",
            g_page_added ? "on" : "off", g_page_rearm ? "on" : "off");
    if (old_hold)
        hf->log(self, "page_hold in %s is not a setting any more and was not read: pages change at any time now. "
                "page_lock = on brings the old behaviour back", path);
}

/* ---- start ------------------------------------------------------------------------------------------------------- */

static void GameLoaded(HfMod* mod, HfEvent event, void* user)
{
    (void)event; (void)user;
    game = hf->module_base("game.dll", NULL);
    if (game == 0) return;
    for (uint32_t i = 0; i < CODE_COUNT; i++)
        if (!hf->code_matches(game + kCode[i].rva, kCode[i].pattern))
        {
            hf->log(mod, "the game's %s (0x%X) is not the code this mod knows (another game build?); nothing changed",
                    kCode[i].name, kCode[i].rva);
            return;
        }
    node_set_position = (NodeVec2Fn)(game + RVA_NODE_SET_POSITION);
    node_set_pivot = (NodeVec2Fn)(game + RVA_NODE_SET_PIVOT);
    node_set_anchor = (NodeVec2Fn)(game + RVA_NODE_SET_ANCHOR);
    node_add_child = (NodeAddChildFn)(game + RVA_NODE_ADD_CHILD);
    special_mode = (SpecialModeFn)(game + RVA_SPECIAL_MODE);
    stable_to_type = (StableToTypeFn)(game + RVA_STABLE_TO_TYPE);
    play_sound = (PlaySoundFn)(game + RVA_PLAY_SOUND);

    /* The guards on the game's limit of 16 first, then the commit, so the record keeps its extra slots from the first
     * refresh on. */
    static const struct { uint32_t rva; void* detour; void** original; } hooks[] = {
        { RVA_AUGMENT, (void*)Augment, (void**)&g_augment },
        { RVA_RESET, (void*)Reset, (void**)&g_reset },
        { RVA_LOAD_ASSETS, (void*)LoadAssets, (void**)&g_load_assets },
        { RVA_ACTIVATE, (void*)Activate, (void**)&g_activate },
        { RVA_LIST_OPEN, (void*)ListOpen, (void**)&g_list_open },
        { RVA_COPY_LOADOUT, (void*)CopyLoadout, (void**)&g_copy_loadout },
        { RVA_PROFILE_LOAD, (void*)ProfileLoad, (void**)&g_profile_load },
        { RVA_COMMIT, (void*)Commit, (void**)&g_commit },
    };
    for (uint32_t i = 0; i < sizeof hooks / sizeof hooks[0]; i++)
        if (hf->hook(mod, game + hooks[i].rva, hooks[i].detour, hooks[i].original) != 0) return; /* the log says why */
    g_label_ok = 1;
    for (uint32_t i = 0; i < LABEL_CODE_COUNT && g_label_ok; i++)
        if (!hf->code_matches(game + kLabelCode[i].rva, kLabelCode[i].pattern))
        {
            hf->log(mod, "the game's %s (0x%X) is not the code this mod knows: no page label (the pages still work)",
                    kLabelCode[i].name, kLabelCode[i].rva);
            g_label_ok = 0;
        }
    if (g_label_ok)
    {
        text_init = (NodeFn)(game + RVA_TEXT_INIT);
        text_font = (TextFontFn)(game + RVA_TEXT_FONT);
        node_layout = (NodeFn)(game + RVA_NODE_LAYOUT);
        text_changed = (NodeFn)(game + RVA_TEXT_CHANGED);
        text_release = (TextReleaseFn)(game + RVA_TEXT_RELEASE);
        node_set_layer = (NodeSetLayerFn)(game + RVA_NODE_SET_LAYER);
        node_set_alpha = (NodeSetAlphaFn)(game + RVA_NODE_SET_ALPHA);
        node_set_color = (NodeSetColorFn)(game + RVA_NODE_SET_COLOR);
        node_set_visible = (NodeSetVisibleFn)(game + RVA_NODE_SET_VISIBLE);
        if (hf->hook(mod, game + RVA_LIST_UPDATE, (void*)ListUpdate, (void**)&g_list_update) != 0) g_label_ok = 0;
    }
    int eagles = 1;
    for (uint32_t i = 0; i < EAGLE_CODE_COUNT && eagles; i++)
        if (!hf->code_matches(game + kEagleCode[i].rva, kEagleCode[i].pattern))
        {
            hf->log(mod, "the game's %s (0x%X) is not the code this mod knows: Eagle Rearm reaches only the page shown, "
                    "and pages change during a call-in", kEagleCode[i].name, kEagleCode[i].rva);
            eagles = 0;
        }
    if (eagles)
    {
        static const struct { uint32_t rva; void* detour; void** original; } eagle_hooks[] = {
            { RVA_COOLDOWN, (void*)Cooldown, (void**)&g_cooldown },
            { RVA_COOLDOWN_SYSTEMS, (void*)CooldownSystems, (void**)&g_cooldown_systems },
            { RVA_EAGLES_SPENT, (void*)EaglesSpent, (void**)&g_eagles_spent },
            { RVA_EAGLES_USED, (void*)EaglesUsed, (void**)&g_eagles_used },
        };
        for (uint32_t i = 0; i < sizeof eagle_hooks / sizeof eagle_hooks[0] && eagles; i++)
            if (hf->hook(mod, game + eagle_hooks[i].rva, eagle_hooks[i].detour, eagle_hooks[i].original) != 0)
                eagles = 0; /* the log says why; the hooks made stay, and do nothing without g_eagles_ok */
        g_eagles_ok = eagles;
    }
    /* following a stratagem in hand reads the in-hand records the Eagles' code finds, and writes their row */
    int follow = g_eagles_ok;
    for (uint32_t i = 0; i < HAND_CODE_COUNT && follow; i++)
        if (!hf->code_matches(game + kHandCode[i].rva, kHandCode[i].pattern))
        {
            hf->log(mod, "the game's %s (0x%X) is not the code this mod knows: pages can't change while a stratagem is in "
                    "hand or being called in", kHandCode[i].name, kHandCode[i].rva);
            follow = 0;
        }
    g_follow_ok = follow;
    if (!follow && !g_page_lock)
        hf->log(mod, "page_lock = off, but the pages can't follow a stratagem in hand here: they are locked while one is "
                "in hand or being called in");
    int ball = follow;
    if (ball && !hf->code_matches(game + RVA_BALL_ENDED, kBallEndedCode))
    {
        hf->log(mod, "the game's thrown stratagem's end (0x%X) is not the code this mod knows: one that ends without an "
                "activation after a page change marks another row for 2 s", RVA_BALL_ENDED);
        ball = 0;
    }
    if (ball && hf->hook(mod, game + RVA_BALL_ENDED, (void*)BallEnded, (void**)&g_ball_ended) != 0) ball = 0; /* the log says why */
    /* parking asks in the label's hook and tells a loadout's stratagems by the Eagles' table */
    int park = g_label_ok && g_eagles_ok;
    for (uint32_t i = 0; i < PARK_CODE_COUNT && park; i++)
        if (!hf->code_matches(game + kParkCode[i].rva, kParkCode[i].pattern))
        {
            hf->log(mod, "the game's %s (0x%X) is not the code this mod knows: a mission's objective stratagems all stay "
                    "in the list", kParkCode[i].name, kParkCode[i].rva);
            park = 0;
        }
    if (park) g_available = (AvailableFn)(game + RVA_AVAILABLE);
    g_park_ok = park;
    if (hf_on_game_thread(mod, Tick, NULL) != 0)
        hf->log(mod, "no game-thread update (HellForge too old?): the page keys do nothing; pages still change for a "
                "stratagem in hand");
    else StartWheel();
    hf->log(mod, "ready: four editable slots, up to %u saved slots, page label %s, Eagles across pages %s, mouse wheel %s, "
            "parking %s, pages %s, thrown stratagem's end %s", g_saved_slots, g_label_ok ? "on" : "off",
            g_eagles_ok ? "on" : "off", g_wheel_thread != NULL ? "on" : "off", g_park_ok ? "on" : "off",
            Following() ? "follow a stratagem in hand" : "locked while a stratagem is in hand or being called in",
            ball ? "hooked" : "not hooked");
}

/* Taken out of the running game (or replaced): stop the wheel's thread, which the API doesn't know about. */
extern "C" HF_MOD_EXPORT int hellforge_mod_unload(const HfApi* api, HfMod* mod, uint32_t reason)
{
    (void)api; (void)mod; (void)reason;
    StopWheel();
    return 0;
}

extern "C" HF_MOD_EXPORT int hellforge_mod_init(const HfApi* api, HfMod* mod)
{
    if (api->version < 13) return 1; /* code_matches */
    hf = api;
    self = mod;
    ReadSettings();
    g_saved_slots = Clamp(g_saved_slots, GAME_SLOTS, MAX_SLOTS);
    return api->on(mod, HF_EVENT_GAME_LOADED, GameLoaded, NULL) == 0 ? 0 : 1; /* on: 0 on success */
}
