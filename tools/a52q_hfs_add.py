#!/usr/bin/env python3
"""Add files and folders to a clean, non-journaled HFSX image (host only).

The A52 /var image can so far only be edited in place. This copies whole trees
from other HFSX images (raw catalog records: owner, mode, dates and names stay
as they are), makes folders and files, and replaces the content of files. The
catalog B-tree is rebuilt from its sorted leaf records; allocation bitmap, both
volume headers, valences and folder counts follow. Existing file data never
moves. No journal, extended attributes, hard links or resource forks: such a
source entry is refused. Check the result with fsck_hfs before using it.
"""
import hashlib
import struct

FOLDER, FILE, FOLDER_THREAD, FILE_THREAD = 1, 2, 3, 4
HAS_FOLDER_COUNT = 0x10


class Volume:
    def __init__(self, path, writable=False, dirty=False):
        """dirty: read a volume that was in use when the phone was reset (never writable)."""
        self.f = open(path, 'r+b' if writable else 'rb')
        self.f.seek(1024)
        self.vh = bytearray(self.f.read(512))
        sig, version, attributes = struct.unpack_from('>2sHI', self.vh)
        if (sig, version) != (b'HX', 5) or attributes & 0x2000 or not (attributes & 0x100 or dirty and not writable):
            raise ValueError('need a clean, non-journaled HFSX volume')
        self.bs, self.total = struct.unpack_from('>II', self.vh, 40)
        self.overflow = {}
        for key, data in self.leaves(self.read_fork(self.fork(self.vh, 192), 3)):
            kind, cnid, start = struct.unpack_from('>BxII', key)
            extents = [e for e in struct.iter_unpack('>II', data[:64]) if e[1]]
            self.overflow.setdefault((cnid, kind), []).append((start, extents))
        self.catalog_fork = self.fork(self.vh, 272)
        self.catalog = self.read_fork(self.catalog_fork, 4)
        self.head = struct.unpack_from('>HIIIIHHIIHIBBI', self.catalog, 14)
        if self.head[5] != 8192 or self.head[12] != 0xbc or struct.unpack_from('>I', self.catalog)[0]:
            raise ValueError('unexpected catalog B-tree format')
        self.records = {key: bytearray(data) for key, data in self.leaves(self.catalog)}
        self.ids = {}
        for key, data in self.records.items():
            if struct.unpack_from('>h', data)[0] in (FOLDER, FILE):
                self.ids[struct.unpack_from('>I', data, 8)[0]] = key

    @staticmethod
    def fork(buf, off):
        size, _, blocks = struct.unpack_from('>QII', buf, off)
        return size, blocks, [e for e in struct.iter_unpack('>II', bytes(buf[off + 16:off + 80])) if e[1]]

    def extents(self, fork, cnid, kind=0):
        out = list(fork[2])
        for start, more in sorted(self.overflow.get((cnid, kind), [])):
            if start != sum(n for _, n in out):
                raise ValueError('extent overflow gap')
            out += more
        if sum(n for _, n in out) != fork[1]:
            raise ValueError('fork extents incomplete')
        return out

    def chunks(self, fork, cnid):
        left = fork[0]
        for start, count in self.extents(fork, cnid):
            self.f.seek(start * self.bs)
            n = min(left, count * self.bs)
            while n:
                data = self.f.read(min(n, 4 << 20))
                if not data:
                    raise ValueError('short read')
                n -= len(data)
                left -= len(data)
                yield data
        if left:
            raise ValueError('fork shorter than its size')

    def read_fork(self, fork, cnid):
        return b''.join(self.chunks(fork, cnid)) if cnid != 3 else self._plain(fork)

    def _plain(self, fork):
        out = b''
        for start, count in fork[2]:
            self.f.seek(start * self.bs)
            out += self.f.read(count * self.bs)
        return out[:fork[0]]

    @staticmethod
    def leaves(tree):
        node, = struct.unpack_from('>I', tree, 24)
        size, = struct.unpack_from('>H', tree, 32)
        while node:
            n = tree[node * size:(node + 1) * size]
            nxt, _, kind, _, count = struct.unpack_from('>IIbBH', n)
            if kind != -1:
                raise ValueError('leaf chain leads to another node kind')
            offsets = struct.unpack_from(f'>{count + 1}H', n, size - 2 * (count + 1))[::-1]
            for a, b in zip(offsets, offsets[1:]):
                klen, = struct.unpack_from('>H', n, a)
                data = a + 2 + klen + (klen & 1)
                yield bytes(n[a + 2:a + 2 + klen]), bytes(n[data:b])
            node = nxt

    # ---- names
    @staticmethod
    def key(parent, name=''):
        raw = name.encode('utf-16-be')
        return struct.pack('>IH', parent, len(raw) // 2) + raw

    def lookup(self, path):
        parent, key = 2, None
        for part in path.strip('/').split('/'):
            key = self.key(parent, part)
            if key not in self.records:
                return None
            parent, = struct.unpack_from('>I', self.records[key], 8)
        return key

    def children(self, cnid):
        if not hasattr(self, '_children'):
            self._children = {}
            for key, data in self.records.items():
                if struct.unpack_from('>h', data)[0] in (FOLDER, FILE):
                    self._children.setdefault(struct.unpack_from('>I', key)[0], []).append(key)
        return self._children.get(cnid, [])

    def content(self, path):
        data = self.records[self.lookup(path)]
        return self.read_fork(self.fork(data, 88), struct.unpack_from('>I', data, 8)[0])

    def manifest(self, top):
        """What a folder holds: counts and one hash over path, kind, owner, mode and content of every entry."""
        rows, folders, files, size = [], 0, 0, 0
        stack = [(struct.unpack_from('>I', self.records[self.lookup(top)], 8)[0], '')]
        while stack:
            parent, where = stack.pop()
            for key in self.children(parent):
                data, path = self.records[key], where + '/' + key[6:].decode('utf-16-be')
                cnid, = struct.unpack_from('>I', data, 8)
                uid, gid, _, _, mode = struct.unpack_from('>IIBBH', data, 32)
                digest = '-'
                if struct.unpack_from('>h', data)[0] == FOLDER:
                    folders += 1
                    stack.append((cnid, path))
                else:
                    fork, h = self.fork(data, 88), hashlib.sha256()
                    for chunk in self.chunks(fork, cnid):
                        h.update(chunk)
                    files, size, digest = files + 1, size + fork[0], h.hexdigest()
                rows.append(f'{path}\0{uid}:{gid}:{mode:o}\0{digest}\n'.encode())
        return dict(folders=folders, files=files, bytes=size, manifest_sha256=hashlib.sha256(b''.join(sorted(rows))).hexdigest())


class Editor(Volume):
    def __init__(self, path):
        super().__init__(path, writable=True)
        self.next_id, = struct.unpack_from('>I', self.vh, 64)
        self.bitmap_fork = self.fork(self.vh, 112)
        self.bitmap = bytearray(self.read_fork(self.bitmap_fork, 6))
        self.cursor = 0
        self.free, = struct.unpack_from('>I', self.vh, 48)
        if self.free != self.count_free():
            raise ValueError('free block count differs from the bitmap')
        self.log = []

    def count_free(self):
        used = int.from_bytes(self.bitmap[:self.total // 8], 'big').bit_count()
        used += sum(self.used(b) for b in range(self.total // 8 * 8, self.total))
        return self.total - used

    def used(self, b):
        return self.bitmap[b >> 3] >> (7 - (b & 7)) & 1

    def allocate(self, count):
        """First contiguous free run (whole bytes of the bitmap are skipped quickly)."""
        b, run = self.cursor, 0
        while b < self.total:
            if not b & 7 and self.bitmap[b >> 3] == 0xff:
                b, run = b + 8, 0
                continue
            run = 0 if self.used(b) else run + 1
            b += 1
            if run == count:
                start = b - count
                for i in range(start, b):
                    self.bitmap[i >> 3] |= 0x80 >> (i & 7)
                self.free -= count
                if count <= 64:
                    self.cursor = b
                return start
        if self.cursor:
            self.cursor = 0
            return self.allocate(count)
        raise ValueError('no contiguous free space')

    def store(self, size, chunks):
        """Write new file data; returns the 80-byte fork record."""
        blocks = -(-size // self.bs)
        start = self.allocate(blocks) if blocks else 0
        self.f.seek(start * self.bs)
        done = 0
        for data in chunks:
            self.f.write(data)
            done += len(data)
        if done != size:
            raise ValueError('source size changed')
        self.f.write(bytes(blocks * self.bs - size))
        return struct.pack('>QII', size, 0, blocks) + struct.pack('>II', start, blocks).ljust(64, b'\0')

    def parent_changed(self, parent, folder):
        data = self.records[self.ids[parent]]
        struct.pack_into('>I', data, 4, struct.unpack_from('>I', data, 4)[0] + 1)
        if folder and struct.unpack_from('>H', data, 2)[0] & HAS_FOLDER_COUNT:
            struct.pack_into('>I', data, 84, struct.unpack_from('>I', data, 84)[0] + 1)

    def insert(self, parent, name, record):
        kind, = struct.unpack_from('>h', record)
        key = self.key(parent, name)
        if key in self.records:
            raise ValueError('name exists: ' + name)
        cnid, self.next_id = self.next_id, self.next_id + 1
        record = bytearray(record)
        struct.pack_into('>I', record, 8, cnid)
        self.records[key], self.ids[cnid] = record, key
        self.records[self.key(cnid)] = bytearray(struct.pack('>hhI', FOLDER_THREAD if kind == FOLDER else FILE_THREAD, 0, parent) + key[4:])
        self.parent_changed(parent, kind == FOLDER)
        return cnid

    def folder(self, path, uid, gid, mode, like):
        """New folder, dates from an existing one."""
        up, name = path.strip('/').rsplit('/', 1)
        parent, = struct.unpack_from('>I', self.records[self.lookup(up)], 8)
        record = bytearray(self.records[self.lookup(like)])
        struct.pack_into('>HI', record, 2, HAS_FOLDER_COUNT, 0)
        struct.pack_into('>IIBBHI', record, 32, uid, gid, 0, 0, 0o40000 | mode, 0)
        record[48:88] = bytes(40)
        self.insert(parent, name, record)
        self.log.append('folder ' + path)

    def file(self, path, data, uid, gid, mode, like):
        up, name = path.strip('/').rsplit('/', 1)
        parent, = struct.unpack_from('>I', self.records[self.lookup(up)], 8)
        record = bytearray(self.records[self.lookup(like)])
        struct.pack_into('>HI', record, 2, 2, 0)
        struct.pack_into('>IIBBHI', record, 32, uid, gid, 0, 0, 0o100000 | mode, 1)
        record[48:88] = bytes(40)
        record[88:248] = self.store(len(data), [data]) + bytes(80)
        self.insert(parent, name, record)
        self.log.append('file ' + path)

    def replace(self, path, data):
        """New content in the blocks a file already has."""
        record = self.records[self.lookup(path)]
        fork = self.fork(record, 88)
        if fork[1] != 1 or not 0 < len(data) <= self.bs:
            raise ValueError('only one-block files are edited in place')
        self.f.seek(fork[2][0][0] * self.bs)
        self.f.write(data.ljust(self.bs, b'\0'))
        struct.pack_into('>Q', record, 88, len(data))
        self.log.append('edit ' + path)

    def copy_tree(self, source, src, dst, accept=lambda path, data: True):
        """Copy the entries of folder src (another Volume) into the existing folder dst.
        Folders are merged, existing files are kept. Returns (folders, files, bytes)."""
        def cid(volume, key):
            return struct.unpack_from('>I', volume.records[key], 8)[0]
        count = [0, 0, 0]
        stack = [(cid(source, source.lookup(src)), cid(self, self.lookup(dst)), dst)]
        while stack:
            old, new, where = stack.pop()
            for key in sorted(source.children(old)):
                name = key[6:].decode('utf-16-be')
                record = source.records[key]
                kind, flags = struct.unpack_from('>hH', record)
                path, have = where + '/' + name, self.records.get(self.key(new, name))
                if kind == FOLDER:
                    if have is None:
                        fresh = bytearray(record)
                        struct.pack_into('>HI', fresh, 2, HAS_FOLDER_COUNT, 0)
                        struct.pack_into('>I', fresh, 84, 0)
                        target = self.insert(new, name, fresh)
                        count[0] += 1
                    elif struct.unpack_from('>h', have)[0] != FOLDER:
                        raise ValueError('file in the way: ' + path)
                    else:
                        target, = struct.unpack_from('>I', have, 8)
                    stack.append((cid(source, key), target, path))
                    continue
                if have is not None:
                    continue
                if record[48:56] == b'hlnkhfs+' or struct.unpack_from('>Q', record, 168)[0] or flags & 0x24:
                    raise ValueError('hard link, resource fork, ACL or link chain: ' + path)
                fork = source.fork(record, 88)
                if fork[0] <= 1 << 20 and not accept(path, source.read_fork(fork, cid(source, key))):
                    continue
                fresh = bytearray(record)
                struct.pack_into('>H', fresh, 2, 2)
                fresh[88:248] = self.store(fork[0], source.chunks(fork, cid(source, key))) + bytes(80)
                self.insert(new, name, fresh)
                count[1] += 1
                count[2] += fork[0]
        self.log.append(f'copied {count[0]} folders, {count[1]} files, {count[2]} bytes into {dst}')
        return tuple(count)

    def finish(self, grow_blocks=0):
        """Rebuild the catalog tree and write all metadata."""
        size, blocks, extents = self.catalog_fork
        extents = self.extents(self.catalog_fork, 4)
        if (4, 0) in self.overflow or len(extents) + bool(grow_blocks) > 8:
            raise ValueError('catalog uses the extents file')
        if grow_blocks:
            if grow_blocks * self.bs % 8192:
                raise ValueError('catalog must grow by whole nodes')
            extents.append((self.allocate(grow_blocks), grow_blocks))
            blocks += grow_blocks
            size += grow_blocks * self.bs
        node, total = 8192, size // 8192
        if total > 8 * (node - 14 - 106 - 128 - 8):
            raise ValueError('catalog needs map nodes')
        nodes = [None]

        def build(items, kind, height):
            """Fill nodes to 90 % so the first inserts on the phone do not split all of them."""
            groups, room = [], 0
            for key, data in items:
                entry = struct.pack('>H', len(key)) + key + (b'\0' if len(key) & 1 else b'') + data
                entry += b'\0' if len(entry) & 1 else b''
                if not groups or room + len(entry) + 2 > (node - 16) * 9 // 10:
                    groups.append((key, []))
                    room = 0
                groups[-1][1].append(entry)
                room += len(entry) + 2
            first = len(nodes)
            for i, (_, entries) in enumerate(groups):
                buf, offsets = bytearray(node), []
                last = i == len(groups) - 1
                struct.pack_into('>IIbBH', buf, 0, 0 if last else first + i + 1, first + i - 1 if i else 0, kind, height, len(entries))
                at = 14
                for entry in entries:
                    offsets.append(at)
                    buf[at:at + len(entry)] = entry
                    at += len(entry)
                offsets.append(at)
                for n, off in enumerate(offsets):
                    struct.pack_into('>H', buf, node - 2 * (n + 1), off)
                nodes.append(bytes(buf))
            return first, [(key, struct.pack('>I', first + i)) for i, (key, _) in enumerate(groups)]

        order = lambda key: (key[:4], key[6:])      # parent, then UTF-16 code units (binary compare)
        level = [(k, bytes(self.records[k])) for k in sorted(self.records, key=order)]
        count, (first_leaf, level), depth = len(level), build(level, -1, 1), 1
        last_leaf = len(nodes) - 1
        while len(level) > 1:
            depth += 1
            _, level = build(level, 0, depth)
        root = len(nodes) - 1
        if len(nodes) > total:
            raise ValueError(f'catalog too small: {len(nodes)} of {total} nodes')
        head = bytearray(self.catalog[:node])
        struct.pack_into('>HIIIIHHII', head, 14, depth, root, count, first_leaf, last_leaf, node, self.head[6], total, total - len(nodes))
        head[248:node - 8] = bytes(node - 256)
        for i in range(len(nodes)):
            head[248 + (i >> 3)] |= 0x80 >> (i & 7)
        nodes[0] = bytes(head)
        tree = b''.join(nodes).ljust(size, b'\0')
        at = 0
        for start, n in extents:
            self.f.seek(start * self.bs)
            self.f.write(tree[at:at + n * self.bs])
            at += n * self.bs
        clump, = struct.unpack_from('>I', self.vh, 280)
        self.vh[272:352] = struct.pack('>QII', size, clump, blocks) + b''.join(struct.pack('>II', *e) for e in extents).ljust(64, b'\0')
        at = 0
        for start, n in self.extents(self.bitmap_fork, 6):
            self.f.seek(start * self.bs)
            self.f.write(self.bitmap[at:at + n * self.bs])
            at += n * self.bs
        kinds = [struct.unpack_from('>h', d)[0] for d in self.records.values()]
        if self.free != self.count_free():
            raise ValueError('free block count went wrong')
        struct.pack_into('>II', self.vh, 32, kinds.count(FILE), kinds.count(FOLDER) - 1)
        struct.pack_into('>I', self.vh, 48, self.free)
        struct.pack_into('>II', self.vh, 64, self.next_id, struct.unpack_from('>I', self.vh, 68)[0] + 1)
        for off in (1024, self.total * self.bs - 1024):
            self.f.seek(off)
            self.f.write(self.vh)
        self.f.close()
        self.log.append(f'catalog {count} records in {len(nodes)} of {total} nodes, depth {depth}; {self.free} blocks free')
        return self.log
