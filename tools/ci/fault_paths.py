"""Filesystem identity for fault injection, including not-yet-created files."""

import os
import threading


_state = threading.local()


def same_path(actual, expected, *, follow_symlinks=True):
    """Compare resolved locations without calling a patched Path.resolve or Path.stat."""
    # On POSIX realpath itself calls os.lstat/readlink. When those are the
    # patched operation, never inject a fault into the matcher's own lookup.
    if isinstance(actual, int) or getattr(_state, "resolving", False):
        return False
    _state.resolving = True
    try:
        if not follow_symlinks:
            # lstat and readlink operate on the entry, even if another link
            # in the same directory leads to the very same target.
            actual, name = os.path.split(actual)
            expected, other = os.path.split(expected)
            if os.path.normcase(name) != os.path.normcase(other):
                return False
        return (os.path.normcase(os.path.realpath(actual))
                == os.path.normcase(os.path.realpath(expected)))
    finally:
        _state.resolving = False
