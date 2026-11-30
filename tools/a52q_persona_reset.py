"""Reset one stale development persona entry on a preserved 4GiB HFSX copy.

Never operates on devices or the 16GiB root. Leaves allocation, catalog keys,
system personas, sessions and systembag unchanged. Apple usermanagerd must
generate the replacement persona; this tool does not invent an ID or type.
Run native fsck and independently compare changed bytes before packaging.
"""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import plistlib
import stat
import struct

SIZE = 4 << 30


def sha(data):
    return hashlib.sha256(data).hexdigest()


class Catalog:
    def __init__(self, stream):
        self.stream = stream
        stream.seek(1024)
        header = stream.read(512)
        if header[:2] != b'HX' or struct.unpack_from('>I', header, 40)[0] != 4096:
            raise ValueError('requires the captured non-journaled 4KiB-block HFSX volume')
        self.fork = header[272:352]
        data = self.read(self.fork)
        node_size = struct.unpack_from('>H', data, 32)[0]
        if node_size not in (4096, 8192, 16384, 32768):
            raise ValueError('unsupported catalog node size')
        self.entries = []
        self.folders = {}
        for start in range(0, len(data), node_size):
            node = data[start:start + node_size]
            if len(node) != node_size or node[8] != 255:
                continue
            count = struct.unpack_from('>H', node, 10)[0]
            if count * 2 + 14 >= node_size:
                raise ValueError('invalid catalog offset table')
            for i in range(count):
                offset = struct.unpack_from('>H', node, node_size - 2 * (i + 1))[0]
                length, parent, chars = struct.unpack_from('>HIH', node, offset)
                if length != 6 + chars * 2:
                    raise ValueError('invalid catalog key')
                name = node[offset + 8:offset + 8 + chars * 2].decode('utf-16be')
                record = (offset + 2 + length + 1) & ~1
                kind = struct.unpack_from('>H', node, record)[0]
                if kind not in (1, 2):
                    continue
                cnid = struct.unpack_from('>I', node, record + 8)[0]
                entry = dict(name=name, parent=parent, cnid=cnid, kind=kind)
                if kind == 1:
                    self.folders[cnid] = entry
                else:
                    entry.update(fork=node[record + 88:record + 168],
                                 resource_fork=node[record + 168:record + 248],
                                 logical_size_offset=start + record + 88)
                    entry['uid'], entry['gid'] = struct.unpack_from('>II', node, record + 32)
                    entry['mode'] = struct.unpack_from('>H', node, record + 42)[0]
                self.entries.append(entry)
        roots = [x for x in self.entries if x['cnid'] == 2 and x['name'] == 'A52IOSVar']
        if len(roots) != 1:
            raise ValueError('not the captured development /var volume')
        self.overflow = {}
        overflow = self.read(header[192:272])
        extent_node_size = struct.unpack_from('>H', overflow, 32)[0]
        if extent_node_size not in (4096, 8192, 16384, 32768):
            raise ValueError('unsupported overflow node size')
        for start in range(0, len(overflow), extent_node_size):
            node = overflow[start:start + extent_node_size]
            if len(node) != extent_node_size or node[8] != 255:
                continue
            count = struct.unpack_from('>H', node, 10)[0]
            if count * 2 + 14 >= extent_node_size:
                raise ValueError('invalid overflow offset table')
            for i in range(count):
                offset = struct.unpack_from('>H', node, extent_node_size - 2 * (i + 1))[0]
                if struct.unpack_from('>H', node, offset)[0] != 10:
                    raise ValueError('invalid overflow key')
                fork_type, reserved, cnid, logical = struct.unpack_from('>BBII', node, offset + 2)
                if reserved or fork_type not in (0, 255):
                    raise ValueError('invalid overflow fork type')
                extents = [struct.unpack_from('>II', node, offset + 12 + j * 8) for j in range(8)]
                self.overflow.setdefault((cnid, fork_type), []).append((logical, extents))

    def allocated(self, entry, fork_type):
        fork = entry['fork'] if fork_type == 0 else entry['resource_fork']
        extents = [struct.unpack_from('>II', fork, 16 + i * 8) for i in range(8)]
        covered = sum(count for _, count in extents)
        for logical, continuation in sorted(self.overflow.get((entry['cnid'], fork_type), [])):
            if logical != covered:
                raise ValueError('non-contiguous overflow extent chain')
            extents.extend(continuation)
            covered += sum(count for _, count in continuation)
        if covered != struct.unpack_from('>I', fork, 12)[0]:
            raise ValueError('incomplete file extent coverage')
        for block, blocks in extents:
            if blocks and (not block or (block + blocks) * 4096 > SIZE):
                raise ValueError('file extent outside volume')
        return extents

    def locations(self, fork, offset, length):
        size = struct.unpack_from('>Q', fork)[0]
        if offset < 0 or length < 0 or offset + length > size:
            raise ValueError('fork range outside logical data')
        logical = 0
        for i in range(8):
            block, blocks = struct.unpack_from('>II', fork, 16 + i * 8)
            capacity = blocks * 4096
            if block * 4096 + capacity > SIZE:
                raise ValueError('extent outside development /var')
            if length and logical <= offset < logical + capacity:
                count = min(length, logical + capacity - offset)
                yield block * 4096 + offset - logical, count
                offset += count
                length -= count
            logical += capacity
        if length:
            raise ValueError('overflow extents require a full filesystem tool')

    def read(self, fork):
        size = struct.unpack_from('>Q', fork)[0]
        if size > 64 << 20:
            raise ValueError('unexpectedly large metadata file')
        result = bytearray()
        for offset, length in self.locations(fork, 0, size):
            self.stream.seek(offset)
            part = self.stream.read(length)
            if len(part) != length:
                raise ValueError('short metadata read')
            result.extend(part)
        return bytes(result)

    def file(self, path):
        matches = []
        for entry in self.entries:
            if entry['kind'] != 2:
                continue
            parts = [entry['name']]
            parent = entry['parent']
            seen = set()
            while parent != 2:
                if parent in seen or parent not in self.folders:
                    break
                seen.add(parent)
                folder = self.folders[parent]
                parts.append(folder['name'])
                parent = folder['parent']
            if parent == 2 and '/'.join(reversed(parts)) == path:
                matches.append(entry)
        if len(matches) != 1:
            raise ValueError('missing or ambiguous exact metadata path: ' + path)
        return matches[0]


def decoded(value):
    return plistlib.loads(value) if isinstance(value, bytes) else value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--capture', type=Path, required=True)
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--apply', action='store_true')
    args = parser.parse_args()
    if not args.image.is_file() or args.image.stat().st_size != SIZE or args.report.exists():
        raise ValueError('requires a separate regular 4GiB working image and new report')
    capture = json.loads((args.capture / 'capture.json').read_text())
    if not capture['root_preserved'] or not capture['original_boot_restored']:
        raise ValueError('capture lacks preservation proof')
    before = hashlib.sha256()
    original = hashlib.sha256()
    # Native fsck can repair allocation bits as well as volume counts. These
    # are filesystem metadata, not permission to change arbitrary file data.
    with gzip.open(args.capture / 'var.raw.gz', 'rb') as raw:
        raw.seek(1024)
        header = raw.read(512)
    if header[:2] != b'HX' or struct.unpack_from('>I', header, 40)[0] != 4096:
        raise ValueError('unsupported captured volume')
    allocation = header[112:192]
    if struct.unpack_from('>Q', allocation)[0] != SIZE // 4096 // 8:
        raise ValueError('unexpected allocation bitmap geometry')
    metadata_ranges = [(1024, 1536), (SIZE - 1024, SIZE - 512)]
    bitmap_ranges = []
    for i in range(8):
        block, blocks = struct.unpack_from('>II', allocation, 16 + i * 8)
        if blocks:
            start, end = block * 4096, (block + blocks) * 4096
            if start < 4096 or end > SIZE - 4096:
                raise ValueError('invalid allocation metadata extent')
            bitmap_ranges.append((start, end))
    metadata_ranges.extend(bitmap_ranges)
    with args.image.open('rb') as current, gzip.open(args.capture / 'var.raw.gz', 'rb') as raw:
        position = 0
        while chunk := raw.read(4 << 20):
            repaired = current.read(len(chunk))
            if len(repaired) != len(chunk):
                raise ValueError('short working image')
            original.update(chunk)
            before.update(repaired)
            if chunk != repaired:
                for i, (a, b) in enumerate(zip(chunk, repaired)):
                    absolute = position + i
                    if a != b and not any(start <= absolute < end for start, end in metadata_ranges):
                        raise ValueError('working image differs beyond volume headers/allocation bitmap')
            position += len(chunk)
        if position != SIZE or original.hexdigest() != capture['sha256']:
            raise ValueError('preserved original capture hash mismatch')
    with args.image.open('r+b' if args.apply else 'rb') as image:
        catalog = Catalog(image)
        for entry in catalog.entries:
            if entry['kind'] != 2:
                continue
            for fork_type in (0, 255):
                for block, blocks in catalog.allocated(entry, fork_type):
                    if blocks and any(block * 4096 < end and start < (block + blocks) * 4096
                                      for start, end in bitmap_ranges):
                        raise ValueError('regular-file extent overlaps bitmap metadata')
        persona = catalog.file('keybags/persona.kb')
        # Captured Apple-created persona metadata is 0644; systembag is 0600.
        if (persona['uid'], persona['gid'], persona['mode']) != (0, 0, stat.S_IFREG | 0o644):
            raise ValueError('unexpected persona file ownership/type/mode')
        old = catalog.read(persona['fork'])
        if sha(old) != 'fb00b2db2fe979fa9b117874c35c33132a5d9d0175220408f4891af4ae9055cc':
            raise ValueError('not the exact reviewed V51 stale manifest')
        manifest = plistlib.loads(old)
        sessions = plistlib.loads(catalog.read(catalog.file('keybags/usersession.kb')['fork']))
        bag = catalog.read(catalog.file('keybags/systembag.kb')['fork'])
        if sha(bag) != 'd1db41b2a90d302b23ea55cfe040c1ee169d3af687d8046baed990ad507f5656':
            raise ValueError('unrecognized development systembag; no change')
        users = decoded(sessions['BLOB'])
        selected = [u for u in users if u['MKBUserSessionID'] == 501 and u['MKBUserSessionisPrimary']]
        if sessions['BOOTEDUSER'] != 501 or len(selected) != 1:
            raise ValueError('requires the captured single primary UID501 session')
        user = selected[0]['MKBUserSessionUUID']
        if manifest['UsePersonaManifestVersion'] != 1:
            raise ValueError('unrecognized persona manifest version')
        entries = manifest['UserPersonaDictionary']
        if set(entries) != {user, 'FFFFFFFF-FFFF-FFFF-FFFF-FFFFFFFFFFFF'}:
            raise ValueError('unexpected users; refuse a broader reset')
        current = decoded(entries[user])
        personas = decoded(current['BLOB'])
        if current['NUMENT'] != 3 or {p['UserPersonaType'] for p in personas} != {3, 4, 5}:
            raise ValueError('not the observed partial system/default/universal manifest')
        system = entries['FFFFFFFF-FFFF-FFFF-FFFF-FFFFFFFFFFFF']
        del entries[user]
        manifest['UsePersonaGenerationID'] += 1
        new = plistlib.dumps(manifest, fmt=plistlib.FMT_BINARY, sort_keys=True)
        if len(new) > len(old):
            raise ValueError('reset must fit the existing file allocation')
        ranges = list(catalog.locations(persona['fork'], 0, len(old)))
        metadata = list(catalog.locations(catalog.fork, persona['logical_size_offset'], 8))
        if len(metadata) != 1:
            raise ValueError('logical size field crosses catalog extent')
        report = dict(format='a52q-persona-reset-v1', scope='host working copy only; canonical Apple regeneration still unproven',
                      capture_sha256=original.hexdigest(), before_image_sha256=before.hexdigest(),
                      target='keybags/persona.kb', before_file_sha256=sha(old), after_file_sha256=sha(new),
                      before_bytes=len(old), after_bytes=len(new), booted_uid=501,
                      systembag_sha256=sha(bag), system_entry_preserved=True, sessions_preserved=True,
                      changed_ranges=[[a, a + n] for a, n in ranges + metadata], applied=False)
        args.report.write_text(json.dumps(report, indent=2) + '\n')
        if args.apply:
            backup = args.report.with_suffix('.persona-before.kb')
            with backup.open('xb') as saved:
                saved.write(old)
            payload = new + bytes(len(old) - len(new))
            cursor = 0
            for offset, length in ranges:
                image.seek(offset)
                image.write(payload[cursor:cursor + length])
                cursor += length
            image.seek(metadata[0][0])
            image.write(struct.pack('>Q', len(new)))
            image.flush()
            os.fsync(image.fileno())
            check = Catalog(image)
            actual = check.read(check.file('keybags/persona.kb')['fork'])
            if actual != new or plistlib.loads(actual)['UserPersonaDictionary'] != {'FFFFFFFF-FFFF-FFFF-FFFF-FFFFFFFFFFFF': system}:
                raise ValueError('reset readback failed; restore working image from preserved capture')
            report['applied'] = True
            args.report.write_text(json.dumps(report, indent=2) + '\n')
        print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
