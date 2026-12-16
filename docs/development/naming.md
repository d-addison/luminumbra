# Naming standard

A name states what a thing is or does. It must not record how the thing compares
with an earlier version. `enhanced_skybox.frag` is the motivating example.
"Enhanced" only means something next to an older skybox shader, and that shader
no longer exists. The file is the sky dome fragment shader, so its name is
`skybox.frag`, paired with `skybox.vert`.

Rules marked **A** are checked by `tools/ci/check_naming.py`. Rules marked **B**
are checked by clang-tidy `readability-identifier-naming`, configured in
`.clang-tidy` for type names only (class, struct, enum, union and type alias).
Those findings are advisory: the blocking gate in `scripts/tidy.sh` does not
enable the check. Rules marked **C** are for review only.

## Rules

| # | Rule | Class |
|---|---|---|
| 1 | No relative or marketing qualifiers in first-party file or directory names. The banned words are Enhanced, Improved, Better, Modern, Fancy, Ultimate, Super, Proper, Misc and Stuff. | A |
| 2 | No version markers on source file stems: a leading or trailing `new`, `old`, `tmp`, `temp`, `wip`, `bak`, `backup` or `orig`, a trailing `copy`, or a trailing `_2`, `_v2` or `V2`. Versioned data formats (`*.v2.schema.json`, `luminumbra.journal.v5`) are allowed. | A |
| 3 | No Enhanced, Improved, Fancy, Ultimate or Modern word in C++, GLSL, Python, CMake target, CLI flag or `config/`, `data/`, `worlds/`, `res/` JSON key names. | A |
| 4 | File casing per tree. `src/` and `include/` C++ files are `PascalCase` after the main type (`main_<target>.cpp` entry points are allowed; the C ABI headers `include/luminumbra/abi/luminumbra_abi.h` and `include/luminumbra/abi/body_feature.h` are permanent exceptions because they follow C naming). `test/` C++ files are `snake_case` or `PascalCase_suffix`. `res/shaders/` and Python modules are `snake_case`. Generated files keep the source stem plus `.gen`. | A |
| 5 | A C++ test file is `<unit>_test.cpp`, not `test_<unit>.cpp`, `<Unit>Test.cpp` or `<unit>_tests.cpp`. A Python test module is `test_<unit>.py`, never `<unit>_test.py`. | A |
| 6 | A shader file is `<purpose>.<stage>` with a Khronos stage extension: `.vert`, `.tesc`, `.tese`, `.geom`, `.frag` or `.comp`. Shared includes use `.glsl`. Pilot HLSL uses `<purpose>.<stage>.hlsl`. Only `.comp` files declare `local_size_*`. | A |
| 7 | GLSL uniforms start with `u_`, followed by lowerCamel, which is the majority form. | A (prefix), C (casing after the prefix) |
| 8 | Types, enums and enumerators are `PascalCase`. Macros are `UPPER_CASE`. The clang-tidy check ignores the fixed-width numeric aliases `i8` to `f64`, the standard-library protocol names that containers, allocators and transparent lookup require (`value_type`, `is_transparent` and similar), the vendored `RenderInterface_GL3`, `SHIELD_WorldSystem` and `Rml_UIManager` until #1603 and #1604 rename them, and `Camera_Movement` until the shader-scene captures that hash `Camera.h` are regenerated. | B (types), C (enumerators and macros) |
| 9 | Functions, members and constants follow the style of the file they are in. The tree mixes `PascalCase` and `snake_case` functions, and `m_x`, `x_` and `x` members. Constants use `kName` at namespace scope. | C (not enforceable by clang-tidy yet) |
| 10 | Avoid vague nouns that hide a responsibility, such as Manager, Helper, Util, Misc, Data, Info and Common. Name what the thing owns or decides, for example `ShaderProgramCache` instead of `ShaderManager`. Domain terms are allowed: `UtilityAI` is utility-theory AI, and `GBufferInstanceData` is a GPU record. | C |
| 11 | A qualifier that names a real, current alternative is a domain term, not a violation. Examples are `FarWorldMode::Legacy`, a legacy save migration, a `Custom` graphics preset and `FinalBlitPass`, the last pass in the frame. A qualifier that only means "the newer one" is a violation. | C |
| 12 | Third-party code keeps its upstream names. This covers `vendor/`, the RmlUi GL3 backend in `src/luminumbra_client/ui/gl3/` and the Steamworks header shims. | scope |
| 13 | Never rename save-format keys, network messages, hashed protocol keys or anything that feeds `kAuthorityRulesRevision` or a determinism hash as a cleanup. Those renames need their own approved migration. | C |

## Rationale and sources

- C++ Core Guidelines, *Naming and layout* (NL.5, NL.7, NL.8, NL.10 and NL.19):
  <https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#S-naming>.
  Use one consistent style. Make a name say what the thing means, not its type
  or history. Avoid names that are easily misread.
- Google C++ Style Guide, *Naming*: <https://google.github.io/styleguide/cppguide.html#Naming>.
  Names are descriptive and free of noise words. Types are `PascalCase`.
  Constants are `kName`. Test files are `<name>_test`.
- LLVM Coding Standards, *Name Types, Functions, Variables, and Enumerators Properly*:
  <https://llvm.org/docs/CodingStandards.html#name-types-functions-variables-and-enumerators-properly>.
  Type names are nouns that describe what the type is. Function names are verb phrases.
- Khronos glslang reference compiler, stage extensions `.vert .tesc .tese .geom .frag .comp`:
  <https://github.com/KhronosGroup/glslang#execution-of-standalone-wrapper>.
- PEP 8, *Package and Module Names*: <https://peps.python.org/pep-0008/#package-and-module-names>.
  Python `unittest` discovery uses the `test*.py` pattern:
  <https://docs.python.org/3/library/unittest.html#test-discovery>.
- Robert C. Martin, *Clean Code*, chapter 2, "Meaningful Names". It says to make
  meaningful distinctions, and that noise words such as Info and Data do not
  distinguish anything.
- clang-tidy `readability-identifier-naming`:
  <https://clang.llvm.org/extra/clang-tidy/checks/readability/identifier-naming.html>.

The repository's own majority practice sets each casing rule. For example, `src/`
has 519 `PascalCase` C++ files and 4 others. Most `test/` C++ files end in
`_test.cpp`: 377 do, and 6 use a `test_` prefix. 419 of 474 shader uniforms use
the `u_` prefix.

## Ratchet

`tools/ci/check_naming.py` scans the files git lists under the first-party roots,
including untracked ones that are not ignored. It compares the findings with
`tools/ci/naming_baseline.json`. Each finding is keyed by rule, path and name and
keeps a count. Line numbers are not part of the key.

- A finding that is not in the baseline fails.
- A baseline entry that no longer matches the tree also fails. A rename must
  shrink the baseline in the same change. Run
  `python3 -B tools/ci/check_naming.py --shrink-only` to do that. It never adds
  entries.
- The baseline may not grow compared with `HEAD`, or with `--target <ref>`. Run
  `python3 -B tools/ci/check_naming.py --target origin/devel` before submitting.
  Fix a new name instead of adding it to the baseline.
- A shader with an unclosed `layout(` qualifier is reported as
  `shader-layout-unclosed`. Close the qualifier; the checker keeps scanning the
  rest of the file for uniform names either way.

The registered `tools/ci/test_check_naming.py` runs the live check in the Python
test lane (`python3 -B tools/ci/ci_paths.py python-tests`).

## One definition per type

`tools/ci/check_duplicate_types.py` fails when two headers under `src/` define the
same qualified type with different bodies. Each file compiles on its own, but the
linker keeps one copy of each inline member, so an object built from one definition
can be destroyed through the other. Rename one of the types. The check runs as the
CTest `DuplicateTypeContract`.
