#!/usr/bin/env python3
"""Describe the linked guest image used by the loader, before runtime relocation."""
import argparse
import hashlib
import json
from pathlib import Path
import struct

HEADER = struct.Struct('<8s6Q')
MODULE = struct.Struct('<7Q')
TRIPLE = struct.Struct('<3Q')
RELOCATION = struct.Struct('<4Q')


def inspect_boot(path):
    data = path.read_bytes()
    magic, size, entry, ns, nr, ni, capabilities = HEADER.unpack_from(data)
    if (magic != b'BBPROBE5' or not 0 < size <= 512 * 1024 * 1024
            or entry >= size or not 0 < ns <= 64 or nr > 1_000_000
            or ni > 100_000 or capabilities & ~1):
        raise ValueError('invalid BBPROBE5 header')

    pos = HEADER.size
    procparam, tls_addr, tls_file, tls_mem, tls_align, nm = struct.unpack_from('<6Q', data, pos)
    pos += 48
    if not 0 < nm <= 16:
        raise ValueError('invalid module count')
    modules = []
    for _ in range(nm):
        base, length, init, tls, mem, file, module_id = MODULE.unpack_from(data, pos)
        pos += MODULE.size
        if not (length and base <= init < base + length <= size):
            raise ValueError('invalid module extent')
        modules.append(dict(base=base, size=length, init=init, tls=tls,
                            tls_mem=mem, tls_file=file, tls_module=module_id))
    nb, = struct.unpack_from('<Q', data, pos)
    pos += 8
    if nb > ni:
        raise ValueError('invalid binding count')
    bindings = []
    for _ in range(nb):
        index, address, kind = TRIPLE.unpack_from(data, pos)
        pos += TRIPLE.size
        if index >= ni or kind not in (1, 2) or not any(
                m['base'] <= address < m['base'] + m['size'] for m in modules):
            raise ValueError('invalid binding')
        bindings.append(dict(import_index=index, address=address, kind=kind))
    spans = []
    for _ in range(ns):
        address, length, flags = TRIPLE.unpack_from(data, pos)
        pos += TRIPLE.size
        if address + length > size or flags > 7:
            raise ValueError('invalid segment')
        spans.append(dict(address=address, size=length, flags=flags))
    names = []
    for _ in range(ni):
        raw = data[pos:pos + 128]
        pos += 128
        if len(raw) != 128 or b'\0' not in raw:
            raise ValueError('invalid import name')
        names.append(raw.split(b'\0', 1)[0].decode('utf-8'))
    relocations = []
    for _ in range(nr):
        address, kind, value, addend = RELOCATION.unpack_from(data, pos)
        pos += RELOCATION.size
        if kind > 2 or (kind and value >= ni) or not any(
                s['address'] <= address <= address + 8 <= s['address'] + s['size'] for s in spans):
            raise ValueError('invalid relocation')
        relocations.append(dict(address=address, kind=kind, value=value, addend=addend))
    if pos + size != len(data):
        raise ValueError('truncated or trailing linked image data')

    image = memoryview(data)[pos:]
    for segment in spans:
        lo = segment['address']
        segment['sha256'] = hashlib.sha256(image[lo:lo + segment['size']]).hexdigest()
    return dict(format='BBPROBE5', boot_sha256=hashlib.sha256(data).hexdigest(),
                image_sha256=hashlib.sha256(image).hexdigest(), image_size=size, entry=entry,
                image_file_offset=pos, segments=spans, modules=modules,
                imports=names, bindings=bindings, relocations=relocations,
                procparam=procparam, tls=[tls_addr, tls_file, tls_mem, tls_align],
                capabilities=capabilities)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('boot', type=Path)
    args = parser.parse_args()
    try:
        manifest = inspect_boot(args.boot)
    except (OSError, ValueError, struct.error) as exc:
        parser.exit(1, f'invalid linked image: {exc}\n')
    print(json.dumps(manifest, indent=2))


if __name__ == '__main__':
    main()
