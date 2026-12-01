import json
import os
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

import pefile

REPO_ROOT = Path(r".")
sys.path.insert(0, str(REPO_ROOT / "tools"))
import run_phase2_tests as p2  # type: ignore

BUILD_V1_BIN = REPO_ROOT / "build" / "bin"
BUILD_V2_BIN = REPO_ROOT / "build_v2" / "bin"
TEST_HOST_DIR = REPO_ROOT / "test_game_host"
TEST_CLIENT_DIR = REPO_ROOT / "test_game_client"
LOCAL_DIR = REPO_ROOT / "local"
FLIGHT_PY = REPO_ROOT / "refs" / "coop-anything" / "tools" / "flight" / "flight.py"
CHAOS_PY = REPO_ROOT / "refs" / "coop-anything" / "tools" / "chaos" / "chaos.py"
HOTRELOAD_PY = REPO_ROOT / "refs" / "coop-anything" / "tools" / "hotreload" / "hotreload.py"
SETUP_PY = REPO_ROOT / "tools" / "setup_test_game.py"

HOST_RPC_PORT = 39051
CLIENT_RPC_PORT = 39052
HOST_CTRL_PORT = 39600
CLIENT_CTRL_PORT = 39601
HOST_UDP_PORT = 27974

REQUIRED_STEAM_EXPORTS = [
    "SteamAPI_IsSteamRunning",
    "SteamAPI_InitFlat",
    "SteamAPI_Shutdown",
    "SteamAPI_GetHSteamPipe",
    "SteamAPI_ManualDispatch_Init",
    "SteamAPI_ManualDispatch_RunFrame",
    "SteamAPI_ManualDispatch_GetNextCallback",
    "SteamAPI_ManualDispatch_FreeLastCallback",
    "SteamAPI_ManualDispatch_GetAPICallResult",
    "SteamAPI_SteamUser_v023",
    "SteamAPI_SteamMatchmaking_v009",
    "SteamAPI_SteamFriends_v018",
    "SteamAPI_SteamNetworkingMessages_SteamAPI_v002",
    "SteamAPI_SteamNetworkingUtils_SteamAPI_v004",
    "SteamAPI_ISteamUser_GetSteamID",
    "SteamAPI_ISteamUser_BLoggedOn",
    "SteamAPI_ISteamMatchmaking_CreateLobby",
    "SteamAPI_ISteamMatchmaking_JoinLobby",
    "SteamAPI_ISteamMatchmaking_LeaveLobby",
    "SteamAPI_ISteamMatchmaking_SetLobbyData",
    "SteamAPI_ISteamMatchmaking_GetLobbyData",
    "SteamAPI_ISteamMatchmaking_SetLobbyJoinable",
    "SteamAPI_ISteamMatchmaking_GetLobbyOwner",
    "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers",
    "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex",
    "SteamAPI_SteamNetworkingIdentity_SetSteamID64",
    "SteamAPI_SteamNetworkingIdentity_GetSteamID64",
    "SteamAPI_ISteamNetworkingMessages_SendMessageToUser",
    "SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel",
    "SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser",
    "SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser",
    "SteamAPI_SteamNetworkingMessage_t_Release",
]

MUTATION_TWINS = [
    "stale_epoch_accepted",
    "stale_seq_accepted",
    "echo_adopted",
    "no_idempotency",
    "two_owners",
    "spawn_dup",
    "pickup_dup",
    "handoff_respawn",
    "digest_unstable",
    "no_retransmit",
    "no_world_epoch",
    "stale_assignment_echo",
]


def log(msg: str) -> None:
    print(f"[phase4_5a] {msg}", flush=True)


def verify_original_manifest() -> None:
    p2.verify_original_manifest("phase4_5a")


def check_zero_tls(dll_path: Path) -> tuple[int, int]:
    pe = pefile.PE(str(dll_path), fast_load=False)
    try:
        tls_dir = pe.OPTIONAL_HEADER.DATA_DIRECTORY[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_TLS"]]
        return int(tls_dir.VirtualAddress), int(tls_dir.Size)
    finally:
        pe.close()


def check_exports(dll_path: Path, required: list[str]) -> list[str]:
    pe = pefile.PE(str(dll_path), fast_load=False)
    try:
        exported = set()
        if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
            for sym in pe.DIRECTORY_ENTRY_EXPORT.symbols:
                if sym.name:
                    exported.add(sym.name.decode("ascii", errors="ignore"))
        return [r for r in required if r not in exported]
    finally:
        pe.close()


def rpc_call(port: int, method: str, params: dict | None = None, timeout: float = 8.0) -> dict:
    req = {"id": "1", "method": method, "params": params or {}}
    payload = (json.dumps(req) + "\n").encode("utf-8")
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
        s.settimeout(timeout)
        s.sendall(payload)
        buf = b""
        while b"\n" not in buf:
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
    line = buf.split(b"\n", 1)[0].decode("utf-8", errors="replace")
    return json.loads(line)


def rpc_exec(port: int, cmd: str, timeout: float = 8.0) -> dict:
    resp = rpc_call(port, "exec", {"cmd": cmd}, timeout=timeout)
    if not resp.get("ok"):
        raise RuntimeError(f"RPC exec({cmd}) on port {port} failed: {resp}")
    out_str = resp.get("data", {}).get("output", "{}")
    return json.loads(out_str)


def wait_for_rpc(port: int, timeout: float = 40.0) -> dict:
    t0 = time.time()
    last_err = None
    while time.time() - t0 < timeout:
        try:
            resp = rpc_call(port, "ping", {}, timeout=2.0)
            if resp.get("ok"):
                return resp["data"]
        except Exception as e:
            last_err = e
        time.sleep(0.3)
    raise TimeoutError(f"Timed out waiting for RPC bridge on port {port}: {last_err}")


def kill_all_aw2() -> None:
    subprocess.run(
        ["powershell", "-NoProfile", "-Command", "Get-Process AlanWake2 -ErrorAction SilentlyContinue | Stop-Process -Force"],
        check=False,
    )
    time.sleep(0.5)


def count_aw2_processes() -> int:
    res = subprocess.run(
        ["powershell", "-NoProfile", "-Command", "@(Get-Process AlanWake2 -ErrorAction SilentlyContinue).Count"],
        capture_output=True,
        text=True,
        check=False,
    )
    try:
        return int(res.stdout.strip())
    except ValueError:
        return 0


def deploy_binaries(target_dir: Path) -> None:
    shutil.copy2(BUILD_V1_BIN / "XInput1_4.dll", target_dir / "XInput1_4.dll")
    shutil.copy2(BUILD_V1_BIN / "aw2_coop_core.dll", target_dir / "aw2_coop_core.dll")
    shutil.copy2(BUILD_V1_BIN / "steam_api64.dll", target_dir / "steam_api64.dll")
    (target_dir / "steam_appid.txt").write_text("480\n", encoding="utf-8")


def gate_4a_static_and_tls() -> None:
    log("=== Gate 4A: Static PE, Zero-TLS & Mock Steam Export Verification ===")
    verify_original_manifest()

    v1_dll = BUILD_V1_BIN / "aw2_coop_core.dll"
    v2_dll = BUILD_V2_BIN / "aw2_coop_core.dll"
    mock_steam_dll = BUILD_V1_BIN / "steam_api64.dll"
    sync_tests_exe = BUILD_V1_BIN / "aw2_sync_tests.exe"
    coopfuzz_exe = BUILD_V1_BIN / "aw2_coopfuzz.exe"

    for p in (v1_dll, v2_dll, mock_steam_dll, sync_tests_exe, coopfuzz_exe):
        if not p.exists():
            raise FileNotFoundError(f"Missing required build artifact: {p}")

    v1_tls = check_zero_tls(v1_dll)
    v2_tls = check_zero_tls(v2_dll)
    if v1_tls != (0, 0) or v2_tls != (0, 0):
        raise RuntimeError(f"Static TLS detected! v1={v1_tls}, v2={v2_tls}")

    missing_exports = check_exports(mock_steam_dll, REQUIRED_STEAM_EXPORTS)
    if missing_exports:
        raise RuntimeError(f"mock steam_api64.dll missing exports: {missing_exports}")

    log(f"Gate 4A PASS: v1_tls={v1_tls}, v2_tls={v2_tls}, mock_steam_exports={len(REQUIRED_STEAM_EXPORTS)}/{len(REQUIRED_STEAM_EXPORTS)}")


def gate_4b_offline_sync_flight_and_fuzz() -> None:
    log("=== Gate 4B: Offline Sync Core, Flight Recorder Divergence & Seeded Fuzzer (200 Clean + 12/12 Twins) ===")
    flight_out = LOCAL_DIR / "test_flight"
    if flight_out.exists():
        shutil.rmtree(flight_out)
    flight_out.mkdir(parents=True, exist_ok=True)

    # 1. Run aw2_sync_tests.exe
    sync_tests_exe = BUILD_V1_BIN / "aw2_sync_tests.exe"
    mock_steam_dll = BUILD_V1_BIN / "steam_api64.dll"
    res = subprocess.run(
        [str(sync_tests_exe), "--out-dir", str(flight_out), "--mock-dll", str(mock_steam_dll)],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0 or "ALL OK" not in res.stdout:
        raise RuntimeError(f"aw2_sync_tests.exe FAILED (rc={res.returncode}):\n{res.stdout}\n{res.stderr}")
    log(f"aw2_sync_tests.exe output: {res.stdout.strip().splitlines()[0]}")

    # 2. Verify flight.py diverge on clean_host.cofr + clean_client.cofr -> exit 0
    clean_res = subprocess.run(
        [
            sys.executable, "-I", str(FLIGHT_PY), "diverge", "--check",
            str(flight_out / "clean_host.cofr"), str(flight_out / "clean_client.cofr"),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if clean_res.returncode != 0:
        raise RuntimeError(f"flight.py diverge --check failed on clean traces:\n{clean_res.stdout}\n{clean_res.stderr}")

    # 3. Verify flight.py diverge on desync_host.cofr + desync_client.cofr -> exit 1 & pinpoints stage.q1
    desync_res = subprocess.run(
        [
            sys.executable, "-I", str(FLIGHT_PY), "diverge", "--check",
            str(flight_out / "desync_host.cofr"), str(flight_out / "desync_client.cofr"),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if desync_res.returncode == 0 or "FIRST DIVERGENCE" not in desync_res.stdout or "stage.q1" not in desync_res.stdout:
        raise RuntimeError(f"flight.py diverge did not pinpoint stage.q1 desync:\n{desync_res.stdout}\n{desync_res.stderr}")
    log(f"flight.py diverge pinpointed: {desync_res.stdout.splitlines()[0]}")

    # 4. Run 200 clean seeded 3-player sessions in aw2_coopfuzz.exe
    coopfuzz_exe = BUILD_V1_BIN / "aw2_coopfuzz.exe"
    fuzz_clean = subprocess.run(
        [str(coopfuzz_exe), "--target", "aw2_sync", "--count", "200", "--players", "3", "--seed", "1"],
        capture_output=True,
        text=True,
        check=False,
    )
    if fuzz_clean.returncode != 0 or "200 sessions, 0 failed" not in fuzz_clean.stdout or "RESULT: ALL OK" not in fuzz_clean.stdout:
        raise RuntimeError(f"aw2_coopfuzz clean 200 sessions FAILED:\n{fuzz_clean.stdout}\n{fuzz_clean.stderr}")
    log(f"aw2_coopfuzz clean run: {[l for l in fuzz_clean.stdout.strip().splitlines() if 'coopfuzz:' in l][0]}")

    # 5. Verify all 12 mutation twins are caught by aw2_coopfuzz.exe
    caught_twins = 0
    for bug in MUTATION_TWINS:
        twin_res = subprocess.run(
            [
                str(coopfuzz_exe), "--target", "aw2_sync", "--bug", bug,
                "--count", "120", "--players", "3", "--seed", "1", "--no-shrink",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        if twin_res.returncode == 0:
            raise RuntimeError(f"Mutation twin '{bug}' WAS NOT CAUGHT by aw2_coopfuzz!")
        caught_twins += 1
        first_line = twin_res.stdout.strip().splitlines()[0] if twin_res.stdout.strip() else "FAIL"
        log(f"  twin [{caught_twins:02d}/12] {bug}: caught ({first_line})")

    log(f"Gate 4B PASS: aw2_sync_tests OK, flight.py diverge OK, 200 clean fuzz sessions OK, {caught_twins}/12 twins caught")


def bridge_exec(bridge: p2.Bridge, cmd: str, timeout_ms: int = 8000) -> dict:
    res = bridge.exec(cmd, timeout_ms=timeout_ms)
    out_str = res.get("output", "{}")
    return json.loads(out_str) if out_str else {}


def gate_4c_and_4d_live_dual_instance() -> None:
    log("=== Gate 4C & 4D: Live Dual-Instance Direct UDP + Chaos Box + Hot-Reload (v1->v2) + Steam Spacewar P2P ===")
    kill_all_aw2()
    deploy_binaries(TEST_HOST_DIR)
    deploy_binaries(TEST_CLIENT_DIR)

    host_inst_dir = LOCAL_DIR / "instances" / "host"
    client_inst_dir = LOCAL_DIR / "instances" / "client"
    host_inst_dir.mkdir(parents=True, exist_ok=True)
    client_inst_dir.mkdir(parents=True, exist_ok=True)

    mock_bus_dir = LOCAL_DIR / "live_mock_steam_bus"
    if mock_bus_dir.exists():
        shutil.rmtree(mock_bus_dir)
    mock_bus_dir.mkdir(parents=True, exist_ok=True)

    chaos_info_file = LOCAL_DIR / "chaos_relay_info.json"
    if chaos_info_file.exists():
        chaos_info_file.unlink()
    chaos_log_file = LOCAL_DIR / "chaos_packets.jsonl"
    if chaos_log_file.exists():
        chaos_log_file.unlink()

    extra_args = [
        "-skipsplashscreen", "-skipvideos", "-skipcutscenes", "-skiploadingprompt", "-nodiskcheck",
    ]
    extra_env = {
        "AW2_MOCK_STEAM_DIR": str(mock_bus_dir),
    }

    owner = "phase4_5a_pair"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=600, wait=15)
    slot_host, slot_client = slots[0], slots[1]

    host_proc = None
    client_proc = None
    chaos_proc = None

    try:
        # Start Chaos Box UDP relay in front of HOST_UDP_PORT with bad_wifi impairment profile
        chaos_proc = subprocess.Popen(
            [
                sys.executable, "-I", str(CHAOS_PY), "relay",
                "--target", f"127.0.0.1:{HOST_UDP_PORT}",
                "--profile", "bad_wifi",
                "--info-file", str(chaos_info_file),
                "--log", str(chaos_log_file),
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        t0 = time.time()
        while not chaos_info_file.exists() and time.time() - t0 < 10.0:
            time.sleep(0.1)
        if not chaos_info_file.exists():
            raise RuntimeError("Chaos Box relay failed to write info file")
        chaos_info = json.loads(chaos_info_file.read_text(encoding="utf-8"))
        chaos_listen_port = int(chaos_info["listen"])
        chaos_rpc_port = int(chaos_info["rpc"])
        log(f"Chaos Box relay active (bad_wifi): listen=127.0.0.1:{chaos_listen_port} -> target=127.0.0.1:{HOST_UDP_PORT} (rpc={chaos_rpc_port})")

        # Launch Host and Client AlanWake2.exe simultaneously using p2.launch_instance
        host_proc = p2.launch_instance(
            TEST_HOST_DIR,
            host_inst_dir,
            slot=slot_host,
            owner=owner,
            username="CoopHost",
            account_id="163801",
            extra_env=extra_env,
            extra_args=extra_args,
        )
        client_proc = p2.launch_instance(
            TEST_CLIENT_DIR,
            client_inst_dir,
            slot=slot_client,
            owner=owner,
            username="CoopClient",
            account_id="163802",
            extra_env=extra_env,
            extra_args=extra_args,
        )

        with (
            p2.wait_bridge(host_inst_dir / "bridge_endpoint.json", host_proc) as hb,
            p2.wait_bridge(client_inst_dir / "bridge_endpoint.json", client_proc) as cb,
        ):
            p2.wait_frames(hb, min_frames=15, timeout_s=75.0)
            p2.wait_frames(cb, min_frames=15, timeout_s=75.0)
            log(f"Both AlanWake2.exe instances live: host_pid={host_proc.pid} (slot={slot_host}), client_pid={client_proc.pid} (slot={slot_client})")

            # Start Direct UDP Host on HOST_UDP_PORT
            h_start = bridge_exec(hb, f"net.host udp {HOST_UDP_PORT}")
            if not h_start.get("ok"):
                raise RuntimeError(f"Host net.host udp failed: {h_start}")

            # Connect Client through Chaos Box listen port!
            c_start = bridge_exec(cb, f"net.join udp 127.0.0.1:{chaos_listen_port}")
            if not c_start.get("ok"):
                raise RuntimeError(f"Client net.join udp failed: {c_start}")

            # Wait for handshake over impaired link
            t0 = time.time()
            connected = False
            hs = {}
            cs = {}
            while time.time() - t0 < 15.0:
                hs = bridge_exec(hb, "net.status")
                cs = bridge_exec(cb, "net.status")
                if 1 in hs.get("connected_peers", []) and cs.get("welcome_received") is True:
                    connected = True
                    break
                time.sleep(0.25)
            if not connected:
                raise RuntimeError(f"UDP session handshake did not complete over Chaos Box: host={hs}, client={cs}")
            log("Direct UDP session connected through Chaos Box (bad_wifi)")

            # Verify local-only Mind Place fact is filtered out
            local_fact_res = bridge_exec(cb, "sync.set_fact character_space/in_mind_place bool true")
            if local_fact_res.get("committed") is not False or local_fact_res.get("reason") != "local_only_fact_filtered":
                raise RuntimeError(f"Local-only Mind Place fact was not filtered: {local_fact_res}")

            # Commit shared story facts & quest stage from both Host and Client, plus 3D puppet pose
            r1 = bridge_exec(hb, "sync.set_fact story/saga_arrived_cauldron_lake bool true")
            r2 = bridge_exec(cb, "sync.set_fact story/murder_site_clue_count int 3")
            r3 = bridge_exec(cb, "sync.advance_quest 101 30")
            if not (r1.get("committed") and r2.get("committed") and r3.get("ok")):
                raise RuntimeError(f"Story fact/quest commit failed: r1={r1}, r2={r2}, r3={r3}")

            # Stream multiple client puppet poses to test live interpolation on host
            for step_i in range(4):
                bridge_exec(cb, f"sync.pose {149.0 + step_i} 2.41 -120.91 0 2 1")
                time.sleep(0.08)

            # Wait for state convergence over bad_wifi
            t0 = time.time()
            converged = False
            h_sync = {}
            c_sync = {}
            while time.time() - t0 < 15.0:
                hs = bridge_exec(hb, "net.status")
                cs = bridge_exec(cb, "net.status")
                h_sync = hs.get("sync", {})
                c_sync = cs.get("sync", {})
                if (
                    h_sync.get("facts_count") == 2
                    and c_sync.get("facts_count") == 2
                    and h_sync.get("story_digest") == c_sync.get("story_digest")
                    and h_sync.get("quests", {}).get("101") == 30
                    and c_sync.get("quests", {}).get("101") == 30
                ):
                    converged = True
                    break
                time.sleep(0.25)
            if not converged:
                raise RuntimeError(f"UDP session did not converge under bad_wifi: host={hs}, client={cs}")

            pose_sample = bridge_exec(hb, "sync.sample_pose 1")
            if not pose_sample.get("ok") or pose_sample.get("weapon_id") != 2 or not pose_sample.get("flashlight_boost"):
                raise RuntimeError(f"Host failed to sample client puppet pose: {pose_sample}")

            # Query Chaos Box stats to confirm real UDP impairment occurred
            chaos_stats_res = subprocess.run(
                [sys.executable, "-I", str(CHAOS_PY), "call", "--rpc-port", str(chaos_rpc_port), "stats"],
                capture_output=True,
                text=True,
                check=True,
            )
            chaos_stats = json.loads(chaos_stats_res.stdout)
            c2s_seen = chaos_stats.get("c2s", {}).get("seen", 0)
            s2c_seen = chaos_stats.get("s2c", {}).get("seen", 0)
            if c2s_seen < 3 or s2c_seen < 3:
                raise RuntimeError(f"Chaos Box saw too few packets: {chaos_stats}")
            log(
                f"UDP + bad_wifi converged: story_digest={h_sync['story_digest']}, "
                f"c2s_seen={c2s_seen}, s2c_seen={s2c_seen}, pose_seq={pose_sample['pose_seq']}"
            )

            # ---- Gate 4C Part 2: Live Hot-Reload (v1 -> v2) on Host During Active Session ----
            log("Performing live hot-reload swap (v1 -> v2) on Host while connected...")
            pipe_name = f"aw2_coop_reload_{slot_host}"
            swap_res = subprocess.run(
                [
                    sys.executable, "-I", str(HOTRELOAD_PY), "swap",
                    "--pipe", pipe_name,
                    "--dll", str(BUILD_V2_BIN / "aw2_coop_core.dll"),
                    "--root", str(TEST_HOST_DIR),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            if swap_res.returncode != 0:
                raise RuntimeError(f"Hot-reload swap v1->v2 failed:\n{swap_res.stdout}\n{swap_res.stderr}")

            host_state_v2 = hb.state().get("core", {})
            if host_state_v2.get("build_tag") != "v2" or host_state_v2.get("generation") != 2:
                raise RuntimeError(f"Host did not transition to v2 generation 2: {host_state_v2}")

            # Commit a new fact on v2 and verify it replicates to client and preserves the 2 pre-reload facts
            r_post = bridge_exec(hb, "sync.set_fact story/post_hotreload_v2_fact int 777")
            if not r_post.get("committed"):
                raise RuntimeError(f"Post-reload fact commit failed: {r_post}")

            t0 = time.time()
            v2_converged = False
            while time.time() - t0 < 15.0:
                hs = bridge_exec(hb, "net.status")
                cs = bridge_exec(cb, "net.status")
                h_sync = hs.get("sync", {})
                c_sync = cs.get("sync", {})
                if (
                    h_sync.get("facts_count") == 3
                    and c_sync.get("facts_count") == 3
                    and h_sync.get("story_digest") == c_sync.get("story_digest")
                ):
                    v2_converged = True
                    break
                time.sleep(0.25)
            if not v2_converged:
                raise RuntimeError(f"Post-hot-reload session did not converge: host={hs}, client={cs}")
            log(f"Gate 4C PASS: Hot-reload v1->v2 preserved session and converged 3/3 facts (digest={h_sync['story_digest']})")

            # ---- Gate 4D: Live Dual-Instance Steam Spacewar Transport (AppID 480 via steam_api64.dll) ----
            log("=== Gate 4D: Switching live AlanWake2.exe pair to Steam Spacewar Transport (AppID 480) ===")
            h_steam = bridge_exec(hb, "net.host steam")
            if not h_steam.get("ok") or not h_steam.get("connect_info", "").startswith("steam_lobby:"):
                raise RuntimeError(f"Host net.host steam failed: {h_steam}")
            steam_connect_info = h_steam["connect_info"]
            log(f"Steam Host created AppID 480 lobby: {steam_connect_info}")

            c_steam = bridge_exec(cb, f"net.join steam {steam_connect_info}")
            if not c_steam.get("ok"):
                raise RuntimeError(f"Client net.join steam failed: {c_steam}")

            t0 = time.time()
            steam_connected = False
            while time.time() - t0 < 15.0:
                hs = bridge_exec(hb, "net.status")
                cs = bridge_exec(cb, "net.status")
                if (
                    hs.get("transport_kind") == "steam"
                    and cs.get("transport_kind") == "steam"
                    and 1 in hs.get("connected_peers", [])
                    and cs.get("welcome_received") is True
                ):
                    steam_connected = True
                    break
                time.sleep(0.25)
            if not steam_connected:
                raise RuntimeError(f"Steam Spacewar P2P handshake did not complete: host={hs}, client={cs}")

            # Commit story fact & trigger level transition barrier over Steam P2P
            bridge_exec(hb, "sync.set_fact story/steam_spacewar_p2p_active bool true")
            bridge_exec(hb, "sync.transition gameworld watery jp_watery_harbor")
            time.sleep(0.4)
            bridge_exec(cb, "sync.level_ready")
            bridge_exec(hb, "sync.level_ready")

            t0 = time.time()
            steam_converged = False
            while time.time() - t0 < 15.0:
                hs = bridge_exec(hb, "net.status")
                cs = bridge_exec(cb, "net.status")
                h_sync = hs.get("sync", {})
                c_sync = cs.get("sync", {})
                if (
                    h_sync.get("world_epoch") == 1
                    and c_sync.get("world_epoch") == 1
                    and h_sync.get("episode_name") == "watery"
                    and c_sync.get("episode_name") == "watery"
                    and h_sync.get("barrier_active") is False
                    and c_sync.get("barrier_active") is False
                    and h_sync.get("story_digest") == c_sync.get("story_digest")
                ):
                    steam_converged = True
                    break
                time.sleep(0.25)
            if not steam_converged:
                raise RuntimeError(f"Steam Spacewar session did not converge after level transition: host={hs}, client={cs}")

            # Dump live flight recorder traces (.cofr) from both AlanWake2.exe instances and verify 0 divergence
            live_flight_dir = LOCAL_DIR / "live_flight"
            live_flight_dir.mkdir(parents=True, exist_ok=True)
            host_cofr = str(live_flight_dir / "live_host.cofr")
            client_cofr = str(live_flight_dir / "live_client.cofr")
            hd = bridge_exec(hb, f"sync.dump_flight {host_cofr}")
            cd = bridge_exec(cb, f"sync.dump_flight {client_cofr}")
            if not (hd.get("ok") and cd.get("ok")):
                raise RuntimeError(f"Live sync.dump_flight failed: hd={hd}, cd={cd}")

            live_div = subprocess.run(
                [sys.executable, "-I", str(FLIGHT_PY), "diverge", "--check", host_cofr, client_cofr],
                capture_output=True,
                text=True,
                check=False,
            )
            if live_div.returncode != 0:
                raise RuntimeError(f"Live flight.py diverge found divergence between live instances:\n{live_div.stdout}\n{live_div.stderr}")

            log(
                f"Gate 4D PASS: Steam Spacewar lobby={hs.get('lobby_id')}, "
                f"session_requests_accepted={hs['transport_stats']['session_requests_accepted']}, "
                f"world_epoch=1, episode=watery, live .cofr divergence=0"
            )

    finally:
        if chaos_proc and chaos_proc.poll() is None:
            chaos_proc.terminate()
            try:
                chaos_proc.wait(timeout=5)
            except Exception:
                chaos_proc.kill()
        p2.stop_proc(client_proc)
        p2.stop_proc(host_proc)
        p2.gameslot.release(owner=owner)
        kill_all_aw2()


def gate_4e_hygiene_and_integrity() -> None:
    log("=== Gate 4E: Process Hygiene & Read-Only Install Integrity ===")
    kill_all_aw2()
    rem = count_aw2_processes()
    if rem != 0:
        raise RuntimeError(f"Expected 0 stray AlanWake2.exe processes, found {rem}")
    verify_original_manifest()
    log("Gate 4E PASS: 0 stray processes, original game install & saves 100% untouched")


def main() -> int:
    try:
        gate_4a_static_and_tls()
        gate_4b_offline_sync_flight_and_fuzz()
        gate_4c_and_4d_live_dual_instance()
        gate_4e_hygiene_and_integrity()
        print("RESULT: PASS", flush=True)
        return 0
    except Exception as e:
        print(f"RESULT: FAIL ({e})", file=sys.stderr, flush=True)
        kill_all_aw2()
        return 1


if __name__ == "__main__":
    sys.exit(main())
