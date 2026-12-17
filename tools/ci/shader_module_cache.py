"""On-disk cache for the offline compiler's validated Vulkan stage modules."""

from __future__ import annotations

from dataclasses import asdict
import hashlib
import json
import os
from pathlib import Path
import struct
import tempfile

if __package__:
    from . import compile_shaders as shaders
else:
    import compile_shaders as shaders


DEFAULT_MAX_BYTES = 64 * 1024 * 1024
_SCHEMA = b"LUMSPV\x00\x01"
_HEADER = struct.Struct("<8s32sQ32s")  # schema, artifact key digest, payload bytes, payload digest


def _digest(value) -> bytes:
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":")).encode()).digest()


class ShaderModuleCache:
    """One published generation per program variant and stage. Use one writer per directory."""

    def __init__(self, root: Path, *, max_bytes: int = DEFAULT_MAX_BYTES):
        if max_bytes < 0:
            raise ValueError("negative shader module cache budget")
        self.directory = root / "shader-modules"
        self.directory.mkdir(parents=True, exist_ok=True)
        self.max_bytes = max_bytes
        for abandoned in self.directory.glob(".lspv-*.tmp"):
            abandoned.unlink()
        self._trim()

    def compile_unit(self, unit: shaders.Unit, tools: shaders.HostTools, *,
                     program: shaders.Program) -> shaders.Module:
        """Apply T3's admission checks even when a previous build populated the slot."""
        shaders._compiler(tools, shaders.VULKAN, program)
        if unit not in program.units:
            raise shaders.ShaderError(f"{unit.name}: not a stage of {program.name}")

        slot = (program.name, program.variant, unit.name, unit.variant, unit.stage)
        path = self.directory / (_digest(slot).hex() + ".lspv")
        key = shaders.artifact_key(unit, program, tools, shaders.VULKAN)
        identity = _digest(asdict(key))
        payload = self._read(path, identity)
        if payload is not None:
            try:
                shaders.validate_module(unit, payload, tools)
            except shaders.ShaderError:
                pass  # Retry from source. Compilation errors must still propagate.
            else:
                return shaders.Module(key, payload)

        module = shaders.compile_unit(unit, tools, target=shaders.VULKAN, program=program)
        if not isinstance(module, shaders.Module) or module.key != key:
            raise shaders.ShaderError(f"{unit.name}: unexpected compiler artifact")
        self._publish(path, identity, module.payload)
        return module

    def _read(self, path: Path, identity: bytes) -> bytes | None:
        try:
            with path.open("rb") as stream:
                header = stream.read(_HEADER.size)
                if len(header) != _HEADER.size:
                    return None
                schema, stored, size, digest = _HEADER.unpack(header)
                if schema != _SCHEMA or stored != identity or not 0 < size <= self.max_bytes - _HEADER.size:
                    return None
                payload = stream.read(size + 1)
        except FileNotFoundError:
            return None
        if len(payload) != size or hashlib.sha256(payload).digest() != digest:
            return None
        return payload

    def _publish(self, path: Path, identity: bytes, payload: bytes) -> None:
        size = _HEADER.size + len(payload)
        if size > self.max_bytes:
            return
        header = _HEADER.pack(_SCHEMA, identity, len(payload), hashlib.sha256(payload).digest())
        stream = tempfile.NamedTemporaryFile(dir=self.directory, prefix=".lspv-", suffix=".tmp", delete=False)
        temporary = Path(stream.name)
        try:
            with stream:
                stream.write(header)
                stream.write(payload)
                stream.flush()
                os.fsync(stream.fileno())
            os.replace(temporary, path)
        finally:
            temporary.unlink(missing_ok=True)
        self._trim(keep=path)

    def _trim(self, keep: Path | None = None) -> None:
        """Evict oldest complete entries only after publication, so a failed write costs no slots."""
        entries = []
        total = 0
        for path in self.directory.glob("*.lspv"):
            stat = path.stat()
            total += stat.st_size
            if path != keep:
                entries.append((stat.st_mtime_ns, path, stat.st_size))
        for _, path, size in sorted(entries):
            if total <= self.max_bytes:
                break
            path.unlink()
            total -= size
