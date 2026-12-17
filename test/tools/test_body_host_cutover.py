"""Inventory the controller writers, including every live server transport."""
import re
import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
COMMON = ROOT / "src/luminumbra_common"
CLIENT = ROOT / "src/luminumbra_client"
SERVER = ROOT / "src/luminumbra_server"


def source(path):
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", path.read_text(encoding="utf-8"), flags=re.S)


def check_writers(session, physics, roster):
    def require(ok, name):
        if not ok:
            raise AssertionError(name)

    for api in ("create_player_controller", "update_player", "set_player_crouched",
                "player_has_space_to_stand", "set_player_position"):
        require(api + "(" not in roster + session, "retained singleton")
    require("if (!m_bodyRoster.Add(" in session and "if (!AddBodyParticipant(" in session,
            "missing admission guard")
    require(session.count("update_avatars(") == 2 and
            "if (physics_creatures.begin() == physics_creatures.end())" in session and
            "std::erase_if(entities, [roster]" in session, "second avatar step")
    require("&& !m_avatars[index].frozen)" in physics and
            "!character || m_avatars[i].frozen ||" in physics and
            "m_physicsSystem->set_avatar_frozen(slot, true, feet)" in session,
            "frozen slot writer")
    require(session.count("StepBodyRoster(current_tick, creature_admission)") == 2 and
            session.index("BlendCreatureSurvivalWishes(") <
            session.index("StepBodyRoster(current_tick,") < session.index("RunMatingResolveOnTick("),
            "fixed dispatch")
    require(roster.count("StepBodies(") == 1 and "StepBipeds(" in session,
            "body publication count")
    for name in ("motion.balanced", "stamina", "ground.actions", "buoyancy", "traversal",
                 "hands", "ads", "melee", "injury"):
        require(name in roster, "module " + name)


def check_callers(session, attachment, main):
    due = session.split("bool SaveSessionWhenDue(")[1].split("SaveSessionOnExit(")[0]
    failures = []
    if ("update_spawn();" not in due or due.index("update_spawn();") > due.index("SaveWorldState()")
            or len(re.findall(r"SaveSessionWhenDue\([^;]*update_spawn\)", main)) != main.count("SaveSessionWhenDue(")
            or not main.count("SaveSessionWhenDue(")):
        failures.append("autosave anchor")
    if ("reg.any_of<Components::CreaturePhysicsComponent, luminumbra::ai::BodyWishSource>" not in
            " ".join(attachment.split()) or "create_avatar_character(" in main
            or attachment.count("create_avatar_character(") != 1):
        failures.append("duplicate attachment")
    if failures:
        raise AssertionError(", ".join(failures))


def production(main, server, modes):
    if re.search(r"\b(?:FrameDriver|SetFrameDriver|AdvanceFrame|UpdateWalking|update_player)\b"
                 r"|physics->update\s*\(", main):
        raise AssertionError("render-frame step")
    if ("set_avatar_wish_velocity(" in server + modes or "LatestUsercmd(" in server + modes
            or "create_avatar_character(" in modes):
        raise AssertionError("direct wish bypass")
    for token in ("SelectBipeds(", "AdmitBiped(", "SetBodyInput(", "->Dispatch(", "->Present"):
        if token not in main:
            raise AssertionError("local " + token)
    for token in ("SelectBipeds(", "AdmitBiped(", "CommitBodies(", "BroadcastBodies("):
        if token not in server:
            raise AssertionError("server " + token)


def check_edges(edges):
    if any("PlayerController" in path for edge in edges for path in edge):
        raise AssertionError("retired include edge")


class BodyHostCutover(unittest.TestCase):
    def test_identity_edges(self):
        edges = json.loads((ROOT / "tools/ci/engine_game_include_baseline.json").read_text())["edges"]
        with self.assertRaisesRegex(AssertionError, "retired include edge"):
            check_edges([["client", "app/InputCallbacks.cpp", "player/PlayerController.h"]])
        check_edges(edges)

    def test_production(self):
        main = source(CLIENT / "main_client.cpp") + source(CLIENT / "player/LocalBodyHost.cpp")
        server = source(SERVER / "ServerWorldRunner.cpp")
        modes = "".join(source(SERVER / "modes" / f"{name}.cpp") for name in
                        ("Replicate", "NetRuntime", "NetSoak", "NetTcp", "Gns", "Steam"))
        with self.assertRaisesRegex(AssertionError, "render-frame step"):
            production(main + "physics->update(deltaTime);", server, modes)
        with self.assertRaisesRegex(AssertionError, "direct wish bypass"):
            production(main, server, modes + "phys.set_avatar_wish_velocity(slot, wish);")
        production(main, server, modes)
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix in {".h", ".cpp", ".inl", ".cmake"}:
                self.assertNotIn("PlayerController", path.name + source(path), str(path))

    def test_tcp_listener_only_advertises_a_ready_host(self):
        tcp = source(SERVER / "modes/NetTcp.cpp")
        self.assertLess(tcp.index("runner.Boot()"), tcp.index("listener.Listen("),
                        "body admission can expire while the host boots")
        join = tcp.split("int RunNetJoin(", 1)[1]
        self.assertLess(join.index("connect_deadline"), join.index("transport.Connect("))
        self.assertLess(join.index("transport.Connect("), join.index("AwaitReplicationAdmission("))

    def test_caller_guards(self):
        session = source(CLIENT / "app/SessionExit.h")
        attachment = source(CLIENT / "app/CreatureBodyAttachment.h")
        main = source(CLIENT / "main_client.cpp")
        check_callers(session, attachment, main)
        with self.assertRaisesRegex(AssertionError, "autosave anchor"):
            check_callers(session.replace("update_spawn();", ""), attachment, main)
        with self.assertRaisesRegex(AssertionError, "duplicate attachment"):
            check_callers(session, attachment.replace("reg.any_of<", "reg.all_of<"), main)

    def test_writers(self):
        session = source(COMMON / "world/GameSession.cpp")
        physics = source(COMMON / "systems/PhysicsSystem.cpp")
        roster = source(COMMON / "game/BipedRoster.cpp")
        check_writers(session, physics, roster)
        for field, broken in (
            ("retained singleton", session + "physics.create_player_controller(feet);"),
            ("missing admission guard", session.replace("if (!AddBodyParticipant(", "if (AddBodyParticipant(")),
            ("second avatar step", session + "physics.update_avatars(dt);"),
        ):
            with self.subTest(field=field), self.assertRaisesRegex(AssertionError, field):
                check_writers(broken, physics, roster)

    def test_no_singleton_writers(self):
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix not in {".h", ".cpp", ".inl"}:
                continue
            self.assertNotRegex(source(path), r"(?:->|\.)\s*(?:create_player_controller|update_player|"
                                r"set_player_crouched|player_has_space_to_stand|set_player_position)\s*\(", str(path))

    def test_clearance_cannot_replace_a_live_lease(self):
        session = source(COMMON / "world/GameSession.cpp")
        probe = session.split("GameSession::GatherBipedAt(")[1].split("GameSession::AdmitBiped(")[0]
        self.assertNotIn("prepare_collision_view(", probe)
        self.assertIn("sample_clearance(", probe)

    def test_replay_modes(self):
        producer = source(ROOT / "test/physics/physics-replay.ps1")
        gate = source(ROOT / "tools/gates/validate-engine-frontier.ps1")
        for field in ("Dispatch", "LastBodyStep", "TickSimulation"):
            self.assertIn(field, producer)
            self.assertIn(field, gate)
        for retired in ("ApplyReplayInput", "CaptureReplaySnapshot", "ResetReplayFrameCounter"):
            self.assertNotIn(retired, producer + gate)
        fields = {"intent": COMMON / "body/BodyIntent.h", "session": COMMON / "world/GameSession.cpp",
                  "header": COMMON / "world/GameSession.h", "step": COMMON / "body/BodyStep.cpp",
                  "motion": COMMON / "body/BipedMotion.cpp", "physicsSource": COMMON / "systems/PhysicsSystem.cpp"}
        fields.update(playerHeader=CLIENT / "player/LocalBodyHost.h",
                      playerSource=CLIENT / "player/LocalBodyHost.cpp")
        checks = re.findall(r'Assert-Contains "([^"]+)" \$(\w+) "([^"]+)"', producer)
        self.assertEqual(len(checks), 9)
        for name, variable, pattern in checks:
            with self.subTest(check=name):
                self.assertIn(f'"{name}"', gate)
                self.assertTrue(re.search(pattern, fields[variable].read_text(), flags=re.I), name)


if __name__ == "__main__":
    unittest.main()
