"""Shared admission for timing evidence produced by a native GL context."""


def is_mesa_d3d12_renderer(renderer: str) -> bool:
    return renderer.startswith("D3D12 (")


def require_hardware_gl_renderer(document: dict) -> dict:
    if not isinstance(document, dict) or "gl_renderer" not in document:
        raise ValueError("missing gl_renderer in native timing result")
    device = document["gl_renderer"]
    if not isinstance(device, dict):
        raise ValueError("gl_renderer must be an object")
    # Older clients marked the GPU inside Mesa's translation layer as hardware.
    renderer = device.get("renderer")
    if isinstance(renderer, str) and is_mesa_d3d12_renderer(renderer):
        raise ValueError("Mesa D3D12 translation layer cannot provide hardware timings "
                         "(software GL renderer policy)")
    if device.get("software") is True:
        raise ValueError("software GL renderer cannot provide hardware timings (gl_renderer.software is true)")
    if device.get("software") is not False:
        raise ValueError("gl_renderer.software must be a boolean")
    adapter = document.get("adapter")
    for key in ("vendor", "renderer", "version"):
        if not isinstance(device.get(key), str) or not device[key].strip():
            raise ValueError(f"gl_renderer.{key} must be a nonempty string")
        if isinstance(adapter, dict) and adapter.get(key) != device[key]:
            raise ValueError(f"adapter {key} does not match gl_renderer.{key}")
    return device
