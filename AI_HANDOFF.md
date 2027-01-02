# AI handoff

No `AI_HANDOFF.md` existed on any branch before 2026-12-27; this file starts it.

**Start with the Agent 1 section at the end:** current baseline, review of the other changes and the
test procedure.

## Project facts

- Goal: 20-25 FPS minimum, no sound stutter. The user reads simple English, has no PC and tests on
  the phone.
- Device: Infinix X6885 (Hot 60 Pro), Helio G200 (2x A76, 6x A55), Mali-G57 MC2, 8 GB RAM.
- Working branch: `phone-fixes` (PR #2 to `main`). A push builds the APK unless the commit says
  `[skip ci]`; a new push cancels a running build. Only `phone-fixes` APKs install over the app.
  Never uninstall the app or clear its data: that deletes the game files and saves.

## Agent 3: GPU and rendering performance (2026-12-27)

### Baseline

`237bd46` on `phone-fixes`. `41099e2` (sound) and `237bd46` (smaller shadows, thread pinning,
settings merge) have **not** been built for Android or run on the phone. The newest APK is run
52075323906 (`de0d4f3`, PGO with the two libraries' profiles merged).

### Phone measurements available

One log, 2026-12-27 07:12, from an APK older than the PGO build, 800x360, record-ahead on:

- Heavy scenes: frame 48-79 ms, GPU 43-48 ms, draw thread 24-46 ms of work.
- Typical frame about 63 ms (16 FPS). Menus are capped at 30 FPS.
- There is no per-pass GPU timing in it, so it does not show which GPU work is expensive.
- DXT decoding and disk reads were small, so texture streaming is not a first target.

### The one change: each library gets its own PGO profile

`build_native.sh` merged all six `.profraw` files into one profile and applied it to both `libmain`
and the renderer. It now merges `libmain-*` and `rexgpu-*` separately.

Checked with `llvm-profdata-20` on `os/android/pgo/liberty-pgo-20261227.zip`:

- Raw profile format 10 (needs LLVM 19 or newer; NDK r29 is fine). Three processes, two files each.
- `libmain`: 44,696 functions. Renderer: 6,818. 176 names are in both, 58 with counts in both.
- Merging changes what the compiler treats as hot (99% cutoff) and cold (99.9999%):

| | `libmain` alone | merged | renderer alone | merged |
|---|---|---|---|---|
| Hot threshold (count) | 31,287 | 120,669 | 910,360 | 120,669 |
| Functions with a hot block | 3,633 | 2,099 | 358 | 465 |
| Functions wholly cold | 27,250 | 30,718 | 5,762 | 5,602 |

So the merged profile took "hot" away from 1,534 `libmain` functions and marked 3,468 more as cold.
These counts are computed from the profiles; they are **not** a speed measurement.

This is a compiler change for CPU code. It also changes how `libmain`'s audio code is optimised;
no audio source or setting changed.

Also added: the workflow input `no_pgo` ("Ignore the saved profile") to build without PGO.

### Files changed

- `os/android/scripts/build_native.sh`
- `glue/rexglue-sdk-main/src/graphics/CMakeLists.txt`
- `.github/workflows/build-android.yml`
- `docs/android/PGO.md`
- `AI_HANDOFF.md`

### Test results (PC only)

- The script's PGO section, run with the real zip and stand-ins for `cygpath` and the NDK: `libmain`
  profile has 44,696 functions, renderer 6,818; "no PGO" gives none; recording gives `generate`.
- The renderer's CMake block, in a small test project: gets the renderer profile in a PGO build and
  `-fprofile-generate` in a recording build.
- Shell and workflow YAML syntax pass.
- **Not done:** Android build, anything on the phone. No performance gain is claimed.

### To test on the phone

1. Build twice: normal (PGO) and with "Ignore the saved profile" ticked.
2. Same place, same route, same launcher settings, "Show FPS on screen" on. Let the phone cool
   between runs. Save the log after each.
3. Compare frame time, draw thread time and GPU time. Do this for normal against PGO, and for this
   PGO build against run 52075323906 (merged profile; it also lacks the sound and pinning changes,
   so only a large difference means anything there).

The profile was recorded at `a44fc98`. Functions whose control flow changed since then are built
without counters, and the build hides that warning. Record a new profile once the code settles.

### Open items (not changed, no measurement yet)

- `237bd46` turns smaller sun shadows on by default. Their visual effect has **not** been checked:
  compare with the launcher's "Full quality shadows" ticked and unticked.
- To cut GPU time, first get per-pass GPU timing from the phone (the renderer has a per-pass export
  behind `gta4_profile_native_detailed_gpu`, so far not reachable from the launcher). Only then
  look at reflections and resolves.
- The renderer profile's highest counters are byte-vector copies for `NativeCommand`. A high count
  is not high time; measure before touching it.

## Agent 2: audio and CPU scheduling (2026-12-27)

Work began on `237bd46`, then moved onto `a865847` (Agent 3, pushed during this
work), which this file started with. No file was changed by both.
`41099e2` (XMA decode on the calling thread, mixer log line, sound switches) and
`237bd46` (pinning by job, smaller shadows, profile merge) had never been built
or run on a phone.

**Status: audio stutter is not fixed, and nothing here is tested on a device.**
This change adds measurements and a queue-size switch. It changes no audio
behaviour apart from moving a log call out of the output callback.

### nice -16

Implemented; not duplicated.

- Audio Worker: `audio_system.cpp`, `WorkerThreadMain`
- XMA Decoder: `xma_decoder.cpp`, `WorkerThreadMain`
- Sound submit thread: `xboxkrnl_audio.cpp`, `RaiseSoundThreadPriority`

Phone logs show `result=0`. Caveats:

- Older builds logged other app threads at nice -20 on this phone, which outranks
  -16. `bcb9920` records that lowering them to -4 changed neither FPS nor gaps.
- With `xma_decode_inline` (default on Android since `41099e2`), decoding runs on
  the thread that asks for it, at that thread's priority.

### Baseline, from the user's logs (builds older than 41099e2)

Silence = blocks played as silence because none was ready, first report left
out. FPS is from the on-screen display and varies with the scene, so the rows are
not a controlled comparison.

| Log | Silence | Blocks queued (limit 64) | Note |
|---|---|---|---|
| 26 Dec 08:36 | 44% | 2 to 9 | |
| 26 Dec 13:16 | 12% | 2 to 64 | old pinning on; about 15 FPS |
| 26 Dec 13:49 | 44% | 2 to 7 | |
| 27 Dec 07:12 | 62% | 1 to 4 | |
| 27 Dec 09:16 | 61% | 0 to 4 | PGO recording build, slower |

### Findings

- The queue runs nearly empty during most gameplay, far below any limit from 32
  to 64. The output is starved by the producer, so `audio_maxqframes` alone is
  not expected to change the underrun count. It does set the delay when the queue
  is full (64 blocks is about 340 ms; 32 about 170 ms).
- The phone's profile sets 64 (`default_args_non_adreno.txt`), not the code
  default of 32. Left unchanged until there are device results.
- The Audio Worker never appears among the three busiest threads on the display.
  **Unproven inference:** it spends most of each block waiting, not computing.
- Pause and Resume drain and reissue the producer's credits correctly.

### Changes in this commit

| File | Change |
|---|---|
| `include/rex/audio/audio_driver.h` | `AudioOutputStats` counters |
| `src/audio/sdl/sdl_audio_driver.cpp`, `.h` | callback only counts; adds lowest queue depth and longest gap between callbacks |
| `src/audio/audio_system.cpp` | the audio worker logs the output line; mixer line adds late blocks, longest block, blocks submitted, longest decode request |
| `include/rex/audio/xma/decoder.h`, `src/audio/xma_decoder.cpp` | longest decode request |
| `LauncherActivity.java`, `LibertyActivity.java` | "Sound buffer (test)": args.txt value, 32, 40, 48, 64 |

Paths without a prefix are under `glue/rexglue-sdk-main/`, except the Java files
(`os/android/app/src/main/java/com/libertyrecomp/`). No shader, renderer, Vulkan
or PGO profile file changed.

Left in the callback: the existing `frames_mutex_` (shared with the producer),
`SDL_PutAudioStreamData`, and error logging on failure paths.

### Checks

- Host syntax check: `audio_system.cpp`, `sdl_audio_driver.cpp` pass.
  `xma_decoder.cpp` not checked on the host (FFmpeg headers missing).
- The Android-only mixer timer block compiles on the host.
- Java: no errors other than the generated `R` class being absent.
- Android build: passed, run 52115544021 (`28526c4`), same signing key. It is
  also the first build of `41099e2`, `237bd46` and `a865847`.

### Device test (not done)

Same save, same busy spot, same route, two minutes per run, one change per run.
Note FPS and frame ms from the display and send the debug log.

1. Default settings.
2. "Old sound decoding" on.
3. "Sound on fast cores" on.
4. "Sound buffer" 32, 40, 48; 64 only to compare.

Reading the two log lines:

- `mixer:` CPU time close to total time: the mixer is slow to compute.
- CPU time far below total time: it is waiting; look at the decode figures.
- Fewer blocks submitted than mixed: some callbacks return no sound.
- Short blocks but few of them: it is not being asked often enough.
- `audio:` longest wait between callbacks far above the usual output buffer:
  the output thread is being delayed.

Keep a change only if silence falls and FPS in the same spot does not.

### Known issues

- Audio functions edited here no longer match the saved PGO profile and are
  built without its counters. The guest mixer code is unchanged.
- This build also carries the other untested changes in `237bd46` (shadow map
  size, pinning rewrite) and `a865847` (one PGO profile per library). Compare settings within this APK, not against older
  logs.
- Old pinning gave fewer gaps but cost about a quarter of the frame rate
  (`bcb9920`). Do not turn that back on as an audio fix.
- Only the Audio Worker logs the output line; if it is stuck in the guest
  callback, the line is late and covers a longer period (the seconds are shown).

### Device results (2026-12-28, user's logs, APK from run 52115544021)

This replaces "not tested on a device" above. Gameplay windows only (decoding
active). Fast-core pinning was off in all runs (`gta4_thread_pinning=0`).
Scenes and temperature were not controlled. FPS is the mean of the HUD lines.

| Log | Switches (from the log) | Play | Silence | Mixer ms/block | FPS | Temp |
|---|---|---|---|---|---|---|
| 064115 | default | 250 s | 14.4% | 6.1 | 19.3 | 35-37 C |
| 063632 | fast cores | 220 s | 4.5% | 5.4 | 20.5 | 31-34 C |
| 064628 | fast cores | 70 s | 5.5% | 5.5 | 17.5 | 37 C |
| 065030 | fast cores | 200 s | 4.9% | 5.4 | 21.5 | 36-37 C |
| 064835 | fast cores + one more, probably old decoding | 50 s | 42% | 9.8 | 19.2 | 37 C |

- Older builds gave 44-62% silence with pinning off.
- "Fast cores" is read from the log (`sound threads on cores 6,7`). "Old
  decoding" is **inferred**: one more launch argument (`args=36`) and 0.6 ms per
  decode request against 0.16-0.18 ms. Ask the user to confirm.
- No FPS loss from the fast-core switch is visible, within uncontrolled scenes.
- The sound buffer choice is not logged. The three long runs reached 57-59
  queued blocks, so they used 64. No result for 32, 40 or 48.
- In the default run silence grew from a few percent to 15-27% over five minutes.
- Still open: about 5% silence with fast cores. A mixer block takes about 5.4 ms
  of wall time (deadline 5.33 ms) but 0.08 ms of CPU. What it waits for is not
  known; decoding accounts for only part of it.
- The `liberty-pgo` zips sent with these logs hold the old recordings again. No
  new profile data is needed.

## GPU test switches (2026-12-28)

New phone logs (APK from run 52115544021, 1066x480): GPU about 40 ms in gameplay; the sun shadow
pass (640x640) has roughly a third to a half of the draws. The GPU time did not fall at the higher
resolution compared with the older 800x360 log, but the scenes and builds differ.

Three launcher switches, **all off by default**, none tested on the phone:

| Switch | Argument | Note |
|---|---|---|
| GPU time report | `gta4_gpu_pass_times` | logs `gpu-passes:` every 10 s, per render pass size; approximate on a tile-based GPU |
| Fast shader math (test) | `gta4_native_fs_relaxed_precision` | existing experimental option; watch light and shadows |
| Fewer small shadows (test) | `gta4_native_shadow_min_indices=1000` | 300 otherwise; fewer small objects cast shadows |

Test: same place and route, turn on "GPU time report" for every run, add one other switch per run,
and compare the `gpu-passes:` lines and FPS. The pass timer's logic was compiled and simulated on a
PC with stand-ins for Vulkan.

## Agent 2: what the mixer waits for (2026-12-28)

Logging only; no sound behaviour changes. Pushed with `[skip ci]`: **not built, not
run on the phone**. The user builds later.

Every 10 s, after the `mixer:` line:

- `mixer-wait:` per block: time on CPU, waiting for a free core, asleep, and how much
  of it the listed waits cover; voluntary and forced context switches.
- `mixer-wait N:` the 8 largest waits: kind, the game return address and two callers
  up, count, time per block, longest, and either the thread that signaled it (name,
  tid, guest start address, nice, time to the signal and from signal to running) or,
  for the voice lock, the thread that held it and the function it took it in.

Kinds: kernel object waits, critical section, spin lock, sleep, yield, the
`audVoiceXenon` source publication lock (shared with game threads), XMA decoder calls,
sound submit, kernel global lock (in `GetNativeObject` only). Other host locks show
only as "asleep" not covered by any wait.

Files (under `glue/rexglue-sdk-main/`): new `include/rex/audio/wait_trace.h` and
`src/audio/wait_trace.cpp`; `src/audio/{audio_system,xma_decoder}.cpp`,
`src/audio/CMakeLists.txt`, `include/rex/system/xobject.h`,
`src/system/{xobject,xevent,xsemaphore,xmutant,xthread}.cpp`,
`src/kernel/xboxkrnl/xboxkrnl_{rtl,threading,audio,audio_xma}.cpp`,
`gta4-recomp/src/gta4_audio_lifetime_trace.cpp`.

Checks: edited files syntax-checked on a PC (the Android-only parts of
`audio_system.cpp` too, with a stub `android/log.h`; the decoder with a stub FFmpeg
header); the report and voice lock code run against fake threads with address and
thread sanitizers. `gta4_audio_lifetime_trace.cpp` as a whole was not compiled (it
needs generated headers). No link or Android build.

Known costs: a few timer reads per wait on the mixer thread, one per signal on other
threads. The edited functions lose their PGO counts if they are in a profiled library.

### Phone results for the switches (2026-12-28, run 52208505813, three logs, 09:30-10:00)

- `gpu-passes:` works. Gameplay GPU time about 36-44 ms per frame. 1066x480: 27-35 ms in 37-44
  passes. 640x640 sun shadows: 1.2-2.2 ms. 266x120 and 256x256: about 1.5 ms each.
- Shadows are a small part of GPU time, so the shadow switches cannot change it much.
- The passes end at two places (`rendering-ends/frame`): resolves (L32660, about 22 per frame) and
  render target changes (L35250, 16-25 per frame; most common code 025, another color target with
  the same depth). Light-setup splits (bit 0x100) are not in the top ten, so the existing lighting
  and depth merges appear to work. No small safe merge was found. **The cost of one pass was not
  measured**, so do not assume that fewer passes means less GPU time.
- The user did not like the picture with "Fast shader math": keep it off. No clear GPU time gain
  was seen. The logs do not record launch arguments, so runs cannot be matched to switches.
- FPS drop at home (screenshot at 10:02, after the last log ended): 18.7 FPS, frame 53 ms, GPU
  44 ms. In the logs GPU temperature was at most 49 C and thermal headroom at most 0.56, so heat is
  not indicated. The cause of the drop is not known.
- Next step (done in the following commit, not tested on the phone): see below.

### GPU time by kind of work (2026-12-28, not tested on the phone)

- With "GPU time report" on, a `gpu-work:` line now follows `gpu-passes:`. It splits the picture
  size that took the most time into: gbuffer, lights-to-screen, light-setup, light-draw, radar,
  postfx (render phases of the game), unmarked (draws outside any phase) and copies (copy and
  helper passes), with passes and draws per frame.
- A pass is named after the phase of most of its draws, and copy work between passes is counted
  with the pass before it. Read the numbers as approximate (tile-based GPU).
- With "Play (Debug Log)", a `launch-args:` line records the game settings in use (not the ones
  saved in native.toml by the Display menu).
- Files: `graphics_system.cpp` (HudPassTimer), `LibertyActivity.java` (logSettings). The APK
  signing setup was not changed. Timer logic checked on a PC with stand-ins for Vulkan.

### Phone results: max vs lowest graphics (2026-12-28 14:38-14:47)

Both logs are from the **older** APK (run 52208505813: no `gpu-work:` or `launch-args:` lines,
pass-end lines L32660/L35250), so the split by kind of work is still not measured.

| Gameplay | Max graphics | Lowest graphics |
|---|---|---|
| Frames per second | about 13-17 | about 17-25 |
| GPU time per frame | 57-67 ms | 38-42 ms |
| Main picture | 1200x540, 36-41 ms | 1066x480, 29-33 ms |
| Sun shadows | 1280x1280, 12-18 ms | 640x640, 1.5-1.8 ms |

- Full-size shadows are expensive. The earlier "shadows are a small part" applies only to the
  small shadow setting.
- "360p picture" was not on in the lowest run. The two runs differ in more than one setting, so
  they do not show how much resolution alone matters.

### Phone results with `gpu-work:` (2026-12-28 15:02-15:11, run 52247911802)

| Gameplay | Log 150222 | Log 150854 |
|---|---|---|
| Picture | 1066x480 (cap 480) | 800x360 (360p picture) |
| Sun shadows | 640x640, 1.6-1.8 ms | 1280x1280, 11.5-16 ms |
| Frames per second | about 17-25 | about 14-22 |
| GPU time per frame | 40-43 ms | 40-46 ms |
| Main picture | 31-34 ms | 19-25 ms |
| of which `copies` | 9.3 ms, 16 passes | 6.3 ms, 16 passes |
| of which `postfx` | 2.4 ms | 1.5 ms |
| of which `unmarked` | 19-22 ms | 11-16 ms |

- The lower resolution clearly lowers the main picture time, so it is mostly pixel-bound.
- 360p together with small shadows has not been run. Adding the parts gives about 31 ms of GPU
  time (an estimate).
- The game's phase markers cover little of the frame: world and lights are both `unmarked`.
- Next target: the copy and helper passes. `resolves/frame` shows 12 conversion draws
  (`RecordResolveConversion`), 4 materialization draws, 5 materialization copies and 15 resolve
  copies per frame. Why the conversions are needed is not known yet;
  `gta4_native_resolve_kind_report` would list them. `gta4_native_resolve_swap` (off) is an
  existing shortcut for some resolve copies; it has not been tried on this phone.

### Copy steps (2026-12-28, not tested on the phone)

- The user tried 360p picture with Full quality shadows off and reported an average frame time of
  about 31-40 ms (no log of that run).
- Read `RecordResolve` / `RecordResolveConversion`: the conversion pass already skips loading the
  old picture on a full overwrite. No unneeded conversion was found by reading the code.
- New launcher switch "Swap instead of copy (test)" (default off) sets
  `gta4_native_resolve_swap=true`, an existing shortcut that had never been used in the Android
  profile. It can only remove whole-surface copies, not conversion passes. Check
  `resolve-swaps=` and `swap-rejects/frame:` in the log to see whether it does anything.
- "GPU time report" now also sets `gta4_native_resolve_kind_report=true` (`resolve-kinds:` lines:
  operation, size, formats, samples and the reason bits for the shader path).
- Files: `LauncherActivity.java`, `LibertyActivity.java`. Signing setup unchanged.

### First phone result of the wait log, and the helper thread (2026-12-28)

- Log `liberty-debug-20261228-150854` (fast sound cores, new decoding, 800x360, full sun
  shadows, 110 s of play): 1.0-1.1% of sound blocks silent (about 5% before; a short run
  with other settings, so not a controlled comparison). About 19 FPS.
- A gameplay mixer block takes about 5.05 ms: 0.10 on CPU, about 0.33 waiting for a core,
  the rest asleep. Almost all of it is one wait, at `82191178`, ended by the game's helper
  sound thread (guest start `821909D0`, nice -20): signal after 4.3-5.0 ms, the mixer runs
  0.3-0.5 ms later. No voice lock, critical section, spin lock, sleep or XMA wait showed on
  the mixer thread, so the earlier voice lock suspicion was wrong.
- So the next question is what the helper does in those milliseconds. Added (log only, **not
  built, not run on the phone**): `helper:`, `helper-wait:` and `helper-wait N:` lines, the
  same report as the mixer's, for one round of the helper (from waking to going back to its
  idle wait, return address `82190A28`), plus how long after the signal it ran.
  High "on CPU" means the game's own voice mixing (`sub_82191228` and below) is the cost;
  high "waiting for a free core" means contention; otherwise the wait lines name it.
- Checked with a syntax check of the Android paths and a fake mixer/helper pair on a PC
  (address and thread sanitizers; the one reported leak is the intentionally kept timer).

### Swap switch and copy reasons (2026-12-28 16:45-16:55, run 52274731225)

- Both runs: 360p, small shadow map, swap on. Logs `164537` (medium) and `164952` (lowest).
- `resolve-swaps=1.0/1.0`: only one copy per frame is swapped. `copies` time did not fall
  (6.6-6.9 ms; 6.3 ms in an earlier 360p run without swap). No gain: leave the switch off.
- The medium run ends in a 4 s flood of `placement-view-rejected reason=depth-view` (about 5000
  errors). None in the lowest run (those in its file belong to the earlier process) or in logs
  from before the switch. Cause not known; not shown to be the swap.
- `resolve-kinds`: full-size conversions are f97->97 with exponent (why01) and f37->37 for content
  held by another surface plus guest MSAA (why14). Materializations reinterpret f37<->f97. No
  safe removal found.
- Lowest run, mean of 61 HUD samples: frame 46.7 ms, GPU 32.8 ms, draw thread 21.7 ms busy, GPU
  wait 0.2 ms. The 480p run without swap: frame 43.6, GPU 39.4, GPU wait 9.7. So at 360p the GPU
  is no longer the main limit, and the lower GPU time did not raise the frame rate. What limits
  it is not established.

### Frame time report (2026-12-28, not tested on the phone)

- With "GPU time report" on, a `frame-time:` line is logged every 10 s: mean frame interval, share
  of frames up to 36 ms / 36-52 ms / longer, recorder busy and idle, what GtaWorker waited for, how
  long the game threads waited for a full queue, and the frame limit.
- Possible cause of the lost time, not proven: `gta4_frame_limit` defaults to 30 on Android, and a
  frame that misses a 60 Hz slot waits for the next one. "Don't wait for screen (test)" sets
  `--gta4_present_mode=mailbox --gta4_frame_limit=0`.
- Files: `graphics_system.cpp` (FrameWaits, ReportFrameTime). Report logic checked on a PC with
  stand-ins. Signing setup unchanged.

### Full sound recording (2026-12-28, asked for by the user instead of more small logs)

On by itself in every "Play (Debug Log)" run (nothing to switch on); normal play is
unaffected. `src/audio/sound_log.cpp`; the launcher passes the file in the
`LIBERTY_SOUND_LOG` environment variable (not a cvar, so the menu cannot save it).

- CSV rows, appended to the end of the saved debug report (`===== sound-*.csv =====`):
  `M` every mixer block and `H` every helper round (start, length, CPU, waiting for a
  core, timed waits, core, wake delay, XMA requests and time), `O` every output block
  (queued, silent), `F` core speeds every 200 ms. Two parts of at most 4 MB (roughly
  the last 3-6 minutes).
- Every 10 s in the log: `sound-mixer:`/`sound-helper:` (average, percentiles, blocks
  over 5.3 ms), `sound-out:`, `sound-cores:`, `sound-thread:` (CPU share, waiting,
  allowed cores), `sound-other-threads:` and `sound-cpu <thread> N:` (where the CPU
  time of the mixer, helper and decoder goes: a 4 ms CPU-time sampler with SIGPROF,
  named by guest function or library symbol).
- Cost on the phone is not measured (sampling, a low-priority writer thread, about
  20 KB/s to storage). Do not compare FPS between a debug-log run and a normal run.
- Checked: recorder run with fake threads on a PC (address and thread sanitizers);
  edited files syntax-checked with the Android paths on.
- CI build of `16d109e` succeeded (run 52304043980), signed with the cached key. **Not yet
  run on the phone**: the next report should end with `===== sound-*.csv =====`.

### Full time report (2026-12-29, asked for by the user instead of more one-off reports)

Launcher switch **"Full time report"** (`--gta4_time_report=true`, also turns on the GPU
report). Off by default; use it with "Play (Debug Log)". Every 20 s, tag `LibertyTime`:

- graphics chip time, core clock speeds, storage reads and major page faults;
- each thread: running, **waiting for a free core**, asleep, share on fast cores;
- processor time by part of the app, and by function (all threads; then `own` and `job`
  lines for the 8 busiest threads), including translated game functions `sub_8...`;
- where threads sleep, with the chain of callers.

How: `src/core/time_report_android.cpp` gives every thread a 4 ms CPU-clock timer
(signal SIGRTMIN+8, so it does not clash with the sound recorder's SIGPROF), walks frame
pointers, reads `/proc/self/task/*/schedstat`, and times waits with
`rex::time_report::WaitSpan` (rex::thread waits and sleeps, renderer queue, GPU fence and
screen waits). Waits elsewhere show as asleep with no place.

`build_native.sh` with `STRIP=1` now uses `--strip-debug` instead of `--strip-unneeded`,
so function names stay in the libraries (the APK grows).

Checked: the report ran on a PC (x86_64, also with address and undefined-behaviour
sanitizers) with known busy and sleep times; the new file compiles for aarch64 glibc.
**Not run on the phone.** Cost on the phone is not measured; do not compare FPS between a
report run and a normal run.

### First full time report on the phone (2026-12-29, log dcc205b1, 540p)

Three 20 s windows in gameplay (35 / 18 / 11 fps; the first includes loading):

- Graphics chip 49-64 ms a frame in the heavier windows: the main limit at these settings
  (gpu-passes: 1200x540 35-44 ms, of it copies 11 ms; sun shadows 5-9 ms).
- Processor full: the busy threads also wait 8-37 ms a frame for a free core. Core speeds
  stayed at maximum (no throttling).
- Audio helper (`XThread3A5F2500`, guest 821909D0, XMA decode): about 64% of a core; the
  sound log of the same run has 750 of 1500 mixer blocks over 5.3 ms and 20.8% silent
  output blocks. **For the audio work.** The report had shown this thread as
  `sound_log::OnSample`: an error (two sampling signals on one tick), now fixed.
- Timer thread (`rex::thread::TimerQueue`, shows as `SDLActivity` because its long name
  is rejected): constant ~16-17% of a core from polling and core-count lookups.
- `NativeCommandRetirer`: 12-17 ms a frame freeing commands.
- Guest render thread: about half its time is our capture code (`SubmitTitleCommand`).
- Last window: 9993 major page faults (memory short, not proven to be the cause).

Changes after that log (**not run on the phone**):
- Switch **"Calm timer thread (test)"** (`gta4_calm_timer_thread`, off by default): the
  timer thread sleeps until the next timer or a new item. PC test: idle 32 ms -> 0.3 ms
  CPU per 2 s, all one-shot and repeating timers fired.
- Report: stacked sampling signals handled, graphics chip time averaged over the window,
  each thread row names the function it runs most, 10 threads detailed.

### First full sound recording: the helper thread was not on the fast cores (2026-12-29)

Log `liberty-debug-20261229-120234` (540p, "Sound on fast cores" on, core speeds at maximum
in gameplay). In gameplay 15-21% of output blocks silent (30% in the last seconds).

- A mixer block averaged 6-7 ms (budget 5.33), nearly all of it waiting for the helper.
- Helper rounds: 3.3-4.3 ms CPU plus 1.1-2.8 ms waiting for a core. The pinning switch
  held only the mixer and decoder (names "Audio Worker"/"XMA"), so about 10-18% of helper
  rounds ran on an A55: about 7 ms CPU and 9-12 ms wall, against 3.5 and 5-6 ms on an A76.
- Also: inline XMA decoding inside the round about 1.7 ms; the 1 us sleep in
  `XAudioGetVoiceCategoryVolumeChangeMask` 0.24 ms a round; the wait logging itself walked
  the guest stack for hundreds of spin lock takes a round, in normal play too.

Changes (**not run on the phone**):
- CI build of `9845d94` succeeded (run 52507074022).
- The helper is named "Audio Helper", and "Sound on fast cores" now holds it too.
- No 1 us sleep on Android.
- The helper is traced only in debug log runs; spin locks are timed only when contended.

Expected to help but probably not enough alone at 540p: rounds on the fast cores already
average over 5 ms. Next candidate: the XMA decode cost inside the round. Test with the
same settings, and compare silent % and FPS.

### Calm timer and report cost (2026-12-29, logs of 14:11 and 14:56, run 52471829227)

14:11 (360p, time report and calm timer on): 12.7-15.6 fps, graphics chip 46-49 ms
(800x360 passes 30 ms, sun shadows 8 ms); 3,800-19,000 waits for a memory page from
storage per 20 s (cause not proven). 14:56 (540p, no report): 12.5 fps, chip 58 ms,
14% silent sound; 12,092 `placement-view-rejected` lines left only 45 s of log.

- The calm timer switch did not help: the thread still ran 12-14 ms a frame. A short
  (about 1 ms) timer keeps the loop going, and each turn still looked at the ring, which
  builds a `spin_wait` and reads the core count from the system.
- The time report itself cost about 9 ms a frame: it read the stack of every wait
  through the kernel. The fps of the 14:11 run is lower than without the report.

Changes (**not run on the phone**):
- Calm timer (same switch): the ring is looked at only after something new was queued.
  PC test with a 1 ms and a 16 ms timer: 181 ms -> 31 ms CPU per 2 s, all timers fired.
- Report: a wait reads its own stack directly; new `memory:` line (free, swap, game).
- `placement-view-rejected` (depth view): first 8 and each 1024th, with a count.
  `gta4_log_every_rejected_view=true` logs all.
- The sound recorder spends about 3 ms a frame in `sound_log::Writer::Name`
  (`dladdr`); not changed here (sound code).

### Phone result of run 52657665155 (2026-12-30 07:30, 540p, about 3 minutes)

Time report, calm timer, swap, lazy resolves and "Sound on fast cores" all on. The user:
"I think it's better."

- Gameplay 17-24 fps, about 20 on average (12.5 fps in the 540p log of 12-29 14:56, which
  is not the same route). Several things changed at once, so no one change gets the credit.
- Sound: 0 silent blocks in 15 of 16 ten-second windows (the first had 1.2%); mixer wait
  about 3.7 ms a block; the helper ran only on cores 6 and 7.
- Calm timer works: the timer thread is 1.4-2.3 ms a frame (was 12-14). The report's wait
  stacks no longer show up (was about 9 ms).
- Graphics chip 45-48 ms a frame in gameplay, now the main limit. In 1200x540: unmarked
  draws 20-27 ms, copies about 11 ms in 16 passes, postfx 3 ms.
- The `liberty-pgo` zip is still the old recording (and arrived cut short).
## Agent 1: audit, baseline and QA (2026-12-27)

Read-only audit of code at `c29701f` (`phone-fixes`). Nothing was built or run on a phone by Agent 1.
No audio, renderer or other production file was changed. Added: this section and
`docs/performance/summarize_log.py` (reads saved logs only).

`GS` = `glue/rexglue-sdk-main/src/graphics/gta4_native/graphics_system.cpp`

### Reference builds (preserve these)

| Name | Commit | APK run | State |
|---|---|---|---|
| R0, original reference | `de0d4f3` | 52075323906 | Built; no log from it seen by Agent 1 |
| R1, current candidate | `28526c4` (code equal to `c29701f`) | 52115544021 | Built; **never measured** |

- Download and keep the R0 APK now; CI artifacts expire.
- R1 adds, over R0: XMA inline decode, pinning rewrite, **smaller sun shadows on by default**,
  settings merge, per-library PGO and audio counters. A difference between R0 and R1 cannot be
  assigned to one change.
- Before going back from R1 to R0: run R1 once with "Full quality shadows" ticked. R1 can save
  `gta4_native_shadow_min_indices = 300` in `native.toml`, and R0 does not remove it.

### Measured data (older builds, not a controlled comparison)

Medians of one-second HUD samples with GPU at least 20 ms. Build is inferred from log markers; logs
do not record the commit. Reproduce with `python3 docs/performance/summarize_log.py <logs>`.

| Log (process) | Build (inferred) | Size | Samples | FPS | Frame ms | GPU ms | Recorder ms | Screen ms | Silence |
|---|---|---|---|---|---|---|---|---|---|
| 26 Dec 08:36 | `b8d042f` | 800x360 | 31 | 20.9 | 48 | 31 | 21 | 20 | 44% |
| 26 Dec 13:16 | `be511d4`, old pinning on | 800x360 | 61 | 14.6 | 68 | 33 | 29 | 22 | 12% |
| 26 Dec 18:46 | `9f6e757` | 800x360 | 26 | 23.4 | 43 | 32.5 | 21 | 1 | 52% |
| 26 Dec 22:58 | `60e96d5` source | 1066x480 | **5** | 20.5 | 49 | 46 | 22 | 3 | 60% (one report) |
| 26 Dec 22:59 | `60e96d5` source | 1200x540 | 49 | 14.5 | 69 | 62 | 38 | 0 | 53% |
| 27 Dec 09:16 | `a44fc98` PGO recording | 1200x540 | 59 | 12.4 | 81 | 53 | 39 | 0 | 61% |

- **User-reported baseline:** about 20-23 FPS, GPU 41-47 ms, 1066x480. Only the 22:58 session
  (about 25 seconds) matches it. Treat it as not yet reproduced.
- The 26 Dec 13:49 and 27 Dec 07:12 logs cited above were not available to Agent 1.
- "GPU ms" is the main command buffer only (not the present pass). "Recorder" is the HUD's "Draw
  thread". These are one-second averages, so there are no per-frame percentiles or 1% lows.
- CPU: in the 22:59 and 09:16 runs the busiest guest thread used 64-72% of one core and
  `GtaRecorder` 50-56%. The HUD lists only three threads.

### Audio audit

- nice -16 is set for Audio Worker (`src/audio/audio_system.cpp`), XMA Decoder
  (`src/audio/xma_decoder.cpp`) and the submitting thread (`src/kernel/xboxkrnl/xboxkrnl_audio.cpp`).
  Logs show success.
- Guest priority calls map to nice -10..4 (`src/system/xthread.cpp`, about lines 870-915). Such a
  call on a sound thread would replace -16. No log shows one.
- Game threads were seen at nice -20 in the 13:16 log. Where -20 comes from was not found.
- Output: 48 kHz, 256 samples per block (5.33 ms). Capacity is min(64, `audio_maxqframes`); the Mali
  profile sets 64. One credit starts one guest mixer callback. Pause and resume keep credits correct.
- Edge cases by reading, not seen in logs: a failed `SDL_PutAudioStreamData` loses a credit; so does
  a callback that submits nothing; an idle worker can sleep an extra 500 ms.
- SDL sources are not checked out in the audit clone, so the output thread's priority is unaudited.

### Renderer and GPU audit

- Path: guest thread captures draws (including DXT decode) -> `GtaWorker` assembles ->
  `GtaRecorder` records and submits -> presenter draws to a 2400x1080 swapchain.
- Profile: height cap 540, AA and MSAA off, draw distance down to 80%, densities 0.3, FPS guard 2,
  pinning 0, queued frames 3. Launcher default on Mali: shadow map base 128 and no shadows below
  300 indices.
- 09:16 log: median about 42 render pass ends and 39 resolves per frame.
- `GS` lines 18403, 19131, 26145, 26605, 26778, 28224, 28941, 29310 use a vertex-and-fragment
  destination stage. Candidate for unnecessary GPU waiting; **not measured**, and some may be needed.
- Off: `gta4_native_lazy_resolves`, `gta4_native_fs_relaxed_precision`. On: shader loop watchdog.
- No per-pass GPU timing exists from this phone.

### PGO profiles (`os/android/pgo/liberty-pgo-20261227.zip`)

| Process | `libmain` total count | `rexgpu` total count | Note |
|---|---|---|---|
| 18406 | 3.04e9 | 5.10e9 | no log available |
| 20026 | 3.15e9 | 5.23e9 | no log available; 97% edge overlap with 18406 (`libmain`) |
| 23456 | 16.79e9 | 42.42e9 | same PID as the 09:16 log, about 5.6 minutes |

- Format 10; 44,696 `libmain` and 6,818 renderer functions. Process 23456 carries about 73% and 80%
  of the counts.
- The counters cannot show which scenes were played. Cutscenes, fights, chases, collisions,
  explosions and death are the user's report.
- Separate them with
  `llvm-profdata merge -o libmain.profdata libmain-*.profraw` and
  `llvm-profdata merge -o rexgpu.profdata rexgpu-*.profraw`.

### Review of changes

**Agent 3, `a865847` (PGO split):** script syntax and YAML pass. Reproduced: hot thresholds 31,287 /
120,669 / 910,360, 176 shared names (58 counted in both), and the hot-function counts for each
library alone. Merged and cold counts differ a little with Agent 1's method (`libmain` merged hot:
2,119 against 2,099); the direction is the same. No defect found. Speed effect unmeasured.

**Agent 2, `28526c4` (audio counters, buffer choice):** read only; no defect found. The output
callback no longer logs. "Audio Worker is never in the top three" holds for gameplay samples (it
does appear in a few menu samples). Device behaviour unmeasured.

**`237bd46` (pinning, shadows, settings merge):** pinning logic read, no defect found.
`ProfileMerge` run on a PC against the 09:16 log's `args.txt`: pinning 2 became 0,
`gta4_native_msaa=off` was added, a second merge changed nothing, a player edit was kept.
Smaller shadows are a **visible quality change that is on by default**; not checked on a device.

### Open defects (not changed by any agent)

1. **Confirmed abort:** 26 Dec 19:54:44, invalid `pthread_t` in `pthread_gettid_np` (crash buffer in
   the 09:16 log). Suspects: `src/core/threading_posix.cpp` lines 716, 723, 750, 777, 818. No
   backtrace seen.
2. **Unconfirmed crashes:** SIGSEGV traces through `sub_8297CE78` (26 Dec 08:39 and 22:59). No
   Android crash record was seen; the user did not notice a crash.
3. **Sound stutter:** not fixed.

### Documentation that differs from the source

- `docs/android/` does not describe the new small-shadow default; `ADVANCED.md` still gives base 256
  and `shadow_min_indices` 0.
- `ADVANCED.md` gives 32 as the Android `audio_maxqframes` default; the Mali profile sets 64.
- `ADVANCED.md` says `--android_surface` is broken with the height cap. The presenter has code that
  may address it. Not tested.
- `PGO.md` asks for 10-15 minutes; the main recorded session was about 5.6 minutes.

### Test procedure (phone only)

**Fixed setup**

1. Battery above 50%, unplugged, same brightness, other apps closed, phone cool (wait 10 minutes).
2. Same save. Launcher: "Show FPS on screen" on, **"Full quality shadows" ticked** (R1),
   Fast-core pinning, Max FPS and 360p off. Screenshot the launcher settings.
3. Start with **Play (Debug Log)** every time.

**Scenes**

| ID | Scene | Time | Use |
|---|---|---|---|
| S1 | Stand at one fixed outdoor spot, camera not moved | 90 s | FPS, GPU, picture |
| S2 | Drive one fixed route | 2 min | FPS, sound |
| S3 | Same cutscene from the same save | full | sound |
| S4 | Police chase, crashes, explosions | 3 min | sound, crashes only |
| S5 | Free play | 20 min | crashes, heat |

**Each run**

1. Load, wait 60 seconds (warm-up), then play one scene only. Restart the game for each run.
2. In S1 take one screenshot.
3. Count heard stutters: none, a few, constant.
4. Close the game, save the debug log, send it with the scene ID and APK run number.
5. Check `Android/data/com.libertyrecomp/files/crash_reports/`.

**Comparing:** change one thing. Order A, B, A, B, A, B for S1 and S2. Report the median and the
range of the three runs. If the ranges overlap, report "no clear change".

**Pass for a change:** no new `Fatal signal` or crash report; silence not higher; FPS in S1 and S2
not lower; screenshot shows no unexplained difference; save still loads.

### For Agent 2

1. First ask for S1 and S2 runs on R1 (defaults, with full shadows). There is no valid R1 number yet.
2. Then one switch per pair: "Old sound decoding", "Sound on fast cores", buffer size.
3. Read the `mixer:` line: CPU close to wall time means slow mixing; far below means waiting.
4. Judge sound by silence percent, lowest queue, longest callback gap and the user's ears, together
   with FPS.
5. Ask for any crash report; defect 1 is in shared CPU threading code.
6. Tell Agent 1 the commit and APK run of each change to be regression tested.

**Final regression status:** not started. It needs device runs.

### Agent 1 update, 28 Dec: sound test verification (commit `a0c1b3d`)

This replaces "never measured" above for R1 sound. Logs `liberty-debug-20261228-*`, APK run
52115544021 (attribution from the section on device results). Scenes were not controlled. The logs
overlap (each file can start with the previous run), so lines were merged by process ID.

| Run | Launch args | Sound buffer (inferred) | Silence | Mixer ms/block |
|---|---|---|---|---|
| 064115 default | 34 | 64 | 14.5% | 6.1 |
| 063632 fast cores | 35 | 64 | 4.8% | 5.4 |
| 065030 fast cores | 35 | 64 | 5.0% | 5.4 |
| 064628 fast cores | 35 | **32** | 5.9% (short run) | 5.5 |
| 064835 fast cores + old decoding (inferred) | 36 | **32** | 43% (short run) | 10.3 |

- Agent 2's figures are confirmed within about 1 point (064835 includes one more window that sits in
  the next file).
- Correction: 064628 and 064835 reached only 25 queued blocks, against 57-58 at the same point in the
  64-block runs. They very likely used 32. Ask the user. 064835 therefore changes two things at once.
- **064115 ended with SIGSEGV traces on two threads at 06:46:07**, again through `sub_8297CE78`
  (third time: 26 Dec 08:39 and 22:59). No Android crash record was seen. Check `crash_reports/`.
- Sound is improved, not fixed. Recommended for now: fast cores on, old decoding off, buffer 64.
  Not yet a default: fast cores needs controlled S1/S2 runs for FPS and heat.
- The PGO zips saved 27 Dec 18:16 to 28 Dec 06:50 have identical contents (no new recording).
- Not reviewed by Agent 1: `a0c1b3d` (GPU test switches). The `GS` line numbers above are from
  `c29701f` and have moved.

## Agent 1, 28 Dec: crash analysis and fix

Asked for by the user ("find out why it crashed"). Touches no audio or renderer code.
**Not built with the NDK and not run on a phone.**

### 06:46:07 crash (run 064115, APK 52115544021)

Two threads faulted within 1 ms:

- `sub_82958128 > sub_82955F60 > sub_8297CE78 > sub_8296C0C8 > sub_8296BDC0+856`
- `... > sub_82849940 > sub_8285D368 > sub_8297BFC0 > sub_82978138 > sub_82977FC8+216`

The functions were recompiled here with clang 20 and the committed profile. The phone build uses
the NDK's clang, so offsets are approximate (a known call site differs by 28 bytes).

- `sub_82977FC8+216` falls on the load of the id at `r4+8` (animation data passed in).
- `sub_8296BDC0+856` falls among the loads of the animation slot `[owner+160]+52` and what it points
  to, partly inlined from `sub_82961E88`.

So both threads were reading animation data through a pointer that was no longer good. **Why it goes
bad is not established** (most consistent: freed or replaced while in use). Checked: the barrier and
child-guard patches are present in `generated/`; released guest memory stays readable, so this is a
bad pointer, not a released page.

Not fixed: the 26 Dec traces (`sub_8297AF90+460` at 08:39, `sub_8297CE78+3732` at 22:59). Same
update path; the second offset is inside a very large function and could not be mapped reliably.

### 26 Dec 19:54 abort (separate crash)

`post_execution()` joins a thread but keeps its handle. Later affinity, priority, suspend or APC
calls pass it to `pthread_gettid_np`, and Android aborts. The caller was not identified.

### Changes

- `android_stale_object_guard.cpp`: guards for `sub_8296C0C8` and `sub_82977FC8` under the existing
  `gta4_stale_object_guard` switch. When one trips, that object's animation is not updated that once.
- Same file: logs `crash-context:` (bad address, guest address, guest registers) for unclaimed
  faults.
- `threading_posix.cpp`: thread calls skip finished threads, holding the state lock. A finished
  thread's id is returned as invalid, not 0 (`setpriority` reads 0 as "the caller").

### Tested

- The real guard file against mock guest memory with ASan/UBSan: 17 cases pass (valid and empty data
  run the original; null or garbage pointers skip it).
- Syntax compile: guard file for ARM64 with the real headers; `threading_posix.cpp` in the Android
  configuration with stub system headers.

### To verify (Agent 2 / user)

1. The APK build passes.
2. Free play 20 minutes, then check the debug log for `stale-object-guard:` and `crash-context:`.
3. If it crashes again, send that log. The `crash-context:` lines give the next fix its data.

## 2026-12-30: log 073058 (high-latency sound output, third crash path)

User: "the sound is worse", "fix the crash". Log run: build 032f684, 540p, full time report
and calm timer on.

Sound. The 9ab8b8f fix did its job here: helper 100% on cores 6-7, no silent block from the
game's queue in 171 s. The new problem is after that queue. Android gave a high-latency output
(AudioTrack mAfLatency 256, frameCount 12275; 42 and 2052 on 29 Dec), which asks for 4091
frames every ~85 ms. SDL's AAudio ring (3 x 960 frames, about two kept ready) gave 11-12
blocks per request: 138 blocks/s pulled instead of 188. That gap is not counted anywhere.
Why the route differed (Bluetooth?) is not known; ask the user.
Fix: `SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES` 2048 on Android unless low-latency audio is on.
Cost: sound lags up to about 0.1 s more. Check next log: "takes 2048 sample frames at a time"
and about 188 `O` rows per second.

Crash 07:33:50: `sub_8297CE78 > sub_8296E638 > sub_8296B0E8+108`. Not covered by the guards
of 6e896a2. Likeliest (not proven): the item count at owner+1184 (six at most) was garbage.
Added guards: `sub_8296E638` and `sub_82477E30` skip a count above 6, `sub_8296B0E8` skips an
unreadable item. Why the object goes bad is still not known.

Syntax-checked only here; not run on a phone.

Build: run 52664989417 on `fdbd609` succeeded (first NDK build of 6e896a2 changes too).

### GPU: pixel-only read barriers, switch "Overlap graphics work" (2026-12-30, **not run on the phone**)

Log of 07:38 (360p, run 52657665155): graphics chip 36-44 ms in gameplay; 800x360 takes
23-29 ms in 34-43 passes; sun shadows 640x640 5-6 ms; 256x256 2.4-2.8 ms; copies 6.6 ms
in 16 passes. A fit over the windows gives about 0.4 ms a pass and 6 us a draw.

About 30 barriers a frame made a written picture wait for the vertex **and** pixel
stages. On a tile GPU (Mali) a pixel -> vertex wait stops the next vertex work from
running beside the painting. With `gta4_native_fragment_only_barriers` (launcher switch,
off by default) they wait only the pixel stage, except for pictures a vertex shader of
the frame reads (GTA IV's vehicle shaders read a damage texture, so a per-frame rule
would never apply). A picture newly read by vertex shaders gets one memory barrier at
the frame start. Barriers for cleared and newly made images are unchanged.

- Log line `read-barriers/frame: pixel-only= vertex-too= caught-up=` (GPU report on).
- The gain is **not measured**. Compare the report's total "graphics chip" time and fps
  with the switch on and off on the same route. Per-pass GPU times overlap with it on.
- Watch for flicker or wrong pictures (vehicle damage, particles, mirrors, water).
- No local compile of `graphics_system.cpp` (the build is the compile check).

### Phone result of run 52700513114 (2026-12-30 13:31, 360p, "Overlap graphics work" on)

- The user: nothing flickered or looked wrong. `read-barriers/frame`: about 26 pixel-only,
  1 vertex-too, caught-up about 0.
- 15-20 fps (usually 19); graphics chip 34-39 ms (36-44 ms at 07:38 without the switch,
  other route, so **no gain is proven**). Sound 0% silent.
- The CPU now limits the frame: the game's render thread runs 37-48 ms and waits 7-12 ms
  for a core; 17-26 ms of it is in `SubmitTitleCommand` (our copy of each of about 2200
  commands). `NativeCommandRetirer` takes about 11 ms on another thread.

### CPU: switch "Faster draw copy" (2026-12-30, **not run on the phone**)

In the 13:31 report the game's render thread spends 17-26 ms a frame in
`SubmitTitleCommand`. Most of it is the copy itself; only small parts can go without
changing what is drawn. With `gta4_native_fast_draw_copy` (launcher switch, off by default):

- changed-constant ranges come from one bit mask instead of collect, sort, unique
  (`dirty_state_delta.h`; a host test gave identical results in 4,000,000 cases against
  the old code, also with ASan/UBSan; x86 time 212 -> 91 ns a draw on random masks);
- the fixed-state checksum that only diagnostic log lines read is not computed;
- `queued_protection_mutex_` is spun on before sleeping.

Estimated gain about 1-2 ms of a 54 ms frame (an estimate, **not measured**); fps may not
visibly change. In a report compare `ValidateAndCopyCommand`, `introsort` and `syscall <-
QueueTextureProtection` under the game's render thread.

Left alone: `NativeCommandRetirer` (about 11 ms) runs on its own thread beside the frame,
so cutting it is not expected to raise fps.

Not changed, for the audio agent or the user: with `gta4_audio_big_cores=true` the Audio
Helper ran 100% on the two fast cores (26.8 ms a frame) while the game's render thread got
a fast core 46% of its time.

### The saved PGO profile no longer covers the renderer's hot functions (found 2026-12-31)

The log of run 52780327663 (`a8935dc`) warns "function control flow change detected (hash
mismatch)" for 85 symbols, all in `graphics_system.cpp`, among them `SubmitTitleCommand`,
`ValidateAndCopyCommand`, `QueueTextureProtection`, `RenderWorkerMain`, `FrameRecorderMain`,
`RecordNativeFrame` and `RecordPresent`. They are built without their counters:
`os/android/pgo/liberty-pgo-20261227.zip` is older than the code. The zips sent up to 30 Dec
hold no newer recording of the current code.

- Recording build started: run 52880644092 (`cbd85e0`, `pgo_generate`). The user plays
  10-15 minutes and sends the zip.
- Then replace the old zip in `os/android/pgo/` with only the **new** `libmain-<pid>` and
  `rexgpu-<pid>` files (old files stay on the phone and are zipped again; newest come first).
  Check that the next normal build log has no hash mismatch warnings.
- The gain is unknown until measured. Record again after large renderer changes.
- `cbd85e0` also puts the newest recording first in the saved zip (they arrive cut short).

"Faster draw copy" (`a8935dc`, run 52780327663) built; same signing key step result as before.

### New PGO recording added (2026-12-31)

The user played the recording build from run 52880644092 (about 7 minutes of play, sessions
16630, 17227, 28920) and sent `liberty-pgo-20261231-123414.zip`. Only those three sessions are
in `os/android/pgo/liberty-pgo-20261231.zip`; the zip of 27 Dec stays for its libmain coverage.
Their `SubmitTitleCommand`, `ValidateAndCopyCommand` and `RenderWorkerMain` records have new
hashes compared with the older recordings. Both libraries merge with `llvm-profdata-20`.

Still to check: the next build log has no "hash mismatch" warnings for `graphics_system.cpp`,
and a phone report with the new build (compare the render, worker and recorder threads with the
13:31 report of 30 Dec, same switches and place).

The longer later snapshots of sessions 23456 (33.7 MB) and 28659 (27-28 Dec, sent in the zips of
28 Dec and after) were never in the app. Their **libmain** files are now in
`os/android/pgo/liberty-pgo-20261228-libmain.zip` for more coverage of the game's own code. Their
renderer files are left out on purpose: they are of the older renderer.

### First phone report with the new recording (2026-12-31 13:45, run 52926986179)

Build log: 0 "hash mismatch" warnings (85 before), same signing key. **No FPS gain shown:**
18.0 / 16.0 / 17.9 fps in the three report windows (30 Dec 13:31: 18.7 / 15.4 / 18.7 / 18.7 / 18.6),
GPU 34-36 ms as before. Not a fair comparison:

- "Don't wait for screen" was on this time (`present_mode=mailbox`, `frame_limit=0`).
- The game read 89-187 MB from storage per 20 s window (3-33 MB before; 12-26 thousand page waits).
- Threads waited longer for a core (render thread 15 ms a frame, 11 ms before).
- CPU work: in the busiest window (3129 commands) GtaWorker 22 ms and `SubmitTitleCommand` 17.5 ms
  against 37 and 26 ms in a window of 3022 commands on 30 Dec; the two lighter windows show no
  clear difference. Draw mix was not controlled.

Next: the same switches as 30 Dec, "Don't wait for screen" off, several minutes in one area.

## 2026-01-01: Settings screen, phone check, fuller crash report (**not run on the phone**)

Asked for by the user: a proper settings section for every kind of player without crashes, no
existing option removed, and the APK should say whether the phone is supported before installing.

- **Settings** (one launcher button). Every earlier switch is inside it (same preference keys, so
  saved choices stay), plus choice settings in `GameSettings.java` (resolution, frame limit,
  anti-aliasing, filtering, motion blur, draw distance, densities, shadow size and distance,
  reflections) and four easy setups. "Default" passes nothing. Only listed values are passed.
- `SavedSettingsCleanup.java`: after a launcher setting goes back to Default, a line the in-game
  Save kept of it in native.toml is put back as it was.
- **Phone check** card (`DeviceCheck.java`): GPU, processor (LSE atomics), RAM, free storage.
- **Crash report**: `crash-context:` now also logs guest r0-r31, the host pc and instruction words,
  and x0-x30.
- Untested: draw distance above 100%, 720p and the "Best looks" setup on the Mali phone.

### Crash in log 20261231-170311 (17:17:55, about 15 minutes, 360p)

SIGSEGV, guest address 0x35e, in `sub_8297CE78+2916` (from `sub_82955F60 < sub_82958128`).
Same function family as the 26 Dec crashes, before the newer test switches existed. No
`stale-object-guard:` line, so the existing guards did not see it. **Not fixed**; the next
`crash-context:` lines should name the bad pointer.

Checked here: launcher Java compiles against API 23 with newer calls stubbed; 26 host checks of
the cleanup, choice and phone-check logic pass. The C++ change is compiled only by CI.

## 2026-01-01: Check locked models once per frame (**switch, off by default; not run on the phone**)

Asked for by the user: less CPU work by removing something.

- In the 31 Dec time report the game's drawing thread spends about 6 ms of a 45 ms frame in
  `memcmp <- CaptureBufferResource` (full vertex/index buffer compares). The report does not say
  whether they are buffers the game keeps locked (compared on **every** draw) or buffers unlocked
  since the last capture. Almost no copy or hash cost sits beside it, so the data is mostly equal.
- New `gta4_native_locked_buffer_once_per_frame` (launcher: Settings > Extra speed tests >
  "Check models once per frame"): a locked buffer that was not unlocked since is compared once per
  frame. Risk: a write made through an open lock between two draws of one frame shows one frame
  late. If the 6 ms is mostly unlocked buffers, the switch gains nothing.
- New log line every 120 frames, `model-checks/frame: locked=.. changed-mid-frame=..
  edited=.. skipped=..`. `locked` and `edited` are full compares (count and MB);
  `changed-mid-frame` (switch off) counts exactly the cases the switch would have missed.
- Also considered: dropping the clip-plane draws Mali throws away. Only about 55 a frame, not
  worth it.

Files: `graphics_system.cpp`, `LauncherActivity.java`, `LibertyActivity.java`.
Checked here: launcher Java compiles against API 23 with newer calls stubbed. The C++ is compiled
only by CI. No performance result yet.

## 2027-01-01: One read instead of four in guest-MSAA resolves (**not run on the phone**)

Asked for by the user: lower GPU work without lowering graphics or density (else look at the CPU).

Change (`RecordResolveConversion`): a resolve of a guest multisampled view that is backed by single
host samples, with the same guest sample layout for writer and reader and no scaling, now asks the
shader for one sample. The four it read before are the same texel, so the picture is the same. In
the 31 Dec logs these are the `why14` / `why10` resolves (about 4 at 800x360 a frame). Always on;
revert the commit to undo. Expected gain is small (under 1 ms of GPU a frame); not measured.

Read from the two 31 Dec logs (360p), for whoever works on speed next:

- The CPU limits the frame rate, not the GPU: GPU 33-37 ms a frame, draw thread busy 44-52 ms,
  GPU wait 0. Lower GPU time alone will not raise fps in these scenes.
- GPU: about 7 ms of `copies` (conversion, materialize, clear and transfer work) and 15-16 ms of
  scene draws. Render pass splits are real target changes. No other removable GPU work found.
- CPU per frame (13:46 report, 55.6 ms frames): Audio Helper 28 ms, all on the two fast cores
  (game mixer code, and 8 ms of XMA decoding, which reopens the FFmpeg decoder for each new voice:
  about 1 ms of table set-up); command retirement 10 ms (`~NativeCommand`, `RetireBatch`).
  Neither was changed: the sound is reported fixed, and retirement needs a careful redesign.
- Build settings (armv8.2-a, -O3, ThinLTO, PGO) are already in place.
- A debug-log run with "time report" on measures itself: sampling, the sound recorder and the GPU
  report switches all cost some CPU. Play with them off to judge smoothness.

Checked here: host `clang++ -fsyntax-only` of `graphics_system.cpp`.

### 2027-01-01: switch to pin only the drawing thread (not run on the phone)

Log `liberty-debug-20270101-131800` (360p, many test switches on at once, sound on fast cores):
- Heavy part: 60-69 ms a frame, graphics chip 37-41 ms. The processor is the limit.
- The guest drawing thread (XThread5CDF8500 here) was 52 ms running and 13 ms waiting for a
  core in a 69 ms frame, on the fast cores only 41% of that time.
- Audio Helper: 38 ms a frame, all on the fast cores.
- `model-checks/frame`: locked=0, skipped=0. The once-per-frame switch had nothing to skip.

Added launcher switch "Only game drawing on a fast core (test)" (off by default, non-Adreno):
passes `--gta4_thread_pinning=1`, which holds only the presenting thread on cores 6,7. The
recorder stays free, so it does not compete with the sound helper for the two fast cores.
Expected to help but not measured. The log line `thread-pinning: cores 6,7 for <thread>`
shows which thread was pinned. To undo: revert this commit or leave the switch off.

## 2027-01-02: Check unchanged models every 8th frame (**switch, off by default; not run on the phone**)

Result of the locked-buffer switch (log `liberty-debug-20270101-131800`, switch on):
`locked=0 edited=0.1 skipped=0`. It had nothing to do; the guess about the compare cost was wrong.
The `memcmp` in `CaptureBufferResource` (1.4-1.9 ms of the drawing thread's 38-52 ms in that log)
is the once-per-frame **sample** compare of unchanged buffers.

- Removed the locked-buffer shortcut, `gta4_native_locked_buffer_once_per_frame` and its counters.
- New `gta4_native_lighter_model_checks`, on the same launcher switch, now "Check models less
  often": an unchanged buffer is sampled every 8th frame. Unlocks still dirty it at once. The
  sample only looks for writes made without an unlock; no log so far has a
  `buffer shadow mismatch`. Expected gain is at most about 2 ms a frame; not measured.
- Log line is now `model-checks/frame: sampled=.. skipped=..`.

Checked here: launcher Java compiles against API 23 with newer calls stubbed. The C++ is compiled
only by CI.

## 2027-01-02: Drop tiny shadow draws at submission (**switch, off by default; not run on the phone**)

Log `liberty-debug-20270101-131800`, `skips/frame: shadow-culled=780-1040`: that many draws a
frame are captured by the drawing thread, processed by the worker, and then left out by the
recorder (`gta4_native_shadow_min_indices`, 300 by default on Mali, 1000 with "Fewer small
shadows"). The same frames record about 800-1400 draws in the 800x360 passes.

- New `gta4_native_early_shadow_cull` (launcher "Skip tiny shadows early (test)"):
  `DropSmallShadowDraw` drops those draws in `SubmitTitleCommand`, before the copy.
- The dropped draw's dirty words are ORed into the next captured draw or clear of that
  device, so no constant or state change is lost.
- Kept as before: the first small draw of each shadow map in a frame (the half-rate scan
  finds maps by their draws), registered reflection surfaces, lighting draws, snapshot or
  compare state transport, and diagnostics.
- `skips/frame` now ends with `early-shadow-dropped=`; `shadow-culled` still counts both.
- The picture should be the same. Wrong lights, colours or object positions with the switch
  on would mean a change was lost: turn it off. The frame-time gain is not measured.
