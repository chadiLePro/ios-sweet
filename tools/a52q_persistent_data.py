"""Plan a separate persistent var extent. Host-only; no runtime/write approval.

Checks an existing data image against its fsck/copy proof, the preserved root
identity, and captured userdata geometry. Does not create keybags, change GPT,
install an image, enable writes, or claim a kernel mount implementation.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import stat
import zlib
from a52q_gpt import from_capture
from a52q_hfs_add import Volume
from a52q_hfs_root import validate_volume_headers
from a52q_persistent_root import ROOT_BYTES

DATA_BYTES = 4 << 30
# V74 development preference edits: path -> pinned before/after content
# hashes, filled from the reviewed post-V73 run of research/set_dev_prefs_v74.py.
A52Q_DEV_PREFS_V1 = {
    'mobile/Library/Preferences/com.apple.purplebuddy.plist': {
        'before_sha256': 'aaa7b4a6f85e17f8b87c119bca5c209a5979b5dfe78b0ecba9b6f9d2506c1fd4',
        'after_sha256': 'f906277ddecd07997c75634b1991d60db6749153323173cdb77761c3ba3582cf'},
    'mobile/Library/Preferences/com.apple.purplebuddy.notbackedup.plist': {
        'before_sha256': 'd5ce8786800507599f2d3536afbf4fde5229ae4ce60dafa961d915483c0445b2',
        'after_sha256': 'f85a9923bc000c87730ad10057c8b043829a5ea4c66a259e683fbe01aed9c016'},
    'mobile/Library/Preferences/com.apple.springboard.plist': {
        'before_sha256': '22fa61d80fca31d56eb276b6ac526836d25b2b57329349ca286f01739876df85',
        'after_sha256': '751187a782cc09996deb9ccab7b43fa059a0062a7435d862113a45961d9f929f'},
    'mobile/Library/Preferences/com.apple.Accessibility.plist': {
        'before_sha256': '16b454474d9f7ca97db7f492f0b045f1092434677b64a5d17e97f9384a02d73f',
        'after_sha256': '7695e3b02c6ac40375da1e764c7e4ffec9a0063503146d21a0c83d06c8a26ed8'},
    'containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist': {
        'before_sha256': '84bf0966c254a041b66b0f62058dbb03592c489bfdacaa29de11e4eff59e35ed',
        'after_sha256': 'afa43cb7d9cd6c3d4451d661b84be3277e9153ff60c8e252e39deeded7a3a769'},
    'db/com.apple.xpc.launchd/disabled.plist': {
        'before_sha256': 'abd2a98eb42a43c861e85caba30bbfbe2e6b578ce1de74abe6cf55cc82fdb4ad',
        'after_sha256': 'f13fc5bab17265b608161bf1a4b286fe3d4ed98fea55ff6449728e6839f730ba'},
}
# V76 (research/set_dev_prefs_v76.py): com.apple.locationd disabled. Its hung
# silo blocked passd and, through it, Settings (V75 0x8badf00d stackshots).
A52Q_DEV_PREFS_V2 = {
    'db/com.apple.xpc.launchd/disabled.plist': {
        'before_sha256': 'f13fc5bab17265b608161bf1a4b286fe3d4ed98fea55ff6449728e6839f730ba',
        'after_sha256': '0969fdb74e2fa65975b03dbe1b1be9d2aaf728cf2c93aca9c56deae852cf8895'},
}
# V78: CommCenter (no modem, crash loop) and fairplayd.H2 (exit(0) respawn
# loop; its clients wait on an in-transit port) also disabled.
A52Q_DEV_PREFS_V3 = {'db/com.apple.xpc.launchd/disabled.plist': {
    'before_sha256': '0969fdb74e2fa65975b03dbe1b1be9d2aaf728cf2c93aca9c56deae852cf8895',
    'after_sha256': '33c62d23b6cf65309a9c45c30aca2712b28dfca13cc975c7b52171f0dfd57671'}}
# V79: CommCenter enabled again (V78 lost userland touch with it off);
# fairplayd.H2 stays disabled.
A52Q_DEV_PREFS_V4 = {'db/com.apple.xpc.launchd/disabled.plist': {
    'before_sha256': '33c62d23b6cf65309a9c45c30aca2712b28dfca13cc975c7b52171f0dfd57671',
    'after_sha256': '84ce739f74a268be2497bc10e9f158fededece5a8cb6a0e54f1ddeafa259060f'}}
# V80: mobile global preferences + UIStatusBarVisualProviderClassName =
# _UIStatusBarVisualProvider_Split1080 (UIKit otherwise finds no status bar
# provider for the 1080x2400 screen and shows the red rdar://45025538 bar).
A52Q_DEV_PREFS_V5 = {'mobile/Library/Preferences/.GlobalPreferences.plist': {
    'before_sha256': '19d42b4997a58f97e0b6ab3470b2b357ba652e9b8db2300d5b1c3dd1c3a57ec1',
    'after_sha256': '2d133a43d14d62cd76b4f2239c29daf9d48eeac6d4d6dbd8bdaf2dc124785097'}}
# V84: MobileGestalt cache invalidated again (CacheVersion 20H392 -> A52Q00).
# MG had rebuilt it without /product, so its cached ArtworkTraits lacked
# ArtworkDeviceIdiom and hid the V83 /product node (SpringBoard abort in
# UIKit _loadBitmapForScreen:type:).
A52Q_DEV_PREFS_V6 = {'containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist': {
    'before_sha256': 'd0d2d4d82cd8027b653dabac1f8422597f6caa2ab3260fba9a7712f853afbe65',
    'after_sha256': '7ed2351bb98869bae3c3f2e2c082de69ac11d3a6b85b0bed21104dfa98e751e2'}}
# V85: both LaunchServices stores invalidated in place (magic bdsl->xdsl) so lsd rebuilds
# and re-registers system app extensions once the XPC extension-point cache loads.
A52Q_DEV_PREFS_V7 = {
    'mobile/Containers/Data/InternalDaemon/16ABA3AE-1E6E-4EA3-8E87-81543D080B8B/Library/Caches/com.apple.LaunchServices-4035-v2.csstore': {
        'before_sha256': '19cf2314c0cd8f2fedba9b96bfaf4a3ae854fa8231f5e9879a8cf54dfcf3c21e',
        'after_sha256': '46545acea35b8a490e5aa7fe24e661d1b9615594f845edfd5330fa7aa8dbf503'},
    'mobile/Containers/Data/InternalDaemon/16ABA3AE-1E6E-4EA3-8E87-81543D080B8B/Library/Caches/SystemDataOnly-com.apple.LaunchServices-4035-v2.csstore': {
        'before_sha256': '6f2b03f8cf4bd750d64a1a251106e9648539848987a8ee2735cf34442a7e6c35',
        'after_sha256': '51fae0051bda09003d35eba1746dfaca24b6ff7f2860c859c685813c902b721d'}}
# V85r3: undo v7 (diagnostic: V85 never drew the UI with invalidated stores); exact reverse pins.
A52Q_DEV_PREFS_V8 = {k: dict(before_sha256=v['after_sha256'], after_sha256=v['before_sha256'])
                     for k, v in A52Q_DEV_PREFS_V7.items()}
# V86r2: "USB Ethernet" network service for the kernel's ue0 (Manual 192.168.137.2/24, router
# .1, DNS 1.1.1.1/8.8.8.8) added to the SystemConfiguration preferences (research/set_dev_prefs_v86r2.py).
A52Q_DEV_PREFS_V9 = {'preferences/SystemConfiguration/preferences.plist': {
        'before_sha256': '04307c5d50365e8841fdb9c43325429a5e276af8c8f647c805f64e46ffa4c46a',
        'after_sha256': '644f14fb7d01e54079e7ac0555f1420ab959e8534fa1e9c03c01e3668aa4d658'}}
# V89r29: Metal client list, same 46 bytes long. mediaserverd added: without a Metal device
# CoreImage falls back to a NULL GLContext and it crashes in a loop (107 times in trial 5).
# com.apple.WebKit.GPU removed: WebKit ends it after 3 s and opening Metal takes 2-5 s.
A52Q_DEV_PREFS_V10 = {'local/mtl2-clients': {
        'before_sha256': '13b060c92573632c4473aa95ce2939ffab2a268215443d9de092d214318d6996',
        'after_sha256': '032653cdd600f69ade4714de1c4457fc9cf6580e2bfcace0a6ec09aa19da72c2'}}
# V89r30: LastSystemVersion removed again (the exact file from before V69), so DataMigrator runs once more
# and installs the staged system apps; longer Metal client list (WebKit's GPU process and the stock apps).
A52Q_DEV_PREFS_V11 = {
    'mobile/Library/Preferences/com.apple.migration.plist': {
        'before_sha256': '2c8b8563b740e9fdf44cd9d0ca7a18157f54513d583f19963cc3c7817b81d499',
        'after_sha256': 'a01000cc62cf0eadd9858f0f349f1a9d04f93eb44778ed37ef9d8590237da8bb'},
    'local/mtl2-clients': {
        'before_sha256': '032653cdd600f69ade4714de1c4457fc9cf6580e2bfcace0a6ec09aa19da72c2',
        'after_sha256': 'fc17a138d19cfdb9ab1bbb3e1e10efb90334b0da5949fe8bd600cc345d072545'}}
# V89r31: both LaunchServices stores invalidated again (magic bdsl->xdsl, one byte each), on the /var with all 32 apps.
# iOS only registers the wallpaper extensions of its frameworks in a full rebuild. V85's rebuild was not stuck: the
# logs show it at 5 s per system app when the phone was reset after 2 min; the first one took 823 s and finished.
A52Q_DEV_PREFS_V12 = {
    'mobile/Containers/Data/InternalDaemon/16ABA3AE-1E6E-4EA3-8E87-81543D080B8B/Library/Caches/com.apple.LaunchServices-4035-v2.csstore': {
        'before_sha256': 'aac4f843c8da57c270b008c5511f9d7278214db85a999eb2ea55a7a0a6915d8c',
        'after_sha256': 'fa14c4670c0d1f2ccbb84808e2a52da6db87d3571c6932792ce773d1151329a9'},
    'mobile/Containers/Data/InternalDaemon/16ABA3AE-1E6E-4EA3-8E87-81543D080B8B/Library/Caches/SystemDataOnly-com.apple.LaunchServices-4035-v2.csstore': {
        'before_sha256': '6f2b03f8cf4bd750d64a1a251106e9648539848987a8ee2735cf34442a7e6c35',
        'after_sha256': '51fae0051bda09003d35eba1746dfaca24b6ff7f2860c859c685813c902b721d'}}
# V89r32: Metal client list plus PosterBoard, SBRendererService and the wallpaper extensions (they had no Metal device).
A52Q_DEV_PREFS_V13 = {'local/mtl2-clients': {
        'before_sha256': 'fc17a138d19cfdb9ab1bbb3e1e10efb90334b0da5949fe8bd600cc345d072545',
        'after_sha256': 'f236cdbba9a58e115840a6505949455ef17c5dc625f2779d2d5c49f7d974bd7b'}}
# V89r33: ADDED com.apple.coremedia.plist (b'' = absent) with preload_shaders_mask = 0. CMCapture's FigPreloadShadersInternal
# reads it: no camera filter prewarm in mediaserverd. That prewarm aborted 60 times in trial 10, and Safari's GPU process
# waits on mediaserverd's audio session at its start and is ended after 3 s.
A52Q_DEV_PREFS_V14 = {'mobile/Library/Preferences/com.apple.coremedia.plist': {
        'before_sha256': 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855',
        'after_sha256': '9fd045adb974826b2857d75037906474a891d2e3cdc1341d527d9854fb2a3f1a'}}
# V89r37: V14 plus the ADDED file local/mtl2-telemetry (content "1\n"): backboardd then writes its Metal
# timing counters to /var/local/mtl2.log every 10 s (HotMetal2.mm). Measurement only.
A52Q_DEV_PREFS_V15 = {**A52Q_DEV_PREFS_V14, 'local/mtl2-telemetry': {
        'before_sha256': 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855',
        'after_sha256': '4355a46b19d348dc2f57c046f8ef63d4538ebb936000f3c9ee954a27460dd865'}}
# Folders a marker also adds to (tools/a52q_hfs_add.py), as they are afterwards. Planning recomputes these from the image.
# staged_system_apps: the 32 apps of the root's /private/var; containers/Bundle: where installd puts them;
# local/m2v-cache: plus the shaders backboardd and mediaserverd translated in trial 6.
ADDED_TREES = {'a52q-dev-prefs-v11': {
        'staged_system_apps': {
            'folders': 5575, 'files': 3840, 'bytes': 510877688,
            'manifest_sha256': '2cf65af4fc98bec1fcf998f7ee7f9b57af3efc19bc2655c88991d8d16aec95c9'},
        'containers/Bundle': {
            'folders': 1, 'files': 0, 'bytes': 0,
            'manifest_sha256': '2b1f5153ff56fb5b5f5caf3a6b28b4e81c62de6275a84e442e8654d16ee4a18b'},
        'local/m2v-cache': {
            'folders': 508, 'files': 836, 'bytes': 8844291,
            'manifest_sha256': '78d8570f262371f9100562240bcaa5b1eca013c7eaa6a577a840b36722b35316'},
}}
# Root images that are an older root with reviewed file changes: new SHA-256 -> the root the /var was made from.
# Only blocks of SweetMetal2.bundle/HotMetal2 differ. V89r30: five (a method that never worked, tool removed);
# V89r32: tools/a52q_metal2_startup.py, seven blocks from V89r30's root.
ROOT_REVISIONS = {
    'b758c19c5f460400d3c3f047f63a1945ac073763f6f559aac5073ff3cbd9de82':
    '6a6adb237d091a672518195dd936152bc13acaab257056b0b4c45a9d0d7b2007',
    'fd2c1b8253c78d9fa4847d054656cf72e5ee3d6fa018afd9715615af9fcd934a':
    '6a6adb237d091a672518195dd936152bc13acaab257056b0b4c45a9d0d7b2007',
    # V89r33: the same tool, also returnType; four blocks from V89r32's root.
    '47351d306b6df84457fc391ebdf04edf18bed76e5497c3d35065c19b70d49ee0':
    '6a6adb237d091a672518195dd936152bc13acaab257056b0b4c45a9d0d7b2007',
    # V89r34: tools/a52q_ios_settings.py on four settings files, 32 blocks from V89r33's root.
    '35e3d656c4778f01b27273e59d81cb0257c445c2446092b6087cbbc47f4b1664':
    '6a6adb237d091a672518195dd936152bc13acaab257056b0b4c45a9d0d7b2007',
    # V89r39: the same tool, BTAudioHALPlugin.driver/Info.plist, one block from V89r34's root.
    '98c5c5137e6c92f8499426f0114d61c92dd3c850d75909eaf1acfe7d3c8f3901':
    '6a6adb237d091a672518195dd936152bc13acaab257056b0b4c45a9d0d7b2007',
}


def var_root(root_sha256):
    return ROOT_REVISIONS.get(root_sha256, root_sha256)


DEV_PREFS = {'a52q-dev-prefs-v1': A52Q_DEV_PREFS_V1, 'a52q-dev-prefs-v2': A52Q_DEV_PREFS_V2,
             'a52q-dev-prefs-v3': A52Q_DEV_PREFS_V3, 'a52q-dev-prefs-v4': A52Q_DEV_PREFS_V4,
             'a52q-dev-prefs-v5': A52Q_DEV_PREFS_V5, 'a52q-dev-prefs-v6': A52Q_DEV_PREFS_V6,
             'a52q-dev-prefs-v7': A52Q_DEV_PREFS_V7, 'a52q-dev-prefs-v8': A52Q_DEV_PREFS_V8,
             'a52q-dev-prefs-v9': A52Q_DEV_PREFS_V9, 'a52q-dev-prefs-v10': A52Q_DEV_PREFS_V10,
             'a52q-dev-prefs-v11': A52Q_DEV_PREFS_V11, 'a52q-dev-prefs-v12': A52Q_DEV_PREFS_V12,
             'a52q-dev-prefs-v13': A52Q_DEV_PREFS_V13, 'a52q-dev-prefs-v14': A52Q_DEV_PREFS_V14,
             'a52q-dev-prefs-v15': A52Q_DEV_PREFS_V15}
BLOCK_BYTES = 4096
TIMEZONE_SYMLINKS = {
    'db/timezone/zoneinfo': '/usr/share/zoneinfo.default',
}
CONTAINER_DIRECTORIES = {
    path: dict(uid=0, gid=0, mode='0755')
    for path in ('containers', 'containers/Data', 'containers/Data/System',
                 'containers/Shared', 'containers/Shared/SystemGroup')
}


def validate_container_directories(directories):
    if not isinstance(directories, dict) or set(directories) != set(CONTAINER_DIRECTORIES):
        raise ValueError('unreviewed container directory seed')
    for path, expected in CONTAINER_DIRECTORIES.items():
        attributes=directories[path]
        if (not isinstance(attributes, dict) or set(attributes) != set(expected) or
                type(attributes['uid']) is not int or type(attributes['gid']) is not int or
                attributes != expected):
            raise ValueError('unreviewed container directory metadata')


def validate_timezone_symlinks(links):
    if not isinstance(links, dict) or set(links) != set(TIMEZONE_SYMLINKS):
        raise ValueError('unreviewed timezone seed paths')
    for path, target in TIMEZONE_SYMLINKS.items():
        if links[path] != dict(target=target, uid=0, gid=0):
            raise ValueError('invalid system timezone symlink seed')


def digest_valid(value):
    return isinstance(value, str) and re.fullmatch('[0-9a-f]{64}', value) is not None


SOURCE_UNRECORDED = 'last trial BOOT/kernel hashes not recorded'


def validate_runtime_snapshot(snapshot, root_sha256):
    """Validate provenance of a captured /var, not an unchanged master copy."""
    keys={'format','target','offset_bytes','bytes','sha256','root_sha256',
          'source_boot_sha256','source_kernel_sha256','root_preserved',
          'original_boot_restored','other_file_data_preserved','repair_changed_files'}
    reset = snapshot.get('development_persona_reset') if isinstance(snapshot, dict) else None
    if reset is not None:
        keys.add('development_persona_reset')
    skip = snapshot.get('development_migration_skip') if isinstance(snapshot, dict) else None
    if skip is not None:
        keys.add('development_migration_skip')
    if skip in ADDED_TREES:
        keys.add('development_added_trees')
    # Explicit provenance gap: the trial that last wrote this /var was never
    # recorded. Both hashes must then be None (never invented or half-filled).
    # Image hash, fsck, geometry and root binding are checked as usual.
    sources = ('source_boot_sha256', 'source_kernel_sha256')
    unrecorded = isinstance(snapshot, dict) and 'source_provenance' in snapshot
    if unrecorded:
        keys.add('source_provenance')
        if (snapshot['source_provenance'] != SOURCE_UNRECORDED or
                any(snapshot.get(k, '') is not None for k in sources)):
            raise ValueError('unrecorded var source must be declared without any source hash')
    # A capture taken while the trial image is still in BOOT says so: restored is then False, never True.
    kept = isinstance(snapshot, dict) and 'trial_boot_in_place' in snapshot
    if kept:
        keys.add('trial_boot_in_place')
        if snapshot['trial_boot_in_place'] is not True or unrecorded:
            raise ValueError('invalid trial BOOT record')
    if (not isinstance(snapshot,dict) or set(snapshot)!=keys or
        snapshot['format']!='a52q-runtime-var-v1' or snapshot['target']!='/dev/block/sda31' or
        type(snapshot['offset_bytes']) is not int or snapshot['offset_bytes']!=ROOT_BYTES or
        type(snapshot['bytes']) is not int or snapshot['bytes']!=DATA_BYTES or
        snapshot['root_sha256']!=root_sha256 or not digest_valid(root_sha256) or
        any(not digest_valid(snapshot[k]) for k in ('sha256',)+(() if unrecorded else sources)) or
        any(snapshot[k] is not True for k in ('root_preserved','other_file_data_preserved')) or
        snapshot['original_boot_restored'] is not (not kept)):
        raise ValueError('unverified or out-of-range runtime var snapshot')
    if skip in ADDED_TREES and snapshot['development_added_trees'] != ADDED_TREES[skip]:
        raise ValueError('unrecognized added folders')
    changes=snapshot['repair_changed_files']
    # Ordinary repair may affect this active log only. A persona migration
    # additionally needs the explicit marker and exact reviewed hash pair below.
    allowed = {'log/com.apple.xpc.launchd/launchd.log'}
    if reset is not None:
        # Explicit, measured V51 development-state migration, not arbitrary
        # keybag repair or signature-policy relaxation. Apple must regenerate
        # the missing user persona; systembag is never changed by this path.
        expected = {
            'before_sha256': 'fb00b2db2fe979fa9b117874c35c33132a5d9d0175220408f4891af4ae9055cc',
            'after_sha256': '45afc22a977d118c3b7a263c4d23982a55611a1b4b4f4a1d6846c191f94e1b5b',
        }
        if (reset != 'a52q-persona-reset-v1' or not isinstance(changes, dict) or
                changes.get('keybags/persona.kb') != expected):
            raise ValueError('unrecognized development persona reset')
        allowed.add('keybags/persona.kb')
    if skip in DEV_PREFS:
        # V74/V76: reviewed development preference edits (research/set_dev_prefs_v7*.py).
        # v1: Setup done, SpringBoard watchdogs off, Reduce Motion/Transparency,
        # MobileGestalt cache invalidated, bluetoothd disabled. v2: locationd
        # disabled. The exact set of files with pinned before/after hashes,
        # nothing more or less.
        pinned = DEV_PREFS[skip]
        if not isinstance(changes, dict) or changes != pinned or not pinned:
            raise ValueError('unrecognized development preference edits')
        allowed |= set(pinned)
    elif skip is not None:
        # Explicit development step marking the 20H392 data migration complete
        # (DataMigrator otherwise reruns it every boot). Each marker allows one
        # file with a pinned before/after content hash.
        skips = {
            # V61r3: ADDED com.apple.DataMigration.plist (b'' = absent). Not the
            # domain DataMigrator reads; kept for the recorded V61r3 plan.
            'a52q-datamigration-skip-v1': (
                'mobile/Library/Preferences/com.apple.DataMigration.plist', {
                    'before_sha256': 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855',
                    'after_sha256': '5cc25472401d43b874aaef8d8f41814347d92d28497ba5baac252be11a165889'}),
            # V69: LastSystemVersion=20H392 added to the existing
            # com.apple.migration.plist (DMUserDataDisposition kept), the domain
            # DMEnvironment reads (Redmi image v12).
            'a52q-migration-done-v1': (
                'mobile/Library/Preferences/com.apple.migration.plist', {
                    'before_sha256': 'a01000cc62cf0eadd9858f0f349f1a9d04f93eb44778ed37ef9d8590237da8bb',
                    'after_sha256': '2c8b8563b740e9fdf44cd9d0ca7a18157f54513d583f19963cc3c7817b81d499'}),
        }
        if skip not in skips or not isinstance(changes, dict):
            raise ValueError('unrecognized development migration skip')
        path, expected = skips[skip]
        if changes.get(path) != expected:
            raise ValueError('unrecognized development migration skip')
        allowed.add(path)
    if not isinstance(changes,dict) or not set(changes)<=allowed:
        raise ValueError('unreviewed repaired var file data')
    for change in changes.values():
        if (not isinstance(change,dict) or set(change)!={'before_sha256','after_sha256'} or
            any(not digest_valid(change[k]) for k in change) or
            change['before_sha256']==change['after_sha256']):
            raise ValueError('invalid repaired-log checksum evidence' if reset is None
                             else 'invalid declared-file checksum evidence')


def inspect_data(path, proof, root_sha256):
    info = path.stat()
    if not stat.S_ISREG(info.st_mode) or info.st_size != DATA_BYTES:
        raise ValueError('data image must be a regular 4 GiB file')
    runtime=proof.get('runtime_snapshot')
    root_sha256=var_root(root_sha256)
    if runtime is not None:
        validate_runtime_snapshot(runtime,root_sha256)
        if proof.get('rsync_checksum_comparison_passed') is True:
            raise ValueError('runtime capture must not claim unchanged master var contents')
    copied=runtime is not None or proof.get('rsync_checksum_comparison_passed') is True
    if (not digest_valid(root_sha256) or proof.get('bytes') != DATA_BYTES or
            proof.get('fsck_passed') is not True or
            not copied or
            proof.get('source_subtree') != '/private/var' or
            proof.get('source_master_sha256') != root_sha256):
        raise ValueError('data image needs matching master, completed fsck and copy proof')
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        first = stream.read(4096)
        digest.update(first)
        while data := stream.read(1 << 20):
            digest.update(data)
        if stream.tell() != DATA_BYTES:
            raise ValueError('data image changed size while reading')
        stream.seek(DATA_BYTES - 1024)
        alt = stream.read(512)
    if digest.hexdigest() != proof.get('sha256'):
        raise ValueError('data image differs from checked copy')
    volume = validate_volume_headers(first[1024:1536], alt, DATA_BYTES)
    if volume['journaled']:
        raise ValueError('initial data image must be clean and non-journaled')
    added = (runtime or {}).get('development_added_trees', {})
    if added:
        reader = Volume(path)
        for top, expected in added.items():
            if reader.manifest('/' + top) != expected:
                raise ValueError('added folder differs from its record: ' + top)
        reader.f.close()
    result=dict(bytes=DATA_BYTES, sha256=digest.hexdigest(), volume=volume,
                header_crc32=zlib.crc32(first), source_root_sha256=root_sha256)
    if runtime is not None:result['runtime_snapshot']=runtime
    if proof.get('seed_files'):
        files=proof['seed_files']
        if set(files)!={'keybags/systembag.kb'}:
            raise ValueError('unreviewed development data seed paths')
        seed=files['keybags/systembag.kb']
        if (not digest_valid(seed.get('sha256')) or not 0<seed.get('bytes',0)<=8192 or
                seed.get('uid')!=0 or seed.get('gid')!=0 or seed.get('mode')!='0600'):
            raise ValueError('invalid development keybag metadata seed')
        result['seed_files']=files
    if 'seed_symlinks' in proof:
        validate_timezone_symlinks(proof['seed_symlinks'])
        result['seed_symlinks']=proof['seed_symlinks']
    if 'seed_directories' in proof:
        validate_container_directories(proof['seed_directories'])
        result['seed_directories']=proof['seed_directories']
    return result


def validate_config(config, root):
    parent, parent_count, first, count = config['window']
    rparent, rparent_count, rfirst, rcount = root['window']
    if (config.get('layout_kind') != 'persistent-var-plan-v1' or
            root.get('layout_kind') != 2 or root.get('bytes') != ROOT_BYTES or
            root.get('partition_index') != 31 or root.get('partition_name') != 'userdata' or
            (parent, parent_count) != (rparent, rparent_count) or rfirst != parent or
            rcount != ROOT_BYTES // BLOCK_BYTES or parent < 2 or
            first != parent + rcount or count != DATA_BYTES // BLOCK_BYTES or
            parent_count < rcount + count or first + count > parent + parent_count or
            parent + parent_count > 1 << 32 or config.get('bytes') != DATA_BYTES or
            config.get('offset_in_partition_bytes') != ROOT_BYTES or
            config.get('partition_index') != 31 or config.get('partition_name') != 'userdata' or
            config.get('root_sha256') != root.get('sha256') or
            config.get('source_root_sha256') != var_root(root.get('sha256')) or
            not digest_valid(config.get('sha256')) or not digest_valid(root.get('sha256')) or
            config.get('gpt_crc32') != root.get('gpt_crc32') or
            config.get('gpt_capture_sha256') != root.get('gpt_capture_sha256') or
            config.get('volume', {}).get('bytes') != DATA_BYTES or
            config.get('volume', {}).get('journaled') is not False or
            config.get('mount_target') != '/private/var' or
            config.get('runtime_implemented') is not False or
            config.get('write_approved') is not False):
        raise ValueError('invalid or overlapping persistent-data plan')
    if 'seed_symlinks' in config:
        validate_timezone_symlinks(config['seed_symlinks'])
    if 'seed_directories' in config:
        validate_container_directories(config['seed_directories'])
    if 'runtime_snapshot' in config:
        validate_runtime_snapshot(config['runtime_snapshot'],var_root(root['sha256']))


def configuration(capture, root, data):
    report = from_capture(capture)
    matches = [p for p in report['partitions'] if p['index'] == 31 and p['name'] == 'userdata']
    if len(matches) != 1 or report['block_bytes'] != BLOCK_BYTES:
        raise ValueError('need the captured 4 KiB userdata partition')
    part = matches[0]
    if (root['window'][:2] != [part['first_lba'], part['block_count']] or
            part['bytes'] != part['block_count'] * BLOCK_BYTES or
            part['first_lba'] + part['block_count'] > report['disk_bytes'] // BLOCK_BYTES or
            hashlib.sha256((capture / 'capture.json').read_bytes()).hexdigest() != root['gpt_capture_sha256']):
        raise ValueError('root and captured partition geometry differ')
    result = dict(data, layout_kind='persistent-var-plan-v1', partition_index=31,
        partition_name='userdata', window=[part['first_lba'], part['block_count'],
            part['first_lba'] + ROOT_BYTES // BLOCK_BYTES, DATA_BYTES // BLOCK_BYTES],
        offset_in_partition_bytes=ROOT_BYTES, root_sha256=root['sha256'],
        gpt_crc32=root['gpt_crc32'], gpt_capture_sha256=root['gpt_capture_sha256'],
        mount_target='/private/var', runtime_implemented=False, write_approved=False,
        scope='host-only layout; no device writes, kernel writable support, keybag or UI claim')
    validate_config(result, root)
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ('image', 'validation', 'root-plan', 'gpt-capture', 'out'):
        p.add_argument('--' + name, type=Path, required=True)
    a = p.parse_args()
    try:
        if a.out.exists():
            raise ValueError('refuse to replace a prior plan')
        root = json.loads(a.root_plan.read_text())
        data = inspect_data(a.image, json.loads(a.validation.read_text()), root['sha256'])
        plan = configuration(a.gpt_capture, root, data)
        with a.out.open('x', encoding='utf-8') as output:
            output.write(json.dumps(plan, indent=2) + '\n')
        print(json.dumps(plan, indent=2))
    except (OSError, KeyError, TypeError, ValueError) as error:
        p.exit(1, f'Data planning rejected: {error}\n')


def adt_node(config, root, nonce):
    """Bind a planned RO data proxy to the existing candidate UFS nonce."""
    validate_config(config, root)
    if not isinstance(nonce, int) or not 0 < nonce < 1 << 64:
        raise ValueError('invalid data-proxy UFS nonce')
    from mkadt import node, u32, u64
    return node('a52q-ufs-var',[('window',u64(*config['window'])),
        ('ufs-nonce',u64(nonce)),('header-crc32',u32(config['header_crc32']))])


def write_adt_node(config, root, nonce):
    """Request a bounded development capability; this is NOT phone approval.

    The installer separately requires review of the exact image/range and its
    rollback copy. Kernel activation also needs a52qvarwrite=1 and readback.
    """
    validate_config(config, root)
    if type(nonce) is not int or not 0 < nonce < 1 << 64:
        raise ValueError('invalid write-capability UFS nonce')
    from mkadt import node, u32, u64
    return node('a52q-var-write-development',[('window',u64(*config['window'])),
        ('ufs-nonce',u64(nonce)),('header-crc32',u32(config['header_crc32']))])


if __name__ == '__main__':
    main()
