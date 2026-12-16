#!/usr/bin/env python3
"""Compile and link the desktop OpenGL shader inventory without a GL context.

Shader.cpp expands quoted includes before ShaderSource.cpp injects defines.
The compute loaders in FoliagePass, FroxelPass and LuminanceMeterPass read raw
sources, without includes or defines. Initial load and reload use the same
permutations. RenderSmokeTest's native inventory is not recursive and recognizes
.compute rather than .comp; this inventory deliberately covers both suffixes.

shader_programs.json is the reviewed contract: stage files, include edges,
exceptions, the program table mirroring PipelineProgramSpecs and
AllPassShaderLayouts, the define variants each program is built with, and byte
fixtures for the loader and define injection. Every (file, variant) tuple the
runtime can build is compiled here, a variant's defines reach every
non-geometry stage of its program, and the native RenderSmokeTest and
ShaderSource tests replay the same manifest.

glslang runs in desktop GLSL validation mode, using the source #version (450
core for the engine's OpenGL 4.5 context). Do not use -V or -G: SPIR-V generation
imposes different binding/location rules on otherwise valid OpenGL sources.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
import os
from pathlib import Path, PurePosixPath
import posixpath
import re
import stat
import subprocess
import sys
import tempfile


# The reviewed inventory, program table and variant matrix live in the manifest.
# Additions, deletions and unknown extensions require a manifest review.
MANIFEST_PATH = Path(__file__).resolve().with_name("shader_programs.json")
MANIFEST_SCHEMA = "luminumbra.shader_programs.v1"
STAGES = ("vert", "frag", "comp", "geom")
PLACEMENTS = ("after_version", "after_first_line")
# Bounds cover the whole scan and expanded output, including repeated includes.
MAX_ENTRIES = 256
MAX_SOURCE_BYTES = 1024 * 1024
MAX_EXPANDED_BYTES = 8 * MAX_SOURCE_BYTES
MAX_INCLUDE_DEPTH = 32
REPO_ROOT = Path(__file__).resolve().parents[2]


class ShaderError(ValueError):
    """Inventory, preprocessing or compiler refusal."""


@dataclass(frozen=True)
class Source:
    text: str
    locations: tuple[tuple[str, int], ...]


@dataclass(frozen=True)
class Unit:
    name: str
    stage: str
    defines: tuple[str, ...]
    source: Source
    variant: str = ""


@dataclass(frozen=True)
class Program:
    name: str
    units: tuple[Unit, ...]
    variant: str = ""


@dataclass(frozen=True)
class Variant:
    """One runtime define list: the order is the order Shader receives it."""
    name: str
    defines: tuple[str, ...]
    origin: str
    fragment_defines: tuple[str, ...] = ()
    wrapper: bool = False
    placement: str = "after_version"


@dataclass(frozen=True)
class ProgramSpec:
    name: str
    stages: tuple[str, ...]
    registered: bool
    layouts: tuple[str, ...]
    variants: tuple[str, ...]


@dataclass(frozen=True)
class Fixture:
    name: str
    stage: str
    variant: str
    entry: str
    files: dict[str, str]
    pre: str
    final: str
    lines: int


@dataclass(frozen=True)
class Manifest:
    stage_files: dict[str, tuple[str, ...]]
    includes: frozenset[str]
    edges: dict[str, tuple[str, ...]]
    exceptions: dict[str, str]
    variants: dict[str, Variant]
    programs: tuple[ProgramSpec, ...]
    wrapper_tail: str
    fixtures: tuple[Fixture, ...]


def read_source(path: Path) -> str:
    # Open once, reject devices/FIFOs before reading, and bound the actual read.
    flags = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOFOLLOW", 0)
    flags |= getattr(os, "O_BINARY", 0)
    descriptor = os.open(path, flags)
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_size > MAX_SOURCE_BYTES:
            raise ShaderError(f"{path}: not a regular shader within the source size bound")
        with os.fdopen(descriptor, "rb", closefd=False) as stream:
            data = stream.read(MAX_SOURCE_BYTES + 1)
    finally:
        os.close(descriptor)
    if len(data) > MAX_SOURCE_BYTES:
        raise ShaderError(f"{path}: source size bound exceeded")
    return data.decode("utf-8")


def _names(value, label: str) -> tuple[str, ...]:
    if (not isinstance(value, list) or not all(isinstance(item, str) and item for item in value)):
        raise ShaderError(f"manifest {label}: expected a list of non-empty strings")
    if len(set(value)) != len(value):
        raise ShaderError(f"manifest {label}: duplicate entries {sorted(item for item in value if value.count(item) > 1)}")
    return tuple(value)


def _keys(value, expected: set[str], label: str, optional: frozenset[str] = frozenset()) -> None:
    if not isinstance(value, dict):
        raise ShaderError(f"manifest {label}: expected an object")
    unknown = sorted(value.keys() - expected - optional)
    missing = sorted(expected - value.keys())
    if unknown or missing:
        raise ShaderError(f"manifest {label}: unknown keys={unknown}, missing keys={missing}")


def manifest_from_dict(data) -> Manifest:
    """Validate the program manifest; every refusal names the offending entry."""
    _keys(data, {"schema", "stage_files", "includes", "include_edges", "exceptions", "wrapper_tail",
                 "variants", "programs", "fixtures"}, "root")
    if data["schema"] != MANIFEST_SCHEMA:
        raise ShaderError(f"manifest schema must be {MANIFEST_SCHEMA}")
    _keys(data["stage_files"], set(STAGES), "stage_files")
    stage_files = {stage: _names(data["stage_files"][stage], f"stage_files.{stage}") for stage in STAGES}
    owners: dict[str, str] = {}
    for stage, names in stage_files.items():
        for name in names:
            if not name.endswith("." + stage):
                raise ShaderError(f"manifest stage_files.{stage}: {name} has the wrong stage suffix")
            if name in owners:
                raise ShaderError(f"manifest stage_files: duplicate shader file {name}")
            owners[name] = stage
    includes = _names(data["includes"], "includes")
    if set(includes) & owners.keys():
        raise ShaderError(f"manifest includes overlap stage files: {sorted(set(includes) & owners.keys())}")
    exceptions = {}
    if not isinstance(data["exceptions"], list):
        raise ShaderError("manifest exceptions: expected a list")
    for entry in data["exceptions"]:
        _keys(entry, {"file", "reason"}, "exceptions entry")
        name, reason = entry["file"], entry["reason"]
        if not isinstance(name, str) or not name or not isinstance(reason, str) or not reason.strip():
            raise ShaderError("manifest exceptions: every exception needs a file and a reason")
        if name in exceptions:
            raise ShaderError(f"manifest exceptions: duplicate exception {name}")
        if name in owners or name in includes:
            raise ShaderError(f"manifest exceptions: stale exception {name} is a consumed shader")
        exceptions[name] = reason
    if not isinstance(data["include_edges"], dict):
        raise ShaderError("manifest include_edges: expected an object")
    edges = {}
    for name, targets in data["include_edges"].items():
        targets = _names(targets, f"include_edges.{name}")
        if owners.get(name) == "comp" or (name not in owners and name not in includes):
            raise ShaderError(f"manifest include_edges: {name} cannot hold includes")
        if not set(targets) <= set(includes):
            raise ShaderError(f"manifest include_edges: {name} includes unknown files "
                              f"{sorted(set(targets) - set(includes))}")
        edges[name] = targets
    unreferenced = sorted(set(includes) - {target for targets in edges.values() for target in targets})
    if unreferenced:
        raise ShaderError(f"manifest includes: unlinked include files {unreferenced}")
    if not isinstance(data["wrapper_tail"], str):
        raise ShaderError("manifest wrapper_tail: expected a string")
    if not isinstance(data["variants"], dict):
        raise ShaderError("manifest variants: expected an object")
    variants = {}
    for name, entry in data["variants"].items():
        _keys(entry, {"defines", "origin"}, f"variants.{name}",
              frozenset({"fragment_defines", "wrapper", "placement"}))
        defines = _names(entry["defines"], f"variants.{name}.defines")
        extra = _names(entry.get("fragment_defines", []), f"variants.{name}.fragment_defines")
        placement = entry.get("placement", "after_version")
        wrapper = entry.get("wrapper", False)
        if (not defines or placement not in PLACEMENTS or not isinstance(wrapper, bool)
                or not isinstance(entry["origin"], str) or not entry["origin"]):
            raise ShaderError(f"manifest variants.{name}: invalid defines, placement, wrapper or origin")
        variants[name] = Variant(name, defines, entry["origin"], extra, wrapper, placement)
    if "" in variants:
        raise ShaderError("manifest variants: the empty name is the base permutation")
    if not isinstance(data["programs"], list):
        raise ShaderError("manifest programs: expected a list")
    programs = []
    layout_ids: set[str] = set()
    for entry in data["programs"]:
        _keys(entry, {"name", "stages", "registered", "layouts", "variants"}, "programs entry")
        name = entry["name"]
        if not isinstance(name, str) or not name or not isinstance(entry["registered"], bool):
            raise ShaderError("manifest programs: invalid name or registered flag")
        if any(program.name == name for program in programs):
            raise ShaderError(f"manifest programs: duplicate program {name}")
        stages = _names(entry["stages"], f"programs.{name}.stages")
        unknown = sorted(set(stages) - owners.keys())
        if unknown:
            raise ShaderError(f"{name}: manifest program names unknown shader files {unknown}")
        shape = tuple(owners[path] for path in stages)
        if shape not in (("vert", "frag"), ("vert", "frag", "geom"), ("comp",)):
            raise ShaderError(f"{name}: manifest program stages must be vert+frag[+geom] or one comp, got {shape}")
        program_variants = _names(entry["variants"], f"programs.{name}.variants")
        if set(program_variants) - variants.keys():
            raise ShaderError(f"{name}: manifest program uses unknown variants "
                              f"{sorted(set(program_variants) - variants.keys())}")
        if "geom" in shape and program_variants:
            raise ShaderError(f"{name}: geometry programs have no runtime define variants")
        if any(variants[variant].wrapper for variant in program_variants) and "frag" not in shape:
            raise ShaderError(f"{name}: wrapper variants need a fragment stage")
        layouts = _names(entry["layouts"], f"programs.{name}.layouts")
        if layout_ids & set(layouts):
            raise ShaderError(f"manifest programs: duplicate layout id {sorted(layout_ids & set(layouts))}")
        layout_ids |= set(layouts)
        if layouts and shape[:2] != ("vert", "frag"):
            raise ShaderError(f"{name}: only graphics programs have pass layouts")
        programs.append(ProgramSpec(name, stages, entry["registered"], layouts, program_variants))
    used_variants = {variant for program in programs for variant in program.variants}
    if variants.keys() - used_variants:
        raise ShaderError(f"manifest variants: stale variants with no program {sorted(variants.keys() - used_variants)}")
    used_files = {path for program in programs for path in program.stages}
    if owners.keys() - used_files:
        raise ShaderError(f"manifest stage_files: unlinked shader files {sorted(owners.keys() - used_files)}")
    fixtures = []
    if not isinstance(data["fixtures"], list):
        raise ShaderError("manifest fixtures: expected a list")
    for entry in data["fixtures"]:
        _keys(entry, {"name", "stage", "variant", "entry", "files", "pre", "final", "lines"}, "fixtures entry")
        files = entry["files"]
        if (not isinstance(files, dict) or not all(isinstance(key, str) and isinstance(value, str)
                                                    for key, value in files.items())
                or entry["entry"] not in files or entry["stage"] not in STAGES
                or (entry["variant"] and entry["variant"] not in variants)
                or not all(isinstance(entry[key], str) for key in ("name", "pre", "final"))
                or not isinstance(entry["lines"], int)):
            raise ShaderError(f"manifest fixture {entry.get('name')}: malformed")
        if any(fixture.name == entry["name"] for fixture in fixtures):
            raise ShaderError(f"manifest fixtures: duplicate fixture {entry['name']}")
        fixtures.append(Fixture(entry["name"], entry["stage"], entry["variant"], entry["entry"], files,
                                entry["pre"], entry["final"], entry["lines"]))
    return Manifest(stage_files, frozenset(includes), edges, exceptions, variants, tuple(programs),
                    data["wrapper_tail"], tuple(fixtures))


def load_manifest(path: Path | None = None) -> Manifest:
    try:
        return manifest_from_dict(json.loads(read_source(path or MANIFEST_PATH)))
    except json.JSONDecodeError as error:
        raise ShaderError(f"{path or MANIFEST_PATH}: invalid JSON: {error}") from error


def variant_keys(manifest: Manifest) -> list[tuple[str, str]]:
    """Every (shader file, variant) pair a program needs, in stable order."""
    order = {"": 0, **{name: number for number, name in enumerate(manifest.variants, 1)}}
    keys = {(path, variant) for program in manifest.programs
            for variant in ("", *program.variants) for path in program.stages}
    stage = {path: kind for kind, names in manifest.stage_files.items() for path in names}
    return sorted(keys, key=lambda key: (STAGES.index(stage[key[0]]), key[0], order[key[1]]))


def variant_files(manifest: Manifest, variant: str) -> frozenset[str]:
    return frozenset(path for program in manifest.programs if variant in program.variants
                     for path in program.stages)


MANIFEST = load_manifest()
# Compatibility views of the default manifest for callers that read the tables.
STAGE_FILES = {stage: list(names) for stage, names in MANIFEST.stage_files.items()}
INCLUDES = MANIFEST.includes
EXCLUDED = frozenset(MANIFEST.exceptions)
LADDER_DEFINES = MANIFEST.variants["ladder"].defines
DIAGNOSTIC_DEFINES = MANIFEST.variants["ids"].defines


def inventory(root: Path, manifest: Manifest | None = None) -> dict[str, str]:
    """Snapshot the reviewed inventory; no compiler runs on partial coverage."""
    manifest = manifest or MANIFEST
    expected = ({name for names in manifest.stage_files.values() for name in names}
                | manifest.includes | manifest.exceptions.keys())
    found = {}
    pending = [root]
    entries = 0
    while pending:
        directory = pending.pop()
        with os.scandir(directory) as children:
            scanned = []
            for child in children:
                entries += 1
                if entries > MAX_ENTRIES:
                    raise ShaderError("shader inventory entry bound exceeded")
                scanned.append(child)
            for child in sorted(scanned, key=lambda entry: entry.name):
                # lstat supplies Windows reparse metadata absent from DirEntry.stat.
                info = os.lstat(child.path)
                if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & 0x400:
                    raise ShaderError(f"{child.path}: shader redirections are not allowed")
                if stat.S_ISDIR(info.st_mode):
                    pending.append(Path(child.path))
                else:
                    name = Path(child.path).relative_to(root).as_posix()
                    found[name] = read_source(Path(child.path))
    unknown = sorted(found.keys() - expected)
    stale = sorted(manifest.exceptions.keys() - found.keys())
    missing = sorted(expected - found.keys() - set(stale))
    if unknown or missing or stale:
        raise ShaderError(f"shader inventory mismatch: uncovered={unknown}, missing={missing}, "
                          f"stale_exceptions={stale}")
    return dict(sorted(found.items()))


def lines(text: str) -> list[str]:
    """Match std::getline's physical LF lines without universal-newline changes."""
    return re.findall(r"[^\n]*\n|[^\n]+$", text)


def raw_source(name: str, text: str) -> Source:
    return Source(text, tuple((name, number) for number, _ in enumerate(lines(text), 1)))


def expand_source(name: str, sources: dict[str, str], used: set[str],
                  stack: tuple[str, ...] = (),
                  edges: dict[str, set[str]] | None = None) -> Source:
    if name in stack:
        raise ShaderError(f"{name}: cyclic shader include")
    if len(stack) >= MAX_INCLUDE_DEPTH:
        raise ShaderError(f"{name}: shader include depth bound exceeded")
    if name not in sources:
        raise ShaderError(f"{name}: cannot open shader source")
    used.add(name)
    output = []
    locations = []
    size = 0
    for number, line in enumerate(lines(sources[name]), 1):
        has_newline = line.endswith("\n")
        directive = line[:-1] if has_newline else line
        if has_newline and directive.endswith("\r"):
            directive = directive[:-1]
        if '#include "' not in directive:
            piece = Source(line, ((name, number),))
        else:
            match = re.fullmatch(r'#include "([^"\n]*)"', directive)
            if not match:
                raise ShaderError(f"{name}:{number}: malformed shader include")
            operand = match[1]
            # Includes only consume the already captured inventory, never open a
            # path supplied by GLSL. Refuse absolute/drive/escaping spellings.
            target = posixpath.normpath(posixpath.join(posixpath.dirname(name), operand))
            if (not operand or PurePosixPath(operand).is_absolute() or "\\" in operand
                    or ":" in operand or target == ".." or target.startswith("../")):
                raise ShaderError(f"{name}:{number}: shader include escapes root")
            if edges is not None:
                edges.setdefault(name, set()).add(target)
            piece = expand_source(target, sources, used, (*stack, name), edges)
            if has_newline and not piece.text.endswith("\n"):
                ending = "\r\n" if line.endswith("\r\n") else "\n"
                piece = Source(piece.text + ending, piece.locations or ((name, number),))
        size += len(piece.text.encode("utf-8"))
        if size > MAX_EXPANDED_BYTES:
            raise ShaderError(f"{name}: expanded shader size bound exceeded")
        output.append(piece.text)
        locations.extend(piece.locations)
    return Source("".join(output), tuple(locations))


def next_token(source: str, cursor: int) -> int:
    """ShaderSource.cpp's comment/string lexer, including whole trailing comments."""
    if source.startswith("/*", cursor):
        end = source.find("*/", cursor + 2)
        if end == -1:
            raise ShaderError(f"unterminated GLSL block comment at line {source.count(chr(10), 0, cursor) + 1}")
        return end + 2
    if source.startswith("//", cursor):
        end = source.find("\n", cursor + 2)
        return len(source) if end == -1 else end
    if source[cursor] == '"':
        cursor += 1
        while cursor < len(source):
            char = source[cursor]
            cursor += 1
            if char == '"':
                break
            if char == "\\" and cursor < len(source):
                cursor += 1
        return cursor
    return cursor + 1


def skip_trivia(source: str, cursor: int) -> int:
    while cursor < len(source):
        if source[cursor] in " \t\n\r\v\f":
            cursor += 1
        elif source.startswith(("//", "/*"), cursor):
            cursor = next_token(source, cursor)
        else:
            break
    return cursor


def inject_defines(source: str, defines: tuple[str, ...]) -> str:
    if not defines:
        return source
    cursor = 0
    while cursor < len(source):
        cursor = next_token(source, cursor)
    token = skip_trivia(source, 0)
    insertion = 0
    newline = source.find("\n")
    needs_newline = False
    if source[token:token + 1] == "#":
        name = skip_trivia(source, token + 1)
        after = name + len("version")
        if (source.count("\n", token, name) == 0 and source[name:after] == "version"
                and (after == len(source) or source[after] not in
                     "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")):
            version_newline = source.find("\n", name)
            if version_newline != -1:
                newline = version_newline
            insertion = after
            while insertion < len(source) and source[insertion] != "\n":
                insertion = next_token(source, insertion)
            if insertion < len(source):
                insertion += 1
            else:
                needs_newline = True
    ending = "\r\n" if newline > 0 and source[newline - 1] == "\r" else "\n"
    original_line = source.count("\n", 0, insertion) + 1 + int(needs_newline)
    injected = ending if needs_newline else ""
    injected += "".join(f"#define {define}{ending}" for define in defines)
    injected += f"#line {original_line}{ending}"
    return source[:insertion] + injected + source[insertion:]


def apply_variant(name: str, stage: str, source: Source, variant: Variant | None,
                  wrapper_tail: str) -> tuple[tuple[str, ...], Source]:
    """Mirror Shader::buildProgram: defines go to every stage, the zero-ID wrapper to fragments."""
    if variant is None:
        return (), source
    defines = (*variant.defines, *(variant.fragment_defines if stage == "frag" else ()))
    locations = source.locations
    if variant.placement == "after_first_line":
        # Fixture-only placement: no #line directive, one inserted physical line per define.
        at = source.text.find("\n") + 1
        text = source.text[:at] + "".join(f"#define {define}\n" for define in defines) + source.text[at:]
        keep = 1 if at else 0
        locations = (*locations[:keep], *((name, 1),) * len(defines), *locations[keep:])
    else:
        text = inject_defines(source.text, defines)
    if variant.wrapper and stage == "frag":
        total = len(lines(text + wrapper_tail))
        base = len(locations)
        text += wrapper_tail
        locations = (*locations, *((name, base + number) for number in range(1, total - base + 1)))
    return defines, Source(text, locations)


def compile_units(sources: dict[str, str], manifest: Manifest | None = None) -> list[Unit]:
    """Build exactly the manifest's (file, variant) tuples; nothing falls back to a base stage."""
    manifest = manifest or MANIFEST
    stage_of = {path: stage for stage, names in manifest.stage_files.items() for path in names}
    used: set[str] = set()
    edges: dict[str, set[str]] = {}
    prepared: dict[str, Source] = {}
    units = []
    for path, variant in variant_keys(manifest):
        stage = stage_of[path]
        if path not in prepared:
            if path not in sources:
                raise ShaderError(f"{path}: cannot open shader source")
            if stage == "comp":
                prepared[path] = raw_source(path, sources[path])
                used.add(path)
            else:
                prepared[path] = expand_source(path, sources, used, edges=edges)
        defines, source = apply_variant(path, stage, prepared[path], manifest.variants.get(variant),
                                        manifest.wrapper_tail)
        units.append(Unit(path, stage, defines, source, variant))
    uncovered = sorted(sources.keys() - used - manifest.exceptions.keys())
    if uncovered:
        raise ShaderError(f"shader sources have no compile consumer: {uncovered}")
    actual = {name: sorted(targets) for name, targets in edges.items()}
    expected = {name: sorted(targets) for name, targets in manifest.edges.items()}
    if actual != expected:
        wrong = sorted(f"{name}: {actual.get(name, [])} != {expected.get(name, [])}"
                       for name in actual.keys() | expected.keys() if actual.get(name) != expected.get(name))
        raise ShaderError(f"shader include locations differ from the manifest: {wrong}")
    return units


def check_fixtures(manifest: Manifest) -> int:
    """Replay the manifest's byte fixtures through this model; native tests replay the same data."""
    for fixture in manifest.fixtures:
        if fixture.stage == "comp":
            source = raw_source(fixture.entry, fixture.files[fixture.entry])
        else:
            source = expand_source(fixture.entry, fixture.files, set())
        if source.text != fixture.pre:
            raise ShaderError(f"fixture {fixture.name}: expanded bytes differ from the manifest")
        _, final = apply_variant(fixture.entry, fixture.stage, source,
                                 manifest.variants.get(fixture.variant), manifest.wrapper_tail)
        if final.text != fixture.final or len(lines(final.text)) != fixture.lines:
            raise ShaderError(f"fixture {fixture.name}: final bytes or line count differ from the manifest")
    return len(manifest.fixtures)


def compile_unit(unit: Unit, validator: str) -> str:
    """Return mapped diagnostics; a nonzero validator status always fails."""
    result = subprocess.run([validator, "-d", "--stdin", "-S", unit.stage],
                            input=unit.source.text, text=True, encoding="utf-8",
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            timeout=30, check=False)

    def location(match: re.Match[str]) -> str:
        number = int(match[2])
        if 1 <= number <= len(unit.source.locations):
            path, line = unit.source.locations[number - 1]
            return f"{path}:{line}: {match[1].lower()}:"
        return f"{unit.name}:{number}: {match[1].lower()}:"

    diagnostic = re.sub(r"(?m)^(ERROR|WARNING): 0:(\d+):", location, result.stdout)
    if result.returncode:
        label = ", ".join(unit.defines) or "default"
        raise ShaderError(f"{unit.name} [{label}]: glslangValidator failed ({result.returncode})\n{diagnostic}")
    return diagnostic


def without_comments(text: str) -> str:
    return re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"',
                  lambda match: match[0] if match[0].startswith('"') else ' ', text,
                  flags=re.DOTALL)


def registry_entries(text: str) -> list[tuple[str, tuple[str, ...]]]:
    """Read the existing native registry, refusing unparsed entries or code.

    This deliberately accepts literal aggregate entries only, rather than silently
    ignoring a future computed registration. Input is bounded by read_source.
    """
    text = without_comments(text)
    match = re.search(r'\bPipelineProgramSpecs\(\)\s*\{\s*return\s*\{(.*?)\};\s*\}',
                      text, re.DOTALL)
    if not match:
        raise ShaderError("missing or unsupported PipelineProgramSpecs registry")
    body = match[1]
    entry_pattern = re.compile(r'\{\s*"([\w-]+)"\s*,\s*"([\w-]+\.vert)"\s*,\s*'
                               r'"([\w-]+\.frag)"(?:\s*,\s*"([\w-]+\.geom)")?\s*\}\s*,?')
    entries = []
    cursor = 0
    for entry in entry_pattern.finditer(body):
        if body[cursor:entry.start()].strip():
            raise ShaderError("unsupported program registry entry")
        if len(entries) >= MAX_ENTRIES:
            raise ShaderError("program registry entry bound exceeded")
        entries.append((entry[1], tuple(path for path in entry.groups()[1:] if path)))
        cursor = entry.end()
    if body[cursor:].strip() or not entries:
        raise ShaderError("empty or unsupported program registry entry")
    if len({name for name, _ in entries}) != len(entries):
        raise ShaderError("duplicate program registry name")
    return entries


def layout_entries(layouts: str) -> dict[str, tuple[str, str]]:
    """Extract layout ids with their literal programs and the copy-and-replace-vertex loop.

    Refuse any shader literal outside these forms so new table construction
    syntax requires an explicit parser update instead of losing layout coverage.
    """
    layouts = without_comments(layouts)
    layout_paths = list(re.finditer(r'"res/shaders/([^"\n]+)"', layouts))
    literals = list(re.finditer(r'\{\s*"([\w-]+)"\s*,\s*"res/shaders/([\w-]+\.vert)"\s*,\s*'
                                r'"res/shaders/([\w-]+\.frag)"', layouts))
    entries = {}

    def add(layout: str, pair: tuple[str, str]) -> None:
        if layout in entries:
            raise ShaderError(f"duplicate pass layout id: {layout}")
        entries[layout] = pair

    for match in literals:
        add(match[1], (match[2], match[3]))
    consumed = [(match.start(), match.end()) for match in literals]
    expansion = re.compile(
        r'const auto (\w+) = v\.back\(\);\s*'
        r'for \(const auto& (\w+) : \{(.*?)\}\) \{\s*'
        r'auto (\w+) = \1;(.*?)v\.push_back\(std::move\(\4\)\);\s*\}', re.DOTALL)
    for match in expansion.finditer(layouts):
        previous = [literal for literal in literals if literal.end() < match.start()]
        replacements = list(re.finditer(r'std::pair\{"([\w-]+)",\s*"res/shaders/([\w-]+\.vert)"\}', match[3]))
        assignment = rf'\b{re.escape(match[4])}\.vert\s*=\s*{re.escape(match[2])}\.second;'
        if (not previous or not replacements or not re.search(assignment, match[5])
                or re.search(r'\.frag\s*=', match[5])):
            raise ShaderError("unsupported derived pass layout")
        for vertex in replacements:
            add(vertex[1], (vertex[2], previous[-1][3]))
        consumed.extend((match.start(3) + vertex.start(), match.start(3) + vertex.end())
                        for vertex in replacements)
    uncovered = sorted({path[1] for path in layout_paths
                        if not any(start <= path.start() and path.end() <= end for start, end in consumed)})
    if not entries or uncovered:
        raise ShaderError(f"empty or unsupported pass layout paths: {sorted(uncovered)}")
    return entries


def layout_pairs(layouts: str) -> set[tuple[str, str]]:
    return set(layout_entries(layouts).values())


def link_programs(units: list[Unit], registry: str, layouts: str,
                  manifest: Manifest | None = None) -> list[Program]:
    """Tie registry, pass layouts, manifest and compiled units together in both directions."""
    manifest = manifest or MANIFEST
    registered = {name: paths for name, paths in registry_entries(registry)}
    wanted = {program.name: program.stages for program in manifest.programs if program.registered}
    if registered != wanted:
        raise ShaderError("program registry differs from the manifest: "
                          f"missing_from_manifest={sorted(registered.keys() - wanted.keys())}, "
                          f"missing_from_registry={sorted(wanted.keys() - registered.keys())}, "
                          f"stage_mismatch={sorted(name for name in registered.keys() & wanted.keys() if registered[name] != wanted[name])}")
    actual_layouts = layout_entries(layouts)
    wanted_layouts = {layout: program.stages[:2] for program in manifest.programs
                      for layout in program.layouts}
    if actual_layouts != wanted_layouts:
        missing = sorted(layout for layout in actual_layouts
                         if actual_layouts[layout] != wanted_layouts.get(layout))
        raise ShaderError("pass layout program missing from link registry: "
                          f"layouts={missing}, "
                          f"stale_manifest_layouts={sorted(wanted_layouts.keys() - actual_layouts.keys())}")
    by_key = {(unit.name, unit.variant): unit for unit in units}
    if len(by_key) != len(units):
        raise ShaderError("duplicate shader permutation")
    programs = []
    covered = set()
    for spec in manifest.programs:
        for variant in ("", *spec.variants):
            selected = []
            for path in spec.stages:
                key = (path, variant)
                if key not in by_key:
                    raise ShaderError(f"{spec.name}: registered stage missing from compile set: "
                                      f"{path} [{variant or 'default'}]")
                selected.append(by_key[key])
                covered.add(key)
            programs.append(Program(spec.name, tuple(selected), variant))
    missing = sorted(by_key.keys() - covered)
    if missing:
        raise ShaderError(f"shader permutations missing from link set: {missing}")
    return programs


def link_program(program: Program, validator: str) -> str:
    """Link the exact prepared stage texts, with stage suffixes for glslang.

    At most three files per registered program, each already limited to 8 MiB.
    Close files before invoking the validator (also required on Windows).
    """
    with tempfile.TemporaryDirectory(prefix="shader-link-") as directory:
        paths = []
        for unit in program.units:
            path = Path(directory) / unit.name
            path.write_bytes(unit.source.text.encode("utf-8"))
            paths.append(str(path))
        result = subprocess.run([validator, "-d", "-l", *paths], text=True, encoding="utf-8",
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=30, check=False)
        diagnostic = result.stdout
        for path, unit in zip(paths, program.units):
            def location(match: re.Match[str]) -> str:
                number = int(match[2])
                if 1 <= number <= len(unit.source.locations):
                    name, line = unit.source.locations[number - 1]
                    return f"{name}:{line}: {match[1].lower()}:"
                return f"{unit.name}:{number}: {match[1].lower()}:"

            diagnostic = re.sub(r'(?m)^(ERROR|WARNING): ' + re.escape(path) + r':(\d+):',
                                location, diagnostic)
            diagnostic = diagnostic.replace(path, unit.name)
    if result.returncode:
        defines = sorted({define for unit in program.units for define in unit.defines})
        stages = ", ".join(f"{unit.stage}={unit.name}" for unit in program.units)
        raise ShaderError(f"program {program.name} [{', '.join(defines) or 'default'}] "
                          f"({stages}): glslangValidator link failed ({result.returncode})\n{diagnostic}")
    return diagnostic


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2] / "res/shaders")
    parser.add_argument("--validator", default="glslangValidator")
    args = parser.parse_args()
    try:
        manifest = MANIFEST
        fixtures = check_fixtures(manifest)
        sources = inventory(args.root)
        units = compile_units(sources)
        programs = link_programs(
            units, read_source(REPO_ROOT / "test/rendering/render_smoke_test.cpp"),
            read_source(REPO_ROOT / "src/luminumbra_client/rendering/PassShaderLayouts.cpp"))
        failures = []
        for unit in units:
            try:
                diagnostic = compile_unit(unit, args.validator)
                if diagnostic:
                    print(diagnostic, end="" if diagnostic.endswith("\n") else "\n")
            except ShaderError as error:
                failures.append(str(error))
        for program in programs:
            try:
                diagnostic = link_program(program, args.validator)
                if diagnostic:
                    print(diagnostic, end="" if diagnostic.endswith("\n") else "\n")
            except ShaderError as error:
                failures.append(str(error))
        if failures:
            raise ShaderError("\n".join(failures))
        stage_counts = ", ".join(f"{stage}={sum(unit.stage == stage for unit in units)}" for stage in STAGES)
        print(f"Compiled {len(units)} shader permutations ({stage_counts}); "
              f"linked {len(programs)} program permutations "
              f"({sum(program.units[0].stage != 'comp' for program in programs)} graphics, "
              f"{sum(program.units[0].stage == 'comp' for program in programs)} compute); "
              f"covered {len(sources) - len(manifest.exceptions)} GLSL files; "
              f"excluded {len(manifest.exceptions)} Slang HLSL pilots; "
              f"checked {fixtures} byte fixtures.")
        return 0
    except (OSError, UnicodeError, ShaderError, subprocess.TimeoutExpired) as error:
        print(f"shader compile failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
