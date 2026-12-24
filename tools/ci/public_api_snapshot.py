"""Extract the source-level SDK, x64 C ABI and modding contracts without a build."""

from __future__ import annotations

import argparse
import json
from pathlib import Path, PurePosixPath
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ratchet


ROOT = Path(__file__).resolve().parents[2]
BASELINE = "tools/ci/public_api_baseline.json"
MOD_SCHEMA = "docs/schemas/mod-manifest.v1.schema.json"
SCRIPT_SCHEMA = "docs/schemas/script-package.v1.schema.json"
LUA_SOURCE = "src/luminumbra_common/scripting/LuaApiManifest.cpp"
SDK = "tools/sdk/CMakeLists.txt"
ABI_HEADER = "include/luminumbra/abi/luminumbra_abi.h"
NOTICE = ("deprecated_since", "replacement", "removal_version")


def headers(tree):
    paths = {path: path for path in tree.paths if path.startswith("include/")
             and PurePosixPath(path).suffix.lower() in {".h", ".hpp", ".hh", ".hxx", ".inl", ".ipp"}}
    # Runtime and module headers are copied out of the common source directory.
    sdk = tree.read(SDK)
    for kind, items, destination in re.findall(
            r"foreach\(header IN (ITEMS|LISTS) ([^)]+)\)\s*configure_file\([^)]*?"
            r'/luminumbra/(modules|core)/\$\{header\}', sdk):
        names = items.split()
        if kind == "LISTS":
            # Optional services append to the list; the default install carries all of them.
            names = [name for variable in names for values in re.findall(
                rf"(?:\bset\(|\blist\(APPEND )\s*{re.escape(variable)}\s+([^)]+)\)", sdk)
                for name in values.split()]
            if not names:
                raise ValueError(f"{SDK}: no headers in {items}")
        for name in names:
            paths[f"include/luminumbra/{destination}/{name}"] = "src/luminumbra_common/core/" + name
    if ABI_HEADER not in paths:
        raise ValueError(f"missing {ABI_HEADER}")
    return paths


def public_source(path, source):
    source = re.sub(r"\\\r?\n", "", source)
    clean = ratchet.mask(source)
    code = ratchet.mask(source, literals=False)
    if ("internal" in path.lower().split("/")
            or re.search(r"\binternal\s*::|::\s*internal\b|\bnamespace\s+internal\b",
                         clean, re.I)):
        raise ValueError(f"{path}: internal namespace is private")
    private = {"internal", "src", "..", "luminumbra_common", "luminumbra_client", "luminumbra_server"}
    for name in re.findall(r'(?m)^\s*#\s*include\s*[<"]([^>"]+)[>"]', code):
        if set(name.lower().replace("\\", "/").split("/")) & private:
            raise ValueError(f"{path}: private include {name}")
    return code


def cpp_declarations(source):
    """Walk balanced scopes, ignoring private members, comments and function bodies."""
    declarations = {}
    for directive in re.findall(r"(?m)^[ \t]*#.*", source):
        if not re.match(r"\s*#\s*(include|pragma once)\b", directive):
            declarations.setdefault("#", []).append(ratchet.normalize(directive))
    source = re.sub(r"(?m)^[ \t]*#.*", "", source)
    masked = ratchet.mask(source)
    ends = ratchet.pairs(masked, "{", "}")
    parens = ratchet.pairs(masked, "(", ")")

    def walk(start, stop, scope, access="public"):
        pos = start
        while pos < stop:
            token = masked[pos]
            if token == "(":
                pos = parens[pos]
            elif token == ":" and masked[start:pos].strip() in {"public", "protected", "private"}:
                access = masked[start:pos].strip()
                start = pos + 1
            elif token in ";{":
                head = ratchet.normalize(source[start:pos])
                end = ends[pos] if token == "{" else pos
                target = scope + (" protected" if access == "protected" else "")
                if token == "{" and not re.search(r"\b(namespace|class|enum|struct|union)\b", head):
                    # A braced field initializer remains part of its declaration.
                    if "(" not in head or ("=" in head and "(" not in head.split("=")[0]):
                        pos = end + 1
                        continue
                    head = head.split(" : ", 1)[0]  # constructor member initializers
                if head and access != "private":
                    declarations.setdefault(target, []).append(head)
                    if token == "{" and re.search(r"\benum\b", head):
                        values = ratchet.normalize(source[pos + 1:end]).split(",")
                        declarations[target + " / " + head] = [
                            f"{i} {value.strip()}" for i, value in enumerate(values) if value.strip()
                        ]
                    elif token == "{" and re.search(r"\b(namespace|class|struct|union)\b", head):
                        default = "private" if re.search(r"\bclass\b", head) else "public"
                        walk(pos + 1, end, target + " / " + head, default)
                pos = end
                start = pos + 1
            pos += 1
        if masked[start:stop].strip():
            raise ValueError(f"unsupported declaration in {scope}: {source[start:stop].strip()}")

    walk(0, len(source), "global")
    return declarations


def align(value, alignment):
    return (value + alignment - 1) // alignment * alignment


def layout(body, types):
    """Natural alignment on both supported x64 targets. Reject unknown field syntax."""
    size, alignment, fields = 0, 1, []
    for declaration in body.split(";"):
        if not declaration.strip():
            continue
        field = ratchet.normalize(declaration)
        match = re.fullmatch(r"(?:const )?(\w+) (\* )?\w+(?: \[ (\d+) \])?", field)
        if re.fullmatch(r"\w+ \( LUM_CALL \* \w+ \) \( .* \)", field):
            width, boundary = 8, 8
        elif match and (match[2] or match[1] in types):
            width, boundary = (8, 8) if match[2] else types[match[1]]
            width *= int(match[3] or 1)
        else:
            raise ValueError(f"unsupported ABI field: {field}")
        alignment = max(alignment, boundary)
        offset = align(size, boundary)
        fields.append(f"{offset} {field}")
        size = offset + width
    return {"size": align(size, alignment), "alignment": alignment, "fields": fields}


def abi_contract(source, types):
    symbols, structs, guards = [], {}, []
    for directive in re.findall(r"(?m)^[ \t]*#.*", source):
        line = ratchet.normalize(directive)
        if re.match(r"# define (LUM_CALL|LUM_EXPORT)\b", line):
            guards.append(line)
        elif line.startswith("# define "):
            symbols.append(line)
        elif not line.startswith("# include "):
            guards.append(line)
    source = re.sub(r"(?m)^[ \t]*#.*", "", source)
    # Preserve language linkage separately from the declarations inside it.
    if re.search(r'extern\s+"C"', source):
        guards.append('extern "C"')
        source = re.sub(r'extern\s+"C"\s*\{(.*)\}\s*$', r"\1", source, flags=re.S)

    pattern = re.compile(r"\s*(?:typedef\s+struct\s+(\w+)\s*\{([^{}]+)\}\s*\1|([^;{}]+));")
    pos = 0
    while source[pos:].strip():
        match = pattern.match(source, pos)
        if not match:
            raise ValueError(f"unsupported ABI declaration: {source[pos:].strip()[:100]}")
        pos = match.end()
        if match[1]:
            name = match[1]
            record = layout(match[2], types)
            structs[name] = record
            types[name] = record["size"], record["alignment"]
        else:
            declaration = ratchet.normalize(match[3])
            symbols.append(declaration)
            callback = re.match(r"typedef \w+ \( LUM_CALL \* (\w+) \)", declaration)
            alias = re.fullmatch(r"typedef (\w+) (\w+)", declaration)
            if callback:
                types[callback[1]] = (8, 8)
            elif alias and alias[1] in types:
                types[alias[2]] = types[alias[1]]
    return {"symbols": symbols, "structs": structs, "guards": guards}


def lua_manifest(source):
    """Read the literal initializer used by GetLuaApiManifest, including joined literals."""
    source = ratchet.mask(source, literals=False)
    constants = dict(re.findall(r'constexpr\s+const\s+char\s*\*\s*(\w+)\s*=\s*("[^"]*");', source))
    block = re.search(r"static\s+const\s+LuaApiManifest\s+manifest\s*(\{.*?\})\s*;"
                      r"\s*return\s+manifest\s*;", source, re.S)
    if not block:
        raise ValueError("missing Lua API initializer")
    # Only braces, commas and strings are permitted. Never evaluate C++ expressions.
    tokens = []
    for match in ratchet.TOKEN.finditer(block[1]):
        token = constants.get(match[0], match[0])
        if token in {"{", "}", ","}:
            if token == "}" and tokens and tokens[-1] == ",":
                tokens.pop()
            tokens.append({"{": "[", "}": "]", ",": ","}[token])
        elif token.startswith('"'):
            if tokens and tokens[-1].startswith('"'):
                token = json.dumps(json.loads(tokens.pop()) + json.loads(token))
            tokens.append(token)
        else:
            raise ValueError(f"unsupported Lua manifest token {token}")
    schema, version, order, rows = json.loads("".join(tokens))
    entries = []
    for row in rows:
        if len(row) not in (5, 8) or not all(isinstance(s, str) for s in row):
            raise ValueError("malformed Lua API entry")
        keys = ("module", "name", "kind", "signature", "description", *NOTICE)
        entries.append(dict(zip(keys, row)))
    return {"schema": schema, "manifest_version": version, "deterministic_order": order,
            "entries": entries}


def snapshot(tree):
    cpp, abi = {}, {}
    types = {f"{prefix}int{bits}_t": (bits // 8, bits // 8)
             for prefix in ("", "u") for bits in (8, 16, 32, 64)}
    types.update({"char": (1, 1), "bool": (1, 1), "float": (4, 4), "double": (8, 8)})
    paths = headers(tree)
    for path in sorted(paths, key=lambda name: (name != ABI_HEADER, name)):
        source = public_source(path, tree.read(paths[path]))
        if path.startswith("include/luminumbra/abi/"):
            abi[path] = abi_contract(source, types)
        else:
            cpp[path] = cpp_declarations(source)
    contract = {"version": tree.read("VERSION").strip(), "headers": cpp, "abi": abi,
                "lua": lua_manifest(tree.read(LUA_SOURCE)), "mod": tree.json(MOD_SCHEMA)}
    # Trees from before script packages do not have it.
    if SCRIPT_SCHEMA in tree.paths:
        contract["script_package"] = tree.json(SCRIPT_SCHEMA)
    return contract


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--write", action="store_true", help="refresh the checked-in baseline")
    options = parser.parse_args()
    contents = ratchet.canonical(snapshot(ratchet.Tree(ROOT)))
    if options.write:
        (ROOT / BASELINE).write_text(contents, encoding="utf-8")
    else:
        print(contents, end="")
