"""Which GPU pass is inside which: the engine's own answer where it gave one, a source-cited table where it did not.

GPU pass times are INCLUSIVE: `far_world` runs inside `terrain`, which runs inside `gbuffer`, and each timer covers everything inside it. Adding the
passes up counts that time three times. This module says, per frame, which pass each pass sits in, so the report can show inclusive time, self
time (inclusive minus the children) and shares of the top-level passes only.

Where the nesting comes from, best first:

1. the `parent` column the client writes in `pass-attribution.csv` (recorded when the scope was opened, so it is what happened in that frame);
2. `gpu_pass_nesting.json`: the same facts read out of the engine source, each with the file and the text that opens the scope. A test keeps the
   table in step with the source. It is only for captures made before the column existed.

Nothing is guessed from the numbers. A pass the table does not know is treated as top-level and reported, so a new pass can only make the shares
too high (and says so), never silently hide time.
"""

from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Mapping

TABLE_PATH = Path(__file__).with_name("gpu_pass_nesting.json")
# A child may exceed its parent by timer noise; more than this is a data problem worth saying.
TOLERANCE_MS = 0.05
VARIES = "<varies>"


def load_table(path: Path = TABLE_PATH) -> dict[str, Any]:
    return json.loads(path.read_text(encoding="utf-8"))


@dataclass
class Split:
    """One frame cut into inclusive, self and top-level time."""

    self_ms: dict[str, float] = field(default_factory=dict)
    parent: dict[str, str | None] = field(default_factory=dict)   # effective parent in this frame (None = top level)
    top_level_ms: float = 0.0
    violations: list[str] = field(default_factory=list)           # children longer than their parent
    unknown: set[str] = field(default_factory=set)                # passes neither the engine nor the table classified
    excluded: set[str] = field(default_factory=set)               # parent varies: in neither the top-level sum nor any parent's self time


class Nesting:
    def __init__(self, table: Mapping[str, Any] | None = None):
        table = load_table() if table is None else table
        self.top_level = set(table.get("top_level", {}))
        self.parents = {name: entry["parent"] for name, entry in table.get("parents", {}).items()}
        self.varies = set(table.get("parent_varies", {}))

    def table_parent(self, name: str) -> str | None:
        """None for top level, VARIES, or a parent name. Unknown names count as top level (see `unknown`)."""
        if name in self.varies:
            return VARIES
        return self.parents.get(name)

    def known(self, name: str) -> bool:
        return name in self.top_level or name in self.parents or name in self.varies

    def split(self, inclusive: Mapping[str, float], recorded: Mapping[str, str] | None = None) -> Split:
        """`recorded` maps pass -> parent ('' for top level) as the engine wrote it for this frame; passes missing from it use the table."""
        result = Split()
        recorded = recorded or {}

        def declared(name: str) -> str | None:
            if name in recorded:
                return recorded[name] or None
            if not self.known(name):
                result.unknown.add(name)
            return self.table_parent(name)

        def effective(name: str) -> str | None:
            # The nearest ancestor that has a time in this frame; a pass whose ancestors all lack one is top level for this frame.
            seen = {name}
            parent = declared(name)
            while parent is not None and parent != VARIES and parent not in inclusive:
                if parent in seen:
                    return None
                seen.add(parent)
                parent = declared(parent)
            return parent

        children: dict[str, float] = {}
        for name, value in inclusive.items():
            parent = effective(name)
            result.parent[name] = parent
            if parent == VARIES:
                result.excluded.add(name)
            elif parent is None:
                result.top_level_ms += value
            else:
                children[parent] = children.get(parent, 0.0) + value
        for name, value in inclusive.items():
            inside = children.get(name, 0.0)
            result.self_ms[name] = max(0.0, value - inside)
            if inside - value > TOLERANCE_MS:
                result.violations.append(name)
        return result
