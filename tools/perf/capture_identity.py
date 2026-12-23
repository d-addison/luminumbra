"""Shared source-state identity for capture producers."""

# Untracked captures and build products outside these source paths are outputs,
# not measurement inputs. Tracked changes anywhere still mark the source dirty.
SOURCE_DIRECTORIES = frozenset((
    ".github", "cmake", "config", "data", "docs", "include", "res", "scripts",
    "src", "test", "tools", "vendor", "worlds",
))
SOURCE_FILES = frozenset((
    ".clang-format", ".clang-tidy", ".editorconfig", ".gitattributes", ".gitignore",
    "CMakeLists.txt", "CMakePresets.json", "Doxyfile", "VERSION",
))


def source_dirty(git):
    """Inspect tracked changes and untracked sources with one Git process.

    NUL records preserve spaces, quotes, non-ASCII names and CRLF spellings.
    A tracked rename immediately establishes dirtiness, so its second record
    never needs interpretation. Git's ignore rules exclude generated assets.
    """
    status = git("status", "--porcelain", "--untracked-files=all", "-z")
    for record in status.split("\0"):
        if not record:
            continue
        if not record.startswith("?? "):
            return True
        path = record[3:]
        if path.split("/", 1)[0] in SOURCE_DIRECTORIES or path in SOURCE_FILES:
            return True
    return False
