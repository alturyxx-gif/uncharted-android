#!/usr/bin/env python3
"""Combine a game's universal below-1080p and native-1080p AOT packages."""
import argparse
import hashlib
import json
import os
import shutil
import tempfile
import zipfile
from pathlib import Path


def manifest(archive):
    if archive.namelist() != ['manifest.json', 'libbbaot.so']:
        raise ValueError('expected a single-variant AOT package')
    m = json.loads(archive.read('manifest.json'))
    with archive.open('libbbaot.so') as library:
        if hashlib.file_digest(library, 'sha256').hexdigest() != m['library_sha256']:
            raise ValueError('library checksum mismatch')
    if archive.getinfo('libbbaot.so').file_size != m['library_size']:
        raise ValueError('library size mismatch')
    return m


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('universal', type=Path)
    p.add_argument('native', type=Path)
    p.add_argument('output', type=Path)
    a = p.parse_args()
    with zipfile.ZipFile(a.universal) as universal, zipfile.ZipFile(a.native) as native:
        low, high = manifest(universal), manifest(native)
        if (low['format'] != 2 or set(low['resolution_patches']) != {'640x360', '960x540', '1280x720'} or
                high['format'] != 1 or high['resolution'] != '1920x1080'):
            p.error('expected the universal and native-1080p package respectively')
        for key in ('game', 'title_id', 'version', 'architecture', 'cpu', 'runtime_abi', 'boot_sha256',
                    'executable_sha256', 'linked_modules'):
            if low[key] != high[key]:
                p.error(f'variants disagree on {key}')
        bundle = {'format': 3, 'game': low['game'], 'variants': {'universal': low, 'native': high}}
        a.output.parent.mkdir(parents=True, exist_ok=True)
        fd, name = tempfile.mkstemp(prefix=a.output.name + '.', suffix='.partial', dir=a.output.parent)
        os.close(fd)
        try:
            with zipfile.ZipFile(name, 'w', compression=zipfile.ZIP_STORED) as out:
                out.writestr('manifest.json', json.dumps(bundle, indent=2) + '\n')
                for archive, entry in ((universal, 'libbbaot.so'), (native, 'libbbaot-1080.so')):
                    with archive.open('libbbaot.so') as src, out.open(entry, 'w', force_zip64=True) as dst:
                        shutil.copyfileobj(src, dst, length=1024 * 1024)
            os.replace(name, a.output)
        finally:
            Path(name).unlink(missing_ok=True)
    print(f'{a.output}: {low["game"]}, 360p/540p/720p/1080p')


if __name__ == '__main__':
    main()
