#!/usr/bin/env python3
"""Checks how the clothes of an exported character behave in its clips.

    python3 -I -B tools/assets/character_look_check.py figure.glb --processor asset_processor
    python3 -I -B tools/assets/character_look_check.py figure.glb --processor asset_processor \
        --parts figure.parts.json --checks tools/assets/character_looks/<race>.json

The figure is measured as the game shows it: --processor is the asset_processor, which compiles
a copy of the figure, and the compiled mesh and clips are read and sampled with the rules of the
runtime in float32 (tools/assets/character_runtime.py). Weights, morph defaults, joint order and
the rotation arc are therefore the importer's and the runtime's, not copies of them.

Without --checks it runs the one check every figure gets: a coat or cape corner must not jump
from one frame to the next. Its limit is not taken from the cloth's own movement. A panel is moved
by the limb that pushes it and by its weight, so in one frame it can go no further than the
fastest point of that limb under the cloth goes in the same clip, plus what cloth of that length
does when it swings down freely from 45 degrees: sqrt(2 g L (1 - cos 45)). The same number limits
the change of that movement between two frames.

With --parts and --checks it also runs the listed checks. A check names the parts of the figure it
looks at (a name stands for every part that begins with it) and its limit:

* ground         the lowest point stays at the floor in every frame of a clip,
* crossings      how many mesh edges of one part pass through another part,
* islands        nothing shows as a spot closed in on all sides by the cover,
* visible_share  how much of a part is not hidden from the front in the first frame of a clip,
* outline        the side outline of a part has no deep notch, so it reads as one piece,
* folds          how many mesh edges of a part are folded sharper than 50 degrees,
* bare_band      how much of a part shows in the band just under the top of its cover.

The parts file belongs to one export: {"schema": "luminumbra.character_parts.v1", "vertices": N,
"parts": [[name, first vertex, count], ...]} for the most detailed level. Both files are made with
the figure and are not committed; the limits are. The command fails if any check fails.
"""

from __future__ import annotations

import argparse
import itertools
import json
import math
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
from collections.abc import Iterator
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import character_runtime as runtime

PARTS_SCHEMA = "luminumbra.character_parts.v1"
LOOKS_SCHEMA = "luminumbra.character_looks.v1"
FRAMES_PER_SECOND = 60
GRAVITY = 9.81
MAX_GLB_BYTES = 512 * 1024 * 1024
MAX_GLB_JSON_BYTES = 16 * 1024 * 1024
MAX_JSON_BYTES = 4 * 1024 * 1024
MAX_COMPILED_BYTES = 256 * 1024 * 1024
MAX_ARRAY_BYTES = 512 * 1024 * 1024
PROCESSOR_SECONDS = 600
# Use the importer's morph mesh bounds across all LOD0 primitives.
MAX_VERTICES = 1_000_000
MAX_INDICES = 3_000_000
MAX_BATCH_SAMPLES = 1_000_000
MAX_FRAMES = 6000
MAX_SKINNED_SAMPLES = 32_000_000
GLB_MAGIC = b"glTF"
GLB_VERSION = 2
JSON_CHUNK = 0x4E4F534A
# Cloth hung on joints with these names, the joint it hangs from, and the limb that pushes it.
CLOTH = (
    ("coat", ("skirt_", "hem_"), ("hips",), ("thigh_", "shin_", "foot_")),
    ("cape", ("cape_",), ("chest", "spine_2", "spine"), ("upper_arm_", "forearm_", "hand_")),
)


class CheckError(RuntimeError):
    pass


class ArrayBudget:
    """Charge expanded arrays at eight bytes per component, and files at one byte per byte."""

    def __init__(self, used: int = 0) -> None:
        self.used = used

    def reserve_bytes(self, what: str, size: int) -> None:
        if size > MAX_ARRAY_BYTES - self.used:
            raise CheckError(f"{what} exceeds the array budget ({MAX_ARRAY_BYTES} bytes)")
        self.used += size

    def reserve(self, what: str, *shape: int) -> None:
        self.reserve_bytes(what, math.prod(shape) * 8)


def skinned_samples(frames: int, vertices: int, cached: int = 0) -> int:
    samples = cached + frames * vertices
    if samples > MAX_SKINNED_SAMPLES:
        raise CheckError("too many skinned vertex samples to allocate")
    return samples


def batches(indices: np.ndarray, samples_per_item: int) -> Iterator[np.ndarray]:
    """Bound temporary products such as the edge by triangle intersection table."""
    count = max(1, MAX_BATCH_SAMPLES // samples_per_item)
    for start in range(0, len(indices), count):
        yield indices[start : start + count]


def open_regular(path: Path, limit: int, kind: str):
    flags = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0)
    stream = os.fdopen(os.open(path, flags), "rb")
    try:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode):
            raise CheckError(f"{path} is not a regular file")
        if info.st_size > limit:
            raise CheckError(f"{path} exceeds the {kind} size limit ({limit} bytes)")
    except BaseException:
        stream.close()
        raise
    return stream, info.st_size


def read_bounded(path: Path, limit: int, kind: str) -> bytes:
    stream, _ = open_regular(path, limit, kind)
    with stream:
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise CheckError(f"{path} exceeds the {kind} size limit ({limit} bytes)")
    return data


def _reject_json_constant(token: str) -> None:
    raise CheckError(f"invalid JSON constant {token!r}")


def _json_number(token: str) -> int | float:
    # Check the text before converting an arbitrarily long integer. Keep indices integral.
    number = float(token)
    if not math.isfinite(number):
        raise CheckError("JSON numbers must be finite and fit in a float")
    return number if any(c in token for c in ".eE") else int(token)


def parse_json_object(raw: bytes, what: str) -> dict:
    try:
        document = json.loads(
            raw.decode("utf-8").rstrip(" \t\r\n\0"),
            parse_constant=_reject_json_constant,
            parse_float=_json_number,
            parse_int=_json_number,
        )
    except RecursionError:
        raise CheckError(f"{what} is nested too deeply") from None
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise CheckError(f"{what} is not valid JSON: {error}") from None
    if not isinstance(document, dict):
        raise CheckError(f"{what} must be a JSON object")
    return document


def read_json(path: Path, what: str) -> dict:
    return parse_json_object(read_bounded(path, MAX_JSON_BYTES, "JSON"), what)


def read_glb_document(path: Path) -> dict:
    """The JSON chunk of a GLB, found by walking the chunk headers. The binary chunk stays on
    disk: the importer reads it, and this tool only reads what the importer wrote."""
    stream, size = open_regular(path, MAX_GLB_BYTES, "GLB")
    with stream:
        head = stream.read(12)
        if len(head) < 12 or head[:4] != GLB_MAGIC:
            raise CheckError(f"{path} is not a binary glTF file")
        _, version, declared_length = struct.unpack("<4sII", head)
        if version != GLB_VERSION:
            raise CheckError(f"{path} has unsupported GLB version {version}")
        if declared_length != size:
            raise CheckError(f"{path} has a truncated or mismatched GLB header length")
        offset = 12
        document = None
        while offset < size:
            stream.seek(offset)
            header = stream.read(8)
            if len(header) < 8:
                raise CheckError(f"{path} has a truncated GLB chunk header")
            chunk_length, chunk_type = struct.unpack("<II", header)
            offset += 8
            end = offset + chunk_length
            if end > size:
                raise CheckError(f"{path} has a truncated GLB chunk")
            if document is None and chunk_type != JSON_CHUNK:
                raise CheckError(f"{path} must start with a JSON chunk")
            if chunk_type == JSON_CHUNK:
                if document is not None:
                    raise CheckError(f"{path} must contain exactly one JSON chunk")
                if chunk_length > MAX_GLB_JSON_BYTES:
                    raise CheckError(f"{path} exceeds the GLB JSON size limit")
                document = parse_json_object(stream.read(chunk_length), f"{path} JSON chunk")
            offset = end
    if document is None:
        raise CheckError(f"{path} must start with a JSON chunk")
    return document


def object_list(doc: dict, key: str) -> list[dict]:
    items = doc.get(key, [])
    if not isinstance(items, list) or any(not isinstance(item, dict) for item in items):
        raise CheckError(f"glTF '{key}' must be a list of JSON objects")
    return items


def finite_number(value: object, limit: float = sys.float_info.max) -> bool:
    # Python compares large ints to floats safely, but math.isfinite converts them first.
    return type(value) in (int, float) and -limit <= value <= limit


def compile_figure(processor: Path, glb: Path, work: Path) -> Path:
    """Run the importer on a copy of the figure that has nothing beside it, so that no rig
    source next to the original changes what is compiled. Returns the .lmesh it wrote."""
    if not processor.is_file():
        raise CheckError(f"--processor {processor} is not a file")
    processor = processor.absolute()  # it runs from the work folder
    source, mesh = work / "figure.glb", work / "figure.lmesh"
    shutil.copyfile(glb, source)
    try:
        done = subprocess.run(
            [str(processor), str(source), str(mesh), "--skinned-morph"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=PROCESSOR_SECONDS,
            cwd=work,
            check=False,
        )
    except subprocess.TimeoutExpired:
        raise CheckError(
            f"{processor.name} took more than {PROCESSOR_SECONDS} s on {glb}"
        ) from None
    if done.returncode != 0 or not mesh.is_file():
        said = (done.stderr + done.stdout).strip()[-800:]
        raise CheckError(f"{processor.name} refused {glb} (exit {done.returncode}): {said}")
    return mesh


class Figure:
    """The skinned LOD0 mesh with its clips, as the importer compiled them. Up is +y and the
    figure looks along +z. Close it to remove the compiled files."""

    def __init__(self, path: Path, processor: Path) -> None:
        self.doc = read_glb_document(path)
        labels: dict[int, str] = {}
        for i, node in enumerate(object_list(self.doc, "nodes")):
            raw = node.get("name")
            if raw is not None and not isinstance(raw, str):
                raise CheckError(f"node {i} name must be a string")
            label = raw or f"joint{i}"  # the importer's JointName
            labels.setdefault(runtime.fnv1a(label), label)
        self.work = tempfile.TemporaryDirectory(prefix="look-check-")
        self.loaded: tuple[str, runtime.Clip] | None = None
        try:
            self.load(path, processor, labels)
        except BaseException:
            self.close()
            raise

    def load(self, path: Path, processor: Path, labels: dict[int, str]) -> None:
        work = Path(self.work.name)
        compiled = compile_figure(processor, path, work)
        try:
            mesh = runtime.Mesh(runtime.read_file(compiled, MAX_COMPILED_BYTES), compiled.name)
        except runtime.FormatError as error:
            raise CheckError(str(error)) from None
        if len(mesh.vertices) > MAX_VERTICES or len(mesh.indices) > MAX_INDICES:
            raise CheckError("the figure exceeds the LOD0 geometry limit")
        if not len(mesh.morph_names):
            raise CheckError("the figure has no morph targets")
        joints, count = len(mesh.joints), len(mesh.vertices)
        self.geometry = ArrayBudget()
        for what, shape in (
            ("points", (count, 3)),
            ("skin joints", (count, 4)),
            ("skin weights", (count, 4)),
            ("triangles", (len(mesh.indices) // 3, 3)),
            ("inverse bind matrices", (joints, 16)),
            ("morph targets", (len(mesh.morph_names), count, 3)),
        ):
            self.geometry.reserve(what, *shape)
        self.points = mesh.vertices["position"].astype(float)
        self.skin_joints = mesh.vertices["joints"].astype(int)
        self.skin_weights = mesh.skin_weights()
        self.triangles = mesh.indices.reshape(-1, 3).astype(int)
        self.inverse = mesh.joints["inverse"].reshape(-1, 4, 4).transpose(0, 2, 1).astype(float)
        self.deltas = np.ascontiguousarray(mesh.deltas["position"])
        self.names = [labels.get(int(h), "") for h in mesh.joints["hash"]]
        self.skeleton = mesh.skeleton()
        self.clips: dict[str, Path] = {}
        for i, animation in enumerate(object_list(self.doc, "animations")):
            raw = animation.get("name")
            if raw is not None and not isinstance(raw, str):
                raise CheckError(f"animation {i} name must be a string")
            file = work / f"figure.{raw or f'anim{i}'}.lanim"
            if file.is_file():
                self.clips[raw or f"anim{i}"] = file

    def close(self) -> None:
        self.loaded = None
        self.work.cleanup()

    def __enter__(self) -> "Figure":
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def clip(self, name: str, budget: ArrayBudget) -> runtime.Clip:
        """One compiled clip. Only the last one read is kept, and its bytes are charged."""
        if name not in self.clips:
            raise CheckError(f"the figure has no '{name}' clip")
        path = self.clips[name]
        budget.reserve_bytes(f"clip '{name}'", path.stat().st_size)
        if self.loaded is None or self.loaded[0] != name:
            self.loaded = None
            try:
                data = runtime.read_file(path, MAX_COMPILED_BYTES)
                self.loaded = (name, runtime.Clip(data, name))
            except runtime.FormatError as error:
                raise CheckError(str(error)) from None
        clip = self.loaded[1]
        if clip.duration <= 0:
            raise CheckError(f"'{name}' has no duration to sample")
        return clip

    def length(self, clip: str) -> float:
        return float(self.clip(clip, ArrayBudget(self.geometry.used)).duration)

    def sample(
        self, clip: str, frames: int, *, budget: ArrayBudget | None = None
    ) -> tuple[np.ndarray, np.ndarray]:
        """The joint palette of the game and its byte morph weights at evenly spaced times
        around the clip: float32 (frames, joints, 16) column-major, and (frames, targets)."""
        if type(frames) is not int or frames <= 0:
            raise CheckError("frames must be a positive integer")
        if frames > MAX_FRAMES:
            raise CheckError(f"frames exceeds the limit ({MAX_FRAMES})")
        if budget is None:
            budget = ArrayBudget(self.geometry.used)
        compiled = self.clip(clip, budget)
        # The world matrices are kept while the palette is built from them.
        budget.reserve("world and joint matrices", frames, 2 * len(self.skeleton.joints), 16)
        budget.reserve("morph weights", frames, len(self.skeleton.morph_names))
        times = runtime.frame_times(compiled.duration, frames)
        palette, morph = runtime.pose_palette(self.skeleton, compiled, times)
        if not np.isfinite(palette).all():
            raise CheckError(f"'{clip}' has invalid transforms")
        return palette, morph

    def matrices(self, palette: np.ndarray, joint: int) -> np.ndarray:
        """The skin matrices of one joint (world times inverse bind) in every frame, row-major in
        double precision. They take a point of the bind pose to where the game shows it."""
        return palette[:, joint].astype(float).reshape(-1, 4, 4).transpose(0, 2, 1)

    def skinned(
        self, palette: np.ndarray, morphs: np.ndarray, vertices: np.ndarray | None = None
    ) -> np.ndarray:
        count = len(self.points) if vertices is None else len(vertices)
        samples = skinned_samples(len(palette), count)
        budget = ArrayBudget(self.geometry.used + palette.nbytes + morphs.nbytes)
        budget.reserve("skinned vertices", samples, 3)
        pick = slice(None) if vertices is None else vertices
        points = self.points[pick].astype(runtime.F32)
        joints, weights = self.skin_joints[pick], self.skin_weights[pick].astype(float)
        deltas = self.deltas[:, pick]
        out = np.zeros((len(palette), len(points), 3))
        for f, m in enumerate(palette):
            base = runtime.morph_positions(points, deltas, morphs[f]).astype(float)
            for k in range(joints.shape[1]):
                a = m[joints[:, k]].astype(float).reshape(-1, 4, 4)  # [vertex][column][row]
                moved = np.einsum("nci,nc->ni", a[:, :3, :3], base) + a[:, 3, :3]
                out[f] += weights[:, k : k + 1] * moved
        return out


def cloth_groups(figure: Figure) -> tuple[np.ndarray, list]:
    """The cloth of the figure: for each kind its vertices, hanging joint and pushing limbs."""
    names = figure.names
    index = {n: i for i, n in enumerate(names)}
    rest = np.linalg.inv(figure.inverse)[:, :3, 3]
    groups = []
    for cloth, prefixes, parents, limb in CLOTH:
        hung = [i for i, n in enumerate(names) if n.startswith(prefixes)]
        if not hung:
            continue
        weight = (figure.skin_weights * np.isin(figure.skin_joints, hung)).sum(1)
        vertices = np.nonzero(weight >= 0.5)[0]
        if not len(vertices):
            raise CheckError(f"the {cloth} has no vertices to sample")
        parent = next((index[p] for p in parents if p in index), None)
        chains = [[index.get(j + side) for j in limb] for side in "lr"]
        if parent is None or any(None in c for c in chains):
            raise CheckError(f"the {cloth} hangs on a skeleton without {parents[0]} or {limb}")
        groups.append((cloth, vertices, parent, chains))
    return rest, groups


def clip_rows(figure: Figure, clip: str, rest: np.ndarray, groups: list) -> list[dict]:
    """The rows of one clip. The palette and everything derived from it belong to this call, so
    only one clip's arrays exist at a time."""
    duration = figure.length(clip)
    if not math.isfinite(duration) or duration * FRAMES_PER_SECOND > MAX_FRAMES:
        raise CheckError(f"'{clip}' exceeds the frame limit ({MAX_FRAMES})")
    frames = max(4, round(duration * FRAMES_PER_SECOND))
    for _, vertices, _, _ in groups:
        skinned_samples(frames, len(vertices))
    palette, morphs = figure.sample(clip, frames)
    rows = []
    for cloth, vertices, parent, chains in groups:
        inverse = np.linalg.inv(figure.matrices(palette, parent))

        def local(points: np.ndarray, m: np.ndarray = inverse) -> np.ndarray:
            return np.einsum("fij,fvj->fvi", m[:, :3, :3], points) + m[:, None, :3, 3]

        limb_step = longest = 0.0
        for chain in chains:
            top = rest[chain[0]]
            reach = np.linalg.norm(figure.points[vertices] - top, axis=1).max()
            longest = max(longest, reach)
            path = []
            for a, b in itertools.pairwise(chain):
                m = figure.matrices(palette, a)
                for u in np.linspace(0, 1, 9):
                    point = rest[a] * (1 - u) + rest[b] * u
                    if np.linalg.norm(point - top) <= reach:
                        path.append(np.einsum("fij,j->fi", m[:, :3, :3], point) + m[:, :3, 3])
            moved = local(np.stack(path, 1))
            step = np.linalg.norm(np.roll(moved, -1, 0) - moved, axis=2)
            limb_step = max(limb_step, step.max())
        swing = math.sqrt(2 * GRAVITY * longest * (1 - math.cos(math.pi / 4)))
        limit = limb_step + swing / FRAMES_PER_SECOND
        # Keep the complete cycle for each vertex, reducing over vertices as we go.
        steps = np.zeros(frames)
        change = 0.0
        for batch in batches(vertices, frames):
            x = local(figure.skinned(palette, morphs, batch))
            after, before = np.roll(x, -1, 0), np.roll(x, 1, 0)
            steps = np.maximum(steps, np.linalg.norm(after - x, axis=2).max(1))
            change = max(change, np.linalg.norm(after - 2 * x + before, axis=2).max())
        rows.append(
            {
                "clip": clip,
                "cloth": cloth,
                "step": steps.max(),
                "frame": int(steps.argmax()),
                "change": change,
                "limit": limit,
                "ok": bool(max(steps.max(), change) <= limit),
            }
        )
    return rows


def cloth_movement(figure: Figure) -> list[dict]:
    """Every clip at 60 frames a second, every cloth point: movement seen from its parent joint."""
    rest, groups = cloth_groups(figure)
    if groups and not figure.clips:
        raise CheckError("the clothing has no clips to sample")
    rows = []
    for clip in figure.clips:
        rows += clip_rows(figure, clip, rest, groups)
    return rows


def drawn(points: np.ndarray, depth: np.ndarray, triangles: np.ndarray, size: int) -> np.ndarray:
    """The nearest triangle at every pixel, -1 where there is none."""
    corners = points[triangles]
    longest = np.max([np.abs(corners[:, i] - corners[:, (i + 1) % 3]).max(1) for i in range(3)], 0)
    nearest = np.full(size * size, -1e9)
    image = np.full(size * size, -1)
    low = 0
    # Small triangles are drawn many at a time as evenly spaced points, large ones pixel by pixel.
    for m in (1, 2, 4, 8, 16, 32):
        use = (longest * 1.5 > low) & (longest * 1.5 <= m)
        low = m
        if not use.any():
            continue
        i, j = np.meshgrid(np.arange(m + 1), np.arange(m + 1), indexing="ij")
        inside = i + j <= m
        i, j = i[inside] / m, j[inside] / m
        mix = np.stack([1 - i - j, i, j], 1)
        for batch in batches(np.flatnonzero(use), len(mix)):
            at = np.rint(np.einsum("pk,tkc->tpc", mix, corners[batch]).reshape(-1, 2)).astype(int)
            near = np.einsum("pk,tk->tp", mix, depth[triangles[batch]]).ravel()
            source = np.repeat(batch, len(mix))
            seen = ((at >= 0) & (at < size)).all(1)
            pixel, near, source = at[seen, 0] * size + at[seen, 1], near[seen], source[seen]
            order = np.argsort(near, kind="stable")
            pixel, near, source = pixel[order], near[order], source[order]
            front = near >= nearest[pixel]
            nearest[pixel[front]] = near[front]
            image[pixel[front]] = source[front]
    image, nearest = image.reshape(size, size), nearest.reshape(size, size)
    for t in np.nonzero(longest * 1.5 > low)[0]:
        a, b, c = corners[t]
        area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])
        first = np.maximum(np.ceil(corners[t].min(0)), 0).astype(int)
        last = np.minimum(np.floor(corners[t].max(0)), size - 1).astype(int) + 1
        if abs(area) < 1e-9 or (first >= last).any():
            continue
        x, y = np.ogrid[first[0] : last[0], first[1] : last[1]]
        v = ((x - a[0]) * (c[1] - a[1]) - (y - a[1]) * (c[0] - a[0])) / area
        w = ((b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0])) / area
        near = depth[triangles[t]] @ np.stack([1 - v - w, v, w]).reshape(3, -1)
        near = near.reshape(v.shape)
        square = (slice(first[0], last[0]), slice(first[1], last[1]))
        front = (v >= -1e-9) & (w >= -1e-9) & (v + w <= 1 + 1e-9) & (near >= nearest[square])
        nearest[square][front] = near[front]
        image[square][front] = t
    return image


def look(
    points: np.ndarray,
    triangles: np.ndarray,
    azimuth: float,
    elevation: float,
    centre: np.ndarray,
    half: float,
    size: int,
) -> np.ndarray:
    """A square view `2 * half` metres wide. Azimuth 0 looks at the face, 90 at the left side."""
    a, e = math.radians(azimuth), math.radians(elevation)
    right = np.array([math.cos(a), 0.0, -math.sin(a)])
    towards = np.array([math.sin(a) * math.cos(e), math.sin(e), math.cos(a) * math.cos(e)])
    up = np.cross(towards, right)
    flat = np.stack([(points - centre) @ right, (points - centre) @ up], 1)
    return drawn(flat / half * size / 2 + size / 2, points @ towards, triangles, size)


def outside(free: np.ndarray) -> np.ndarray:
    """The free pixels that are joined to the edge of the picture."""
    found = np.zeros_like(free)
    found[0], found[-1] = free[0], free[-1]
    found[:, 0], found[:, -1] = free[:, 0], free[:, -1]
    while True:
        grown = found.copy()
        for axis in (0, 1):
            for flip in (False, True):
                f, g = np.moveaxis(free, axis, 0), np.moveaxis(grown, axis, 0)
                if flip:
                    f, g = f[::-1], g[::-1]
                for i in range(1, len(g)):
                    g[i] |= g[i - 1] & f[i]
        if (grown == found).all():
            return found
        found = grown


def crossings(points: np.ndarray, edges: np.ndarray, triangles: np.ndarray) -> int:
    """How many times one of the edges passes through one of the triangles."""
    if not len(edges) or not len(triangles):
        return 0
    a, b = points[edges[:, 0]], points[edges[:, 1]]
    v0, v1, v2 = (points[triangles[:, i]] for i in range(3))
    e1, e2 = v1 - v0, v2 - v0
    normal = np.cross(e1, e2)
    size = (normal * normal).sum(1) + 1e-30
    t_low, t_high = np.minimum(np.minimum(v0, v1), v2), np.maximum(np.maximum(v0, v1), v2)
    e_low, e_high = np.minimum(a, b), np.maximum(a, b)
    near = np.nonzero(((e_high >= t_low.min(0)) & (e_low <= t_high.max(0))).all(1))[0]
    total = 0
    for i in batches(near, len(triangles)):
        meet = np.ones((len(i), len(triangles)), bool)
        for d in range(3):
            meet &= e_high[i, None, d] >= t_low[None, :, d]
            meet &= e_low[i, None, d] <= t_high[None, :, d]
        p, q = np.nonzero(meet)
        p = i[p]
        da = ((a[p] - v0[q]) * normal[q]).sum(1)
        db = ((b[p] - v0[q]) * normal[q]).sum(1)
        through = da * db < 0
        p, q, da, db = p[through], q[through], da[through], db[through]
        x = a[p] + (b[p] - a[p]) * (da / (da - db))[:, None] - v0[q]
        u = (np.cross(x, e2[q]) * normal[q]).sum(1) / size[q]
        w = (np.cross(e1[q], x) * normal[q]).sum(1) / size[q]
        total += int(((u >= 0) & (w >= 0) & (u + w <= 1)).sum())
    return total


def view_angles(views: list) -> list:
    if not isinstance(views, list) or not views or any(
        not finite_number(angle) for angle in views
    ):
        raise CheckError("views must list at least one finite angle")
    return views


class Looks:
    """The checks of one race's limits file. Lengths in files are centimetres, areas cm2."""

    def __init__(self, figure: Figure, parts: dict) -> None:
        if not isinstance(parts, dict) or parts.get("schema") != PARTS_SCHEMA:
            raise CheckError(f"the parts file must have schema {PARTS_SCHEMA}")
        raw_parts = parts.get("parts")
        if not isinstance(raw_parts, list):
            raise CheckError("the parts file must list its parts")
        self.figure = figure
        name = np.full(len(figure.points), "", object)
        for entry in raw_parts:
            if not isinstance(entry, list) or len(entry) != 3:
                raise CheckError("each part entry must be [name, first, count]")
            part, first, count = entry
            if (
                not isinstance(part, str)
                or not part
                or type(first) is not int
                or type(count) is not int
                or first < 0
                or count < 0
                or first + count > len(name)
            ):
                raise CheckError("the parts file has an invalid part range")
            name[first : first + count] = part
        if type(parts.get("vertices")) is not int or parts["vertices"] != len(name) or (name == "").any():
            raise CheckError("the parts file belongs to another export")
        self.part = name[figure.triangles[:, 0]]
        self.poses: dict[tuple[str, int], np.ndarray] = {}
        self.cached_samples = 0

    def of(self, *names: str) -> np.ndarray:
        if not names or any(not isinstance(name, str) or not name for name in names):
            raise CheckError("part names must be nonempty strings")
        found = np.array([p.startswith(tuple(names)) for p in self.part])
        if not found.any():
            raise CheckError(f"no part begins with {' or '.join(names)}")
        return found

    def _of(self, names: list) -> np.ndarray:
        if not isinstance(names, list) or not names:
            raise CheckError("part names must be a nonempty list of strings")
        return self.of(*names)

    def pose(self, clip: str, frames: int) -> np.ndarray:
        if type(frames) is not int or frames <= 0:
            raise CheckError("frames must be a positive integer")
        if frames > MAX_FRAMES:
            raise CheckError(f"frames exceeds the limit ({MAX_FRAMES})")
        if (clip, frames) not in self.poses:
            samples = skinned_samples(frames, len(self.figure.points), self.cached_samples)
            budget = ArrayBudget(self.figure.geometry.used)
            budget.reserve("pose cache", samples, 3)
            pose = self.figure.sample(clip, frames, budget=budget)
            self.poses[clip, frames] = self.figure.skinned(*pose)
            self.cached_samples = samples
        return self.poses[clip, frames]

    def centre(self, points: np.ndarray, triangles: np.ndarray) -> np.ndarray:
        return points[np.unique(self.figure.triangles[triangles])].mean(0)

    def ground(self, clip: str, frames: int, below_cm: float, above_cm: float) -> tuple[bool, str]:
        low = 100 * self.pose(clip, frames)[:, :, 1].min(1)
        ok = low.min() > -below_cm and low.max() < above_cm
        text = f"lowest point between {low.min():.1f} and {low.max():.1f} cm"
        return ok, f"{text}; allowed -{below_cm} to {above_cm}"

    def crossings(
        self, clip: str, frames: int, parts: list, cover: list, fewer_than: int
    ) -> tuple[bool, str]:
        t = self.figure.triangles[self._of(parts)]
        pairs = np.sort(np.vstack([t[:, [0, 1]], t[:, [1, 2]], t[:, [2, 0]]]), 1)
        edges = np.unique(pairs, axis=0)
        sheet = self.figure.triangles[self._of(cover)]
        total = sum(crossings(x, edges, sheet) for x in self.pose(clip, frames))
        return total < fewer_than, f"{total} edges pass through; needs fewer than {fewer_than}"

    def islands(
        self, clip: str, frames: int, cover: list, views: list, less_than_cm2: float
    ) -> tuple[bool, str]:
        half, size, worst = 0.62, 420, (0.0, 0, 0)
        cloth = self._of(cover)
        angles = view_angles(views)
        for f, x in enumerate(self.pose(clip, frames)):
            centre = self.centre(x, cloth)
            for azimuth in angles:
                image = look(x, self.figure.triangles, azimuth, 0, centre, half, size)
                covered = (image >= 0) & cloth[np.maximum(image, 0)]
                if not covered.any():
                    raise CheckError(f"no cover visible in '{clip}' frame {f}, view {azimuth}")
                spot = ~covered & ~outside(~covered) & (image >= 0)
                worst = max(worst, (spot.sum() * (200 * half / size) ** 2, f, azimuth))
        text = f"largest {worst[0]:.1f} cm2 (frame {worst[1]} of {frames}, view {worst[2]})"
        return worst[0] < less_than_cm2, f"{text}; needs less than {less_than_cm2}"

    def visible_share(
        self, clip: str, parts: list, around: list, views: list, more_than: float
    ) -> tuple[bool, str]:
        x = self.pose(clip, 1)[0]
        part = self._of(parts)
        centre = self.centre(x, self._of(around))
        shares = []
        for azimuth in view_angles(views):
            image = look(x, self.figure.triangles, azimuth, 0, centre, 0.2, 700)
            alone = look(x, self.figure.triangles[part], azimuth, 0, centre, 0.2, 700)
            seen = (part[np.maximum(image, 0)] & (image >= 0)).sum()
            area = (alone >= 0).sum()
            if not area:
                raise CheckError(f"no part to measure in '{clip}' view {azimuth}")
            shares.append(seen / area)
        share = float(np.mean(shares))
        return share > more_than, f"{share:.0%} is not hidden; needs more than {more_than:.0%}"

    def outline(self, clip: str, parts: list, body: list, less_than_cm: float) -> tuple[bool, str]:
        half, size = 0.16, 600
        x = self.pose(clip, 1)[0]
        part_mask = self._of(parts)
        body_mask = self._of(body)
        both = np.nonzero(part_mask | body_mask)[0]
        outer = part_mask[both]
        centre = self.centre(x, part_mask)
        image = look(x, self.figure.triangles[both], 90, 0, centre, half, size)
        u, v = np.nonzero((image >= 0) & outer[np.maximum(image, 0)])
        if not len(u):
            raise CheckError(f"no outline to measure in '{clip}'")
        middle = self.centre(x, body_mask) - centre
        # Seen from the left side the picture's right is the figure's back.
        u, v = (
            u * 2 * half / size - half + middle[2],
            v * 2 * half / size - half - middle[1],
        )
        angle, radius = np.degrees(np.arctan2(v, u)), np.hypot(u, v)
        reach = []
        for a in range(int(angle.min()) + 1, int(angle.max())):
            near = radius[np.abs(angle - a) < 0.75]
            reach.append(near.max() if len(near) else 0.0)
        if not reach:
            raise CheckError(f"no outline to measure in '{clip}'")
        reach_ = np.array(reach)
        lower = np.minimum(np.maximum.accumulate(reach_), np.maximum.accumulate(reach_[::-1])[::-1])
        notch = float(100 * (lower - reach_).max())
        return notch < less_than_cm, f"deepest notch {notch:.1f} cm; needs less than {less_than_cm}"

    def folds(self, clip: str, parts: list, fewer_than: int) -> tuple[bool, str]:
        x = self.pose(clip, 1)[0]
        t = self.figure.triangles[self._of(parts)]
        normal = np.cross(x[t[:, 1]] - x[t[:, 0]], x[t[:, 2]] - x[t[:, 0]])
        normal /= np.linalg.norm(normal, axis=1)[:, None] + 1e-12
        # Points that a texture seam splits are one point here.
        point = np.unique(np.round(x * 2e4).astype(np.int64), axis=0, return_inverse=True)[1].ravel()
        pairs = np.sort(
            np.vstack([point[t[:, [0, 1]]], point[t[:, [1, 2]]], point[t[:, [2, 0]]]]), 1
        )
        face = np.tile(np.arange(len(t)), 3)
        order = np.lexsort((pairs[:, 1], pairs[:, 0]))
        pairs, face = pairs[order], face[order]
        shared = (pairs[1:] == pairs[:-1]).all(1)
        if not shared.any():
            raise CheckError(f"no shared edges to measure in '{clip}'")
        turn = (normal[face[1:][shared]] * normal[face[:-1][shared]]).sum(1)
        sharp = int((np.degrees(np.arccos(np.clip(turn, -1, 1))) > 50).sum())
        return sharp < fewer_than, f"{sharp} sharp folds; needs fewer than {fewer_than}"

    def bare_band(
        self, clip: str, frames: int, parts: list, cover: list, around: list,
        band_cm: float, less_than_cm2: float,
    ) -> tuple[bool, str]:  # fmt: skip
        half, size, worst = 0.32, 320, (0.0, 0, 0)
        rest = self.pose("idle", 1)[0]
        t = self.figure.triangles
        cover_mask = self._of(cover)
        top = rest[np.unique(t[cover_mask]), 1].max()
        band = self._of(parts) & (rest[t[:, 0], 1] > top - band_cm / 100)
        if not band.any():
            raise CheckError(f"no triangles to measure in the band in '{clip}'")
        seen_mask = cover_mask | band
        for f, x in enumerate(self.pose(clip, frames)):
            centre = self.centre(x, self._of(around))
            for azimuth in (-60, -30, 0, 30, 60):
                image = look(x, t, azimuth, 15, centre, half, size)
                if not ((image >= 0) & seen_mask[np.maximum(image, 0)]).any():
                    raise CheckError(
                        f"no cover or band visible in '{clip}' frame {f}, view {azimuth}"
                    )
                area = band[image[image >= 0]].sum() * (200 * half / size) ** 2
                worst = max(worst, (float(area), f, azimuth))
        text = f"worst {worst[0]:.1f} cm2 (frame {worst[1]} of {frames}, view {worst[2]})"
        return worst[0] < less_than_cm2, f"{text}; needs less than {less_than_cm2}"

    KINDS = ("ground", "crossings", "islands", "visible_share", "outline", "folds", "bare_band")
    LIMITS = (
        "below_cm",
        "above_cm",
        "fewer_than",
        "less_than_cm2",
        "more_than",
        "less_than_cm",
        "band_cm",
    )

    def run(self, check: dict) -> tuple[bool, str]:
        if not isinstance(check, dict):
            raise CheckError("each check must be a JSON object")
        given = dict(check)
        given.pop("name", None)
        kind = given.pop("kind", None)
        if kind not in self.KINDS:
            raise CheckError(f"unknown kind of check: {kind!r}")
        for key in self.LIMITS:
            if key in given and not finite_number(given[key]):
                raise CheckError(f"{key} must be a finite number")
        try:
            return getattr(self, kind)(**given)
        except TypeError as error:
            raise CheckError(f"check '{check.get('name', kind)}': {error}") from None


def read_looks(path: Path) -> list[dict]:
    looks = read_json(path, str(path))
    checks = looks.get("checks")
    if looks.get("schema") != LOOKS_SCHEMA or not isinstance(checks, list) or not checks:
        raise CheckError(f"{path} must have schema {LOOKS_SCHEMA} and at least one check")
    if any(not isinstance(check, dict) for check in checks):
        raise CheckError(f"{path} checks must be JSON objects")
    return checks


@np.errstate(over="raise", invalid="raise", divide="raise")
def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("figure", type=Path, help="the exported .glb")
    parser.add_argument("--parts", type=Path, help="which vertices belong to which part")
    parser.add_argument("--checks", type=Path, help="tools/assets/character_looks/<race>.json")
    parser.add_argument(
        "--processor", type=Path, required=True, help="the asset_processor that imports the figure"
    )
    args = parser.parse_args(argv)
    if (args.parts is None) != (args.checks is None):
        parser.error("--parts and --checks go together")
    bad = 0
    try:
        with Figure(args.figure, args.processor) as figure:
            if args.checks:
                looks = Looks(figure, read_json(args.parts, str(args.parts)))
                for check in read_looks(args.checks):
                    ok, text = looks.run(check)
                    bad += not ok
                    print("PASS" if ok else "FAIL", f"{check.get('name', check['kind'])}: {text}")
                del looks  # Release cached poses before sampling all the cloth clips.
            movement = cloth_movement(figure)
            if not movement and not args.checks:
                raise CheckError("no coat or cape to sample")
            for row in movement:
                bad += not row["ok"]
                print(
                    "PASS" if row["ok"] else "FAIL",
                    f"{row['clip']} {row['cloth']}: largest step {100 * row['step']:.1f} cm "
                    f"(frame {row['frame']}), sudden change {100 * row['change']:.1f} cm; "
                    f"allowed {100 * row['limit']:.1f}",
                )
    except (
        CheckError,
        OSError,
        LookupError,
        ValueError,
        TypeError,
        ArithmeticError,
        np.linalg.LinAlgError,
    ) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    print(f"{bad} faults")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
