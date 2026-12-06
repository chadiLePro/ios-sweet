# iOS-Sweet V82 audit (2026-12-06)

This audit covers what is installed on the Galaxy A52 4G today and the source
that built it. No changes were made.

What I looked at:
- /var as saved after the V82 trial: `D:/A52-iOS16-var-after-v82`, plus a
  checked working copy in `D:/A52-iOS16-storage-data-post-v82-native`.
- Crash reports in `mobile/Library/Logs/CrashReporter`. The phone's clock
  reads 1969, so reports from several trials (V74–V82) are mixed together.
- The launchd log and `a52q-dev.log`.
- The iOS root image (`E:/A52-iOS16/ios16-source-transfer-v9.ext4`).
- The shared-cache code for UIKit and PhotosUICore.

**Each item is marked as one of:**
- **CONFIRMED:** I proved it from logs, code or files.
- **SUSPECTED:** a likely explanation I have not yet proven.

Nothing here has been fixed or tested on the phone yet.

## 0. Baseline facts

- The system is **iOS 16.7.16 (20H392)**, not 16.5. Every crash report says
  20H392.
- The kernel is V82 (commit 272a234).
- /var is a 4 GiB HFS+ volume with 3.18 GB free. fsck found it clean after
  V82.

**CPU clocks (V82), CONFIRMED by the hardware cycle counters, the same at
20 s and at 180 s:**

| Part | Speed |
|---|---|
| Little cores (cpu0–5) | 1804 MHz |
| Big cores (cpu6–7) | 2323 MHz (counter: 2.35 GHz) |
| L3 cache | 1459 MHz |

- Temperature is **not monitored** yet. Only the chip's own thermal limiter
  (LMh) protects it. Adding a temperature readout is on the to-do list.

**Display:**
- The panel is 1080×2400 pixels at 3× scale, which iOS sees as
  **360×800 points**. No real iPhone has that screen size.
- The status bar is forced to the Split1080 layout. That fixed the rdar bar
  (V80).

## 1. Confirmed bugs and root causes

### 1.1 Photos crashes (CONFIRMED chain, last link SUSPECTED)

1. Photos (MobileSlideShow, 2 reports) aborts in
   `-[PXZoomableInlineHeadersDataSourceManager initWithAssetsDataSourceManager:]`.
   That is an internal consistency check while it builds the library view,
   and it fails because the photo library never opened.
2. The library service, `assetsd`, aborts every time (6 reports). It
   deliberately throws **"assetsd requires TCCPhotosService access"** at
   assetsd+0x162f0, right after
   `[PLPhotoLibraryBundleController sharedInstance] photosAccessAllowedWithScope:7`.
3. `tccd` does start (launchd log, pid 38). So the privacy system answers
   "no" for assetsd itself.
4. SUSPECTED: tccd normally grants assetsd photo access because of its
   private TCC entitlement (`com.apple.private.tcc.allow`). On our kernel,
   either tccd cannot read that entitlement, or the TCC database lacks the
   entry.
5. Next step: read assetsd's entitlements and tccd's decision path, then fix
   in the narrowest place. That is probably how our AMFI shim returns
   entitlements to tccd. No new kernel if the TCC database is the cause.

### 1.2 Missing Home Screen apps (CONFIRMED)

These are present only as placeholders (`/System/Library/AppPlaceholders`):
Mail, Tips, Reminders, Notes, Calendar, Clock, Calculator, Weather, Maps,
Contacts, FaceTime, Files, Music and 19 others.

- iOS ships the real bundles in `/private/var/staged_system_apps`. Our root
  image has them there: 32 apps, 509.6 MB.
- On the phone's /var, `staged_system_apps` is **empty**. Our /var was built
  by hand and never received them.
- So Siri Suggestions lists them (the placeholders are registered), but
  SpringBoard hides them because nothing is installed.
- IconState.plist already places Calendar, Notes, Maps, Weather, Tips,
  News, Photos, Phone, Messages, Safari, App Store and Settings.
- Fix: copy the genuine staged bundles from the iOS image into
  `/var/staged_system_apps`. They are Apple's own, not fakes, and there is
  room.
  - Open question (SUSPECTED): whether installd or the data migrator picks
    them up at boot on our setup.
  - Writing about 0.5 GB of new files into /var needs a new, careful HFS
    write step. Today's tools only edit files in place.

### 1.3 Wallpaper (CONFIRMED asset present)

- The authentic iOS 16 default wallpaper is **`7400.WWDC_2022`**, in
  `/Library/Wallpaper/Collections/iOS_16~iphone.wallpaperCollection`. It is
  the original layered CoreAnimation version (Background / Floating /
  Foreground).
- It exists only for 375×812, 393×852 and 430×932 points. **There is no
  360×800 variant**, which is our size.
- PosterBoard, the iOS 16 lock-screen/wallpaper service, crashed once: a
  trap in `-[PBFPosterExtensionDataStore _stateLock_setupSwitcherConfigurationForFirstTime]`.
  That is the first-run wallpaper setup.
- SUSPECTED: the first-run setup cannot pick a default poster for the
  unknown screen size, so there is no default wallpaper.
- The asset itself is fine, and nothing needs downloading or replacing.

### 1.4 Messages and Settings stalls (CONFIRMED symptom)

- Messages: 3 reports of "failed to terminate gracefully after 5.0s", with
  up to 73% CPU over 34 s.
- Settings: 9 of the same report.
- So the apps' main threads are busy for seconds at a time. Messages also
  has a `cpu_resource` report.
- The root cause is not yet established. Candidates:
  - The software renderer's cost per frame.
  - Keyboard and text-input work on the main thread.
  - Services that the apps wait on, which are crashing (see 1.6).

### 1.5 Keyboard, Control Center and Phone layout (SUSPECTED common cause)

- All three are "wrong size or position" problems on a screen size no
  iPhone has (360×800 points).
- UIKit and SpringBoard choose many layouts from per-device tables:
  - We already proved this for the status bar (rdar bar, V80).
  - We also proved it for the screen-corner shape, V76:
    `_loadBitmapForScreen:type:`.
- The keyboard geometry, Control Center module grid and in-call layout very
  likely work the same way.
- The keyboard "jumping into place after a few seconds" fits a layout that
  is first computed for a default size and then corrected.
- **Recommended fix (one change for all three):** present the display to iOS
  as a real iPhone size, 375×812 points (1125×2436, iPhone X/11 Pro class),
  scaled onto the 1080×2400 panel.
  - The kernel already has this path; V76 tried it.
  - V76 failed only because UIKit looked for a screen-corner shape file with
    an "-A" suffix that doesn't exist for that size.
  - The remaining research step is how UIScreen picks that type: the device
    identity (MobileGestalt) versus the screen.
  - If we pick a consistent identity, the keyboard, Control Center, Phone,
    the 375-point wallpaper and the status bar can all use stock layouts.

### 1.6 Crashing or looping services (CONFIRMED)

Each process caps at 25 reports, so "25" means it crashed at least that
often.

| Process | Reports | Cause | Note |
|---|---|---|---|
| cryptexd | 25 | `panic: failed to get crypto algorithm` in libimg4 (secure-boot chip query) | Needs Apple secure-boot hardware; cannot work here. Candidate to disable like fairplayd, to stop the respawn churn. |
| CommCenter | 25 | SIGSEGV in mutex lock, plus aborts | No modem. Most reports predate V79; re-check before deciding. |
| SpringBoard | 22 + 3 | corner-shape abort (V76) and pid_hibernate SIGSYS (V74) | Both fixed. Not current. |
| locationd | 25 | code-signing kill | Old; locationd has been disabled since V76. |
| backboardd | 5 | SIGBUS in vImage blend | Fixed in V75 (surface mapping). |
| mediaserverd, splashboardd, announced | 1 each | display query and IOSurface alignment | Low priority. |

### 1.7 Settings > About (open, parked by the user)

- Still hangs after V79 fixed the IOKit-quiet cause.
- driverkitd now checks in by itself (`A52IOKITD release=0`). The remaining
  blocker is unknown.

## 2. Things that are not possible

| Request | Why |
|---|---|
| GPU, OpenGL ES, Metal | Not possible (see V80/V81 NOTES). The UI stays on the CPU renderer. |
| Calls, SMS, cellular | No modem support. |
| Wi-Fi | The WCN3990 needs a full driver. |
| Bluetooth | Disabled. |
| 90 Hz | The panel has no refresh-rate control yet. Today's 30 Hz pacing is a software choice. |

## 3. Recommended fix order

The order is based on evidence and matches your priorities where it can.
Each fix is one change, then a trial, then a check.

1. **Display identity → 375×812 points** (keyboard, Control Center, Phone,
   wallpaper size).
   - Research first: how UIScreen picks the corner-shape type, done offline
     with no phone writes.
   - Likely kernel or boot-arg work plus a host ADT change.
   - If research shows it can't be done cleanly, fall back to fixing the
     keyboard alone.
2. **Photos:** trace tccd's decision for assetsd, then fix the entitlement
   or the TCC database.
3. **Messages and Settings stalls:** after step 1, take a stackshot during a
   stall and fix what blocks the main thread.
4. **Removable apps:**
   - Copy the 32 genuine staged bundles into `/var/staged_system_apps` with
     a new reviewed HFS file-add tool.
   - Then check installd/data-migrator registration.
5. **Wallpaper:** set or let PosterBoard pick `7400.WWDC_2022` once the
   screen is 375×812. Check that the PosterBoard first-run crash is gone.
6. **Services:**
   - Disable cryptexd if nothing needs it.
   - Re-audit CommCenter under V82.
   - Keep the disabled list minimal.
7. **Performance:**
   - Frame pacing: 30 → 60 Hz push now that the CPU is fast.
   - Add temperature logging.
   - Reduce service churn.
8. **Visual polish:** icons, typography and transitions, after the above.

## 4. Risks and recovery

- **Every trial is temporary.** It uses `fastboot boot`, plus a few exact
  /var block writes made with your approval. The watcher puts stock BOOT
  back automatically.
- **Every /var change can be rolled back.**
  - The full /var is saved and verified after every trial (gzip, SHA-256):
    `D:/A52-iOS16-var-after-v82/var.raw.gz` (47fc1409…).
  - Each writer also keeps a rollback for the blocks it changed.
- **What is never touched:** bootloaders, recovery, modem, persist, EFS,
  dtbo, vbmeta and the GPT.
  - The Android backups and partition dumps stay intact.
  - The iOS root partition is read-only and has not changed:
    0f4bcaa7…312149.
- **Highest-risk upcoming item: the display identity change.**
  - V76 failed this way: black screen and a SpringBoard abort loop. The
    system recovered through TWRP.
  - Research first, so the next attempt is not a guess.
- **Second-highest: adding about 0.5 GB of apps to /var.**
  - It needs a new HFS write tool.
  - It will be tested on a copy, with fsck and a full readback, before any
    phone write.
- **Rule that still applies:** a second boot of a trial image always panics.
  Go straight back to TWRP after each trial.
