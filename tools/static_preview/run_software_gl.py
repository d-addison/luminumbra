#!/usr/bin/env python3
"""Run the real production-pass tests on an owned Xvfb + forced llvmpipe only."""
import argparse
import os
from pathlib import Path
import selectors
import signal
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET


# Exact registrations in test/rendering/static_preview_render_test.cpp. Keep the
# evidence inventory explicit so a removed obligation cannot be substituted.
EXPECTED_CASES = frozenset({
    ("RhiMigration", "StaticAlphaAndIsolation"),
    ("StaticPreviewRendererProfile", "NativeRequiresExactPinsAndRefusesSoftwareIdentities"),
} | {
    ("StaticPreviewRender", name) for name in (
        "AdapterRoundTrip",
        "ProductionBackgroundDepthCoverageAndShaderBindingsAgree",
        "OrthographicDepthKeepsApparentSizeAndNearestSurfaceWins",
        "OrthographicPanZoomAndResizeChangeActualCoverage",
        "GlossyDielectricSpecularLevelControlsHighlight",
        "ClearcoatAddsSeparateLobeOverRoughBase",
        "EyeKeepsDarkPupilOutsideCornealGlint",
        "PearlFilmChangesHighlightHue",
        "MetalFilmTintsWithoutAddingLight",
        "SheenTintsTheGrazingFibreLobe",
        "ThinSheetTransfersDiffuseEnergyToBacklight",
        "PolishedConductorRetainsSharpReflection",
        "BrushedConductorHighlightFollowsUvRotation",
        "FinishTagsPreserveModerateGlowAcrossTheBloomThreshold",
        "EmissionProfileDrivesHdrInDarknessWithoutStackingSourceStrength",
        "LivingTipsBloomAtNightAndGoDarkByDay",
        "MaskedHdrTileBloomsAcrossTheUnlitEdge",
        "SubsurfaceSphereWrapsTheTerminatorAndTransmitsTintedBacklight",
        "OrthographicSpecularUsesParallelRaysAndPerspectiveRestoresPointEye",
        "DistantAuthoredPositionsRemainFiniteBeyondBinary16Range",
        "TransformUpdatesReuseImmutableMeshAndChangeActualPixels",
        "TrueSamplerWrapChangesSamplingWithoutChangingRawGeometry",
        "KitGlassTintsVisibleBackgroundWithoutWritingDepth",
        "KitGlassStripeOffsetGrowsWithIndexAndThickness",
        "KitGlassAbsorbsPerChannelWithThicknessAndLinearMasks",
        "KitGlassFrostReducesStripeContrast",
        "MaskUsesNumericCutoffAndOpaqueIgnoresTextureAlpha",
        "NormalBasisUsesRawUvAndNormalScaleChangesActualLighting",
        "FullAffineMirrorPreservesWindingAndShearRemainsVisible",
        "AuthoredRgbEmissionAndMaterialOcclusionReachProductionLighting",
        "UnsupportedMaterialRefusesAndDoesNotConsumeFrameSequence",
        "RepeatedFailedUploadsReleaseResourcesAndPreserveSuccessfulCache",
        "TerrainSnowPreservesAuthoredMaterialButStillAffectsLegacySurface",
        "WearOffRendersByteIdenticalToTheUnwornMaterial",
        "ConvexEdgesExposeTheWearLayerWithinMeasuredLimits",
        "CrevicesDarkenWithGrimeWithinMeasuredLimits",
        "ReliefHeightBlendWearsRaisedAreasFirst",
        "MacroTintVariesAcrossTheSurfaceAndStaysBounded",
    )
})


SHADER_CASES = frozenset({("ShaderScene", name) for name in (
    "MaterialLinearReferenceAndOcclusionBlend", "TreeImpostorAtlasCutout",
    "NightSkyHorizonAndRadialStars", "DuskSkyAzimuthContinuity", "TerrainMaterialTransition",
    "BirchAndPineTurnByStandAndKeepUnrampedCardsUnchanged",
    "CanopyReducesCoveredSnowTexelsAndHollowsCollectWater",
    "GrassHasSeparatedBladesAndClutterHasCutoutCorners")} | {
        ("CoverScene", name) for name in ("ALeafIsLitFromBehindAndAPageNeverBoundKeepsTheBlade",
                                          "TheCostOfADensePatch")} | {
        ("HdrScene", name) for name in ("GlossyMetalVarianceAgainstSixteenSamples",
                                        "IndirectSpecularUsesViewDependentOcclusion",
                                        "EmissionBloomThresholdAndTonemapOnly",
                                        "AuthoredLookShapesThePresentedPicture")})

PARTICLE_CASES = frozenset({("ParticleMotionGl", name) for name in (
    "FullCatalogueRepeatsPixelForPixel", "DryCatalogueKeepsTheViewClearByDayAndNight",
    "PassingTheDustAndSprayKeepsTheRouteVisible",
    "FixedStepFramesRepeatPixelForPixelForAWorldSeed")})

SHADERBALL_CASES = frozenset({("ShaderBallCapture", "EveryFinishClassUnderEveryPinnedRig")})
SHADERBALL_CHECK = Path(__file__).resolve().parents[1] / 'shaderball' / 'band_check.py'

# Every wait is bounded so display startup, the test child and server cleanup
# finish inside the smallest CTest TIMEOUT that registers this runner. A CTest
# kill would skip the finally block and leave the detached Xvfb running.
DISPLAY_READY_SECONDS = 10
CHILD_TIMEOUT_SECONDS = 150
SERVER_STOP_SECONDS = 5


def validate_report(root, expected=EXPECTED_CASES):
    """Require the exact successful GoogleTest inventory before claiming a render pass."""
    cases = root.findall('.//testcase')
    if (len(cases) != len(expected)
            or {(x.get('classname'), x.get('name')) for x in cases} != expected):
        raise RuntimeError(f'Expected exact rendering inventory: {sorted(expected)}')
    if any(x.find('skipped') is not None or x.find('failure') is not None or x.find('error') is not None or
           x.get('status') != 'run' or x.get('result') not in (None, 'completed') for x in cases):
        raise RuntimeError('Rendering tests contain a skipped, failed or unexecuted case')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--binary', required=True)
    parser.add_argument('--xvfb', default='/usr/bin/Xvfb')
    destination = parser.add_mutually_exclusive_group()
    destination.add_argument('--output')
    # Repeatable registrations get a fresh child directory per invocation.
    destination.add_argument('--output-parent')
    parser.add_argument('--profile',
                        choices=('static-preview', 'shader-scenes', 'shaderball', 'matlib',
                                 'particles'),
                        default='static-preview')
    args = parser.parse_args()
    if args.output:
        output = Path(args.output)
        output.mkdir(parents=False, exist_ok=False)
    elif args.output_parent:
        parent = Path(args.output_parent)
        parent.mkdir(parents=False, exist_ok=True)
        output = Path(tempfile.mkdtemp(prefix='capture-', dir=parent))
    else:
        output = Path(tempfile.mkdtemp(prefix='luminumbra-static-software-'))
    env = dict(os.environ)
    for pin in ('LUMINUMBRA_PREVIEW_EXPECT_NATIVE_VENDOR', 'LUMINUMBRA_PREVIEW_EXPECT_NATIVE_RENDERER'):
        env.pop(pin, None)
    env.update(LIBGL_ALWAYS_SOFTWARE='1', GALLIUM_DRIVER='llvmpipe', LUMINUMBRA_SHADER_CACHE='0',
               MESA_LOADER_DRIVER_OVERRIDE='swrast', __GLX_VENDOR_LIBRARY_NAME='mesa',
               LP_NUM_THREADS='2', MESA_GLTHREAD='false')
    read_fd, write_fd = os.pipe()
    server = None
    try:
        with (output / 'xvfb.log').open('wb') as log:
            # Linux's abstract local socket needs no write to /tmp/.X11-unix
            # (a read-only WSLg mount on WSL). TCP remains disabled.
            transport = ['-nolisten', 'unix', '-listen', 'local'] if sys.platform == 'linux' else []
            server = subprocess.Popen([args.xvfb, '-displayfd', str(write_fd), '-screen', '0',
                                       '1280x720x24', '-noreset', '-nolisten', 'tcp', *transport],
                                      pass_fds=(write_fd,), stdout=log, stderr=log,
                                      start_new_session=True, env=env)
            os.close(write_fd)
            write_fd = -1
            selector = selectors.DefaultSelector()
            selector.register(read_fd, selectors.EVENT_READ)
            if not selector.select(DISPLAY_READY_SECONDS):
                raise RuntimeError('Owned software display did not become ready')
            display = os.read(read_fd, 32).decode('ascii').strip()
            selector.close()
            if not display.isdigit():
                raise RuntimeError('Invalid owned software display identity')
            env['DISPLAY'] = ':' + display
            if args.profile == 'shader-scenes':
                env['LUMINUMBRA_SHADER_SCENE_OUTPUT'] = str(output.resolve())
            if args.profile == 'shaderball':
                env['LUMINUMBRA_SHADERBALL_OUTPUT'] = str(output.resolve())
            command = [args.binary, '--gtest_output=xml:' + str(output / 'tests.xml')]
            if args.profile == 'particles':
                env['LUM_REQUIRE_LLVMPIPE'] = '1'
                command.append('--gtest_filter=' + ':'.join(
                    '.'.join(case) for case in sorted(PARTICLE_CASES)))
            result = subprocess.run(command,
                                    env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    timeout=CHILD_TIMEOUT_SECONDS, check=False)
            (output / 'tests.log').write_bytes(result.stdout)
            print(result.stdout.decode('utf-8', errors='replace'), end='')
            if result.returncode:
                raise RuntimeError(f'Production software rendering tests exited {result.returncode}')
            root = ET.parse(output / 'tests.xml').getroot()
            expected = {'shader-scenes': SHADER_CASES, 'shaderball': SHADERBALL_CASES}.get(
                args.profile, EXPECTED_CASES)
            if args.profile == 'particles':
                expected = PARTICLE_CASES
                lines = result.stdout.decode('utf-8', errors='replace').splitlines()
                frames = [line.split()[2:] for line in lines if line.startswith("Particle frame ")]
                if (len(frames) != 120 or any(
                        len(row) != 4 or row[0] != str(i) or
                        any(len(value) != 16 or any(c not in "0123456789abcdef" for c in value)
                            for value in row[1:])
                        for i, row in enumerate(frames))):
                    raise RuntimeError('Expected 120 consecutive particle frame hash triples')
                with (output / 'frames.tsv').open('w', encoding='ascii') as table:
                    table.write('frame\tdescriptors\tinstances\tpixels\n')
                    for row in frames:
                        table.write('\t'.join(row) + '\n')
            if args.profile == 'matlib':
                expected = {('MaterialLibrary', 'CompiledBaseColorSpace'),
                            ('MaterialLibraryGL', 'SharedPartsAndLinearTile'),
                            ('MaterialLibraryGL', 'DarkGradientRoundTrip')}
            validate_report(root, expected)
            if args.profile == 'shaderball':
                # The capture only writes planes; the band check is the pass/fail detector.
                band = subprocess.run([sys.executable, '-B', str(SHADERBALL_CHECK), str(output),
                                       '--overlays', str(output / 'overlays')],
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      timeout=CHILD_TIMEOUT_SECONDS, check=False)
                (output / 'band_check.log').write_bytes(band.stdout)
                print(band.stdout.decode('utf-8', errors='replace'), end='')
                if band.returncode:
                    raise RuntimeError(f'Shader-ball band check exited {band.returncode}')
            print(f'Software GL: {len(expected)} exact {args.profile} cases passed; artifacts: {output}')
    finally:
        if write_fd >= 0:
            os.close(write_fd)
        os.close(read_fd)
        if server is not None and server.poll() is None:
            os.killpg(server.pid, signal.SIGTERM)
            try:
                server.wait(timeout=SERVER_STOP_SECONDS)
            except subprocess.TimeoutExpired:
                os.killpg(server.pid, signal.SIGKILL)
                server.wait(timeout=SERVER_STOP_SECONDS)


if __name__ == '__main__':
    main()
