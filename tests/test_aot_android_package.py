"""Validate publication of local game-independent Android AOT package fixtures."""
import hashlib
import json
import struct
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[1] / 'android/scripts/aot/package_android_aot.py'


@pytest.mark.parametrize('resolution', ['960x540', '1280x720'])
@pytest.mark.parametrize('valid', [True, False])
def test_android_aot_package(tmp_path, valid, resolution):
    files = {}
    for name in ('boot', 'patch', 'compiler-input', 'elf', 'compiler'):
        files[name] = tmp_path / name
        files[name].write_bytes(name.encode())
    modules = tmp_path / 'sce_module'
    modules.mkdir()
    (modules / 'libc.prx').write_bytes(b'synthetic module')
    library = tmp_path / 'libbbaot.so'
    header = bytearray(64)
    header[:6] = b'\x7fELF\x02\x01'
    struct.pack_into('<HH', header, 16, 3, 183 if valid else 62)
    if valid:
        clang = shutil.which('clang')
        if not clang:
            pytest.skip('Clang needed to generate a real synthetic AArch64 library')
        source = tmp_path / 'unit.c'
        source.write_text('int bbr_abi_version = 2;')
        stub = tmp_path / 'libmain.so'
        cc = [clang, '--target=aarch64-linux-gnu', '-fuse-ld=lld', '-shared', '-nostdlib']
        subprocess.run(cc + ['-Wl,-soname,libmain.so', str(source), '-o', str(stub)], check=True)
        subprocess.run(cc + ['-Wl,--no-as-needed', str(stub), str(source), '-o', str(library)], check=True)
    else:
        library.write_bytes(header + b'synthetic library')
    log = tmp_path / 'compile.log'
    log.write_text('units 1 (lift failures 0)\nunits with bbr_trap (unsupported ops): 0 (0.00%)\nBBR-DONE 0\n')
    out = tmp_path / 'package.zip'
    verification = tmp_path / 'verification.json'
    verification.write_text(json.dumps({'passed': True, 'abi': 2, 'flags': '0x73', 'units': 1, 'function_errors': [],
        'library_sha256': hashlib.sha256(library.read_bytes()).hexdigest(),
        'compiler_input_sha256': hashlib.sha256(files['compiler-input'].read_bytes()).hexdigest()}))
    args = [sys.executable, str(SCRIPT), '--game', 'u2', '--resolution', resolution]
    for name, path in files.items():
        args.extend(['--' + name, str(path)])
    args += ['--prx-dir', str(modules), '--library', str(library), '--compile-log', str(log), '--verification', str(verification), str(out)]
    result = subprocess.run(args, capture_output=True, text=True)
    assert (result.returncode == 0) == valid, result.stderr
    assert out.exists() == valid
    assert not list(tmp_path.glob('*.partial'))
    if valid:
        with zipfile.ZipFile(out) as archive:
            assert archive.namelist() == ['manifest.json', 'libbbaot.so']
            manifest = json.loads(archive.read('manifest.json'))
            assert manifest['game'] == 'u2'
            assert manifest['resolution'] == resolution
            assert manifest['library_sha256'] == hashlib.sha256(archive.read('libbbaot.so')).hexdigest()
            assert manifest['boot_sha256'] == hashlib.sha256(files['boot'].read_bytes()).hexdigest()
