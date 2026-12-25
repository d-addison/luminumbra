"""A small self-contained flame graph writer: one SVG, no scripts, no network assets."""

from __future__ import annotations

import zlib
from typing import Iterable, Sequence
from xml.sax.saxutils import escape

ROW = 16
WIDTH = 1400
MARGIN = 10
TITLE_ROWS = 3
MIN_PIXELS = 0.6


class _Node:
    __slots__ = ("name", "total", "self_weight", "children")

    def __init__(self, name: str):
        self.name = name
        self.total = 0.0
        self.self_weight = 0.0
        self.children: dict[str, _Node] = {}


def build_tree(folded: Iterable[Sequence]) -> _Node:
    root = _Node("all")
    for stack, weight in folded:
        weight = float(weight)
        root.total += weight
        node = root
        for name in str(stack).split(";"):
            child = node.children.get(name)
            if child is None:
                child = node.children[name] = _Node(name)
            child.total += weight
            node = child
        node.self_weight += weight
    return root


def _depth(node: _Node) -> int:
    return 1 + max((_depth(child) for child in node.children.values()), default=0)


def _colour(name: str) -> str:
    seed = zlib.crc32(name.encode("utf-8"))
    red = 205 + seed % 50
    green = 90 + (seed >> 8) % 120
    blue = (seed >> 16) % 55
    return f"rgb({red},{green},{blue})"


def render(folded: Iterable[Sequence], title: str, unit_ns: bool = True) -> str:
    """Folded stacks `root;...;leaf weight_ns` to SVG text. Frames under 0.6 pixel are omitted."""
    root = build_tree(folded)
    depth = _depth(root)
    height = (depth + TITLE_ROWS + 1) * ROW
    usable = WIDTH - 2 * MARGIN
    scale = usable / root.total if root.total else 0.0
    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{WIDTH}" height="{height}" '
        f'viewBox="0 0 {WIDTH} {height}" font-family="Verdana, sans-serif" font-size="11">',
        '<style>rect.f{stroke:#fff;stroke-width:.5}rect.f:hover{stroke:#000;stroke-width:1}'
        'text{pointer-events:none}</style>',
        f'<rect width="{WIDTH}" height="{height}" fill="#fff8ee"/>',
        f'<text x="{WIDTH / 2}" y="{ROW + 2}" text-anchor="middle" font-size="14">{escape(title)}</text>',
        f'<text x="{MARGIN}" y="{2 * ROW + 4}" fill="#555">width = CPU time on the sampled thread(s); '
        f'bottom = program entry; hover a frame for its time</text>',
    ]
    base = height - ROW

    def emit(node: _Node, left: float, level: int) -> None:
        width = node.total * scale
        if width < MIN_PIXELS:
            return
        top = base - level * ROW
        share = 100.0 * node.total / root.total if root.total else 0.0
        amount = f"{node.total / 1e6:.1f} ms" if unit_ns else f"{node.total:.0f}"
        own = f", self {node.self_weight / 1e6:.1f} ms" if unit_ns and node.self_weight else ""
        parts.append(
            f'<g><title>{escape(node.name)} ({amount}, {share:.2f}%{own})</title>'
            f'<rect class="f" x="{left:.2f}" y="{top}" width="{width:.2f}" height="{ROW - 1}" '
            f'fill="{_colour(node.name)}"/>')
        room = int((width - 4) / 6.2)
        if room >= 3:
            label = node.name if len(node.name) <= room else node.name[:room - 1] + "…"
            parts.append(f'<text x="{left + 3:.2f}" y="{top + ROW - 5}">{escape(label)}</text>')
        parts.append("</g>")
        cursor = left
        for child in sorted(node.children.values(), key=lambda item: item.name):
            emit(child, cursor, level + 1)
            cursor += child.total * scale

    emit(root, MARGIN, 0)
    parts.append("</svg>")
    return "\n".join(parts) + "\n"
