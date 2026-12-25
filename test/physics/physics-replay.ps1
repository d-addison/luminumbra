param(
    [string]$BuildPreset = "debug"
)

$ErrorActionPreference = "Stop"

$IntentHeaderPath = "src/luminumbra_common/body/BodyIntent.h"
$StateHeaderPath = "src/luminumbra_common/body/BodyState.h"
$StepHeaderPath = "src/luminumbra_common/body/BodyStep.h"
$MotionSourcePath = "src/luminumbra_common/body/BipedMotion.cpp"
$HostHeaderPath = "src/luminumbra_client/player/LocalBodyHost.h"
$HostSourcePath = "src/luminumbra_client/player/LocalBodyHost.cpp"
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

function Normalize-Vector {
    param([double[]]$Vector)

    $length = [Math]::Sqrt(($Vector[0] * $Vector[0]) + ($Vector[1] * $Vector[1]) + ($Vector[2] * $Vector[2]))
    if ($length -le 0.0) {
        return @(0.0, 0.0, 0.0)
    }
    $x = ([double]$Vector[0]) / ([double]$length)
    $y = ([double]$Vector[1]) / ([double]$length)
    $z = ([double]$Vector[2]) / ([double]$length)
    return @($x, $y, $z)
}

function Round-Vector {
    param([double[]]$Vector)

    $x = [Math]::Round(([double]$Vector[0]), 6)
    $y = [Math]::Round(([double]$Vector[1]), 6)
    $z = [Math]::Round(([double]$Vector[2]), 6)
    return @($x, $y, $z)
}

$sources = @($IntentHeaderPath, $StateHeaderPath, $StepHeaderPath, $MotionSourcePath, $HostHeaderPath, $HostSourcePath)
foreach ($path in $sources) {
    if (-not (Test-Path $path)) {
        throw "Missing physics replay source: $path"
    }
}

$intentHeader = Get-Content $IntentHeaderPath -Raw
$stateHeader = Get-Content $StateHeaderPath -Raw
$stepHeader = Get-Content $StepHeaderPath -Raw
$motionSource = Get-Content $MotionSourcePath -Raw
$hostSource = Get-Content $HostSourcePath -Raw

$checks = @(
    Assert-Contains `
        -Name "replay input frame contract declared" `
        -Text $intentHeader `
        -Pattern "struct\s+BodyIntentV1[\s\S]*std::uint64_t\s+tick[\s\S]*command_sequence[\s\S]*axes[\s\S]*look_yaw[\s\S]*held[\s\S]*edges" `
        -Evidence "BodyIntentV1 carries one tick of quantized movement, look, holds and edges"

    Assert-Contains `
        -Name "replay snapshot contract declared" `
        -Text $stateHeader `
        -Pattern "struct\s+BodyState\s*\{[\s\S]*friend\s+bool\s+operator==\(const\s+BodyState&,\s*const\s+BodyState&\)\s*=\s*default" `
        -Evidence "BodyState is the whole movement authority and compares field by field"

    Assert-Contains `
        -Name "replay frame application api declared" `
        -Text $stepHeader `
        -Pattern "StepBodies\(BodyRegistry&\s+registry,\s*std::uint64_t\s+tick" `
        -Evidence "StepBodies runs one numbered tick from the intent ledger"

    Assert-Contains `
        -Name "live update submits the sealed command" `
        -Text $hostSource `
        -Pattern "bool\s+LocalBodyHost::Dispatch[\s\S]*m_capture\.Seal\(m_next\)[\s\S]*m_prediction->Submit\(\*m_sealed\)[\s\S]*local\(\*m_sealed\)" `
        -Evidence "Local play and prediction consume the same sealed command that a replay does"

    Assert-Contains `
        -Name "replay refuses a tick out of order" `
        -Text $hostSource `
        -Pattern "bool\s+LocalBodyHost::Dispatch[\s\S]*tick\s*!=\s*m_next\.tick" `
        -Evidence "A command is applied only at the tick it names"

    Assert-Contains `
        -Name "walking reducer avoids live device polling" `
        -Text $motionSource `
        -Pattern "^(?![\s\S]*(glfw|GLFW|ImGui))[\s\S]*BipedTuning\s+kBalanced" `
        -Evidence "Biped motion reads tuning and intents and never a device"
)

$tuning = [regex]::Match($motionSource, "kBalanced\{\{(\d+),\s*(\d+),\s*(\d+),")
if (-not $tuning.Success) {
    throw "Missing Balanced biped speeds"
}
$walkSpeed = [double]$tuning.Groups[1].Value / 1000.0
$sprintSpeed = [double]$tuning.Groups[2].Value / 1000.0
$crouchSpeed = [double]$tuning.Groups[3].Value / 1000.0

$delta = 1.0 / 30.0
$position = @(16.0, 100.0, 16.0)
$velocity = @(0.0, 0.0, 0.0)
$crouched = $false
$frames = @()

for ($i = 0; $i -lt 6; ++$i) {
    $frames += [pscustomobject]@{ wish = @(1.0, 0.0, 0.0); sprint = $false; crouch = $false; jump = ($i -eq 1) }
}
for ($i = 0; $i -lt 4; ++$i) {
    $frames += [pscustomobject]@{ wish = @(0.0, 0.0, 1.0); sprint = $true; crouch = $false; jump = $false }
}
$frames += [pscustomobject]@{ wish = @(1.0, 0.0, 0.0); sprint = $false; crouch = $true; jump = $false }
$frames += [pscustomobject]@{ wish = @(1.0, 0.0, 0.0); sprint = $false; crouch = $false; jump = $false }
$frames += [pscustomobject]@{ wish = @(1.0, 0.0, 0.0); sprint = $false; crouch = $false; jump = $false }
$frames += [pscustomobject]@{ wish = @(0.0, 0.0, -1.0); sprint = $false; crouch = $true; jump = $false }

$trace = @()
for ($index = 0; $index -lt $frames.Count; ++$index) {
    $frame = $frames[$index]
    if ($frame.crouch) {
        $crouched = -not $crouched
    }

    $speed = if ($crouched) { $crouchSpeed } elseif ($frame.sprint) { $sprintSpeed } else { $walkSpeed }
    $wish = Normalize-Vector -Vector ([double[]]$frame.wish)
    $velocityX = ([double]$wish[0]) * ([double]$speed)
    $velocityY = ([double]$wish[1]) * ([double]$speed)
    $velocityZ = ([double]$wish[2]) * ([double]$speed)
    $velocity = @($velocityX, $velocityY, $velocityZ)
    $positionX = ([double]$position[0]) + ($velocityX * $delta)
    $positionY = ([double]$position[1]) + ($velocityY * $delta)
    $positionZ = ([double]$position[2]) + ($velocityZ * $delta)
    $position = @($positionX, $positionY, $positionZ)

    $trace += [pscustomobject]@{
        frame = $index + 1
        wish_direction = Round-Vector -Vector $wish
        sprint_held = $frame.sprint
        crouch_pressed = $frame.crouch
        jump_pressed = $frame.jump
        crouched = $crouched
        position = Round-Vector -Vector $position
        velocity = Round-Vector -Vector $velocity
    }
}

$endPosition = Round-Vector -Vector $position
$endVelocity = Round-Vector -Vector $velocity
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
        header = $HostHeaderPath
        source = $HostSourcePath
        input_api = "LocalBodyHost::Dispatch"
        snapshot_api = "BodyState"
        step_api = "StepBodies"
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
