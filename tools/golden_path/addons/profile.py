"""The project profile of this repository: facts read from its own files, each with the file it
came from. Nothing is written from memory; a fact the files do not give is listed as unknown.

The core only knows the document shape (`entries` and `unknown`) and calls `build` and
`verify`; every reader below belongs to this project."""

import json
import re
from pathlib import Path

PRESETS = "CMakePresets.json"
SHADERS = "res/shaders"
INCLUDE = "include/luminumbra"
SCHEMAS = "docs/schemas"
BLENDER = "tools/blender"
TESTS = "test/CMakeLists.txt"
CODE_RULES = (".clang-format", ".clang-tidy", ".editorconfig", "CONTRIBUTING.md")
SHADER_KINDS = {".glsl": "glsl", ".vert": "glsl", ".frag": "glsl", ".comp": "glsl",
                ".geom": "glsl", ".hlsl": "hlsl", ".slang": "slang", ".wgsl": "wgsl"}


def text(root, name):
    path = Path(root) / name
    return path.read_text(encoding="utf-8", errors="replace") if path.is_file() else None


def files(root, folder, pattern):
    base = Path(root) / folder
    return sorted(path.relative_to(root).as_posix() for path in base.glob(pattern)) if base.is_dir() else []


def presets(root):
    raw = text(root, PRESETS)
    if raw is None:
        return None
    data = json.loads(raw)
    kinds = dict(configure="configurePresets", build="buildPresets", test="testPresets")
    value = {kind: [row["name"] for row in data.get(key, []) if not row.get("hidden")]
             for kind, key in kinds.items()}
    return value, [PRESETS]


def language_standard(root):
    raw = text(root, "CMakeLists.txt")
    found = re.search(r"set\(CMAKE_CXX_STANDARD\s+(\d+)\)", raw or "")
    return (f"c++{found.group(1)}", ["CMakeLists.txt"]) if found else None


def compilers(root):
    seen, where = set(), []
    for name in files(root, ".github/workflows", "*.yml"):
        found = {match.group(0).lower() for match in re.finditer(
            r"\b(?:clang\+\+|clang|gcc|g\+\+)-\d+\b|\bMSVC\b|\bUCRT64\b", text(root, name))}
        if found:
            seen |= found
            where.append(name)
    return (sorted(seen), where) if seen else None


def shader_languages(root):
    kinds = {SHADER_KINDS[Path(name).suffix] for name in files(root, SHADERS, "*")
             if Path(name).suffix in SHADER_KINDS}
    return (sorted(kinds), [SHADERS]) if kinds else None


def public_headers(root):
    base = Path(root) / INCLUDE
    if not base.is_dir():
        return None
    value = {}
    for folder in sorted(path for path in base.iterdir() if path.is_dir()):
        value[folder.name] = sorted(path.relative_to(root).as_posix() for path in folder.rglob("*.h"))
    return value, [INCLUDE]


def file_schemas(root):
    found = files(root, SCHEMAS, "*.schema.json") + files(root, BLENDER, "*.schema.json")
    return (found, [SCHEMAS, BLENDER]) if found else None


def blender(root):
    raw = text(root, f"{BLENDER}/qualify_exports.py")
    found = re.search(r"^QUALIFIED_VERSIONS\s*=\s*\(([^)]*)\)", raw or "", re.M)
    if not found:
        return None
    versions = re.findall(r'"([^"]+)"', found.group(1))
    helpers = [name for name in files(root, BLENDER, "*.py")
               if not Path(name).name.startswith("test_")]
    return dict(qualified_versions=versions, helper_scripts=helpers), [
        f"{BLENDER}/qualify_exports.py", BLENDER]


def tests(root):
    raw = text(root, TESTS)
    listed = re.findall(r"^\s*add_test\(NAME\s+(\S+)", raw or "", re.M)
    given = presets(root)
    if not listed or given is None:
        return None
    run = [f"ctest --preset {name}" for name in given[0]["test"]]
    return dict(registered=len(listed), commands=run), [TESTS, PRESETS]


def limits(root):
    clang = re.search(r"^ColumnLimit:\s*(\d+)", text(root, ".clang-format") or "", re.M)
    floor = re.search(r"Python (\d+\.\d+) or newer", text(root, "docs/development.md") or "")
    cmake = re.search(r"cmake_minimum_required\(VERSION\s+([\d.]+)", text(root, "CMakeLists.txt") or "")
    value, where = {}, []
    for key, found, source in (("column_limit", clang, ".clang-format"),
                               ("python_floor", floor, "docs/development.md"),
                               ("cmake_minimum", cmake, "CMakeLists.txt")):
        if found:
            value[key] = int(found.group(1)) if key == "column_limit" else found.group(1)
            where.append(source)
    return (value, where) if value else None


def code_rules(root):
    given = [name for name in CODE_RULES if (Path(root) / name).is_file()]
    checks = [name for name in files(root, "tools/ci", "check_*.py")]
    return (dict(files=given, checks=checks), given + ["tools/ci"]) if given or checks else None


READERS = dict(
    cmake_presets=presets, language_standard=language_standard, compilers=compilers,
    shader_languages=shader_languages, public_headers=public_headers, file_schemas=file_schemas,
    blender=blender, tests=tests, limits=limits, code_rules=code_rules)


def build(root):
    """Every reader's answer with its source files; what no file gives is listed as unknown."""
    entries, unknown = {}, []
    for name, reader in READERS.items():
        found = reader(root)
        if found is None:
            unknown.append(name)
        else:
            entries[name] = dict(value=found[0], source=found[1])
    return dict(entries=entries, unknown=unknown)


def reads(doc):
    """Every file or folder which a delivered profile names as a source."""
    return sorted({item for entry in doc["entries"].values() for item in entry["source"]})


def verify(root, doc):
    """Refuse a profile which names no source, a missing file, an invented or stale value."""
    entries, unknown = doc.get("entries"), doc.get("unknown")
    if not isinstance(entries, dict) or not isinstance(unknown, list):
        raise ValueError("a profile has entries and a list of unknown names")
    if set(entries) | set(unknown) != set(READERS) or set(entries) & set(unknown):
        raise ValueError("every profile name is either an entry or unknown: "
                         + ", ".join(sorted(set(READERS) ^ (set(entries) | set(unknown)))))
    for name, entry in entries.items():
        sources = entry.get("source") if isinstance(entry, dict) else None
        if not (isinstance(sources, list) and sources
                and all(isinstance(item, str) and (Path(root) / item).exists() for item in sources)):
            raise ValueError(f"{name} must name the files it came from")
        found = READERS[name](root)
        if found is None or entry.get("value") != found[0] or sources != found[1]:
            raise ValueError(f"{name} does not match what the files say now")
    for name in unknown:
        if READERS[name](root) is not None:
            raise ValueError(f"{name} is listed as unknown but the files give it")
    return len(entries) + len(unknown)
