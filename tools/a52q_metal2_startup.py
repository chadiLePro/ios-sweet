"""Correct the built HotMetal2 without rebuilding it (host only). NativeBridgeMetalFrontend.mm has the same for the next build.

Metal calls -initLimits once on the device it registers. HotMetal2's is a bare `ret`, so every limit stays 0. This puts a
small routine in the zero padding that ends __TEXT and points the method there. The routine
  - sets _MTLDevice's 2D texture limits (self + 8 + 0x84 and 0x88 on iOS 16.7.x) to 16384, the A618's
    maxImageDimension2D. Photos scales its first image to them and stops on an assertion when they are 0;
  - adds -[NBLibrary externFunctionNames] with class_addMethod. mediaserverd sends it and aborted on it, about
    100 times in trial 8. V89r30 had added the method to the class's static list instead. That never worked: its selector
    reference lay outside __objc_selrefs, so the runtime never made it the registered selector.
  - adds -[NBFunction returnType] returning nil (unknown). Core Image asks for it and mediaserverd aborted on that in
    trial 10; it handles nil (asks nil for its dataType, 0).
Only the method's code offset, the padding and the ad hoc signature's hashes of those pages change.
"""
import hashlib
import struct
import sys
from pathlib import Path

INPUT = '5fa26028034848baba348edf71a51b8742572019968a24da82c2496d5c8fa614'
OUTPUT = '77ca4f7cbb94c641ec8a14833f34af2a7952d1544c28a0a0a48a9bb9b2b5d306'
ENTRY, OLD_IMP = 0xf5f758, 0x1403c              # NBDeviceMethods' list entry of initLimits, and its `ret`
SELREF, SELNAME = 0x13232c0, 0x10eeaf2          # "initLimits"
SEL_REGISTER_NAME, CLASS_ADD_METHOD = 0xf5c180, 0xf5b778        # __stubs
GET_CLASS = 0xf5bcc4
NB_LIBRARY = 0x1324578
EMPTY_ARRAY = 0x8610                            # -[NBFunction stageInputAttributes]: returns the constant empty array
PADDING, PADDING_END = 0x12cf94c, 0x12d0000     # zeros after __eh_frame
MAX_2D = 16384


def adrp_add(at, reg, target):
    pages = (target >> 12) - (at >> 12)
    return [0x90000000 | (pages & 3) << 29 | (pages >> 2 & 0x7ffff) << 5 | reg,
            0x91000000 | (target & 0xfff) << 10 | reg << 5 | reg]


def routine(at, name, types):
    code = [0xa9bf7bfd, 0x910003fd,                             # stp x29, x30, [sp, #-16]!; mov x29, sp
            0x52800008 | MAX_2D << 5, 0x2911a008]               # mov w8, #MAX_2D; stp w8, w8, [x0, #0x8c]
    here = lambda: at + 4 * len(code)
    call = lambda target: 0x94000000 | (target - here()) >> 2 & 0x3ffffff
    code += adrp_add(here(), 0, name)
    code.append(call(SEL_REGISTER_NAME))
    code.append(0xaa0003e1)                                     # mov x1, x0
    for reg, target in ((0, NB_LIBRARY), (2, EMPTY_ARRAY), (3, types)):
        code += adrp_add(here(), reg, target)
    code.append(call(CLASS_ADD_METHOD))
    names = name + 28                                           # NBFunction, returnType, @16@0:8
    code += [0xf81f0ff3]                                        # str x19, [sp, #-16]!
    code += adrp_add(here(), 0, names)
    code.append(call(GET_CLASS))
    code.append(0xaa0003f3)                                     # mov x19, x0
    code += adrp_add(here(), 0, names + 11)
    code.append(call(SEL_REGISTER_NAME))
    code += [0xaa0003e1, 0xaa1303e0]                            # mov x1, x0; mov x0, x19
    code += adrp_add(here(), 2, at - 8)
    code += adrp_add(here(), 3, types)
    code.append(call(CLASS_ADD_METHOD))
    code += [0xf84107f3,                                        # ldr x19, [sp], #16
             0xa8c17bfd, 0xd65f03c0]                            # ldp x29, x30, [sp], #16; ret
    return struct.pack(f'<{len(code)}I', *code)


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


def patch(source):
    if hashlib.sha256(source).hexdigest() != INPUT:
        raise ValueError('not the reviewed HotMetal2')
    data = bytearray(source)
    word = lambda at: struct.unpack_from('<I', data, at)[0]
    sel, _, imp = struct.unpack_from('<iii', data, ENTRY)
    if (ENTRY + sel != SELREF or struct.unpack_from('<Q', data, SELREF)[0] & 0xfffffffff != SELNAME or
            data[SELNAME:SELNAME + 11] != b'initLimits\0' or ENTRY + 8 + imp != OLD_IMP or word(OLD_IMP) != 0xd65f03c0):
        raise ValueError('unexpected initLimits')
    if (word(EMPTY_ARRAY) & 0x9f00001f != 0x90000000 or word(EMPTY_ARRAY + 4) & 0xffc003ff != 0xf9400000 or
            word(EMPTY_ARRAY + 8) != 0xd65f03c0):
        raise ValueError('unexpected code at the borrowed method')
    strings = b'externFunctionNames\0@16@0:8\0NBFunction\0returnType\0'
    name = (PADDING + 15) & ~15
    at = ((name + len(strings) + 15) & ~15) + 16                # the 8 bytes before it: mov x0, #0; ret
    code = routine(at, name, name + 20)
    if any(data[PADDING:PADDING_END]) or at + len(code) > PADDING_END:
        raise ValueError('padding in use')
    data[name:name + len(strings)] = strings
    data[at - 8:at] = struct.pack('<2I', 0xd2800000, 0xd65f03c0)
    data[at:at + len(code)] = code
    struct.pack_into('<i', data, ENTRY + 8, at - (ENTRY + 8))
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
    result = patch(Path(sys.argv[1]).read_bytes())
    Path(sys.argv[2]).write_bytes(result)
    print('sha256', hashlib.sha256(result).hexdigest(), 'cdhash', cdhash(result))
