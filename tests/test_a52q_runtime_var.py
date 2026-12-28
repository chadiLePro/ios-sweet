import sys,unittest
from pathlib import Path
from unittest.mock import MagicMock
R=Path(__file__).resolve().parents[1];sys.path.insert(0,str(R/'tools'))
import a52q_persistent_data as data
import test_a52q_persistent_data as fixtures


class RuntimeVarTests(unittest.TestCase):
    def setUp(self):
        self.base=fixtures.PersistentDataTests();self.base.setUp()
        self.snapshot=dict(format='a52q-runtime-var-v1',target='/dev/block/sda31',
            offset_bytes=16<<30,bytes=4<<30,sha256='c'*64,root_sha256='a'*64,
            source_boot_sha256='d'*64,source_kernel_sha256='e'*64,
            root_preserved=True,original_boot_restored=True,other_file_data_preserved=True,repair_changed_files={})

    def test_unrecorded_source_is_explicit_and_exclusive(self):
        gap=dict(self.snapshot,source_boot_sha256=None,source_kernel_sha256=None,
                 source_provenance=data.SOURCE_UNRECORDED)
        data.validate_runtime_snapshot(gap,'a'*64)
        for bad in ({k:v for k,v in gap.items() if k!='source_provenance'},
                    {k:v for k,v in gap.items() if k!='source_boot_sha256'},
                    dict(gap,source_provenance=True),dict(gap,source_boot_sha256='b'*64),
                    dict(self.snapshot,source_provenance=data.SOURCE_UNRECORDED),
                    dict(gap,original_boot_restored=False),dict(gap,sha256=None)):
            with self.assertRaises(ValueError):data.validate_runtime_snapshot(bad,'a'*64)
        with self.assertRaises(ValueError):data.validate_runtime_snapshot(gap,'f'*64)

    def test_captured_var_requires_exact_source_extent_and_preservation_proof(self):
        data.validate_runtime_snapshot(self.snapshot,'a'*64)
        plan=dict(self.base.plan,runtime_snapshot=self.snapshot)
        data.validate_config(plan,self.base.root)
        self.assertFalse(plan['write_approved']);self.assertFalse(plan['runtime_implemented'])
        for key,value in [('target','/dev/block/sda19'),('offset_bytes',0),('bytes',16<<30),
                          ('root_sha256','b'*64),('source_boot_sha256','unknown'),
                          ('source_kernel_sha256','unknown'),('root_preserved',False),
                          ('original_boot_restored',False),('other_file_data_preserved',False),
                          ('bytes',True),('root_preserved',1)]:
            with self.subTest(key=key),self.assertRaises(ValueError):
                data.validate_config(dict(plan,runtime_snapshot=dict(self.snapshot,**{key:value})),self.base.root)
        extra=dict(self.snapshot,unreviewed=True)
        with self.assertRaises(ValueError):data.validate_runtime_snapshot(extra,'a'*64)

    def test_invalid_or_ambiguous_runtime_proof_rejected_before_image_read(self):
        path=MagicMock();path.stat.return_value.st_mode=0o100644;path.stat.return_value.st_size=4<<30
        proof=dict(bytes=4<<30,fsck_passed=True,source_subtree='/private/var',
            source_master_sha256='a'*64,runtime_snapshot=self.snapshot,
            rsync_checksum_comparison_passed=True)
        with self.assertRaisesRegex(ValueError,'unchanged master'):data.inspect_data(path,proof,'a'*64)
        path.open.assert_not_called()
        proof['rsync_checksum_comparison_passed']=False
        proof['runtime_snapshot']=dict(self.snapshot,other_file_data_preserved=False)
        with self.assertRaises(ValueError):data.inspect_data(path,proof,'a'*64)
        path.open.assert_not_called()

    def test_only_observed_active_log_may_differ_after_repair(self):
        change=dict(before_sha256='1'*64,after_sha256='2'*64)
        snap=dict(self.snapshot,repair_changed_files={'log/com.apple.xpc.launchd/launchd.log':change})
        data.validate_runtime_snapshot(snap,'a'*64)
        for value in ({'keybags/systembag.kb':change},
                      {'log/com.apple.xpc.launchd/launchd.log':dict(change,after_sha256='invalid')},
                      {'log/com.apple.xpc.launchd/launchd.log':dict(change,after_sha256='1'*64)}):
            with self.assertRaises(ValueError):
                data.validate_runtime_snapshot(dict(snap,repair_changed_files=value),'a'*64)

    def test_migration_skip_requires_marker_and_exact_added_file(self):
        path='mobile/Library/Preferences/com.apple.DataMigration.plist'
        change=dict(before_sha256='e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855',
                    after_sha256='5cc25472401d43b874aaef8d8f41814347d92d28497ba5baac252be11a165889')
        snap=dict(self.snapshot,development_migration_skip='a52q-datamigration-skip-v1',
                  repair_changed_files={path:change})
        data.validate_runtime_snapshot(snap,'a'*64)
        with self.assertRaises(ValueError):  # unmarked addition stays unreviewed
            data.validate_runtime_snapshot(dict(self.snapshot,repair_changed_files={path:change}),'a'*64)
        for marker,files in (('other',{path:change}),
                             ('a52q-datamigration-skip-v1',{path:dict(change,after_sha256='2'*64)}),
                             ('a52q-datamigration-skip-v1',{path:change,'keybags/systembag.kb':change}),
                             ('a52q-datamigration-skip-v1',{})):
            with self.subTest(marker=marker,files=list(files)),self.assertRaises(ValueError):
                data.validate_runtime_snapshot(dict(snap,development_migration_skip=marker,repair_changed_files=files),'a'*64)

    def test_migration_done_pins_migration_plist_edit(self):
        path='mobile/Library/Preferences/com.apple.migration.plist'
        change=dict(before_sha256='a01000cc62cf0eadd9858f0f349f1a9d04f93eb44778ed37ef9d8590237da8bb',
                    after_sha256='2c8b8563b740e9fdf44cd9d0ca7a18157f54513d583f19963cc3c7817b81d499')
        snap=dict(self.snapshot,development_migration_skip='a52q-migration-done-v1',repair_changed_files={path:change})
        data.validate_runtime_snapshot(snap,'a'*64)
        old='mobile/Library/Preferences/com.apple.DataMigration.plist'
        for marker,files in (('a52q-datamigration-skip-v1',{path:change}),   # marker/path mismatch
                             ('a52q-migration-done-v1',{path:dict(change,after_sha256='3'*64)}),
                             ('a52q-migration-done-v1',{old:change}),
                             ('a52q-migration-done-v1',{path:change,'keybags/systembag.kb':change})):
            with self.subTest(marker=marker,files=list(files)),self.assertRaises(ValueError):
                data.validate_runtime_snapshot(dict(snap,development_migration_skip=marker,repair_changed_files=files),'a'*64)

    def test_dev_prefs_marker_requires_exact_pinned_file_set(self):
        a=dict(before_sha256='1'*64,after_sha256='2'*64);b=dict(before_sha256='3'*64,after_sha256='4'*64)
        pins={'mobile/Library/Preferences/com.apple.purplebuddy.plist':a,'db/com.apple.xpc.launchd/disabled.plist':b}
        saved=dict(data.DEV_PREFS)
        try:
            for marker in ('a52q-dev-prefs-v1','a52q-dev-prefs-v2','a52q-dev-prefs-v3','a52q-dev-prefs-v4','a52q-dev-prefs-v5','a52q-dev-prefs-v6','a52q-dev-prefs-v7','a52q-dev-prefs-v8','a52q-dev-prefs-v9','a52q-dev-prefs-v10'):
                snap=dict(self.snapshot,development_migration_skip=marker,repair_changed_files=dict(pins))
                data.DEV_PREFS[marker]={}
                with self.assertRaises(ValueError):data.validate_runtime_snapshot(snap,'a'*64)  # unpinned: refused
                data.DEV_PREFS[marker]=pins
                data.validate_runtime_snapshot(snap,'a'*64)
                for files in ({'mobile/Library/Preferences/com.apple.purplebuddy.plist':a},          # subset
                              dict(pins,**{'keybags/systembag.kb':a}),                                 # extra
                              dict(pins,**{'db/com.apple.xpc.launchd/disabled.plist':dict(b,after_sha256='5'*64)})):
                    with self.subTest(marker=marker,files=list(files)),self.assertRaises(ValueError):
                        data.validate_runtime_snapshot(dict(snap,repair_changed_files=files),'a'*64)
                data.DEV_PREFS[marker]=saved[marker]
                with self.assertRaises(ValueError):data.validate_runtime_snapshot(snap,'a'*64)  # real pins differ
        finally:
            data.DEV_PREFS.clear();data.DEV_PREFS.update(saved)
        self.assertEqual(set(data.A52Q_DEV_PREFS_V10),{'local/mtl2-clients'})
        self.assertEqual(set(data.A52Q_DEV_PREFS_V2),{'db/com.apple.xpc.launchd/disabled.plist'})
        self.assertEqual(set(data.A52Q_DEV_PREFS_V3),{'db/com.apple.xpc.launchd/disabled.plist'})
        self.assertEqual(data.A52Q_DEV_PREFS_V3['db/com.apple.xpc.launchd/disabled.plist']['before_sha256'],
                         data.A52Q_DEV_PREFS_V2['db/com.apple.xpc.launchd/disabled.plist']['after_sha256'])
        self.assertEqual(set(data.A52Q_DEV_PREFS_V4),{'db/com.apple.xpc.launchd/disabled.plist'})
        self.assertEqual(data.A52Q_DEV_PREFS_V4['db/com.apple.xpc.launchd/disabled.plist']['before_sha256'],
                         data.A52Q_DEV_PREFS_V3['db/com.apple.xpc.launchd/disabled.plist']['after_sha256'])
        self.assertEqual(set(data.A52Q_DEV_PREFS_V5),{'mobile/Library/Preferences/.GlobalPreferences.plist'})
        self.assertEqual(set(data.A52Q_DEV_PREFS_V6),{'containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist'})
        self.assertEqual(set(data.A52Q_DEV_PREFS_V7),{'mobile/Containers/Data/InternalDaemon/16ABA3AE-1E6E-4EA3-8E87-81543D080B8B/Library/Caches/com.apple.LaunchServices-4035-v2.csstore',
                                                      'mobile/Containers/Data/InternalDaemon/16ABA3AE-1E6E-4EA3-8E87-81543D080B8B/Library/Caches/SystemDataOnly-com.apple.LaunchServices-4035-v2.csstore'})
        for k,v in data.A52Q_DEV_PREFS_V8.items():
            self.assertEqual((v['before_sha256'],v['after_sha256']),
                             (data.A52Q_DEV_PREFS_V7[k]['after_sha256'],data.A52Q_DEV_PREFS_V7[k]['before_sha256']))
        self.assertEqual(set(data.A52Q_DEV_PREFS_V8),set(data.A52Q_DEV_PREFS_V7))
        self.assertEqual(set(data.A52Q_DEV_PREFS_V9),{'preferences/SystemConfiguration/preferences.plist'})
