"""V89r28 page-address fix: source and object patch agree; other code is refused."""
import struct
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import a52q_local_relink as relink


def obj(code, names=('_f',)):
    """Smallest Mach-O object: one __text section and one symbol per name."""
    text = struct.pack(f'<{len(code)}I', *code)
    off = 32 + 152 + 24
    seg = struct.pack('<II16s4QIIII', 0x19, 152, b'', 0, len(text), off, len(text), 7, 7, 1, 0)
    sec = struct.pack('<16s16sQQ8I', b'__text', b'__TEXT', 0, len(text), off, 2, 0, 0, 0, 0, 0, 0)
    strings = b'\0' + b''.join(n.encode() + b'\0' for n in names)
    syms, at = b'', 1
    for n in names:
        syms += struct.pack('<IBBHQ', at, 0xf, 1, 0, 0)
        at += len(n) + 1
    st = off + len(text)
    return (struct.pack('<8I', 0xfeedfacf, 0x100000c, 0, 1, 2, 176, 0, 0) + seg + sec +
            struct.pack('<6I', 2, 24, st, len(names), st + len(syms), len(strings)) + text + syms + strings)


def ubfm(word, x):
    """LSL (immediate) / UBFIZ: the only forms used here."""
    bits = 64 if word >> 31 else 32
    immr, imms = word >> 16 & 63, word >> 10 & 63
    assert word >> 23 & 0xff == 0xa6 and imms < immr
    return (x & ((1 << (imms + 1)) - 1)) << (bits - immr) & ((1 << bits) - 1)


class LocalRelink(unittest.TestCase):
    def test_instruction_keeps_the_high_address_bits(self):
        flush = [f for f in relink.OBJECT_FIXES if f[0] == 'pmap.o']
        self.assertEqual(len(flush), 3)
        for _, _, _, old, new in flush:
            for pa in (0x1edb8c000, 0x106000000, 0x1fdefc000):
                self.assertEqual(ubfm(old[0], pa >> 14), pa & 0xffffffff)    # the panic's address
                self.assertEqual(ubfm(new[0], 0xdead << 32 | pa >> 14), pa)  # junk above 32 bits is ignored
            self.assertEqual(old[1:], new[1:])
            self.assertEqual(old[0] & 0x3ff, new[0] & 0x3ff)                 # same registers

    def test_patch_changes_one_word_and_refuses_other_code(self):
        _, _, _, old, new = relink.OBJECT_FIXES[0]
        d = obj((0xd503201f,) + old)
        out = relink.fix_object(d, '_f', 4, old, new)
        self.assertEqual((len(relink.cut_addresses(d)), relink.cut_addresses(out)), (1, []))
        self.assertEqual(out, d.replace(struct.pack('<I', old[0]), struct.pack('<I', new[0]), 1))
        for bad in (obj(new), obj(old, ('_g',)), obj(old, ('_f', '_f')), obj(old[:3])):
            with self.assertRaises(SystemExit):
                relink.fix_object(bad, '_f', 0, old, new)

    def test_surface_cap_is_384_mb_and_the_lock_waits(self):
        self.assertEqual([f[0] for f in relink.OBJECT_FIXES], ['pmap.o'] * 3)          # SweetSurface.cpp is compiled
        lock = relink.reviewed(ROOT, 'surface_lock').__globals__['LOCK']
        base = '#include "a52q_ui_bridge.h"\n#define ' + relink.SURFACE_FIX[0] + '\n' + lock
        out = relink.surface(ROOT)(base)
        self.assertEqual([out.count(s) for s in (*relink.SURFACE_FIX, 'a52q_gpu_read_lock(s->id')], [0, 1, 1])
        with self.assertRaises(SystemExit):
            relink.surface(ROOT)(out)
        text = (ROOT / 'xnu/a52q/software_ui.py').read_text(encoding='utf-8')
        self.assertEqual([text.count(s) for s in relink.SURFACE_FIX], [0, 1])

    def test_display_60_edits_each_place_once(self):
        edit = relink.reviewed(ROOT, 'display_60')
        text = ('extern "C" void a52q_kp(unsigned, int);\nswap\n\tcompose(rec);\n'
                'fb->fDirty = true; IOLockUnlock(fb->fLock);\n\t}\n\tsender->setTimeoutUS(SWEET_FB_VSYNC_US);\n#else\n'
                '\tsender->setTimeoutUS(SWEET_FB_VSYNC_US);\n'
                '\tIOLockLock(fShadowLock);\n\tuint64_t a52t0 = mach_absolute_time();\n\t/* V76: x */\n'
                '\t\tif (a52gpu < 0) bzero(fPrev, 1);\n'
                '\tif (!a52cover) {\n\t\t/* Logical (presented) display coordinates -> panel coordinates. */\n')
        out = edit(text)
        self.assertIn('\t} else {\n\t\ta52q_gpu_frame_cpu();\n\t\ta52q_gpu_settle();\n\t\tcompose(rec);\n\t}\n', out)  # wait, then the CPU copy
        self.assertIn('\tIOLockLock(fShadowLock);\n\ta52q_gpu_frame_owner(false);\n', out)
        self.assertIn('if (a52gpu == 2) { IOLockUnlock(fShadowLock); return false; }\n', out)
        self.assertEqual(out.count('setTimeoutUS(a52q_ui_next_tick_us(SWEET_FB_VSYNC_US));'), 1)
        self.assertEqual(out.count('setTimeoutUS(SWEET_FB_VSYNC_US);'), 1)             # the non-A52 branch
        for bad in (out, text.replace('compose(rec)', 'present(rec)')):
            with self.assertRaises(ValueError):
                edit(bad)

    def test_apply_has_the_same_fix_once(self):
        text = (ROOT / 'xnu/a52q/apply.py').read_text(encoding='utf-8')
        self.assertEqual(text.count(relink.SOURCE_FIX), 1)


if __name__ == '__main__':
    unittest.main()
