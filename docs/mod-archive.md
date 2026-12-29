# Mod archives (`.lmpak`)

An `.lmpak` file is one mod package in a single file. It holds the same files as the
unpacked folder and nothing else, so a package has the same signature in both forms.

```sh
lumpack pack my-mod my-mod.lmpak                  # my-mod.lmpak must not exist yet
lumpack unpack my-mod.lmpak new-dir [<public-key> ...]
```

`sign`, `verify` and `validate` accept an archive wherever they accept a folder. See
[mod-signing.md](mod-signing.md). `sign` replaces the archive only when the new one is
complete. `unpack` accepts an unsigned archive, as `validate` does. If you name public
keys, it accepts only an archive that one of them signed.

## Format, version 1

All numbers are unsigned and little-endian. The sections follow each other without gaps.

| Section | Content |
| --- | --- |
| Header | the 8 bytes `LMPAK\r\n\x1a`, version (32 bits, value 1), file count (32 bits) |
| Index | for each file: path length (32 bits), size (64 bits), stored size (64 bits), path |
| Data | the stored bytes of each file, in index order |
| Checksum | SHA-256 of everything before it (32 bytes) |

- Files are sorted by the bytes of their paths. Each path appears once.
- If the stored size equals the size, the bytes are stored as they are. If it is smaller,
  they are one LZ4 block. It can't be larger.
- `mod.signature.json`, if present, is an ordinary file in the archive.
- There are no fields for times, permissions, owners, links or folders. Empty folders are
  not packed; they are not part of the signature either.

Each file is compressed alone, so that a later archive mount in `ContentVfs` can read one
file without the others. `ContentVfs` mounts only folders today.

The checksum finds damage, including in unsigned archives. It isn't protection against an
attacker, who can recalculate it. Only the signature gives that. The signature covers each
file's path, size and content after decompression, not the compressed bytes.

The same files always give the same archive bytes, from any 64-bit build with the same
LZ4 version. A different LZ4 version may compress differently; the signature stays valid.

## What a reader refuses

A reader checks all of this, and decompresses every file once, before it uses or writes
anything. `pack` applies the same rules to its own result.

| Limit | Value |
| --- | --- |
| Archive size | 1 GiB |
| All files, unpacked | 2 GiB |
| One file, unpacked | 256 MiB, as for signatures |
| Expansion of one file | 64 times its stored size |
| Files and folders together | 65536 |
| Length of one path / of one name in it | 1024 / 255 bytes |
| All paths together, including folders | 16 MiB |

`pack` stores a file uncompressed if LZ4 would exceed the expansion limit.

Paths are relative and use `/`. These are refused:

- absolute paths, drive letters, `.`, `..` and empty names
- characters outside printable ASCII, and `\ : * ? " < > |`
- names that end with a dot or a space
- Windows device names such as `CON`, `NUL` or `COM1`, with or without an extension
- the same path twice, a path that is both a file and a folder, and paths or folders that
  differ only by letter case

Paths are limited to ASCII because letter case and accents in other scripts compare
differently between file systems. A mod's display name isn't affected. An unpacked package
can still use other names, but `pack` refuses it.

`pack` also refuses links in the folder. `unpack` writes to a new folder beside the
destination and renames it at the end. If anything fails, it deletes that folder. It never
writes into an existing destination.
