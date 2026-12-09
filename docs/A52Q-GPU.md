# A52Q GPU: Adreno 618 hardware acceleration plan (2026-12-06)

Status: investigation done, nothing on the device changed. Correction to earlier sessions: V80/V81/V88
NOTES said "the Adreno cannot run iOS's renderer". That was wrong as a blanket statement. Other ios-sweet
forks already draw the iOS 16 interface on Adreno GPUs (see "Prior art"). The correct statement is: Apple's
own GPU driver stack (AGX) cannot drive an Adreno, and must be replaced, not reused.

## 1. Where the A52 is today (code facts)

- CoreAnimation (backboardd render server) gets no Metal device and uses its software renderer (CPU).
- Frame path: CA SW renderer -> IOSurface -> `AppleCLCD::compose` (memcpy into the cached shadow) ->
  `push()` at 30 Hz (memcmp vs previous frame, changed rows into the panel memory the bootloader left
  running; V88: write-combining alias, DDR/LLCC vote).
- No GPU code exists in this repo: no GPU power, no GMU, no GPU SMMU context, no firmware loading, no
  IOAccelerator / IOGPU user client. V83..V89 are CPU-only builds.

## 2. The A52 GPU hardware (from LineageOS android_kernel_samsung_sm7125, f6bbda4)

| Item | Value | Source |
| --- | --- | --- |
| GPU | Adreno 618, chip id 0x06010800 (a6xx gen1) | sdmmagpie-gpu.dtsi `qcom,chipid` |
| GPU registers | 0x05000000 (0x40000), cx_dbgc 0x05061000, cx_misc 0x0509e000 | same |
| GPU IRQ | SPI 300, level high | same |
| GMU | 0x0506a000 (0x31000); GMU firmware `a618_gmu.bin` v1.8 | dtsi, adreno-gpulist.h |
| CP microcode | `a630_sqe.fw` | adreno-gpulist.h |
| Zap shader | `a615_zap` (.mdt/.b00-.b02), TrustZone PAS id 13, region 0x93b15000 (0x2000) | dtsi, atoll.dtsi |
| GMEM | 512 KiB | adreno-gpulist.h |
| Clock controller | GPUCC 0x05090000 (sdmmagpie layout, `qcom,atoll-gpucc`) | atoll.dtsi |
| GPU SMMU | 0x05040000; SIDs: 0 user, 2 secure, 4/5 GMU; `qcom,hyp_secure_alloc` | dtsi |
| Frequencies | 180..825 MHz (speed-bin dependent) | atoll.dtsi |

On the phone (read-only check in TWRP): `a615_zap.mdt/.b00/.b01/.b02` are present on /firmware (sda22).
`a618_gmu.bin` and `a630_sqe.fw` should be on /vendor/firmware (not mounted in TWRP yet; not checked).
These are Qualcomm/Samsung files: they stay out of git, like the Apple files.

## 3. Layer by layer: what is incompatible and what replaces it

| Layer (top to bottom) | Real iPhone | On the A52 | Replacement |
| --- | --- | --- | --- |
| App / CA API (Metal, CAMetalLayer, GLES/EAGL) | Apple frameworks | Run unchanged | none needed |
| CA render server | Metal backend (QuartzCore) | Falls back to SW: `MTLCreateSystemDefaultDevice` returns nil | a Metal device that CA accepts |
| Metal driver plugin | `AGXMetalA11.bundle` (MTLDevice for AGX G10) | **Incompatible**: emits AGX command streams and AGX ISA | our own plugin subclassing `_MTLDevice` |
| Shader compiler | AIR (LLVM bitcode) -> AGX ISA (AGXCompilerService) | **Incompatible**: Adreno runs ir3 ISA | AIR -> SPIR-V (metal2vulkan) -> NIR -> ir3 (Mesa) |
| Command model | AGX/IOGPU command buffers | **Incompatible** | Mesa Turnip (Vulkan) or freedreno (GLES) builds the Adreno PM4 streams |
| User/kernel ABI | `IOGPU` / `AGXDeviceUserClient` | Not present in our XNU | new IOKit user client (alloc BO, map, submit, fence wait) |
| Kernel GPU driver | AGX kext + firmware RTKit | Absent; AGX kexts are not even in our kernel | XNU port of the Linux msm/KGSL a6xx essentials: GPUCC/GDSC power, GMU boot + HFI, zap via SCM, SQE load, SMMU context bank, ringbuffer, IRQ/fence |
| Hardware | Apple GPU | Adreno 618 | - |

Why Android GPU binaries cannot be reused: the Adreno userspace blobs (libGLESv2_adreno.so, vulkan.adreno.so)
are Linux/bionic ELF objects that talk to `/dev/kgsl-3d0` ioctls. iOS can only load Mach-O, has no bionic,
and has no KGSL device. Rewrapping them would need an ELF loader plus a bionic and KGSL emulation layer inside
iOS processes: theoretically possible, far larger and less reliable than Mesa, which is open source, builds for
Darwin, and already supports the A618 (freedreno GLES and Turnip Vulkan both list GPU id 618).

Why the GPU cannot be driven from userland alone: the GPU needs MMIO register access, the GPU SMMU
programmed, TrustZone SCM calls (zap shader), interrupts and physically pinned memory. None of that is
reachable from an iOS process without a kernel interface. So a kernel rebuild is unavoidable for any genuine
acceleration; it stays behind a boot-arg (default off) so the CPU path remains the baseline.

## 4. Prior art (all forks of ios-sweet or HackiOS, same iOS 16.7.16 iPhone X userland)

- **ios-flame** (Pixel 4, Adreno 640, a6xx with GMU like ours; MIT license): kernel A640 driver
  (`sweet_a6xx.c`: GPUCC/GDSC, GMU boot + HFI, zap via TrustZone PAS, SQE, SMMU context bank, submit, fences),
  `SweetAccelerator` IOKit user client, and Metal through metal2vulkan + Mesa Turnip (`sweetmtl=2`):
  backboardd, SpringBoard and apps render on the GPU, 20-26 fps home-screen swipes. Closest match to the A52.
  Its METAL-NEXT.md records the traps (WC pmap bug in `pmap_sync_page_attributes_phys`, per-process VA,
  persistent pipeline cache is mandatory).
- **UniXNU / NativeAdreno** (Adreno 740): the same Metal -> metal2vulkan -> Turnip chain with a "darwin"
  Turnip kernel backend; the ABI ios-flame v2 adopted.
- **HackiOS** (POCO X5 Pro, Adreno 642L): Mesa freedreno ported to iOS, CoreAnimation draws with OpenGL ES;
  Metal for apps in progress (shader translation notes in their docs/air.md). Userland repo currently empty.
- **ios-sailfish** (Pixel 2016, Adreno 530): own kernel GPU driver + Mesa GLES + hand-written replacement
  shaders for Metal-only CA effects.
- **ios-topaz** (Redmi Note 12, Adreno 610): HackiOS GPU glue on ios-sweet. No license file: read only, do not copy.

What transfers to the A52: almost all of the ios-flame stack. Differences to handle: A618 GMU firmware and
its HFI version, GPUCC register layout (sdmmagpie, not sm8150), smaller GMEM (512 KiB), SMMU stream IDs,
Samsung hypervisor behaviour on the GPU SMMU (`hyp_secure_alloc`), zap PAS region address, and our panel path
(we push into the bootloader framebuffer; we do not have the GPU scaler they use).

## 5. Plan (incremental; every phase has a measurable gate)

Baseline rule: V83 and V87 artifacts and the `bringup/a52q-diagnostics` branch are not modified. GPU work
lives on branch `gpu/a618` (separate worktree). Every kernel change is behind `a52qgpu=N` (default 0 = the
current CPU-only behaviour).

0. **Measure the CPU baseline** (exists): A52PERF swaps/compose/push per 30 s (V88/V89).
1. **Kernel probe, CX side** (`a52qgpu=1`): turn on GPUCC CX GDSC + GMU clocks; log GDSC/clock states, SMMU
   IDR0 and free context banks. Gate: registers read back, no SError/hang. Nothing executes on the GPU yet.
2. **GMU boot** (`a52qgpu=2`): load `a618_gmu.bin` into GMU memory through a GMU SMMU bank, RPMh/PDC init,
   HFI queues; gate: `GMU_CM3_FW_INIT_RESULT` ok and HFI response.
3. **GX power + zap + SQE** (`a52qgpu=3`): GX via GMU OOB, zap via SCM PAS (id 13), SQE load, CP start.
   Gate: `RBBM_CHIP_ID`/CP alive, `RBBM_SECVID_TRUST_CNTL` cleared.
4. **First GPU-executed command** (`a52qgpu=4`): a kernel ringbuffer IB that does `CP_MEM_WRITE` of a fence
   value and a `CP_EVENT_WRITE CACHE_FLUSH_TS`; then a 2D/blit fill of a test buffer. Gate: the fence value
   written by the GPU, GPU busy counters (`RBBM_PERFCTR_CP_0` / `CP_ALWAYS_ON_COUNTER`) advance. This is the
   first genuine, verifiable GPU utilisation.
5. **GPU present** (`a52qgpu=5`): the GPU copies/scales CA's IOSurface into the panel buffer instead of the CPU
   push. Gate: A52PERF push time and CPU time vs Phase 0.
6. **User client** (NativeAdreno-style ABI: BO alloc/map/free, IOSurface import, submit, fence wait;
   per-process GPU VA). Gate: a tiny iOS test tool submits a command stream and reads back the GPU's fence.
7. **Mesa Turnip for iOS with a darwin kernel backend** (built in WSL/macOS cross toolchain), then Vulkan
   triangle in a test tool. Gate: rendered pixels verified, GPU counters.
8. **Metal plugin** (metal2vulkan runtime + frontend like ios-flame `SweetMetal2`), published to backboardd only
   first. Gate: CA uses Metal (log), frame times vs Phase 0, CPU load down.
9. Apps, pipeline cache persistence, power/frequency (GMU DCVS), stability over 30+ min.

Fallback architectures if a phase is blocked:
- Phase 3 blocked by the zap load: without it the GPU stays in secure mode and cannot run our command
  streams, so there is no zap-free route. The fix is to follow Linux's `qcom_scm_pas_*` sequence exactly
  (metadata in a physically contiguous buffer, memory setup call, auth-and-reset), as KGSL does on this phone.
- Phase 1-4 blocked by the Samsung hypervisor owning the GPU SMMU: use the SMMU context bank the hypervisor
  leaves to the OS (KGSL's `gfx3d_user`, SID 0) rather than claiming new banks.
- Phase 7/8 too heavy: OpenGL ES via freedreno + an EAGL shim (HackiOS / ios-sailfish route) for CA, with
  replacement shaders for Metal-only effects.

## 5b. Metal: concrete route (2026-12-09)

Implementation phases so far: 1-8 proven on the phone (V89r11..V89r14), 9 = GPU present (`a52qgpu=12`).

Userland: `userland/metal2` is vendored unchanged from github.com/nishant713/ios-pipa 830ec1c9 (MIT): Apple's
Metal.framework loads `SweetMetal2.bundle` (UniXNU NativeBridgeMetalFrontend + metal2vulkan) when the kernel
publishes an `IOAcceleratorES` with `MetalPluginName SweetMetal2` / `MetalPluginClassName SweetMTL2Device`; the
bundle runs on Turnip (`libvulkan_freedreno.dylib`, darwin backend) through the NativeAdreno ABI v1
(`userland/metal2/turnip/NativeAdrenoABI.h`). It is built for the same iOS 16.7.16 (20H392) root and is
chip-independent (Turnip takes the chip id from DeviceInfo). Its CI is `.github/workflows/metal2.yml`
(macOS runner, artifact `sweet-metal2`; runs on pushes to gpu/a618 that touch `userland/metal2`).

Kernel (what the A618 core must add; ios-pipa xnu 0170 `SweetAccelerator.cpp` is the MIT template and needs only
these from the core):
- `ready`, `timestamp` (CP_ALWAYS_ON_COUNTER), a fault/recovery count.
- `window(base,size)` / `window_free`: a 4 GiB GPU VA window per client in one shared 39-bit table (window i at
  (i+1) * 4 GiB), so no per-submit TTBR switch; page tables from a dedicated contiguous table pool.
- `map(iova, pages[], n, ro)` / `unmap(iova, bytes)`: 4 KiB L3 entries, then TLBIALL + sync (as phase 9).
- `submit(iova[], dwords[], n)`: CP_INDIRECT_BUFFER per IB, then CACHE_FLUSH_TS of a 32-bit seq; ring space
  checked against CP_RB_RPTR under one lock shared with the phase 9 present.
- `wait(fence, timeout)`: poll the fence word (no GPU IRQ yet).
- Full a6xx 3D init that the 2D path did not need (KGSL a6xx_start: UCHE ranges/trap base, CP_PROTECT,
  RBBM/HLSQ/PC ECO bits, GMEM range); DeviceInfo for the A618: chip id, 512 KiB GMEM, highest bank bit,
  UBWC settings, all from KGSL/Mesa's a618 entries.

Phase 10 as built (`a52qgpu=13`, `a52q_gpu.c` + `xnu/a52q/A52Accelerator.cpp`): GPU bank T0SZ 25 (39-bit);
a contiguous uncached table pool (4/2/1 MiB, bump-allocated L2/L3 tables, kept for reuse); 16 windows; one
`lck_mtx` around the ring for present and clients; `a52g_ring_put` waits on CP_RB_RPTR for space (wraps only
when the CP has caught up); IBs via CP_INDIRECT_BUFFER_PFE then CACHE_FLUSH_TS into scratch 0x150; waits are
capped at 5 s, and a capped wait that fails marks the GPU hung (logged; clients refused; present turns off).
Self test (step 23): an IB mapped read-only at 4 GiB writes a marker at 4 GiB + 4 KiB through the same calls a
client uses. Then `sweetmtl` publishes the service. The a6xx init already in phase 6 is KGSL's A618 list (UCHE
ranges and trap base, GMEM 0x100000 + 512 KiB, ROQ, PC ECO, UBWC NC mode bits); CP_PROTECT is left off.
DeviceInfo: chip 0x06010800, GMEM 512 KiB at 0x100000, trap base 0x1fffffffff000, highest bank bit 14,
UBWC version 2, macrotile 0. V89r15 also showed that the 2D copy needs CACHE_INVALIDATE (UCHE) first; that is event 49 (0x31) on A6xx, not 31 (V89r16 used 31 and the copy stayed stale). V89r16 stopped logging about 30 s into phase 10, before its first line, so the table pool (now 1 MiB, falling back to 512 or 256 KiB) is allocated early next to the GMU pool and phase 10 logs each sub-step.

Phases: 10 = kernel ABI + `sweetmtl=1` (Vulkan-only service) and `vktest` on the phone; 11 = `sweetmtl=2`,
`SweetMetal2.bundle` for backboardd (CoreAnimation renders through Metal); 12 = all apps. Deploying the bundle and
the dylib needs them in the root (/System/Library/Extensions) or a path the exec policy and AMFI accept: still to be
worked out against this project's root image and exec catalog.

## 6. Licences

ios-flame: MIT (attribute). Mesa: MIT. metal2vulkan: GPL-2.0+ OR LGPL-3.0+. Linux msm/KGSL: GPL-2.0 (use as
documentation of register sequences; write our own code). ios-topaz: no licence (do not copy).
