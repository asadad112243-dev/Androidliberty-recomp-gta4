# Profile-guided optimisation (PGO)

The compiler optimises `libmain` and the renderer for the code paths recorded
during real play. No PC or adb is needed.

1. GitHub > Actions > Build Android APK > Run workflow, branch `phone-fixes`,
   tick "PGO recording build". Download `LibertyRecomp-android-pgo-recording`.
2. Install it over the app and play for 10-15 minutes (drive, walk, fight).
   It runs slower than usual. The profile is written once a minute.
3. Open the launcher and tap "Save PGO profile to Downloads".
4. Put that zip in `os/android/pgo/` on `phone-fixes`. The next normal build
   merges it with the NDK's `llvm-profdata` and uses it: `libmain-*.profraw`
   for `libmain`, `rexgpu-*.profraw` for the renderer, never mixed.

To compare with and without the profile, run the workflow with "Ignore the
saved profile" ticked (artifact `LibertyRecomp-android-no-pgo`).

To stop using a profile, delete the zip. After large source changes, record a
new one: changed functions are not optimised from the old counters.
