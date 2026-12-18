#!/usr/bin/env python3
"""Build the AOT compiler's input from a runtime dump (bb-probe BB_AOT_DUMP=<dir>).

The dump holds the image as the port runs it: relocated, with the port's code patches, and the thunk arena the patches jump
to. The compiler needs an image that does not depend on where it is mapped (bbr_image_base is set at run time; the phone
maps the image at 0x400000 or elsewhere, the PC at 0xb00000). So every relocated slot gets its unrelocated bytes back from
boot-linked.bin; what remains different are the port's patches, which use rel32 jumps and the immediate pool next to the
thunks (probe.c emit_mov_imm64) and are position-independent too. The thunk allocations become extra executable segments at their fixed offsets from the image.
Pointer pools are non-executable data, zeroed in the compiler input and populated by the live loader.

Output: a BBPROBE5 file with the same header, imports and relocations as boot-linked.bin, the patched flat image, and
the extra segment. Also <out>.json with the hashes and the layout. See docs/AOT_RUNTIME_PLAN.md (1.4, 1.9).
"""
import argparse
import hashlib
import json
import re
import struct
import subprocess
import tempfile
from pathlib import Path


def parse_boot(data):
    if data[:8] != b'BBPROBE5':
        raise SystemExit('not a BBPROBE5 boot-linked image')
    pos = 8
    def u64():
        nonlocal pos
        v, = struct.unpack_from('<Q', data, pos)
        pos += 8
        return v
    size, entry, ns, nr, ni, caps = (u64() for _ in range(6))
    procparam, tls0, tls1, tls2, tls3, mc = (u64() for _ in range(6))
    mods_at = pos
    pos += mc * 56
    nb = u64()
    pos += nb * 24
    seg_at = pos
    segments = [struct.unpack_from('<3Q', data, seg_at + 24 * i) for i in range(ns)]
    pos = seg_at + 24 * ns
    imports_at = pos
    pos += ni * 128
    relocs_at = pos
    relocs = [struct.unpack_from('<4Q', data, relocs_at + 32 * i) for i in range(nr)]
    pos += nr * 32
    image_at = pos
    if image_at + size != len(data):
        raise SystemExit('boot file size does not match its header')
    return dict(size=size, entry=entry, ns=ns, nr=nr, ni=ni, seg_at=seg_at, image_at=image_at,
                segments=segments, relocs=relocs)


def parse_inputs(path):
    info = dict(segments=[], varying=[], entries=[], thunk=[], pool=[])
    for line in path.read_text().splitlines():
        key, *rest = line.split()
        if key == 'segment':
            info['segments'].append(tuple(int(x, 0) for x in rest))
        elif key == 'varying':
            info['varying'].append(tuple(int(x, 0) for x in rest))
        elif key in ('thunk', 'pool'):
            info[key].append(tuple(int(x, 0) for x in rest))
        elif key == 'entry':
            info['entries'].append(int(rest[0], 0))
        elif key in ('image_base', 'image_size', 'entry', 'arena_base', 'arena_used', 'thunk_placed_by_search'):
            info[key] = int(rest[0], 0)
    return info


def patch_entries(image, patched, segments):
    """Entry points in the port's patches inside the image (code caves, redirected sites): the start of every patched
    range of 5 bytes or more (a jmp rel32 or longer) and every direct branch target in it, from objdump. The 1-4 byte
    ranges are value edits (the resolution patch)."""
    code = [(a, a + n) for a, n, f in segments if f & 1]
    def in_code(x):
        return any(lo <= x < hi for lo, hi in code)
    # one block per cave: ranges less than 16 bytes apart are one stretch of code (the diff splits it where a new byte
    # happens to equal the old one, and a disassembly from such a split would start inside an instruction)
    merged = []
    for off, n in sorted(patched):
        if merged and off - (merged[-1][0] + merged[-1][1]) < 16:
            merged[-1][1] = off + n - merged[-1][0]
        else:
            merged.append([off, n])
    out = set()
    with tempfile.TemporaryDirectory() as tmp:
        for off, n in merged:
            if n < 5 or not in_code(off):
                continue
            out.add(off)
            blob = Path(tmp) / 'r.bin'
            blob.write_bytes(bytes(image[off:off + n + 15]))
            text = subprocess.run(['objdump', '-D', '-b', 'binary', '-m', 'i386:x86-64', f'--adjust-vma={off:#x}', str(blob)],
                                  capture_output=True, text=True, check=True).stdout
            for line in text.splitlines():
                m = re.search(r'\t(j[a-z]+|call|loop[a-z]*)\s+(?:0x)?([0-9a-f]+)\s*(?:<|$)', line)
                if m:
                    t = int(m.group(2), 16)
                    if in_code(t):
                        out.add(t)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('boot', type=Path, help='boot-linked.bin the dump was made from')
    ap.add_argument('dump', type=Path, help='the BB_AOT_DUMP directory')
    ap.add_argument('out', type=Path, help='output BBPROBE5 file')
    a = ap.parse_args()

    boot = a.boot.read_bytes()
    b = parse_boot(boot)
    d = parse_inputs(a.dump / 'inputs.txt')
    image = bytearray((a.dump / 'image.bin').read_bytes())
    arena = (a.dump / 'arena.bin').read_bytes()

    if d['varying']:
        raise SystemExit(f"{len(d['varying'])} varying slots in the dump: generated code would differ from run to run")
    if d.get('thunk_placed_by_search'):
        raise SystemExit('the dump has thunks placed by search: their addresses are not fixed')
    if [s for s in d['segments']] != [tuple(s) for s in b['segments']]:
        raise SystemExit('the dump\'s segments differ from the boot file\'s: another executable?')
    if len(image) < b['size']:
        raise SystemExit('the dumped image is smaller than the boot image')
    del image[b['size']:]

    flat = boot[b['image_at']:]
    restored = 0
    for target, kind, value, addend in b['relocs']:
        if target + 8 <= len(image):
            image[target:target + 8] = flat[target:target + 8]
            restored += 1

    # Every other difference is a port patch: list the patched ranges (for the record and the runtime check).
    patched = []
    i = 0
    while i < len(image):
        if image[i] != flat[i]:
            j = i
            while j < len(image) and (image[j] != flat[j] or j - i < 16 and j + 1 < len(image) and image[j + 1] != flat[j + 1]):
                j += 1
            patched.append((i, j - i))
            i = j
        else:
            i += 1

    arena_off = d['arena_base'] - d['image_base']
    if d['arena_used'] and arena_off < len(image):
        raise SystemExit('the thunk arena overlaps the image')
    size = max(len(image), arena_off + d['arena_used']) if d['arena_used'] else len(image)
    size = (size + 0xfff) & ~0xfff
    image.extend(b'\0' * (size - len(image)))
    if d['arena_used']:
        image[arena_off:arena_off + d['arena_used']] = arena[:d['arena_used']]

    header = bytearray(boot[:b['image_at']])
    struct.pack_into('<Q', header, 8, size)
    segments = list(b['segments'])
    if d['arena_used']:
        # The arena contains both executable thunks and read-only pointer pools. The pools hold host
        # addresses that are different on every run, and must never be decoded or used for discovery.
        allocations = sorted([(a, n, 5) for a, n in d['thunk']] + [(a, n, 4) for a, n in d['pool']])
        if not allocations:
            raise SystemExit('the dump predates thunk/pool layout metadata; capture it again')
        next_address = arena_off
        for address, length, flags in allocations:
            if address != next_address or length <= 0 or address + length > arena_off + d['arena_used']:
                raise SystemExit('invalid or incomplete thunk/pool allocation layout')
            next_address = address + length
            if flags == 4:
                image[address:next_address] = bytes(length)
            segments.append((address, length, flags))
        if next_address != arena_off + d['arena_used']:
            raise SystemExit('incomplete thunk/pool allocation layout')
        if len(segments) > 64:
            raise SystemExit('too many segments')
        struct.pack_into('<Q', header, 8 + 8 * 2, len(segments))  # ns
    seg_bytes = b''.join(struct.pack('<3Q', *s) for s in segments)
    old_seg_end = b['seg_at'] + 24 * b['ns']
    header = header[:b['seg_at']] + seg_bytes + header[old_seg_end:]
    out = bytes(header) + bytes(image)
    a.out.write_bytes(out)

    code = hashlib.sha256()
    for addr, length, flags in segments:
        if flags & 1:
            code.update(struct.pack('<2Q', addr, length))
            code.update(image[addr:addr + length])
    meta = dict(boot=str(a.boot), boot_sha256=hashlib.sha256(boot).hexdigest(), dump=str(a.dump),
                image_size=size, arena_offset=arena_off if d['arena_used'] else None, arena_used=d['arena_used'],
                relocations_restored=restored, patched_ranges=[[hex(o), n] for o, n in patched],
                executable_thunks=d['thunk'], runtime_pointer_pools=d['pool'],
                code_sha256=code.hexdigest(), out_sha256=hashlib.sha256(out).hexdigest())
    Path(str(a.out) + '.json').write_text(json.dumps(meta, indent=1) + '\n')
    # entry points the compiler cannot find itself (the port's thunks and their branch targets, the patches' code caves
    # in the image and theirs): --extra-entries
    entries = sorted({e for e in d['entries'] if any(a <= e < a + n for a, n, flags in segments if flags & 1)}
                     | patch_entries(image, patched, segments))
    Path(str(a.out) + '.entries').write_text(''.join(f'{e:#x}\n' for e in entries))
    # code that does not keep the SysV callee-saved registers (a patch cave sets registers the instructions it replaced
    # set): the compiler reloads every register after a direct call into it (--abi-unsafe)
    unsafe = []
    for off, n in sorted(patched):
        if unsafe and off - unsafe[-1][1] < 16:
            unsafe[-1][1] = off + n
        else:
            unsafe.append([off, off + n])
    unsafe = [r for r in unsafe if r[1] - r[0] >= 5]
    if d['arena_used']:
        unsafe.append([arena_off, arena_off + d['arena_used']])
    Path(str(a.out) + '.unsafe').write_text(''.join(f'{lo:x} {hi:x}\n' for lo, hi in unsafe))
    print(f"{a.out}: image {size:#x} bytes, {restored} relocations restored, {len(patched)} patched ranges "
          f"({sum(n for _, n in patched)} bytes), thunk arena {d['arena_used']:#x} bytes at +{arena_off:#x}, "
          f"{len(entries)} extra entries")



if __name__ == '__main__':
    main()
