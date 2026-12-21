#!/usr/bin/env python3
"""Package a locally compiled game library for import into the Android development launcher."""
import argparse
import hashlib
import json
import os
import struct
import subprocess
import tempfile
import zipfile
from pathlib import Path


def digest(path: Path) -> str:
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--game', choices=['u1', 'u2', 'u3'], required=True)
    p.add_argument('--resolution', required=True, choices=['960x540', '1280x720'])
    p.add_argument('--boot', type=Path, required=True, help='Unmodified boot-linked.bin used by the loader')
    p.add_argument('--patch', type=Path, required=True, help='Effective resolution patch used in the dump')
    p.add_argument('--compiler-input', type=Path, required=True, help='Patched boot.bin passed to bb-recomp')
    p.add_argument('--elf', type=Path, required=True)
    p.add_argument('--prx-dir', type=Path, required=True)
    p.add_argument('--compiler', type=Path, required=True)
    p.add_argument('--hot-functions', type=Path, help='Optional sampled guest unit list used to cluster compilation shards')
    p.add_argument('--tso-loop-checks', action='store_true', help='Record use of the experimental TSO loop pass')
    p.add_argument('--hot-inline', action='store_true')
    p.add_argument('--prune-args', action='store_true')
    p.add_argument('--prune-reloads', action='store_true')
    p.add_argument('--vector-lanes', action='store_true')
    p.add_argument('--xmm-args', choices=['4', '8'], default='4')
    p.add_argument('--indirect-profile', type=Path)
    p.add_argument('--direct-profile', type=Path)
    p.add_argument('--record-edges', action='store_true')
    p.add_argument('--library', type=Path, required=True)
    p.add_argument('--compile-log', type=Path, required=True)
    p.add_argument('--verification', type=Path, required=True, help='Report from verify_android_aot.py')
    p.add_argument('output', type=Path)
    a = p.parse_args()
    with a.library.open('rb') as f:
        h = f.read(64)
    if h[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<HH', h, 16) != (3, 183):
        p.error('library must be a little-endian AArch64 ELF shared object')
    dynamic = subprocess.run(['readelf', '--wide', '--dynamic', str(a.library)], text=True, capture_output=True, check=True).stdout
    if 'Shared library: [libmain.so]' not in dynamic or 'Shared library: [libbbcpu.so]' in dynamic:
        p.error('library must link to the Uncharted Android runtime (compiler patch 0003)')
    log = a.compile_log.read_text()
    if 'lift failures 0)' not in log or 'units with bbr_trap (unsupported ops): 0 ' not in log or 'BBR-DONE 0' not in log:
        p.error('the compiler log must report a successful complete build with no unsupported units')
    verification = json.loads(a.verification.read_text())
    library_sha = digest(a.library)
    input_sha = digest(a.compiler_input)
    if (verification.get('passed') is not True or verification.get('abi') != 2 or
            verification.get('library_sha256') != library_sha or verification.get('compiler_input_sha256') != input_sha or
            not verification.get('units') or verification.get('function_errors') != []):
        p.error('the library and compiler input must match a passing verification report')
    manifest = {
        'format': 1, 'runtime_abi': 2, 'game': a.game, 'title_id': 'CUSA02320', 'version': '1.02',
        'resolution': a.resolution, 'architecture': 'aarch64', 'cpu': 'oryon-1',
        'required_cpu_features': ['lse', 'lse2', 'rcpc', 'rcpc2', 'flagm', 'flagm2', 'fp16', 'dotprod', 'frintts', 'i8mm', 'bf16'],
        'boot_sha256': digest(a.boot), 'patch_sha256': digest(a.patch),
        'compiler_input_sha256': input_sha, 'executable_sha256': digest(a.elf),
        'linked_modules': {f.name: digest(f) for f in sorted(a.prx_dir.glob('*.prx'))},
        'compiler_sha256': digest(a.compiler), 'library_sha256': library_sha,
        'compiled_units': verification['units'], 'abi_flags': verification['flags'],
        'library_size': a.library.stat().st_size,
        'compiler_options': ['--target', 'aarch64', '--host', 'oryon', '--scalar-tso', '-O3',
                             '--reg-calls', '--dispatch-cache', '--resume-entries'],
    }
    if a.hot_functions is not None:
        manifest['hot_functions_sha256'] = digest(a.hot_functions)
        manifest['compiler_options'].append('profile-guided-shard-cluster')
    if a.tso_loop_checks:
        manifest['compiler_options'].append('BBR_TSO_LOOP_CHECKS=1')
    for field, name in [('hot_inline', 'BBR_HOT_INLINE'), ('prune_args', 'BBR_PRUNE_ARGS'),
                        ('prune_reloads', 'BBR_PRUNE_RELOADS'), ('vector_lanes', 'BBR_VECTOR_LANES')]:
        if getattr(a, field):
            manifest['compiler_options'].append(f'{name}=1')
    if a.xmm_args == '8':
        manifest['compiler_options'].append('BBR_XMM_ARGS=8')
    if a.indirect_profile is not None:
        manifest['indirect_profile_sha256'] = digest(a.indirect_profile)
        manifest['compiler_options'].append('profile-guided-indirect-call-specialization')
    if a.direct_profile is not None:
        manifest['direct_profile_sha256'] = digest(a.direct_profile)
        manifest['compiler_options'].append('weighted-direct-call-clustering')
    if a.record_edges:
        manifest['compiler_options'].append('BBR_RECORD_EDGES=1')
    a.output.parent.mkdir(parents=True, exist_ok=True)
    fd, name = tempfile.mkstemp(prefix=a.output.name + '.', suffix='.partial', dir=a.output.parent)
    os.close(fd)
    try:
        with zipfile.ZipFile(name, 'w', compression=zipfile.ZIP_STORED) as archive:
            archive.writestr('manifest.json', json.dumps(manifest, indent=2) + '\n')
            archive.write(a.library, 'libbbaot.so')
        os.replace(name, a.output)
    finally:
        Path(name).unlink(missing_ok=True)
    print(f'{a.output}: {a.game} {a.resolution}, SHA-256 {manifest["library_sha256"]}')


if __name__ == '__main__':
    main()
