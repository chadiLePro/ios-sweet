# System audit and plan after trial 15 (V89r37), 2026-12-29

Sources: trial 15 logs (phone-logs/metal15), the source tree, the /var image after the trial, and the phone's device tree
and firmware folders read from TWRP. "Measured" = from this boot. "Suspected" = not proven yet. Reports in the crash folder
come from many boots and stop at 25 per process, so loops below are counted from this boot's launchd log instead.

## 1. Measured in trial 15

| What | Result |
|---|---|
| launchd starts | 39.3 s after power-on (the full 30 s IORTC wait was still used) |
| GPU and Metal ready | 48.6 s (trial 14: about 185-195 s) |
| backboardd and SpringBoard restarted by the kernel | yes, at 62 s; the user saw no circle |
| Keybag boot step | 0.1 s (trial 14: 27.6 s) |
| Draws per second while moving, t>=150 s | 23.0 (gaps above 100 ms left out); NOT 60 |
| CPU time of the drawing thread per frame | 27.2 ms on average (a 60 Hz frame is 16.7 ms) |
| CPU time of all of backboardd per frame | 39.0 ms |
| Frames handed over on a big core | 48 % |
| GPU busy, t>=150 s | 11-26 % on average, 750 MHz, 48.2 C at most |
| Metal, commit to done | 1 pass: 3.5 ms median (p90 14.9). 4+ passes: 33.9 ms median (p90 55.7), about 98 draws, 8.2 Mpixel |
| Screen copy (CPU) | 5-20 ms average per window, 86 ms worst |
| Display ticks | about 10 % later than 25 ms while in use, 1.7 s worst during the start |
| ReportCrash + launchd | 42-55 % of all CPU time from t=120 s on, 1.3-2.0 cores all the time |
| Services started again and again (336 s) | mediaserverd 41, CommCenter 24, three speech extensions 12 each, parsecd 5 |
| com.apple.BTAudioHALPlugin.xpc lookups by mediaserverd | about 400,000 repeated log lines (not all are this message) |
| GPU faults, recoveries | none found in the log |
| Apps | 32 of 32 installed, 3840 of 3840 files, every size equal to the original |

Reduce Transparency was switched during the trial at unknown times, so trial 15 and 14 are not a clean comparison.

## 2. Problems by class

Confirmed bugs
- V89r37 pause: a52g_sleep() asked "fast" (2 s) before "quick" (50 ms), so quick never applied to the early steps.
  Fixed in source as a52g_pause(), with a test that runs the real code. Not on the phone yet.
- mediaserverd crashes and restarts all the time. Cause open. It also means no audio.
- CommCenter crash loop (no modem behind it). ReportCrash spends its time on these loops.
- Kernel log time and iOS dates: the clock starts in 1969/1970, there is no real-time clock driver.
- metal2vulkan runtime threads run at priority 31 on iOS (their fast class is only set on macOS).
- Metal shaders refused: compositeFixupAndAddNoise in mediaserverd needs function constant 2.

Performance bottlenecks, largest first
1. Drawing takes 27 ms of CPU per frame on one thread. This alone rules out 60 fps, whatever the GPU does.
2. ReportCrash and launchd use 1.3-2.0 cores, and compete with that thread.
3. Frames with 4 or more passes (blur) need about 34 ms from commit to done.
4. The CPU copies each frame to the panel on the display clock thread, which delays ticks.
5. All 8 cores are one group for the scheduler: a busy drawing thread lands on a small core half of the time.
6. The Metal library translates calls at run time; its share of the 27 ms is not known yet.

Missing drivers
- Wi-Fi (section 3), modem, Bluetooth, audio, camera, sensors, GPS, real-time clock, real battery gauge, sleep/suspend.

Missing framework integration
- Wi-Fi: iOS talks to wifid and Apple's own Wi-Fi driver family. wifid refuses to load on this hardware entry.
- Bluetooth is disabled in disabled.plist; mediaserverd still asks for its audio plug-in.
- Music needs a framework that is missing; some Metal calls are not implemented.

Hardware limits
- No Apple secure processor: no Face ID, no real data protection; cryptexd cannot get its crypto chip.
- Safe top GPU speed used: 750 MHz with heat control. The panel can tick at 90 Hz (seen in trial 13); iOS at 90 fps is untested.

Suspected, not proven
- The keybag stall of trial 14 came from the IOKit hold that is now released earlier. One good boot is not proof.
- Memory: 100-280 MB free most of the time. Whether this slows iOS is not measured.
- Safari speed: cannot be judged while the PC does not share its internet.

Build system
- The PC relink reuses a Mac-built kernel and recompiles only the changed files. It is not a clean build and is not called one.
  It refuses changes outside its list. A clean kernel and the Metal bundle need the GitHub Mac runner (a push).
- 3 test modules fail for old reasons (policy.c, persona.c do not compile on the PC; one guard count 9 != 4).

## 3. Wi-Fi: what this phone has (read from the phone)

- Chip: Qualcomm WCN3990. Bus: inside the SoC, node qcom,icnss@18800000, registers 0x18800000 (8 MiB), 12 interrupts,
  SMMU stream 0xc0, 2 MiB firmware memory at 0x93900000. Four supply rails (cx-mx, 1.8 xo, 1.3 rfa, 3.3 ch0).
- The Wi-Fi firmware runs on the MODEM processor, as its part "wlan_pd" (modemuw.jsn, instance 180). So the modem processor
  must be started first: PAS id 4, memory 0x8b000000 (137 MiB), firmware on the modem partition (68 MiB).
- wlanmdsp.mbn (3.8 MB) and the board files bdwlan.* are on /firmware. The modem asks the main CPU to send them.
- Same chip and connection as Linux's ath10k "snoc" driver on SC7180, a close relative of this SoC. The first mainline
  device tree posted for the A52 4G (July 2026) does not list Wi-Fi or modem, so nobody can be copied one to one.

Steps, each one a separate trial with its own stop point:
| Step | Goal | Proof |
|---|---|---|
| W1 | Start the modem processor through TrustZone | "ready" signal, no reset for 10 min |
| W2 | Shared memory message link (SMEM, GLINK, QRTR) | list of modem services in the log |
| W3 | Small file service + service list for the modem | firmware asks for wlanmdsp.mbn, gets it |
| W4 | Wi-Fi control messages (QMI WLFW), firmware memory | "firmware ready", chip and board id |
| W5 | Data rings, scan | names of nearby networks |
| W6 | WPA2 join, DHCP, DNS | a web page over Wi-Fi, no cable |
| W7 | iOS: first as a network cable, later the Wi-Fi page in Settings | normal use |

Rules: modemst1, modemst2, fsg, efs and sec_efs are never written. The modem normally wants to save data there; it gets a
copy in RAM and its writes are thrown away. Opening point: TrustZone answers "not supported" for id 4, but it said the same
for the GPU id 13, which then worked. So this answer proves nothing.
Largest risks: W1 (Samsung's own modem checks) and W7 (Apple's private Wi-Fi interface). Settings may never work fully.

## 4. Plan, in this order

| Nr | Change | Why now | Passed when |
|---|---|---|---|
| 1 | V89r38: pause fix | ready, tested, small | Metal ready before launchd, launchd clearly before 39 s |
| 2 | Find and stop the mediaserverd loop at its cause, then CommCenter | 1.3-2.0 cores lost | ReportCrash + launchd below 10 % |
| 3 | Profile the drawing thread (samples in the kernel, no behaviour change) | 27 ms must be split up first | the largest parts are named |
| 4 | Fix the largest part; Metal thread priority (Mac build) | needs 3 | drawing thread below 12 ms per frame |
| 5 | Panel copy off the clock thread | 86 ms worst case | late ticks below 1 % |
| 6 | Big cores for the drawing thread | needs 2 and 4, else it only hides them | big core share above 90 % |
| 7 | Blur cost on the GPU | 34 ms frames | 4+ pass frames below 16 ms |
| W | Wi-Fi W1-W7 | large and separate; starts after 2 | table above |
| later | touch delay, sleep/wake, audio, battery, cold boot and 30 min heat tests, 90 Hz | | |

Each change: one trial, before and after numbers from the same A52CPU/A52FRAME/A52TOP lines, one rollback image.
60 fps is not promised: steps 2-7 have to bring a frame from 27 ms CPU and up to 34 ms GPU to below 16.7 ms.