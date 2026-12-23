#!/usr/bin/env python3
"""Offline fsync-granular durability model, not physical power loss.

Files retain the last successfully fsynced blob; directories retain their last
successfully fsynced listing. Creation invalidates recycled inode snapshots.
No torn sectors, reordering inside one fsync interval, or block-level behaviour
is modeled. Materialization changes native inode identities: identity-bound
journals may refuse recovery of such a copy. Symlinks are recorded by the shim
but refused by this confined regular-file model. Limits: 100000 events, 4096
entries/files, depth 32, 16 MiB per file and 64 MiB per image/log input.
"""
from __future__ import annotations

import os
import stat
from pathlib import Path, PurePosixPath

MAX_FILE = 16 * 1024 * 1024
MAX_TOTAL = 64 * 1024 * 1024
MAX_EVENTS = 100000


def _read_descriptor(descriptor, label, limit):
    with os.fdopen(descriptor, "rb") as handle:
        info = os.fstat(handle.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size > limit:
            raise ValueError(f"not a bounded regular file: {label}")
        data = handle.read(limit + 1)
        if len(data) > limit:
            raise ValueError(f"file exceeds bound: {label}")
        return data


def read_regular(path, limit=MAX_FILE):
    """Read one bounded regular file through the verified, nonblocking handle."""
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOFOLLOW", 0))
    return _read_descriptor(descriptor, path, limit)


def safe_path(value):
    if (not isinstance(value, str) or not value or len(value) > 4096 or "\\" in value or ":" in value
            or value.startswith("/") or any(p in ("", ".", "..") for p in value.split("/"))):
        raise ValueError(f"invalid relative path: {value!r}")
    if any(len(part) > 255 for part in value.split("/")):
        raise ValueError("path component exceeds 255 characters")
    return value


def read_tree(root, *, identities=None):
    """Read at most 4096 entries, optionally collecting pinned POSIX identities."""
    files = {}
    total = 0
    visited = 0
    flags = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOFOLLOW", 0)
    descriptor_walk = os.scandir in os.supports_fd and os.open in os.supports_dir_fd
    if identities is not None and not descriptor_walk:
        raise ValueError("native identities require descriptor traversal")

    def walk(directory, prefix, depth):
        nonlocal total, visited
        if depth > 32:
            raise ValueError("tree depth exceeds 32")
        with os.scandir(directory) as entries:
            for entry in entries:
                visited += 1
                if visited > 4096:
                    raise ValueError("tree exceeds 4096 entries")
                name = safe_path(prefix + entry.name)
                if descriptor_walk:
                    descriptor = os.open(entry.name, flags, dir_fd=directory)
                    try:
                        info = os.fstat(descriptor)
                        if identities is not None:
                            identities[name] = (info.st_dev, info.st_ino)
                        if stat.S_ISDIR(info.st_mode):
                            walk(descriptor, name + "/", depth + 1)
                            continue
                        # Ownership of a file descriptor passes to the reader.
                        owned = descriptor
                        descriptor = -1
                        data = _read_descriptor(owned, name, MAX_FILE)
                    finally:
                        if descriptor >= 0:
                            os.close(descriptor)
                else:
                    info = os.lstat(entry.path)
                    if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & 0x400:
                        raise ValueError(f"link or reparse point: {name}")
                    if stat.S_ISDIR(info.st_mode):
                        walk(Path(entry.path), name + "/", depth + 1)
                        continue
                    data = read_regular(entry.path)
                total += len(data)
                if total > MAX_TOTAL:
                    raise ValueError("tree exceeds byte bound")
                files[name] = data
    if descriptor_walk:
        descriptor = os.open(root, flags | os.O_DIRECTORY)
        try:
            if identities is not None:
                info = os.fstat(descriptor)
                identities[""] = (info.st_dev, info.st_ino)
            walk(descriptor, "", 0)
        finally:
            os.close(descriptor)
    else:
        info = os.lstat(root)
        if not stat.S_ISDIR(info.st_mode) or getattr(info, "st_file_attributes", 0) & 0x400:
            raise ValueError("save root is not a plain directory")
        walk(Path(root), "", 0)
    return dict(sorted(files.items()))


def load_events(logs, blobs):
    """Combine ordered phase logs; blob references must stay in the blob directory."""
    import json
    result = []
    total = 0
    blob_root = Path(blobs).resolve()
    for log in logs:
        data = read_regular(log, MAX_TOTAL)
        total += len(data)
        if total > MAX_TOTAL or not data or not data.endswith(b"\n"):
            raise ValueError("oversized or partial durability log")
        previous = 0
        for line in data.splitlines():
            event = json.loads(line)
            if not isinstance(event, dict) or event.get("event") == "error" or event.get("error"):
                raise ValueError(f"shim observation failed: {event}")
            sequence = event.get("seq")
            if not isinstance(sequence, int) or sequence <= previous:
                raise ValueError("non-monotonic durability sequence")
            previous = sequence
            event["seq"] = len(result) + 1
            if event.get("event") == "fsync_file":
                path = Path(event["blob"])
                if path.parent.resolve() != blob_root or path.is_symlink():
                    raise ValueError("blob reference escapes blob directory")
                event["data"] = read_regular(path)
                total += len(event["data"])
                if len(event["data"]) != event["size"] or total > MAX_TOTAL:
                    raise ValueError("blob size mismatch or byte limit")
            result.append(event)
            if len(result) > MAX_EVENTS:
                raise ValueError("durability event limit")
    return result


def _images(events, upto=None):
    if len(events) > MAX_EVENTS:
        raise ValueError("durability event limit")
    generations, contents, listings = {}, {}, {}
    root = None

    def identity(event):
        pair = (int(event["dev"]), int(event["ino"]))
        return (*pair, generations.get(pair, 0))

    def image(identities=None):
        output = {}
        total = 0
        visited = set()
        walked = 0

        def remember(name, key):
            if identities is not None:
                # A reused inode cannot stand in for the earlier durable object.
                identities[name] = key[:2] if key[2] == generations.get(key[:2], 0) else None

        def walk(key, prefix, depth):
            nonlocal total, walked
            if depth > 32 or key in visited:
                raise ValueError("cyclic or deep durable directory")
            visited.add(key)
            for name, child, kind in listings.get(key, []):
                walked += 1
                if walked > 4096:
                    raise ValueError("durable traversal exceeds 4096 entries")
                path = safe_path(prefix + name)
                remember(path, child)
                if kind == "dir":
                    walk(child, path + "/", depth + 1)
                elif kind == "file":
                    data = contents.get(child, b"")
                    total += len(data)
                    output[path] = data
                else:
                    raise ValueError("durable symlink or special file is unsupported")
                if total > MAX_TOTAL or len(output) + len(visited) > 4096:
                    raise ValueError("durable image limit")
            visited.remove(key)
        if root is not None:
            remember("", root)
            walk(root, "", 0)
        return output

    for event in events:
        if upto is not None and event["seq"] > upto:
            break
        kind = event["event"]
        if kind == "error" or event.get("error"):
            raise ValueError("incomplete shim observation")
        key = identity(event)
        if kind == "create":
            pair = key[:2]
            contents.pop(key, None)
            listings.pop(key, None)
            generations[pair] = generations.get(pair, 0) + 1
        elif kind == "root":
            root = key
        elif kind == "fsync_file":
            data = event["data"]
            if not isinstance(data, bytes) or len(data) > MAX_FILE:
                raise ValueError("invalid file blob")
            contents[key] = data
        elif kind == "fsync_dir":
            entries = event["entries"]
            if len(entries) > 4096:
                raise ValueError("directory entry limit")
            listing = []
            names = set()
            for item in entries:
                name = safe_path(item["name"])
                if "/" in name or name in names:
                    raise ValueError("invalid or duplicate directory name")
                names.add(name)
                child = {"dev": item.get("dev", event["dev"]), "ino": item["ino"]}
                listing.append((name, identity(child), item["type"]))
            listings[key] = listing
        else:
            raise ValueError(f"unknown durability event: {kind}")
        yield event["seq"], image


def durable_image(events, upto=None, *, identities=None):
    """Return durable bytes and optionally bind each name, including empty directories."""
    result = {}
    for _, current in _images(events, upto):
        # Only the tail needs to be walked for this API.
        result = current
    return result(identities) if callable(result) else result


def durable_images(events, after):
    """Walk each durable tree in order, retaining only the current image."""
    for sequence, current in _images(events):
        if sequence > after:
            yield sequence, current()


def first_durable_sequence(events, member_path, final_bytes, after=0):
    """First sequence whose durable tree contains exactly final_bytes at path."""
    safe_path(member_path)
    for sequence, image in durable_images(events, after):
        if image.get(member_path) == final_bytes:
            return sequence
    return None


def first_parent_sync(events, member_path, final_bytes, after):
    """Find a successful namespace barrier in this retry, even for matching bytes."""
    parents = [str(path) if path.parts else "" for path in PurePosixPath(safe_path(member_path)).parents]
    for event, (sequence, current) in zip(events, _images(events)):
        if sequence <= after or event["event"] != "fsync_dir":
            continue
        identities = {}
        image = current(identities)
        # For an initial creation even the index directory may be missing.
        # Only a sync of the nearest surviving directory proves that absence.
        parent = next((path for path in parents if path in identities), None)
        if (parent is not None and parent not in image
                and identities[parent] == (event["dev"], event["ino"])
                and image.get(member_path) == final_bytes
                and (member_path in identities) == (final_bytes is not None)):
            return sequence
    return None


def materialize(image, directory):
    """Write an image into a new empty directory; never remove existing files."""
    directory = Path(directory)
    if len(image) > 4096 or sum(map(len, image.values())) > MAX_TOTAL:
        raise ValueError("image limit")
    directories = set()
    for name, data in image.items():
        safe_path(name)
        if len(name.split("/")) > 32 or not isinstance(data, bytes) or len(data) > MAX_FILE:
            raise ValueError("image path depth or file limit")
        for parent in PurePosixPath(name).parents:
            directories.add(str(parent))
            if len(directories) + len(image) > 4096:
                raise ValueError("image namespace limit")
            if str(parent) in image:
                raise ValueError("image has a file/directory collision")
    for parent in (directory, *directory.parents):
        if parent.is_symlink():
            raise ValueError("image destination traverses a symlink")
    directory.mkdir(parents=True, exist_ok=True)
    if any(directory.iterdir()):
        raise ValueError("image destination is nonempty")
    for name, data in sorted(image.items()):
        target = directory / PurePosixPath(name)
        target.parent.mkdir(parents=True, exist_ok=True)
        with target.open("xb") as handle:
            handle.write(data)
