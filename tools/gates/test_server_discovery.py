"""Run the real server, joiner and directory as separate processes on the loopback interface."""

import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest


ROOT = Path(__file__).resolve().parents[2]
LOOPBACK = "127.0.0.1"
CHALLENGE = (b"LUP1\t" + b"0123456789abcdef" * 2 + b"\t").ljust(560)


def free_port():
    # The server uses one number for TCP and UDP.
    while True:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as tcp:
            tcp.bind((LOOPBACK, 0))
            port = tcp.getsockname()[1]
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
                try:
                    udp.bind((LOOPBACK, port))
                    return port
                except OSError:
                    continue


def advertisement(beacon):
    """Split one beacon into its public fields. An unexpected field count is an error."""
    _, endpoint, name, world, players, capacity, bots, admission, *identity = (
        beacon.removesuffix("\n").split("\t"))
    assert len(identity) == 10, beacon
    return {"endpoint": endpoint, "name": name, "world": world, "players": int(players),
            "capacity": int(capacity), "bots": int(bots), "admission": admission,
            "identity": identity}


def ping(port, timeout=1.0):
    """Return the advertisement that the server's tick thread answers with, or None."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
        udp.settimeout(timeout)
        try:
            udp.sendto(CHALLENGE, (LOOPBACK, port))
            reply = udp.recv(2048)
        except OSError:
            return None
    marker, _, beacon = reply.decode("utf-8").split("\t", 2)
    return advertisement(beacon) if marker == "LUR1" else None


def in_flight(connection):
    """Drain what the host sent. False once the host has given up and closed."""
    connection.setblocking(False)
    try:
        while connection.recv(65536):
            pass
    except BlockingIOError:
        return True
    except ConnectionError:
        pass
    return False


class ServerDiscovery(unittest.TestCase):
    def run(self, result=None):
        # The logs live in a temporary directory, so a failed case prints them before cleanup.
        case = getattr(self, self._testMethodName)

        def logged():
            try:
                case()
            except Exception:
                self.print_logs()
                raise
        setattr(self, self._testMethodName, logged)
        try:
            return super().run(result)
        finally:
            delattr(self, self._testMethodName)

    def print_logs(self):
        for process in self.processes:
            lines = self.text(process).splitlines()
            print(f"--- {process.log.name}: {Path(process.args[0]).name}, exit {process.poll()}, "
                  f"last {min(len(lines), 200)} of {len(lines)} lines", *lines[-200:],
                  sep="\n", file=sys.stderr, flush=True)

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        for relative in ("data/common", "worlds/atlas/presets"):
            shutil.copytree(ROOT / relative, self.root / relative)
        self.lan_port = free_port()
        self.processes = []

    def start(self, command):
        path = self.root / f"process-{len(self.processes) + 1}.log"
        with path.open("wb") as log:
            process = subprocess.Popen(command, cwd=self.root, stdout=log, stderr=subprocess.STDOUT,
                                       env=dict(os.environ, LUMINUMBRA_JOB_WORKERS="1"))
        process.log = path
        self.processes.append(process)
        self.addCleanup(self.stop, process)
        return process

    def stop(self, process):
        if process.poll() is None:
            process.kill()
        process.wait(timeout=60)

    def text(self, process):
        return process.log.read_text(encoding="utf-8", errors="replace")

    def wait_for(self, reason, condition, timeout=60):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            value = condition()
            if value:
                return value
            time.sleep(0.05)
        self.fail(f"timed out waiting for {reason}")

    def server(self, *flags):
        return self.start([
            SERVER, "--root", str(self.root), "--no-audio", "--preset", "default", "--radius", "1",
            "--collision-radius", "1", *flags])

    def host(self, port, *flags):
        return self.server("--net-host", "--server-mode", "--seed", "424242", "--ticks", "100000",
                           "--clients", "1", "--port", str(port), *flags)

    def join(self, seed, ticks):
        return self.server("--net-join", "--lan-discover", "--discovery-port", str(self.lan_port),
                           "--seed", str(seed), "--ticks", str(ticks))

    def announce(self):
        return ("--lan-announce", "--discovery-interface", LOOPBACK,
                "--discovery-port", str(self.lan_port), "--server-name", "Harbour",
                "--world-name", "Quiet Cove")

    def wait_until_up(self, host, port):
        def ready():
            self.assertIsNone(host.poll(), self.text(host))
            return ping(port, 0.25)
        return self.wait_for("the server's probe reply", ready, 180)

    def wait_for_join(self, host):
        self.wait_for("the player", lambda: "client 1 joined" in self.text(host))

    def directory(self, *ports):
        """Start a directory that knows these servers. Return it, its port and their tokens."""
        tokens = {port: f"{port:064x}" for port in ports}
        keys = self.root / "directory.keys"
        keys.write_text("".join(f"{LOOPBACK}:{port} {token}\n" for port, token in tokens.items()),
                        encoding="ascii", newline="\n")
        port = free_port()
        process = self.start([DIRECTORY, str(keys), "--listen", f"{LOOPBACK}:{port}"])
        self.wait_for("the directory", lambda: "listening" in self.text(process))
        return process, port, tokens

    def registration(self, directory_port, token):
        path = self.root / "server.token"
        path.write_text(token + "\n", encoding="ascii")
        path.chmod(0o600)
        return ("--directory", f"{LOOPBACK}:{directory_port}", "--directory-token-file", str(path))

    def ask(self, port, line):
        with socket.create_connection((LOOPBACK, port), timeout=5) as client:
            client.sendall(line.encode("utf-8"))
            reply = b""
            while chunk := client.recv(4096):
                reply += chunk
        return reply.decode("utf-8")

    def listing(self, port, identity):
        """Return endpoint -> (probe, compatibility, room)."""
        reply = self.ask(port, "\t".join(["LIST", "32", "-", "all", *identity]) + "\n")
        header, *rows = reply.splitlines()
        self.assertEqual(header, "OK\t-")
        return {row.split("\t")[4]: tuple(row.split("\t")[:3]) for row in rows}

    def test_join_finds_an_announced_server_and_reports_refused_ones(self):
        port = free_port()
        host = self.host(port, *self.announce())
        seen = self.wait_until_up(host, port)
        self.assertEqual((seen["name"], seen["world"]), ("Harbour", "Quiet Cove"))
        self.assertEqual((seen["players"], seen["capacity"], seen["bots"], seen["admission"]),
                         (0, 1, 0, "N"))
        other = self.join(seed=7, ticks=1)
        self.assertNotEqual(other.wait(timeout=60), 0)
        self.assertIn(f"{LOOPBACK}:{port}=incompatible", self.text(other))

        # This player stays and takes the only slot.
        first = self.join(seed=424242, ticks=1000000)
        self.wait_for_join(host)
        self.assertIn(f"found {LOOPBACK}:{port}", self.text(first))
        second = self.join(seed=424242, ticks=1)
        self.assertNotEqual(second.wait(timeout=60), 0)
        self.assertIn(f"{LOOPBACK}:{port}=full", self.text(second))
        self.stop(first)
        self.wait_for("the free slot", lambda: (ping(port) or {}).get("players") == 0)

        self.stop(host)
        last = self.join(seed=424242, ticks=1)
        self.assertNotEqual(last.wait(timeout=60), 0)
        self.assertIn("seen: none", self.text(last))

    # Under ASan the session's world hash, taken every 10th tick, costs 2 to 4 seconds, in
    # the host and again in the joining player, which therefore gains on the host only slowly.
    # Measured 2026-12-25 on 4 CPUs of a loaded machine: still 182 ticks behind 330 s after
    # the join began, with 30 allowed. The builds without ASan run this case.
    @unittest.skipIf(os.environ.get("LUMINUMBRA_TEST_ASAN"),
                     "an ASan player needs over 10 minutes to catch up with an ASan host")
    def test_session_host_keeps_a_lost_players_place(self):
        port = free_port()
        host = self.server("--net-host", "--session", "--seed", "424242", "--ticks", "100000",
                           "--avatars", "1", "--clients", "1", "--port", str(port),
                           *self.announce())
        empty = self.wait_until_up(host, port)
        self.assertEqual((empty["players"], empty["capacity"], empty["bots"], empty["admission"]),
                         (1, 2, 1, "N"))
        # A player of the other host mode does not pick it.
        other = self.join(seed=424242, ticks=1)
        self.assertNotEqual(other.wait(timeout=180), 0)
        self.assertIn(f"{LOOPBACK}:{port}=incompatible", self.text(other))

        player = self.server("--net-join", "--session", "--lan-discover", "--discovery-port",
                             str(self.lan_port), "--seed", "424242", "--ticks", "1000000")

        def population(players, admission):
            self.assertIsNone(host.poll(), self.text(host))
            shown = ping(port, 0.25)
            return shown and (shown["players"], shown["admission"]) == (players, admission)

        self.wait_for("the player", lambda: population(2, "R"), 180)
        self.stop(player)
        self.wait_for("the kept place", lambda: population(1, "R"))

    def test_nothing_is_sent_or_opened_without_a_flag(self):
        port = free_port()
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as lan:
            lan.bind(("", self.lan_port))
            host = self.host(port, "--discovery-port", str(self.lan_port))
            self.wait_for("the listener", lambda: "listening on TCP" in self.text(host), 180)
            self.server("--net-join", "--host", LOOPBACK, "--port", str(port), "--seed", "424242",
                        "--ticks", "1000000")
            self.wait_for_join(host)
            lan.settimeout(5)
            with self.assertRaises(TimeoutError):
                lan.recv(2048)
        self.assertIsNone(host.poll(), self.text(host))
        self.assertIsNone(ping(port))

    def silent_server(self):
        """Hold a UDP port that never answers, so that no other server can take it."""
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(udp.close)
        udp.bind((LOOPBACK, 0))
        return udp, udp.getsockname()[1]

    def wait_for_state(self, reason, state, expected, timeout=60):
        """Wait for a listing. A failure names every state it had and the slowest answer."""
        started, seen, slowest = time.monotonic(), [], 0.0
        while (asked := time.monotonic()) < started + timeout:
            current = state()
            answered = time.monotonic()
            slowest = max(slowest, answered - asked)
            if not seen or seen[-1][1] != current:
                seen.append((round(answered - started, 2), current))
            if expected(current):
                return
            time.sleep(0.05)
        self.fail(f"timed out waiting for {reason}; seconds and state: {seen}; "
                  f"slowest answer {slowest:.2f} s")

    def test_directory_reports_every_state_and_expires_a_dead_server(self):
        quiet_socket, silent = self.silent_server()
        port = free_port()
        directory, directory_port, tokens = self.directory(port, silent)
        host = self.host(port, *self.announce(), *self.registration(directory_port, tokens[port]))
        identity = self.wait_until_up(host, port)["identity"]
        endpoint, quiet = f"{LOOPBACK}:{port}", f"{LOOPBACK}:{silent}"

        def state(server):
            return self.listing(directory_port, identity).get(server)

        self.wait_for_state("a reachable listing", lambda: state(endpoint),
                            lambda seen: seen == ("reachable", "compatible", "open"))
        other_world = [*identity[:5], "7", *identity[6:]]
        self.assertEqual(self.listing(directory_port, other_world)[endpoint],
                         ("reachable", "incompatible", "open"))

        # A provisioned server that registers but never answers is listed as unreachable.
        beacon = "\t".join(["LUM3", quiet, "Silent", "Cove", "2", "2", "0", "N",
                            *identity]) + "\n"
        self.assertEqual(self.ask(directory_port, f"REGISTER\t{'0' * 64}\t{beacon}"),
                         "UNAUTHORIZED\n")
        self.assertEqual(self.ask(directory_port, f"REGISTER\t{tokens[silent]}\t{beacon}"), "OK\n")
        # The directory pings it and gives up on the answer after 3 s.
        quiet_socket.settimeout(20)
        self.assertTrue(quiet_socket.recv(2048).startswith(b"LUP1\t"))
        self.wait_for_state("the silent server", lambda: state(quiet),
                            lambda seen: seen == ("unreachable", "compatible", "full"), 20)

        self.join(seed=424242, ticks=1000000)
        self.wait_for_state("the full listing", lambda: state(endpoint),
                            lambda seen: seen == ("reachable", "compatible", "full"))
        for process in (host, directory):
            self.assertNotIn(tokens[port], self.text(process))

        self.stop(host)
        self.wait_for_state("the dead server", lambda: state(endpoint),
                            lambda seen: seen and seen[0] == "unreachable", 25)
        self.wait_for_state("its expiry", lambda: state(endpoint), lambda seen: seen is None, 40)

    def assert_ticks_advance_during_requests(self, host, port, held):
        """Order events instead of timing them, so a slow machine cannot fail this.

        The tick thread answers probes, one tick or more for each. Replies that
        arrive while a directory request is still open prove that ticks ran while
        it hung; a call that blocks the tick answers only after the request closed.
        A machine too slow to fit the probes into one request gets another one.
        """
        replies_needed, requests_needed = 3, 2
        seen, tried, proven = 0, 0, 0
        while proven < requests_needed:
            self.assertLess(tried, 8, "no tick ran while a directory request was open\n"
                            + self.text(host))
            self.wait_for("the host to try its directory again", lambda: len(held) > seen)
            connection, seen = held[seen], seen + 1
            if not in_flight(connection):
                continue
            tried += 1
            replies = 0
            while replies < replies_needed:
                self.wait_for("the tick thread to answer a probe", lambda: ping(port))
                if not in_flight(connection):
                    break
                replies += 1
            proven += replies == replies_needed

    def test_a_hung_or_lost_directory_never_stalls_the_host(self):
        port = free_port()
        held = []
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as hung:
            hung.bind((LOOPBACK, 0))
            hung.listen(8)

            def hold():
                try:
                    while True:
                        held.append(hung.accept()[0])
                except OSError:
                    pass

            threading.Thread(target=hold, daemon=True).start()
            host = self.host(port, *self.announce(),
                             *self.registration(hung.getsockname()[1], "a" * 64))
            self.wait_until_up(host, port)
            self.assert_ticks_advance_during_requests(host, port, held)
            if os.name == "posix":
                # Closing alone would leave the accepting thread blocked.
                hung.shutdown(socket.SHUT_RDWR)
        for connection in held:
            connection.close()
        # Local discovery and joining work with no directory at all.
        self.join(seed=424242, ticks=1)
        self.wait_for_join(host)
        self.assertIsNone(host.poll(), self.text(host))

    def test_no_packet_or_log_line_carries_a_credential(self):
        """Every byte sent for discovery with a joined player is accounted for by a public field."""
        port, token = free_port(), "b" * 64
        with (socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as lan,
              socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener):
            lan.bind((LOOPBACK, self.lan_port))
            lan.settimeout(10)
            listener.bind((LOOPBACK, 0))
            listener.listen(8)
            listener.settimeout(20)
            host = self.host(port, *self.announce(),
                             *self.registration(listener.getsockname()[1], token))
            self.wait_until_up(host, port)
            player = self.server("--net-join", "--host", LOOPBACK, "--port", str(port), "--seed",
                                 "424242", "--ticks", "1000000")
            self.wait_for_join(host)

            def occupied():
                reply = ping(port)
                return reply if reply and reply["players"] == 1 else None

            shown = self.wait_for("the player count", occupied)
            expected = "\t".join(["LUM3", f"{LOOPBACK}:{port}", "Harbour", "Quiet Cove", "1", "1",
                                  "0", "N", *shown["identity"]]) + "\n"

            def is_current(packet):
                # Packets from before the join differ only in the player count.
                before = expected.replace("Quiet Cove\t1\t", "Quiet Cove\t0\t")
                self.assertIn(packet, (expected, before))
                return packet == expected

            self.wait_for("a beacon with the player",
                          lambda: is_current(lan.recv(2048).decode("utf-8")), 30)

            def publication():
                request = b""
                try:
                    client, _ = listener.accept()
                    with client:
                        client.settimeout(5)
                        while not request.endswith(b"\n"):
                            chunk = client.recv(4096)
                            if not chunk:
                                return False
                            request += chunk
                        client.sendall(b"OK\n")
                except OSError:
                    # The host gave up on an attempt that waited in the queue.
                    return False
                action, sent, beacon = request.decode("utf-8").split("\t", 2)
                self.assertIn(action, ("REGISTER", "HEARTBEAT"))
                self.assertEqual(sent, token)
                return is_current(beacon)

            self.wait_for("a registration with the player", publication, 60)
        for process in (host, player):
            self.assertNotIn(token, self.text(process))
            for line in self.text(process).splitlines():
                if "discovery" in line:
                    # 32 random bytes in hex, whichever credential they come from.
                    self.assertNotRegex(line, r"[0-9A-Fa-f]{64}")

    def test_a_host_listens_only_on_the_requested_address(self):
        """127.0.0.2 is this computer too, but only a listener on every interface accepts it."""
        def accepts(port, address):
            try:
                with socket.create_connection((address, port), timeout=5):
                    return True
            except OSError:
                return False

        for mode, listening in ((("--server-mode",), "listening on TCP"), ((), "ONE TCP port")):
            for flags, everywhere in (((), False), (("--host", LOOPBACK), False),
                                      (("--host", "0.0.0.0"), True)):
                with self.subTest(mode=mode, flags=flags):
                    port = free_port()
                    host = self.server("--net-host", *mode, "--seed", "424242", "--ticks", "100000",
                                       "--clients", "1", "--port", str(port), *flags)
                    self.wait_for("the listener", lambda: listening in self.text(host), 180)
                    self.assertEqual(accepts(port, "127.0.0.2"), everywhere)
                    self.assertTrue(accepts(port, LOOPBACK))
                    self.stop(host)

    def test_unsafe_settings_are_refused(self):
        token = self.root / "token"
        token.write_text("a" * 64, encoding="ascii")
        token.chmod(0o600)
        file = ("--directory-token-file", str(token), "--discovery-interface", LOOPBACK)
        for flags, reason in (
                (("--lan-announce",), "only on this computer"),
                (("--directory", "192.168.77.1:27840", "--directory-plaintext", *file),
                 "only on this computer"),
                (("--directory", "192.168.77.1:27840", *file), "unencrypted"),
                (("--directory", "8.8.8.8:27840", "--directory-plaintext", *file),
                 "on the local network"),
                (("--directory", f"{LOOPBACK}:27840"), "used together"),
                (("--world-name", "w" * 41), "1 to 40 bytes"),
                (("--world-name", "a\tb"), "1 to 40 bytes")):
            with self.subTest(reason):
                process = self.host(free_port(), *flags)
                self.assertNotEqual(process.wait(timeout=180), 0)
                self.assertIn(reason, self.text(process))
        keys = self.root / "public.keys"
        keys.write_text(f"8.8.8.8:4000 {'a' * 64}\n", encoding="ascii")
        self.assertEqual(self.start([DIRECTORY, str(keys)]).wait(timeout=60), 2)


if __name__ == "__main__":
    SERVER, DIRECTORY = (str(Path(argument).resolve()) for argument in sys.argv[1:3])
    del sys.argv[1:3]
    unittest.main()
