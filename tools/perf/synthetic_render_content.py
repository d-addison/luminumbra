#!/usr/bin/env python3
"""Install the bundled plant profiles as a pinned pack for client-process renderer tests.

Only the isolated test root receives this manifest and copy. It exercises the client's
real pack verification without acquisition; it is not the game's plant palette and not
a performance qualification input. Forest trees need no pack: the client generates them.
"""
import argparse
import hashlib
import json
from pathlib import Path


BUNDLED = Path(__file__).resolve().parents[2]
PALETTE = 'data/common/foliage'
PACK_DIRECTORY = 'game-assets/foliage/1.0.0'


def generate(root):
    files = []
    for source in sorted((BUNDLED / PALETTE).rglob('*.json')):
        relative = source.relative_to(BUNDLED).as_posix()
        data = source.read_bytes()
        path = root / PACK_DIRECTORY / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        files.append({'path': relative, 'size': len(data),
                      'sha256': hashlib.sha256(data).hexdigest()})

    manifest = {'schema': 'luminumbra.game.asset-packs.v1',
                '_comment': 'Synthetic renderer test inputs; not the game palette.',
                'packs': {'foliage-profiles': {
                    'version': '1.0.0', 'install_dir': PACK_DIRECTORY, 'files': files}}}
    config = root / 'config'
    config.mkdir(parents=True, exist_ok=True)
    (config / 'game-asset-packs.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    print(f'Synthetic render content: {len(files)} files, {sum(item["size"] for item in files)} bytes; no download')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True)
    generate(parser.parse_args().root)
