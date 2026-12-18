import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess

import pytest


spec = importlib.util.spec_from_file_location(
    'build_reference', Path(__file__).resolve().parents[1] / 'android/scripts/lift/build_reference.py')
reference = importlib.util.module_from_spec(spec)
spec.loader.exec_module(reference)


def test_reference_report_rejects_traps():
    report = ('functions 7 (0.0 MB), units 7 (lift failures 0), IR ops lowered 233\n'
              'units with bbr_trap (unsupported ops): 0 (0.00%), trap sites 0\n')
    assert reference.validate_report(report)['units'] == 7
    with pytest.raises(ValueError, match='trapped units'):
        reference.validate_report(report.replace('): 0 (0.00%), trap sites 0', '): 2 (28.57%), trap sites 6'))
    with pytest.raises(ValueError, match='missing unique'):
        reference.validate_report('compilation completed')


def test_reference_input_digest(tmp_path):
    (tmp_path / 'sce_module').mkdir()
    files = ['boot-linked.bin', 'eboot.elf', 'sce_module/libc.prx', 'sce_module/libSceFios2.prx']
    hashes = {}
    for name in files:
        (tmp_path / name).write_text(name)
        hashes[name] = hashlib.sha256(name.encode()).hexdigest()
    (tmp_path / 'compiler-inputs.json').write_text(json.dumps({
        'title_id': 'CUSA02320', 'version': '01.02',
        'boot_sha256': hashes[files[0]], 'elf_sha256': hashes[files[1]],
        'source_sha256': {name: hashes[name] for name in files[2:]},
    }))
    assert reference.check_inputs(tmp_path)['version'] == '01.02'
    (tmp_path / 'sce_module/libc.prx').write_text('changed')
    with pytest.raises(ValueError, match='digest mismatch'):
        reference.check_inputs(tmp_path)


def test_reference_abi_is_read_without_loading_code(tmp_path):
    clang = shutil.which('clang')
    if not clang or not shutil.which('ld.lld') or not shutil.which('readelf'):
        pytest.skip('Clang, LLD and readelf are required')
    source = tmp_path / 'abi.c'
    source.write_text('const unsigned int bbr_abi_version = 2;\n')
    so = tmp_path / 'libabi.so'
    subprocess.run([clang, '--target=aarch64-linux-gnu', '-nostdlib', '-fuse-ld=lld',
                    '-shared', '-fPIC', str(source), '-o', str(so)], check=True)
    assert reference.read_abi(so) == reference.ABI_VERSION
    reference.validate_runtime_contract(so)
    with pytest.raises(ValueError, match='not an AArch64'):
        reference.read_abi(source)
    source.write_text('const unsigned int bbr_abi_version = 2;\n'
                      'extern void bbr_tso_unaligned_store(void);\n'
                      'void test(void) { bbr_tso_unaligned_store(); }\n')
    subprocess.run([clang, '--target=aarch64-linux-gnu', '-nostdlib', '-fuse-ld=lld',
                    '-shared', '-fPIC', str(source), '-o', str(so)], check=True)
    with pytest.raises(ValueError, match='unvalidated runtime memory handlers'):
        reference.validate_runtime_contract(so)
