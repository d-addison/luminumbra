#!/usr/bin/env python3
"""Require a complete, independently pinned delivery for every catalogue item."""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from collections.abc import Iterator
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import check_item
import item_fixtures
from item_geometry import decode, require
from item_limits import Expired, Files, sha

CATALOGUE = "data/common/items/items.json"
APPROVALS = "config/item-contracts.json"
MODELS = "data/models/items"
SCHEMA = "luminumbra.item_contracts.v1"
ROLES = {"player", "visitor", "villager"}

# Only these unchanged, model-free catalogue rows predate item delivery. The power cell and
# its two tools are stand-ins: they have no drawn model yet and use the plain fallback look.
# Adding a render, a delivery directory or an approval always requires full admission.
FALLBACK_ONLY = {
    "baked-root": "ea6b99f43aa920b67a3a3b813189b571ddbf779628e22a1fad3f1cfea3fe1a02",
    "bark-strip": "f9dcd934c3bcc8433a20f1f603e556761692c06a4b1092dacf7ae89ba17ccac0",
    "basket": "8c940a915f63a528848b18cdae5bd418d79ffbbca1947ea8d34de0c7592747cf",
    "berries": "1deee5625844a439fa0b3e9e8ff4bf5dbe70506d61968e0f072f65fc04f8edc2",
    "burnt-food": "f60556c02cacb6e1c6aa4774ee8dd59fc3a5c1bd7500e163257c27c58a5457f8",
    "cooked-fish": "529eb64036755ae7bdef95f552ccfa18ec341e0dd2f743eea74e94804a70c370",
    "digging-stick": "fe39acc79f1c22e35318fce84c13b995b4b97364897a19077dd1a255e481e08a",
    "dried-berries": "5d3a65364c9232efcd6ef0018cce23a46b4fb21d3a3c73a4d8c0b1aa067ec04d",
    "dried-fish": "b7073f61c8572ed274b270fa67e3f41c7cc0930b45aca2940d37a9fa53804bc2",
    "dried-greens": "cb23c26e51e6cd7bcaea465e627b226c48fc42fffb9f6460170fd09f2633754a",
    "farming-seed": "da0044a5ffacdd9922c88cbedf0da6b210e11ca9aa7a7477b1b5ae7ba04a831c",
    "fibre": "24bd296b52feead05405f54ecdaab40f764fd080d84ce10ebebcdbeb384f04a1",
    "fire-lighter": "ab8014c81ddd8112457248c80658e0395a577b764c5bc580b017489a0863698e",
    "fish-stew": "fdab20414f4b2993fbbedecde03ba437aaed2b885fc613399991d4c50914d037",
    "garden-greens": "0aa79d85731fb54260cb884ec00d737cb14928b1a304329efd0aa197941ed98c",
    "hatchet": "1ae20a2651b91fb671a2cdb4f2411aa33b196ada0f5c2507fb57f070b3756cc0",
    "knife": "ddc7731c3856d4f914ab40a060009da7a2e5ef0d53be074e177a6b507b971160",
    "log": "8992f5902474891dcb9cbf1e548a28041477acb848b16d4939cf01accaa39b59",
    "power-cell": "67d27c72b938afb269634e9aec709d6d439b1ba288c925d2e7eceb92f3055e5b",
    "raw-fish": "eb39e251330e00c543177a99124be2f02ffccf65f2175a7011908f4f0fe28394",
    "relic-spade": "b61f29615cafe5e1bca6098a46b8f73f1808f34d05aa3f6e776c4a97305350cd",
    "relic-tamper": "01bb3baca608e3da474587de7b19382cb49d06f0930341a7cc7f531d599a4402",
    "spear": "f551883d74d25b843b34410d80e3dc08faeeb9a086b2e7b678f237635ccaec43",
    "stick": "6f53d44a05a4202fbf1798d33893c31e77e1d2d6d0e3532844b163225b041640",
    "stone": "e0eee071db4788f0f6d6c6650fba40d50fdc096e83025051e291b8f8c6720002",
    "torch": "130d1f6e21b1e49765d0819ed65918d84bf5750ef49b6a214542d336d7cddd2c",
    "wild-root": "125d29f47e3e167052cbc0ce41bd209bde9ab33dbcc981261d65fbe9fa9bc5b5",
}


def catalogue(root: Path) -> dict:
    document = decode(Files(root).read(CATALOGUE))
    require(document.keys() == {"schema", "items"}
            and document["schema"] == "luminumbra.game.items.v1"
            and isinstance(document["items"], list) and document["items"],
            "missing or empty item catalogue")
    result = {}
    for row in document["items"]:
        name = row["id"]
        require(re.fullmatch(r"[a-z0-9]+(?:-[a-z0-9]+)*", name) and len(name) <= 64
                and name not in result, f"invalid or duplicate catalogue item {name!r}")
        result[name] = row
    return result


def kit_models(root: Path) -> tuple[dict[str, str], set[str]]:
    """Find held parts even if the corresponding catalogue registrations vanished."""
    files = Files(root)
    library = decode(files.read("parts-library/pins.json"))
    manifests = root / "parts-library/manifests"
    require(not manifests.is_symlink(), "linked kit manifest directory")
    expected = {kit + ".json" for kit in library}
    expected.update(kit + ".sound.json" for kit, pin in library.items() if "part_sound" in pin)
    require({path.name for path in manifests.iterdir()} == expected,
            "kit manifests differ from pins")
    models, held = {}, set()
    for kit, record in library.items():
        require(len(kit) <= 64 and re.fullmatch(r"[a-z][a-z0-9_-]*-v[0-9]+(?:\.[0-9]+)*", kit),
                "invalid kit key")
        members = record["members"]
        raw = files.read(f"parts-library/manifests/{kit}.json")
        pin = members["manifest.json"]
        require(len(raw) == pin["size"] and sha(raw) == pin["sha256"],
                f"stale kit manifest {kit}")
        manifest = decode(raw)
        for part in manifest["parts"]:
            reference = f"{kit}:{part['id']}"
            require(re.fullmatch("[a-z][a-z0-9_]{0,63}", part["id"]) and reference not in models,
                    f"invalid or duplicate kit part {reference}")
            # The inventory renderer chooses the nearest level by number.
            name = min(part["lods"], key=lambda lod: lod["level"])["glb"]
            model = manifest["glbs"][name]
            require(isinstance(model, str) and re.fullmatch("[a-f0-9]{64}", model)
                    and model == members[name]["sha256"], f"stale kit model {reference}")
            require(part.get("detail_role", "placed") in ("placed", "held"),
                    f"invalid kit part role {reference}")
            models[reference] = model
            if part.get("detail_role") == "held":
                held.add(reference)
    return models, held


def admit(directory: Path, item: str, pin: str, *, model_pin: str | None = None,
          held: bool = False) -> None:
    """Run the installed checker in isolation, then re-read the complete snapshot."""
    require(isinstance(pin, str) and re.fullmatch("[a-f0-9]{64}", pin),
            "invalid approval digest")
    contract = item + ".json"
    command = [sys.executable, "-I", "-B", str(HERE / "check_item.py"), "check", contract,
               "--root", str(directory), "--expected-contract-sha256", pin, "--json"]
    process = subprocess.run(command, capture_output=True, check=False, timeout=100)
    if process.returncode:
        if process.stdout:
            for finding in decode(process.stdout).get("findings", []):
                print(f"{item} {finding['rule_id']} {finding['file']} {finding['field']}: "
                      f"{finding['found']}", file=sys.stderr)
        raise ValueError(f"checker refused delivery (exit {process.returncode})")
    receipt = decode(process.stdout)
    rules = sorted(check_item.RULES)
    expected = {
        "schema": check_item.RESULT, "version": 1, "checker_version": check_item.VERSION,
        "schema_sha256": sha((HERE / "item_contract.schema.json").read_bytes()),
        "contract": {"id": item, "version": 1, "sha256": pin},
        "expected_contract_sha256": pin, "status": "pass", "requested": rules,
        "rules": dict.fromkeys(rules, "pass"), "findings": [], "omitted": [],
    }
    listed = receipt.pop("inputs", None)
    require(check_item.canonical(receipt) == check_item.canonical(expected),
            "stale, incomplete or mismatched checker result")
    files = Files(directory)
    document = decode(files.read(contract))
    require(files.hashes[contract] == pin, "contract changed during admission")
    if model_pin is not None:
        require(document["model_sha256"] == model_pin, "model differs from the rendered kit part")
    if held:
        require(document["carry"].get("mode") != "mounted", "held part needs hand custody")
    files.collect(document, decode)
    inventory = [{"path": path, "sha256": digest} for path, digest in sorted(files.hashes.items())]
    require(None not in files.hashes.values() and inventory == listed,
            "input inventory changed during admission")
    for path in directory.rglob("*"):
        require(not path.is_symlink() and
                (path.is_dir() or path.relative_to(directory).as_posix() in files.hashes),
                f"unregistered delivery file {path.name}")


def approved_snapshots(directory: Path, approval: str | dict) -> Iterator[tuple[Path, str]]:
    """Use the independent review record to discover all required actor assemblies."""
    if not isinstance(approval, dict):
        yield directory, approval
        return

    def children(parent, entries, label):
        require(isinstance(entries, dict) and entries, f"empty or invalid {label} approvals")
        paths = {path.name: path for path in parent.iterdir()}
        require(paths.keys() == entries.keys(), f"{label} directories differ from approvals")
        for name, path in sorted(paths.items()):
            require(not path.is_symlink() and path.is_dir(), f"invalid {label} directory")
            yield name, path

    for role, folder in children(directory, approval, "role"):
        require(role in ROLES, f"unknown character role {role}")
        for fit, snapshot in children(folder, approval[role], "fit"):
            require(re.fullmatch("[a-z0-9][a-z0-9_-]{0,63}", fit), "invalid fit name")
            yield snapshot, approval[role][fit]


def check_repository(root: Path) -> tuple[int, int]:
    rows = catalogue(root)
    models, held = kit_models(root)
    references = {row["render"]["model_id"] for row in rows.values() if "render" in row}
    missing = held - references
    require(not missing, f"held kit parts missing from catalogue {sorted(missing)}")
    approvals = decode(Files(root).read(APPROVALS))
    require(approvals.keys() == {"schema", "items"} and approvals["schema"] == SCHEMA
            and isinstance(approvals["items"], dict), "invalid item approval index")
    pins = approvals["items"]
    base = root / MODELS
    for parent in (root / "data", root / "data/models", base):
        require(not parent.is_symlink(), "linked item directory")
    deliveries = {}
    if base.exists():
        for path in base.iterdir():
            require(path.is_dir() and not path.is_symlink(), f"invalid delivery {path.name}")
            deliveries[path.name] = path
    extra = (pins.keys() | deliveries.keys()) - rows.keys()
    require(not extra, f"unknown catalogue items {sorted(extra)}")
    failures = []
    placeholders = 0
    for name, row in rows.items():
        if (name not in pins and name not in deliveries and "render" not in row
                and FALLBACK_ONLY.get(name) == sha(check_item.canonical(row).encode())):
            placeholders += 1
            continue
        label = name
        try:
            require(name in pins, "missing independent contract approval")
            require(name in deliveries, "missing item delivery")
            reference = None
            if "render" in row:
                reference = row["render"]["model_id"]
                require(reference in models, f"unknown rendered kit part {reference}")
            for snapshot, pin in approved_snapshots(deliveries[name], pins[name]):
                label = snapshot.relative_to(base).as_posix()
                admit(snapshot, name.replace("-", "_"), pin,
                      model_pin=models.get(reference), held=reference in held)
                label = name
        except (Expired, *check_item.DATA_ERRORS, subprocess.SubprocessError) as exc:
            failures.append(f"{label}: {exc}")
    require(not failures, "\n".join(failures))
    return len(rows) - placeholders, placeholders


def admit_examples(root: Path) -> None:
    """Admit both profiles even when the catalogue still uses fallback art."""
    examples = root / "test/fixtures/item_contracts"
    admit(examples / "case", "case",
          "0eccbe33a9409ceba639dfa0861f9e9767d1a373930f8547625b013f81f8ed1b")
    bell = "e05b8b045c76b05cd64c102ec195ed1e9dccadb52880c76380b75e4c434457ee"
    require(sha(Files(examples).read("bell.json")) == bell, "stale bell example")
    with tempfile.TemporaryDirectory() as staging:
        item_fixtures.author(Path(staging))
        admit(Path(staging), "bell", bell, held=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repository", required=True, type=Path)
    root = parser.parse_args().repository
    try:
        count, placeholders = check_repository(root)
        admit_examples(root)
    except (Expired, *check_item.DATA_ERRORS, subprocess.SubprocessError) as exc:
        print(f"item contracts: FAIL - {exc}", file=sys.stderr)
        return 1
    print(f"item contracts: PASS - {count} deliveries, {placeholders} unchanged fallback rows, "
          "2 reference deliveries")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
