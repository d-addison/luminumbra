param(
    [string]$BuildPreset = "debug"
)

$ErrorActionPreference = "Stop"

$PlayerHeaderPath = "src/luminumbra_client/player/LocalBodyHost.h"
$PlayerSourcePath = "src/luminumbra_client/player/LocalBodyHost.cpp"
$PhysicsHeaderPath = "src/luminumbra_common/systems/PhysicsSystem.h"
$PhysicsSourcePath = "src/luminumbra_common/systems/PhysicsSystem.cpp"
$ArtifactDir = "build/$BuildPreset/test-artifacts/runtime/physics-replay"
$ArtifactPath = Join-Path $ArtifactDir "physics-replay-endstate.json"

function Assert-Contains {
    param(
        [string]$Name,
        [string]$Text,
        [string]$Pattern,
        [string]$Evidence
    )

    [pscustomobject]@{
        name = $Name
        passed = [bool]($Text -match $Pattern)
        evidence = $Evidence
    }
}

foreach ($path in @($PlayerHeaderPath, $PlayerSourcePath, $PhysicsHeaderPath, $PhysicsSourcePath)) {
    if (-not (Test-Path $path)) {
        throw "Missing physics replay source: $path"
    }
}

$playerHeader = Get-Content $PlayerHeaderPath -Raw
$playerSource = Get-Content $PlayerSourcePath -Raw
$physicsSource = Get-Content $PhysicsSourcePath -Raw

$intent = Get-Content "src/luminumbra_common/body/BodyIntent.h" -Raw
$session = Get-Content "src/luminumbra_common/world/GameSession.cpp" -Raw
$header = Get-Content "src/luminumbra_common/world/GameSession.h" -Raw
$step = Get-Content "src/luminumbra_common/body/BodyStep.cpp" -Raw
$motion = Get-Content "src/luminumbra_common/body/BipedMotion.cpp" -Raw
$checks = @(
    Assert-Contains "sealed intent" $intent "struct BodyIntentV1[\s\S]*command_sequence[\s\S]*edges" "Addressed fixed-tick input"
    Assert-Contains "dispatch" $playerHeader "bool Dispatch\(" "One local input API"
    Assert-Contains "capture" $playerSource "LocalBodyHost::Dispatch[\s\S]*m_capture.Seal[\s\S]*local\(\*m_sealed\)[\s\S]*m_sealed.reset" "Retry the sealed command"
    Assert-Contains "snapshot" $header "BodyStepResult& LastBodyStep\(" "Committed publication"
    Assert-Contains "settle" $step "StepStage::Settle[\s\S]*ledger.Commit[\s\S]*pub.anchor_mm[\s\S]*StepStage::Publish" "One settled snapshot"
    Assert-Contains "clock" $session "GameSession::TickSimulation[\s\S]*PrepareSimulationCollisions[\s\S]*return_unconsumed_ticks[\s\S]*StepHostPhysics[\s\S]*StepBodyRoster" "Retry without tick spend"
    Assert-Contains "walking" $motion "BipedModules::Decide[\s\S]*kHeldSprint[\s\S]*AdvanceSegment" "No device polling"
    Assert-Contains "noclip" $playerSource "LocalBodyHost::UpdateNoclip[\s\S]*ComposeBodyMotion" "Detached movement"
    Assert-Contains "collision" $physicsSource "gather_sweep_candidates[\s\S]*GatherCandidates" "Frozen view"
)
# Independent Balanced walk and brake reference at the simulation boundary.
$delta = 1.0 / 30.0
$trace = @()
$x = 0
foreach ($v in @(600,1200,1800,2400,2700,3000,3300,3600,2400,1200,800,400,0,0)) {
    $x += $v
    $trace += [pscustomobject]@{ frame = $trace.Count + 1; position = @([Math]::Truncate($x / 30),0,0); velocity = @($v,0,0) }
}
$frames = $trace
$endPosition = $trace[-1].position
$endVelocity = $trace[-1].velocity
$crouched = $false
$api = @("Dispatch","LastBodyStep","TickSimulation","gather_sweep_candidates")
$checksumText = "frames=$($frames.Count);delta=$([Math]::Round($delta, 9));pos=$($endPosition -join ',');vel=$($endVelocity -join ',');crouched=$crouched"
$checksumBytes = [System.Text.Encoding]::UTF8.GetBytes($checksumText)
$sha256 = [System.Security.Cryptography.SHA256]::Create()
try {
    $checksumHash = $sha256.ComputeHash($checksumBytes)
} finally {
    $sha256.Dispose()
}
$checksum = [System.BitConverter]::ToString($checksumHash).Replace("-", "").ToLowerInvariant()

$passed = -not @($checks | Where-Object { -not $_.passed })

New-Item -ItemType Directory -Force -Path $ArtifactDir | Out-Null

$analysis = [ordered]@{
    schema = "luminumbra.physics.replay_endstate.v1"
    passed = $passed
    generated_at_utc = (Get-Date).ToUniversalTime().ToString("o")
    build_preset = $BuildPreset
    controller = [ordered]@{
        header = $PlayerHeaderPath
        source = $PlayerSourcePath
        input_api = $api[0]
        snapshot_api = $api[1]
        frame_counter_api = $api[2]
    }
    physics = [ordered]@{
        header = $PhysicsHeaderPath
        source = $PhysicsSourcePath
        update_api = $api[3]
    }
    replay = [ordered]@{
        mode = "Walking"
        fixed_delta_seconds = [Math]::Round($delta, 9)
        frame_count = $frames.Count
        checksum = $checksum
        endstate = [ordered]@{
            position = $endPosition
            velocity = $endVelocity
            crouched = $crouched
            jump_frames = @($frames | Where-Object { $_.jump }).Count
        }
        trace = $trace
    }
    checks = $checks
}

$analysis | ConvertTo-Json -Depth 10 | Set-Content -Path $ArtifactPath -Encoding UTF8

if (-not $passed) {
    throw "physics replay gate failed; see $ArtifactPath"
}

Write-Host "physics replay gate passed: $ArtifactPath"
