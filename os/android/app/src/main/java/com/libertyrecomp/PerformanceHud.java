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

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

/**
 * The on-screen performance line: frame rate and render size from the game,
 * the busiest thread's share of one core (near 100% = the processor is the
 * limit), battery temperature and free RAM. Also written to the log every few
 * seconds, so a saved debug log carries the numbers.
 */
final class PerformanceHud extends TextView implements Runnable {

    private static final String TAG = "LibertyHud";

    /** {frames per second x10, render width, render height}. */
    private static native int[] nativeStats();

    private final Map<String, Long> mThreadTicks = new HashMap<>();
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
        try {
            int[] stats = nativeStats();
            line.append(String.format(Locale.ROOT, "FPS %.1f  |  %dx%d",
                    stats[0] / 10.0, stats[1], stats[2]));
        } catch (UnsatisfiedLinkError e) {
            line.append("FPS -");
        }
        line.append("  |  busiest thread ").append(busiestThreadPercent()).append('%');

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

        setText(line);
        if (++mUpdates % 5 == 0) Log.w(TAG, line.toString());
        postDelayed(this, 1000);
    }

    /** CPU time of the busiest thread since the last call, as a share of one core. */
    private int busiestThreadPercent() {
        long now = SystemClock.elapsedRealtime();
        double seconds = (now - mLastUpdate) / 1000.0;
        mLastUpdate = now;
        long most = 0;
        File[] tasks = new File("/proc/self/task").listFiles();
        if (tasks == null) return 0;
        Map<String, Long> current = new HashMap<>();
        byte[] buffer = new byte[512];
        for (File task : tasks) {
            try (FileInputStream in = new FileInputStream(new File(task, "stat"))) {
                int length = in.read(buffer);
                if (length <= 0) continue;
                String stat = new String(buffer, 0, length);
                // After the thread name: state is field 3, utime 14, stime 15.
                String[] fields = stat.substring(stat.lastIndexOf(')') + 2).split(" ");
                long ticks = Long.parseLong(fields[11]) + Long.parseLong(fields[12]);
                current.put(task.getName(), ticks);
                Long before = mThreadTicks.get(task.getName());
                if (before != null) most = Math.max(most, ticks - before);
            } catch (IOException | RuntimeException ignored) {
                // The thread ended while it was being read.
            }
        }
        mThreadTicks.clear();
        mThreadTicks.putAll(current);
        if (seconds <= 0) return 0;
        return (int) Math.min(100, Math.round(100.0 * most / mTicksPerSecond / seconds));
    }
}
