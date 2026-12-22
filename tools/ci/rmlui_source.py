#!/usr/bin/env python3
"""Keep the original RmlUi CLI, including enrollment for all pinned sources."""

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dependency_source import main


if __name__ == "__main__":
    raise SystemExit(main())
