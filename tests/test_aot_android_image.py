"""Pointer pools in a patched runtime dump are data, independent of host addresses."""
import importlib.util
import struct
import subprocess
import sys
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[1] / 'android/scripts/aot/make_aot_boot.py'
SPEC = importlib.util.spec_from_file_location('make_aot_boot', SCRIPT)
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


def test_thunk_pointer_pools_are_not_executable(tmp_path):
    size = 4096
    original = bytes([0xc3]) + bytes(size - 1)
    boot = tmp_path / 'boot-linked.bin'
    boot.write_bytes(b'BBPROBE5' + struct.pack('<13Q', size, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
                     + struct.pack('<3Q', 0, size, 5) + original)
    outputs = []
    for run in range(2):
        dump = tmp_path / f'dump{run}'
        dump.mkdir()
        (dump / 'image.bin').write_bytes(original)
        code = bytes([0xc3]) + bytes(size - 1)
        (dump / 'arena.bin').write_bytes(code + struct.pack('<Q', 0x1234560000 + run) + bytes(size - 8) + code)
        (dump / 'inputs.txt').write_text('''image_base 0x400000
image_size 0x1000
arena_base 0x402000
arena_used 0x3000
thunk_placed_by_search 0
segment 0 0x1000 5
thunk 0x2000 0x1000
entry 0x2000
pool 0x3000 0x1000
entry 0x3000
thunk 0x4000 0x1000
entry 0x4000
''')
        output = tmp_path / f'out{run}.bin'
        subprocess.run([sys.executable, str(SCRIPT), str(boot), str(dump), str(output)], check=True)
        data = output.read_bytes()
        parsed = MOD.parse_boot(data)
        assert parsed['segments'] == [(0, size, 5), (0x2000, size, 5), (0x3000, size, 4), (0x4000, size, 5)]
        assert data[parsed['image_at'] + 0x3000:parsed['image_at'] + 0x4000] == bytes(size)
        assert Path(str(output) + '.entries').read_text().splitlines() == ['0x2000', '0x4000']
        outputs.append(data)
    assert outputs[0] == outputs[1]
