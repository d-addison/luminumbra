# Mod package signatures

A mod author can sign a mod package, as a folder or as an `.lmpak` archive. The
signature shows that no file has changed since signing, and which key signed it. It does
not show that the mod is safe.

## Sign and check a package

```sh
openssl rand -hex 32 > author.key        # once; keep it private and outside the package
lumpack sign my-mod author.key           # writes my-mod/mod.signature.json
lumpack verify my-mod <public-key>       # exit 0 only if this key signed the package
lumpack validate my-mod                  # also refuses a package changed after signing
```

`lumpack sign` prints the public key. Publish it where players already trust you.
`lumpack verify my-mod` without a key shows who signed the package and exits with 1.
Sign again after every change. Keep a backup of the key: a lost key cannot be
recovered, and players must be told to trust its replacement.

## What each result means

| Result | Meaning | `validate` | Native library |
| --- | --- | --- | --- |
| `trusted` | Unchanged, signed by a key you trust | accepted | loads, if you also trust the mod |
| `unknown_key` | Unchanged, signed by another key | accepted | refused |
| `unsigned` | No signature file | accepted | refused |
| `invalid` | Changed, malformed or unreadable | refused | refused |

Anyone can delete a signature, so a changed package can appear as `unsigned`. If you
expect a signed mod, use `verify` with its public key.

The native column describes `NativePluginLoader::load_signed_package`. It checks the
package, takes the library's SHA-256 from the signed file list, and loads only bytes
that match it. No key is built into the engine. The caller supplies the trusted keys
and the user's answer for this mod. An archive follows the same path: the library is
copied from it to a private temporary file, checked again and removed after use. The game
client does not load mods yet, so it has no trust prompt.

### The older `load` call checks no signature

`NativePluginLoader::load` takes a library path and a SHA-256 pin from its caller. It
checks the pin and the user's trust, but **no signature**. Whoever supplies the pin decides
what runs. Its callers in this repository are:

- `load_signed_package`, which shares its loading code and takes the pin from the signed list
- the tests in `test/mods/NativePluginLoader_test.cpp`

No engine, client, server or tool code calls either function. New code that loads mods
must use `load_signed_package`.

## Format

`mod.signature.json` has three fields: `schema` (`luminumbra.mod.signature.v1`),
`public_key` (32 bytes) and `signature` (64 bytes), both in hex. The signature is
Ed25519 (RFC 8032) over this UTF-8 text, where every line ends with one line feed:

```text
luminumbra.mod.signature.v1
<sha256> <size in bytes> <path>
```

There is one file line for each file except `mod.signature.json`, sorted by the bytes
of the path. Paths are relative and use `/`. Empty folders are not signed. Links and
files over 256 MiB cannot be signed.

A [`.lmpak` archive](mod-archive.md) contains `mod.signature.json` like any other file.
Packing or unpacking a signed package keeps its signature valid.
