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

`ScriptModule` runs a package's scripts in a session, as described in
[Tasks and commands](#script-tasks). The server loads them from
[package folders](#script-packages).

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

The byte count is the sum of the sizes that Luau asks for, not of the memory pages behind
them. The fixed numbers come from a Linux build with GCC, and 64-bit GCC, Clang and MSVC
builds should all reach them:

- Luau checks the size of its values, table nodes, strings, tables and userdata at compile
  time, and expects the same x64 sizes from all three compilers. Call frames, closures and
  upvalues have no such check, but they hold only pointers, 32-bit integers and bytes.
- None of these structures holds a `long` or a member that exists only in debug builds.
- String hashes have no seed. Addresses are hashed only for keys that scripts cannot use.
- Luau's switch and computed-goto loops both report every instruction.

A 32-bit or big-endian build, `LUA_VECTOR_SIZE=4` and Luau's `HARDMEMTESTS` or
`HARDSTACKTESTS` options would change the counts. If a build reports other counts, find the
cause. Do not give a platform its own numbers.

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

### Tasks and commands {#script-tasks}

A `ScriptPackage` holds [declared components](engine-guide.md) and scripts. Register the
module that `ScriptModule` makes from it like any other session module:

```cpp
auto scripts = Luminumbra::world::ScriptModule::Create(std::move(package), error);
session.RegisterModule(scripts->id(), scripts->Module());
```

Each script can have one task, which runs once per tick in the phase it names, and any
number of commands. A task function gets the tick. A command function gets the tick and
then its arguments, which are whole numbers. If it returns a string, that is the command's
message.

```lua
local M = {}

function M.burn(tick)
    for _, fire in ipairs(world.entities("camp.fire")) do
        local fuel = world.get("camp.fire", fire, "fuel")
        world.set("camp.fire", fire, "fuel", math.max(fuel - 1, 0))
    end
end

function M.light(tick, entity)
    if not world.add("camp.fire", entity) then error("nothing to light") end
end

return M
```

| Function | Result |
| --- | --- |
| `world.entities` `(component)` | a list of the entities that have the component, ascending; each one also counts as a step |
| `world.exists` `(entity)` | whether the entity is in the world |
| `world.add` `(component, entity)` | gives the entity the default values; false if it is gone or already has them |
| `world.remove` `(component, entity)` | false if the entity does not have the component |
| `world.get` `(component, entity, field)` | the value, or nil if the entity does not have the component |
| `world.set` `(component, entity, field, value)` | nothing |

An entity is its stable identity, a whole number. Boolean fields hold booleans, and all
other fields hold whole numbers. A fixed-point field holds its count of `1/scale`. Unknown
names, values out of range and a full component are script errors.

A script reads its own changes at once, but they reach the simulation only when the call
succeeds. After an error or a reached limit, everything the call changed is dropped.

- If a task fails, the session logs it and counts it. After 5 failures in a row the script
  is disabled: its task no longer runs and its commands are unavailable. One success resets
  the count. Counts are saved, hashed and replicated as the required component
  `<package>.script-failures`, so all peers disable a script at the same tick. A saved count
  belongs to the exact source of the script. If you change the source, the count starts at zero
  when the world loads, before the first tick. An unchanged script stays disabled.
- If a command fails, it reports the script's message. This does not count, because a
  player could otherwise disable a script with bad arguments.
- After a host fault, the session stops, and `GetRegionSchedulerFault` names the package and
  the script. This does not count as a failure either, because other peers do not share it.

Scripts cannot create or destroy entities. They can find only the entities that have one of
their own components or that a command names. They keep no values outside components.

### Package folders {#script-packages}

`--packages <folder>`, for `luminumbra_server_app` and the graphical client, loads every folder directly inside `<folder>` as
one package, except names that start with `.`. Without the option, no package is loaded. A
client needs the same packages as the server that it joins. A package holds:

- `mod.json`, the mod manifest. Its `tier` is `sim_script` for a package with at least one
  script, or `sim_data` for a package that only adds components and has `"scripts": []`. Every
  other tier is refused, as is a `sim_data` package with scripts and a `sim_data` package that
  depends on a `sim_script` package. Both tiers get the same checks. Its `dependencies` and
  `load_order` decide the load order.
- `scripts.json`, which names the other files. Paths are relative, use `/`, and cannot lead out
  of the package.

```json
{
  "schema": "luminumbra.script_package.v1",
  "components": ["components/ember.json"],
  "scripts": [
    {
      "id": "cool",
      "source": "scripts/cool.luau",
      "task": {"phase": "Behaviour", "function": "tick", "after": ["test.breeze.blow"]},
      "commands": [
        {
          "name": "test.ember",
          "description": "Lights an ember.",
          "function": "light",
          "arguments": [{"name": "entity", "min": 1, "max": 1000000}]
        }
      ]
    }
  ],
  "limits": {"steps": 50000}
}
```

`task`, its `after` and `before`, `commands`, `arguments` and `limits` are optional. A file can
have at most 256 KiB, and `mod.json` and component files at most 64 KiB. The server does not
start if any package is refused, and the message names it. `test/fixtures/script_packages`
holds two small packages. `docs/schemas/script-package.v1.schema.json` describes `scripts.json`
for editors and tools.

**Save size.** A save holds at most 8 MiB for all components together. The server adds up the
most that every loaded package can need, from `max_entities` and the fields, and refuses the
set if it could go over. The message names the first package in load order that goes over, and
the total. Components that a host registers in C++ share this limit: each must state its own
size in `ComponentCodec::max_record_bytes`, or no package can load.

**Playing together.** The host and every player need the same packages, in the same load order.
Each side sends every package's id and a digest of its scripts, components, tasks, commands,
limits and version. If they differ, the join is refused with the name of the first package that
differs. The layout of the JSON files does not count, but every byte of a script does, also line
endings.

**Recordings.** A recording holds the ids and digests of the packages that the session ran.
`--replay` needs the same `--packages`, and otherwise refuses with the name of the first package
that differs.
