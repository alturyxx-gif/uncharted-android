"""Exercise the packaging pipeline with a controlled ps4lift substitute."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys

import pytest

BUILD = Path(__file__).resolve().parents[1] / 'android/scripts/lift/build_aot.py'


@pytest.mark.parametrize('failed', [False, True])
def test_aot_build_publish(tmp_path, failed):
    inventory = tmp_path / 'guest.json'
    inventory.write_text(json.dumps({
        'entry': 1, 'segments': [{'vaddr': 1, 'size': 2}],
        'ranges': [[1, 1], [2, 1]],
    }))
    inventory.with_suffix('.image.bin').write_bytes(b'\x00\xc3\xc3')
    tool = tmp_path / 'tool'
    tool.write_text(f'#!{sys.executable}\n' + '''
import pathlib, sys
args = sys.argv[1:]
if '--version' in args:
    print('test compiler')
elif '--first' in args:
    first = int(args[args.index('--first') + 1])
    pathlib.Path(args[args.index('--out') + 1]).write_bytes(b'bitcode')
    print(f'chunk first={first} funcs=1 traces=1 failed=0 error={first * FAILURE} '
          'missing=0 x87_stubs=0 async=0')
else:
    flag = '--state_module' if '--state_module' in args else '-o'
    pathlib.Path(args[args.index(flag) + 1]).write_bytes(b'output')
'''.replace('FAILURE', str(int(failed))))
    tool.chmod(0o755)
    output = tmp_path / 'package'
    result = subprocess.run([sys.executable, str(BUILD), str(inventory), str(output),
                             '--ps4lift', str(tool), '--clang', str(tool),
                             '--chunk-size', '1'], text=True, capture_output=True, check=False)
    assert not list(tmp_path.glob('.aot-*'))
    if failed:
        assert result.returncode == 1
        assert 'unsupported lift results' in result.stderr
        assert not output.exists()
    else:
        assert result.returncode == 0, result.stderr
        manifest = json.loads((output / 'manifest.json').read_text())
        assert manifest['function_seeds'] == [1, 2]
        assert [chunk['first'] for chunk in manifest['chunks']] == [0, 1]
        assert manifest['library_sha256'] == hashlib.sha256(
            (output / 'libps4aot.so').read_bytes()).hexdigest()
