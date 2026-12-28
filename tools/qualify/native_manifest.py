#!/usr/bin/env python3
"""Bind receipts, images and issue verdicts into one verifiable evidence bundle.

Frozen interface shared by every adapter:

* `collect_bundle(plan, roots, out, ...)`: gather sealed receipts from per-lane batch
  roots into one relocatable bundle and publish it atomically.
* `verify_bundle(root)`: re-derive everything from the bytes and refuse any bundle
  whose evidence was swapped, altered, linked from outside, or mislabelled.
* `issue_results(plan, jobs, pairs, approved)`: the per-issue verdicts.
* `pair_images`: re-exported from `native_images`.
* `sign_bundle(...)`: bind a separate owner approval to the exact bundle digest.

A bundle holds logical, relative paths only, so moving it keeps its digest.
"""

from __future__ import annotations

import html
import os
import shutil
import stat
import sys
import uuid
from pathlib import Path
from typing import Any, Iterable, Mapping

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)
import native_images  # noqa: E402
import native_plan as plan_module  # noqa: E402
import native_process  # noqa: E402
from native_images import ImageError, pair_images, pair_state  # noqa: E402,F401  (re-exported)
from native_plan import (  # noqa: E402
    NativeBatchError, Plan, PlanError, atomic_write_bytes, canonical_bytes, canonical_digest,
    combine_states, expect_mapping, file_sha256, is_sha256, job_directory_name, loads_strict,
    logical_path)

MANIFEST_SCHEMA = "luminumbra.native_evidence.v1"
SIGNOFF_SCHEMA = "luminumbra.native_signoff.v1"
APPROVAL_SCHEMA = "luminumbra.native_approval.v1"
EXIT_OK, EXIT_INVALID, EXIT_USAGE, EXIT_INCOMPLETE = 0, 1, 2, 3
MAX_JSON_FILE = 64 * 1024 * 1024
SPACE_SLACK = 64 * 1024 * 1024
UNLISTED_OK = ("manifest.json", "signoff.json")
_FLOOR = {"completed": "pass", "failed": "fail", "timeout": "fail", "blocked": "blocked",
          "interrupted": "blocked", "exception": "blocked"}
_MANIFEST_FIELDS = ("schema", "plan_sha256", "candidate", "mode", "lane_roots", "artifacts", "jobs",
                    "pairs_sha256", "issues", "limitations", "expected_jobs", "observed_jobs",
                    "missing", "failed", "invalid", "verdict")
_ENTRY_FIELDS = ("class", "invalid", "observations_sha256", "receipt_sha256", "reason", "state")


class BundleError(NativeBatchError):
    """The bundle or its inputs violate the evidence contract. `.reason` is the code."""


# --------------------------------------------------------------------------
# Filesystem helpers
# --------------------------------------------------------------------------

def _within(path: Path, root: Path) -> bool:
    try:
        path.resolve().relative_to(root.resolve())
        return True
    except (ValueError, OSError):
        return False


def scan_tree(root: Path) -> list[str]:
    """Relative POSIX names of every regular file under `root`.

    A symlink is refused: `link-outside-roots` when it leaves the root, otherwise
    `link-in-evidence`. A device, socket or pipe is refused as `special-file`.
    """
    found: list[str] = []
    for current, directories, names in os.walk(root, followlinks=False):
        for name in list(directories) + names:
            path = Path(current) / name
            status = os.lstat(path)
            if stat.S_ISLNK(status.st_mode):
                raise BundleError("link-outside-roots" if not _within(path, root) else "link-in-evidence",
                                  path.relative_to(root).as_posix())
            if stat.S_ISDIR(status.st_mode):
                continue
            if not stat.S_ISREG(status.st_mode):
                raise BundleError("special-file", path.relative_to(root).as_posix())
            found.append(path.relative_to(root).as_posix())
    return sorted(found)


def read_json_file(path: Path) -> tuple[Any, bytes]:
    try:
        status = os.lstat(path)
    except OSError as error:
        raise BundleError("unreadable-file", f"{path.name}: {type(error).__name__}") from error
    if not stat.S_ISREG(status.st_mode):
        raise BundleError("not-a-regular-file", path.name)
    if status.st_size > MAX_JSON_FILE:
        raise BundleError("file-too-large", path.name)
    raw = path.read_bytes()
    try:
        return loads_strict(raw), raw
    except NativeBatchError as error:
        raise BundleError("malformed-json", f"{path.name}: {error.reason}") from error
    except ValueError as error:
        raise BundleError("malformed-json", path.name) from error


def copy_hashed(source: Path, destination: Path, expected: str | None = None) -> tuple[int, str]:
    """Stream-copy a regular file, hashing as it goes. A digest mismatch removes the copy."""
    status = os.lstat(source)
    if not stat.S_ISREG(status.st_mode):
        raise BundleError("not-a-regular-file", source.name)
    import hashlib
    digest = hashlib.sha256()
    length = 0
    destination.parent.mkdir(parents=True, exist_ok=True)
    with open(source, "rb") as reader, open(destination, "xb") as writer:
        while True:
            block = reader.read(1 << 20)
            if not block:
                break
            digest.update(block)
            length += len(block)
            writer.write(block)
        writer.flush()
        os.fsync(writer.fileno())
    if expected is not None and digest.hexdigest() != expected:
        os.unlink(destination)
        raise BundleError("artifact-digest-mismatch", source.name)
    return length, digest.hexdigest()


def job_directory(root: Path, job_id: str) -> Path:
    return root / "lanes" / plan_module.lane_of(job_id) / "jobs" / job_directory_name(job_id)


# --------------------------------------------------------------------------
# One job
# --------------------------------------------------------------------------

def _entry(job: plan_module.Job, plan: Plan, **fields: Any) -> dict:
    base = {"class": "dry" if plan.mode == "dry" else job.kind, "invalid": "", "observations_sha256": None,
            "reason": "", "receipt_sha256": None, "state": "blocked"}
    base.update(fields)
    return base


def evaluate_job(plan: Plan, job: plan_module.Job, directory: Path, base: Path) -> tuple[dict, dict | None]:
    """Judge one job directory. Returns `(entry, observations document or None)`.

    `base` is the root the directory must stay inside. Evidence that is present but
    invalid yields `state` `fail` with an `invalid` reason; absent evidence yields
    `blocked`. Nothing here turns missing evidence into a pass.
    """
    receipt_path = directory / "receipt.json"
    if not os.path.lexists(directory) or not os.path.lexists(receipt_path):
        return _entry(job, plan, reason="no-receipt"), None
    try:
        if not _within(directory, base):
            raise BundleError("link-outside-roots", job.id)
        scan_tree(directory)
        receipt, _ = read_json_file(receipt_path)
        entry = _entry(job, plan, receipt_sha256=file_sha256(receipt_path))
        _check_receipt(plan, job, receipt)
        files = _check_artifacts(job, directory, receipt)
    except BundleError as error:
        plain = receipt_path.is_file() and not receipt_path.is_symlink()
        return _entry(job, plan, state="fail", invalid=error.reason, reason=error.reason,
                      receipt_sha256=file_sha256(receipt_path) if plain else None), None
    floor = _FLOOR[receipt["status"]]
    entry.update(state=floor, reason=receipt.get("reason", ""))
    document = None
    try:
        module = plan_module.load_family(job.family)
        document = plan_module.validate_observations(module.observe(job, files), job.id)
        entry["observations_sha256"] = plan_module.canonical_digest(document)
    except plan_module.FamilyUnavailable as error:
        entry.update(state="blocked", reason=f"family-unavailable:{error.reason}")
    except (NativeBatchError, ValueError, KeyError, TypeError) as error:
        entry.update(state="fail", invalid="observe-failed", reason=f"observe-failed:{type(error).__name__}")
    return entry, document


def _check_receipt(plan: Plan, job: plan_module.Job, receipt: Any) -> None:
    expect_mapping(receipt, "receipt", _RECEIPT_FIELDS, ("schema", "job", "plan_sha256", "class", "status"))
    if receipt["schema"] != native_process.RECEIPT_SCHEMA:
        raise BundleError("wrong-receipt-schema")
    if receipt["job"] != job.id or receipt.get("lane") != job.lane:
        raise BundleError("receipt-for-another-job")
    if receipt["plan_sha256"] != plan.digest:
        raise BundleError("receipt-for-another-plan")
    expected_class = "dry" if plan.mode == "dry" else job.kind
    if receipt["class"] != expected_class:
        raise BundleError("receipt-class-mismatch", f"{receipt['class']} for a {expected_class} job")
    if receipt["status"] not in _FLOOR:
        raise BundleError("bad-receipt-status")
    if receipt.get("attempt") != 1:
        raise BundleError("bad-attempt")
    if job.id not in plan.document["shards"][job.lane].get(receipt.get("shard"), ()):
        raise BundleError("wrong-shard")
    if job.role != "inproc" and receipt["status"] in ("completed", "failed", "timeout"):
        pinned = plan.document["lanes"][job.lane]["roles"][job.role]["sha256"]
        if not is_sha256(receipt.get("binary_sha256")):
            raise BundleError("binary-unrecorded")
        if pinned is not None and receipt["binary_sha256"] != pinned:
            raise BundleError("binary-not-pinned")
    try:
        native_process.replay_receipt(receipt)
    except NativeBatchError as error:
        raise BundleError("argv-contract:" + error.reason) from error


_RECEIPT_FIELDS = ("artifacts", "attempt", "batch", "binary_role", "binary_sha256", "class", "commands",
                   "exit_code", "issues", "job", "lane", "plan_sha256", "reason", "sampling_seed",
                   "schema", "seed", "seed_note", "shard", "signal", "status", "timed_out", "validator")


def _check_artifacts(job: plan_module.Job, directory: Path, receipt: Mapping[str, Any]) -> dict[str, bytes]:
    files: dict[str, bytes] = {}
    outputs = {output.path: output for output in job.outputs}
    for item in receipt.get("artifacts", []):
        expect_mapping(item, "artifact", ("length", "path", "role", "sha256"),
                       ("length", "path", "role", "sha256"))
        relative = logical_path(item["path"])
        path = directory / relative
        try:
            status = os.lstat(path)
        except FileNotFoundError:
            raise BundleError("artifact-missing", relative) from None
        if not stat.S_ISREG(status.st_mode):
            raise BundleError("not-a-regular-file", relative)
        if status.st_size != item["length"] or file_sha256(path) != item["sha256"]:
            raise BundleError("artifact-digest-mismatch", relative)
        if relative in outputs:
            if status.st_size > MAX_JSON_FILE:
                raise BundleError("file-too-large", relative)
            files[relative] = path.read_bytes()
    return files


def receipt_artifacts(directory: Path) -> dict[str, dict]:
    receipt, _ = read_json_file(directory / "receipt.json")
    return {item["path"]: item for item in receipt.get("artifacts", [])}


# --------------------------------------------------------------------------
# Verdicts
# --------------------------------------------------------------------------

def reduce_states(plan: Plan, entries: dict[str, dict], documents: Mapping[str, dict]) -> dict[str, dict]:
    """Apply each family's `reduce` and fold it into the per-job states."""
    by_family: dict[str, dict[str, dict]] = {}
    for job in plan.jobs:
        if job.id in documents and not entries[job.id]["invalid"]:
            by_family.setdefault(job.family, {})[job.id] = documents[job.id]
    for family, observed in sorted(by_family.items()):
        try:
            reduced = plan_module.load_family(family).reduce(plan, observed)
            states = reduced["jobs"]
        except plan_module.FamilyUnavailable:
            continue
        except (NativeBatchError, ValueError, KeyError, TypeError) as error:
            for job_id in observed:
                entries[job_id].update(state="fail", invalid="reduce-failed",
                                       reason=f"reduce-failed:{type(error).__name__}")
            continue
        for job_id in observed:
            state = states.get(job_id, "blocked")
            if state not in plan_module.STATES:
                entries[job_id].update(state="fail", invalid="bad-reduced-state", reason="bad-reduced-state")
                continue
            entries[job_id]["state"] = combine_states([entries[job_id]["state"], state])
    return entries


def issue_results(plan: Plan, jobs: Mapping[str, Mapping[str, Any]], pairs: Iterable[Mapping[str, Any]],
                  approved: Iterable[int] = ()) -> dict[str, dict]:
    """Per issue: required IDs, counts, missing and failed IDs, state and boolean `passed`.

    `passed` is true only for a complete required set whose machine state is `pass`,
    in a native plan, with the issue in `approved`. A dry plan never passes.
    """
    approved = frozenset(approved)
    pairs = list(pairs)
    expected_pairs: dict[int, set[str]] = {}
    for job in plan.jobs:
        for issue in job.issues:
            expected_pairs.setdefault(issue, set()).update(job.attributes.get("required_pair_ids", ()))
    results: dict[str, dict] = {}
    for issue in sorted({number for job in plan.jobs for number in job.issues}):
        required = plan.required_set(issue)
        records = {job_id: jobs.get(job_id) for job_id in required}
        issue_pairs = [pair for pair in pairs if pair["issue"] == issue and pair["required"]]
        present = {pair["id"] for pair in issue_pairs}
        missing_pairs = sorted(expected_pairs.get(issue, set()) - present)
        states = [(record["state"] if record else "blocked") for record in records.values()]
        states += [pair_state(pair) for pair in issue_pairs] + ["blocked"] * len(missing_pairs)
        state = combine_states(states) if states else "blocked"
        reason = ""
        if plan.mode == "dry":
            state, reason = ("blocked", "dry-plan-cannot-pass") if state in ("pass", "pending_review") else (state, "dry-plan")
        results[str(issue)] = {
            "approved": issue in approved and state == "pass",
            "expected": len(required),
            "failed": sorted(job_id for job_id, r in records.items() if r and r["state"] == "fail"),
            "limit": reason,
            "missing": sorted(job_id for job_id, r in records.items() if not r or r["reason"] == "no-receipt"),
            "missing_pairs": missing_pairs,
            "observed": sum(1 for r in records.values() if r and r["receipt_sha256"]),
            "passed": plan.mode == "native" and state == "pass" and issue in approved,
            "pending_pairs": sorted(pair["id"] for pair in issue_pairs if pair_state(pair) == "pending_review"),
            "required": sorted(required),
            "state": state,
        }
    return results


def exit_code(manifest: Mapping[str, Any]) -> int:
    """1 for failure or invalid evidence, 3 for incomplete or awaiting review, 0 complete."""
    states = [result["state"] for result in manifest["issues"].values()]
    if manifest["invalid"] or "fail" in states:
        return EXIT_INVALID
    if manifest["mode"] == "dry" or not states or any(state != "pass" for state in states):
        return EXIT_INCOMPLETE
    return EXIT_OK


# --------------------------------------------------------------------------
# Collect
# --------------------------------------------------------------------------

def _source_size(plan: Plan, roots: Mapping[str, Path]) -> int:
    total = 0
    for job in plan.jobs:
        root = roots.get(job.lane)
        directory = job_directory(Path(root), job.id) if root else None
        if directory is not None and directory.is_dir():
            for current, _, names in os.walk(directory):
                for name in names:
                    try:
                        total += os.lstat(Path(current) / name).st_size
                    except OSError:
                        pass
    return total


def collect_bundle(plan: Plan, roots: Mapping[str, Path | str], out: Path | str, *,
                   decisions: Mapping[str, Mapping[str, Any]] | None = None,
                   limitations: Iterable[str] = ()) -> dict:
    """Gather sealed evidence into `out` (which must not exist) and return the manifest.

    The bundle is built beside `out` and renamed into place, so a partial result
    never looks published. Refuses stale outputs and insufficient space. `decisions`
    maps a pair ID to an explicit `{decision, reason, reviewer}`; without one a pair
    stays pending review.
    """
    out = Path(out)
    roots = {lane: Path(path) for lane, path in roots.items()}
    if os.path.lexists(out):
        raise BundleError("stale-output", out.name)
    out.parent.mkdir(parents=True, exist_ok=True)
    needed = int(_source_size(plan, roots) * 1.25) + SPACE_SLACK
    if shutil.disk_usage(out.parent).free < needed:
        raise BundleError("insufficient-space", f"{needed} bytes needed")
    work = out.parent / f".{out.name}.partial-{uuid.uuid4().hex[:8]}"
    work.mkdir()
    atomic_write_bytes(work / "plan.json", plan.to_bytes(), exclusive=True)

    entries: dict[str, dict] = {}
    documents: dict[str, dict] = {}
    for job in plan.jobs:
        base = roots.get(job.lane)
        source = job_directory(base, job.id) if base else None
        if source is None:
            entries[job.id] = _entry(job, plan, reason="no-receipt")
            continue
        entry, document = evaluate_job(plan, job, source, base)
        entries[job.id] = entry
        if document is not None:
            documents[job.id] = document
        _stage_job(plan, job, source, work, entry, document)
    pairs = _collect_pairs(plan, entries, documents, work)
    entries = reduce_states(plan, entries, documents)
    pairs = _apply_decisions(pairs, decisions or {})
    atomic_write_bytes(work / "pairs.json",
                       canonical_bytes({"pairs": pairs, "schema": native_images.PAIRS_SCHEMA}), exclusive=True)
    _write_review(plan, entries, pairs, work)
    manifest = _build_manifest(plan, entries, pairs, work, sorted(limitations))
    atomic_write_bytes(work / "manifest.json", canonical_bytes(manifest), exclusive=True)
    os.rename(work, out)
    return manifest


def _stage_job(plan: Plan, job: plan_module.Job, source: Path, work: Path, entry: dict,
               document: dict | None) -> None:
    if not (source / "receipt.json").is_file() or (source / "receipt.json").is_symlink():
        return
    target = job_directory(work, job.id)
    copy_hashed(source / "receipt.json", target / "receipt.json")
    if entry["invalid"] in ("link-outside-roots", "link-in-evidence", "special-file", "malformed-json"):
        return
    start = source / "start.json"
    if start.is_file() and not start.is_symlink():
        copy_hashed(start, target / "start.json")
    if entry["invalid"] and not document:
        return
    receipt, _ = read_json_file(source / "receipt.json")
    for item in receipt.get("artifacts", []):
        copy_hashed(source / item["path"], target / item["path"], item["sha256"])
    if document is not None:
        atomic_write_bytes(target / "observations.json", canonical_bytes(document), exclusive=True)


def _collect_pairs(plan: Plan, entries: dict[str, dict], documents: Mapping[str, dict], work: Path) -> list[dict]:
    records: dict[str, dict] = {}
    seen_images: dict[str, str] = {}
    for job in plan.jobs:
        document = documents.get(job.id)
        if document is None:
            continue
        for spec in document.get("evidence", {}).get("pairs", []):
            try:
                record = _stage_pair(plan, spec, work)
                if record["id"] in records:
                    raise ImageError("duplicate-pair", record["id"])
                for slot in native_images.SLOTS:
                    digest = record[slot]["sha256"]
                    if seen_images.setdefault(slot + digest, record["id"]) != record["id"]:
                        raise ImageError("image-reused", record["id"])
                records[record["id"]] = record
            except (ImageError, BundleError, PlanError, KeyError, TypeError) as error:
                reason = getattr(error, "reason", type(error).__name__)
                entries[job.id].update(state="fail", invalid="pair:" + reason, reason="pair:" + reason)
    return [records[key] for key in sorted(records)]


def _stage_pair(plan: Plan, spec: Any, work: Path) -> dict:
    expect_mapping(spec, "pair spec", ("key", "expected_component", "before", "after", "required"),
                   ("key", "expected_component", "before", "after"))
    identifier = native_images.pair_id(native_images.validate_key(spec["key"]))
    prepared: dict[str, Any] = {"key": spec["key"], "expected_component": spec["expected_component"]}
    if "required" in spec:
        prepared["required"] = spec["required"]
    for slot in native_images.SLOTS:
        side = spec[slot]
        expect_mapping(side, f"{slot} image", ("job", "artifact", "build", "capture"),
                       ("job", "artifact", "build", "capture"))
        directory = job_directory(work, side["job"])
        listed = receipt_artifacts(directory).get(logical_path(side["artifact"]))
        if listed is None or listed["role"] != native_images.IMAGE_ROLE:
            raise ImageError("image-not-in-receipt", slot)
        destination = work / "images" / slot / f"{identifier}.ppm"
        copy_hashed(directory / listed["path"], destination, listed["sha256"])
        prepared[slot] = {"job": side["job"], "build": side["build"], "capture": side["capture"],
                          "path": f"images/{slot}/{identifier}.ppm"}
    return pair_images(prepared, lambda relative: work / relative)


def _apply_decisions(pairs: list[dict], decisions: Mapping[str, Mapping[str, Any]]) -> list[dict]:
    known = {pair["id"] for pair in pairs}
    for identifier in decisions:
        if identifier not in known:
            raise BundleError("decision-for-unknown-pair", identifier)
    return [{**pair, "decision": native_images.check_decision(decisions[pair["id"]])
             if pair["id"] in decisions else pair["decision"]} for pair in pairs]


def _write_review(plan: Plan, entries: Mapping[str, dict], pairs: list[dict], work: Path) -> None:
    thumbs = work / "review" / "thumbs"
    thumbs.mkdir(parents=True)
    rows = []
    for pair in pairs:
        cells = []
        for slot in native_images.SLOTS:
            name = f"{pair['id']}.{slot}.png"
            atomic_write_bytes(thumbs / name, native_images.thumbnail_png(work / pair[slot]["path"]),
                               exclusive=True)
            cells.append(f'<td><a href="../{html.escape(pair[slot]["path"], quote=True)}">'
                         f'<img src="thumbs/{html.escape(name, quote=True)}" alt="{slot}"></a>'
                         f'<br>{html.escape(pair[slot]["build"])}</td>')
        key = ", ".join(f"{html.escape(str(name))}={html.escape(str(value))}"
                        for name, value in sorted(pair["key"].items()))
        decision = pair["decision"]
        rows.append(f"<tr><td>{html.escape(pair['id'])}<br>{key}<br>expected: "
                    f"{html.escape(pair['expected_component'])}</td>{''.join(cells)}"
                    f"<td>{html.escape(decision['decision'])}: {html.escape(decision['reason'])}</td></tr>")
    jobs = "".join(f"<tr><td>{html.escape(job_id)}</td><td>{html.escape(entry['state'])}</td>"
                   f"<td>{html.escape(entry['reason'])}</td></tr>" for job_id, entry in sorted(entries.items()))
    page = ("<!doctype html><html><head><meta charset=\"utf-8\"><title>Native evidence review</title>"
            "</head><body><h1>Native evidence review</h1>"
            f"<p>Plan {html.escape(plan.digest)} ({html.escape(plan.mode)}), candidate "
            f"{html.escape(plan.candidate)}</p><h2>Pairs</h2><table border=\"1\">{''.join(rows)}</table>"
            f"<h2>Jobs</h2><table border=\"1\">{jobs}</table></body></html>\n")
    atomic_write_bytes(work / "review" / "index.html", page.encode("utf-8"), exclusive=True)


def _build_manifest(plan: Plan, entries: dict[str, dict], pairs: list[dict], work: Path,
                    limitations: list[str]) -> dict:
    artifacts = [{"length": (work / name).stat().st_size, "path": name, "sha256": file_sha256(work / name)}
                 for name in scan_tree(work) if name not in UNLISTED_OK]
    results = issue_results(plan, entries, pairs)
    states = [result["state"] for result in results.values()]
    invalid = {job_id: entry["invalid"] for job_id, entry in sorted(entries.items()) if entry["invalid"]}
    manifest = {
        "schema": MANIFEST_SCHEMA, "plan_sha256": plan.digest, "candidate": plan.candidate, "mode": plan.mode,
        "lane_roots": {lane: f"lanes/{lane}" for lane in sorted(plan.document["lanes"])},
        "artifacts": artifacts, "jobs": {job_id: entries[job_id] for job_id in sorted(entries)},
        "pairs_sha256": file_sha256(work / "pairs.json"), "issues": results, "limitations": limitations,
        "expected_jobs": len(plan.jobs), "observed_jobs": sum(1 for e in entries.values() if e["receipt_sha256"]),
        "missing": sorted(job_id for job_id, e in entries.items() if e["reason"] == "no-receipt"),
        "failed": sorted(job_id for job_id, e in entries.items() if e["state"] == "fail"),
        "invalid": invalid,
        "verdict": {"machine_state": combine_states(states) if states else "blocked"},
    }
    manifest["verdict"]["exit_code"] = exit_code(manifest)
    return manifest


# --------------------------------------------------------------------------
# Verify
# --------------------------------------------------------------------------

class Verified:
    def __init__(self, digest: str, manifest: dict, plan: Plan) -> None:
        self.digest, self.manifest, self.plan = digest, manifest, plan


def bundle_digest(root: Path | str) -> str:
    return file_sha256(Path(root) / "manifest.json")


def verify_bundle(root: Path | str, *, recompute: bool = True) -> Verified:
    """Re-derive the bundle from its bytes; raise `BundleError(reason)` on the first defect.

    Checks every listed digest, refuses unlisted files, links and special files,
    re-judges each job and pair from its own evidence (so a swapped image, an
    altered byte, a wrong-class receipt or a forged verdict cannot stand), and
    recomputes the issue results. `recompute=False` skips family observe/reduce.
    """
    root = Path(root)
    if not root.is_dir() or root.is_symlink():
        raise BundleError("not-a-bundle", root.name)
    names = scan_tree(root)
    manifest, raw = read_json_file(root / "manifest.json")
    expect_mapping(manifest, "manifest", _MANIFEST_FIELDS, _MANIFEST_FIELDS)
    if manifest["schema"] != MANIFEST_SCHEMA:
        raise BundleError("wrong-manifest-schema")
    if raw != canonical_bytes(manifest):
        raise BundleError("manifest-not-canonical")
    listed = {}
    for item in manifest["artifacts"]:
        expect_mapping(item, "artifact", ("length", "path", "sha256"), ("length", "path", "sha256"))
        name = logical_path(item["path"])
        if name in listed:
            raise BundleError("duplicate-artifact", name)
        listed[name] = item
    for name, item in listed.items():
        path = root / name
        if not os.path.lexists(path):
            raise BundleError("artifact-missing", name)
        if path.stat().st_size != item["length"] or file_sha256(path) != item["sha256"]:
            raise BundleError("artifact-digest-mismatch", name)
    extra = [name for name in names if name not in listed and name not in UNLISTED_OK]
    if extra:
        raise BundleError("unlisted-file", extra[0])
    try:
        plan = Plan.load((root / "plan.json").read_bytes())
    except (OSError, NativeBatchError) as error:
        raise BundleError("bad-plan", getattr(error, "reason", type(error).__name__)) from error
    if (plan.digest != manifest["plan_sha256"] or plan.candidate != manifest["candidate"]
            or plan.mode != manifest["mode"]):
        raise BundleError("plan-binding-mismatch")
    entries, documents = {}, {}
    for job in plan.jobs:
        recorded = manifest["jobs"].get(job.id)
        if recorded is None:
            raise BundleError("job-missing-from-manifest", job.id)
        expect_mapping(recorded, "job entry", _ENTRY_FIELDS, _ENTRY_FIELDS)
        entry, document = evaluate_job(plan, job, job_directory(root, job.id), root)
        if entry["invalid"] != recorded["invalid"]:
            raise BundleError(entry["invalid"] or "unexpected-invalid-record", job.id)
        if (entry["receipt_sha256"] != recorded["receipt_sha256"]
                or entry["observations_sha256"] != recorded["observations_sha256"]):
            raise BundleError("job-evidence-mismatch", job.id)
        entries[job.id] = entry
        if document is not None:
            documents[job.id] = document
            if recompute:
                stored, _ = read_json_file(job_directory(root, job.id) / "observations.json")
                if canonical_digest(stored) != entry["observations_sha256"]:
                    raise BundleError("observations-mismatch", job.id)
    if set(manifest["jobs"]) != {job.id for job in plan.jobs}:
        raise BundleError("unplanned-job-in-manifest")
    pairs = _verify_pairs(plan, manifest, root, entries)
    if recompute:
        reduce_states(plan, entries, documents)
    for job_id, recorded in manifest["jobs"].items():
        if recompute and (entries[job_id]["state"] != recorded["state"]
                          or entries[job_id]["reason"] != recorded["reason"]):
            raise BundleError("state-mismatch", job_id)
        if recorded["state"] == "pass" and not recorded["receipt_sha256"]:
            raise BundleError("pass-without-native-evidence", job_id)
    if recompute and manifest["issues"] != issue_results(plan, manifest["jobs"], pairs):
        raise BundleError("issue-result-mismatch")
    if (root / "signoff.json").exists():
        _check_signoff_binding(root, manifest, plan, pairs)
    return Verified(file_sha256(root / "manifest.json"), manifest, plan)


def _verify_pairs(plan: Plan, manifest: Mapping[str, Any], root: Path, entries: Mapping[str, dict]) -> list[dict]:
    document, _ = read_json_file(root / "pairs.json")
    expect_mapping(document, "pairs", ("pairs", "schema"), ("pairs", "schema"))
    if document["schema"] != native_images.PAIRS_SCHEMA:
        raise BundleError("wrong-pairs-schema")
    if file_sha256(root / "pairs.json") != manifest["pairs_sha256"]:
        raise BundleError("pairs-digest-mismatch")
    seen: dict[str, str] = {}
    ids: set[str] = set()
    for pair in document["pairs"]:
        try:
            native_images.check_record_shape(pair)
        except ImageError as error:
            raise BundleError("bad-pair-record", error.reason) from error
        if pair["id"] in ids:
            raise BundleError("duplicate-pair", pair["id"])
        ids.add(pair["id"])
        spec = {"key": pair["key"], "expected_component": pair["expected_component"],
                "required": pair["required"],
                **{slot: {name: pair[slot][name] for name in ("path", "job", "build", "capture")}
                   for slot in native_images.SLOTS}}
        try:
            rebuilt = pair_images(spec, lambda relative: _bundle_file(root, relative))
        except ImageError as error:
            raise BundleError(error.reason, pair["id"]) from error
        rebuilt["decision"] = pair["decision"]
        if rebuilt != pair:
            raise BundleError("pair-record-mismatch", pair["id"])
        for slot in native_images.SLOTS:
            side = pair[slot]
            if seen.setdefault(slot + side["sha256"], pair["id"]) != pair["id"]:
                raise BundleError("image-reused", pair["id"])
            if side["job"] not in entries or not (job_directory(root, side["job"]) / "receipt.json").exists():
                raise BundleError("pair-image-job-missing", pair["id"])
            listed = [item for item in receipt_artifacts(job_directory(root, side["job"])).values()
                      if item["role"] == native_images.IMAGE_ROLE and item["sha256"] == side["sha256"]]
            if not listed:
                raise BundleError("pair-image-not-in-receipt", pair["id"])
    return document["pairs"]


def _bundle_file(root: Path, relative: str) -> Path:
    path = root / logical_path(relative)
    if not path.is_file():
        raise ImageError("image-missing", relative)
    return path


# --------------------------------------------------------------------------
# Sign-off
# --------------------------------------------------------------------------

def review_digest(root: Path | str) -> str:
    """The digest of the review inputs: the pair records and their decisions."""
    return file_sha256(Path(root) / "pairs.json")


def _check_signoff_binding(root: Path, manifest: Mapping[str, Any], plan: Plan, pairs: list[dict]) -> None:
    signoff, _ = read_json_file(root / "signoff.json")
    expect_mapping(signoff, "signoff", _SIGNOFF_FIELDS, _SIGNOFF_FIELDS)
    if signoff["schema"] != SIGNOFF_SCHEMA:
        raise BundleError("wrong-signoff-schema")
    if (signoff["bundle_sha256"] != file_sha256(root / "manifest.json")
            or signoff["review_sha256"] != review_digest(root)
            or signoff["candidate"] != plan.candidate):
        raise BundleError("signoff-binding-mismatch")
    if signoff["issues"] != issue_results(plan, manifest["jobs"], pairs, signoff["approved_issues"]):
        raise BundleError("signoff-result-mismatch")


_SIGNOFF_FIELDS = ("schema", "bundle_sha256", "review_sha256", "candidate", "approved_issues",
                   "reviewer", "decision", "reason", "issues", "verdict")


def check_approval(approval: Any) -> dict:
    expect_mapping(approval, "approval", ("schema", "bundle_sha256", "review_sha256", "candidate",
                                          "issues", "reviewer", "decision", "reason"),
                   ("schema", "bundle_sha256", "review_sha256", "candidate", "issues", "reviewer",
                    "decision"))
    if approval["schema"] != APPROVAL_SCHEMA:
        raise BundleError("wrong-approval-schema")
    expect_mapping(approval["reviewer"], "reviewer", ("id", "role"), ("id", "role"))
    if approval["decision"] not in ("approve", "reject"):
        raise BundleError("bad-approval-decision")
    if (not isinstance(approval["issues"], list)
            or any(isinstance(n, bool) or not isinstance(n, int) for n in approval["issues"])):
        raise BundleError("bad-approval-issues")
    return approval


def sign_bundle(root: Path | str, approval: Any, out: Path | str) -> tuple[dict, int]:
    """Emit a signed edition of `root` at `out` from a separately supplied approval.

    Returns `(signoff, exit code)`. Exit 0 only for an explicit approval bound to
    the exact bundle and review digests, a candidate match, a reviewer trusted by
    the plan, and every approved issue passing its machine check. A missing trust
    binding stays pending (3); a rejection or a failing issue is 1.
    """
    root, out = Path(root), Path(out)
    verified = verify_bundle(root)
    plan, manifest = verified.plan, verified.manifest
    approval = check_approval(approval)
    if (approval["bundle_sha256"] != verified.digest or approval["review_sha256"] != review_digest(root)
            or approval["candidate"] != plan.candidate):
        raise BundleError("approval-binding-mismatch")
    known = {int(number) for number in manifest["issues"]}
    if not set(approval["issues"]) <= known:
        raise BundleError("approval-for-unknown-issue")
    trusted = plan.document["reviewers"].get(approval["reviewer"]["id"])
    pairs = read_json_file(root / "pairs.json")[0]["pairs"]
    if approval["decision"] == "reject":
        approved: list[int] = []
        code = EXIT_INVALID
    elif trusted != approval["reviewer"]["role"]:
        approved, code = [], EXIT_INCOMPLETE
    else:
        approved = sorted(set(approval["issues"]))
        passing = all(manifest["issues"][str(n)]["state"] == "pass" for n in approved)
        code = EXIT_OK if approved and passing and plan.mode == "native" else EXIT_INCOMPLETE
        if not passing:
            approved = [n for n in approved if manifest["issues"][str(n)]["state"] == "pass"]
    results = issue_results(plan, manifest["jobs"], pairs, approved)
    signoff = {"schema": SIGNOFF_SCHEMA, "bundle_sha256": verified.digest, "review_sha256": review_digest(root),
               "candidate": plan.candidate, "approved_issues": approved,
               "reviewer": dict(approval["reviewer"]), "decision": approval["decision"],
               "reason": approval.get("reason", ""), "issues": results,
               "verdict": {"exit_code": code,
                           "passed": bool(results) and all(r["passed"] for r in results.values())}}
    if os.path.lexists(out):
        raise BundleError("stale-output", out.name)
    work = out.parent / f".{out.name}.partial-{uuid.uuid4().hex[:8]}"
    for name in scan_tree(root):
        copy_hashed(root / name, work / name)
    atomic_write_bytes(work / "signoff.json", canonical_bytes(signoff), exclusive=True)
    os.rename(work, out)
    return signoff, code


# Single-host measurements use the same strict files, canonical digest and
# detached owner approval as batch jobs. The observer replays domain checks
# on the raw artifacts both at collection and on every subsequent review.
MEASUREMENT_SCHEMA = "luminumbra.native_measurement.v1"


def measurement_files(root: Path) -> dict:
    if root.is_symlink() or not root.is_dir():
        raise BundleError("invalid-measurement-directory")
    result = {}
    for name in scan_tree(root):
        if name in ("measurement.json", "approval.json"):
            continue
        path = root / logical_path(name)
        if path.stat().st_nlink != 1:
            raise BundleError("linked-artifact", name)
        result[name] = {"bytes": path.stat().st_size, "sha256": file_sha256(path)}
    if not result or len({name.casefold() for name in result}) != len(result):
        raise BundleError("missing-or-ambiguous-artifacts")
    return result


def measurement_record(root, kind, candidate, machine, binaries, observe):
    import re
    if (not isinstance(candidate, str) or not re.fullmatch("[a-f0-9]{40}", candidate)
            or candidate == plan_module.ZERO_SHA):
        raise BundleError("invalid-candidate")
    fields = ("host", "system", "release", "architecture")
    expect_mapping(machine, "machine", fields, fields)
    if any(not isinstance(s, str) or not s.strip() for s in machine.values()):
        raise BundleError("missing-machine")
    if not isinstance(binaries, dict) or not binaries or not all(
            is_sha256(v) and v != "0" * 64 for v in binaries.values()):
        raise BundleError("invalid-executable-hash")
    files = measurement_files(root)
    result, checklist = observe(root, candidate, machine, binaries, files)
    return {"schema": MEASUREMENT_SCHEMA, "kind": kind, "candidate": candidate,
            "machine": machine, "binaries": binaries, "files": files, "result": result,
            "checklist": checklist}


def publish_measurement(root, kind, candidate, machine, binaries, observe):
    record = measurement_record(root, kind, candidate, machine, binaries, observe)
    atomic_write_bytes(root / "measurement.json", canonical_bytes(record), exclusive=True)
    if record["checklist"]:
        form = {"schema": APPROVAL_SCHEMA, "bundle_sha256": canonical_digest(record),
                "candidate": candidate, "reviewer": {"id": "", "role": "owner"},
                "issues": [], "review_sha256": canonical_digest(record["checklist"]),
                "decision": "", "reason": "", "checked": []}
        atomic_write_bytes(root / "approval.json", canonical_bytes(form), exclusive=True)
    return record


def verify_measurement(root, kind, candidate, observe):
    record, _ = read_json_file(root / "measurement.json")
    if not isinstance(record, dict):
        raise BundleError("invalid-measurement")
    expected = measurement_record(root, kind, candidate, record.get("machine"),
                                  record.get("binaries"), observe)
    if canonical_bytes(record) != canonical_bytes(expected):
        raise BundleError("measurement-mismatch")
    if not record["checklist"]:
        if (root / "approval.json").exists():
            raise BundleError("unexpected-approval")
        return record
    form, _ = read_json_file(root / "approval.json")
    if not isinstance(form, dict) or form.pop("checked", None) != record["checklist"]:
        raise BundleError("incomplete-checklist")
    check_approval(form)
    reviewer = form["reviewer"]
    if (reviewer["role"] != "owner" or not isinstance(reviewer["id"], str)
            or not reviewer["id"].strip() or form["candidate"] != candidate or form["issues"]
            or form["bundle_sha256"] != canonical_digest(record)
            or form["review_sha256"] != canonical_digest(record["checklist"])
            or not isinstance(form.get("reason", ""), str)):
        raise BundleError("unbound-owner-decision")
    if form["decision"] == "reject":
        raise BundleError("owner-veto", form.get("reason", ""))
    return record
