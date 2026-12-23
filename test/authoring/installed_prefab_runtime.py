"""Exercise the installed C++ ECS consumer against actual service-compiled fixtures.

Optional CPU qualification, requiring an installed service, native compiler
toolchain and prefab inspector. No Blender, engine window or graphics calls.
"""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def check_placement(check, instance, baked):
    # The parent maps (x,y,z) to (4z,2x,3y) before translation. The second
    # instance mirrors X and tilts Y toward Z, producing world-space shear.
    expected = {
        "fixture.first": ([(10, 12, 3), (10, 16, 3), (10, 12, 6)], (1, 0, 0)),
        "fixture.second": ([(10, 2, 3), (10, -2, 3), (13.2, 2, 4.8)], (9, 0, -16)),
    }
    nodes = {node["id"]: node for node in instance["nodes"]}
    data = baked.read_bytes()
    trailer = 28 + 6*32 + 6*4
    material = struct.unpack_from("<I9f", data, trailer) if len(data) == trailer + 40 else None
    check("baked LMS4 contains two triangles and MASK material trailer",
          struct.unpack_from("<4sII", data) == (b"LMS4", 6, 6) and material is not None
          and material[0] == 1 and math.isclose(material[4], .8, rel_tol=0, abs_tol=1e-6)
          and math.isclose(material[5], .002, rel_tol=0, abs_tol=1e-6))
    vertices = [struct.unpack_from("<8f", data, 28 + i*32) for i in range(6)]
    indices = struct.unpack_from("<6I", data, 28 + 6*32)
    for name, (points, normal) in expected.items():
        node = nodes[name]
        unit = [x / math.hypot(*normal) for x in normal]
        transformed = node["normal_matrix"][6:9]
        mirrored = name == "fixture.second"
        check(name + " inverse transpose and front face",
              node["reverse_front_face"] == mirrored and
              math.dist(unit, [x / math.hypot(*transformed) for x in transformed]) < 1e-6)
        for bound, reduce in (("minimum", min), ("maximum", max)):
            corner = [reduce(axis) + t for axis, t in zip(zip(*points), (100, 200, 300))]
            check(name + " runtime " + bound, len(node["draws"]) == 2 and all(
                math.dist(draw["world_bounds"][bound], corner) < 1e-6 for draw in node["draws"]))
        # meshoptimizer may reorder triangles and rotate each index triple.
        if mirrored:
            points = [points[0], points[2], points[1]]
        check(name + " baked positions normals and winding", any(
            all(math.dist(row[:3], points[(i + shift) % 3]) < 1e-5 and math.dist(row[3:6], unit) < 1e-6
                for i, row in enumerate(vertices[j] for j in indices[start:start+3]))
            for start in (0, 3) for shift in range(3)))


def check_cutouts(check, instance, directory, pixels):
    files = set()
    for name, cutoff, threshold, alphas in (("fixture.paint", .48, 153, (153, 91, 153)),
                                            ("fixture.leaf", .002, 1, (1, 0, 1))):
        material = instance["materials"][name]
        check(name + " runtime MASK binding", material["alpha_mode"] == "MASK"
              and material["alpha_cutoff"] == cutoff and material["base_color"][3] == .8)
        path = directory / material["textures"]["baseColorTexture"]["file"]
        files.add(path)
        data = path.read_bytes()
        check(name + " LTEX v1 and authored RGBA", len(data) == 61 and
              struct.unpack_from("<4sHHIIB", data) == (b"LTEX", 1, 3, 4, 2, 4) and data[17:49] == pixels)
        # Threshold = ceil(255 * cutoff / .8). At 1x1 ties prefer coverage.
        check(name + " coverage at every mip", [
            sum(alpha >= threshold for alpha in mip[3::4])
            for mip in (data[17:49], data[49:57], data[57:])
        ] == [4, 1, 1])
        # Pin the complete filtered payload across platforms, including the tie at 1x1.
        check(name + " filtered RGBA bytes",
              data[49:] == b"".join(bytes((20, 100, 40, a)) for a in alphas))
    check("one embedded image with two effective cutoffs has distinct mip chains", len(files) == 2)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("service", "toolchain", "consumer", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--windows-junction", action="store_true",
                        help="Require real NTFS junction creation and installed consumer refusal.")
    args = parser.parse_args()
    if args.windows_junction and os.name != "nt":
        parser.error("--windows-junction requires an actual Windows Python host")
    for name in ("service", "toolchain", "consumer", "output"):
        setattr(args, name, getattr(args, name).resolve())
    args.output.mkdir(parents=True, exist_ok=False)
    project = args.output / "project with spaces"
    project.mkdir()
    source = Path(__file__).resolve().parents[2]
    fixture_dir = source / "tools/blender/authoring/service/tests"
    sys.path.insert(0, str(fixture_dir))
    from prefab_fixture import fixture, png
    sys.path.insert(0, str(args.service))
    from luminumbra_author.prefab import encode_glb

    toolchain = json.loads(args.toolchain.read_text(encoding="utf-8"))
    inputs = {"consumer": sha(args.consumer), "service": sha(args.service),
              "toolchain_manifest": sha(args.toolchain), "fixture": sha(fixture_dir / "prefab_fixture.py")}
    for name, digest in toolchain["files"].items():
        if sha(args.toolchain.parent / name) != digest:
            raise AssertionError("Installed toolchain pin mismatch: " + name)
        inputs["toolchain:" + name] = digest
    report = {"schema": "luminumbra.prefab.installed-acceptance.v1", "inputs": inputs,
              "engine_rendered": False, "checks": [], "commands": [], "passed": False}

    def save():
        (args.output / "receipt.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    def check(name, condition):
        report["checks"].append({"name": name, "passed": bool(condition)})
        save()
        if not condition:
            raise AssertionError(name)

    def run(command, success=True, windows_command_line=None):
        if windows_command_line is not None and os.name != "nt":
            raise ValueError("Raw Windows command line requires Windows")
        result = subprocess.run(windows_command_line or [str(x) for x in command], cwd=args.output,
                                capture_output=True, text=True, timeout=120)
        index = len(report["commands"])
        log = args.output / f"command-{index}.log"
        log.write_text(result.stdout + result.stderr, encoding="utf-8")
        report["commands"].append({"argv": [str(x) for x in command],
                                   "exit_code": result.returncode, "log_sha256": sha(log),
                                   "windows_command_line": windows_command_line})
        check(f"command {index} {'succeeds' if success else 'refuses'}",
              result.returncode == 0 if success else result.returncode != 0)
        return result

    document, binary = fixture()

    def build(revision, refusal=None):
        (project / "prefab.glb").write_bytes(encode_glb(document, binary))
        sidecar = {"schema": "luminumbra.authoring.asset.v1", "profile": "glb-static-prefab-v1",
                   "asset_id": "fixture.prefab", "revision": revision, "source": "prefab.glb",
                   "dependencies": [], "exporter": {"id": "fixture.prefab.v1", "sha256": inputs["fixture"]}}
        (project / "asset.json").write_text(json.dumps(sidecar), encoding="utf-8")
        result = run([sys.executable, args.service, "--project", project, "--toolchain", args.toolchain,
                      "build", "asset.json", "--revision", str(revision)], success=refusal is None)
        if refusal:
            job = json.loads(result.stdout)["result"]
            check(refusal + " refused before compiling any parts", job["status"] == "failed"
                  and job["findings"][0]["rule_id"] == refusal and not job["engine_executed"]
                  and not job.get("compiled_parts") and not job.get("outputs"))
            return None
        pointer = json.loads((project / ".luminumbra-author/current.json").read_text(encoding="utf-8"))
        directory = project / ".luminumbra-author/generations" / pointer["job_id"]
        return directory

    def inspect(directory, success=True, manifest_pin=None, project_path=None):
        return run([args.consumer, "--project", project_path or project, "--generation", directory.name,
                    "--manifest-sha256", manifest_pin or sha(directory / "manifest.json"),
                    "--instance", "placed.fixture", "--placement",
                    "[1,0,0,0,0,1,0,0,0,0,1,0,100,200,300,1]"], success)

    first = build(1)
    first_pin = sha(first / "manifest.json")
    initial = json.loads(inspect(first).stdout)
    (args.output / "first-instance.json").write_text(json.dumps(initial, indent=2) + "\n", encoding="utf-8")
    nodes = {node["id"]: node for node in initial["nodes"]}
    check("actual registry preserves node IDs and hierarchy", set(nodes) ==
          {"fixture.root", "fixture.first", "fixture.second"} and
          nodes["fixture.first"]["parent"] == nodes["fixture.second"]["parent"] == "fixture.root")
    check("parent and caller transforms compose once", nodes["fixture.first"]["world_matrix"][12:15] ==
          [111, 202, 303] and nodes["fixture.second"]["world_matrix"][12:15] == [110, 202, 303])
    check("mirrored instance retains winding and normal transform", nodes["fixture.second"]["reverse_front_face"] and
          nodes["fixture.second"]["normal_matrix"] == [-1, 0, 0, 0, .5, 0, 0, 0, 1])
    check("instances share two compiled primitive bindings", nodes["fixture.first"]["mesh"] ==
          nodes["fixture.second"]["mesh"] == "fixture.mesh" and len(initial["meshes"]) == 2 and
          len(nodes["fixture.first"]["draws"]) == len(nodes["fixture.second"]["draws"]) == 2)
    descriptor = json.loads((first / "prefab.json").read_text(encoding="utf-8"))
    check("all exact authored material and texture bindings survive", initial["materials"] == descriptor["materials"])
    check("headless inspection refuses to claim renderer qualification", initial["renderer_qualified"] is False)
    if args.windows_junction:
        junction_project = args.output / "junction project"
        junction = junction_project / ".luminumbra-author/generations" / first.name
        junction.parent.mkdir(parents=True)
        # cmd's builtin mklink requires a command string. Reject all shell expansion
        # characters before quoting these owned paths; no user command is accepted.
        command_host = Path(os.environ["SystemRoot"]) / "System32/cmd.exe"
        for path in (junction, first, command_host):
            if any(char in str(path) for char in '\"&|<>^%!()\r\n'):
                raise ValueError("Junction qualification path contains a shell metacharacter")
        report["inputs"]["junction_command_host"] = sha(command_host)
        # Supply CMD's exact command line, avoiding Python's CRT quoting rules
        # (CMD does not interpret backslash-escaped quotes like a CRT program).
        body = f'mklink /J "{junction}" "{first}"'
        run([command_host, "/d", "/s", "/c", body],
            windows_command_line=f'"{command_host}" /d /s /c "{body}"')
        try:
            metadata = junction.lstat()
            check("actual NTFS directory junction exists", bool(metadata.st_file_attributes &
                  stat.FILE_ATTRIBUTE_REPARSE_POINT) and metadata.st_reparse_tag == stat.IO_REPARSE_TAG_MOUNT_POINT)
            refusal = inspect(first, success=False, manifest_pin=first_pin, project_path=junction_project)
            check("installed Windows consumer refuses actual generation junction",
                  not refusal.stdout and "symlink or reparse point" in refusal.stderr)
        finally:
            # Remove only the junction entry, retaining every original generation byte.
            junction.rmdir()
    document["nodes"][1]["translation"][0] = 5
    second = build(2)
    updated = json.loads(inspect(second).stdout)
    updated_nodes = {node["id"]: node for node in updated["nodes"]}
    check("new generation preserves identities with edited placement", set(nodes) == set(updated_nodes) and
          updated_nodes["fixture.first"]["world_matrix"][12:15] == [115, 202, 303])
    retained = json.loads(inspect(first, manifest_pin=first_pin).stdout)
    check("explicit original generation ignores changed current pointer", retained == initial)
    manifest = json.loads((second / "manifest.json").read_text(encoding="utf-8"))
    mesh_name = next(name for name in manifest["outputs"] if name.endswith(".lmesh"))
    with (second / mesh_name).open("r+b") as stream:
        stream.seek(28)
        stream.write(b"\xff\xff\xff\x7f")
    refusal = inspect(second, success=False)
    check("corrupt compiled generation refuses with no partial instance report",
          not refusal.stdout and "hash or byte count mismatch" in refusal.stderr)
    check("old generation still loads after another generation is corrupted",
          json.loads(inspect(first, manifest_pin=first_pin).stdout) == initial)

    pixels = bytes((20, 100, 40, 180, 20, 100, 40, 0)) * 4
    document, binary = fixture(color=png(4, 2, pixels))
    root, ordinary, mirrored = document["nodes"]
    root.update(rotation=[.5, .5, .5, .5], scale=[2, 3, 4])
    ordinary["translation"][0] = 5
    del mirrored["scale"]
    mirrored["matrix"] = [-1, 0, 0, 0, 0, .6, .8, 0, 0, -.8, .6, 0, 0, 0, 0, 1]
    paint, leaf = document["materials"]
    leaf["alphaCutoff"] = .002
    paint.update(alphaMode="MASK", alphaCutoff=.48, pbrMetallicRoughness=leaf["pbrMetallicRoughness"])
    third = build(3)
    placed = json.loads(inspect(third).stdout)
    baked = args.output / "baked.lmesh"
    run([args.toolchain.parent / toolchain["processor"], project / "prefab.glb", baked, "--primitive", "1"])
    check_placement(check, placed, baked)
    check_cutouts(check, placed, third, pixels)
    repeated = build(3)
    members = {path.name: sha(path) for path in third.iterdir() if path.name != "manifest.json"}
    check("repeated compilation preserves every member byte", members ==
          {path.name: sha(path) for path in repeated.iterdir() if path.name != "manifest.json"})
    report.update(placed_members=members, baked_sha256=sha(baked),
                  placed_manifest_sha256=sha(third / "manifest.json"), placed_generation=third.name)

    state = project / ".luminumbra-author"
    pointer = (state / "current.json").read_bytes()
    generations = set((state / "generations").iterdir())
    mirrored["matrix"][4] = .25
    build(4, "prefab.shear")
    mirrored["matrix"][4] = 0
    document["accessors"][0]["byteOffset"] = 4
    build(5, "prefab.accessor")
    del document["accessors"][0]["byteOffset"]
    del document["buffers"]
    build(6, "prefab.buffer")
    check("invalid sources publish no generation", pointer == (state / "current.json").read_bytes()
          and generations == set((state / "generations").iterdir()))
    check("consumer and service binaries remain unchanged",
          sha(args.consumer) == inputs["consumer"] and sha(args.service) == inputs["service"])
    check("compiler dependencies remain pinned", all(sha(args.toolchain.parent / name) == digest
          for name, digest in toolchain["files"].items()))
    report.update(passed=True, first_generation=first.name, first_manifest_sha256=first_pin)
    save()
    print(json.dumps({"passed": True, "checks": len(report["checks"]), "receipt": str(args.output / "receipt.json")}))


if __name__ == "__main__":
    main()
