package com.libertyrecomp;

import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.res.AssetManager;
import android.os.Build;
import android.os.Bundle;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.view.View;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Hosts the Graine RexGlue runtime.
 *
 * <p>SDL owns the window, the event loop and the native thread. Before SDL
 * loads libmain.so this class only prepares what the runtime reads from the
 * environment:</p>
 * <ul>
 *   <li>{@code XDG_DATA_HOME} - the app's external files directory. The title
 *       keeps everything under {@code LibertyRecomp/} there, so the game is
 *       pushed to {@code /sdcard/Android/data/com.libertyrecomp/files/LibertyRecomp/game}
 *       without any storage permission.</li>
 *   <li>{@code REX_RESOURCES_DIR} - fonts, button prompts and the RPF key,
 *       copied out of the APK on the first launch of each install.</li>
 *   <li>{@code args.txt} next to {@code LibertyRecomp/} - one cvar per line,
 *       passed to SDL_main, so settings change without a rebuild.</li>
 *   <li>{@code driver.txt} beside it - "system" to bypass the bundled Turnip
 *       Vulkan driver.</li>
 * </ul>
 */
public class LibertyActivity extends SDLActivity {

    private static final String TAG = "LibertyRecomp";
    private static final String RESOURCES = "Resources";
    private static final String RESOURCES_STAMP = ".stamp";
    private static final String DEFAULT_ARGS = "default_args.txt";
    /** First-launch profile for non-Adreno GPUs (Mali etc.): lighter world, see the file. */
    private static final String DEFAULT_ARGS_NON_ADRENO = "default_args_non_adreno.txt";

    /** True when the GPU is an Adreno (KGSL device present); same test as DriverBridge. */
    static boolean isAdrenoGpu() {
        return new File("/dev/kgsl-3d0").exists() || new File("/sys/class/kgsl").exists();
    }

    private String[] mArguments = new String[0];
    /** "--android_surface=WxH" in args.txt: fixed swapchain size, scaled to the panel by the display hardware. */
    private static final String SURFACE_ARGUMENT = "--android_surface=";
    private int mSurfaceWidth;
    private int mSurfaceHeight;
    /**
     * "--android_display_hz=N" in args.txt: ask Android for the display mode that runs at N Hz
     * (0 = leave the panel as the system set it). Guest vblanks are derived from the display's
     * vsync, and a 144 Hz or 90 Hz panel does not divide evenly into the console's 60 Hz.
     */
    private static final String DISPLAY_HZ_ARGUMENT = "--android_display_hz=";
    private float mDisplayHz;
    private String mDriverMode = DriverBridge.TURNIP;
    /** driver.txt as found, for the launch report. */
    private String mDriverText;
    private File mDataRoot;
    private static final String LAUNCH_REPORT = "last_launch.txt";
    /** Intent extra from the launcher's "Play (Debug Log)". */
    static final String EXTRA_DEBUG_LOG = "debug_log";
    /** Launcher "Settings": the picked game settings, see {@link GameSettings}. */
    static final String EXTRA_CHOICES = "perf_choices";
    /** What the launcher overrides, see {@link SavedSettingsCleanup}. */
    private static final String LAUNCHER_RECORD = "launcher_settings.txt";
    /** Launcher "Performance test settings": no sun shadow map. */
    static final String EXTRA_SHADOWS_OFF = "perf_shadows_off";
    /** Launcher "Performance test settings": fixed 0.5 draw distance. */
    static final String EXTRA_HALF_DRAW_DISTANCE = "perf_half_draw_distance";
    /** Launcher "Performance test settings": GPU held at its highest clock. */
    static final String EXTRA_GPU_TURBO = "perf_gpu_turbo";
    /** Launcher "Performance test settings": Android's sustained performance mode. */
    static final String EXTRA_SUSTAINED = "perf_sustained";
    /** Launcher "Performance test settings": draw distance follows thermal headroom. */
    static final String EXTRA_THERMAL_GUARD = "perf_thermal_guard";
    /** Launcher "Max FPS mode": the lightest picture, see {@link #MAX_FPS_ARGUMENTS}. */
    static final String EXTRA_MAX_FPS = "perf_max_fps";
    /** Launcher "Fast-core pinning" (non-Adreno only). */
    static final String EXTRA_PINNING = "perf_pinning";
    /** Launcher "Only game drawing on a fast core": pinning of that one thread. */
    static final String EXTRA_PIN_DRAWING = "perf_pin_drawing";
    /** Launcher "Show FPS on screen", see {@link PerformanceHud}. */
    static final String EXTRA_HUD = "perf_hud";
    /** Launcher "Full processor speed": see android_perf_hint_boost. */
    static final String EXTRA_SPEED_BOOST = "perf_speed_boost";
    /** Launcher "Don't wait for screen": no vsync and no 30 FPS pacing. */
    static final String EXTRA_NO_SCREEN_WAIT = "perf_no_screen_wait";
    /** Launcher "Old drawing method": turns off record-ahead and parallel DXT decoding. */
    static final String EXTRA_OLD_DRAWING = "perf_old_drawing";
    /** Launcher "Old sound decoding": XMA on its own thread again (xma_decode_inline). */
    static final String EXTRA_OLD_SOUND = "perf_old_sound";
    /** Launcher "Sound on fast cores" (non-Adreno only): see gta4_audio_big_cores. */
    static final String EXTRA_SOUND_FAST_CORES = "perf_sound_fast_cores";
    private static final String[] OLD_SOUND_ARGUMENTS = {"--xma_decode_inline=false"};
    private static final String[] SOUND_FAST_CORES_ARGUMENTS = {"--gta4_audio_big_cores=true"};
    /** Launcher "Sound buffer": audio_maxqframes for this run, 0 keeps args.txt's value. */
    static final String EXTRA_SOUND_BUFFER = "perf_sound_buffer";
    /** Launcher "Full quality shadows" (non-Adreno only): off uses the small shadows below. */
    static final String EXTRA_FULL_SHADOWS = "perf_full_shadows";
    /** A quarter of the shadow map's pixels; only while the player has not picked a size. */
    private static final String[] SMALL_SHADOW_MAP = {"--gta4_shadow_map_base_size=128"};
    /** No shadows for tiny objects. */
    private static final String[] SMALL_SHADOW_CASTERS = {"--gta4_native_shadow_min_indices=300"};
    /** Launcher "GPU time report": see gta4_gpu_pass_times. */
    static final String EXTRA_GPU_TIMES = "perf_gpu_times";
    private static final String[] GPU_TIMES_ARGUMENTS = {"--gta4_gpu_pass_times=true",
            // Which picture copies need a conversion pass, and why.
            "--gta4_native_resolve_kind_report=true"};
    /** Launcher "Full time report": see gta4_time_report. Brings the GPU report with it. */
    static final String EXTRA_TIME_REPORT = "perf_time_report";
    private static final String[] TIME_REPORT_ARGUMENTS = {"--gta4_time_report=true"};
    /** Launcher "Calm timer thread": see gta4_calm_timer_thread. */
    static final String EXTRA_CALM_TIMER = "perf_calm_timer";
    private static final String[] CALM_TIMER_ARGUMENTS = {"--gta4_calm_timer_thread=true"};
    /** Launcher "Overlap graphics work": see gta4_native_fragment_only_barriers. */
    static final String EXTRA_OVERLAP_GPU = "perf_overlap_gpu";
    private static final String[] OVERLAP_GPU_ARGUMENTS = {
            "--gta4_native_fragment_only_barriers=true"};
    /** Launcher "Faster draw copy": see gta4_native_fast_draw_copy. */
    static final String EXTRA_FAST_COPY = "perf_fast_copy";
    private static final String[] FAST_COPY_ARGUMENTS = {"--gta4_native_fast_draw_copy=true"};
    /** Launcher "Check models less often": gta4_native_lighter_model_checks. */
    static final String EXTRA_MODELS_ONCE = "perf_models_once";
    private static final String[] MODELS_ONCE_ARGUMENTS = {
            "--gta4_native_lighter_model_checks=true"};
    /** Launcher "Swap instead of copy": see gta4_native_resolve_swap. */
    static final String EXTRA_SWAP_PICTURES = "perf_swap_pictures";
    private static final String[] SWAP_PICTURES_ARGUMENTS = {"--gta4_native_resolve_swap=true"};
    /** Launcher "Fast shader math": see gta4_native_fs_relaxed_precision. */
    static final String EXTRA_FAST_MATH = "perf_fast_math";
    private static final String[] FAST_MATH_ARGUMENTS = {
            "--gta4_native_fs_relaxed_precision=true"};
    /** Launcher "Fewer small shadows": see gta4_native_shadow_min_indices. */
    static final String EXTRA_FEWER_SHADOWS = "perf_fewer_shadows";
    private static final String[] FEWER_SHADOWS_ARGUMENTS = {
            "--gta4_native_shadow_min_indices=1000"};
    /** Launcher "Skip tiny shadows early": see gta4_native_early_shadow_cull. */
    static final String EXTRA_EARLY_SHADOW_CULL = "perf_early_shadow_cull";
    private static final String[] EARLY_SHADOW_CULL_ARGUMENTS = {
            "--gta4_native_early_shadow_cull=true"};
    /** Launcher "Half-rate sun shadows": see gta4_native_shadow_interval. */
    static final String EXTRA_SHADOWS_HALF_RATE = "perf_shadows_half_rate";
    /** Launcher "Skip unused copies": see gta4_native_lazy_resolves. */
    static final String EXTRA_LAZY_RESOLVES = "perf_lazy_resolves";
    private static final String[] LAZY_RESOLVES_ARGUMENTS = {"--gta4_native_lazy_resolves=true"};
    private static final String[] OLD_DRAWING_ARGUMENTS = {
            "--present_record_ahead=false", "--gta4_dxt_decode_helpers=0",
            "--gta4_native_keep_depth_attached=false"};
    /** Launcher "360p picture". */
    static final String EXTRA_TINY_PICTURE = "perf_tiny_picture";
    private static final String[] NO_SCREEN_WAIT_ARGUMENTS = {
            "--gta4_present_mode=mailbox", "--gta4_frame_limit=0"};
    private static final String[] TINY_PICTURE_ARGUMENTS = {"--gta4_output_height_cap=360"};
    private static final String[] MAX_FPS_ARGUMENTS = {
            "--gta4_output_height_cap=480",
            "--gta4_native_upscaler=native",
            "--gta4_native_anti_aliasing=off",
            "--gta4_native_msaa=off",
            "--gta4_texture_filtering=bilinear",
            "--gta4_motion_blur=false",
            "--gta4_draw_distance_scale=0.5",
            "--gta4_dynamic_draw_distance=false",
            "--gta4_traffic_density_scale=0.2",
            "--gta4_parked_car_density_scale=0.2",
            "--gta4_ped_density_scale=0.2",
            "--gta4_scenario_ped_density_scale=0.2",
            "--gta4_reflection_aa=off",
            "--gta4_native_shadow_interval=0",
            "--gta4_native_water_reflection_interval=0",
            "--gta4_native_environment_reflection_interval=0",
            "--gta4_fps_guard=0",
    };
    /** Launcher "Performance test settings": the port's shortcuts off (gta4_hack_registry.h). */
    static final String EXTRA_SAFE_MODE = "perf_safe_mode";
    /** Launcher "Performance test settings": reflection intervals in frames. */
    static final String EXTRA_WATER_REFLECTION_INTERVAL = "perf_water_reflection_interval";
    static final String EXTRA_OTHER_REFLECTION_INTERVAL = "perf_other_reflection_interval";
    private boolean mDebugLog;
    private File mDebugLogFile;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        prepareEnvironment();
        super.onCreate(savedInstanceState);
        // A controller-driven game sends no touch events for minutes at a time.
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        applyDisplayRefreshRate();
        if (getIntent() != null && getIntent().getBooleanExtra(EXTRA_HUD, false)) {
            addContentView(new PerformanceHud(this), new android.widget.FrameLayout.LayoutParams(
                    android.view.ViewGroup.LayoutParams.WRAP_CONTENT,
                    android.view.ViewGroup.LayoutParams.WRAP_CONTENT,
                    android.view.Gravity.TOP | android.view.Gravity.CENTER_HORIZONTAL));
        }
        // Steady clocks the device can hold, instead of peaks followed by
        // throttling (only where the device supports it).
        Intent intent = getIntent();
        if (intent != null && intent.getBooleanExtra(EXTRA_SUSTAINED, false)) {
            android.os.PowerManager power = (android.os.PowerManager) getSystemService(POWER_SERVICE);
            boolean supported = power != null && power.isSustainedPerformanceModeSupported();
            if (supported) getWindow().setSustainedPerformanceMode(true);
            android.util.Log.w("LibertyRecomp", "sustained performance mode: "
                    + (supported ? "on" : "not supported by this device"));
        }
    }

    /**
     * Requests the panel mode at {@link #mDisplayHz}, keeping the current resolution. Falls back
     * to a plain preferred refresh rate when no exact mode exists. It is a hint: the system (or a
     * vendor game-mode setting) may still pick another rate, which the renderer's vblank timing
     * tolerates.
     */
    @SuppressWarnings("deprecation")
    private void applyDisplayRefreshRate() {
        if (mDisplayHz <= 0f) return;
        try {
            android.view.Display display = getWindowManager().getDefaultDisplay();
            android.view.Display.Mode current = display.getMode();
            android.view.Display.Mode match = null;
            for (android.view.Display.Mode mode : display.getSupportedModes()) {
                if (mode.getPhysicalWidth() != current.getPhysicalWidth()
                        || mode.getPhysicalHeight() != current.getPhysicalHeight()) continue;
                if (Math.abs(mode.getRefreshRate() - mDisplayHz) > 0.5f) continue;
                match = mode;
                break;
            }
            WindowManager.LayoutParams params = getWindow().getAttributes();
            if (match != null) {
                params.preferredDisplayModeId = match.getModeId();
            } else {
                params.preferredRefreshRate = mDisplayHz;
            }
            getWindow().setAttributes(params);
            Log.w(TAG, "display: was " + current.getRefreshRate() + " Hz, asked for " + mDisplayHz
                    + " Hz (" + (match != null ? "mode " + match.getModeId() : "preferred rate") + ")");
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot request " + mDisplayHz + " Hz", e);
        }
    }

    /**
     * Picks the Vulkan driver before SDL loads libmain.so; see DriverBridge.
     * When no driver can run the game, the error thrown here is shown by
     * SDLActivity in a dialog instead of the game closing without a word.
     */
    @Override
    public void loadLibraries() {
        String status = DriverBridge.initialize(this, mDriverMode);
        String reason = DriverBridge.unusableReason(status);
        writeLaunchReport(status, reason);
        if (reason != null) {
            throw new UnsatisfiedLinkError(reason
                    + "\n\nSupported GPUs: Qualcomm Adreno 6xx and 7xx, ARM Mali (experimental)."
                    + "\nA report was saved to Android/data/" + getPackageName()
                    + "/files/" + LAUNCH_REPORT + ".");
        }
        super.loadLibraries();
    }

    /**
     * Device, GPU and driver facts of this launch in the data folder, so a
     * player without adb can attach them to a bug report.
     */
    @SuppressWarnings("deprecation")
    private void writeLaunchReport(String driverStatus, String problem) {
        if (mDataRoot == null) return;
        StringBuilder report = new StringBuilder();
        String version = "?";
        try {
            PackageInfo info = getPackageManager().getPackageInfo(getPackageName(), 0);
            version = info.versionName + " (" + info.versionCode + ")";
        } catch (Exception ignored) {
        }
        report.append("Liberty Recompiled for Android ").append(version).append('\n');
        report.append("time: ").append(new java.util.Date()).append('\n');
        report.append("device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
                .append(" (").append(Build.DEVICE).append(", board ").append(Build.BOARD)
                .append(", hardware ").append(Build.HARDWARE).append(")\n");
        if (Build.VERSION.SDK_INT >= 31) {
            report.append("soc: ").append(Build.SOC_MANUFACTURER).append(' ')
                    .append(Build.SOC_MODEL).append('\n');
        }
        report.append("android: ").append(Build.VERSION.RELEASE).append(" (API ")
                .append(Build.VERSION.SDK_INT).append(")\n");
        report.append("abis: ").append(String.join(", ", Build.SUPPORTED_ABIS)).append('\n');
        try {
            report.append("page size: ")
                    .append(Os.sysconf(android.system.OsConstants._SC_PAGESIZE)).append('\n');
        } catch (Exception ignored) {
        }
        String kgsl = readFirstLine(new File("/sys/class/kgsl/kgsl-3d0/gpu_model"));
        report.append("kgsl gpu: ").append(kgsl != null ? kgsl : "(not readable or not Adreno)")
                .append('\n');
        report.append("driver.txt: ")
                .append(mDriverText == null ? "(none)" : "\"" + mDriverText + "\"")
                .append(" -> ").append(mDriverMode).append('\n');
        report.append("driver status: ").append(driverStatus).append('\n');
        if (mDebugLog) {
            report.append("debug log: ")
                    .append(mDebugLogFile != null ? mDebugLogFile.getAbsolutePath() : "could not start")
                    .append('\n');
        }
        report.append("result: ").append(problem == null ? "driver usable, starting the game"
                : "cannot start: " + problem.replace('\n', ' ')).append('\n');
        try (OutputStream out = new FileOutputStream(new File(mDataRoot, LAUNCH_REPORT))) {
            out.write(report.toString().getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.w(TAG, "writing the launch report failed", e);
        }
        Log.i(TAG, "launch report:\n" + report);
    }

    @Override
    protected SDLSurface createSDLSurface(Context context) {
        SDLSurface surface = super.createSDLSurface(context);
        if (mSurfaceWidth > 0 && mSurfaceHeight > 0) {
            surface.getHolder().setFixedSize(mSurfaceWidth, mSurfaceHeight);
            Log.i(TAG, "fixed surface " + mSurfaceWidth + "x" + mSurfaceHeight);
        }
        return surface;
    }

    @Override
    protected String[] getArguments() {
        return mArguments;
    }

    /**
     * SDL re-requests the orientation when it creates its window. It reads the
     * SDL_ORIENTATIONS hint from application-level SDL_ENV.* metadata only, so
     * the manifest's activity-level entry never reached it: with no hint and a
     * resizable window it asked for FULL_USER, and phones held upright turned
     * the game to portrait (seen on a moto edge 30 fusion and a Samsung).
     * The game is landscape only, in either direction.
     */
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        super.setOrientationBis(w, h, resizable, "LandscapeLeft LandscapeRight");
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            hideSystemBars();
        }
    }

    // The launcher's performance test settings replace these cvars' lines in
    // args.txt for this run (the file itself is left as it is).
    private void applyPerformanceTestArguments(List<String> arguments) {
        Intent intent = getIntent();
        if (intent == null || !intent.hasExtra(EXTRA_SHADOWS_OFF)) return;
        boolean shadowsOff = intent.getBooleanExtra(EXTRA_SHADOWS_OFF, false);
        // The picked settings first: every switch below wins over them.
        String[] choices = intent.getStringArrayExtra(EXTRA_CHOICES);
        if (choices != null) {
            for (String choice : choices) {
                if (GameSettings.isOffered(choice)) override(arguments, new String[] {choice});
            }
        }
        // 0 = off.
        int water = Math.max(0, Math.min(intent.getIntExtra(EXTRA_WATER_REFLECTION_INTERVAL, 1), 3));
        int environment =
                Math.max(0, Math.min(intent.getIntExtra(EXTRA_OTHER_REFLECTION_INTERVAL, 1), 3));
        arguments.removeIf(a -> a.startsWith("--gta4_native_shadow_interval")
                || a.startsWith("--gta4_native_water_reflection_interval")
                || a.startsWith("--gta4_native_environment_reflection_interval"));
        boolean shadowsHalfRate = intent.getBooleanExtra(EXTRA_SHADOWS_HALF_RATE, false);
        arguments.add("--gta4_native_shadow_interval="
                + (shadowsOff ? 0 : shadowsHalfRate ? 2 : 1));
        arguments.removeIf(a -> a.startsWith("--android_gpu_turbo"));
        arguments.add("--android_gpu_turbo=" + intent.getBooleanExtra(EXTRA_GPU_TURBO, false));
        // Only adds: safe mode can also come from args.txt (scripts/regress.sh --safe).
        if (intent.getBooleanExtra(EXTRA_SAFE_MODE, false)) arguments.add("--gta4_safe_mode=true");
        // Sent only once the player has saved the launcher's setting; until then
        // args.txt decides (the non-Adreno profile turns the guard on).
        if (intent.hasExtra(EXTRA_THERMAL_GUARD)) {
            arguments.removeIf(a -> a.startsWith("--android_thermal_guard="));
            arguments.add("--android_thermal_guard="
                    + intent.getBooleanExtra(EXTRA_THERMAL_GUARD, false));
        }
        if (intent.getBooleanExtra(EXTRA_HALF_DRAW_DISTANCE, false)) {
            // Fixed: the dynamic controller would lower it further.
            arguments.removeIf(a -> a.startsWith("--gta4_draw_distance_scale")
                    || a.startsWith("--gta4_dynamic_draw_distance="));
            arguments.add("--gta4_draw_distance_scale=0.5");
            arguments.add("--gta4_dynamic_draw_distance=false");
        }
        arguments.add("--gta4_native_water_reflection_interval=" + water);
        arguments.add("--gta4_native_environment_reflection_interval=" + environment);
        if (intent.hasExtra(EXTRA_PINNING)) {
            arguments.removeIf(a -> a.startsWith("--gta4_thread_pinning="));
            arguments.add("--gta4_thread_pinning="
                    + (intent.getBooleanExtra(EXTRA_PINNING, false) ? 2 : 0));
        }
        // Wins over "Fast-core pinning": the other fast core stays for the sound helper.
        if (intent.getBooleanExtra(EXTRA_PIN_DRAWING, false)) {
            arguments.removeIf(a -> a.startsWith("--gta4_thread_pinning="));
            arguments.add("--gta4_thread_pinning=1");
        }
        if (intent.hasExtra(EXTRA_SPEED_BOOST)) {
            arguments.removeIf(x -> x.startsWith("--android_perf_hint_boost="));
            arguments.add("--android_perf_hint_boost="
                    + intent.getBooleanExtra(EXTRA_SPEED_BOOST, false));
        }
        // The extra is sent only for non-Adreno GPUs.
        if (intent.hasExtra(EXTRA_FULL_SHADOWS)
                && !intent.getBooleanExtra(EXTRA_FULL_SHADOWS, false)) {
            override(arguments, SMALL_SHADOW_CASTERS);
            // A size from args.txt or the Display menu wins: the launch argument
            // would beat both, and the menu would then save 128 over it.
            if (!hasOwnShadowSize(arguments)) override(arguments, SMALL_SHADOW_MAP);
        }
        if (intent.getBooleanExtra(EXTRA_GPU_TIMES, false)
                || intent.getBooleanExtra(EXTRA_TIME_REPORT, false)) {
            override(arguments, GPU_TIMES_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_TIME_REPORT, false)) {
            override(arguments, TIME_REPORT_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_CALM_TIMER, false)) {
            override(arguments, CALM_TIMER_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_OVERLAP_GPU, false)) {
            override(arguments, OVERLAP_GPU_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_FAST_COPY, false)) {
            override(arguments, FAST_COPY_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_MODELS_ONCE, false)) {
            override(arguments, MODELS_ONCE_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_SWAP_PICTURES, false)) {
            override(arguments, SWAP_PICTURES_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_FAST_MATH, false)) {
            override(arguments, FAST_MATH_ARGUMENTS);
        }
        // After the small shadows above, which set a lower limit.
        if (intent.getBooleanExtra(EXTRA_FEWER_SHADOWS, false)) {
            override(arguments, FEWER_SHADOWS_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_EARLY_SHADOW_CULL, false)) {
            override(arguments, EARLY_SHADOW_CULL_ARGUMENTS);
        }
        // Last, so it wins over args.txt and the choices above.
        if (intent.getBooleanExtra(EXTRA_MAX_FPS, false)) {
            override(arguments, MAX_FPS_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_NO_SCREEN_WAIT, false)) {
            override(arguments, NO_SCREEN_WAIT_ARGUMENTS);
        }
        // After Max FPS mode, which asks for 480p.
        if (intent.getBooleanExtra(EXTRA_TINY_PICTURE, false)) {
            override(arguments, TINY_PICTURE_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_LAZY_RESOLVES, false)) {
            override(arguments, LAZY_RESOLVES_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_OLD_DRAWING, false)) {
            override(arguments, OLD_DRAWING_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_OLD_SOUND, false)) {
            override(arguments, OLD_SOUND_ARGUMENTS);
        }
        if (intent.getBooleanExtra(EXTRA_SOUND_FAST_CORES, false)) {
            override(arguments, SOUND_FAST_CORES_ARGUMENTS);
        }
        int soundBuffer = intent.getIntExtra(EXTRA_SOUND_BUFFER, 0);
        if (soundBuffer > 0 && soundBuffer <= 64) {
            override(arguments, new String[] {"--audio_maxqframes=" + soundBuffer});
        }
    }

    /** Takes back what an in-game save kept of launcher settings that are off again. */
    private void forgetReleasedSettings(List<String> fromFile, List<String> arguments) {
        // Only a launch from the launcher says which settings are on.
        if (getIntent() == null || !getIntent().hasExtra(EXTRA_SHADOWS_OFF)) return;
        Map<String, String> passed = new LinkedHashMap<>();
        for (String argument : arguments) {
            int equals = argument.indexOf('=');
            if (equals > 2 && argument.startsWith("--") && !fromFile.contains(argument)) {
                passed.put(argument.substring(2, equals), argument.substring(equals + 1));
            }
        }
        File folder = new File(mDataRoot, "LibertyRecomp");
        if (!folder.isDirectory()) return;  // the game has saved nothing yet
        try {
            SavedSettingsCleanup.apply(new File(folder, LAUNCHER_RECORD),
                    new File(folder, "native.toml"), passed);
        } catch (IOException e) {
            Log.w(TAG, "cannot take back the launcher's saved settings", e);
        }
    }

    /** Whether args.txt or the runtime's saved settings name a shadow map size. */
    private boolean hasOwnShadowSize(List<String> arguments) {
        for (String argument : arguments) {
            if (argument.startsWith("--gta4_shadow_map_base_size=")) return true;
        }
        File config = new File(new File(mDataRoot, "LibertyRecomp"), "native.toml");
        if (!config.isFile()) return false;
        try {
            for (String line : Files.readAllLines(config.toPath(), StandardCharsets.UTF_8)) {
                // migrateConfig has already dropped the 128 saved by small shadows.
                if (cleanLine(line).startsWith("gta4_shadow_map_base_size")) return true;
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot read " + config, e);
            return true;
        }
        return false;
    }

    /** Puts the game settings in use into the debug log, so test runs can be told apart. */
    private static void logSettings(List<String> arguments) {
        StringBuilder line = new StringBuilder("launch-args:");
        for (String argument : arguments) {
            // Settings only: other arguments may carry paths of the user's files.
            if (argument.startsWith("--gta4_") || argument.startsWith("--audio_")
                    || argument.startsWith("--android_")) {
                line.append(' ').append(argument);
            }
        }
        // logcat cuts long lines.
        for (int from = 0; from < line.length(); from += 3000) {
            Log.w(TAG, line.substring(from, Math.min(line.length(), from + 3000)));
        }
    }

    /** Replaces any earlier value of each setting. */
    private static void override(java.util.List<String> arguments, String[] settings) {
        for (String setting : settings) {
            String name = setting.substring(0, setting.indexOf('=') + 1);
            arguments.removeIf(a -> a.startsWith(name));
            arguments.add(setting);
        }
    }

    private void prepareEnvironment() {
        File external = getExternalFilesDir(null);
        File dataRoot = external != null ? external : getFilesDir();
        mDataRoot = dataRoot;
        File resources = new File(getFilesDir(), RESOURCES);
        try {
            syncResources(this);
        } catch (IOException e) {
            Log.e(TAG, "copying bundled resources failed", e);
        }
        setenv("XDG_DATA_HOME", dataRoot.getAbsolutePath());
        setenv("HOME", dataRoot.getAbsolutePath());
        setenv("REX_RESOURCES_DIR", resources.getAbsolutePath());
        // Turnip's GMEM (tiled) mode loses ~15% on this renderer's many small
        // passes and resolves; direct system-memory rendering is faster on the
        // Adreno 650. env.txt may override it.
        // Turnip is Adreno-only, so the flag means nothing on other GPUs.
        if (isAdrenoGpu()) {
            setenv("TU_DEBUG", "sysmem");
        }
        applyEnvironmentFile(new File(dataRoot, "env.txt"));
        File argsFile = new File(dataRoot, "args.txt");
        // The profile args.txt was last brought up to date with, see ProfileMerge.
        File appliedFile = new File(dataRoot, "args.defaults.txt");
        String profile = isAdrenoGpu() ? DEFAULT_ARGS : DEFAULT_ARGS_NON_ADRENO;
        List<String> shipped = readAssetLines(profile);
        if (!argsFile.isFile()) {
            // First launch: start from the tuned handheld profile bundled in
            // the APK; the copy stays editable next to LibertyRecomp/.
            try {
                copyAssetTree(getAssets(), profile, argsFile);
                if (shipped != null) writeAtomically(appliedFile, shipped);
            } catch (IOException e) {
                Log.e(TAG, "writing default args failed", e);
            }
        }
        migrateArguments(argsFile);
        applyNewDefaults(argsFile, appliedFile, shipped);
        migrateConfig(new File(new File(dataRoot, "LibertyRecomp"), "native.toml"));
        List<String> arguments = new ArrayList<>(Arrays.asList(readArguments(argsFile)));
        // The runtime's own log (warnings and errors at the default level) goes
        // to logcat and Liberty Recompiled/logs, and ends up in crash reports.
        // Both switches together: categories without --diagnostics=true make
        // the runtime refuse to start.
        boolean diagnosticsSet = false;
        for (String argument : arguments) {
            if (argument.startsWith("--diagnostics")) diagnosticsSet = true;
        }
        // "Play (Debug Log)" from the launcher: the runtime logs at info level
        // and the whole process log is recorded into files/debug_logs/.
        List<String> fromFile = new ArrayList<>(arguments);
        applyPerformanceTestArguments(arguments);
        forgetReleasedSettings(fromFile, arguments);
        // The runtime's older MSAA setting defaults to 4x, and then 4x is what
        // "--gta4_native_anti_aliasing=off" gives. Too heavy for these GPUs; a
        // choice made in the game's Display menu still applies.
        if (!isAdrenoGpu()) {
            boolean msaaSet = false;
            for (String argument : arguments) {
                if (argument.startsWith("--gta4_native_msaa=")) msaaSet = true;
            }
            if (!msaaSet) arguments.add("--gta4_native_msaa=off");
        }
        mDebugLog = getIntent() != null && getIntent().getBooleanExtra(EXTRA_DEBUG_LOG, false);
        if (mDebugLog) {
            arguments.removeIf(a -> a.startsWith("--diagnostics") || a.startsWith("--log_level"));
            diagnosticsSet = false;
            arguments.add("--log_level=info");
            mDebugLogFile = DebugLog.start(dataRoot);
        }
        // The full sound recording, saved with the report. Empty: none.
        setenv("LIBERTY_SOUND_LOG", mDebugLogFile != null
                ? DebugLog.soundFile(mDebugLogFile).getAbsolutePath() : "");
        if (!diagnosticsSet) {
            arguments.add("--diagnostics=true");
            arguments.add("--diagnostics_categories=logging");
        }
        addInstallSources(new File(dataRoot, "install"), arguments);
        for (int i = arguments.size() - 1; i >= 0; --i) {
            String argument = arguments.get(i);
            if (!argument.startsWith(SURFACE_ARGUMENT)) continue;
            arguments.remove(i);  // Java-side setting; the runtime does not know it.
            String[] size = argument.substring(SURFACE_ARGUMENT.length()).split("x");
            try {
                if (size.length == 2) {
                    mSurfaceWidth = Integer.parseInt(size[0].trim());
                    mSurfaceHeight = Integer.parseInt(size[1].trim());
                }
            } catch (NumberFormatException e) {
                Log.w(TAG, "bad " + argument);
            }
        }
        if (mDebugLog) logSettings(arguments);
        for (int i = arguments.size() - 1; i >= 0; --i) {
            String argument = arguments.get(i);
            if (!argument.startsWith(DISPLAY_HZ_ARGUMENT)) continue;
            arguments.remove(i);  // Java-side setting; the runtime does not know it.
            try {
                mDisplayHz = Float.parseFloat(argument.substring(DISPLAY_HZ_ARGUMENT.length()).trim());
            } catch (NumberFormatException e) {
                Log.w(TAG, "bad " + argument);
            }
        }
        mArguments = arguments.toArray(new String[0]);
        String driver = readFirstLine(new File(dataRoot, "driver.txt"));
        mDriverText = driver;
        String lower = driver == null ? "" : driver.toLowerCase(Locale.ROOT);
        if (lower.startsWith(DriverBridge.CUSTOM_PREFIX)) {
            mDriverMode = DriverBridge.CUSTOM_PREFIX
                    + driver.substring(DriverBridge.CUSTOM_PREFIX.length()).trim();
        } else if (lower.equals(DriverBridge.SYSTEM)) {
            mDriverMode = DriverBridge.SYSTEM;
        } else if (!lower.isEmpty() && !lower.equals(DriverBridge.TURNIP)) {
            Log.w(TAG, "unknown driver.txt value \"" + driver + "\", using Turnip");
        }
        Log.i(TAG, "data=" + dataRoot + " resources=" + resources
                + " args=" + mArguments.length + " driver=" + mDriverMode);
    }

    /**
     * Optional NAME=value lines (e.g. Turnip's TU_DEBUG) exported before the
     * Vulkan driver loads; '#' starts a comment.
     */
    private static void applyEnvironmentFile(File file) {
        if (!file.isFile()) {
            return;
        }
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                new FileInputStream(file), StandardCharsets.UTF_8))) {
            String line;
            while ((line = reader.readLine()) != null) {
                line = cleanLine(line);
                int equals = line.indexOf('=');
                if (line.isEmpty() || line.startsWith("#") || equals <= 0) {
                    continue;
                }
                String name = line.substring(0, equals).trim();
                String value = line.substring(equals + 1).trim();
                setenv(name, value);
                Log.i(TAG, "env " + name + "=" + value);
            }
        } catch (IOException e) {
            Log.e(TAG, "reading " + file + " failed", e);
        }
    }

    /**
     * The SDL file picker returns content:// URIs the installer cannot read, so
     * sources are taken from files/install/ (writable over USB without any
     * storage permission): the first *.iso is the disc, any other file the
     * title update. Explicit --install_* lines in args.txt win.
     */
    private static void addInstallSources(File dir, List<String> arguments) {
        if (!dir.isDirectory() && !dir.mkdirs()) {
            return;
        }
        for (String argument : arguments) {
            if (argument.startsWith("--install_")) {
                return;
            }
        }
        File[] files = dir.listFiles();
        if (files == null) {
            return;
        }
        File disc = null;
        File update = null;
        for (File file : files) {
            if (!file.isFile() || file.getName().startsWith(".")) {
                continue;
            }
            if (file.getName().toLowerCase(java.util.Locale.ROOT).endsWith(".iso")) {
                if (disc == null) disc = file;
            } else if (update == null || file.length() > update.length()) {
                update = file;
            }
        }
        if (disc != null) {
            arguments.add("--install_game_source=" + disc.getAbsolutePath());
            Log.i(TAG, "install disc " + disc);
        }
        if (update != null) {
            arguments.add("--install_update_source=" + update.getAbsolutePath());
            Log.i(TAG, "install title update " + update);
        }
    }

    private static void setenv(String name, String value) {
        try {
            Os.setenv(name, value, true);
        } catch (ErrnoException e) {
            Log.e(TAG, "setenv " + name + " failed", e);
        }
    }

    /**
     * Re-copies the bundled resources into files/Resources whenever the
     * installed APK changes, and returns that folder. Shared with the
     * launcher's installer, which needs the RPF key from it.
     */
    static synchronized File syncResources(Context context) throws IOException {
        File target = new File(context.getFilesDir(), RESOURCES);
        String stamp;
        try {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            stamp = info.versionCode + ":" + info.lastUpdateTime;
        } catch (Exception e) {
            stamp = "unknown";
        }
        File stampFile = new File(target, RESOURCES_STAMP);
        if (stamp.equals(readFirstLine(stampFile))) {
            return target;
        }
        deleteRecursively(target);
        copyAssetTree(context.getAssets(), RESOURCES, target);
        try (OutputStream out = new FileOutputStream(stampFile)) {
            out.write(stamp.getBytes(StandardCharsets.UTF_8));
        }
        Log.i(TAG, "bundled resources copied to " + target);
        return target;
    }

    private static void copyAssetTree(AssetManager assets, String path, File target)
            throws IOException {
        String[] children = assets.list(path);
        if (children == null || children.length == 0) {
            File parent = target.getParentFile();
            if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
                throw new IOException("cannot create " + parent);
            }
            try (InputStream in = assets.open(path);
                 OutputStream out = new FileOutputStream(target)) {
                byte[] buffer = new byte[64 * 1024];
                int read;
                while ((read = in.read(buffer)) > 0) {
                    out.write(buffer, 0, read);
                }
            }
            return;
        }
        if (!target.isDirectory() && !target.mkdirs()) {
            throw new IOException("cannot create " + target);
        }
        for (String child : children) {
            copyAssetTree(assets, path + "/" + child, new File(target, child));
        }
    }

    private static void deleteRecursively(File file) {
        File[] children = file.listFiles();
        if (children != null) {
            for (File child : children) {
                deleteRecursively(child);
            }
        }
        if (file.exists() && !file.delete()) {
            Log.w(TAG, "cannot delete " + file);
        }
    }

    private static String readFirstLine(File file) {
        if (!file.isFile()) {
            return null;
        }
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                new FileInputStream(file), StandardCharsets.UTF_8))) {
            String line = reader.readLine();
            return line == null ? null : cleanLine(line);
        } catch (IOException e) {
            return null;
        }
    }

    /** The lines of a bundled profile, or null if it cannot be read. */
    private List<String> readAssetLines(String name) {
        List<String> lines = new ArrayList<>();
        try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                getAssets().open(name), StandardCharsets.UTF_8))) {
            String line;
            while ((line = reader.readLine()) != null) lines.add(line);
        } catch (IOException e) {
            Log.w(TAG, "cannot read the bundled " + name, e);
            return null;
        }
        return lines;
    }

    /**
     * Carries this APK's new defaults into an args.txt an earlier one created,
     * keeping the player's own edits (see ProfileMerge). The file as it was is
     * kept in args.txt.bak.
     */
    private static void applyNewDefaults(File argsFile, File appliedFile, List<String> shipped) {
        if (shipped == null || !argsFile.isFile()) return;
        try {
            List<String> applied = appliedFile.isFile()
                    ? Files.readAllLines(appliedFile.toPath(), StandardCharsets.UTF_8) : null;
            if (shipped.equals(applied)) return;
            List<String> user = Files.readAllLines(argsFile.toPath(), StandardCharsets.UTF_8);
            List<String> merged = ProfileMerge.merge(shipped, applied, user);
            if (!merged.equals(user)) {
                writeAtomically(new File(argsFile.getPath() + ".bak"), user);
                writeAtomically(argsFile, merged);
                Log.i(TAG, "added this version's defaults to " + argsFile);
            }
            // Last: after a crash in between, the merge simply runs again.
            writeAtomically(appliedFile, shipped);
        } catch (IOException e) {
            Log.w(TAG, "cannot update " + argsFile, e);
        }
    }

    /**
     * Trims a line of a settings file, including the byte-order mark some
     * editors (Windows Notepad among them) put at the start of a file.
     */
    private static String cleanLine(String line) {
        return line.replace("\uFEFF", "").trim();
    }

    /**
     * Earlier defaults replaced in args.txt files copied by older versions.
     * Only the exact old line is rewritten; edited values are left alone.
     */
    private static final String[][] ARGUMENT_MIGRATIONS = {
            // 0.5.7.9: dynamic draw distance floor 0.80 (0.75 broke dynamic
            // shadows; 0.85 was an interim default of test builds).
            {"--gta4_dynamic_draw_distance_min=0.75", "--gta4_dynamic_draw_distance_min=0.80"},
            {"--gta4_dynamic_draw_distance_min=0.85", "--gta4_dynamic_draw_distance_min=0.80"},
            // 0.5.9.1: the in-game Display menu owns these settings (their
            // Android defaults are now built in). Copied default lines
            // outranked its saved choices on every launch; a null target drops
            // the line. Edited values stay.
            {"--gta4_native_upscaler=native", null},
            {"--gta4_native_anti_aliasing=fxaa", null},
            {"--gta4_draw_distance_scale=1.0", null},
            {"--gta4_shadow_map_base_size=256", null},
            {"--gta4_reflection_resolution=original", null},
            {"--gta4_frame_limit=30", null},
            {"--gta4_motion_blur=false", null},
            {"# Native 720p (the console's resolution); the presenter scales it to the panel.", null},
            {"--gta4_output_height_cap=720", null},
            {"# 30 FPS with VSync: 30 divides the 60 Hz panel evenly.", null},
            {"--gta4_present_mode=vsync", null},
            {"--gta4_fsr1_quality=quality", null},
    };

    /**
     * Lines the runtime saved into its config from those old launch defaults
     * (it saves every non-default value); the Display menu never writes them.
     * native.toml's cap kept capping the menu's resolution choice at 720 lines.
     */
    private static final String[] CONFIG_LINE_REMOVALS = {
            "gta4_output_height_cap = 720",
            // Small shadows (launcher): the runtime saves these, and they would
            // outlast "Full quality shadows".
            "gta4_shadow_map_base_size = 128",
            "gta4_native_shadow_min_indices = 300",
            // The GPU test switches, so that they go off with the switch.
            "gta4_native_shadow_min_indices = 1000",
            "gta4_native_fs_relaxed_precision = true",
            "gta4_gpu_pass_times = true",
            "gta4_native_resolve_kind_report = true",
            "gta4_native_resolve_swap = true",
            "gta4_time_report = true",
            "gta4_calm_timer_thread = true",
            "gta4_native_fragment_only_barriers = true",
            "gta4_native_fast_draw_copy = true",
            "gta4_native_locked_buffer_once_per_frame = true",
            "gta4_native_lighter_model_checks = true",
    };

    /**
     * Saved values reset once, on the first launch of 0.5.9.1: until then the
     * launch defaults overrode them, so a heavy choice made in the Display
     * menu never took effect (a 1024 shadow base is a 5120x5120 atlas, ~10
     * FPS on an Adreno 650). Afterwards the menu's choices apply and stay.
     */
    private static final String[] CONFIG_ONE_TIME_RESETS = {
            "gta4_shadow_map_base_size", "gta4_reflection_resolution",
    };
    private static final String CONFIG_RESET_MARKER = ".display_settings_0591";

    /** Replaces a settings file in one step: a killed process leaves the old or the new one. */
    private static void writeAtomically(File file, List<String> lines) throws IOException {
        File temporary = new File(file.getPath() + ".tmp");
        Files.write(temporary.toPath(), lines, StandardCharsets.UTF_8);
        Files.move(temporary.toPath(), file.toPath(),
                StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
    }

    private static void migrateConfig(File file) {
        if (!file.isFile()) return;
        try {
            List<String> lines = Files.readAllLines(file.toPath(), StandardCharsets.UTF_8);
            boolean changed = false;
            for (String removal : CONFIG_LINE_REMOVALS) {
                changed |= lines.removeIf(line -> cleanLine(line).equals(removal));
            }
            File marker = new File(file.getParentFile(), CONFIG_RESET_MARKER);
            boolean firstReset = !marker.exists();
            if (firstReset) {
                for (String key : CONFIG_ONE_TIME_RESETS) {
                    changed |= lines.removeIf(line -> {
                        String clean = cleanLine(line);
                        return clean.startsWith(key + " =") || clean.startsWith(key + "=");
                    });
                }
            }
            if (changed) {
                writeAtomically(file, lines);
                Log.i(TAG, "removed old launch defaults from " + file);
            }
            // Only after the file is written, so an interrupted run resets again.
            if (firstReset && !marker.createNewFile()) {
                Log.w(TAG, "cannot create " + marker);
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot update " + file, e);
        }
    }

    private static void migrateArguments(File file) {
        if (!file.isFile()) return;
        try {
            List<String> lines = Files.readAllLines(file.toPath(), StandardCharsets.UTF_8);
            boolean changed = false;
            for (int i = lines.size() - 1; i >= 0; --i) {
                for (String[] migration : ARGUMENT_MIGRATIONS) {
                    if (cleanLine(lines.get(i)).equals(migration[0])) {
                        if (migration[1] == null) {
                            lines.remove(i);
                        } else {
                            lines.set(i, migration[1]);
                        }
                        changed = true;
                        break;
                    }
                }
            }
            if (changed) {
                writeAtomically(file, lines);
                Log.i(TAG, "updated old defaults in " + file);
            }
        } catch (IOException e) {
            Log.w(TAG, "cannot update " + file, e);
        }
    }

    /** One argument per line; blank lines and lines starting with '#' are skipped. */
    private static String[] readArguments(File file) {
        List<String> arguments = new ArrayList<>();
        if (file.isFile()) {
            try (BufferedReader reader = new BufferedReader(new InputStreamReader(
                    new FileInputStream(file), StandardCharsets.UTF_8))) {
                String line;
                while ((line = reader.readLine()) != null) {
                    line = cleanLine(line);
                    if (!line.isEmpty() && !line.startsWith("#")) {
                        arguments.add(line);
                    }
                }
            } catch (IOException e) {
                Log.w(TAG, "cannot read " + file, e);
            }
        }
        return arguments.toArray(new String[0]);
    }

    @SuppressWarnings("deprecation")
    private void hideSystemBars() {
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
    }
}
