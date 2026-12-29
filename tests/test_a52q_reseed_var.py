"""V89r31's /var record: the LaunchServices rebuild edit and an honest BOOT state."""
import copy
import hashlib
import plistlib
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import a52q_persistent_data as data

ROOT = '6a6adb237d091a672518195dd936152bc13acaab257056b0b4c45a9d0d7b2007'


def snapshot(**change):
    return dict(dict(format='a52q-runtime-var-v1', target='/dev/block/sda31', offset_bytes=data.ROOT_BYTES,
                     bytes=data.DATA_BYTES, sha256='1' * 64, root_sha256=ROOT, source_boot_sha256='2' * 64,
                     source_kernel_sha256='3' * 64, root_preserved=True, original_boot_restored=False,
                     trial_boot_in_place=True, other_file_data_preserved=True,
                     development_migration_skip='a52q-dev-prefs-v12',
                     repair_changed_files=copy.deepcopy(data.A52Q_DEV_PREFS_V12)), **change)


class ReseedVar(unittest.TestCase):
    def test_record(self):
        data.validate_runtime_snapshot(snapshot(), ROOT)
        old = snapshot(original_boot_restored=True)
        del old['trial_boot_in_place']
        data.validate_runtime_snapshot(old, ROOT)

    def test_boot_state_must_be_consistent(self):
        silent = snapshot()
        del silent['trial_boot_in_place']
        for bad in (silent, snapshot(original_boot_restored=True), snapshot(trial_boot_in_place=False),
                    snapshot(original_boot_restored=0), snapshot(root_preserved=False)):
            with self.assertRaises(ValueError):
                data.validate_runtime_snapshot(bad, ROOT)

    def test_poster_clients(self):
        pins = data.A52Q_DEV_PREFS_V13
        self.assertEqual(pins['local/mtl2-clients']['before_sha256'],
                         data.A52Q_DEV_PREFS_V11['local/mtl2-clients']['after_sha256'])
        good = snapshot(development_migration_skip='a52q-dev-prefs-v13', repair_changed_files=copy.deepcopy(pins))
        data.validate_runtime_snapshot(good, ROOT)
        with self.assertRaises(ValueError):
            data.validate_runtime_snapshot(snapshot(development_migration_skip='a52q-dev-prefs-v13'), ROOT)
        self.assertEqual(set(data.ROOT_REVISIONS.values()), {ROOT})

    def test_no_camera_shader_preload(self):
        pins = data.A52Q_DEV_PREFS_V14
        self.assertEqual(list(pins), ['mobile/Library/Preferences/com.apple.coremedia.plist'])
        self.assertEqual(pins[list(pins)[0]]['before_sha256'], hashlib.sha256(b'').hexdigest())
        self.assertEqual(pins[list(pins)[0]]['after_sha256'], hashlib.sha256(
            plistlib.dumps({'preload_shaders_mask': 0}, fmt=plistlib.FMT_BINARY)).hexdigest())
        data.validate_runtime_snapshot(snapshot(development_migration_skip='a52q-dev-prefs-v14',
                                                repair_changed_files=copy.deepcopy(pins)), ROOT)
        with self.assertRaises(ValueError):
            data.validate_runtime_snapshot(snapshot(development_migration_skip='a52q-dev-prefs-v14'), ROOT)

    def test_metal_timing_report(self):
        pins = data.A52Q_DEV_PREFS_V15
        self.assertEqual(set(pins), set(data.A52Q_DEV_PREFS_V14) | {'local/mtl2-telemetry'})
        self.assertEqual(pins['local/mtl2-telemetry'], dict(before_sha256=hashlib.sha256(b'').hexdigest(),
                                                            after_sha256=hashlib.sha256(b'1\n').hexdigest()))
        data.validate_runtime_snapshot(snapshot(development_migration_skip='a52q-dev-prefs-v15',
                                                repair_changed_files=copy.deepcopy(pins)), ROOT)
        with self.assertRaises(ValueError):
            data.validate_runtime_snapshot(snapshot(development_migration_skip='a52q-dev-prefs-v14',
                                                    repair_changed_files=copy.deepcopy(pins)), ROOT)

    def test_only_the_two_stores(self):
        self.assertEqual(len(data.A52Q_DEV_PREFS_V12), 2)
        self.assertTrue(all(k.endswith('.csstore') for k in data.A52Q_DEV_PREFS_V12))
        extra = snapshot()
        extra['repair_changed_files']['mobile/Library/Preferences/com.apple.springboard.plist'] = dict(
            before_sha256='4' * 64, after_sha256='5' * 64)
        with self.assertRaises(ValueError):
            data.validate_runtime_snapshot(extra, ROOT)


if __name__ == '__main__':
    unittest.main()
