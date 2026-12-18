#!/usr/bin/env python3
"""Invoke a separately built FEX-frontend LLVM compiler with strict TSO validation."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile

ABI_VERSION = 2


def sha256(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def check_inputs(directory):
    manifest = json.loads((directory / 'compiler-inputs.json').read_text())
    if manifest['title_id'] != 'CUSA02320' or manifest['version'] != '01.02':
        raise ValueError('unsupported game version')
    required = {
        'boot-linked.bin': manifest['boot_sha256'],
        'eboot.elf': manifest['elf_sha256'],
        'sce_module/libc.prx': manifest['source_sha256']['sce_module/libc.prx'],
        'sce_module/libSceFios2.prx': manifest['source_sha256']['sce_module/libSceFios2.prx'],
    }
    for name, digest in required.items():
        if sha256(directory / name) != digest:
            raise ValueError(f'compiler input digest mismatch: {name}')
    return manifest


def validate_report(report):
    units = re.findall(r'^functions (\d+) .*?, units (\d+) \(lift failures (\d+)\)', report, re.M)
    traps = re.findall(r'^units with bbr_trap \(unsupported ops\): (\d+) .*?, trap sites (\d+)', report, re.M)
    if len(units) != 1 or len(traps) != 1:
        raise ValueError('missing unique compiler coverage summary')
    functions, count, failed = map(int, units[0])
    trapped, sites = map(int, traps[0])
    if functions <= 0 or count <= 0 or failed or trapped or sites:
        raise ValueError(f'compiler reported {failed} lift failures, {trapped} trapped units, {sites} trap sites')
    return dict(functions=functions, units=count, lift_failures=failed, trap_units=trapped,
                trap_sites=sites)


def read_abi(library):
    data = library.read_bytes()
    if data[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<HH', data, 16) != (3, 183):
        raise ValueError('compiler output is not an AArch64 ELF shared library')
    # The ABI version is an exported u32 stored in the library's file-backed data.
    symbols = subprocess.check_output(['readelf', '--dyn-syms', '-W', str(library)], text=True)
    matches = re.findall(r'^\s*\d+:\s+([\da-f]+)\s+4\s+OBJECT\s+\S+\s+\S+\s+\d+\s+bbr_abi_version$', symbols, re.M)
    if len(matches) != 1:
        raise ValueError('missing unique ABI version symbol')
    address = int(matches[0], 16)
    phoff, = struct.unpack_from('<Q', data, 32)
    entsize, count = struct.unpack_from('<HH', data, 54)
    if entsize != 56:
        raise ValueError('invalid ELF program header size')
    for i in range(count):
        kind, flags, offset, vaddr, paddr, size, mem, align = struct.unpack_from(
            '<II6Q', data, phoff + i * entsize)
        if kind == 1 and vaddr <= address and address + 4 <= vaddr + size:
            version, = struct.unpack_from('<I', data, offset + address - vaddr)
            return version
    raise ValueError('ABI version symbol is not in file-backed memory')

def validate_runtime_contract(library):
    symbols = subprocess.check_output(['readelf', '--dyn-syms', '-W', str(library)], text=True)
    pending = re.findall(r'\bUND\s+(bbr_tso_unaligned_(?:load|store))\b', symbols)
    if pending:
        raise ValueError('unvalidated runtime memory handlers required: ' + ', '.join(sorted(set(pending))))


def build(args):
    inputs, output = args.inputs.resolve(), args.output.resolve()
    manifest = check_inputs(inputs)
    if output.exists():
        raise FileExistsError(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    compiler = args.compiler.resolve()
    compiler_digest = sha256(compiler)
    version = subprocess.check_output([str(compiler), '--version'], text=True).strip()
    with tempfile.TemporaryDirectory(prefix='.reference-aot-', dir=output.parent) as temporary:
        work = Path(temporary)
        package = work / 'package'
        package.mkdir()
        library = package / 'libbbaot.so'
        command = [
            str(compiler), '--elf', str(inputs / 'eboot.elf'),
            '--boot', str(inputs / 'boot-linked.bin'), '--prx-dir', str(inputs / 'sce_module'),
            '--so', str(library), '--target', 'aarch64', '--host', args.host,
            '--scalar-tso', '--jobs', str(args.jobs), '--mem-fraction', '0.35',
            '--verify-llvm', '-O2', '--ndk', str(args.ndk.resolve()),
        ]
        result = subprocess.run(command, cwd=work, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True)
        if result.returncode:
            raise ValueError(f'compiler exited {result.returncode}\n{result.stdout}')
        try:
            counts = validate_report(result.stdout)
        except ValueError as error:
            raise ValueError(f'{error}\n{result.stdout}') from error
        abi = read_abi(library)
        if abi != ABI_VERSION:
            raise ValueError(f'unsupported compiler ABI {abi}')
        validate_runtime_contract(library)
        if check_inputs(inputs) != manifest or sha256(compiler) != compiler_digest:
            raise ValueError('compiler or inputs changed during compilation')
        # The compiler may leave its object shards in the output directory. Publish
        # only the final shared library, diagnostics and integrity metadata.
        for path in package.iterdir():
            if path != library:
                path.unlink()
        (package / 'compile.log').write_text(result.stdout)
        (package / 'manifest.json').write_text(json.dumps({
            'title_id': manifest['title_id'], 'version': manifest['version'], 'game': manifest['game'],
            'source_sha256': manifest['source_sha256'], 'boot_sha256': manifest['boot_sha256'],
            'image_sha256': manifest['image_sha256'], 'library_sha256': sha256(library),
            'compiler': version, 'compiler_sha256': compiler_digest, 'abi_version': abi,
            'host_profile': args.host, 'tso': True, 'vector_tso': False,
            'memcpy_tso': False, 'optimization': 'O2', 'coverage': counts,
            'runtime_patches_validated': False,
        }, indent=2) + '\n')
        package.rename(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('inputs', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--compiler', type=Path, required=True)
    parser.add_argument('--ndk', type=Path, required=True)
    parser.add_argument('--host', choices=('armv8.2', 'armv8.4', 'armv9'), default='armv8.2')
    parser.add_argument('--jobs', type=int, choices=range(1, 9), default=4)
    args = parser.parse_args()
    try:
        build(args)
    except (OSError, ValueError, KeyError, struct.error, subprocess.CalledProcessError) as error:
        parser.exit(1, f'AOT reference build failed: {error}\n')


if __name__ == '__main__':
    main()
