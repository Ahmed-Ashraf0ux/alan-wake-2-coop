#!/usr/bin/env python3
"""Phase 6 & 7 Automated Multi-Client Bot QA & Friend Packaging Verification Suite.

Gates:
  - Gate 6A: Reference QA tool self-test suites & mutation twins (scenarios, bots, animcheck, flight).
  - Gate 6B: Alan Wake 2 scenario validation + execution, 8 multi-client co-op bot playbooks (normal + bad_wifi),
             planted desync mutation twins, and .cofr flight recorder failure shrinking + offline regression replay.
  - Gate 6C: Alan Wake 2 Northlight animation & pose parity profile validation, clean 20 Hz stream analysis
             (HTML + JSON report), and T-pose / sliding / wrong-weapon mutation twins.
  - Gate 7A: Friend installer & launcher (aw2_coop_launcher.py) pinned SHA-256 verification, wrong-binary rejection
             mutation twin, UDP & Steam Spacewar install/host/join/status, zero clobbering of dxgi.dll/d3d12.dll,
             and 100% clean uninstall restoration.
  - Gate 7B: Process hygiene (0 stray AlanWake2.exe) & read-only original install manifest verification.
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Optional

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools import run_phase2_tests as p2  # noqa: E402
from tools import run_phase3_tests as p3  # noqa: E402
from tools.qa import aw2_bot_adapter as qa_adapter  # noqa: E402


def _run_py(args: List[str], env_extra: Optional[Dict[str, str]] = None, cwd: Path = REPO_ROOT) -> subprocess.CompletedProcess:
    env = os.environ.copy()
    if env_extra:
        env.update(env_extra)
    cmd = [sys.executable, "-I"] + args
    return subprocess.run(cmd, cwd=str(cwd), env=env, capture_output=True, text=True)


def gate_6a_reference_tool_suites() -> Dict[str, Any]:
    print("[Gate 6A] Running reference QA tool self-tests (scenarios, bots, animcheck, flight)...", flush=True)
    suites = [
        ("scenarios", [str(REPO_ROOT / "refs/coop-anything/tools/scenarios/run_tests.py")]),
        ("bots", [str(REPO_ROOT / "refs/coop-anything/tools/bots/run_tests.py")]),
        ("animcheck", [str(REPO_ROOT / "refs/coop-anything/tools/animcheck/run_tests.py")]),
        ("flight", [str(REPO_ROOT / "refs/coop-anything/tools/flight/run_tests.py"), "--no-cpp"]),
    ]
    out: Dict[str, Any] = {}
    for name, cmd in suites:
        res = _run_py(cmd)
        if res.returncode != 0:
            raise AssertionError(f"Reference tool suite {name} failed (exit {res.returncode}):\n{res.stdout}\n{res.stderr}")
        out[name] = {"exit_code": res.returncode, "tail": res.stdout.strip().splitlines()[-3:]}
        print(f"  [OK] {name}: {out[name]['tail'][-1]}", flush=True)
    return out


def gate_6b_aw2_scenarios_bots_and_flight() -> Dict[str, Any]:
    print("[Gate 6B] Running Alan Wake 2 scenario validation, multi-client bot playbooks, and .cofr flight shrink...", flush=True)
    scen_py = str(REPO_ROOT / "refs/coop-anything/tools/scenarios/scen.py")
    run_coop_py = str(REPO_ROOT / "refs/coop-anything/tools/bots/run_coop.py")
    from_failure_py = str(REPO_ROOT / "refs/coop-anything/tools/flight/from_failure.py")
    regress_py = str(REPO_ROOT / "refs/coop-anything/tools/flight/regress.py")
    scen_dir = str(REPO_ROOT / "tools/qa/scenarios")

    # 1. Validate AW2 scenarios against the 6,255+ Northlight GlobalFact + RMDTOC index
    r_val = _run_py([scen_py, "--dir", scen_dir, "validate", "--adapter", "tools.qa.aw2_bot_adapter:make_scenario_adapter"])
    assert r_val.returncode == 0, f"scen.py validate failed:\n{r_val.stdout}\n{r_val.stderr}"

    # 2. Mutation twin: scenario with a typo in a Northlight fact id must be rejected with nearest-match suggestion
    with tempfile.TemporaryDirectory() as tmpd:
        bad_scen = json.loads((REPO_ROOT / "tools/qa/scenarios/murder_site_story_sync.json").read_text(encoding="utf-8"))
        bad_scen["name"] = "bad_fact_twin"
        bad_scen["objects"]["WitchLadleClue"]["id"] = "story/cauldron_witch_ladle_cluX"
        bad_path = Path(tmpd) / "bad_fact_twin.json"
        bad_path.write_text(json.dumps(bad_scen), encoding="utf-8")
        r_bad_val = _run_py([scen_py, "validate", str(bad_path), "--adapter", "tools.qa.aw2_bot_adapter:make_scenario_adapter"])
        assert r_bad_val.returncode != 0, "Mutation twin failed: bad Northlight fact ID was not rejected by scen.py validate!"
        assert "story/cauldron_witch_ladle_clue" in r_bad_val.stdout, (
            f"Expected nearest-match diagnostic in output, got:\n{r_bad_val.stdout}"
        )

    # 3. Run AW2 scenarios (cauldron_lake_coop reload + murder_site_story_sync in-place jump)
    scen_json_out = REPO_ROOT / "local" / "qa_out" / "scenarios_result.json"
    scen_state_out = REPO_ROOT / "local" / "qa_out" / "scenarios_state.json"
    if scen_state_out.exists():
        scen_state_out.unlink()
    r_run = _run_py([
        scen_py, "--dir", scen_dir, "run",
        "--adapter", "tools.qa.aw2_bot_adapter:make_scenario_adapter",
        "--state", str(scen_state_out),
        "--json", str(scen_json_out),
    ])
    assert r_run.returncode == 0, f"scen.py run failed:\n{r_run.stdout}\n{r_run.stderr}"
    scen_results = json.loads(scen_json_out.read_text(encoding="utf-8"))
    assert len(scen_results) == 2 and all(x["status"] == "pass" for x in scen_results), f"Bad scenario results: {scen_results}"
    assert scen_results[0]["jump"]["reload"] is True and scen_results[1]["jump"]["reload"] is False, (
        f"Expected first scenario reload=True and second in-place reload=False: {scen_results}"
    )

    # 4. Run all 8 multi-client co-op bot playbooks on clean link
    bots_clean_dir = REPO_ROOT / "local" / "qa_out" / "bots_clean"
    if bots_clean_dir.exists():
        shutil.rmtree(bots_clean_dir)
    playbooks = "fight,ownership_handoff,loot_race,container_share,door_lock,quest_sync,save_load_rejoin,spawn_once"
    r_bots = _run_py([
        run_coop_py,
        "--adapter", "tools.qa.aw2_bot_adapter:make_bot_adapter",
        "--scenario", str(REPO_ROOT / "tools/qa/scenarios/cauldron_lake_coop.json"),
        "--playbook", playbooks,
        "--timescale", "4",
        "--outdir", str(bots_clean_dir),
    ])
    assert r_bots.returncode == 0, f"Clean bot playbooks failed:\n{r_bots.stdout}\n{r_bots.stderr}"
    bots_summary = json.loads((bots_clean_dir / "summary.json").read_text(encoding="utf-8"))
    assert bots_summary["ok"] is True and len(bots_summary["results"]) == 8

    # 5. Run resumable playbooks under impaired link (`bad_wifi`, AW2_QA_LOSS_EVERY=5)
    bots_wifi_dir = REPO_ROOT / "local" / "qa_out" / "bots_bad_wifi"
    if bots_wifi_dir.exists():
        shutil.rmtree(bots_wifi_dir)
    r_wifi = _run_py(
        [
            run_coop_py,
            "--adapter", "tools.qa.aw2_bot_adapter:make_bot_adapter",
            "--scenario", str(REPO_ROOT / "tools/qa/scenarios/cauldron_lake_coop.json"),
            "--playbook", "loot_race,quest_sync",
            "--link", "bad_wifi",
            "--timescale", "4",
            "--outdir", str(bots_wifi_dir),
        ],
        env_extra={"AW2_QA_LOSS_EVERY": "5"},
    )
    assert r_wifi.returncode == 0, f"bad_wifi impaired-link bot playbooks failed:\n{r_wifi.stdout}\n{r_wifi.stderr}"

    # 6. Mutation Twins + Flight Recorder (.cofr) Failure Shrinking & Regression Replay
    bots_fail_dir = REPO_ROOT / "local" / "qa_out" / "bots_mutant_no_stage_sync"
    if bots_fail_dir.exists():
        shutil.rmtree(bots_fail_dir)
    r_mut1 = _run_py(
        [
            run_coop_py,
            "--adapter", "tools.qa.aw2_bot_adapter:make_bot_adapter",
            "--scenario", str(REPO_ROOT / "tools/qa/scenarios/cauldron_lake_coop.json"),
            "--playbook", "quest_sync",
            "--timescale", "4",
            "--outdir", str(bots_fail_dir),
        ],
        env_extra={"AW2_QA_BUG": "no_stage_sync"},
    )
    assert r_mut1.returncode != 0, "Mutation twin AW2_QA_BUG=no_stage_sync should have failed quest_sync!"

    bots_fail_dup = REPO_ROOT / "local" / "qa_out" / "bots_mutant_dup_pickup"
    if bots_fail_dup.exists():
        shutil.rmtree(bots_fail_dup)
    r_mut2 = _run_py(
        [
            run_coop_py,
            "--adapter", "tools.qa.aw2_bot_adapter:make_bot_adapter",
            "--scenario", str(REPO_ROOT / "tools/qa/scenarios/cauldron_lake_coop.json"),
            "--playbook", "loot_race",
            "--timescale", "4",
            "--outdir", str(bots_fail_dup),
        ],
        env_extra={"AW2_QA_BUG": "dup_pickup"},
    )
    assert r_mut2.returncode != 0, "Mutation twin AW2_QA_BUG=dup_pickup should have failed loot_race!"

    # Shrink the captured .cofr failure from bots_fail_dir into a standalone regression case and replay it
    regress_dir = REPO_ROOT / "local" / "qa_out" / "flight_regress"
    if regress_dir.exists():
        shutil.rmtree(regress_dir)
    r_ff = _run_py([
        from_failure_py,
        str(bots_fail_dir),
        "--out", str(regress_dir),
        "--name", "aw2_no_stage_sync_shrunk",
    ])
    assert r_ff.returncode == 0, f"from_failure.py failed to reproduce/shrink .cofr failure:\n{r_ff.stdout}\n{r_ff.stderr}"
    shrunk_case = regress_dir / "aw2_no_stage_sync_shrunk.json"
    assert shrunk_case.exists(), f"Expected shrunk regression fixture at {shrunk_case}"

    r_reg = _run_py([regress_py, str(regress_dir)])
    assert r_reg.returncode == 0, f"regress.py failed on shrunk regression fixture:\n{r_reg.stdout}\n{r_reg.stderr}"

    print("  [OK] Scenarios validated & run; 8 playbooks passed (clean + bad_wifi); twins caught & shrunk to .cofr regression fixture.", flush=True)
    return {
        "scenarios_validated": 2,
        "bad_fact_twin_caught": True,
        "scenarios_ran": [x["scenario"] for x in scen_results],
        "playbooks_passed": [x["playbook"] for x in bots_summary["results"]],
        "bad_wifi_passed": ["loot_race", "quest_sync"],
        "mutation_twins_caught": ["no_stage_sync", "dup_pickup"],
        "shrunk_regression_fixture": str(shrunk_case),
    }


def gate_6c_aw2_animcheck() -> Dict[str, Any]:
    print("[Gate 6C] Running Alan Wake 2 Northlight animation & pose parity verification (animcheck)...", flush=True)
    anim_cli = str(REPO_ROOT / "refs/coop-anything/tools/animcheck/cli.py")
    profile_path = str(REPO_ROOT / "tools/qa/aw2_anim_profile.json")

    # 1. Validate profile
    r_prof = _run_py([anim_cli, "profile", profile_path])
    assert r_prof.returncode == 0, f"animcheck profile validation failed:\n{r_prof.stdout}\n{r_prof.stderr}"

    # 2. Generate clean 20 Hz Northlight streams and verify parity
    anim_out = REPO_ROOT / "local" / "qa_out" / "anim_clean"
    host_jsonl, client_jsonl = qa_adapter.generate_aw2_anim_streams(anim_out, plant_defect="")
    report_json = anim_out / "report.json"
    report_html = anim_out / "report.html"
    avatar_spec = f"saga=host:{qa_adapter.HOST_SAGA_REF:08X}>client:{qa_adapter.CLIENT_PUPPET_REF:08X}"

    r_clean = _run_py([
        anim_cli, "analyze",
        f"host={host_jsonl}",
        f"client={client_jsonl}",
        "--profile", profile_path,
        "--avatar", avatar_spec,
        "--json", str(report_json),
        "--html", str(report_html),
        "--assert", "glitches==0",
        "--assert", "wrong_weapon==0",
        "--assert", "wrong_facing==0",
        "--assert", "avatar.pose_err_p95<=0.18",
        "--assert", "pose_err_p95<=0.18",
    ])
    assert r_clean.returncode == 0, f"Clean animcheck stream failed:\n{r_clean.stdout}\n{r_clean.stderr}"
    rep = json.loads(report_json.read_text(encoding="utf-8"))
    assert rep["ok"] is True and report_html.exists()

    # 3. Mutation twins: T-pose, sliding, and wrong_weapon defects must fail animcheck
    caught_defects: Dict[str, Any] = {}
    for defect, counter_key in (("tpose", "avatar.glitch.tpose"), ("slide", "avatar.glitch.sliding"), ("wrong_weapon", "avatar.wrong_weapon")):
        d_out = REPO_ROOT / "local" / "qa_out" / f"anim_defect_{defect}"
        h_p, c_p = qa_adapter.generate_aw2_anim_streams(d_out, plant_defect=defect)
        d_json = d_out / "report.json"
        r_def = _run_py([
            anim_cli, "analyze",
            f"host={h_p}",
            f"client={c_p}",
            "--profile", profile_path,
            "--avatar", avatar_spec,
            "--json", str(d_json),
        ])
        assert r_def.returncode != 0, f"Animcheck mutation twin {defect!r} did not fail analyze!"
        d_rep = json.loads(d_json.read_text(encoding="utf-8"))
        val = d_rep["counters"].get(counter_key, 0)
        assert val > 0, f"Expected {counter_key} > 0 for defect {defect!r}, got counters: {d_rep['counters']}"
        caught_defects[defect] = {counter_key: val}

    print(f"  [OK] Clean Northlight stream passed (pose_err_p95={rep['counters']['pose_err_p95']}m, glitches=0); 3/3 anim defects caught.", flush=True)
    return {
        "profile": r_prof.stdout.strip(),
        "clean_counters": {
            "samples": rep["counters"]["samples"],
            "actors": rep["counters"]["actors"],
            "pose_err_p95": rep["counters"]["pose_err_p95"],
            "avatar_pose_err_p95": rep["counters"].get("avatar.pose_err_p95"),
            "glitches": rep["counters"]["glitches"],
        },
        "report_html": str(report_html),
        "defects_caught": caught_defects,
    }


def gate_7a_friend_launcher_packaging() -> Dict[str, Any]:
    print("[Gate 7A] Verifying friend installer & launcher (aw2_coop_launcher.py)...", flush=True)
    launcher_py = str(REPO_ROOT / "tools/aw2_coop_launcher.py")
    test_game = REPO_ROOT / "test_game"

    # 1. Mutation twin: wrong-SHA256 / wrong-size executable must be refused
    with tempfile.TemporaryDirectory() as tmpd:
        fake_exe = Path(tmpd) / "AlanWake2.exe"
        fake_exe.write_bytes(b"MZ_FAKE_EXECUTABLE")
        r_bad = _run_py([launcher_py, "verify", "--game-dir", tmpd])
        assert r_bad.returncode != 0, "Launcher verify accepted a wrong-size/wrong-SHA256 AlanWake2.exe!"
        r_bad_inst = _run_py([launcher_py, "install", "--game-dir", tmpd])
        assert r_bad_inst.returncode != 0, "Launcher install accepted a wrong-size/wrong-SHA256 AlanWake2.exe!"

    # 2. Verify against isolated test_game directory
    r_ver = _run_py([launcher_py, "verify", "--game-dir", str(test_game)])
    assert r_ver.returncode == 0, f"Launcher verify failed on test_game:\n{r_ver.stdout}\n{r_ver.stderr}"
    ver_data = json.loads(r_ver.stdout)
    assert ver_data["sha256"] == "0E7A7B5FE05ADA30AC043D96EEB658E934DB96B4783479ADE64495ED428B5904"
    assert ver_data["protected_dlls"]["dxgi.dll"]["present"] is True
    assert ver_data["protected_dlls"]["d3d12.dll"]["present"] is True

    # 3. Clean uninstall first, then test full install -> host (--no-launch) -> join (--no-launch) -> status -> uninstall cycle
    r_un0 = _run_py([launcher_py, "uninstall", "--game-dir", str(test_game)])
    assert r_un0.returncode == 0, f"Initial uninstall failed:\n{r_un0.stdout}\n{r_un0.stderr}"
    assert not (test_game / "XInput1_4.dll").exists()

    # Install + configure Steam Spacewar Host
    r_host_steam = _run_py([
        launcher_py, "host",
        "--game-dir", str(test_game),
        "--transport", "steam",
        "--lobby-id", "0x1097752435547001",
        "--no-launch",
    ])
    assert r_host_steam.returncode == 0, f"Launcher host (steam) failed:\n{r_host_steam.stdout}"
    assert (test_game / "XInput1_4.dll").exists()
    assert (test_game / "aw2_coop_core.dll").exists()
    assert (test_game / "aw2_coop_installed.json").exists()
    assert (test_game / "steam_appid.txt").exists()

    # Configure Direct UDP Join
    r_join_udp = _run_py([
        launcher_py, "join",
        "--game-dir", str(test_game),
        "--transport", "udp",
        "--target", "192.168.1.50:27015",
        "--no-launch",
    ])
    assert r_join_udp.returncode == 0, f"Launcher join (udp) failed:\n{r_join_udp.stdout}"

    # Check status
    r_stat = _run_py([launcher_py, "status", "--game-dir", str(test_game)])
    assert r_stat.returncode == 0, f"Launcher status failed:\n{r_stat.stdout}"
    stat_data = json.loads(r_stat.stdout)
    assert stat_data["installed"] is True

    # Uninstall and verify 100% clean restoration
    r_un1 = _run_py([launcher_py, "uninstall", "--game-dir", str(test_game)])
    assert r_un1.returncode == 0, f"Uninstall failed:\n{r_un1.stdout}"
    un_data = json.loads(r_un1.stdout)
    assert not (test_game / "XInput1_4.dll").exists()
    assert not (test_game / "aw2_coop_core.dll").exists()
    assert not (test_game / "aw2_coop_installed.json").exists()
    assert un_data["protected_dlls"] == ver_data["protected_dlls"], "Protected third-party DLL hashes changed!"

    # Re-install mod into test_game so test_game remains ready to launch
    r_inst_final = _run_py([launcher_py, "install", "--game-dir", str(test_game), "--transport", "udp"])
    assert r_inst_final.returncode == 0, f"Final re-install failed:\n{r_inst_final.stdout}"

    print("  [OK] Launcher verified SHA-256, rejected wrong binary, preserved dxgi.dll/d3d12.dll, and passed install/uninstall cycle.", flush=True)
    return {
        "verified_sha256": ver_data["sha256"],
        "wrong_binary_twin_rejected": True,
        "protected_dlls_intact": True,
        "clean_uninstall_verified": True,
    }


def main() -> int:
    print("=" * 76, flush=True)
    print("  Alan Wake 2 Co-op — Phase 6 & 7 Automated QA & Packaging Gate Suite", flush=True)
    print("=" * 76, flush=True)

    stray_pre = p3.count_alan_wake_processes()
    assert len(stray_pre) == 0, f"Stray AlanWake2.exe processes before test: {stray_pre}"
    p2.verify_original_manifest("phase6_7_pre")

    report: Dict[str, Any] = {}
    report["gate_6a"] = gate_6a_reference_tool_suites()
    report["gate_6b"] = gate_6b_aw2_scenarios_bots_and_flight()
    report["gate_6c"] = gate_6c_aw2_animcheck()
    report["gate_7a"] = gate_7a_friend_launcher_packaging()

    print("[Gate 7B] Checking process hygiene and read-only original install manifest...", flush=True)
    stray_post = p3.count_alan_wake_processes()
    assert len(stray_post) == 0, f"Stray AlanWake2.exe processes after test: {stray_post}"
    p2.verify_original_manifest("phase6_7_post")
    report["gate_7b"] = {"stray_processes": len(stray_post), "original_manifest_intact": True}
    print("  [OK] 0 stray processes; original install manifest 100% intact.", flush=True)

    out_path = REPO_ROOT / "local" / "phase6_7_test_report.json"
    out_path.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(f"\nPhase 6 & 7 Report written to: {out_path}", flush=True)
    print("RESULT: PASS", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
