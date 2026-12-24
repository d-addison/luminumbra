"""Writer inventory for the common body host.

Every call that can move a legacy character is listed here with its admission
guard. A new or removed call, a dropped guard or a second body stepper in one
host fails until this inventory is reviewed.
"""

from collections import Counter
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "src"
COMMENTS = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"', re.S)
WRITERS = (
    "create_player_controller", "update_player", "set_player_crouched",
    "set_player_position", "player_has_space_to_stand", "update_avatars",
    "set_avatar_wish_velocity",
)
CALL = re.compile(r"(?:->|\.)\s*(" + "|".join(WRITERS) + r")\s*\(")

SESSION = "luminumbra_common/world/GameSession.cpp"
SERVER = "luminumbra_server/ServerWorldRunner.cpp"
HOSTING = "luminumbra_server/ServerWorldSession.cpp"
STEP = re.compile(r"\bStepBodies\s*\(\s*(?!BodyRegistry\s*&)")
# One authority step, one prediction replay, transactions on scratch copies, and
# the QA capture stage, which steps a private registry no session can see. The
# session's second call is ForecastBody, which steps a local registry for the view.
STEPPERS = {
    SESSION: 2,
    "luminumbra_common/net/BodyPrediction.cpp": 1,
    "luminumbra_common/body/BodyCustody.cpp": 1,
    "luminumbra_common/body/ProfileEpoch.cpp": 1,
    "luminumbra_server/modes/Replicate.cpp": 1,
    "luminumbra_client/core/scenarios/BodyViewStage.cpp": 1,
}
HOST_WRITERS = {
    (SESSION, "set_avatar_wish_velocity"): 1,
    (SESSION, "update_avatars"): 2,
    (SERVER, "set_avatar_wish_velocity"): 2,
    (SERVER, "update_avatars"): 1,
}


def code(text):
    """Drop comments and strings so only real calls are counted."""
    return COMMENTS.sub(" ", text)


def sources():
    return {
        path.relative_to(SRC).as_posix(): code(path.read_text(encoding="utf-8"))
        for path in sorted(SRC.rglob("*.cpp"))
        if not path.name.startswith("PhysicsSystem")
    }


def writers(files):
    return Counter((name, match.group(1)) for name, text in files.items()
                   for match in CALL.finditer(text))


def steppers(files):
    return {name: count for name, text in files.items()
            if (count := len(STEP.findall(text)))}


def body_of(text, signature):
    start = text.index(signature)
    depth = 0
    for index in range(text.index("{", start), len(text)):
        depth += {"{": 1, "}": -1}.get(text[index], 0)
        if depth == 0:
            return text[start:index + 1]
    raise AssertionError(f"unterminated {signature}")


def host_errors(files):
    """Return each host writer that is new, missing or has lost its guard."""
    errors = []
    found = dict(writers(files))
    if found != HOST_WRITERS:
        errors.append(f"host writer inventory: {sorted(found.items())}")
    if steppers(files) != STEPPERS:
        errors.append(f"body stepper inventory: {steppers(files)}")
    server, session = files[SERVER], files[SESSION]
    move = body_of(server, "void ServerWorldRunner::SetAvatarMove(")
    guard = re.search(r"if \(m_config\.body_plan\)\s*return;", move)
    if not guard or guard.start() > move.find("set_avatar_wish_velocity"):
        errors.append("SetAvatarMove writes a legacy avatar beside a body")
    hosting = body_of(files[HOSTING], "bool ServerWorldRunner::RefuseSessionConfig(")
    if not re.search(r"if \(!m_config\.body_plan && !UseSessionBodies\(m_config\)\) \{[^}]*"
                     r"return true;[^}]*\}\s*if \(!m_config\.body_plan \|\| "
                     r"!m_config\.body_plan->durable_world \|\| "
                     r"!m_config\.body_plan->biped\) \{[^}]*return true;", hosting):
        errors.append("a joinable session walks legacy avatars")
    npc = body_of(server, "bool ServerWorldRunner::SetNpcMove(")
    guard = npc.find("if (!m_config.body_plan)")
    if not 0 <= guard < npc.find("set_avatar_wish_velocity"):
        errors.append("SetNpcMove writes a legacy avatar beside a body")
    if not re.search(r"if \(!m_config\.body_plan && !m_avatars\.empty\(\) &&\s*"
                     r"!m_session->SimulationHostIntegrationEnabled\(\)\) \{\s*"
                     r"physics_system->update_avatars\(", server):
        errors.append("the server steps avatars twice")
    host = body_of(session, "void GameSession::StepHostPhysics(")
    if not re.search(r"if \(physics_creatures\.begin\(\) == physics_creatures\.end\(\)\) \{\s*"
                     r"m_physicsSystem->update_avatars\(", host):
        errors.append("the session steps avatars twice")
    if not re.search(r"admission && !admission->Allows\(entity\)", session):
        errors.append("creature writes lost their admission guard")
    return errors


class Writers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.files = sources()

    def mutated(self, name, old, new):
        self.assertIn(old, self.files[name])
        return host_errors({**self.files, name: self.files[name].replace(old, new, 1)})

    def test_shipped_hosts_match_the_inventory(self):
        self.assertEqual(host_errors(self.files), [])

    def test_a_retained_singleton_is_found(self):
        self.assertTrue(self.mutated(
            SESSION, "m_physicsSystem->update(fixed_dt);",
            "m_physicsSystem->update(fixed_dt); m_physicsSystem->update_player(a, b, c, d);"))

    def test_a_client_player_writer_is_found(self):
        client = "luminumbra_client/app/LocalBodySession.cpp"
        self.assertIn(client, self.files)
        self.assertTrue(host_errors({
            **self.files, client: self.files[client] + "void f() { physics->update_player(a); }"}))

    def test_a_missing_admission_guard_is_found(self):
        self.assertTrue(self.mutated(
            SERVER, "if (m_config.body_plan)\n        return;\n    auto* physics",
            "auto* physics"))
        self.assertTrue(self.mutated(
            HOSTING, "if (!m_config.body_plan && !UseSessionBodies(m_config))", "if (false)"))
        self.assertTrue(self.mutated(HOSTING, "!m_config.body_plan->durable_world ||", ""))
        self.assertTrue(self.mutated(SERVER, "if (!m_config.body_plan && !m_avatars.empty()",
                                     "if (!m_avatars.empty()"))

    def test_a_second_avatar_or_body_step_is_found(self):
        self.assertTrue(self.mutated(SERVER, "physics_system->update(static_cast<float>(fixed_dt));",
                                     "physics_system->update_avatars(static_cast<float>(fixed_dt));"))
        self.assertTrue(self.mutated(
            SESSION, "m_lastBodyStep = body::StepBodies(m_bodyRoster, tick, hooks);",
            "m_lastBodyStep = body::StepBodies(m_bodyRoster, tick, hooks);"
            "m_lastBodyStep = body::StepBodies(m_bodyRoster, tick, hooks);"))

    def test_comments_and_strings_are_not_calls(self):
        self.assertFalse(writers({"a.cpp": code(
            '// p->update_player(a);\nauto s = "p->update_avatars(b)"; /* p->update_player( */')}))


if __name__ == "__main__":
    unittest.main()
