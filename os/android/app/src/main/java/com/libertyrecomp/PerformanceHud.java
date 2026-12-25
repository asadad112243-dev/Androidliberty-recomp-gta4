package com.libertyrecomp;

import android.app.ActivityManager;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Color;
import android.os.BatteryManager;
import android.os.SystemClock;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import android.widget.TextView;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileReader;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * The on-screen performance lines: frame rate and render size from the game,
 * battery temperature and free RAM; where the draw thread's time goes in one
 * frame; and the three busiest threads with the kind of core each last ran on.
 * Also written to the log every few seconds, so a saved debug log carries the
 * numbers.
 */
final class PerformanceHud extends TextView implements Runnable {

    private static final String TAG = "LibertyHud";

    /**
     * {frames per second x10, render width, render height, then per frame in
     * ms x10: draw thread total, its processor time, its GPU wait, its screen
     * wait, its GPU send wait, and the GPU's own time}.
     */
    private static native int[] nativeStats();

    /** ARM "CPU part" numbers of the small cores: A53, A35, A55, A510, A520. */
    private static final List<Integer> SLOW_PARTS = Arrays.asList(0xd03, 0xd04, 0xd05, 0xd46, 0xd80);

    private final Map<String, Long> mThreadTicks = new HashMap<>();
    private final Map<Integer, String> mCoreKinds = readCoreKinds();
    private final long mTicksPerSecond = Math.max(1, Os.sysconf(OsConstants._SC_CLK_TCK));
    private long mLastUpdate;
    private int mUpdates;

    PerformanceHud(Context context) {
        super(context);
        setTextColor(Color.WHITE);
        setTextSize(12);
        setBackgroundColor(0x90000000);
        setPadding(12, 4, 12, 4);
        // Touches go through to the game's controls.
        setClickable(false);
        setFocusable(false);
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        postDelayed(this, 1000);
    }

    @Override
    protected void onDetachedFromWindow() {
        removeCallbacks(this);
        super.onDetachedFromWindow();
    }

    @Override
    public void run() {
        StringBuilder line = new StringBuilder();
        String frame = null;
        try {
            int[] stats = nativeStats();
            line.append(String.format(Locale.ROOT, "FPS %.1f  |  %dx%d",
                    stats[0] / 10.0, stats[1], stats[2]));
            if (stats[0] > 0 && stats[3] > 0) {
                double total = stats[3] / 10.0;
                double cpu = stats[4] / 10.0;
                double gpu = stats[5] / 10.0;
                double screen = stats[6] / 10.0;
                double send = stats[7] / 10.0;
                String chip = stats[8] > 0
                        ? String.format(Locale.ROOT, "%.0f ms", stats[8] / 10.0) : "unknown";
                frame = String.format(Locale.ROOT,
                        "Frame %.0f ms. Graphics chip needs %s\n"
                                + "Draw thread: %.0f working. Waiting: screen %.0f, GPU %.0f, "
                                + "send %.0f, other %.0f",
                        10000.0 / stats[0], chip, cpu, screen, gpu, send,
                        Math.max(0, total - cpu - gpu - screen - send));
            }
        } catch (UnsatisfiedLinkError e) {
            line.append("FPS -");
        }

        Intent battery = getContext().registerReceiver(null,
                new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        if (battery != null) {
            line.append(String.format(Locale.ROOT, "  |  %.0f C",
                    battery.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0) / 10.0));
        }
        ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
        ((ActivityManager) getContext().getSystemService(Context.ACTIVITY_SERVICE))
                .getMemoryInfo(memory);
        line.append(String.format(Locale.ROOT, "  |  RAM free %.1f GB",
                memory.availMem / 1073741824.0));

        if (frame != null) line.append('\n').append(frame);
        line.append('\n').append(busiestThreads());

        setText(line);
        if (++mUpdates % 5 == 0) Log.w(TAG, line.toString().replace("\n", "  ||  "));
        postDelayed(this, 1000);
    }

    /** "slow" or "fast" per core number, from /proc/cpuinfo. */
    private static Map<Integer, String> readCoreKinds() {
        Map<Integer, String> kinds = new HashMap<>();
        try (BufferedReader in = new BufferedReader(new FileReader("/proc/cpuinfo"))) {
            int cpu = -1;
            for (String text = in.readLine(); text != null; text = in.readLine()) {
                String value = text.substring(text.indexOf(':') + 1).trim();
                if (text.startsWith("processor")) {
                    cpu = Integer.parseInt(value);
                } else if (text.startsWith("CPU part") && cpu >= 0) {
                    kinds.put(cpu, SLOW_PARTS.contains(Integer.decode(value)) ? "slow" : "fast");
                }
            }
        } catch (IOException | RuntimeException ignored) {
            // The core numbers are shown instead.
        }
        return kinds;
    }

    /**
     * The three threads that used the most processor time since the last call:
     * name, share of one core, and the kind of core each last ran on.
     */
    private String busiestThreads() {
        long now = SystemClock.elapsedRealtime();
        double seconds = (now - mLastUpdate) / 1000.0;
        mLastUpdate = now;
        File[] tasks = new File("/proc/self/task").listFiles();
        if (tasks == null || seconds <= 0) return "";
        Map<String, Long> current = new HashMap<>();
        List<ThreadUse> used = new ArrayList<>();
        byte[] buffer = new byte[512];
        for (File task : tasks) {
            try (FileInputStream in = new FileInputStream(new File(task, "stat"))) {
                int length = in.read(buffer);
                if (length <= 0) continue;
                String stat = new String(buffer, 0, length);
                int open = stat.indexOf('(');
                int close = stat.lastIndexOf(')');
                // After the name: state is field 3, utime 14, stime 15, processor 39.
                String[] fields = stat.substring(close + 2).split(" ");
                long ticks = Long.parseLong(fields[11]) + Long.parseLong(fields[12]);
                current.put(task.getName(), ticks);
                Long before = mThreadTicks.get(task.getName());
                if (before == null) continue;
                used.add(new ThreadUse(stat.substring(open + 1, close), ticks - before,
                        Integer.parseInt(fields[36])));
            } catch (IOException | RuntimeException ignored) {
                // The thread ended while it was being read.
            }
        }
        mThreadTicks.clear();
        mThreadTicks.putAll(current);
        Collections.sort(used, (a, b) -> Long.compare(b.ticks, a.ticks));
        StringBuilder text = new StringBuilder();
        for (int i = 0; i < Math.min(3, used.size()); ++i) {
            ThreadUse thread = used.get(i);
            int percent = (int) Math.min(100,
                    Math.round(100.0 * thread.ticks / mTicksPerSecond / seconds));
            String kind = mCoreKinds.get(thread.core);
            if (i > 0) text.append("  |  ");
            // "XThread361F2500" and "Main XThread (F..." are too long for one line.
            String name = thread.name.startsWith("Main XThread") ? "Main"
                    : thread.name.replace("XThread", "T");
            text.append(name).append(' ').append(percent).append("% ")
                    .append(kind != null ? kind : "core").append(' ').append(thread.core);
        }
        return text.toString();
    }

    private static final class ThreadUse {
        final String name;
        final long ticks;
        final int core;

        ThreadUse(String name, long ticks, int core) {
            this.name = name;
            this.ticks = ticks;
            this.core = core;
        }
    }
}
