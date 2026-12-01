# Alan Wake 2 Co-op — Project Rules

## Safety & Repository Boundaries
- **Read-Only Targets (NEVER modify):** original game install directory (`AW2_GAME_DIR`), `%LOCALAPPDATA%\Remedy\AlanWake2`, `refs/coop-anything`.
- **Stay Local Only:** Keep `local/`, `release/`, `build/`, and temporary artifacts out of commits.
- **Zero Static TLS:** Both `build\bin\aw2_coop_core.dll` (`v1`) and `build_v2\bin\aw2_coop_core.dll` (`v2`) MUST have `IMAGE_DIRECTORY_ENTRY_TLS == (0, 0)` (never use `thread_local`; keep `/Zc:threadSafeInit-`).

## Northlight Engine & Luau Invariants
- **Frozen Global Table (`L->gt`):** Never call `lua_setfield(L, kLuaPseudoGlobalsIndex, ...)` inside hooks or C++ helpers — Northlight freezes globals and throws `attempt to modify a readonly table`. Store handles in C++ atomics and pass lightuserdata directly via Luau C-API (`TValue` stride `0x18`, `tt = 2`) with RAII active-script binding (`[userdata + 0x18] = unit`).
- **Luau Ternary Pitfall:** Never write `ok and val or 'ERR'` when `val` can be `false` or `nil`; always use `if ok then ... else ... end`.
- **Menu-Join Follow Path:** When Host has an explicit jump point, Guest must boot `targetW/targetEp/targetJp` directly (`directEntry`) rather than trampolining through Cauldron Lake prologue (`jp_000_arrival_at_parking_area`, which story-locks Mind Place).
- **Simulated Input Limits:** `nl_input_simulate_press` works for keyboard keys (`KEY_W`, `KEY_TAB`, `KEY_1`, `KEY_F`) and `MOUSE_DELTA_X/Y`, but does not reliably inject mouse clicks on cloaked windows.

## Silent Launch & Test Hygiene
- Always launch `AlanWake2.exe` via `tools/run_phase2_tests.py:launch_instance(...)` (off-monitor cloak + `AW2_COOP_SILENT_WINDOW=1` cursor guards); never use raw `Popen`.
- Verify original game/save manifest before and after runs and ensure zero stray `AlanWake2.exe` processes remain.
