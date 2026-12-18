#!/usr/bin/env python3
"""Build an experimental ps4rt shared library from one executable inventory."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

RUNTIME = Path(__file__).resolve().parents[1] / 'rt'
TARGET = 'aarch64-linux-android33'


def sha256(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def build(args):
    inventory_path = args.inventory.resolve()
    output = args.output.resolve()
    inventory = json.loads(inventory_path.read_text())
    segments = inventory['segments']
    if len(segments) != 1:
        raise ValueError('ps4lift currently requires exactly one executable segment')
    segment, = segments
    image_path = inventory_path.with_suffix('.image.bin')
    lo = segment['vaddr']
    length = segment['size']
    ranges = sorted(set(map(tuple, inventory['ranges'])))
    if not ranges or len({start for start, _ in ranges}) != len(ranges):
        raise ValueError('missing or conflicting function ranges')
    if not (0 <= lo < lo + length <= image_path.stat().st_size and
            0 < args.load_base + lo < args.load_base + lo + length < 1 << 64):
        raise ValueError('executable segment is outside the image or address space')
    if any(size <= 0 or not lo <= start < start + size <= lo + length
           for start, size in ranges):
        raise ValueError('function range is outside the executable segment')
    if inventory['entry'] and inventory['entry'] not in {start for start, _ in ranges}:
        raise ValueError('entry point is absent from the function inventory')

    # Keep partial artifacts private. Rename the directory only once both files exist.
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists():
        raise FileExistsError(output)
    with tempfile.TemporaryDirectory(prefix='.aot-', dir=output.parent) as temporary:
        work = Path(temporary)
        package = work / 'package'
        package.mkdir()
        image = work / 'image.bin'
        image.write_bytes(image_path.read_bytes())
        with image.open('rb') as stream:
            stream.seek(lo)
            code = stream.read(length)
        if len(code) != length:
            raise ValueError('truncated executable segment')
        segment_path = work / 'segment.bin'
        segment_path.write_bytes(code)
        ranges_path = work / 'ranges'
        ranges_path.write_text(''.join(f'{start:x} {size:x}\n' for start, size in ranges))
        clang = [args.clang, f'--target={TARGET}', '-march=armv8-a', '-O2', '-fPIC']
        codegen = [args.codegen_clang or args.clang, *clang[1:]]
        lift = [args.ps4lift, '--target_triple', TARGET]

        def run(command):
            result = subprocess.run(command, cwd=work, text=True, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT)
            if result.returncode:
                raise ValueError(f'{command[0]} exited {result.returncode}\n{result.stdout}')
            return result.stdout

        if args.inline_intrinsics:
            sysroot = Path(args.clang).parent.parent / 'sysroot'
            run([*codegen, f'--sysroot={sysroot}', '-emit-llvm', '-c',
                 str(RUNTIME / 'ps4rt_intrinsics.c'), '-o', 'intrinsics.bc'])

        def compile_chunk(first):
            bitcode = f'chunk{first}.bc'
            obj = f'chunk{first}.o'
            log = run([*lift, '--seg', str(segment_path), '--seg_vaddr', str(lo),
                       '--load_base', str(args.load_base), '--ranges', str(ranges_path),
                       '--image', str(image), '--first', str(first), '--count',
                       str(args.chunk_size), '--out', bitcode,
                       '--abi_dead_state=' + str(args.abi_dead_state).lower(),
                       '--plain_stack=false'])
            summaries = [line for line in log.splitlines() if line.startswith('chunk first=')]
            if len(summaries) != 1:
                raise ValueError(f'chunk {first} emitted no unique summary\n{log}')
            counters = {key: int(value) for key, value in
                        (field.split('=', 1) for field in summaries[0].split()[1:])}
            fatal = ('failed', 'error', 'missing', 'x87_stubs', 'async')
            expected = min(args.chunk_size, len(ranges) - first)
            if (counters.get('first') != first or counters.get('funcs') != expected
                    or counters.get('traces', 0) < expected
                    or any(counters.get(key) != 0 for key in fatal)):
                raise ValueError(f'chunk {first} contains failed or unsupported lift results\n{log}')
            if args.inline_intrinsics:
                linked = f'chunk{first}.linked.bc'
                run([args.inline_intrinsics, bitcode, '--internalize', '--only-needed',
                     'intrinsics.bc', '-o', linked])
                bitcode = linked
            run([*codegen, '-c', bitcode, '-o', obj])
            return obj, counters

        starts = range(0, len(ranges), args.chunk_size)
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            chunks = list(pool.map(compile_chunk, starts))
        run([*lift, '--state_module', 'state.bc'])
        run([*codegen, '-c', 'state.bc', '-o', 'state.o'])
        library = package / 'libps4aot.so'
        run([*clang, '-shared', '-Wl,--no-undefined,-z,max-page-size=16384',
             '-Wl,-soname,libps4aot.so', 'state.o', str(RUNTIME / 'ps4rt.c'),
             str(RUNTIME / 'ps4rt_intrinsics.c'), *[obj for obj, _ in chunks],
             '-lm', '-o', str(library)])
        (package / 'manifest.json').write_text(json.dumps({
            'format': 'experimental-ps4rt-1',
            'target': TARGET,
            'march': 'armv8-a',
            'intrinsics_inlining': bool(args.inline_intrinsics),
            'abi_dead_state': args.abi_dead_state,
            'load_base': args.load_base,
            'image_sha256': sha256(image),
            'ranges_sha256': sha256(ranges_path),
            'codegen': run([codegen[0], '--version']).splitlines()[0],
            'linker_driver': run([args.clang, '--version']).splitlines()[0],
            'lifter_sha256': sha256(Path(args.ps4lift)),
            'library_sha256': sha256(library),
            'function_seeds': [start for start, _ in ranges],
            'chunks': [counts for _, counts in chunks],
        }, indent=2) + '\n')
        package.rename(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('inventory', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--ps4lift', required=True, type=lambda p: str(Path(p).resolve()))
    parser.add_argument('--clang', required=True, type=lambda p: str(Path(p).resolve()))
    parser.add_argument('--codegen-clang', type=lambda p: str(Path(p).resolve()),
                        help='Clang compatible with ps4lift bitcode (defaults to --clang)')
    parser.add_argument('--inline-intrinsics', metavar='LLVM_LINK',
                        type=lambda p: str(Path(p).resolve()),
                        help='link runtime intrinsics into each LLVM module before codegen')
    parser.add_argument('--abi-dead-state', action='store_true',
                        help='enable experimental SysV ABI dead-store elimination')
    parser.add_argument('--load-base', type=lambda p: int(p, 0), default=0x800000000)
    parser.add_argument('--jobs', type=int, choices=range(1, 9), default=2)
    parser.add_argument('--chunk-size', type=int, default=500)
    args = parser.parse_args()
    if args.chunk_size < 1:
        parser.error('--chunk-size must be positive')
    try:
        build(args)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(1, f'AOT build failed: {error}\n')


if __name__ == '__main__':
    main()
