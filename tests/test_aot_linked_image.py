import hashlib
import importlib.util
from pathlib import Path
import struct

import pytest


spec = importlib.util.spec_from_file_location(
    'linked_image', Path(__file__).resolve().parents[1] /
    'android/scripts/inventory/linked_image.py')
linked_image = importlib.util.module_from_spec(spec)
spec.loader.exec_module(linked_image)


def test_linked_image_manifest(tmp_path):
    boot = tmp_path / 'boot-linked.bin'
    image = bytes(range(32))
    header = struct.pack('<8s6Q', b'BBPROBE5', 32, 0, 2, 1, 1, 1)
    header += struct.pack('<6Q', 0, 0, 0, 0, 0, 1)
    header += struct.pack('<7Q', 16, 16, 16, 0, 0, 0, 0)
    header += struct.pack('<Q3Q', 1, 0, 16, 1)
    header += struct.pack('<6Q', 0, 16, 5, 16, 16, 5)
    header += b'function'.ljust(128, b'\0')
    header += struct.pack('<4Q', 8, 1, 0, 0)
    boot.write_bytes(header + image)
    manifest = linked_image.inspect_boot(boot)
    assert manifest['entry'] == 0
    assert manifest['image_file_offset'] == len(header)
    assert manifest['image_sha256'] == hashlib.sha256(image).hexdigest()
    assert manifest['segments'][1]['sha256'] == hashlib.sha256(image[16:]).hexdigest()
    assert manifest['modules'][0]['base'] == 16
    assert manifest['imports'] == ['function']
    assert manifest['bindings'][0] == {'import_index': 0, 'address': 16, 'kind': 1}
    assert manifest['relocations'][0]['address'] == 8
    for invalid in (header + image[1:], header + image + b'\0'):
        boot.write_bytes(invalid)
        with pytest.raises(ValueError, match='linked image data'):
            linked_image.inspect_boot(boot)
