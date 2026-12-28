#!/usr/bin/env python3
"""Validate replicated A52QDIAG v2 logs recovered from pstore.

A complete CRC32-valid copy is always preferred and used unmodified. Intact
copies must agree. Only when no copy is intact, three equal-length damaged
copies may be combined by a strict 2-of-3 byte vote. The result must match the
exact v2 record layout and the voted CRC32, and is labelled as recovered.
The input file is never changed.
CRC32 detects accidental corruption; this is not cryptographic attestation.
"""
import argparse
import json
from pathlib import Path
import re
import zlib

TEXT_FIELDS = ('stage image image_end dtb current_el sctlr mpidr midr mmfr0 pfr0 '
               'cntfrq ctr isar0 isar1 exception_slot esr elr far').split()
COPY_DIGIT = len(b'A52QDIAG v2 copy=')
# Reset damage seen on the phone was 6-8 bytes per copy. Refuse heavy damage.
MAX_DAMAGED_BYTES = 32


def recover_by_vote(data):
    """Return (body, fields, damage per copy) or raise ValueError."""
    layout = (b'A52QDIAG v2 copy=0\n' +
              b''.join(name.encode('ascii') + b'=0x([0-9a-f]{16})\n' for name in TEXT_FIELDS) +
              b'crc32=0x([0-9a-f]{16})\nA52QDIAG END\n')
    size = len(layout) + (len(TEXT_FIELDS) + 1) * (16 - len(b'([0-9a-f]{16})'))
    if len(data) != 3 * size:
        raise ValueError('three complete-length copies are required for a vote')
    copies = [bytearray(data[i * size:(i + 1) * size]) for i in range(3)]
    for i, copy in enumerate(copies):
        # The only byte that differs by design. A damaged index is not trusted.
        if copy[COPY_DIGIT] != ord('0') + i:
            raise ValueError('damaged or unexpected copy identifier')
        copy[COPY_DIGIT] = ord('0')
    voted = bytearray()
    for a, b, c in zip(*copies):
        if a != b and a != c and b != c:
            raise ValueError('all three copies differ at one byte; no majority')
        voted.append(a if a == b or a == c else b)
    damage = [sum(x != y for x, y in zip(copy, voted)) for copy in copies]
    if max(damage) > MAX_DAMAGED_BYTES:
        raise ValueError('too many damaged bytes for a vote')
    match = re.fullmatch(layout, bytes(voted))
    if not match:
        raise ValueError('voted record does not have the exact v2 layout')
    body = bytes(voted[voted.index(b'\n') + 1:voted.index(b'crc32=')])
    if zlib.crc32(body) != int(match.groups()[-1], 16):
        raise ValueError('voted record fails its CRC32')
    values = [int(v, 16) for v in match.groups()[:-1]]
    return body, dict(zip(TEXT_FIELDS, values)), damage


def decode_checked_console(data):
    pattern = (rb'A52QDIAG v2 copy=([0-2])\n'
               rb'((?:[a-z0-9_]+=0x[0-9a-f]{16}\n)+)'
               rb'crc32=0x([0-9a-f]{16})\nA52QDIAG END\n')
    valid = []
    for match in re.finditer(pattern, data, flags=re.MULTILINE):
        index, body, checksum = match.groups()
        if zlib.crc32(body) != int(checksum, 16):
            continue
        rows = [row.split(b'=', 1) for row in body.splitlines()]
        fields = {k.decode('ascii'): int(v, 16) for k, v in rows}
        if len(rows) != len(fields) or set(fields) != set(TEXT_FIELDS):
            continue
        valid.append((int(index), body, fields))
    if not valid:
        try:
            _, fields, damage = recover_by_vote(data)
        except ValueError as exc:
            raise ValueError('no complete CRC32-valid v2 copy; do not trust the register values '
                             f'(vote refused: {exc})') from exc
        return {'format_version': 2, 'valid_copies': [], 'damaged_bytes_per_copy': damage,
                'integrity': 'RECOVERED by 2-of-3 byte vote; voted CRC32 verified; no copy was intact',
                'fields': fields}
    if len({i for i, _, _ in valid}) != len(valid):
        raise ValueError('duplicate copy identifiers; ambiguous console record')
    if len({body for _, body, _ in valid}) != 1:
        raise ValueError('CRC-valid copies disagree; refusing ambiguous diagnostic values')
    return {'format_version': 2, 'valid_copies': [i for i, _, _ in valid],
            'integrity': 'CRC32 verified; no bytes repaired', 'fields': valid[0][2]}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('console', type=Path)
    p.add_argument('--out', type=Path)
    a = p.parse_args()
    try:
        result = decode_checked_console(a.console.read_bytes())
    except (OSError, ValueError) as exc:
        p.exit(1, f'diagnostic rejected: {exc}\n')
    text = json.dumps(result, indent=2) + '\n'
    if a.out:
        a.out.write_text(text)
    print(text, end='')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
