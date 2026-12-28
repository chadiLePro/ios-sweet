#!/usr/bin/env python3
"""Add -[NBLibrary externFunctionNames] to the built HotMetal2 without rebuilding it (host only).

mediaserverd (CMCapture, Core Image) sends that selector to every Metal library; HotMetal2 lacks it, so
mediaserverd dies on an unrecognised selector. NativeBridgeMetalFrontend.mm has the method for the next real
build. This gives the existing binary the same answer, an empty array:
  - a copy of NBLibrary's relative method list plus one entry, and the name, in the zero padding that ends __TEXT;
  - one selector reference in the 8-byte alignment gap between __objc_data and __data, linked into the page's
    chained fixups;
  - NBLibrary's class_ro points at the new list; the new entry's code is -[NBFunction stageInputAttributes]
    (returns the constant empty array and touches neither self nor _cmd);
  - the ad hoc signature's hashes of the changed pages.
Every other byte stays. Only the exact input is accepted.
"""
import hashlib
import struct
import sys
from pathlib import Path

INPUT = '5fa26028034848baba348edf71a51b8742572019968a24da82c2496d5c8fa614'
OUTPUT = 'bfabeb9b491858af1bafe43f5d783fcdd03f393d55b16c93dd3541bc39c57c61'
NAME = b'externFunctionNames\0'
RO, OLD_LIST, COUNT = 0x13209c8, 0xf5ff08, 22           # NBLibrary's class_ro and method list
EMPTY_ARRAY = 0x8610
TYPES_FROM = 17                                         # functionNames: "@16@0:8"
PADDING, PADDING_END = 0x12cf94c, 0x12d0000             # zeros after __eh_frame
SELREF, BEFORE = 0x1324c58, 0x1324c50                   # gap, and the fixup in front of it


def adrp_ldr_ret(data):
    """The borrowed method must be exactly: adrp x0; ldr x0,[x0,#n]; ret."""
    a, b, c = struct.unpack_from('<3I', data, EMPTY_ARRAY)
    return a & 0x9f00001f == 0x90000000 and b & 0xffc003ff == 0xf9400000 and c == 0xd65f03c0


def code_directory(data):
    ncmds, = struct.unpack_from('<I', data, 16)
    at = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == 0x1d:
            sig, = struct.unpack_from('<I', data, at + 8)
            break
        at += size
    magic, _, count, slot, off = struct.unpack_from('>5I', data, sig)
    cd = sig + off
    head = struct.unpack_from('>9I4B', data, cd)
    if (magic, slot, head[0], head[9], head[10], head[12]) != (0xfade0cc0, 0, 0xfade0c02, 32, 2, 12):
        raise ValueError('unexpected signature')
    return cd, head[1], cd + head[4], head[7], head[8]    # start, length, hashes, code slots, code limit


def cdhash(data):
    cd, length, *_ = code_directory(data)
    return hashlib.sha256(data[cd:cd + length]).hexdigest()[:40]


def add_method(source):
    if hashlib.sha256(source).hexdigest() != INPUT:
        raise ValueError('not the reviewed HotMetal2')
    data = bytearray(source)
    fix = lambda at: struct.unpack_from('<Q', data, at)[0]
    new_list = (PADDING + 7) & ~7
    name = new_list + 8 + 12 * (COUNT + 1)
    if any(data[PADDING:PADDING_END]) or name + len(NAME) > PADDING_END or fix(SELREF):
        raise ValueError('padding in use')
    if fix(RO + 32) & 0xfffffffff != OLD_LIST or struct.unpack_from('<II', data, OLD_LIST) != (0x8000000c, COUNT):
        raise ValueError('unexpected method list')
    if not adrp_ldr_ret(data):
        raise ValueError('unexpected code at the borrowed method')
    entries = []
    for i in range(COUNT):          # each field is an offset from itself
        at = OLD_LIST + 8 + 12 * i
        entries.append([at + 4 * k + v for k, v in enumerate(struct.unpack_from('<iii', data, at))])
    entries.append([SELREF, entries[TYPES_FROM][1], EMPTY_ARRAY])
    struct.pack_into('<II', data, new_list, 0x8000000c, len(entries))
    for i, entry in enumerate(entries):
        at = new_list + 8 + 12 * i
        struct.pack_into('<iii', data, at, *(v - (at + 4 * k) for k, v in enumerate(entry)))
    data[name:name + len(NAME)] = NAME
    # chained fixups (DYLD_CHAINED_PTR_64_OFFSET): bits 0-35 target, 51-62 distance to the next in 4-byte steps
    before = fix(BEFORE)
    distance = before >> 51 & 0xfff
    gap = (SELREF - BEFORE) // 4
    if before >> 63 or distance <= gap:
        raise ValueError('unexpected fixup chain')
    struct.pack_into('<Q', data, BEFORE, before & ~(0xfff << 51) | gap << 51)
    struct.pack_into('<Q', data, SELREF, (distance - gap) << 51 | name)
    struct.pack_into('<Q', data, RO + 32, fix(RO + 32) & ~0xfffffffff | new_list)
    _, _, hashes, slots, limit = code_directory(data)
    for page in range(slots):
        a, b = page * 4096, min((page + 1) * 4096, limit)
        old, new = hashlib.sha256(source[a:b]).digest(), hashlib.sha256(data[a:b]).digest()
        if source[hashes + 32 * page:hashes + 32 * page + 32] != old:
            raise ValueError('input signature does not match its pages')
        data[hashes + 32 * page:hashes + 32 * page + 32] = new
    if hashlib.sha256(data).hexdigest() != OUTPUT:
        raise ValueError('result differs from the reviewed one')
    return bytes(data)


if __name__ == '__main__':
    result = add_method(Path(sys.argv[1]).read_bytes())
    Path(sys.argv[2]).write_bytes(result)
    print('sha256', hashlib.sha256(result).hexdigest(), 'cdhash', cdhash(result))
