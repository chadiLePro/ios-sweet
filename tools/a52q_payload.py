#!/usr/bin/env python3
"""Prepare an A52 bootstrap ADT and embedded XNU payload from captured evidence.

No Apple userland or device writes. Hardware-only diagnostic nodes are opt-in.
RAM placement is a conservative snapshot candidate; the shim probes it at boot.
"""
import argparse
import hashlib
import json
import os
import re
from pathlib import Path
import struct

import adt
import mkpayload
from a52q_diag_log import decode_checked_console
from a52q_memory import plan, check_placement
from fdt_evidence import Fdt, physical_regs
from mkadt import node, u32, u64, cstr

BLOCK, PAGE, PANIC = 0x2000000, 0x4000, 0x100000
A52Q_ECID = 0x4135325100000001  # 'A52Q' + 1, synthetic (never the phone's ECID)
# GPU phase 2: a618_gmu.bin from the phone's /vendor/firmware (Qualcomm, never
# in git). The payload embeds exactly this image in ADT /a52q-gpu-fw.
GMU_FW_NAME, GMU_FW_LEN = 'a618_gmu.bin', 32768
GMU_FW_SHA256 = '9ef10b2b179054fb57af25008e29feb24300c2eaaeabf907bd741786bbacbf2e'
# GPU phase 5 (level 8): the A615-family zap shader for TrustZone PAS 13, also from
# the phone's /vendor/firmware and never in git. a615_zap.mdt = ELF header + hash
# segment (= b00 + b01); a615_zap.b02 = the one relocatable load segment.
ZAP_MDT_NAME, ZAP_MDT_SHA256 = 'a615_zap.mdt', 'c4c1b3d9c461e7c6985a4fa3f25ba39d6f31e3298382cee6e9810609ed95eb91'
ZAP_B02_NAME, ZAP_B02_SHA256 = 'a615_zap.b02', '61be42f041eb6051eb9f56beb1f98ed97ab21faf2ef2df6b9151ba1a46aae878'
# GPU phase 6 (level 9): the CP microcode (kgsl A618 sqefw_name), same source, never in git.
SQE_NAME, SQE_SHA256 = 'a630_sqe.fw', 'a0e1b583f620fabe32729ce367959d1960638663244d7d0cfc21b9a5215a018b'


def gpu_fw_node(data, zap=None, sqe=None):
    if len(data) != GMU_FW_LEN or hashlib.sha256(data).hexdigest() != GMU_FW_SHA256:
        raise ValueError('GMU firmware is not the pinned a618_gmu.bin')
    props = [('gmu', data), ('sha256', bytes.fromhex(GMU_FW_SHA256))]
    if zap is not None:
        mdt, b02 = zap
        if (hashlib.sha256(mdt).hexdigest() != ZAP_MDT_SHA256 or hashlib.sha256(b02).hexdigest() != ZAP_B02_SHA256):
            raise ValueError('zap shader is not the pinned a615_zap.mdt/.b02')
        props += [('zap-mdt', mdt), ('zap-b02', b02)]
    if sqe is not None:
        if zap is None or hashlib.sha256(sqe).hexdigest() != SQE_SHA256:
            raise ValueError('SQE microcode is not the pinned a630_sqe.fw, or comes without the zap shader')
        props.append(('sqe', sqe))
    return node('a52q-gpu-fw', props)


def qemu_placement(banks, total, excluded):
    """Software allocation in emulated RAM only; not a Samsung memory map."""
    for lo, size in banks:
        candidate = (lo + BLOCK - 1) & ~(BLOCK - 1)
        for start, end in sorted(excluded):
            if candidate + total <= start:
                break
            if candidate < end and start < candidate + total:
                candidate = (end + BLOCK - 1) & ~(BLOCK - 1)
        if candidate + total <= lo + size and all(
                candidate + total <= start or end <= candidate for start, end in excluded):
            return candidate
    raise ValueError('emulated RAM cannot fit the bootstrap outside boot data and console')


def validate_bootstrap_init(data):
    """Accept a small static arm64 Mach-O, not a disk image or Apple dyld app.

    This checks container geometry only; XNU still validates execution/signing.
    Our supported producer is tools/mkinit.py with the syscall-only init source.
    """
    if not PAGE <= len(data) <= 1 << 20:
        raise ValueError('bootstrap init must be a small static executable')
    magic, cpu, sub, kind, count, size, _, _ = struct.unpack_from('<8I', data)
    if (magic != 0xfeedfacf or cpu != 0x100000c or sub & 0xffffff or kind != 2 or
            not 1 <= count <= 64 or size > len(data) - 32):
        raise ValueError('bootstrap init must be thin plain arm64 MH_EXECUTE')
    off, entry, executable, signature = 32, None, [], False
    for _ in range(count):
        if off + 8 > 32 + size:
            raise ValueError('truncated bootstrap init command')
        cmd, length = struct.unpack_from('<II', data, off)
        if length < 8 or length % 8 or off + length > 32 + size:
            raise ValueError('invalid bootstrap init command')
        if cmd == 0x19:
            if length < 72:
                raise ValueError('truncated bootstrap init segment')
            va, mem, pos, disk, maximum, prot, sections, _ = struct.unpack_from('<4Q4I', data, off + 24)
            if (length != 72 + sections * 80 or va + mem >= 1 << 64 or disk > mem or
                    pos > len(data) or disk > len(data) - pos or prot & ~maximum or prot & 2):
                raise ValueError('unsupported bootstrap init segment')
            if prot & 4:
                executable.append((va, va + disk))
        elif cmd == 5:
            if length != 288 or entry is not None or struct.unpack_from('<2I', data, off + 8) != (6, 68):
                raise ValueError('unsupported bootstrap init thread state')
            entry, = struct.unpack_from('<Q', data, off + 16 + 32 * 8)
        elif cmd == 0x1d:
            if length != 16 or signature:
                raise ValueError('invalid bootstrap init code signature')
            pos, disk = struct.unpack_from('<2I', data, off + 8)
            if disk < 12 or pos > len(data) or disk > len(data) - pos:
                raise ValueError('bootstrap init signature exceeds file')
            signature = True
        else:
            raise ValueError('bootstrap init has unsupported/dynamic load commands')
        off += length
    if off != 32 + size or not signature or entry is None or not any(a <= entry < b for a, b in executable):
        raise ValueError('bootstrap init lacks a static entry or signature')


def make_adt(base, total, gic, frequency, intid, mpidr, seed=None, ufs_test=None, display_test=None, ufs_root=None,
             local_boot_manifest=None, development_ui_profile=None, smp_mpidrs=None, gpu_fw=None, gpu_zap=None, gpu_sqe=None):
    if base % BLOCK or total < 4 * BLOCK or total % BLOCK or not 16 <= intid < 32:
        raise ValueError('unsupported bootstrap memory/timer geometry')
    memory = total - PANIC
    soc = min(b for b, _ in gic)
    extent = max(b + n for b, n in gic) - soc
    cpu = node('cpu0', [('device_type', cstr('cpu')), ('compatible', cstr('ARM,v8')),
        ('reg', u32(mpidr & 0xffff)), ('cpu-id', u32(0)), ('cluster-id', u32(0)),
        ('cluster-type', u32(0)), ('die-cluster-id', u32(0)), ('cluster-core-id', u32(0)),
        ('state', cstr('running')), ('timebase-frequency', u32(frequency)),
        ('fixed-frequency', u32(frequency))])
    cpu_nodes = [cpu]
    if smp_mpidrs:
        # V62 SMP: every core of the live FDT in MPIDR order (0-5 A55, 6-7
        # A76), one homogeneous cluster like the booted Redmi 0078 ADT. The
        # boot CPU node stays byte-identical; secondaries start 'stopped'.
        if smp_mpidrs[0] != mpidr & 0xffff:
            raise ValueError('boot CPU must be the first SMP node')
        cpu_nodes = [cpu] + [node(f'cpu{core}', [('device_type', cstr('cpu')),
            ('compatible', cstr('ARM,v8')), ('reg', u32(phys)), ('cpu-id', u32(core)),
            ('cluster-id', u32(0)), ('cluster-type', u32(0)), ('die-cluster-id', u32(0)),
            ('cluster-core-id', u32(core)), ('l2-cache-id', u32(core)), ('l3-cache-id', u32(0)),
            ('state', cstr('stopped')), ('timebase-frequency', u32(frequency)),
            ('fixed-frequency', u32(frequency))]) for core, phys in enumerate(smp_mpidrs) if core]
    chosen = node('chosen', [('dram-base', u64(base)), ('dram-size', u64(memory)),
        ('random-seed', seed if seed is not None else os.urandom(64)),
        ('debug-enabled', u32(1)), ('embedded-panic-log-size', u32(PANIC)),
        ('firmware-version', cstr('a52q-xnu-bootstrap')),
        # V67: identity/security /chosen properties proven on the Redmi port
        # (tools/mkadt.py); V66 showed cryptexd aborting without them.
        ('system-firmware-version', cstr('a52q-xnu-bootstrap')),
        # libimg4 (cryptexd) aborts "failed to get crypto algorithm" without it.
        ('crypto-hash-method', cstr('sha2-384')),
        # IOPlatformUUID (gethostuuid) source: without it CFPreferences has no
        # ByHost domain and DataMigration never records LastSystemVersion, so it
        # migrates on every boot. Synthetic ECID (not the phone's); A11 chip-id.
        ('unique-chip-id', struct.pack('<Q', A52Q_ECID)),
        ('chip-id', u32(0x8015)),
        # Dev-fused, undemoted security status (0,0,1,1): MobileGestalt reads
        # these; mobileactivationd then takes its native activated branch.
        ('certificate-production-status', u32(0)),
        ('effective-production-status-ap', u32(0)),
        ('certificate-security-mode', u32(1)),
        ('effective-security-mode-sep', u32(1))], [node('memory-map')])
    if local_boot_manifest is not None:
        if not ufs_root or ufs_root.get('layout_kind') != 2:
            raise ValueError('local boot manifest needs the separate full UFS root')
        from a52q_boot_manifest import chosen_properties
        chosen.props.extend((name, 0, value) for name, value in chosen_properties(local_boot_manifest).items())
    gic_node = node('gic', [('compatible', cstr('arm,gic-v3')), ('interrupt-controller', b''),
        ('virtual-timer-intid', u32(intid)),
        ('reg', u64(*[v for b, n in gic for v in (b - soc, n)]))])
    result = node('device-tree', [('compatible', cstr('samsung,a52q') + cstr('qcom,sm7125')),
        ('model', cstr('Samsung SM-A525F/DS XNU bootstrap')),
        ('#address-cells', u32(2)), ('#size-cells', u32(2))],
        [chosen, node('defaults'), node('cpus', [('#address-cells', u32(1)),
            ('#size-cells', u32(0))], cpu_nodes),
         node('arm-io', [('device_type', cstr('a52q-io')), ('#address-cells', u32(2)),
             ('#size-cells', u32(2)), ('ranges', u64(0, soc, extent))], [gic_node]),
         node('pram', [('reg', u64(base + memory, PANIC))])])
    if ufs_test:
        from a52q_ufs_selftest import adt_node
        result.children.append(adt_node(ufs_test))
    if gpu_fw is not None:
        result.children.append(gpu_fw_node(gpu_fw, gpu_zap, gpu_sqe))
    if display_test:
        from a52q_display_selftest import adt_node
        result.children.append(adt_node(display_test))
    if ufs_root:
        if ufs_root.get('layout_kind') == 2:
            from a52q_persistent_root import adt_node, validate_config
        else:
            from a52q_ufs_root import adt_node, validate_config
        if not ufs_test: raise ValueError('UFS root requires the physical UFS selftest configuration')
        validate_config(ufs_root, ufs_test)
        result.children.append(adt_node(ufs_root))
    if development_ui_profile:
        if not ufs_root or ufs_root.get('layout_kind')!=2 or display_test:
            raise ValueError('development UI profile requires full persistent root and no simultaneous display diagnostic')
        from a52q_ui_profile import adt_node, display_node
        result.children.append(adt_node(development_ui_profile))
        if 'display_scale' in development_ui_profile:
            chosen.props.append(('display-scale', 0, u32(development_ui_profile['display_scale'])))
        if development_ui_profile.get('var_plan'):
            from a52q_persistent_data import adt_node as var_node
            result.children.append(var_node(development_ui_profile['var_plan'],ufs_root,ufs_test['nonce']))
        if development_ui_profile.get('var_write_development') is True:
            from a52q_persistent_data import write_adt_node
            result.children.append(write_adt_node(development_ui_profile['var_plan'],ufs_root,ufs_test['nonce']))
        next(n for n in result.children if n.name=='arm-io').children.append(display_node())
        next(n for n in result.children if n.name=='defaults').props.append(('no-effaceable-storage',0,u32(1)))
        # V74: identity of the iPhone X whose userland runs here (as the Redmi
        # port, tools/mkadt.py). IODTPlatformExpert (A52PlatformExpert keeps
        # the defaults) gives hw.target = compatible[0] and hw.product = model;
        # MobileGestalt ProductType = hw.product, so 'samsung,a52q' / the
        # Samsung model string read as an unknown device = "iPod". The A52
        # platform expert still matches 'samsung,a52q' (IONameMatch checks
        # every compatible entry). V75: /buttons home-button-type 2 (the
        # D22AP value, tools/mkadt.py) selects the Face ID gesture UI: home
        # indicator, swipe up to unlock/go home, no Home-button chord needed.
        props = {name: i for i, (name, _f, _v) in enumerate(result.props)}
        result.props[props['compatible']] = ('compatible', 0, cstr('D22AP') + cstr('iPhone10,3') +
            cstr('samsung,a52q') + cstr('qcom,sm7125') + cstr('AppleARM'))
        result.props[props['model']] = ('model', 0, cstr('iPhone10,3'))
        result.props.extend([('target-type', 0, cstr('D22')), ('target-sub-type', 0, cstr('D22AP')),
                             ('manufacturer', 0, cstr('Apple Inc.'))])
        result.children.append(buttons_node())
        result.children.append(product_node())
    return result


def product_node():
    # V83: MobileGestalt builds ArtworkTraits (CoreUI's device idiom/subtype)
    # from IODeviceTree:/product. Without it CoreUI's idiom stays universal,
    # so phone-only catalog renditions never match: V76 aborted in UIKit
    # _loadBitmapForScreen:type: because BoundingPathBitmap-1125x2436-375x812
    # (idiom phone) was not found. Only the three iPhone X artwork values;
    # every other /product property stays absent, as before.
    return node('product', [('artwork-device-idiom', cstr('phone')),
                            ('artwork-device-subtype', u32(2436)), ('artwork-scale-factor', u32(3))])


def buttons_node():
    # MobileGestalt HomeButtonType = IODeviceTree:/buttons home-button-type.
    return node('buttons', [('button-names', cstr('volup') + cstr('voldown') + cstr('hold')),
                            ('home-button-type', u32(2)), ('opposed-power-vol-buttons', u32(1))])


def validate_kernel(data):
    if len(data) < 32:
        raise ValueError('truncated kernel Mach-O')
    magic, cpu, sub, _, count, size, _, _ = struct.unpack_from('<8I', data)
    if magic != 0xfeedfacf or cpu != 0x100000c or sub & 0xffffff != 0:
        raise ValueError('need a thin, plain arm64 kernel, not arm64e or a fat binary')
    if not 1 <= count <= 1024 or size > len(data) - 32:
        raise ValueError('invalid Mach-O command area')
    off = 32
    symtab = None
    segments = []
    for _ in range(count):
        if off + 8 > 32 + size:
            raise ValueError('truncated Mach-O command')
        cmd, length = struct.unpack_from('<II', data, off)
        if length < 8 or length % 8 or off + length > 32 + size:
            raise ValueError('invalid Mach-O command length')
        if cmd == 0x19:
            if length < 72:
                raise ValueError('truncated segment command')
            va, mem, pos, disk = struct.unpack_from('<4Q', data, off + 24)
            name = data[off + 8:off + 24].split(b'\0')[0]
            # XNU ctf_insert adds file-only __CTF metadata with vmsize=0.
            # It is bounds checked here and intentionally not loaded by mkpayload.
            file_only_ctf = name == b'__CTF' and mem == 0
            if va + mem > 1 << 64 or (disk > mem and not file_only_ctf) or pos > len(data) or disk > len(data) - pos:
                raise ValueError('segment exceeds file or address space')
            if mem:
                segments.append((va, va + mem))
        elif cmd == 2:
            if length != 24:
                raise ValueError('invalid Mach-O symbol table command')
            symtab = struct.unpack_from('<4I', data, off + 8)
        off += length
    if off != 32 + size:
        raise ValueError('Mach-O commands do not fill declared area')
    # blacktop pins the version banner to the XNU commit, omitting the board.
    # Check the A52-only exported table and console instead of inventing a banner.
    if any(marker not in data for marker in (b'_a52q_console_l3\0',
            b'A52QXNU stage=0x', b'kernel RAM-console VA live\0')):
        raise ValueError('kernel lacks the A52Q page table and RAM console identity')
    if not symtab:
        raise ValueError('kernel has no symbols to verify page-table alignment')
    symoff, count, stroff, strsize = symtab
    if (count > 1000000 or symoff + count * 16 > len(data) or stroff + strsize > len(data)):
        raise ValueError('Mach-O symbol table exceeds file')
    tables = []
    table_name = b'_a52q_console_l3\0'
    for i in range(count):
        strx, kind, section, _, value = struct.unpack_from('<IBBHQ', data, symoff + 16 * i)
        if strx >= strsize:
            raise ValueError('symbol string index exceeds table')
        if data[stroff + strx:stroff + strx + len(table_name)] == table_name:
            # A raw relink retains N_GSYM/STABS debug entries with value zero.
            # XNU's full build strips these after dsymutil. They are not symbol
            # definitions (mach-o/nlist.h: N_STAB=0xe0, N_TYPE=0x0e, N_SECT=0x0e).
            if kind & 0xe0:
                continue
            if kind & 0x0e != 0x0e or section == 0:
                raise ValueError('A52 RAM-console L3 table is not a defined section symbol')
            tables.append(value)
    if (len(tables) != 1 or tables[0] % PAGE or
            not any(lo <= tables[0] and tables[0] + PAGE <= hi for lo, hi in segments)):
        raise ValueError('A52 RAM-console L3 table is not uniquely 16 KiB aligned')


def validate_payload(data, manifest):
    if hashlib.sha256(data).hexdigest() != manifest['payload_sha256'] or manifest['target'] != 'A52Q':
        raise ValueError('payload manifest mismatch')
    if len(data) < 0x2a8 or data[:8] != b'SWEETXNU':
        raise ValueError('invalid payload container')
    version, count = struct.unpack_from('<II', data, 8)
    virt, entry, adt_off, adt_size, end, phys, memory = struct.unpack_from('<7Q', data, 16)
    if (version != 1 or not 1 <= count <= 64 or 0x2a8 + count * 32 > len(data) or
            phys != int(manifest['phys_base'], 16) or memory != int(manifest['mem_size'], 16) or
            phys % BLOCK or memory % PAGE or not 0 < memory <= 1 << 32 or
            phys + memory >= 1 << 36 or end < virt or end - virt >= memory or
            adt_size <= 0 or adt_off % 8 or adt_off > len(data) or adt_size > len(data) - adt_off or
            data[0x2a7] != 0):
        raise ValueError('invalid payload geometry')
    intervals, entry_ok = [], False
    for i in range(count):
        va, mem, pos, disk = struct.unpack_from('<4Q', data, 0x2a8 + i * 32)
        if (va < virt or va % PAGE or mem <= 0 or disk > mem or va > end or mem > end - va or
                pos < 0x2a8 + count * 32 or pos > adt_off or disk > adt_off - pos):
            raise ValueError('invalid payload segment')
        if intervals and va < intervals[-1][1]:
            raise ValueError('payload segments overlap or are not sorted')
        intervals.append((va, va + mem))
        entry_ok |= va <= entry < va + disk
    top = ((end - virt + adt_size + PAGE - 1) // PAGE + 1) * PAGE
    if not entry_ok or top > memory:
        raise ValueError('entry or boot data lies outside kernel RAM')
    tree, used = adt.parse(data[adt_off:adt_off + adt_size])
    if used != adt_size or tree.name != 'device-tree':
        raise ValueError('invalid ADT')
    gpu_nodes = [c for c in tree.children if c.name == 'a52q-gpu-fw']
    gpu_fw = manifest.get('gpu_firmware')
    if gpu_nodes or gpu_fw:
        if (len(gpu_nodes) != 1 or not gpu_fw or gpu_fw.get('sha256') != GMU_FW_SHA256 or
                not any(f' a52qgpu={n}' in manifest.get('boot_args', '') for n in
                        ((9, 10, 11, 12, 13) if gpu_nodes[0].prop('sqe') else (8,) if gpu_nodes[0].prop('zap-mdt') else (5, 6, 7))) or
                bool(gpu_nodes[0].prop('zap-mdt')) != (gpu_fw.get('zap_mdt_sha256') == ZAP_MDT_SHA256) or
                bool(gpu_nodes[0].prop('sqe')) != (gpu_fw.get('sqe_sha256') == SQE_SHA256) or
                adt.serialize(gpu_nodes[0]) != adt.serialize(gpu_fw_node(gpu_nodes[0].prop('gmu') or b'',
                    (gpu_nodes[0].prop('zap-mdt'), gpu_nodes[0].prop('zap-b02') or b'') if gpu_nodes[0].prop('zap-mdt') else None,
                    gpu_nodes[0].prop('sqe')))):
            raise ValueError('GPU firmware node differs from the pinned GMU/zap/SQE images or GPU level 5-13')
    tests = [c for c in tree.children if c.name == 'a52q-ufs-selftest']
    ufs_test = manifest.get('ufs_selftest')
    if tests or ufs_test:
        if len(tests) != 1 or not ufs_test or manifest.get('environment') != 'SM-A525F/DS hardware candidate':
            raise ValueError('UFS selftest must be explicitly hardware-bound and have exactly one ADT node')
        from a52q_ufs_selftest import adt_node
        if tests[0].props != adt_node(ufs_test).props:
            raise ValueError('UFS selftest ADT differs from validated proof configuration')
    displays = [c for c in tree.children if c.name == 'a52q-display-selftest']
    display_test = manifest.get('display_selftest')
    if displays or display_test:
        if len(displays) != 1 or not display_test or manifest.get('environment') != 'SM-A525F/DS hardware candidate':
            raise ValueError('display selftest must be explicitly hardware-bound and have exactly one ADT node')
        from a52q_display_selftest import adt_node
        if displays[0].props != adt_node(display_test).props:
            raise ValueError('display selftest ADT differs from validated proof configuration')
        fb, size = display_test['reg']
        if fb < phys + memory + PANIC and phys < fb + size:
            raise ValueError('display reservation overlaps kernel RAM/panic log')
    roots = [c for c in tree.children if c.name == 'a52q-ufs-root']
    if manifest.get('ufs_diagnostic_root') and manifest.get('ufs_ios_root'):
        raise ValueError('only one UFS root layout may be selected')
    ios_root = manifest.get('ufs_ios_root')
    ufs_root = manifest.get('ufs_diagnostic_root') or ios_root
    chosen_nodes = [child for child in tree.children if child.name == 'chosen']
    if len(chosen_nodes) != 1:
        raise ValueError('need exactly one chosen node')
    from a52q_boot_manifest import verify_chosen
    verify_chosen(chosen_nodes[0], manifest.get('local_boot_manifest'), manifest.get('kernel_sha256'),
        ios_root.get('sha256') if ios_root else None, manifest.get('live_dtb_sha256'),
        bool(ios_root) and manifest.get('ios_exec_development') is True)
    command = data[0x48:0x2a8].split(b'\0', 1)[0].split()
    development = [v for v in command if v.startswith(b'unentitled_ios_sim_launch=')]
    if manifest.get('ios_exec_development'):
        if not ios_root or development != [b'unentitled_ios_sim_launch=1']:
            raise ValueError('iOS development platform gate requires full UFS root and exactly one enabled boot argument')
    elif development:
        raise ValueError('iOS development platform gate must be explicitly declared')
    ignition = [v for v in command if v.startswith(b'ignition_level=')]
    level = manifest.get('ios_ignition_level')
    if level is not None:
        if (not ios_root or manifest.get('ios_exec_development') is not True or type(level) is not int or
                level != 1 or ignition != [b'ignition_level=1']):
            raise ValueError('ignition level 1 requires explicit full-root development mode and matching boot argument')
    elif ignition:
        raise ValueError('ignition level must be explicitly declared')
    cs_trace = [v for v in command if v.startswith(b'cs_debug=')]
    if manifest.get('ios_codesign_debug') is not None:
        if (not ios_root or manifest.get('ios_exec_development') is not True or
                manifest['ios_codesign_debug'] != 2 or cs_trace != [b'cs_debug=2']):
            raise ValueError('code-signing trace requires full-root development mode and cs_debug=2')
    elif cs_trace:
        raise ValueError('code-signing trace must be explicitly declared')
    ui=manifest.get('development_ui_profile')
    reason_flags=[v for v in command if v.startswith(b'a52qscan=')]
    if reason_flags!=([b'a52qscan=backboardd'] if ui and ui.get('abort_reason') is True else []):
        raise ValueError('abort-reason flag/profile mismatch')
    text_flags=[v for v in command if v.startswith(b'a52q_text_console=')]
    if text_flags!=([b'a52q_text_console=1'] if ui and ui.get('text_console') is True else []):
        raise ValueError('bitmap console flag/profile mismatch')
    ui_flags=[v for v in command if v.startswith((b'a52q_ui=',b'a52q_dev_keybag='))]
    # V83: the development UI presents 1125x2436 (iPhone X) again, so the
    # V77 native-size flag must be absent.
    native_flags=[v for v in command if v.startswith(b'sweetfb_native=')]
    if native_flags:
        raise ValueError('development UI presents 1125x2436: sweetfb_native must be absent')
    ui_nodes=[n for n in tree.children if n.name=='a52q-ui-bridge']
    if ui:
        from a52q_ui_profile import adt_node as ui_node, display_node
        if (not ios_root or manifest.get('ios_exec_development') is not True or
                manifest.get('environment')!='SM-A525F/DS hardware candidate' or
                ui['kernel_sha256']!=manifest.get('kernel_sha256') or ui['root_sha256']!=ios_root['sha256'] or
                ui['live_dtb_sha256']!=manifest.get('live_dtb_sha256') or
                ui_flags!=[b'a52q_dev_keybag=1',b'a52q_ui=1'] or len(ui_nodes)!=1 or
                adt.serialize(ui_nodes[0])!=adt.serialize(ui_node(ui)) or manifest.get('display_selftest')):
            raise ValueError('development UI profile kernel/root/flags/ADT mismatch')
        armio=next(n for n in tree.children if n.name=='arm-io')
        expected_scale = [u32(ui['display_scale'])] if 'display_scale' in ui else []
        if [value for name, _, value in chosen_nodes[0].props if name == 'display-scale'] != expected_scale:
            raise ValueError('development UI display scale differs from manifest')
        displays=[n for n in armio.children if n.name=='disp0']
        if len(displays)!=1 or adt.serialize(displays[0])!=adt.serialize(display_node()):
            raise ValueError('development UI display node mismatch')
        defaults=[n for n in tree.children if n.name=='defaults']
        if len(defaults)!=1 or [b for n,f,b in defaults[0].props if n=='no-effaceable-storage']!=[u32(1)]:
            raise ValueError('development keybag profile requires explicit no-effaceable-storage')
        buttons=[n for n in tree.children if n.name=='buttons']
        if len(buttons)!=1 or adt.serialize(buttons[0])!=adt.serialize(buttons_node()):
            raise ValueError('development UI requires the gesture /buttons node')
        products=[n for n in tree.children if n.name=='product']
        if len(products)!=1 or adt.serialize(products[0])!=adt.serialize(product_node()):
            raise ValueError('development UI requires the iPhone X /product artwork node')
    elif ui_flags or ui_nodes:
        raise ValueError('undeclared development UI flags or profile')
    var_nodes=[n for n in tree.children if n.name=='a52q-ufs-var']
    var_plan=ui.get('var_plan') if ui else None
    if var_plan:
        from a52q_persistent_data import adt_node as var_node
        if len(var_nodes)!=1 or adt.serialize(var_nodes[0])!=adt.serialize(var_node(var_plan,ios_root,ufs_test['nonce'])):
            raise ValueError('persistent var node differs from reviewed RO extent')
    elif var_nodes:
        raise ValueError('undeclared persistent var extent')
    write_nodes=[n for n in tree.children if n.name=='a52q-var-write-development']
    write_flags=[v for v in command if v.startswith(b'a52qvarwrite=')]
    if ui and ui.get('var_write_development') is True:
        from a52q_persistent_data import write_adt_node
        if (not var_plan or write_flags!=[b'a52qvarwrite=1'] or len(write_nodes)!=1 or
            adt.serialize(write_nodes[0])!=adt.serialize(write_adt_node(var_plan,ios_root,ufs_test['nonce']))):
            raise ValueError('development var-write capability/flag/extent mismatch')
    elif write_flags or write_nodes:
        raise ValueError('undeclared development var writes')
    if ios_root and any(v.startswith((b'cs_enforcement_disable=', b'amfi_allow_any_signature=',
                                      b'amfi_get_out_of_my_way=')) for v in command):
        raise ValueError('full-root allowlist testing must retain signature enforcement')
    if roots or ufs_root:
        if len(roots) != 1 or not ufs_root or not ufs_test or manifest.get('environment') != 'SM-A525F/DS hardware candidate':
            raise ValueError('UFS root must be hardware-bound with a physical selftest and exactly one ADT node')
        if ios_root:
            from a52q_persistent_root import adt_node, validate_config
            if ios_root['kernel_sha256'] != manifest.get('kernel_sha256'):
                raise ValueError('full root plan kernel hash differs')
        else:
            from a52q_ufs_root import adt_node, validate_config
            from a52q_hfs_root import hardware_root_proof
            hardware_root_proof(ufs_root['qemu_boot_proof'], manifest.get('kernel_sha256'), ufs_root['sha256'])
        validate_config(ufs_root, ufs_test)
        if roots[0].props != adt_node(ufs_root).props:
            raise ValueError('UFS root ADT differs from validated proof configuration')
        if [v for v in command if v.startswith(b'rd=')] != [b'rd=a52ios0' if ios_root else b'rd=a52root0'] or any(
                v.startswith((b'rootrw=', b'ufsrw=')) for v in command):
            raise ValueError('disk root needs exactly its selected rd=a52root0 or rd=a52ios0 and no writable-root flags')
    chosen = next(c for c in tree.children if c.name == 'chosen')
    if chosen.prop('dram-base') != u64(phys) or chosen.prop('dram-size') != u64(memory):
        raise ValueError('ADT RAM differs from loader RAM')
    mmap = next(c for c in chosen.children if c.name == 'memory-map')
    ramdisk = mmap.prop('RAMDisk')
    if ufs_root and (ramdisk is not None or manifest.get('bootstrap_init') or manifest.get('hfs_test_root')):
        raise ValueError('UFS root cannot include a RAM-root fallback')
    if ramdisk is not None:
        if len(ramdisk) != 16:
            raise ValueError('invalid RAMDisk property')
        rd_phys, rd_size = struct.unpack('<2Q', ramdisk)
        if (rd_size <= 0 or rd_phys % PAGE or rd_size % PAGE or
                rd_phys < phys or rd_phys + rd_size > phys + memory or
                intervals[-1] != (rd_phys - phys + virt, rd_phys - phys + virt + rd_size) or
                intervals[-1][1] != end):
            raise ValueError('RAMDisk does not match the final protected loader segment')
        init = manifest.get('bootstrap_init')
        hfs = manifest.get('hfs_test_root')
        _, _, pos, disk = struct.unpack_from('<4Q', data, 0x2a8 + (count - 1) * 32)
        root = hfs or init
        if not root or (hfs and init) or root['sha256'] != hashlib.sha256(data[pos:pos + disk]).hexdigest() or root['bytes'] != disk:
            raise ValueError('bootstrap init/root manifest mismatch')
        if hfs:
            if manifest.get('environment') != 'QEMU virt ONLY; never flash':
                if manifest.get('environment') != 'SM-A525F/DS hardware candidate':
                    raise ValueError('unsupported HFS diagnostic environment')
                from a52q_hfs_root import hardware_root_proof
                hardware_root_proof(hfs.get('qemu_boot_proof', {}), manifest.get('kernel_sha256', ''), hfs['sha256'])
            from a52q_hfs_root import validate_hfs_test_root
            if hfs.get('volume') != validate_hfs_test_root(data[pos:pos + disk]):
                raise ValueError('HFS volume manifest mismatch')
        else:
            validate_bootstrap_init(data[pos:pos + disk])
    elif manifest.get('bootstrap_init') or manifest.get('hfs_test_root'):
        raise ValueError('bootstrap init/root manifest has no RAMDisk')


def smp_topology(evidence, count):
    """First `count` cores of the live FDT: PSCI CPU_ON via SMC, MPIDR Aff1 = core."""
    tree = Fdt((evidence / 'live.dtb').read_bytes())
    psci = [n for n in tree.nodes.values() if n.enabled() and
            {'arm,psci-1.0', 'arm,psci-0.2'} & set(n.strings('compatible'))]
    if len(psci) != 1 or psci[0].strings('method') != ['smc']:
        raise ValueError('SMP needs exactly one PSCI node using the SMC conduit')
    nodes = [n for n in tree.nodes.values()
             if n.parent is not None and n.parent.path == '/cpus' and n.strings('device_type') == ['cpu']
             and n.strings('enable-method') == ['psci']]
    if any(len(n.props.get('reg', b'')) not in (4, 8) for n in nodes):
        raise ValueError('CPU reg must be one or two cells')
    # /cpus uses #address-cells = 2 on a52q: reg is the full 64-bit MPIDR value.
    cores = sorted(int.from_bytes(n.props['reg'], 'big') for n in nodes)
    if cores != [core << 8 for core in range(8)]:
        raise ValueError(f'unexpected SM7125 core layout {[hex(c) for c in cores]}')
    if not 1 <= count <= len(cores):
        raise ValueError('unsupported CPU count')
    return cores[:count]


def hardware(evidence, console, total):
    data = (evidence / 'live.dtb').read_bytes()
    tree = Fdt(data)
    if 'a52q' not in ' '.join(tree.nodes['/'].strings('model')).lower():
        raise ValueError('evidence does not identify A52Q')
    cpu = decode_checked_console(console.read_bytes())['fields']
    if cpu['stage'] != 2 or cpu['current_el'] != 4 or cpu['exception_slot'] or cpu['sctlr'] & 5:
        raise ValueError('need an intact, fault-free EL1/MMU-off diagnostic')
    gics = [n for n in tree.nodes.values() if n.enabled() and 'arm,gic-v3' in n.strings('compatible')]
    timers = [n for n in tree.nodes.values() if n.enabled() and 'arm,armv8-timer' in n.strings('compatible')]
    if len(gics) != 1 or len(timers) != 1:
        raise ValueError('need one GIC and timer')
    gic = physical_regs(gics[0])
    if len(gic) != 2:
        raise ValueError('unsupported GIC register layout')
    timer = timers[0]
    if timer.cell('clock-frequency') != cpu['cntfrq']:
        raise ValueError('CPU timer frequency differs from FDT')
    interrupts = timer.props['interrupts']
    if len(interrupts) != 48:
        raise ValueError('unsupported architected timer interrupt binding')
    kind, ppi, flags = struct.unpack_from('>3I', interrupts, 24)
    if kind != 1 or ppi >= 16 or flags & 15 != 8:
        raise ValueError('virtual timer is not a level-low PPI')
    report = plan(tree, (evidence / 'iomem.txt').read_text())
    for candidate in report['candidates']:
        base = (int(candidate['base'], 16) + BLOCK - 1) & ~(BLOCK - 1)
        if base + total <= int(candidate['end_exclusive'], 16):
            check_placement(report, base, total)
            return base, gic, cpu['cntfrq'], ppi + 16, cpu['mpidr'], hashlib.sha256(data).hexdigest()
    raise ValueError('no snapshot candidate fits the requested kernel RAM budget')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--kernel', required=True, type=Path)
    p.add_argument('--evidence', required=True, type=Path)
    p.add_argument('--cpu-log', required=True, type=Path)
    p.add_argument('--out', required=True, type=Path)
    p.add_argument('--memory-mib', type=int, default=256,
                   help='kernel RAM; 256 is the early bring-up default. V66: iOS userland needs GBs (V65m starved at 255 MB)')
    p.add_argument('--bootstrap-init', type=Path,
                   help='static diagnostic PID1 from mkinit.py, served by mockfs; not Apple launchd')
    p.add_argument('--hfs-test-root', type=Path,
                   help='small fsck-checked HFS+ diagnostic RAM root; hardware additionally needs --hfs-qemu-proof')
    p.add_argument('--hfs-qemu-proof', type=Path,
                   help='QEMU result.json proving this exact kernel/root reached diagnostic PID1; hardware only')
    p.add_argument('--ufs-selftest-build', type=Path, help='successful physical shim one-block-read build.json')
    p.add_argument('--ufs-selftest-log', type=Path, help='matching CRC-checked physical read console')
    p.add_argument('--ufs-diagnostic-root', type=Path, help='small QEMU-proven HFS fixture for read-only BOOT padding')
    p.add_argument('--ufs-ios-root-plan', type=Path, help='stream-verified 16 GiB full-root plan; root stays on UFS, never embedded in BOOT/RAM')
    p.add_argument('--ios-exec-development', action='store_true',
                   help='full UFS root only: enable the DEVELOPMENT kernel iOS-platform gate; AMFI pins unchanged, no entitlements granted')
    p.add_argument('--ios-ignition-level', type=int, choices=[1],
                   help='full-root development only: use preflattened HFS cryptex/cache layout instead of APFS preboot mounting')
    p.add_argument('--ios-codesign-debug', action='store_true',
                   help='full-root development only: cs_debug=2 logs successful core signature registration; enforcement stays enabled')
    p.add_argument('--local-boot-manifest', action='store_true',
                   help='full-root development only: measured unsealed kernel/root/board namespace; no Apple IMG4 trust')
    p.add_argument('--ufs-root-qemu-proof', type=Path, help='same kernel/HFS fixture must have reached PID1 in QEMU')
    p.add_argument('--ufs-root-gpt-capture', type=Path, help='CRC-checked captured GPT and live sysfs bounds')
    p.add_argument('--display-selftest-build', type=Path, help='successful standalone physical display build.json')
    p.add_argument('--display-selftest-log', type=Path, help='matching CRC-checked physical refresh console')
    p.add_argument('--display-register-sources', type=Path, help='pinned Samsung display register sources')
    p.add_argument('--development-ui-proof-build', type=Path, help='opt-in no-SEP/CPU UI profile: CRC-confirmed A52 display build')
    p.add_argument('--development-ui-proof-log', type=Path, help='matching physical XNU refresh console; no current UI success implied')
    p.add_argument('--development-ui-recorded-profile', action='store_true',
                   help='opt-in instead of the proof pair: committed A52 splash profile, display NOT retested; kernel register guards still apply')
    p.add_argument('--development-var-plan',type=Path,help='planned separate RO var extent; installation needs new explicit approval')
    p.add_argument('--text-console',action='store_true',help='opt-in bitmap mirror of the existing console; requires guarded hardware UI profile')
    p.add_argument('--abort-reason',action='store_true',help='opt-in bounded backboardd exception-text probe')
    p.add_argument('--no-migrate',default='',help='V65: a52qnomigrate=<comma list>; kernel refuses to exec these images (e.g. migrationpluginwrapper)')
    p.add_argument('--gpu-probe',type=int,default=0,choices=range(0,14),help='GPU: a52qgpu=N Adreno 618 probe level (0 = off, 1 read-only, 5 = phase 2 GMU boot, 6 = phase 3 GX via GMU, 7 = phase 4 read-only GX registers, 8 = phase 5 zap shader via TrustZone, 9 = phase 6 SQE + CP start + secure mode off, 10 = phase 7 CP_MEM_WRITE + CACHE_FLUSH_TS fence, 11 = phase 8 2D blit fill + copy, 12 = phase 9 GPU present, 13 = phase 10 NativeAdreno core for SweetAccelerator)')
    p.add_argument('--gpu-firmware',type=Path,help='GPU levels 5-8: directory holding the pinned a618_gmu.bin (kept outside git)')
    p.add_argument('--mtl-kick',default='',help='with sweetmtl=2: a52qmtlkick=LIST, comma list of processes the kernel restarts once after the Metal accelerator is ready (kernel default SpringBoard, - = off)')
    p.add_argument('--sweetmtl',type=int,default=0,choices=range(0,3),help='GPU level 13: sweetmtl=N publishes SweetAcceleratorVK (1, Vulkan only) or the Metal IOAcceleratorES (2)')
    p.add_argument('--gpu-perf',type=int,default=1,choices=range(1,8),help='GPU level 13: a52qgpuperf=N GPU speed for clients (1 180, 2 267, 3 355, 4 430, 5 565 MHz; 6 650 and 7 750 only while the GPU sensors are cool)')
    p.add_argument('--display-sync',type=int,default=0,choices=range(0,128),help='V89r35: a52qdisp=N and a52qfbhz=60; bits 1 wait for the GPU, 2 fixed 60 Hz ticks, 4 copy while the panel link is idle, 8 refresh at every panel tick, 16 panel at 60 Hz, 32 the GPU copies finished frames, 64 the whole iOS picture scaled to the panel')
    p.add_argument('--gpu-client-mb',type=int,default=0,choices=(0,256,512,1024),help='V89r33: entitled_max_task_pmem=N, the footprint limit GPU clients are raised to')
    p.add_argument('--fast-start',action='store_true',help='V89r37: a52qboot=1 starts the GPU while XNU waits for a clock chip driver, before iOS; touch starts at 12 s')
    p.add_argument('--no-ddr-vote',action='store_true',help='V89r2: a52qddr=0 skips the A52PERF DDR/LLCC RPMh BCM vote')
    p.add_argument('--smp-cpus',type=int,default=1,choices=range(1,9),help='V62: start N cores (PSCI CPU_ON); 1 keeps the single-CPU tree')
    p.add_argument('--writable-var-development',action='store_true',help='request bounded persistent var writes; separate device approval required')
    p.add_argument('--qemu-dtb', type=Path, help='QEMU-generated virt DTB; makes a payload that phone packaging rejects')
    p.add_argument('--qemu-diagnostic', type=Path, help='matching QEMU loader diagnostic result with measured CNTFRQ')
    p.add_argument('--qemu-lowmem', action='store_true',
                   help='allocate within emulated low RAM instead of testing the phone high-RAM placement')
    a = p.parse_args()
    try:
        if a.mtl_kick and (a.sweetmtl != 2 or not re.fullmatch(r'-|[A-Za-z0-9._]+(,[A-Za-z0-9._]+)*', a.mtl_kick) or len(a.mtl_kick) > 95):
            raise ValueError('--mtl-kick needs --sweetmtl 2 and a comma list of process names (max 95 chars)')
        if a.gpu_perf != 1 and a.gpu_probe != 13:
            raise ValueError('--gpu-perf needs --gpu-probe 13')
        if a.fast_start and (a.gpu_probe != 13 or a.no_ddr_vote):
            raise ValueError('--fast-start needs --gpu-probe 13 and the DDR vote')
        if a.display_sync and a.gpu_probe != 13:
            raise ValueError('--display-sync needs --gpu-probe 13')
        if a.out.exists() or a.memory_mib < 128 or a.memory_mib > 4000 or a.memory_mib % 32:
            raise ValueError('output exists or invalid memory budget (128..4000 MiB, multiple of 32; placement still checked against the device memory map)')
        kernel = a.kernel.read_bytes()
        validate_kernel(kernel)
        if a.ios_exec_development and (not a.ufs_ios_root_plan or
                b'unentitled_ios_sim_launch' not in kernel or b'Allowing spawn of iOS binary' not in kernel):
            raise ValueError('iOS exec development option needs full root and the compiled XNU development platform gate')
        if a.ios_ignition_level is not None and (not a.ufs_ios_root_plan or not a.ios_exec_development):
            raise ValueError('ignition level 1 requires full-root development mode')
        if a.ios_codesign_debug and (not a.ufs_ios_root_plan or not a.ios_exec_development or b'cs_debug\0' not in kernel):
            raise ValueError('code-signing trace requires full-root development mode and compiled cs_debug support')
        if a.local_boot_manifest and (not a.ufs_ios_root_plan or not a.ios_exec_development):
            raise ValueError('local boot manifest requires full-root development mode')
        display_test = None
        display_args = (a.display_selftest_build, a.display_selftest_log, a.display_register_sources)
        if any(display_args):
            if not all(display_args) or a.qemu_dtb or b'A52Q display selftest: guarded kernel mapping' not in kernel:
                raise ValueError('display test needs new kernel, physical placement, proof build/log and pinned sources')
            from a52q_display_selftest import configuration as display_configuration
            display_test = display_configuration(a.evidence, a.display_register_sources,
                json.loads(a.display_selftest_build.read_text()), a.display_selftest_log.read_bytes())
        ufs_test = None
        if bool(a.ufs_selftest_build) != bool(a.ufs_selftest_log):
            raise ValueError('kernel UFS test needs both physical proof artifacts')
        if a.ufs_selftest_build:
            if a.qemu_dtb or b'A52Q UFS selftest: new kernel DMA pool' not in kernel:
                raise ValueError('UFS test needs the new kernel implementation and actual hardware placement')
            from a52q_ufs_selftest import configuration as ufs_configuration
            ufs_test = ufs_configuration(a.evidence, json.loads(a.ufs_selftest_build.read_text()),
                                         a.ufs_selftest_log.read_bytes())
        init = None
        hfs_root = None
        ufs_root = None
        root_args = (a.ufs_diagnostic_root, a.ufs_root_qemu_proof, a.ufs_root_gpt_capture)
        if any(root_args):
            if (not all(root_args) or a.qemu_dtb or not ufs_test or a.bootstrap_init or a.hfs_test_root or
                    b'A52Q UFS diagnostic root: bounded read-only BOOT tail' not in kernel):
                raise ValueError('disk root needs new kernel, UFS proof, GPT capture, QEMU root proof and no RAM root')
            from a52q_ufs_root import configuration as root_configuration
            from a52q_hfs_root import read_test_root
            ufs_root = root_configuration(a.ufs_root_gpt_capture, ufs_test, read_test_root(a.ufs_diagnostic_root),
                hashlib.sha256(kernel).hexdigest(), json.loads(a.ufs_root_qemu_proof.read_text()))
        if a.ufs_ios_root_plan:
            if (any(root_args) or a.qemu_dtb or not ufs_test or a.bootstrap_init or a.hfs_test_root or
                    b'A52Q UFS iOS root: bounded read-only userdata window' not in kernel):
                raise ValueError('full disk root needs new kernel, physical UFS proof and no diagnostic/RAM root')
            from a52q_persistent_root import bind_plan
            ufs_root = bind_plan(json.loads(a.ufs_ios_root_plan.read_text()), ufs_test,
                                 hashlib.sha256(kernel).hexdigest())
        if a.hfs_qemu_proof and (not a.hfs_test_root or a.qemu_dtb):
            raise ValueError('HFS QEMU proof is only for a physical HFS diagnostic root')
        root_path = a.bootstrap_init or a.hfs_test_root
        if a.hfs_test_root:
            if a.bootstrap_init or (not a.qemu_dtb and not a.hfs_qemu_proof):
                raise ValueError('HFS diagnostic excludes mockfs init and requires QEMU mode or matching boot proof')
            from a52q_hfs_root import validate_hfs_test_root, read_test_root
            init_data = read_test_root(a.hfs_test_root)
            hfs_root = {'sha256': hashlib.sha256(init_data).hexdigest(), 'bytes': len(init_data),
                        'volume': validate_hfs_test_root(init_data)}
            if a.hfs_qemu_proof:
                from a52q_hfs_root import hardware_root_proof
                proof_data = a.hfs_qemu_proof.read_bytes()
                hfs_root['qemu_boot_proof'] = hardware_root_proof(json.loads(proof_data),
                    hashlib.sha256(kernel).hexdigest(), hfs_root['sha256'])
                hfs_root['qemu_report_sha256'] = hashlib.sha256(proof_data).hexdigest()
        if a.bootstrap_init:
            init_data = a.bootstrap_init.read_bytes()
            validate_bootstrap_init(init_data)
            init = {'sha256': hashlib.sha256(init_data).hexdigest(), 'bytes': len(init_data),
                    'scope': 'static diagnostic PID1 via mockfs; not Apple launchd'}
        total = a.memory_mib << 20
        base, gic, hz, intid, mpidr, dt_hash = hardware(a.evidence, a.cpu_log, total)
        environment = 'SM-A525F/DS hardware candidate'
        if a.qemu_lowmem and not a.qemu_dtb:
            raise ValueError('low-memory allocation is QEMU-only')
        if bool(a.qemu_dtb) != bool(a.qemu_diagnostic):
            raise ValueError('QEMU DTB and diagnostic must be supplied together')
        if a.qemu_dtb:
            emu = Fdt(a.qemu_dtb.read_bytes())
            measured = json.loads(a.qemu_diagnostic.read_text())
            if not measured.get('scope', '').startswith('QEMU virt') or 'error' in measured:
                raise ValueError('not a successful QEMU diagnostic result')
            cpu = measured.get('loader_record', measured.get('diagnostic'))
            if not cpu or ('diagnostic' in measured and measured.get('status') != 'passed'):
                raise ValueError('QEMU diagnostic did not pass')
            gics = [n for n in emu.nodes.values() if 'arm,gic-v3' in n.strings('compatible')]
            timers = [n for n in emu.nodes.values() if 'arm,armv8-timer' in n.strings('compatible')]
            if len(gics) != 1 or len(timers) != 1 or cpu['current_el'] != 4 or cpu['exception_slot']:
                raise ValueError('unsupported QEMU GIC/timer/CPU setup')
            gic = physical_regs(gics[0])
            # QEMU may provide a separate second redistributor region for a
            # large vCPU capacity; the single boot CPU only uses the first.
            gic = gic[:2]
            kind, ppi, _ = struct.unpack_from('>3I', timers[0].props['interrupts'], 24)
            if kind != 1 or not 0 <= ppi < 16 or cpu['cntfrq'] <= 0:
                raise ValueError('invalid QEMU virtual timer')
            hz, intid, mpidr = cpu['cntfrq'], ppi + 16, cpu['mpidr']
            banks = [r for n in emu.nodes['/'].children
                     if n.strings('device_type') == ['memory'] for r in physical_regs(n)]
            if a.qemu_lowmem:
                from a52q_ramoops import configuration
                log = configuration(a.evidence)
                # Reserve generous whole software blocks around the Linux Image
                # and QEMU boot DTB; the loader independently checks actual spans.
                excluded = [(cpu['image'] & ~(BLOCK - 1),
                    (cpu['image'] + len(kernel) + (len(init_data) if root_path else 0) + 2 * BLOCK - 1) & ~(BLOCK - 1)),
                    (cpu['dtb'] & ~(BLOCK - 1), (cpu['dtb'] & ~(BLOCK - 1)) + BLOCK),
                    (log['base'], log['base'] + log['size'])]
                base = qemu_placement(banks, total, excluded)
            if not any(lo <= base and base + total <= lo + size for lo, size in banks):
                raise ValueError('QEMU RAM does not cover the payload destination')
            environment = 'QEMU virt ONLY; never flash'
        a.out.parent.mkdir(parents=True, exist_ok=True)
        local_manifest = None
        if a.local_boot_manifest:
            from a52q_boot_manifest import measurement
            local_manifest = measurement(hashlib.sha256(kernel).hexdigest(), ufs_root['sha256'], dt_hash)
        ui_profile=None
        if a.development_ui_proof_build or a.development_ui_proof_log or a.development_ui_recorded_profile:
            proof_args = (a.development_ui_proof_build, a.development_ui_proof_log)
            if ((any(proof_args) if a.development_ui_recorded_profile else not all(proof_args)) or
                    not a.ufs_ios_root_plan or not a.ios_exec_development or display_test or a.qemu_dtb):
                raise ValueError('development UI profile needs persistent hardware root and exact physical display proof')
            for marker in (b'a52q_dev_keybag',b'a52q_ui',b'A52G1 %s %08x'):
                if marker not in kernel:raise ValueError('kernel lacks opted-in development UI implementation')
            from a52q_ui_profile import configuration as ui_configuration, recorded_configuration
            if a.development_ui_recorded_profile:
                ui_profile=recorded_configuration(hashlib.sha256(kernel).hexdigest(),ufs_root['sha256'],dt_hash)
            else:
                ui_profile=ui_configuration(json.loads(a.development_ui_proof_build.read_text()),
                    a.development_ui_proof_log.read_bytes(),hashlib.sha256(kernel).hexdigest(),ufs_root['sha256'])
        if a.text_console:
            if ui_profile is None or b'A52Q text console:' not in kernel:
                raise ValueError('text console needs guarded UI profile and compiled renderer')
            ui_profile['text_console']=True
        if a.abort_reason:
            if ui_profile is None or b'A52EX1 ' not in kernel:
                raise ValueError('abort-reason probe requires guarded UI profile and compiled recorder')
            ui_profile['abort_reason']=True
        if a.development_var_plan:
            if ui_profile is None:raise ValueError('persistent development var needs the explicit UI/keybag profile')
            from a52q_persistent_data import validate_config as validate_var
            var_plan=json.loads(a.development_var_plan.read_text())
            validate_var(var_plan,ufs_root)
            if not var_plan.get('seed_files'):raise ValueError('development var lacks reviewed keybag metadata seed')
            ui_profile['var_plan']=var_plan
        if a.writable_var_development:
            if ui_profile is None or not ui_profile.get('var_plan') or b'A52W1 ' not in kernel:
                raise ValueError('var writes need the guarded full-root profile, var extent and compiled bounded writer')
            ui_profile['var_write_development']=True
        gpu_fw = gpu_zap = gpu_sqe = None
        if (a.gpu_probe >= 5) != bool(a.gpu_firmware):
            raise ValueError('GPU levels 5-13 and --gpu-firmware go together')
        if a.sweetmtl and a.gpu_probe < 13:
            raise ValueError('--sweetmtl needs GPU level 13 (phase 10)')
        if a.gpu_firmware:
            if b'A52GPU: no GMU firmware in the ADT' not in kernel:
                raise ValueError('kernel lacks the GPU phase 2 GMU loader')
            gpu_fw = (a.gpu_firmware / GMU_FW_NAME).read_bytes()
            if a.gpu_probe >= 8:
                if b'A52GPU: no zap shader in the ADT' not in kernel:
                    raise ValueError('kernel lacks the GPU phase 5 zap loader')
                gpu_zap = ((a.gpu_firmware / ZAP_MDT_NAME).read_bytes(), (a.gpu_firmware / ZAP_B02_NAME).read_bytes())
            if a.gpu_probe >= 9:
                if b'A52GPU: no SQE microcode in the ADT' not in kernel:
                    raise ValueError('kernel lacks the GPU phase 6 CP start')
                gpu_sqe = (a.gpu_firmware / SQE_NAME).read_bytes()
            if a.gpu_probe >= 10 and b'A52GPU: step 17 next: CP_MEM_WRITE' not in kernel:
                raise ValueError('kernel lacks the GPU phase 7 fence')
            if a.gpu_probe >= 11 and b'A52GPU: step 19 next: 2D engine solid fill' not in kernel:
                raise ValueError('kernel lacks the GPU phase 8 blit')
            if a.gpu_probe >= 12 and b'A52GPU: step 22 next: map the AppleCLCD shadow' not in kernel:
                raise ValueError('kernel lacks the GPU phase 9 present')
            if a.gpu_probe >= 13 and b'A52GPU: step 23 next: NativeAdreno core' not in kernel:
                raise ValueError('kernel lacks the GPU phase 10 NativeAdreno core')
            gpu_fw_node(gpu_fw, gpu_zap, gpu_sqe)
        tree_path = a.out.with_suffix('.adt')
        smp_mpidrs = None
        if a.no_migrate and (len(a.no_migrate) > 95 or not re.fullmatch(r'[A-Za-z0-9_.-]+(,[A-Za-z0-9_.-]+)*', a.no_migrate)):
            raise ValueError('--no-migrate takes a comma list of process names (max 95 chars)')
        if a.smp_cpus > 1:
            if a.qemu_dtb:
                raise ValueError('SMP is hardware-only; QEMU keeps the single-CPU tree')
            smp_mpidrs = smp_topology(a.evidence, a.smp_cpus)
        tree_path.write_bytes(adt.serialize(make_adt(base, total, gic, hz, intid, mpidr,
            ufs_test=ufs_test, display_test=display_test, ufs_root=ufs_root, local_boot_manifest=local_manifest, development_ui_profile=ui_profile,
            smp_mpidrs=smp_mpidrs, gpu_fw=gpu_fw, gpu_zap=gpu_zap, gpu_sqe=gpu_sqe)))
        boot_args = (f'debug=0xc serial=3 cpus={a.smp_cpus} keepsyms=1 -v -noprogress rd=' +
                                       ('a52ios0' if a.ufs_ios_root_plan else 'a52root0' if ufs_root else 'md0') +
                                       (' unentitled_ios_sim_launch=1' if a.ios_exec_development else '') +
                                       (' ignition_level=1' if a.ios_ignition_level is not None else '') +
                                       (' cs_debug=2' if a.ios_codesign_debug else '') +
                                       (' a52q_dev_keybag=1 a52q_ui=1' if ui_profile else '')+
                                       (' a52q_text_console=1' if a.text_console else '')+
                                       (' a52qscan=backboardd' if a.abort_reason else '')+
                                       (' a52qvarwrite=1' if a.writable_var_development else '')+
                                       (f' a52qnomigrate={a.no_migrate}' if a.no_migrate else '')+
                                       (f' a52qgpu={a.gpu_probe}' if a.gpu_probe else '')+
                                       (f' sweetmtl={a.sweetmtl}' if a.sweetmtl else '')+
                                       (f' a52qmtlkick={a.mtl_kick}' if a.mtl_kick else '')+
                                       (' a52qddr=0' if a.no_ddr_vote else '')+
                                       (f' a52qgpuperf={a.gpu_perf}' if a.gpu_perf != 1 else '')+
                                       (f' entitled_max_task_pmem={a.gpu_client_mb}' if a.gpu_client_mb else '')+
                                       (f' a52qdisp={a.display_sync} a52qfbhz=60' if a.display_sync else '')+
                                       (' a52qboot=1 a52qtouchdelay=12' if a.fast_start else ''))
        payload, info = mkpayload.build(str(a.kernel), str(tree_path), boot_args,
                                       ramdisk_path=str(root_path) if root_path else None)
        report = {'target': 'A52Q', 'smp_cpus': a.smp_cpus, 'boot_args': boot_args, 'status': 'bootstrap payload; physical RAM access not yet verified',
                  'environment': environment,
                  'phys_base': hex(base), 'mem_size': hex(total - PANIC), 'panic_log_size': hex(PANIC),
                  'live_dtb_sha256': dt_hash, 'kernel_sha256': hashlib.sha256(kernel).hexdigest(),
                  'cpu_log_sha256': hashlib.sha256(a.cpu_log.read_bytes()).hexdigest(),
                  'payload_sha256': hashlib.sha256(payload).hexdigest(), 'macho': info,
                  'timer_hz': hz, 'virtual_timer_intid': intid, 'gic_reg': gic,
                  'root_filesystem': 'HFS+ diagnostic RAM root; not Apple userland' if hfs_root else
                                     'mockfs RAM disk with static diagnostic init' if init else
                                     'none yet; rd=md0 is intentional next-stage boot target'}
        if init:
            report['bootstrap_init'] = init
        if hfs_root:
            report['hfs_test_root'] = hfs_root
        if ufs_test:
            report['ufs_selftest'] = ufs_test
        if ufs_root:
            if a.ufs_ios_root_plan:
                report['ufs_ios_root'] = ufs_root
                report['root_filesystem'] = 'read-only full HFS image on userdata; Apple launchd attempt, not an execution claim'
            else:
                report['ufs_diagnostic_root'] = ufs_root
                report['root_filesystem'] = 'read-only HFS diagnostic fixture in BOOT tail, no RAM root or Apple userland'
        if display_test:
            report['display_selftest'] = display_test
        if a.ios_exec_development:
            report['ios_exec_development'] = True
            report['exec_platform_mode'] = 'XNU development iOS-platform gate; AMFI hash pins and page checks remain; no entitlements granted'
        if a.ios_ignition_level is not None:
            report['ios_ignition_level'] = a.ios_ignition_level
        if a.ios_codesign_debug:
            report['ios_codesign_debug'] = 2
        if local_manifest is not None:
            report['local_boot_manifest'] = local_manifest
        if ui_profile is not None: report['development_ui_profile']=ui_profile
        if gpu_fw is not None:
            report['gpu_firmware'] = {'file': GMU_FW_NAME, 'bytes': len(gpu_fw), 'sha256': GMU_FW_SHA256,
                                      'source': 'phone /vendor/firmware; embedded in ADT /a52q-gpu-fw, not in git'}
            if gpu_zap is not None:
                report['gpu_firmware'].update(zap_mdt_sha256=ZAP_MDT_SHA256, zap_b02_sha256=ZAP_B02_SHA256)
            if gpu_sqe is not None:
                report['gpu_firmware'].update(sqe_sha256=SQE_SHA256)
        validate_payload(payload, report)
        a.out.write_bytes(payload)
        a.out.with_suffix(a.out.suffix + '.json').write_text(json.dumps(report, indent=2) + '\n')
        print(json.dumps(report, indent=2))
    except (OSError, ValueError, KeyError, AssertionError, struct.error, IndexError) as exc:
        p.exit(1, f'A52 payload rejected: {exc}\n')


if __name__ == '__main__':
    main()
