#!/usr/bin/env python3
"""Check an ARM64 library's unit table and hashes against a headless Android-layout dump."""
import argparse
import bisect
import hashlib
import json
import struct
import subprocess
from pathlib import Path

from make_aot_boot import parse_boot, parse_inputs


def symbols(path):
    result = subprocess.run(['readelf', '--wide', '--dyn-syms', str(path)], check=True, capture_output=True, text=True)
    defined, undefined = {}, set()
    for line in result.stdout.splitlines():
        f = line.split()
        if len(f) < 8 or not f[0].endswith(':') or not f[0][:-1].isdigit():
            continue
        name = f[7].split('@')[0]
        if f[6] == 'UND':
            undefined.add(name)
        else:
            defined[name] = (int(f[1], 16), int(f[2], 0))
    return defined, undefined


def elf_reader(data):
    if data[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<HH', data, 16) != (3, 183):
        raise ValueError('not an AArch64 shared object')
    phoff = struct.unpack_from('<Q', data, 32)[0]
    entsize, count = struct.unpack_from('<HH', data, 54)
    segments = []
    for i in range(count):
        kind, flags, off, addr, _, filesz, _, _ = struct.unpack_from('<II6Q', data, phoff + i * entsize)
        if kind == 1:
            segments.append((addr, addr + filesz, off))

    def read(addr, size):
        for lo, hi, off in segments:
            if lo <= addr <= hi and size <= hi - addr:
                start = off + addr - lo
                return data[start:start + size]
        raise ValueError(f'ELF symbol {addr:#x} is not file-backed')

    return read


def fnv(data):
    value = 1469598103934665603
    for b in data:
        value = ((value ^ (0x64 if b == 0x65 else b)) * 1099511628211) & 0xffffffffffffffff
    return value


def verify_function_table(functions, units):
    """The runtime binary-searches the function table and then tries its unit range."""
    starts = [lo for lo, _ in units]
    previous = -1
    errors = []
    for start, end, first, count in functions:
        expected_first = bisect.bisect_left(starts, start)
        expected_end = bisect.bisect_left(starts, end)
        if start <= previous or start >= end or first != expected_first or first + count != expected_end:
            errors.append(hex(start))
        previous = start
    return errors


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--library', type=Path, required=True)
    p.add_argument('--compiler-input', type=Path, required=True)
    p.add_argument('--dump', type=Path, required=True)
    p.add_argument('--loader', type=Path)
    p.add_argument('--report', type=Path, required=True)
    a = p.parse_args()
    data = a.library.read_bytes()
    get_bytes = elf_reader(data)
    defined, undefined = symbols(a.library)

    def sym(name, size):
        addr, actual = defined[name]
        if actual != size:
            raise ValueError(f'{name}: expected {size} bytes, got {actual}')
        return get_bytes(addr, size)

    abi, = struct.unpack('<I', sym('bbr_abi_version', 4))
    flags, = struct.unpack('<Q', sym('bbr_abi_flags', 8))
    count, = struct.unpack('<Q', sym('bbr_unit_count', 8))
    if abi != 2 or flags & 0x73 != 0x73 or not 0 < count <= 500000:
        raise ValueError(f'unsupported ABI {abi}, flags {flags:#x}, unit count {count}')
    units = list(struct.iter_unpack('<QQ', sym('bbr_units', count * 16)))
    function_count, = struct.unpack('<Q', sym('bbr_func_count', 8))
    if not 0 < function_count <= count:
        raise ValueError(f'invalid function count {function_count}')
    functions = list(struct.iter_unpack('<IIII', sym('bbr_funcs', function_count * 16)))
    function_errors = verify_function_table(functions, units)
    if flags & 16:
        sym('bbr_func_granular', function_count)
    ends = struct.unpack(f'<{count}Q', sym('bbr_unit_end', count * 8))
    hashes = struct.unpack(f'<{count}Q', sym('bbr_unit_ehash', count * 8))
    raw = a.compiler_input.read_bytes()
    boot = parse_boot(raw)
    flat = memoryview(raw)[boot['image_at']:]
    live_info = parse_inputs(a.dump / 'inputs.txt')
    live_image = (a.dump / 'image.bin').read_bytes()
    arena = (a.dump / 'arena.bin').read_bytes()
    arena_base = live_info['arena_base'] - live_info['image_base']
    previous = -1
    range_errors, input_mismatches, live_mismatches = [], [], []
    for (lo, _), hi, expected in zip(units, ends, hashes):
        if lo <= previous or lo >= hi or not any(s <= lo and hi <= s + n for s, n, flags in boot['segments'] if flags & 1):
            range_errors.append(hex(lo))
            continue
        previous = lo
        if fnv(flat[lo:hi]) != expected:
            input_mismatches.append(hex(lo))
        live = live_image[lo:hi] if hi <= len(live_image) else arena[lo-arena_base:hi-arena_base] if lo >= arena_base else b''
        if len(live) != hi-lo or fnv(live) != expected:
            live_mismatches.append(hex(lo))
    missing = []
    if a.loader:
        runtime, _ = symbols(a.loader)
        missing = sorted(n for n in undefined if n.startswith('bbr_') and n not in runtime)
    dynamic = subprocess.run(['readelf', '--wide', '--dynamic', str(a.library)], text=True, capture_output=True, check=True).stdout
    runtime_dependency = 'Shared library: [libmain.so]' in dynamic and 'Shared library: [libbbcpu.so]' not in dynamic
    report = dict(library_sha256=hashlib.sha256(data).hexdigest(), compiler_input_sha256=hashlib.sha256(raw).hexdigest(),
                  abi=abi, flags=hex(flags), units=count, range_errors=range_errors, input_mismatches=input_mismatches,
                  live_mismatches=live_mismatches, function_errors=function_errors, missing_runtime_symbols=missing, uncharted_runtime_dependency=runtime_dependency)
    report['passed'] = runtime_dependency and not (range_errors or input_mismatches or live_mismatches or function_errors or missing)
    a.report.write_text(json.dumps(report, indent=2) + '\n')
    print(f'{count} units: {len(range_errors)} range errors, {len(input_mismatches)} compiler-input differences, '
          f'{len(live_mismatches)} live-dump differences, {len(function_errors)} function table errors, {len(missing)} missing runtime symbols; '
          + ('PASS' if report['passed'] else 'FAIL'))
    if not report['passed']:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
