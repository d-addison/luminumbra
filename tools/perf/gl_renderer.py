"""Shared admission for timing evidence produced by a native GL context."""

import re


# Mirror IsSoftwareGlRenderer even when a capture incorrectly claims hardware.
SOFTWARE_MARKERS = ("llvmpipe", "softpipe", "swrast", "lavapipe", "software rasterizer",
                    "swiftshader", "microsoft basic render", "gdi generic")


def _software_identity(identity: str) -> bool:
    normalized = " " + re.sub(r"[^a-z0-9]+", " ", identity.casefold()) + " "
    return any(f" {marker} " in normalized for marker in SOFTWARE_MARKERS)


def is_mesa_d3d12_renderer(renderer: str) -> bool:
    return renderer.startswith("D3D12 (")


def require_hardware_gl_renderer(document: dict) -> dict:
    return require_gl_renderer(document, allow_software_renderer=False)


def require_gl_renderer(document: dict, *, allow_software_renderer: bool) -> dict:
    """Require the complete identity even when inspecting a structural fixture."""
    if not isinstance(document, dict) or "gl_renderer" not in document:
        raise ValueError("missing gl_renderer in native timing result")
    device = document["gl_renderer"]
    if not isinstance(device, dict):
        raise ValueError("gl_renderer must be an object")
    if not isinstance(device.get("software"), bool):
        raise ValueError("gl_renderer.software must be a boolean")
    fields = ("vendor", "renderer", "version")
    for key in fields:
        if not isinstance(device.get(key), str) or not device[key].strip():
            raise ValueError(f"gl_renderer.{key} must be a nonempty string")
    if not allow_software_renderer:
        # Older clients marked the GPU inside Mesa's translation layer as hardware.
        if is_mesa_d3d12_renderer(device["renderer"]):
            raise ValueError("Mesa D3D12 translation layer cannot provide hardware timings "
                             "(software GL renderer policy)")
        if device["software"]:
            raise ValueError("software GL renderer cannot provide hardware timings "
                             "(gl_renderer.software is true)")
        if _software_identity(device["vendor"]) or _software_identity(device["renderer"]):
            raise ValueError("software GL renderer cannot provide hardware timings "
                             "despite gl_renderer.software being false")
    adapter = document.get("adapter")
    if isinstance(adapter, dict):
        for key in fields:
            if adapter.get(key) != device[key]:
                raise ValueError(f"adapter {key} does not match gl_renderer.{key}")
    return device
