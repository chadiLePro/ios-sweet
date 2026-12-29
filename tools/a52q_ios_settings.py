#!/usr/bin/env python3
"""V89r34: two iOS settings files (D22 and D221 copies), each kept at its exact size.

CameraSetup.plist: adds TuningParameters/Common/CoreImagePortraitFilter = {Version: 0}.
  CMCapture warms up Core Image portrait filters in every mediaserverd start, for version 1
  when the key is absent, whatever preload_shaders_mask says; that aborted 31 times and
  crashed 22 times in trial 11 and Safari's page process waited 6 s for it. Any version
  other than 1 or 2 returns at once. This port has no camera driver.
com.apple.jetsamproperties: SBRendererService InactiveHardMemoryLimit 16 MB -> the first
  existing value of 96..192. It draws the home screen wallpaper with the Vulkan driver in its
  own memory (28 MB when killed, 10 times in trial 11). Only object references change.

V89r39: BTAudioHALPlugin.driver/Info.plist gets AudioServerPlugIn_LoadingConditions, the key and
  format AppleAOPAudioPlugin.driver uses: CoreAudio (HALS_PlugInManager::LoadPlugIns) then loads
  the plug-in when its hardware appears. There is no Bluetooth driver yet, so bluetoothd is off and
  the plug-in asked launchd for its service without pause (280,000 times in trial 15) until
  mediaserverd reached its memory limit: 38 of 40 exits. Build information makes the room.
"""
import plistlib
import struct

CAMERA = '/System/Library/PrivateFrameworks/CMCapture.framework/%s/CameraSetup.plist'
JETSAM = '/System/Library/LaunchDaemons/com.apple.jetsamproperties.%s.plist'
MODELS = 'D22', 'D221'
BLUETOOTH = '/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver/Info.plist'
BLUETOOTH_CLASS = 'IOBluetoothHCIController'
RENDERER = 'com.apple.springboard.SBRendererService'


def bluetooth(data):
    plist = plistlib.loads(data)
    if plist['CFBundleIdentifier'] != 'com.apple.audio.BTAudioHALPlugin' or 'AudioServerPlugIn_LoadingConditions' in plist:
        raise SystemExit('unexpected Bluetooth audio plug-in settings')
    for key in ('BuildMachineOSBuild', 'DTCompiler', 'DTSDKBuild', 'DTSDKName', 'DTXcode', 'DTXcodeBuild'):
        del plist[key]
    plist['AudioServerPlugIn_LoadingConditions'] = {'IOService Matching': [{'IOProviderClass': BLUETOOTH_CLASS}]}
    return same_size(plist, len(data))


def same_size(plist, size):
    out = plistlib.dumps(plist, fmt=plistlib.FMT_BINARY, sort_keys=False)
    table = struct.unpack('>Q', out[-8:])[0]
    if len(out) > size:
        raise SystemExit('settings do not fit')
    # zeros after the last object, before the offset table: readers go through the table
    out = out[:table] + bytes(size - len(out)) + out[table:-8] + struct.pack('>Q', table + size - len(out))
    if len(out) != size or plistlib.loads(out) != plist:
        raise SystemExit('settings check failed')
    return out


def camera(data):
    plist = plistlib.loads(data)
    common = plist['TuningParameters']['Common']
    if 'CoreImagePortraitFilter' in common:
        raise SystemExit('camera settings already have a portrait filter entry')
    common['CoreImagePortraitFilter'] = {'Version': 0}
    out = plistlib.dumps(plist, fmt=plistlib.FMT_BINARY, sort_keys=False)
    table = struct.unpack('>Q', out[-8:])[0]
    pad = len(data) - len(out)
    if pad < 0:
        raise SystemExit('camera settings do not fit')
    # zeros after the last object, before the offset table: readers go through the table
    out = out[:table] + bytes(pad) + out[table:-8] + struct.pack('>Q', table + pad)
    if len(out) != len(data) or plistlib.loads(out) != plist:
        raise SystemExit('camera settings check failed')
    return out


def jetsam(data):
    size, ref, count, top, table = struct.unpack('>6xBBQQQ', data[-32:])
    offsets = [int.from_bytes(data[table + size * i:table + size * (i + 1)], 'big') for i in range(count)]

    def number(o):
        t = data[o]
        return int.from_bytes(data[o + 1:o + 1 + (1 << (t & 15))], 'big') if t >> 4 == 1 and t & 15 < 4 else None

    def text(o):
        n, o1 = data[o] & 15, o + 1
        if data[o] >> 4 != 5:
            return None
        if n == 15:
            n, o1 = number(o1), o1 + 1 + (1 << (data[o1] & 15))
        return data[o1:o1 + n].decode()

    def pairs(i):
        o = offsets[i]
        n, o1 = data[o] & 15, o + 1
        if data[o] >> 4 != 13:
            return []
        if n == 15:
            n, o1 = number(o1), o1 + 1 + (1 << (data[o1] & 15))
        get = lambda k: int.from_bytes(data[o1 + ref * k:o1 + ref * (k + 1)], 'big')
        return [(text(offsets[get(k)]), get(n + k), o1 + ref * (n + k)) for k in range(n)]
    room = sorted((number(o), i) for i, o in enumerate(offsets) if 96 <= (number(o) or 0) <= 192)
    if not room:
        raise SystemExit('no usable limit value in the file')
    out, changed = bytearray(data), 0
    for i in range(count):
        for name, value, _ in pairs(i):
            if name != RENDERER:
                continue
            for key, v, at in pairs(value):
                if key == 'InactiveHardMemoryLimit' and number(offsets[v]) == 16:
                    out[at:at + ref] = room[0][1].to_bytes(ref, 'big')
                    changed += 1
    if not changed:
        raise SystemExit('renderer limit not found')
    return bytes(out)
