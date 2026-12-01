# A52 HID discovery — V53

The SWEET configuration registers `SweetHIDTouch : IOHIDEventService` through
IOResources. The A52 configuration had no equivalent digitizer personality.
This is a demonstrated source difference; it does not establish the cause of
backboardd's `-[NSURL initFileURLWithPath:]: nil string parameter` exception.

`xnu/a52q/A52HIDDigitizer.inc` adds a separate virtual discovery service using
the existing HID queue/user-client implementation. `xnu/a52q/apply.py` includes
it on A52 and registers its own IOResources personality. SWEET remains intact.
The service requires the A52 display node, 1080x2400 canvas and `a52q_ui=1`.
It supplies Digitizer/TouchScreen usage, DisplayIntegrated and 16.16 SurfaceWidth
and SurfaceHeight. The 67x150 mm values come from the target's Samsung panel DT
properties, not measured touch calibration. Transport is Virtual, IDs unassigned;
`A52QDiscoveryOnly=true` and `A52QInputHardwareAvailable=false` are explicit.

Registration and user-client-open results enter the existing CRC observer log.
The measured backboardd already carries the HID user-access entitlement checked
by the existing client. No entitlement bypass, controller callbacks or synthetic
touch events are added. Display, RAM reservations, UFS, KeyStore, code catalog
and Apple executables remain unchanged.

Source a628ffc compiled and linked in full HFS Actions run 46675737364; 104
archived overlay source hashes were checked. Kernel SHA256:
`75351d623de3f7bd3430438d58548ba283386ad1d4841d3741528c0e33e9cef8`.
No QEMU was run.

## V53 physical result — December 1, 2026

The operator saw the Apple logo disappear, followed by flashing colours.
A CRC-valid observation records `hid_open class=A52HIDDigitizer type=65737563
ret=00000000 hardware_events=0`. Later observations reach `owner=2 frames=2334`.
Thus the new virtual HID client opened successfully and the display bridge
submitted updates. These observations do not prove a rendered lock screen or
functional touch. Forty corrupt observer copies were rejected; 122 unique
CRC-valid records survived.

The captured persistent launchd log marks SpringBoard PID27 and backboardd PID57
running. No new crash report for either was found in the captured catalog; this
does not establish that either daemon remained healthy. The retained framebuffer
samples are predominantly black/grey, insufficient to identify their full contents.
The surface logs report BGRA1080x2400 with source stride4352; the exact compiled
blitter already handles that source stride independently of display stride4320,
row by row. Another speculative stride or pixel-format change is not justified.

Original BOOT was restored and freshly hash-verified. Root hash is unchanged.
The post-trial4GiB /var backup was captured losslessly and independently
decompressed/hash-verified; native read-only fsck returned0 and its image hash
remained unchanged. No further phone write was made. A subsequent diagnostic
should compare bounded source-surface pixels with destination readback for the
same submitted frame before changing compositing or scanout behaviour.
