# GPU bottleneck analysis, V89r36 (trial 14, 2026-12-29)

Measured on the Galaxy A52 4G. Sources: a52q-dev.log, a52q-sample.log and the live USB log of trial 14, a52q-dev.log of trial 13.
No code was changed for this analysis.

## Result

Normal use is NOT at 60 fps: about 23 draws/s while something moves (bounds 18..31). Trial 13: about 21 (16..29).
The two trials had different use, so this is not a proven gain.

The 58 draws/s after t=786 s does not count: it starts when the display was switched off and on within 0.6 s, which left the
lock screen stuck half way over the home screen (user photo). It shows only that swap, GPU copy and panel can carry about 60
draws/s when the scene is cheap (3..5 ms of GPU per frame, copies included).

## Measurements

| | trial 13 | trial 14, normal (t=210..750) | trial 14, after the glitch |
|---|---|---|---|
| draws / shown | 4179 / 4113 | 2926 / 2777 | 4188 / 3693 |
| draws replaced before shown | 1.6 % | 5.1 % | 11.8 % |
| gaps <=17, 25, 34, 50, 100, more ms | 137 304 1065 793 1367 513 | 229 300 582 619 751 445 | 3009 952 52 25 33 117 |
| gaps <=25 ms (of those <=100) | 12 % | 21 % | 97 % |
| draws/s while moving (estimate) | 21 | 23 | 58 |
| swap_end call, avg (r35: plus 11.3 ms GPU wait) | 3.4 ms | 1.8 ms | 1.1 ms |
| panel copy call, avg / max | 7.8 / 46 ms | 13.4 / 71 ms | 3.1 / 33 ms |

- "While moving" ignores gaps over 100 ms (idle and real stalls cannot be told apart) and uses the middle of each gap group.
- GPU clock 750/750/750 MHz in every window from t=240 s, 35.3..46.9 degC, no throttling, fault, hang or recovery.
- GPU busy, 30 s average: up to 49 %; best second 94 %. GPU time per draw in normal use: roughly 8..26 ms (busy time / draws;
  windows do not line up exactly, all clients together).
- Copies: surface to shadow about 1.0 ms, shadow to panel about 2.5 ms of GPU time.
- Panel: 45 -> 60 pictures/s, "panel at 60 Hz WORKS, kept", "every panel tick WORKS, kept".
- CPU clusters at their maximum: 1804 MHz (6 small cores), 2323 MHz (2 big). Free memory low point 3313 pages (52 MB).

## Findings

1. Submission and scheduling. PROVEN DEFECT: the Metal runtime starts its scheduler, GPU waiter, completion and handler threads
   with spawn_user_interactive, but run_at_user_interactive exists only for target_os "macos" and "linux" (exit_guard.rs). On iOS
   it is empty. All 31 samples of those threads in backboardd show priority 31; its drawing thread has 54. Every frame passes
   through several of them. Effect on the frame rate: not measured.
2. CPU blocking. swap_end is no longer the limit: it went from about 15 ms (r35: 11.3 wait + 3.4 copy) to 1.8 ms, and the frame
   rate hardly moved. So something else sets the pace.
3. The larger part of a normal frame is not GPU work: at t=240 a draw used about 8 ms of GPU and the copy call took 3 ms, but
   most gaps were 26..50 ms. Which CPU thread or wait fills the rest is NOT measured yet.
4. Frame pacing. The panel copy runs on the display timer's thread and waits up to 10 ms for the GPU and the panel link, then for
   the client work queued before it. A copy over about 15.7 ms makes the timer skip a tick, and iOS gets no vsync then. In
   normal use 41 % of the copies (1132 of 2774 at t=764) ran into that 10 ms limit. Tick intervals are not logged yet.
5. Scheduler. The kernel treats the 6 small and 2 big cores as equal (A52CPU.cpp: one cluster), so the drawing thread can land on
   a small core. How often it does: not measured.
6. Heavy scenes are also GPU limited: about 26 ms per draw at t=750. 60 fps there needs less GPU work, not a higher clock.
7. Shader compilation, waits inside Metal and surface cache flushes: counters exist (native_bridge_metal_telemetry) but were off.
8. Memory: 52 MB free at the low point, but windows with 200 MB free were as slow, so it is not the main limit.

## Plan: one change per trial

0. Measurement only: tick intervals, tick-to-swap time, big/small core share and CPU time of the drawing threads, GPU start/end per
   submission in the kernel; Metal telemetry on through /var/local/mtl2-telemetry.
1. Runtime threads at user-interactive on iOS (one cfg line). Needs the Metal bundle from the Mac runner, so a push.
2. The display timer no longer waits for the panel copy (own thread). Kernel only, behind a new a52qdisp bit.
3. Drawing threads on the big cores, only if step 0 shows them on small ones.
4. Less GPU work per frame (blur size, one copy less by flipping), chosen from the step 0 numbers.

Every step: the same scripted use (home pages 60 s, App Library 30 s, Control Center 30 s), rollback to V89r36
(BOOT c188da7d...). 90 Hz is looked at only after 60 is measured in normal use.
