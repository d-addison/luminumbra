# Profiling: finding where the time goes

`tools/perf/profile.py` is the one entry point for answering "where does the time
go?" for the server, a session host, a joining player, a headless world and the
client's frames. It samples a real run, splits it into steps (ticks or frames),
and shows the cost of a *typical* step separately from the *slow* ones, so a hitch
every tenth step is shown as a hitch and not averaged away. Standard library only,
Python 3.10 or newer.

It exists because a hand-written `perf` command once showed that 96 % of a session
host's step was a single checksum (`SessionPlayers::Hash`) and nothing in the
repository would have shown that. The first thing to do with an unexplained slow
run is `profile.py record`, not a guess.

## Which layer answers which question

| Question | Use | Cost |
| --- | --- | --- |
| Where does the CPU time of a server, host, guest or headless world go, by function and by system? Which steps are slow and why? | `profile.py record` and `report` (sampler plus step markers) | about a minute, needs Linux `perf` |
| Did my change make it faster or slower, and by how much can I trust that? | `profile.py compare` (alternating runs, CPU time, verdict) | 6 or more pairs of runs |
| Must this hot path stay below a share or a work count in CI? | `profile.py check` with `tools/perf/profile_budgets.json` | seconds once profiles exist |
| What did the client spend per frame on the CPU and per pass on the GPU, and what were the slowest frames doing? | `profile.py frames` on the logs of a hidden-window run on a real graphics card | one run on the graphics host |
| Does the simulation stay inside its deterministic work budgets? | `tools/perf/check_sim_budgets.py` and [sim budget telemetry](sim-budget-telemetry.md); [deterministic work budgets](deterministic-work-budgets.md) | CI-stable counts |
| Per-pass render timings for one render change, qualification, regression gate between revisions | `tools/perf/perf.py`, [render benchmark](render-benchmark.md), [performance measurement](performance.md) | graphics host |
| A named zone inside a frame, live, with a timeline | Tracy zones (`Profiler.h`, off by default) or PIX (`PixProfiler`) | interactive |

Rule of thumb: start with `record` and `report` to find the cost, use the
existing sim-budget and render-benchmark tools to guard it, and use `compare` only
to settle "is this change really faster". `profile.py` does not replace them. It
sits in front of them: it names the function or pass, and those tools hold the line.

## Recording

```sh
python3 tools/perf/profile.py scenarios
python3 tools/perf/profile.py record session-host-alone \
    --server /build/me/bin/luminumbra_server_app --out-dir /build/me/prof-host
python3 tools/perf/profile.py report --profile /build/me/prof-host/profile.json
```

Copy the server binary first if a build may replace it while you profile. When the
binary is older than the data in the checkout, point `--source` at a tree with
matching `data/common` and `worlds/atlas/presets`; the run then reports FAILED, not
a wrong profile, if the content does not match.

Scenarios shipped: `session-host-alone`, `session-host-join` (host plus one joining
player, both processes profiled), `headless-world`, and `selftest-planted`.
Client runs (`client-frames-*`) are listed too but only print command lines.

The sampler is `perf record -e cpu-clock:u -F 499 --call-graph dwarf,8192` with
`CLOCK_MONOTONIC` timestamps, and `perf script --no-inline`. The tool finds a
working `perf` itself: `--perf`, else `$LUMINUMBRA_PERF`, else the `perf` on the
path followed by the `/usr/lib/linux-tools-*/perf` copies, and it runs each
candidate on a trivial command before trusting it (the Ubuntu wrapper in `/usr/bin` fails on WSL kernels).
Hardware counters are often missing on WSL; the tool uses software clocks only.
If no profiler works, the result is **unevaluated** (exit code 3). It is never a pass.

### Step markers

Per-step boundaries come from `src/luminumbra_common/core/StepMarker.h`. When
the environment variable `LUMINUMBRA_STEP_MARKERS=<file>` is set, `RunFixedTicks`
in `ServerWorldRunner.cpp` appends one tab-separated line per tick: label, index,
start and end time, and the thread's CPU time. `record` sets the variable for you.
The default is off: the cost is one relaxed atomic load per step. The log is
observation only. Simulation code, hashes, saves and checkpoints never read it,
so it cannot change identity. Without markers (an older binary) the tool infers steps
from gaps in the samples and says in the summary that this is unreliable.

### Reading the summary

`summary.txt` is written for a reader who does not know the code base. It gives:
the dominant cost and the path to it; **typical** step cost and **slow** step cost,
each with its own top functions; whether slow steps recur ("every 10 steps, 100 %
of gaps agree"); self and inclusive cost per function and per system
(`tools/perf/profile_systems.json` maps source paths and symbols to systems); time
*running* versus *waiting* (a step thread blocked on workers or the clock), per
thread; and the load during the run. A slow tier is split into `HITCH` (very heavy
steps) and `moderately slow` when the costs differ by a factor of four or more.
Slow steps are classified by thread CPU time, so machine load does not create
false hitches.

`profile.json` (schema `luminumbra.profile/1`) holds the same numbers plus the
stamp: commit, dirty state, build type, compiler, scenario, seed, CPU, load. The
flame graphs `<process>.flame.svg` (all steps) and `<process>.flame.slow.svg` (slow steps only),
plus `<process>.flame.gpu.svg` for clients, are self-contained SVG: hover for names, no scripts or network assets.
`report --exclude <function>` (with raw `--perf-script` input) removes a known
cost so the next one becomes visible.

## Comparing two builds

```sh
python3 tools/perf/profile.py compare headless-world \
    --a /build/me/old/luminumbra_server_app --b /build/me/new/luminumbra_server_app --pairs 8
```

Runs alternate A, B, A, B so drift in machine load hits both. The measure is step
CPU time (and work counts), not wall time. Wall time is only used when the machine
was quiet, and the load is recorded either way. The verdict is one of:

- **REAL**: the paired difference has a confidence interval that excludes zero and
  the sign test agrees;
- **NOISE**: the interval includes zero and the run was precise enough to rule out
  `--min-effect`;
- **NOT ENOUGH DATA**: too few pairs, or too noisy to say.

The output always states the smallest difference it could have detected under the
current load. At load 20 or more, on the planted self-test, that was about 1 to 4 %.
A minute-long server run will give fewer pairs, so ask for a larger effect size,
not a longer claim.

## Budgets in CI

`tools/perf/profile_budgets.json` lists hot-path rules. Run:

```sh
python3 tools/perf/profile.py check --profile a/profile.json --profile b/profile.json
```

Rule kinds:

- `work`: an exact count from the run (ticks, bytes, calls). Preferred in CI,
  because counts do not move with machine load. Counts must not vary between documents.
- `share`: a function's or system's self or inclusive share of the step. Uses the
  median across two or more documents, because one run can be unlucky.
- `steps`: slow-step share of step time, or the percentage of slow steps.

Each rule has a limit (`max`, `min` or `equals`). The overall result is pass, fail
(exit 1) or unevaluated (exit 3, a rule that could not be judged: missing data, one
document where several are required, a function below the table floor). Unevaluated is not a pass.
The shipped hash rules (`session-host-hash-share`, `session-join-guest-hash-share`,
`session-host-slow-steps`) are expected to fail until the checksum cost is fixed;
then they hold the line.

## Client frames

The client has no sampler layer here. It writes per-frame CPU buckets
(`--frame-attribution-csv`) and per-pass GPU timers (`--gpu-pass-timing`), and
`--render-benchmark … --render-benchmark-schema v3` writes per-frame rows.
`profile.py frames` reads those and joins CPU zones and GPU passes on the frame
number, in the same document format as the server profiles:

```sh
python3 tools/perf/profile.py frames --logs RUNDIR/logs --out-dir RUNDIR/report
python3 tools/perf/profile.py frames --benchmark RUNDIR/render-benchmark.json
```

The report gives p50, p95 and p99 frame time, the share of CPU zones (`cpu:foliage`,
`cpu:render`, …) and GPU passes (`gpu:shadow`, …), which zone or pass the slow
frames spend extra time in, whether slow frames recur, and the five slowest frames
with their three largest causes. A pass whose timer was not ready or was dropped is
listed as unavailable, never counted as zero. A software renderer, or fewer than
30 frames, makes the result **unevaluated**.

The commands for the graphics host are printed, not run, by:

```sh
python3 tools/perf/profile.py frames --print-commands client-frames-fly
python3 tools/perf/profile.py frames --print-commands client-frames-traversal
python3 tools/perf/profile.py frames --print-commands client-frames-fixed-view --param frames=900
```

Each prints a PowerShell script for the Windows machine: it checks that no client is
running, measures how busy the machine is, records `nvidia-smi` before and after,
starts `luminumbra_client_app.exe` with `--hidden-window` (never a visible window,
never `--help`) and copies the logs back with the follow-up `frames` command. The
person who books the graphics card runs it. Nothing in the repository runs it.

## Adding a scenario

Scenarios are data in `tools/perf/profile_scenarios.json`. Add an entry under
`scenarios`:

```json
"my-scenario": {
  "description": "One sentence a non-specialist can read.",
  "binary": "server",
  "params": {"seed": 1337, "ticks": 600},
  "work": {"ticks": "ticks"},
  "processes": [
    {"name": "host", "profile": true,
     "args": ["--root", "{root}", "--no-audio", "--seed", "{seed}", "--ticks", "{ticks}",
              "--artifact", "{artifact}"]}
  ]
}
```

`{root}`, `{artifact}` and `{port}` are filled in by the tool; every other
`{name}` comes from `params` and can be overridden with `--param name=value`.
`work` names counters read from the artifact (the exact counts that `work` budget
rules can use). A scenario with several `processes` starts them together (host first);
only those with `"profile": true` are sampled. Add a test case in
`tools/perf/test_profile.py` (the scenario tests check that every scenario resolves
to a command line), then, if the scenario should be guarded, add rules to
`profile_budgets.json`.

A client run goes under `client_runs` in the same file, with `args` for
`luminumbra_client_app.exe`, `collect` (files to bring back) and `read`. The
test suite refuses a recipe that lacks `--hidden-window` or contains `--help`.

## Proving the tool itself

```sh
python3 tools/perf/profile.py selftest              # compiles and samples the planted program (needs g++ or clang++, and perf)
python3 -B tools/perf/test_profile.py               # CI: parser, statistics, budgets, frames; no perf needed
```

`selftest` builds `tools/perf/profkit/selftest/planted.cpp`, a program with a planted
slow function and a planted periodic hitch, and checks that both are named; that two
equal builds compare as equal; and that a planted 10 % slowdown is detected, or
reported as undetectable at the current load. The CI tests run the parsers and
statistics on recorded sample files under `tools/perf/testdata/profile/`, so CI needs
no `perf`. The client-frame fixtures are generated in the test, synthetic by design:
no real graphics-card capture has been recorded yet.
