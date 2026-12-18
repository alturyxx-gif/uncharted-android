#!/usr/bin/env python3
"""Lift deterministic, size-bounded samples from each local Uncharted executable."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys

INVENTORY = Path(__file__).resolve().parents[2] / 'android/scripts/inventory'
sys.path.insert(0, str(INVENTORY))
from extract_code import main as inventory_game, parse_self


def size(path):
    report = subprocess.check_output(['llvm-size', '-A', str(path)], text=True)
    return sum(int(row.split()[1]) for row in report.splitlines() if row.startswith('.text '))


def verify_u1_sample(args, work, inv):
    # This exact CUSA02320 1.02 leaf was audited for its memory and control flow.
    # Reject any other code, including a modified update or region.
    address = 0x1a4d80
    data = (inv / 'eboot.image.bin').read_bytes()[address:address + 65]
    digest = '983aa7e28477c73f726251b428b64a5f3fff6305b9d8cb169b3b220017c8455f'
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError('U1 sample is not the audited CUSA02320 01.02 function')
    sample = work / 'u1-function.bin'
    sample.write_bytes(data)
    source = Path(__file__).with_name('u1_sample.c').resolve()
    rt = INVENTORY.parent / 'rt'
    sysroot = Path(args.sysroot)
    arm = ['clang', '--target=aarch64-linux-gnu', f'--sysroot={sysroot}',
           '-O2', '-march=armv8.2-a', '-mno-outline-atomics', '-fuse-ld=lld',
           '-nostdlib', '-Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1',
           str(sysroot / 'lib/crt1.o'), str(sysroot / 'lib/crti.o')]
    end = ['-lc', '-lm', str(sysroot / 'lib/crtn.o')]
    tag = f'eboot-{address:x}'
    native = work / 'u1-native'
    subprocess.run(['clang', '-O2', str(source), '-o', str(native)], check=True)
    subprocess.run([*arm, '-DAOT_REMILL', '-I' + str(rt), str(source),
                    str(work / f'{tag}-remill.o'), str(args.state.resolve()),
                    str(args.intrinsics.resolve()), str(rt / 'ps4rt.c'),
                    *end, '-o', str(work / 'u1-remill')], check=True)
    subprocess.run([*arm, '-DAOT_REFERENCE', str(source), str(work / f'{tag}-fex.o'),
                    str(work / f'{tag}-fex.table.o'), *end,
                    '-o', str(work / 'u1-reference')], check=True)
    expected = subprocess.check_output([str(native), str(sample)])
    (work / 'u1-native.txt').write_bytes(expected)
    for variant in ('remill', 'reference'):
        actual = subprocess.check_output([args.qemu, '-L', args.sysroot,
                                          str(work / f'u1-{variant}')])
        (work / f'u1-{variant}.txt').write_bytes(actual)
        if actual != expected:
            raise ValueError(f'{variant} differs on the audited U1 sample')
    print('U1 sample: both ARM64 outputs matched native x86 on 64 inputs')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('game', type=Path)
    parser.add_argument('work', type=Path)
    parser.add_argument('--ps4lift', required=True)
    parser.add_argument('--bb-recomp', required=True)
    parser.add_argument('--ndk', required=True)
    parser.add_argument('--sysroot', required=True)
    parser.add_argument('--intrinsics', required=True, type=Path,
                        help='intrinsics.bc produced by compare_desktop.sh')
    parser.add_argument('--qemu', help='also execute the audited U1 sample')
    parser.add_argument('--state', type=Path, help='state.bc from compare_desktop.sh')
    parser.add_argument('--remill-abi', action='store_true',
                        help='enable Remill ABI dead-store elimination')
    parser.add_argument('--conservative-reference', action='store_true',
                        help='disable reference ABI shortcuts')
    args = parser.parse_args()
    if args.qemu and not args.state:
        parser.error('--qemu requires --state')
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    inv = work / 'inventory'
    inventory_game(args.game.resolve(), inv)
    reports = []
    for name in ('eboot', 'big2', 'big3'):
        meta = json.loads((inv / f'{name}.json').read_text())
        elf, *_ = parse_self((args.game / meta['exe']).read_bytes())
        elf_path = work / f'{name}.elf'
        elf_path.write_bytes(elf)
        segment, = meta['segments']
        ranges = meta['ranges']
        for quartile in (1, 2, 3):
            index = next(i for i in range(len(ranges) * quartile // 4, len(ranges))
                         if 48 <= ranges[i][1] <= 256)
            address, length = ranges[index]
            tag = f'{name}-{address:x}'
            log_path = work / f'{tag}.log'
            with log_path.open('w') as log:
                def run(command):
                    return subprocess.run(command, cwd=work, stdout=log,
                                          stderr=subprocess.STDOUT).returncode

                remill = run([args.ps4lift, '--seg', str(inv / segment['file']),
                              '--image', str(inv / f'{name}.image.bin'), '--seg_vaddr',
                              str(segment['vaddr']), '--ranges', str(inv / f'{name}.ranges'),
                              '--first', str(index), '--count', '1', '--out', f'{tag}.bc',
                              '--abi_dead_state=' + str(args.remill_abi).lower(),
                              '--plain_stack=false'])
                if not remill:
                    remill = run(['llvm-link', f'{tag}.bc', '--internalize', '--only-needed',
                                  str(args.intrinsics.resolve()), '-o', f'{tag}-inline.bc'])
                if not remill:
                    remill = run(['clang', '--target=aarch64-linux-gnu',
                                  f'--sysroot={args.sysroot}', '-march=armv8.2-a', '-O2',
                                  '-mno-outline-atomics', '-c', f'{tag}-inline.bc',
                                  '-o', f'{tag}-remill.o'])
                abi = ['--flags-at-calls', '--no-callee-saved'] if args.conservative_reference else []
                reference = run([args.bb_recomp, '--elf', str(elf_path), '--func', f'{address:x}',
                                 '--obj', f'{tag}-fex.o', '--shards', '1', '--target', 'aarch64',
                                 '--host', 'armv8.2', '--verify-llvm', '-O2', '--ndk', args.ndk, *abi])
            summary = [line for line in log_path.read_text().splitlines()
                       if line.startswith('chunk first=') or 'units with bbr_trap' in line]
            report = dict(executable=name, address=address, guest_bytes=length,
                          remill_text=None if remill else size(work / f'{tag}-remill.o'),
                          reference_text=None if reference else size(work / f'{tag}-fex.o'),
                          remill_exit=remill, reference_exit=reference, diagnostics=summary,
                          remill_abi_optimizations=args.remill_abi,
                          reference_abi_optimizations=not args.conservative_reference)
            reports.append(report)
            print(json.dumps(report), flush=True)
    (work / 'results.json').write_text(json.dumps(reports, indent=2) + '\n')
    if any(r['remill_exit'] or r['reference_exit'] for r in reports):
        sys.exit(1)
    if args.qemu:
        verify_u1_sample(args, work, inv)


if __name__ == '__main__':
    main()
