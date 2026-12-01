# V54 surface-to-framebuffer trace

V53 opened the A52 HID client and submitted display updates, but the operator
saw flashing colours rather than a readable UI. Its pstore reports BGRA surfaces
1080x2400 with4352-byte source rows. The compiled path already copies each row
into the4320-byte display rows. The working logo uses the same inhibited
framebuffer mapping. Neither a three-byte conversion nor a new panel register
value is justified by this evidence.

The only V54 source edit is in `xnu/a52q/software_ui.py`: A52-only instrumentation
after the existing `a52q_ui_copy_rect` call. The copy's return value is recorded.
Attempts1,2,4,...,2048 each record64 evenly distributed pixels from the validated
copy rectangle. A barrier precedes readback. The observer records source and
destination hashes, mismatches, source nonuniformity, rectangle, surface ID,
offset and both row strides. No raw image or personal pixel values are logged.
No additional framebuffer write, CTL_START or redraw is introduced. SWEET's path
is unchanged, as are the logo, UFS, KeyStore, catalog and protected-memory map.

The pstore observer already uses CRC protection and repeated records. Only records
with the current payload nonce and a valid CRC should be used. `blit` fields:

| Field | Meaning |
| --- | --- |
| ok | Existing bounded copy accepted the supplied rectangle |
| sp / dp | Source / destination bytes per row |
| sh / dh | Hash of64 source / framebuffer samples after the copy |
| neq | Number of unequal sampled source/destination pixels |
| vary | Number of source samples differing from its first sample |

Matching hashes establish equality only at those64 sample locations. They do not
prove a full correct image, scanout timing, GPU support or SpringBoard rendering.
A mismatch may also reflect a producer changing its surface concurrently; these
reads do not implement a graphics fence. `vary=0` describes the sampled pixels,
not the entire surface. Use the observations to choose the next change rather
than labeling flashing colours a lock screen.

The target trial still requires its reviewed BOOT and bounded writable-/var
approval and a manual return to TWRP for log collection and BOOT restoration.
QEMU and broad host suites remain disabled; the full supported kernel build and
its archived source hashes are the build verification.
