---
name: aw2-coop-verify
description: >-
  Runbook for building, testing, and packaging the Alan Wake 2 Co-op mod
  (v1/v2 TLS gates, local 2-instance UDP suites, Hyper-V VM + Steam Spacewar
  verification, and standalone AW2-Coop.exe release packaging). Use when
  verifying changes or cutting a shareable release in ..
---

# AW2 Co-op Build, Verification & Release Runbook

## 1. Core Gates (Run After Any C++ Edit)
1. Build Release `v1` and `v2`:
   - `build\aw2_coop.sln` and `build_v2\aw2_coop.sln`
2. Verify zero static TLS on both core DLLs (`IMAGE_DIRECTORY_ENTRY_TLS == (0, 0)`):
   - `build\bin\aw2_coop_core.dll`
   - `build_v2\bin\aw2_coop_core.dll`
3. Run unit tests & launcher self-test:
   - `build\bin\aw2_sync_tests.exe` (expect `13 passed, 0 failed`)
   - `python tools/aw2_coop_client.py --self-test` (expect `ALL PASSED`)

## 2. Local 2-Instance UDP Verification
- **Full feature regression (5/5):** `python tools/verify_phase8_features.py`
- **Mind Place after chapter follow:** `python tools/qa/t14_mindplace_after_follow.py`
- **Key operational details:**
  - Bright Falls jump point is `jp_010_front_of_diner` (not `jp_000_arrival_at_bright_falls`).
  - Use a `480s` boot budget with `4.0s` polling intervals during simultaneous dual-instance loads.
  - Entity-fact replication telemetry lives under bridge command `story.status` (not `facts.status`).
  - If a killed run leaves a stale gameslot lease, release it via `p2.gameslot.release(owner='...')` (not a standalone `gameslot` import).

## 3. Steam Spacewar (480) + Hyper-V VM Verification
- Check VM status/IP in `<VM_ROOT>\vm_status.json` (note Hyper-V Default Switch subnet may renumber after host reboot).
- If VM is powered off, launch `<VM_ROOT>\Start-VM-Console.cmd` (requires UAC elevation).
- Deploy & check: `python -u tools/run_vm_coop_test.py --check`
- Live Steam test: `python -u tools/run_vm_coop_test.py --transport steam`

## 4. Standalone Shareable Release Packaging
- Run `python tools/build_release.py` to freeze `AW2-Coop.exe` (Steam-only, no Python required), bundle `mod/` (`XInput1_4.dll`, `aw2_coop_core.dll`, `steam_api64.dll`, `known_global_facts.txt`) + `README.txt`, run frozen `--self-test`, and produce `release/AW2-Coop-Steam-v1.0.zip`.
