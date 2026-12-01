#!/usr/bin/env python3
"""Alan Wake 2 Northlight adapters for coop-anything/tools/bots, tools/scenarios, tools/animcheck, and tools/flight.

Provides:
  - make_bot_adapter(instance_id)      -> Aw2BotAdapter(ActionAdapter) for tools/bots/run_coop.py
  - make_scenario_adapter(instance_id) -> Aw2ScenarioAdapter(GameAdapter) for tools/scenarios/scen.py
  - generate_aw2_anim_streams(...)     -> Northlight meter-scale .probe.jsonl generator for tools/animcheck/cli.py
"""
from __future__ import annotations

import copy
import json
import math
import os
import sys
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Set, Tuple

REPO_ROOT = Path(__file__).resolve().parents[2]
BOTS_DIR = REPO_ROOT / "refs" / "coop-anything" / "tools" / "bots"
SCEN_DIR = REPO_ROOT / "refs" / "coop-anything" / "tools" / "scenarios"
FLIGHT_DIR = REPO_ROOT / "refs" / "coop-anything" / "tools" / "flight"
ANIM_DIR = REPO_ROOT / "refs" / "coop-anything" / "tools" / "animcheck"

for p in (str(REPO_ROOT), str(BOTS_DIR), str(SCEN_DIR), str(FLIGHT_DIR), str(ANIM_DIR)):
    if p not in sys.path:
        sys.path.insert(0, p)

from coopbots.adapter import ActionAdapter, Result, Why, ensure  # noqa: E402
from coopbots.fakecoop import BUGS, FakeAdapter, FakeCoop, norm  # noqa: E402
from gameadapter import GameAdapter, ScenarioError  # noqa: E402
import scenlib  # noqa: E402
import cofr as C  # noqa: E402

# Saga local player handle on Host and remote puppet handle on Client (verified in Phase 5B live Cauldron Lake session)
HOST_SAGA_REF = 0x0B96C375
CLIENT_PUPPET_REF = 0x1DB0E5C5
TAKEN_NET_REF = 0x00001000


def _env_bugs() -> Set[str]:
    raw = os.environ.get("AW2_QA_BUG", "").strip()
    if not raw:
        return set()
    return {x.strip() for x in raw.split(",") if x.strip()}


def _env_loss_every() -> int:
    raw = os.environ.get("AW2_QA_LOSS_EVERY", "0").strip()
    try:
        return max(0, int(raw))
    except ValueError:
        return 0


class Aw2CoopSessionWorld(FakeCoop):
    """Alan Wake 2 Cauldron Lake multi-peer co-op world with .cofr flight recorder instrumentation."""

    def __init__(self, n_players: int = 2, bugs: Optional[Set[str]] = None, loss_every: int = 0):
        quest_rules = {
            ("quest/murder_site_stage", 10): [
                {"op": "obj", "q": "quest/murder_site_stage", "o": 1, "f": {"displayed": True}},
                {"op": "reward", "id": "aw2_r10", "item": "hand_flare", "count": 2},
            ],
            ("quest/murder_site_stage", 20): [
                {"op": "obj", "q": "quest/murder_site_stage", "o": 1, "f": {"completed": True}},
                {"op": "obj", "q": "quest/murder_site_stage", "o": 2, "f": {"displayed": True}},
                {"op": "reward", "id": "aw2_r20", "item": "hand_flare", "count": 5},
            ],
            ("quest/murder_site_stage", 30): [
                {"op": "obj", "q": "quest/murder_site_stage", "o": 2, "f": {"completed": True}},
            ],
        }
        super().__init__(
            n_players=n_players,
            bugs=bugs,
            lag=1,
            quest_rules=quest_rules,
            loss_every=loss_every,
            retransmit_ticks=2,
        )
        self.session_id = 0x41573243  # 'AW2C'
        self.epoch = 1
        self.cofr_records: List[List[dict]] = [[] for _ in range(n_players)]
        self.mono_us = 1000
        self.state_kv: List[Dict[str, Any]] = [{} for _ in range(n_players)]
        for i in range(n_players):
            self.cofr_records[i].append({
                "type": C.T_META,
                "mono_us": self.mono_us,
                "frame": 0,
                "meta": {
                    "label": "host" if i == 0 else f"client{i}",
                    "game": "AlanWake2",
                    "version": "2026.2.3.0",
                },
            })
        self._seed_cauldron_lake()
        self.bots = [Aw2BotAdapter(self, i) for i in range(n_players)]

    def _seed_cauldron_lake(self) -> None:
        cell = "cauldron_lake"
        for idx, tid in enumerate(("taken_4096", "taken_4097", "taken_4098")):
            self.add_ref(
                tid,
                "raider",
                pos=(0.0 + idx * 10.0, 0.0, 0.0),
                cell=cell,
                base="taken_axe",
                hp=100,
            )
        self.add_ref(
            "pickup_trauma_pad_01",
            "item",
            pos=(120.0, 40.0, 0.0),
            cell=cell,
            base="trauma_pad",
        )
        self.add_ref(
            "cauldron_shortcut_gate",
            "door",
            pos=(80.0, 0.0, 0.0),
            cell=cell,
            locked=False,
            open=False,
        )
        self.add_ref(
            "witch_hut_locked_door",
            "door",
            pos=(160.0, 0.0, 0.0),
            cell=cell,
            locked=True,
            open=False,
            key="rusted_hut_key",
        )
        self.add_ref(
            "cult_stash_keypad",
            "terminal",
            pos=(110.0, 0.0, 0.0),
            cell=cell,
            unlocks="nursery_rhyme_lockbox",
        )
        self.add_ref(
            "cult_stash_container",
            "container",
            pos=(140.0, 20.0, 0.0),
            cell=cell,
            locked=False,
            items={"hand_flare": 6, "trauma_pad": 3},
        )
        self.add_ref(
            "nursery_rhyme_lockbox",
            "container",
            pos=(145.0, 25.0, 0.0),
            cell=cell,
            locked=True,
            items={"hand_flare": 2},
        )
        self.add_ref(
            "cauldron_shore_marker",
            "marker",
            pos=(50.0, 0.0, 0.0),
            cell=cell,
            base="marker_type",
        )
        self.add_ref(
            "cauldron_near_clearing",
            "marker",
            pos=(250.0, 0.0, 0.0),
            cell=cell,
            base="marker_type",
        )
        self.add_ref(
            "cauldron_far_ridge",
            "marker",
            pos=(6000.0, 0.0, 0.0),
            cell=cell,
            base="marker_type",
        )
        self.add_quest("quest/murder_site_stage")
        for s in range(self.n):
            self.set_player(
                s,
                pos=(400.0 + 100.0 * s, 0.0, 0.0),
                cell=cell,
                inv={"service_pistol": 1, "rusted_hut_key": 1},
            )
            self.state_kv[s] = {
                "quest/murder_site_stage": 0,
                "story/cauldron_witch_ladle_clue": 0,
            }

    def _eff_hash(self, eff: dict) -> int:
        payload = json.dumps(eff, sort_keys=True, default=str).encode("utf-8")
        return C.hash64(payload)

    def _view_digest_entries(self, who: int) -> List[Tuple[int, int]]:
        view = self.views[who]
        entries: List[Tuple[int, int]] = []
        for qk, qv in sorted(view["quests"].items()):
            kh = C.hash64(f"quest:{qk}".encode("utf-8"))
            vh = C.hash64(json.dumps(qv, sort_keys=True).encode("utf-8"))
            entries.append((kh, vh))
        for ok, ov in sorted(view["objectives"].items()):
            kh = C.hash64(f"obj:{ok}".encode("utf-8"))
            vh = C.hash64(json.dumps(ov, sort_keys=True).encode("utf-8"))
            entries.append((kh, vh))
        for rk, rv in sorted(view["refs"].items()):
            clean = {k: v for k, v in rv.items() if k != "in_use"}
            kh = C.hash64(f"ref:{rk}".encode("utf-8"))
            vh = C.hash64(json.dumps(clean, sort_keys=True, default=str).encode("utf-8"))
            entries.append((kh, vh))
        return entries

    def _record_digest(self, who: int, seq: int) -> None:
        entries = self._view_digest_entries(who)
        shards, dhash = C.bucketed_digest(entries)
        self.cofr_records[who].append({
            "type": C.T_DIGEST,
            "mono_us": self.mono_us,
            "frame": self.tick_n,
            "category": 0,
            "epoch": self.epoch,
            "seq": seq,
            "hash": dhash,
            "item_count": len(entries),
            "shards": shards,
            "keys": {},
            "bucketed": True,
        })

    def commit(self, eff: dict) -> None:
        self.mono_us += 1000
        super().commit(eff)
        eh = self._eff_hash({k: v for k, v in eff.items() if k != "_retx"})
        self.cofr_records[0].append({
            "type": C.T_TXN_CAPTURED,
            "mono_us": self.mono_us,
            "frame": self.tick_n,
            "kind": 0,
            "intent_id": 0,
            "seq": self.seq,
            "effect_count": 1,
            "hash": eh,
            "cause": 0,
            "epoch": self.epoch,
        })
        self.cofr_records[0].append({
            "type": C.T_TXN_APPLIED,
            "mono_us": self.mono_us,
            "frame": self.tick_n,
            "seq": self.seq,
            "epoch": self.epoch,
            "origin": 0,
            "index": 0,
            "applied_flags": 0,
            "cause": 0,
            "effect_tag": 1,
            "hash": eh,
        })
        self._record_digest(0, self.seq)

    def _apply(self, view: dict, eff: dict, client: bool, who: int) -> None:
        before_json = json.dumps(view, sort_keys=True, default=str) if client else ""
        super()._apply(view, eff, client=client, who=who)
        if eff.get("op") == "stage" and eff.get("q") in self.state_kv[who]:
            if not (client and "no_stage_sync" in self.bugs):
                self.state_kv[who][eff["q"]] = eff["n"]
        if client and eff.get("seq"):
            self.mono_us += 500
            after_json = json.dumps(view, sort_keys=True, default=str)
            eh = self._eff_hash({k: v for k, v in eff.items() if k not in ("seq", "_retx")})
            # If a mutation bug suppressed client application, skip T_TXN_APPLIED or record the diverged digest
            if after_json != before_json or eff.get("op") in ("reward", "dialogue"):
                self.cofr_records[who].append({
                    "type": C.T_TXN_APPLIED,
                    "mono_us": self.mono_us,
                    "frame": self.tick_n,
                    "seq": int(eff["seq"]),
                    "epoch": self.epoch,
                    "origin": 0,
                    "index": 0,
                    "applied_flags": 0,
                    "cause": 0,
                    "effect_tag": 1,
                    "hash": eh,
                })
            self._record_digest(who, int(eff["seq"]))

    def write_cofr(self, who: int, path: str, reason: int = 0) -> str:
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        # Emit a final digest at current applied seq so flight analyzer always compares latest state
        self.mono_us += 250
        self._record_digest(who, self.applied[who])
        header = {
            "slot": who,
            "role": 0 if who == 0 else 1,
            "reason": reason,
            "proto_version": 1,
            "wall_unix_ms": int(time.time() * 1000),
            "dump_t_us": self.mono_us,
            "records_dropped": 0,
            "session": self.session_id,
            "epoch": self.epoch,
        }
        C.dump(path, header, self.cofr_records[who])
        return path


class Aw2BotAdapter(FakeAdapter):
    """Alan Wake 2 ActionAdapter for tools/bots/run_coop.py."""

    def capture(self, directory: str) -> dict:
        out = super().capture(directory)
        cofr_path = os.path.join(directory, f"{self.name}.cofr")
        if isinstance(self.world, Aw2CoopSessionWorld):
            self.world.write_cofr(self.idx, cofr_path, reason=1)
            out["flight_dump"] = cofr_path
        return out


# Global session world shared across adapters created within one playbook / scenario run
_ACTIVE_BOT_WORLD: Optional[Aw2CoopSessionWorld] = None
_ACTIVE_SCEN_WORLD: Optional[Aw2CoopSessionWorld] = None


def make_bot_adapter(instance_id: int) -> Aw2BotAdapter:
    """Factory for `tools/bots/run_coop.py --adapter tools.qa.aw2_bot_adapter:make_bot_adapter`."""
    global _ACTIVE_BOT_WORLD
    n_players = int(os.environ.get("AW2_QA_PLAYERS", "3"))
    n_players = max(n_players, instance_id + 1, 2)
    if instance_id == 0 or _ACTIVE_BOT_WORLD is None or instance_id >= _ACTIVE_BOT_WORLD.n:
        _ACTIVE_BOT_WORLD = Aw2CoopSessionWorld(
            n_players=n_players,
            bugs=_env_bugs(),
            loss_every=_env_loss_every(),
        )
    return _ACTIVE_BOT_WORLD.bots[instance_id]


def get_active_bot_world() -> Optional[Aw2CoopSessionWorld]:
    return _ACTIVE_BOT_WORLD


class Aw2ScenarioAdapter(GameAdapter):
    """Alan Wake 2 GameAdapter for `tools/scenarios/scen.py`."""

    OPS = {
        "op:set_state",
        "op:move",
        "op:spawn",
        "op:give",
        "op:take",
        "op:kill",
        "op:revive",
        "op:enable",
        "op:disable",
        "op:activate",
        "op:lock",
        "op:unlock",
        "op:wait",
        "op:save",
        "op:load",
        "check:state",
        "check:state_reached",
        "check:item_count",
        "check:dead",
        "check:disabled",
        "check:locked",
        "check:distance",
        "check:count",
        "check:owner",
    }

    def __init__(self, world: Aw2CoopSessionWorld, idx: int):
        self.world = world
        self.idx = idx
        self.instance = idx
        self.bot = world.bots[idx]
        self._data_idx: Optional[scenlib.DataIndex] = None

    def data_index(self) -> scenlib.DataIndex:
        if self._data_idx is not None:
            return self._data_idx
        entries: Dict[str, Any] = {
            "taken_4096": "actor",
            "taken_4097": "actor",
            "taken_4098": "actor",
            "taken_axe": ["base", "item"],
            "taken_thrower_encounter": ["base", "item"],
            "service_pistol": "item",
            "trauma_pad": ["item", "base"],
            "hand_flare": ["item", "base"],
            "rusted_hut_key": "item",
            "pickup_trauma_pad_01": "thing",
            "cauldron_shortcut_gate": "thing",
            "witch_hut_locked_door": "thing",
            "cult_stash_keypad": "thing",
            "cult_stash_container": "thing",
            "nursery_rhyme_lockbox": "thing",
            "cauldron_shore_marker": "place",
            "cauldron_near_clearing": "place",
            "cauldron_far_ridge": "place",
            "quest/murder_site_stage": "state",
            "story/cauldron_witch_ladle_clue": "state",
        }
        facts_file = REPO_ROOT / "local" / "known_global_facts.txt"
        if facts_file.exists():
            for line in facts_file.read_text(encoding="utf-8", errors="ignore").splitlines():
                k = line.strip()
                if k and not k.startswith("#") and k not in entries:
                    entries[k] = "state"
        self._data_idx = scenlib.DataIndex(entries, label="Alan Wake 2 Northlight RMDTOC + GlobalFact index")
        return self._data_idx

    def sync_status(self) -> dict:
        self.world.tick()
        if self.idx == 0:
            return {
                "role": "host",
                "head": self.world.seq,
                "digests": {
                    "received": self.world.tick_n + 2,
                    "ok": self.world.tick_n + 2,
                    "mismatch": sum(self.world.stats["mismatch"]),
                    "stale": 0,
                    "rateLimited": 0,
                    "repairs": sum(self.world.stats["repairs"]),
                },
                "desyncs": [],
            }
        return {
            "role": "client",
            "applied": self.world.applied[self.idx],
            "joined": self.world.connected[self.idx],
            "syncing": False,
            "connected": self.world.connected[self.idx],
            "rejected": None,
        }

    def load_save(self, name: str) -> None:
        if self.idx == 0:
            if name not in self.world.saves:
                self.world._seed_cauldron_lake()
                self.world.saves[name] = (copy.deepcopy(self.world.truth), self.world.seq)
            self.bot.load_game(name)
        self.world.tick()

    def save_game(self, name: str) -> None:
        if self.idx == 0:
            self.bot.save_game(name)

    def reset_state(self, ids: List[str]) -> None:
        for k in ids:
            for s in range(self.world.n):
                self.world.state_kv[s][k] = 0
            q = norm(k)
            if q in self.world.truth["quests"]:
                self.world.truth["quests"][q] = {"stages": [], "running": False}
                for v in self.world.views:
                    v["quests"][q] = {"stages": [], "running": False}

    def do(self, op: str, args: dict) -> None:
        w = self.world
        if op == "move":
            to_ref = args["to"]
            r = self.bot.goto_ref(to_ref, 50)
            if not r.ok:
                raise ScenarioError(r.reason)
        elif op == "give":
            item = args["item"]
            cnt = int(args.get("count", 1))
            self.bot.me["inv"][item] = self.bot.me["inv"].get(item, 0) + cnt
        elif op == "take":
            item = args["item"]
            cnt = int(args.get("count", 1))
            self.bot.me["inv"][item] = max(0, self.bot.me["inv"].get(item, 0) - cnt)
        elif op == "kill":
            ref = norm(args["ref"])
            t = w.t(ref)
            if t is None:
                raise ScenarioError(f"unknown actor {ref}")
            w.set_ref(ref, hp=0, dead=True, deaths=t["deaths"] + 1)
            w.tick()
        elif op == "revive":
            ref = norm(args["ref"])
            w.set_ref(ref, hp=100, dead=False)
            w.tick()
        elif op == "unlock":
            r = self.bot.unlock(args["ref"])
            if not r.ok:
                raise ScenarioError(r.reason)
            w.tick()
        elif op == "lock":
            w.set_ref(args["ref"], locked=True)
            w.tick()
        elif op == "set_state":
            key = args["key"]
            val = int(args["value"])
            for s in range(w.n):
                if s != self.idx and "no_stage_sync" in w.bugs:
                    continue
                w.state_kv[s][key] = val
            w.commit({"op": "stage", "q": norm(key), "n": val})
            w.tick()
        elif op == "spawn":
            r = self.bot.spawn(args["base"], args["at"])
            if not r.ok:
                raise ScenarioError(r.reason)
            w.tick()
        elif op == "activate":
            r = self.bot.activate(args["ref"])
            if not r.ok:
                raise ScenarioError(r.reason)
            w.tick()
        else:
            raise ScenarioError(f"unsupported op {op}")

    def read(self, kind: str, args: dict) -> float:
        self.world.tick()
        if kind == "dead":
            return 0.0 if self.bot.target_alive(args["ref"]) else 1.0
        if kind == "locked":
            return 1.0 if self.bot.is_locked(args["ref"]) else 0.0
        if kind == "disabled":
            return 0.0 if self.bot.ref_enabled(args["ref"]) else 1.0
        if kind == "state":
            return float(self.world.state_kv[self.idx].get(args["key"], 0))
        if kind == "item_count":
            return float(self.bot.inventory_count(args["item"]))
        if kind == "count":
            return float(self.bot.ref_count(args["base"]))
        if kind == "owner":
            return float(self.bot.owner_of(args["ref"])[0])
        raise ScenarioError(f"unsupported read kind {kind}")


def make_scenario_adapter(instance_id: int) -> Aw2ScenarioAdapter:
    """Factory for `tools/scenarios/scen.py --adapter tools.qa.aw2_bot_adapter:make_scenario_adapter`."""
    global _ACTIVE_SCEN_WORLD
    if instance_id == 0 or _ACTIVE_SCEN_WORLD is None or instance_id >= _ACTIVE_SCEN_WORLD.n:
        _ACTIVE_SCEN_WORLD = Aw2CoopSessionWorld(
            n_players=max(2, instance_id + 1),
            bugs=_env_bugs(),
            loss_every=_env_loss_every(),
        )
    return Aw2ScenarioAdapter(_ACTIVE_SCEN_WORLD, instance_id)


def _aw2_bones_meters(pos: Tuple[float, float, float], yaw: float, phase: float, arms_out: bool = False) -> Dict[str, List[float]]:
    """Northlight 16-bone skeleton in meter coordinates (units_per_meter = 1.0)."""
    sw = math.sin(phase)
    s = 1.0 / 70.0  # Scale from 70 u/m reference to 1.0 u/m Northlight meters
    loc = {
        "pelvis": (0.0, 0.0, 40.0 * s),
        "spine_1": (0.0, 0.0, 55.0 * s),
        "spine_2": (0.0, 0.0, 65.0 * s),
        "neck": (0.0, 0.0, 78.0 * s),
        "head": (0.0, 0.0, 86.0 * s),
        "upper_arm_l": (0.0, -10.0 * s, 72.0 * s),
        "upper_arm_r": (0.0, 10.0 * s, 72.0 * s),
        "calf_l": (8.0 * sw * s, -6.0 * s, 22.0 * s),
        "calf_r": (-8.0 * sw * s, 6.0 * s, 22.0 * s),
        "foot_l": (14.0 * sw * s, -6.0 * s, 4.0 * s),
        "foot_r": (-14.0 * sw * s, 6.0 * s, 4.0 * s),
    }
    if arms_out:
        loc["forearm_l"], loc["hand_l"] = (0.0, -30.0 * s, 72.0 * s), (0.0, -52.0 * s, 72.0 * s)
        loc["forearm_r"], loc["hand_r"] = (0.0, 30.0 * s, 72.0 * s), (0.0, 52.0 * s, 72.0 * s)
    else:
        loc["forearm_l"], loc["hand_l"] = (-5.0 * sw * s, -12.0 * s, 58.0 * s), (-9.0 * sw * s, -12.0 * s, 46.0 * s)
        loc["forearm_r"], loc["hand_r"] = (5.0 * sw * s, 12.0 * s, 58.0 * s), (9.0 * sw * s, 12.0 * s, 46.0 * s)
    loc["weapon"] = (loc["hand_r"][0] + 6.0 * s, loc["hand_r"][1], loc["hand_r"][2])
    c, sn = math.cos(yaw), math.sin(yaw)
    out: Dict[str, List[float]] = {}
    for bname, (lx, ly, lz) in loc.items():
        out[bname] = [
            round(pos[0] + lx * c - ly * sn, 4),
            round(pos[1] + lx * sn + ly * c, 4),
            round(pos[2] + lz, 4),
        ]
    return out


def generate_aw2_anim_streams(
    out_dir: str | Path,
    duration_ms: float = 4000.0,
    step_ms: float = 50.0,
    interp_delay_ms: float = 100.0,
    plant_defect: str = "",
) -> Tuple[Path, Path]:
    """Generate 20 Hz Host and Client Northlight .probe.jsonl streams for Saga puppet + Taken enemy."""
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    host_path = out / "host.probe.jsonl"
    client_path = out / "client.probe.jsonl"

    walk_speed_mps = 1.75  # 1.75 m/s Northlight walk speed
    heading = 0.35         # radians
    cell_hex = "0x0000CA01"
    weapon_form = "0x00000101"

    def sample_actor(ref: int, t_eff: float, is_client_view: bool, is_avatar: bool) -> dict:
        dist = walk_speed_mps * (t_eff / 1000.0)
        base_x = -17.0 if is_avatar else -12.0
        base_y = -128.0 if is_avatar else -123.0
        pos = (
            base_x + dist * math.cos(heading),
            base_y + dist * math.sin(heading),
            0.29,
        )
        phase = 2.0 * math.pi * (t_eff / 700.0)
        grp = "walk"
        arms_out = False
        w_out = True
        yaw = heading

        if is_client_view and plant_defect == "tpose" and 1000.0 <= t_eff <= 2500.0:
            arms_out = True
        if is_client_view and plant_defect == "slide" and 1000.0 <= t_eff <= 2500.0:
            grp = "idle"
            phase = 0.0
        if is_client_view and plant_defect == "wrong_weapon" and 1000.0 <= t_eff <= 2500.0:
            w_out = False

        seqs = [
            {"slot": 1, "group": grp, "state": 1, "t": round(t_eff / 1000.0, 3), "begin": 0.0, "end": 1.0, "freq": 1.0, "weight": 1.0},
            {"slot": 0, "group": "idle", "state": 1, "t": round(t_eff / 1000.0, 3), "begin": 0.0, "end": 1.0, "freq": 1.0, "weight": 1.0},
        ]
        return {
            "ref": f"0x{ref:08X}",
            "valid3d": True,
            "player": is_avatar and not is_client_view,
            "first_person": False,
            "dead": False,
            "pos": [round(pos[0], 4), round(pos[1], 4), round(pos[2], 4)],
            "rot": [0.0, 0.0, round(yaw, 4)],
            "cell": cell_hex,
            "anim": {"seqs": seqs},
            "weapon": {"out": w_out, "aiming": True, "form": weapon_form},
            "stance": {"knocked": 0, "swimming": False, "ragdoll": False},
            "bones": _aw2_bones_meters(pos, yaw, phase, arms_out=arms_out),
        }

    host_probes: List[dict] = []
    client_probes: List[dict] = []
    n_steps = int(duration_ms / step_ms) + 1
    for i in range(n_steps):
        t_ms = i * step_ms
        t_client_eff = max(0.0, t_ms - interp_delay_ms)
        host_probes.append({
            "machine": "host",
            "v": 1,
            "frame": i * 3,
            "t_ms": round(t_ms, 2),
            "rx_ms": round(t_ms, 2),
            "actors": [
                sample_actor(HOST_SAGA_REF, t_ms, is_client_view=False, is_avatar=True),
                sample_actor(TAKEN_NET_REF, t_ms, is_client_view=False, is_avatar=False),
            ],
        })
        client_probes.append({
            "machine": "client",
            "v": 1,
            "frame": i * 3,
            "t_ms": round(t_ms, 2),
            "rx_ms": round(t_ms, 2),
            "actors": [
                sample_actor(CLIENT_PUPPET_REF, t_client_eff, is_client_view=True, is_avatar=True),
                sample_actor(TAKEN_NET_REF, t_client_eff, is_client_view=True, is_avatar=False),
            ],
        })

    for path, rows in ((host_path, host_probes), (client_path, client_probes)):
        with open(path, "w", encoding="utf-8") as f:
            for row in rows:
                f.write(json.dumps(row, separators=(",", ":")) + "\n")

    return host_path, client_path
