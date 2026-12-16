# Devel compile sentinel

`.github/workflows/devel-compile.yml` configures the release preset and compiles
`luminumbra_common` and `common_tests` on every push to `devel`. It runs no tests,
lint or packaging. It exists so a broken devel is reported within one compile, not
after the hour-long CI run.

## Why it exists

Two pull requests can each compile on their own base and still break devel when
merged: on 2026-12-16 two changes each added an entry to a hand-sized
`std::array` in `core/EngineVersion.h.in`, and a removed designated initializer
broke a physics admission test. The `CI` workflow puts devel pushes in one
concurrency group, so during a burst of merges GitHub keeps only the newest
waiting run and the break went unreported for 16 more merges (#2604).

## What it compiles

- `luminumbra_common` compiles the generated `core/EngineVersion.h`, so a wrong
  array size or any other header break fails here.
- `common_tests` compiles the common test sources, including
  `physics/BodyCollisionAdmission_test.cpp`, so an initializer that no longer
  matches its struct fails here.

The build uses `-k 0`, so one run lists every failing translation unit.

## Concurrency

The concurrency group contains the commit SHA and `cancel-in-progress` is
`false`. A newer push never cancels or replaces an older run, so every devel
commit gets its own result and a break can be attributed to the merge that
caused it. GitHub keeps only one waiting run per group, which is why a shared
group would drop the runs in the middle of a burst. The cost is one run per push:
a burst of about 20 pushes starts about 20 runs, limited by the repository's
concurrent job cap and the same runner pool the other workflows use.

## Caches

The job restores the Linux/GCC ccache generation that `ci.yml` saves, using the
same key and restore prefixes, and saves nothing. The package and dependency
source composites under `tools/ci` can still write their exact-key cache on a miss,
as they do for every other workflow.

## Not a gate

The job is advisory. It is not a required check and no other workflow depends on
it. Its permission is `contents: read`, and its timeout is its own (60 minutes,
the cap of the other Linux/GCC build jobs).
