#!/usr/bin/env python3
"""Measure what a dense patch of ground-cover cards costs on this machine's graphics card.

It runs the opt-in test CoverScene.TheCostOfADensePatch of shader_scene_render_test once for each
card count and writes one JSON document: for every count the mean milliseconds of a frame of
drawn blades, of cards that bind a kit surface page, and of the same cards lit from behind, with
the two ratios to the blade.

The cards are stacked on one spot, which is the worst case for overdraw. The figure is the draw
alone (foliage vertex and fragment stage), not a frame of the game.

Software GL cannot provide a timing: a result from llvmpipe or another software renderer is
refused unless --allow-software is given, and then it is marked as such and is not evidence.
There is no limit in this script. The numbers are recorded for the owner to judge.

    python3 tools/perf/cover_patch_cost.py --binary BUILD/test/shader_scene_render_test \
        --output cover_patch_cost.json [--cards 4096 16384 65536]
"""

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gl_renderer  # noqa: E402

SCHEMA = 'luminumbra.cover_patch_cost.v1'
FILTER = 'CoverScene.TheCostOfADensePatch'
# The test clamps to this range itself; refusing outside it keeps a typo from being quietly clamped.
MIN_CARDS, MAX_CARDS = 1, 1 << 20
DEFAULT_CARDS = (4096, 16384, 65536)
# One run is 3 kinds of card, 5 warm-up and 30 measured frames. A hang is a failure, not a figure.
RUN_SECONDS = 300
MAX_OUTPUT_BYTES = 1 << 20

DEVICE = re.compile(r'^COVER_PATCH_DEVICE vendor=(?P<vendor>[^|\n]*)\|renderer=(?P<renderer>[^|\n]*)'
                    r'\|version=(?P<version>[^\n]*)$', re.MULTILINE)
COST = re.compile(r'^COVER_PATCH_COST cards=(?P<cards>\d+) blade_ms=(?P<blade>[0-9.]+) '
                  r'page_ms=(?P<page>[0-9.]+) backlit_ms=(?P<backlit>[0-9.]+) '
                  r'page_over_blade=(?P<page_ratio>[0-9.]+) '
                  r'backlit_over_blade=(?P<backlit_ratio>[0-9.]+)$', re.MULTILINE)


def parse_run(output, cards):
    """The device and the figures of one run, or ValueError naming what is missing or wrong."""
    device = DEVICE.findall(output)
    costs = [m for m in COST.finditer(output)]
    if len(device) != 1:
        raise ValueError(f'expected one COVER_PATCH_DEVICE line, found {len(device)}')
    if len(costs) != 1:
        raise ValueError(f'expected one COVER_PATCH_COST line, found {len(costs)}')
    vendor, renderer, version = (text.strip() for text in device[0])
    cost = costs[0]
    if int(cost['cards']) != cards:
        raise ValueError(f'the test drew {cost["cards"]} cards, {cards} were asked for')
    figures = {
        'cards': cards,
        'blade_ms': float(cost['blade']),
        'page_ms': float(cost['page']),
        'backlit_ms': float(cost['backlit']),
        'page_over_blade': float(cost['page_ratio']),
        'backlit_over_blade': float(cost['backlit_ratio']),
    }
    for key in ('blade_ms', 'page_ms', 'backlit_ms'):
        if not figures[key] > 0:
            raise ValueError(f'{key} is not a positive time')
    return {'vendor': vendor, 'renderer': renderer, 'version': version}, figures


def device_document(device):
    """The identity in the form the other timing tools admit, software marked from its name."""
    software = (gl_renderer._software_identity(device['vendor'])
                or gl_renderer._software_identity(device['renderer']))
    return {**device, 'software': software}


def run_once(binary, cards, runner=subprocess.run):
    environment = dict(os.environ)
    environment['LUMINUMBRA_MEASURE_COVER_PATCH'] = '1'
    environment['LUMINUMBRA_COVER_PATCH_CARDS'] = str(cards)
    done = runner([str(binary), f'--gtest_filter={FILTER}'], env=environment, capture_output=True,
                  text=True, timeout=RUN_SECONDS, check=False)
    output = (done.stdout or '')[:MAX_OUTPUT_BYTES]
    if done.returncode != 0:
        tail = '\n'.join(((done.stdout or '') + (done.stderr or '')).splitlines()[-20:])
        raise RuntimeError(f'the test failed with exit code {done.returncode}:\n{tail}')
    return parse_run(output, cards)


def measure(binary, counts, allow_software=False, runner=subprocess.run):
    if not counts or any(not MIN_CARDS <= count <= MAX_CARDS for count in counts):
        raise ValueError(f'card counts must lie between {MIN_CARDS} and {MAX_CARDS}')
    if len(set(counts)) != len(counts):
        raise ValueError('card counts repeat')
    binary = Path(binary)
    if not binary.is_file() or not os.access(binary, os.X_OK):
        raise ValueError(f'{binary} is not an executable file')
    identity, runs = None, []
    for cards in counts:
        device, figures = run_once(binary, cards, runner)
        if identity is not None and device != identity:
            raise ValueError('the graphics card changed between runs')
        identity = device
        runs.append(figures)
    document = device_document(identity)
    if not allow_software:
        gl_renderer.require_hardware_gl_renderer({'gl_renderer': document})
    return {'schema': SCHEMA, 'test': FILTER, 'gl_renderer': document,
            'timing_evidence': not document['software'], 'runs': runs}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--binary', required=True, help='the built shader_scene_render_test')
    parser.add_argument('--output', required=True, help='the JSON file to write')
    parser.add_argument('--cards', type=int, nargs='+', default=list(DEFAULT_CARDS),
                        help='card counts, each drawn stacked on one spot')
    parser.add_argument('--allow-software', action='store_true',
                        help='accept software GL; the result is then not timing evidence')
    args = parser.parse_args(argv)
    try:
        document = measure(args.binary, args.cards, args.allow_software)
    except (ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(f'cover_patch_cost: {error}', file=sys.stderr)
        return 1
    Path(args.output).write_text(json.dumps(document, indent=2) + '\n', encoding='utf-8')
    for run in document['runs']:
        print(f'{run["cards"]:>8} cards  blade {run["blade_ms"]:.4f} ms  page {run["page_ms"]:.4f} ms'
              f'  backlit {run["backlit_ms"]:.4f} ms  (x{run["page_over_blade"]:.2f}, '
              f'x{run["backlit_over_blade"]:.2f})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
