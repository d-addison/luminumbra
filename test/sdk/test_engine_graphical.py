"""Start the full renderer from the engine-only graphical host and check that it draws.

Usage: test_engine_graphical.py <luminumbra_engine_graphical> [xvfb-run]
"""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CONTENT = ROOT / "src/luminumbra_engine_host/content"
# Everything the renderer reads that is not a shader. Nothing here is game content.
RENDER_DATA = ("data/common/materials.json", "data/common/physical_materials.json")
SIZE = (320, 180)


def pixels(path):
    header, body = f"P6\n{SIZE[0]} {SIZE[1]}\n255\n".encode(), path.read_bytes()
    assert body.startswith(header) and len(body) == len(header) + SIZE[0] * SIZE[1] * 3, f"bad image: {path}"
    return body[len(header):]


def changed(before, after, rows, threshold=8):
    """Share of pixels in these rows whose colour moved by more than the threshold."""
    width = SIZE[0] * 3
    count = sum(any(abs(before[i + c] - after[i + c]) > threshold for c in range(3))
                for row in rows for i in range(row * width, (row + 1) * width, 3))
    return count / (len(rows) * SIZE[0])


def main(host, xvfb=None):
    with tempfile.TemporaryDirectory(prefix="engine-graphical-") as directory:
        root, output = Path(directory) / "root", Path(directory) / "out"
        shutil.copytree(CONTENT, root)
        shutil.copytree(ROOT / "res/shaders", root / "res/shaders")
        for name in RENDER_DATA:
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, root / name)
        output.mkdir()
        display = [xvfb, "-a", "-s", "-screen 0 640x480x24 -noreset"] if xvfb else []
        # Another working directory, so a hidden dependency on game files fails.
        run = subprocess.run([*display, host, str(root), str(root / "presets/plain.json"), str(output)],
                             cwd=directory, capture_output=True, text=True, timeout=240)
        assert run.returncode == 0, run.stdout[-4000:] + run.stderr[-4000:]
        assert re.search(r"^engine-graphical ok preset=\S+ frames=\d+ uploads=[1-9]\d*$", run.stdout, re.M), run.stdout
        empty, terrain = pixels(output / "empty.ppm"), pixels(output / "terrain.ppm")
        # The camera looks down, so terrain must cover the bottom third of the frame.
        share = changed(empty, terrain, range(SIZE[1] * 2 // 3, SIZE[1]))
        assert share > 0.9, f"terrain changed only {share:.0%} of the lower frame"
        print(f"terrain changed {share:.0%} of the lower frame")


if __name__ == "__main__":
    # A still image must not pass as terrain.
    still = bytes(SIZE[0] * SIZE[1] * 3)
    assert changed(still, still, range(SIZE[1])) == 0
    main(str(Path(sys.argv[1]).resolve()), *sys.argv[2:3])
