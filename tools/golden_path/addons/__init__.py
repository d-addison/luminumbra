"""The project this tool serves. The core never names a game, an engine, a language or a
tool: whatever is specific to one lives in a package here, and the core imports the single
choice below. A project of another kind replaces this package, not the core."""

from . import profile as PROFILE
from .game import GAME

__all__ = ["GAME", "PROFILE"]
