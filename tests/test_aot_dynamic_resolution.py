"""Synthetic checks of the runtime-data resolution layout and all-size package format."""
import hashlib
import json
import struct
import subprocess
import sys
import zipfile
from pathlib import Path

import pytest

SCRIPTS = Path(__file__).resolve().parents[1] / 'android/scripts/aot'
sys.path.insert(0, str(SCRIPTS))
from package_android_aot import verify_dynamic_resolution_input


def test_dynamic_resolution_input(tmp_path):
    image = bytearray(0x4000)
    fields = []
    for i in range(10):
        site, thunk, slot = 0x100 + i * 8, 0x2000 + i * 16, 0x3000 + i * 8
        fields.append({'address': hex(0x400000 + site + 3), 'length': 4,
                       'fields': [{'offset': 0, 'width': 4, 'value': 'W'}]})
        image[site:site + 7] = b'\xe9' + struct.pack('<i', thunk - site - 5) + b'\x90\x90'
        image[thunk:thunk + 16] = (b'\x52\x8b\x15' + struct.pack('<i', slot - thunk - 7) +
                                    b'\x89\x50\x08\x5a\xe9' + struct.pack('<i', site + 7 - thunk - 16))
    path = tmp_path / 'boot.bin'
    header = b'BBPROBE5' + struct.pack('<13Q', len(image), 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    header += b''.join(struct.pack('<3Q', addr, 0x1000, flags) for addr, flags in ((0, 5), (0x2000, 5), (0x3000, 4)))
    recipe = {'base': '0x400000', 'writes': fields}
    path.write_bytes(header + image)
    verify_dynamic_resolution_input(path, recipe)
    image[0x100] = 0xc7
    path.write_bytes(header + image)
    with pytest.raises(ValueError, match='lacks a resolution thunk'):
        verify_dynamic_resolution_input(path, recipe)
    image[0x100] = 0xe9
    struct.pack_into('<i', image, 0x2003, 0x100 - 0x2007)
    path.write_bytes(header + image)
    with pytest.raises(ValueError, match='read-only data segment'):
        verify_dynamic_resolution_input(path, recipe)


@pytest.mark.parametrize('matching', [True, False])
def test_all_resolution_bundle(tmp_path, matching):
    paths = []
    for native in (False, True):
        library = b'library' + bytes([native])
        manifest = {
            'format': 1 if native else 2, 'game': 'u1' if matching or not native else 'u2',
            'title_id': 'CUSA02320', 'version': '1.02', 'architecture': 'aarch64', 'cpu': 'oryon-1',
            'runtime_abi': 2, 'boot_sha256': 'boot', 'executable_sha256': 'elf', 'linked_modules': {},
            'resolution': '1920x1080' if native else '1280x720',
            'library_sha256': hashlib.sha256(library).hexdigest(), 'library_size': len(library),
        }
        if not native:
            manifest['resolution_patches'] = {size: 'patch' for size in ('640x360', '960x540', '1280x720')}
        path = tmp_path / f'{native}.zip'
        with zipfile.ZipFile(path, 'w') as archive:
            archive.writestr('manifest.json', json.dumps(manifest))
            archive.writestr('libbbaot.so', library)
        paths.append(path)
    output = tmp_path / 'all.zip'
    result = subprocess.run([sys.executable, str(SCRIPTS / 'bundle_android_aot.py'), *map(str, paths), str(output)],
                            capture_output=True, text=True)
    assert (result.returncode == 0) == matching
    assert output.exists() == matching
    if matching:
        with zipfile.ZipFile(output) as archive:
            assert archive.namelist() == ['manifest.json', 'libbbaot.so', 'libbbaot-1080.so']
            manifest = json.loads(archive.read('manifest.json'))
            assert manifest['format'] == 3
            for variant, entry in (('universal', 'libbbaot.so'), ('native', 'libbbaot-1080.so')):
                assert manifest['variants'][variant]['library_sha256'] == hashlib.sha256(archive.read(entry)).hexdigest()
