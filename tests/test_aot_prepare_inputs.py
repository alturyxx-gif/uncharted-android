import hashlib
import importlib.util
import json
from pathlib import Path

import pytest


path = Path(__file__).resolve().parents[1] / 'android/scripts/inventory/prepare_inputs.py'
spec = importlib.util.spec_from_file_location('prepare_inputs', path)
inputs = importlib.util.module_from_spec(spec)
sys_path = str(path.parent)


@pytest.fixture
def preparation(tmp_path, monkeypatch):
    monkeypatch.syspath_prepend(sys_path)
    spec.loader.exec_module(inputs)
    base, update = tmp_path / 'base', tmp_path / 'update'
    for root, name, value in (
        (base, 'eboot.bin', b'base'),
        (update, 'eboot.bin', b'updated executable'),
        (update, 'sce_sys/param.sfo', b'updated sfo'),
        (base, 'sce_module/libc.prx', b'base libc'),
        (base, 'sce_module/libSceFios2.prx', b'base fios'),
        (update, 'sce_module/libSceFios2.prx', b'updated fios'),
    ):
        file = root / name
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(value)
    monkeypatch.setattr(inputs, 'sfo', lambda raw: {'TITLE_ID': 'CUSA02320', 'APP_VER': '01.02'})

    def prepare(overlay, out, exe):
        assert (overlay / exe).read_bytes() == b'updated executable'
        assert (overlay / 'sce_module/libc.prx').read_bytes() == b'base libc'
        assert (overlay / 'sce_module/libSceFios2.prx').read_bytes() == b'updated fios'
        out.mkdir()
        (out / 'eboot.elf').write_bytes(b'elf')

    def link(overlay, out, modules, exe):
        (out / 'boot-linked.bin').write_bytes(b'linked')

    monkeypatch.setattr(inputs, 'prepare', prepare)
    monkeypatch.setattr(inputs, 'link', link)
    monkeypatch.setattr(inputs, 'inspect_boot', lambda path: {'format': 'BBPROBE5'})
    return base, update, tmp_path / 'output'


def test_preparation_overlay_and_atomic_publish(preparation):
    base, update, output = preparation
    inputs.prepare_inputs(base, update, 'u1', output)
    manifest = json.loads((output / 'compiler-inputs.json').read_text())
    assert manifest['source_sha256']['eboot.bin'] == hashlib.sha256(b'updated executable').hexdigest()
    assert (output / 'sce_module/libc.prx').read_bytes() == b'base libc'
    assert (output / 'sce_module/libSceFios2.prx').read_bytes() == b'updated fios'
    assert (base / 'eboot.bin').read_bytes() == b'base'
    with pytest.raises(FileExistsError):
        inputs.prepare_inputs(base, update, 'u1', output)


def test_preparation_error_does_not_publish(preparation, monkeypatch):
    base, update, output = preparation

    def fail(*args):
        raise ValueError('link failed')

    monkeypatch.setattr(inputs, 'link', fail)
    with pytest.raises(ValueError, match='link failed'):
        inputs.prepare_inputs(base, update, 'u1', output)
    assert not output.exists()
    assert not list(output.parent.glob('.compiler-inputs-*'))
