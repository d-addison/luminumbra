#!/usr/bin/env python3
"""Cap raw OpenGL call sites outside the client GL backend, including inline code."""
import argparse
from pathlib import Path
import re
import runpy
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[2]
BASELINE = "tools/ci/raw_gl_baseline.txt"
SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inc", ".inl",
            ".ipp", ".tpp", ".ixx", ".mm"}
# Handle C++ raw strings, comments, character literals and digit separators.
cpp_mask = runpy.run_path(str(Path(__file__).with_name("validate_public_tree.py")))["cpp_mask"]
ENTRY = r"\b(?:glad_)?gl[A-Z]\w*"
CALL = re.compile(ENTRY + r"\s*\(|\bAttributedGl\s*::\s*(?:CreateProgram|DeleteProgram|UseProgram|Submit)"
                  r"\s*\(\s*" + ENTRY + r"\b")


def count_calls(source: str) -> int:
    if "gl" not in source and "\\\n" not in source:
        return 0
    code = cpp_mask(source).replace("\\\n", "")
    return len(CALL.findall(code))


def census(root: Path) -> dict[Path, int]:
    client = root / "src/luminumbra_client"
    backend = client / "rendering/rhi/gl"
    counts = {}
    for path in client.rglob("*"):
        if path.suffix.lower() in SUFFIXES and backend not in path.parents:
            counts[path.relative_to(client)] = count_calls(path.read_text(encoding="utf-8"))
    if not counts:
        raise ValueError("no client sources found")
    return counts


def previous_limit(root: Path, base_ref: str | None) -> int | None:
    # Source archives can enforce the recorded ceiling without repository history.
    # Check both a local edit and the last committed change when history is present.
    if not base_ref and not (root / ".git").exists():
        return None

    def git(*args):
        return subprocess.check_output(["git", *args], cwd=root, text=True).strip()

    if base_ref:
        return int(git("show", "--end-of-options", f"{base_ref}:{BASELINE}"))
    revisions = git("log", "-2", "--format=%H", "--", BASELINE).splitlines()
    return min((int(git("show", f"{rev}:{BASELINE}")) for rev in revisions), default=None)


def violation(actual: int, limit: int, previous: int | None) -> str:
    if previous is not None and limit > previous:
        return f"baseline increase refused ({limit} > {previous})"
    if actual > limit:
        return f"raw GL calls outside rendering/rhi/gl increased ({actual} > {limit})"
    if actual < limit:
        return f"lower {BASELINE} to {actual} to lock in the reduction"
    return ""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--base-ref", help="also enforce the ceiling at this integration base")
    parser.add_argument("--report", action="store_true")
    args = parser.parse_args()
    try:
        counts = census(args.root)
        total = sum(counts.values())
        limit = int((args.root / BASELINE).read_text(encoding="utf-8"))
        problem = violation(total, limit, previous_limit(args.root, args.base_ref))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"raw GL gate could not run: {error}", file=sys.stderr)
        return 2
    if args.report:
        for path, count in sorted(counts.items(), key=lambda item: (-item[1], item[0])):
            if count:
                print(f"{count:5} {path.as_posix()}")
        print(f"{total} calls in {sum(bool(n) for n in counts.values())} files")
    if problem:
        print(problem, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
