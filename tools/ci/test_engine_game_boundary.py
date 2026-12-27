"""Enforce game-free SDK targets and ratchet mixed engine-to-game includes.

Ownership follows docs/engine-game-boundary.md: species/ecology rules, farming,
photography, abilities, game composition and presentation belong to the game.
The existing EngineGameSplitLint treats src/ as engine-side; its noun allowlist
is not an include policy. Mixed targets remain engine-side until extraction.
Generic fields, behavior planners, biome/material registration and UI services
remain engine facilities. The patterns below name policy-bearing code, including
mixed headers that still expose game rules. New files in these domains inherit
ownership; other src/ and include/ files default to engine ownership.

The installed host tests exercise actual linkage and startup. The mixed-target
check below is a lexical include contract.
It unions preprocessor branches and CMake platform branches, follows engine
headers, and stops at the first game header. Baseline entries are unique directed
(source, header) edges per compile target; the headers bucket also covers public
and otherwise unreferenced engine headers. Removals are allowed; prune retired
entries when extracting code. No baseline is generated during a test run.
"""

from collections import Counter
import fnmatch
import posixpath
from pathlib import Path, PurePosixPath
import re
import runpy
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
IO = runpy.run_path(str(ROOT / "tools/ci/ratchet.py"))
CMAKE = runpy.run_path(str(ROOT / "tools/ci/test_containment_link_closure.py"))
BASELINE = "tools/ci/engine_game_include_baseline.json"
SOURCE_SUFFIXES = frozenset({".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp"})
HEADER_SUFFIXES = SOURCE_SUFFIXES - {".c", ".cc", ".cpp", ".cxx"}
# Each domain is a game responsibility in the ownership table. Reusable AI
# primitives (InstinctPlanner, perception, spatial grids) are intentionally absent.
GAME_PATTERNS = (
    "src/luminumbra_common/game/*",
    "src/luminumbra_client/game/*",
    "src/luminumbra_client/ui/components/game/*",
    *("src/luminumbra_common/ai/" + name + "*" for name in (
        "Creature", "Ecology", "Evolution", "CircadianSystem", "DecompositionSystem",
        "ForagingSystem", "HerdAlarmSystem", "LifespanSystem", "MateSpatialIndex",
        "MigrationSystem", "PredatorPackSystem", "ScavengingSystem", "ScentDepositSystem",
        "ScentSteeringSystem", "TerritorySystem", "ThirstSystem", "WildlifeFoliageSystem")),
    *("src/luminumbra_common/components/" + name + "*" for name in (
        "Alarm", "Circadian", "Creature", "CropLifecycle", "Decay", "Disease", "Foraging",
        "Grazeable", "Irrigation", "Migratory", "Mortal", "PackHunter", "Plant",
        "Pollination", "Scavenger", "Soil", "Territory", "Thirst")),
    *("src/luminumbra_common/systems/" + name + "*" for name in (
        "CreatureProcgen", "CropLifecycle", "Farming", "Irrigation", "PhotoScoring",
        "PlantCoarse", "PlantDisease", "PlantGrowth", "PlantProcgen", "Pollination", "SoilNutrient",
        "WildTrees")),
    "src/luminumbra_common/foliage/PlantLifeStage.h",
    "src/luminumbra_common/persistence/PlantPersistence.h",
    "src/luminumbra_common/persistence/SessionAuthority.cpp",
    "src/luminumbra_common/replay/SessionReplay.*",
    "src/luminumbra_common/world/CreatureRegions.*",
    "src/luminumbra_common/world/DrinkingPlaces.*",
    "src/luminumbra_common/world/GameSession.*",
    "src/luminumbra_common/world/BodyHealth.*",
    "src/luminumbra_common/world/HunterAttacks.*",
    "src/luminumbra_common/world/BodyNeeds.*",
    "src/luminumbra_common/world/BodyPacks.*",
    "src/luminumbra_common/world/GameSessionCombat.*",
    "src/luminumbra_common/world/GameSessionPhysics.*",
    "src/luminumbra_common/world/GameSessionPlay.*",
    "src/luminumbra_common/world/GameSessionReturn.*",
    "src/luminumbra_common/world/GrownTrunks.*",
    "src/luminumbra_common/world/Hearths.*",
    "src/luminumbra_common/world/HearthSites.*",
    "src/luminumbra_common/world/LivingDanger.*",
    "src/luminumbra_common/world/LooseProps.cpp",
    "src/luminumbra_common/world/PlayerAvatar.*",
    "src/luminumbra_common/world/RegionPopulator.*",
    "src/luminumbra_common/world/SessionSpecies.*",
    "src/luminumbra_common/world/TraceWalkers.*",
    "src/luminumbra_common/world/WildlifeGround.*",
    "src/luminumbra_common/world/WorldContainers.*",
    "src/luminumbra_client/WorldDressing.*",
    "src/luminumbra_client/app/LocalBodySession.*",
    *("src/luminumbra_client/app/" + name + "*" for name in (
        "BodyShot", "BushFoliage", "CaveFlourishes", "Container", "CreatureBodyAttachment",
        "FarmSpeciesCache", "GameAssets", "Hearth", "HudGameState", "MenuScreens", "Needs", "PlantUse",
        "PlantVisuals", "ProcgenPalettes", "StandInShapes", "WildfireLook")),
    # They show and play the farming, creatures and combat of this game; not for the engine.
    "src/luminumbra_client/app/DebugOverlays.cpp",
    "src/luminumbra_client/app/FrameAudio.cpp",
    "src/luminumbra_client/app/HandsPresentation.cpp",
    "src/luminumbra_client/app/PlayerVerbs.cpp",
    "src/luminumbra_client/app/PropUse.cpp",
    "src/luminumbra_client/audio/EnvironmentalAudio*",
)
INCLUDE_ROOTS = ("src", "src/luminumbra_client", "src/luminumbra_common", "include")
DIRECTIVE = re.compile(r'^[^\S\n]*(?:#|%:)[^\S\n]*include\b([^\n]*)', re.MULTILINE)
LITERAL = re.compile(r'\s*(?:"([^"\n]+)"|<([^>\n]+)>)\s*')


def game_owned(path):
    return any(fnmatch.fnmatchcase(path, pattern) for pattern in GAME_PATTERNS)


def include_names(path, source):
    # Preprocessing joins physical lines before removing comments. Masking also
    # prevents a directive-looking line inside a raw string becoming an edge.
    source = re.sub(r'\\\r?\n', '', source)
    comments = IO["mask"](source, literals=False)
    tokens = IO["mask"](source)
    for directive in DIRECTIVE.finditer(comments):
        if not re.search(r'#|%:', tokens[directive.start():directive.start(1)]):
            continue
        operand = directive[1].strip()
        literal = LITERAL.fullmatch(operand)
        if literal:
            yield literal[1] or literal[2], literal[1] is not None
        else:
            raise ValueError(f"unsupported include in {path}: {operand}")


def resolve_include(source, name, quoted, paths, folded=None):
    # Normalize lexically against the repository inventory; never probe arbitrary
    # include paths on disk. '..' in ordinary relative includes is supported.
    name = name.replace('\\', '/')
    if name.startswith('/') or ':' in name:
        raise ValueError(f"absolute include in {source}: {name}")
    if folded is None:
        folded = {path.casefold(): path for path in paths}
    roots = ((posixpath.dirname(source),) if quoted else ()) + INCLUDE_ROOTS
    for directory in roots:
        candidate = posixpath.normpath(posixpath.join(directory, name))
        if candidate == '..' or candidate.startswith('../'):
            if quoted and directory == posixpath.dirname(source):
                raise ValueError(f"escaping include in {source}: {name}")
            continue
        if candidate in paths:
            return candidate
        if candidate.casefold() in folded:
            raise ValueError(f"noncanonical include case in {source}: {name}")
    # System/vendor and generated headers are outside this source contract. A
    # misspelled or deleted game include must not silently erase a boundary edge.
    for directory in roots:
        candidate = posixpath.normpath(posixpath.join(directory, name))
        if game_owned(candidate):
            raise ValueError(f"missing game include in {source}: {name}")
    return None


def collect_edges(sources, targets):
    graph = {}
    folded = {path.casefold(): path for path in sources}
    for path, source in sorted(sources.items()):
        graph[path] = {resolved for name, quoted in include_names(path, source)
                       if (resolved := resolve_include(path, name, quoted, sources, folded)) is not None}
    # Work is bounded by the Git inventory (10 MiB), each input (10 MiB), and
    # each target visiting every reachable file/edge at most once. No runtime work.
    # Header-only and unreferenced engine services receive the same protection.
    groups = dict(targets)
    groups["headers"] = {path for path in sources if PurePosixPath(path).suffix in HEADER_SUFFIXES
                         and not game_owned(path)}
    result = set()
    for target, roots in sorted(groups.items()):
        pending, visited = list(sorted(roots)), set()
        while pending:
            source = pending.pop()
            if source in visited:
                continue
            visited.add(source)
            if source not in graph:
                raise ValueError(f"missing target source: {target}: {source}")
            # Game code may use its own headers; only engine sources can break the direction.
            if game_owned(source):
                continue
            for header in sorted(graph[source]):
                if game_owned(header):
                    result.add((target, source, header))
                else:
                    pending.append(header)
    return result


def read_baseline(tree):
    data = tree.json(BASELINE)
    if (not isinstance(data, dict) or set(data) != {"schema", "edges"}
            or type(data["schema"]) is not int or data["schema"] != 1
            or not isinstance(data["edges"], list)):
        raise ValueError("invalid include baseline")
    result = set()
    for row in data["edges"]:
        if (not isinstance(row, list) or len(row) != 3
                or any(not isinstance(value, str) or not value for value in row)):
            raise ValueError("invalid baseline edge")
        target, source, header = row
        IO["relative_path"](source)
        IO["relative_path"](header)
        if not game_owned(header) or (target, source, header) in result:
            raise ValueError("duplicate or non-game baseline edge")
        result.add((target, source, header))
    return result


def additions(current, baseline):
    return sorted(current - baseline)


def repository_edges(tree):
    sources = {path: tree.read(path) for path in sorted(tree.paths)
               if path.startswith(("src/", "include/")) and PurePosixPath(path).suffix in SOURCE_SUFFIXES}
    targets = {}
    # Reuse the existing tested CMake parser: it unions conditional branches,
    # expands manifests and tracks compile ownership without native configuration.
    for manifest in ("src/CMakeLists.txt", "src/luminumbra_common/CMakeLists.txt"):
        for target, details in CMAKE["targets_in"](tree.root, tree.root / manifest,
                                                strict_sources=True).items():
            owned = {path.as_posix() for path in details["sources"] if path.as_posix() in sources}
            if owned:
                if target in {"headers", "unregistered"}:
                    raise ValueError(f"reserved inventory target: {target}")
                if target in targets:
                    raise ValueError(f"duplicate compile target: {target}")
                targets[target] = owned
    if not targets or not sources:
        raise ValueError("empty engine source/target inventory")
    # An unregistered translation unit must not provide an escape hatch.
    compiled = set().union(*targets.values())
    targets["unregistered"] = {path for path in sources if path not in compiled
                               and PurePosixPath(path).suffix not in HEADER_SUFFIXES}
    return collect_edges(sources, targets), targets


# The full engine library, its hosts and the engine parts. Unlike the mixed targets above
# they have no baseline: one include, source, link or content path is a failure.
ENGINE_HOSTS = {
    "luminumbra_engine_headless": {"luminumbra_engine"},
    "luminumbra_engine_host": {"luminumbra_engine"},
    "luminumbra_engine_graphical": {"luminumbra_engine", "luminumbra_client_engine",
                                    "luminumbra_audio"},
}
# Engine parts of a composed executable. They link the engine and never the game library.
ENGINE_PARTS = {
    "luminumbra_server_engine": {"luminumbra_engine", "luminumbra_profiler"},
    "luminumbra_audio": {
        "luminumbra_engine", "luminumbra_reverb", "luminumbra_steam_audio", "miniaudio",
        "nlohmann_json", "glm", "spdlog", "${CMAKE_DL_LIBS}"},
    "luminumbra_client_engine": {
        "luminumbra_engine", "luminumbra_profiler", "luminumbra_matlib", "luminumbra_rhi_startup",
        "luminumbra_audio", "luminumbra_reverb", "luminumbra_steam_audio", "luminumbra_gameinput",
        "kit_texture", "lod_deviation", "meshoptimizer", "rmlui",
        "glfw", "miniaudio", "soil2", "glad", "Jolt::Jolt", "spdlog", "glm", "nlohmann_json", "imgui",
        "stb_headers", "winmm"},
}
ENGINE_TARGETS = ("luminumbra_engine", *ENGINE_HOSTS, *ENGINE_PARTS)
ENGINE_HOST = "src/luminumbra_engine_host/"
ENGINE_ONLY_STUBS = frozenset({"src/luminumbra_common/world/EngineOnlySession.cpp",
                               "src/luminumbra_common/persistence/EngineOnlyAuthority.cpp"})
GAME_CONTENT = re.compile(r"\b(?:species|creatures|plants|crops|codex|aether|worlds/atlas|parts-library|luminumbra-game)\b",
                          re.IGNORECASE)


def verify_engine(tree):
    current, sources = repository_edges(tree)
    targets = {target: details
               for manifest in ("src/CMakeLists.txt", "src/luminumbra_common/CMakeLists.txt")
               for target, details in CMAKE["targets_in"](tree.root, tree.root / manifest,
                                                          strict_sources=True).items()}
    links = {target: details["links"] - {"PUBLIC", "PRIVATE", "INTERFACE"}
             for target, details in targets.items()}
    problems = [f"game include: {source} -> {header}" for target, source, header in sorted(current)
                if target in ENGINE_TARGETS]
    for target in ENGINE_TARGETS:
        if target not in sources:
            raise ValueError(f"missing engine target: {target}")
        problems += [f"game source in {target}: {path}" for path in sorted(sources[target]) if game_owned(path)]
    problems += [f"baseline allowance: {row}" for row in sorted(read_baseline(tree)) if row[0] in ENGINE_TARGETS]
    if "luminumbra_common" in links["luminumbra_engine"]:
        problems.append("luminumbra_engine links the game library")
    problems += [f"engine host links: {target}: {sorted(links[target])}" for target, allowed in ENGINE_HOSTS.items()
                 if links[target] != allowed]
    problems += [f"engine part links: {target}: {sorted(links[target] - allowed)}"
                 for target, allowed in ENGINE_PARTS.items() if links[target] - allowed]
    # An archive could hide game references in members the host never pulls in.
    commands = CMAKE["cmake_commands"](tree.read("src/CMakeLists.txt"))
    if not any(command == "add_library" and args.split()[:2] == ["luminumbra_audio", "OBJECT"]
               for command, args in commands):
        problems.append("luminumbra_audio must be an OBJECT library")
    if targets["luminumbra_audio"].get("objects"):
        problems.append("unexpected object dependency in luminumbra_audio")
    # Refusing definitions belong to the hosts only; in the library they would
    # replace the game's own definitions.
    for target, owned in sources.items():
        if owned & ENGINE_ONLY_STUBS and target not in ENGINE_HOSTS:
            problems.append(f"refusing definitions compiled into {target}")
    for path in sorted(tree.paths):
        if path.startswith(ENGINE_HOST) and GAME_CONTENT.search(path + "\n" + tree.read(path)):
            problems.append(f"game content in the engine host: {path}")
    if problems:
        raise ValueError("\n".join(problems))


# The SDK and its example hosts have a closed dependency graph. The mixed
# game targets above retain their separate, shrinking include baseline.
SDK = runpy.run_path(str(ROOT / "test/sdk/test_installed_sdk.py"))
HOSTS = "test/sdk/runtime_hosts/"
SYSTEM_HEADERS = frozenset("""
    algorithm array bit charconv cmath cstddef cstdint deque functional iomanip iostream iterator limits
    locale map optional set span sstream stdexcept type_traits
    stdbool.h stdint.h string string_view unordered_map unordered_set utility variant vector
""".split())
CONTENT_PATH = re.compile(r'["\'](?:[^"\'\n]*/)?(?:assets|config|content|data|game-assets|parts-library|res|worlds)/|'
                          r'\.(?:glb|gltf|json|lua|rml)\b', re.IGNORECASE)
FILE_READER = re.compile(r'\b(?:fopen(?:64|_s)?|freopen|open(?:64|at)?|ifstream|fstream|filebuf|'
                         r'filesystem|CreateFile[AW]?)\b')


def verify_sdk(root):
    core = SDK["CORE"]
    archives = SDK["ARCHIVES"]
    expected = {
        "luminumbra_abi": (set(), set()),
        "luminumbra_module_contracts": (set(), {"luminumbra_abi"}),
        **{target: ({core + unit + ".cpp" for unit in units}, {"luminumbra_module_contracts"})
           for target, units in archives.items()},
        "headless": ({HOSTS + "headless.cpp"}, {"Luminumbra::Runtime", "Luminumbra::SimulationClock",
                                               "Luminumbra::Commands", "Luminumbra::Fields"}),
        "graphical": ({HOSTS + "graphical.cpp"}, {"Luminumbra::Runtime", "Luminumbra::SimulationClock",
                                                 "X11::X11"}),
        "surface": ({HOSTS + "surface.cpp"}, {"Luminumbra::Runtime", "Luminumbra::SimulationClock"}),
    }
    for alias, target in (("ABI", "luminumbra_abi"), ("ModuleContracts", "luminumbra_module_contracts"),
                          ("Runtime", "luminumbra_runtime"), ("SimulationClock", "luminumbra_simulation_clock"),
                          ("Commands", "luminumbra_commands"), ("Fields", "luminumbra_fields")):
        expected["Luminumbra::" + alias] = (set(), {target})

    sources = set(SDK["PUBLIC_HEADERS"].values()) | set(SDK["RUNTIME_INPUTS"]) | {HOSTS + "Host.h"}
    for manifest in ("tools/sdk/CMakeLists.txt", HOSTS + "CMakeLists.txt"):
        for target, details in CMAKE["targets_in"](root, root / manifest, strict_sources=True).items():
            owned = {path.as_posix() for path in details["sources"]}
            links = details["links"] - {"PUBLIC", "PRIVATE", "INTERFACE"}
            if details.get("objects") or expected.pop(target, None) != (owned, links):
                raise ValueError(f"unexpected SDK sources or links: {target}: {sorted(owned)}, {sorted(links)}")
            sources.update(owned)
    if expected:
        raise ValueError(f"missing SDK targets: {sorted(expected)}")

    installed = {path.removeprefix("include/") for path in (*SDK["PUBLIC_HEADERS"], *SDK["RUNTIME_HEADERS"])}
    public = set(SDK["PUBLIC_HEADERS"].values()) | set(SDK["RUNTIME_HEADERS"].values())
    for path in sorted(sources):
        source = (root / path).read_text(encoding="utf-8")
        for name, quoted in include_names(path, source):
            if quoted:
                sibling = posixpath.join(posixpath.dirname(path), name)
                allowed = sibling in (public if path in public else sources)
            else:
                allowed = name in SYSTEM_HEADERS or name in installed or (
                    path == HOSTS + "graphical.cpp" and name in {"X11/Xlib.h", "X11/Xutil.h"})
            if not allowed:
                raise ValueError(f"forbidden SDK include: {path}: {name}")
        # No filesystem service is selected. This also catches best-effort
        # loads that would quietly succeed with missing assets in the smoke test.
        if (FILE_READER.search(IO["mask"](source)) or
                CONTENT_PATH.search(IO["mask"](source, literals=False).replace("\\", "/"))):
            raise ValueError(f"SDK startup file or content dependency: {path}")


class EngineGameBoundary(unittest.TestCase):
    def test_game_free_sdk_targets_headers_and_startup(self):
        verify_sdk(ROOT)

    def test_sdk_refuses_game_dependencies_without_an_allowance(self):
        with tempfile.TemporaryDirectory(prefix="sdk-boundary-") as directory:
            root = SDK["copy_fixture_source"](Path(directory), version_probe=False, archives=SDK["ARCHIVES"])
            shutil.copytree(ROOT / HOSTS, root / HOSTS)
            verify_sdk(root)
            for path, violation, reason in (
                (SDK["CORE"] + "ModuleRegistry.h", '#ifdef _WIN32\n#include "../game/PhotoMode.h"\n#endif',
                 "forbidden SDK include"),
                (SDK["CORE"] + "LifecycleGraph.h", '#include "ConfigSchema.json"', "forbidden SDK include"),
                (SDK["CORE"] + "ConfigRegistry.h", '#include "SystemConfigRegistry.gen.h"',
                 "forbidden SDK include"),
                (SDK["CORE"] + "AuthorityContributor.h", '#include <nlohmann/json_fwd.hpp>',
                 "forbidden SDK include"),
                ("tools/sdk/CMakeLists.txt", "target_link_libraries(luminumbra_runtime PRIVATE luminumbra_common)",
                 "unexpected SDK sources or links"),
                (HOSTS + "CMakeLists.txt", "target_link_libraries(headless PRIVATE game)", "unexpected SDK sources or links"),
                (HOSTS + "CMakeLists.txt", "target_link_libraries(surface PRIVATE Luminumbra::Fields)",
                 "unexpected SDK sources or links"),
                (HOSTS + "surface.cpp", "#include <X11/Xlib.h>", "forbidden SDK include"),
                (SDK["CORE"] + "ModuleRegistry.cpp", 'auto file = fopen("data/game.json", "r");',
                 "startup file or content"),
                (HOSTS + "graphical.cpp", 'auto preset = "worlds/atlas/presets.json";', "startup file or content"),
                (HOSTS + "headless.cpp", 'auto species = "species.json";', "startup file or content"),
                (HOSTS + "graphical.cpp", 'auto mesh = "parts-library/props/arch";', "startup file or content"),
            ):
                with self.subTest(path=path):
                    target = root / path
                    original = target.read_text(encoding="utf-8")
                    target.write_text(original + "\n" + violation + "\n", encoding="utf-8")
                    with self.assertRaisesRegex(ValueError, reason):
                        verify_sdk(root)
                    target.write_text(original, encoding="utf-8")

    def test_repository_has_no_new_game_include_edges(self):
        tree = IO["Tree"](ROOT)
        current, targets = repository_edges(tree)
        new = additions(current, read_baseline(tree))
        counts = Counter(target for target, _, _ in current)
        print("Game include edges: " + ", ".join(f"{target}={counts[target]}"
              for target in sorted({*targets, "headers"})))
        self.assertFalse(new, "New engine/game include edges (extract or invert the dependency):\n"
                         + '\n'.join(f"{target}: {source} -> {header}" for target, source, header in new))
        stale = sorted(read_baseline(tree) - current)
        self.assertFalse(stale, "Removed edges still allowed (delete these baseline rows):\n"
                         + '\n'.join(map(str, stale)))

    def test_engine_targets_are_game_free(self):
        verify_engine(IO["Tree"](ROOT))

    def test_audio_objects_and_legacy_client_share_the_manifest(self):
        manifest = ROOT / "src/CMakeLists.txt"
        text = manifest.read_text(encoding="utf-8") + """
add_library(audio_sources OBJECT ${CLIENT_AUDIO_SOURCES})
add_library(legacy_client OBJECT ${CLIENT_SOURCES})
"""
        targets = CMAKE["targets_in"](ROOT, manifest, strict_sources=True, cmake_text=text)
        audio = targets["audio_sources"]["sources"]
        self.assertTrue(audio)
        self.assertEqual(audio, targets["luminumbra_audio"]["sources"])
        self.assertFalse(audio - targets["legacy_client"]["sources"])
        self.assertFalse(audio & targets["luminumbra_client_engine"]["sources"])

    def test_engine_targets_refuse_each_game_dependency(self):
        with tempfile.TemporaryDirectory(prefix="engine-target-") as directory:
            root = Path(directory).resolve()
            subprocess.run(["git", "init", "--quiet", str(root)], check=True)
            common, manifest = "src/luminumbra_common/", "src/luminumbra_common/CMakeLists.txt"
            # Keep the fixture independent of the policy. Dropping audio from the policy
            # must leave a real target and failing source and link mutations behind.
            parts = ("luminumbra_client_engine", "luminumbra_server_engine", "luminumbra_audio")
            files = {
                "src/CMakeLists.txt": "".join(f'add_library({part} OBJECT {part}/Part.cpp)\n'
                                              f'target_link_libraries({part} PUBLIC luminumbra_engine)\n'
                                              for part in parts) +
                                      'add_executable(luminumbra_engine_graphical luminumbra_engine_host/GraphicalHost.cpp '
                                      'luminumbra_common/world/EngineOnlySession.cpp)\n'
                                      'target_link_libraries(luminumbra_engine_graphical PRIVATE '
                                      'luminumbra_client_engine luminumbra_audio luminumbra_engine)\n',
                **{f"src/{part}/Part.cpp": '#include "luminumbra_common/core/Service.h"\n' for part in parts},
                manifest: 'add_library(luminumbra_engine OBJECT core/Service.cpp)\n'
                          'add_library(luminumbra_common STATIC game/PhotoMode.cpp)\n'
                          'target_link_libraries(luminumbra_common PUBLIC luminumbra_engine)\n'
                          'add_executable(luminumbra_engine_headless ../luminumbra_engine_host/HeadlessHost.cpp '
                          'world/EngineOnlySession.cpp)\n'
                          'target_link_libraries(luminumbra_engine_headless PRIVATE luminumbra_engine)\n'
                          'add_library(luminumbra_engine_host SHARED ../luminumbra_engine_host/EngineHost.cpp '
                          'world/EngineOnlySession.cpp)\n'
                          'target_link_libraries(luminumbra_engine_host PRIVATE luminumbra_engine)\n',
                common + "core/Service.cpp": '#include "Service.h"\n',
                common + "core/Service.h": "",
                common + "game/PhotoMode.cpp": '#include "PhotoMode.h"\n',
                common + "game/PhotoMode.h": "",
                common + "world/EngineOnlySession.cpp": "",
                ENGINE_HOST + "HeadlessHost.cpp": '#include "../luminumbra_common/core/Service.h"\n',
                ENGINE_HOST + "GraphicalHost.cpp": '#include "../luminumbra_common/core/Service.h"\n',
                ENGINE_HOST + "EngineHost.cpp": '#include "../luminumbra_common/core/Service.h"\n',
                ENGINE_HOST + "content/presets/plain.json": '{"name": "plain"}',
                BASELINE: '{"schema": 1, "edges": []}',
            }
            for name, text in files.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(text, encoding="utf-8")
            # Game code reading its own header is the allowed direction.
            verify_engine(IO["Tree"](root))
            header = common + "game/PhotoMode.h"
            for name, text, reason in (
                (common + "core/Service.cpp", '#include "../game/PhotoMode.h"', "game include"),
                (common + "core/Service.h", '#include "../game/PhotoMode.h"', "game include"),
                (ENGINE_HOST + "HeadlessHost.cpp", '#include "../luminumbra_common/game/PhotoMode.h"', "game include"),
                (manifest, files[manifest].replace("core/Service.cpp", "core/Service.cpp game/PhotoMode.cpp"),
                 "game source in luminumbra_engine"),
                (manifest, files[manifest] + "target_link_libraries(luminumbra_engine PUBLIC luminumbra_common)",
                 "links the game library"),
                *((manifest, files[manifest].replace(f"{host} PRIVATE luminumbra_engine)",
                                                     f"{host} PRIVATE luminumbra_common)"),
                   "engine host links: " + host) for host in ("luminumbra_engine_headless", "luminumbra_engine_host")),
                ("src/CMakeLists.txt", files["src/CMakeLists.txt"].replace("PRIVATE luminumbra_client_engine",
                                                                            "PRIVATE luminumbra_client"),
                 "engine host links: luminumbra_engine_graphical"),
                ("src/CMakeLists.txt", files["src/CMakeLists.txt"].replace(
                    "luminumbra_audio luminumbra_engine)", "luminumbra_engine)"),
                 "engine host links: luminumbra_engine_graphical"),
                ("src/CMakeLists.txt", files["src/CMakeLists.txt"].replace(
                    "luminumbra_audio OBJECT", "luminumbra_audio STATIC"),
                 "luminumbra_audio must be an OBJECT library"),
                ("src/CMakeLists.txt", files["src/CMakeLists.txt"] +
                 "target_sources(luminumbra_audio PRIVATE $<TARGET_OBJECTS:luminumbra_common>)",
                 "unexpected object dependency in luminumbra_audio"),
                ("src/CMakeLists.txt", files["src/CMakeLists.txt"] +
                 "target_link_libraries(luminumbra_audio PRIVATE luminumbra_common)",
                 "engine part links: luminumbra_audio"),
                (ENGINE_HOST + "GraphicalHost.cpp", '#include "../luminumbra_common/game/PhotoMode.h"', "game include"),
                (ENGINE_HOST + "EngineHost.cpp", '#include "../luminumbra_common/game/PhotoMode.h"', "game include"),
                (manifest, files[manifest].replace("core/Service.cpp", "core/Service.cpp world/EngineOnlySession.cpp", 1),
                 "refusing definitions"),
                (manifest, files[manifest].replace("luminumbra_engine_host SHARED", "renamed_host SHARED"),
                 "missing engine target"),
                *((f"src/{part}/Part.cpp", '#include "luminumbra_common/game/PhotoMode.h"', "game include")
                  for part in parts),
                *(("src/CMakeLists.txt", files["src/CMakeLists.txt"] +
                   f"target_sources({part} PRIVATE luminumbra_common/game/PhotoMode.cpp)",
                   "game source in " + part) for part in parts),
                *(("src/CMakeLists.txt", files["src/CMakeLists.txt"].replace(f"{part} PUBLIC luminumbra_engine",
                                                                            f"{part} PUBLIC luminumbra_common"),
                   "engine part links: " + part) for part in parts),
                (ENGINE_HOST + "content/presets/plain.json", '{"flora": "common/plants/fern.json"}', "game content"),
                (BASELINE, f'{{"schema": 1, "edges": [["luminumbra_engine", "{common}core/Service.cpp", "{header}"]]}}',
                 "baseline allowance"),
            ):
                with self.subTest(name=name, reason=reason):
                    (root / name).write_text(text, encoding="utf-8")
                    try:
                        with self.assertRaisesRegex(ValueError, reason):
                            verify_engine(IO["Tree"](root))
                    finally:
                        (root / name).write_text(files[name], encoding="utf-8")
            verify_engine(IO["Tree"](root))

    def test_new_source_and_target_are_checked_from_the_working_tree(self):
        with tempfile.TemporaryDirectory(prefix="engine-boundary-") as directory:
            root = Path(directory).resolve()
            subprocess.run(["git", "init", "--quiet", str(root)], check=True)
            files = {
                "src/CMakeLists.txt": 'add_library(service "luminumbra_common/core/Service.cpp")',
                "src/luminumbra_common/CMakeLists.txt": '',
                "src/luminumbra_common/core/Service.cpp": '#include "../game/PhotoMode.h"',
                "src/luminumbra_common/game/PhotoMode.h": '',
                BASELINE: '{"schema": 1, "edges": []}',
            }
            for name, text in files.items():
                destination = root / name
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_text(text, encoding="utf-8")
            # The real repository assertion reads the mutated checkout, including
            # a new compile target and untracked files, rather than a mock graph.
            with patch.dict(globals(), ROOT=root):
                with self.assertRaisesRegex(AssertionError, "New engine/game include edges"):
                    self.test_repository_has_no_new_game_include_edges()
            current, _ = repository_edges(IO["Tree"](root))
            self.assertEqual(current, {("service", "src/luminumbra_common/core/Service.cpp",
                                       "src/luminumbra_common/game/PhotoMode.h")})
            (root / "src/CMakeLists.txt").write_text('', encoding="utf-8")
            (root / "src/luminumbra_common/CMakeLists.txt").write_text(
                'add_library(common "core/Service.cpp")', encoding="utf-8")
            (root / "src/Unregistered.cpp").write_text(
                '#include "luminumbra_common/game/PhotoMode.h"', encoding="utf-8")
            current, _ = repository_edges(IO["Tree"](root))
            self.assertIn(("unregistered", "src/Unregistered.cpp",
                           "src/luminumbra_common/game/PhotoMode.h"), current)
            for name in ("headers", "unregistered", "common"):
                (root / "src/CMakeLists.txt").write_text(
                    f'add_library({name} "Unregistered.cpp")', encoding="utf-8")
                with self.subTest(name=name), self.assertRaisesRegex(ValueError, "reserved|duplicate"):
                    repository_edges(IO["Tree"](root))
            (root / "src/CMakeLists.txt").write_text('', encoding="utf-8")
            (root / "src/luminumbra_common/CMakeLists.txt").write_text('', encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "empty engine source/target inventory"):
                repository_edges(IO["Tree"](root))

    def test_registration(self):
        registry = runpy.run_path(str(ROOT / "tools/ci/ci_paths.py"))
        self.assertEqual(registry["PYTHON_TESTS"].count("tools/ci/test_engine_game_boundary.py"), 1)
        for directory in ("src/luminumbra_common/new", "include/luminumbra/new"):
            for suffix in SOURCE_SUFFIXES | {".cmake"}:
                self.assertTrue(registry["needs_python"](directory + "/Service" + suffix))
        self.assertTrue(registry["needs_python"]("src/CMakeLists.txt"))
        self.assertTrue(registry["needs_python"](BASELINE))
        for path in ("tools/sdk/CMakeLists.txt", "tools/sdk/LuminumbraConfig.cmake.in", HOSTS + "Host.h"):
            self.assertTrue(registry["needs_python"](path), path)
            self.assertTrue(registry["needs_cpp"](path), path)
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('add_test(NAME InstalledSdkRuntime COMMAND', cmake)
        self.assertIn('test/sdk/test_installed_sdk.py" --hosts --prepared)', cmake)
        self.assertIn('add_test(NAME InstalledSdkSurface COMMAND', cmake)
        self.assertIn('add_test(NAME InstalledSdkEngine COMMAND', cmake)
        self.assertIn('test/sdk/test_installed_sdk.py" --surface)', cmake)
        self.assertIn('add_test(NAME EngineGameBoundarySourceContract COMMAND "${Python3_EXECUTABLE}" -I -B\n'
                      '    ${CMAKE_SOURCE_DIR}/tools/ci/test_engine_game_boundary.py)', cmake)

    def test_new_edges_fail_even_when_total_decreases(self):
        sources = {
            "src/luminumbra_common/core/Service.cpp": '#include "../game/PhotoMode.h"\n',
            "src/luminumbra_common/game/PhotoMode.h": '',
        }
        current = collect_edges(sources, {"luminumbra_common": {next(iter(sources))}})
        old = {("luminumbra_common", "retired.cpp", "retired.h"),
               ("luminumbra_common", "other.cpp", "retired.h")}
        self.assertEqual(additions(current, old), [
            ("luminumbra_common", "src/luminumbra_common/core/Service.cpp",
             "src/luminumbra_common/game/PhotoMode.h")])
        self.assertEqual(additions(set(), current), [])
        self.assertEqual(additions(current, current), [])

    def test_headers_cycles_transitive_owners_and_platform_branches(self):
        sources = {
            "src/luminumbra_common/core/Service.cpp": '#include "Bridge.h"\n',
            "src/luminumbra_common/core/Bridge.h": '#include "Bridge.h"\n'
                '#ifdef _WIN32\n#include <luminumbra_common/game/PhotoMode.h>\n'
                '#else\n#include "../game/Objectives.h"\n#endif\n',
            "src/luminumbra_common/game/PhotoMode.h": '',
            "src/luminumbra_common/game/Objectives.h": '',
            "include/Unreferenced.hpp": '#include "luminumbra_common/game/PhotoMode.h"\n',
        }
        roots = {"common": {next(iter(sources))}, "server": {next(iter(sources))}}
        edges = collect_edges(sources, roots)
        self.assertEqual(Counter(row[0] for row in edges), {"common": 2, "server": 2, "headers": 3})
        self.assertEqual(len(additions(edges, set())), 7)

    def test_include_spelling_trivia_and_local_priority(self):
        source = ('// #include "ignored.h"\n/*\n#include "ignored.h"\n*/\n'
                  'const char* text = R"(\n#include "ignored.h"\n)";\n'
                  '# include \\\n /*comment*/ "../game/PhotoMode.h" // comment\n'
                  '#include <vector>\n#include "../game/PhotoMode.h"\n')
        path = "src/luminumbra_common/core/Service.cpp"
        game = "src/luminumbra_common/game/PhotoMode.h"
        self.assertEqual(collect_edges({path: source, game: ''}, {"common": {path}}),
                         {("common", path, game)})
        self.assertEqual(collect_edges({path: '%:include "../game/PhotoMode.h"\r\n', game: ''},
                                       {"common": {path}}), {("common", path, game)})
        names = {"src/luminumbra_client/core/Local.h", "src/luminumbra_common/Local.h"}
        self.assertEqual(resolve_include("src/luminumbra_client/core/Service.cpp", "Local.h", True, names),
                         "src/luminumbra_client/core/Local.h")
        self.assertEqual(resolve_include(path, '..\\game\\PhotoMode.h', True, {game}), game)

    def test_unreadable_or_incomplete_inputs_refuse(self):
        with patch.object(IO["Tree"], "read", side_effect=OSError("unreadable")):
            with self.assertRaises(OSError):
                repository_edges(IO["Tree"](ROOT))
        with self.assertRaisesRegex(ValueError, "noncanonical include case"):
            resolve_include("src/core/Service.cpp", "LUMINUMBRA_COMMON/game/PhotoMode.h", True,
                            {"src/luminumbra_common/game/PhotoMode.h"})
        for operand in ('GAME_HEADER', '"unfinished', '<unfinished', '"good.h" extra', ''):
            with self.subTest(operand=operand), self.assertRaisesRegex(ValueError, "unsupported include"):
                list(include_names("src/Service.cpp", '#include ' + operand))
        with self.assertRaisesRegex(ValueError, "unsupported include"):
            list(include_names("src/luminumbra_client/ui/gl3/RmlUi_Renderer_GL3.cpp",
                               "#include RMLUI_GL3_CUSTOM_LOADER"))
        for name in ('/absolute.h', 'C:/game/header.h', '../../../../outside.h',
                     'luminumbra_common/game/Missing.h'):
            with self.subTest(name=name), self.assertRaises(ValueError):
                resolve_include("src/core/Service.cpp", name, True, set())
        with self.assertRaisesRegex(ValueError, "missing target source"):
            collect_edges({}, {"common": {"src/missing.cpp"}})

    def test_baseline_schema_refuses_invalid_or_duplicate_data(self):
        edge = ["common", "src/service.cpp", "src/luminumbra_common/game/PhotoMode.h"]
        invalid = (None, {}, {"schema": True, "edges": []}, {"schema": 2, "edges": []},
                   {"schema": 1, "edges": [edge, edge]}, {"schema": 1, "edges": [["short"]]},
                   {"schema": 1, "edges": [["common", "../escape", edge[2]]]},
                   {"schema": 1, "edges": [["common", "src/service.cpp", "src/core/Service.h"]]})
        tree = IO["Tree"](ROOT)
        for data in invalid:
            with self.subTest(data=data), patch.object(tree, 'json', return_value=data):
                with self.assertRaises(ValueError):
                    read_baseline(tree)
        with patch.object(tree, 'json', return_value={"schema": 1, "edges": [edge]}):
            self.assertEqual(read_baseline(tree), {tuple(edge)})
        with patch.object(tree, 'json', return_value={"schema": 1, "edges": []}):
            self.assertEqual(read_baseline(tree), set())

    def test_ownership_distinguishes_game_policy_from_reusable_services(self):
        for path in ("src/luminumbra_common/game/NewRules.h",
                     "src/luminumbra_common/ai/CreatureReproductionSystem.h",
                     "src/luminumbra_common/systems/FarmingSystem.h",
                     "src/luminumbra_client/game/WildlifePresentation.cpp",
                     "src/luminumbra_client/ui/components/game/NewScreen.hpp"):
            self.assertTrue(game_owned(path), path)
        for path in ("src/luminumbra_common/ai/InstinctPlanner.h",
                     "src/luminumbra_common/fields/FieldGrid.h",
                     "src/luminumbra_common/world/BiomeTable.h",
                     "src/luminumbra_client/ui/core/UIComponent.h",
                     "include/luminumbra/rendering/StaticRenderer.h"):
            self.assertFalse(game_owned(path), path)


if __name__ == "__main__":
    unittest.main()
