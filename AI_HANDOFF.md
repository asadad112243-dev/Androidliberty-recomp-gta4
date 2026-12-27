# AI handoff

No `AI_HANDOFF.md` existed on any branch before 2026-12-27; this file starts it.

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
