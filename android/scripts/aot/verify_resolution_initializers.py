#!/usr/bin/env python3
"""Compare CUSA02320 1.02 resolution initializer results locally on x86-64.

Requires a prepared boot image and the three headless Android-layout dumps produced
with BB_AOT_DYNAMIC_RESOLUTION=1. No game entry point or renderer is started.
"""
import argparse
import ctypes
import json
import mmap
import platform
import struct
import subprocess
import tempfile
import sys
from pathlib import Path

from make_aot_boot import parse_inputs

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'g2'))
from recipe_from_preset import load_image, make_preset


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('game', choices=('u1', 'u2', 'u3'))
    p.add_argument('boot', type=Path)
    p.add_argument('dumps', type=Path, help='Directory containing <resolution>/dump')
    p.add_argument('--resolution', action='append', choices=('640x360', '960x540', '1280x720', '1920x1080'),
                   help='Select a resolution explicitly; default: all three lower sizes')
    p.add_argument('--qemu', type=Path, help='Optional qemu-aarch64 executable')
    p.add_argument('--sysroot', type=Path, help='AArch64 glibc sysroot')
    p.add_argument('--runner', type=Path, help='Linked resolution_initializer_runner executable')
    p.add_argument('--library', type=Path, help='AOT objects relinked against the test shim')
    args = p.parse_args()
    qemu_options = (args.qemu, args.sysroot, args.runner, args.library)
    qemu = args.qemu is not None
    if any(qemu_options) and not all(qemu_options):
        p.error('QEMU validation needs --qemu, --sysroot, --runner and --library')
    if platform.machine() != 'x86_64':
        p.error('the native initializer test requires an x86-64 host')
    recipe_path = Path(__file__).resolve().parents[1] / 'g2/recipes' / (args.game + '.json')
    recipe = json.loads(recipe_path.read_text())
    original = load_image(args.boot)
    fields = [w for w in recipe['writes'] if w.get('fields')]
    # The first dimension store follows the common 0x23-byte initializer prologue.
    entry = min(int(w['address'], 16) - int(recipe['base'], 16) for w in fields) - 3 - 0x23
    if original[entry:entry + 3] != b'\x48\x8d\x05' or original[entry + 0xd7] != 0xc3:
        p.error('unexpected initializer layout')
    target = entry + 7 + struct.unpack_from('<i', original, entry + 3)[0]
    for resolution in args.resolution or ('640x360', '960x540', '1280x720'):
        dump = args.dumps / resolution / 'dump'
        info = parse_inputs(dump / 'inputs.txt')
        arena_off = info['arena_base'] - info['image_base']
        image = (dump / 'image.bin').read_bytes()
        arena = (dump / 'arena.bin').read_bytes()
        patched = bytearray(original)
        preset = make_preset(recipe, original, *map(int, resolution.split('x')))
        if preset is None or len(fields) != 10:
            p.error('resolution recipe does not match prepared executable')
        pos = 24
        while pos < len(preset):
            offset, length = struct.unpack_from('<QQ', preset, pos)
            pos += 16
            patched[offset:offset + length] = preset[pos:pos + length]
            pos += length
        with mmap.mmap(-1, arena_off + len(arena), prot=mmap.PROT_READ | mmap.PROT_WRITE | mmap.PROT_EXEC) as mem:
            mem[:len(image)] = image
            mem[arena_off:] = arena
            base = ctypes.addressof(ctypes.c_char.from_buffer(mem))
            initialize = ctypes.CFUNCTYPE(None)(base + entry)
            mem[target:target + 0x98] = bytes(0x98)
            initialize()
            actual = mem[target:target + 0x98]
            mem[:len(patched)] = patched
            mem[target:target + 0x98] = bytes(0x98)
            initialize()
            expected = mem[target:target + 0x98]
        if actual != expected:
            p.error(f'{args.game} {resolution}: initializer result mismatch')
        if qemu:
            with tempfile.TemporaryDirectory() as temp:
                flat = Path(temp) / 'image.bin'
                with flat.open('wb') as f:
                    f.write(image)
                    f.seek(arena_off)
                    f.write(arena)
                result = subprocess.run([str(args.qemu.resolve()), '-cpu', 'max', '-L', str(args.sysroot.resolve()),
                                         '-E', 'LD_LIBRARY_PATH=' + str(args.library.resolve().parent),
                                         str(args.runner.resolve()), str(args.library.resolve()), str(flat),
                                         hex(entry), hex(target)], check=True, capture_output=True, text=True)
                if bytes.fromhex(result.stdout.strip()) != expected:
                    p.error(f'{args.game} {resolution}: generated ARM64 initializer result mismatch')
        print(f'{args.game} {resolution}: all 0x98 configuration bytes match' + (' on native x86-64 and QEMU ARM64' if qemu else ' on native x86-64'))


if __name__ == '__main__':
    main()
