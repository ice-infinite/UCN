#!/usr/bin/env python3
"""Measure a linked Xtensa ELF without treating it as hardware or release evidence."""
import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

ELF_HEADER = struct.Struct('<16sHHIIIIIHHHHHH')
PROGRAM_HEADER = struct.Struct('<IIIIIIII')


def inspect_elf(image: bytes) -> dict:
    if len(image) < ELF_HEADER.size:
        raise ValueError('ELF header is truncated')
    (ident, file_type, machine, version, entry, table, _, _, header_size,
     program_size, count, _, _, _) = ELF_HEADER.unpack_from(image)
    if ident[:7] != b'\x7fELF\x01\x01\x01' or file_type != 2 or machine != 94 or version != 1:
        raise ValueError('expected a linked little-endian ELF32 Xtensa executable')
    if (header_size != ELF_HEADER.size or program_size != PROGRAM_HEADER.size or
            table < header_size or not count or count > (len(image) - table) // program_size):
        raise ValueError('invalid or truncated program-header table')
    segments = []
    for i in range(count):
        kind, offset, address, physical, files, memory, flags, align = PROGRAM_HEADER.unpack_from(
            image, table + i * program_size)
        if kind != 1:
            continue
        if (files > memory or offset > len(image) or files > len(image) - offset or
                address + memory > 1 << 32 or physical + memory > 1 << 32 or
                (align > 1 and (align & (align - 1) or (address - offset) % align))):
            raise ValueError(f'invalid PT_LOAD #{i}')
        if memory:
            segments.append(dict(index=i, address=f'0x{address:08x}', physical=f'0x{physical:08x}',
                                 offset=offset, file_bytes=files, mem_bytes=memory, flags=flags))
    if not any(s['flags'] & 1 and int(s['address'], 16) <= entry < int(s['address'], 16) + s['file_bytes']
               for s in segments):
        raise ValueError('entry is not backed by an executable load segment')
    return dict(scope='linked_elf_static_measurement_only', release_ready=False,
                elf_sha256=hashlib.sha256(image).hexdigest(), entry=f'0x{entry:08x}',
                load_file_bytes=sum(s['file_bytes'] for s in segments),
                writable_load_mem_bytes=sum(s['mem_bytes'] for s in segments if s['flags'] & 2),
                rwx_load_segments=sum(s['flags'] & 3 == 3 for s in segments), segments=segments)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', type=Path)
    parser.add_argument('--max-load-file-bytes', required=True, type=int)
    parser.add_argument('--max-writable-load-mem-bytes', required=True, type=int)
    args = parser.parse_args()
    try:
        if min(args.max_load_file_bytes, args.max_writable_load_mem_bytes) <= 0:
            raise ValueError('explicit positive artifact budgets are required')
        report = inspect_elf(args.elf.read_bytes())
        failed = []
        if report['rwx_load_segments']:
            failed.append('writable executable segment present; needs linker review')
        if report['load_file_bytes'] > args.max_load_file_bytes:
            failed.append('loadable file bytes exceeded')
        if report['writable_load_mem_bytes'] > args.max_writable_load_mem_bytes:
            failed.append('writable load memory exceeded')
        print(json.dumps({**report, 'static_gate_passed': not failed, 'findings': failed}, indent=2))
        return 2 if failed else 0
    except (OSError, ValueError) as error:
        print(f'UART_IMAGE_REJECTED {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
