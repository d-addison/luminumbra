"""Run the engine-only headless host against its own content and refuse game content.

Usage: test_engine_headless.py <luminumbra_engine_headless>
"""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CONTENT = ROOT / "src/luminumbra_engine_host/content"


def main(host, content=CONTENT):
    with tempfile.TemporaryDirectory(prefix="engine-headless-") as directory:
        data = Path(directory) / "data"
        shutil.copytree(content, data)

        def line(result):  # log lines carry timestamps
            assert result.returncode == 0, result.stderr
            found = re.findall(r"^engine-only ok preset=\S+ chunks=9 ticks=\d+ terrain=[0-9a-f]{16} "
                               r"wind=\S+ weather=\S+$", result.stdout, re.M)
            assert len(found) == 1, result.stdout
            return found[0]

        def run(ticks, *extra):
            # The working directory holds nothing, so a hidden dependency on game files fails.
            return subprocess.run([host, str(data), str(data / "presets/plain.json"), ticks, *extra],
                                  cwd=directory, capture_output=True, text=True, timeout=120)

        first, second, longer = line(run("60")), line(run("60")), line(run("61"))
        assert first == second, first + "\n" + second
        field = re.compile(r"weather=\S+|wind=\S+")
        assert field.findall(longer) != field.findall(first), "ticks do not reach the services"

        # A game package is optional. A valid one changes the reported settings and nothing else
        # here; an unknown name is refused before anything starts.
        package = Path(directory) / "game.json"
        hashes = []
        for rate in (0.25, 0.5):
            package.write_text('{"sim":{"plant_growth":{"params":{"mutation_rate":%s}}}}' % rate,
                               encoding="utf-8")
            packaged = run("60", str(package))
            assert packaged.returncode == 0, packaged.stderr
            found = re.findall(re.escape(first) + r" config=(\S+)", packaged.stdout)
            assert len(found) == 1, packaged.stdout
            hashes += found
        assert hashes[0] != hashes[1], "the game package does not reach the settings"
        package.write_text('{"sim":{"no_such_system":{"enabled":true}}}', encoding="utf-8")
        refused = run("60", str(package))
        assert refused.returncode == 2 and "no_such_system" in refused.stderr, refused.stderr

        species = data / "common/creatures/species"
        species.mkdir(parents=True)
        (species / "deer.json").write_text("{}", encoding="utf-8")
        refused = run("60")
        assert refused.returncode == 2 and "cannot load creature species" in refused.stderr, refused.stderr
        return first


if __name__ == "__main__":
    main(str(Path(sys.argv[1]).resolve()))
