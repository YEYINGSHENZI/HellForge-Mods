# FieldSampleDrops native interface mapping

## Inputs and baseline

The input is the specified backup of **FieldSampleDrops 1.2.0**, SHA-256 `3543C925F262BABB9F4C216D224F47DAB524D8B2D920BCD033BB0147DF194DB7`. Its seven entries are `manifest.json`, `hd2runtime.json`, `build-report.json`, `README.md`, the Stingray TOC `mod/9ba626afa44a3aa3.patch_0`, and its empty `.stream` and `.gpu_resources` companions. The TOC contains one 36,042-byte Lua script. Its resource is `mods/custom/field_sample_drops`, GUID `c327eb12-b83f-5fb5-9fbe-425e042986d4`. The original targets game 25480438, HellForge 0.4.0-beta, Bingus v20+ and HD2Runtime 0.50.1+. The C port has its own native manifest ID and settings file.

Target installation: launcher 0.5.0-beta, engine 0.1.58 (`2436b974`), game 25480438, `HF_MOD_SDK_VERSION == 20`. The public C interface is `app/sdk/hellforge_mod.h`, including its own generated `hellforge_functions.h`, `hellforge_globals.h`, content, component and UI headers. Only this umbrella header is needed by the mod. The project uses no private loader exports or Lua offsets.

## Behavior recovered from the archive

| Setting | Original default and semantics | Native plan |
| --- | --- | --- |
| Common | 20 qualifying kills, difficulty 1–11 | Independent enable and base threshold |
| Rare | 40 kills, difficulty 4–11 | Same |
| Super | 75 kills, difficulty 6–11 | Same |
| Distance | `drop_radius_m=30`, integer 1–300 metres, inclusive 3D distance from the host's current avatar to the death | Any living, landed squad member may satisfy the radius |
| HUD | `show_ui=1`, three counters in one line, refreshed up to four times a second | Passive native overlay with the same counter order and scale |
| Enable and scaling | No master/per-tier switches or player-count scaling. Thresholds were positive integers, with menu maximum at least 200 | Default master and all tiers on, scaling off, factor 0.5 |

The original counted host-credited enemy kills once per full victim instance, reset on a new mission, and kept progress through reinforcement. Tiers advanced independently. It preferred optional Treasure Map 1.4.0 evidence about mission samples and otherwise used difficulty. It delayed decisions when difficulty was unknown. It preloaded allowed tiers, retried pre-submission failures, and never resubmitted an ambiguous spawn. The legacy MonsterSampleDrop arbitration used Lua globals. The port uses the host's shared squad counters and player credit, including teammates. Play with one sample-drop implementation enabled.

| Tier | Vanilla pickup from the archived script | Resource |
| --- | --- | --- |
| Common | `bio_sample_01` | `64B49B9D8A445266` |
| Rare | `legendarium_sample_01` | `DEFE062C2567C23D` |
| Super | `super_uranium_sample_01` | `9D4935FA69B6B41A` (`HF_ENTITY_SUPER_SAMPLE`) |

## Native contracts and SDK_GAP register

| Operation | SDK 20 source and intended use | Limits / fallback |
| --- | --- | --- |
| Authority | `HfApi.session`, `HF_SESSION_HOST/SOLO/JOINER`, `game_state == HF_STATE_MISSION`, nonzero matching `HfLocalUser.peer/host_peer`, and the host bit in `HfGameMode.mission` while mode is 1 | The backend's SOLO role by itself is insufficient. Unknown or conflicting identity stops gameplay. No client messages or share table required. |
| Mission boundaries | Typed `hf_on_mission_start/end`, `hf_on_state` and `HF_STATE_SHIP/PREPARE_SHIP`; game-thread ticks observe loss of authority | Discard old counters, pending work and victim IDs before the next host mission. Lifecycle cleanup may run after leaving MISSION. |
| Roster and positions | `HfPlayerManager` peer, lifecycle, avatar-network slots and count (1–4), `hf_fn_PlayerSlot`, `entity_of_network`, `hf_fn_EntityDescriptor`, `hf_fn_UnitFromHandle`, `hf_fn_UnitNodeWorldPosition`. `HF_ON_PLAYER_SPAWN/DOWN` describe landing and death. The implementation reads the current avatar's `HfHealthManager` record and requires life state 0. | SDK_GAP: no high-level enumerable player snapshot, separate spectator/hellpod flag or relocation-aware slot getter. Use the standard four-slot roster, spawned lifecycle and a current living avatar. Unknown data cannot establish proximity. `hf_fn_PlayerNearness` alone cannot establish landed state or distinguish an exactly-on-boundary player. |
| Enemy death | `hf_on_kill` / `HfKillEvent`: victim, dealer, credited peer, damage kind, element. Obtain identity and position from the current victim descriptor. Require a squad player creditor and enemy evidence. | SDK_GAP: no position, enemy flag, explicit despawn flag or complete ownership chain in the event. Pure removal produces no counter update. An engine-reported kill requires positive squad credit. Skip unknown victims and positions. |
| Difficulty / map | `HfGame.level` documents the current level's difficulty byte. Keep the original difficulty bands. A host-observed vanilla pickup provides positive evidence for its tier even outside the usual band. | SDK_GAP: no native Treasure Map sample quota API. Lack of a spawn event cannot establish a zero quota. |
| Spawn | `hf_fn_RequestEntitySpawn` in the public generated functions header documents a registered resource, 0x58-byte request, authority byte, network ID, pose and context. Use only the three original resources. `HfSpawnEvent` and the descriptor can identify actual game instances. | SDK_GAP: no checked sample action, typed request builder or per-client pickup/settlement acknowledgement. A generic spawn is not evidence of replication. Treat any ambiguous result after submitting as terminal. |
| Packages | `get_live` and `HF_FIELD(LoadoutPackage, package)`, `load_package` and `hf_fn_PackageHasLoaded`. The original separately checked registration and package readiness. Archived SDK 20 session `0362e2c441a34fcd8d53d15210c438c0` shows common/rare package holds refused, and a super package loaded. | SDK_GAP: no guarantee a host package hold preloads an unmodded client. A refused hold is not permission to spawn an unready resource. Only proceed on positive local registration/residency evidence. |
| Ground | Scatter each pickup horizontally around the death point and lift it slightly on world Z. | SDK_GAP: no supported live terrain raycast/ground projection for arbitrary death positions. Slopes, ceilings, water and airborne corpses need game testing. |
| Settings | Game-thread config snapshot, optional MODS adapter, and a per-user INI. | SDK_GAP: SDK 20 exposes neither persistence nor MODS tab registration. The optional adapter probes CowboyBingus `ModOptionsMenu` API 1 at runtime. The INI works without it. |

Enemy classification uses the build-25480438 enemy resource catalogue, excluding captives and decoys. Custom enemy resources are skipped. A converted ally retaining an enemy resource ID can still pass this classification. Player credit comes from `HfKillEvent.creditor` matching a current roster peer; `kind` and `element` describe damage but cannot establish its full causal chain. Late-delivered kill events with a missing victim descriptor or unit are skipped.

The original checked that the engine's default spawn context was all zeroes and submitted its request with a null context pointer. The C adapter supplies an explicit zeroed 0x8A0-byte context using the SDK's documented request field. It retains each submitted descriptor and context for the lifetime of the game process because the SDK gives no release notification. This grows by about 2.3 KiB per submission. Sample behavior with the explicit context needs a native gameplay test. Package lookup first reads the documented `HfLoadoutPackage.package` field. If the SDK cannot return that field, either a readable loadout component on the exact resource or an observed pickup proves registration. The adapter then checks residency of the recorded stock package for this build: common `BB6AC645C30F0266`, rare `B4BC0833706D87E0`, super `FB0EBE9BDEE158D6`.

The official C template supplies the DLL entry point. The compendium's `hmg_sentry.c` illustrates resource identification in spawn events, `compendium.c` illustrates package holds, and `vanilla-plus` illustrates field reads. The installed runtime, hooks and overlay guides specify return conventions, game-thread access and render-thread ownership. None of the supplied examples demonstrates an unmodded teammate extracting a dynamically spawned sample.

## Using the native settings

Open **Options → MODS → FieldSampleDrops** when CowboyBingus Mod Option Menu is installed. The native package uses the manifest ID `local.field-sample-drops`. The ZIP bundles a settings-only Lua resource using the AlliedFactionStratagems discovery and DLL-export pattern. It waits for `_G.ModOptionsMenu` and `field_sample_drops_menu_v1`, then registers 11 controls. Changes apply after the INI is atomically replaced. Threshold sliders start at 1–200 and extend to include larger saved values at registration. The INI accepts the full threshold range below.

Local SDK 20 session `2091741aff9e4e70941b39ef6d41d629` recorded the native mod registering all 11 controls through the CowboyBingus Lua provider. Native-only VPM, UMM and V1 providers use separate ABIs. For a session using one of those providers without the CowboyBingus Lua API, edit the INI before launch. The Lua bridge is optional and handles settings only.

The native file is `%LOCALAPPDATA%\CowboyBingus\Helldivers2\FieldSampleDrops-C.ini`, inside the game's redirected environment when sandboxed. First use imports the three thresholds, distance and HUD preference from the adjacent `FieldSampleDrops_CONFIG.ini`. The native file then takes precedence. The old menu's separate overrides can be re-entered in MODS.

| Native INI key | Default | Accepted values |
| --- | --- | --- |
| `enabled`, `show_ui` | 1 | 0 or 1 |
| `drop_radius_m` | 30 | 1–300 metres |
| `tier_1_enabled`, `tier_2_enabled`, `tier_3_enabled` | 1 each | 0 or 1 |
| `threshold_1`, `threshold_2`, `threshold_3` | 20, 40, 75 | 1–2,147,483,647 |
| `scale_by_player_count` | 0 | 0 or 1 |
| `player_scale_factor` | 0.5 | Finite value from 0 to 10 |

With scaling off, each tier uses its base threshold. With scaling on, it uses `ceil(base × (1 + (players − 1) × factor))`. Player count includes connected squad members waiting to reinforce. Proximity uses only current living, landed avatars. A rare threshold of 40 with three players and factor 0.5 therefore takes 80 qualifying kills. A threshold change or roster change affects the next qualifying kill. Awarded pickups keep their original death position, and unused kill credit carries forward. Disabling a tier pauses its credit and queued pickups for the rest of the disabled interval. Leaving the mission or losing host authority discards both.

When the host sees either earlier sample-drop implementation reported as loaded through `HfApi.mods`, the native path pauses. It checks both the resource path and short bridge name, including the original's `field_sample_drops`. The original could distinguish legacy variants through Lua globals. **SDK_GAP:** native enumeration can only identify Lua mods that registered with the bridge. Disable earlier sample-drop implementations for the native playtest.

For a submitted pickup, each attempt uses a horizontal radius of 0.5–1.2 m and a +0.35 m Z offset. A missing prerequisite keeps the original position queued. An unconfirmed submission is consumed once to avoid producing a duplicate. The native manifest specifies `gameplay: false` and `coop: per-player`; no custom wire content or gameplay channel is used. Host-local entity confirmation still leaves teammate visibility, pickup, disappearance and extraction credit to verify in a live game.

## Progress HUD and live finding

Session `2091741aff9e4e70941b39ef6d41d629` recorded a difficulty 2 minimap and the native INI had all tiers and the HUD enabled. The mod log confirmed a common pickup instance (`tier=1 entity=1142 scope=host_world`). Both versions gate rare and super accrual and drops at difficulties 4 and 6 respectively unless there is additional tier evidence. The previous native HUD also filtered out ineligible tiers, so it displayed only Common. The archived Lua HUD always printed all three configured thresholds. The native HUD now displays every slot even when a tier is paused or ineligible. Scaling uses the current squad count when known, with a one-player display fallback.

The archived HUD is a passive Stingray screen GUI. It uses `s = min(w / 1920, h / 1080)`, a left edge at 2% of screen width, and an unoutlined 210×24 panel in scaled units. With the Y axis pointing up, its lower edge is `h - 240*s`. The legacy coexistence variant used `h - 270*s`. This port pauses and hides its HUD when it detects a conflicting legacy implementation. The keyless, nonmodal HellForge overlay converts the normal position to top-down Y, draws RGB (10, 15, 20) at alpha 140, and prints `SAMPLE: 0/20 | 0/40 | 0/75` in RGB (230, 230, 230) at alpha 230. Text is size `13*s`, inset `6*s` from the left, using the original `4*s` bottom inset as its approximate baseline. The host updates progress at 4 Hz and clears it on mission exit or authority loss.

**SDK_GAP:** the public overlay exposes the game's body and title faces. It cannot select the Lua HUD's `core/performance_hud/debug` font and material. The native HUD uses `HF_FACE_BODY`, so exact glyph rendering and perceived alignment need an in-game comparison.

## Verification scope

The offline suite covers the packaged native library, the Lua resource extracted from the ZIP, MODS registration through a fixture, shared settings updates, and the counters. Actual MODS rendering, installation and host/client gameplay still require a game session.
