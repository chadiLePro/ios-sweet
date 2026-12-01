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
No QEMU was run. Runtime discovery, client-open success, functional touch and a
rendered lock screen remain unverified. Next trial must retain HID observations,
backboardd exception details and the operator's display report independently.
