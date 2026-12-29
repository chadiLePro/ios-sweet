#!/usr/bin/env python3
"""Apply the A52 bootstrap overlay AFTER the existing 81 patches.

Only reviewed software-provider guards are shared. SWEET remains undefined on
A52, so its UFS/persistent-log/USB/SPMI/display drivers stay out; V70 includes
A52 key/touch bodies (a52q_keys.c, a52q_touch.c) and shares RPMh (allowlisted);
only the Redmi PSCI SMP path (0065/0078) is shared, driven by A52CPU.cpp.
The original patch set and Redmi target remain usable without this overlay.
"""
from pathlib import Path
import argparse
import hashlib
import json
import re
import struct
import zlib
import static_init
import exit_trace
import kick_trace
import display_trace
import display_60
import surface_lock
import keybag_trace
import software_ui
import data_fstab
import text_console
import graphics_trace
import hfs_atomic_write
import hfs_clone_copy

HERE = Path(__file__).resolve().parent

# Portable providers and bootstrap support, not Qualcomm device drivers.
COMMON = [
    'iokit/Kernel/IOService.cpp',
    'bsd/kern/kern_trustcache.c', 'bsd/sys/pthread_internal.h',
    'bsd/pthread/sweet_pthread_synch.c', 'bsd/pthread/sweet_pthread_support.c',
    'bsd/pthread/sweet_pthread_init.c',
    'osfmk/prng/prng_random.c', 'osfmk/prng/entropy.c', 'osfmk/vm/vm_kern.c',
    'osfmk/kern/debug.c', 'pexpert/arm/pe_fiq.c', 'pexpert/pexpert/arm/protos.h', 'osfmk/arm64/sleh.c',
    'libkern/crypto/corecrypto_aes.c', 'libkern/crypto/corecrypto_md5.c',
    'libkern/crypto/corecrypto_sha1.c', 'libkern/crypto/corecrypto_sha2.c',
    # V75: rate-limit 'hfs: set hardlink bit' (879 lines per boot pushed crash
    # records out of the RAM console ring).
    'bsd/sweet_hfs/core/hfs_catalog.c',
    # V75: syscall 435 pid_hibernate. SpringBoard calls it after every app
    # transition (-[SBToAppsWorkspaceTransaction _didComplete]); the macOS
    # config made it nosys, so SIGSYS killed SpringBoard (3/3 V74 reports).
    'bsd/kern/syscalls.master', 'bsd/vm/vm_unix.c',
    # V85: hw.machine. The macOS-config kludge answered "iPad8,6" to every iOS
    # process (crash reports' modelCode); 0059 already excluded SWEET, so A52Q
    # now also reads the ADT model (iPhone10,3) / compatible (D22AP).
    'bsd/kern/kern_mib.c',
] + ['libkern/crypto/sweet_' + name + '.c' for name in (
    'aes', 'aes_ct', 'aes_ct_enc', 'aes_ct_dec', 'aes_ct_cbcenc', 'aes_ct_cbcdec',
    'md5', 'sha1', 'sha2big', 'enc32le', 'enc32be', 'enc64be',
    'dec32le', 'dec32be', 'dec64be')]


def apply(root, filesystem='mockfs'):
    if filesystem not in ('mockfs', 'hfs'):
        raise ValueError('unsupported A52 filesystem configuration')
    changes = {}
    originals = {}

    def read(name):
        if name not in originals:
            originals[name] = (root / name).read_text()
        return changes.get(name, originals[name])

    def replace(name, old, new, count=1):
        text = read(name)
        if text.count(old) != count:
            raise ValueError(f'{name}: expected {count} occurrences of {old!r}, got {text.count(old)}')
        changes[name] = text.replace(old, new)

    for name in COMMON:
        text = read(name)
        for macro in ('SWEET', 'ARM64_BOARD_CONFIG_SWEET'):
            # Including !defined: negate the entire disjunction, not one arm.
            text = text.replace(f'defined({macro})', f'(defined({macro}) || defined(ARM64_BOARD_CONFIG_A52Q))')
        if text == read(name):
            raise ValueError(f'{name}: expected portable provider guard missing')
        changes[name] = text
    changes[static_init.TARGET] = static_init.transform(read(static_init.TARGET))
    changes[exit_trace.TARGET] = exit_trace.transform(read(exit_trace.TARGET))
    changes[exit_trace.REGISTER_TARGET] = exit_trace.exception(read(exit_trace.REGISTER_TARGET))
    # V89r23: trace the exit of a Metal-kick victim (inert until the kick arms it).
    changes[kick_trace.EXIT] = kick_trace.exit_c(read(kick_trace.EXIT))
    changes[kick_trace.TASK] = kick_trace.task_c(read(kick_trace.TASK))
    changes[keybag_trace.VFS] = keybag_trace.vfs(read(keybag_trace.VFS))
    # V85: clonefile fallback for regular files on HFS (installd staging).
    changes[hfs_clone_copy.TARGET] = hfs_clone_copy.transform(read(hfs_clone_copy.TARGET))
    changes[hfs_atomic_write.TARGET]=hfs_atomic_write.transform(read(hfs_atomic_write.TARGET))
    changes[keybag_trace.IOKIT] = keybag_trace.iokit(read(keybag_trace.IOKIT))
    changes[keybag_trace.IOKIT] = graphics_trace.iokit(read(keybag_trace.IOKIT))
    changes[kick_trace.IOKIT] = kick_trace.iokit(read(kick_trace.IOKIT))
    for ui_name in software_ui.PINS:
        ui_path='iokit/Kernel/arm/'+ui_name
        changes[ui_path]=software_ui.transform(ui_name,read(ui_path))
    # V89r25: display-start checkpoints (inert until the Metal kick arms the trace).
    changes[display_trace.TARGET]=display_trace.transform(read(display_trace.TARGET))
    changes[display_60.TARGET]=display_60.transform(changes[display_60.TARGET])
    changes[surface_lock.TARGET]=surface_lock.transform(changes[surface_lock.TARGET])
    hid_path='iokit/Kernel/arm/hid/SweetHID.cpp'
    hid=read(hid_path)
    if hashlib.sha256(hid.encode()).hexdigest()!='cb8afe01c324d084d95e46bfe42575a2e1200f07155326bdd1448ee4c71ccb8a':
        raise ValueError('reviewed shared HID source changed')
    # V70 input: the A52 uses the Redmi's SweetHIDButtons/SweetHIDTouch event
    # services. V76: like the framebuffer, touch maps the 1080x2400 panel into
    # the presented 1125x2436 iPhone X display (sweetfb_native=1 reverts both);
    # 360x800 points had no UIKit status bar provider (red rdar://45025538 bar
    # once V75's gesture UI was enabled).
    native_parse='\tPE_parse_boot_argn("sweetfb_native", &native, sizeof(native));\n'
    if hid.count(native_parse)!=1:
        raise ValueError('SweetHID native-size parse changed')
    changes[hid_path]=hid+'\n#if defined(A52Q)\n#include "A52HIDDigitizer.inc"\n#endif\n'
    changes['iokit/Kernel/arm/hid/A52HIDDigitizer.inc']=(HERE/'A52HIDDigitizer.inc').read_text()
    # V70 input drivers: A52 bodies are included ahead of the SWEET-guarded
    # Redmi bodies, which stay compiled out. RPMh is shared with an A52 allowlist.
    for name in ('keys','touch'):
        replace(f'bsd/dev/sweet_{name}.c', '#if defined(ARM64_BOARD_CONFIG_SWEET)',
                f'#if defined(ARM64_BOARD_CONFIG_A52Q)\n#include "a52q_{name}.c"\n#endif\n#if defined(ARM64_BOARD_CONFIG_SWEET)')
        changes[f'bsd/dev/a52q_{name}.c']=(HERE/f'a52q_{name}.c').read_text()
    # V86 USB networking: CDC-NCM device on the DWC3 (a52q_usb.c, a52q_ncm.h),
    # included ahead of the SWEET-guarded Redmi body like keys/touch.
    replace('bsd/dev/sweet_usb.c', '#if defined(ARM64_BOARD_CONFIG_SWEET)',
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n#include "a52q_usb.c"\n#endif\n#if defined(ARM64_BOARD_CONFIG_SWEET)')
    for name in ('a52q_usb.c', 'a52q_ncm.h'):
        changes['bsd/dev/'+name]=(HERE/name).read_text()
    replace('bsd/dev/sweet_rpmh.c', '#if defined(ARM64_BOARD_CONFIG_SWEET)',
            '#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_A52Q)')
    # V88 speed: DDR/LLCC BCM max vote (sweet_rpmh_bcm_max), reusing the RSC helpers.
    replace('bsd/dev/sweet_rpmh.c', '#endif /* ARM64_BOARD_CONFIG_SWEET */',
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n#include "a52q_rpmh_bcm.c"\n#include "a52q_gpu.c"\n#endif\n#endif /* ARM64_BOARD_CONFIG_SWEET */')
    changes['bsd/dev/a52q_rpmh_bcm.c']=(HERE/'a52q_rpmh_bcm.c').read_text()
    # GPU phase 1 (docs/A52Q-GPU.md): Adreno 618 CX power probe, off unless a52qgpu=N.
    changes['bsd/dev/a52q_gpu.c']=(HERE/'a52q_gpu.c').read_text()
    # GPU phase 10: SweetAccelerator (A52Accelerator.cpp, included by A52PlatformExpert.cpp)
    # speaks the NativeAdreno ABI of the vendored Metal userland, header copied verbatim.
    changes['iokit/Kernel/arm/A52Accelerator.cpp']=(HERE/'A52Accelerator.cpp').read_text()
    changes['iokit/Kernel/arm/A52GPUABI.h']=(HERE.parents[1]/'userland'/'metal2'/'turnip'/'NativeAdrenoABI.h').read_text()
    # A52 touch rails (live DT): avdd PM6150L L7C 3.0 V, dvdd PM6150 L10A 1.8 V.
    replace('bsd/dev/sweet_rpmh.c', '\tif (!res || strcmp(res, "ldoc11") || mv < 2950 || mv > 3400) {',
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '\tif (!res || !((!strcmp(res, "ldoc7") && mv >= 2950 && mv <= 3100) ||\n'
            '\t    (!strcmp(res, "ldoa10") && mv >= 1750 && mv <= 1850) ||\n'
            # V86 QUSB2 PHY rails (live DT qusb@88e3000): vdd L4A 0.88-0.9 V,
            # vdda18 L11A 1.8 V, vdda33 L17A 3.075 V.
            '\t    (!strcmp(res, "ldoa4") && mv >= 870 && mv <= 900) ||\n'
            '\t    (!strcmp(res, "ldoa11") && mv >= 1750 && mv <= 1850) ||\n'
            '\t    (!strcmp(res, "ldoa17") && mv >= 3000 && mv <= 3100))) {\n'
            '#else\n'
            '\tif (!res || strcmp(res, "ldoc11") || mv < 2950 || mv > 3400) {\n'
            '#endif')
    for ui_name in ('a52q_ui_bridge.h','a52q_ui_copy.h','A52DevelopmentPower.cpp','a52q_fb_console.h'):
        changes['iokit/Kernel/arm/'+ui_name]=(HERE/ui_name).read_text()
    for ui_name in ('a52q_ui_bridge.c','a52q_ui_profile.h','a52q_ui_bridge.h'):
        changes['bsd/dev/'+ui_name]=(HERE/ui_name).read_text()
    replace('bsd/conf/files', 'bsd/dev/sweet_ufs.c\t\t\tstandard\n',
            'bsd/dev/sweet_ufs.c\t\t\tstandard\nbsd/dev/a52q_ui_bridge.c\t\tstandard\n')
    for name in ('a52q_fb_console.c','a52q_fb_console.h','a52q_text_grid.h','a52q_boot_logo.h'):
        changes['bsd/dev/'+name]=(HERE/name).read_text()
    replace('bsd/conf/files', 'bsd/dev/sweet_ufs.c\t\t\tstandard\n',
            'bsd/dev/sweet_ufs.c\t\t\tstandard\nbsd/dev/a52q_fb_console.c\t\tstandard\n')

    replace('bsd/kern/sweet_amfi.c', '#if defined(ARM64_BOARD_CONFIG_SWEET)',
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n#include "a52q_amfi.c"\n#endif\n#if defined(ARM64_BOARD_CONFIG_SWEET)')
    replace('iokit/Kernel/arm/SweetEntitlements.cpp', '#if defined(SWEET)', '#if defined(SWEET) || defined(A52Q)')
    replace('bsd/vfs/kpi_vfs.c', '#if defined(ARM64_BOARD_CONFIG_SWEET)', '#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_A52Q)')
    changes['bsd/kern/a52q_amfi.c'] = (HERE / 'a52q_amfi.c').read_text()
    changes['bsd/kern/a52q_root_code_catalog.h'] = (HERE / 'a52q_root_code_catalog.h').read_text()
    for destination in ('bsd/kern', 'iokit/Kernel/arm'):
        changes[destination + '/a52q_boot_cache_policy.h'] = (HERE / 'a52q_boot_cache_policy.h').read_text()
    replace('bsd/dev/sweet_ufs.c', '#if defined(ARM64_BOARD_CONFIG_SWEET)',
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n#include "a52q_ufs.c"\n#endif\n#if defined(ARM64_BOARD_CONFIG_SWEET)')
    changes['bsd/dev/a52q_ufs.c'] = (HERE / 'a52q_ufs.c').read_text()
    changes['bsd/dev/a52q_data_proxy.c']=(HERE/'a52q_data_proxy.c').read_text()
    changes['bsd/dev/a52q_var_bounds.h']=(HERE/'a52q_var_bounds.h').read_text()
    # V65 sampler, osfmk half: appended after the SWEET block of exception.c.
    changes['osfmk/kern/a52q_sample.inc']=(HERE/'a52q_sample.inc').read_text()
    replace('osfmk/kern/exception.c', '#endif /* ARM64_BOARD_CONFIG_SWEET */\n',
            '#endif /* ARM64_BOARD_CONFIG_SWEET */\n#if defined(ARM64_BOARD_CONFIG_A52Q)\n#include "a52q_sample.inc"\n#endif\n')
    # V65 migration skip: boot-arg a52qnomigrate (default off), see a52q_data_proxy.c.
    replace('bsd/kern/kern_exec.c', '\t/* call the launch constraints hook */\n',
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '\t{\n'
            '\t\textern int a52q_exec_denied(const char *);\n'
            '\t\tif (a52q_exec_denied(p->p_name)) {\n'
            '\t\t\tsignature_failure_reason = os_reason_create(OS_REASON_EXEC, EXEC_EXIT_REASON_SECURITY_POLICY);\n'
            '\t\t\terror = EPERM;\n'
            '\t\t\tgoto done;\n'
            '\t\t}\n'
            '\t}\n'
            '#endif\n'
            '\t/* call the launch constraints hook */\n')
    for name in ('a52q_ufs_var_write.c','a52q_var_write_protocol.h','a52q_var_write_plan.h'):
        changes['bsd/dev/'+name]=(HERE/name).read_text()
    replace('bsd/conf/files', 'bsd/dev/sweet_ufs.c\t\t\tstandard\n',
            'bsd/dev/sweet_ufs.c\t\t\tstandard\nbsd/dev/a52q_data_proxy.c\t\tstandard\n')
    changes['bsd/dev/a52q_display.c'] = (HERE / 'a52q_display.c').read_text()
    changes['bsd/dev/a52q_display_pattern.h'] = (HERE.parents[1] / 'shim/a52q/display_pattern.h').read_text()
    replace('bsd/conf/files', 'bsd/dev/sweet_ufs.c\t\t\tstandard\n',
            'bsd/dev/sweet_ufs.c\t\t\tstandard\nbsd/dev/a52q_display.c\t\t\tstandard\n')
    for name in ('a52q_ufs_disk.c', 'a52q_ufs_bounds.h', 'a52q_bootfs.c'):
        changes['bsd/dev/' + name] = (HERE / name).read_text()
    # Append an optional separate data entry; original mounted root wire and
    # transport remain identical. No var node means byte-identical old output.
    changes['bsd/dev/a52q_bootfs.c']=data_fstab.transform(changes['bsd/dev/a52q_bootfs.c'])
    for name in ('ufs_nop_protocol.h', 'ufs_read_protocol.h'):
        changes['bsd/dev/a52q_' + name] = (HERE.parents[1] / 'shim/a52q' / name).read_text()
    replace('bsd/kern/bsd_init.c', '\tvfsinit();\n',
            '\tvfsinit();\n#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '\textern void a52q_ufs_selftest(void);\n\ta52q_ufs_selftest();\n'
            '\textern void a52q_display_selftest(void);\n\ta52q_display_selftest();\n#endif\n')
    # Observed on disk-root v2: HFS mounts, then FSIOC_KERNEL_ROOTAUTH panics.
    # A RAM root bypasses this path. Permit only our published, read-only UFS
    # root; leave every other A52 root and the Redmi policy unchanged.
    replace('bsd/kern/bsd_init.c',
            '\t\t\t\tpanic("rootvp not authenticated after mounting");',
            '''#if defined(ARM64_BOARD_CONFIG_A52Q)
                extern int a52q_ufs_rootdev(dev_t *dev);
                dev_t a52_root;
                if (a52q_ufs_rootdev(&a52_root) == 0 && a52_root == rootdev &&
                    (mountlist.tqh_first->mnt_flag & MNT_RDONLY)) {
                    printf("A52Q: verified read-only UFS root is UNSEALED (rootauth error %d)\\n", autherr);
                } else
#endif
                panic("rootvp not authenticated after mounting");''')
    # Full-root cache registration succeeds, then vm_unix rejects the missing
    # macOS SF_RESTRICTED vnode flag (trial ios-ufs-v3). Preserve all later
    # directory, signature-range and executable-page checks and all other boards.
    replace('bsd/vm/vm_unix.c',
            '\t\t\tif (!(va.va_flags & SF_RESTRICTED)) {',
            '\t\t\tif (!(va.va_flags & SF_RESTRICTED)\n'
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '                && !a52q_cache_root_mapping_allowed(srfmp->vp, rdir_vp)\n'
            '#endif\n'
            '            ) {')
    replace('bsd/vm/vm_unix.c', '#include <sys/xattr.h>\n',
            '#include <sys/xattr.h>\n#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            'extern int a52q_cache_root_mapping_allowed(vnode_t vp, vnode_t root);\n#endif\n')
    # Observe Apple's existing PID1-only, one-shot main-entry signal. This does
    # not set the sysctl, start a service or substitute diagnostic PID1.
    replace('bsd/kern/kern_exit.c',
            '\treturn sysctl_handle_int(oidp, &initproc_spawned, 0, req);',
            '\tint error = sysctl_handle_int(oidp, &initproc_spawned, 0, req);\n'
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '    extern int a52q_ufs_root_named(const char *name);\n'
            '    if (!error && req->newptr && initproc_spawned == 1 && a52q_ufs_root_named("a52ios0")) {\n'
            '        for (unsigned i = 0; i < 3; i++)\n'
            '            printf("A52Q: PID1 set kern.initproc_spawned=1 (launchd main marker)\\n");\n'
            '    }\n#endif\n\treturn error;')
    # Observed V10: macOS runtime defaults ignore load_code_signature failures,
    # allowing an unapproved helper to execute. Enable both exec rejection and
    # VM page enforcement for A52 through its normal early read-only defaults.
    # CONFIG_ENFORCE_SIGNED_CODE has a separate dylinker-platform contract.
    replace('bsd/kern/kern_cs.c',
            '#if CONFIG_ENFORCE_SIGNED_CODE\n#define DEFAULT_CS_SYSTEM_ENFORCEMENT_ENABLE 1',
            '#if CONFIG_ENFORCE_SIGNED_CODE || defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '#define DEFAULT_CS_SYSTEM_ENFORCEMENT_ENABLE 1')
    replace('bsd/kern/kern_cs.c',
            '\tPE_parse_boot_argn("cs_debug", &cs_debug, sizeof(cs_debug));',
            '\tPE_parse_boot_argn("cs_debug", &cs_debug, sizeof(cs_debug));\n'
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '    printf("A52Q signing enforcement: system=%d process=%d\\n",\n'
            '        cs_system_enforcement_enable, cs_process_enforcement_enable);\n'
            '#endif')
    root_hook = '''#if defined(ARM64_BOARD_CONFIG_A52Q)
    if (strcmp(rdBootVar, "a52root0") == 0 || strcmp(rdBootVar, "a52ios0") == 0) {
        extern int a52q_ufs_rootdev(dev_t *dev);
        extern int a52q_ufs_root_named(const char *name);
        OSSafeReleaseNULL(matching);
        int error = a52q_ufs_rootdev(root);
        if (error || !a52q_ufs_root_named(rdBootVar)) panic("IOFindBSDRoot: A52 read-only disk unavailable: %d", error);
        strlcpy(rootName, rdBootVar, rootNameSize);
        *oflags = 0;
        goto iofrootx;
    }
#endif

'''
    replace('iokit/bsddev/IOKitBSDInit.cpp',
            '#if defined(ARM64_BOARD_CONFIG_SWEET)\n//\n//\tSWEET: root on a GPT partition',
            root_hook + '#if defined(ARM64_BOARD_CONFIG_SWEET)\n//\n//\tSWEET: root on a GPT partition')

    replace('makedefs/MakeInc.def', 'VMAPPLE SWEET\n', 'VMAPPLE SWEET A52Q\n')
    replace('makedefs/MakeInc.def', 'ifneq ($(CURRENT_MACHINE_CONFIG),SWEET)',
            'ifeq ($(filter SWEET A52Q,$(CURRENT_MACHINE_CONFIG)),)')
    replace('makedefs/MakeInc.def', 'MACHINE_FLAGS_ARM64_SWEET =',
            'MACHINE_FLAGS_ARM64_A52Q = -DARM64_BOARD_CONFIG_A52Q -march=armv8.2-a+crypto\nMACHINE_FLAGS_ARM64_SWEET =')
    for name in ('bsd/conf/Makefile.template', 'libkern/conf/Makefile.template'):
        replace(name, 'ifeq ($(CURRENT_MACHINE_CONFIG),SWEET)',
                'ifneq ($(filter SWEET A52Q,$(CURRENT_MACHINE_CONFIG)),)')
    # Upstream lists this diagnostic as standard, while its task-side half is
    # SWEET-only. A52 does not expose the matching /dev/mem ioctl or need it.
    replace('bsd/conf/files', 'bsd/dev/sweet_sample.c\t\t\tstandard\n', '')
    changes['config/MASTER.arm64.a52q'] = read('config/MASTER.arm64.sweet').replace(
        '# sweet (Redmi Note 10 Pro, SM7150):', '# a52q (Samsung SM-A525F/DS, SM7125):')
    if filesystem == 'mockfs':
        changes['config/MASTER.arm64.a52q'] = changes['config/MASTER.arm64.a52q'].replace(
            ' mockfs sweet_hfs ', ' mockfs ')
    # The optional hfs feature reuses Apple's staged OSS filesystem and its
    # software-only VFS glue. SWEET_HFS is a filesystem option, not the SWEET
    # board macro: it enables no UFS/USB/display/clock drivers. Content protection
    # is disabled by the reviewed kext compatibility header; use plain test data.
    replace('pexpert/pexpert/arm64/board_config.h', '#ifdef ARM64_BOARD_CONFIG_SWEET',
            '#ifdef ARM64_BOARD_CONFIG_A52Q\n#include <pexpert/arm64/A52Q.h>\n'
            '#define MAX_L2_CLINE 6\n#define MAX_CPUS 8\n#define MAX_CPU_CLUSTERS 1\n'
            '#define CORE_NCTRS 8\n#endif\n\n#ifdef ARM64_BOARD_CONFIG_SWEET')
    replace('pexpert/pexpert/arm64/Makefile', '\tSWEET.h', '\tSWEET.h \\\n\tA52Q.h')
    changes['pexpert/pexpert/arm64/A52Q.h'] = (HERE / 'A52Q.h').read_text()
    replace('osfmk/arm64/proc_reg.h', '#elif defined (SWEET)', '#elif defined (SWEET) || defined(A52Q)')
    replace('osfmk/arm64/machine_routines.c', '#if defined(SWEET)\n/*\n * sweet: arm_vm_init()',
            '#if defined(SWEET) || defined(A52Q)\n/*\n * sweet: arm_vm_init()')
    replace('osfmk/arm64/sweet_early.h', '#if defined(SWEET)', '#if defined(SWEET) || defined(A52Q)')
    # This source is already in files.arm64. Preserve the Redmi implementation.
    replace('osfmk/arm64/sweet_early.c', '#if defined(SWEET)',
            '#if defined(A52Q)\n#include "a52q_early.c"\n#endif\n\n#if defined(SWEET)')
    changes['osfmk/arm64/a52q_early.c'] = text_console.early((HERE / 'a52q_early.c').read_text())
    changes['osfmk/arm64/a52q_fb_console.h']=(HERE/'a52q_fb_console.h').read_text()
    # Keep independent implementations in the two existing build units, whose
    # Redmi bodies remain guarded by SWEET. No change to the original patches.
    for stem in ('A52PlatformExpert', 'A52CPU'):
        legacy = {'A52PlatformExpert': 'SweetPlatformExpert', 'A52CPU': 'SweetCPU'}[stem]
        replace(f'iokit/Kernel/arm/{legacy}.cpp', '#if defined(SWEET)',
                f'#if defined(A52Q)\n#include "{stem}.cpp"\n#endif\n\n#if defined(SWEET)')
        changes[f'iokit/Kernel/arm/{stem}.cpp'] = (HERE / f'{stem}.cpp').read_text()
    replace('iokit/KernelConfigTables.cpp', '#if defined(ARM64_BOARD_CONFIG_SWEET)',
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '    " { \'IOClass\' = A52PlatformExpert; \'IOProviderClass\' = IOPlatformExpertDevice;"\n'
            '    "   \'IONameMatch\' = \'samsung,a52q\'; \'IOProbeScore\' = 10000:32; },"\n'
            '    " { \'IOClass\' = A52CPU; \'IOProviderClass\' = IOPlatformDevice;"\n'
            '    "   \'IONameMatch\' = \'ARM,v8\'; \'IOProbeScore\' = 10000:32; },"\n'
            '    " { \'IOClass\' = IOCoreSurfaceRoot; \'IOProviderClass\' = IOResources; \'IOMatchCategory\' = IOCoreSurfaceRoot; },"\n'
            '    " { \'IOClass\' = AppleCLCD; \'IOProviderClass\' = IOPlatformDevice; \'IONameMatch\' = \'a52q,display\'; },"\n'
            '    " { \'IOClass\' = SweetHIDButtons; \'IOProviderClass\' = IOResources; \'IOMatchCategory\' = SweetHIDButtons; },"\n'
            '    " { \'IOClass\' = SweetHIDTouch; \'IOProviderClass\' = IOResources; \'IOMatchCategory\' = SweetHIDTouch; },"\n'
            '    " { \'IOClass\' = A52QInput; \'IOProviderClass\' = IOResources; \'IOMatchCategory\' = A52QInput; },"\n'
            '    " { \'IOClass\' = IOWatchdog; \'IOProviderClass\' = IOResources; \'IOMatchCategory\' = IOWatchdog; },"\n'
            '#endif\n#if defined(ARM64_BOARD_CONFIG_SWEET)')
    # Read-only software observation of CPU signal state (SGI1 delivery check).
    replace('osfmk/arm64/cpu.c', '#if defined(SWEET)\n/* Bring-up observer:',
            '#if defined(SWEET) || defined(A52Q)\n/* Bring-up observer:')
    # V62 SMP: the same Kryo core layout and PSCI conduit as the Redmi, so
    # reuse its booted 0065/0078 secondary path (A52CPU.cpp drives it):
    # PoC cleans of reset data, MPIDR Aff1:Aff0 in the reset vector, the
    # physical PSCI entry stub, cpus=N clamp and per-core topology fields.
    replace('osfmk/arm64/cpu.c', '#if defined(SWEET)\n\t\t/* The reset stub loads these',
            '#if defined(SWEET) || defined(A52Q)\n\t\t/* The reset stub loads these')
    replace('osfmk/arm64/start.s', '#if HAS_CLUSTER || defined(SWEET)\n',
            '#if HAS_CLUSTER || defined(SWEET) || defined(A52Q)\n')
    replace('osfmk/arm64/start.s', '#if defined(SWEET)\n/* PSCI CPU_ON entry (physical)',
            '#if defined(SWEET) || defined(A52Q)\n/* PSCI CPU_ON entry (physical)')
    replace('osfmk/arm64/machine_routines.c', '#if defined(SWEET)\n\t/* Opt in to SMP:',
            '#if defined(SWEET) || defined(A52Q)\n\t/* Opt in to SMP:')
    replace('osfmk/arm64/machine_routines.c', '#if defined(SWEET)\n\t\t/* Aff1 encodes the core',
            '#if defined(SWEET) || defined(A52Q)\n\t\t/* Aff1 encodes the core')
    changes['pexpert/arm/a52q_serial.inc'] = (HERE / 'a52q_serial.inc').read_text()
    replace('pexpert/arm/pe_serial.c', 'int\nserial_init(void)',
            '#if defined(A52Q)\n#include "a52q_serial.inc"\n#endif\n\nint\nserial_init(void)')
    # RAM console has no SoC UART base and needs no ADT serial/device lookup.
    replace('pexpert/arm/pe_serial.c', '\tsoc_base = pe_arm_get_soc_base_phys();',
            '#if defined(A52Q)\n\tregister_serial_functions(&a52q_ram_functions);\n'
            '\ta52q_ram_init();\n\tserial_do_transmit = 1;\n\tuart_initted = true;\n\treturn 1;\n#endif\n'
            '\tsoc_base = pe_arm_get_soc_base_phys();')
    # Route serial output to RAM before any UART lookup, even without arm-io.
    replace('pexpert/arm/pe_serial.c', 'uart_putc(char c)\n{',
            'uart_putc(char c)\n{\n#if defined(A52Q)\n\tsweet_early_putc(c);\n\treturn;\n#endif')
    # The A52 never executes the two SWEET framebuffer blocks in start.s.
    replace('osfmk/arm64/start.s', '#if !VMAPPLE && !defined(SWEET)',
            '#if !VMAPPLE && !defined(SWEET) && !defined(A52Q)')
    replace('osfmk/arm64/start.s', '#if defined(SWEET)\n\t/* Complete local TLB',
            '#if defined(SWEET) || defined(A52Q)\n\t/* Complete local TLB')
    # A no-stack, MMU-off marker identifies real XNU entry even if its MMU
    # bootstrap faults before C code. Each of three copies carries a CRC32.
    entry = b'A52QXNU ENTRY v1\n'
    frame = entry + f'crc32={zlib.crc32(entry):08x}\n'.encode() + b'A52QXNU END\n'
    record = frame * 3
    padded = record + bytes(-len(record) % 4)
    asm = ['#if defined(A52Q)', '\tMOV64 x0, A52Q_RAMLOG_BASE', '\tstr wzr, [x0]']
    for offset in range(0, len(padded), 4):
        value, = struct.unpack_from('<I', padded, offset)
        asm += [f'\tMOV64 x1, {value}', f'\tstr w1, [x0, #{12 + offset}]']
    asm += [f'\tmov w1, #{len(record)}', '\tstr w1, [x0, #4]', '\tstr w1, [x0, #8]',
            '\tdsb sy', '\tMOV64 x1, 0x43474244', '\tstr w1, [x0]', '\tdsb sy', '#endif', '']
    replace('osfmk/arm64/start.s', '\tmov\t\tx21, #0\n', '\tmov\t\tx21, #0\n' + '\n'.join(asm))
    # No current CPU/bus clock was captured. Leave those ADT fields absent,
    # report zero, and avoid pe_identify_machine's unconditional divide by zero.
    replace('pexpert/arm/pe_identify_machine.c', '\t/* Set the num / den pairs form the hz values. */',
            '#if defined(A52Q)\n\tif (gPEClockFrequencyInfo.bus_clock_rate_hz == 0) {\n'
            '\t\tgPEClockFrequencyInfo.bus_clock_rate_num = 0;\n'
            '\t\tgPEClockFrequencyInfo.bus_clock_rate_den = 1;\n'
            '\t\tgPEClockFrequencyInfo.bus_to_cpu_rate_num = 0;\n'
            '\t\tgPEClockFrequencyInfo.bus_to_cpu_rate_den = 1;\n'
            '\t\tgPEClockFrequencyInfo.bus_to_dec_rate_num = 0;\n'
            '\t\tgPEClockFrequencyInfo.bus_to_dec_rate_den = 1;\n\t\treturn;\n\t}\n#endif\n'
            '\t/* Set the num / den pairs form the hz values. */')
    marker = '\t/* Ensure TTEs are visible */'
    mapping = '''#if defined(A52Q)
    /* One L3 table for ONLY the reserved console. RAM is below 64 GiB,
     * hence V=P L1 index zero, whose L2 was allocated first. */
    adrp x6, EXT(a52q_console_l3)@page
    add x6, x6, EXT(a52q_console_l3)@pageoff
    MOV64 x10, A52Q_RAMLOG_BASE
    and x11, x10, #(ARM_TT_L3_INDEX_MASK)
    lsr x11, x11, #(ARM_TT_L3_SHIFT)
    add x11, x6, x11, lsl #TTE_SHIFT
    mov x12, #(A52Q_RAMLOG_SIZE / ARM_PGBYTES)
    MOV64 x13, (ARM_TTE_VALID | ARM_TTE_TYPE_TABLE | ARM_TTE_BLOCK_SH(SH_OUTER_MEMORY) | ARM_TTE_BLOCK_ATTRINDX(CACHE_ATTRINDX_DISABLE) | ARM_TTE_BLOCK_AF | ARM_TTE_BLOCK_PNX | ARM_TTE_BLOCK_NX)
La52q_console_pages:
    orr x9, x10, x13
    str x9, [x11], #8
    add x10, x10, #ARM_PGBYTES
    subs x12, x12, #1
    b.ne La52q_console_pages
    orr x6, x6, #(ARM_TTE_VALID | ARM_TTE_TYPE_TABLE)
    MOV64 x10, A52Q_RAMLOG_BASE
    and x12, x10, #(ARM_TT_L2_INDEX_MASK)
    lsr x12, x12, #(ARM_TT_L2_SHIFT)
    add x13, x25, #(2 * ARM_PGBYTES)
    str x6, [x13, x12, lsl #TTE_SHIFT]
#endif

'''
    replace('osfmk/arm64/start.s', marker, mapping + marker)
    # Reuse the exact L3 console pages in final TTBR1; do not map a 32 MiB block.
    mapping = '''#if defined(A52Q)
#define A52Q_EARLY_VA (VM_MIN_KERNEL_ADDRESS + ARM_TT_L2_SIZE)
extern uint64_t a52q_console_l3[2048];
static void a52q_early_map_final(void)
{
    vm_map_address_t va = A52Q_EARLY_VA;
    assert(va + ARM_TT_L2_SIZE <= gVirtBase);
    tt_entry_t l1 = cpu_tte[(va & ARM_TT_L1_INDEX_MASK) >> ARM_TT_L1_SHIFT];
    assert((l1 & (ARM_TTE_VALID | ARM_TTE_TYPE_MASK)) == (ARM_TTE_VALID | ARM_TTE_TYPE_TABLE));
    tt_entry_t *l2 = (tt_entry_t *)phystokv(l1 & ARM_TTE_TABLE_MASK);
    tt_entry_t *slot = &l2[(va & ARM_TT_L2_INDEX_MASK) >> ARM_TT_L2_SHIFT];
    assert(*slot == ARM_TTE_EMPTY);
    *slot = kvtophys((vm_offset_t)a52q_console_l3) | ARM_TTE_VALID | ARM_TTE_TYPE_TABLE;
    __asm__ volatile("dsb ishst" ::: "memory");
}
#endif

'''
    replace('osfmk/arm64/arm_vm_init.c', 'void\narm_vm_init(uint64_t memory_size, boot_args * args)',
            mapping + 'void\narm_vm_init(uint64_t memory_size, boot_args * args)')
    replace('osfmk/arm64/arm_vm_init.c', '\tarm_vm_physmap_init(args);',
            '#if defined(A52Q)\n\ta52q_early_map_final();\n#endif\n\tarm_vm_physmap_init(args);')
    replace('osfmk/arm64/arm_vm_init.c', '\tset_mmu_ttb(invalid_ttep & TTBR_BADDR_MASK);',
            '#if defined(A52Q)\n\tsweet_early_relocate(A52Q_EARLY_VA + (A52Q_RAMLOG_BASE & (ARM_TT_L2_SIZE - 1)));\n#endif\n'
            '\tset_mmu_ttb(invalid_ttep & TTBR_BADDR_MASK);')
    # V89r28: pp is 32 bits, so the shift dropped address bits 32+. All A52 kernel
    # RAM is above 4 GiB: the first write-combined GPU buffer panicked
    # ("phystokv_range: illegal PA: 0xedb8c000", really 0x1edb8c000).
    replace('osfmk/arm/pmap/pmap.c', 'flush_dcache((vm_offset_t) (pp << PAGE_SHIFT), PAGE_SIZE, TRUE);',
            'flush_dcache((vm_offset_t)pp << PAGE_SHIFT, PAGE_SIZE, TRUE);')
    # V79: on V78 the IOKit service root stayed busy forever (configd's
    # InterfaceNamer never saw *QUIET*, so Settings > About hung). The hold
    # taken in StartIOKitMatching is released only when the IOKit daemon
    # (driverkitd on iOS) sends personalities, and driverkitd was killed by
    # jetsam for its per-process limit (reason 7) every launch. Exempt only
    # driverkitd from that fatal kill; the soft (HWM) path is unchanged.
    replace('bsd/kern/kern_memorystatus.c',
            '\tif (memlimit_is_fatal) {\n\t\t/*\n\t\t * If this process has no high watermark',
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '\tif (memlimit_is_fatal && !strcmp(proc_best_name(p), "driverkitd")) {\n'
            '\t\tstatic uint32_t a52q_driverkitd_spared;\n'
            '\t\tif ((a52q_driverkitd_spared++ & 63) == 0) {\n'
            '\t\t\tprintf("A52JETSAM: spared driverkitd pid %d per-process limit kill (%u)\\n",\n'
            '\t\t\t    proc_getpid(p), a52q_driverkitd_spared);\n'
            '\t\t}\n'
            '\t\treturn;\n'
            '\t}\n'
            '#endif\n'
            '\tif (memlimit_is_fatal) {\n\t\t/*\n\t\t * If this process has no high watermark')
    # V79 fallback: release the same hold once, exactly as the daemon path
    # does, if no daemon has checked in by 60 s (A52PlatformExpert busy
    # thread). A single claim flag stops a late driverkitd from dropping the
    # root busy count twice.
    replace('libkern/c++/OSKext.cpp',
            '/* static */\nvoid\nOSKext::setIOKitDaemonActive(bool active)\n{',
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '#include <libkern/OSAtomic.h>\n'
            'static volatile UInt32 a52q_iokit_hold_released = 0;\n'
            'static bool a52q_iokit_hold_claim(void);\n'
            'extern "C" int a52q_iokit_daemon_fallback(void);\n'
            'static bool\n'
            'a52q_iokit_hold_claim(void)\n'
            '{\n'
            '\treturn OSCompareAndSwap(0, 1, &a52q_iokit_hold_released);\n'
            '}\n'
            'extern "C" int\n'
            'a52q_iokit_daemon_fallback(void)\n'
            '{\n'
            '\tif (!a52q_iokit_hold_claim()) {\n'
            '\t\treturn 0;\n'
            '\t}\n'
            '\tOSKext::setIOKitDaemonActive();\n'
            '\tOSKext::setDeferredLoadSucceeded(TRUE);\n'
            '\tIOService::iokitDaemonLaunched();\n'
            '\treturn 1;\n'
            '}\n'
            '#endif\n'
            '/* static */\nvoid\nOSKext::setIOKitDaemonActive(bool active)\n{')
    replace('libkern/c++/OSKext.cpp',
            '\t\tif (!daemon_ready) {\n\t\t\tOSKext::setIOKitDaemonActive();\n'
            '\t\t\tOSKext::setDeferredLoadSucceeded(TRUE);\n\t\t\tIOService::iokitDaemonLaunched();\n\t\t}\n',
            '\t\tif (!daemon_ready\n'
            '#if defined(ARM64_BOARD_CONFIG_A52Q)\n'
            '\t\t    && a52q_iokit_hold_claim()\n'
            '#endif\n'
            '\t\t    ) {\n\t\t\tOSKext::setIOKitDaemonActive();\n'
            '\t\t\tOSKext::setDeferredLoadSucceeded(TRUE);\n\t\t\tIOService::iokitDaemonLaunched();\n\t\t}\n')
    # All checks above complete before writing any source file.
    for name, text in changes.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(text.encode('utf-8'))
    report = {'target': 'A52Q', 'status': 'source overlay applied, not a boot claim',
              'filesystem': filesystem,
              'shared_software_guards': COMMON,
              'files_sha256': {n: hashlib.sha256(t.encode()).hexdigest() for n, t in changes.items()}}
    (root / 'a52q-overlay.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'A52Q overlay: {len(changes)} files; SWEET macro remains undefined on A52.')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('source', type=Path)
    p.add_argument('--filesystem', choices=('mockfs', 'hfs'), default='mockfs')
    a = p.parse_args()
    try:
        apply(a.source, filesystem=a.filesystem)
    except (ValueError, OSError) as e:
        p.exit(1, f'A52Q overlay rejected: {e}\n')
