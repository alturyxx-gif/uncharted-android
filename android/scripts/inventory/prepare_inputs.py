#!/usr/bin/env python3
"""Prepare compiler inputs using the port's existing module linker and update overlay."""
import argparse
import hashlib
import json
from pathlib import Path
import sys
import tempfile

PORT_SCRIPTS = Path(__file__).resolve().parents[3] / 'scripts'
sys.path.insert(0, str(PORT_SCRIPTS))
from prepare import prepare, sfo
from link_modules import DEFAULT_MODULES, link
from linked_image import inspect_boot

GAMES = {'u1': 'eboot.bin', 'u2': 'big2-ps4_Shipping.elf', 'u3': 'big3-ps4_Shipping.elf'}


def sha256(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def prepare_inputs(base, update, game, output):
    executable = GAMES[game]
    required = [executable, 'sce_sys/param.sfo', *[f'sce_module/{m}' for m in DEFAULT_MODULES]]
    sources = {}
    for relative in required:
        path = update / relative if (update / relative).is_file() else base / relative
        if not path.is_file():
            raise ValueError(f'missing {relative} in base and update')
        sources[relative] = path.resolve()
    version = sfo(sources['sce_sys/param.sfo'].read_bytes())
    if version.get('TITLE_ID') != 'CUSA02320' or version.get('APP_VER') != '01.02':
        raise ValueError('AOT preparation currently targets CUSA02320 version 01.02')
    hashes = {name: sha256(path) for name, path in sources.items()}

    output = output.resolve()
    if output.exists():
        raise FileExistsError(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.compiler-inputs-', dir=output.parent) as temporary:
        workspace = Path(temporary)
        overlay, package = workspace / 'overlay', workspace / 'package'
        for relative, source in sources.items():
            destination = overlay / relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.symlink_to(source)
        # Reuse the same preparation and linked-image format as probe.c.
        prepare(overlay, package, executable)
        link(overlay, package, DEFAULT_MODULES, executable)
        manifest = inspect_boot(package / 'boot-linked.bin')
        (package / 'sce_module').mkdir()
        for module in DEFAULT_MODULES:
            relative = f'sce_module/{module}'
            # Include only the modules' local program files for the compiler's ELF metadata.
            (package / relative).write_bytes(sources[relative].read_bytes())
            if sha256(package / relative) != hashes[relative]:
                raise ValueError(f'{relative} changed during preparation')
        if any(sha256(path) != hashes[name] for name, path in sources.items()):
            raise ValueError('game files changed during preparation')
        manifest.update(title_id=version['TITLE_ID'], version=version['APP_VER'],
                        game=game, source_sha256=hashes,
                        elf_sha256=sha256(package / 'eboot.elf'))
        (package / 'compiler-inputs.json').write_text(json.dumps(manifest, indent=2) + '\n')
        package.rename(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('base', type=Path)
    parser.add_argument('update', type=Path)
    parser.add_argument('game', choices=GAMES)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    try:
        prepare_inputs(args.base, args.update, args.game, args.output)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f'compiler preparation failed: {error}\n')


if __name__ == '__main__':
    main()
