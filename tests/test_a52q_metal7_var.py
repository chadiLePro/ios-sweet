"""V89r30's /var record: exact file edits, exact added folders, and the root revision it goes with."""
import copy
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import a52q_metal2_add_method as metal
import a52q_persistent_data as data

NEW, OLD = next(iter(data.ROOT_REVISIONS.items()))


def snapshot():
    return dict(format='a52q-runtime-var-v1', target='/dev/block/sda31', offset_bytes=data.ROOT_BYTES,
                bytes=data.DATA_BYTES, sha256='1' * 64, root_sha256=OLD, source_boot_sha256='2' * 64,
                source_kernel_sha256='3' * 64, root_preserved=True, original_boot_restored=True,
                other_file_data_preserved=True, development_migration_skip='a52q-dev-prefs-v11',
                repair_changed_files=copy.deepcopy(data.A52Q_DEV_PREFS_V11),
                development_added_trees=copy.deepcopy(data.ADDED_TREES['a52q-dev-prefs-v11']))


class Metal7Var(unittest.TestCase):
    def refuse(self, record):
        with self.assertRaises(ValueError):
            data.validate_runtime_snapshot(record, OLD)

    def test_exact_record_only(self):
        data.validate_runtime_snapshot(snapshot(), OLD)
        for change in (lambda s: s.pop('development_added_trees'),
                       lambda s: s['development_added_trees'].pop('containers/Bundle'),
                       lambda s: s['development_added_trees']['staged_system_apps'].update(files=3841),
                       lambda s: s['repair_changed_files'].pop('local/mtl2-clients'),
                       lambda s: s.update(development_migration_skip='a52q-dev-prefs-v10')):
            record = snapshot()
            change(record)
            self.refuse(record)

    def test_chain_of_edits_and_root(self):
        pins = data.A52Q_DEV_PREFS_V11
        self.assertEqual(pins['local/mtl2-clients']['before_sha256'],
                         data.A52Q_DEV_PREFS_V10['local/mtl2-clients']['after_sha256'])
        self.assertEqual(pins['mobile/Library/Preferences/com.apple.migration.plist'], dict(
            before_sha256='2c8b8563b740e9fdf44cd9d0ca7a18157f54513d583f19963cc3c7817b81d499',
            after_sha256='a01000cc62cf0eadd9858f0f349f1a9d04f93eb44778ed37ef9d8590237da8bb'))
        self.assertEqual((data.var_root(NEW), data.var_root(OLD), data.var_root('f' * 64)), (OLD, OLD, 'f' * 64))
        apps = data.ADDED_TREES['a52q-dev-prefs-v11']['staged_system_apps']
        self.assertEqual(apps['folders'] + apps['files'], 9415)

    def test_plugin_tool_takes_only_the_reviewed_input(self):
        with self.assertRaises(ValueError):
            metal.add_method(b'\xcf\xfa\xed\xfe' + bytes(1000))
        amfi = (Path(__file__).resolve().parents[1] / 'xnu/a52q/a52q_amfi.c').read_text(encoding='utf-8')
        self.assertIn('0xce,0x86,0xca,0x59,0x96,0xd7,0x8c,0xfb,0xd1,0x6a', amfi)


if __name__ == '__main__':
    unittest.main()
