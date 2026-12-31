package com.libertyrecomp;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.net.Uri;
import android.os.Environment;
import android.provider.MediaStore;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Arrays;
import java.util.Date;
import java.util.Locale;

/**
 * "Play (Debug Log)": the game process records its own logcat - the runtime,
 * the Vulkan driver, SDL and the crash buffer - into
 * files/debug_logs/debug-DATE.log, so a player can attach one file to an
 * issue. Apps can read only their own logs, which is exactly what is wanted.
 *
 * <p>logcat runs as a child of the game process and would outlive a crash,
 * so a leftover writer is ended before the next game start and whenever the
 * launcher comes back; the file is size-capped either way.</p>
 */
final class DebugLog {

    private static final String TAG = "LibertyDebugLog";
    static final String DIRECTORY = "debug_logs";
    private static final int KEEP = 5;
    /** logcat -r is in kilobytes; with -n 1 at most twice this on disk. */
    private static final String ROTATE_KB = "8192";

    private DebugLog() {}

    static File directory(File dataRoot) {
        return new File(dataRoot, DIRECTORY);
    }

    /** Starts recording; returns the log file, or null if logcat could not start. */
    static File start(File dataRoot) {
        stopLeftovers(dataRoot);
        File dir = directory(dataRoot);
        if (!dir.isDirectory() && !dir.mkdirs()) {
            Log.e(TAG, "cannot create " + dir);
            return null;
        }
        prune(dir);
        // Only the newest sound recording is kept: each is up to 8 MB.
        File[] sounds = dir.listFiles((d, n) -> n.startsWith("sound-"));
        if (sounds != null) {
            //noinspection ResultOfMethodCallIgnored
            for (File sound : sounds) sound.delete();
        }
        String stamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date());
        File file = new File(dir, "debug-" + stamp + ".log");
        try {
            new ProcessBuilder("logcat", "-v", "threadtime", "-b", "main,system,crash", "-T", "500",
                    "-f", file.getAbsolutePath(), "-r", ROTATE_KB, "-n", "1")
                    .redirectErrorStream(true)
                    .start();
            Log.i(TAG, "recording the game log to " + file);
            return file;
        } catch (IOException e) {
            Log.e(TAG, "logcat could not start", e);
            return null;
        }
    }

    /** Ends logcat writers into debug_logs left over from an earlier session. */
    static void stopLeftovers(File dataRoot) {
        String marker = new File(dataRoot, DIRECTORY).getAbsolutePath();
        File[] processes = new File("/proc").listFiles();
        if (processes == null) return;
        for (File process : processes) {
            String name = process.getName();
            if (name.isEmpty() || !Character.isDigit(name.charAt(0))) continue;
            String commandLine = read(new File(process, "cmdline"));
            if (!commandLine.startsWith("logcat") || !commandLine.contains(marker)) continue;
            try {
                android.os.Process.sendSignal(Integer.parseInt(name), android.os.Process.SIGNAL_KILL);
                Log.i(TAG, "ended leftover log writer " + name);
            } catch (RuntimeException ignored) {
            }
        }
    }

    /**
     * Writes the newest debug log, with the settings it ran under, to one file in
     * the public Downloads folder: many phones hide Android/data from file
     * managers. Returns the file name, or null if there is no log or saving failed.
     */
    static String saveReport(Context context, File dataRoot) {
        File[] logs = directory(dataRoot).listFiles((d, n) -> n.startsWith("debug-")
                && n.endsWith(".log"));
        if (logs == null || logs.length == 0) return null;
        Arrays.sort(logs);
        File newest = logs[logs.length - 1];
        String name = "liberty-" + newest.getName().replace(".log", ".txt");
        ContentResolver resolver = context.getContentResolver();
        ContentValues values = new ContentValues();
        values.put(MediaStore.Downloads.DISPLAY_NAME, name);
        values.put(MediaStore.Downloads.MIME_TYPE, "text/plain");
        values.put(MediaStore.Downloads.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS);
        Uri uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
        if (uri == null) return null;
        try (OutputStream out = resolver.openOutputStream(uri)) {
            append(out, new File(dataRoot, "last_launch.txt"));
            append(out, new File(dataRoot, "args.txt"));
            append(out, new File(dataRoot, "LibertyRecomp/native.toml"));
            // logcat moves a full log aside; that older part comes first.
            append(out, new File(newest.getPath() + ".1"));
            append(out, newest);
            // The sound recording of that run, whole; the older half comes first.
            File sound = soundFile(newest);
            append(out, new File(sound.getPath() + ".1"), SOUND_PART_BYTES, 0);
            append(out, sound, SOUND_PART_BYTES, 0);
            return name;
        } catch (IOException e) {
            Log.e(TAG, "saving the report failed", e);
            resolver.delete(uri, null, null);
            return null;
        }
    }

    /** Where the run that writes this log records its sound (LIBERTY_SOUND_LOG). */
    static File soundFile(File log) {
        return new File(log.getParentFile(),
                log.getName().replaceFirst("^debug-", "sound-").replaceFirst("\\.log$", ".csv"));
    }

    /** More than the native writer lets one part grow to. */
    private static final long SOUND_PART_BYTES = 5 * 1024 * 1024;

    /** The counters a PGO recording build has written (android_pgo_dump.cpp). */
    static File[] pgoProfiles(Context context) {
        File[] files = new File(context.getFilesDir(), "pgo")
                .listFiles((dir, name) -> name.endsWith(".profraw"));
        return files != null ? files : new File[0];
    }

    /**
     * Zips the PGO profiles into Downloads: they are in the app's private storage,
     * which no file manager can open. Returns the file name, or null.
     */
    static String savePgoProfiles(Context context) {
        File[] files = pgoProfiles(context);
        if (files.length == 0) return null;
        // Newest first: if the zip is cut short on the way, the latest play is still in it.
        java.util.Arrays.sort(files, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
        String name = "liberty-pgo-"
                + new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date()) + ".zip";
        ContentResolver resolver = context.getContentResolver();
        ContentValues values = new ContentValues();
        values.put(MediaStore.Downloads.DISPLAY_NAME, name);
        values.put(MediaStore.Downloads.MIME_TYPE, "application/zip");
        values.put(MediaStore.Downloads.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS);
        Uri uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
        if (uri == null) return null;
        try (java.util.zip.ZipOutputStream zip =
                new java.util.zip.ZipOutputStream(resolver.openOutputStream(uri))) {
            byte[] buffer = new byte[1 << 16];
            for (File file : files) {
                zip.putNextEntry(new java.util.zip.ZipEntry(file.getName()));
                try (java.io.InputStream in = new java.io.FileInputStream(file)) {
                    for (int n; (n = in.read(buffer)) > 0; ) zip.write(buffer, 0, n);
                }
                zip.closeEntry();
            }
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "could not save the PGO profile", e);
            resolver.delete(uri, null, null);
            return null;
        }
        return name;
    }

    /** Appends a file; of a long one only the start (device, settings) and the end. */
    private static void append(OutputStream out, File file) throws IOException {
        append(out, file, 200 * 1024, 1024 * 1024);
    }

    private static void append(OutputStream out, File file, long head, long tail)
            throws IOException {
        if (!file.isFile()) return;
        out.write(("\n===== " + file.getName() + " =====\n").getBytes(StandardCharsets.UTF_8));
        try (RandomAccessFile in = new RandomAccessFile(file, "r")) {
            long length = in.length();
            byte[] buffer = new byte[(int) Math.min(length, head + tail)];
            if (length <= head + tail) {
                in.readFully(buffer);
            } else {
                in.readFully(buffer, 0, (int) head);
                in.seek(length - tail);
                in.readFully(buffer, (int) head, (int) tail);
            }
            out.write(buffer);
        }
    }

    private static void prune(File dir) {
        File[] files = dir.listFiles((d, n) -> n.startsWith("debug-"));
        if (files == null || files.length < KEEP) return;
        Arrays.sort(files);
        for (int i = 0; i <= files.length - KEEP; ++i) {
            //noinspection ResultOfMethodCallIgnored
            files[i].delete();
        }
    }

    private static String read(File file) {
        try (InputStream in = new FileInputStream(file)) {
            byte[] buffer = new byte[4096];
            int length = in.read(buffer);
            if (length <= 0) return "";
            return new String(buffer, 0, length, StandardCharsets.UTF_8).replace('\0', ' ');
        } catch (IOException e) {
            return "";
        }
    }
}
