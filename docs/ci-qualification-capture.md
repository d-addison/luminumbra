# Manual AC2/AC4 CI capture

The `ci.yml`, `windows-daily.yml`, `asan.yml` and `performance.yml` workflows accept an optional
`qualification_capture` boolean and `expected_sha` full lowercase commit SHA.
The default is disabled. Enabling capture adds evidence to the existing Linux,
ASan, MSVC and UCRT test lanes and runs an independent candidate server capture.
It does not add routine devel PR gates or change the existing paired performance
comparison. Windows dispatches queue with scheduled daily runs without cancelling them.
The other manual capture runs have their own uncancelled concurrency groups.

All four dispatches must resolve to the same candidate, including the workflow
files and helper code. Preflight refuses a moved branch, a dirty checkout, a
workflow SHA mismatch, or missing AC2/AC4 dependencies before installing/building.
The candidate must contain `compare_ambient_receipts.py`, the simulation capture,
proposal and checker modules, and `tools/perf/baselines/sim-budgets.json`. Capture
routing alone does not provide those dependencies from another revision.

Dispatch all four workflows against a branch or tag whose tip is the candidate.
Use the full SHA already recorded by the integration qualification plan:

```sh
candidate_sha=FULL_40_CHARACTER_LOWERCASE_SHA
candidate_ref=EXISTING_BRANCH_OR_TAG_AT_THAT_SHA
for workflow in ci.yml windows-daily.yml asan.yml performance.yml; do
  gh workflow run "$workflow" --repo d-addison/luminumbra --ref "$candidate_ref" \
    -f qualification_capture=true -f expected_sha="$candidate_sha"
done
```

Record the resulting run IDs and attempts explicitly. The CI run produces
`linux-gcc`; Daily Windows produces `windows-msvc` and `windows-ucrt64` through
`windows-build.yml`; ASan produces `asan`; Performance
produces `server-capture`.

Linux GCC qualification uses four ordered build jobs, each retaining its existing
60-minute deadline: `luminumbra_common` and its dependencies, `luminumbra_client`
and its remaining dependencies, `common_tests`, then an incremental default build
for every remaining target. This is build-target sharding: a single cold build
already measured 53m49s, so merely moving tests to other jobs is insufficient.
Each job transfers a tar checkpoint of the build tree and tracked sources.
PAX timestamps (including nanoseconds), modes, generated files and Ninja metadata
survive the transfer so a fresh checkout does not trigger the completed work again.
Checkpoints are internal run artifacts with seven-day retention; the final capture
continues to declare binaries `not-exported` to qualification-chain consumers.

Each of `Linux / GCC shard 1/3`, `Linux / GCC shard 2/3` and
`Linux / GCC shard 3/3` consumes that completed tree, without a cold build, and
uses the planner's GCC shard IDs. The required job remains
`linux-result`, named `Linux / GCC`. It checks the exact CTest union and writes
`qualification-linux-gcc-SHA-RUN_ID-ATTEMPT` with the unchanged root
`qualification-capture.json` and `ctest.junit.xml` files. The manifest reuses the
ASan shard contract: ordered records, identical binary digests, one ambient receipt,
and successful producer outcomes. Successful shards from earlier attempts of the
same run may be reused; newer attempts or mixed identities/digests are refused.
Legacy full-producer captures remain verifiable. Networking evidence belongs to
shard 1 on both routes. On main, qualification shard 1 reuses the completed build
for packaging with testing and the optional prefab runtime disabled; it does not
start a second cold build. Routine shards `[1,2]` keep their original build,
selection, cache and packaging behavior.

The planning budget per build partition is at most 30 minutes of native work plus
up to 10 minutes for setup and checkpoint transfer (40/60 minutes, below 70%).
The 53m49s cold build is split across four dependency closures rather than repeated.
For either test job, even charging the entire observed 15m18s test duration to one
shard leaves room for 10 minutes of setup/transfer; shard 1 additionally reserves
10 minutes for incremental main packaging (35m18s/60). The aggregate has a five-minute
deadline and a target budget below 3m30s. These are planning allocations, not measured
per-target timings; the first hosted capture must confirm them, including transfer
costs. No local C++ build is needed to test the workflow contract.

A final `always()` job-time check uses the single `MAX_JOB_TIME_SHARE = 0.8`
constant in `tools/ci/job_headroom.py`. At or above that share of the existing job
timeout, qualification fails and routine GCC shards warn. It measures from before
setup/build through the final uploads, including tests; missing/invalid timing
also refuses qualification. The previously successful 58m22s/60m job is therefore
red, while a 30-minute run is quiet. A successful headroom step cannot turn an
earlier failed step green. Neither job, CTest nor subprocess deadlines are raised.

For qualification captures, MSVC splits work into two jobs with unchanged
90-minute job deadlines. `build / Windows / MSVC full qualification` skips the
standalone Python contracts, builds once, runs the full CTest selection (shard 0)
and the CTest headroom check, and writes the binary-bound `windows-msvc` manifest.
`build / Windows / MSVC Python contracts qualification` runs the standalone
Python contracts with the selected Python runtime, dependencies, jq and MSVC
developer shell, without a C++ build. Routine PR and daily runs retain native
shards `[1,2]`, move the unpinned tests to hosted shards `[3,4,5]`, and run
standalone contracts in the separate `Windows / MSVC Python contracts` job under
the same 90-minute deadline. The required `Windows / MSVC` aggregate waits for the
native and hosted shards and the Python companion and checks their expected
results. UCRT64 and required check names are unchanged. Artifact names have this form:

```text
qualification-LANE-FULL_SHA-RUN_ID-RUN_ATTEMPT
```

An `always()` upload retains incomplete diagnostic evidence after a producer
failure. Such an upload is not a successful capture. A complete manifest requires
all producer step **outcomes** to be `success`. Validation separately checks the
exact completed producer job's GitHub status and conclusion, and binds the ZIP
to GitHub's recorded artifact SHA-256, size and originating run. Missing digests,
expired artifacts, ambiguous names or changing pagination fail closed. Windows
job identities include the reusable caller prefix `build / `; the workflow identity
is `windows-daily.yml`. Evidence from `ci.yml` cannot substitute for a daily capture.
For `windows-msvc`, `validate-chain` also requires exactly one prefixed Python
contracts companion from the same run ID and attempt, completed with conclusion
`success`. Missing, ambiguous, failed, cancelled, skipped, unfinished or mismatched
companions refuse the lane, including older captures without the companion.
The native manifest can be uploaded before the companion finishes; a complete
native manifest alone does not satisfy chain validation.

List artifacts for each recorded run and select the exact name above. Download
its original ZIP without unpacking or repacking it. Replace `/path/to/captures`
with an existing directory outside the checkout:

```sh
gh api repos/d-addison/luminumbra/actions/runs/RUN_ID/artifacts --paginate
gh api repos/d-addison/luminumbra/actions/artifacts/ARTIFACT_ID/zip > /path/to/captures/LANE.zip
```

Check out the candidate with a clean worktree, keep downloaded ZIPs and output
outside it, and validate all five selections together:

```sh
python3 tools/ci/qualification_capture.py validate-chain \
  --expected-sha "$candidate_sha" \
  --artifact linux-gcc CI_RUN_ID CI_ATTEMPT /path/to/captures/linux-gcc.zip \
  --artifact windows-msvc WINDOWS_RUN_ID WINDOWS_ATTEMPT /path/to/captures/windows-msvc.zip \
  --artifact windows-ucrt64 WINDOWS_RUN_ID WINDOWS_ATTEMPT /path/to/captures/windows-ucrt64.zip \
  --artifact asan ASAN_RUN_ID ASAN_ATTEMPT /path/to/captures/asan.zip \
  --artifact server-capture PERF_RUN_ID PERF_ATTEMPT /path/to/captures/server-capture.zip \
  --output /path/to/captures/qualification-chain.json
```

The output path must be new. The validator extracts only declared evidence into
a temporary directory, verifies every digest, rejects missing or duplicate lanes,
and checks source, fixture and workload identities. GitHub read access through
`gh api` is required. An unavailable API or unresolved producer is a refusal.

Each ambient lane must contain exactly one passed
`AmbientDeterminismReceipt.EmitsConstructorAndEvolvedHashes` testcase. A property
and stdout from that same testcase may represent the same receipt; two testcases
or repeated stdout receipts are refused. The fixed inputs are seed `424242`,
64 ticks, and AVX2 dispatch ceiling `256`. The seed/tick/ceiling
and six constructor/evolved hash fields must agree across the four lanes. CPU SIMD
reporting is informational. The fixture definition is the candidate's canonical
`data/common` hash with `headless-server` scope.

The server capture uses ordered presets `default`, `mountains`, `archipelago`,
seed `1337`, 600 ticks per replay, and surface/collision radius 1, with smoke,
ecological and planted rosters and no audio. It retains all raw smoke JSON and
logs, the capture identity/command manifest, deterministic budget proposal, and
existing budget check with a snapshot of the candidate's baseline. Validation
rebuilds the proposal and check from the selected raw capture. The recorded
server executable digest is checked against the capture manifest; ambient
executable digests may differ across platforms.

A valid chain reports ambient agreement and valid candidate capture only.
`budget_qualified` and `native_qualified` remain false. Unpinned limits, paired
comparison results, literal receipt pins, client/server binary availability and
native qualification require the separate accepted integration/pinning work.
This path does not export executables or claim those remaining results.
