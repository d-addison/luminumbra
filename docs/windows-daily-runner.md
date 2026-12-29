# Daily Windows runner

`windows-daily.yml` runs the full MSVC and MSYS2 UCRT64 builds, Python contracts,
CTest shards and their inventory aggregates. UCRT64 runs entirely on the user's
Windows machine; MSVC is split with hosted runners, as described below. Its one daily cron is 10:17 UTC (05:17 US Eastern standard time,
06:17 daylight time). GitHub schedules load the workflow file from the default branch, where this
workflow must also be present. Each scheduled self-hosted build resolves `devel`
once and tests that immutable SHA throughout its jobs, hosted ones included. The
hosted compile summaries record the MSVC tools version, compiler file version and
tested commit. All actions remain pinned to full commit SHAs.
Normal CI retains its cheap hosted Windows runner, asset and Python checks.

## MSVC test split

| Job | Runner | Work |
| --- | --- | --- |
| `Hosted MSVC compile shard 1-4/4` | `windows-2025` | Compile the whole build once and upload its programs |
| `Hosted MSVC tests shard 3-5` | `windows-2025` | Restore those programs and run every test that is not pinned |
| `MSVC compiler cache` | self-hosted | Compile the pinned programs' objects into ccache |
| `MSVC shard 1-2` | self-hosted | Build the pinned programs and run the pinned tests |

`tools/ci/windows_split.py` pins GL tests (`RESOURCE_LOCK luminumbra_gl_context`),
`RUN_SERIAL` tests, the debugger tests and a reviewed list of tests with a
wall-time bound, together with everything related to them. The `Windows / MSVC`
aggregate refuses a test that ran in no shard, in two shards or in the wrong lane.

When it reports a new pinned test, add its program to `PINNED_TARGETS`. A new test
that asserts on measured time belongs in `TIMING_TESTS`, unless it is `RUN_SERIAL`.

`tools/ci/windows_handoff.py` passes the compile output on. It refuses a missing
part, another revision or an altered file. Hosted builds use no compiler cache:
the repository's 10 GB Actions cache is full, and one build needs about 2.5 GB.

A full qualification capture does not use the split: one self-hosted job still
builds and tests everything.

## Runner setup

The repository runner needs labels `[self-hosted, windows, x64, lum-windows]`.
Install Git for Windows with Bash and cygpath, PowerShell >= 7.4, CMake/CTest >= 3.21,
Ninja, 7-Zip, GitHub CLI (`gh`), and Visual Studio with the x64 MSVC C++ tools,
Windows SDK and vswhere. Make these tools available to the service account.
CTest 3.21 provides JUnit output; PowerShell 7.4 propagates native command errors.
The previous jobs did not pin exact versions for those tools. The workflow
selects CPython **3.14.8 x64**, stages checksum-pinned MSVC ccache **4.14.1** and
Mesa3D llvmpipe **26.1.7**, and installs/updates the original MSYS2 UCRT64 packages
(Git, ccache, CMake, GCC, Ninja, Python, numpy and Pillow). MSYS2 package versions
remain rolling, as before. Network access for actions, packages and dependencies
is needed on the runner. `tools/ci/windows_runner_preflight.py` verifies tools
and names missing prerequisites before configuration; it never builds anything.
Checkouts clean the persistent worktree. Separate ccache directories live under
the service account's LocalAppData, outside the worktree and job temp: 20G for
MSVC (one full `/Z7` build is estimated at 2-2.5 GB) and 4G for UCRT64. Native
smoke shares the MSVC directory, so both workflows must use the same cap. MSVC
jobs print hits, size and cleanups right after compiling; a rising cleanup count
means the cap is too small again.
The aggregate jobs expose the selected CPython interpreter to Bash as `python3`;
MSVC standalone contracts enter the same x64 developer environment as the build.
Existing 90/85-minute build and five-minute aggregate limits remain unchanged.

Follow GitHub's official instructions for
[adding a repository self-hosted runner](https://docs.github.com/en/actions/hosting-your-own-runners/managing-self-hosted-runners/adding-self-hosted-runners)
and [configuring it as a service](https://docs.github.com/en/actions/hosting-your-own-runners/managing-self-hosted-runners/configuring-the-self-hosted-runner-application-as-a-service).
The user creates the registration token in repository **Settings > Actions >
Runners** and enters it locally; it is never committed. Add `--labels lum-windows`
to the local configuration command; the runner supplies the other default labels.
Run the service under a dedicated non-admin local account. Installing the service
itself requires an elevated setup session. No registration script or credentials
are stored in this repository.

Trigger on demand with `gh workflow run windows-daily.yml` (optionally `--ref`
with a branch or tag). For a same-repository pull request, add the `windows-proof`
label. Synchronize, reopened and ready-for-review events run only while that
label is present, and a labeled event runs only when the added label is
`windows-proof`, so marking a labeled draft ready starts its proof run. Every other
pull-request event (no proof label, a fork, or another label being added) is a
no-op run in a unique concurrency group, so it never cancels a running proof. Fork PRs
cannot reach any self-hosted job through this workflow, and a fork could edit its
own copy of the workflow, so the repository's server-side setting **Settings >
Actions > General > Fork pull request workflows > Require approval for all external
contributors** (API policy `all_external_contributors`) must stay on. Draft rejection remains in
place. Manual and scheduled runs queue without cancelling each other; a PR run
cancels only older daily proof runs for that PR. See
[manual qualification capture](ci-qualification-capture.md) for binary-bound evidence.

A red scheduled or manual run creates or updates the open **Daily Windows run**
issue carrying the `windows-daily` label (an issue with that title but no label is
ignored), with a failure comment naming the run URL, head SHA and failed
jobs. A later passing run comments and closes it. The report uses only the
workflow token through `gh`, and only for runs of `devel` or `main`: a manual
dispatch from any other branch builds and reports in its own run but never writes
the issue. PR proof runs do not update the issue. Red Windows
proof does not freeze `devel` landings. Release-cut promotion requires successful
self-hosted MSVC and UCRT64 builds of the candidate or a devel ancestor within
three days, tolerating two missed daily runs. It also requires a successful hosted
compile at the exact candidate commit. Main release cuts require that exact hosted
proof too; dispatch the daily workflow at the main candidate when collecting its
release qualification. Evidence uses the actual tested SHA in artifact names,
current run attempts and green jobs on the expected runners. Missing, failed,
stale, partial or unreadable evidence refuses promotion or cutting. The hosted
compile proof does not wait for any test job.
