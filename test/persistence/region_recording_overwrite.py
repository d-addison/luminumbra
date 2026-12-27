"""Exercise enabled-to-disabled overwrite through the shipping recorder/player."""

import argparse
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/qualify"))
from native_regions import parse_lrec_header  # noqa: E402


def check_header_reader(raw, server):
    """The release tools read the header that this server writes, and refuse a cut one."""
    header = parse_lrec_header(raw)
    identity = json.loads(subprocess.run([str(server), "--version-json"], check=True, text=True,
                                         stdout=subprocess.PIPE, timeout=HANG_GUARD_SECONDS).stdout)
    assert (header["preset"], header["engine_version"]) == ("flat_lands", identity["version"]), header
    assert header["packages"], "the shipped world modules are missing from the header"
    boot = header["authority_boot"]
    assert boot["system_config_identity"] == header["system_config_identity"], header
    assert boot["authority_rules_revision"] > 0, header
    boot_start = raw.index(b"AUBD")
    length = struct.unpack_from("<I", raw, boot_start - 4)[0]
    end = boot_start + length
    assert end < len(raw), "expected records after the descriptor"
    assert parse_lrec_header(raw[:end]) == header
    # Keep the records intact so an oversized descriptor can borrow a real record byte.
    gates_end = 49 + len(boot["system_config_identity"].encode("utf-8"))
    for declared in (gates_end, length - 1, length + 1):
        damaged = bytearray(raw)
        struct.pack_into("<I", damaged, boot_start - 4, declared)
        try:
            parse_lrec_header(bytes(damaged))
        except ValueError:
            continue
        raise AssertionError(f"accepted a boot descriptor claiming {declared} bytes")
    for size in range(end):
        try:
            parse_lrec_header(raw[:size])
        except ValueError:
            continue
        raise AssertionError(f"accepted a header cut to {size} bytes")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--source", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="region-recording-overwrite-") as directory:
        root = Path(directory)
        shutil.copytree(args.source / "data/common", root / "data/common")
        shutil.copytree(args.source / "worlds/atlas/presets", root / "worlds/atlas/presets")
        systems_path = root / "data/common/systems.json"
        systems = json.loads(systems_path.read_text(encoding="utf-8-sig"))
        recording = root / "overwrite.lrec"
        companion = Path(str(recording) + ".regions.json")

        def run(*options, refusal=None):
            # Bound the ongoing wanted set too: --radius only bounds boot's
            # initial horizon, after which streaming otherwise fills 4,459 chunks.
            # Both shipping record/replay paths still verify the tick-30 checkpoint.
            command = [str(args.server), "--root", str(root), "--radius", "1",
                       "--collision-radius", "1", "--test-streaming-radius-cap", "1",
                       "--preset", "flat_lands", *map(str, options)]
            start = time.monotonic()
            result = subprocess.run(command, cwd=root, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    timeout=HANG_GUARD_SECONDS)
            print(result.stdout, flush=True)
            print(f"Subprocess {options[0]}: {time.monotonic() - start:.2f}s", flush=True)
            if refusal:
                assert result.returncode != 0, f"{options[0]} reported success"
                assert refusal in result.stdout
            else:
                assert result.returncode == 0, command
            return result.stdout

        def files():
            return {path: path.read_bytes() for path in sorted(root.rglob("*"))
                    if path.is_file() and "logs" not in path.relative_to(root).parts}

        systems["sim"]["active_regions"] = {"enabled": True}
        systems_path.write_text(json.dumps(systems), encoding="utf-8")
        # Playback requires a final checkpoint (one every 30 ticks).
        run("--record", recording, "--ticks", "30")
        assert companion.is_file()
        assert len(json.loads(companion.read_text(encoding="utf-8"))["ticks"]) == 30
        enabled_bytes = recording.read_bytes()
        check_header_reader(enabled_bytes, args.server)
        run("--replay", recording)

        systems["sim"]["active_regions"] = {"enabled": False}
        systems_path.write_text(json.dumps(systems), encoding="utf-8")
        run("--record", recording, "--ticks", "30")
        assert recording.read_bytes() != enabled_bytes
        check_header_reader(recording.read_bytes(), args.server)
        assert not companion.exists(), "disabled recording retained enabled companion"
        run("--replay", recording)

        # Other chests would let the same actions end in another way.
        chests = root / "data/common/items/containers.json"
        shipped = chests.read_text(encoding="utf-8")
        assert '"max_mass_g": 60000' in shipped
        chests.write_text(shipped.replace('"max_mass_g": 60000', '"max_mass_g": 59000', 1),
                          encoding="utf-8")
        before = files()
        run("--replay", recording, refusal="is not the version that the recording was made with")
        assert files() == before, "a refused replay left files behind"
        chests.write_text(shipped, encoding="utf-8")

        # A missing script package is refused before a world exists.
        scripted = root / "scripted.lrec"
        run("--record", scripted, "--ticks", "30", "--packages",
            args.source / "test/fixtures/script_packages")
        before = files()
        output = run("--replay", scripted, refusal="The recording needs package 'test.breeze'")
        assert "World created" not in output, "the world started before the refusal"
        assert files() == before, "a refused replay left files behind"

        # A nonempty directory fails removal even when run as root; no chmod or
        # filesystem timing assumptions are needed to exercise the error path.
        companion.mkdir()
        (companion / "keep").write_text("unrelated file", encoding="utf-8")
        run("--record", recording, "--ticks", "1",
            refusal="cannot remove stale region schedule trace")
        assert (companion / "keep").read_text(encoding="utf-8") == "unrelated file"
    print("Enabled/disabled replay overwrite and failed removal: PASS")


if __name__ == "__main__":
    main()
