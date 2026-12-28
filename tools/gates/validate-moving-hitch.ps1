<#
.SYNOPSIS
  Moving-hitch regression gate. Productionizes the --profile-fly profiler (the SLOWFRAME per-phase
  logger) into a pass/fail check that LOCKS IN the 2026-06-23 streaming-burst amortization wins:
  water-sim head-of-line block (was ~1500ms), foliage surf-grid re-query (was ~996ms), scatter
  rebuild (was ~132ms). It drives the player forward at constant sprint speed through freshly-streamed
  terrain and asserts no per-phase cost regresses past its ceiling.

.DESCRIPTION
  Runs the Release QA client headless:
    luminumbra_client_qa_app.exe --auto-create-world --auto-enter-world --profile-fly <Seconds> --no-audio --hidden-window
  The SLOWFRAME logger (main_client.cpp, threshold 12ms) emits one line per slow frame with the
  per-phase split (sim/stream/render/present + foliage_inst/scatter) and a SHIELD stream-split
  (water/activation/meshing). Inside the profile-fly window every slow frame is logged (the general
  400-record cap does not apply) and followed by a "profile-fly: t=<seconds>" line; the client prints
  "PROFILEFLY start" when the fly begins at world entry and "PROFILEFLY end ... slow_frames=N
  completed=1" at exit. This script requires both markers and exactly N profile-fly records, so it
  proves it saw the whole window (zero slow frames is a valid, fast run). It EXCLUDES the one-time
  world-entry settling (records with t < WarmupSeconds) and fails if any phase exceeds its ceiling. Ceilings are set well
  above observed sprint-burst worst-case (~60-80ms) but far below the pre-fix regressions (500-1500ms),
  so they catch a re-introduction of the O(all-active) / per-frame-re-query bugs without flapping on
  normal bursts.

  Requires a GPU (the client renders). Intended to run in the GPU gate lane alongside the visual gates.

.NOTES
  Output is UTF-16 with embedded nulls -> we strip \0 before regex. See memory
  [[bash-tool-sandboxed-use-powershell]] / [[moving-lag-streaming-amortization]].
#>
[CmdletBinding()]
param(
    [string]$Exe = "build/release/bin/luminumbra_client_qa_app.exe",
    [int]$Seconds = 22,
    [double]$WarmupSeconds = 3.0,   # skip the one-time world-entry settling, by fly time since world entry
    [string]$ArtifactDir = "build/gate-artifacts",
    # Per-phase ceilings (ms). Observed sprint-burst worst ~60-80ms; pre-fix bugs were 500-1500ms.
    [double]$WaterCeil   = 220.0,
    [double]$FoliageCeil = 220.0,
    [double]$ScatterCeil = 90.0,
    # Parse an existing client log instead of launching the client (offline checks of this parser).
    [string]$ParseLog = ""
)

$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)   # tools/gates -> repo root
Set-Location $repo

if ($ParseLog) {
    $log = $ParseLog
    $clientExit = 0
    Write-Host "[moving-hitch] parsing existing log $log (client not launched)"
} else {
    if (-not (Test-Path $Exe)) {
        throw "client exe not found at '$Exe' - build it first: cmake --build --preset release --target luminumbra_client_qa_app"
    }

    New-Item -ItemType Directory -Force -Path $ArtifactDir | Out-Null
    $log = Join-Path $ArtifactDir "moving-hitch.txt"

    # Kill any stale instance so the relink/run doesn't hit a file lock.
    Get-Process luminumbra_client_qa_app -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 300

    Write-Host "[moving-hitch] running $Exe --profile-fly $Seconds ..."
    & $Exe --auto-create-world --auto-enter-world --profile-fly $Seconds --no-audio --hidden-window *> $log
    $clientExit = $LASTEXITCODE
}
Write-Host "[moving-hitch] client exited ($clientExit); parsing $log"
if ($clientExit -ne 0) {
    Write-Host "[moving-hitch] FAIL: client exited ($clientExit); see $log" -ForegroundColor Red
    exit 1
}

# Read + strip embedded nulls (UTF-16 / interleaved-null output).
$raw = [System.IO.File]::ReadAllText((Resolve-Path $log))
$clean = $raw -replace "`0", ""

# SLOWFRAME records exist only for frames slower than the logger threshold, so a healthy fast run can
# legitimately have none past warmup. Measurement evidence is explicit profiling telemetry instead: the
# world-entry marker, then the client's PROFILEFLY start and completed end records.
if ($clean -notmatch 'Entering world') {
    Write-Host "[moving-hitch] FAIL: insufficient measurement evidence: no world-entry marker in $log - the client never entered the world, so no fly was measured" -ForegroundColor Red
    exit 1
}
$flyStart = [regex]::Match($clean, 'PROFILEFLY start seconds=[0-9.]+')
$flyEnd = [regex]::Match($clean, 'PROFILEFLY end frames=([0-9]+) slow_frames=([0-9]+) elapsed=([0-9.]+) completed=([01])')
if (-not $flyStart.Success -or -not $flyEnd.Success -or $flyEnd.Groups[4].Value -ne '1' -or [uint64]$flyEnd.Groups[1].Value -eq 0) {
    Write-Host "[moving-hitch] FAIL: insufficient measurement evidence: no completed PROFILEFLY start/end telemetry in $log - the profiled fly did not run to its duration" -ForegroundColor Red
    exit 1
}
$flyFrames = [uint64]$flyEnd.Groups[1].Value
$flySlow = [uint64]$flyEnd.Groups[2].Value

# One record per SLOWFRAME line, in log order. Its stream-split line and, inside the fly window, its
# profile-fly line (always the record's last line) follow it. Only a stream-split line with a parseable
# water measurement counts as the record's split.
$records = New-Object System.Collections.Generic.List[object]
$current = $null
foreach ($line in ($clean -split "`r?`n")) {
    if ($line -cmatch 'SLOWFRAME [0-9.]+ms') {
        $current = [pscustomobject]@{ Line = $line; Split = $null; T = $null; Frame = $null }
        $records.Add($current)
        continue
    }
    if ($null -eq $current) { continue }
    if ($line -cmatch 'stream-split:') {
        if ($line -cmatch 'water=[0-9.]+') { $current.Split = $line }
        continue
    }
    $fly = [regex]::Match($line, 'profile-fly: t=([0-9.]+) frame=([0-9]+)')
    if ($fly.Success) {
        $current.T = [double]$fly.Groups[1].Value
        $current.Frame = $fly.Groups[2].Value
        $current = $null
    }
}
$flyRecords = @($records | Where-Object { $null -ne $_.T })
if ([uint64]$flyRecords.Count -ne $flySlow) {
    Write-Host "[moving-hitch] FAIL: incomplete profiling stream: $($flyRecords.Count) profile-fly slow-frame records in $log, client logged $flySlow" -ForegroundColor Red
    exit 1
}

# The bounded console sink can drop a single message, so a retained SLOWFRAME and profile-fly pair does not
# prove its water cost was logged. A record without a parseable stream-split water value would otherwise be
# left out of the steady-state split and read as zero water cost: reject the run instead.
$unsplit = @($flyRecords | Where-Object { $null -eq $_.Split })
if ($unsplit.Count -gt 0) {
    $named = ($unsplit | Select-Object -First 10 | ForEach-Object { "t=$($_.T) frame=$($_.Frame)" }) -join '; '
    Write-Host "[moving-hitch] FAIL: incomplete profiling stream: $($unsplit.Count) of $($flyRecords.Count) profile-fly slow-frame records in $log have no parseable stream-split water measurement ($named), so their water cost is unmeasured" -ForegroundColor Red
    exit 1
}

# Skip the world-entry settling by fly time, then take the worst of each phase across the steady state.
$steadyRecords = @($flyRecords | Where-Object { $_.T -ge $WarmupSeconds })
$steady = @($steadyRecords | ForEach-Object { $_.Line })
$steadySplit = @($steadyRecords | ForEach-Object { $_.Split })
Write-Host "[moving-hitch] profile fly: $flyFrames frames, $flySlow slow; $($steady.Count) slow after the ${WarmupSeconds}s warmup"
if (@($steady).Count -eq 0) {
    Write-Host "[moving-hitch] no slow frames after the ${WarmupSeconds}s warmup ($flySlow profile-fly slow-frame records); steady-state worst values are 0"
}

function Max-Phase([string[]]$lines, [string]$key) {
    $m = 0.0
    foreach ($l in $lines) {
        $hit = [regex]::Match($l, [regex]::Escape($key) + '=([0-9.]+)')
        if ($hit.Success) { $v = [double]$hit.Groups[1].Value; if ($v -gt $m) { $m = $v } }
    }
    return $m
}

$worstFoliage = Max-Phase $steady 'foliage_inst'
$worstScatter = Max-Phase $steady 'scatter'
$worstWater   = Max-Phase $steadySplit 'water'
$worstTotal   = 0.0
foreach ($l in $steady) {
    $hit = [regex]::Match($l, 'SLOWFRAME ([0-9.]+)ms')
    if ($hit.Success) { $v = [double]$hit.Groups[1].Value; if ($v -gt $worstTotal) { $worstTotal = $v } }
}

Write-Host ("[moving-hitch] steady-state worst: water={0:N1}ms (<= {1}) foliage_inst={2:N1}ms (<= {3}) scatter={4:N1}ms (<= {5}) | worst-frame-total={6:N1}ms" -f `
    $worstWater, $WaterCeil, $worstFoliage, $FoliageCeil, $worstScatter, $ScatterCeil, $worstTotal)

$fail = @()
if ($worstWater   -gt $WaterCeil)   { $fail += ("water-sim regressed: {0:N1}ms > {1}ms ceiling (head-of-line block / O(all-active) snapshot?)" -f $worstWater, $WaterCeil) }
if ($worstFoliage -gt $FoliageCeil) { $fail += ("foliage rebuild regressed: {0:N1}ms > {1}ms ceiling (per-frame surf-grid re-query / cache invalidated?)" -f $worstFoliage, $FoliageCeil) }
if ($worstScatter -gt $ScatterCeil) { $fail += ("scatter rebuild regressed: {0:N1}ms > {1}ms ceiling (per-chunk scatter cache bypassed?)" -f $worstScatter, $ScatterCeil) }

if ($fail.Count -gt 0) {
    Write-Host "[moving-hitch] FAIL:" -ForegroundColor Red
    $fail | ForEach-Object { Write-Host "  - $_" -ForegroundColor Red }
    exit 1
}

Write-Host "[moving-hitch] PASS - all steady-state phase costs within ceilings." -ForegroundColor Green
exit 0
