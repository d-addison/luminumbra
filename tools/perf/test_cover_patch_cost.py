#!/usr/bin/env python3
"""Tests for the dense-patch cost script: what it accepts as a figure and what it refuses."""

import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE))

import cover_patch_cost as cost  # noqa: E402

CARD = 'COVER_PATCH_COST cards={cards} blade_ms=1.0000 page_ms=2.5000 backlit_ms=3.0000 ' \
       'page_over_blade=2.500 backlit_over_blade=3.000\n'
GPU = 'COVER_PATCH_DEVICE vendor=NVIDIA Corporation|renderer=NVIDIA GeForce RTX 4090/PCIe/SSE2|' \
      'version=4.6.0 NVIDIA 550.54\n'
SOFT = 'COVER_PATCH_DEVICE vendor=Mesa|renderer=llvmpipe (LLVM 15.0.7, 256 bits)|version=4.5 (Core)\n'


def fake_runner(device, code=0, seen=None, lines=None):
    def run(command, env, **keywords):
        cards = int(env['LUMINUMBRA_COVER_PATCH_CARDS'])
        if seen is not None:
            seen.append((command, dict(env), keywords))
        out = device + (CARD.format(cards=cards) if lines is None else lines)
        return subprocess.CompletedProcess(command, code, out, 'stderr text')
    return run


class CoverPatchCost(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        self.binary = Path(self.folder.name) / 'shader_scene_render_test'
        self.binary.write_text('#!/bin/sh\n', encoding='utf-8')
        self.binary.chmod(self.binary.stat().st_mode | stat.S_IXUSR)

    def test_a_hardware_run_gives_one_row_per_count_and_the_test_gets_its_variables(self):
        seen = []
        result = cost.measure(self.binary, [64, 4096], runner=fake_runner(GPU, seen=seen))
        self.assertEqual([run['cards'] for run in result['runs']], [64, 4096])
        self.assertEqual(result['runs'][0]['page_over_blade'], 2.5)
        self.assertTrue(result['timing_evidence'])
        self.assertFalse(result['gl_renderer']['software'])
        for (command, env, keywords), cards in zip(seen, (64, 4096)):
            self.assertEqual(command[1], '--gtest_filter=CoverScene.TheCostOfADensePatch')
            self.assertEqual(env['LUMINUMBRA_MEASURE_COVER_PATCH'], '1')
            self.assertEqual(env['LUMINUMBRA_COVER_PATCH_CARDS'], str(cards))
            self.assertIn('timeout', keywords)

    def test_software_gl_is_refused_unless_asked_for_and_is_then_not_evidence(self):
        with self.assertRaisesRegex(ValueError, 'software GL renderer'):
            cost.measure(self.binary, [64], runner=fake_runner(SOFT))
        result = cost.measure(self.binary, [64], allow_software=True, runner=fake_runner(SOFT))
        self.assertTrue(result['gl_renderer']['software'])
        self.assertFalse(result['timing_evidence'])

    def test_a_translation_layer_that_names_its_own_card_is_refused(self):
        translated = 'COVER_PATCH_DEVICE vendor=Microsoft Corporation|renderer=D3D12 (NVIDIA GeForce)' \
                     '|version=4.1 Mesa 23.2\n'
        with self.assertRaisesRegex(ValueError, 'Mesa D3D12'):
            cost.measure(self.binary, [64], runner=fake_runner(translated))

    def test_missing_wrong_or_repeated_lines_and_failed_runs_are_errors(self):
        for lines, text in (('', 'COVER_PATCH_COST line, found 0'),
                            (CARD.format(cards=65) , 'drew 65 cards'),
                            (CARD.format(cards=64) * 2, 'COVER_PATCH_COST line, found 2')):
            with self.subTest(lines=lines):
                with self.assertRaisesRegex(ValueError, text):
                    cost.measure(self.binary, [64], runner=fake_runner(GPU, lines=lines))
        with self.assertRaisesRegex(ValueError, 'COVER_PATCH_DEVICE line, found 0'):
            cost.parse_run(CARD.format(cards=64), 64)
        with self.assertRaisesRegex(RuntimeError, 'exit code 1'):
            cost.measure(self.binary, [64], runner=fake_runner(GPU, code=1))
        zero = CARD.format(cards=64).replace('blade_ms=1.0000', 'blade_ms=0.0000')
        with self.assertRaisesRegex(ValueError, 'blade_ms is not a positive time'):
            cost.measure(self.binary, [64], runner=fake_runner(GPU, lines=zero))

    def test_counts_binary_and_a_changing_card_are_checked_before_any_figure_is_kept(self):
        for counts in ([], [0], [(1 << 20) + 1], [64, 64]):
            with self.subTest(counts=counts):
                with self.assertRaisesRegex(ValueError, 'card counts'):
                    cost.measure(self.binary, counts, runner=fake_runner(GPU))
        with self.assertRaisesRegex(ValueError, 'not an executable file'):
            cost.measure(Path(self.folder.name) / 'missing', [64], runner=fake_runner(GPU))
        devices = iter([GPU, GPU.replace('4090', '3080')])

        def runner(command, env, **keywords):
            return fake_runner(next(devices))(command, env, **keywords)
        with self.assertRaisesRegex(ValueError, 'graphics card changed'):
            cost.measure(self.binary, [64, 128], runner=runner)

    def test_the_command_line_writes_the_document_and_reports_a_refusal_with_status_one(self):
        script = Path(self.folder.name) / 'run.sh'
        script.write_text('#!/bin/sh\ncat <<EOF\n' + SOFT
                          + CARD.format(cards=16) + 'EOF\n', encoding='utf-8')
        script.chmod(script.stat().st_mode | stat.S_IXUSR)
        output = Path(self.folder.name) / 'out.json'
        arguments = ['--binary', str(script), '--output', str(output), '--cards', '16']
        self.assertEqual(cost.main(arguments), 1)
        self.assertFalse(output.exists())
        self.assertEqual(cost.main(arguments + ['--allow-software']), 0)
        document = json.loads(output.read_text(encoding='utf-8'))
        self.assertEqual(document['schema'], cost.SCHEMA)
        self.assertEqual(document['runs'][0]['cards'], 16)
        self.assertFalse(document['timing_evidence'])

    def test_the_test_source_prints_the_two_lines_this_script_reads(self):
        source = (HERE.parents[1] / 'test/rendering/shader_scene_render_test.cpp').read_text(encoding='utf-8')
        self.assertIn('COVER_PATCH_DEVICE vendor=%s|renderer=%s|version=%s', source)
        self.assertIn('COVER_PATCH_COST cards=%d blade_ms=%.4f page_ms=%.4f backlit_ms=%.4f', source)
        self.assertIn('page_over_blade=%.3f backlit_over_blade=%.3f', source)
        self.assertIn('TEST_F(CoverScene, TheCostOfADensePatch)', source)


if __name__ == '__main__':
    unittest.main()
