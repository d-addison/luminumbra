# Public API compatibility checks

The public-tree CI job checks changes against the
[compatibility charter](v1-compatibility-charter.md). Run the same comparison
from the repository root with the intended integration commit in `BASE`.

```sh
python3 -I -B tools/ci/check_public_api.py --base-ref "$BASE"
```

The command exits silently on compatible changes. It reports the affected
header, symbol, layout, binding or schema path on failure. Without a base it
checks the working tree against `tools/ci/public_api_baseline.json`. CI also
extracts the contracts from the integration commit once that commit contains
the baseline. This catches removal of additions made since the snapshot and
prevents a snapshot refresh from masking a break.

## What the gate compares

- Headers under `include/` and SDK module and runtime headers staged from
  `src/` retain their public declarations, scopes and enum positions. The
  source check ignores comments, private members and inline function bodies.
  C++ consumers still rebuild against the matching SDK. Keep the `internal`
  namespace and private includes out of published headers and the `internal`
  module out of Lua, including at a major release.
- The native snapshot includes both C headers, calling conventions, typedefs,
  procedures, constants and ordered fields with x64 offsets, sizes and
  alignments. New procedures are additive. Extend a table only at its tail,
  beyond the published size, with a leading `uint32_t struct_size` and runtime
  size negotiation. Unrecognized field syntax requires extractor support.
  Native tests check the compiler's entry-point types and x64 layout.
- The mod manifest schema (`docs/schemas/mod-manifest.v1.schema.json`) follows
  `ModManifest::Parse`. Add optional properties with safe defaults. Renaming a
  field, changing its type or default, requiring a new field, narrowing an enum
  or tightening a bound breaks compatibility. The native reader also validates
  relation IDs, version ranges, byte limits and nesting.
- The script package schema (`docs/schemas/script-package.v1.schema.json`) follows
  `scripts.json` in `ScriptPackages.cpp`, under the same rules. The reader refuses unknown
  fields.
- The [Lua host](scripting.md) publishes literal manifest rows keyed by module
  and name. Keep rows sorted, implement additions in the host, update the
  live binding tests and advance the manifest minor for new bindings.

The detector compares declarations and schema constraints. Review behavior,
ownership rules and runtime size checks separately. An incompatible change
requires advancing the major in `VERSION`. Native ABI breaks also require
advancing `LUM_ABI_MAJOR`, and Lua breaks require a manifest major bump.

## Retiring a Lua binding

Keep the binding callable and append `deprecated_since`, `replacement` and
`removal_version` to its manifest row. Use the current manifest version for
the notice, identify the replacement by name and choose a future major for
removal. The serialized entry publishes these fields together. A notice first
published in `1.1.0` must still be present in `1.2.0` or a later minor before
removal or a signature change in `2.0.0`. A patch release or a notice added
in the removal change cannot satisfy this window.

## Updating the snapshot

After reviewing the diff, record the current surface at release boundaries
and when publishing deprecations. Refresh again after the intervening minor
so the local baseline records the completed notice window.

```sh
python3 -I -B tools/ci/public_api_snapshot.py --write
git diff -- tools/ci/public_api_baseline.json
```

Review the generated declarations and layout changes alongside the source.
The `PublicApiCompatibility` suite seeds breaking and additive changes in
memory and leaves the checked-in snapshot untouched.
