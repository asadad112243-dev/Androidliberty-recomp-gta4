package com.libertyrecomp;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Makes a launcher setting really go back when the player turns it off.
 *
 * <p>The launcher passes its choices to the game as arguments. If the player
 * then saves the in-game Display menu, the game writes those values into
 * native.toml along with everything else, and they would stay after the
 * launcher's choice is back on "Default". So a record keeps, for every setting
 * the launcher is overriding, the values it passed and the line native.toml had
 * before. Once the launcher stops passing that setting, a saved line that still
 * holds one of those values is put back as it was. A value the player chose in
 * the game since is left alone.</p>
 *
 * <p>Plain Java with no Android classes, so it can be tested on a PC.</p>
 */
final class SavedSettingsCleanup {

    private static final class Entry {
        final Set<String> passed = new LinkedHashSet<>();
        /** native.toml's line before the launcher first passed it; "" for none. */
        String before = "";
    }

    /**
     * @param record the cleanup's own file
     * @param config the game's native.toml (need not exist)
     * @param passedNow setting name to value, for what the launcher passes this run
     */
    static void apply(File record, File config, Map<String, String> passedNow)
            throws IOException {
        Map<String, Entry> entries = read(record);
        List<String> lines = config.isFile()
                ? new ArrayList<>(Files.readAllLines(config.toPath(), StandardCharsets.UTF_8))
                : new ArrayList<>();
        boolean configChanged = false;

        List<String> released = new ArrayList<>();
        for (Map.Entry<String, Entry> item : entries.entrySet()) {
            if (passedNow.containsKey(item.getKey())) continue;
            released.add(item.getKey());
            int at = find(lines, item.getKey());
            if (at < 0 || !holdsOneOf(lines.get(at), item.getValue().passed)) continue;
            if (item.getValue().before.isEmpty()) {
                lines.remove(at);
            } else {
                lines.set(at, item.getValue().before);
            }
            configChanged = true;
        }
        for (String name : released) entries.remove(name);

        for (Map.Entry<String, String> item : passedNow.entrySet()) {
            Entry entry = entries.get(item.getKey());
            if (entry == null) {
                entry = new Entry();
                int at = find(lines, item.getKey());
                if (at >= 0) entry.before = clean(lines.get(at));
                entries.put(item.getKey(), entry);
            }
            entry.passed.add(item.getValue());
        }

        // The game's file first: after a crash in between, this runs again.
        if (configChanged) write(config, lines);
        List<String> out = new ArrayList<>();
        for (Map.Entry<String, Entry> item : entries.entrySet()) {
            out.add(item.getKey() + "\t" + String.join("|", item.getValue().passed)
                    + "\t" + item.getValue().before);
        }
        if (record.isFile() || !out.isEmpty()) write(record, out);
    }

    private static Map<String, Entry> read(File record) throws IOException {
        Map<String, Entry> entries = new LinkedHashMap<>();
        if (!record.isFile()) return entries;
        for (String line : Files.readAllLines(record.toPath(), StandardCharsets.UTF_8)) {
            String[] parts = line.split("\t", -1);
            if (parts.length != 3 || parts[0].isEmpty()) continue;
            Entry entry = new Entry();
            entry.passed.addAll(Arrays.asList(parts[1].split("\\|")));
            entry.before = parts[2];
            entries.put(parts[0], entry);
        }
        return entries;
    }

    private static String clean(String line) {
        return line.replace("\uFEFF", "").trim();
    }

    /** The line that sets {@code name}, or -1. */
    private static int find(List<String> lines, String name) {
        for (int i = 0; i < lines.size(); ++i) {
            String line = clean(lines.get(i));
            int equals = line.indexOf('=');
            if (equals > 0 && line.substring(0, equals).trim().equals(name)) return i;
        }
        return -1;
    }

    private static boolean holdsOneOf(String line, Set<String> values) {
        String saved = line.substring(line.indexOf('=') + 1).trim();
        if (saved.length() >= 2 && saved.startsWith("\"") && saved.endsWith("\"")) {
            saved = saved.substring(1, saved.length() - 1);
        }
        for (String value : values) {
            if (saved.equalsIgnoreCase(value)) return true;
            try {
                // The game writes 0.5 as 0.500000.
                if (Math.abs(Double.parseDouble(saved) - Double.parseDouble(value)) < 1e-6) {
                    return true;
                }
            } catch (NumberFormatException ignored) {
            }
        }
        return false;
    }

    private static void write(File file, List<String> lines) throws IOException {
        File temporary = new File(file.getPath() + ".tmp");
        Files.write(temporary.toPath(), lines, StandardCharsets.UTF_8);
        Files.move(temporary.toPath(), file.toPath(),
                StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
    }

    private SavedSettingsCleanup() {}
}
