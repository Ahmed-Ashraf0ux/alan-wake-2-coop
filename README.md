# Alan Wake 2 — Full-Campaign Online Co-op Mod (`Build 2026.2.3.0`)

A full-campaign online co-op modification built from scratch for **Alan Wake 2** (Remedy Northlight Engine), engineered and verified following [`cranebeaker/coop-anything`](https://github.com/cranebeaker/coop-anything).

---

## 1. Verified Target Identity

The installer and runtime loader strictly verify the target executable before patching or hooking:

| Property | Verified Value |
| :--- | :--- |
| **Executable** | `AlanWake2.exe` |
| **ProductVersion** | `2026.2.3.0` |
| **FileVersion** | `0.559.302.8` |
| **File Size** | `62,304,768` bytes (`0x3B6B400`) |
| **SHA-256** | `0E7A7B5FE05ADA30AC043D96EEB658E934DB96B4783479ADE64495ED428B5904` |
| **Proxy Loader DLL** | `XInput1_4.dll` -> hot-reloadable `aw2_coop_core.dll` |
| **Preserved 3rd-Party DLLs** | `dxgi.dll` (OptiScaler) & `d3d12.dll` (`scskiller`) — **never modified or overwritten** |

---

## 2. Playing Online with a Friend (Quick Start)

You can use either the interactive batch launcher ([`aw2_coop_launcher.bat`](file:///D:/alan-wake-2-coop/aw2_coop_launcher.bat)) or [`tools/aw2_coop_launcher.py`](file:///D:/alan-wake-2-coop/tools/aw2_coop_launcher.py) from PowerShell / Command Prompt.

### Step 1 — Verify & Install (Both Players)

```powershell
python -I tools\aw2_coop_launcher.py verify --game-dir ".\test_game"
python -I tools\aw2_coop_launcher.py install --game-dir ".\test_game"
```

* `verify` checks `AlanWake2.exe` size (`62,304,768` bytes) and SHA-256 (`0E7A7B5FE05ADA30AC043D96EEB658E934DB96B4783479ADE64495ED428B5904`) and records the SHA-256 hashes of any existing `dxgi.dll` / `d3d12.dll`.
* `install` deploys `XInput1_4.dll`, `aw2_coop_core.dll`, `aw2_coop.ini`, and `aw2_coop_installed.json` without modifying any original game file.

---

### Option A — Host & Join via Direct UDP (LAN / Tailscale / Radmin VPN / ZeroTier / Port Forwarding)

**On the Host PC:**
```powershell
python -I tools\aw2_coop_launcher.py host --game-dir ".\test_game" --transport udp --port 27015
```

**On Your Friend's (Client) PC:**
```powershell
python -I tools\aw2_coop_launcher.py join --game-dir ".\test_game" --transport udp --target "<HOST_IP>:27015"
```

---

### Option B — Host & Join via Steam Spacewar Relay (AppID `480`, Zero Port Forwarding)

Make sure the Steam client is running and logged in on both PCs.

**On the Host PC:**
```powershell
python -I tools\aw2_coop_launcher.py host --game-dir ".\test_game" --transport steam --lobby-id 0x1097752435547001
```

**On Your Friend's (Client) PC:**
```powershell
python -I tools\aw2_coop_launcher.py join --game-dir ".\test_game" --transport steam --target 0x1097752435547001
```

---

### Clean Uninstall

To remove all co-op mod files and restore the game folder to its exact pre-install state:

```powershell
python -I tools\aw2_coop_launcher.py uninstall --game-dir ".\test_game"
```

---

## 3. In-Game Controls & Seamless Campaign Co-op Features

* **Zero-Setup Auto-Connect (`aw2_coop.ini`):** Launching via `aw2_coop_launcher.py host/join` writes `aw2_coop.ini` next to `AlanWake2.exe` so both players connect automatically at the Main Menu (`auto_dismiss_loading = true` automatically presses `CONTINUE [SPACE]` after loads).
* **Automatic Parallel Chapter, Car & Reality Follow:** When the Host launches a campaign save/chapter from the Main Menu or transitions between episodes (`cauldronlake` ↔ `watery` ↔ `brightfalls` ↔ `darkplace` ↔ `darkplace_musical` *Initiation 4: We Sing*, including organic `car_transition` / `JP_Car_Location` drives and puddle Reality Switches), the Client automatically follows using the exact captured jump point (`HookGameStartEpisode`) with a load barrier until both peers finish streaming.
* **Full 3D Co-op Partner & Smooth Havok Locomotion Across Both Realities:** Selective protagonist streaming retention (`HookBfAvatarId` + `HookLayerUnloadStreamingUnit`) allows outgoing protagonist camera rigs to tear down cleanly while keeping a full high-poly 3D partner avatar streamed in (`non_persistent_wake` in Saga/Alan episodes, `player_avatar_wake` in *We Sing*). Native Havok `CharacterController` proxy sync (`0x14217D2B0`) delivers smooth walking/turning (`0.02m` steady-state accuracy, zero teleport snaps), behind-right anti-overlap offsets in tight corridors, and physical Mind Place / Writer's Room (`Tab`) freeze-at-last-position isolation.
* **Live GlobalFact, EntityFact & Mid-Chapter Rejoin Sync:** Replicates both `nl_global_fact` story/mission state and per-entity `nl_entity_fact` state (`container_unlocked`, `is_charged`, doors, Angel Lamp light-shifters, Cult Stashes, Nursery Rhymes). On mid-chapter Client disconnect/crash and fresh relaunch from Main Menu, the Host harvests live `GlobalFactContainer` state (`HarvestContainerFacts`), streams chunked snapshots, auto-follows the Client into the Host's active chapter, and snaps them beside the Host.
* **Real Campaign Combat, Lethal Kills, Boss Arenas & Revive/Checkpoint Recovery:** Live Taken, Shadow, and Boss enemies (including the 16,000-HP Nightingale Overlap Layer 4 Boss Arena) from `bf.get_active_enemies()` match deterministically across peers, sync Darkness Shield burns, Client weapon damage, and lethal kills (`0.0 HP`) via Remedy's 8-arg `bf.inflict_damage`. When a co-op player drops `<= 12%` HP, Co-op Second Wind automatically revives them (`+65%` HP + 4s invulnerability + partner HUD alert); genuine `0 HP` deaths during the Second Wind cooldown alert the partner and recover cleanly across checkpoint reload. Supports up to 4 player slots.
* **In-Game Hotkeys (foreground-gated):**
  * **`F6`** — Refresh co-op partner visibility & force sync pump
  * **`F7`** — Warp directly to your co-op partner's position (Havok-synced)
  * **`F8`** — Toggle the co-op HUD overlay & partner nameplate on/off

---

## 4. Architecture Overview

1. **Permanent Proxy Loader (`XInput1_4.dll`) & Hot-Reloadable Core (`aw2_coop_core.dll`):**
   - `XInput1_4.dll` forwards all 14 XInput exports to `System32\XInput1_4.dll`, patches the `CmdLineParser` option predicate vtable (`0x3079708`) and single-instance mutexes (`conversion_mutex`, `AlanWake2`), redirects `%LOCALAPPDATA%` / Documents saves per slot when requested (`AW2_COOP_APPDATA_DIR`), and hosts the `coop-anything/tools/hotreload` named-pipe server (`\\.\pipe\aw2_coop_reload_<slot>`).
   - `aw2_coop_core.dll` is compiled with `/Zc:threadSafeInit-` and zero static TLS (`IMAGE_DIRECTORY_ENTRY_TLS == 0`) so `DisableThreadLibraryCalls` succeeds and live sub-second DLL hot-swaps (`v1 <-> v2`) drain cleanly even while two connected players are actively in Cauldron Lake.
2. **Northlight Luau VM & Direct ECS Integration (`src/core/northlight_lua.cpp`):**
   - Hooks `MainLoopTick` (`0x183E9C0`), `ShouldUseLooseFile` (`0x18584F0`), `CreateScriptVM` (`0x246ED30`), `LuaSetFact` (`0x1EFC610`), `SetFactBool/Double/String/Vector` (`0x01EACD0`, `0x01F3A20`, `0x025E550`, `0x0F640D0`), and `ProgramFlowServerStateLoadingLevel::OnEnter` (`0x184A7A0`).
   - Binds `ScopedLuaWorldContext` (`L->userdata`) to evaluate Luau chunks safely on the main thread inside `g_MainWorld` (`0x397DA68`) using the engine's native `CompileAndLoadLuau` (`0x246C1C0`).
   - Resolves live 16-byte `GameHealthComponent` entries in `g_MainWorld`'s ECS world via `0x0406740` (`NorthlightLua::SetEntityHealthNormalized`), applying authoritative enemy/NPC health changes immediately in memory (`bf.health(ent)`).
3. **In-Game Co-op World Controller (`src/core/network_session.cpp`, `src/sync/aw2_sync_core.cpp`):**
   - **Stage 1–2 (Remote Player Puppet):** Samples `nl_player()` at 25 Hz, binds a distinct persistent character avatar in `g_MainWorld` (`bf.player_avatar("saga")` / `bf.player_avatar("wake")`), registers a 50m LOD streaming anchor (`nl_game_add_streaming_position_with_meta`), interpolates 3D transforms via `PoseInterpolator` (`< 1mm` steady-state convergence, `>10m` teleport snap), drives animation graph parameters (`inWeaponEquipped`, `inFlashlightEquipped`), and cleans up (`nl_game_remove_streaming_position` + `nl_hide`) on disconnect.
   - **Stage 3 (Host-Authoritative Combat & Taken Darkness Shield):** Disables guest autonomous `enemy_spawn_system` (`spawning_system/enabled = false`), tracks Taken enemies with epoch-fenced ownership (`coop::OwnershipService`), enforces Darkness Shield damage immunity until stripped by `combat.flashlight_burn`, replicates weapon hit damage directly into `GameHealthComponent`, guarantees single death application (`death_apply_count == 1`), and protects story-essential NPCs at `1.0` HP against combat hits.
   - **Stage 4 (Effect-Capture GlobalFact & Story Sync):** Pre-seeds all `6,255` global fact names extracted from the 1,728 `.binlua` scripts via Northlight's native CityHash64 `StringHash` (`0x24B16A0`), captures live `nl_global_fact` writes, filters local-only namespaces (`character_space/*` Mind Place / Writer's Room, `ui/*`, `Ambiance/*`, `spawning_system/*`), deduplicates repeated C++ writes, and applies remote facts under `ScopedFactApplyGuard` with zero re-entrancy loops.
   - **Stage 5 (Level Transitions, Load Barriers & Canonical Host Saves):** Holds replication across episode/level loads until both peers report `in_world && !nl_game_loading()`, blocks guest save corruption (`TryInterceptGuestLuaSave`), writes canonical Host co-op saves (`coop_host_save.json`), and rewinds/restores world state across all connected peers on `coop.load`.
4. **Always-On Flight Recorder (`.cofr`):**
   - Records network packets, captured/applied transactions, ownership transitions, and 256-bucket state digests into a lock-free ring buffer (`aw2_coop_flight.cofr`) verified by `tools/flight/flight.py diverge --check` and delta-debuggable via `tools/flight/from_failure.py`.

---

## 5. Building & Running the Automated Verification Suites

Every phase has a deterministic, zero-human-intervention verification suite with mutation twins, plus an end-to-end 5-Act visual screenshot playtest:

```powershell
# Phase 2: Isolated junction footprint, single/dual boot, LooseFileHook, and hot-reload (Gates 2A-2E)
python -I tools\run_phase2_tests.py

# Phase 3: 1,728 .binlua extraction/disassembly, 1,027 Luau bindings, live VM eval & level load (Gates 3A-3E)
python -I tools\run_phase3_tests.py

# Phase 4 & 5A: Direct UDP (w/ 120 KB fragmentation) + Mock Steam Spacewar, 200-session fuzzer (12/12 twins), chaos bad_wifi (Gates 4A-4E)
python -I tools\run_phase4_5a_tests.py

# Phase 5B (Stages 1-5): Live dual-instance Cauldron Lake puppets, Taken combat/health, 6,255 facts, saves (Gates 5B-1..5B-5)
python -I tools\run_phase5b_tests.py

# Phase 6 & 7: Multi-client bot playbooks, scenario validator, animcheck parity, flight shrink & launcher QA (Gates 6A-7B)
python -I tools\run_phase6_7_tests.py

# Phase 8: Full 5-Act Start-to-Finish Dual-Instance Playtest & Side-by-Side Screenshot Verifier
python -I tools\run_coop_playtest_screenshots.py

# Phase 9 Part 1: Bright Falls Daylight, 4-Frame Smooth Locomotion, Physical Mind Place (Tab), Live F6/F7/F8, Live nl_entity_fact, Crash/Relaunch Mid-Chapter Rejoin & Real Unskipped Cutscenes
python -I tools\run_coop_deep_verify_part1.py

# Phase 9 Part 2: Initiation 4: We Sing (darkplace_musical), Organic Car Transition, Real Lethal Taken Kill (0 HP), 16,000-HP Nightingale Boss Arena & Genuine 0-HP Death/Checkpoint Recovery
python -I tools\run_coop_deep_verify_part2.py
```

The Phase 8 & 9 live verification suites write structured reports (`local/coop_playtest_report.json`, `local/deep_verify_part1_report.json`, `local/deep_verify_part2_report.json`) and side-by-side Host + Client PNG captures across every campaign biome, *We Sing*, Mind Place, lethal combat, and the Nightingale Boss Arena into `local/playtest_screenshots/`.

---

## 6. Campaign Co-op Gameplay Policies & Known Issues

* **Mind Place & Writer's Room Isolation (`character_space/*`):** Entering Saga's Mind Place or Alan's Writer's Room is isolated per player so one player inspecting the Case Board or Profiling does not force the other player out of combat in the physical world. Case Board clue discoveries (`story/*`, `quest/*`) still replicate across both players.
* **Host Save Authority:** Only the Host writes canonical campaign progress (`coop_host_save.json`). Guest save triggers are intercepted and suppressed so joining a friend's campaign never overwrites the guest's single-player saves.
* **Protagonist Reality Switching (Saga vs. Alan Episodes):** Both players must remain in the same active episode (`cauldronlake`, `watery`, `brightfalls`, or `darkplace`). When the Host triggers a puddle Reality Switch or episode transition, a load barrier holds session replication until both peers finish streaming the target episode.
* **First-Time Shader/Level Streaming:** When running two instances on a single PC for local QA, load the level on the Host first before loading on the Client to avoid simultaneous disk I/O contention on `data_pack2`.
