#!/usr/bin/env python3
"""Split the Windows MSVC suite between hosted and self-hosted test shards.

GL tests, serial tests, debugger tests and tests with a wall-time bound are
"pinned": they run on the self-hosted runner, which builds only their programs.
Hosted shards run every other test. "merge" proves that both lanes together ran
every discovered test exactly once.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import xml.etree.ElementTree as ET

import ctest_shards as shards
from ctest_shards import require
import windows_handoff

PROFILE = "msvc"
LANES = {"self-hosted": (1, 2), "hosted": (3, 4, 5)}
GL_LOCK = "luminumbra_gl_context"
# These assert on measured wall time but carry no CTest property that says so.
# RUN_SERIAL tests are pinned by that property. A rename here fails the merge.
TIMING_TESTS = frozenset((
    "JobSystemPoolTest.DispatchThroughputBenchmark",
    "PhotoModePerf.PerShutterWorkUnderBudget",
    "SavedWorldCatalogResponsiveness.LargeFixtureNeverBlocksTheOwningThread",
    "WorldGenerationTest.Performance_GenerateChunkData",
    "WorldGenerationTest.Performance_PolygoniseTerrain",
))
# These attach a debugger to a child and read its PDB.
DEBUGGER_PREFIX = "RenderCrashCaptureWindows."
# Every program a pinned test runs, plus the three that other self-hosted steps
# use. The merge names any program that is missing from this list.
PINNED_TARGETS = (
    "async_readback_ring_test", "canopy_render_test", "common_tests", "decal_box_gl_test",
    "dual_backend_flip_test", "environment_brdf_test", "far_lod_worker_test",
    "gamepad_player_controller_test", "glass_motion_test", "initial_world_loading_perf_test",
    "input_capture_one_shot_test", "luminumbra_client_app", "luminumbra_server_app",
    "particle_determinism_test", "particle_motion_test", "pass_context_test",
    "pilot_shader_reflection_test", "process_assets", "registry_ownership_test",
    "render_capture_test", "render_measurement_test", "render_smoke_test",
    "reversed_z_depth_test", "runtime_world_visual_validation_test", "shader_reflection_test",
    "ui_page_load_test", "ui_smoke_test", "waterfall_visual_test", "world_generation_test",
    "world_open_refusal_test", "worldgen_layer_snapshot_test", "worldgen_preview_test",
)
# Excluded from the build, with its test, on a machine without slangc.
OPTIONAL_TARGETS = frozenset(("pilot_shader_reflection_test",))
NOT_BUILT = "_NOT_BUILT"
OBJECT_TARGET = "windows_pinned_objects"


def prop(test, name, default=None):
    return next((item["value"] for item in test.get("properties", []) if item["name"] == name), default)


def split_placeholders(tests):
    """Return (real tests, names of unbuilt targets, names of tests without a program).

    CTest lists a program that was not built as one "<target>_NOT_BUILT" test when
    its cases are discovered after the link, or as a test with no command.
    """
    require(isinstance(tests, list) and all(isinstance(test, dict) and isinstance(test.get("name"), str)
                                            for test in tests), "malformed CTest inventory")
    unbuilt = {test["name"].removesuffix(NOT_BUILT) for test in tests if test["name"].endswith(NOT_BUILT)}
    kept = [test for test in tests if not test["name"].endswith(NOT_BUILT)]
    commandless = {test["name"] for test in kept if "command" not in test}
    real = [{**test, "command": ["not-built"]} if test["name"] in commandless else test for test in kept]
    return shards.inventory({"tests": real}), unbuilt, commandless


def pinned_names(tests):
    """Tests that must stay self-hosted, closed over fixtures, locks and dependencies."""
    names = [test["name"] for test in tests]
    groups = shards.relationship_groups(tests, names, PROFILE)
    pinned = set()
    for test in tests:
        if (GL_LOCK in prop(test, "RESOURCE_LOCK", []) or prop(test, "RUN_SERIAL") not in (None, False)
                or test["name"] in TIMING_TESTS or test["name"].startswith(DEBUGGER_PREFIX)):
            pinned |= groups[test["name"]]
    return pinned


def lane_tests(raw, lane):
    """Return the (all real tests, names this lane runs) of one lane's inventory."""
    tests, unbuilt, commandless = split_placeholders(raw)
    pinned = pinned_names(tests)
    if lane == "hosted":
        require(not unbuilt and not commandless,
                f"hosted build is incomplete: {', '.join(sorted(unbuilt | commandless)[:10])}")
        selected = [test["name"] for test in tests if test["name"] not in pinned]
    else:
        missing = unbuilt & set(PINNED_TARGETS)
        require(not missing, f"pinned programs were not built: {', '.join(sorted(missing))}")
        require(not commandless & pinned,
                f"pinned tests have no program; add it to PINNED_TARGETS: {', '.join(sorted(commandless & pinned))}")
        selected = [test["name"] for test in tests if test["name"] in pinned]
    return tests, selected


def without_heavy(names, selection):
    require(selection in ("full", "light"), "unknown correctness selection")
    return [name for name in names if selection == "full" or name not in shards.HEAVY_NAMES]


def partition(tests, selected, lane):
    """Deterministic placement; tests joined by a relation stay in one shard."""
    count = len(LANES[lane])
    groups = shards.relationship_groups(tests, [test["name"] for test in tests], PROFILE)
    parts = [[] for _ in range(count)]
    for name in selected:
        members = sorted(groups[name])
        parts[int(shards.digest(members), 16) % count].append(name)
    shards.validate_union(selected, parts)
    return parts


def manifest_for(raw, lane, shard, selection, roots):
    require(shard in LANES[lane], "shard does not belong to this lane")
    tests, selected = lane_tests(raw, lane)
    evidence = shards.evidence_for(raw, partition(tests, without_heavy(selected, selection), lane),
                                   PROFILE, None, roots, selection)
    return {**evidence, "lane": lane, "shard": shard}


def raw_tests(directory, name="ctest.inventory.json"):
    document = shards.read_json(directory / name)
    require(isinstance(document, dict) and document.get("tests"), "empty CTest inventory")
    return document["tests"]


def shard_names(manifest):
    return manifest["partitions"][LANES[manifest["lane"]].index(manifest["shard"])]


def plan(directory, lane, shard, selection):
    manifest = manifest_for(raw_tests(directory), lane, shard, selection, shards.inventory_roots(directory))
    (directory / "ctest.partition.json").write_text(json.dumps(manifest, sort_keys=True) + "\n", encoding="utf-8")
    print(f"MSVC {lane} shard {shard}: {len(shard_names(manifest))} of "
          f"{sum(map(len, manifest['partitions']))} tests in this lane")


def run(directory):
    directory = directory.resolve()
    manifest = shards.read_json(directory / "ctest.partition.json")
    preset, parallel, timeout = shards.PROFILES[PROFILE]
    command = ["ctest", "--preset", preset, "--test-dir", str(directory), "-LE", "manual"]
    discovery = subprocess.run([*command, "--show-only=json-v1"], check=True, capture_output=True,
                               text=True, encoding="utf-8")
    current = json.loads(discovery.stdout, object_pairs_hook=shards.unique_object)["tests"]
    require(manifest == manifest_for(current, manifest["lane"], manifest["shard"], manifest["selection"],
                                     shards.inventory_roots(directory)), "execution inventory differs from plan")
    # CTest numbers the filtered roster, placeholders included.
    positions = {test["name"]: index for index, test in enumerate(current, 1)}
    indices = [positions[name] for name in shard_names(manifest)]
    index = directory / "ctest.shard-index.txt"
    index.write_text(",".join(map(str, [indices[0], indices[0], 1, *indices[1:]])) + "\n", encoding="utf-8")
    return subprocess.run([*command, "--no-tests=error", "-I", str(index), "--parallel", str(parallel),
                           "--timeout", str(timeout), "--output-junit", "ctest.junit.xml"]).returncode


def program(test):
    return test["command"][0].replace("\\", "/").rsplit("/", 1)[-1].removesuffix(".exe") if test.get("command") else ""


def check_split(hosted_raw, hosted_all, self_raw, ran_hosted, ran_self, selection):
    """Prove that every test either lane discovered ran in exactly one lane."""
    hosted, hosted_selected = lane_tests(hosted_raw, "hosted")
    local, local_selected = lane_tests(self_raw, "self-hosted")
    # The hosted build is complete, so the reviewed floor and roster apply to it.
    shards.select_tests(hosted, PROFILE, selection)
    hosted_names = {test["name"] for test in hosted}
    local_names = {test["name"] for test in local}
    hosted_pinned = hosted_names - set(hosted_selected)
    local_pinned = set(local_selected)
    disputed = {name for name in hosted_names & local_names if (name in hosted_pinned) != (name in local_pinned)}
    require(not disputed, f"lanes classify a test differently: {', '.join(sorted(disputed)[:10])}")
    unclaimed = hosted_pinned - local_pinned
    require(not unclaimed, "self-hosted lane does not discover pinned tests; add their program to PINNED_TARGETS: "
            + ", ".join(sorted(unclaimed)[:10]))
    orphaned = local_names - local_pinned - hosted_names
    require(not orphaned, f"hosted lane does not discover tests: {', '.join(sorted(orphaned)[:10])}")
    absent = TIMING_TESTS - local_pinned
    require(not absent, f"reviewed timing test is gone or renamed: {', '.join(sorted(absent))}")
    # A placeholder hides its cases, so the hosted lane must have discovered them.
    _, unbuilt, _ = split_placeholders(self_raw)
    unexplained = unbuilt - {program(test) for test in hosted_all}
    require(not unexplained, f"no lane discovered the tests of: {', '.join(sorted(unexplained))}")
    ran_hosted, ran_self = set(ran_hosted), set(ran_self)
    require(not ran_hosted & ran_self, f"tests ran in both lanes: {', '.join(sorted(ran_hosted & ran_self)[:10])}")
    expected = set(without_heavy(sorted(hosted_names | local_names), selection))
    lost = expected - ran_hosted - ran_self
    require(not lost, f"tests ran in no lane: {', '.join(sorted(lost)[:10])}")
    require(ran_hosted | ran_self == expected, "a lane ran an undiscovered test")
    require(ran_self == expected & local_pinned, "a test ran in the wrong lane")
    return expected


# The full build runs this contract by name; on the split route the merged report must hold it.
REQUIRED_TESTS = ("FarLadderOracleWriterContract",)


def merge(directories, output, selection):
    """directories maps each lane to its collected shard-N directories."""
    merged = ET.Element("testsuites")
    raw, ran, manifests = {}, {}, {}
    for lane, ids in LANES.items():
        ran[lane] = set()
        for shard in ids:
            source = directories[lane] / f"shard-{shard}"
            manifest = shards.read_json(source / "ctest.partition.json")
            tests = raw_tests(source)
            require(manifest == manifest_for(tests, lane, shard, selection, manifest["roots"]),
                    f"shard {shard} partition differs from deterministic placement")
            first = manifests.setdefault(lane, manifest)
            require(all(manifest[key] == first[key] for key in ("roots", "inventory_digest", "partition_digest")),
                    f"{lane} shards discovered different CTest inventories")
            raw[lane] = tests
            root = ET.parse(source / "ctest.junit.xml").getroot()
            executed = shards.executed_names(root, f"shard {shard}")
            require(set(executed) == set(shard_names(manifest)), f"shard {shard} report differs from its partition")
            require(not ran[lane].intersection(executed), "tests ran in multiple shards")
            ran[lane].update(executed)
            merged.extend([root] if root.tag == "testsuite" else list(root))
    hosted_all = raw_tests(directories["hosted"] / f"shard-{LANES['hosted'][0]}", "ctest.all.json")
    names = check_split(raw["hosted"], hosted_all, raw["self-hosted"], ran["hosted"], ran["self-hosted"], selection)
    absent = set(REQUIRED_TESTS) - set(names)
    require(not absent, f"required tests did not run: {', '.join(sorted(absent))}")
    output.parent.mkdir(parents=True, exist_ok=True)
    ET.ElementTree(merged).write(output, encoding="utf-8", xml_declaration=True)
    receipt = {"version": 1, "selection": selection, "profile": PROFILE,
               "lanes": {lane: {**{key: manifests[lane][key] for key in ("inventory_digest", "partition_digest")},
                                "executed_count": len(ran[lane])} for lane in LANES},
               "executed_digest": shards.digest(sorted(names)), "executed_count": len(names)}
    output.with_suffix(".selection.json").write_text(json.dumps(receipt, sort_keys=True) + "\n", encoding="utf-8")
    print(f"Merged {len(names)} tests: {len(ran['hosted'])} hosted, {len(ran['self-hosted'])} self-hosted, "
          "each in exactly one shard")


def build_targets(graph):
    """Pinned targets that the default build of this machine includes."""
    labels, _ = windows_handoff.parse_graph(graph)
    present = {label.replace("\\", "/").rsplit("/", 1)[-1].removesuffix(".exe") for label in labels.values()}
    missing = set(PINNED_TARGETS) - present
    require(missing <= OPTIONAL_TARGETS, f"pinned targets do not exist: {', '.join(sorted(missing - OPTIONAL_TARGETS))}")
    return [target for target in PINNED_TARGETS if target in present]


def object_build(graph):
    """Return (Ninja file, count) for a compile-only pass over the pinned programs.

    A phony target in a side file avoids the Windows command-line length limit.
    """
    labels, deps = windows_handoff.parse_graph(graph)
    wanted = set(build_targets(graph))
    stack = [node for node, label in labels.items()
             if label.replace("\\", "/").rsplit("/", 1)[-1].removesuffix(".exe") in wanted]
    seen = set(stack)
    while stack:
        fresh = deps[stack.pop()] - seen
        seen |= fresh
        stack.extend(fresh)
    objects = sorted(labels[node] for node in seen if labels.get(node, "").endswith((".o", ".obj")))
    require(objects, "pinned targets have no objects")
    escaped = " ".join(re.sub(r"([$ :])", r"$\1", path) for path in objects)
    return f"include build.ninja\nbuild {OBJECT_TARGET}: phony {escaped}\n", len(objects)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="mode", required=True)
    sub = commands.add_parser("targets", help="write the self-hosted lane's Ninja targets")
    sub.add_argument("--build", type=Path, required=True)
    sub.add_argument("--output", type=Path, required=True)
    sub.add_argument("--objects", action="store_true", help="write a Ninja file that only compiles their objects")
    sub = commands.add_parser("plan")
    sub.add_argument("--directory", type=Path, required=True)
    sub.add_argument("--lane", choices=tuple(LANES), required=True)
    sub.add_argument("--shard", type=int, required=True)
    sub.add_argument("--require-suite", action="append", default=[])
    sub.add_argument("--needs-heavy", default="")
    sub = commands.add_parser("run")
    sub.add_argument("--directory", type=Path, required=True)
    sub = commands.add_parser("collect")
    sub.add_argument("--directory", type=Path, required=True)
    sub.add_argument("--lane", choices=tuple(LANES), required=True)
    sub.add_argument("--prefix", required=True)
    sub.add_argument("--attempt", type=int, required=True)
    sub = commands.add_parser("merge")
    sub.add_argument("--self-hosted", type=Path, required=True)
    sub.add_argument("--hosted", type=Path, required=True)
    sub.add_argument("--output", type=Path, required=True)
    sub.add_argument("--needs-heavy", default="")
    args = parser.parse_args()
    try:
        if args.mode == "targets":
            graph = windows_handoff.ninja_graph(args.build)
            if args.objects:
                text, count = object_build(graph)
            else:
                targets = build_targets(graph)
                text, count = "\n".join(targets) + "\n", len(targets)
            args.output.write_text(text, encoding="utf-8")
            print(f"Self-hosted MSVC lane builds {count} {'objects' if args.objects else 'targets'}")
        elif args.mode == "plan":
            names = [test["name"] for test in raw_tests(args.directory)]
            require(all(any(suite in name for name in names) for suite in args.require_suite),
                    "missing expected CTest suite")
            plan(args.directory, args.lane, args.shard, shards.selection_policy(args.needs_heavy))
        elif args.mode == "run":
            return run(args.directory)
        elif args.mode == "collect":
            shards.collect(args.directory, args.prefix, args.attempt, expected=LANES[args.lane])
        else:
            merge({"self-hosted": args.self_hosted, "hosted": args.hosted}, args.output,
                  shards.selection_policy(args.needs_heavy))
    except (OSError, ValueError, KeyError, TypeError, ET.ParseError, subprocess.CalledProcessError) as error:
        print(f"Windows test split {args.mode} refused: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
