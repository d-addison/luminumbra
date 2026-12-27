#!/usr/bin/env python3
"""Drive independent populated worlds through real GameNetworkingSockets on loopback."""

from __future__ import annotations

import argparse
import heapq
import os
import platform
import re
import selectors
import signal
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from multiplayer_evidence import digest, match_worlds, read_json, require, write_json

TABLE = HERE / "gns_cases.json"
FILTER = "GnsProcessTest.DISABLED_Peer"
LOOPBACK = "127.0.0.1"
MAX_PENDING = 1024
MAX_BYTES = 4 << 20
PROBES = {"malformed": "refused_protocol", "overflow": "refused_full",
          "interrupt": "partial_discarded", "server_loss": "loss_observed",
          "diverge": "divergence_detected"}
SESSION_PROBES = set(PROBES) - {"diverge"}
# Lockstep exchanges its hashes every 30 ticks. The drifted peer goes wrong at tick 45.
CADENCE = 30
DRIFT_TICK = 45
LOCKSTEP_TICKS = 120
# Every active interval of a joined guest spans 40 ticks, so it holds this many cadence hashes.
INTERVAL_HASHES = 4
# A guest that finished catching up sees a hash within this long of the host computing it. A
# pause of 1.2 s leaves it 36 ticks, about 1.2 s, behind.
LIVE_LAG_S = 0.75
# The shipping client waits this long for a silent host.
HOST_SILENCE_MS = 30_000
MIN_TRAVEL_MM = 100
MIN_COMMANDS = 8
FAULTS = {"loss_every", "delay_ms", "jitter_ms", "reorder_every", "duplicate_every"}


def cases(table: dict, suite: str) -> list:
    require(suite in {"ci", "full"}, "unknown GNS suite")
    require(set(table) == {"schema", "cases"} and table["schema"] == "gns-cases/1"
            and isinstance(table["cases"], list),
            "unknown case table")
    names = set()
    selected = []
    for row in table["cases"]:
        name = row["name"]
        require(re.fullmatch("[a-z][a-z0-9-]*", name) and name not in names, "invalid case name")
        names.add(name)
        require(set(row) <= {"name", "model", "ci", "seconds", "drops", "guests", "probe",
                             "pause_ms", "bots", "faults", "expect"}, f"{name}: unknown parameter")
        require(row["model"] in {"lockstep", "session"} and type(row["ci"]) is bool,
                f"{name}: invalid model or suite")
        for key, low, high in (("seconds", 1, 420), ("drops", 0, 3),
                               ("pause_ms", 0, 3000), ("guests", 1, 4), ("bots", 1, 4)):
            value = row.get(key, low)
            require(type(value) is int and low <= value <= high, f"{name}: invalid {key}")
        require("seconds" in row and isinstance(row["faults"], dict)
                and set(row["faults"]) <= FAULTS, f"{name}: invalid faults")
        for key, value in row["faults"].items():
            low, high = (2, 1000) if key.endswith("_every") else (1, 100)
            require(type(value) is int and low <= value <= high, f"{name}: invalid {key}")
        expected = {"same_hash", "same_items", "bounded_queues"}
        if row.get("probe") == "diverge":
            # Peers that part are no proof of equal state. They have to notice.
            expected = {"bounded_queues"}
        if row.get("drops"):
            expected.add("rejoined")
        if row.get("pause_ms"):
            expected.add("caught_up")
        if "probe" in row:
            expected.add(PROBES[row["probe"]])
        require(row.get("probe") != "diverge" or (row["model"] == "lockstep" and not row.get("drops")),
                f"{name}: only an uninterrupted lockstep case can drift")
        if row["model"] == "lockstep":
            require(not {"guests", "pause_ms", "bots"}.intersection(row)
                    and row.get("probe", "diverge") == "diverge",
                    f"{name}: lockstep has two established peers")
        require(isinstance(row["expect"], list) and len(row["expect"]) == len(expected)
                and set(row["expect"]) == expected,
                f"{name}: missing or unknown invariant")
        if suite == "full" or row["ci"]:
            selected.append(row)
    require(selected, "empty GNS suite")
    return selected


class Relay:
    """One UDP endpoint per GNS connection. No access to the encrypted payload."""

    def __init__(self, stream, host, faults):
        self.stream = stream
        self.host = host
        self.guest = None
        self.faults = faults
        self.pending = []
        self.queued = 0
        self.stats = dict.fromkeys(FAULTS, 0)
        self.stats.update(to_host=0, to_guest=0, peak_packets=0, peak_bytes=0, sent_bytes=0)
        self.last = {"to_host": 0, "to_guest": 0}

    def accept(self, data, sender, now):
        if sender == self.host:
            require(self.guest is not None, "unexpected host datagram")
            target, direction = self.guest, "to_guest"
        else:
            if self.guest is None:
                self.guest = sender
            require(sender == self.guest and sender[0] == LOOPBACK, "unexpected relay endpoint")
            target, direction = self.host, "to_host"
        self.stats[direction] += 1
        seq = self.stats[direction]
        f = self.faults
        if "loss_every" in f and seq % f["loss_every"] == 0:
            self.stats["loss_every"] += 1
            return
        # Apply the same schedule to each direction. Only count a reorder when a
        # later original packet has actually passed the delayed packet.
        delay = f.get("delay_ms", 0)
        jitter = (seq * 103) % (1 + f.get("jitter_ms", 0))
        hold = "reorder_every" in f and seq % f["reorder_every"] == 0
        due = now + (delay + jitter + (45 if hold else 0)) / 1000
        copies = 2 if "duplicate_every" in f and seq % f["duplicate_every"] == 0 else 1
        for copy in range(copies):
            require(len(self.pending) < MAX_PENDING and self.queued + len(data) <= MAX_BYTES,
                    "relay queue overflow")
            heapq.heappush(self.pending, (due + copy * 0.001, direction, seq, copy, target, data,
                                          hold, jitter))
            self.queued += len(data)
        self.stats["peak_packets"] = max(self.stats["peak_packets"], len(self.pending))
        self.stats["peak_bytes"] = max(self.stats["peak_bytes"], self.queued)

    def flush(self, now):
        while self.pending and self.pending[0][0] <= now:
            _, direction, seq, copy, target, data, hold, jitter = heapq.heappop(self.pending)
            require(self.stream.sendto(data, target) == len(data), "short UDP send")
            self.queued -= len(data)
            self.stats["sent_bytes"] += len(data)
            if copy:
                self.stats["duplicate_every"] += 1
            else:
                self.stats["delay_ms"] += int("delay_ms" in self.faults)
                self.stats["jitter_ms"] += int(jitter != 0)
                self.stats["reorder_every"] += int(hold and seq < self.last[direction])
                self.last[direction] = max(seq, self.last[direction])


def number(value, low, high):
    return type(value) in {int, float} and low <= value <= high


def checkpoints(peer):
    """The entity, terrain, water and world hash that a lockstep peer exchanged at each tick."""
    found = {}
    for entry in peer["checkpoints"]:
        tick, *hashes = entry
        require(type(tick) is int and len(hashes) == 4
                and all(type(h) is str for h in hashes) and hashes[0] and hashes[3]
                and found.setdefault(tick, hashes) == hashes, "bad lockstep checkpoint")
    return found


def lockstep(row, host, guests, links):
    peers = [host, *guests]
    if row.get("probe") == "diverge":
        # Two peers whose avatars parted must both stop at the entity section.
        for peer in peers:
            require(peer.get("desync") is True and peer.get("section") == "entities"
                    and type(peer.get("tick")) is int
                    and DRIFT_TICK < peer["tick"] <= DRIFT_TICK + CADENCE,
                    "a peer did not notice the divergence")
        require(host["tick"] == guests[0]["tick"], "peers disagree where they parted")
        return
    for peer in peers:
        require(peer["confirmed"] == peer["ticks"] == LOCKSTEP_TICKS and peer["epochs"] == links
                and 0 <= peer["retained_bytes"] <= peer["retained_limit"]
                and peer["retained_limit"] > 0, "unfinished or unbounded lockstep")
    require(re.fullmatch("[0-9a-f]{16}", host["world_hash"])
            and host["world_hash"] == guests[0]["world_hash"], "different lockstep worlds")
    # The composite hash leaves out the avatars, so their state has to agree on its own, and
    # it has to have changed: peers that never moved would agree about nothing.
    seen = [checkpoints(peer) for peer in peers]
    shared = sorted(set(seen[0]) & set(seen[1]))
    require(len(shared) >= LOCKSTEP_TICKS // CADENCE - 1 and shared[-1] == LOCKSTEP_TICKS,
            "too few shared checkpoints")
    require(all(seen[0][tick] == seen[1][tick] for tick in shared), "peers' hashes differ")
    require(len({seen[0][tick][0] for tick in shared}) >= len(shared) - 1,
            "the entities did not change between checkpoints")
    for peer in peers:
        require(len(peer["travel_mm"]) == 2
                and all(number(t, MIN_TRAVEL_MM, 1e6) for t in peer["travel_mm"]),
                "an avatar did not move")
    require(host["travel_mm"] == guests[0]["travel_mm"], "peers' avatars went different ways")


def recovery(host, guest, epochs):
    """Every active interval of the guest has its own hashes, and they are current."""
    sent = {tick: ns for tick, ns in host["hash_ns"]}
    expected = {tick: value for tick, value in host["hashes"]}
    intervals = guest["hash_epochs"]
    require(isinstance(intervals, list) and len(intervals) == epochs, "missing active interval")
    last = 0
    for number_, entries in enumerate(intervals, 1):
        require(isinstance(entries, list) and len(entries) >= INTERVAL_HASHES,
                f"interval {number_}: missing cadence hashes")
        ticks = [entry[0] for entry in entries]
        require(ticks == sorted(set(ticks)) and ticks[0] > last,
                f"interval {number_}: hashes that an earlier interval had")
        last = ticks[-1]
        lags = []
        for tick, value, seen in entries:
            require(expected.get(tick) == value and tick in sent,
                    f"interval {number_}: hash differs from the host")
            lags.append((seen - sent[tick]) / 1e9)
        require(min(lags) >= 0 and lags[-1] <= LIVE_LAG_S,
                f"interval {number_}: still behind the host when it counted as recovered")
        if guest["pause_ms"]:
            require(lags[0] >= guest["pause_ms"] / 2000, "the pause left no backlog")


def participation(host, guests, bots, links):
    """The host applied commands of every guest and every bot, and refused stale input."""
    require(isinstance(host["players"], list), "no host-side state of the players")
    known = {entry["id"]: entry for entry in host["players"]}
    require(len(known) == len(host["players"]), "duplicate player")
    for guest in guests:
        entry = known.get(guest["body_id"])
        require(entry is not None and type(entry["sequence"]) is int
                and entry["sequence"] >= MIN_COMMANDS
                and number(entry["travel_mm"], MIN_TRAVEL_MM, 1e6),
                "the host never applied this guest's commands")
    require(isinstance(host["bot_travel_mm"], list) and len(host["bot_travel_mm"]) == bots
            and all(number(t, MIN_TRAVEL_MM, 1e6) for t in host["bot_travel_mm"]),
            "a bot stood still")
    stale = [guest["stale_sent"] for guest in guests]
    require(all(type(n) is int and n > 0 for n in stale), "no stale input was sent")
    # Every frame of an earlier epoch was counted as such, and no other frame was: that count is
    # exact. The sequence-one frames are only a lower bound, because the host also ignores
    # input that the network repeated or reordered.
    # The first guest returns links - 1 times, and sends one such frame after each return.
    other = [guest["other_epoch_sent"] for guest in guests]
    require(other == [links - 1] + [0] * (len(guests) - 1), "wrong input of an earlier epoch")
    require(host["other_epoch_inputs"] == sum(other),
            "earlier-epoch input was not refused exactly once")
    require(type(host["ignored_inputs"]) is int and host["ignored_inputs"] >= sum(stale),
            "stale input was not refused")


def verify(row, host, guests, probe, relays):
    for stats in relays:
        require(stats["to_host"] and stats["to_guest"] and stats["sent_bytes"] and
                0 < stats["peak_packets"] <= MAX_PENDING and 0 < stats["peak_bytes"] <= MAX_BYTES,
                "missing duplex GNS traffic or invalid queue peak")
    for fault in row["faults"]:
        require(any(s[fault] for s in relays), f"fault never observed: {fault}")
    count = row.get("guests", 1)
    links = row.get("drops", 0) + 1
    require(len(guests) == count and len(relays) == count + links - 1 + int(
        row.get("probe") in {"overflow", "malformed", "interrupt"}), "missing peer or link")
    if row["model"] == "lockstep":
        if row.get("probe") != "diverge":
            require(all(p["items"] == 7 for p in [host, *guests]), "inventory changed")
        lockstep(row, host, guests, links)
        return
    require(all(p["items"] == 7 for p in [host, *guests]), "inventory changed")
    require(0 < host["history_bytes"] <= host["history_limit"] <= 8 << 20
            and 0 < host["history_ticks"] <= 900 and 0 < host["joining"] <= 2
            and 0 <= host["connections"] <= 8 and host["guests"] == count
            and host["bots"] == row.get("bots", 1)
            and 0 < host["transfer_bytes"] <= 128 << 20, "session limits or load")
    require(len({g["player"] for g in guests}) == count, "duplicate player")
    for index, guest in enumerate(guests):
        expected = links if index == 0 else 1
        require(guest["epochs"] == list(range(1, expected + 1)) and guest["player"] > 0
                and guest["active_ticks"] >= 40, "incomplete join")
        # One restore when the host still has the ticks that the guest missed.
        require(type(guest["restores"]) is int and guest["restores"] == 1,
                "reconnect restored again or never restored")
        require(guest["stall_ms"] == HOST_SILENCE_MS, "guest gave up on a silent host too early")
        require(guest["pause_ms"] == (row.get("pause_ms", 0) if index == count - 1 else 0),
                "slow guest was not exercised")
        require(int(guest["pause_ms"] > 0) < guest["peak_ticks_per_poll"] <= 8,
                "missing catch-up or exceeded guest tick budget")
        match_worlds(host, guest, 4 * expected)
        recovery(host, guest, expected)
    participation(host, guests, row.get("bots", 1), links)
    action = row.get("probe")
    # A guest that leaves puts its pack down. A resident keeps its own.
    resident = action == "interrupt"
    if action != "server_loss":
        departure = host["departure"]
        require(departure == {"carried": 7 if resident else 0, "left": 0 if resident else 7},
                "the pack is not where the departure left it")
    require(host["full"] is (action == "overflow") and host["malformed"] is (action == "malformed"),
            "unexpected admission result on host")
    if action == "overflow":
        require(probe["refusal"] == "full", "capacity refusal missing")
    elif action == "malformed":
        require(probe["refusal"] == "protocol", "malformed frame was not refused")
    elif action == "interrupt":
        require(0 < probe["partial"] < probe["total"] <= 128 << 20
                and probe["discarded"] is True, "partial transfer not discarded")
    elif action == "server_loss":
        require(probe["reason"], "guest did not detect server loss")


def endpoint(stack):
    stream = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
    stream.bind((LOOPBACK, 0))
    stream.setblocking(False)
    return stream


def reap(process, receipt):
    if process.returncode is None and hasattr(os, "wait4"):
        pid, status, usage = os.wait4(process.pid, os.WNOHANG)
        if pid:
            process.returncode = os.waitstatus_to_exitcode(status)
            receipt.update(cpu_s=usage.ru_utime + usage.ru_stime, peak_rss=usage.ru_maxrss)
    elif process.returncode is None:
        process.poll()
    receipt["exit"] = process.returncode
    return process.returncode


def exercise(row, binary, directory, report):
    start = time.monotonic()
    deadline = start + row["seconds"]
    count = row.get("guests", 1)
    action = row.get("probe")
    roles = {f"guest-{i}": 1 for i in range(count)}
    roles["guest-0"] += row.get("drops", 0)
    if action in {"malformed", "overflow", "interrupt"}:
        roles[action] = 1
    children = {}
    killed = False
    report["processes"] = {}
    report["relays"] = []
    with ExitStack() as stack:
        selector = stack.enter_context(selectors.DefaultSelector())
        # Reserve all ports at once. Only the host-side sockets are then relinquished.
        reservations = []
        relays = []
        ports = {"host": []}
        for role, number in roles.items():
            ports[role] = []
            for _ in range(number):
                reserve = endpoint(stack)
                reservations.append(reserve)
                stream = endpoint(stack)
                relay = Relay(stream, reserve.getsockname(), row["faults"])
                selector.register(stream, selectors.EVENT_READ, relay)
                ports["host"].append(relay.host[1])
                ports[role].append(stream.getsockname()[1])
                relays.append(relay)
                report["relays"].append(relay.stats)

        def launch(name):
            home = directory / name
            home.mkdir()
            plan = {"role": "guest" if name.startswith("guest-") else name,
                    "model": row["model"], "guests": count, "ports": ports[name],
                    "bots": row.get("bots", 1),
                    "pause_ms": row.get("pause_ms", 0) if name == f"guest-{count - 1}" else 0,
                    "interrupt": action == "interrupt", "server_loss": action == "server_loss",
                    "diverge": action == "diverge"}
            write_json(home / "peer.json", plan)
            command = [str(binary), "--gtest_also_run_disabled_tests", f"--gtest_filter={FILTER}"]
            scratch = stack.enter_context(tempfile.TemporaryDirectory(dir=home))
            env = dict(os.environ, LUMINUMBRA_JOB_WORKERS="1", TMPDIR=scratch, TMP=scratch,
                       TEMP=scratch)
            with (home / "process.log").open("xb") as log:
                process = subprocess.Popen(command, cwd=home, env=env, stdout=log,
                                           stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
            children[name] = process
            report["processes"][name] = {"pid": process.pid}

        def wait(until, message, required=None):
            while True:
                now = time.monotonic()
                require(now < deadline, f"timeout waiting for {message}")
                for name, child in children.items():
                    code = reap(child, report["processes"][name])
                    if code is not None:
                        if name == "host" and killed:
                            require(code == (-signal.SIGKILL if os.name == "posix" else 1),
                                    "host stopped before loss injection")
                        else:
                            require(code == 0, f"{name} exited {code}")
                if until():
                    return
                if required:
                    require(children[required].returncode is None, f"{required} omitted {message}")
                for relay in relays:
                    relay.flush(now)
                due = min((r.pending[0][0] for r in relays if r.pending), default=now + 0.01)
                for key, _ in selector.select(max(0, min(0.01, due - now))):
                    relay = key.data
                    for _ in range(32):
                        try:
                            data, address = relay.stream.recvfrom(65535)
                        except BlockingIOError:
                            break
                        relay.accept(data, address, time.monotonic())

        def result(name, filename="result.json"):
            path = directory / name / filename
            wait(path.is_file, f"{name}/{filename}", name)
            return read_json(path)

        try:
            for reserve in reservations:
                reserve.close()
            launch("host")
            wait((directory / "host/listening").is_file, "host listener", "host")
            probe = {}
            if action == "interrupt":
                launch(action)
                probe = result(action)
                wait(lambda: children[action].returncode is not None, "interrupted peer exit")
            players = [f"guest-{i}" for i in range(count)]
            for name in players:
                launch(name)
                if row["model"] == "session":
                    wait((directory / name / "active").is_file, "active guest", name)
            if action in {"overflow", "malformed"}:
                launch(action)
                probe = result(action)
            for name in players:
                (directory / name / "sample").touch()
            guests = [result(name) for name in players]
            (directory / "host/snapshot").touch()
            host = result("host")
            if action == "server_loss":
                require(not (directory / "guest-0/lost.json").exists(),
                        "guest lost contact before server termination")
                children["host"].kill()
                killed = True
                probe = result("guest-0", "lost.json")
            else:
                for name in children:
                    (directory / name / "finish").touch()
            wait(lambda: all(p.returncode is not None for p in children.values()), "process exits")
            if row["model"] == "session" and action != "server_loss":
                # The host decides who has the pack once the last guest is gone.
                host["departure"] = read_json(directory / "host/departure.json")
            verify(row, host, guests, probe, report["relays"])
        finally:
            for child in children.values():
                if child.returncode is None:
                    child.kill()
            for name, child in children.items():
                child.wait(timeout=2)  # short-wait: final reap after forced termination
                report["processes"][name]["exit"] = child.returncode
            report["wall_s"] = round(time.monotonic() - start, 3)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--peer", type=Path, required=True, help="GNS runtime_join_test")
    parser.add_argument("--out", type=Path, required=True, help="parent of private run directories")
    parser.add_argument("--suite", choices=("ci", "full"), required=True)
    args = parser.parse_args()
    try:
        rows = cases(read_json(TABLE), args.suite)
        binary = args.peer.resolve()
        args.out.mkdir(parents=True, exist_ok=True)
        out = Path(tempfile.mkdtemp(prefix=args.suite + "-", dir=args.out.resolve()))
        print(f"GNS evidence in {out}", flush=True)
        report = {"schema": "gns-results/1", "suite": args.suite, "os": platform.platform(),
                  "transport": "standalone GNS UDP loopback", "binary": str(binary),
                  "sha256": digest(binary), "table_sha256": digest(TABLE),
                  "rss_unit": "bytes" if sys.platform == "darwin" else "KiB",
                  "unqualified": ["Steam private SDK and live service", "WAN",
                                  "other operating systems and hardware"], "cases": []}
        if not hasattr(os, "wait4"):
            report["unqualified"].append("per-process CPU and RSS")
        for row in rows:
            directory = out / row["name"]
            directory.mkdir()
            entry = {"case": row, "passed": False}
            report["cases"].append(entry)
            try:
                exercise(row, binary, directory, entry)
                entry["passed"] = True
            except (ValueError, OSError, KeyError, TypeError, subprocess.SubprocessError) as error:
                entry["error"] = str(error)
            write_json(directory / "case.json", entry)
            print(row["name"], "PASS" if entry["passed"] else f"FAIL {entry['error']}", flush=True)
        write_json(out / "qualification.json", report)
        return 0 if all(entry["passed"] for entry in report["cases"]) else 1
    except (ValueError, OSError, KeyError, TypeError) as error:
        print(f"GNS matrix refused: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
