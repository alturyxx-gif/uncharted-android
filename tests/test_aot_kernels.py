"""Check the common x86 fixture against a native arithmetic/memory oracle."""
import ctypes as C
from pathlib import Path
import platform
import random
import shutil
import subprocess

import pytest


def test_native_aot_kernels(tmp_path):
    clang = shutil.which('clang')
    if platform.machine() != 'x86_64' or not clang:
        pytest.skip('native x86-64 and Clang are required')
    source = Path(__file__).with_name('aot') / 'kernels.S'
    output = tmp_path / 'kernels.so'
    subprocess.run([clang, '-shared', '-nostdlib', '-Wl,-Bsymbolic', str(source),
                    '-o', str(output)], check=True)
    fixture = C.CDLL(str(output))

    def kernel(name, nargs):
        fn = getattr(fixture, f'aot_{name}')
        fn.argtypes = [C.c_uint64] * nargs
        fn.restype = C.c_uint64
        return fn

    integer, flags, simd, memory, atomic, direct = (
        kernel(name, 2) for name in ('integer', 'flags', 'simd', 'memory', 'atomic', 'direct')
    )
    indirect = kernel('indirect', 3)
    rng = random.Random(1)
    mask = (1 << 64) - 1
    pairs = [(0, 0), (mask, 1), (mask >> 1, 1), (1 << 63, 1 << 63)]
    pairs.extend((rng.getrandbits(64), rng.getrandbits(64)) for _ in range(64))
    for x, y in pairs:
        product = (x * 37) & mask
        rotated = ((product << 13) | (product >> 51)) & mask
        result = rotated ^ y
        assert integer(x, y) == result
        assert direct(x, y) == result ^ 19
        assert indirect(x, y, 0) == result
        total = x + y
        low = total & mask
        overflow = ((x ^ low) & (y ^ low)) >> 63
        flag_bits = (low == 0) | ((total > mask) << 1) | (overflow << 2)
        assert flags(x, y) == flag_bits
        assert indirect(x, y, 1) == flag_bits

        word = C.c_uint64(x)
        assert atomic(C.addressof(word), y) == x
        assert word.value == low
        buf = (C.c_ubyte * 16).from_buffer_copy(b'\x23' + x.to_bytes(8, 'little') + bytes(7))
        other = C.c_uint64(y)
        assert memory(C.addressof(buf), C.addressof(other)) == x ^ y
        assert bytes(buf) == b'\x23' + (x ^ y).to_bytes(8, 'little') + bytes(7)

        lanes = (C.c_uint32 * 4)(*[rng.getrandbits(32) for _ in range(4)])
        addend = (C.c_uint32 * 4)(*[rng.getrandbits(32) for _ in range(4)])
        expected = [((a + b) & 0xffffffff) ^ b for a, b in zip(lanes, addend)]
        assert simd(C.addressof(lanes), C.addressof(addend)) == expected[0] | (expected[1] << 32)
        assert list(lanes) == expected
