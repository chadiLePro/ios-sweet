"""HFSX add tool: grow a small mkfs.hfsplus volume, then ask fsck.hfsplus and an independent reader."""
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from a52q_hfs_add import Editor, Volume

MKFS, FSCK = shutil.which('mkfs.hfsplus'), shutil.which('fsck.hfsplus')


def paths(volume):
    out, stack = {}, [(2, '')]
    while stack:
        cnid, where = stack.pop()
        for key in volume.children(cnid):
            data = volume.records[key]
            path = where + '/' + key[6:].decode('utf-16-be')
            if struct.unpack_from('>h', data)[0] == 1:
                out[path] = None
                stack.append((struct.unpack_from('>I', data, 8)[0], path))
            else:
                out[path] = volume.content(path)
    return out


@unittest.skipUnless(MKFS and FSCK, 'hfsprogs not installed')
class HfsAdd(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.image = Path(self.dir.name) / 'a.img'
        with self.image.open('wb') as f:
            f.truncate(64 << 20)
        subprocess.run([MKFS, '-s', '-v', 'T', '-b', '4096', '-n', 'c=8192', str(self.image)], check=True, capture_output=True)

    def fsck(self, image=None):
        r = subprocess.run([FSCK, '-n', '-f', str(image or self.image)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotIn('repair', (r.stdout + r.stderr).lower())

    def seed(self):
        """mkfs leaves only the root folder, so the first two entries are made from it."""
        e = Editor(self.image)
        root = e.ids[2]
        record = bytearray(e.records[root])
        struct.pack_into('>HI', record, 2, 0x10, 0)
        struct.pack_into('>I', record, 84, 0)
        e.insert(2, 'd', record)
        file = bytearray(248)
        struct.pack_into('>hH', file, 0, 2, 2)
        file[12:32] = record[12:32]
        file[88:168] = e.store(5, [b'hello'])
        struct.pack_into('>IIBBHI', file, 32, 0, 0, 0, 0, 0o100644, 1)
        e.insert(2, 'f', file)
        return e

    def test_many_entries_survive_fsck_and_read_back(self):
        e = self.seed()
        rnd = random.Random(1)
        want = {'/d': None, '/f': b'hello'}
        names = ['a', 'B', 'é', '日本', 'Z' * 200, '~', '.x', '😀', 'Ａ'] + [f'n{i}' for i in range(900)]
        rnd.shuffle(names)
        for i, name in enumerate(names):
            where = '/d' if i % 3 else rnd.choice([p for p, v in want.items() if v is None])
            if where + '/' + name in want:
                continue
            if i % 4 == 0:
                e.folder(where + '/' + name, 33, 33, 0o755, '/d')
                want[where + '/' + name] = None
            else:
                want[where + '/' + name] = rnd.randbytes(rnd.choice([0, 1, 4096, 4097, 20000]))
                e.file(where + '/' + name, want[where + '/' + name], 501, 501, 0o644, '/f')
        e.replace('/f', b'other content')
        want['/f'] = b'other content'
        e.finish(grow_blocks=1024)
        self.fsck()
        v = Volume(self.image)
        self.assertEqual(paths(v), want)
        # a second edit of the result, and a tree copied to another volume
        other = Path(self.dir.name) / 'b.img'
        shutil.copyfile(self.image, other)
        e = Editor(other)
        e.folder('/copy', 0, 0, 0o755, '/d') if False else e.folder('/d/copy', 0, 0, 0o755, '/d')
        folders, files, _ = e.copy_tree(v, '/d', '/d/copy')
        e.finish()
        self.fsck(other)
        got = paths(Volume(other))
        below = {p[2:]: c for p, c in want.items() if p.startswith('/d/')}
        self.assertEqual({p[len('/d/copy'):]: c for p, c in got.items() if p.startswith('/d/copy/')}, below)
        self.assertEqual((folders, files), (sum(c is None for c in below.values()), sum(c is not None for c in below.values())))

    def test_refusals(self):
        e = self.seed()
        with self.assertRaises(ValueError):
            e.file('/d/x', b'1', 0, 0, 0o644, '/f'), e.file('/d/x', b'1', 0, 0, 0o644, '/f')
        with self.assertRaises(ValueError):
            e.replace('/f', bytes(5000))
        with self.assertRaises(ValueError):
            e.allocate(1 << 20)
        with self.image.open('r+b') as f:       # a journaled volume is refused
            f.seek(1028)
            f.write(struct.pack('>I', 0x80002100))
        with self.assertRaises(ValueError):
            Volume(self.image)


if __name__ == '__main__':
    unittest.main()
