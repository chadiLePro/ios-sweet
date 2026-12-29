"""V89r34 iOS settings edits: same size, only the intended values change."""
import plistlib
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import a52q_ios_settings as settings


def binary(value):
    return plistlib.dumps(value, fmt=plistlib.FMT_BINARY, sort_keys=False)


class Settings(unittest.TestCase):
    def test_camera_adds_only_version_zero(self):
        plist = {'TuningParameters': {'Common': {'VideoStabilization': {'a': 1}}, 'DefaultSensorIDs': {'x': '0x1'}}}
        data = binary(plist)
        end = int.from_bytes(data[-8:], 'big')
        data = data[:end] + bytes(200) + data[end:-8] + (end + 200).to_bytes(8, 'big')   # Apple's files have room
        self.assertEqual(plistlib.loads(data), plist)
        out = settings.camera(data)
        self.assertEqual(len(out), len(data))
        new = plistlib.loads(out)
        self.assertEqual(new['TuningParameters']['Common'].pop('CoreImagePortraitFilter'), {'Version': 0})
        self.assertEqual(new, plist)
        for bad in (out, binary(plist)):                    # done already, no room
            with self.assertRaises(SystemExit):
                settings.camera(bad)

    def test_jetsam_changes_only_the_renderer(self):
        many = {f'daemon{i}': {'InactiveHardMemoryLimit': 16, 'JetsamPriority': i} for i in range(300)}
        plist = {'Version4': {'XPCService': {**many, settings.RENDERER: {'ActiveSoftMemoryLimit': 300, 'InactiveHardMemoryLimit': 16}}}}
        data = binary(plist)
        out = settings.jetsam(data)
        self.assertEqual(len(out), len(data))
        self.assertLessEqual(sum(a != b for a, b in zip(data, out)), 2)
        plist['Version4']['XPCService'][settings.RENDERER]['InactiveHardMemoryLimit'] = 96
        self.assertEqual(plistlib.loads(out), plist)
        with self.assertRaises(SystemExit):
            settings.jetsam(out)

    def test_bluetooth_audio_waits_for_its_hardware(self):
        plist = {'CFBundleIdentifier': 'com.apple.audio.BTAudioHALPlugin', 'CFPlugInTypes': {'A': ['B']},
                 'BuildMachineOSBuild': '22A380017', 'DTCompiler': 'com.apple.compilers.llvm.clang.1_0', 'DTSDKBuild': '20H361s',
                 'DTSDKName': 'iphoneos16.7.internal', 'DTXcode': '1430', 'DTXcodeBuild': '14E6097d', 'MinimumOSVersion': '16.7'}
        data = binary(plist)
        out = settings.bluetooth(data)
        self.assertEqual(len(out), len(data))
        new = plistlib.loads(out)
        # Apple's AppleAOPAudioPlugin.driver: the same key and shape
        self.assertEqual(new['AudioServerPlugIn_LoadingConditions'],
                         {'IOService Matching': [{'IOProviderClass': 'IOBluetoothHCIController'}]})
        self.assertEqual({k: new[k] for k in ('CFBundleIdentifier', 'CFPlugInTypes', 'MinimumOSVersion')},
                         {k: plist[k] for k in ('CFBundleIdentifier', 'CFPlugInTypes', 'MinimumOSVersion')})
        for bad in (out, binary({**plist, 'CFBundleIdentifier': 'other'})):
            with self.assertRaises(SystemExit):
                settings.bluetooth(bad)


if __name__ == '__main__':
    unittest.main()
