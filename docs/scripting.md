# Lua host capabilities

The current Lua host supports a read-only energy-field query through two entry
points: `sample_energy_field(x, y, z)` and
`world.sample_energy_field(x, y, z)`. Both use the same implementation. They return
channel zero in gameplay units, or zero when no field is connected. Sampling does
not write simulation state.

`LuaState::api_manifest()` describes these initially installed functions. Manifest
version `1.1.0` retains the `luminumbra.scripting.lua_api_manifest.v1` JSON shape;
an empty `module` names a bare global, without exposing a Lua `_G` table. This
version corrects the earlier manifest's unimplemented entries. Entity creation,
block access/writes, event subscription, logging and tick-time APIs are not bound.
Consumers must check the actual manifest rather than assuming those operations
exist because an older descriptor listed them.

`LuaState::Evaluate()` reports execution status separately from an optional numeric
first return value. Successful chunks returning nothing, nil or a nonnumeric value
report `Succeeded` with an empty number. Syntax and runtime failures have distinct
statuses and a Lua diagnostic; other VM failures report `OtherError`. Diagnostics
are runtime text, not stable rule IDs or graph source maps.

`EvalNumber()` remains available for existing callers. It returns false, leaving
its output unchanged, for both execution failures and successful chunks without a
numeric result. Consequently, false alone does not prove that an operation was
denied or that a chunk made no changes.

No standard libraries are opened. `LuaState` has no execution or memory budgets,
isolated globals per chunk, typed component registration or visual behavior
execution. Globals persist between evaluations, and errors do not roll back earlier
Lua writes. It remains a test/development evaluation seam and is not an entry point
for untrusted behavior programs. Package scripts use the bounded host below.

The C++ `LuaSandboxEscape` tests check that forbidden bindings are absent before
attempting calls, verify actual runtime failure, and invoke every advertised
sampler entry point. `LuaEvaluation` tests distinguish success, conversion failure
and execution errors. Existing `AetherScriptBinding` tests exercise populated
fields and read-only sampling. The PowerShell manifest gate checks source
structure only; its receipt is not evidence of live execution. On hosts with
PowerShell, CTest registers `LuaApiManifestSourceContract` to exercise both the
source report producer and the frontier gate consumer in a clean process.

## Bounded package scripts {#bounded-scripts}

`BoundedScriptProgram` runs a package's Luau source with fixed limits. The source
returns a table of functions, and the host calls one by name with integer arguments:

```lua
local M = {}

function M.dose(minutes)
    return math.min(minutes * 3, 100)
end

return M
```

This is the runtime only. Scripts cannot read or change the simulation yet, and nothing
loads them from a package. In the first version, scripts will not be able to create or
destroy entities.

### Limits

| Limit | Default | What counts |
| --- | --- | --- |
| Steps | 100,000 | VM instructions, plus one for each key that `pairs` sorts |
| Allocation | 1 MiB | every byte that the call allocates, including memory it no longer uses |
| String length | 16 KiB | one string |
| Source size | 256 KiB | one script |

Both counts include the top level of the source, which runs on each call. A script cannot
catch a limit. Time is never measured, so a slow computer does not change the result.

Every call gets a new virtual machine, so a script keeps nothing between calls. Two
packages cannot see each other's values, and globals and libraries are read-only. The
same call gives the same result, steps and bytes on every peer, including one that joined
later.

`BoundedScriptStatus` separates script failures from `HostFault`. A host fault means that
the process ran out of memory or that this build does not count like the others. It can
differ between peers, so stop the session. Before the first call, the host runs a small
reference script and compares its counts with fixed numbers. If you update Luau, a changed
count shows up there. Changing those numbers changes when scripts reach their limits, so
treat it as a change to the simulation rules.

Messages have the form `name:line: reason`. They are for people and logs. Do not hash them.

### Language

Scripts are ordinary Luau, with these differences:

- `for ... in` needs `pairs(...)` or `ipairs(...)`. `pairs` visits booleans, then numbers,
  then strings, each in ascending order. It skips keys that the loop removes and does not
  visit new ones.
- Table keys must be numbers, strings or booleans. Tables and functions as keys would be
  ordered by address.
- `^` is refused because it uses the platform's math library. Use `math.pow`.
- Interpolated strings are refused. Join strings with `..`.
- `--!` comments have no effect.

These functions are available:

- `assert`, `error`, `ipairs`, `pairs`, `select`, `tostring`, `type`
- `math.abs`, `math.atan2`, `math.ceil`, `math.clamp`, `math.cos`, `math.exp`, `math.floor`,
  `math.log`, `math.max`, `math.min`, `math.pow`, `math.sign`, `math.sin`, `math.sqrt`,
  `math.tan`
- `string.byte`, `string.char`, `string.len`, `string.rep`, `string.reverse`, `string.sub`

`tostring` refuses tables and functions, and `string.byte` returns one byte. To add to a
list, write `list[#list + 1] = value`. There is no `pcall`, `coroutine`, metatable, module
loader, file, clock, random or debug access.
